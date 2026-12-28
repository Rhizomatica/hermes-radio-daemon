/* hermes-radio-daemon - generic audio bridge implementation.
 *
 * Uses csdr's rational_resampler_ff (polyphase windowed-sinc taps via
 * rational_resampler_get_lowpass_f + firdes_filter_len). Same call pattern
 * as the existing 48->96 kHz loopback in dsp/sbitx_dsp.c:772-787.
 *
 * Copyright (C) 2024-2026 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_bridge.h"
#include "radio_media.h"
#include "radiod_log.h"

#define LOG_C "bridge"
#include "sbitx/sbitx_core.h"   /* sbitx_bridge_push_rx / sbitx_bridge_pop_tx */

static unsigned gcd_u32(unsigned a, unsigned b)
{
    while (b) { unsigned t = b; b = a % b; a = t; }
    return a ? a : 1;
}

static void i16_to_f(const int16_t *in, float *out, size_t n)
{
    for (size_t i = 0; i < n; i++)
        out[i] = (float) in[i] * (1.0f / 32768.0f);
}

static void f_to_i16(const float *in, int16_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        float v = in[i] * 32768.0f;
        if (v >  32767.0f) v =  32767.0f;
        if (v < -32768.0f) v = -32768.0f;
        out[i] = (int16_t) v;
    }
}

static bool grow_pull(audio_bridge *b, size_t needed)
{
    if (needed > b->pull_cap) {
        int16_t *p = realloc(b->pull_i16, needed * sizeof(int16_t));
        if (!p) return false;
        b->pull_i16 = p;
        b->pull_cap = needed;
    }
    return true;
}

static bool grow_scratch(audio_bridge *b, size_t needed_in, size_t needed_out)
{
    if (needed_in > b->scratch_cap_in) {
        float *p = realloc(b->scratch_f_in, needed_in * sizeof(float));
        if (!p) return false;
        b->scratch_f_in = p;
        b->scratch_cap_in = needed_in;
    }
    if (needed_out > b->scratch_cap_out) {
        float   *po = realloc(b->scratch_f_out, needed_out * sizeof(float));
        if (!po) return false;
        b->scratch_f_out = po;
        int16_t *pi = realloc(b->scratch_i16, needed_out * sizeof(int16_t));
        if (!pi) return false;
        b->scratch_i16   = pi;
        b->scratch_cap_out = needed_out;
    }
    return true;
}

static bool build_taps(float **out_taps, int *out_len, int interp, int decim)
{
    float transition_bw = 0.05f;
    int taps_len = firdes_filter_len(transition_bw);
    float *taps = malloc(taps_len * sizeof(float));
    if (!taps)
        return false;
    rational_resampler_get_lowpass_f(taps, taps_len, interp, decim, WINDOW_BLACKMAN);
    *out_taps = taps;
    *out_len  = taps_len;
    return true;
}

bool audio_bridge_init(audio_bridge *b, uint32_t native_rate, uint32_t dsp_rate)
{
    if (!b || !native_rate || !dsp_rate)
        return false;

    memset(b, 0, sizeof(*b));
    b->native_rate = native_rate;
    b->dsp_rate    = dsp_rate;

    if (native_rate == dsp_rate)
        return true;

    unsigned g = gcd_u32(native_rate, dsp_rate);
    b->interp_up   = (int)(dsp_rate    / g);
    b->decim_up    = (int)(native_rate / g);
    b->interp_down = (int)(native_rate / g);
    b->decim_down  = (int)(dsp_rate    / g);

    /* Refuse pathological rate pairs (huge gcd-reduced factors blow up taps
     * and CPU). For our practical 48k/96k pair this is 2/1, well below. */
    if (b->interp_up > 256 || b->decim_up > 256) {
        HLOGW(LOG_C, "rate pair %u<->%u reduces to %d/%d — too "
                "large, falling back to pass-through (no resample)",
                native_rate, dsp_rate, b->interp_up, b->decim_up);
        b->native_rate = b->dsp_rate;
        return true;
    }

    if (!build_taps(&b->taps_up,   &b->taps_up_len,   b->interp_up,   b->decim_up) ||
        !build_taps(&b->taps_down, &b->taps_down_len, b->interp_down, b->decim_down)) {
        HLOGE(LOG_C, "tap allocation failed");
        free(b->taps_up);   b->taps_up   = NULL;
        free(b->taps_down); b->taps_down = NULL;
        return false;
    }
    return true;
}

