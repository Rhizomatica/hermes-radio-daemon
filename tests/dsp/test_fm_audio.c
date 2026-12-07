/* fm_audio_test - the sBitx FM audio path, end to end through csdr's FM
 * modulator and discriminator: deviation at a modem's full scale, the data
 * path's flatness, emphasis, and the voice limiter. */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "unity.h"
#include "fm_audio.h"
#include <complex.h>
#include <fftw3.h>

#define USE_FFTW
#include <fft_fftw.h>
#include <libcsdr.h>

#define FS    96000
#define BLOCK 1024
#define N     (47 * BLOCK)        /* half a second a tone, in whole blocks */
#define SETTLE (FS / 10)          /* the filters' start, not measured */

/* A modem's full-scale sample on the loopback (sbitx_dsp.c TX_AUDIO_LIMIT). */
#define DATA_FULL_SCALE 0.95
#define MIC_FULL_SCALE  1.0

typedef struct {
    double   peak_dev_hz;   /* the modulator's peak deviation */
    double   rx_rms;        /* the RX audio's RMS */
    unsigned rx_clipped;    /* fm_audio_rx_stats() at the end */
    float    rx_peak;
} result;

/* One end of the link. */
typedef struct {
    bool     voice;
    bool     emph;
    unsigned dev;
} end;

/* A tone of amplitude amp at f through TX (set up as tx_end), the FM
 * modulator, the discriminator and RX (as rx_end). */
static result run_link(end te, end re, double full_scale, double f, double amp)
{
    static float in[N], tx[N], audio[N], rx[N], temp[4 * BLOCK];
    static complexf iq[N];
    fm_audio t = { 0 }, r = { 0 };
    fm_audio_tx_setup(&t, te.voice, te.emph, te.dev, FS, full_scale);
    fm_audio_rx_setup(&r, re.voice, re.emph, re.dev, FS);
    for (int i = 0; i < N; i++)
        in[i] = (float) (amp * sin(2 * M_PI * f * i / FS));

    float phase = 0;
    complexf last = { 1, 0 };
    for (int i = 0; i < N; i += BLOCK)
    {
        fm_audio_tx(&t, in + i, tx + i, BLOCK);
        phase = fmmod_fc(tx + i, iq + i, BLOCK, phase);
        last = fmdemod_quadri_cf(iq + i, audio + i, BLOCK, temp, last);
        fm_audio_rx(&r, audio + i, rx + i, BLOCK, true);
    }
    result res = { 0 };
    double e = 0;
    for (int i = SETTLE; i < N; i++)
    {
        double d = fabs(tx[i]) * FS / 2.0;
        if (d > res.peak_dev_hz)
            res.peak_dev_hz = d;
        e += (double) rx[i] * rx[i];
    }
    res.rx_rms = sqrt(e / (N - SETTLE));
    size_t counted;
    fm_audio_rx_stats(&r, &counted, &res.rx_clipped, &res.rx_peak);
    return res;
}

/* Both ends set up alike. */
static result run(bool voice, bool emph, unsigned dev, double full_scale, double f, double amp)
{
    end e = { voice, emph, dev };
    return run_link(e, e, full_scale, f, amp);
}

static double db(double x) { return 20 * log10(x); }

void setUp(void) {}
void tearDown(void) {}

/* A modem's full scale is the peak deviation, at any tone of its band. */
static void test_data_full_scale_is_the_deviation(void)
{
    static const double f[] = { 375, 1000, 2844, 3500 };
    for (size_t k = 0; k < sizeof f / sizeof f[0]; k++)
    {
        result r = run(false, false, 2500, DATA_FULL_SCALE, f[k], DATA_FULL_SCALE);
        printf("data %4.0f Hz full scale: peak deviation %.0f Hz, RX rms %.3f\n", f[k], r.peak_dev_hz, r.rx_rms);
        TEST_ASSERT_DOUBLE_WITHIN_MESSAGE(2500 * 0.03, 2500.0, r.peak_dev_hz, "peak deviation");
        /* RX: the deviation reads FM_RX_LEVEL_AT_DEVIATION peak */
        TEST_ASSERT_DOUBLE_WITHIN_MESSAGE(0.03, FM_RX_LEVEL_AT_DEVIATION / sqrt(2), r.rx_rms, "RX level");
    }
    result r = run(false, false, 5000, DATA_FULL_SCALE, 1000, DATA_FULL_SCALE);
    TEST_ASSERT_DOUBLE_WITHIN_MESSAGE(5000 * 0.03, 5000.0, r.peak_dev_hz, "the 25 kHz option");
}

/* Data end to end: flat within 0.5 dB from 100 Hz to 3.5 kHz, with
 * emphasis off and on (on: TX pre and RX de are inverses). */
