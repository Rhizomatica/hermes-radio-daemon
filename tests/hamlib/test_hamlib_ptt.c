/*
 * Hamlib backend PTT regression test.
 *
 * On the bench an IC-7100 stayed keyed for hours: the daemon's cached
 * txrx_state read RX while the rig transmitted, and every PTT-off was then
 * skipped as redundant, at run time and at shutdown. This drives the real
 * Hamlib backend (radio_hamlib.c) through Hamlib's NET rigctl client against
 * the daemon's own rigctld server, whose "radio" records every PTT change:
 *
 *   - start-up unkeys a rig left keyed by a daemon that died;
 *   - PTT-off reaches the rig even when the cache already reads RX;
 *   - a repeated PTT-on is still deduplicated (never re-keys);
 *   - shutdown unkeys whatever the cache says;
 *   - radio_daemon --ptt-off (force_ptt_off) unkeys with nothing running;
 *   - a digital-text profile (FT8/CW/RTTY) puts the rig in PKTUSB, so the
 *     tones from the data port go out whatever mode the rig was left in;
 *   - a CAT link that stops answering (the radio's USB went away and came
 *     back) is reopened, and the rig unkeyed, once it answers again;
 *   - a frequency in another band, where the rig's band memory brings back
 *     another mode, keeps the profile's mode;
 *   - a digital-text profile keeps its mode across a start;
 *   - a NET client opening never switches the rig's VFO (dump_state gives
 *     it the rig's targetable_vfo, so it reads VFO B without "V VFOB").
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <hamlib/rig.h>

#include "unity.h"
#include "test_util.h"
#include "radio/radio.h"
#include "radio/radio_backend.h"
#include "control_interfaces/rig_server.h"

_Atomic bool shutdown_ = false;

const radio_backend_ops sbitx_backend_ops = { .name = "hfsignals" };

int radio_daemon_core_run(const radio_backend_selection *selection,
                          const radio_daemon_runtime *runtime)
{
    (void) selection; (void) runtime;
    return 0;
}

/* The digital-mode pump and the pipeline are not under test. */
bool hamlib_digi_start(radio *radio_h) { (void) radio_h; return true; }
void hamlib_digi_stop(radio *radio_h) { (void) radio_h; }
void radio_pipeline_refresh(radio *radio_h) { (void) radio_h; }

#include "common/cfg_utils.c"
#include "radio/radio_backend.c"
#include "radio/radio_controls.c"
#define CAT_LOST_MS       300           /* not 5 s and 2 s: a quick test */
#define CAT_REOPEN_MIN_MS 100
/* Script a single meter without changing the loopback rig's capabilities. */
static _Thread_local RIG *meter_rig;
static float meter_swr, meter_watts = -1, meter_relative = -1;

static int test_get_level(RIG *rig, vfo_t vfo, setting_t level, value_t *val)
{
    if (rig != meter_rig)
        return rig_get_level(rig, vfo, level, val);
    if (level == RIG_LEVEL_SWR && meter_swr)
        val->f = meter_swr;
    else if (level == RIG_LEVEL_RFPOWER_METER_WATTS && meter_watts >= 0)
        val->f = meter_watts;
    else if (level == RIG_LEVEL_RFPOWER_METER && meter_relative >= 0)
        val->f = meter_relative;
    else
        return -RIG_EIO;
    return RIG_OK;
}

#define rig_has_get_level(r, l) ((r) == meter_rig ? (l) : rig_has_get_level(r, l))
#define rig_get_level test_get_level
#include "hamlib/radio_hamlib.c"
#undef rig_get_level
#undef rig_has_get_level

#define TEST_PORT 45331

/* The far end: what the transmitter actually does. */
static radio *remote;
static radio_backend_ops remote_ops;
static _Atomic int remote_ptt_calls = 0;

static void remote_set_txrx_state(radio *radio_h, bool txrx_state)
{
    remote_ptt_calls++;
    radio_h->txrx_state = txrx_state;
}

static _Atomic int remote_set_vfo_calls = 0;

static int remote_set_vfo(radio *radio_h, const char *vfo)
{
    (void) radio_h;
    (void) vfo;
    remote_set_vfo_calls++;
    return RADIO_CTRL_OK;
}

