/* Unit tests for modem/wale_audio.c: the resampler, and WALE through
 * radiod's 8 kHz audio (rendered at 8 kHz, back up to the receiver's
 * 9600 Hz, decoded).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "radio.h"
#include "wale_audio.h"
#include "wale_link.h"
#include "wale_pdu.h"
#include "wale_rx.h"

void setUp(void) {}
void tearDown(void) {}

#define TONE_S          1.0
#define SETTLE_S        0.1        /* past the filter's run-in */
#define PASS_HZ         3000.0     /* the signal's top: 1800 + 1215 */
#define ALIAS_HZ        5000.0     /* folds to 3 kHz at 8 kHz */
#define PASS_TOL_DB     0.1
#define STOP_DB         (-60.0)
#define PEAK            0.8
#define TAIL_MS         100
#define PCM_FULL_SCALE  32767.0
#define GAP_S           0.5
#define CAPTURE_BLOCKS  25         /* a 1 s probe */
#define MAX_EVENTS      8

static double rms_db(const float *x, size_t n)
{
    double p = 0;
    for (size_t i = 0; i < n; i++)
        p += (double) x[i] * x[i];
    return 10 * log10(p / n);
}

/* A tone through a resampler: its level out against in, in dB. */
static double tone_gain_db(unsigned up, unsigned down, double rate, double hz)
{
    wale_resampler *r = wale_resampler_new(up, down, rate, 3500.0);
    TEST_ASSERT_NOT_NULL(r);
    size_t n = (size_t) (TONE_S * rate), m_max = n * up / down + 1;
    float *in = malloc(n * sizeof *in), *out = malloc(m_max * sizeof *out);
    for (size_t i = 0; i < n; i++)
        in[i] = (float) sin(2 * M_PI * hz * i / rate);
    size_t m = wale_resample(r, in, n, out, m_max);
    TEST_ASSERT_UINT_WITHIN(1, n * up / down, m);
    size_t skip = (size_t) (SETTLE_S * rate * up / down);
    double g = rms_db(out + skip, m - skip) - rms_db(in, n);
    free(in);
    free(out);
    wale_resampler_free(r);
    return g;
}

static void test_resampler_passband(void)
{
    TEST_ASSERT_FLOAT_WITHIN(PASS_TOL_DB, 0.0, tone_gain_db(6, 5, WALE_AUDIO_RATE, 1000.0));
    TEST_ASSERT_FLOAT_WITHIN(PASS_TOL_DB, 0.0, tone_gain_db(6, 5, WALE_AUDIO_RATE, PASS_HZ));
    TEST_ASSERT_FLOAT_WITHIN(PASS_TOL_DB, 0.0, tone_gain_db(1, 6, WALE_TX_RATE, PASS_HZ));
}

static void test_resampler_stopband(void)
{
    TEST_ASSERT_TRUE(tone_gain_db(1, 6, WALE_TX_RATE, ALIAS_HZ) < STOP_DB);
}

static void test_resampler_streams(void)
{
    /* fed in odd pieces, the same as fed whole */
    enum { N = 4000 };
    static float in[N], whole[N], parts[N];
    for (int i = 0; i < N; i++)
        in[i] = (float) sin(i * 0.37) + (float) cos(i * 0.011);
    wale_resampler *a = wale_rx_resampler_new(), *b = wale_rx_resampler_new();
    size_t n_whole = wale_resample(a, in, N, whole, N);
    size_t n_parts = 0;
    for (size_t at = 0, step = 1; at < N; at += step, step = step * 3 % 17 + 1)
        n_parts += wale_resample(b, in + at, at + step > N ? N - at : step, parts + n_parts, N - n_parts);
    TEST_ASSERT_EQUAL_UINT(n_whole, n_parts);
    TEST_ASSERT_EQUAL_FLOAT_ARRAY(whole, parts, n_whole);
    wale_resampler_free(a);
    wale_resampler_free(b);
}

static void test_resampler_rejects(void)
{
    TEST_ASSERT_NULL(wale_resampler_new(0, 5, WALE_AUDIO_RATE, 3500.0));
    TEST_ASSERT_NULL(wale_resampler_new(6, 0, WALE_AUDIO_RATE, 3500.0));
    TEST_ASSERT_NULL(wale_resampler_new(6, 5, WALE_AUDIO_RATE, 30000.0));
}

typedef struct {
    int n, probes;
    wale_rx_event ev[MAX_EVENTS];
} events;

static void on_event(const wale_rx_event *ev, void *user)
{
    events *e = user;
    if (ev->kind == WALE_RX_PROBE)
        e->probes++;
    else if (e->n < MAX_EVENTS)
        e->ev[e->n++] = *ev;
}

