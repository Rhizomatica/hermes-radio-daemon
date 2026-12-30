/* Keep monitoring the PA until the end of the transmitted audio.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef SBITX_TX_DRAIN_H
#define SBITX_TX_DRAIN_H
#include "radio.h"
#include <unistd.h>

/* io_tick runs every 10 ms. Use the same cadence during unkey. */
#define POWER_READ_TICKS 3

/* Only the I/O thread supplies poll. During an API unkey io_tick keeps
 * sampling independently. Never call swr_protection_check here, since it
 * can re-enter tr_switch while the transition lock is held. */
static inline unsigned sbitx_tx_drain(radio *r, unsigned ms, unsigned (*wait)(unsigned),
                                      bool (*poll)(radio *), bool *urgent)
{
    const unsigned period = POWER_READ_TICKS * 10;
    unsigned elapsed = 0;
    while (elapsed < ms)
    {
        unsigned slice = ms - elapsed;
        if (r->tx_guard_watts)
        {
            if (tx_guard_cut(r, 0) || r->swr_protection_enabled)
            {
                *urgent = true;
                break;
            }
            if (poll)
            {
                tx_meter_sample last = tx_meter_read(r);
                uint64_t since = last.started_us ? last.started_us : last.epoch;
                if (tx_meter_now_us() - since >= period * 1000u)
                {
                    poll(r);
                    if (tx_guard_cut(r, 0))
                    {
                        *urgent = true;
                        break;
                    }
                }
            }
            if (slice > period)
                slice = period;
        }
        if (wait)
        {
            unsigned slept = wait(slice);
            elapsed += slept;
            if (slept < slice)
                break;  /* modem FIFO empty */
        }
        else
        {
            usleep(slice * 1000);
            elapsed += slice;
        }
    }
    return elapsed;
}
#endif