static void start_remote(void)
{
    remote = calloc(1, sizeof(*remote));
    TEST_REQUIRE(remote);

    /* Hamlib's dummy rig describes itself through the real backend's
     * dump_state, so the NET client opens as it would against the daemon;
     * PTT is recorded. Nothing else: the backend's CAT lock is one per
     * process, and here both ends share it. */
    remote_ops.name = "remote";
    remote_ops.dump_state = hamlib_backend_ops.dump_state;
    remote_ops.set_txrx_state = remote_set_txrx_state;
    remote_ops.set_vfo = remote_set_vfo;
    remote->backend_kind = RADIO_BACKEND_HAMLIB;
    remote->backend_ops = &remote_ops;
    remote->profiles_count = 1;
    remote->profiles[0].freq = 7050000;
    remote->profiles[0].mode = MODE_USB;
    remote->rig_server_enable = true;
    remote->rig_server_port = TEST_PORT;

    RIG *dummy = rig_init(RIG_MODEL_DUMMY);
    TEST_REQUIRE(dummy);
    TEST_REQUIRE(rig_open(dummy) == RIG_OK);
    remote->rig = dummy;

    TEST_REQUIRE(rig_server_start(remote));
}

static void init_local(radio *r)
{
    memset(r, 0, sizeof(*r));
    r->backend_kind = RADIO_BACKEND_HAMLIB;
    r->backend_ops = &hamlib_backend_ops;
    r->hamlib_model = RIG_MODEL_NETRIGCTL;
    snprintf(r->rig_pathname, sizeof(r->rig_pathname), "127.0.0.1:%d", TEST_PORT);
    r->ptt_type = PTT_RIG;
    r->profiles_count = 0;
}

static void test_swr_fallback_uses_measured_ratio(void)
{
    radio local;
    init_local(&local);
    hl_serial_lock_init();
    local.rig = meter_rig = rig_init(RIG_MODEL_DUMMY);
    TEST_REQUIRE(meter_rig);
    media_set_hamlib_ptt(&local, IN_TX);
    local.fwd_power = 100;
    meter_swr = 3.0f;
    TEST_ASSERT_EQUAL_UINT32(30, get_swr(&local));
    TEST_ASSERT_EQUAL_UINT32(25, local.ref_power);
    meter_swr = 1.1f;  /* a fresh CAT read would change the published ratio */
    TEST_ASSERT_EQUAL_UINT32(30, radio_backend_last_swr(&local));
    TEST_ASSERT_EQUAL_UINT32(25, local.ref_power);
    meter_swr = 0;  /* the next CAT read fails */
    TEST_ASSERT_EQUAL_UINT32(30, get_swr(&local));

    /* A new forward reading alone cannot change the measured ratio. */
    local.fwd_power = 25;
    TEST_ASSERT_EQUAL_UINT32(30, get_swr(&local));

    /* At low power the reflected reading can round all the way to zero.
     * The grouped poll must still refresh the fallback. */
    local.fwd_power = 1;
    meter_swr = 2.7f;
    TEST_ASSERT_TRUE(hamlib_update_measurements(&local));
    TEST_ASSERT_EQUAL_UINT32(0, local.ref_power);
    meter_swr = 0;
    TEST_ASSERT_EQUAL_UINT32(27, get_swr(&local));
    local.fwd_power = 0;
    TEST_ASSERT_EQUAL_UINT32(10, get_swr(&local));

    /* A quick re-key can happen before the idle poll clears the meters. */
    local.fwd_power = 100;
    meter_swr = 3.0f;
    TEST_ASSERT_EQUAL_UINT32(30, get_swr(&local));
    media_set_hamlib_ptt(&local, IN_RX);
    media_set_hamlib_ptt(&local, IN_TX);
    meter_swr = 0;
    TEST_ASSERT_EQUAL_UINT32(10, get_swr(&local));
    rig_cleanup(meter_rig);
    meter_rig = NULL;
}

