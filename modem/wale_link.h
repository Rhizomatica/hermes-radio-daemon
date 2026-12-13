/* wale_link - the 4G ALE (WALE) link layer: asynchronous two-way
 * point-to-point link setup, MIL-STD-188-141D Appendix G.5.5.5, and
 * soundings (G.5.5.10.1). Phase 3 of docs/WALE-PLAN.md.
 *
 * A state machine on one channel, with no radio and no clock of its own:
 * the host feeds it what the receiver (wale_rx.h) decodes, tells it the
 * time, renders and plays the transmissions it asks for, and says when one
 * has left the radio. Scanning and moving to another channel for a retry
 * are the host's (modem/ale_link.c): it holds its scan while this is not
 * idle.
 *
 * The handshake, as G.5.5.4.1 and G.5.5.5.1 give it:
 *  - caller: listen before transmitting (t_lbt; anything heard meanwhile
 *    and the channel is busy), a capture probe and LSU_Req, then wait for
 *    LSU_Conf for t_response + t_tune after the request has gone out;
 *    without one, LSU_Term(NO_RESPONSE).
 *  - called: a capture probe stops it; an LSU_Req for it is answered with
 *    LSU_Conf T_confirm (t_tune + T_handshake) after it, in the request's
 *    waveform, and the link is up. A request for another station sends it
 *    back to idle; so does a probe with no request after it.
 *  - either side ends the link with LSU_Term(NO_MORE_TRAFFIC).
 * What the link carries, and when it has gone quiet for too long (t_traffic,
 * t_activity), is the host's: the hand-off of modem/ale_handoff.h.
 *
 * The standard says a capture probe "should" precede a termination in an
 * asynchronous network, for stations gone back to scanning. A link's
 * LSU_Term goes without one (its peer is on the channel, listening); an
 * unanswered call's LSU_Term(NO_RESPONSE) has the call's probe. The Caller
 * and Called fields of an LSU_Term are the link's, whoever sends it.
 *
 * Not here: synchronous scanning, point-to-multipoint and one-way calls,
 * wideband channels (radiod's are 3 kHz), LQA exchanges, messages.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WALE_LINK_H
#define WALE_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wale_pdu.h"
#include "wale_rx.h"
#include "wale_tx.h"

/* Table G-II and G.5.5.11: the standard's defaults (ms). */
#define WALE_T_LBT_MS          400    /* listen before transmitting */
#define WALE_T_TUNE_MS         40     /* the network's longest tuning time */
#define WALE_T_HANDSHAKE_MS    100    /* PDU processing and radio turnaround */
#define WALE_T_RESPONSE_MS     2000   /* wait for a response */
#define WALE_D_MIN_MS          200    /* the shortest asynchronous dwell */
/* G.5.1.5: a capture probe block lasts 96 symbols, 40 ms. */
#define WALE_CAPTURE_BLOCK_MS  (WALE_CAPTURE_LEN * 1000 / WALE_SYMBOL_RATE)

typedef enum {
    WALE_IDLE,          /* listening (the host may scan) */
    WALE_CAPTURED,      /* a capture probe heard: waiting for its request */
    WALE_LBT,           /* listening before our transmission */
    WALE_CALLING,       /* our probe and LSU_Req on the air */
    WALE_WAITING,       /* for the LSU_Conf */
    WALE_CONFIRMING,    /* T_confirm before our LSU_Conf */
    WALE_ANSWERING,     /* our LSU_Conf on the air */
    WALE_LINKED,
    WALE_TERMINATING,   /* our LSU_Term on the air */
    WALE_SOUNDING,      /* our probe and LSU_Status on the air */
} wale_state;

typedef enum {
    WALE_EV_STATE,      /* the state changed */
    WALE_EV_PDU,        /* a link setup PDU heard (any station's): pdu */
    WALE_EV_CALL,       /* a request for us: peer, traffic, answered */
    WALE_EV_LINKED,     /* peer, traffic, waveform, we_called */
    WALE_EV_ENDED,      /* a link or a call attempt ended: peer, text */
    WALE_EV_SOUNDING,   /* another station's sounding: peer, status */
} wale_event_kind;

