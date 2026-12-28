/* test_ale_handshake - the ALE link layer (modem/ale_engine.cpp over PC-ALE's
 * controller), two stations on one simulated channel: a call, its three-way
 * handshake, AMD, a manual accept and a reject, terminating a link, and a
 * link held up without ALE words (handed to voice or data).
 *
 * Each station is an engine with radio callbacks: what one transmits is
 * played at 8 kHz, 20 ms a step, and heard by the other, as the radio's
 * modem_audio TX and RX paths would carry it. */

#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ale_engine.h"
#include "unity.h"

#define STEP_SAMPLES   160               /* 20 ms at 8 kHz, as modem_audio's blocks */
#define STEP_MS        20
#define TXQ_SAMPLES    (ALE_ENGINE_RATE * 30)
#define MAX_EVENTS     64
#define CHANNEL_HZ     7050000
/* A Hamlib rig's TX queue (radio_media's ring): 16000 samples at 48 kHz,
 * 333 ms, which drops what does not fit; ALE must never queue more. */
#define RIG_TXQ_SAMPLES (ALE_ENGINE_RATE / 3)
/* Long enough for a call, its handshake and a termination at the
 * controller's timing (a call is a few seconds of words). */
#define CALL_SECONDS   60
/* Silence on a link: past PC-ALE's link idle (ALE_LINK_IDLE_S), so a link
 * left at it ends, and one handed over must not. */
#define QUIET_SECONDS  (ALE_LINK_IDLE_S + 15)
/* A link handed over must also outlast PC-ALE's 120 s safety net
 * (LINK_TIMEOUT_MS), which ended it whatever the link idle said. */
#define HANDED_OVER_QUIET_SECONDS 150
/* The audio's way between two radios, each way: TX buffering, the codecs,
 * the TX tail. (The bench's failed call with AMD, the caller's calling
 * budget running out during its ACK, needs the radios' slower turnarounds
 * too; PC-ALE's StateMachine test 7c checks that budget.) */
#define RADIO_LATENCY_STEPS 15        /* 300 ms */
#define LATENCY_MAX_STEPS   32
/* The link idle of a link handed over, as modem/ale_link.c sets it. */
#define HANDED_OVER_IDLE_S 86400

typedef struct
{
    const char *name;
    ale_engine *e;
    bool keyed;
    uint32_t hz;
    int16_t txq[TXQ_SAMPLES];
    size_t txq_rd, txq_n;
    uint64_t played;                      /* this over */
    size_t txq_max;                       /* the most ever queued */
    ale_link_event ev[MAX_EVENTS];
    int nev;
} station;

static station sam, bob;

static bool st_retune(uint32_t hz, uint8_t mode, void *user)
{
    (void) mode;
    ((station *) user)->hz = hz;
    return true;
}

static bool st_key(bool on, void *user)
{
    station *s = user;
    s->keyed = on;
    if (on)
        s->played = 0;
    return true;
}

static void st_tx_audio(const int16_t *pcm, size_t n, void *user)
{
    station *s = user;
    for (size_t i = 0; i < n && s->txq_n < TXQ_SAMPLES; i++)
        s->txq[(s->txq_rd + s->txq_n++) % TXQ_SAMPLES] = pcm[i];
    if (s->txq_n > s->txq_max)
        s->txq_max = s->txq_n;
}

static uint64_t st_tx_played(void *user)
{
    return ((station *) user)->played;
}

static void st_event(const ale_link_event *ev, void *user)
{
    station *s = user;
    if (ev->kind != ALE_EV_STATUS && s->nev < MAX_EVENTS)
        s->ev[s->nev++] = *ev;
}

/* A channel list both stations scan (config/ale-channels.ale's three). */
#define CHANNEL_LIST "7050000 USB a\n7060000 USB b\n7070000 USB c\n"
static char channel_file[64];
static const char *history_file;
/* As stations scan (radio.h ALE_SCAN_DWELL_MS_DEFAULT): two word periods. */
#define SCAN_DWELL_MS 784

static void start_on(station *s, const char *name, bool manual_accept, const char *channels);

static void start(station *s, const char *name, bool manual_accept)
{
    start_on(s, name, manual_accept, NULL);
}

