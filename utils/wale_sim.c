/* wale_sim - WALE (4G ALE) transmitter to receiver through a simulated HF
 * channel, for the performance tables of MIL-STD-188-141D (G-III for
 * Deep WALE, G-IV for Fast): the share of transmissions whose every PDU
 * is decoded right, at an SNR in 3 kHz.
 *
 *   wale_sim [-f] [-c channel] [-s snr_db] [-n trials] [-p pdus]
 *            [-o offset_hz] [-r seed] [-q]
 *       -f Fast WALE (default Deep); -c a channel preset (default awgn);
 *       -s SNR in 3 kHz (default 0); -n transmissions (default 20);
 *       -p PDUs a transmission (default 1); -o carrier offset (default 0);
 *       -q no line per trial.
 *   wale_sim -z [-n seconds] [-r seed]
 *       noise alone: counts false detections.
 *
 * The chain: wale_tx_symbols and wale_modulate at 48 kHz, as radiod sends
 * them; down to complex baseband at 9600 Hz; the channel (hf_channel.h)
 * and the offset; back up to 1800 Hz; white noise; wale_rx.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <complex.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hf_channel.h"
#include "wale_rx.h"
#include "wale_tx.h"

#define DECIMATE      (WALE_TX_RATE / WALE_RX_RATE)   /* 5 */
/* the low-pass before decimating the mixed-down signal: a windowed sinc
 * reaching 2.2 kHz (the signal is +-1620 Hz around the carrier) */
#define LP_HZ         2200.0
#define LP_TAPS       241
/* the noise's power in the 3 kHz of the SNR, against the whole 4.8 kHz of
 * a real signal at 9600 Hz */
#define SNR_BW_HZ     3000.0
#define NYQUIST_HZ    (WALE_RX_RATE / 2.0)
/* silence (noise) before and after a transmission */
#define LEAD_S        0.5
#define TAIL_S        0.5
/* capture probe blocks before the preamble, as an asynchronous call */
#define PROBE_BLOCKS  2
#define MAX_PDUS      WALE_TX_MAX_PDUS

typedef struct {
    uint8_t sent[MAX_PDUS][WALE_PDU_OCTETS];
    int n_pdus;
    int good;            /* PDUs decoded right */
    int bad;             /* PDUs decoded with a CRC that checks but the wrong content */
    int detections;      /* PDU events */
    double freq, snr;
} sim_state;

static void on_event(const wale_rx_event *ev, void *user)
{
    sim_state *s = user;
    if (ev->kind != WALE_RX_PDU)
        return;
    s->detections++;
    s->freq = ev->freq_hz;
    s->snr = ev->snr_db;
    if (!ev->crc_ok)
        return;
    if ((int) ev->index < s->n_pdus && !memcmp(ev->pdu, s->sent[ev->index], WALE_PDU_OCTETS))
        s->good++;
    else
        s->bad++;
}

static void usage(void)
{
    fprintf(stderr, "usage: wale_sim [-f] [-c channel] [-s snr_db] [-n trials] [-p pdus] [-o offset_hz] [-r seed] [-q]\n"
                    "       wale_sim -z [-n seconds] [-r seed]\nchannels:\n");
    hf_channel_print_presets(stderr);
}

/* The 48 kHz signal of a transmission to complex baseband at 9600 Hz. */
static double complex *to_baseband(const float *x, size_t n, size_t *out_n)
{
    static double lp[LP_TAPS];
    double e = 0.0;
    for (int k = 0; k < LP_TAPS; k++)
    {
        double t = k - (LP_TAPS - 1) / 2.0;
        double fc = LP_HZ / WALE_TX_RATE;
        double s = t == 0.0 ? 2.0 * fc : sin(2.0 * M_PI * fc * t) / (M_PI * t);
        double w = 0.42 - 0.5 * cos(2.0 * M_PI * k / (LP_TAPS - 1)) + 0.08 * cos(4.0 * M_PI * k / (LP_TAPS - 1));
        lp[k] = s * w;
        e += lp[k];
    }
    size_t m = n / DECIMATE;
    double complex *y = calloc(m, sizeof *y);
    const double w = 2.0 * M_PI * WALE_SUBCARRIER_HZ / WALE_TX_RATE;
    for (size_t j = 0; j < m; j++)
    {
        size_t c = j * DECIMATE;
        double complex acc = 0;
        for (int k = 0; k < LP_TAPS; k++)
        {
            long i = (long) c + k - (LP_TAPS - 1) / 2;
            if (i < 0 || (size_t) i >= n)
                continue;
            acc += lp[k] / e * x[i] * cexp(-I * w * (double) i);
        }
        y[j] = 2.0 * acc;   /* the real signal's half */
    }
    *out_n = m;
    return y;
}

