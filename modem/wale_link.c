/* wale_link - see wale_link.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "wale_link.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Table G-II: t_TLC is 13.33 ms, one 32-symbol TLC block. A transmission
 * with no capture probe (a confirm, a termination in a link) starts with
 * it, so the radio's level control has settled before the preamble. */
#define TLC_BLOCKS_DEFAULT 1

struct wale_link {
    wale_link_cfg cfg;
    wale_link_ops ops;
    wale_state st;
    uint16_t peer;
    uint8_t  traffic;
    int      waveform;          /* the link's: the request's */
    bool     we_called;
    int64_t  deadline_ms;
    int64_t  lbt_from_ms;
    int64_t  heard_ms;          /* something not ours last heard; INT64_MIN never */
    uint32_t capture_ms;        /* our call's or sounding's probe */
    uint8_t  sound_status;
    bool     lbt_for_sound;
    double   req_snr_db;        /* the request we answer, as heard */
    wale_end end;               /* why, once our LSU_Term has gone */
    const char *end_text;
};

const char *wale_state_name(wale_state s)
{
    switch (s)
    {
    case WALE_IDLE:        return "IDLE";
    case WALE_CAPTURED:    return "CAPTURED";
    case WALE_LBT:         return "LBT";
    case WALE_CALLING:     return "CALLING";
    case WALE_WAITING:     return "WAITING";
    case WALE_CONFIRMING:  return "CONFIRMING";
    case WALE_ANSWERING:   return "ANSWERING";
    case WALE_LINKED:      return "LINKED";
    case WALE_TERMINATING: return "TERMINATING";
    case WALE_SOUNDING:    return "SOUNDING";
    }
    return "?";
}

unsigned wale_capture_blocks_for(uint32_t ms)
{
    return (ms + WALE_CAPTURE_BLOCK_MS - 1) / WALE_CAPTURE_BLOCK_MS;
}

static void emit(wale_link *l, wale_event *ev)
{
    ev->state = l->st;
    if (l->ops.event)
        l->ops.event(ev, l->ops.user);
}

static void set_state(wale_link *l, wale_state s)
{
    if (l->st == s)
        return;
    l->st = s;
    wale_event ev = { .kind = WALE_EV_STATE, .peer = l->peer, .snr_db = NAN };
    emit(l, &ev);
}

static void ended(wale_link *l, wale_end end, const char *why)
{
    uint16_t peer = l->peer;
    bool we_called = l->we_called;
    l->peer = 0;
    l->we_called = false;
    set_state(l, WALE_IDLE);
    wale_event ev = { .kind = WALE_EV_ENDED, .peer = peer, .we_called = we_called,
                      .end = end, .text = why, .snr_db = NAN };
    emit(l, &ev);
}

/* One PDU, sent in waveform w after a probe of capture_blocks (or TLC). */
static bool send_one(wale_link *l, const wale_lsu *lsu, int w, unsigned capture_blocks)
{
    uint8_t pdu[1][WALE_PDU_OCTETS];
    if (!wale_lsu_pack(lsu, pdu[0]))
        return false;
    wale_tx_opts o = { .waveform = w, .capture_blocks = capture_blocks,
                       .tlc_blocks = capture_blocks ? 0 : TLC_BLOCKS_DEFAULT };
    return l->ops.transmit && l->ops.transmit(&o, (const uint8_t (*)[WALE_PDU_OCTETS]) pdu, 1, l->ops.user);
}

/* The link's caller and called, whoever sends. */
static void roles(const wale_link *l, uint16_t *caller, uint16_t *called)
{
    *caller = l->we_called ? l->cfg.self : l->peer;
    *called = l->we_called ? l->peer : l->cfg.self;
}

static void send_term(wale_link *l, uint8_t reason, unsigned capture_blocks, wale_end end, const char *why)
{
    wale_lsu t = { .type = WALE_LSU_TERM, .code = reason };
    roles(l, &t.caller, &t.called);
    l->end = end;
    l->end_text = why;
    if (send_one(l, &t, l->waveform, capture_blocks))
        set_state(l, WALE_TERMINATING);
    else
        ended(l, end, why);         /* could not key: over all the same */
}

wale_link *wale_link_new(const wale_link_cfg *cfg, const wale_link_ops *ops)
{
    if (cfg->self == WALE_ADDR_NONE
        || (cfg->self & WALE_ADDR_RESERVED_MASK) == WALE_ADDR_RESERVED_MASK
        || (cfg->waveform != WALE_WAVEFORM_DEEP && cfg->waveform != WALE_WAVEFORM_FAST))
        return NULL;
    wale_link *l = calloc(1, sizeof *l);
    if (!l)
        return NULL;
    l->cfg = *cfg;
    l->ops = *ops;
    l->st = WALE_IDLE;
    l->heard_ms = INT64_MIN;
    return l;
}

void wale_link_free(wale_link *l)
{
    free(l);
}

void wale_link_reset(wale_link *l)
{
    l->peer = 0;
    l->we_called = false;
    set_state(l, WALE_IDLE);
}

