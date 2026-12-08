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

/* M2M4 reads the channel's SNR within a dB, an FM carrier's included, and
 * noise alone as no carrier. */
static void test_snr_estimate(void)
{
    static complexf iq[BLOCK];
    static const double snr[] = { 3, 6, 10, 15, 20 };
    for (size_t k = 0; k < sizeof snr / sizeof snr[0]; k++)
    {
        double sum = 0.0;
        const int reps = 40;
        for (int rep = 0; rep < reps; rep++)
        {
            carrier_block(iq, snr[k]);
            sum += fm_snr_db((const float *) iq, BLOCK);
        }
        TEST_ASSERT_DOUBLE_WITHIN_MESSAGE(1.0, snr[k], sum / reps, "the SNR read");
    }
    carrier_block(iq, -200);
    TEST_ASSERT_TRUE(fm_snr_db((const float *) iq, BLOCK) < 0.0);
}

/* Blocks of a station at snr_db (or noise, -200) through the squelch;
 * returns whether it ended open, and the last block's output RMS for
 * audio of 1.0 in. */
static bool squelch_blocks(fm_squelch *q, double snr_db, int blocks, double *rms)
{
    static complexf iq[BLOCK];
    static float audio[BLOCK];
    bool open = false;
    for (int b = 0; b < blocks; b++)
    {
        carrier_block(iq, snr_db);
        for (int i = 0; i < BLOCK; i++)
            audio[i] = 1.0f;
        open = fm_squelch_run(q, (const float *) iq, audio, audio, BLOCK);
    }
    double e = 0.0;
    for (int i = 0; i < BLOCK; i++)
        e += audio[i] * audio[i];
    *rms = sqrt(e / BLOCK);
    return open;
}

/* Closed on noise (the audio muted), open on a station over the level
 * (the audio through), held open by the hysteresis just under it, closed
 * again only after the hang once the station goes. */
static void test_squelch(void)
{
    fm_squelch q = { 0 };
    double rms;
    int block_ms_x100 = (int) (100000.0 * BLOCK / FS);  /* a block, in 1/100 ms */
    int hang_blocks = (int) (FM_SQUELCH_HANG_S * 100000.0 / block_ms_x100);

    fm_squelch_setup(&q, 10, 0.0, 2500, FS);
    TEST_ASSERT_FALSE(squelch_blocks(&q, -200, 20, &rms));
    TEST_ASSERT_DOUBLE_WITHIN(1e-6, 0.0, rms);

    TEST_ASSERT_TRUE_MESSAGE(squelch_blocks(&q, 15, 10, &rms), "a station 5 dB over the level");
    TEST_ASSERT_DOUBLE_WITHIN(1e-6, 1.0, rms);

    TEST_ASSERT_TRUE_MESSAGE(squelch_blocks(&q, 9, 40, &rms), "1 dB under the level, within the hysteresis");

    TEST_ASSERT_TRUE_MESSAGE(squelch_blocks(&q, -200, hang_blocks / 2, &rms), "within the hang");
    TEST_ASSERT_FALSE_MESSAGE(squelch_blocks(&q, -200, hang_blocks + 10, &rms), "after the hang");
    TEST_ASSERT_DOUBLE_WITHIN(1e-6, 0.0, rms);

    /* a station under the level never opens it */
    TEST_ASSERT_FALSE(squelch_blocks(&q, 6, 40, &rms));
}

/* The CTCSS tone takes FM_CTCSS_SHARE of the deviation, the voice the
 * rest, so a full-scale mic never deviates past the peak; data never
 * sends one, nor does a value out of the tones' range. */
static void test_ctcss_tx(void)
{
    static float in[N], out[N];
    fm_audio t = { 0 };
    const double tone = 88.5;
    fm_audio_tx_setup(&t, true, true, 5000, FS, MIC_FULL_SCALE);
    fm_audio_tx_ctcss(&t, tone);
    for (int i = 0; i < N; i++)
        in[i] = (float) (MIC_FULL_SCALE * sin(2 * M_PI * 1000.0 * i / FS));
    for (int i = 0; i < N; i += BLOCK)
        fm_audio_tx(&t, in + i, out + i, BLOCK);

    double ci = 0, cq = 0, peak = 0;
    for (int i = SETTLE; i < N; i++)
    {
        ci += out[i] * cos(2 * M_PI * tone * i / FS);
        cq += out[i] * sin(2 * M_PI * tone * i / FS);
        if (fabs(out[i]) > peak)
            peak = fabs(out[i]);
    }
    double tone_dev = 2 * sqrt(ci * ci + cq * cq) / (N - SETTLE) * FS / 2.0;
    TEST_ASSERT_DOUBLE_WITHIN_MESSAGE(10.0, FM_CTCSS_SHARE * 5000, tone_dev, "the tone's deviation");
    TEST_ASSERT_TRUE_MESSAGE(peak * FS / 2.0 <= 5000 * 1.02, "voice and tone within the peak deviation");

    fm_audio d = { 0 };
    fm_audio_tx_setup(&d, false, false, 2500, FS, DATA_FULL_SCALE);
    fm_audio_tx_ctcss(&d, tone);
    TEST_ASSERT_EQUAL_DOUBLE(0.0, d.ctcss_hz);
    fm_audio_tx_ctcss(&t, 885);
    TEST_ASSERT_EQUAL_DOUBLE(0.0, t.ctcss_hz);
}