static void test_meter_requires_same_poll_watts_and_swr(void)
{
    radio r;
    init_local(&r);
    hl_serial_lock_init();
    r.rig = meter_rig = rig_init(RIG_MODEL_DUMMY);
    TEST_REQUIRE(meter_rig);
    media_set_hamlib_ptt(&r, IN_TX);
    const uint32_t active = TX_METER_TX | TX_METER_STATE_OK;
    meter_watts = 7.5f;
    meter_swr = 1.8f;
    TEST_ASSERT_TRUE(hamlib_update_measurements(&r));
    TEST_ASSERT_EQUAL_UINT32(active | TX_METER_WATTS_OK | TX_METER_SWR_OK, r.tx_meter.flags);
    TEST_ASSERT_EQUAL_UINT32(75, r.tx_meter.fwd_x10);
    TEST_ASSERT_EQUAL_UINT32(6, tx_meter_read(&r).ref_x10);
    TEST_ASSERT_EQUAL_UINT32(18, r.tx_meter.swr_x10);

    /* A standalone failure may retain a legacy display value only. */
    meter_swr = 0;
    TEST_ASSERT_EQUAL_UINT32(18, get_swr(&r));
    TEST_ASSERT_EQUAL_UINT32(active | TX_METER_WATTS_OK, r.tx_meter.flags);
    meter_watts = 3.2f;
    TEST_ASSERT_TRUE(hamlib_update_measurements(&r));
    TEST_ASSERT_EQUAL_UINT32(active | TX_METER_WATTS_OK, r.tx_meter.flags);
    TEST_ASSERT_EQUAL_UINT32(32, r.tx_meter.fwd_x10);
    TEST_ASSERT_EQUAL_UINT32(0, r.tx_meter.swr_x10);

    meter_watts = -1;
    meter_relative = 0.45f;
    meter_swr = 2.3f;
    TEST_ASSERT_TRUE(hamlib_update_measurements(&r));
    TEST_ASSERT_EQUAL_UINT32(450, r.fwd_power);
    TEST_ASSERT_EQUAL_UINT32(active | TX_METER_SWR_OK, r.tx_meter.flags);
    TEST_ASSERT_EQUAL_UINT32(0, r.tx_meter.fwd_x10);
    TEST_ASSERT_EQUAL_UINT32(23, r.tx_meter.swr_x10);

    meter_relative = -1;
    meter_swr = 0;
    uint32_t seq = r.tx_meter.seq;
    TEST_ASSERT_FALSE(hamlib_update_measurements(&r));
    TEST_ASSERT_EQUAL_UINT32(seq + 1, r.tx_meter.seq);
    TEST_ASSERT_EQUAL_UINT32(active, r.tx_meter.flags);
    TEST_ASSERT_EQUAL_UINT32(0, r.tx_meter.swr_x10);

    meter_watts = 0;
    meter_swr = 1;
    TEST_ASSERT_TRUE(hamlib_update_measurements(&r));
    TEST_ASSERT_EQUAL_UINT32(active | TX_METER_WATTS_OK, r.tx_meter.flags);
    TEST_ASSERT_EQUAL_UINT32(0, r.tx_meter.fwd_x10);
    meter_swr = INFINITY;
    meter_watts = INFINITY;
    TEST_ASSERT_FALSE(hamlib_update_measurements(&r));
    TEST_ASSERT_EQUAL_UINT32(active, r.tx_meter.flags);
    uint64_t epoch = r.tx_meter.epoch;
    tx_meter_unconfirmed(&r);
    TEST_ASSERT_TRUE(r.txrx_state);
    TEST_ASSERT_EQUAL_UINT32(TX_METER_TX, r.tx_meter.flags);
    media_set_hamlib_ptt_checked(&r, IN_TX, false);
    meter_watts = 1;
    meter_swr = 1;
    TEST_ASSERT_TRUE(hamlib_update_measurements(&r));
    TEST_ASSERT_EQUAL_UINT32(TX_METER_TX, r.tx_meter.flags);
    media_set_hamlib_ptt(&r, IN_TX);
    TEST_ASSERT_TRUE(r.tx_meter.epoch > epoch);
    TEST_ASSERT_EQUAL_UINT32(active, r.tx_meter.flags);
    TEST_ASSERT_EQUAL_UINT64(0, r.tx_meter.started_us);
    rig_cleanup(meter_rig);
    meter_rig = NULL;
    meter_watts = -1;
    meter_swr = 0;
}