/* Why a link or a call attempt ended (WALE_EV_ENDED). */
typedef enum {
    WALE_END_BY_US,         /* our LSU_Term(NO_MORE_TRAFFIC) */
    WALE_END_BY_PEER,       /* the peer's LSU_Term */
    WALE_END_NO_RESPONSE,   /* our call had no confirm: we sent LSU_Term(NO_RESPONSE) */
    WALE_END_BUSY,          /* heard something during LBT: nothing sent */
    WALE_END_NO_KEY,        /* the radio would not key */
    WALE_END_CANCELLED,     /* wale_link_terminate before the link was up */
} wale_end;

typedef struct {
    wale_event_kind kind;
    wale_state state;       /* the state now */
    uint16_t peer;
    uint8_t  traffic;       /* WALE_TRAFFIC_* */
    uint8_t  status;        /* a sounding's WALE_STATUS_* */
    int      waveform;
    bool     we_called;
    bool     answered;      /* a call: whether we confirm it */
    double   snr_db;        /* the PDU's, as received; NAN if none */
    int      peer_snr_db;   /* LINKED, we called: the SNR the peer measured of our request */
    bool     peer_snr_valid;
    const wale_lsu *pdu;    /* WALE_EV_PDU */
    wale_end end;           /* ENDED: why */
    const char *text;       /* ENDED: why, for people */
} wale_event;

typedef void (*wale_event_cb)(const wale_event *ev, void *user);

typedef struct {
    /* Start a transmission: the host renders it (wale_tx_symbols), keys
     * and plays it, and calls wale_link_tx_done once it has left the radio.
     * False if it cannot (the radio refused keying). */
    bool (*transmit)(const wale_tx_opts *o, const uint8_t (*pdus)[WALE_PDU_OCTETS],
                     size_t n, void *user);
    /* Whether to confirm a call from caller asking for traffic. */
    bool (*accept)(uint16_t caller, uint8_t traffic, void *user);
    wale_event_cb event;
    void *user;
} wale_link_ops;

typedef struct {
    uint16_t self;
    int      waveform;          /* our calls and soundings: WALE_WAVEFORM_* */
    uint32_t t_lbt_ms;
    uint32_t t_tune_ms;
    uint32_t t_response_ms;
    /* A capture probe with no request after it is given up after this
     * long: the longest probe a caller sends, and its request. */
    uint32_t t_captured_ms;
} wale_link_cfg;

typedef struct wale_link wale_link;

/* NULL if self is not a usable address or a waveform is wrong. */
wale_link *wale_link_new(const wale_link_cfg *cfg, const wale_link_ops *ops);
void wale_link_free(wale_link *l);

/* What the receiver decoded, at now_ms. */
void wale_link_rx(wale_link *l, const wale_rx_event *ev, int64_t now_ms);
/* Something not ours was heard on the channel (any signal): busy for LBT. */
void wale_link_heard(wale_link *l, int64_t now_ms);
/* Timers. */
void wale_link_tick(wale_link *l, int64_t now_ms);
/* The transmission asked for has left the radio. */
void wale_link_tx_done(wale_link *l, int64_t now_ms);

/* The operator's actions; false when the state does not allow them.
 * capture_ms: the capture probe before the request (G.5.5.11.2: at least
 * the shortest dwell times the channels scanned plus 2). */
bool wale_link_call(wale_link *l, uint16_t to, uint8_t traffic, uint32_t capture_ms, int64_t now_ms);
bool wale_link_terminate(wale_link *l, int64_t now_ms);
bool wale_link_sound(wale_link *l, uint8_t status, uint32_t capture_ms, int64_t now_ms);
/* Back to idle at once, sending nothing (the host stops, or retunes). */
void wale_link_reset(wale_link *l);

wale_state wale_link_state(const wale_link *l);
uint16_t   wale_link_peer(const wale_link *l);
uint8_t    wale_link_traffic(const wale_link *l);
int        wale_link_waveform(const wale_link *l);
bool       wale_link_we_called(const wale_link *l);
const char *wale_state_name(wale_state s);

/* Capture probe blocks for a probe of at least ms. */
unsigned wale_capture_blocks_for(uint32_t ms);

#endif