static void start_on(station *s, const char *name, bool manual_accept, const char *channels)
{
    memset(s, 0, sizeof(*s));
    s->name = name;
    s->hz = CHANNEL_HZ;
    s->e = ale_engine_create((const uint8_t[]) { 4 }, 1, NULL, NULL);
    TEST_ASSERT_NOT_NULL(s->e);
    ale_link_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.self, name);
    cfg.manual_accept = manual_accept;
    cfg.channel_file = channels;
    cfg.lqa_file = history_file;
    if (channels)
        cfg.scan_dwell_ms = SCAN_DWELL_MS;
    cfg.accept_timeout_ms = 20000;
    cfg.start_hz = CHANNEL_HZ;
    cfg.tx_tail_ms = 120;
    cfg.start_mode = ALE_MODE_USB;
    ale_radio_ops ops = { st_retune, st_key, st_tx_audio, st_tx_played, s };
    TEST_ASSERT_EQUAL_INT(0, ale_engine_link_start(s->e, &cfg, &ops, st_event, s));
}

/* What s's radio sends in this step: its queued audio while keyed, else nothing. */
static void play(station *s, int16_t *out)
{
    memset(out, 0, STEP_SAMPLES * sizeof(*out));
    if (!s->keyed)
        return;
    for (size_t i = 0; i < STEP_SAMPLES && s->txq_n; i++)
    {
        out[i] = s->txq[s->txq_rd];
        s->txq_rd = (s->txq_rd + 1) % TXQ_SAMPLES;
        s->txq_n--;
        s->played++;
    }
}

static uint32_t now_ms;
static unsigned latency_steps;      /* each way; 0: none */
static int16_t  lat_a[LATENCY_MAX_STEPS][STEP_SAMPLES], lat_b[LATENCY_MAX_STEPS][STEP_SAMPLES];
static unsigned lat_pos;

/* What each radio's audio is when the other hears it, latency_steps later. */
static void delay(int16_t *a, int16_t *b)
{
    if (!latency_steps)
        return;
    int16_t ta[STEP_SAMPLES], tb[STEP_SAMPLES];
    memcpy(ta, lat_a[lat_pos], sizeof(ta));
    memcpy(tb, lat_b[lat_pos], sizeof(tb));
    memcpy(lat_a[lat_pos], a, sizeof(ta));
    memcpy(lat_b[lat_pos], b, sizeof(tb));
    memcpy(a, ta, sizeof(ta));
    memcpy(b, tb, sizeof(tb));
    lat_pos = (lat_pos + 1) % latency_steps;
}

static void run(unsigned ms)
{
    int16_t a[STEP_SAMPLES], b[STEP_SAMPLES];
    for (unsigned t = 0; t < ms; t += STEP_MS)
    {
        play(&sam, a);
        play(&bob, b);
        delay(a, b);
        /* each hears the other when both are on one channel (and not itself) */
        if (sam.hz == bob.hz)
        {
            ale_engine_feed(bob.e, a, STEP_SAMPLES);
            ale_engine_feed(sam.e, b, STEP_SAMPLES);
        }
        now_ms += STEP_MS;
        ale_engine_tick(sam.e, now_ms);
        ale_engine_tick(bob.e, now_ms);
    }
}

static const ale_link_event *find(const station *s, uint8_t kind)
{
    for (int i = 0; i < s->nev; i++)
        if (s->ev[i].kind == kind)
            return &s->ev[i];
    return NULL;
}

static const char *state(station *s)
{
    static ale_link_state st;
    ale_engine_link_get_state(s->e, &st);
    return st.state;
}

/* Run until both are in state `want` (or the time is up). */
static bool run_until_both(const char *want, unsigned max_ms)
{
    for (unsigned t = 0; t < max_ms; t += 100)
    {
        run(100);
        if (!strcmp(state(&sam), want) && !strcmp(state(&bob), want))
            return true;
    }
    return false;
}

void setUp(void)
{
    now_ms = 1000;
    latency_steps = 0;
    lat_pos = 0;
    memset(lat_a, 0, sizeof(lat_a));
    memset(lat_b, 0, sizeof(lat_b));
}
void tearDown(void)
{
    history_file = NULL;
    ale_engine_destroy(sam.e);
    ale_engine_destroy(bob.e);
    sam.e = bob.e = NULL;
}

static wale_plan plan_for(const char *peer, bool fast, int64_t now)
{
    wale_plan plan = { .count = 4, .fast = fast, .channels = {
        { .hz = 9100000 }, { .hz = 11100000 }, { .hz = 5100000 }, { .hz = 7100000, .usb = true }
    }};
    ale_engine_rank(sam.e, peer, &plan, now);
    return plan;
}