/* The meter alert's clock moves only when every meter the rig has was read. */
static void test_meter_poll_ok_needs_power_and_swr(void)
{
    radio r;
    init_local(&r);
    hl_serial_lock_init();
    r.rig = meter_rig = rig_init(RIG_MODEL_DUMMY);
    TEST_REQUIRE(meter_rig);
    media_set_hamlib_ptt(&r, IN_TX);
    static const struct { float watts, relative, swr; bool ok; } c[] = {
        { 5, -1, 1.2f, true },
        { -1, 0.5f, 1.2f, true },       /* a rig that gives no watts */
        { 5, -1, 0, false },            /* SWR failed */
        { -1, -1, 1.2f, false },        /* power failed */
        { -1, -1, 0, false },
    };
    for (size_t k = 0; k < sizeof c / sizeof c[0]; k++)
    {
        meter_watts = c[k].watts;
        meter_relative = c[k].relative;
        meter_swr = c[k].swr;
        r.tx_meter_good_ms = 0;
        hamlib_update_measurements(&r);
        TEST_ASSERT_EQUAL(c[k].ok, r.tx_meter_good_ms != 0);
        TEST_ASSERT_EQUAL(IN_TX, r.txrx_state);
    }
    rig_cleanup(meter_rig);
    meter_rig = NULL;
    meter_watts = meter_relative = -1;
    meter_swr = 0;
}

static void test_init_unkeys_a_keyed_rig(void)
{
    radio local;
    init_local(&local);

    remote->txrx_state = IN_TX;            /* left keyed by a dead daemon */
    int calls = remote_ptt_calls;
    TEST_ASSERT_TRUE(radio_hamlib_init(&local));
    do { TEST_ASSERT_GREATER_THAN_INT(calls, remote_ptt_calls); TEST_ASSERT_EQUAL_INT64(IN_RX, remote->txrx_state); } while (0);
    TEST_ASSERT_EQUAL_INT64(IN_RX, local.txrx_state);
    radio_hamlib_shutdown(&local);
    printf("  start-up unkeys a keyed rig .......... ok\n");
}

static void test_ptt_off_ignores_stale_cache(void)
{
    radio local;
    init_local(&local);
    TEST_ASSERT_TRUE(radio_hamlib_init(&local));

    tr_switch(&local, IN_TX);
    do { TEST_ASSERT_EQUAL_INT64(IN_TX, remote->txrx_state); TEST_ASSERT_EQUAL_INT64(IN_TX, local.txrx_state); } while (0);

    /* Keying twice must not send a second PTT-on. */
    int calls = remote_ptt_calls;
    tr_switch(&local, IN_TX);
    TEST_ASSERT_EQUAL_INT(calls, remote_ptt_calls);

    /* The cache goes stale: it reads RX while the rig transmits. */
    local.txrx_state = IN_RX;
    tr_switch(&local, IN_RX);
    TEST_ASSERT_EQUAL_INT64_MESSAGE(IN_RX, remote->txrx_state, "PTT-off skipped on a stale cache");

    radio_hamlib_shutdown(&local);
    printf("  PTT off ignores a stale RX cache ..... ok\n");
}

static void test_shutdown_unkeys_whatever_the_cache(void)
{
    radio local;
    init_local(&local);
    TEST_ASSERT_TRUE(radio_hamlib_init(&local));

    tr_switch(&local, IN_TX);
    TEST_ASSERT_EQUAL_INT64(IN_TX, remote->txrx_state);
    /* Take PTT ownership off this connection, or the server's own release
     * on disconnect would unkey and hide what shutdown did. */
    radio_backend_set_ptt(remote, IN_TX, PTT_SRC_INTERNAL, 0);
    local.txrx_state = IN_RX;
    radio_hamlib_shutdown(&local);
    TEST_ASSERT_EQUAL_INT64_MESSAGE(IN_RX, remote->txrx_state, "shutdown left the rig keyed");
    printf("  shutdown unkeys whatever the cache ... ok\n");
}

/* What the rig is put in: Hamlib's dummy rig keeps the mode it is set
 * to, with no link and no thread in between to wait for. */
