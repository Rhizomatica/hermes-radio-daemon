/* A button unkey runs on the bridge poller itself. Simulate the DSP and
 * the codec, but exercise the actual bridge conversion and TX guard.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "unity.h"
#include "sbitx/sbitx_meter.h"
#include "sbitx/sbitx_tx_drain.h"

static radio rig;
static uint64_t now;
static unsigned polls, queued;
static bool urgent;
static int bytes;
static uint16_t forward;

int __wrap_clock_gettime(clockid_t id, struct timespec *t)
{
    (void)id;
    t->tv_sec = now / 1000000;
    t->tv_nsec = (now % 1000000) * 1000;
    return 0;
}

int __wrap_usleep(useconds_t us)
{
    now += us;
    tx_guard_cut(&rig, now);  /* independent watchdog */
    return 0;
}

void setUp(void)
{
    memset(&rig, 0, sizeof rig);
    now = 1000000;
    polls = queued = 0;
    urgent = false;
    bytes = 4;
    forward = 80;
    rig.bridge_compensation = 40;
    rig.tx_guard_watts = 10;
    rig.reflected_threshold = 20;
    tx_meter_state(&rig, IN_TX, true);
}

void tearDown(void) {}

static bool poll_bridge(radio *r)
{
    uint16_t pair[2] = { forward, 2 };
    polls++;
    return sbitx_meter_finish(r, tx_meter_begin(r), (const uint8_t *)pair, bytes);
}

static unsigned wait_fifo(unsigned limit)
{
    unsigned ms = queued < limit ? queued : limit;
    queued -= ms;
    usleep(ms * 1000);
    return ms;
}

static void button_release(unsigned limit, unsigned pending)
{
    queued = pending;
    TEST_ASSERT_EQUAL_UINT(pending, sbitx_tx_drain(&rig, limit, wait_fifo, poll_bridge, &urgent));
    TEST_ASSERT_EQUAL_UINT(300, sbitx_tx_drain(&rig, 300, NULL, poll_bridge, &urgent));
    TEST_ASSERT_FALSE(urgent);
    TEST_ASSERT_NULL(rig.tx_guard_fault);
    TEST_ASSERT_TRUE(polls >= (pending + 300) / 30 - 2);
    tx_meter_state(&rig, IN_RX, true);
    TEST_ASSERT_FALSE(rig.swr_protection_enabled);
}

static void test_button_rade(void) { button_release(500, 425); }
static void test_button_dstar(void) { button_release(1000, 1000); }

static void test_short_read_aborts_codec_tail(void)
{
    bytes = 3;
    TEST_ASSERT_EQUAL_UINT(30, sbitx_tx_drain(&rig, 300, NULL, poll_bridge, &urgent));
    TEST_ASSERT_TRUE(urgent);
    TEST_ASSERT_EQUAL_STRING("invalid or stale TX telemetry", rig.tx_guard_fault);
}

static void test_two_high_polls_abort_end_frame(void)
{
    queued = 500;
    forward = 220;
    TEST_ASSERT_EQUAL_UINT(60, sbitx_tx_drain(&rig, 500, wait_fifo, poll_bridge, &urgent));
    TEST_ASSERT_EQUAL_UINT(2, polls);
    TEST_ASSERT_TRUE(urgent);
    TEST_ASSERT_EQUAL_STRING("forward power", rig.tx_guard_fault);
}

static void test_api_unkey_does_not_replace_stalled_poller(void)
{
    queued = 500;
    TEST_ASSERT_EQUAL_UINT(300, sbitx_tx_drain(&rig, 500, wait_fifo, NULL, &urgent));
    TEST_ASSERT_TRUE(urgent);
    TEST_ASSERT_EQUAL_STRING("missing TX telemetry", rig.tx_guard_fault);
}

static void test_guard_disabled(void)
{
    rig.tx_guard_watts = 0;
    queued = 500;
    TEST_ASSERT_EQUAL_UINT(500, sbitx_tx_drain(&rig, 500, wait_fifo, poll_bridge, &urgent));
    TEST_ASSERT_EQUAL_UINT(0, polls);
    TEST_ASSERT_FALSE(urgent);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_button_rade);
    RUN_TEST(test_button_dstar);
    RUN_TEST(test_short_read_aborts_codec_tail);
    RUN_TEST(test_two_high_polls_abort_end_frame);
    RUN_TEST(test_api_unkey_does_not_replace_stalled_poller);
    RUN_TEST(test_guard_disabled);
    return UNITY_END();
}
