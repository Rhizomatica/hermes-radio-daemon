/* wale_audio - see wale_audio.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "wale_audio.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "wale_rx.h"

/* The low-pass, a Blackman-windowed sinc at the intermediate rate, cut at
 * 3.5 kHz with a 1 kHz transition: the signal (1800 +-1215 Hz, the RRC's
 * edge) passes flat and 8 kHz's Nyquist is past the stop band. A Blackman
 * window's transition spans about 5.5 / N of the rate: the taps are 6 times
 * the rate over the transition (288 at 48 kHz). */
#define CUTOFF_HZ        3500.0
#define TRANSITION_HZ    1000.0
#define BLACKMAN_SPAN    6.0
#define PCM_FULL_SCALE   32767.0
/* 8000 * 6 / 5 = 9600 */
#define RX_UP            6
#define RX_DOWN          5
_Static_assert(WALE_AUDIO_RATE * RX_UP / RX_DOWN == WALE_RX_RATE, "8 kHz times 6/5 is the receiver's rate");
_Static_assert(WALE_TX_RATE % WALE_AUDIO_RATE == 0, "the modulator's rate is a multiple of 8 kHz");
#define MS_PER_S         1000

struct wale_resampler {
    unsigned up, down, tpp;
    float *h;            /* up * tpp, phase p's taps at p, p + up, ... */
    float *hist;         /* 2 * tpp: the newest input at hist[pos + tpp - 1] */
    unsigned pos;
    unsigned phase;      /* intermediate index of the next output, past the newest input's */
};

static double blackman(double n, double len)
{
    return 0.42 - 0.5 * cos(2 * M_PI * n / (len - 1)) + 0.08 * cos(4 * M_PI * n / (len - 1));
}

wale_resampler *wale_resampler_new(unsigned up, unsigned down, double in_rate, double cutoff_hz)
{
    double mid = in_rate * up;
    if (!up || !down || in_rate <= 0 || cutoff_hz <= 0 || cutoff_hz >= mid / 2)
        return NULL;
    wale_resampler *r = calloc(1, sizeof *r);
    if (!r)
        return NULL;
    r->up = up;
    r->down = down;
    r->tpp = (unsigned) ceil(BLACKMAN_SPAN * mid / TRANSITION_HZ / up);
    unsigned len = up * r->tpp;
    r->h = calloc(len, sizeof *r->h);
    r->hist = calloc(2 * r->tpp, sizeof *r->hist);
    if (!r->h || !r->hist)
    {
        wale_resampler_free(r);
        return NULL;
    }
    double fc = cutoff_hz / mid, centre = (len - 1) / 2.0;
    for (unsigned k = 0; k < len; k++)
    {
        double t = k - centre;
        double s = t == 0 ? 2 * fc : sin(2 * M_PI * fc * t) / (M_PI * t);
        /* gain up: the zeros stuffed between inputs take it away */
        r->h[k] = (float) (s * blackman(k, len) * up);
    }
    return r;
}

void wale_resampler_free(wale_resampler *r)
{
    if (!r)
        return;
    free(r->h);
    free(r->hist);
    free(r);
}

double wale_resampler_delay(const wale_resampler *r)
{
    return (r->up * r->tpp - 1) / 2.0 / r->down;
}

size_t wale_resample(wale_resampler *r, const float *in, size_t n, float *out, size_t max)
{
    size_t m = 0;
    for (size_t i = 0; i < n; i++)
    {
        /* the newest input at hist[pos + tpp - 1], the copy keeping it contiguous */
        r->hist[r->pos] = r->hist[r->pos + r->tpp] = in[i];
        r->pos = (r->pos + 1) % r->tpp;
        const float *x = r->hist + r->pos;      /* x[tpp - 1] newest, x[0] oldest */
        /* outputs whose intermediate index falls on this input's up slots */
        while (r->phase < r->up)
        {
            float acc = 0;
            const float *h = r->h + r->phase;
            for (unsigned j = 0; j < r->tpp; j++)
                acc += h[j * r->up] * x[r->tpp - 1 - j];
            if (m < max)
                out[m++] = acc;
            r->phase += r->down;
        }
        r->phase -= r->up;
    }
    return m;
}

wale_resampler *wale_rx_resampler_new(void)
{
    return wale_resampler_new(RX_UP, RX_DOWN, WALE_AUDIO_RATE, CUTOFF_HZ);
}

int16_t *wale_render_8k(const wale_tx_opts *o, const uint8_t (*pdus)[WALE_PDU_OCTETS], size_t n_pdus,
                        double peak, unsigned tail_ms, size_t *n_out)
{
    *n_out = 0;
    size_t n_sym = wale_tx_symbol_count(o, n_pdus);
    if (!n_sym || peak <= 0 || peak > 1)
        return NULL;
    uint8_t *sym = malloc(n_sym);
    size_t n48 = wale_modulated_len(n_sym);
    float *x48 = malloc(n48 * sizeof *x48);
    size_t n8_max = n48 / (WALE_TX_RATE / WALE_AUDIO_RATE) + 1;
    size_t tail = (size_t) tail_ms * WALE_AUDIO_RATE / MS_PER_S;
    float *x8 = malloc(n8_max * sizeof *x8);
    int16_t *pcm = malloc((n8_max + tail) * sizeof *pcm);
    wale_resampler *r = wale_resampler_new(1, WALE_TX_RATE / WALE_AUDIO_RATE, WALE_TX_RATE, CUTOFF_HZ);
    int16_t *ret = NULL;
    if (!sym || !x48 || !x8 || !pcm || !r)
        goto out;
    if (wale_tx_symbols(o, pdus, n_pdus, sym, n_sym) != n_sym || wale_modulate(sym, n_sym, x48, n48) != n48)
        goto out;
    size_t n8 = wale_resample(r, x48, n48, x8, n8_max);
    float top = 0;
    for (size_t i = 0; i < n8; i++)
        top = fmaxf(top, fabsf(x8[i]));
    if (top <= 0)
        goto out;
    double g = peak * PCM_FULL_SCALE / top;
    for (size_t i = 0; i < n8; i++)
        pcm[i] = (int16_t) lrint(x8[i] * g);
    memset(pcm + n8, 0, tail * sizeof *pcm);
    *n_out = n8 + tail;
    ret = pcm;
    pcm = NULL;
out:
    free(sym);
    free(x48);
    free(x8);
    free(pcm);
    wale_resampler_free(r);
    return ret;
}
