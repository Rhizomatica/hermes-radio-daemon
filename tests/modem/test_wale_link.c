/* Unit tests for modem/wale_pdu.c and modem/wale_link.c: the link setup
 * and message PDUs, the address table, and two link layers calling each
 * other over a channel that delivers each PDU at the end of its air time.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "wale_link.h"
#include "wale_pdu.h"
#include "wale_tx.h"

void setUp(void) {}
void tearDown(void) {}

#define ADDR_A          1
#define ADDR_B          2
#define ADDR_OTHER      3
#define STEP_MS         5
#define SNR_HEARD_DB    5.0
/* a call's probe: three channels at a 200 ms dwell (G.5.5.11.2) */
#define CAPTURE_MS      (WALE_D_MIN_MS * (3 + 2))
#define T_CAPTURED_MS   8000
#define MAX_PDUS        WALE_TX_MAX_PDUS
#define MS_PER_S        1000
/* long enough for any exchange here (a Deep call with a message, its
 * timeout and term) */
#define RUN_MS          40000
/* an AMD of 19 characters: 3 message PDUs, the last with 5 octets of padding */
#define AMD_TEXT        "HELLO FROM B0AA 73"
#define AMD_PDUS        3
#define LONGEST_AMD     90      /* 2G's: 12 message PDUs */
#define LETTERS         26
/* Figure G-28: Msg_Hdr's first octet, 011 000 01 */
#define MSG_HDR_OCTET0  0x61
/* the confirm's TLC block before it (wale_link.c) */
#define TLC_BLOCKS      1

/* ── PDUs ──────────────────────────────────────────────────────────── */

static void test_pdu_request_octets(void)
{
    wale_lsu r = { .type = WALE_LSU_REQ, .code = WALE_TRAFFIC_MERCURY, .ec = WALE_EC_3KHZ,
                   .caller = 0x1234, .called = 0x5678, .vec_a = WALE_SUBCH_3KHZ };
    uint8_t pdu[WALE_PDU_OCTETS];
    TEST_ASSERT_TRUE(wale_lsu_pack(&r, pdu));
    /* Figure G-13: 010 000 VM, then traffic type and EC */
    const uint8_t want[WALE_PDU_CRC_OCTET] = { 0x40, WALE_TRAFFIC_MERCURY << 2, 0x12, 0x34, 0x56, 0x78,
                                               0x01, 0x80, 0x00, 0x00 };
    TEST_ASSERT_EQUAL_UINT8_ARRAY(want, pdu, WALE_PDU_CRC_OCTET);
    TEST_ASSERT_TRUE(wale_crc_ok(pdu));
}

static void same_lsu(const wale_lsu *a, const wale_lsu *b)
{
    TEST_ASSERT_EQUAL_UINT8(a->type, b->type);
    TEST_ASSERT_EQUAL(a->override, b->override);
    TEST_ASSERT_EQUAL(a->more, b->more);
    TEST_ASSERT_EQUAL_UINT8(a->ec, b->ec);
    TEST_ASSERT_EQUAL_UINT8(a->code, b->code);
    TEST_ASSERT_EQUAL_UINT16(a->caller, b->caller);
    TEST_ASSERT_EQUAL_UINT16(a->called, b->called);
    TEST_ASSERT_EQUAL_UINT16(a->vec_a, b->vec_a);
    TEST_ASSERT_EQUAL_UINT16(a->vec_b, b->vec_b);
    TEST_ASSERT_EQUAL_UINT8(a->count, b->count);
}

static void test_pdu_round_trip(void)
{
    const wale_lsu all[] = {
        { .type = WALE_LSU_REQ, .more = true, .code = WALE_TRAFFIC_VOICE, .caller = 7, .called = 9,
          .vec_a = WALE_SUBCH_3KHZ, .vec_b = 0x0100 },
        { .type = WALE_LSU_CONF, .code = 25, .caller = 7, .called = 9, .vec_a = 0x0080, .vec_b = 0x0180 },
        { .type = WALE_LSU_TERM, .override = true, .code = WALE_REASON_NO_RESPONSE, .caller = 7, .called = 9 },
        { .type = WALE_LSU_REQ1, .code = WALE_TRAFFIC_RADE, .ec = 1, .caller = 7, .called = 0xFFFF,
          .vec_a = WALE_SUBCH_3KHZ },
        { .type = WALE_LSU_STATUS, .code = WALE_STATUS_NO_CALLS, .caller = 7, .count = 3,
          .vec_a = WALE_SUBCH_3KHZ },
    };
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++)
    {
        uint8_t pdu[WALE_PDU_OCTETS];
        wale_lsu back;
        TEST_ASSERT_TRUE(wale_lsu_pack(&all[i], pdu));
        TEST_ASSERT_TRUE(wale_crc_ok(pdu));
        TEST_ASSERT_TRUE(wale_lsu_parse(pdu, &back));
        same_lsu(&all[i], &back);
    }
}

static void test_pdu_rejects(void)
{
    wale_lsu l = { .type = 3 };
    uint8_t pdu[WALE_PDU_OCTETS];
    TEST_ASSERT_FALSE(wale_lsu_pack(&l, pdu));             /* not a link setup type */
    l.type = WALE_LSU_REQ;
    l.code = WALE_FIELD6_MAX + 1;
    TEST_ASSERT_FALSE(wale_lsu_pack(&l, pdu));
    l.code = 0;
    TEST_ASSERT_TRUE(wale_lsu_pack(&l, pdu));
    pdu[0] = (uint8_t) (pdu[0] & 0x1F) | 0x60;             /* protocol 011: a message */
    TEST_ASSERT_FALSE(wale_lsu_parse(pdu, &l));
}

static void test_snr_field(void)
{
    TEST_ASSERT_EQUAL_UINT8(0, wale_snr_field(-20.0));
    TEST_ASSERT_EQUAL_UINT8(0, wale_snr_field(-10.0));
    TEST_ASSERT_EQUAL_UINT8(10, wale_snr_field(0.0));
    TEST_ASSERT_EQUAL_UINT8(15, wale_snr_field(5.4));
    TEST_ASSERT_EQUAL_UINT8(63, wale_snr_field(53.0));
    TEST_ASSERT_EQUAL_UINT8(63, wale_snr_field(70.0));
    TEST_ASSERT_EQUAL_UINT8(0, wale_snr_field(NAN));
    TEST_ASSERT_EQUAL_INT(-3, wale_snr_db(7));
}