bool audio_bridge_init_for_radio(audio_bridge *b, uint32_t native_rate, const radio *r)
{
    uint32_t rate = r->audio_sample_rate;
    return audio_bridge_init(b, native_rate, rate ? rate : 48000);
}

void audio_bridge_shutdown(audio_bridge *b)
{
    if (!b) return;
    free(b->taps_up);
    free(b->taps_down);
    free(b->scratch_f_in);
    free(b->scratch_f_out);
    free(b->scratch_i16);
    free(b->pull_i16);
    free(b->pend_up);
    free(b->pend_down);
    rx_denoise_free(&b->nr);
    memset(b, 0, sizeof(*b));
}

/* One rational resampling step. csdr's rational_resampler_ff consumes only
 * state->input_processed of its input (it needs the filter's look-ahead), so
 * the unconsumed tail is kept in *pend and leads the next call. Dropping it,
 * as this code used to, lost samples on every block (16% at 48k -> 8k) and
 * left a discontinuity at each block boundary: the output no longer
 * resembled the input at all. Writes int16 into scratch_i16; returns count. */
static size_t resample_step(audio_bridge *b, const int16_t *samples, size_t n_in,
                            int interp, int decim, float *taps, int taps_len,
                            rational_resampler_ff_t *state,
                            float **pend, size_t *pend_len, size_t *pend_cap)
{
    size_t n_all = *pend_len + n_in;
    size_t n_out_cap = (size_t)((double) n_all * (double) interp / (double) decim) + 32;
    if (!grow_scratch(b, n_all, n_out_cap))
        return 0;

    if (*pend_len)
        memcpy(b->scratch_f_in, *pend, *pend_len * sizeof(float));
    i16_to_f(samples, b->scratch_f_in + *pend_len, n_in);

    *state = rational_resampler_ff(b->scratch_f_in, b->scratch_f_out, (int) n_all,
                                   interp, decim, taps, taps_len, state->last_taps_delay);

    size_t used = state->input_processed > 0 ? (size_t) state->input_processed : 0;
    if (used > n_all)
        used = n_all;
    size_t left = n_all - used;
    if (left > *pend_cap) {
        float *p = realloc(*pend, left * sizeof(float));
        if (!p) {
            *pend_len = 0;
            return 0;
        }
        *pend = p;
        *pend_cap = left;
    }
    memmove(*pend, b->scratch_f_in + used, left * sizeof(float));
    *pend_len = left;

    int n_out = state->output_size;
    if (n_out <= 0)
        return 0;
    f_to_i16(b->scratch_f_out, b->scratch_i16, (size_t) n_out);
    return (size_t) n_out;
}

/* native_rate -> dsp_rate */
static size_t resample_up(audio_bridge *b, const int16_t *samples, size_t n_in)
{
    return resample_step(b, samples, n_in, b->interp_up, b->decim_up,
                         b->taps_up, b->taps_up_len, &b->state_up,
                         &b->pend_up, &b->pend_up_len, &b->pend_up_cap);
}

/* dsp_rate -> native_rate */
static size_t resample_down(audio_bridge *b, const int16_t *samples, size_t n_in)
{
    return resample_step(b, samples, n_in, b->interp_down, b->decim_down,
                         b->taps_down, b->taps_down_len, &b->state_down,
                         &b->pend_down, &b->pend_down_len, &b->pend_down_cap);
}

/* Whether the listening audio is noise-reduced: a Hamlib rig's, when the
 * active profile is (radio_profile_denoised). */
