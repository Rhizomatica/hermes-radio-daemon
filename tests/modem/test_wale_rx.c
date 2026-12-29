/* Unit tests for modem/wale_rx.c: the WALE receiver against the transmit
 * chain (wale_tx.c), through the decoder alone and through audio, with
 * noise and the HF channel of utils/hf_channel.c.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <complex.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "hf_channel.h"
#include "unity.h"
#include "wale_pdu.h"
#include "wale_rx.h"
#include "wale_tables.h"
#include "wale_tx.h"

void setUp(void) {}
void tearDown(void) {}

#define SEED            12345u
#define MAX_EVENTS      32
/* coded bits flipped in the hard-decision test: the code (free distance
 * 12 at rate 1/2, K = 9) corrects these spread by the interleaver */
#define FLIPS           8
/* the audio: 48 kHz from wale_modulate to the receiver's 9600 Hz */
#define DECIMATE        (WALE_TX_RATE / WALE_RX_RATE)
#define LP_TAPS         121
#define LP_HZ           3700.0
/* the noise for an SNR in 3 kHz, against the 4.8 kHz a real signal at
 * 9600 Hz spreads it over */
#define SNR_BW_HZ       3000.0
/* SNRs comfortably above where each waveform starts failing (simulation:
 * Deep 50 % at -10 dB AWGN, Fast 100 % at 0 dB), so the tests are steady */
#define DEEP_SNR_DB     (-4.0)
#define FAST_SNR_DB     4.0
#define POOR_DEEP_SNR_DB 6.0
#define POOR_FAST_SNR_DB 12.0
/* The weak Fast test: at this SNR the equaliser decodes nearly all of these
 * (simulation: 97 %), but under half if it trusts every tap alike. */
#define WEAK_FAST_SNR_DB (-2.0)
#define WEAK_FAST_SENT  40
#define WEAK_FAST_MIN   32
/* The weak paths test: the signal again, delayed by 0.73 and 1.46 ms, at -6
 * and -9 dB, as a radio's filters leave it. Dropping the weak taps, or
 * trusting every tap alike, decodes too few. */
#define WEAK_PATHS_SNR_DB (-2.0)
#define WEAK_PATH1_DELAY 7      /* 9600 Hz samples */
#define WEAK_PATH1_GAIN 0.5
#define WEAK_PATH2_DELAY 14
#define WEAK_PATH2_GAIN 0.35
#define WEAK_PATHS_SENT 40
#define WEAK_PATHS_MIN  35
/* The noisy preamble test: this much more noise over a Fast preamble than
 * over the data after it. Not every such call is detected, but those that
 * are must decode. */
#define BURST_SNR_DB    5.0
#define BURST_DB        12.0
#define BURST_SENT      40
#define BURST_FOUND_MIN 10
#define GAP_S           0.3
#define OFFSET_HZ       40.0
#define NOISE_S         20
/* the retune test: a call's capture probe of this many blocks (0.8 s, a
 * scan dwell's worth), the receiver tuned to it this far in */
#define LONG_PROBE_BLOCKS 20
/* The path handover: two paths 2 ms apart (the poor channel's spread, in
 * 9600 Hz samples); the later one alone through the preamble, the earlier
 * one alone from 30 % into the transmission to 50 %; at this SNR. */
#define HANDOVER_DELAY  19
#define HANDOVER_FROM   0.3
#define HANDOVER_TO     0.5
#define HANDOVER_SNR_DB 20.0
/* and the same after the preamble, at a lower SNR */
#define LATE_HANDOVER_FROM   0.5
#define LATE_HANDOVER_TO     0.75
#define LATE_HANDOVER_SNR_DB 8.0
#define RETUNE_S        0.5
/* the damaged-header tests: an SNR where a whole header decodes every time */
#define HEADER_SNR_DB   10.0
/* The partial-preamble tests: the receiver back this many symbols into a
 * Deep preamble (among its 288 before the shared part), and before that a
 * T/R transient this far over the signal, this long. */
#define CUT_SYMS        200
#define TRANSIENT_DB    20.0
#define TRANSIENT_S     0.05

typedef struct {
    wale_rx_event ev[MAX_EVENTS];
    int n, probes;
    uint64_t probe_at;      /* the last probe's start */
} events;

static void on_event(const wale_rx_event *ev, void *user)
{
    events *e = user;
    if (ev->kind == WALE_RX_PROBE)
    {
        e->probes++;
        e->probe_at = ev->sample;
        return;
    }
    if (e->n < MAX_EVENTS)
        e->ev[e->n++] = *ev;
}

/* Random PDUs carry a reserved protocol (Table G-XI): neither link setup
 * nor a message, whose M bit or countdown would say where a transmission
 * ends, so the receiver reads on until a CRC fails. */
#define TEST_PROTO       7
#define PROTO_LOW_MASK   0x1Fu

static void test_pdu(uint8_t pdu[WALE_PDU_OCTETS])
{
    for (int k = 0; k < WALE_PDU_CRC_OCTET; k++)
        pdu[k] = (uint8_t) rand();
    pdu[0] = (uint8_t) (TEST_PROTO << WALE_PDU_PROTO_SHIFT | (pdu[0] & PROTO_LOW_MASK));
    wale_crc_fill(pdu);
}

/* ── The decoder alone ─────────────────────────────────────────────── */

