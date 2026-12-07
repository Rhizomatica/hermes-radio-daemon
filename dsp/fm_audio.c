/* fm_audio - the audio side of the sBitx FM path (see fm_audio.h).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "fm_audio.h"

#include <complex.h>
#include <math.h>

/* The two sections of a 4th-order Butterworth, and a 2nd-order one. */
#define BUTTER4_Q0 0.54119610014619698
#define BUTTER4_Q1 1.30656296487637652
#define BUTTER2_Q  0.70710678118654752

static void bq_pass(fm_biquad *b)
{
    *b = (fm_biquad) { .b0 = 1.0 };
}

/* RBJ cookbook low-pass and high-pass (bilinear, prewarped at f0). */
static void bq_lowpass(fm_biquad *b, double f0, double q, unsigned rate)
{
    double w = 2.0 * M_PI * f0 / rate, c = cos(w), al = sin(w) / (2.0 * q), a0 = 1.0 + al;
    *b = (fm_biquad) { .b0 = (1.0 - c) / 2.0 / a0, .b1 = (1.0 - c) / a0, .b2 = (1.0 - c) / 2.0 / a0,
                       .a1 = -2.0 * c / a0, .a2 = (1.0 - al) / a0 };
}

static void bq_highpass(fm_biquad *b, double f0, double q, unsigned rate)
{
    double w = 2.0 * M_PI * f0 / rate, c = cos(w), al = sin(w) / (2.0 * q), a0 = 1.0 + al;
    *b = (fm_biquad) { .b0 = (1.0 + c) / 2.0 / a0, .b1 = -(1.0 + c) / a0, .b2 = (1.0 + c) / 2.0 / a0,
                       .a1 = -2.0 * c / a0, .a2 = (1.0 - al) / a0 };
}

/* 1st-order high-pass (bilinear, prewarped at f0). */
static void bq_highpass1(fm_biquad *b, double f0, unsigned rate)
{
    double k = tan(M_PI * f0 / rate);
    *b = (fm_biquad) { .b0 = 1.0 / (1.0 + k), .b1 = -1.0 / (1.0 + k), .a1 = (k - 1.0) / (k + 1.0) };
}

/* (1 + s tz) / (1 + s tp), bilinear. Pre-emphasis: tz = 750 us, tp at the
 * shelf; de-emphasis: the two swapped, its exact inverse. */
static void bq_shelf1(fm_biquad *b, double tz, double tp, unsigned rate)
{
    double k = 2.0 * rate, a0 = 1.0 + tp * k;
    *b = (fm_biquad) { .b0 = (1.0 + tz * k) / a0, .b1 = (1.0 - tz * k) / a0, .a1 = (1.0 - tp * k) / a0 };
}

static double bq_mag(const fm_biquad *b, double f, unsigned rate)
{
    double complex z1 = cexp(-I * 2.0 * M_PI * f / rate), z2 = z1 * z1;
    return cabs((b->b0 + b->b1 * z1 + b->b2 * z2) / (1.0 + b->a1 * z1 + b->a2 * z2));
}

static void bq_scale(fm_biquad *b, double g)
{
    b->b0 *= g;
    b->b1 *= g;
    b->b2 *= g;
}

static inline double bq_run(fm_biquad *b, double x)
{
    double y = b->b0 * x + b->z1;   /* transposed direct form II */
    b->z1 = b->b1 * x - b->a1 * y + b->z2;
    b->z2 = b->b2 * x - b->a2 * y;
    return y;
}

unsigned fm_audio_deviation(bool voice, unsigned configured_hz)
{
    unsigned d = configured_hz ? configured_hz
                               : (voice ? FM_DEVIATION_VOICE_DEFAULT_HZ : FM_DEVIATION_DATA_DEFAULT_HZ);
    if (d < FM_DEVIATION_MIN_HZ)
        d = FM_DEVIATION_MIN_HZ;
    if (d > FM_DEVIATION_MAX_HZ)
        d = FM_DEVIATION_MAX_HZ;
    return d;
}

/* The filters common to TX and RX; pre picks the emphasis' direction. */
static void setup_chain(fm_audio *f, bool voice, bool emphasis, unsigned rate, bool pre)
{
    if (emphasis)
    {
        double tp = 1.0 / (2.0 * M_PI * FM_EMPHASIS_SHELF_HZ);
        if (pre)
            bq_shelf1(&f->emph, FM_EMPHASIS_TAU_S, tp, rate);
        else
            bq_shelf1(&f->emph, tp, FM_EMPHASIS_TAU_S, rate);
        /* data TX at the band's top, so full scale is the peak deviation */
        double ref = (pre && !voice) ? FM_DATA_TOP_HZ : FM_EMPHASIS_REF_HZ;
        bq_scale(&f->emph, 1.0 / bq_mag(&f->emph, ref, rate));
    }
    else
        bq_pass(&f->emph);

    double lp = voice ? FM_VOICE_LOWPASS_HZ : FM_DATA_LOWPASS_HZ;
    if (voice)
        bq_highpass(&f->hp, FM_VOICE_HIGHPASS_HZ, BUTTER2_Q, rate);
    else
        bq_highpass1(&f->hp, FM_DATA_HIGHPASS_HZ, rate);
    bq_lowpass(&f->lp[0], lp, BUTTER4_Q0, rate);
    bq_lowpass(&f->lp[1], lp, BUTTER4_Q1, rate);
}

