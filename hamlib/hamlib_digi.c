/* hermes-radio-daemon - hamlib digital-mode pump
 *
 * Copyright (C) 2024-2026 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * One thread, gated on the active profile's mode + txrx_state. On
 * digital modes (FT8/CW/RTTY) it drives the corresponding encoder when
 * the rig is keyed and the decoder when it's receiving. RADAE is handled
 * in radio_media.c (it needs SSB mod/demod which radio_media's
 * capture/playback threads are the right place for).
 */

#define _GNU_SOURCE

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define USE_FFTW
#define LIBCSDR_GPL
#include <fft_fftw.h>
#include <libcsdr.h>

#include "hamlib_digi.h"
#include "modem_audio.h"
#include "../dsp/stream_resampler.h"
#include "../dsp/sbitx_cw.h"
#include "../dsp/sbitx_ft8.h"
#include "../dsp/digi_log.h"
#include "../dsp/js8_worker.h"
#include "../dsp/js8_tx.h"
#include "../dsp/js8_station.h"
#include <sys/time.h>
#include "../dsp/sbitx_rtty.h"
#include "../dsp/sbitx_radae.h"
#include "../dsp/sbitx_dstar.h"
#include "../dsp/dstar_voice.h"
#include "radiod_log.h"

#define LOG_C "hamlib"
#include <mbelib-neo/mbelib.h>
#include <specbleach_denoiser.h>
#include "radio_backend.h"   /* radio_backend_set_txrx_state for auto-PTT */

/* Hard cap on an auto-keyed digital transmission. PTT is dropped the instant
 * the queue empties and the TX ring drains; this only fires if something stalls
 * (e.g. the codec), guaranteeing we never hold the rig in TX indefinitely. */
#define DIGI_TX_MAX_SECS 45

extern _Atomic bool shutdown_;

#define DIGI_DECODE_RATE 12000     /* CW/FT8/RTTY decoders all expect 12 kHz */
#define FT8_SLOT_SECONDS 15

/* RADAE modem audio rate (matches the 8 kHz IQ baseband the encoder/decoder
 * use internally; see dsp/sbitx_dsp.c), as 8 kHz real audio that we
 * resample to and from the ring rate. */
#define RADAE_MODEM_RATE   8000
#define RADAE_SPEECH_RATE  16000
/* The Hilbert filter that makes the received audio complex again: odd
 * length, so its delay is a whole number of samples. 65 taps keep RADE's
 * 1062-1938 Hz carriers flat at 8 kHz. */
#define RADAE_HILBERT_TAPS 65

/* One direction of rate conversion. Wraps stream_resampler, which carries
 * the input csdr's rational_resampler_ff() leaves unconsumed. Calling that
 * per block with only the new block, as this did, dropped the look-ahead
 * tail every block: 48 -> 12 kHz FT8/CW/RTTY lost samples and timing on
 * every block, and RADE / D-STAR here the same. taps_len stays 0 until a
 * rate change is set up (callers test it); out holds the last results. */
typedef struct {
    int      taps_len;
    stream_resampler rs;
    float   *out;
    size_t   out_cap;
} resamp_state;

static bool resamp_init(resamp_state *r, uint32_t from_rate, uint32_t to_rate)
{
    memset(r, 0, sizeof(*r));
    if (from_rate == to_rate)
        return true;
    /* 0.02 of the higher rate: at 48 kHz a 960 Hz transition, sharp
     * enough for 8 kHz RADE/D-STAR (0.05 folded 5-7 kHz into the band). */
    if (!stream_resampler_init(&r->rs, (int) to_rate, (int) from_rate, 0.02f))
        return false;
    r->taps_len = r->rs.taps_len;
    return true;
}

static void resamp_free(resamp_state *r)
{
    stream_resampler_free(&r->rs);
    free(r->out);
    memset(r, 0, sizeof(*r));
}

static size_t resamp_apply(resamp_state *r, const float *in, size_t n_in)
{
    const float *src = in;
    size_t n = n_in;
    if (r->taps_len) {
        n = stream_resampler_run(&r->rs, in, n_in);
        src = r->rs.out;
    }
    if (n > r->out_cap) {
        float *p = realloc(r->out, n * sizeof(float));
        if (!p) return 0;
        r->out = p;
        r->out_cap = n;
    }
    if (n)
        memcpy(r->out, src, n * sizeof(float));
    return n;
}

/* ─── ring helpers ────────────────────────────────────────────── */

static size_t ring_pop_i16(audio_ring_buffer *ring, int16_t *out, size_t n_want)
{
    if (!ring->samples || !ring->capacity || !out || !n_want)
        return 0;
    pthread_mutex_lock(&ring->mutex);
    size_t got = 0;
    while (got < n_want && ring->count > 0) {
        out[got++] = ring->samples[ring->read_pos];
        ring->read_pos = (ring->read_pos + 1) % ring->capacity;
        ring->count--;
    }
    pthread_mutex_unlock(&ring->mutex);
    return got;
}

static void ring_push_f_gain(audio_ring_buffer *ring, const float *in, size_t n,
                             float gain, const radio *tx, uint32_t generation)
{
    if (!ring->samples || !ring->capacity || !in || !n)
        return;
    pthread_mutex_lock(&ring->mutex);
    if (tx && (tx->txrx_state != IN_TX || tx->tx_generation != generation)) {
        pthread_mutex_unlock(&ring->mutex);
        return;
    }
    for (size_t i = 0; i < n; i++) {
        if (ring->count == ring->capacity) {
            ring->read_pos = (ring->read_pos + 1) % ring->capacity;
            ring->count--;
        }
        float v = in[i] * gain * 32767.0f;
        if (v >  32767.0f) v =  32767.0f;
        if (v < -32768.0f) v = -32768.0f;
        ring->samples[ring->write_pos] = (int16_t) v;
        ring->write_pos = (ring->write_pos + 1) % ring->capacity;
        ring->count++;
    }
    pthread_cond_signal(&ring->cond);
    pthread_mutex_unlock(&ring->mutex);
}

static void ring_push_f(audio_ring_buffer *ring, const float *in, size_t n)
{
    ring_push_f_gain(ring, in, n, 1.0f, NULL, 0);
}

/* ─── per-mode init/teardown ──────────────────────────────────── */