/* ── addresses ─────────────────────────────────────────────────────── */

static wale_addr_table table;

static void test_msg_pdus(void)
{
    uint8_t pdus[MAX_PDUS][WALE_PDU_OCTETS];
    const char *t = AMD_TEXT;
    size_t n = wale_msg_split(WALE_PROTO_TEXT, (const uint8_t *) t, strlen(t), pdus, MAX_PDUS);
    TEST_ASSERT_EQUAL_size_t(AMD_PDUS, n);
    for (size_t i = 0; i < n; i++)
    {
        TEST_ASSERT_TRUE(wale_crc_ok(pdus[i]));
        wale_msg_pdu m;
        TEST_ASSERT_TRUE(wale_msg_parse(pdus[i], &m));
        TEST_ASSERT_EQUAL_UINT8(WALE_PROTO_TEXT, m.proto);
        TEST_ASSERT_EQUAL(i == 0, m.som);
        TEST_ASSERT_EQUAL(i == n - 1, m.eom);
        TEST_ASSERT_EQUAL_UINT8(n - 1 - i, m.countdown);
        size_t k = i == n - 1 ? WALE_MSG_OCTETS - m.padding : WALE_MSG_OCTETS;
        for (size_t j = 0; j < k; j++)
        {
            uint8_t o = m.data[j];
            unsigned ones = 0;
            for (uint8_t v = o; v; v >>= 1)
                ones += v & 1u;
            TEST_ASSERT_EQUAL_UINT(1, ones % 2);        /* odd parity */
            TEST_ASSERT_EQUAL_CHAR(t[i * WALE_MSG_OCTETS + j], wale_text_char(o));
        }
    }
    wale_msg_pdu last;
    wale_msg_parse(pdus[n - 1], &last);
    TEST_ASSERT_EQUAL_UINT8(AMD_PDUS * WALE_MSG_OCTETS - strlen(t), last.padding);
    /* a parity error is shown as lost */
    TEST_ASSERT_EQUAL_CHAR(WALE_TEXT_LOST, wale_text_char('A'));        /* 'A' has even parity */
    /* binary: as it is */
    const uint8_t bin[] = { 0x00, 0xFF, 0x80, 0x7F };
    TEST_ASSERT_EQUAL_size_t(1, wale_msg_split(WALE_PROTO_BINARY, bin, sizeof bin, pdus, MAX_PDUS));
    wale_msg_pdu b;
    TEST_ASSERT_TRUE(wale_msg_parse(pdus[0], &b));
    TEST_ASSERT_EQUAL_UINT8(WALE_PROTO_BINARY, b.proto);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(bin, b.data, sizeof bin);
    /* refused: nothing, too long, not 7-bit, not a message protocol */
    TEST_ASSERT_EQUAL_size_t(0, wale_msg_split(WALE_PROTO_TEXT, (const uint8_t *) t, 0, pdus, MAX_PDUS));
    TEST_ASSERT_EQUAL_size_t(0, wale_msg_split(WALE_PROTO_TEXT, (const uint8_t *) t, strlen(t), pdus, AMD_PDUS - 1));
    TEST_ASSERT_EQUAL_size_t(0, wale_msg_split(WALE_PROTO_TEXT, bin, sizeof bin, pdus, MAX_PDUS));
    TEST_ASSERT_EQUAL_size_t(0, wale_msg_split(WALE_PROTO_LSU, bin, sizeof bin, pdus, MAX_PDUS));
    /* a link setup PDU is not a message */
    wale_lsu r = { .type = WALE_LSU_REQ, .caller = ADDR_A, .called = ADDR_B };
    uint8_t lsu[WALE_PDU_OCTETS];
    wale_lsu_pack(&r, lsu);
    TEST_ASSERT_FALSE(wale_msg_parse(lsu, &b));
    /* Msg_Hdr: Figure G-28's first octet, and back */
    wale_msg_hdr h = { .sender = ADDR_A, .recipient = ADDR_B, .purpose = { 1, 2, 3, 4 } }, h2;
    TEST_ASSERT_TRUE(wale_msg_hdr_pack(&h, lsu));
    TEST_ASSERT_EQUAL_HEX8(MSG_HDR_OCTET0, lsu[0]);
    TEST_ASSERT_TRUE(wale_crc_ok(lsu));
    TEST_ASSERT_TRUE(wale_msg_hdr_parse(lsu, &h2));
    TEST_ASSERT_EQUAL_UINT16(ADDR_A, h2.sender);
    TEST_ASSERT_EQUAL_UINT16(ADDR_B, h2.recipient);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(h.purpose, h2.purpose, WALE_MSG_PURPOSE_OCTETS);
    TEST_ASSERT_FALSE(wale_msg_hdr_parse(pdus[0], &h2));
}

static void test_addr_table(void)
{
    char err[128];
    TEST_ASSERT_EQUAL_INT(3, wale_addr_parse(&table, "# the network\n\nb0aa 1\nB0AB 0x0102  # hex\n  B0AC\t65000\n",
                                             err, sizeof err));
    uint16_t a;
    TEST_ASSERT_TRUE(wale_addr_of(&table, "B0AA", &a));
    TEST_ASSERT_EQUAL_UINT16(1, a);
    TEST_ASSERT_TRUE(wale_addr_of(&table, "b0ab", &a));
    TEST_ASSERT_EQUAL_UINT16(0x0102, a);
    TEST_ASSERT_FALSE(wale_addr_of(&table, "B0AD", &a));
    TEST_ASSERT_EQUAL_STRING("B0AC", wale_name_of(&table, 65000));
    char text[16];
    wale_addr_text(&table, 4242, text, sizeof text);
    TEST_ASSERT_EQUAL_STRING("#4242", text);
}