static void test_wale_uses_peer_lqa_without_reordering_ties(void)
{
    start(&sam, "SAM", false);
    const int64_t t = 1800000000000LL;
    ale_engine_record_rx(sam.e, "BOB", 5100000, 5, t);
    ale_engine_record_rx(sam.e, "BOB", 7100000, 20, t);
    wale_plan p = plan_for("ALICE", true, t);
    TEST_ASSERT_EQUAL_UINT(9100000, p.channels[0].hz);
    p = plan_for("BOB", true, t);
    TEST_ASSERT_EQUAL_UINT(7100000, p.channels[0].hz);
    TEST_ASSERT_TRUE(p.channels[0].usb);
    TEST_ASSERT_EQUAL_UINT(5100000, p.channels[1].hz);
    TEST_ASSERT_EQUAL_UINT(9100000, p.channels[2].hz);
    TEST_ASSERT_EQUAL_UINT(11100000, p.channels[3].hz);

    ale_engine_record_confirm(sam.e, "BOB", 7100000, -5, t);
    p = plan_for("BOB", true, t);
    TEST_ASSERT_EQUAL_UINT(5100000, p.channels[0].hz);
    TEST_ASSERT_EQUAL_UINT(WALE_UNKNOWN, p.channels[1].quality);
    TEST_ASSERT_EQUAL_UINT(WALE_WEAK, p.channels[3].quality);
    TEST_ASSERT_EQUAL_UINT(7100000, p.channels[3].hz);
    TEST_ASSERT_EQUAL_FLOAT(20, p.channels[3].rx_db);
    TEST_ASSERT_EQUAL_FLOAT(-5, p.channels[3].peer_db);
    p = plan_for("BOB", false, t);
    TEST_ASSERT_EQUAL_UINT(7100000, p.channels[1].hz);
    TEST_ASSERT_EQUAL_UINT(WALE_GOOD, p.channels[1].quality);
    ale_engine_record_miss(sam.e, "BOB", 9100000, t);
    p = plan_for("BOB", false, t);
    TEST_ASSERT_EQUAL_UINT(9100000, p.channels[3].hz);
    TEST_ASSERT_EQUAL_UINT(WALE_MISSED, p.channels[3].quality);
    TEST_ASSERT_EQUAL_UINT64(0, p.channels[3].rx_ms);
    ale_engine_record_confirm(sam.e, "BOB", 9100000, 0, t+1);
    p = plan_for("BOB", false, t+1);
    TEST_ASSERT_EQUAL_UINT(9100000, p.channels[1].hz);
    TEST_ASSERT_EQUAL_UINT64(0, p.channels[1].missed_ms);
}

static void test_wale_unanswered_sweep_keeps_ranking(void)
{
    start(&sam, "SAM", false);
    const int64_t t = 1800000000000LL;
    const uint32_t hz[] = {7100000, 5100000, 11100000, 9100000};
    const float db[] = {18, 9, 3, -6};
    for (unsigned i = 0; i < 4; i++)
    {
        ale_engine_record_rx(sam.e, "BOB", hz[i], db[i], t);
        ale_engine_record_miss(sam.e, "BOB", hz[i], t+1);
    }
    wale_plan p = plan_for("BOB", false, t+2);
    for (unsigned i = 0; i < 4; i++)
    {
        TEST_ASSERT_EQUAL_UINT(hz[i], p.channels[i].hz);
        TEST_ASSERT_EQUAL_UINT(WALE_MISSED, p.channels[i].quality);
    }
    ale_engine_record_rx(sam.e, "BOB", hz[1], 9, t+3600000);
    p = plan_for("BOB", false, t+3600000);
    TEST_ASSERT_EQUAL_UINT(hz[1], p.channels[0].hz);
    TEST_ASSERT_EQUAL_UINT(WALE_GOOD, p.channels[0].quality);
    TEST_ASSERT_EQUAL_UINT64(0, p.channels[0].missed_ms);
    TEST_ASSERT_EQUAL_UINT(hz[0], p.channels[1].hz);
    TEST_ASSERT_EQUAL_UINT(WALE_MISSED, p.channels[1].quality);
}

static void test_wale_noisy_channel_is_tried_late(void)
{
    start(&sam, "SAM", false);
    const int64_t t = 1800000000000LL;
    ale_engine_record_rx(sam.e, "BOB", 7100000, 20, t);
    ale_engine_record_rx(sam.e, "BOB", 9100000, -8, t);
    wale_plan p = { .count = 4, .noise_margin_db = 10, .channels = {
        { .hz = 7100000, .survey = { .noise_ms = t, .noise_db = -25 } },
        { .hz = 9100000, .survey = { .noise_ms = t, .noise_db = -60 } },
        { .hz = 5100000, .survey = { .noise_ms = t, .noise_db = -50 } },
        { .hz = 11100000 }
    }};
    ale_engine_rank(sam.e, "BOB", &p, t);
    TEST_ASSERT_EQUAL_UINT(4, p.count);
    TEST_ASSERT_EQUAL_UINT(5100000, p.channels[0].hz);
    TEST_ASSERT_EQUAL_UINT(WALE_UNKNOWN, p.channels[1].quality);
    TEST_ASSERT_EQUAL_UINT(WALE_WEAK, p.channels[2].quality);
    TEST_ASSERT_EQUAL_UINT(WALE_NOISY, p.channels[3].quality);
    TEST_ASSERT_EQUAL_UINT(7100000, p.channels[3].hz);
    TEST_ASSERT_EQUAL_FLOAT(-25, p.channels[3].survey.noise_db);
    p.channels[3].survey.noise_db = -40; /* exactly at the margin */
    ale_engine_rank(sam.e, "BOB", &p, t);
    TEST_ASSERT_EQUAL_UINT(WALE_GOOD, p.channels[0].quality);
    ale_engine_record_miss(sam.e, "BOB", 7100000, t);
    p.channels[0].survey.noise_db = -25;
    ale_engine_rank(sam.e, "BOB", &p, t);
    TEST_ASSERT_EQUAL_UINT(WALE_MISSED, p.channels[3].quality);
}