static bool same(const fm_audio *f, bool voice, bool emphasis, unsigned dev, unsigned rate, double fs)
{
    return f->rate == rate && f->voice == voice && f->emphasis == emphasis &&
           f->deviation_hz == dev && f->full_scale == fs;
}

void fm_audio_tx_setup(fm_audio *f, bool voice, bool emphasis, unsigned deviation_hz,
                       unsigned rate, double full_scale)
{
    unsigned dev = fm_audio_deviation(voice, deviation_hz);
    if (same(f, voice, emphasis, dev, rate, full_scale))
        return;
    *f = (fm_audio) { .voice = voice, .emphasis = emphasis, .deviation_hz = dev, .rate = rate,
                      .full_scale = full_scale };
    setup_chain(f, voice, emphasis, rate, true);
    /* full scale in, the peak deviation out: x deviates x * rate / 2 Hz */
    f->gain = (double) dev / (rate / 2.0) / full_scale;
    /* voice: the limiter after the pre-emphasis, at full scale */
    f->limit = voice ? full_scale : 0.0;
}

void fm_audio_rx_setup(fm_audio *f, bool voice, bool emphasis, unsigned deviation_hz, unsigned rate)
{
    unsigned dev = fm_audio_deviation(voice, deviation_hz);
    if (same(f, voice, emphasis, dev, rate, 0.0))
        return;
    *f = (fm_audio) { .voice = voice, .emphasis = emphasis, .deviation_hz = dev, .rate = rate };
    setup_chain(f, voice, emphasis, rate, false);
    /* the discriminator reads K 2 pi f / rate: the peak deviation to the level */
    f->gain = FM_RX_LEVEL_AT_DEVIATION * rate / (2.0 * M_PI * dev * FM_DISCRIMINATOR_K);
}

void fm_audio_tx(fm_audio *f, const float *in, float *out, size_t n)
{
    for (size_t i = 0; i < n; i++)
    {
        double x = bq_run(&f->hp, bq_run(&f->emph, in[i]));
        if (f->limit > 0.0)
            x = x > f->limit ? f->limit : (x < -f->limit ? -f->limit : x);
        x = bq_run(&f->lp[1], bq_run(&f->lp[0], x));
        out[i] = (float) (x * f->gain);
    }
}

void fm_audio_rx(fm_audio *f, const float *in, float *out, size_t n, bool carrier)
{
    for (size_t i = 0; i < n; i++)
    {
        double x = bq_run(&f->lp[1], bq_run(&f->lp[0], bq_run(&f->hp, bq_run(&f->emph, in[i]))));
        float y = (float) (x * f->gain), a = fabsf(y);
        if (carrier && a > f->peak)
            f->peak = a;
        if (a > FM_RX_CLIP)
        {
            if (carrier)
                f->clipped++;
            y = y > 0 ? FM_RX_CLIP : -FM_RX_CLIP;
        }
        out[i] = y;
    }
    if (carrier)
        f->counted += n;
}

void fm_audio_rx_stats(fm_audio *f, size_t *counted, unsigned *clipped, float *peak)
{
    *counted = f->counted;
    *clipped = f->clipped;
    *peak = f->peak;
    f->counted = 0;
    f->clipped = 0;
    f->peak = 0.0f;
}

bool fm_audio_carrier(const float *iq, size_t n)
{
    double sum = 0.0, sum2 = 0.0;
    for (size_t i = 0; i < n; i++)
    {
        double p = (double) iq[2 * i] * iq[2 * i] + (double) iq[2 * i + 1] * iq[2 * i + 1];
        sum += p;
        sum2 += p * p;
    }
    if (n == 0 || sum <= 0.0)
        return false;
    double mean = sum / n, var = sum2 / n - mean * mean;
    return var < FM_CARRIER_ENVELOPE_VAR * mean * mean;
}

double fm_audio_response(const fm_audio *f, double freq_hz)
{
    return f->gain * bq_mag(&f->emph, freq_hz, f->rate) * bq_mag(&f->hp, freq_hz, f->rate) *
           bq_mag(&f->lp[0], freq_hz, f->rate) * bq_mag(&f->lp[1], freq_hz, f->rate);
}
