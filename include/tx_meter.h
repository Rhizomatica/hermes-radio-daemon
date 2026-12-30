/* One TX meter poll, shared by radiod and radio_client.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef HERMES_TX_METER_H
#define HERMES_TX_METER_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#define TX_METER_TX        1u
#define TX_METER_STATE_OK  2u
#define TX_METER_WATTS_OK  4u
#define TX_METER_SWR_OK    8u
#define TX_METER_BRIDGE_OK 16u
#define TX_METER_MAX_AGE_MS 300u

typedef struct {
    uint32_t seq, flags;
    uint64_t epoch, started_us;
    uint32_t fwd_x10, swr_x10;
    uint32_t ref_x10; /* API display only, meaningful with a valid pair */
    uint16_t fwd_raw, ref_raw; /* same four-byte sBitx poll */
    uint32_t compensation;
} tx_meter_sample;

/* Estimate in mW with one final rounding. This preserves sub-deciwatt
 * information but does not establish accuracy near the detector floor.
 * Callers must omit estimates for a zero (invalid) compensation. */
static inline uint64_t tx_meter_bridge_mw(uint16_t raw, uint32_t compensation)
{
    uint64_t scale = (uint64_t)compensation * compensation;
    return scale ? (400ULL * raw * raw + scale / 2) / scale : 0;
}

/* Shared by the command-line reader and the in-process API. A recent
 * failed poll is fresh, but cannot supply a valid reading. */
typedef struct {
    uint64_t age_ms;
    bool timed, fresh, tx, known, fwd, swr, bridge;
} tx_meter_status;

static inline tx_meter_status tx_meter_evaluate(const tx_meter_sample *s, uint64_t now)
{
    tx_meter_status v = {0};
    v.timed = s->started_us && now >= s->started_us;
    if (v.timed)
        v.age_ms = (now - s->started_us) / 1000;
    v.fresh = v.timed && v.age_ms < TX_METER_MAX_AGE_MS;
    v.tx = s->flags & TX_METER_TX;
    v.known = s->flags & TX_METER_STATE_OK;
    bool active = v.tx && v.known && v.fresh && s->epoch && s->started_us >= s->epoch;
    v.fwd = active && (s->flags & TX_METER_WATTS_OK);
    v.swr = active && (s->flags & TX_METER_SWR_OK) && s->swr_x10 >= 10;
    v.bridge = active && (s->flags & TX_METER_BRIDGE_OK);
    return v;
}

/* Each existing controller reply has room for one uint32_t. The client
 * checks SEQ and the epoch around the payload. Each page has its own ACK. */
enum tx_meter_page {
    TM_SEQ, TM_FLAGS, TM_EPOCH_LO, TM_EPOCH_HI, TM_TIME_LO, TM_TIME_HI,
    TM_FWD, TM_SWR, TM_BRIDGE_RAW, TM_COMPENSATION, TM_PAGES
};

static inline uint64_t tx_meter_now_us(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0)
        return 0;
    return (uint64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

#endif