static void test_addr_table_errors(void)
{
    char err[128];
    const char *bad[] = {
        "B0AA 1\nB0AA 2\n",         /* a name twice */
        "B0AA 1\nB0AB 1\n",         /* a number twice */
        "B0AA 0\n",                 /* "none" */
        "B0AA 0xFF01\n",            /* the standard's */
        "B0AA 65536\n",
        "B0AA one\n",
        "B0AA 1 2\n",
        "B0AA\n",
        "B0 AA 1\n",
        "B0-AA 1\n",
        "THISNAMEISTOOLONG 1\n",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
    {
        err[0] = '\0';
        TEST_ASSERT_EQUAL_INT_MESSAGE(-1, wale_addr_parse(&table, bad[i], err, sizeof err), bad[i]);
        TEST_ASSERT_TRUE_MESSAGE(err[0] != '\0', bad[i]);
    }
}

/* ── two stations ──────────────────────────────────────────────────── */

typedef struct station station;
struct station {
    wale_link *l;
    station *other;
    bool takes_calls;       /* accept() */
    bool rings;             /* accept() asks: wale_link_answer answers */
    bool can_key;
    bool deaf;              /* hears nothing */
    /* the transmission on the air */
    bool tx;
    bool probe_out;
    size_t delivered;       /* PDUs of it heard so far */
    uint32_t lose;          /* PDUs (by index) the other station hears fail their CRC */
    int64_t tx_start, tx_end;
    wale_tx_opts opts;
    uint8_t pdus[MAX_PDUS][WALE_PDU_OCTETS];
    size_t n;
    unsigned transmissions;
    /* what happened */
    unsigned calls, calls_answered, calls_ringing, linked, ended, soundings, captured, messages, ringing;
    char call_text[WALE_MSG_TEXT_MAX + 1];
    char msg_text[WALE_MSG_TEXT_MAX + 1];
    uint16_t msg_from, msg_to;
    unsigned msg_lost;
    int64_t ringing_at, idle_at;
    wale_end last_end;
    wale_event last_linked;
    char last_ended[64];
    uint16_t sounding_from;
    uint8_t sounding_status;
    uint8_t last_sent_type;
};

static station sa, sb;
static int64_t now;

static bool st_transmit(const wale_tx_opts *o, const uint8_t (*pdus)[WALE_PDU_OCTETS], size_t n, void *user)
{
    station *s = user;
    if (!s->can_key)
        return false;
    TEST_ASSERT_FALSE(s->tx);
    TEST_ASSERT_TRUE(n <= MAX_PDUS);
    s->tx = true;
    s->probe_out = false;
    s->delivered = 0;
    s->opts = *o;
    memcpy(s->pdus, pdus, n * WALE_PDU_OCTETS);
    s->n = n;
    s->tx_start = now;
    s->tx_end = now + (int64_t) (wale_tx_symbol_count(o, n) * MS_PER_S / WALE_SYMBOL_RATE);
    s->transmissions++;
    s->last_sent_type = (uint8_t) (pdus[0][0] >> WALE_PDU_TYPE_SHIFT & WALE_PDU_TYPE_MASK);
    return true;
}

static wale_answer st_accept(uint16_t caller, uint8_t traffic, void *user)
{
    (void) caller;
    (void) traffic;
    station *s = user;
    return s->rings ? WALE_ANSWER_ASK : s->takes_calls ? WALE_ANSWER_YES : WALE_ANSWER_NO;
}

static void st_event(const wale_event *ev, void *user)
{
    station *s = user;
    switch (ev->kind)
    {
    case WALE_EV_CALL:
        s->calls++;
        s->calls_answered += ev->answered;
        s->calls_ringing += ev->ringing;
        snprintf(s->call_text, sizeof s->call_text, "%s", ev->text);
        break;
    case WALE_EV_MESSAGE:
        s->messages++;
        snprintf(s->msg_text, sizeof s->msg_text, "%s", ev->text);
        s->msg_from = ev->peer;
        s->msg_to = ev->to;
        s->msg_lost = ev->lost;
        break;
    case WALE_EV_LINKED:
        s->linked++;
        s->last_linked = *ev;
        break;
    case WALE_EV_ENDED:
        s->ended++;
        s->last_end = ev->end;
        snprintf(s->last_ended, sizeof s->last_ended, "%s", ev->text);
        break;
    case WALE_EV_SOUNDING:
        s->soundings++;
        s->sounding_from = ev->peer;
        s->sounding_status = ev->status;
        break;
    case WALE_EV_STATE:
        s->captured += ev->state == WALE_CAPTURED;
        if (ev->state == WALE_RINGING)
        {
            s->ringing++;
            s->ringing_at = now;
        }
        if (ev->state == WALE_IDLE)
            s->idle_at = now;
        break;
    default:
        break;
    }
}

static void station_init(station *s, uint16_t self, int waveform, station *other)
{
    memset(s, 0, sizeof *s);
    wale_link_cfg cfg = { .self = self, .waveform = waveform, .t_lbt_ms = WALE_T_LBT_MS,
                          .t_tune_ms = WALE_T_TUNE_MS, .t_response_ms = WALE_T_RESPONSE_MS,
                          .t_captured_ms = T_CAPTURED_MS };
    wale_link_ops ops = { st_transmit, st_accept, st_event, s };
    s->l = wale_link_new(&cfg, &ops);
    TEST_ASSERT_NOT_NULL(s->l);
    s->other = other;
    s->takes_calls = true;
    s->can_key = true;
}

static void setup(int wa, int wb)
{
    now = 0;
    station_init(&sa, ADDR_A, wa, &sb);
    station_init(&sb, ADDR_B, wb, &sa);
}

static void teardown(void)
{
    wale_link_free(sa.l);
    wale_link_free(sb.l);
}

static void air(station *s)
{
    if (!s->tx)
        return;
    station *o = s->other;
    if (s->opts.capture_blocks && !s->probe_out)
    {
        s->probe_out = true;
        if (!o->deaf)
        {
            wale_rx_event p = { .kind = WALE_RX_PROBE, .snr_db = SNR_HEARD_DB };
            wale_link_rx(o->l, &p, now);
        }
    }
    /* each PDU once its last symbol is on the air */
    while (s->delivered < s->n
           && now >= s->tx_start + (int64_t) (wale_tx_symbol_count(&s->opts, s->delivered + 1) * MS_PER_S
                                              / WALE_SYMBOL_RATE))
    {
        size_t i = s->delivered++;
        if (o->deaf)
            continue;
        wale_rx_event e = { .kind = WALE_RX_PDU, .snr_db = SNR_HEARD_DB, .waveform = s->opts.waveform,
                            .more = s->n > 1, .index = (unsigned) i, .sample = s->transmissions,
                            .crc_ok = !(s->lose >> i & 1u) };
        memcpy(e.pdu, s->pdus[i], WALE_PDU_OCTETS);
        if (!e.crc_ok)
            memset(e.pdu, 0, WALE_PDU_OCTETS);
        wale_link_rx(o->l, &e, now);
    }
    if (now < s->tx_end)
        return;
    s->tx = false;
    wale_link_tx_done(s->l, now);
}

static void run(int64_t ms)
{
    for (int64_t end = now + ms; now < end; now += STEP_MS)
    {
        air(&sa);
        air(&sb);
        wale_link_tick(sa.l, now);
        wale_link_tick(sb.l, now);
    }
}

static void exchange(int waveform)
{
    setup(waveform, WALE_WAVEFORM_DEEP);
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_LQA, NULL, waveform, CAPTURE_MS, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_UINT(2, sa.transmissions);
    TEST_ASSERT_EQUAL_UINT(1, sb.transmissions);
    TEST_ASSERT_EQUAL_UINT8(WALE_TRAFFIC_LQA, sb.last_linked.traffic);
    TEST_ASSERT_EQUAL_FLOAT(SNR_HEARD_DB, sb.last_linked.snr_db);
    TEST_ASSERT_TRUE(sa.last_linked.peer_snr_valid);
    TEST_ASSERT_EQUAL_INT((int) SNR_HEARD_DB, sa.last_linked.peer_snr_db);
    TEST_ASSERT_EQUAL_FLOAT(SNR_HEARD_DB, sa.last_linked.snr_db);
    TEST_ASSERT_EQUAL_INT(waveform, sb.opts.waveform);
    wale_lsu term;
    TEST_ASSERT_TRUE(wale_lsu_parse(sa.pdus[0], &term));
    TEST_ASSERT_EQUAL_UINT8(WALE_LSU_TERM, term.type);
    TEST_ASSERT_EQUAL_UINT8(WALE_REASON_NO_MORE_TRAFFIC, term.code);
    TEST_ASSERT_EQUAL_INT(WALE_END_LQA, sa.last_end);
    TEST_ASSERT_EQUAL_INT(WALE_END_BY_PEER, sb.last_end);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sa.l));
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sb.l));
    teardown();
}