typedef struct {
    radio *radio_h;
    uint32_t tx_generation;
    pthread_t tid;
    bool started;

    /* Encoder rates (TX): CW/RTTY produce 96k, FT8 produces 12k. */
    resamp_state cw_to_ring;
    resamp_state rtty_to_ring;
    resamp_state ft8_to_ring;

    /* Decoder rate (RX): ring_rate -> 12k. */
    resamp_state ring_to_12k;

    /* Per-mode init guards. */
    bool cw_inited;
    bool ft8_inited;
    bool rtty_inited;

    /* FT8 RX 15-second slot accumulator @ 12 kHz. */
    float    *ft8_rx_buf;
    int       ft8_rx_buf_n;
    int       ft8_rx_buf_cap;

    /* RADAE: resamplers between the ring rate and the modem/speech rates. */
    resamp_state ring_to_radae_speech;   /* ring rate -> 16k speech (TX in) */
    resamp_state radae_modem_to_ring;    /* 8k real audio -> ring rate (TX out) */
    resamp_state ring_to_radae_modem;    /* ring rate -> 8k real audio (RX in) */
    resamp_state radae_speech_to_ring;   /* 16k speech -> ring rate (RX out) */
    radae_context radae_ctx;
    bool radae_inited;
    bool radae_tx_running;
    unsigned radae_tail;
    bool radae_rx_running;

    /* D-STAR DV: resamplers + modem + AMBE state.
     * TX: tx_audio_ring (mic) -> 8k -> AMBE -> GMSK 24k -> tx_dstar_ring.
     * RX: rx_audio_ring -> 24k discriminator -> modem -> AMBE -> rx_dstar_ring. */
    resamp_state ring_to_dstar_8k;    /* ring rate -> 8k (TX mic in) */
    resamp_state dstar_24k_to_ring;   /* 24k GMSK -> ring rate (TX out) */
    resamp_state ring_to_dstar_24k;   /* ring rate -> 24k (RX in) */
    resamp_state dstar_8k_to_ring;    /* 8k PCM -> ring rate (RX out) */
    sbitx_dstar_rx *dstar_rx;
    sbitx_dstar_tx *dstar_tx;
    mbe_parms dstar_rx_cur, dstar_rx_prev, dstar_rx_enh, dstar_rx_prevsyn;
    mbe_parms dstar_tx_cur, dstar_tx_prev, dstar_tx_enh;
    float dstar_mic8k[160];
    int   dstar_mic8k_n;
    bool  dstar_tx_keyed;
    bool  dstar_inited;
    dstar_voice_tx dstar_vtx;   /* over being sent: header, slot, encryption */
    mbe_ambe2400_encoder *dstar_tx_enc;   /* AMBE analysis state, reset per over */
    dstar_voice_rx dstar_vrx;   /* over being received */

    /* The received audio's last RADAE_HILBERT_TAPS samples, carried across
     * calls so the Hilbert filter runs on one continuous stream. */
    float radae_rx_hist[RADAE_HILBERT_TAPS];
    /* Auto-PTT for typed digital TX (CW/RTTY/FT8): when text is queued we key
     * PTT, transmit, then drop PTT once the queue empties and the TX ring has
     * drained. digi_auto_tx distinguishes our keying from a manual operator PTT
     * (which we never auto-unkey). */
    bool   digi_auto_tx;
    time_t digi_tx_start;
    int    digi_drain_ticks;
    /* The message being sent (FT8/CW/RTTY), at the ring rate, fed into
     * tx_audio_ring as it drains: the ring holds 1/3 s at 48 kHz, and
     * pushing a whole 12.6 s FT8 message at once overwrote all but its
     * last third of a second. */
    float *tx_pend;
    size_t tx_pend_len, tx_pend_pos, tx_pend_cap;
    /* The CW or RTTY message going out a part at a time: what is left of
     * tx_text (NULL: none), in tx_rest_mode. */
    char tx_text[DIGI_TX_MSG_MAX];
    const char *tx_rest;
    uint16_t tx_rest_mode;
    /* The JS8 message going out, a frame a period: frames [js8_next,
     * js8_nframes) are still to send, in js8_sub. */
    js8_tx_frame js8_frames[JS8_TX_MAX_FRAMES];
    int          js8_nframes, js8_next;
    js8_submode  js8_sub;
    resamp_state js8_to_ring;
} hamlib_digi_state;

static hamlib_digi_state g_state;

static void digi_spool_log(const char *mode, const char *dir,
                           uint32_t freq_hz, const char *text, int offset_hz)
{
    digi_log_entry e = { .mode = mode, .dir = dir, .freq_hz = freq_hz, .text = text,
                         .has_offset = offset_hz > 0, .offset_hz = offset_hz };
    digi_log_add(&e);
}

/* ─── TX paths ───────────────────────────────────────────────── */

/* Convert one whole message to the ring rate into tx_pend. The resampler
 * starts fresh and is flushed with zeros, so a message neither begins with
 * the previous one's tail nor loses its own end in the filter. */
static bool tx_pend_set(hamlib_digi_state *s, resamp_state *rs, const float *audio,
                        size_t n, uint32_t from_rate, uint32_t ring_rate)
{
    const float *src = audio;
    size_t out_n = n;
    static float zeros[4096];

    if (from_rate != ring_rate) {
        if (rs->taps_len == 0 && !resamp_init(rs, from_rate, ring_rate))
            return false;
        stream_resampler_reset(&rs->rs);
        size_t need = n * ring_rate / from_rate + 4096;
        if (need > s->tx_pend_cap) {
            float *p = realloc(s->tx_pend, need * sizeof(float));
            if (!p) return false;
            s->tx_pend = p;
            s->tx_pend_cap = need;
        }
        out_n = resamp_apply(rs, audio, n);
        memcpy(s->tx_pend, rs->out, out_n * sizeof(float));
        size_t flush = (size_t) (rs->rs.taps_len / rs->rs.interp + 2);
        while (flush > 0) {
            size_t k = flush < sizeof(zeros) / sizeof(zeros[0]) ? flush : sizeof(zeros) / sizeof(zeros[0]);
            size_t m = resamp_apply(rs, zeros, k);
            if (out_n + m > s->tx_pend_cap)
                m = s->tx_pend_cap - out_n;
            memcpy(s->tx_pend + out_n, rs->out, m * sizeof(float));
            out_n += m;
            flush -= k;
        }
    } else {
        if (n > s->tx_pend_cap) {
            float *p = realloc(s->tx_pend, n * sizeof(float));
            if (!p) return false;
            s->tx_pend = p;
            s->tx_pend_cap = n;
        }
        memcpy(s->tx_pend, src, n * sizeof(float));
    }
    s->tx_pend_len = out_n;
    s->tx_pend_pos = 0;
    return true;
}

static bool tx_pend_busy(const hamlib_digi_state *s)
{
    return s->tx_pend_pos < s->tx_pend_len;
}

/* Unkeyed, timed out, or out of the digital modes: what is left of the
 * message is dropped, and the next one starts afresh (an RTTY message with
 * its lead-in); it went out at the start of the next transmission. */
static void tx_drop(hamlib_digi_state *s)
{
    s->tx_pend_len = s->tx_pend_pos = 0;
    s->tx_rest = NULL;
    s->js8_next = s->js8_nframes;   /* the rest of a JS8 message goes too */
}

/* The next part's text: the rest of the message in this mode, or the next
 * message queued (*first then). NULL when there is none. */
static const char **tx_next(hamlib_digi_state *s, uint16_t mode, const char *name,
                            uint32_t freq_hz, int offset_hz, bool *first)
{
    *first = false;
    if (s->tx_rest && (!*s->tx_rest || s->tx_rest_mode != mode))
        s->tx_rest = NULL;
    if (!s->tx_rest) {
        if (!digi_tx_queue_pop(&s->radio_h->digi_tx, s->tx_text, sizeof(s->tx_text)))
            return NULL;
        s->tx_rest = s->tx_text;
        s->tx_rest_mode = mode;
        *first = true;
        digi_spool_log(name, "tx", freq_hz, s->tx_text, offset_hz);
    }
    return &s->tx_rest;
}

/* Top tx_audio_ring up from tx_pend, never past its capacity. */
static void tx_pend_feed(hamlib_digi_state *s)
{
    if (!tx_pend_busy(s))
        return;
    audio_ring_buffer *ring = &s->radio_h->tx_audio_ring;
    pthread_mutex_lock(&ring->mutex);
    size_t space = ring->capacity > ring->count ? ring->capacity - ring->count : 0;
    pthread_mutex_unlock(&ring->mutex);
    size_t n = s->tx_pend_len - s->tx_pend_pos;
    if (n > space)
        n = space;
    if (n) {
        ring_push_f_gain(ring, s->tx_pend + s->tx_pend_pos, n, s->radio_h->digi_tx_gain, NULL, 0);
        s->tx_pend_pos += n;
    }
}

