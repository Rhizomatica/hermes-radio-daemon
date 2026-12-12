/* Unit tests for modem/wale_pdu.c and modem/wale_link.c: the link setup
 * PDUs, the address table, and two link layers calling each other over a
 * channel that delivers each transmission after its air time.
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
#define MAX_PDUS        4
#define MS_PER_S        1000
/* long enough for any exchange here (a Deep call, its timeout and term) */
#define RUN_MS          20000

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
    bool can_key;
    bool deaf;              /* hears nothing */
    /* the transmission on the air */
    bool tx;
    bool probe_out;
    int64_t tx_start, tx_end;
    wale_tx_opts opts;
    uint8_t pdus[MAX_PDUS][WALE_PDU_OCTETS];
    size_t n;
    unsigned transmissions;
    /* what happened */
    unsigned calls, calls_answered, linked, ended, soundings, captured;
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
    s->opts = *o;
    memcpy(s->pdus, pdus, n * WALE_PDU_OCTETS);
    s->n = n;
    s->tx_start = now;
    s->tx_end = now + (int64_t) (wale_tx_symbol_count(o, n) * MS_PER_S / WALE_SYMBOL_RATE);
    s->transmissions++;
    s->last_sent_type = (uint8_t) (pdus[0][0] >> WALE_PDU_TYPE_SHIFT & WALE_PDU_TYPE_MASK);
    return true;
}

static bool st_accept(uint16_t caller, uint8_t traffic, void *user)
{
    (void) caller;
    (void) traffic;
    station *s = user;
    return s->takes_calls;
}

static void st_event(const wale_event *ev, void *user)
{
    station *s = user;
    switch (ev->kind)
    {
    case WALE_EV_CALL:
        s->calls++;
        s->calls_answered += ev->answered;
        break;
    case WALE_EV_LINKED:
        s->linked++;
        s->last_linked = *ev;
        break;
    case WALE_EV_ENDED:
        s->ended++;
        snprintf(s->last_ended, sizeof s->last_ended, "%s", ev->text);
        break;
    case WALE_EV_SOUNDING:
        s->soundings++;
        s->sounding_from = ev->peer;
        s->sounding_status = ev->status;
        break;
    case WALE_EV_STATE:
        s->captured += ev->state == WALE_CAPTURED;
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
    if (now < s->tx_end)
        return;
    s->tx = false;
    wale_link_tx_done(s->l, now);
    for (size_t i = 0; i < s->n && !o->deaf; i++)
    {
        wale_rx_event e = { .kind = WALE_RX_PDU, .snr_db = SNR_HEARD_DB, .waveform = s->opts.waveform,
                            .more = s->n > 1, .index = (unsigned) i, .crc_ok = true };
        memcpy(e.pdu, s->pdus[i], WALE_PDU_OCTETS);
        wale_link_rx(o->l, &e, now);
    }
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

static void link_and_end(int waveform)
{
    setup(waveform, waveform == WALE_WAVEFORM_DEEP ? WALE_WAVEFORM_FAST : WALE_WAVEFORM_DEEP);
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, CAPTURE_MS, now));
    TEST_ASSERT_FALSE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, CAPTURE_MS, now));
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
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_VOICE, CAPTURE_MS, now));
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
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, CAPTURE_MS, now));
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
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, CAPTURE_MS, now));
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
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, CAPTURE_MS, now));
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

static void test_busy_channel(void)
{
    setup(WALE_WAVEFORM_DEEP, WALE_WAVEFORM_DEEP);
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, CAPTURE_MS, now));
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
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_B, WALE_TRAFFIC_MERCURY, CAPTURE_MS, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_STRING("the radio would not key", sa.last_ended);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sa.l));
    teardown();
}

/* A call for a third station: the probe stops B, the request frees it. */
static void test_call_for_another(void)
{
    setup(WALE_WAVEFORM_FAST, WALE_WAVEFORM_FAST);
    TEST_ASSERT_TRUE(wale_link_call(sa.l, ADDR_OTHER, WALE_TRAFFIC_MERCURY, CAPTURE_MS, now));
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
    TEST_ASSERT_TRUE(wale_link_sound(sa.l, WALE_STATUS_NO_CALLS, CAPTURE_MS, now));
    run(RUN_MS);
    TEST_ASSERT_EQUAL_UINT(1, sb.soundings);
    TEST_ASSERT_EQUAL_UINT16(ADDR_A, sb.sounding_from);
    TEST_ASSERT_EQUAL_UINT8(WALE_STATUS_NO_CALLS, sb.sounding_status);
    TEST_ASSERT_EQUAL_UINT8(WALE_LSU_STATUS, sa.last_sent_type);
    TEST_ASSERT_EQUAL_INT(WALE_IDLE, wale_link_state(sa.l));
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
    RUN_TEST(test_addr_table);
    RUN_TEST(test_addr_table_errors);
    RUN_TEST(test_link_deep);
    RUN_TEST(test_link_fast);
    RUN_TEST(test_link_ended_by_called);
    RUN_TEST(test_not_answered);
    RUN_TEST(test_nobody_there);
    RUN_TEST(test_confirm_lost);
    RUN_TEST(test_busy_channel);
    RUN_TEST(test_refused_key);
    RUN_TEST(test_call_for_another);
    RUN_TEST(test_probe_alone);
    RUN_TEST(test_sounding);
    RUN_TEST(test_bad_config);
    return UNITY_END();
}
