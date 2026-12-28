/* ale_link - ALE 2G in radiod (modem/ale_engine.h), on modem_audio.
 *
 * With ale:enable_ale the daemon runs ALE's receivers on the radio's RX
 * audio, the same 8 kHz feed Mercury and the RTP stream get: before noise
 * reduction and AGC in SSB and data modes.  A modem_audio RX sink copies each
 * block into a ring; a worker thread feeds the engine, drives it, and runs
 * the operator's commands, so the engine is only ever touched from it.
 *
 * Modes (ale:start at startup, ale_link_set_mode after):
 *  - monitor: the receivers only; each word decoded is logged and kept as an
 *    event.  ALE does not transmit, tune or answer.
 *  - listen, scan: PC-ALE's link layer runs as well, idle on the radio's
 *    channel or scanning ale:channel_file.  It answers calls (after
 *    ale_link_accept, unless ale:auto_respond), places them, and owns the
 *    radio: other clients' tuning and keying are refused (radio:owner) until
 *    the mode goes back to monitor, which tunes the radio back to the
 *    operator's frequency and mode.  A PTT off from anyone also does that.
 *    While a link is up and ale:handoff is voice, others may key on the
 *    channel (RADIO_OWNER_ALE_CHANNEL), in SSB or RADEv2 (ale:voice_mode).
 *    Calls from the addresses in ale:answer are answered as if accepted.
 *    Soundings (ale_link_sound) are TIS, or TWAS ("here, but not taking
 *    calls", a beacon); ale:sounding says which the automatic ones are.
 *
 * In every mode, other stations' soundings are put together from the words
 * heard (modem/ale_sounding.h) and reported as ALE_LINK_EV_SOUNDING.
 *
 * 4G (WALE, modem/wale_link.h): a WALE receiver listens beside the 2G ones,
 * in every mode, and logs what it hears.  While the link layer runs, a 4G
 * link layer runs beside PC-ALE's, with this station's 16-bit address from
 * ale:wale_address_file.  A capture probe heard holds PC-ALE (no scanning,
 * no words) for the request after it; a 4G call or link holds it until it
 * is over.  4G calls for us are answered as 2G ones are without ale.accept
 * (ale:auto_respond, ale:answer): the standard leaves 140 ms for the
 * confirm.  ale:generation says whether the calls we place, and our
 * soundings, are 2G or 4G (ale_link_call can say otherwise); in scan mode a
 * 4G call goes round the channel list, as PC-ALE's do.  A 4G link's traffic
 * type (Table G-XII) says what it is handed to: data (Mercury), voice in SSB
 * or RADEv2, or nothing.
 *
 * Data (docs/ALE-DESIGN.md 5.2): a call whose AMD carries ALE_TOKEN_DATA
 * (modem/ale_handoff.h), ours or the caller's, hands the link to Mercury:
 * others may key on the channel, and the caller's transport layer runs its
 * UUCP or NNCP call over it.  ALE hears none of its own words meanwhile, so
 * the link ends on Mercury's keying instead: when no frame goes out within
 * ale:data_start_timeout_s, when nothing has for ale:data_idle_timeout_s,
 * or after ale_link_terminate, once the channel has gone quiet.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef ALE_LINK_H
#define ALE_LINK_H

#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include "radio/station_call.h"

#include "radio.h"

/* Results of the operator's actions. */
#define ALE_LINK_OK           0
#define ALE_LINK_EBUSY      (-1)   /* the state does not allow it now */
#define ALE_LINK_EINVAL     (-2)   /* bad address, AMD text or mode */
#define ALE_LINK_ENOTRUNNING (-3)  /* ALE is not running, or only monitors */
#define ALE_LINK_ENOCHANNELS (-4)  /* scan with no channel list */
#define ALE_LINK_ETIMEOUT   (-5)   /* the worker did not answer */

/* Start the receivers and, per ale:start, the link layer.  The worker runs
 * on `cpus` (NULL keeps the caller's), as Mercury's threads do.  False if it
 * could not start; the radio keeps running either way. */
bool ale_link_start(radio *radio_h, const cpu_set_t *cpus);

/* Stop everything (the link layer first, releasing the radio); before
 * modem_audio_shutdown. */
void ale_link_stop(void);

bool ale_link_running(void);