static void do_cw_tx(hamlib_digi_state *s, uint32_t ring_rate, uint32_t freq_hz,
                     int wpm, int pitch)
{
    /* A part of the message at a time, whole words, 8 s at most: the next
     * when this one has gone out (sbitx_cw_encode_part). A longer message
     * was cut at 8 s. */
    static float cw_audio[96000 * 8];
    bool first;

    if (tx_pend_busy(s))
        return;
    const char **rest = tx_next(s, MODE_CW, "CW", freq_hz, pitch, &first);
    if (!rest)
        return;
    int n96 = sbitx_cw_encode_part(rest, cw_audio,
                                   (int)(sizeof(cw_audio) / sizeof(cw_audio[0])),
                                   wpm, pitch);
    if (n96 <= 0 || !tx_pend_set(s, &s->cw_to_ring, cw_audio, (size_t) n96, 96000, ring_rate))
        s->tx_rest = NULL;
    else
        s->digi_tx_start = time(NULL);     /* DIGI_TX_MAX_SECS: a stall, not a long message */
}

static void do_ft8_tx(hamlib_digi_state *s, uint32_t ring_rate, uint32_t freq_hz)
{
    char text[DIGI_TX_MSG_MAX];
    if (tx_pend_busy(s) || !digi_tx_queue_pop(&s->radio_h->digi_tx, text, sizeof(text)))
        return;

    /* 16 s at 12 kHz is plenty for one FT8 slot. */
    static float ft8_audio[192000];
    int n12 = sbitx_ft8_encode(text, ft8_audio,
                               (int)(sizeof(ft8_audio) / sizeof(ft8_audio[0])),
                               (float) FT8_TX_TONE_HZ);
    if (n12 <= 0) {
        HLOGE(LOG_C, "FT8 tx: cannot encode \"%s\"", text);
        return;
    }
    if (!tx_pend_set(s, &s->ft8_to_ring, ft8_audio, (size_t) n12, 12000, ring_rate))
        return;
    digi_spool_log("FT8", "tx", freq_hz, text, FT8_TX_TONE_HZ);
}

/* JS8: the message's frames, each in its own period at JS8Call's start
 * delay (the silence up to it, then the frame), so JS8Call's receivers,
 * which decode the UTC periods, hear them. */
static void do_js8_tx(hamlib_digi_state *s, uint32_t ring_rate, uint32_t freq_hz)
{
    static float js8_audio[(JS8_TX_GAP_MAX_S + JS8_SLOW_TX_S) * JS8_SAMPLE_RATE];
    radio *radio_h = s->radio_h;

    if (tx_pend_busy(s))
        return;
    if (s->js8_next >= s->js8_nframes) {
        char text[DIGI_TX_MSG_MAX], call[JS8_MSG_CALL_MAX], grid[JS8_GRID_LEN + 1];
        if (!digi_tx_queue_pop(&radio_h->digi_tx, text, sizeof(text)))
            return;
        if (!js8_station(radio_h, call, sizeof call, grid)) {
            HLOGE(LOG_C, "JS8 tx: no main:callsign; not sent");
            return;
        }
        s->js8_sub = js8_tx_submode(radio_h->js8_submodes);
        s->js8_nframes = js8_msg_pack(call, grid, text, s->js8_sub != JS8_SUB_NORMAL,
                                      s->js8_frames, JS8_TX_MAX_FRAMES);
        s->js8_next = 0;
        if (s->js8_nframes <= 0) {
            HLOGE(LOG_C, "JS8 tx: cannot pack \"%s\"", text);
            return;
        }
        digi_spool_log("JS8", "tx", freq_hz, text, (int) JS8_TX_TONE_HZ);
    }
    double now = digi_log_now();
    int gap = (int) ((js8_tx_next_start(s->js8_sub, now) - now) * JS8_SAMPLE_RATE);
    if (gap < 0)
        gap = 0;
    if (gap > JS8_TX_GAP_MAX_S * JS8_SAMPLE_RATE)
        gap = JS8_TX_GAP_MAX_S * JS8_SAMPLE_RATE;
    memset(js8_audio, 0, (size_t) gap * sizeof(float));
    int cap = (int) (sizeof(js8_audio) / sizeof(js8_audio[0])) - gap;
    int n = js8_tx_frame_audio(&s->js8_frames[s->js8_next], s->js8_sub, JS8_TX_TONE_HZ,
                               js8_audio + gap, cap);
    if (n <= 0 || !tx_pend_set(s, &s->js8_to_ring, js8_audio, (size_t) (gap + n), JS8_SAMPLE_RATE,
                               ring_rate)) {
        s->js8_next = s->js8_nframes;
        return;
    }
    s->js8_next++;
    s->digi_tx_start = time(NULL);   /* DIGI_TX_MAX_SECS: a stall, not a long message */
}

static void do_rtty_tx(hamlib_digi_state *s, uint32_t ring_rate, uint32_t freq_hz,
                       int baud, int mark, int shift)
{
    /* A part of the message at a time, as CW (sbitx_rtty_encode_part):
     * the lead-in on the first, the line's end on the last. */
    static float rtty_audio[96000 * 8];
    bool first;

    if (tx_pend_busy(s))
        return;
    const char **rest = tx_next(s, MODE_RTTY, "RTTY", freq_hz, mark, &first);
    if (!rest)
        return;
    int n96 = sbitx_rtty_encode_part(rest, first, rtty_audio,
                                     (int)(sizeof(rtty_audio) / sizeof(rtty_audio[0])),
                                     baud, mark, shift);
    if (n96 <= 0 || !tx_pend_set(s, &s->rtty_to_ring, rtty_audio, (size_t) n96, 96000, ring_rate)) {
        s->tx_rest = NULL;
        return;
    }
    s->digi_tx_start = time(NULL);         /* DIGI_TX_MAX_SECS: a stall, not a long message */
}

/* ─── RX paths ───────────────────────────────────────────────── */

/* Pull one period from rx_digi_ring at ring_rate, downsample to 12 kHz
 * floats into *out (caller-supplied), return count. */
static size_t pull_rx_12k(hamlib_digi_state *s, uint32_t ring_rate,
                          size_t period_frames, float *out12k, size_t out_cap)
{
    static int16_t pull[8192];
    size_t want = period_frames;
    if (want > sizeof(pull)/sizeof(pull[0])) want = sizeof(pull)/sizeof(pull[0]);

    size_t got = ring_pop_i16(&s->radio_h->rx_digi_ring, pull, want);
    if (got == 0)
        return 0;

    /* int16 -> float */
    static float scratch[8192];
    for (size_t i = 0; i < got; i++)
        scratch[i] = (float) pull[i] / 32768.0f;

    if (ring_rate == DIGI_DECODE_RATE) {
        size_t copy = got < out_cap ? got : out_cap;
        memcpy(out12k, scratch, copy * sizeof(float));
        return copy;
    }
    if (s->ring_to_12k.taps_len == 0)
        if (!resamp_init(&s->ring_to_12k, ring_rate, DIGI_DECODE_RATE))
            return 0;

    size_t n = resamp_apply(&s->ring_to_12k, scratch, got);
    if (n > out_cap) n = out_cap;
    memcpy(out12k, s->ring_to_12k.out, n * sizeof(float));
    return n;
}

/* A line from the RTTY skimmer, at the station's own mark tone. */
static void rtty_rx_line_cb(const sbitx_rtty_rx_line *l, void *user)
{
    uint32_t freq_hz = *(const uint32_t *) user;
    digi_spool_log("RTTY", "rx", freq_hz, l->text, (int) lrintf(l->mark_hz));
}

/* A line from the CW skimmer, at the station's own pitch. */
static void cw_rx_line_cb(const sbitx_cw_rx_line *l, void *user)
{
    uint32_t freq_hz = *(const uint32_t *) user;
    digi_log_entry e = { .mode = "CW", .dir = "rx", .freq_hz = freq_hz, .text = l->text,
                         .has_offset = true, .offset_hz = (int) lrintf(l->pitch_hz),
                         .has_snr = true, .snr_db = l->snr_db };
    digi_log_add(&e);
}

