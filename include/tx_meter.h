/* One TX meter poll, shared by radiod and radio_client.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef HERMES_TX_METER_H
#define HERMES_TX_METER_H

#include <stdint.h>
#include <time.h>

#define TX_METER_TX        1u
#define TX_METER_STATE_OK  2u
#define TX_METER_WATTS_OK  4u
#define TX_METER_SWR_OK    8u
#define TX_METER_MAX_AGE_MS 300u

typedef struct {
    uint32_t seq, flags;
    uint64_t epoch, started_us;
    uint32_t fwd_x10, swr_x10;
} tx_meter_sample;

/* Each existing controller reply has room for one uint32_t. The client
 * checks SEQ and the epoch around the payload. Each page has its own ACK. */
enum tx_meter_page {
    TM_SEQ, TM_FLAGS, TM_EPOCH_LO, TM_EPOCH_HI, TM_TIME_LO, TM_TIME_HI,
    TM_FWD, TM_SWR, TM_PAGES
};

static inline uint64_t tx_meter_now_us(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0)
        return 0;
    return (uint64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

#endif
