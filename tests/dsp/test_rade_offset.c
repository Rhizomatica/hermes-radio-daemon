/* RADE V2 receiver: a signal over half a carrier spacing (31.25 Hz) off. The
 * cyclic prefix gives the offset only to within a carrier spacing, so the
 * receiver has to find which carriers the signal is on (rade_rx_v2_pos).
 * And a sender whose sample clock is off: the receiver's timing has to follow.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "rade_api.h"
#include "radae_vocoder.h"
#include "unity.h"

#define SECONDS        4
#define LONG_SECONDS   20                      /* for a clock difference to add up */
#define FRAMES_PER_S   100                     /* 10 ms vocoder frames */
#define QUIET          800                     /* samples before the over */
#define SIG_MAX        ((LONG_SECONDS + 2) * RADE_MODEM_SAMPLE_RATE)
#define NOISE          0.1f                    /* each of I and Q; the signal is ~0.7 RMS */
#define OFFSET_TOL_HZ  2.0f
#define CLOCK_PPM      435                     /* observed between two radios */

static RADE_COMP sig[SIG_MAX];
static int sig_n;

void setUp(void) {}
void tearDown(void) {}

/* A buzz with moving formants: enough of a voice for the encoder. */
static void make_over(int seconds)
{
    struct rade *tx = rade_open("builtin", RADE_MODE_V2 | RADE_VERBOSE_0);
    radae_analysis *an = radae_analysis_new();
    const int per_tx = rade_n_features_in_out(tx);
    float *feat = calloc((size_t) per_tx, sizeof(float));
    float y1[2] = {0}, y2[2] = {0}, phase = 0;
    int nf = 0;

    sig_n = QUIET;
    for (int f = 0; f < seconds * FRAMES_PER_S; f++) {
        int16_t pcm[RADAE_VOCODER_FRAME];
        for (int i = 0; i < RADAE_VOCODER_FRAME; i++) {
            const float t = (float) (f * RADAE_VOCODER_FRAME + i) / RADE_SPEECH_SAMPLE_RATE;
            const float fm[2] = {500 + 250 * sinf(9 * t), 1500 + 600 * sinf(6 * t)};
            phase += (120 + 25 * sinf(4 * t)) / RADE_SPEECH_SAMPLE_RATE;
            float x = phase >= 1 ? 1.0f : 0.0f, out = 0;
            phase -= floorf(phase);
            for (int k = 0; k < 2; k++) {
                const float r = 0.98f, w = 2 * (float) M_PI * fm[k] / RADE_SPEECH_SAMPLE_RATE;
                const float y = x + 2 * r * cosf(w) * y1[k] - r * r * y2[k];
                y2[k] = y1[k];
                y1[k] = y;
                out += y;
            }
            pcm[i] = (int16_t) (900 * out * (0.6f + 0.4f * sinf(15 * t)));
        }
        radae_analysis_frame(an, pcm, &feat[nf]);
        nf += RADAE_VOCODER_FEATURES;
        if (nf == per_tx) {
            TEST_ASSERT_LESS_THAN(SIG_MAX - RADE_MODEM_SAMPLE_RATE, sig_n);
            sig_n += rade_tx(tx, &sig[sig_n], feat);
            nf = 0;
        }
    }
    free(feat);
    radae_analysis_free(an);
    rade_close(tx);
}

static float gauss(void)
{
    float s = -6;
    for (int i = 0; i < 12; i++)
        s += (float) rand() / (float) RAND_MAX;
    return s;
}

/* The over foff Hz off, its sample clock ppm fast; returns the mean data symbol decoded in its second
 * half, which is -1 on the right carriers. */
static float receive(struct rade *rx, float foff, int ppm)
{
    float *feat = calloc((size_t) rade_n_features_in_out(rx), sizeof(float));
    RADE_COMP *in = calloc((size_t) rade_nin_max(rx), sizeof(*in));
    const double step = 1 + ppm * 1e-6;
    const int len = (int) ((sig_n - 1) / step);
    float sum = 0;
    int n = 0;

    for (int at = 0; at + rade_nin(rx) <= len; ) {
        const int nin = rade_nin(rx);
        int eoo;
        for (int i = 0; i < nin; i++) {
            const double a = fmod(2 * M_PI * foff * (at + i) / RADE_MODEM_SAMPLE_RATE, 2 * M_PI);
            const float c = (float) cos(a), s = (float) sin(a);
            const double p = (at + i) * step;
            const int k = (int) p;
            const float u = (float) (p - k);
            const RADE_COMP x = {sig[k].real * (1 - u) + sig[k + 1].real * u,
                                 sig[k].imag * (1 - u) + sig[k + 1].imag * u};
            in[i].real = x.real * c - x.imag * s + NOISE * gauss();
            in[i].imag = x.real * s + x.imag * c + NOISE * gauss();
        }
        at += nin;
        if (rade_rx(rx, feat, &eoo, NULL, in) > 0 && at > len / 2) {
            sum += rade_rx_get_data_symbol(rx);
            n++;
        }
    }
    free(feat);
    free(in);
    TEST_ASSERT_TRUE(rade_sync(rx));
    TEST_ASSERT_GREATER_THAN(10, n);
    return sum / (float) n;
}