static void test_decode_clean(void)
{
    srand(SEED);
    for (int t = 0; t < 20; t++)
    {
        uint8_t pdu[WALE_PDU_OCTETS], il[WALE_CODED_BITS], out[WALE_PDU_OCTETS];
        float soft[WALE_CODED_BITS];
        test_pdu(pdu);
        wale_pdu_to_interleaved(pdu, il);
        for (int i = 0; i < WALE_CODED_BITS; i++)
            soft[i] = il[i] ? 1.0f : -1.0f;
        TEST_ASSERT_TRUE(wale_decode_soft(soft, out));
        TEST_ASSERT_EQUAL_UINT8_ARRAY(pdu, out, WALE_PDU_OCTETS);
    }
}

static void test_decode_hard_errors(void)
{
    srand(SEED + 1);
    for (int t = 0; t < 20; t++)
    {
        uint8_t pdu[WALE_PDU_OCTETS], il[WALE_CODED_BITS], out[WALE_PDU_OCTETS];
        float soft[WALE_CODED_BITS];
        test_pdu(pdu);
        wale_pdu_to_interleaved(pdu, il);
        for (int i = 0; i < WALE_CODED_BITS; i++)
            soft[i] = il[i] ? 1.0f : -1.0f;
        /* spread over the transmission, as a fade would hit them */
        for (int f = 0; f < FLIPS; f++)
            soft[f * (WALE_CODED_BITS / FLIPS) + t % (WALE_CODED_BITS / FLIPS)] *= -1.0f;
        TEST_ASSERT_TRUE(wale_decode_soft(soft, out));
        TEST_ASSERT_EQUAL_UINT8_ARRAY(pdu, out, WALE_PDU_OCTETS);
    }
}

static void test_decode_rejects_damage(void)
{
    /* every bit wrong: the CRC must say so */
    uint8_t pdu[WALE_PDU_OCTETS], il[WALE_CODED_BITS], out[WALE_PDU_OCTETS];
    float soft[WALE_CODED_BITS];
    srand(SEED + 2);
    test_pdu(pdu);
    wale_pdu_to_interleaved(pdu, il);
    for (int i = 0; i < WALE_CODED_BITS; i++)
        soft[i] = (i % 3) ? 1.0f : -1.0f;
    TEST_ASSERT_FALSE(wale_decode_soft(soft, out));
}

/* ── Through audio ─────────────────────────────────────────────────── */

typedef struct {
    float *x;
    size_t n, cap;
} audio;

static void audio_put(audio *a, float v)
{
    if (a->n == a->cap)
    {
        a->cap = a->cap ? 2 * a->cap : 1u << 16;
        a->x = realloc(a->x, a->cap * sizeof *a->x);
        TEST_ASSERT_NOT_NULL(a->x);
    }
    a->x[a->n++] = v;
}

static void audio_silence(audio *a, double s)
{
    for (size_t i = 0; i < (size_t) (s * WALE_RX_RATE); i++)
        audio_put(a, 0.0f);
}

/* A header di-bit to overwrite in the next transmission's preamble (-1:
 * none), and the value written: one di-bit received wrong. */
static int damage_dibit = -1;
static unsigned damage_value;

/* The 32 symbols of exceptional di-bit value v, from a preamble that
 * carries it (the values' symbols do not depend on the position). */
static void exceptional_symbols(unsigned v, uint8_t out[WALE_WALSH_CHIPS])
{
    static const struct { int wf; unsigned counter; int pos; } src[4] = {
        { WALE_WAVEFORM_DEEP, 0, 0 }, { WALE_WAVEFORM_FAST, 0, 0 },
        { WALE_WAVEFORM_DEEP, 2, 3 }, { WALE_WAVEFORM_DEEP, 3, 3 },
    };
    uint8_t pre[WALE_DEEP_PREAMBLE_SYMBOLS];
    size_t n = wale_preamble(pre, src[v].wf, false, src[v].counter);
    memcpy(out, pre + n - WALE_EXCEPTIONAL * WALE_WALSH_CHIPS + (size_t) src[v].pos * WALE_WALSH_CHIPS,
           WALE_WALSH_CHIPS);
}

static void damage_header(uint8_t *sym, size_t ns, int waveform, bool more)
{
    uint8_t pre[WALE_DEEP_PREAMBLE_SYMBOLS];
    size_t np = wale_preamble(pre, waveform, more, 0);
    for (size_t at = 0; at + np <= ns; at++)
        if (!memcmp(sym + at, pre, np))
        {
            exceptional_symbols(damage_value, sym + at + np - WALE_EXCEPTIONAL * WALE_WALSH_CHIPS +
                                                  (size_t) damage_dibit * WALE_WALSH_CHIPS);
            return;
        }
    TEST_FAIL_MESSAGE("preamble not found");
}

/* when the path handover starts and ends, as shares of the transmission */
static double handover_from = HANDOVER_FROM, handover_to = HANDOVER_TO;

/* One transmission of n PDUs after a capture probe of `blocks`, through
 * channel chan (NULL: the path handover) with a carrier offset, appended
 * at 9600 Hz. */
