/* One receive level from the current scan dwell. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef HERMES_SCAN_METER_H
#define HERMES_SCAN_METER_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>

/* The scanner arms a new epoch only after the receiver has settled.
 * A CAT transaction can span a retune. Its old ticket cannot update
 * the next dwell, even when both frequencies have the same reading.
 * Zero disables the tap. No waiting on the audio or CAT threads. */
typedef _Atomic uint64_t scan_meter;

static inline void scan_meter_arm(scan_meter *meter, uint32_t epoch)
{
    atomic_store(meter, (uint64_t)epoch << 32);
}

static inline void scan_meter_publish(scan_meter *meter, uint64_t ticket, double db)
{
    if (!ticket || !(db > -200 && db < 150))
        return;
    uint32_t value = (uint32_t)(20001 + lround(db * 100));
    uint64_t sample = (ticket & ~UINT64_C(0xffffffff)) | value;
    atomic_compare_exchange_strong(meter, &ticket, sample);
}

static inline bool scan_meter_close(scan_meter *meter, float *db)
{
    uint32_t value = (uint32_t)atomic_exchange(meter, 0);
    if (!value)
        return false;
    *db = ((int)value - 20001) / 100.0f;
    return true;
}

/* sBitx overlap-save returns n samples from an unnormalised 2n-point
 * inverse FFT. The SSB filter keeps half a real ADC tone's amplitude.
 * The net amplitude gain is therefore n. Undo it for RMS dBFS. */
static inline void scan_meter_ssb(scan_meter *meter, const float *audio, size_t n)
{
    uint64_t ticket = atomic_load(meter);
    if (!ticket || !n)
        return;
    double power = 0;
    for (size_t i = 0; i < n; ++i)
        power += (double)audio[i] * audio[i];
    if (power > 0)
        scan_meter_publish(meter, ticket, 10 * log10(power / ((double)n * n * n)));
}
#endif