/* The operator's actions, run on the worker; ALE_LINK_* */
int ale_link_rank(const char *to, int waveform, wale_plan *out);
int ale_link_lqa(const char *to, int waveform, const wale_selection *channels, uint64_t *id);
int ale_link_set_mode(uint8_t mode);                  /* ALE_START_*; monitor releases the radio */
/* A call (amd may be NULL or empty) and a sounding, in 2G or 4G
 * (ALE_GENERATION_*; 0: ale:generation).  A 4G call asks for the traffic
 * amd's tokens ask for (modem/ale_handoff.h); `to` must be in
 * ale:wale_address_file.  waveform: a 4G call's or sounding's, ALE_WALE_DEEP,
 * ALE_WALE_FAST, ALE_WALE_AUTO or ALE_WALE_CONFIGURED for ale:wale_waveform; given for
 * a 2G one, ALE_LINK_EINVAL. */
/* expected == 0 retains unconditional operator actions. */
#define ALE_GENERATION_AUTO 255
int ale_link_call(const char *to, const char *amd, uint8_t generation, int waveform, uint64_t *id);
int ale_link_accept(uint64_t expected);
bool ale_link_wale_mapped(const char *peer);
size_t ale_link_history(station_call *out, size_t max);
int ale_link_reject(uint64_t expected);
int ale_link_terminate(uint64_t expected);       /* a data link: once its channel is quiet */
int ale_link_sound(bool twas, uint8_t generation, int waveform);  /* TIS, or TWAS: "here, but not taking calls" */

typedef struct
{
    uint8_t  mode;                  /* ALE_START_* */
    char     state[16];             /* OFF (monitor), IDLE, SCANNING, CALLING, HANDSHAKE, LINKED, SOUNDING */
    char     self[16];
    char     peer[16];
    uint32_t hz;
    uint8_t  sideband;              /* MODE_USB or MODE_LSB */
    bool     transmitting;
    uint32_t link_seconds;
    uint8_t  votes;                 /* the last word heard: unanimous votes, 0..48 */
    uint16_t channels;
    uint8_t  owner;                 /* RADIO_OWNER_* */
    uint8_t  handoff;               /* ALE_HANDOFF_*: what the link up now went to */
    int64_t  channel_heard_ms;      /* others last heard on the channel (wall ms; 0 never) */
    uint8_t  generation;            /* whose state this is: ALE_GENERATION_2G, or _4G while 4G
                                     * has the channel (WALE's states: IDLE, CAPTURED, LBT,
                                     * CALLING, WAITING, RINGING, CONFIRMING, ANSWERING,
                                     * LINKED, TERMINATING, SOUNDING) */
    station_call call;
    bool     voice_ready;
    bool     ending;
    bool     arq_active;
    bool     rade_sync;
    float    rade_snr_db;
    bool     call_waiting;          /* a call, 2G or 4G, waits for ale_link_accept or _reject */
    uint64_t samples_heard;
    uint64_t samples_dropped;
} ale_link_status;

void ale_link_get_status(ale_link_status *out);

/* Events, oldest first, in a ring of ALE_LINK_EVENTS_MAX. */
#define ALE_LINK_EVENTS_MAX   256
#define ALE_LINK_EV_WORD      100   /* a word a receiver decoded (besides ale_engine.h's ALE_EV_*) */
#define ALE_LINK_EV_SOUNDING  101   /* another station's sounding: peer, text TIS or TWAS, unanimous */
#define ALE_LINK_EV_WALE      102   /* a 4G PDU heard: peer its caller, text what it says */

typedef struct
{
    uint64_t call_id;
    uint64_t seq;                   /* from 1, one up per event */
    int64_t  time_ms;               /* wall clock, ms since the epoch */
    uint8_t  kind;                  /* ALE_EV_* or ALE_LINK_EV_WORD */
    char     peer[16];              /* an address; a word's: its 3 characters */
    char     text[96];              /* AMD, state, why a link ended */
    uint32_t hz;
    uint8_t  combined;              /* a word's receiver: 0 stock, else K */
    uint8_t  preamble;              /* a word's: ALE_PREAMBLE_* */
    uint8_t  unanimous;             /* a word's: 0..48 */
    uint8_t  generation;            /* ALE_GENERATION_*: 2G (PC-ALE) or 4G (WALE) */
} ale_link_event_rec;

/* Up to max events after seq `after`; returns how many; *last the newest seq. */
size_t ale_link_events_since(uint64_t after, ale_link_event_rec *out, size_t max, uint64_t *last);

#endif
