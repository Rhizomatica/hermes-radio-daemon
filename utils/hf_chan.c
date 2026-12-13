/* hf_chan - a recording through one of the simulated HF channels
 * (hf_channel.h), with white noise at an SNR in 3 kHz: one harness and one
 * SNR for every modem compared (WALE, Mercury's modes), file in, file out.
 *
 *   hf_chan [-c channel] [-s snr_db] [-o offset_hz] [-r seed]
 *           [-l lead_s] [-t tail_s] [-g ref.raw] IN.raw OUT.raw
 *       -c a preset (default awgn; -c list prints them); -s SNR in 3 kHz
 *       (default 0); -o a carrier offset; -r the seed of the fading and the
 *       noise (default 1); -l, -t noise before and after (default 0.5 and
 *       4 s); -g the file the signal's power is measured on (default IN:
 *       give the bare transmission, without silence).
 *
 * Audio: mono signed 16-bit, native byte order, 8 kHz, in and out. OUT is
 * scaled so its peak is a quarter of full scale (an SNR is a ratio).
 *
 * The SNR: the signal's mean power over the noise's in 3 kHz, the noise
 * white over the whole 4 kHz (as utils/wale_sim.c). The channel acts on
 * the analytic signal (a Hilbert transformer), so a path's delay and its
 * complex fading apply to every frequency of the passband alike, as on a
 * real channel; the output is its real part.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <complex.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hf_channel.h"

#define RATE            8000.0
/* the SNR's bandwidth, against the noise's whole band (fs / 2) */
#define SNR_BW_HZ       3000.0
#define NYQUIST_HZ      (RATE / 2.0)
/* the Hilbert transformer: odd length, Hamming window */
#define HILBERT_TAPS    255
#define HAMMING_A0      0.54
#define HAMMING_A1      0.46
#define LEAD_S_DEFAULT  0.5
#define TAIL_S_DEFAULT  4.0
#define PAD_S_MAX       60.0
#define OUT_PEAK        0.25    /* of full scale */
#define S16_FULL_SCALE  32767.0
#define DB_PER_DECADE   10.0

static void usage(void)
{
    fprintf(stderr, "usage: hf_chan [-c channel|list] [-s snr_db] [-o offset_hz] [-r seed]\n"
                    "               [-l lead_s] [-t tail_s] [-g ref.raw] IN.raw OUT.raw\n");
    exit(2);
}

static double arg_double(const char *s, double lo, double hi)
{
    char *end;
    double v = strtod(s, &end);
    if (*s == '\0' || *end != '\0' || v < lo || v > hi)
        usage();
    return v;
}

/* A whole file of s16 samples, as doubles. */
static double *read_raw(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f)
    {
        perror(path);
        exit(1);
    }
    size_t cap = 1u << 16, len = 0;
    double *x = malloc(cap * sizeof(*x));
    int16_t s;
    while (x && fread(&s, sizeof(s), 1, f) == 1)
    {
        if (len == cap)
            x = realloc(x, (cap *= 2) * sizeof(*x));
        if (x)
            x[len++] = s / S16_FULL_SCALE;
    }
    fclose(f);
    if (!x || !len)
    {
        fprintf(stderr, "%s: no audio\n", path);
        exit(1);
    }
    *n = len;
    return x;
}

static double mean_power(const double *x, size_t n)
{
    double p = 0.0;
    for (size_t i = 0; i < n; i++)
        p += x[i] * x[i];
    return p / (double) n;
}