static void do_cw_rx(hamlib_digi_state *s, uint32_t ring_rate, uint32_t freq_hz)
{
    float audio[DIGI_DECODE_RATE / 20 + 64];

    /* Pull ~50 ms of audio. */
    size_t n = pull_rx_12k(s, ring_rate, ring_rate / 20, audio, sizeof audio / sizeof audio[0]);
    if (n)
        sbitx_cw_rx_feed(audio, (int) n, cw_rx_line_cb, &freq_hz);
}

static void do_ft8_rx(hamlib_digi_state *s, uint32_t ring_rate, uint32_t freq_hz)
{
    if (s->ft8_rx_buf_cap == 0) {
        s->ft8_rx_buf_cap = DIGI_DECODE_RATE * (FT8_SLOT_SECONDS + 1);
        s->ft8_rx_buf = calloc(s->ft8_rx_buf_cap, sizeof(float));
        if (!s->ft8_rx_buf) { s->ft8_rx_buf_cap = 0; return; }
    }

    /* Pull ~100 ms. */
    size_t n = pull_rx_12k(s, ring_rate, ring_rate / 10,
                           s->ft8_rx_buf + s->ft8_rx_buf_n,
                           s->ft8_rx_buf_cap - s->ft8_rx_buf_n);
    if (!n)
        return;
    /* The newest sample just arrived: note when, before any decode runs. */
    const double newest_at = digi_log_now();
    s->ft8_rx_buf_n += (int) n;

    /* When we've accumulated >= 15 s of audio, run a decode pass and slide. */
    int slot_samples = DIGI_DECODE_RATE * FT8_SLOT_SECONDS;
    if (s->ft8_rx_buf_n >= slot_samples) {
        /* The decoded window is buf[0..slot_samples), and its first sample
         * is ft8_rx_buf_n samples older than the newest -- not
         * FT8_SLOT_SECONDS: each pull adds ~100 ms, so the buffer can hold
         * up to ~1200 samples beyond the window. The clock was read before
         * the decode (newest_at); reading it after made entries late by the
         * decode time and could split one transmission past the 1.5 s
         * dedup tolerance. What remains is any backlog the ring reader had
         * built up, which this path cannot see. Overlapping windows decode
         * a transmission more than once; sbitx_ft8_log_decodes() keeps one. */
        const double window_start = newest_at - (double) s->ft8_rx_buf_n / DIGI_DECODE_RATE;
        sbitx_ft8_decode_result res[50];
        int nres = sbitx_ft8_decode_at(s->ft8_rx_buf, slot_samples, window_start, res, 50);
        sbitx_ft8_log_decodes(res, nres, window_start, freq_hz);
        /* Slide by 2 s. Transmissions here are not UTC-slot aligned, and a
         * 12.64 s burst fits a 15 s window only if it starts within its
         * first 2.36 s; the old half-slot (7.5 s) step missed most of
         * them. Same as the sBitx path. */
        int shift = DIGI_DECODE_RATE * 2;
        memmove(s->ft8_rx_buf, s->ft8_rx_buf + shift,
                (s->ft8_rx_buf_n - shift) * sizeof(float));
        s->ft8_rx_buf_n -= shift;
    }
}

/* JS8: ~100 ms at a time to its worker, which keeps the windows. */
static void do_js8_rx(hamlib_digi_state *s, uint32_t ring_rate, uint32_t freq_hz)
{
    float audio[DIGI_DECODE_RATE / 10 + 64];
    size_t n = pull_rx_12k(s, ring_rate, ring_rate / 10, audio, sizeof audio / sizeof audio[0]);
    if (n)
        js8_worker_feed(audio, (int) n, digi_log_now(), freq_hz);
}

static void do_rtty_rx(hamlib_digi_state *s, uint32_t ring_rate, uint32_t freq_hz,
                       int baud, int shift)
{
    float audio[DIGI_DECODE_RATE / 20 + 64];

    /* Pull ~50 ms of audio. */
    size_t n = pull_rx_12k(s, ring_rate, ring_rate / 20, audio, sizeof audio / sizeof audio[0]);
    if (n)
        sbitx_rtty_rx_feed(audio, (int) n, baud, shift, rtty_rx_line_cb, &freq_hz);
}

/* ─── D-STAR DV: GMSK modem + AMBE over the rig audio path ───────
 *
 * The rig (an FM/DV-capable radio with a data port, e.g. an IC-7100 in
 * DV mode) carries the 4800 baud GMSK baseband on its audio interface.
 * TX: browser/mic audio from tx_audio_ring -> 8 kHz -> AMBE frames ->
 * GMSK at 24 kHz -> tx_dstar_ring (drained by playback in place of
 * tx_audio_ring). RX: rx_audio_ring -> 24 kHz -> modem -> AMBE decode
 * -> 8 kHz PCM -> rx_dstar_ring for the websocket broadcast.
 */

static void dstar_hamlib_data_cb(void *user, const uint8_t *frame);

static void dstar_hamlib_header_cb(void *user, const uint8_t *header)
{
    hamlib_digi_state *s = (hamlib_digi_state *) user;
    dstar_voice_rx_header(&s->dstar_vrx, header);

    /* Log it, as the sbitx backend does: received D-STAR headers never
     * reached the digi log on this backend. */
    uint16_t crc = sbitx_dstar_crc16(header, SBITX_DSTAR_HEADER_BYTES - 2U);
    bool crc_ok = header[SBITX_DSTAR_HEADER_BYTES - 2U] == (uint8_t) (crc & 0xFFU) &&
                  header[SBITX_DSTAR_HEADER_BYTES - 1U] == (uint8_t) (crc >> 8);
    digi_log_dstar_header(header, SBITX_DSTAR_HEADER_BYTES, "rx",
                          s->radio_h->profiles[s->radio_h->profile_active_idx].freq,
                          s->dstar_vrx.hdr_enc, crc_ok);
}

/* EOT or loss of lock: the over is gone. */
static void dstar_hamlib_end_cb(void *user)
{
    hamlib_digi_state *s = (hamlib_digi_state *) user;
    dstar_voice_rx_reset(&s->dstar_vrx);
    s->radio_h->dstar_rx_crypto = DSTAR_VC_CLEAR;
}

/* Start the AMBE encoder afresh, as mbelib-neo prescribes for restarting a
 * stream: reset the analysis context and the parameter prediction state. */
static void
dstar_hamlib_reset_encoder(hamlib_digi_state *s)
{
    mbe_ambe2400EncoderReset(s->dstar_tx_enc);
    mbe_initMbeParms(&s->dstar_tx_cur, &s->dstar_tx_prev, &s->dstar_tx_enh);
    memset(&s->dstar_tx_prev, 0, sizeof(s->dstar_tx_prev));
    s->dstar_tx_prev.mutingThreshold = MBE_MUTING_THRESHOLD_AMBE;
}

static void
dstar_hamlib_init(hamlib_digi_state *s)
{
    if (s->dstar_inited)
        return;
    s->dstar_rx = sbitx_dstar_rx_new();
    sbitx_dstar_rx_set_cbs(s->dstar_rx, dstar_hamlib_header_cb, dstar_hamlib_data_cb,
                           dstar_hamlib_end_cb, dstar_hamlib_end_cb, s);
    dstar_voice_rx_reset(&s->dstar_vrx);
    sbitx_dstar_rx_set_polarity(s->dstar_rx, s->radio_h->dstar_rx_polarity);
    s->dstar_tx = sbitx_dstar_tx_new();
    mbe_initMbeParms(&s->dstar_rx_cur, &s->dstar_rx_prev, &s->dstar_rx_enh);
    memset(&s->dstar_rx_prevsyn, 0, sizeof(s->dstar_rx_prevsyn));
    s->dstar_rx_prevsyn.L = 15;
    s->dstar_rx_prevsyn.mutingThreshold = MBE_MUTING_THRESHOLD_AMBE;
    s->dstar_tx_enc = mbe_ambe2400EncoderAlloc();
    if (s->dstar_tx_enc == NULL)
        HLOGE(LOG_C, "DSTAR: cannot allocate the AMBE encoder; TX will be silent");
    dstar_hamlib_reset_encoder(s);
    s->dstar_inited = true;
}