static bool rx_denoise_wanted(radio *radio_h)
{
    if (radio_h->backend_kind != RADIO_BACKEND_HAMLIB)
        return false;               /* the sBitx denoises in its own DSP */
    uint32_t p = radio_h->profile_active_idx;
    return p < MAX_RADIO_PROFILES && radio_profile_denoised(&radio_h->profiles[p]);
}

static void push_rx(audio_bridge *b, radio *radio_h, const int16_t *samples, size_t n)
{
    const int16_t *listen = samples;
    if (rx_denoise_wanted(radio_h))
        listen = rx_denoise_run(&b->nr, b->dsp_rate, radio_h->rx_nr_reduction_db,
                                radio_h->rx_nr_strength, samples, n);
    else if (b->nr.sb)
        rx_denoise_reset(&b->nr);   /* off: when it is back, it learns afresh */
    sbitx_bridge_push_rx_split(radio_h, listen, samples, n);
    radio_media_tap_rx_audio(radio_h, samples, n);
}

void audio_bridge_push_rx_native(audio_bridge *b, radio *radio_h,
                                 const int16_t *samples, size_t n_native)
{
    if (!b || !radio_h || !samples || !n_native)
        return;

    if (b->native_rate == b->dsp_rate) {
        push_rx(b, radio_h, samples, n_native);
        return;
    }

    size_t n_out = resample_up(b, samples, n_native);
    if (!n_out)
        return;
    push_rx(b, radio_h, b->scratch_i16, n_out);
}

size_t audio_bridge_pop_tx_native(audio_bridge *b, radio *radio_h,
                                  int16_t *out, size_t n_native)
{
    if (!b || !radio_h || !out || !n_native)
        return 0;

    if (b->native_rate == b->dsp_rate) {
        size_t got = sbitx_bridge_pop_tx(radio_h, out, n_native);
        if (got > 0)
            radio_media_tap_tx_audio(radio_h, out, got);
        return got;
    }

    /* Pull exactly n_native * dsp/native samples from the ring so the resampler
     * produces ~n_native output. The old "+16" margin over-pulled: it drained
     * the 8 kHz ring faster than mercury fills it AND the surplus resampled
     * output was capped+discarded below, chopping ~17% out of every period —
     * which shredded the modem signal (TX finished early, far end couldn't
     * decode). Exact ratio keeps drain == fill and plays the whole frame. */
    size_t n_in_want = (size_t)((double) n_native *
                                (double) b->decim_down /
                                (double) b->interp_down);
    if (n_in_want == 0)
        n_in_want = 1;

    /* The pull has its own buffer: resample_down may reallocate scratch_i16
     * (its output) before it has read its input. */
    if (!grow_pull(b, n_in_want))
        return 0;

    size_t got_in = sbitx_bridge_pop_tx(radio_h, b->pull_i16, n_in_want);
    if (got_in == 0)
        return 0;

    /* Recording and the FFT advertise the ring clock, not the DAC clock. */
    radio_media_tap_tx_audio(radio_h, b->pull_i16, got_in);
    size_t n_out = resample_down(b, b->pull_i16, got_in);
    if (n_out > n_native)
        n_out = n_native;
    if (n_out)
        memcpy(out, b->scratch_i16, n_out * sizeof(int16_t));

    return n_out;
}

size_t audio_bridge_pop_tx_speech(audio_bridge *b, radio *radio_h,
                                  int16_t *out, size_t n_native)
{
    if (!out || !n_native)
        return 0;
    size_t got = audio_bridge_pop_tx_native(b, radio_h, out, n_native);
    if (!got && !radio_h->tx_web_audio)
        return 0;
    memset(out + got, 0, (n_native - got) * sizeof(*out));
    return n_native;
}

void audio_bridge_reset_tx(audio_bridge *b)
{
    b->state_down = (rational_resampler_ff_t) { 0 };
    b->pend_down_len = 0;
    b->dv_pos = b->dv_end = 0;
}