static void audio_probe_transmission(audio *a, int waveform, const uint8_t (*pdus)[WALE_PDU_OCTETS], size_t n,
                                     const char *chan, double offset, unsigned blocks)
{
    wale_tx_opts o = { .waveform = waveform, .capture_blocks = blocks };
    size_t ns_max = wale_tx_symbol_count(&o, n);
    uint8_t *sym = malloc(ns_max);
    size_t nt_max = wale_modulated_len(ns_max);
    float *tx = malloc(nt_max * sizeof *tx);
    TEST_ASSERT_NOT_NULL(sym);
    TEST_ASSERT_NOT_NULL(tx);
    size_t ns = wale_tx_symbols(&o, pdus, n, sym, ns_max);
    TEST_ASSERT_EQUAL_size_t(ns_max, ns);
    if (damage_dibit >= 0)
        damage_header(sym, ns, waveform, n > 1);
    size_t nt = wale_modulate(sym, ns, tx, nt_max);

    /* to complex baseband at 9600 Hz: mix down, low-pass, decimate */
    double lp[LP_TAPS], sum = 0.0;
    for (int k = 0; k < LP_TAPS; k++)
    {
        double t = k - (LP_TAPS - 1) / 2.0, fc = LP_HZ / 2.0 / WALE_TX_RATE;
        double w = 0.54 - 0.46 * cos(2.0 * M_PI * k / (LP_TAPS - 1));
        lp[k] = (t == 0.0 ? 2.0 * fc : sin(2.0 * M_PI * fc * t) / (M_PI * t)) * w;
        sum += lp[k];
    }
    size_t nb = nt / DECIMATE;
    double complex *bb = calloc(nb, sizeof *bb);
    TEST_ASSERT_NOT_NULL(bb);
    const double wtx = 2.0 * M_PI * WALE_SUBCARRIER_HZ / WALE_TX_RATE;
    for (size_t j = 0; j < nb; j++)
    {
        double complex acc = 0;
        for (int k = 0; k < LP_TAPS; k++)
        {
            long i = (long) (j * DECIMATE) + k - (LP_TAPS - 1) / 2;
            if (i >= 0 && (size_t) i < nt)
                acc += lp[k] * tx[i] * cexp(-I * wtx * (double) i);
        }
        bb[j] = 2.0 * acc / sum;
    }

    hf_channel ch;
    if (!chan)
        for (size_t i = nb; i-- > 0;)
        {
            double f = ((double) i / (double) nb - handover_from) / (handover_to - handover_from);
            f = f < 0.0 ? 0.0 : f > 1.0 ? 1.0 : f;
            bb[i] = f * bb[i] + (1.0 - f) * (i >= HANDOVER_DELAY ? bb[i - HANDOVER_DELAY] : 0);
        }
    else
    {
        TEST_ASSERT_EQUAL_INT(0, hf_channel_init(&ch, chan, WALE_RX_RATE));
        for (size_t i = nb; i-- > 0;)
            bb[i] = hf_channel_out(&ch, i, bb[i], i >= (size_t) ch.delay ? bb[i - (size_t) ch.delay] : 0);
    }
    for (size_t i = 0; i < nb; i++)
    {
        double ph = 2.0 * M_PI * (WALE_SUBCARRIER_HZ + offset) * (double) i / WALE_RX_RATE;
        audio_put(a, (float) creal(bb[i] * cexp(I * ph)));
    }
    free(bb);
    free(tx);
    free(sym);
}

static void audio_transmission(audio *a, int waveform, const uint8_t (*pdus)[WALE_PDU_OCTETS], size_t n,
                               const char *chan, double offset)
{
    audio_probe_transmission(a, waveform, pdus, n, chan, offset, 2);
}

/* White noise over all of a, for snr_db in 3 kHz against a signal of
 * power p (the transmissions' level). */
static void audio_noise(audio *a, double p, double snr_db)
{
    double sigma = sqrt(p / pow(10.0, snr_db / 10.0) * (WALE_RX_RATE / 2.0) / SNR_BW_HZ);
    for (size_t i = 0; i < a->n; i++)
        a->x[i] += (float) (sigma * hf_channel_gauss());
}

/* The transmissions' mean power: WALE_TX_LEVEL / sqrt(2) RMS. */
#define TX_POWER (WALE_TX_LEVEL * WALE_TX_LEVEL / 2.0)

static void receive(const audio *a, events *e)
{
    memset(e, 0, sizeof *e);
    wale_rx *rx = wale_rx_new(on_event, e);
    TEST_ASSERT_NOT_NULL(rx);
    /* in chunks, as audio arrives */
    enum { CHUNK = 480 };
    for (size_t i = 0; i < a->n; i += CHUNK)
        wale_rx_feed(rx, a->x + i, a->n - i < CHUNK ? a->n - i : CHUNK);
    wale_rx_flush(rx);
    wale_rx_free(rx);
}

/* Fast begins with the shared part itself. A recording can start exactly
 * there, without a capture probe or a Deep preamble's worth of silence. */
static void test_fast_at_start(void)
{
    uint8_t pdu[1][WALE_PDU_OCTETS];
    audio a = {0};
    events e;
    srand(SEED);
    test_pdu(pdu[0]);
    audio_probe_transmission(&a, WALE_WAVEFORM_FAST, (const uint8_t (*)[WALE_PDU_OCTETS]) pdu,
                             1, NULL, 0.0, 0);
    receive(&a, &e);
    free(a.x);
    TEST_ASSERT_EQUAL_INT(1, e.n);
    TEST_ASSERT_TRUE(e.ev[0].crc_ok);
    TEST_ASSERT_EQUAL_INT(WALE_WAVEFORM_FAST, e.ev[0].waveform);
    TEST_ASSERT_LESS_THAN_UINT64(WALE_RX_RATE / 50, e.ev[0].sample);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(pdu[0], e.ev[0].pdu, WALE_PDU_OCTETS);
}