void wale_link_heard(wale_link *l, int64_t now_ms)
{
    l->heard_ms = now_ms;
}

/* A request: answered if it is for us and we take it. */
static void got_request(wale_link *l, const wale_lsu *p, const wale_rx_event *ev, int64_t now_ms)
{
    bool for_us = p->called == l->cfg.self && p->caller != l->cfg.self;
    if (!for_us)
    {
        if (l->st == WALE_CAPTURED)
            set_state(l, WALE_IDLE);    /* the probe was for someone else */
        return;
    }
    /* idle, or a caller trying again that missed our confirm */
    bool again = (l->st == WALE_LINKED || l->st == WALE_CONFIRMING) && !l->we_called && p->caller == l->peer;
    if (l->st != WALE_IDLE && l->st != WALE_CAPTURED && !again)
        return;
    bool take = l->ops.accept && l->ops.accept(p->caller, p->code, l->ops.user);
    wale_event c = { .kind = WALE_EV_CALL, .peer = p->caller, .traffic = p->code,
                     .waveform = ev->waveform, .answered = take, .snr_db = ev->snr_db };
    emit(l, &c);
    if (!take)
    {
        if (l->st == WALE_CAPTURED)
            set_state(l, WALE_IDLE);
        return;
    }
    l->peer = p->caller;
    l->traffic = p->code;
    l->waveform = ev->waveform;
    l->we_called = false;
    l->req_snr_db = ev->snr_db;
    l->deadline_ms = now_ms + l->cfg.t_tune_ms + WALE_T_HANDSHAKE_MS;   /* T_confirm */
    set_state(l, WALE_CONFIRMING);
}

void wale_link_rx(wale_link *l, const wale_rx_event *ev, int64_t now_ms)
{
    if (ev->kind == WALE_RX_PROBE)
    {
        l->heard_ms = now_ms;
        if (l->st == WALE_IDLE)
        {
            l->deadline_ms = now_ms + l->cfg.t_captured_ms;
            set_state(l, WALE_CAPTURED);
        }
        return;
    }
    wale_lsu p;
    if (!ev->crc_ok || !wale_lsu_parse(ev->pdu, &p))
    {
        l->heard_ms = now_ms;
        return;
    }
    if (p.caller == l->cfg.self && p.type != WALE_LSU_CONF && p.type != WALE_LSU_TERM)
        return;                         /* our own, heard back */
    l->heard_ms = now_ms;
    wale_event e = { .kind = WALE_EV_PDU, .pdu = &p, .waveform = ev->waveform, .snr_db = ev->snr_db };
    emit(l, &e);

    switch (p.type)
    {
    case WALE_LSU_REQ:
        got_request(l, &p, ev, now_ms);
        break;
    case WALE_LSU_CONF:
        if (l->st == WALE_WAITING && p.caller == l->cfg.self && p.called == l->peer)
        {
            set_state(l, WALE_LINKED);
            wale_event k = { .kind = WALE_EV_LINKED, .peer = l->peer, .traffic = l->traffic,
                             .waveform = l->waveform, .we_called = true, .snr_db = ev->snr_db,
                             .peer_snr_db = wale_snr_db(p.code), .peer_snr_valid = true };
            emit(l, &k);
        }
        else if (l->st == WALE_CAPTURED)
            set_state(l, WALE_IDLE);
        break;
    case WALE_LSU_TERM:
    {
        bool ours = (p.caller == l->cfg.self && p.called == l->peer)
                    || (p.caller == l->peer && p.called == l->cfg.self);
        bool in_link = l->st == WALE_LINKED || l->st == WALE_WAITING || l->st == WALE_CONFIRMING;
        if (ours && in_link && l->peer)
            ended(l, WALE_END_BY_PEER, p.code == WALE_REASON_NO_MORE_TRAFFIC ? "the peer ended the link"
                   : p.code == WALE_REASON_NO_RESPONSE ? "the peer heard no response"
                   : "the peer ended the link (another reason)");
        else if (l->st == WALE_CAPTURED)
            set_state(l, WALE_IDLE);
        break;
    }
    case WALE_LSU_STATUS:
    {
        wale_event s = { .kind = WALE_EV_SOUNDING, .peer = p.caller, .status = p.code,
                         .waveform = ev->waveform, .snr_db = ev->snr_db };
        emit(l, &s);
        if (l->st == WALE_CAPTURED)
            set_state(l, WALE_IDLE);
        break;
    }
    default:
        if (l->st == WALE_CAPTURED)
            set_state(l, WALE_IDLE);
        break;
    }
}

static void send_call(wale_link *l)
{
    wale_lsu r = { .type = WALE_LSU_REQ, .code = l->traffic, .ec = WALE_EC_3KHZ,
                   .caller = l->cfg.self, .called = l->peer, .vec_a = WALE_SUBCH_3KHZ };
    if (send_one(l, &r, l->waveform, wale_capture_blocks_for(l->capture_ms)))
        set_state(l, WALE_CALLING);
    else
        ended(l, WALE_END_NO_KEY, "the radio would not key");
}