static void test_auto_waveform_per_attempt(void)
{
    start(&sam, "SAM", false);
    const int64_t t = 1800000000000LL;
    ale_engine_record_rx(sam.e, "BOB", 7100000, 10, t);
    ale_engine_record_confirm(sam.e, "BOB", 7100000, 10, t);
    ale_engine_record_rx(sam.e, "BOB", 9100000, 15, t);
    ale_engine_record_rx(sam.e, "BOB", 5100000, 15, t);
    ale_engine_record_confirm(sam.e, "BOB", 5100000, 9, t);
    wale_plan p = plan_for("BOB", false, t);
    p.auto_waveform = true;
    ale_engine_rank(sam.e, "BOB", &p, t);
    for (unsigned i = 0; i < p.count; i++)
        TEST_ASSERT_EQUAL_INT(p.channels[i].hz == 7100000, p.channels[i].fast);
    ale_engine_record_miss(sam.e, "BOB", 7100000, t);
    ale_engine_rank(sam.e, "BOB", &p, t);
    for (unsigned i = 0; i < p.count; i++)
        TEST_ASSERT_FALSE(p.channels[i].fast);
    ale_engine_record_confirm(sam.e, "BOB", 7100000, 15, t + 1);
    ale_engine_rank(sam.e, "BOB", &p, t + 86400000);
    for (unsigned i = 0; i < p.count; i++)
        TEST_ASSERT_FALSE(p.channels[i].fast);
}

static void test_wale_age_and_restart(void)
{
    char path[] = "/tmp/wale-lqa-XXXXXX";
    int fd = mkstemp(path);
    TEST_ASSERT_TRUE(fd >= 0);
    close(fd);
    unlink(path);
    history_file = path;
    start(&sam, "SAM", false);
    const int64_t t = 1800000000000LL, day = 86400000;
    ale_engine_record_rx(sam.e, "BOB", 7100000, 10, t);
    ale_engine_record_confirm(sam.e, "BOB", 7100000, -8, t);
    ale_engine_record_miss(sam.e, "BOB", 5100000, t);
    ale_engine_record_rx(sam.e, "BOB", 7100000, 20, t + 1000);
    ale_engine_link_stop(sam.e);
    ale_engine_destroy(sam.e);
    start(&sam, "SAM", false);
    unlink(path);
    wale_plan p = plan_for("BOB", false, t + 1000);
    TEST_ASSERT_EQUAL_UINT(WALE_MISSED, p.channels[3].quality);
    TEST_ASSERT_EQUAL_UINT(WALE_WEAK, p.channels[2].quality);
    TEST_ASSERT_EQUAL_FLOAT(15, p.channels[2].rx_db);
    TEST_ASSERT_EQUAL_FLOAT(-8, p.channels[2].peer_db);
    p = plan_for("BOB", false, t + day);
    TEST_ASSERT_EQUAL_UINT(7100000, p.channels[0].hz);
    TEST_ASSERT_EQUAL_UINT64(0, p.channels[0].peer_ms);
    TEST_ASSERT_EQUAL_UINT64(0, p.channels[3].missed_ms);
    p = plan_for("BOB", false, t + day + 1000);
    TEST_ASSERT_EQUAL_UINT(9100000, p.channels[0].hz);
    TEST_ASSERT_EQUAL_UINT64(0, p.channels[3].rx_ms);
    p = plan_for("BOB", false, t + (1LL << 32) + 1001);
    TEST_ASSERT_EQUAL_UINT(9100000, p.channels[0].hz);
    ale_engine_record_rx(sam.e, "BOB", 7100000, -9, t + day + 1001);
    p = plan_for("BOB", false, t + day + 1001);
    TEST_ASSERT_EQUAL_FLOAT(-9, p.channels[3].rx_db);
}