static void one_waveform(int waveform, const char *chan, double snr_db, double offset)
{
    uint8_t pdu[1][WALE_PDU_OCTETS];
    audio a = {0};
    events e;
    srand(SEED + (unsigned) waveform);
    test_pdu(pdu[0]);
    audio_silence(&a, GAP_S);
    audio_transmission(&a, waveform, (const uint8_t (*)[WALE_PDU_OCTETS]) pdu, 1, chan, offset);
    audio_silence(&a, GAP_S);
    audio_noise(&a, TX_POWER, snr_db);
    receive(&a, &e);
    free(a.x);

    TEST_ASSERT_EQUAL_INT(1, e.n);
    TEST_ASSERT_TRUE(e.ev[0].crc_ok);
    TEST_ASSERT_EQUAL_INT(waveform, e.ev[0].waveform);
    TEST_ASSERT_FALSE(e.ev[0].more);
    TEST_ASSERT_EQUAL_UINT(0, e.ev[0].index);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(pdu[0], e.ev[0].pdu, WALE_PDU_OCTETS);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(1, e.probes);
    TEST_ASSERT_FLOAT_WITHIN(1.0f, (float) offset, (float) e.ev[0].freq_hz);
}

/* Fast near its limit, where the noise in the equaliser's taps counts. */
static void test_fast_weak(void)
{
    int good = 0;
    srand(SEED);
    for (int i = 0; i < WEAK_FAST_SENT; i++)
    {
        uint8_t pdu[1][WALE_PDU_OCTETS];
        audio a = {0};
        events e;
        test_pdu(pdu[0]);
        audio_silence(&a, GAP_S);
        audio_transmission(&a, WALE_WAVEFORM_FAST, (const uint8_t (*)[WALE_PDU_OCTETS]) pdu, 1, "awgn", 0.0);
        audio_silence(&a, GAP_S);
        audio_noise(&a, TX_POWER, WEAK_FAST_SNR_DB);
        receive(&a, &e);
        free(a.x);
        good += e.n > 0 && e.ev[0].crc_ok && !memcmp(pdu[0], e.ev[0].pdu, WALE_PDU_OCTETS);
    }
    TEST_ASSERT_GREATER_OR_EQUAL_INT(WEAK_FAST_MIN, good);
}

static void test_fast_weak_paths(void)
{
    int good = 0;
    srand(SEED);
    for (int i = 0; i < WEAK_PATHS_SENT; i++)
    {
        uint8_t pdu[1][WALE_PDU_OCTETS];
        audio a = {0};
        events e;
        test_pdu(pdu[0]);
        audio_silence(&a, GAP_S);
        audio_transmission(&a, WALE_WAVEFORM_FAST, (const uint8_t (*)[WALE_PDU_OCTETS]) pdu, 1, "awgn", 0.0);
        audio_silence(&a, GAP_S);
        /* from the end back: each sample adds earlier ones, not yet changed */
        for (size_t n = a.n; n-- > WEAK_PATH2_DELAY;)
            a.x[n] += (float) (WEAK_PATH1_GAIN * a.x[n - WEAK_PATH1_DELAY] + WEAK_PATH2_GAIN * a.x[n - WEAK_PATH2_DELAY]);
        audio_noise(&a, TX_POWER, WEAK_PATHS_SNR_DB);
        receive(&a, &e);
        free(a.x);
        good += e.n > 0 && e.ev[0].crc_ok && !memcmp(pdu[0], e.ev[0].pdu, WALE_PDU_OCTETS);
    }
    TEST_ASSERT_GREATER_OR_EQUAL_INT(WEAK_PATHS_MIN, good);
}

/* A burst of noise over the preamble makes the receiver's noise estimate far
 * too high for the data; the equaliser must not lose the path to it. */
static void test_fast_noisy_preamble(void)
{
    int found = 0, good = 0;
    srand(SEED);
    for (int i = 0; i < BURST_SENT; i++)
    {
        uint8_t pdu[1][WALE_PDU_OCTETS];
        audio a = {0};
        events e;
        test_pdu(pdu[0]);
        audio_silence(&a, GAP_S);
        size_t start = a.n;
        audio_probe_transmission(&a, WALE_WAVEFORM_FAST, (const uint8_t (*)[WALE_PDU_OCTETS]) pdu,
                                 1, "awgn", 0.0, 0);
        audio_silence(&a, GAP_S);
        audio_noise(&a, TX_POWER, BURST_SNR_DB);
        audio preamble = { .x = a.x + start,
                           .n = (size_t) WALE_FAST_PREAMBLE_SYMBOLS * WALE_RX_RATE / WALE_SYMBOL_RATE };
        audio_noise(&preamble, TX_POWER, BURST_SNR_DB - BURST_DB);
        receive(&a, &e);
        free(a.x);
        found += e.n > 0;
        good += e.n > 0 && e.ev[0].crc_ok && !memcmp(pdu[0], e.ev[0].pdu, WALE_PDU_OCTETS);
    }
    TEST_ASSERT_GREATER_OR_EQUAL_INT(BURST_FOUND_MIN, found);
    TEST_ASSERT_EQUAL_INT(found, good);
}

/* A 167 ms burst over the data makes several wrong Walsh words dominate
 * the first Viterbi pass. Optionally set the preamble M bit in error. */