static void test_data_flat(void)
{
    for (int e = 0; e <= 1; e++)
    {
        double ref = run(false, e, 2500, DATA_FULL_SCALE, 1000, 0.5).rx_rms;
        static const double f[] = { 100, 300, 2000, 3000, 3500 };
        printf("data, emphasis %s:", e ? "on " : "off");
        for (size_t k = 0; k < sizeof f / sizeof f[0]; k++)
        {
            double g = db(run(false, e, 2500, DATA_FULL_SCALE, f[k], 0.5).rx_rms / ref);
            printf(" %.0f Hz %+.2f dB", f[k], g);
            TEST_ASSERT_DOUBLE_WITHIN_MESSAGE(0.5, 0.0, g, "data response");
        }
        printf("\n");
    }
}

/* Emphasis: +6 dB/octave on TX (3 kHz is 9.4 dB over 1 kHz), and with it a
 * modem's full scale still never deviates past the peak. */
static void test_emphasis(void)
{
    fm_audio t = { 0 };
    fm_audio_tx_setup(&t, true, true, 5000, FS, MIC_FULL_SCALE);
    double slope = db(fm_audio_response(&t, 3000) / fm_audio_response(&t, 1000));
    double ideal = db(hypot(1, 2 * M_PI * 3000 * FM_EMPHASIS_TAU_S) / hypot(1, 2 * M_PI * 1000 * FM_EMPHASIS_TAU_S));
    printf("pre-emphasis 3 kHz over 1 kHz: %+.2f dB (750 us: %+.2f dB, before the 3 kHz low-pass)\n", slope, ideal);
    /* the voice low-pass is -3 dB at 3 kHz */
    TEST_ASSERT_DOUBLE_WITHIN_MESSAGE(0.3, ideal - 3.01, slope, "pre-emphasis slope");

    static const double f[] = { 375, 1000, 2844, 3500 };
    for (size_t k = 0; k < sizeof f / sizeof f[0]; k++)
    {
        result r = run(false, true, 2500, DATA_FULL_SCALE, f[k], DATA_FULL_SCALE);
        printf("data with emphasis, %4.0f Hz full scale: peak deviation %.0f Hz\n", f[k], r.peak_dev_hz);
        TEST_ASSERT_LESS_OR_EQUAL_DOUBLE_MESSAGE(2500 * 1.01, r.peak_dev_hz, "over the deviation");
    }
}

/* Voice: 1 kHz at full scale is the peak deviation; a loud 3 kHz, boosted
 * by the pre-emphasis, is held by the limiter (the low-pass after it may
 * ring a little over). */
static void test_voice_limiter(void)
{
    result r1 = run(true, true, 5000, MIC_FULL_SCALE, 1000, MIC_FULL_SCALE);
    result r3 = run(true, true, 5000, MIC_FULL_SCALE, 2500, MIC_FULL_SCALE);
    printf("voice: 1 kHz full scale %.0f Hz, 2.5 kHz full scale %.0f Hz (limited)\n", r1.peak_dev_hz, r3.peak_dev_hz);
    TEST_ASSERT_DOUBLE_WITHIN_MESSAGE(5000 * 0.05, 5000.0, r1.peak_dev_hz, "1 kHz");
    TEST_ASSERT_LESS_OR_EQUAL_DOUBLE_MESSAGE(5000 * 1.15, r3.peak_dev_hz, "the limiter");
}

/* A rig's emphasis gives its deviation at 1 kHz: its 1 kHz at the peak
 * deviation reads FM_RX_LEVEL_AT_DEVIATION through the RX de-emphasis, as
 * with none, and nothing clips. (A rig: the voice TX chain at 2.5 kHz.) */
static void test_rx_deemphasis_reference(void)
{
    end rig = { true, true, 2500 }, rx = { false, true, 2500 };
    result r = run_link(rig, rx, MIC_FULL_SCALE, 1000, MIC_FULL_SCALE);
    printf("rig with emphasis, 1 kHz at the deviation, into de-emphasis: RX rms %.3f, %u clipped\n",
           r.rx_rms, r.rx_clipped);
    TEST_ASSERT_DOUBLE_WITHIN_MESSAGE(0.03, FM_RX_LEVEL_AT_DEVIATION / sqrt(2), r.rx_rms, "RX level");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0, r.rx_clipped, "clipped");
}

/* Two sBitx with both emphases on, data: flat (test_data_flat), and this
 * much down. */
static void test_data_emphasis_loss(void)
{
    double off = run(false, false, 2500, DATA_FULL_SCALE, 1000, 0.5).rx_rms;
    double on = run(false, true, 2500, DATA_FULL_SCALE, 1000, 0.5).rx_rms;
    printf("data, both emphases on: %+.2f dB against off\n", db(on / off));
    TEST_ASSERT_DOUBLE_WITHIN_MESSAGE(0.2, -FM_DATA_EMPHASIS_LOSS_DB, db(on / off), "loss");
}

/* A far end deviating past twice the profile's deviation clips, and the
 * stats give its deviation; at the deviation nothing clips. */