static uint32_t g_dstar_ring_rate = 48000;

static void dstar_hamlib_data_cb(void *user, const uint8_t *frame)
{
    hamlib_digi_state *s = (hamlib_digi_state *) user;
    char ambe_d[49];
    short pcm[160];
    float pcmf[160];
    mbe_process_result res;

    /* FEC decode, then decrypt if the over is encrypted; an encrypted over
     * this station cannot decrypt is muted rather than played as noise. */
    bool play = dstar_voice_rx_frame(&s->dstar_vrx, frame, sbitx_dstar_rx_frame_index(s->dstar_rx),
                                     ambe_d, &res);
    s->radio_h->dstar_rx_crypto = (uint16_t) s->dstar_vrx.status;
    if (play)
        mbe_processAmbe2400Data(pcm, &res, ambe_d,
                                &s->dstar_rx_cur, &s->dstar_rx_prev, &s->dstar_rx_enh);

    /* Silence frames (b0 == 127) would render as loud comfort noise; emit
     * true silence instead. */
    if (!play ||
        (ambe_d[0] && ambe_d[1] && ambe_d[2] && ambe_d[3] && ambe_d[4] && ambe_d[5] && ambe_d[48])) {
        for (int i = 0; i < 160; i++)
            pcmf[i] = 0.0f;
    } else {
        for (int i = 0; i < 160; i++)
            pcmf[i] = ((float)pcm[i] / 32768.0f);
    }

    /* Push the decoded 8 kHz PCM into rx_dstar_ring at the ring rate. */
    if (s->dstar_8k_to_ring.taps_len == 0 && 8000 != g_dstar_ring_rate)
        resamp_init(&s->dstar_8k_to_ring, 8000, g_dstar_ring_rate);

    const float *ring_audio;
    size_t n_ring;
    if (8000 == g_dstar_ring_rate) {
        ring_audio = pcmf;
        n_ring = 160;
    } else if (s->dstar_8k_to_ring.taps_len == 0) {
        return;
    } else {
        n_ring = resamp_apply(&s->dstar_8k_to_ring, pcmf, 160);
        ring_audio = s->dstar_8k_to_ring.out;
    }
    ring_push_f(&s->radio_h->rx_dstar_ring, ring_audio, n_ring);
}

static void do_dstar_tx(hamlib_digi_state *s, uint32_t ring_rate)
{
    static int16_t mic_i16[4096];

    /* Pull mic audio from tx_audio_ring and AMBE-encode it. */
    size_t want = ring_rate / 50;   /* 20 ms */
    if (want > sizeof(mic_i16)/sizeof(mic_i16[0])) want = sizeof(mic_i16)/sizeof(mic_i16[0]);
    size_t got = ring_pop_i16(&s->radio_h->tx_audio_ring, mic_i16, want);
    if (got) {
        static float mic_f[4096];
        for (size_t i = 0; i < got; i++)
            mic_f[i] = (float) mic_i16[i] / 32768.0f;

        const float *mic_8k;
        size_t n_8k;
        if (s->ring_to_dstar_8k.taps_len == 0 && ring_rate != 8000)
            if (!resamp_init(&s->ring_to_dstar_8k, ring_rate, 8000))
                return;
        if (ring_rate == 8000) {
            mic_8k = mic_f;
            n_8k = got;
        } else {
            n_8k = resamp_apply(&s->ring_to_dstar_8k, mic_f, got);
            mic_8k = s->ring_to_dstar_8k.out;
        }

        for (size_t i = 0; i < n_8k; i++) {
            s->dstar_mic8k[s->dstar_mic8k_n++] = mic_8k[i];
            if (s->dstar_mic8k_n == 160) {
                char ambe_d[49];
                uint8_t frame[SBITX_DSTAR_FRAME_BYTES];

                if (!s->dstar_tx_keyed) {
                    /* A new over is a new stream. */
                    dstar_hamlib_reset_encoder(s);
                    dstar_voice_tx_begin(&s->dstar_vtx, s->radio_h->dstar_mycall,
                                         s->radio_h->dstar_urcall,
                                         s->radio_h->dstar_encrypt != 0);
                    sbitx_dstar_tx_header(s->dstar_tx, s->dstar_vtx.header);
                    /* Our own header, so its CRC is good by construction. */
                    digi_log_dstar_header(s->dstar_vtx.header, SBITX_DSTAR_HEADER_BYTES, "tx",
                                          s->radio_h->profiles[s->radio_h->profile_active_idx].freq,
                                          s->dstar_vtx.encrypt, true);
                    s->dstar_tx_keyed = true;
                }

                /* In-speech noise reduction front-end (libspecbleach, 8 kHz).
                 * Runtime tunable via dstar_denoise. */
                {
                    static specbleach_denoiser *nr = NULL;
                    static uint32_t nr_latency;
                    static uint32_t nr_total;
                    const float *src = s->dstar_mic8k;
                    float denoised[160];
                    if (s->radio_h->dstar_denoise && nr == NULL) {
                        nr = specbleach_denoiser_initialize(8000, 20.0f, 0u);
                        if (nr != NULL) {
                            SpecbleachDenoiserParameters p = specbleach_denoiser_get_default_parameters();
                            p.learn_noise = SPECBLEACH_LEARN_OFF;
                            p.residual_listen = false;
                            p.reduction_gain = 0.25f;
                            p.smoothing_factor = 0.30f;
                            p.whitening_factor = 0.15f;
                            p.adaptive_noise = true;
                            p.noise_estimation_method = SPECBLEACH_NOISE_ESTIMATION_MARTIN;
                            p.masking_depth = 0.5f;
                            p.suppression_strength = 0.6f;
                            p.aggressiveness = 0.0f;
                            p.tonal_reduction_gain = 0.0f;
                            specbleach_denoiser_load_parameters(nr, &p, sizeof(p));
                            nr_latency = specbleach_denoiser_get_latency(nr);
                        }
                    }
                    if (s->radio_h->dstar_denoise && nr != NULL) {
                        specbleach_denoiser_process(nr, 160, s->dstar_mic8k, denoised);
                        nr_total += 160;
                        if (nr_total > nr_latency)
                            src = denoised;
                    }
                    if (mbe_encodeAmbe2400Parms(s->dstar_tx_enc, src, ambe_d,
                                                &s->dstar_tx_cur, &s->dstar_tx_prev) < 0) {
                        s->dstar_mic8k_n = 0;   /* no encoder: send nothing */
                        continue;
                    }
                }
                /* Shared framing: 9 AMBE bytes then sync/slow data, with
                 * the header repeated in slow data and, when enabled, the
                 * voice bits encrypted. */
                dstar_voice_tx_frame(&s->dstar_vtx, ambe_d, frame);
                sbitx_dstar_tx_frame(s->dstar_tx, frame);
                mbe_moveMbeParms(&s->dstar_tx_cur, &s->dstar_tx_prev);
                s->dstar_mic8k_n = 0;
            }
        }
    }

    /* Generate GMSK at 24 kHz and push to tx_dstar_ring at ring_rate. */
    static float gmsk24[2048];
    int n24 = sbitx_dstar_tx_generate(s->dstar_tx, gmsk24, 24000 / 50);
    if (n24 > 0) {
        const float *ring_audio;
        size_t n_ring;
        if (s->dstar_24k_to_ring.taps_len == 0 && 24000 != ring_rate)
            if (!resamp_init(&s->dstar_24k_to_ring, 24000, ring_rate))
                return;
        if (24000 == ring_rate) {
            ring_audio = gmsk24;
            n_ring = (size_t) n24;
        } else {
            n_ring = resamp_apply(&s->dstar_24k_to_ring, gmsk24, (size_t) n24);
            ring_audio = s->dstar_24k_to_ring.out;
        }
        ring_push_f_gain(&s->radio_h->tx_dstar_ring, ring_audio, n_ring,
                         s->radio_h->dstar_tx_gain, s->radio_h, s->tx_generation);
    }
}