static void deep_data_burst(const uint8_t pdu[WALE_PDU_OCTETS], bool bad_header, events *e)
{
    audio a = {0};
    srand(SEED);
    audio_silence(&a, GAP_S);
    size_t start = a.n;
    damage_dibit = bad_header ? 1 : -1;
    damage_value = 1;
    audio_transmission(&a, WALE_WAVEFORM_DEEP, (const uint8_t (*)[WALE_PDU_OCTETS]) pdu, 1, "awgn", -19.0);
    damage_dibit = -1;
    audio_silence(&a, GAP_S);
    audio_noise(&a, TX_POWER, DEEP_SNR_DB);
    audio burst = { .x = a.x + start + WALE_RX_RATE * 3 / 4, .n = WALE_RX_RATE / 6 };
    audio_noise(&burst, TX_POWER, -21.0);
    receive(&a, e);
    free(a.x);
    TEST_ASSERT_EQUAL_INT(1, e->n);
    TEST_ASSERT_EQUAL_INT(bad_header, e->ev[0].more);
}

static const wale_lsu burst_req = { .type = WALE_LSU_REQ, .caller = 1, .called = 2,
                                    .code = WALE_TRAFFIC_LQA, .vec_a = WALE_SUBCH_3KHZ };

/* Weak link setup with the clocks apart by 435 ppm and the carrier
 * halfway between search bins. Resample the actual modulated audio
 * at either clock rate before adding receiver noise. */
static void deep_clock(unsigned seed, double ppm)
{
    uint8_t pdu[1][WALE_PDU_OCTETS];
    TEST_ASSERT_TRUE(wale_lsu_pack(&burst_req, pdu[0]));
    audio tx = {0}, a = {0};
    events e;
    audio_probe_transmission(&tx, WALE_WAVEFORM_DEEP, (const uint8_t (*)[WALE_PDU_OCTETS]) pdu,
                             1, "awgn", -20.0, 0);
    audio_silence(&a, GAP_S);
    for (double pos = 0; pos + 1 < tx.n; pos += 1.0 + ppm * 1e-6)
    {
        size_t j = (size_t) pos;
        audio_put(&a, (float) (tx.x[j] + (pos - j) * (tx.x[j + 1] - tx.x[j])));
    }
    free(tx.x);
    audio_silence(&a, GAP_S);
    srand(seed);
    audio_noise(&a, TX_POWER, -9.0);
    receive(&a, &e);
    free(a.x);
    TEST_ASSERT_EQUAL_INT(1, e.n);
    TEST_ASSERT_TRUE(e.ev[0].crc_ok);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(pdu[0], e.ev[0].pdu, WALE_PDU_OCTETS);
}

static void test_deep_clock_skew(void)
{
    /* Detected on the coarse grid, but the original tap tracking loses them. */
    deep_clock(SEED + 7, -435);
    deep_clock(SEED + 16, 435);
}

static void test_deep_between_grid_points(void)
{
    /* Only the intervening sample clears the Deep detection threshold. */
    deep_clock(SEED + 29, -435);
}

static void test_deep_data_burst(void)
{
    uint8_t pdu[WALE_PDU_OCTETS];
    TEST_ASSERT_TRUE(wale_lsu_pack(&burst_req, pdu));
    for (int bad_header = 0; bad_header <= 1; bad_header++)
    {
        events e;
        deep_data_burst(pdu, bad_header, &e);
        TEST_ASSERT_TRUE(e.ev[0].crc_ok);
        TEST_ASSERT_EQUAL_UINT8_ARRAY(pdu, e.ev[0].pdu, WALE_PDU_OCTETS);
    }
}

/* The same retry can read these bytes, but only a stand-alone LSU with
 * a valid CRC may replace the failed primary result. */
static void test_deep_burst_rejects_other_pdus(void)
{
    uint8_t pdu[WALE_PDU_OCTETS];
    events e;
    wale_lsu l = burst_req;
    l.more = true;
    TEST_ASSERT_TRUE(wale_lsu_pack(&l, pdu));
    deep_data_burst(pdu, false, &e);
    TEST_ASSERT_FALSE(e.ev[0].crc_ok);

    pdu[0] = TEST_PROTO << WALE_PDU_PROTO_SHIFT;
    wale_crc_fill(pdu);
    deep_data_burst(pdu, false, &e);
    TEST_ASSERT_FALSE(e.ev[0].crc_ok);

    TEST_ASSERT_TRUE(wale_lsu_pack(&burst_req, pdu));
    pdu[WALE_PDU_CRC_OCTET] ^= 1;
    deep_data_burst(pdu, false, &e);
    TEST_ASSERT_FALSE(e.ev[0].crc_ok);
}

/* The receiver times itself on the strongest path in the preamble, here
 * the later one; when that one fades and the earlier one takes over, the
 * data must still decode, and nothing else be reported. */
static void handover(int waveform, double from, double to, double snr_db)
{
    handover_from = from;
    handover_to = to;
    uint8_t pdu[1][WALE_PDU_OCTETS];
    audio a = {0};
    events e;
    srand(SEED + (unsigned) waveform);
    test_pdu(pdu[0]);
    audio_silence(&a, GAP_S);
    audio_probe_transmission(&a, waveform, (const uint8_t (*)[WALE_PDU_OCTETS]) pdu, 1, NULL, 0.0, 0);
    audio_silence(&a, GAP_S);
    audio_noise(&a, TX_POWER, snr_db);
    receive(&a, &e);
    free(a.x);
    TEST_ASSERT_EQUAL_INT(1, e.n);
    TEST_ASSERT_TRUE(e.ev[0].crc_ok);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(pdu[0], e.ev[0].pdu, WALE_PDU_OCTETS);
}

