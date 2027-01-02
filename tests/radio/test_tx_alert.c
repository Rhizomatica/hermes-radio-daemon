/* Transmit alerts: high forward power and failed power/SWR readings are
 * reported, and neither ever unkeys the radio. */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdatomic.h>
#include <time.h>
#include "unity.h"
#include "radio.h"
#include "radio_backend.h"
#include "sbitx/sbitx_meter.h"

_Atomic bool shutdown_ = false;
_Atomic bool timer_reset = false;
_Atomic time_t timeout_counter = 0;

const radio_backend_ops hamlib_backend_ops = { .name = "hamlib" };
const radio_backend_ops sbitx_backend_ops = { .name = "hfsignals" };

int radio_daemon_core_run(const radio_backend_selection *selection,
                          const radio_daemon_runtime *runtime)
{
    (void) selection;
    (void) runtime;
    return 0;
}

#include "common/cfg_utils.c"
#include "radio/radio_backend.c"

static int unkeys;
static void stub_set_txrx_state(radio *r, bool state)
{
    unkeys += state == IN_RX;
    r->txrx_state = state;
}
static const radio_backend_ops stub_ops = {
    .name = "stub",
    .set_txrx_state = stub_set_txrx_state,
};

#define LIMIT_W 10
static radio r;

void setUp(void)
{
    memset(&r, 0, sizeof r);
    r.profiles_count = 1;
    r.backend_ops = &stub_ops;
    r.tx_power_alert_w = LIMIT_W;
    unkeys = 0;
    tx_watch_since_ms = 0;
    tx_meter_state(&r, IN_TX, true);
}
void tearDown(void)
{
    TEST_ASSERT_EQUAL_INT(0, unkeys);
    TEST_ASSERT_FALSE(r.swr_protection_enabled);
}

static void poll_w(uint32_t w_x10)
{
    tx_meter_sample s = tx_meter_begin(&r);
    s.fwd_x10 = w_x10;
    s.flags |= TX_METER_WATTS_OK;
    tx_meter_publish(&r, s);
}

static void test_power_above_the_limit_alerts_and_stays_keyed(void)
{
    poll_w(LIMIT_W * 10);               /* at the limit: not above it */
    poll_w(LIMIT_W * 10);
    TEST_ASSERT_EQUAL_UINT(0, r.tx_alerts);
    poll_w(LIMIT_W * 10 + 1);           /* a lone reading */
    TEST_ASSERT_EQUAL_UINT(0, r.tx_alerts);
    poll_w(0);                          /* a meter that jumps still counts */
    poll_w(LIMIT_W * 10 + 1);
    TEST_ASSERT_EQUAL_UINT(TX_ALERT_POWER, r.tx_alerts);
    TEST_ASSERT_TRUE(r.send_ws_update);
    TEST_ASSERT_EQUAL(IN_TX, r.txrx_state);
}

static void test_no_limit_no_alert(void)
{
    r.tx_power_alert_w = 0;
    for (int i = 0; i < 5; i++)
        poll_w(UINT32_MAX);
    TEST_ASSERT_EQUAL_UINT(0, r.tx_alerts);
}

/* It stays to be seen after the over, and the next key-up clears it; so
 * does the count of high readings. */
static void test_alert_lasts_until_the_next_key_up(void)
{
    poll_w(500);
    poll_w(500);
    tx_meter_state(&r, IN_RX, true);
    TEST_ASSERT_EQUAL_UINT(TX_ALERT_POWER, r.tx_alerts);
    tx_meter_state(&r, IN_TX, true);
    TEST_ASSERT_EQUAL_UINT(0, r.tx_alerts);
    poll_w(500);
    TEST_ASSERT_EQUAL_UINT(0, r.tx_alerts);
    tx_meter_state(&r, IN_TX, true);    /* still the same over */
    poll_w(500);
    TEST_ASSERT_EQUAL_UINT(TX_ALERT_POWER, r.tx_alerts);
}

static void test_failed_readings_alert_and_stay_keyed(void)
{
    const uint8_t good[4] = { 100, 0, 0, 0 };
    r.bridge_compensation = 100;
    int64_t t = r.tx_meter_good_ms;
    radio_backend_tx_watchdog(&r, t);
    TEST_ASSERT_TRUE(sbitx_meter_finish(&r, tx_meter_begin(&r), good, 4));
    t = r.tx_meter_good_ms;
    radio_backend_tx_watchdog(&r, t + TX_ALERT_METER_MS - 1);
    TEST_ASSERT_EQUAL_UINT(0, r.tx_alerts);
    TEST_ASSERT_FALSE(sbitx_meter_finish(&r, tx_meter_begin(&r), good, -1));
    radio_backend_tx_watchdog(&r, t + TX_ALERT_METER_MS);
    TEST_ASSERT_EQUAL_UINT(TX_ALERT_METER, r.tx_alerts);
    TEST_ASSERT_EQUAL(IN_TX, r.txrx_state);
}

/* A poller that never reads alerts too; receive never does. */
static void test_no_readings_at_all(void)
{
    int64_t t = r.tx_meter_good_ms;
    radio_backend_tx_watchdog(&r, t);
    radio_backend_tx_watchdog(&r, t + TX_ALERT_METER_MS);
    TEST_ASSERT_EQUAL_UINT(TX_ALERT_METER, r.tx_alerts);
    r.tx_alerts = 0;
    r.txrx_state = IN_RX;
    radio_backend_tx_watchdog(&r, t + TX_ALERT_METER_MS * 9);
    TEST_ASSERT_EQUAL_UINT(0, r.tx_alerts);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_power_above_the_limit_alerts_and_stays_keyed);
    RUN_TEST(test_no_limit_no_alert);
    RUN_TEST(test_alert_lasts_until_the_next_key_up);
    RUN_TEST(test_failed_readings_alert_and_stay_keyed);
    RUN_TEST(test_no_readings_at_all);
    return UNITY_END();
}
