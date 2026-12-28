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
#define MS_PER_S 1000

struct wale_link {
    wale_link_cfg cfg;
    wale_link_ops ops;
    wale_state st;
    uint16_t peer;
    uint8_t  traffic;
    int      waveform;          /* the link's: the request's */
    bool     we_called;
    bool     term_probe_seen;   /* one capture window per LQA response */
    int64_t  deadline_ms;
    int64_t  lbt_from_ms;
    int64_t  heard_ms;          /* something not ours last heard; INT64_MIN never */
    uint32_t capture_ms;        /* our call's or sounding's probe */
    uint8_t  sound_status;
    int      sound_waveform;
    bool     lbt_for_sound;
    double   req_snr_db;        /* the request we answer, as heard */
    wale_end end;               /* why, once our LSU_Term has gone */
    const char *end_text;
    /* our call's text message */
    uint8_t  msg[WALE_CALL_MSG_PDUS][WALE_PDU_OCTETS];
    size_t   n_msg;
    /* a request for us: its message still coming (req_waiting), or ringing */
    bool     req_waiting;
    wale_lsu req;
    int      req_waveform;
    double   req_snr;
    int64_t  confirm_at;        /* T_confirm after the request's transmission */
    int64_t  request_end_ms;    /* start of LQA listen-before-response */
    int64_t  ring_until;
    bool     refuse;            /* CONFIRMING: refuse it instead */
    /* the transmission being heard, and its message */
    struct {
        bool     on;
        uint64_t sample;        /* its receiver event's: one a transmission */
        int      waveform;
        int64_t  until;         /* over if nothing more is heard by then */
        bool     expect;        /* a leading PDU said a message follows */
        bool     any;           /* a message PDU heard */
        uint16_t from, to;
        unsigned first;         /* the index of the message's first PDU */
        unsigned seen;          /* its PDUs heard, good or not */
        unsigned total;         /* its PDUs, once a countdown says; 0 before */
        uint8_t  proto;
        uint8_t  padding;
        bool     have[WALE_TX_MAX_PDUS];
        uint8_t  data[WALE_TX_MAX_PDUS][WALE_MSG_OCTETS];
    } rxm;
    char     msg_text[WALE_MSG_TEXT_MAX + 1];   /* the last message heard, as text */
    uint8_t  msg_bin[WALE_MSG_TEXT_MAX];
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
    case WALE_RINGING:     return "RINGING";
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

/* A transmission in waveform w after a probe of capture_blocks (or TLC). */
static bool send_pdus(wale_link *l, const uint8_t (*pdus)[WALE_PDU_OCTETS], size_t n, int w,
                      unsigned capture_blocks)
{
    wale_tx_opts o = { .waveform = w, .capture_blocks = capture_blocks,
                       .tlc_blocks = capture_blocks ? 0 : TLC_BLOCKS_DEFAULT };
    return l->ops.transmit && l->ops.transmit(&o, pdus, n, l->ops.user);
}

/* One PDU. */
static bool send_one(wale_link *l, const wale_lsu *lsu, int w, unsigned capture_blocks)
{
    uint8_t pdu[1][WALE_PDU_OCTETS];
    if (!wale_lsu_pack(lsu, pdu[0]))
        return false;
    return send_pdus(l, (const uint8_t (*)[WALE_PDU_OCTETS]) pdu, 1, w, capture_blocks);
}

/* A PDU's air time in waveform w (ms). */
static int64_t pdu_ms(int w)
{
    long sym = w == WALE_WAVEFORM_DEEP ? WALE_DEEP_PDU_SYMBOLS : WALE_FAST_PDU_SYMBOLS;
    return (int64_t) sym * MS_PER_S / WALE_SYMBOL_RATE;
}

/* How long a call may ring: until the caller, waiting t_response + t_tune
 * from the end of its transmission, could still hear our confirm whole. */
static int64_t ring_window_ms(const wale_link *l, int w)
{
    wale_tx_opts o = { .waveform = w, .tlc_blocks = TLC_BLOCKS_DEFAULT };
    int64_t conf = (int64_t) wale_tx_symbol_count(&o, 1) * MS_PER_S / WALE_SYMBOL_RATE;
    int64_t win = (int64_t) l->cfg.t_response_ms + l->cfg.t_tune_ms - conf - WALE_ANSWER_MARGIN_MS;
    if (l->cfg.t_accept_ms && (int64_t) l->cfg.t_accept_ms < win)
        win = l->cfg.t_accept_ms;
    return win;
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
    else if (l->traffic == WALE_TRAFFIC_LQA && (end == WALE_END_LQA || end == WALE_END_NO_RESPONSE))
        ended(l, WALE_END_NO_KEY, "could not send LQA termination");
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
    l->req_waiting = false;
    l->rxm.on = false;
    set_state(l, WALE_IDLE);
}

void wale_link_heard(wale_link *l, int64_t now_ms)
{
    l->heard_ms = now_ms;
}

/* A request for us, its message (if any) read: confirm it, let it ring,
 * or leave it, as the host says. */
static void handle_request(wale_link *l, int64_t now_ms)
{
    l->req_waiting = false;
    const wale_lsu *p = &l->req;
    wale_answer a = l->ops.accept ? l->ops.accept(p->caller, p->code, l->ops.user) : WALE_ANSWER_NO;
    const int64_t window = ring_window_ms(l, l->req_waveform);
    if (a == WALE_ANSWER_ASK && window <= 0)
        a = WALE_ANSWER_NO;
    wale_event c = { .kind = WALE_EV_CALL, .peer = p->caller, .traffic = p->code,
                     .waveform = l->req_waveform, .answered = a == WALE_ANSWER_YES,
                     .ringing = a == WALE_ANSWER_ASK, .snr_db = l->req_snr, .text = l->msg_text };
    emit(l, &c);
    if (a == WALE_ANSWER_NO)
    {
        if (l->st == WALE_CAPTURED)
            set_state(l, WALE_IDLE);
        return;
    }
    l->peer = p->caller;
    l->traffic = p->code;
    l->waveform = l->req_waveform;
    l->we_called = false;
    l->req_snr_db = l->req_snr;
    l->request_end_ms = now_ms;
    l->refuse = false;
    l->confirm_at = now_ms + l->cfg.t_tune_ms + WALE_T_HANDSHAKE_MS;   /* T_confirm */
    if (a == WALE_ANSWER_YES)
    {
        l->deadline_ms = l->confirm_at;
        set_state(l, WALE_CONFIRMING);
    }
    else
    {
        l->ring_until = now_ms + window;
        set_state(l, WALE_RINGING);
    }
}

/* A request: for us, and when we are free (or the caller tries again,
 * having missed our confirm), handled once its transmission is read. */
static void got_request(wale_link *l, const wale_lsu *p, const wale_rx_event *ev, int64_t now_ms)
{
    bool for_us = p->called == l->cfg.self && p->caller != l->cfg.self;
    if (!for_us)
    {
        if (l->st == WALE_CAPTURED)
            set_state(l, WALE_IDLE);    /* the probe was for someone else */
        return;
    }
    bool again = (l->st == WALE_LINKED || l->st == WALE_CONFIRMING) && !l->we_called &&
                 p->caller == l->peer && p->code == l->traffic;
    if (l->st != WALE_IDLE && l->st != WALE_CAPTURED && !again)
        return;
    l->req = *p;
    l->req_waveform = ev->waveform;
    l->req_snr = ev->snr_db;
    l->msg_text[0] = '\0';
    if (p->more)
    {
        /* its message follows: hold the scan until it is read */
        l->req_waiting = true;
        if (l->st == WALE_IDLE)
            set_state(l, WALE_CAPTURED);
        return;
    }
    handle_request(l, now_ms);
}

/* The message heard so far, reported; the next starts afresh. */
static void msg_emit(wale_link *l)
{
    if (!l->rxm.any)
        return;
    const bool text = l->rxm.proto == WALE_PROTO_TEXT;
    const unsigned n = l->rxm.total ? l->rxm.total : l->rxm.seen;
    size_t len = 0;
    unsigned lost = 0;
    for (unsigned i = 0; i < n && i < WALE_TX_MAX_PDUS; i++)
    {
        size_t k = WALE_MSG_OCTETS;
        if (l->rxm.total && i == n - 1)
            k -= l->rxm.padding;
        if (!l->rxm.have[i])
            lost++;
        for (size_t j = 0; j < k && len < WALE_MSG_TEXT_MAX; j++, len++)
        {
            if (!l->rxm.have[i])
            {
                l->msg_text[len] = WALE_TEXT_LOST;
                l->msg_bin[len] = 0;
                continue;
            }
            l->msg_bin[len] = l->rxm.data[i][j];
            l->msg_text[len] = text ? wale_text_char(l->rxm.data[i][j]) : '\0';
        }
    }
    if (text)
        while (len > 0 && l->msg_text[len - 1] == '\0')
            len--;                      /* NUL padding */
    l->msg_text[text ? len : 0] = '\0';
    for (size_t j = 0; text && j < len; j++)
        if (l->msg_text[j] == '\0')
            l->msg_text[j] = WALE_TEXT_LOST;    /* a NUL inside: not text */
    wale_event m = { .kind = WALE_EV_MESSAGE, .peer = l->rxm.from, .to = l->rxm.to,
                     .waveform = l->rxm.waveform, .binary = !text, .data = l->msg_bin, .len = len,
                     .text = text ? l->msg_text : "", .lost = lost, .snr_db = NAN };
    emit(l, &m);
    l->rxm.any = l->rxm.expect = false;
    l->rxm.seen = l->rxm.total = 0;
    memset(l->rxm.have, 0, sizeof(l->rxm.have));
}

/* The transmission heard is over: its message, then the request it held. */
static void rx_end(wale_link *l, int64_t now_ms)
{
    msg_emit(l);
    l->rxm.on = false;
    if (l->req_waiting)
        handle_request(l, now_ms);
}

/* A message PDU, or one of a message that failed its CRC (m NULL). */
static void got_msg_pdu(wale_link *l, const wale_msg_pdu *m, unsigned index, int64_t now_ms)
{
    if (!m)
    {
        if ((!l->rxm.any && !l->rxm.expect) || index < l->rxm.first)
            return;
        unsigned slot = index - l->rxm.first;
        if (slot + 1 > l->rxm.seen)
            l->rxm.seen = slot + 1;
    }
    else
    {
        if (m->som && l->rxm.any)
            msg_emit(l);                /* a second message in the transmission */
        if (!l->rxm.any && (!l->rxm.expect || m->som))
            l->rxm.first = index;
        if (index < l->rxm.first || index - l->rxm.first >= WALE_TX_MAX_PDUS)
            return;
        unsigned slot = index - l->rxm.first;
        l->rxm.any = true;
        l->rxm.proto = m->proto;
        l->rxm.have[slot] = true;
        memcpy(l->rxm.data[slot], m->data, WALE_MSG_OCTETS);
        if (slot + 1 > l->rxm.seen)
            l->rxm.seen = slot + 1;
        l->rxm.total = slot + m->countdown + 1u;
        if (m->eom)
            l->rxm.padding = m->padding;
    }
    if (l->rxm.total && l->rxm.seen >= l->rxm.total)
    {
        /* the message is whole (or its last PDU lost): the request it
         * came with is answered from here, T_confirm on */
        msg_emit(l);
        if (l->req_waiting)
            handle_request(l, now_ms);
    }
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
        else if (l->st == WALE_LINKED && !l->we_called && l->traffic == WALE_TRAFFIC_LQA &&
                 !l->term_probe_seen && now_ms < l->deadline_ms)
        {
            /* A caller that missed our confirm sends a probed NO_RESPONSE
             * TERM. Allow the same capture window as for a request, once:
             * repeated or unrelated probes must not keep us linked. */
            l->term_probe_seen = true;
            int64_t until = now_ms + l->cfg.t_captured_ms;
            if (until > l->deadline_ms)
                l->deadline_ms = until;
        }
        return;
    }
    /* one transmission's PDUs share their event's sample */
    if (l->rxm.on && (ev->sample != l->rxm.sample || ev->index == 0))
        rx_end(l, now_ms);
    if (!l->rxm.on)
    {
        memset(&l->rxm, 0, sizeof(l->rxm));
        l->rxm.on = true;
        l->rxm.sample = ev->sample;
        l->rxm.waveform = ev->waveform;
    }
    l->rxm.until = now_ms + pdu_ms(ev->waveform) + WALE_MSG_GAP_MS;
    if (!ev->crc_ok)
    {
        l->heard_ms = now_ms;
        got_msg_pdu(l, NULL, ev->index, now_ms);
        return;
    }
    wale_msg_pdu mp;
    if (wale_msg_parse(ev->pdu, &mp))
    {
        l->heard_ms = now_ms;
        got_msg_pdu(l, &mp, ev->index, now_ms);
        return;
    }
    wale_msg_hdr h;
    if (wale_msg_hdr_parse(ev->pdu, &h))
    {
        l->heard_ms = now_ms;
        l->rxm.expect = true;
        l->rxm.first = ev->index + 1;
        l->rxm.from = h.sender;
        l->rxm.to = h.recipient;
        return;
    }
    wale_lsu p;
    if (!wale_lsu_parse(ev->pdu, &p))
    {
        l->heard_ms = now_ms;
        return;
    }
    if (p.caller == l->cfg.self && p.type != WALE_LSU_CONF && p.type != WALE_LSU_TERM)
        return;                         /* our own, heard back */
    l->heard_ms = now_ms;
    if (p.more)
    {
        l->rxm.expect = true;
        l->rxm.first = ev->index + 1;
        /* who sends it: a confirm, the station called */
        l->rxm.from = p.type == WALE_LSU_CONF ? p.called : p.caller;
        l->rxm.to = p.type == WALE_LSU_CONF ? p.caller : p.called;
    }
    wale_event e = { .kind = WALE_EV_PDU, .pdu = &p, .waveform = ev->waveform, .snr_db = ev->snr_db };
    emit(l, &e);