static void test_lqa_both_waveforms(void)
{
    exchange(WALE_WAVEFORM_FAST);
    exchange(WALE_WAVEFORM_DEEP);
}

/* A missed confirm makes the caller prefix NO_RESPONSE with a full
 * capture probe, even though the responder is already linked. */
static void test_lqa_missed_confirm(void)
{
    setup(WALE_WAVEFORM_DEEP, WALE_WAVEFORM_DEEP);
    sa.deaf = true;
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_LQA, NULL, WALE_WAVEFORM_DEEP, 2400, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_INT(WALE_END_NO_RESPONSE, sa.last_end);
    TEST_ASSERT_EQUAL_INT(WALE_END_BY_PEER, sb.last_end);
    TEST_ASSERT_EQUAL_UINT(1, sb.transmissions);
    teardown();
}

static void test_lqa_probe_hold_bounded(void)
{
    setup(WALE_WAVEFORM_FAST, WALE_WAVEFORM_FAST);
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_LQA, NULL, WALE_WAVEFORM_FAST, CAPTURE_MS, now));
    while (now < RUN_MS && wale_link_state(sb.l) != WALE_LINKED)
        run(STEP_MS);
    TEST_ASSERT_EQUAL_INT(WALE_LINKED, wale_link_state(sb.l));
    sb.deaf = true;
    wale_rx_event probe = { .kind = WALE_RX_PROBE };
    wale_link_rx(sb.l, &probe, now);
    run(T_CAPTURED_MS - STEP_MS);
    TEST_ASSERT_EQUAL_INT(WALE_LINKED, wale_link_state(sb.l));
    wale_link_rx(sb.l, &probe, now);
    run(2 * STEP_MS);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sb.l));
    TEST_ASSERT_EQUAL_INT(WALE_END_LQA_TIMEOUT, sb.last_end);
    teardown();
}

static void test_lqa_missing_term_and_cancel(void)
{
    setup(WALE_WAVEFORM_FAST, WALE_WAVEFORM_DEEP);
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_LQA, NULL, WALE_WAVEFORM_FAST, CAPTURE_MS, now));
    while (now < RUN_MS && wale_link_state(sa.l) != WALE_TERMINATING)
        run(STEP_MS);
    TEST_ASSERT_EQUAL_INT(WALE_TERMINATING, wale_link_state(sa.l));
    sb.deaf = true;
    TEST_ASSERT_TRUE(wale_link_terminate(sa.l, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_INT(WALE_END_CANCELLED, sa.last_end);
    TEST_ASSERT_EQUAL_INT(WALE_END_LQA_TIMEOUT, sb.last_end);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sb.l));
    TEST_ASSERT_EQUAL_UINT(1, sb.transmissions);
    teardown();
}

static void test_lqa_busy_before_response(void)
{
    setup(WALE_WAVEFORM_FAST, WALE_WAVEFORM_FAST);
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_LQA, NULL, WALE_WAVEFORM_FAST, CAPTURE_MS, now));
    while (now < RUN_MS && wale_link_state(sb.l) != WALE_CONFIRMING)
        run(STEP_MS);
    TEST_ASSERT_EQUAL_INT(WALE_CONFIRMING, wale_link_state(sb.l));
    wale_link_heard(sb.l, now);
    run(RUN_MS);
    TEST_ASSERT_EQUAL_INT(WALE_END_BUSY, sb.last_end);
    TEST_ASSERT_EQUAL_UINT(0, sb.transmissions);
    TEST_ASSERT_EQUAL_INT(WALE_END_NO_RESPONSE, sa.last_end);
    teardown();
}

static void test_lqa_cancel_during_turnaround(void)
{
    setup(WALE_WAVEFORM_FAST, WALE_WAVEFORM_FAST);
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_LQA, NULL, WALE_WAVEFORM_FAST, CAPTURE_MS, now));
    while (now < RUN_MS && wale_link_state(sa.l) != WALE_LINKED)
        run(STEP_MS);
    TEST_ASSERT_EQUAL_INT(WALE_LINKED, wale_link_state(sa.l));
    TEST_ASSERT_TRUE(wale_link_terminate(sa.l, now));
    TEST_ASSERT_EQUAL_UINT(1, sa.transmissions);
    run(RUN_MS);
    TEST_ASSERT_EQUAL_UINT(2, sa.transmissions);
    TEST_ASSERT_EQUAL_INT(WALE_END_CANCELLED, sa.last_end);
    TEST_ASSERT_EQUAL_INT(WALE_END_BY_PEER, sb.last_end);
    teardown();
}