static void through_8k(int waveform, unsigned capture_blocks)
{
    uint8_t pdu[1][WALE_PDU_OCTETS];
    wale_lsu r = { .type = WALE_LSU_REQ, .code = WALE_TRAFFIC_MERCURY, .caller = 1, .called = 2,
                   .vec_a = WALE_SUBCH_3KHZ };
    TEST_ASSERT_TRUE(wale_lsu_pack(&r, pdu[0]));
    wale_tx_opts o = { .waveform = waveform, .capture_blocks = capture_blocks, .tlc_blocks = capture_blocks ? 0 : 1 };
    size_t n;
    int16_t *pcm = wale_render_8k(&o, (const uint8_t (*)[WALE_PDU_OCTETS]) pdu, 1, PEAK, TAIL_MS, &n);
    TEST_ASSERT_NOT_NULL(pcm);
    /* its length: the symbols at 8 kHz, the filter's run-in and run-out, the tail */
    double air_s = (double) wale_tx_symbol_count(&o, 1) / WALE_SYMBOL_RATE;
    TEST_ASSERT_TRUE(n > air_s * WALE_AUDIO_RATE);
    int top = 0;
    for (size_t i = 0; i < n; i++)
        top = abs(pcm[i]) > top ? abs(pcm[i]) : top;
    TEST_ASSERT_INT_WITHIN(1, (int) lrint(PEAK * PCM_FULL_SCALE), top);
    for (size_t i = n - (size_t) TAIL_MS * WALE_AUDIO_RATE / 1000; i < n; i++)
        TEST_ASSERT_EQUAL_INT16(0, pcm[i]);

    /* gap, the transmission, gap: at 8 kHz, then up to the receiver */
    size_t gap = (size_t) (GAP_S * WALE_AUDIO_RATE), total = gap + n + gap;
    float *x8 = calloc(total, sizeof *x8);
    for (size_t i = 0; i < n; i++)
        x8[gap + i] = (float) (pcm[i] / PCM_FULL_SCALE);
    size_t m_max = total * WALE_RX_RATE / WALE_AUDIO_RATE + 1;
    float *x = malloc(m_max * sizeof *x);
    wale_resampler *up = wale_rx_resampler_new();
    size_t m = wale_resample(up, x8, total, x, m_max);
    events e = { 0 };
    wale_rx *rx = wale_rx_new(on_event, &e);
    wale_rx_feed(rx, x, m);
    wale_rx_flush(rx);
    TEST_ASSERT_EQUAL_INT(1, e.n);
    TEST_ASSERT_TRUE(e.ev[0].crc_ok);
    TEST_ASSERT_EQUAL_INT(waveform, e.ev[0].waveform);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(pdu[0], e.ev[0].pdu, WALE_PDU_OCTETS);
    TEST_ASSERT_EQUAL_INT(capture_blocks ? 1 : 0, e.probes);
    wale_rx_free(rx);
    wale_resampler_free(up);
    free(x);
    free(x8);
    free(pcm);
}

static void test_deep_through_8k(void) { through_8k(WALE_WAVEFORM_DEEP, 0); }
static void test_fast_through_8k(void) { through_8k(WALE_WAVEFORM_FAST, 0); }
static void test_call_through_8k(void) { through_8k(WALE_WAVEFORM_FAST, CAPTURE_BLOCKS); }

/* Two independent link layers. Only 8 kHz PCM crosses between them.
 * Keep receivers streaming through turnaround, without flushing at a
 * known packet boundary. Simulate the worker's 5 ms clock. */
enum { STEP_MS = 5, BLOCK = STEP_MS * WALE_AUDIO_RATE / 1000 };
typedef struct {
    wale_link *link;
    wale_rx *rx;
    wale_resampler *up;
    int16_t *tx;
    size_t sent, len;
    uint64_t fed;
    int64_t now;
    unsigned transmissions, linked, ended, tail_ms;
    wale_event report;
    int reason;
} endpoint;

static bool transmit(const wale_tx_opts *opts, const uint8_t (*pdus)[WALE_PDU_OCTETS], size_t n, void *user)
{
    endpoint *s = user;
    if (s->tx)
        return false;
    s->tx = wale_render_8k(opts, pdus, n, PEAK, s->tail_ms, &s->len);
    s->sent = 0;
    s->transmissions++;
    return s->tx != NULL;
}

static wale_answer accept_lqa(uint16_t caller, uint8_t traffic, void *user)
{
    (void) user;
    return caller == 1 && traffic == WALE_TRAFFIC_LQA ? WALE_ANSWER_YES : WALE_ANSWER_NO;
}

static void link_event(const wale_event *ev, void *user)
{
    endpoint *s = user;
    if (ev->kind == WALE_EV_LINKED)
    {
        s->linked++;
        s->report = *ev;
    }
    if (ev->kind == WALE_EV_ENDED)
    {
        s->ended++;
        s->reason = ev->end;
    }
}

static void decoded(const wale_rx_event *ev, void *user)
{
    endpoint *s = user;
    if (!s->tx)
        wale_link_rx(s->link, ev, s->now);
}