static void test_rx_clip_stats(void)
{
    end loud = { false, false, 6000 }, rx = { false, false, 2500 };
    result r = run_link(loud, rx, DATA_FULL_SCALE, 1000, DATA_FULL_SCALE);
    double dev = r.rx_peak / FM_RX_LEVEL_AT_DEVIATION * 2500;
    printf("6 kHz into a 2.5 kHz RX: %u clipped, peak %.2f (%.0f Hz)\n", r.rx_clipped, r.rx_peak, dev);
    TEST_ASSERT_TRUE_MESSAGE(r.rx_clipped > 0, "clipped");
    TEST_ASSERT_DOUBLE_WITHIN_MESSAGE(6000 * 0.05, 6000.0, dev, "the far end's deviation");

    r = run(false, false, 2500, DATA_FULL_SCALE, 1000, DATA_FULL_SCALE);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0, r.rx_clipped, "at the deviation");
}

/* A Gaussian sample (Box-Muller, a fixed LCG so the test repeats). */
static double gauss(void)
{
    static uint64_t x = 12345;
    x = x * 6364136223846793005ULL + 1442695040888963407ULL;
    double u1 = ((x >> 11) + 1.0) / 9007199254740993.0;
    x = x * 6364136223846793005ULL + 1442695040888963407ULL;
    double u2 = (x >> 11) / 9007199254740992.0;
    return sqrt(-2.0 * log(u1)) * cos(2.0 * M_PI * u2);
}

/* A block of an FM carrier (a 1 kHz tone at 2.5 kHz deviation) at snr_db
 * over complex noise; snr_db < -100 is noise alone. */
static void carrier_block(complexf *iq, double snr_db)
{
    double a = snr_db < -100 ? 0.0 : pow(10.0, snr_db / 20.0), sigma = sqrt(0.5);
    double ph = 0.0;
    for (int i = 0; i < BLOCK; i++)
    {
        ph += 2 * M_PI * 2500.0 * sin(2 * M_PI * 1000.0 * i / FS) / FS;
        iq[i].i = (float) (a * cos(ph) + sigma * gauss());
        iq[i].q = (float) (a * sin(ph) + sigma * gauss());
    }
}

/* Noise alone or a weak carrier is no carrier; one 10 dB over the noise
 * and more is. And with noise alone the discriminator spikes past full
 * scale, but none of it counts. */
static void test_carrier(void)
{
    static complexf iq[BLOCK];
    static const struct { double snr_db; bool carrier; } c[] = {
        { -200, false }, { 0, false }, { 3, false }, { 12, true }, { 20, true }, { 40, true },
    };
    for (size_t k = 0; k < sizeof c / sizeof c[0]; k++)
        for (int rep = 0; rep < 20; rep++)
        {
            carrier_block(iq, c[k].snr_db);
            TEST_ASSERT_EQUAL_MESSAGE(c[k].carrier, fm_audio_carrier((const float *) iq, BLOCK),
                                      c[k].snr_db < -100 ? "noise" : "carrier");
        }

    static float audio[BLOCK], temp[4 * BLOCK];
    fm_audio r = { 0 };
    fm_audio_rx_setup(&r, false, false, 2500, FS);
    complexf last = { 1, 0 };
    unsigned spikes = 0;
    for (int b = 0; b < 20; b++)
    {
        carrier_block(iq, -200);
        last = fmdemod_quadri_cf(iq, audio, BLOCK, temp, last);
        fm_audio_rx(&r, audio, audio, BLOCK, fm_audio_carrier((const float *) iq, BLOCK));
        for (int i = 0; i < BLOCK; i++)
            spikes += fabsf(audio[i]) >= FM_RX_CLIP;
    }
    size_t counted;
    unsigned clipped;
    float peak;
    fm_audio_rx_stats(&r, &counted, &clipped, &peak);
    printf("noise alone: %u samples at full scale, %zu counted\n", spikes, counted);
    TEST_ASSERT_TRUE_MESSAGE(spikes > 0, "noise clips");
    TEST_ASSERT_EQUAL_MESSAGE(0, counted, "counted");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0, clipped, "clipped");
}

static void test_deviation_defaults(void)
{
    TEST_ASSERT_EQUAL_UINT(FM_DEVIATION_VOICE_DEFAULT_HZ, fm_audio_deviation(true, 0));
    TEST_ASSERT_EQUAL_UINT(FM_DEVIATION_DATA_DEFAULT_HZ, fm_audio_deviation(false, 0));
    TEST_ASSERT_EQUAL_UINT(3000, fm_audio_deviation(false, 3000));
    TEST_ASSERT_EQUAL_UINT(FM_DEVIATION_MIN_HZ, fm_audio_deviation(true, 1));
    TEST_ASSERT_EQUAL_UINT(FM_DEVIATION_MAX_HZ, fm_audio_deviation(true, 100000));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_data_full_scale_is_the_deviation);
    RUN_TEST(test_data_flat);
    RUN_TEST(test_emphasis);
    RUN_TEST(test_voice_limiter);
    RUN_TEST(test_rx_deemphasis_reference);
    RUN_TEST(test_data_emphasis_loss);
    RUN_TEST(test_rx_clip_stats);
    RUN_TEST(test_carrier);
    RUN_TEST(test_deviation_defaults);
    return UNITY_END();
}