int main(int argc, char **argv)
{
    const char *chan = "awgn", *ref = NULL;
    double snr_db = 0.0, offset = 0.0, lead = LEAD_S_DEFAULT, tail = TAIL_S_DEFAULT;
    unsigned seed = 1;
    int c;
    while ((c = getopt(argc, argv, "c:s:o:r:l:t:g:")) != -1)
        switch (c)
        {
        case 'c': chan = optarg; break;
        case 's': snr_db = arg_double(optarg, -100.0, 100.0); break;
        case 'o': offset = arg_double(optarg, -NYQUIST_HZ, NYQUIST_HZ); break;
        case 'r': seed = (unsigned) arg_double(optarg, 0.0, 4294967295.0); break;
        case 'l': lead = arg_double(optarg, 0.0, PAD_S_MAX); break;
        case 't': tail = arg_double(optarg, 0.0, PAD_S_MAX); break;
        case 'g': ref = optarg; break;
        default: usage();
        }
    if (!strcmp(chan, "list"))
    {
        hf_channel_print_presets(stdout);
        return 0;
    }
    if (optind + 2 != argc)
        usage();

    size_t n_in, n_ref;
    double *in = read_raw(argv[optind], &n_in);
    double p_sig;
    if (ref)
    {
        double *r = read_raw(ref, &n_ref);
        p_sig = mean_power(r, n_ref);
        free(r);
    }
    else
        p_sig = mean_power(in, n_in);

    srand(seed);
    hf_channel ch;
    if (hf_channel_init(&ch, chan, RATE) < 0)
    {
        fprintf(stderr, "unknown channel %s; -c list\n", chan);
        return 2;
    }

    /* the input padded with silence, then its analytic signal */
    const size_t n_lead = (size_t) (lead * RATE), n_tail = (size_t) (tail * RATE);
    const size_t n = n_lead + n_in + n_tail, half = (HILBERT_TAPS - 1) / 2;
    double complex *a = calloc(n, sizeof(*a));
    double *y = malloc(n * sizeof(*y));
    double h[HILBERT_TAPS];
    if (!a || !y)
        return 1;
    for (int k = 0; k < HILBERT_TAPS; k++)
    {
        int m = k - (int) half;
        double w = HAMMING_A0 - HAMMING_A1 * cos(2.0 * M_PI * k / (HILBERT_TAPS - 1));
        h[k] = (m % 2) ? 2.0 / (M_PI * m) * w : 0.0;
    }
    for (size_t i = 0; i < n; i++)
    {
        double re = i >= n_lead && i < n_lead + n_in ? in[i - n_lead] : 0.0, im = 0.0;
        for (int k = 0; k < HILBERT_TAPS; k++)
        {
            long j = (long) i + (long) half - k;   /* centred: no delay */
            if (j >= (long) n_lead && j < (long) (n_lead + n_in))
                im += h[k] * in[j - (long) n_lead];
        }
        a[i] = re + I * im;
    }

    /* the channel, the offset, the noise */
    const double sigma = sqrt(p_sig / pow(10.0, snr_db / DB_PER_DECADE) * NYQUIST_HZ / SNR_BW_HZ);
    double peak = 0.0;
    for (size_t i = 0; i < n; i++)
    {
        double complex x = a[i], xd = i >= (size_t) ch.delay ? a[i - (size_t) ch.delay] : 0;
        double complex o = hf_channel_out(&ch, i, x, xd) * cexp(I * 2.0 * M_PI * offset * (double) i / RATE);
        y[i] = creal(o) + sigma * hf_channel_gauss();
        if (fabs(y[i]) > peak)
            peak = fabs(y[i]);
    }

    FILE *f = fopen(argv[optind + 1], "wb");
    if (!f)
    {
        perror(argv[optind + 1]);
        return 1;
    }
    const double g = peak > 0.0 ? OUT_PEAK / peak : 1.0;
    for (size_t i = 0; i < n; i++)
    {
        int16_t s = (int16_t) lrint(y[i] * g * S16_FULL_SCALE);
        if (fwrite(&s, sizeof(s), 1, f) != 1)
        {
            perror(argv[optind + 1]);
            return 1;
        }
    }
    if (fclose(f) != 0)
        return 1;
    fprintf(stderr, "%s, %.1f dB in 3 kHz, %+.1f Hz, seed %u: %.2f s\n", chan, snr_db, offset, seed, n / RATE);
    free(in);
    free(a);
    free(y);
    return 0;
}
