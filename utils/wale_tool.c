/* wale_tool - WALE (4G ALE) transmissions, offline, through radiod's WALE
 * transmit chain (modem/wale_tx.c).
 *
 *   wale_tool gen [-f] [-c blocks] [-t blocks] [-n pdus] [-r rate] OUT.raw
 *       a transmission: Deep WALE, or Fast with -f; -c capture probe blocks
 *       (an asynchronous call) or -t TLC blocks; -n test PDUs (default 1),
 *       each 10 octets counting up from its number, then its CRC.
 *   wale_tool rx [-n pdus] [-v] IN.raw
 *       receive a file at 8 kHz (as gen -r 8000 writes it, after a channel:
 *       utils/hf_chan.c): prints 1 if the n test PDUs gen sends (default 1)
 *       were all decoded right, else 0; -v a line per event on stderr.
 *
 * Audio: mono signed 16-bit, native byte order, at 48 kHz, or 8 kHz with
 * -r 8000 (as modem_audio and the RTP stream carry it; the signal is
 * 180-3420 Hz, so a plain 6:1 decimation after a low-pass keeps it). Until
 * the PDUs of the link layer exist (phase 3), the PDUs are test patterns.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "wale_audio.h"
#include "wale_rx.h"
#include "wale_tables.h"
#include "wale_tx.h"

#define RATE_LOW        8000
#define DECIMATE        (WALE_TX_RATE / RATE_LOW)
/* the low-pass before the 6:1 decimation: a windowed sinc at 3.7 kHz */
#define DECIM_CUTOFF_HZ 3700.0
#define DECIM_TAPS      121
/* the Hamming window's coefficients */
#define HAMMING_A0      0.54
#define HAMMING_A1      0.46
#define S16_FULL_SCALE  32767.0
#define BLOCKS_MAX      1000
/* rx: samples read and resampled at a time */
#define RX_CHUNK        4096

static void usage(void)
{
    fprintf(stderr, "usage: wale_tool gen [-f] [-c blocks] [-t blocks] [-n pdus] [-r 48000|8000] OUT.raw\n"
                    "       wale_tool rx [-n pdus] [-v] IN.raw\n");
    exit(2);
}

static unsigned arg_uint(const char *s, unsigned max)
{
    char *end;
    unsigned long v = strtoul(s, &end, 10);
    if (*s == '\0' || *end != '\0' || v > max)
        usage();
    return (unsigned) v;
}

static int16_t to_s16(double x)
{
    x *= S16_FULL_SCALE;
    return (int16_t) (x > S16_FULL_SCALE ? S16_FULL_SCALE : x < -S16_FULL_SCALE ? -S16_FULL_SCALE : lrint(x));
}

/* gen's test PDU number p */
static void test_pdu(unsigned p, uint8_t pdu[WALE_PDU_OCTETS])
{
    for (int i = 0; i < WALE_PDU_CRC_OCTET; i++)
        pdu[i] = (uint8_t) (p * WALE_PDU_CRC_OCTET + i);
    wale_crc_fill(pdu);
}