static void test_digital_text_profile_sets_pktusb(void)
{
    radio local;
    init_local(&local);
    local.hamlib_model = RIG_MODEL_DUMMY;
    local.rig_pathname[0] = '\0';
    local.profiles_count = 5;
    local.profiles[0].mode = MODE_USB;      /* voice: mic is the TX source */
    local.profiles[1].mode = MODE_FT8;
    local.profiles[2].mode = MODE_CW;
    local.profiles[2].operating_mode = OPERATING_MODE_FULL_LOOPBACK;
    local.profiles[3].mode = MODE_RTTY;
    local.profiles[3].operating_mode = OPERATING_MODE_FULL_LOOPBACK;
    local.profiles[4].mode = MODE_AM;       /* in between: none of the above */
    for (int i = 0; i < 5; i++)
        local.profiles[i].freq = 7074000;
    TEST_ASSERT_TRUE(radio_hamlib_init(&local));
    RIG *rig = (RIG *) local.rig;

    const char *want[] = { "USB", "PKTUSB", "PKTUSB", "PKTUSB" };
    for (uint32_t i = 0; i < 4; i++) {
        rmode_t m;
        pbwidth_t w;
        hamlib_apply_profile(&local, 4);
        TEST_ASSERT_EQUAL_INT(RIG_OK, rig_get_mode(rig, RIG_VFO_CURR, &m, &w));
        TEST_ASSERT_EQUAL_STRING("AM", rig_strrmode(m));
        hamlib_apply_profile(&local, i);
        TEST_ASSERT_EQUAL_INT(RIG_OK, rig_get_mode(rig, RIG_VFO_CURR, &m, &w));
        TEST_ASSERT_EQUAL_STRING_MESSAGE(want[i], rig_strrmode(m), cfg_mode_name(local.profiles[i].mode));
    }

    radio_hamlib_shutdown(&local);
    printf("  digital-text profiles set PKTUSB ..... ok\n");
}

static void test_force_ptt_off(void)
{
    radio local;
    init_local(&local);

    remote->txrx_state = IN_TX;
    TEST_ASSERT_TRUE(radio_hamlib_force_ptt_off(&local));
    TEST_ASSERT_EQUAL_INT64(IN_RX, remote->txrx_state);
    printf("  --ptt-off unkeys with nothing running  ok\n");
}

/* The io thread's CAT work for ms milliseconds: the PTT poll and the
 * watch, every 20 ms. */
static void run_io(radio *r, int ms)
{
    for (int t = 0; t < ms; t += 20)
    {
        hamlib_sync_txrx_state(r, r->txrx_state);
        hamlib_cat_watch(r);
        usleep(20000);
    }
}

static void test_reopens_a_dead_cat_link(void)
{
    radio local;
    init_local(&local);
    TEST_ASSERT_TRUE(radio_hamlib_init(&local));
    /* Hamlib answers from its cache for a while after the link dies. */
    rig_set_cache_timeout_ms((RIG *) local.rig, HAMLIB_CACHE_ALL, 0);

    tr_switch(&local, IN_TX);
    TEST_ASSERT_EQUAL_INT64(IN_TX, remote->txrx_state);
    radio_backend_set_ptt(remote, IN_TX, PTT_SRC_INTERNAL, 0);   /* as above */

    /* The link dies: what the rig answered on is gone. */
    rig_server_stop();
    run_io(&local, CAT_LOST_MS + 4 * CAT_REOPEN_MIN_MS);
    TEST_ASSERT_NOT_EQUAL_INT64(0, cat_ptt_failing);
    TEST_ASSERT_EQUAL_INT64(IN_TX, remote->txrx_state);

    /* It comes back, as the re-enumerated adapter does. */
    TEST_REQUIRE(rig_server_start(remote));
    run_io(&local, 20 * CAT_REOPEN_MIN_MS);
    TEST_ASSERT_EQUAL_INT64_MESSAGE(0, cat_ptt_failing, "CAT not reopened");
    TEST_ASSERT_EQUAL_INT64_MESSAGE(IN_RX, remote->txrx_state, "reopen left the rig keyed");
    TEST_ASSERT_EQUAL_INT64(IN_RX, local.txrx_state);

    tr_switch(&local, IN_TX);
    TEST_ASSERT_EQUAL_INT64(IN_TX, remote->txrx_state);
    tr_switch(&local, IN_RX);
    TEST_ASSERT_EQUAL_INT64(IN_RX, remote->txrx_state);

    radio_hamlib_shutdown(&local);
    printf("  a dead CAT link is reopened .......... ok\n");
}

/* The FT-710 restores a band's last mode when the frequency moves into
 * it; Hamlib's dummy rig does not, so the test changes the mode behind
 * radiod's back, as the band memory would, and moves the frequency. */