/* One di-bit of a Deep preamble's header received as another value: the
 * receiver decides the header as a whole, among the values a preamble can
 * carry, with Deep's fixed di-bits before the shared part on its side, so
 * the PDU still decodes as Deep. */
static void damaged_header(int dibit, unsigned value)
{
    uint8_t pdu[1][WALE_PDU_OCTETS];
    audio a = {0};
    events e;
    srand(SEED + 17);
    test_pdu(pdu[0]);
    audio_silence(&a, GAP_S);
    damage_dibit = dibit;
    damage_value = value;
    audio_transmission(&a, WALE_WAVEFORM_DEEP, (const uint8_t (*)[WALE_PDU_OCTETS]) pdu, 1, "awgn", 0.0);
    damage_dibit = -1;
    audio_silence(&a, GAP_S);
    audio_noise(&a, TX_POWER, HEADER_SNR_DB);
    receive(&a, &e);
    free(a.x);
    TEST_ASSERT_TRUE(e.n >= 1);     /* a wrong M reads the next slot too */
    TEST_ASSERT_TRUE(e.ev[0].crc_ok);
    TEST_ASSERT_EQUAL_INT(WALE_WAVEFORM_DEEP, e.ev[0].waveform);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(pdu[0], e.ev[0].pdu, WALE_PDU_OCTETS);
}

/* the waveform di-bit reads Fast */
static void test_header_waveform_damaged(void) { damaged_header(0, WALE_WAVEFORM_FAST); }
/* M reads 3, a value it never has */
static void test_header_more_damaged(void) { damaged_header(1, 3); }

static void test_deep_handover(void) { handover(WALE_WAVEFORM_DEEP, HANDOVER_FROM, HANDOVER_TO, HANDOVER_SNR_DB); }
static void test_fast_handover(void) { handover(WALE_WAVEFORM_FAST, HANDOVER_FROM, HANDOVER_TO, HANDOVER_SNR_DB); }
static void test_fast_late_handover(void)
{
    handover(WALE_WAVEFORM_FAST, LATE_HANDOVER_FROM, LATE_HANDOVER_TO, LATE_HANDOVER_SNR_DB);
}

static void test_deep_awgn(void)   { one_waveform(WALE_WAVEFORM_DEEP, "awgn", DEEP_SNR_DB, 0.0); }
static void test_fast_awgn(void)   { one_waveform(WALE_WAVEFORM_FAST, "awgn", FAST_SNR_DB, 0.0); }
static void test_deep_offset(void) { one_waveform(WALE_WAVEFORM_DEEP, "awgn", DEEP_SNR_DB, -OFFSET_HZ); }
static void test_fast_offset(void) { one_waveform(WALE_WAVEFORM_FAST, "awgn", FAST_SNR_DB, OFFSET_HZ); }
static void test_deep_poor(void)   { one_waveform(WALE_WAVEFORM_DEEP, "mpp", POOR_DEEP_SNR_DB, 0.0); }
static void test_fast_poor(void)   { one_waveform(WALE_WAVEFORM_FAST, "mpp", POOR_FAST_SNR_DB, 0.0); }

/* A request and its text message, the middle message PDU spoiled (its CRC
 * wrong): the countdown before it says more come, so the receiver steps
 * over it and reads the last; then the slot after, which fails. */
#define MSG_TEXT        "MESSAGE ONE OF THREE PDU"   /* 24 characters: 3 message PDUs */
#define MSG_PDUS        3
#define MSG_SPOILED     2       /* the second message PDU */
#define MSG_EVENTS      (1 + MSG_PDUS + 1)
static void message_steps_over(int waveform)
{
    uint8_t pdus[1 + MSG_PDUS][WALE_PDU_OCTETS];
    wale_lsu r = { .type = WALE_LSU_REQ, .more = true, .caller = 1, .called = 2 };
    TEST_ASSERT_TRUE(wale_lsu_pack(&r, pdus[0]));
    TEST_ASSERT_EQUAL_size_t(MSG_PDUS, wale_msg_split(WALE_PROTO_TEXT, (const uint8_t *) MSG_TEXT,
                                                      strlen(MSG_TEXT), pdus + 1, MSG_PDUS));
    pdus[MSG_SPOILED][WALE_PDU_CRC_OCTET] ^= 1;
    audio a = {0};
    events e;
    audio_silence(&a, GAP_S);
    audio_transmission(&a, waveform, (const uint8_t (*)[WALE_PDU_OCTETS]) pdus, 1 + MSG_PDUS, "awgn", 0.0);
    audio_silence(&a, GAP_S);
    audio_noise(&a, TX_POWER, waveform == WALE_WAVEFORM_DEEP ? DEEP_SNR_DB : FAST_SNR_DB);
    receive(&a, &e);
    free(a.x);
    TEST_ASSERT_EQUAL_INT(MSG_EVENTS, e.n);
    const bool ok[MSG_EVENTS] = { true, true, false, true, false };
    for (int i = 0; i < e.n; i++)
    {
        TEST_ASSERT_EQUAL_UINT(i, e.ev[i].index);
        TEST_ASSERT_EQUAL(ok[i], e.ev[i].crc_ok);
        if (ok[i])
            TEST_ASSERT_EQUAL_UINT8_ARRAY(pdus[i], e.ev[i].pdu, WALE_PDU_OCTETS);
    }
}