static void test_call_links_and_terminates(void)
{
    start(&sam, "SAM", false);
    start(&bob, "BOB", false);
    run(1000);
    TEST_ASSERT_TRUE(ale_engine_call(sam.e, "BOB", NULL));
    TEST_ASSERT_TRUE_MESSAGE(run_until_both("LINKED", CALL_SECONDS * 1000), "no link");
    const ale_link_event *ls = find(&sam, ALE_EV_LINKED), *lb = find(&bob, ALE_EV_LINKED);
    TEST_ASSERT_NOT_NULL(ls);
    TEST_ASSERT_NOT_NULL(lb);
    TEST_ASSERT_EQUAL_STRING("BOB", ls->peer);
    TEST_ASSERT_EQUAL_STRING("SAM", lb->peer);
    TEST_ASSERT_NOT_NULL(find(&bob, ALE_EV_CALL));
    TEST_ASSERT_FALSE(sam.keyed);
    TEST_ASSERT_FALSE(bob.keyed);
    TEST_ASSERT_LESS_OR_EQUAL_size_t(RIG_TXQ_SAMPLES, sam.txq_max);
    TEST_ASSERT_LESS_OR_EQUAL_size_t(RIG_TXQ_SAMPLES, bob.txq_max);

    TEST_ASSERT_TRUE(ale_engine_terminate(sam.e));
    run(CALL_SECONDS * 1000 / 4);
    TEST_ASSERT_NOT_NULL(find(&sam, ALE_EV_TERMINATED));
    TEST_ASSERT_FALSE(sam.keyed);
    TEST_ASSERT_NOT_EQUAL(0, strcmp("LINKED", state(&sam)));
    TEST_ASSERT_NOT_NULL_MESSAGE(find(&bob, ALE_EV_TERMINATED), "the called station missed the termination");
    TEST_ASSERT_NOT_EQUAL(0, strcmp("LINKED", state(&bob)));
}

/* Two addresses that share their first three characters (as a network's
 * ABCA ... ABCL do), each two words long: the termination's TWAS carries the
 * caller's address, which must not read as a call to the called station. */
static void test_shared_prefix_link_and_terminate(void)
{
    start(&sam, "ABCA", false);
    start(&bob, "ABCH", false);
    run(1000);
    TEST_ASSERT_TRUE(ale_engine_call(sam.e, "ABCH", NULL));
    TEST_ASSERT_TRUE_MESSAGE(run_until_both("LINKED", CALL_SECONDS * 1000), "no link");
    TEST_ASSERT_EQUAL_STRING("ABCH", find(&sam, ALE_EV_LINKED)->peer);
    TEST_ASSERT_TRUE(ale_engine_terminate(sam.e));
    run(CALL_SECONDS * 1000 / 4);
    TEST_ASSERT_NOT_NULL_MESSAGE(find(&bob, ALE_EV_TERMINATED), "the called station missed the termination");
    TEST_ASSERT_NOT_EQUAL(0, strcmp("LINKED", state(&bob)));
    TEST_ASSERT_FALSE(sam.keyed);
    TEST_ASSERT_FALSE(bob.keyed);
}

/* A sounding goes out, the other station hears it, and the sounding station
 * is back to idle (the last frame's completion comes: a stuck one leaves it
 * in SOUNDING). */
static void test_sounding_ends(void)
{
    start(&sam, "SAM", false);
    start(&bob, "BOB", false);
    run(1000);
    TEST_ASSERT_TRUE(ale_engine_sound(sam.e, false));
    run(10000);
    /* PC-ALE goes on to SCANNING after a sounding (ale_link puts a station
     * that only listens back) */
    TEST_ASSERT_NOT_EQUAL(0, strcmp("SOUNDING", state(&sam)));
    TEST_ASSERT_FALSE(sam.keyed);
    TEST_ASSERT_TRUE(sam.played > 0);
}

/* The radio is keyed only for audio: no key-up without a word to send. */
static int keyups;
static bool count_key(bool on, void *user)
{
    if (on)
        keyups++;
    return st_key(on, user);
}

static void test_no_empty_keyups(void)
{
    start(&sam, "SAM", false);
    start(&bob, "BOB", false);
    ale_link_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.self, "BOB");
    cfg.accept_timeout_ms = 20000;
    cfg.start_hz = CHANNEL_HZ;
    cfg.tx_tail_ms = 120;
    cfg.start_mode = ALE_MODE_USB;
    ale_radio_ops ops = { st_retune, count_key, st_tx_audio, st_tx_played, &bob };
    TEST_ASSERT_EQUAL_INT(0, ale_engine_link_start(bob.e, &cfg, &ops, st_event, &bob));
    keyups = 0;
    run(1000);
    TEST_ASSERT_TRUE(ale_engine_call(sam.e, "BOB", NULL));
    TEST_ASSERT_TRUE_MESSAGE(run_until_both("LINKED", CALL_SECONDS * 1000), "no link");
    run(2000);
    /* BOB sent one transmission, its response */
    TEST_ASSERT_EQUAL_INT(1, keyups);
}