static void send_sound(wale_link *l)
{
    wale_lsu s = { .type = WALE_LSU_STATUS, .code = l->sound_status, .ec = WALE_EC_3KHZ,
                   .caller = l->cfg.self, .vec_a = WALE_SUBCH_3KHZ };
    if (send_one(l, &s, l->cfg.waveform, wale_capture_blocks_for(l->capture_ms)))
        set_state(l, WALE_SOUNDING);
    else
        ended(l, WALE_END_NO_KEY, "the radio would not key");
}

static void send_conf(wale_link *l)
{
    wale_lsu c = { .type = WALE_LSU_CONF, .code = wale_snr_field(l->req_snr_db), .ec = WALE_EC_3KHZ,
                   .caller = l->peer, .called = l->cfg.self,
                   .vec_a = WALE_SUBCH_3KHZ, .vec_b = WALE_SUBCH_3KHZ };
    if (send_one(l, &c, l->waveform, 0))
        set_state(l, WALE_ANSWERING);
    else
        ended(l, WALE_END_NO_KEY, "the radio would not key");
}

void wale_link_tick(wale_link *l, int64_t now_ms)
{
    switch (l->st)
    {
    case WALE_CAPTURED:
        if (now_ms >= l->deadline_ms)
            set_state(l, WALE_IDLE);    /* a probe with no request after it */
        break;
    case WALE_LBT:
        if (now_ms < l->lbt_from_ms + l->cfg.t_lbt_ms)
            break;
        if (l->heard_ms >= l->lbt_from_ms)
            ended(l, WALE_END_BUSY, l->lbt_for_sound ? "the channel is busy: no sounding" : "the channel is busy");
        else if (l->lbt_for_sound)
            send_sound(l);
        else
            send_call(l);
        break;
    case WALE_WAITING:
        if (now_ms >= l->deadline_ms)
            send_term(l, WALE_REASON_NO_RESPONSE, wale_capture_blocks_for(l->capture_ms),
                      WALE_END_NO_RESPONSE, "no response");
        break;
    case WALE_CONFIRMING:
        if (now_ms >= l->deadline_ms)
            send_conf(l);
        break;
    default:
        break;
    }
}

void wale_link_tx_done(wale_link *l, int64_t now_ms)
{
    switch (l->st)
    {
    case WALE_CALLING:
        l->deadline_ms = now_ms + l->cfg.t_response_ms + l->cfg.t_tune_ms;
        set_state(l, WALE_WAITING);
        break;
    case WALE_ANSWERING:
    {
        set_state(l, WALE_LINKED);
        wale_event k = { .kind = WALE_EV_LINKED, .peer = l->peer, .traffic = l->traffic,
                         .waveform = l->waveform, .we_called = false, .snr_db = l->req_snr_db };
        emit(l, &k);
        break;
    }
    case WALE_TERMINATING:
        ended(l, l->end, l->end_text ? l->end_text : "ended");
        break;
    case WALE_SOUNDING:
        set_state(l, WALE_IDLE);
        break;
    default:
        break;
    }
}

bool wale_link_call(wale_link *l, uint16_t to, uint8_t traffic, uint32_t capture_ms, int64_t now_ms)
{
    if ((l->st != WALE_IDLE && l->st != WALE_CAPTURED) || to == l->cfg.self
        || to == WALE_ADDR_NONE || traffic > WALE_FIELD6_MAX)
        return false;
    l->peer = to;
    l->traffic = traffic;
    l->waveform = l->cfg.waveform;
    l->we_called = true;
    l->capture_ms = capture_ms;
    l->lbt_for_sound = false;
    l->lbt_from_ms = now_ms;
    set_state(l, WALE_LBT);
    return true;
}

bool wale_link_sound(wale_link *l, uint8_t status, uint32_t capture_ms, int64_t now_ms)
{
    if (l->st != WALE_IDLE || status > WALE_FIELD6_MAX)
        return false;
    l->sound_status = status;
    l->capture_ms = capture_ms;
    l->lbt_for_sound = true;
    l->lbt_from_ms = now_ms;
    set_state(l, WALE_LBT);
    return true;
}

bool wale_link_terminate(wale_link *l, int64_t now_ms)
{
    (void) now_ms;
    switch (l->st)
    {
    case WALE_LINKED:
        /* the peer is on the channel: no probe (wale_link.h) */
        send_term(l, WALE_REASON_NO_MORE_TRAFFIC, 0, WALE_END_BY_US, "we ended the link");
        return true;
    case WALE_LBT:
        ended(l, WALE_END_CANCELLED, "cancelled");
        return true;
    case WALE_WAITING:
        send_term(l, WALE_REASON_NO_RESPONSE, wale_capture_blocks_for(l->capture_ms),
                  WALE_END_CANCELLED, "cancelled");
        return true;
    default:
        return false;
    }
}

wale_state wale_link_state(const wale_link *l) { return l->st; }
uint16_t wale_link_peer(const wale_link *l) { return l->peer; }
uint8_t wale_link_traffic(const wale_link *l) { return l->traffic; }
int wale_link_waveform(const wale_link *l) { return l->waveform; }
bool wale_link_we_called(const wale_link *l) { return l->we_called; }