static void test_offsets(void)
{
    static const float foff[] = {0, 25, -25, 31, -32, 47.5f, -47.5f, 62.5f, -62.5f, 85, -85};
    for (size_t i = 0; i < sizeof(foff) / sizeof(foff[0]); i++) {
        struct rade *rx = rade_open("builtin", RADE_MODE_V2 | RADE_VERBOSE_0);
        TEST_ASSERT_NOT_NULL(rx);
        const float d = receive(rx, foff[i], 0);
        char what[64];
        snprintf(what, sizeof what, "offset %.1f Hz: data symbol %.2f", (double) foff[i], (double) d);
        TEST_ASSERT_LESS_THAN_FLOAT_MESSAGE(-0.8f, d, what);
        TEST_ASSERT_FLOAT_WITHIN_MESSAGE(OFFSET_TOL_HZ, foff[i], rade_freq_offset(rx), what);
        TEST_ASSERT_TRUE_MESSAGE(rade_rx_carrier_known(rx), what);
        rade_close(rx);
    }
}

/* Another station, on other carriers, in the same session. */
static void test_next_station(void)
{
    struct rade *rx = rade_open("builtin", RADE_MODE_V2 | RADE_VERBOSE_0);
    TEST_ASSERT_NOT_NULL(rx);
    TEST_ASSERT_LESS_THAN_FLOAT(-0.8f, receive(rx, 47.5f, 0));
    TEST_ASSERT_LESS_THAN_FLOAT(-0.8f, receive(rx, -15.0f, 0));
    TEST_ASSERT_FLOAT_WITHIN(OFFSET_TOL_HZ, -15.0f, rade_freq_offset(rx));
    rade_close(rx);
}

/* A bad sample must not poison the filters or the next transmission. */
static void test_bad_iq_recovery(void)
{
    struct rade *rx = rade_open("builtin", RADE_MODE_V2 | RADE_VERBOSE_0);
    TEST_ASSERT_NOT_NULL(rx);
    const int dim = rade_n_features_in_out(rx);
    float *feat = calloc((size_t) dim, sizeof(*feat));
    TEST_ASSERT_NOT_NULL(feat);

    int bad = 0, recovered = 0;
    const float faults[] = { NAN, INFINITY, -INFINITY, FLT_MAX };
    const int count = sizeof faults / sizeof faults[0];
    for (int at = 0; at + rade_nin(rx) <= sig_n; ) {
        const int nin = rade_nin(rx);
        RADE_COMP in[nin];
        memcpy(in, sig + at, sizeof in);
        if (bad < count && at >= (2 + bad) * RADE_MODEM_SAMPLE_RATE / 2) {
            if (bad % 2)
                in[nin - 1].imag = faults[bad];
            else
                in[0].real = faults[bad];
            bad++;
        }
        /* Callers that ignore end-of-over may omit both outputs. */
        const int n = rade_rx(rx, feat, NULL, NULL, in);
        for (int i = 0; i < n; i++)
            TEST_ASSERT_TRUE(isfinite(feat[i]));
        if (n && at >= 3 * RADE_MODEM_SAMPLE_RATE && rade_rx_get_data_symbol(rx) < -0.5f)
            recovered++;
        at += nin;
    }
    TEST_ASSERT_EQUAL_INT(count, rx->rx_v2.n_nonfinite);
    TEST_ASSERT_GREATER_THAN(15, recovered);
    TEST_ASSERT_LESS_THAN_FLOAT(-0.8f, receive(rx, 47.5f, 0));
    TEST_ASSERT_EQUAL_INT(count, rx->rx_v2.n_nonfinite);
    free(feat);
    rade_close(rx);
}

/* A sparse channel estimate alone is not an end marker. Alternate the
 * delay of a pilot so each symbol remains sparse but the waveform does
 * not repeat. Follow with more speech and the real repeated pilot. */