static void do_dstar_rx(hamlib_digi_state *s, uint32_t ring_rate)
{
    g_dstar_ring_rate = ring_rate;

    static int16_t pull_i16[4096];
    size_t want = ring_rate / 50;   /* 20 ms */
    if (want > sizeof(pull_i16)/sizeof(pull_i16[0])) want = sizeof(pull_i16)/sizeof(pull_i16[0]);
    size_t got = ring_pop_i16(&s->radio_h->rx_digi_ring, pull_i16, want);
    if (!got)
        return;

    static float real_f[4096];
    for (size_t i = 0; i < got; i++)
        real_f[i] = (float) pull_i16[i] / 32768.0f;

    const float *audio_24k;
    size_t n_24k;
    if (s->ring_to_dstar_24k.taps_len == 0 && ring_rate != 24000)
        if (!resamp_init(&s->ring_to_dstar_24k, ring_rate, 24000))
            return;
    if (ring_rate == 24000) {
        audio_24k = real_f;
        n_24k = got;
    } else {
        n_24k = resamp_apply(&s->ring_to_dstar_24k, real_f, got);
        audio_24k = s->ring_to_dstar_24k.out;
    }
    if (!n_24k)
        return;

    sbitx_dstar_rx_process(s->dstar_rx, audio_24k, (int) n_24k);
}


/* ─── RADAE: complex IQ ↔ real audio in the SSB passband ──────────
 *
 * The rig itself does the SSB modulation/demodulation. RADE V2's complex
 * signal is already in the passband (its carriers centre on 1500 Hz,
 * vendor/rade_c/src/rade_v2_ofdm.c), so on TX the audio is its real part,
 * as FreeDV sends it and as the sBitx's SSB modulator puts it on the air.
 * On RX a Hilbert filter makes the rig's real audio complex again
 * (analytic: the positive frequencies only). This used to shift the signal
 * by another 1500 Hz each way: on the air it sat around 3 kHz, half outside
 * the rig's filter, and only another Hamlib station could decode it.
 */

static void mix_iq_to_real(const float *iq_interleaved, int n_complex,
                           float *real_out)
{
    for (int n = 0; n < n_complex; n++)
        real_out[n] = iq_interleaved[2*n];
}

/* The Hilbert filter's taps: 2/(pi k) at odd k from the centre, 0 at even
 * k, under a Hamming window. */
static const float *radae_hilbert_taps(void)
{
    static float h[RADAE_HILBERT_TAPS];
    static bool ready;
    if (!ready) {
        const int mid = RADAE_HILBERT_TAPS / 2;
        for (int i = 0; i < RADAE_HILBERT_TAPS; i++) {
            const int k = i - mid;
            const double w = 0.54 - 0.46 * cos(2.0 * M_PI * i / (RADAE_HILBERT_TAPS - 1));
            h[i] = (k % 2) ? (float) (2.0 / (M_PI * k) * w) : 0.0f;
        }
        ready = true;
    }
    return h;
}

/* real -> analytic: I is the input delayed by the filter's half length,
 * Q its Hilbert transform. hist holds the previous call's last samples. */
static void demod_real_to_iq(const float *real_in, int n,
                             float *iq_interleaved, float hist[RADAE_HILBERT_TAPS])
{
    const float *h = radae_hilbert_taps();
    const int mid = RADAE_HILBERT_TAPS / 2;
    for (int i = 0; i < n; i++) {
        memmove(hist, hist + 1, (RADAE_HILBERT_TAPS - 1) * sizeof(float));
        hist[RADAE_HILBERT_TAPS - 1] = real_in[i];
        float q = 0.0f;
        for (int k = 0; k < RADAE_HILBERT_TAPS; k++)
            q += h[k] * hist[RADAE_HILBERT_TAPS - 1 - k];
        iq_interleaved[2*i]     = hist[RADAE_HILBERT_TAPS - 1 - mid];
        iq_interleaved[2*i + 1] = q;
    }
}

static void feed_radae_tx(hamlib_digi_state *s, uint32_t ring_rate, unsigned end)
{
    /* Pull a chunk of speech (browser mic) from tx_audio_ring. ~40 ms. */
    static int16_t pull_i16[4096];
    size_t want = ring_rate / 25;  /* 40 ms */
    if (want > sizeof(pull_i16)/sizeof(pull_i16[0])) want = sizeof(pull_i16)/sizeof(pull_i16[0]);
    size_t got_speech = ring_pop_i16(&s->radio_h->tx_audio_ring, pull_i16, want);
    if (!got_speech) {
        if (end && end == modem_audio_rade_tail() && radae_tx_finish(&s->radae_ctx))
            s->radae_tail = end;
        return;
    }

    /* int16 -> float */
    static float speech_f[4096];
    for (size_t i = 0; i < got_speech; i++)
        speech_f[i] = (float) pull_i16[i] / 32768.0f;

    /* Resample ring_rate -> 16 kHz. */
    if (s->ring_to_radae_speech.taps_len == 0 && ring_rate != RADAE_SPEECH_RATE)
        if (!resamp_init(&s->ring_to_radae_speech, ring_rate, RADAE_SPEECH_RATE))
            return;
    const float *speech_16k;
    size_t n_16k;
    if (ring_rate == RADAE_SPEECH_RATE) {
        speech_16k = speech_f;
        n_16k = got_speech;
    } else {
        n_16k = resamp_apply(&s->ring_to_radae_speech, speech_f, got_speech);
        speech_16k = s->ring_to_radae_speech.out;
    }
    if (!n_16k)
        return;

    radae_tx_write_speech(&s->radae_ctx, speech_16k, (int) n_16k);
}

/* Pump the encoder output even between mic packets and after the last
 * packet. Leave any excess IQ in the encoder rather than overwriting
 * the audio that the rig has yet to play. */
