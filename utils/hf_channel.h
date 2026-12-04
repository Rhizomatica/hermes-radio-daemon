/* hf_channel — the simulated HF channels the testing aids share
 * (utils/rade_crypt_sim.c, utils/dstar_crypt_sim.c).
 *
 * The Watterson model, as MIL-STD-188-110D Appendix E describes it: up to
 * two copies of the complex baseband signal, a fixed delay apart, each with
 * its own Rayleigh fading gain. The two paths have equal mean power and
 * unit total. A gain's Doppler spectrum is Gaussian with a standard
 * deviation of half the fading bandwidth (E.5.4), drawn here as a sum of
 * sinusoids. The caller adds the noise and any frequency offset.
 *
 * Each channel is a named preset (hf_channel_presets[]). The awgn preset
 * has no fading at all. A preset with a fading bandwidth of 0 keeps one
 * random draw of the gains for the whole run (a frozen channel).
 *
 * Copyright (C) 2026 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef HF_CHANNEL_H
#define HF_CHANNEL_H

#include <complex.h>
#include <stdio.h>

/* Sinusoids per fading gain: enough for a Gaussian Doppler spectrum and
 * Rayleigh amplitudes over a run of minutes. */
#define HF_CHANNEL_SINUSOIDS 64

typedef struct {
    const char *name;
    int paths;            /* 0: no fading (AWGN only), 1 or 2 */
    double delay_ms;      /* the second path's delay */
    double fading_hz;     /* fading bandwidth per path (2 sigma) */
    const char *what;     /* where it comes from, for the usage text */
} hf_channel_preset;

extern const hf_channel_preset hf_channel_presets[];
extern const int hf_channel_n_presets;

typedef struct { double f[HF_CHANNEL_SINUSOIDS], ph[HF_CHANNEL_SINUSOIDS]; } hf_fader;

typedef struct {
    const hf_channel_preset *preset;
    hf_fader fader[2];
    int delay;            /* the second path's delay, in samples */
    double fs;
} hf_channel;

/* A standard normal draw, from rand(): seed with srand() for a repeatable run. */
double hf_channel_gauss(void);

/* The preset called name, or NULL. */
const hf_channel_preset *hf_channel_find(const char *name);

/* One line per preset, for a usage message. */
void hf_channel_print_presets(FILE *f);

/* Set c up for preset name at sample rate fs. Draws both paths' fading from
 * rand() whatever the preset, so a seed gives the same noise after it on
 * every channel. Returns -1 for an unknown name. */
int hf_channel_init(hf_channel *c, const char *name, double fs);

/* One fading gain at t seconds (unit mean power). */
double complex hf_fader_at(const hf_fader *f, double t);

/* The channel's output at sample i, before noise: x is the input at i and
 * x_delayed the input delay samples earlier (0 before the signal starts). */
double complex hf_channel_out(const hf_channel *c, size_t i, double complex x, double complex x_delayed);

#endif