static int gen(int argc, char **argv)
{
    wale_tx_opts o = { .waveform = WALE_WAVEFORM_DEEP };
    unsigned n_pdus = 1, rate = WALE_TX_RATE;
    int c;
    while ((c = getopt(argc, argv, "fc:t:n:r:")) != -1)
        switch (c)
        {
        case 'f': o.waveform = WALE_WAVEFORM_FAST; break;
        case 'c': o.capture_blocks = arg_uint(optarg, BLOCKS_MAX); break;
        case 't': o.tlc_blocks = arg_uint(optarg, BLOCKS_MAX); break;
        case 'n': n_pdus = arg_uint(optarg, WALE_TX_MAX_PDUS); break;
        case 'r': rate = arg_uint(optarg, WALE_TX_RATE); break;
        default: usage();
        }
    if (optind + 1 != argc || n_pdus == 0 || (rate != WALE_TX_RATE && rate != RATE_LOW))
        usage();

    uint8_t pdus[WALE_TX_MAX_PDUS][WALE_PDU_OCTETS];
    for (unsigned p = 0; p < n_pdus; p++)
        test_pdu(p, pdus[p]);

    size_t n_sym = wale_tx_symbol_count(&o, n_pdus), len = wale_modulated_len(n_sym);
    uint8_t *sym = malloc(n_sym);
    float *audio = malloc(len * sizeof(*audio));
    int16_t *pcm = malloc(len * sizeof(*pcm));
    if (!sym || !audio || !pcm)
        return 1;
    if (wale_tx_symbols(&o, (const uint8_t (*)[WALE_PDU_OCTETS]) pdus, n_pdus, sym, n_sym) != n_sym ||
        wale_modulate(sym, n_sym, audio, len) != len)
        return 1;

    size_t n_out = 0;
    if (rate == WALE_TX_RATE)
        for (size_t i = 0; i < len; i++)
            pcm[n_out++] = to_s16(audio[i]);
    else
    {
        double h[DECIM_TAPS], sum = 0.0;
        for (int k = 0; k < DECIM_TAPS; k++)
        {
            double t = k - (DECIM_TAPS - 1) / 2.0, fc = DECIM_CUTOFF_HZ / WALE_TX_RATE;
            double sinc = t == 0.0 ? 2.0 * fc : sin(2.0 * M_PI * fc * t) / (M_PI * t);
            h[k] = sinc * (HAMMING_A0 - HAMMING_A1 * cos(2.0 * M_PI * k / (DECIM_TAPS - 1)));
            sum += h[k];
        }
        for (size_t i = 0; i < len; i += DECIMATE)
        {
            double y = 0.0;
            for (int k = 0; k < DECIM_TAPS; k++)
                if (i >= (size_t) k)
                    y += h[k] / sum * audio[i - (size_t) k];
            pcm[n_out++] = to_s16(y);
        }
    }

    FILE *f = fopen(argv[optind], "wb");
    if (!f || fwrite(pcm, sizeof(*pcm), n_out, f) != n_out || fclose(f) != 0)
    {
        perror(argv[optind]);
        return 1;
    }
    fprintf(stderr, "%s WALE, %u PDU(s): %zu symbols, %.3f s at %u Hz\n",
            o.waveform == WALE_WAVEFORM_FAST ? "Fast" : "Deep", n_pdus, n_sym,
            (double) n_out / rate, rate);
    free(sym);
    free(audio);
    free(pcm);
    return 0;
}

typedef struct {
    unsigned want, good, wrong;
    bool verbose;
} rx_count;

static void on_rx(const wale_rx_event *ev, void *user)
{
    rx_count *c = user;
    if (ev->kind == WALE_RX_PROBE)
    {
        if (c->verbose)
            fprintf(stderr, "capture probe at %.3f s\n", (double) ev->sample / WALE_RX_RATE);
        return;
    }
    uint8_t want[WALE_PDU_OCTETS];
    test_pdu(ev->index, want);
    bool right = ev->crc_ok && ev->index < c->want && !memcmp(ev->pdu, want, WALE_PDU_OCTETS);
    if (right)
        c->good++;
    else if (ev->crc_ok)
        c->wrong++;
    if (c->verbose)
        fprintf(stderr, "%s PDU %u at %.3f s, %+.1f Hz, %.1f dB: %s\n",
                ev->waveform == WALE_WAVEFORM_FAST ? "Fast" : "Deep", ev->index,
                (double) ev->sample / WALE_RX_RATE, ev->freq_hz, ev->snr_db,
                right ? "right" : ev->crc_ok ? "WRONG" : "CRC failed");
}

static int rx(int argc, char **argv)
{
    rx_count c = { .want = 1 };
    int o;
    while ((o = getopt(argc, argv, "n:v")) != -1)
        switch (o)
        {
        case 'n': c.want = arg_uint(optarg, WALE_TX_MAX_PDUS); break;
        case 'v': c.verbose = true; break;
        default: usage();
        }
    if (optind + 1 != argc || c.want == 0)
        usage();
    FILE *f = fopen(argv[optind], "rb");
    if (!f)
    {
        perror(argv[optind]);
        return 1;
    }
    wale_rx *r = wale_rx_new(on_rx, &c);
    wale_resampler *res = wale_rx_resampler_new();
    static int16_t pcm[RX_CHUNK];
    static float in[RX_CHUNK], out[RX_CHUNK * WALE_RX_RATE / RATE_LOW + 1];
    if (!r || !res)
        return 1;
    size_t n;
    while ((n = fread(pcm, sizeof(*pcm), RX_CHUNK, f)) > 0)
    {
        for (size_t i = 0; i < n; i++)
            in[i] = (float) (pcm[i] / S16_FULL_SCALE);
        size_t m = wale_resample(res, in, n, out, sizeof(out) / sizeof(out[0]));
        wale_rx_feed(r, out, m);
    }
    fclose(f);
    wale_rx_flush(r);
    wale_rx_free(r);
    wale_resampler_free(res);
    printf("%d\n", c.good == c.want && !c.wrong);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "gen"))
        return gen(argc - 1, argv + 1);
    if (argc >= 2 && !strcmp(argv[1], "rx"))
        return rx(argc - 1, argv + 1);
    usage();
}