static void test_end_requires_repeated_pilot(void)
{
    struct rade *rx = rade_open("builtin", RADE_MODE_V2 | RADE_VERBOSE_0);
    TEST_ASSERT_NOT_NULL(rx);
    const int ns = RADE_V2_SYM_LEN, mid = QUIET + 2 * RADE_MODEM_SAMPLE_RATE;
    const RADE_COMP *pilot = rx->rx_v2.ofdm.eoo;
    static RADE_COMP wave[SIG_MAX];
    memcpy(wave, sig, sig_n * sizeof(*wave));
    for (int j = 0; j < RADE_V2_N_EOO_SYMS; j++) {
        const int shift = j % 2 ? 8 : -8;
        for (int i = 0; i < ns; i++)
            wave[mid + j * ns + i] = pilot[RADE_V2_NCP +
                (i - RADE_V2_NCP + shift + RADE_V2_M) % RADE_V2_M];
    }
    rade_bpf_process(&rx->tx_v2.bpf, wave + mid, wave + mid, RADE_V2_NEOO);
    TEST_ASSERT_EQUAL_INT(RADE_V2_NEOO, rade_tx_eoo(rx, wave + sig_n));
    int markers = 0, after = 0;
    float features[RADE_V2_FEATURES_OUT];
    for (int at = 0; at + rade_nin(rx) <= sig_n + RADE_V2_NEOO + QUIET; ) {
        int n = rade_nin(rx), eoo = 0;
        int got = rade_rx(rx, features, &eoo, NULL, wave + at);
        at += n;
        if (eoo) {
            TEST_ASSERT_GREATER_THAN_MESSAGE(sig_n, at, "speech cut by false end");
            markers++;
        }
        if (got && at > mid + RADE_V2_NEOO && at < sig_n)
            after++;
    }
    TEST_ASSERT_GREATER_THAN(35, after);
    TEST_ASSERT_EQUAL_INT(1, markers);
    rade_close(rx);
}

/* Clock errors in either direction accumulate more than two guard intervals. */
static void test_clock_difference(void)
{
    static const int ppm[] = {0, 400, -400, CLOCK_PPM, -CLOCK_PPM};
    make_over(LONG_SECONDS);
    for (size_t i = 0; i < sizeof(ppm) / sizeof(ppm[0]); i++) {
        struct rade *rx = rade_open("builtin", RADE_MODE_V2 | RADE_VERBOSE_0);
        TEST_ASSERT_NOT_NULL(rx);
        TEST_ASSERT_EQUAL_FLOAT(0, rade_clock_offset_ppm(rx));
        const float d = receive(rx, 0, ppm[i]);
        /* receive() advances the TX source faster for positive ppm,
         * so the receiver's sample clock is slower. */
        TEST_ASSERT_FLOAT_WITHIN(30.0f, -ppm[i], rade_clock_offset_ppm(rx));
        char what[64];
        snprintf(what, sizeof what, "%+d ppm: data symbol %.2f", ppm[i], (double) d);
        TEST_ASSERT_LESS_THAN_FLOAT_MESSAGE(-0.8f, d, what);
        rade_close(rx);
    }
}

/* A sound card on the way loses a block, or repeats silence: the receiver
 * follows the timing, and does not start over on the carriers. */
static void test_timing_jump(void)
{
    static const int jump[] = {99, -99, 216, -240};     /* samples lost, or put in */
    enum { AT = QUIET + 3 * RADE_MODEM_SAMPLE_RATE / 2, SETTLE = RADE_MODEM_SAMPLE_RATE / 2 };
    static RADE_COMP wave[SIG_MAX];
    for (size_t j = 0; j < sizeof(jump) / sizeof(jump[0]); j++) {
        struct rade *rx = rade_open("builtin", RADE_MODE_V2 | RADE_VERBOSE_0);
        TEST_ASSERT_NOT_NULL(rx);
        const int in = jump[j] < 0 ? -jump[j] : 0, out = jump[j] > 0 ? jump[j] : 0;
        const int n = sig_n + in - out;
        memset(wave, 0, sizeof wave);
        memcpy(wave, sig, AT * sizeof(*wave));
        memcpy(wave + AT + in, sig + AT + out, (size_t) (sig_n - AT - out) * sizeof(*wave));
        for (int i = 0; i < n; i++) {
            wave[i].real += NOISE * gauss();
            wave[i].imag += NOISE * gauss();
        }
        float features[RADE_V2_FEATURES_OUT];
        int good = 0, frames = 0, was = 0;
        char what[64];
        snprintf(what, sizeof what, "%d samples", jump[j]);
        for (int at = 0; at + rade_nin(rx) <= n; ) {
            int eoo = 0, nin = rade_nin(rx);
            const int got = rade_rx(rx, features, &eoo, NULL, wave + at);
            at += nin;
            TEST_ASSERT_FALSE_MESSAGE(was && !rade_sync(rx), what);
            was = rade_sync(rx);
            if (got && at > AT + SETTLE) {
                frames++;
                good += rade_rx_get_data_symbol(rx) < -0.5f && rade_rx_carrier_known(rx);
            }
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, rx->rx_v2.n_retimed, what);
        TEST_ASSERT_GREATER_THAN_MESSAGE(40, frames, what);
        TEST_ASSERT_GREATER_THAN_MESSAGE(frames * 9 / 10, good, what);
        rade_close(rx);
    }
}

int main(void)
{
    UNITY_BEGIN();
    rade_initialize();
    srand(1);
    make_over(SECONDS);
    RUN_TEST(test_offsets);
    RUN_TEST(test_next_station);
    RUN_TEST(test_bad_iq_recovery);
    RUN_TEST(test_end_requires_repeated_pilot);
    RUN_TEST(test_timing_jump);
    RUN_TEST(test_clock_difference);
    return UNITY_END();
}