static void test_band_change_keeps_the_mode(void)
{
    radio local;
    init_local(&local);
    local.hamlib_model = RIG_MODEL_DUMMY;
    local.rig_pathname[0] = '\0';
    local.profiles_count = 1;
    local.profiles[0].mode = MODE_USB;
    local.profiles[0].freq = 7100000;
    TEST_ASSERT_TRUE(radio_hamlib_init(&local));
    RIG *rig = (RIG *) local.rig;
    rmode_t m;
    pbwidth_t w;
    freq_t f;

    TEST_ASSERT_EQUAL_INT(RIG_OK, rig_set_mode(rig, RIG_VFO_CURR, RIG_MODE_LSB, RIG_PASSBAND_NOCHANGE));
    set_frequency(&local, 3600000, 0);
    TEST_ASSERT_EQUAL_INT(RIG_OK, rig_get_mode(rig, RIG_VFO_CURR, &m, &w));
    TEST_ASSERT_EQUAL_STRING("USB", rig_strrmode(m));
    TEST_ASSERT_EQUAL_INT(RIG_OK, rig_get_freq(rig, RIG_VFO_CURR, &f));
    TEST_ASSERT_EQUAL_DOUBLE(3600000.0, f);

    radio_hamlib_shutdown(&local);
    printf("  a band change keeps the mode ......... ok\n");
}

/* At start radiod mirrors the rig's state into the active profile; the
 * rig's PKTUSB reads back as USB, which an FT8 profile must not become. */
static void test_start_keeps_a_digital_mode(void)
{
    static const uint16_t modes[] = { MODE_FT8, MODE_JS8, MODE_CW, MODE_RTTY, MODE_DRM };
    for (size_t i = 0; i < sizeof modes / sizeof modes[0]; i++) {
        radio local;
        init_local(&local);
        local.hamlib_model = RIG_MODEL_DUMMY;
        local.rig_pathname[0] = '\0';
        local.profiles_count = 1;
        local.profiles[0].mode = modes[i];
        local.profiles[0].operating_mode = OPERATING_MODE_FULL_LOOPBACK;
        local.profiles[0].freq = 7074000;
        TEST_ASSERT_TRUE(radio_hamlib_init(&local));
        TEST_ASSERT_EQUAL_STRING(cfg_mode_name(modes[i]), cfg_mode_name(local.profiles[0].mode));
        vfo_seen.valid = false;
        vfo_poll_suppress = 0;
        hamlib_poll_vfo_state(&local);
        TEST_ASSERT_EQUAL_UINT16(modes[i], local.profiles[0].mode);
        radio_hamlib_shutdown(&local);
    }
    printf("  a start keeps a digital mode ......... ok\n");
}

/* A native CW/RTTY selection can be left with the rig's mode key. A
 * Hamlib mode with no profile equivalent must never be saved as USB. */
static void test_native_mode_changes(void)
{
    radio local;
    init_local(&local);
    local.hamlib_model = RIG_MODEL_DUMMY;
    local.rig_pathname[0] = '\0';
    local.profiles_count = 1;
    local.profiles[0].mode = MODE_LSB;
    local.profiles[0].freq = 7100000;
    local.cfg_user = dictionary_new(0);
    cfg_set(&local, local.cfg_user, "profile0", "");
    cfg_set(&local, local.cfg_user, "profile0:mode", "LSB");
    TEST_ASSERT_TRUE(radio_hamlib_init(&local));
    RIG *rig = (RIG *) local.rig;
    vfo_seen.valid = false;
    vfo_poll_suppress = 0;
    hamlib_poll_vfo_state(&local);
    static const struct { rmode_t rig; uint16_t profile; } changes[] = {
        { RIG_MODE_CW, MODE_CW }, { RIG_MODE_USB, MODE_USB },
        { RIG_MODE_RTTY, MODE_RTTY }, { RIG_MODE_LSB, MODE_LSB },
        { RIG_MODE_WFM, MODE_LSB }
    };
    for (int data = 0; data <= 1; data++)
    {
        local.profiles[0].operating_mode = data ? OPERATING_MODE_FULL_LOOPBACK : OPERATING_MODE_FULL_VOICE;
        for (size_t i = 0; i < sizeof changes / sizeof changes[0]; i++)
        {
            TEST_ASSERT_EQUAL_INT(RIG_OK, rig_set_mode(rig, RIG_VFO_CURR, changes[i].rig, RIG_PASSBAND_NOCHANGE));
            hamlib_poll_vfo_state(&local);
            TEST_ASSERT_EQUAL_UINT16(changes[i].profile, local.profiles[0].mode);
            TEST_ASSERT_EQUAL_STRING(cfg_mode_name(changes[i].profile),
                                     iniparser_getstring(local.cfg_user, "profile0:mode", ""));
        }
    }

    local.cfg_user_dirty = false;
    TEST_ASSERT_EQUAL_INT(RADIO_CTRL_OK, hl_set_mode_name(&local, "WFM", 0));
    char name[32];
    TEST_ASSERT_EQUAL_INT(RADIO_CTRL_OK, hl_get_mode_name(&local, name, sizeof name, NULL));
    TEST_ASSERT_EQUAL_STRING("WFM", name);
    TEST_ASSERT_EQUAL_UINT16(MODE_LSB, local.profiles[0].mode);
    TEST_ASSERT_EQUAL_STRING("LSB", iniparser_getstring(local.cfg_user, "profile0:mode", ""));
    TEST_ASSERT_FALSE(local.cfg_user_dirty);
    radio_hamlib_shutdown(&local);
    iniparser_freedict(local.cfg_user);
}