static void test_amd_reaches_the_called_station(void)
{
    start(&sam, "SAM", false);
    start(&bob, "BOB", false);
    run(1000);
    TEST_ASSERT_TRUE(ale_engine_call(sam.e, "BOB", "HELLO BOB"));
    TEST_ASSERT_TRUE_MESSAGE(run_until_both("LINKED", CALL_SECONDS * 1000), "no link");
    const ale_link_event *amd = find(&bob, ALE_EV_AMD);
    TEST_ASSERT_NOT_NULL_MESSAGE(amd, "no AMD");
    TEST_ASSERT_EQUAL_STRING("HELLO BOB", amd->text);
    TEST_ASSERT_EQUAL_STRING("SAM", amd->peer);
}

/* The data call's token (modem/ale_handoff.h) is AMD text ALE can send:
 * its 64-character set has '^' but no '~'. */
static void test_data_token_reaches_the_called_station(void)
{
    TEST_ASSERT_FALSE(ale_amd_valid("~D"));
    start(&sam, "SAM", false);
    start(&bob, "BOB", false);
    run(1000);
    TEST_ASSERT_TRUE(ale_engine_call(sam.e, "BOB", "^D"));
    TEST_ASSERT_TRUE_MESSAGE(run_until_both("LINKED", CALL_SECONDS * 1000), "no link");
    const ale_link_event *amd = find(&bob, ALE_EV_AMD);
    TEST_ASSERT_NOT_NULL_MESSAGE(amd, "no AMD");
    TEST_ASSERT_EQUAL_STRING("^D", amd->text);
}

/* With the radios' latency, a call with AMD on one channel links on both
 * sides: the caller's ACK, which the station called links on, must not
 * outlast the caller's own calling budget. */
static void test_amd_call_links_with_radio_latency(void)
{
    latency_steps = RADIO_LATENCY_STEPS;
    start(&sam, "SAM", false);
    start(&bob, "BOB", true);           /* answered as radiod's ale:answer does */
    run(1000);
    TEST_ASSERT_TRUE(ale_engine_call(sam.e, "BOB", "^D"));
    bool accepted = false, sam_left = false;
    for (unsigned t = 0; t < CALL_SECONDS * 1000; t += STEP_MS)
    {
        run(STEP_MS);
        if (!accepted && find(&bob, ALE_EV_CALL))
            accepted = ale_engine_accept(bob.e);    /* after the tick that alerted it */
        const char *st = state(&sam);
        if (!strcmp(st, "IDLE") || !strcmp(st, "SCANNING"))
            sam_left = true;                        /* the caller gave up */
        if (!strcmp(state(&sam), "LINKED") && !strcmp(state(&bob), "LINKED"))
            break;
    }
    TEST_ASSERT_TRUE_MESSAGE(accepted, "BOB heard no call");
    TEST_ASSERT_FALSE_MESSAGE(sam_left, "the caller gave up before linking");
    TEST_ASSERT_EQUAL_STRING("LINKED", state(&sam));
    TEST_ASSERT_EQUAL_STRING("LINKED", state(&bob));
}

/* Both stations scan a channel list: the call tries each channel in turn,
 * the scan finds it, and the call's AMD reaches the station called. */
