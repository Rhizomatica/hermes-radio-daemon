/* A WALE call plan is a snapshot, never a request to tune or transmit.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef HERMES_WALE_RANK_H
#define HERMES_WALE_RANK_H
#include <stdbool.h>
#include <stdint.h>

#define WALE_CHANNELS_MAX 64
#define WALE_MAX_AGE_DEFAULT_H 24
#define WALE_MAX_AGE_LIMIT_H 720

#define WALE_NOISE_MARGIN_DB 10
#define WALE_NOISE_MAX_AGE_MIN 30
#define WALE_AUTO_FAST_DB 10   /* G-IV, Fast 95% on fading channels */

enum { WALE_MISSED, WALE_NOISY, WALE_WEAK, WALE_UNKNOWN, WALE_GOOD };

typedef struct {
    unsigned count;  /* zero selects the complete call plan */
    uint32_t hz[WALE_CHANNELS_MAX];
} wale_selection;

typedef struct {
    int64_t noise_ms, observed_ms;
    float noise_db;
    uint8_t occupancy_pct, dwells;
} wale_survey;

typedef struct {
    uint8_t quality;
    uint32_t hz;
    bool usb;
    bool fast;   /* actual waveform for this attempt */
    int64_t rx_ms, peer_ms, missed_ms;  /* UTC, zero if absent or expired */
    float rx_db, peer_db;
    wale_survey survey;
} wale_quality;

typedef struct {
    unsigned count;
    bool fast;
    bool auto_waveform;
    bool mapped;
    bool noise_dbfs;   /* false for Hamlib dB relative to S9 */
    unsigned noise_margin_db;
    wale_quality channels[WALE_CHANNELS_MAX];
} wale_plan;
#endif