static void do_radae_tx(hamlib_digi_state *s, uint32_t ring_rate)
{
    unsigned end = modem_audio_rade_tail();
    if (s->radae_tail && radae_tx_drained(&s->radae_ctx)) {
        if (s->radae_tail == end) {
            modem_audio_rade_queued(end);
            return;
        }
        /* CAT may still report TX while the rig unkeys. Ignore any
         * loopback audio that arrives after the modem releases PTT. */
        if (!modem_audio_tx_active())
            return;
        /* The sender resumed while its previous end was draining. */
        radae_tx_stop(&s->radae_ctx);
        radae_tx_start(&s->radae_ctx);
        stream_resampler_reset(&s->ring_to_radae_speech.rs);
        stream_resampler_reset(&s->radae_modem_to_ring.rs);
        s->radae_tail = 0;
    }
    if (!s->radae_tail)
        feed_radae_tx(s, ring_rate, end);

    audio_ring_buffer *q = &s->radio_h->tx_radae_ring;
    pthread_mutex_lock(&q->mutex);
    size_t room = q->capacity - q->count;
    pthread_mutex_unlock(&q->mutex);
    size_t limit = room * RADAE_MODEM_RATE / ring_rate;
    static float iq_buf[4096];
    if (limit > sizeof iq_buf / sizeof iq_buf[0] / 2)
        limit = sizeof iq_buf / sizeof iq_buf[0] / 2;
    int n_complex = radae_tx_read_modem_iq(&s->radae_ctx, iq_buf, (int)limit);
    if (n_complex <= 0)
        return;

    /* IQ at 8 kHz -> real audio at 8 kHz, in the passband as it is. */
    static float real_8k[4096];
    if (n_complex > (int)(sizeof(real_8k)/sizeof(real_8k[0])))
        n_complex = (int)(sizeof(real_8k)/sizeof(real_8k[0]));
    mix_iq_to_real(iq_buf, n_complex, real_8k);

    /* Resample 8 kHz -> ring rate and push to tx_radae_ring. */
    if (s->radae_modem_to_ring.taps_len == 0 && ring_rate != RADAE_MODEM_RATE)
        if (!resamp_init(&s->radae_modem_to_ring, RADAE_MODEM_RATE, ring_rate))
            return;
    const float *ring_audio;
    size_t n_ring;
    if (ring_rate == RADAE_MODEM_RATE) {
        ring_audio = real_8k;
        n_ring = (size_t) n_complex;
    } else {
        n_ring = resamp_apply(&s->radae_modem_to_ring, real_8k, (size_t) n_complex);
        ring_audio = s->radae_modem_to_ring.out;
    }
    ring_push_f_gain(&s->radio_h->tx_radae_ring, ring_audio, n_ring,
                     s->radio_h->digi_tx_gain, s->radio_h, s->tx_generation);
}

static void do_radae_rx(hamlib_digi_state *s, uint32_t ring_rate)
{
    /* Pull a chunk of rig audio (post-SSB-demod) from rx_audio_ring. */
    static int16_t pull_i16[4096];
    size_t want = ring_rate / 25;  /* 40 ms */
    if (want > sizeof(pull_i16)/sizeof(pull_i16[0])) want = sizeof(pull_i16)/sizeof(pull_i16[0]);
    size_t got = ring_pop_i16(&s->radio_h->rx_digi_ring, pull_i16, want);
    if (!got)
        return;

    static float real_f[4096];
    for (size_t i = 0; i < got; i++)
        real_f[i] = (float) pull_i16[i] / 32768.0f;

    /* Resample ring_rate -> 8 kHz so the freq-shift / RADAE rate matches. */
    if (s->ring_to_radae_modem.taps_len == 0 && ring_rate != RADAE_MODEM_RATE)
        if (!resamp_init(&s->ring_to_radae_modem, ring_rate, RADAE_MODEM_RATE))
            return;
    const float *real_8k;
    size_t n_8k;
    if (ring_rate == RADAE_MODEM_RATE) {
        real_8k = real_f;
        n_8k = got;
    } else {
        n_8k = resamp_apply(&s->ring_to_radae_modem, real_f, got);
        real_8k = s->ring_to_radae_modem.out;
    }
    if (!n_8k)
        return;

    /* Real -> complex (analytic) at 8 kHz: RADE V2 centred on 1500 Hz. */
    static float iq_buf[8192];
    if (n_8k * 2 > sizeof(iq_buf)/sizeof(iq_buf[0]))
        n_8k = (sizeof(iq_buf)/sizeof(iq_buf[0])) / 2;
    demod_real_to_iq(real_8k, (int) n_8k, iq_buf, s->radae_rx_hist);

    radae_rx_write_modem_iq(&s->radae_ctx, iq_buf, (int) n_8k);

    /* Read decoded speech (16 kHz float), as much as the time that came in:
     * the start of an over arrives at once, and would overrun the ring. */
    static float speech_16k[8192];
    size_t speech_want = n_8k * RADAE_SPEECH_RATE / RADAE_MODEM_RATE;
    if (speech_want > sizeof(speech_16k)/sizeof(speech_16k[0]))
        speech_want = sizeof(speech_16k)/sizeof(speech_16k[0]);
    int n_speech = radae_rx_read_speech(&s->radae_ctx, speech_16k, (int) speech_want);
    if (n_speech <= 0)
        return;

    /* Resample 16 kHz -> ring rate and push to rx_radae_ring. */
    if (s->radae_speech_to_ring.taps_len == 0 && ring_rate != RADAE_SPEECH_RATE)
        if (!resamp_init(&s->radae_speech_to_ring, RADAE_SPEECH_RATE, ring_rate))
            return;
    const float *ring_audio;
    size_t n_ring;
    if (ring_rate == RADAE_SPEECH_RATE) {
        ring_audio = speech_16k;
        n_ring = (size_t) n_speech;
    } else {
        n_ring = resamp_apply(&s->radae_speech_to_ring, speech_16k, (size_t) n_speech);
        ring_audio = s->radae_speech_to_ring.out;
    }
    ring_push_f(&s->radio_h->rx_radae_ring, ring_audio, n_ring);
}

/* ─── thread loop ────────────────────────────────────────────── */