static void test_amd_reaches_a_scanning_station(void)
{
    snprintf(channel_file, sizeof(channel_file), "/tmp/test_ale_channels_%d", (int) getpid());
    FILE *f = fopen(channel_file, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs(CHANNEL_LIST, f);
    fclose(f);
    start_on(&sam, "SAM", false, channel_file);
    start_on(&bob, "BOB", true, channel_file);
    TEST_ASSERT_TRUE(ale_engine_scan(bob.e));
    run(1000);
    TEST_ASSERT_TRUE(ale_engine_call(sam.e, "BOB", "^D"));
    bool accepted = false;
    for (unsigned t = 0; t < 3 * CALL_SECONDS * 1000 && !accepted; t += STEP_MS)
    {
        run(STEP_MS);
        if (find(&bob, ALE_EV_CALL))
            accepted = ale_engine_accept(bob.e);
    }
    TEST_ASSERT_TRUE_MESSAGE(accepted, "BOB heard no call");
    TEST_ASSERT_TRUE_MESSAGE(run_until_both("LINKED", CALL_SECONDS * 1000), "no link");
    unlink(channel_file);
    const ale_link_event *amd = find(&bob, ALE_EV_AMD);
    TEST_ASSERT_NOT_NULL_MESSAGE(amd, "the scanning station got no AMD");
    TEST_ASSERT_EQUAL_STRING("^D", amd->text);
}

static void link_sam_bob(void)
{
    start(&sam, "SAM", false);
    start(&bob, "BOB", false);
    run(1000);
    TEST_ASSERT_TRUE(ale_engine_call(sam.e, "BOB", NULL));
    TEST_ASSERT_TRUE_MESSAGE(run_until_both("LINKED", CALL_SECONDS * 1000), "no link");
}

/* With no ALE word for the link idle, a link ends: the reason a link handed
 * over gets a longer one. */
static void test_quiet_link_ends_at_the_link_idle(void)
{
    link_sam_bob();
    run(QUIET_SECONDS * 1000);
    TEST_ASSERT_NOT_NULL(find(&sam, ALE_EV_TERMINATED));
    TEST_ASSERT_NOT_NULL(find(&bob, ALE_EV_TERMINATED));
}

/* A link handed over stays up through the quiet, and is ended by its host;
 * set back, the link idle ends a quiet link again. */
static void test_link_held_while_handed_over(void)
{
    link_sam_bob();
    ale_engine_set_link_idle_s(sam.e, HANDED_OVER_IDLE_S);
    ale_engine_set_link_idle_s(bob.e, HANDED_OVER_IDLE_S);
    run(HANDED_OVER_QUIET_SECONDS * 1000);
    TEST_ASSERT_EQUAL_STRING("LINKED", state(&sam));
    TEST_ASSERT_EQUAL_STRING("LINKED", state(&bob));
    TEST_ASSERT_NULL(find(&sam, ALE_EV_TERMINATED));

    TEST_ASSERT_TRUE(ale_engine_terminate(sam.e));
    run(CALL_SECONDS * 1000 / 4);
    TEST_ASSERT_NOT_NULL_MESSAGE(find(&bob, ALE_EV_TERMINATED), "the called station missed the termination");
    TEST_ASSERT_NOT_EQUAL(0, strcmp("LINKED", state(&bob)));

    /* the next link, at the usual idle again */
    ale_engine_set_link_idle_s(sam.e, ALE_LINK_IDLE_S);
    ale_engine_set_link_idle_s(bob.e, ALE_LINK_IDLE_S);
    sam.nev = bob.nev = 0;
    TEST_ASSERT_TRUE(ale_engine_call(sam.e, "BOB", NULL));
    TEST_ASSERT_TRUE_MESSAGE(run_until_both("LINKED", CALL_SECONDS * 1000), "no second link");
    run(QUIET_SECONDS * 1000);
    TEST_ASSERT_NOT_NULL(find(&sam, ALE_EV_TERMINATED));
}

static bool waiting(station *s)
{
    ale_link_state st;
    ale_engine_link_get_state(s->e, &st);
    return st.call_waiting;
}

static void test_manual_accept_waits_then_links(void)
{
    start(&sam, "SAM", false);
    start(&bob, "BOB", true);
    run(1000);
    TEST_ASSERT_FALSE(waiting(&bob));
    TEST_ASSERT_TRUE(ale_engine_call(sam.e, "BOB", NULL));
    for (unsigned t = 0; t < CALL_SECONDS * 1000 && !find(&bob, ALE_EV_CALL); t += 100)
        run(100);
    TEST_ASSERT_NOT_NULL_MESSAGE(find(&bob, ALE_EV_CALL), "BOB heard no call");
    TEST_ASSERT_FALSE(bob.keyed);                       /* no answer before accept */
    TEST_ASSERT_TRUE(waiting(&bob));
    TEST_ASSERT_FALSE(waiting(&sam));                   /* the caller has none */
    TEST_ASSERT_TRUE(ale_engine_accept(bob.e));
    TEST_ASSERT_FALSE(waiting(&bob));
    TEST_ASSERT_TRUE_MESSAGE(run_until_both("LINKED", CALL_SECONDS * 1000), "no link after accept");
}

static void test_decline_unsupported_voice_silently(void)
{
    start(&sam, "SAM", false);
    start(&bob, "BOB", true);
    run(1000);
    TEST_ASSERT_TRUE(ale_engine_call(sam.e, "BOB", "^V:RADE"));
    for (unsigned t = 0; t < CALL_SECONDS * 1000 && !find(&bob, ALE_EV_CALL); t += 100)
        run(100);
    TEST_ASSERT_TRUE(waiting(&bob));
    const ale_link_event *amd = find(&bob, ALE_EV_AMD);
    TEST_ASSERT_NOT_NULL(amd);
    TEST_ASSERT_TRUE(amd < find(&bob, ALE_EV_CALL));
    TEST_ASSERT_EQUAL_STRING("^V:RADE", amd->text);
    TEST_ASSERT_TRUE(ale_engine_cancel(bob.e, false));
    run(1000);
    TEST_ASSERT_FALSE(waiting(&bob));
    TEST_ASSERT_EQUAL_UINT64(0, bob.txq_max);
    TEST_ASSERT_NULL(find(&bob, ALE_EV_LINKED));
}

static void test_reject_gives_no_link(void)
{
    start(&sam, "SAM", false);
    start(&bob, "BOB", true);
    run(1000);
    TEST_ASSERT_TRUE(ale_engine_call(sam.e, "BOB", NULL));
    for (unsigned t = 0; t < CALL_SECONDS * 1000 && !find(&bob, ALE_EV_CALL); t += 100)
        run(100);
    TEST_ASSERT_NOT_NULL(find(&bob, ALE_EV_CALL));
    TEST_ASSERT_TRUE(waiting(&bob));
    TEST_ASSERT_TRUE(ale_engine_reject(bob.e));
    TEST_ASSERT_FALSE(waiting(&bob));
    run(CALL_SECONDS * 1000);
    TEST_ASSERT_NULL(find(&sam, ALE_EV_LINKED));
    TEST_ASSERT_NULL(find(&bob, ALE_EV_LINKED));
    TEST_ASSERT_FALSE(sam.keyed);
    TEST_ASSERT_FALSE(bob.keyed);
}

/* A station that answers by itself has no call waiting for its operator. */
static void test_a_call_answered_by_itself_does_not_wait(void)
{
    start(&sam, "SAM", false);
    start(&bob, "BOB", false);
    run(1000);
    TEST_ASSERT_TRUE(ale_engine_call(sam.e, "BOB", NULL));
    for (unsigned t = 0; t < CALL_SECONDS * 1000 && strcmp(state(&bob), "LINKED"); t += STEP_MS)
    {
        run(STEP_MS);
        TEST_ASSERT_FALSE(waiting(&bob));
    }
    TEST_ASSERT_NOT_NULL(find(&bob, ALE_EV_CALL));
    TEST_ASSERT_EQUAL_STRING("LINKED", state(&bob));
}

static void test_bad_addresses_and_text_are_refused(void)
{
    start(&sam, "SAM", false);
    start(&bob, "BOB", false);
    TEST_ASSERT_FALSE(ale_engine_call(sam.e, "bob", NULL));
    TEST_ASSERT_FALSE(ale_engine_call(sam.e, "", NULL));
    TEST_ASSERT_FALSE(ale_engine_call(sam.e, "ABCDEFGHIJKLMNOP", NULL));
    TEST_ASSERT_FALSE(ale_engine_call(sam.e, "BOB", "lower case"));
    TEST_ASSERT_TRUE(ale_address_valid("K1ABC"));
    TEST_ASSERT_FALSE(ale_address_valid("K1-AB"));
    TEST_ASSERT_TRUE(ale_amd_valid("QSY 7102 USB, OK?"));
    TEST_ASSERT_FALSE(ale_amd_valid("caf\xc3\xa9"));
    TEST_ASSERT_FALSE(ale_engine_terminate(sam.e));      /* no link */
    TEST_ASSERT_FALSE(ale_engine_accept(bob.e));          /* no call */
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_bad_addresses_and_text_are_refused);
    RUN_TEST(test_wale_uses_peer_lqa_without_reordering_ties);
    RUN_TEST(test_wale_unanswered_sweep_keeps_ranking);
    RUN_TEST(test_wale_age_and_restart);
    RUN_TEST(test_wale_noisy_channel_is_tried_late);
    RUN_TEST(test_auto_waveform_per_attempt);
    RUN_TEST(test_call_links_and_terminates);
    RUN_TEST(test_shared_prefix_link_and_terminate);
    RUN_TEST(test_no_empty_keyups);
    RUN_TEST(test_sounding_ends);
    RUN_TEST(test_amd_reaches_the_called_station);
    RUN_TEST(test_data_token_reaches_the_called_station);
    RUN_TEST(test_amd_call_links_with_radio_latency);
    RUN_TEST(test_amd_reaches_a_scanning_station);
    RUN_TEST(test_quiet_link_ends_at_the_link_idle);
    RUN_TEST(test_link_held_while_handed_over);
    RUN_TEST(test_manual_accept_waits_then_links);
    RUN_TEST(test_reject_gives_no_link);
    RUN_TEST(test_decline_unsupported_voice_silently);
    RUN_TEST(test_a_call_answered_by_itself_does_not_wait);
    return UNITY_END();
}