static void test_lqa_cannot_key_term(void)
{
    for (int drop = 0; drop <= 1; ++drop)
    {
        setup(WALE_WAVEFORM_FAST, WALE_WAVEFORM_FAST);
        sb.deaf = drop;
        TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_LQA, NULL, WALE_WAVEFORM_FAST, CAPTURE_MS, now));
        while (now < RUN_MS && wale_link_state(sa.l) != WALE_WAITING)
            run(STEP_MS);
        TEST_ASSERT_EQUAL_INT(WALE_WAITING, wale_link_state(sa.l));
        sa.can_key = false;
        run(RUN_MS);
        TEST_ASSERT_EQUAL_UINT(1, sa.transmissions);
        TEST_ASSERT_EQUAL_INT(WALE_END_NO_KEY, sa.last_end);
        TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sb.l));
        teardown();
    }
}

static void link_and_end(int waveform)
{
    setup(waveform, waveform == WALE_WAVEFORM_DEEP ? WALE_WAVEFORM_FAST : WALE_WAVEFORM_DEEP);
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, NULL, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    TEST_ASSERT_FALSE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, NULL, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_UINT(1, sb.captured);
    TEST_ASSERT_EQUAL_UINT(1, sb.calls_answered);
    TEST_ASSERT_EQUAL_INT(WALE_LINKED, wale_link_state(sa.l));
    TEST_ASSERT_EQUAL_INT(WALE_LINKED, wale_link_state(sb.l));
    TEST_ASSERT_EQUAL_UINT(1, sa.linked);
    TEST_ASSERT_EQUAL_UINT(1, sb.linked);
    TEST_ASSERT_TRUE(sa.last_linked.we_called);
    TEST_ASSERT_FALSE(sb.last_linked.we_called);
    TEST_ASSERT_EQUAL_UINT16(ADDR_B, sa.last_linked.peer);
    TEST_ASSERT_EQUAL_UINT16(ADDR_A, sb.last_linked.peer);
    TEST_ASSERT_EQUAL_UINT8(WALE_TRAFFIC_MERCURY, sb.last_linked.traffic);
    /* the answer goes in the call's waveform, whatever the called one's own */
    TEST_ASSERT_EQUAL_INT(waveform, sb.opts.waveform);
    TEST_ASSERT_EQUAL_INT(waveform, sb.last_linked.waveform);
    TEST_ASSERT_TRUE(sa.last_linked.peer_snr_valid);
    TEST_ASSERT_EQUAL_INT((int) SNR_HEARD_DB, sa.last_linked.peer_snr_db);
    /* the call had its probe; the confirm none */
    TEST_ASSERT_EQUAL_UINT(1, sa.transmissions);
    TEST_ASSERT_EQUAL_UINT(wale_capture_blocks_for(CAPTURE_MS), sa.opts.capture_blocks);
    TEST_ASSERT_EQUAL_UINT(0, sb.opts.capture_blocks);

    TEST_ASSERT_TRUE(wale_link_terminate(sa.l, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sa.l));
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sb.l));
    TEST_ASSERT_EQUAL_STRING("we ended the link", sa.last_ended);
    TEST_ASSERT_EQUAL_STRING("the peer ended the link", sb.last_ended);
    TEST_ASSERT_EQUAL_UINT8(WALE_LSU_TERM, sa.last_sent_type);
    teardown();
}

static void test_link_deep(void) { link_and_end(WALE_WAVEFORM_DEEP); }
static void test_link_fast(void) { link_and_end(WALE_WAVEFORM_FAST); }

/* The called station ends it too. */
static void test_link_ended_by_called(void)
{
    setup(WALE_WAVEFORM_FAST, WALE_WAVEFORM_FAST);
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_VOICE, NULL, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_INT(WALE_LINKED, wale_link_state(sb.l));
    TEST_ASSERT_TRUE(wale_link_terminate(sb.l, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_STRING("the peer ended the link", sa.last_ended);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sa.l));
    teardown();
}

static void test_not_answered(void)
{
    setup(WALE_WAVEFORM_FAST, WALE_WAVEFORM_FAST);
    sb.takes_calls = false;
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, NULL, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_UINT(1, sb.calls);
    TEST_ASSERT_EQUAL_UINT(0, sb.calls_answered);
    TEST_ASSERT_EQUAL_UINT(0, sa.linked);
    TEST_ASSERT_EQUAL_STRING("no response", sa.last_ended);
    TEST_ASSERT_EQUAL_UINT8(WALE_LSU_TERM, sa.last_sent_type);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sa.l));
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sb.l));
    teardown();
}

static void test_nobody_there(void)
{
    setup(WALE_WAVEFORM_DEEP, WALE_WAVEFORM_DEEP);
    sb.deaf = true;
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, NULL, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_STRING("no response", sa.last_ended);
    TEST_ASSERT_EQUAL_UINT(0, sb.calls);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sa.l));
    teardown();
}

/* The caller misses the confirm: its termination ends the called one's link. */
static void test_confirm_lost(void)
{
    setup(WALE_WAVEFORM_FAST, WALE_WAVEFORM_FAST);
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, NULL, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    while (wale_link_state(sa.l) != WALE_WAITING)
        run(STEP_MS);
    sa.deaf = true;
    while (wale_link_state(sb.l) != WALE_LINKED)
        run(STEP_MS);
    sa.deaf = false;
    run(RUN_MS);
    TEST_ASSERT_EQUAL_UINT(0, sa.linked);
    TEST_ASSERT_EQUAL_STRING("no response", sa.last_ended);
    TEST_ASSERT_EQUAL_STRING("the peer heard no response", sb.last_ended);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sb.l));
    teardown();
}

static void test_cancel_probe(void)
{
    setup(WALE_WAVEFORM_FAST, WALE_WAVEFORM_FAST);
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, NULL, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    run(WALE_T_LBT_MS + 2 * STEP_MS);
    TEST_ASSERT_EQUAL_INT(WALE_CALLING, wale_link_state(sa.l));
    TEST_ASSERT_EQUAL_INT(WALE_CAPTURED, wale_link_state(sb.l));
    sa.tx = false;  /* host dropped the remaining audio */
    TEST_ASSERT_TRUE(wale_link_terminate(sa.l, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_UINT(1, sa.transmissions);
    TEST_ASSERT_EQUAL_UINT(1, sa.ended);
    TEST_ASSERT_EQUAL_INT(WALE_END_CANCELLED, sa.last_end);
    TEST_ASSERT_EQUAL_UINT(0, sb.calls);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sb.l));
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_VOICE, NULL, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_INT(WALE_LINKED, wale_link_state(sa.l));
    teardown();
}