static void lqa_pcm(int waveform, unsigned tail_ms)
{
    endpoint pair[2] = {0};
    for (unsigned i = 0; i < 2; ++i)
    {
        endpoint *s = &pair[i];
        s->tail_ms = tail_ms;
        wale_link_cfg cfg = { .self = i + 1, .waveform = waveform, .t_lbt_ms = WALE_T_LBT_MS,
                              .t_tune_ms = ALE_WALE_TUNE_MS_DEFAULT, .t_response_ms = ALE_WALE_RESPONSE_MS_DEFAULT,
                              .t_captured_ms = 8000 };
        wale_link_ops ops = { transmit, accept_lqa, link_event, s };
        s->link = wale_link_new(&cfg, &ops);
        s->rx = wale_rx_new(decoded, s);
        s->up = wale_rx_resampler_new();
        TEST_ASSERT_NOT_NULL(s->link);
        TEST_ASSERT_NOT_NULL(s->rx);
        TEST_ASSERT_NOT_NULL(s->up);
    }
    TEST_ASSERT_TRUE(wale_link_call(pair[0].link, 2, WALE_TRAFFIC_LQA, NULL, waveform, 1000, 0));
    for (int ms = STEP_MS; ms <= 12000 && !(pair[0].ended && pair[1].ended); ms += STEP_MS)
    {
        float audio[2][BLOCK] = {0};
        for (unsigned i = 0; i < 2; ++i)
        {
            endpoint *s = &pair[i];
            for (size_t j = 0; s->tx && j < BLOCK && s->sent < s->len; ++j)
                audio[1 - i][j] = s->tx[s->sent++] / PCM_FULL_SCALE;
        }
        for (unsigned i = 0; i < 2; ++i)
        {
            endpoint *s = &pair[i];
            s->now = ms;
            float x[BLOCK * WALE_RX_RATE / WALE_AUDIO_RATE + 1];
            size_t n = wale_resample(s->up, audio[i], BLOCK, x, sizeof x / sizeof *x);
            wale_rx_feed(s->rx, x, n);
            s->fed += n;
            if (s->tx && s->sent == s->len)
            {
                free(s->tx);
                s->tx = NULL;
                wale_link_tx_done(s->link, ms);
                wale_rx_retune(s->rx, s->fed + WALE_RX_RATE / 10 + (uint64_t) ceil(wale_resampler_delay(s->up)));
            }
            wale_link_tick(s->link, ms);
        }
    }
    for (unsigned i = 0; i < 2; ++i)
    {
        endpoint *s = &pair[i];
        free(s->tx);
        wale_link_free(s->link);
        wale_rx_free(s->rx);
        wale_resampler_free(s->up);
    }
    TEST_ASSERT_EQUAL_UINT(2, pair[0].transmissions);
    TEST_ASSERT_EQUAL_UINT(1, pair[1].transmissions);
    TEST_ASSERT_EQUAL_UINT(1, pair[0].linked);
    TEST_ASSERT_EQUAL_UINT(1, pair[1].linked);
    TEST_ASSERT_TRUE(pair[0].report.peer_snr_valid);
    TEST_ASSERT_FALSE(pair[1].report.peer_snr_valid);
    TEST_ASSERT_EQUAL_INT(wale_snr_db(wale_snr_field(pair[1].report.snr_db)), pair[0].report.peer_snr_db);
    TEST_ASSERT_EQUAL_INT(WALE_END_LQA, pair[0].reason);
    TEST_ASSERT_EQUAL_INT(WALE_END_BY_PEER, pair[1].reason);
}

static void test_fast_lqa_pcm(void) { lqa_pcm(WALE_WAVEFORM_FAST, ALE_TX_TAIL_MS_SBITX); }
static void test_deep_lqa_pcm(void) { lqa_pcm(WALE_WAVEFORM_DEEP, ALE_TX_TAIL_MS_SBITX); }
static void test_fast_lqa_long_tail(void) { lqa_pcm(WALE_WAVEFORM_FAST, ALE_TX_TAIL_MS_HAMLIB); }
static void test_deep_lqa_long_tail(void) { lqa_pcm(WALE_WAVEFORM_DEEP, ALE_TX_TAIL_MS_HAMLIB); }

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_resampler_passband);
    RUN_TEST(test_resampler_stopband);
    RUN_TEST(test_resampler_streams);
    RUN_TEST(test_resampler_rejects);
    RUN_TEST(test_deep_through_8k);
    RUN_TEST(test_fast_through_8k);
    RUN_TEST(test_call_through_8k);
    RUN_TEST(test_fast_lqa_pcm);
    RUN_TEST(test_deep_lqa_pcm);
    RUN_TEST(test_fast_lqa_long_tail);
    RUN_TEST(test_deep_lqa_long_tail);
    return UNITY_END();
}
