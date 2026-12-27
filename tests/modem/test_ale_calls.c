/* Exercise the worker's call records without starting audio or a radio.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "modem/ale_link.c"
#include "unity.h"

static unsigned tunes, resets;
bool radio_backend_retune(radio *r, uint32_t hz, uint16_t mode)
{
    tunes++;
    r->profiles[r->profile_active_idx].freq = hz;
    r->profiles[r->profile_active_idx].mode = mode;
    return true;
}

double wale_resampler_delay(const wale_resampler *r) { (void) r; return 0; }
void wale_rx_retune(wale_rx *rx, uint64_t from) { (void) rx; (void) from; resets++; }

void setUp(void)
{
    s_call = (station_call) {0};
    s_history_count = s_ev_seq = 0;
}
void tearDown(void) {}

static void request(bool ringing)
{
    wale_event ev = { .kind = WALE_EV_CALL, .ringing = ringing, .traffic = WALE_TRAFFIC_VOICE };
    ale_link_event_rec r = { .generation = ALE_GENERATION_4G, .peer = "BOB", .hz = 7100000 };
    record_wale_call(&ev, &r);
}

static void test_single_channel_scan_keeps_receiver_timing(void)
{
    static radio rig;
    s_radio = &rig;
    s_wrx = (wale_rx *) &rig; /* opaque to the retune spy */
    s_mode = ALE_START_SCAN;
    s_wchan_n = 1;
    s_wchan[0].hz = 6978000;
    s_wchan[0].mode = ALE_MODE_LSB;
    tunes = resets = 0;
    TEST_ASSERT_TRUE(op_retune(6978000, ALE_MODE_LSB, NULL));
    s_dwell.ready_ms = 0;
    observe_dwell();
    TEST_ASSERT_TRUE(s_dwell.armed);
    TEST_ASSERT_TRUE(op_retune(6978000, ALE_MODE_LSB, NULL));
    TEST_ASSERT_EQUAL_UINT(1, tunes);
    TEST_ASSERT_EQUAL_UINT(1, resets);
    observe_dwell();
    TEST_ASSERT_TRUE(s_dwell.armed);
    TEST_ASSERT_TRUE(op_retune(6978000, ALE_MODE_USB, NULL));
    TEST_ASSERT_EQUAL_UINT(2, tunes);
    TEST_ASSERT_EQUAL_UINT(2, resets);
    end_dwell(false);
    s_wrx = NULL;
    s_radio = NULL;
}

static void test_event_sequence_across_wrap(void)
{
    ale_link_event_rec r[2];
    uint64_t last;
    for (unsigned i = 1; i <= ALE_LINK_EVENTS_MAX + 2; i++)
        push_event(&(ale_link_event_rec) { .kind = ALE_EV_STATE, .hz = i });
    TEST_ASSERT_EQUAL_size_t(2, ale_link_events_since(0, r, 2, &last));
    TEST_ASSERT_EQUAL_UINT64(ALE_LINK_EVENTS_MAX + 2, last);
    TEST_ASSERT_EQUAL_UINT64(3, r[0].seq);
    TEST_ASSERT_EQUAL_UINT(3, r[0].hz);
    TEST_ASSERT_EQUAL_UINT64(4, r[1].seq);
    TEST_ASSERT_EQUAL_size_t(1, ale_link_events_since(last - 1, r, 2, NULL));
    TEST_ASSERT_EQUAL_UINT64(last, r[0].seq);
    TEST_ASSERT_EQUAL_UINT(last, r[0].hz);
    TEST_ASSERT_EQUAL_size_t(0, ale_link_events_since(last, r, 2, NULL));
}

static void test_declined_wale_does_not_close_ringing_2g(void)
{
    start_call("SAM", ALE_GENERATION_2G, true, ALE_HANDOFF_NONE, false);
    uint64_t id = s_call.id;
    request(false);
    TEST_ASSERT_EQUAL_UINT64(id, s_call.id);
    TEST_ASSERT_EQUAL_STRING("SAM", s_call.peer);
    TEST_ASSERT_EQUAL_UINT64(0, s_history_count);
    ale_link_event_rec r;
    TEST_ASSERT_EQUAL_size_t(1, ale_link_events_since(0, &r, 1, NULL));
    TEST_ASSERT_EQUAL_STRING("BOB", r.peer);
    TEST_ASSERT_EQUAL_UINT64(0, r.call_id);
}

static void test_declined_wale_alone_records_busy(void)
{
    request(false);
    station_call c;
    TEST_ASSERT_EQUAL_size_t(1, ale_link_history(&c, 1));
    TEST_ASSERT_EQUAL_STRING("busy", c.reason);
    TEST_ASSERT_EQUAL_UINT64(c.id, s_ev[0].call_id);
    TEST_ASSERT_EQUAL_UINT64(0, s_call.id);
    request(true);
    TEST_ASSERT_TRUE(s_call.id != 0);
    TEST_ASSERT_EQUAL_UINT64(s_call.id, s_ev[1].call_id);
}

static void test_sweep_keeps_contact_after_two_misses(void)
{
    start_call("BOB", ALE_GENERATION_4G, false, ALE_HANDOFF_NONE, false);
    s_call.lqa = true;
    s_call.linked_ms = 1234;
    s_call.wale_rx_valid = s_call.wale_peer_valid = true;
    record_wale_retry(&(wale_quality) { .hz = 7100000 }, 2);
    TEST_ASSERT_EQUAL_INT64(0, s_call.linked_ms);
    TEST_ASSERT_FALSE(s_call.wale_rx_valid);
    TEST_ASSERT_FALSE(s_call.wale_peer_valid);
    record_wale_retry(&(wale_quality) { .hz = 9100000 }, 3);
    finish_call("no response");
    station_call c;
    TEST_ASSERT_EQUAL_size_t(1, ale_link_history(&c, 1));
    TEST_ASSERT_EQUAL_INT64(1234, c.linked_ms);
    TEST_ASSERT_EQUAL_UINT(9100000, c.hz);
    TEST_ASSERT_EQUAL_UINT(3, c.wale_attempt);
    TEST_ASSERT_EQUAL_STRING("no response", c.reason);

    start_call("SAM", ALE_GENERATION_4G, false, ALE_HANDOFF_NONE, false);
    s_call.lqa = true;
    finish_call("no response");
    TEST_ASSERT_EQUAL_size_t(1, ale_link_history(&c, 1));
    TEST_ASSERT_EQUAL_INT64(0, c.linked_ms);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_event_sequence_across_wrap);
    RUN_TEST(test_single_channel_scan_keeps_receiver_timing);
    RUN_TEST(test_declined_wale_does_not_close_ringing_2g);
    RUN_TEST(test_declined_wale_alone_records_busy);
    RUN_TEST(test_sweep_keeps_contact_after_two_misses);
    return UNITY_END();
}
