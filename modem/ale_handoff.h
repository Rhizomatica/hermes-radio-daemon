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
#include <stddef.h>
#include <stdint.h>

#define ALE_TOKEN_PREFIX '^'
#define ALE_TOKEN_DATA   "^D"     /* a data call: hand the link to Mercury */
#define ALE_TOKEN_VOICE  "^V:"    /* a voice call, then its mode: ^V:SSB, ^V:RADE */
#define ALE_TOKEN_VOICE_SSB  "^V:SSB"
#define ALE_TOKEN_VOICE_RADE "^V:RADE"

/* The voice mode an AMD text asks for: ALE_AMD_VOICE_* (none when it has no
 * ^V: word; a ^V: word with another mode asks for SSB, which every radio
 * has). */
#define ALE_AMD_VOICE_NONE 0
#define ALE_AMD_VOICE_SSB  1
#define ALE_AMD_VOICE_RADE 2
int ale_amd_voice(const char *amd);

/* Resolve the codec requirement before accepting or placing a call. */
bool ale_requires_rade(uint8_t traffic, bool default_rade);

/* Whether the AMD text holds token as one of its words (space separated). */
bool ale_amd_has_token(const char *amd, const char *token);

/* The AMD text without its hand-off tokens (ALE_TOKEN_DATA and the
 * ALE_TOKEN_VOICE words), the rest's words one space apart, into out (len
 * bytes, NUL-terminated, truncated to fit). A 4G call says what the
 * tokens say in its traffic type, and sends only the rest. */
void ale_amd_without_handoff(const char *amd, char *out, size_t len);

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

/* A signal on the channel (speech on a voice link, others' traffic before
 * a call): the RX audio's power a block at a time against the noise floor,
 * the level a quarter of the last minute's blocks were under.
 *
 * Not the quietest block: on an antenna, a static crash takes a rig's AGC
 * some 10 dB down, and the noise then climbs back for 2-3 s. With the floor
 * at the bottom of that, an IC-7100's plain noise read as a signal half the
 * time (2026-12-19, 7 MHz), and no call got past listen before transmit. */
#define ALE_RX_ACTIVE_OVER_FLOOR   4.0     /* 6 dB */
#define ALE_RX_FLOOR_MIN           1.0     /* mean square, of 16-bit samples: a floor never below it */
#define ALE_RX_BLOCK               1024    /* samples a level is taken over: 128 ms at 8 kHz */
#define ALE_RX_FLOOR_BLOCKS        469     /* the last minute's */
#define ALE_RX_FLOOR_QUANTILE      0.25
typedef struct
{
    float  level[ALE_RX_FLOOR_BLOCKS];  /* mean squares, a ring */
    size_t count;                       /* levels in it */
    size_t next;                        /* where the next one goes */
    double sum;                         /* squares of the block under way */
    size_t samples;                     /* in it so far */
} ale_rx_activity;

/* n more samples of RX audio, any number at a time; true when a block ended
 * in them and the last to end was above the floor. */
bool ale_rx_activity_block(ale_rx_activity *a, const int16_t *pcm, size_t n);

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
    bool    arq_active;
    int64_t arq_last_ms;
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

/* An in-process ARQ session spans receive turns with no local PTT. */
void ale_data_arq(ale_data_session *s, bool active, int64_t now_ms);

/* What to do now.  keyed: someone other than ALE has the radio keyed;
 * last_ms: when someone other than ALE last keyed or unkeyed it (any time
 * before the session is fine).  All times on one monotonic clock. */
int ale_data_check(ale_data_session *s, const ale_data_limits *l, int64_t now_ms,
                   bool keyed, int64_t last_ms);

const char *ale_data_end_reason(int action);

/* Digital voice (RADEv2) on a voice link. ALE's own signals cannot go out
 * through it: they would be encoded as speech. And the codec cannot be
 * switched while the radio transmits. */
enum
{
    ALE_DV_KEEP = 0,
    ALE_DV_SWITCH_ON,
    ALE_DV_SWITCH_OFF,
};

/* The switch to make now.  wanted: the link is for digital voice; on: ALE
 * has switched it on; sending: ALE is about to transmit; radio_tx: the
 * radio transmits. A switch that has to wait is asked for again later. */
int ale_dv_next(bool wanted, bool on, bool sending, bool radio_tx);

#endif
