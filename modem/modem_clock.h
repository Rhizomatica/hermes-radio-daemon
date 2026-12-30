/* Fractional sample-rate trim for the sBitx modem path.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef HERMES_MODEM_CLOCK_H
#define HERMES_MODEM_CLOCK_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>

#define MODEM_CLOCK_MAX_PPM 1000
#define MODEM_CLOCK_BLOCK 960
#define MODEM_CLOCK_NOMINAL 1000000u

typedef struct {
    unsigned phase;
    float a, b, c;
} modem_clock;

/* Only for band-limited modem audio at 48 kHz, before RX decimation or
 * after TX interpolation. Four-point Lagrange interpolation has two input
 * samples of latency. Integer phase keeps the exact ratio across blocks.
 * At +/-1000 ppm, <= 960 inputs need at most one extra output slot. */
static inline size_t modem_clock_run(modem_clock *st, const int16_t *in, size_t n,
                                     int16_t *out, unsigned input, unsigned output)
{
    size_t written = 0;
    for (size_t i = 0; i < n; ++i)
    {
        float a = st->a, b = st->b, c = st->c, d = in[i];
        st->phase += output;
        while (st->phase >= input)
        {
            st->phase -= input;
            float t = 1.0f - (float)st->phase / output;
            float y = b + t * ((-2*a - 3*b + 6*c - d)
                       + t * (3*(a - 2*b + c) + t * (-a + 3*b - 3*c + d))) / 6;
            out[written++] = (int16_t)lrintf(y > 32767 ? 32767 : y < -32768 ? -32768 : y);
        }
        st->a = b;
        st->b = c;
        st->c = d;
    }
    return written;
}
#endif