/* The peer decoded the request, but the operator cancelled while the
 * attached text was still playing. The host stops audio and reports
 * the end of the truncated over before asking for termination. */
static void test_cancel_after_request(void)
{
    setup(WALE_WAVEFORM_FAST, WALE_WAVEFORM_FAST);
    sb.rings = true;
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, "TEST MESSAGE",
                                    WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    while (now < RUN_MS && sa.delivered == 0)
        run(STEP_MS);
    TEST_ASSERT_EQUAL_UINT(1, sa.delivered);
    TEST_ASSERT_EQUAL_INT(WALE_CALLING, wale_link_state(sa.l));
    sa.tx = false;
    wale_link_tx_done(sa.l, now);
    TEST_ASSERT_TRUE(wale_link_terminate(sa.l, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_UINT(2, sa.transmissions);
    TEST_ASSERT_EQUAL_UINT8(WALE_LSU_TERM, sa.last_sent_type);
    TEST_ASSERT_EQUAL_INT(WALE_END_CANCELLED, sa.last_end);
    TEST_ASSERT_EQUAL_UINT(1, sb.ended);
    TEST_ASSERT_EQUAL_INT(WALE_END_BY_PEER, sb.last_end);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sb.l));
    TEST_ASSERT_EQUAL_UINT(0, sb.linked);
    teardown();
}

static void test_cancel_timeout_term(void)
{
    setup(WALE_WAVEFORM_DEEP, WALE_WAVEFORM_DEEP);
    sb.deaf = true;
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, NULL, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    while (now < RUN_MS && wale_link_state(sa.l) != WALE_TERMINATING)
        run(STEP_MS);
    TEST_ASSERT_EQUAL_INT(WALE_TERMINATING, wale_link_state(sa.l));
    TEST_ASSERT_TRUE(wale_link_terminate(sa.l, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_UINT(2, sa.transmissions);
    TEST_ASSERT_EQUAL_UINT(1, sa.ended);
    TEST_ASSERT_EQUAL_INT(WALE_END_CANCELLED, sa.last_end);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sa.l));
    teardown();
}

static void test_busy_channel(void)
{
    setup(WALE_WAVEFORM_DEEP, WALE_WAVEFORM_DEEP);
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, NULL, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    run(WALE_T_LBT_MS / 2);
    wale_link_heard(sa.l, now);
    run(RUN_MS);
    TEST_ASSERT_EQUAL_UINT(0, sa.transmissions);
    TEST_ASSERT_EQUAL_STRING("the channel is busy", sa.last_ended);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sa.l));
    teardown();
}

static void test_refused_key(void)
{
    setup(WALE_WAVEFORM_DEEP, WALE_WAVEFORM_DEEP);
    sa.can_key = false;
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, NULL, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_STRING("the radio would not key", sa.last_ended);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sa.l));
    teardown();
}

/* A call for a third station: the probe stops B, the request frees it. */
static void test_call_for_another(void)
{
    setup(WALE_WAVEFORM_FAST, WALE_WAVEFORM_FAST);
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_OTHER, WALE_TRAFFIC_MERCURY, NULL, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    while (!sb.captured)
        run(STEP_MS);
    TEST_ASSERT_EQUAL_INT(WALE_CAPTURED, wale_link_state(sb.l));
    while (wale_link_state(sa.l) == WALE_CALLING)
        run(STEP_MS);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sb.l));
    TEST_ASSERT_EQUAL_UINT(0, sb.calls);
    teardown();
}

static void test_probe_alone(void)
{
    setup(WALE_WAVEFORM_FAST, WALE_WAVEFORM_FAST);
    wale_rx_event p = { .kind = WALE_RX_PROBE };
    wale_link_rx(sb.l, &p, now);
    TEST_ASSERT_EQUAL_INT(WALE_CAPTURED, wale_link_state(sb.l));
    run(T_CAPTURED_MS - STEP_MS);
    TEST_ASSERT_EQUAL_INT(WALE_CAPTURED, wale_link_state(sb.l));
    run(2 * STEP_MS);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sb.l));
    teardown();
}

static void test_sounding(void)
{
    setup(WALE_WAVEFORM_DEEP, WALE_WAVEFORM_DEEP);
    TEST_ASSERT_TRUE(wale_link_sound(sa.l, WALE_STATUS_NO_CALLS, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_UINT(1, sb.soundings);
    TEST_ASSERT_EQUAL_UINT16(ADDR_A, sb.sounding_from);
    TEST_ASSERT_EQUAL_UINT8(WALE_STATUS_NO_CALLS, sb.sounding_status);
    TEST_ASSERT_EQUAL_UINT8(WALE_LSU_STATUS, sa.last_sent_type);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sa.l));
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sb.l));
    teardown();
}

/* A call or a sounding in the waveform the operator asked for, not the
 * station's own; the answer follows the call's; a waveform that is neither
 * is refused. */
