/* ale_sounding - other stations' soundings, from the ALE words heard
 * (modem/ale_link.c).
 *
 * A sounding is a station's address sent as a conclusion with no call
 * before it: TIS ("this is: calls welcome") or TWAS ("this was: here, but
 * not taking calls", a station that only sounds to be heard, as a beacon).
 * Its first word holds the address's first three characters under the
 * TIS or TWAS preamble; DATA and REP words that follow at once hold the
 * rest, padded with '@'. A conclusion that follows TO words is a call's or
 * a link's end, not a sounding, and is left out.
 *
 * Words come in with their end in the stream (samples at 8 kHz), in
 * order; a sounding is complete at the first word that doesn't continue
 * it, or once no word has come for a while (ale_sounding_flush). The same
 * station's sounding heard again soon after is reported once.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef ALE_SOUNDING_H
#define ALE_SOUNDING_H

#include <stdbool.h>
#include <stdint.h>

#include "ale_engine.h"

/* One word period: 392 ms at 8 kHz (MIL-STD-188-141B Trw). */
#define ALE_SOUNDING_WORD_SAMPLES   3136
/* A word continues a sounding when it ends within this of the last one:
 * the next word period, with room for the receiver's timing. */
#define ALE_SOUNDING_NEXT_SAMPLES   (ALE_SOUNDING_WORD_SAMPLES * 3 / 2)
/* A conclusion this soon after a TO word (or its address's DATA/REP words)
 * is a call's or a response's, not a sounding. A call sends the TO address
 * twice, and a receiver reports a word repeated within a few seconds once
 * (ale_engine.cpp), so the second copy goes unseen: up to five words (a
 * 15-character address) between the last TO word seen and the conclusion.
 * On the bench a response's TIS came 3 word periods after it. */
#define ALE_SOUNDING_AFTER_TO_SAMPLES (ALE_SOUNDING_WORD_SAMPLES * 8)
/* The same station's sounding again within this is one sounding (a
 * redundant sounding repeats its words). */
#define ALE_SOUNDING_REPEAT_SAMPLES (ALE_SOUNDING_WORD_SAMPLES * 25)

typedef struct
{
    char    addr[ALE_ADDRESS_MAX + 1];
    uint8_t preamble;          /* ALE_PREAMBLE_TIS or ALE_PREAMBLE_TWAS */
    uint8_t unanimous;         /* the weakest of its words: 0..48 */
} ale_sounding;

typedef struct
{
    ale_sounding cur;          /* being put together; cur.preamble 0: none */
    uint64_t     cur_end;      /* the end of its last word */
    bool         to_seen;
    uint64_t     to_end;       /* the end of the last TO word */
    ale_sounding last;         /* the last one reported */
    uint64_t     last_end;
    bool         have_last;
} ale_sounding_rx;

void ale_sounding_reset(ale_sounding_rx *rx);

/* A word heard (ALE_PREAMBLE_*, its three characters, its votes, its end).
 * True when it completed a sounding, given in *out. */
bool ale_sounding_word(ale_sounding_rx *rx, uint8_t preamble, const char *text3,
                       uint8_t unanimous, uint64_t end_sample, ale_sounding *out);

/* The stream is at now_sample: true when the sounding being put together
 * is complete, given in *out. */
bool ale_sounding_flush(ale_sounding_rx *rx, uint64_t now_sample, ale_sounding *out);

#endif