int main(int argc, char **argv)
{
    bool fast = false, quiet = false, noise_only = false;
    const char *chan = "awgn";
    double snr_db = 0.0, offset = 0.0;
    int trials = 20, pdus = 1;
    unsigned seed = 1;
    int c;
    while ((c = getopt(argc, argv, "fc:s:n:p:o:r:qz")) != -1)
    {
        switch (c) {
        case 'f': fast = true; break;
        case 'c': chan = optarg; break;
        case 's': snr_db = atof(optarg); break;
        case 'n': trials = atoi(optarg); break;
        case 'p': pdus = atoi(optarg); break;
        case 'o': offset = atof(optarg); break;
        case 'r': seed = (unsigned) strtoul(optarg, NULL, 0); break;
        case 'q': quiet = true; break;
        case 'z': noise_only = true; break;
        default: usage(); return 2;
        }
    }
    if (pdus < 1 || pdus > MAX_PDUS || trials < 1 || !hf_channel_find(chan))
    {
        usage();
        return 2;
    }
    srand(seed);
    sim_state st = {0};

    if (noise_only)
    {
        /* unit-variance noise; the receiver's thresholds are level-free */
        wale_rx *rx = wale_rx_new(on_event, &st);
        enum { CHUNK = 960 };
        float buf[CHUNK];
        for (long done = 0; done < (long) trials * WALE_RX_RATE; done += CHUNK)
        {
            for (int i = 0; i < CHUNK; i++)
                buf[i] = (float) hf_channel_gauss();
            wale_rx_feed(rx, buf, CHUNK);
        }
        wale_rx_free(rx);
        printf("noise %d s: %d detections, %d with a CRC that checks\n", trials, st.detections, st.bad + st.good);
        return 0;
    }

    int ok = 0, found = 0, wrong = 0;
    wale_tx_opts o = { .waveform = fast ? WALE_WAVEFORM_FAST : WALE_WAVEFORM_DEEP, .capture_blocks = PROBE_BLOCKS };
    size_t nsym_max = wale_tx_symbol_count(&o, (size_t) pdus);
    uint8_t *sym = malloc(nsym_max);
    float *tx = malloc(wale_modulated_len(nsym_max) * sizeof *tx);
    for (int t = 0; t < trials; t++)
    {
        memset(&st, 0, sizeof st);
        st.n_pdus = pdus;
        for (int p = 0; p < pdus; p++)
        {
            for (int k = 0; k < WALE_PDU_CRC_OCTET; k++)
                st.sent[p][k] = (uint8_t) rand();
            wale_crc_fill(st.sent[p]);
        }
        size_t ns = wale_tx_symbols(&o, (const uint8_t (*)[WALE_PDU_OCTETS]) st.sent, (size_t) pdus, sym, nsym_max);
        size_t nt = wale_modulate(sym, ns, tx, wale_modulated_len(nsym_max));
        size_t nb;
        double complex *bb = to_baseband(tx, nt, &nb);

        hf_channel ch;
        hf_channel_init(&ch, chan, WALE_RX_RATE);
        size_t lead = (size_t) (LEAD_S * WALE_RX_RATE), total = lead + nb + (size_t) (TAIL_S * WALE_RX_RATE);
        float *rxin = malloc(total * sizeof *rxin);
        double p_sig = 0.0;
        /* from the end back, so the delayed input is read before it is replaced */
        for (size_t i = nb; i-- > 0;)
        {
            double complex xd = i >= (size_t) ch.delay ? bb[i - (size_t) ch.delay] : 0;
            bb[i] = hf_channel_out(&ch, i, bb[i], xd);
        }
        /* the delayed copy reaches past the end only by the delay: dropped */
        for (size_t i = 0; i < total; i++)
        {
            double s = 0.0;
            if (i >= lead && i < lead + nb)
            {
                double ph = 2.0 * M_PI * (WALE_SUBCARRIER_HZ + offset) * (double) i / WALE_RX_RATE;
                s = creal(bb[i - lead] * cexp(I * ph));
                p_sig += s * s;
            }
            rxin[i] = (float) s;
        }
        p_sig /= (double) nb;
        double sigma = sqrt(p_sig / pow(10.0, snr_db / 10.0) * NYQUIST_HZ / SNR_BW_HZ);
        for (size_t i = 0; i < total; i++)
            rxin[i] += (float) (sigma * hf_channel_gauss());

        wale_rx *rx = wale_rx_new(on_event, &st);
        wale_rx_feed(rx, rxin, total);
        wale_rx_flush(rx);
        wale_rx_free(rx);
        free(rxin);
        free(bb);

        bool pass = st.good == pdus;
        ok += pass;
        found += st.detections > 0;
        wrong += st.bad;
        if (!quiet)
            printf("trial %d: %s, %d/%d PDUs, %d events, offset %.1f Hz, SNR est %.1f dB\n", t,
                   pass ? "ok" : "FAIL", st.good, pdus, st.detections, st.freq, st.snr);
    }
    printf("%s %s %+.1f dB: %d/%d (%.0f %%) decoded, %d detected, %d wrong PDUs\n", fast ? "fast" : "deep", chan,
           snr_db, ok, trials, 100.0 * ok / trials, found, wrong);
    free(sym);
    free(tx);
    return 0;
}