static void test_deep_message_steps_over(void) { message_steps_over(WALE_WAVEFORM_DEEP); }
static void test_fast_message_steps_over(void) { message_steps_over(WALE_WAVEFORM_FAST); }

/* Several PDUs in one transmission, then the other waveform right after:
 * all of them, in order, and nothing else. */
static void test_sequence(void)
{
    enum { DEEP_N = 3, FAST_N = 2 };
    uint8_t deep[DEEP_N][WALE_PDU_OCTETS], fast[FAST_N][WALE_PDU_OCTETS];
    audio a = {0};
    events e;
    srand(SEED + 7);
    for (int i = 0; i < DEEP_N; i++)
        test_pdu(deep[i]);
    for (int i = 0; i < FAST_N; i++)
        test_pdu(fast[i]);
    audio_silence(&a, GAP_S);
    audio_transmission(&a, WALE_WAVEFORM_DEEP, (const uint8_t (*)[WALE_PDU_OCTETS]) deep, DEEP_N, "awgn", 0.0);
    audio_silence(&a, GAP_S);
    audio_transmission(&a, WALE_WAVEFORM_FAST, (const uint8_t (*)[WALE_PDU_OCTETS]) fast, FAST_N, "awgn", 0.0);
    audio_silence(&a, GAP_S);
    audio_noise(&a, TX_POWER, FAST_SNR_DB);
    receive(&a, &e);
    free(a.x);

    /* with M set the receiver tries the slot after the last PDU too: one
     * failed PDU after each transmission */
    wale_rx_event ok[MAX_EVENTS];
    int n_ok = 0, n_failed = 0;
    for (int i = 0; i < e.n; i++)
    {
        if (e.ev[i].crc_ok)
            ok[n_ok++] = e.ev[i];
        else
            n_failed++;
    }
    TEST_ASSERT_EQUAL_INT(2, n_failed);
    TEST_ASSERT_EQUAL_INT(DEEP_N + FAST_N, n_ok);
    for (int i = 0; i < DEEP_N + FAST_N; i++)
    {
        bool is_deep = i < DEEP_N;
        int k = is_deep ? i : i - DEEP_N;
        TEST_ASSERT_TRUE(ok[i].more);
        TEST_ASSERT_EQUAL_INT(is_deep ? WALE_WAVEFORM_DEEP : WALE_WAVEFORM_FAST, ok[i].waveform);
        TEST_ASSERT_EQUAL_UINT((unsigned) k, ok[i].index);
        TEST_ASSERT_EQUAL_UINT8_ARRAY(is_deep ? deep[k] : fast[k], ok[i].pdu, WALE_PDU_OCTETS);
    }
}

/* Link setup PDUs carry their own M bit: the receiver stops at the PDU
 * that clears it, and tries no slot after it. */
static void test_lsu_more_bit(void)
{
    enum { N = 2 };
    uint8_t pdus[N][WALE_PDU_OCTETS];
    const wale_lsu lsu[N] = {
        { .type = WALE_LSU_REQ, .more = true, .code = WALE_TRAFFIC_MERCURY, .caller = 1, .called = 2,
          .vec_a = WALE_SUBCH_3KHZ },
        { .type = WALE_LSU_STATUS, .code = WALE_STATUS_NORMAL, .caller = 1, .vec_a = WALE_SUBCH_3KHZ },
    };
    for (int i = 0; i < N; i++)
        TEST_ASSERT_TRUE(wale_lsu_pack(&lsu[i], pdus[i]));
    for (int w = WALE_WAVEFORM_DEEP; w <= WALE_WAVEFORM_FAST; w++)
    {
        audio a = {0};
        events e;
        srand(SEED + 11);
        audio_silence(&a, GAP_S);
        audio_transmission(&a, w, (const uint8_t (*)[WALE_PDU_OCTETS]) pdus, N, "awgn", 0.0);
        audio_silence(&a, GAP_S);
        audio_noise(&a, TX_POWER, FAST_SNR_DB);
        receive(&a, &e);
        free(a.x);
        TEST_ASSERT_EQUAL_INT(N, e.n);
        for (int i = 0; i < N; i++)
        {
            TEST_ASSERT_TRUE(e.ev[i].crc_ok);
            TEST_ASSERT_EQUAL_UINT8_ARRAY(pdus[i], e.ev[i].pdu, WALE_PDU_OCTETS);
        }
    }
}

/* A scanning station tunes to a channel halfway through a call's capture
 * probe: what it heard before is dropped, and the probe is reported again
 * from where the new audio starts (not held back by the report before),
 * then the request decoded. */
static void test_retune_mid_probe(void)
{
    uint8_t pdu[1][WALE_PDU_OCTETS];
    for (int w = WALE_WAVEFORM_DEEP; w <= WALE_WAVEFORM_FAST; w++)
    {
        audio a = {0};
        events e;
        memset(&e, 0, sizeof e);
        srand(SEED + 13);
        test_pdu(pdu[0]);
        audio_silence(&a, GAP_S);
        audio_probe_transmission(&a, w, (const uint8_t (*)[WALE_PDU_OCTETS]) pdu, 1, "awgn", 0.0,
                                 LONG_PROBE_BLOCKS);
        audio_silence(&a, GAP_S);
        audio_noise(&a, TX_POWER, FAST_SNR_DB);
        wale_rx *rx = wale_rx_new(on_event, &e);
        TEST_ASSERT_NOT_NULL(rx);
        const size_t at = (size_t) ((GAP_S + RETUNE_S) * WALE_RX_RATE);
        wale_rx_feed(rx, a.x, at);
        int before = e.probes;
        TEST_ASSERT_TRUE(before >= 1);      /* heard already, as on the channel before */
        wale_rx_retune(rx, at);
        wale_rx_feed(rx, a.x + at, a.n - at);
        wale_rx_flush(rx);
        wale_rx_free(rx);
        free(a.x);
        TEST_ASSERT_EQUAL_INT(before + 1, e.probes);
        TEST_ASSERT_TRUE(e.probe_at >= at);
        TEST_ASSERT_EQUAL_INT(1, e.n);
        TEST_ASSERT_TRUE(e.ev[0].crc_ok);
        TEST_ASSERT_EQUAL_UINT8_ARRAY(pdu[0], e.ev[0].pdu, WALE_PDU_OCTETS);
    }
}