void setUp(void) {}
void tearDown(void) {}

/* A Hamlib client's rig_open reads both VFOs for its cache. Without the
 * rig's targetable_vfo in dump_state it read VFO B as "V VFOB", "f",
 * "V VFOA", and the server switched the real rig to VFO B and back on
 * every connection. */
static void test_client_open_keeps_the_vfo(void)
{
    RIG *client = rig_init(RIG_MODEL_NETRIGCTL);
    TEST_REQUIRE(client);
    char addr[32];
    snprintf(addr, sizeof(addr), "127.0.0.1:%d", TEST_PORT);
    TEST_REQUIRE(rig_set_conf(client, rig_token_lookup(client, "rig_pathname"), addr) == RIG_OK);

    int calls = remote_set_vfo_calls;
    TEST_ASSERT_EQUAL_INT(RIG_OK, rig_open(client));
    freq_t f = 0;
    TEST_ASSERT_EQUAL_INT(RIG_OK, rig_get_freq(client, RIG_VFO_CURR, &f));
    TEST_ASSERT_EQUAL_INT_MESSAGE(calls, remote_set_vfo_calls,
                                  "the client switched the rig's VFO to read VFO B");
    rig_close(client);
    rig_cleanup(client);
    printf("  a client's open keeps the rig's VFO .. ok\n");
}

/* Reading the local capability table needs no serial device. */
static void test_icom_noise_blanker_range(void)
{
    RIG *rig = rig_init(RIG_MODEL_IC7100);
    TEST_ASSERT_NOT_NULL(rig);
    radio local = {0};
    local.rig = rig;
    radio_ctrl_info controls[128];
    size_t count = hl_enumerate_controls(&local, controls, 128);
    bool found = false;
    for (size_t i = 0; i < count; ++i)
    {
        const radio_ctrl_info *c = &controls[i];
        if (c->kind == RADIO_CTRL_LEVEL && strcmp(c->name, "NB") == 0)
        {
            TEST_ASSERT_TRUE(c->is_float);
            TEST_ASSERT_EQUAL_DOUBLE(0.0, c->min);
            TEST_ASSERT_EQUAL_DOUBLE(1.0, c->max);
            TEST_ASSERT_DOUBLE_WITHIN(1e-8, 1.0 / 255.0, c->step);
            found = true;
        }
    }
    rig_cleanup(rig);
    TEST_ASSERT_TRUE(found);
}

int main(void)
{
    rig_set_debug(RIG_DEBUG_NONE);
    start_remote();

    UNITY_BEGIN();
    RUN_TEST(test_icom_noise_blanker_range);
    RUN_TEST(test_init_unkeys_a_keyed_rig);
    RUN_TEST(test_ptt_off_ignores_stale_cache);
    RUN_TEST(test_digital_text_profile_sets_pktusb);
    RUN_TEST(test_shutdown_unkeys_whatever_the_cache);
    RUN_TEST(test_force_ptt_off);
    RUN_TEST(test_reopens_a_dead_cat_link);
    RUN_TEST(test_band_change_keeps_the_mode);
    RUN_TEST(test_start_keeps_a_digital_mode);
    RUN_TEST(test_native_mode_changes);
    RUN_TEST(test_client_open_keeps_the_vfo);
    RUN_TEST(test_swr_fallback_uses_measured_ratio);
    RUN_TEST(test_meter_requires_same_poll_watts_and_swr);
    RUN_TEST(test_meter_poll_ok_needs_power_and_swr);
    int failed = UNITY_END();

    rig_server_stop();
    return failed;
}