static void test_waveform_per_call(void)
{
    setup(WALE_WAVEFORM_DEEP, WALE_WAVEFORM_DEEP);
    TEST_ASSERT_FALSE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, NULL, WALE_WAVEFORM_FAST + 1, CAPTURE_MS, now));
    TEST_ASSERT_FALSE(wale_link_sound(sa.l, WALE_STATUS_NORMAL, WALE_WAVEFORM_FAST + 1, CAPTURE_MS, now));
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, NULL, WALE_WAVEFORM_FAST, CAPTURE_MS, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_INT(WALE_LINKED, wale_link_state(sa.l));
    TEST_ASSERT_EQUAL_INT(WALE_WAVEFORM_FAST, sa.last_linked.waveform);
    TEST_ASSERT_EQUAL_INT(WALE_WAVEFORM_FAST, sb.opts.waveform);
    TEST_ASSERT_TRUE(wale_link_terminate(sa.l, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sa.l));
    TEST_ASSERT_EQUAL_INT(WALE_WAVEFORM_FAST, sa.opts.waveform);    /* the link's LSU_Term */
    TEST_ASSERT_TRUE(wale_link_sound(sa.l, WALE_STATUS_NORMAL, WALE_WAVEFORM_FAST, CAPTURE_MS, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_UINT(1, sb.soundings);
    TEST_ASSERT_EQUAL_INT(WALE_WAVEFORM_FAST, sa.opts.waveform);
    /* and the station's own again when none is given */
    TEST_ASSERT_TRUE(wale_link_sound(sa.l, WALE_STATUS_NORMAL, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_UINT(2, sb.soundings);
    TEST_ASSERT_EQUAL_INT(WALE_WAVEFORM_DEEP, sa.opts.waveform);
    teardown();
}

/* A call with AMD: its message after the request, read whole before the
 * confirm, which waits for the transmission's end. */
static void call_with_amd(int waveform)
{
    setup(waveform, waveform);
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, AMD_TEXT, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    while (!sa.tx)
        run(STEP_MS);
    TEST_ASSERT_EQUAL_size_t(1 + AMD_PDUS, sa.n);
    wale_lsu r;
    TEST_ASSERT_TRUE(wale_lsu_parse(sa.pdus[0], &r));
    TEST_ASSERT_TRUE(r.more);
    int64_t call_end = sa.tx_end;
    run(RUN_MS);
    TEST_ASSERT_EQUAL_INT(WALE_LINKED, wale_link_state(sa.l));
    TEST_ASSERT_EQUAL_INT(WALE_LINKED, wale_link_state(sb.l));
    TEST_ASSERT_EQUAL_UINT(1, sb.calls);
    TEST_ASSERT_EQUAL_STRING(AMD_TEXT, sb.call_text);
    TEST_ASSERT_EQUAL_UINT(1, sb.messages);
    TEST_ASSERT_EQUAL_STRING(AMD_TEXT, sb.msg_text);
    TEST_ASSERT_EQUAL_UINT16(ADDR_A, sb.msg_from);
    TEST_ASSERT_EQUAL_UINT16(ADDR_B, sb.msg_to);
    TEST_ASSERT_EQUAL_UINT(0, sb.msg_lost);
    /* T_confirm from the end of the whole transmission */
    TEST_ASSERT_TRUE(sb.tx_start >= call_end + WALE_T_TUNE_MS + WALE_T_HANDSHAKE_MS);
    teardown();
}

static void test_call_amd_deep(void) { call_with_amd(WALE_WAVEFORM_DEEP); }
static void test_call_amd_fast(void) { call_with_amd(WALE_WAVEFORM_FAST); }

/* 2G's longest AMD fits a transmission; a message PDU lost shows as such. */
static void test_call_amd_lost_pdu(void)
{
    char amd[LONGEST_AMD + 1];
    for (int i = 0; i < LONGEST_AMD; i++)
        amd[i] = (char) ('A' + i % LETTERS);
    amd[LONGEST_AMD] = '\0';
    setup(WALE_WAVEFORM_FAST, WALE_WAVEFORM_FAST);
    sa.lose = 1u << 2;          /* the second message PDU */
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_NONE, amd, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_INT(WALE_LINKED, wale_link_state(sb.l));
    TEST_ASSERT_EQUAL_UINT(1, sb.msg_lost);
    char want[LONGEST_AMD + 1];
    memcpy(want, amd, sizeof want);
    memset(want + WALE_MSG_OCTETS, WALE_TEXT_LOST, WALE_MSG_OCTETS);
    TEST_ASSERT_EQUAL_STRING(want, sb.msg_text);
    TEST_ASSERT_EQUAL_STRING(want, sb.call_text);
    /* too long for a call, or not 7-bit: refused */
    char too_long[WALE_CALL_MSG_MAX + 2];
    memset(too_long, 'A', sizeof too_long - 1);
    too_long[sizeof too_long - 1] = '\0';
    TEST_ASSERT_TRUE(wale_link_terminate(sa.l, now));
    run(RUN_MS);
    TEST_ASSERT_FALSE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_NONE, too_long, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    TEST_ASSERT_FALSE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_NONE, "\xC3\xA9", WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    teardown();
}

/* The last message PDU lost: the countdown said it was coming, so the call
 * is answered once its slot has gone by. */
static void test_call_amd_last_lost(void)
{
    setup(WALE_WAVEFORM_DEEP, WALE_WAVEFORM_DEEP);
    sa.lose = 1u << AMD_PDUS;
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, AMD_TEXT, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_INT(WALE_LINKED, wale_link_state(sa.l));
    TEST_ASSERT_EQUAL_UINT(1, sb.msg_lost);
    TEST_ASSERT_EQUAL_STRING_LEN(AMD_TEXT, sb.msg_text, (AMD_PDUS - 1) * WALE_MSG_OCTETS);
    teardown();
}

/* A ringing call's window: how long the caller would still hear a confirm
 * whole (wale_link.c's ring_window_ms). */
static int64_t ring_window(int waveform)
{
    wale_tx_opts o = { .waveform = waveform, .tlc_blocks = TLC_BLOCKS };
    int64_t conf = (int64_t) wale_tx_symbol_count(&o, 1) * MS_PER_S / WALE_SYMBOL_RATE;
    return WALE_T_RESPONSE_MS + WALE_T_TUNE_MS - conf - WALE_ANSWER_MARGIN_MS;
}

/* Answered at the last moment of its window: the caller still links. */
static void ring_and_accept(int waveform)
{
    setup(waveform, waveform);
    sb.rings = true;
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, AMD_TEXT, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    while (wale_link_state(sb.l) != WALE_RINGING)
        run(STEP_MS);
    TEST_ASSERT_EQUAL_UINT(1, sb.calls_ringing);
    TEST_ASSERT_EQUAL_UINT(0, sb.calls_answered);
    TEST_ASSERT_EQUAL_STRING(AMD_TEXT, sb.call_text);
    TEST_ASSERT_EQUAL_UINT16(ADDR_A, wale_link_peer(sb.l));
    TEST_ASSERT_FALSE(wale_link_answer(sa.l, true, now));      /* not ringing */
    run(ring_window(waveform) - STEP_MS);
    TEST_ASSERT_EQUAL_INT(WALE_RINGING, wale_link_state(sb.l));
    TEST_ASSERT_TRUE(wale_link_answer(sb.l, true, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_INT(WALE_LINKED, wale_link_state(sa.l));
    TEST_ASSERT_EQUAL_INT(WALE_LINKED, wale_link_state(sb.l));
    teardown();
}

static void test_ring_accept_deep(void) { ring_and_accept(WALE_WAVEFORM_DEEP); }
static void test_ring_accept_fast(void) { ring_and_accept(WALE_WAVEFORM_FAST); }

/* Refused: LSU_Term(REFUSED), and the caller gives up. */
static void test_ring_reject(void)
{
    setup(WALE_WAVEFORM_FAST, WALE_WAVEFORM_FAST);
    sb.rings = true;
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_VOICE, NULL, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    while (wale_link_state(sb.l) != WALE_RINGING)
        run(STEP_MS);
    TEST_ASSERT_EQUAL_STRING("", sb.call_text);
    TEST_ASSERT_TRUE(wale_link_answer(sb.l, false, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_UINT8(WALE_LSU_TERM, sb.last_sent_type);
    wale_lsu t;
    TEST_ASSERT_TRUE(wale_lsu_parse(sb.pdus[0], &t));
    TEST_ASSERT_EQUAL_UINT8(WALE_REASON_REFUSED, t.code);
    TEST_ASSERT_EQUAL_UINT16(ADDR_A, t.caller);
    TEST_ASSERT_EQUAL_UINT16(ADDR_B, t.called);
    TEST_ASSERT_EQUAL_INT(WALE_END_REFUSED, sa.last_end);
    TEST_ASSERT_EQUAL_STRING("the station refused the call", sa.last_ended);
    TEST_ASSERT_EQUAL_INT(WALE_END_REFUSED_BY_US, sb.last_end);
    TEST_ASSERT_EQUAL_UINT(1, sa.transmissions);   /* no LSU_Term(NO_RESPONSE) of its own */
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sa.l));
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sb.l));
    TEST_ASSERT_EQUAL_UINT(0, sa.linked + sb.linked);
    teardown();
}

/* Not answered: it stops ringing before the caller gives up, and an
 * answer after is refused. */
static void test_ring_timeout(void)
{
    setup(WALE_WAVEFORM_FAST, WALE_WAVEFORM_FAST);
    sb.rings = true;
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, NULL, WALE_LINK_WAVEFORM_CFG, CAPTURE_MS, now));
    while (wale_link_state(sb.l) != WALE_RINGING)
        run(STEP_MS);
    while (wale_link_state(sb.l) == WALE_RINGING)
        run(STEP_MS);
    TEST_ASSERT_EQUAL_INT(WALE_WAITING, wale_link_state(sa.l));
    TEST_ASSERT_EQUAL_INT(WALE_END_NOT_ANSWERED, sb.last_end);
    TEST_ASSERT_INT64_WITHIN(STEP_MS, ring_window(WALE_WAVEFORM_FAST), sb.idle_at - sb.ringing_at);
    TEST_ASSERT_FALSE(wale_link_answer(sb.l, true, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_STRING("no response", sa.last_ended);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sb.l));
    teardown();
}

/* A stand-alone message (Msg_Hdr, G.5.6.2), heard from a third station. */
static void test_message_standalone(void)
{
    setup(WALE_WAVEFORM_DEEP, WALE_WAVEFORM_DEEP);
    uint8_t pdus[MAX_PDUS][WALE_PDU_OCTETS];
    wale_msg_hdr h = { .sender = ADDR_OTHER, .recipient = ADDR_B };
    wale_msg_hdr_pack(&h, pdus[0]);
    size_t n = 1 + wale_msg_split(WALE_PROTO_TEXT, (const uint8_t *) AMD_TEXT, strlen(AMD_TEXT), pdus + 1,
                                  MAX_PDUS - 1);
    for (size_t i = 0; i < n; i++)
    {
        wale_rx_event e = { .kind = WALE_RX_PDU, .waveform = WALE_WAVEFORM_DEEP, .more = true,
                            .index = (unsigned) i, .sample = 1, .crc_ok = true, .snr_db = SNR_HEARD_DB };
        memcpy(e.pdu, pdus[i], WALE_PDU_OCTETS);
        wale_link_rx(sb.l, &e, now);
        run(STEP_MS);
    }
    TEST_ASSERT_EQUAL_UINT(1, sb.messages);
    TEST_ASSERT_EQUAL_STRING(AMD_TEXT, sb.msg_text);
    TEST_ASSERT_EQUAL_UINT16(ADDR_OTHER, sb.msg_from);
    TEST_ASSERT_EQUAL_UINT16(ADDR_B, sb.msg_to);
    TEST_ASSERT_EQUAL_UINT(0, sb.calls);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sb.l));
    teardown();
}