    switch (p.type)
    {
    case WALE_LSU_REQ:
        got_request(l, &p, ev, now_ms);
        break;
    case WALE_LSU_CONF:
        if (l->st == WALE_WAITING && p.caller == l->cfg.self && p.called == l->peer &&
            ev->waveform == l->waveform)
        {
            if (l->traffic == WALE_TRAFFIC_LQA)
            {
                /* G.5.5.10.2: no traffic phase. Allow the peer to drain
                 * its confirm and switch back to RX before the final PDU. */
                l->deadline_ms = now_ms + l->cfg.t_tune_ms + WALE_T_HANDSHAKE_MS;
                l->end = WALE_END_LQA;
                l->end_text = "LQA complete";
            }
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
        bool in_link = l->st == WALE_LINKED || l->st == WALE_WAITING || l->st == WALE_CONFIRMING
                       || l->st == WALE_RINGING;
        if (ours && in_link && l->peer && l->st == WALE_WAITING && p.code == WALE_REASON_REFUSED)
            ended(l, WALE_END_REFUSED, "the station refused the call");
        else if (ours && in_link && l->peer)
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
    wale_lsu r = { .type = WALE_LSU_REQ, .code = l->traffic, .ec = WALE_EC_3KHZ, .more = l->n_msg > 0,
                   .caller = l->cfg.self, .called = l->peer, .vec_a = WALE_SUBCH_3KHZ };
    uint8_t pdus[WALE_TX_MAX_PDUS][WALE_PDU_OCTETS];
    wale_lsu_pack(&r, pdus[0]);
    memcpy(pdus[1], l->msg, l->n_msg * WALE_PDU_OCTETS);
    if (send_pdus(l, (const uint8_t (*)[WALE_PDU_OCTETS]) pdus, 1 + l->n_msg, l->waveform,
                  wale_capture_blocks_for(l->capture_ms)))
        set_state(l, WALE_CALLING);
    else
        ended(l, WALE_END_NO_KEY, "the radio would not key");
}

static void send_sound(wale_link *l)
{
    wale_lsu s = { .type = WALE_LSU_STATUS, .code = l->sound_status, .ec = WALE_EC_3KHZ,
                   .caller = l->cfg.self, .vec_a = WALE_SUBCH_3KHZ };
    if (send_one(l, &s, l->sound_waveform, wale_capture_blocks_for(l->capture_ms)))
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
    if (l->rxm.on && now_ms >= l->rxm.until)
        rx_end(l, now_ms);
    switch (l->st)
    {
    case WALE_CAPTURED:
        if (now_ms >= l->deadline_ms && !l->req_waiting)
            set_state(l, WALE_IDLE);    /* a probe with no request after it */
        break;
    case WALE_RINGING:
        if (now_ms >= l->ring_until)
            ended(l, WALE_END_NOT_ANSWERED, "not answered in time");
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
        if (now_ms < l->deadline_ms)
            break;
        if (l->traffic == WALE_TRAFFIC_LQA && l->heard_ms > l->request_end_ms)
            ended(l, WALE_END_BUSY, "busy during LQA listen before response");
        else if (l->refuse)
            send_term(l, WALE_REASON_REFUSED, 0, WALE_END_REFUSED_BY_US, "we refused the call");
        else
            send_conf(l);
        break;
    case WALE_LINKED:
        if (l->traffic != WALE_TRAFFIC_LQA || now_ms < l->deadline_ms)
            break;
        if (l->we_called)
            send_term(l, WALE_REASON_NO_MORE_TRAFFIC, 0, l->end, l->end_text);
        else
            ended(l, WALE_END_LQA_TIMEOUT, "LQA termination not heard");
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
        /* Bound the responder's hold if the caller or its TERM disappears. */
        l->term_probe_seen = false;
        if (l->traffic == WALE_TRAFFIC_LQA)
            l->deadline_ms = now_ms + l->cfg.t_response_ms + l->cfg.t_tune_ms + pdu_ms(l->waveform);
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

/* A call's or sounding's waveform: WALE_WAVEFORM_*, the cfg's for
 * WALE_LINK_WAVEFORM_CFG; -1 if not one. */
static int waveform_of(const wale_link *l, int waveform)
{
    if (waveform == WALE_LINK_WAVEFORM_CFG)
        return l->cfg.waveform;
    return waveform == WALE_WAVEFORM_DEEP || waveform == WALE_WAVEFORM_FAST ? waveform : -1;
}

bool wale_link_call(wale_link *l, uint16_t to, uint8_t traffic, const char *text, int waveform,
                    uint32_t capture_ms, int64_t now_ms)
{
    const int w = waveform_of(l, waveform);
    if ((l->st != WALE_IDLE && l->st != WALE_CAPTURED) || to == l->cfg.self
        || to == WALE_ADDR_NONE || traffic > WALE_FIELD6_MAX || w < 0)
        return false;
    size_t n_msg = 0;
    if (text && text[0])
    {
        n_msg = wale_msg_split(WALE_PROTO_TEXT, (const uint8_t *) text, strlen(text), l->msg, WALE_CALL_MSG_PDUS);
        if (!n_msg)
            return false;               /* too long, or not 7-bit */
    }
    l->n_msg = n_msg;
    l->peer = to;
    l->traffic = traffic;
    l->waveform = w;
    l->we_called = true;
    l->capture_ms = capture_ms;
    l->lbt_for_sound = false;
    l->lbt_from_ms = now_ms;
    set_state(l, WALE_LBT);
    return true;
}

bool wale_link_sound(wale_link *l, uint8_t status, int waveform, uint32_t capture_ms, int64_t now_ms)
{
    const int w = waveform_of(l, waveform);
    if (l->st != WALE_IDLE || status > WALE_FIELD6_MAX || w < 0)
        return false;
    l->sound_status = status;
    l->sound_waveform = w;
    l->capture_ms = capture_ms;
    l->lbt_for_sound = true;
    l->lbt_from_ms = now_ms;
    set_state(l, WALE_LBT);
    return true;
}

bool wale_link_answer(wale_link *l, bool accept, int64_t now_ms)
{
    if (l->st != WALE_RINGING)
        return false;
    l->refuse = !accept;
    l->deadline_ms = now_ms > l->confirm_at ? now_ms : l->confirm_at;
    set_state(l, WALE_CONFIRMING);
    return true;
}

bool wale_link_terminate(wale_link *l, int64_t now_ms)
{
    (void) now_ms;
    switch (l->st)
    {
    case WALE_LINKED:
        if (l->traffic == WALE_TRAFFIC_LQA && l->we_called)
        {
            /* Keep the scheduled TERM, suppress any further channel. */
            l->end = WALE_END_CANCELLED;
            l->end_text = "cancelled";
            return true;
        }
        /* the peer is on the channel: no probe (wale_link.h) */
        send_term(l, WALE_REASON_NO_MORE_TRAFFIC, 0, WALE_END_BY_US, "we ended the link");
        return true;
    case WALE_LBT:
    case WALE_CALLING:  /* host stopped the probe before the request */
        ended(l, WALE_END_CANCELLED, "cancelled");
        return true;
    case WALE_TERMINATING:
        /* Finish the timeout's LSU_Term once, but suppress the retry. */
        if (!l->we_called || (l->end != WALE_END_NO_RESPONSE && l->end != WALE_END_LQA))
            return false;
        l->end = WALE_END_CANCELLED;
        l->end_text = "cancelled";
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
