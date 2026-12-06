/* ale_handoff - what an ALE link is handed to, and when a data session on
 * it is over (modem/ale_link.c; docs/api-design/hf-channel-access.md §4-§6).
 *
 * A HERMES station says why it calls in the call's AMD text, as private
 * tokens: words starting with '^' that a stock ALE radio just displays.
 * AMD is sent in ALE's 64-character set (0x20-0x5F), so the token prefix
 * is one of its characters ('~' is not).  ALE_TOKEN_DATA asks for a data
 * session: once the link is up, the channel is Mercury's, and the caller
 * runs its UUCP or NNCP call over it.
 *
 * ALE sees only its own words, so the data session's start and end are
 * read from the radio's PTT: Mercury keys both stations in turn for as long
 * as a session lasts (frames and acknowledgements).  The link ends when no
 * session starts, when the channel goes quiet, or, asked to end, once the
 * channel is quiet, so ALE's terminate never cuts a Mercury frame.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef ALE_HANDOFF_H
#define ALE_HANDOFF_H

#include <stdbool.h>
#include <stdint.h>

#define ALE_TOKEN_PREFIX '^'
#define ALE_TOKEN_DATA   "^D"     /* a data call: hand the link to Mercury */

/* Whether the AMD text holds token as one of its words (space separated). */
bool ale_amd_has_token(const char *amd, const char *token);

/* Whether addr is in list (addresses separated by commas or spaces), case
 * ignored.  ALE gives some addresses by their first word only, so a
 * first word (ALE_ADDRESS_WORD characters) also matches an address it
 * starts. */
#define ALE_ADDRESS_WORD 3
bool ale_address_in_list(const char *list, const char *addr);

/* Whether two ALE addresses name the same station (as in the list above). */
bool ale_address_same(const char *a, const char *b);

/* Whether a link just up goes to data:
 *  - when our call asked for it (we_asked) or the caller's AMD did
 *    (they_asked);
 *  - when the peer called us and is one ale:answer answers (peer_listed;
 *    never on a call we placed): a network
 *    station calling for data (docs/api-design/hf-channel-access.md §5),
 *    whose ^D may be lost, as AMD travels once in a call and a word missed
 *    takes it (on the bench, a scanning station missed it).
 * Otherwise the link goes where ale:handoff says. */
bool ale_handoff_is_data(bool we_asked, bool they_asked, bool peer_listed);

typedef struct
{
    uint32_t start_timeout_ms;   /* from the link until the first frame */
    uint32_t idle_timeout_ms;    /* no frame for this long: the session is over */
    uint32_t settle_ms;          /* quiet this long before an asked-for end */
} ale_data_limits;

typedef struct
{
    int64_t up_ms;               /* when the link was handed over */
    bool    started;             /* a frame was sent since */
    bool    end_asked;           /* the caller's call is over: end once quiet */
} ale_data_session;

enum
{
    ALE_DATA_GO_ON = 0,
    ALE_DATA_END_NO_START,       /* no session started in start_timeout_ms */
    ALE_DATA_END_IDLE,           /* nothing sent for idle_timeout_ms */
    ALE_DATA_END_ASKED,          /* asked to end, and the channel is quiet */
};

void ale_data_begin(ale_data_session *s, int64_t now_ms);

/* What to do now.  keyed: someone other than ALE has the radio keyed;
 * last_ms: when someone other than ALE last keyed or unkeyed it (any time
 * before the session is fine).  All times on one monotonic clock. */
int ale_data_check(ale_data_session *s, const ale_data_limits *l, int64_t now_ms,
                   bool keyed, int64_t last_ms);

const char *ale_data_end_reason(int action);

#endif