static void test_bad_config(void)
{
    wale_link_ops ops = { 0 };
    wale_link_cfg cfg = { .self = WALE_ADDR_NONE, .waveform = WALE_WAVEFORM_DEEP };
    TEST_ASSERT_NULL(wale_link_new(&cfg, &ops));
    cfg.self = 0xFF10;
    TEST_ASSERT_NULL(wale_link_new(&cfg, &ops));
    cfg.self = 5;
    cfg.waveform = -1;
    TEST_ASSERT_NULL(wale_link_new(&cfg, &ops));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_pdu_request_octets);
    RUN_TEST(test_pdu_round_trip);
    RUN_TEST(test_pdu_rejects);
    RUN_TEST(test_snr_field);
    RUN_TEST(test_msg_pdus);
    RUN_TEST(test_addr_table);
    RUN_TEST(test_addr_table_errors);
    RUN_TEST(test_link_deep);
    RUN_TEST(test_link_fast);
    RUN_TEST(test_link_ended_by_called);
    RUN_TEST(test_not_answered);
    RUN_TEST(test_nobody_there);
    RUN_TEST(test_confirm_lost);
    RUN_TEST(test_cancel_probe);
    RUN_TEST(test_cancel_after_request);
    RUN_TEST(test_cancel_timeout_term);
    RUN_TEST(test_busy_channel);
    RUN_TEST(test_refused_key);
    RUN_TEST(test_call_for_another);
    RUN_TEST(test_lqa_both_waveforms);
    RUN_TEST(test_lqa_missed_confirm);
    RUN_TEST(test_lqa_probe_hold_bounded);
    RUN_TEST(test_lqa_missing_term_and_cancel);
    RUN_TEST(test_lqa_busy_before_response);
    RUN_TEST(test_lqa_cancel_during_turnaround);
    RUN_TEST(test_lqa_cannot_key_term);
    RUN_TEST(test_probe_alone);
    RUN_TEST(test_sounding);
    RUN_TEST(test_waveform_per_call);
    RUN_TEST(test_call_amd_deep);
    RUN_TEST(test_call_amd_fast);
    RUN_TEST(test_call_amd_lost_pdu);
    RUN_TEST(test_call_amd_last_lost);
    RUN_TEST(test_ring_accept_deep);
    RUN_TEST(test_ring_accept_fast);
    RUN_TEST(test_ring_reject);
    RUN_TEST(test_ring_timeout);
    RUN_TEST(test_message_standalone);
    RUN_TEST(test_bad_config);
    return UNITY_END();
}