/* Seconds of a voice transmission (a 1 kHz tone, sent with tx_tone or
 * none) received at snr_db, through the tone squelch set for rx_tone.
 * Returns how long it took to open, or -1 if it never did; *open_end says
 * whether it was open at the end. */
static double ctcss_link(double tx_tone, double rx_tone, double snr_db, double seconds, bool *open_end)
{
    static float in[BLOCK], tx[BLOCK], disc[BLOCK], audio[BLOCK], temp[4 * BLOCK];
    static complexf iq[BLOCK];
    fm_audio t = { 0 };
    fm_squelch q = { 0 };
    fm_audio_tx_setup(&t, true, true, 5000, FS, MIC_FULL_SCALE);
    fm_audio_tx_ctcss(&t, tx_tone);
    fm_squelch_setup(&q, 0, rx_tone, 5000, FS);
    float phase = 0;
    complexf last = { 1, 0 };
    double a = pow(10.0, snr_db / 20.0), sigma = sqrt(0.5), opened = -1;
    int blocks = (int) (seconds * FS / BLOCK);
    for (int b = 0; b < blocks; b++)
    {
        for (int i = 0; i < BLOCK; i++)
            in[i] = (float) (0.5 * sin(2 * M_PI * 1000.0 * (b * BLOCK + i) / FS));
        fm_audio_tx(&t, in, tx, BLOCK);
        phase = fmmod_fc(tx, iq, BLOCK, phase);
        for (int i = 0; i < BLOCK; i++)
        {
            iq[i].i = (float) (a * iq[i].i + sigma * gauss());
            iq[i].q = (float) (a * iq[i].q + sigma * gauss());
            audio[i] = 1.0f;
        }
        last = fmdemod_quadri_cf(iq, disc, BLOCK, temp, last);
        if (fm_squelch_run(&q, (const float *) iq, disc, audio, BLOCK) && opened < 0)
            opened = (double) (b + 1) * BLOCK / FS;
    }
    *open_end = q.open;
    return opened;
}

/* The tone squelch opens on its tone within 0.6 s, a weak signal
 * included, and never on the nearest standard tone, on no tone, or on
 * noise alone. */
static void test_ctcss_rx(void)
{
    bool open;
    double t = ctcss_link(67.0, 67.0, 20, 2.0, &open);
    TEST_ASSERT_TRUE_MESSAGE(open, "its tone");
    TEST_ASSERT_TRUE_MESSAGE(t > 0 && t < 0.6, "open within 0.6 s");
    TEST_ASSERT_TRUE_MESSAGE(ctcss_link(254.1, 254.1, 8, 2.0, &open) > 0 && open, "a weak signal");
    static const double pairs[][2] = { { 69.3, 67.0 }, { 67.0, 69.3 }, { 250.3, 254.1 }, { 254.1, 250.3 },
                                       { 156.7, 159.8 }, { 159.8, 162.2 } };
    for (size_t k = 0; k < sizeof pairs / sizeof pairs[0]; k++)
        for (int rep = 0; rep < 3; rep++)
            TEST_ASSERT_TRUE_MESSAGE(ctcss_link(pairs[k][0], pairs[k][1], 20, 2.0, &open) < 0, "the nearest tone");
    for (int rep = 0; rep < 5; rep++)
    {
        t = ctcss_link(67.0, 67.0, 12, 2.0, &open);
        TEST_ASSERT_TRUE_MESSAGE(t > 0 && t < 0.6 && open, "its tone, again");
    }
    TEST_ASSERT_TRUE_MESSAGE(ctcss_link(0.0, 67.0, 20, 2.0, &open) < 0, "no tone");
    TEST_ASSERT_TRUE_MESSAGE(ctcss_link(67.0, 67.0, -200, 2.0, &open) < 0, "noise alone");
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
    RUN_TEST(test_snr_estimate);
    RUN_TEST(test_squelch);
    RUN_TEST(test_ctcss_tx);
    RUN_TEST(test_ctcss_rx);
    RUN_TEST(test_deviation_defaults);
    return UNITY_END();
}
