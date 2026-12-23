/* One locally observed ALE call, independent of the signalling generation.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef STATION_CALL_H
#define STATION_CALL_H

#include <stdbool.h>
#include <stdint.h>

#define STATION_CALL_HISTORY 32
typedef struct
{
    uint64_t id;
    int64_t started_ms, linked_ms, ended_ms;
    char peer[16];
    uint32_t hz;
    uint8_t generation;
    uint8_t service;        /* ALE_HANDOFF_* requested, then actual */
    bool incoming, rade;
    char reason[96];        /* only a final result, never a channel retry */
} station_call;

#endif