size_t audio_bridge_pop_dv_native(audio_bridge *b, radio *r, audio_ring_buffer *q,
                                  media_tx_reserve *reserve, uint32_t generation,
                                  int16_t *out, size_t frames)
{
    size_t done = 0;
    const bool convert = b->native_rate != b->dsp_rate;
    while (done < frames) {
        /* Do not discard a fraction of a period at non-integer ratios. */
        if (b->dv_pos < b->dv_end) {
            size_t n = b->dv_end - b->dv_pos;
            if (n > frames - done)
                n = frames - done;
            memcpy(out + done, b->scratch_i16 + b->dv_pos, n * sizeof(*out));
            done += n;
            b->dv_pos += n;
            continue;
        }
        size_t need = ((uint64_t)(frames - done) * b->dsp_rate + b->native_rate - 1)
                      / b->native_rate;
        if (convert && !grow_pull(b, need))
            break;
        int16_t *in = convert ? b->pull_i16 : out + done;
        pthread_mutex_lock(&q->mutex);
        if (r->tx_generation != generation || r->txrx_state != IN_TX) {
            pthread_mutex_unlock(&q->mutex);
            return 0;
        }
        size_t n = media_tx_reserve_take(reserve, true, q->count, need, b->dsp_rate);
        for (size_t i = 0; i < n; ++i) {
            in[i] = q->samples[q->read_pos];
            q->read_pos = (q->read_pos + 1) % q->capacity;
        }
        q->count -= n;
        pthread_mutex_unlock(&q->mutex);
        if (!n)
            break;
        /* Recording and the spectrum are at the ring rate. */
        radio_media_tap_tx_audio(r, in, n);
        if (!convert)
            return n;
        b->dv_pos = 0;
        b->dv_end = resample_down(b, in, n);
        /* The first block can be short by the filter look-ahead. Pull
         * enough to finish the period before inserting any silence. */
    }
    return done;
}

/* Reverse-direction helpers for the headset. Internal helpers operate on
 * the rings directly (the sbitx_bridge_* helpers only target the canonical
 * rx/tx; here we want rx as a source and tx as a sink). */
static size_t pop_ring_to_buf(audio_ring_buffer *ring,
                              int16_t *out, size_t n_want)
{
    if (!ring || !ring->samples || !ring->capacity || !out || !n_want)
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

size_t audio_bridge_pop_rx_native(audio_bridge *b, radio *radio_h,
                                  int16_t *out, size_t n_native)
{
    if (!b || !radio_h || !out || !n_native)
        return 0;

    if (b->native_rate == b->dsp_rate)
        return pop_ring_to_buf(&radio_h->rx_audio_ring, out, n_native);

    size_t n_in_want = (size_t)((double) n_native *
                                (double) b->decim_down /
                                (double) b->interp_down) + 16;
    if (!grow_pull(b, n_in_want))
        return 0;

    size_t got_in = pop_ring_to_buf(&radio_h->rx_audio_ring,
                                    b->pull_i16, n_in_want);
    if (!got_in)
        return 0;

    size_t n_out = resample_down(b, b->pull_i16, got_in);
    if (n_out > n_native)
        n_out = n_native;
    if (n_out)
        memcpy(out, b->scratch_i16, n_out * sizeof(int16_t));
    return n_out;
}

void audio_bridge_push_tx_native(audio_bridge *b, radio *radio_h,
                                 const int16_t *samples, size_t n_native)
{
    if (!b || !radio_h || !samples || !n_native)
        return;

    /* Full-duplex Hamlib rigs may use VOX. Only gate the paths that
     * stop consuming microphone samples in receive. */
    const radio *keyed = (radio_h->backend_kind == RADIO_BACKEND_HFSIGNALS ||
                          radio_h->audio_half_duplex) ? radio_h : NULL;
    if (b->native_rate == b->dsp_rate) {
        media_ring_push(&radio_h->tx_audio_ring, samples, n_native, keyed);
        return;
    }

    if (keyed && keyed->txrx_state != IN_TX) {
        b->state_up = (rational_resampler_ff_t) { 0 };
        b->pend_up_len = 0;
        return;
    }
    size_t n_out = resample_up(b, samples, n_native);
    media_ring_push(&radio_h->tx_audio_ring, b->scratch_i16, n_out, keyed);
}
