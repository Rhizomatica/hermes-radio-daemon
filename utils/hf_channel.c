/* hf_channel — the simulated HF channels the testing aids share (hf_channel.h)
 *
 * Copyright (C) 2026 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "hf_channel.h"

#define MS_PER_S 1000.0

/* The MIL-STD-188-110D presets are the fading channels of its Table XVI,
 * the single-carrier modem's minimum performance (signal and noise in
 * 3 kHz, as the simulators' snr3k). Its fixed-channel rows are awgn. */
const hf_channel_preset hf_channel_presets[] = {
    {"awgn",         0, 0.0, 0.0, "no fading"},
    {"good",         2, 0.5, 0.1, "two paths 0.5 ms, 0.1 Hz"},
    {"mpg",          2, 1.0, 0.1, "two paths 1 ms, 0.1 Hz"},
    {"mpp",          2, 2.0, 1.0, "two paths 2 ms, 1 Hz"},
    {"mpd",          2, 4.0, 2.0, "two paths 4 ms, 2 Hz"},
    {"static",       2, 2.0, 0.0, "two paths 2 ms, frozen"},
    {"flat",         1, 0.0, 1.0, "one path, 1 Hz"},
    {"110d-2ms-0.5", 2, 2.0, 0.5, "MIL-STD-188-110D Table XVI: 2 ms, 0.5 Hz (4800 bps)"},
    {"110d-2ms-1",   2, 2.0, 1.0, "MIL-STD-188-110D Table XVI: 2 ms, 1 Hz (2400-600 bps)"},
    {"110d-2ms-5",   2, 2.0, 5.0, "MIL-STD-188-110D Table XVI: 2 ms, 5 Hz (2400 bps)"},
    {"110d-5ms-1",   2, 5.0, 1.0, "MIL-STD-188-110D Table XVI: 5 ms, 1 Hz (2400 bps)"},
    {"110d-5ms-5",   2, 5.0, 5.0, "MIL-STD-188-110D Table XVI: 5 ms, 5 Hz (300-75 bps)"},
};
const int hf_channel_n_presets = (int) (sizeof(hf_channel_presets) / sizeof(hf_channel_presets[0]));

double hf_channel_gauss(void)
{
    double u1 = (rand() + 1.0) / (RAND_MAX + 2.0), u2 = rand() / (RAND_MAX + 1.0);
    return sqrt(-2 * log(u1)) * cos(2 * M_PI * u2);
}

const hf_channel_preset *hf_channel_find(const char *name)
{
    for (int i = 0; i < hf_channel_n_presets; i++)
        if (!strcmp(hf_channel_presets[i].name, name))
            return &hf_channel_presets[i];
    return NULL;
}

void hf_channel_print_presets(FILE *f)
{
    for (int i = 0; i < hf_channel_n_presets; i++)
        fprintf(f, "  %-13s %s\n", hf_channel_presets[i].name, hf_channel_presets[i].what);
}

/* Gaussian Doppler spectrum: standard deviation half the fading bandwidth
 * (MIL-STD-188-110D E.5.4). */
static void fader_init(hf_fader *f, double fading_hz)
{
    for (int k = 0; k < HF_CHANNEL_SINUSOIDS; k++) {
        f->f[k] = hf_channel_gauss() * fading_hz / 2;
        f->ph[k] = 2 * M_PI * rand() / (RAND_MAX + 1.0);
    }
}

int hf_channel_init(hf_channel *c, const char *name, double fs)
{
    const hf_channel_preset *p = hf_channel_find(name);
    if (!p)
        return -1;
    c->preset = p;
    c->fs = fs;
    c->delay = (int) lround(p->delay_ms * fs / MS_PER_S);   /* to the nearest sample (E.5.2) */
    fader_init(&c->fader[0], p->fading_hz);
    fader_init(&c->fader[1], p->fading_hz);
    return 0;
}

double complex hf_fader_at(const hf_fader *f, double t)
{
    double sr = 0, si = 0;
    for (int k = 0; k < HF_CHANNEL_SINUSOIDS; k++) {
        double a = 2 * M_PI * f->f[k] * t + f->ph[k];
        sr += cos(a);
        si += sin(a);
    }
    return (sr + I * si) / sqrt(HF_CHANNEL_SINUSOIDS);
}

double complex hf_channel_out(const hf_channel *c, size_t i, double complex x, double complex x_delayed)
{
    const double t = (double) i / c->fs;
    switch (c->preset->paths) {
    case 0:
        return x;
    case 1:
        return hf_fader_at(&c->fader[0], t) * x;
    default:   /* two unit-power paths, unit total */
        return (hf_fader_at(&c->fader[0], t) * x + hf_fader_at(&c->fader[1], t) * x_delayed) / sqrt(2);
    }
}
