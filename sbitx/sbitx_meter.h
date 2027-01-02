/* sBitx power bridge. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef SBITX_METER_H
#define SBITX_METER_H
#include "radio.h"
#include <string.h>

/* Keep the legacy integer scaling and truncation. */
static inline uint64_t sbitx_watts_x10(uint16_t detector, uint32_t compensation)
{
    uint64_t voltage = (detector * 40u) / compensation;
    return voltage * voltage / 400u;
}

/* On error retain the legacy caches for existing consumers, but publish
 * an explicitly failed poll for the snapshot. */
static inline bool sbitx_meter_finish(radio *r, tx_meter_sample s,
                                     const uint8_t *response, int count)
{
    if (count != 4 || !response)
    {
        tx_meter_publish(r, s);
        return false;
    }

    uint16_t fwd, ref;
    memcpy(&fwd, response, 2);
    memcpy(&ref, response + 2, 2);
    r->fwd_power = fwd;
    r->ref_power = ref;

    uint32_t compensation = r->bridge_compensation;
    s.fwd_raw = fwd;
    s.ref_raw = ref;
    s.compensation = compensation;
    s.flags |= TX_METER_BRIDGE_OK;
    if (compensation)
    {
        uint64_t watts = sbitx_watts_x10(fwd, compensation);
        if (watts <= UINT32_MAX)
        {
            s.fwd_x10 = (uint32_t)watts;
            s.flags |= TX_METER_WATTS_OK;
        }
    }
    /* No finite ratio with no forward signal or full reflection. */
    if (fwd > ref && (!(s.flags & TX_METER_WATTS_OK) || s.fwd_x10))
    {
        s.swr_x10 = 10u * (fwd + ref) / (fwd - ref);
        s.flags |= TX_METER_SWR_OK;
        /* ref < fwd, so its scaled power also fits. */
        if (s.flags & TX_METER_WATTS_OK)
            s.ref_x10 = (uint32_t)sbitx_watts_x10(ref, compensation);
    }
    tx_meter_publish(r, s);
    tx_meter_poll_ok(r);
    return true;
}
#endif