static void *hamlib_digi_thread(void *radio_h_v)
{
    radio *radio_h = (radio *) radio_h_v;
    hamlib_digi_state *s = &g_state;
    s->radio_h = radio_h;

    while (!shutdown_) {
        if (!radio_h->media_rings_ready) {
            usleep(5000);
            continue;
        }
        uint32_t generation = radio_h->tx_generation;
        if (generation != s->tx_generation) {
            /* The next key may already have arrived. Forget partial frames,
             * resampler history and any queued GMSK from the previous over. */
            if (s->radae_tx_running) {
                s->radae_tail = 0;
                radae_tx_stop(&s->radae_ctx);
                s->radae_tx_running = false;
            }
            if (s->dstar_tx)
                sbitx_dstar_tx_reset(s->dstar_tx);
            s->dstar_tx_keyed = false;
            s->dstar_mic8k_n = 0;
            stream_resampler_reset(&s->ring_to_dstar_8k.rs);
            stream_resampler_reset(&s->dstar_24k_to_ring.rs);
            stream_resampler_reset(&s->ring_to_radae_speech.rs);
            stream_resampler_reset(&s->radae_modem_to_ring.rs);
            s->tx_generation = generation;
        }
        uint32_t profile = radio_h->profile_active_idx;
        uint16_t mode = radio_h->profiles[profile].mode;
        uint32_t freq_hz = radio_h->profiles[profile].freq;
        bool in_tx = (radio_h->txrx_state == IN_TX);
        if (generation != radio_h->tx_generation)
            continue;
        uint32_t ring_rate = radio_h->audio_sample_rate ?
                             radio_h->audio_sample_rate : 48000;

        bool digital_voice = radio_h->profiles[profile].digital_voice;

        /* RADAE digital-voice path. Runs in parallel with whatever rig
         * mode is selected — typically the operator parks the rig on a
         * USB voice frequency and toggles digital_voice on. */
        if (digital_voice) {
            if (!s->radae_inited) {
                if (radae_init(&s->radae_ctx, radio_h)) {
                    s->radae_inited = true;
                    radae_rx_start(&s->radae_ctx);
                    s->radae_rx_running = true;
                    HLOGI(LOG_C, "RADAE up");
                } else {
                    HLOGE(LOG_C, "radae_init failed; "
                                    "digital_voice disabled");
                    /* avoid retry spam */
                    usleep(500000);
                    continue;
                }
            }
            if (in_tx && !s->radae_tx_running) {
                radae_tx_start(&s->radae_ctx);
                s->radae_tx_running = true;
            }
            if (!in_tx && s->radae_tx_running) {
                s->radae_tail = 0;
                radae_tx_stop(&s->radae_ctx);
                s->radae_tx_running = false;
            }

            if (in_tx)
                do_radae_tx(s, ring_rate);
            else
                do_radae_rx(s, ring_rate);

            usleep(5000);
            continue;
        }

        if (mode != MODE_FT8 && mode != MODE_JS8 && mode != MODE_CW && mode != MODE_RTTY &&
            mode != MODE_DSTAR) {
            /* Left the digital modes while still auto-keyed (e.g. profile
             * switched mid-TX): drop PTT so we never stick in transmit. */
            if (s->digi_auto_tx) {
                radio_backend_set_txrx_state(radio_h, IN_RX);
                s->digi_auto_tx = false;
                s->digi_drain_ticks = 0;
            }
            tx_drop(s);
            usleep(50000);
            continue;
        }

        /* Lazy per-mode init, once: the CW and RTTY inits also forget the
         * skimmers' channels. */
        if (mode == MODE_CW && !s->cw_inited) {
            sbitx_cw_init(radio_h->cw_wpm, radio_h->cw_pitch);
            s->cw_inited = true;
        }
        if (mode == MODE_FT8 && !s->ft8_inited) {
            sbitx_ft8_init();
            s->ft8_inited = true;
        }
        if (mode == MODE_RTTY && !s->rtty_inited) {
            sbitx_rtty_init(radio_h->rtty_baud, radio_h->rtty_mark, radio_h->rtty_shift);
            s->rtty_inited = true;
        }
        if (mode == MODE_DSTAR)
            dstar_hamlib_init(s);

        /* Auto-PTT: text queued while receiving -> key PTT, then let the next
         * iteration transmit (the brief sleep lets PTT engage before audio). A
         * manual operator PTT also transmits the queue and is left alone
         * (digi_auto_tx stays false, so it is never auto-unkeyed). */
        if (!in_tx && !s->digi_auto_tx &&
            digi_tx_queue_pending(&radio_h->digi_tx) &&
            !radio_h->swr_protection_enabled &&
            (mode != MODE_JS8 ||   /* JS8: only just before the next slot */
             js8_tx_next_start(js8_tx_submode(radio_h->js8_submodes), digi_log_now()) -
             digi_log_now() <= JS8_PTT_LEAD_S)) {
            radio_backend_set_txrx_state(radio_h, IN_TX);
            s->digi_auto_tx = true;
            s->digi_tx_start = time(NULL);
            s->digi_drain_ticks = 0;
            usleep(30000);
            continue;
        }

        if (in_tx) {
            switch (mode) {
            case MODE_CW:
                do_cw_tx(s, ring_rate, freq_hz, radio_h->cw_wpm, radio_h->cw_pitch);
                break;
            case MODE_FT8:
                do_ft8_tx(s, ring_rate, freq_hz);
                break;
            case MODE_JS8:
                do_js8_tx(s, ring_rate, freq_hz);
                break;
            case MODE_RTTY:
                do_rtty_tx(s, ring_rate, freq_hz,
                           radio_h->rtty_baud, radio_h->rtty_mark, radio_h->rtty_shift);
                break;
            case MODE_DSTAR:
                do_dstar_tx(s, ring_rate);
                break;
            }
            tx_pend_feed(s);
            /* Let the playback thread drain before topping up again. */
            usleep(20000);

            /* Auto-unkey our own PTT once the queue is empty and the TX ring
             * has fully drained (held a few ticks so the codec's buffered tail
             * flushes). DIGI_TX_MAX_SECS is a hard backstop against a stall. */
            if (s->digi_auto_tx) {
                pthread_mutex_lock(&radio_h->tx_audio_ring.mutex);
                size_t txfill = radio_h->tx_audio_ring.count;
                pthread_mutex_unlock(&radio_h->tx_audio_ring.mutex);

                if (digi_tx_queue_pending(&radio_h->digi_tx) || txfill > 0 || tx_pend_busy(s))
                    s->digi_drain_ticks = 0;
                else
                    s->digi_drain_ticks++;

                bool timed_out = (time(NULL) - s->digi_tx_start) > DIGI_TX_MAX_SECS;
                if (s->digi_drain_ticks >= 8 || timed_out) {
                    if (s->dstar_tx_keyed) {
                        sbitx_dstar_tx_eot(s->dstar_tx);
                        s->dstar_tx_keyed = false;
                        usleep(50000);
                    }
                    radio_backend_set_txrx_state(radio_h, IN_RX);
                    s->digi_auto_tx = false;
                    s->digi_drain_ticks = 0;
                    if (timed_out) {   /* flush a stuck queue so we don't re-key */
                        tx_drop(s);
                        char junk[DIGI_TX_MSG_MAX];
                        while (digi_tx_queue_pop(&radio_h->digi_tx, junk, sizeof(junk))) {}
                    }
                }
            }
        } else {
            /* Unkeyed mid-message (by hand, or the timeout): drop the rest
             * rather than start the next transmission with it. */
            tx_drop(s);
            switch (mode) {
            case MODE_CW:
                do_cw_rx(s, ring_rate, freq_hz);
                break;
            case MODE_FT8:
                do_ft8_rx(s, ring_rate, freq_hz);
                break;
            case MODE_JS8:
                do_js8_rx(s, ring_rate, freq_hz);
                break;
            case MODE_RTTY:
                do_rtty_rx(s, ring_rate, freq_hz, radio_h->rtty_baud, radio_h->rtty_shift);
                break;
            case MODE_DSTAR:
                do_dstar_rx(s, ring_rate);
                break;
            }
            usleep(5000);
        }
    }

    /* Cleanup */
    free(s->tx_pend);
    s->tx_pend = NULL;
    s->tx_pend_len = s->tx_pend_pos = s->tx_pend_cap = 0;
    resamp_free(&s->cw_to_ring);
    resamp_free(&s->rtty_to_ring);
    resamp_free(&s->ft8_to_ring);
    resamp_free(&s->js8_to_ring);
    resamp_free(&s->ring_to_12k);
    resamp_free(&s->ring_to_radae_speech);
    resamp_free(&s->radae_modem_to_ring);
    resamp_free(&s->ring_to_radae_modem);
    resamp_free(&s->radae_speech_to_ring);
    resamp_free(&s->ring_to_dstar_8k);
    resamp_free(&s->dstar_24k_to_ring);
    resamp_free(&s->ring_to_dstar_24k);
    resamp_free(&s->dstar_8k_to_ring);
    free(s->ft8_rx_buf);
    if (s->cw_inited) sbitx_cw_shutdown();
    if (s->ft8_inited) sbitx_ft8_shutdown();
    if (s->rtty_inited) sbitx_rtty_shutdown();
    if (s->dstar_inited) {
        if (s->dstar_rx) sbitx_dstar_rx_free(s->dstar_rx);
        if (s->dstar_tx) sbitx_dstar_tx_free(s->dstar_tx);
        mbe_ambe2400EncoderFree(s->dstar_tx_enc);
    }
    if (s->radae_inited) {
        if (s->radae_tx_running) radae_tx_stop(&s->radae_ctx);
        if (s->radae_rx_running) radae_rx_stop(&s->radae_ctx);
        radae_shutdown(&s->radae_ctx);
    }
    memset(s, 0, sizeof(*s));

    return NULL;
}

bool hamlib_digi_start(radio *radio_h)
{
    if (!radio_h || g_state.started)
        return false;
    memset(&g_state, 0, sizeof(g_state));
    if (pthread_create(&g_state.tid, NULL, hamlib_digi_thread, radio_h) != 0) {
        HLOGE(LOG_C, "cannot spawn thread");
        return false;
    }
    g_state.started = true;
    HLOGI(LOG_C, "pump up");
    return true;
}

void hamlib_digi_stop(radio *radio_h)
{
    (void) radio_h;
    if (!g_state.started)
        return;
    pthread_join(g_state.tid, NULL);
    g_state.started = false;
}