/* A confirm that began while our request's last audio drained: the radio's
 * receiver back (the retune) CUT_SYMS into its Deep preamble, and before
 * that silence (a muted receiver) or a T/R transient. What came before is
 * left out, the PDU decodes, and its event starts before the retune. */
static void partial_preamble(bool transient)
{
    uint8_t pdu[1][WALE_PDU_OCTETS];
    audio a = {0};
    events e;
    srand(SEED + 19);
    test_pdu(pdu[0]);
    audio_silence(&a, GAP_S);
    audio_transmission(&a, WALE_WAVEFORM_DEEP, (const uint8_t (*)[WALE_PDU_OCTETS]) pdu, 1, "awgn", 0.0);
    audio_silence(&a, GAP_S);
    audio_noise(&a, TX_POWER, HEADER_SNR_DB);
    receive(&a, &e);                    /* where the preamble starts */
    TEST_ASSERT_EQUAL_INT(1, e.n);
    TEST_ASSERT_TRUE(e.ev[0].crc_ok);
    const size_t at = (size_t) e.ev[0].sample + (size_t) CUT_SYMS * WALE_RX_SPS;
    if (transient)
    {
        double sigma = sqrt(TX_POWER * pow(10.0, TRANSIENT_DB / 10.0));
        for (size_t i = at - (size_t) (TRANSIENT_S * WALE_RX_RATE); i < at; i++)
            a.x[i] = (float) (sigma * hf_channel_gauss());
    }
    else
        memset(a.x, 0, at * sizeof *a.x);
    memset(&e, 0, sizeof e);
    wale_rx *rx = wale_rx_new(on_event, &e);
    TEST_ASSERT_NOT_NULL(rx);
    wale_rx_feed(rx, a.x, at);
    wale_rx_retune(rx, at);
    wale_rx_feed(rx, a.x + at, a.n - at);
    wale_rx_flush(rx);
    wale_rx_free(rx);
    free(a.x);
    TEST_ASSERT_EQUAL_INT(1, e.n);
    TEST_ASSERT_TRUE(e.ev[0].crc_ok);
    TEST_ASSERT_EQUAL_INT(WALE_WAVEFORM_DEEP, e.ev[0].waveform);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(pdu[0], e.ev[0].pdu, WALE_PDU_OCTETS);
    TEST_ASSERT_TRUE(e.ev[0].sample < at);
}

static void test_partial_preamble_after_silence(void) { partial_preamble(false); }
static void test_partial_preamble_after_transient(void) { partial_preamble(true); }

/* Noise alone, and exact silence: no transmission found. */
static void test_nothing(void)
{
    audio a = {0};
    events e;
    srand(SEED + 9);
    for (size_t i = 0; i < (size_t) NOISE_S * WALE_RX_RATE; i++)
        audio_put(&a, (float) hf_channel_gauss());
    audio_silence(&a, GAP_S);   /* noise, then zeros: the edge is no preamble either */
    receive(&a, &e);
    free(a.x);
    TEST_ASSERT_EQUAL_INT(0, e.n);
    TEST_ASSERT_EQUAL_INT(0, e.probes);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_decode_clean);
    RUN_TEST(test_decode_hard_errors);
    RUN_TEST(test_decode_rejects_damage);
    RUN_TEST(test_deep_awgn);
    RUN_TEST(test_fast_awgn);
    RUN_TEST(test_fast_at_start);
    RUN_TEST(test_deep_offset);
    RUN_TEST(test_fast_offset);
    RUN_TEST(test_deep_poor);
    RUN_TEST(test_fast_poor);
    RUN_TEST(test_fast_weak);
    RUN_TEST(test_fast_weak_paths);
    RUN_TEST(test_fast_noisy_preamble);
    RUN_TEST(test_deep_clock_skew);
    RUN_TEST(test_deep_between_grid_points);
    RUN_TEST(test_deep_data_burst);
    RUN_TEST(test_deep_burst_rejects_other_pdus);
    RUN_TEST(test_deep_handover);
    RUN_TEST(test_fast_handover);
    RUN_TEST(test_fast_late_handover);
    RUN_TEST(test_header_waveform_damaged);
    RUN_TEST(test_header_more_damaged);
    RUN_TEST(test_sequence);
    RUN_TEST(test_deep_message_steps_over);
    RUN_TEST(test_fast_message_steps_over);
    RUN_TEST(test_lsu_more_bit);
    RUN_TEST(test_retune_mid_probe);
    RUN_TEST(test_partial_preamble_after_silence);
    RUN_TEST(test_partial_preamble_after_transient);
    RUN_TEST(test_nothing);
    return UNITY_END();
}
