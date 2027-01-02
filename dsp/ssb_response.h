/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef HERMES_SSB_RESPONSE_H
#define HERMES_SSB_RESPONSE_H
#include <math.h>

/* Each shoulder spans half the transition. Use the closest edge so even
 * overlapping shoulders mirror exactly when the sideband is inverted. */
static inline double ssb_response(double frequency, double low, double high, double shoulder)
{
    double distance = fmin(frequency - low, high - frequency);
    if (distance <= 0)
        return 0;
    if (distance >= shoulder)
        return 1;
    return 0.5 * (1.0 - cos(M_PI * distance / shoulder));
}
#endif
