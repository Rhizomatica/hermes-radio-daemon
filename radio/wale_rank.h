/* A WALE call plan is a snapshot, never a request to tune or transmit.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef HERMES_WALE_RANK_H
#define HERMES_WALE_RANK_H
#include <stdbool.h>
#include <stdint.h>

#define WALE_CHANNELS_MAX 64
#define WALE_MAX_AGE_DEFAULT_H 24
#define WALE_MAX_AGE_LIMIT_H 720

enum { WALE_MISSED, WALE_WEAK, WALE_UNKNOWN, WALE_GOOD };

typedef struct {
    uint8_t quality;
    uint32_t hz;
    bool usb;
    int64_t rx_ms, peer_ms, missed_ms;  /* UTC, zero if absent or expired */
    float rx_db, peer_db;
} wale_quality;

typedef struct {
    unsigned count;
    bool fast;
    bool mapped;
    wale_quality channels[WALE_CHANNELS_MAX];
} wale_plan;
#endif
