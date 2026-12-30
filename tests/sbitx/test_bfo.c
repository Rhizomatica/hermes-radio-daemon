/* A live BFO change must keep the RF dial where the operator left it.
 * Exercise the real setters with no hardware or configuration files.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "unity.h"
#include <stdlib.h>
#include <string.h>
#include "cfg_utils.h"
#include "sbitx_si5351.h"

static radio device;
static uint32_t clocks[3], saved;
static unsigned writes;

void si5351bx_setfreq(uint8_t clk, uint32_t hz)
{
    TEST_ASSERT_TRUE(clk == 1 || clk == 2);
    TEST_ASSERT_NOT_EQUAL(0, hz);
    clocks[clk] = hz;
    writes++;
}

int cfg_set(radio *radio_h, dictionary *ini, const char *entry, const char *value)
{
    (void)ini;
    TEST_ASSERT_EQUAL_PTR(&device, radio_h);
    TEST_ASSERT_EQUAL_STRING("main:bfo", entry);
    saved = strtoul(value, NULL, 10);
    return 0;
}

void setUp(void)
{
    memset(&device, 0, sizeof(device));
    device.profile_active_idx = 1;
    device.profiles[0].freq = 7050000;
    device.profiles[1].freq = 6978000;
    device.profiles[1].operating_mode = OPERATING_MODE_FULL_LOOPBACK;
    device.bfo_frequency = sbitx_default_bfo(&device);
    clocks[1] = device.bfo_frequency;
    sbitx_program_dial(&device);
    writes = 0;
    saved = UINT32_MAX;
}

void tearDown(void) {}

static void test_active_dial_tracks_bfo(void)
{
    sbitx_set_bfo(&device, 40035500);
    TEST_ASSERT_EQUAL_UINT32(40035500, clocks[1]);
    TEST_ASSERT_EQUAL_UINT32(6978000, clocks[2] - clocks[1] + 24000);
    TEST_ASSERT_EQUAL_UINT32(40035500, saved);
    TEST_ASSERT_TRUE(device.cfg_radio_dirty);
    TEST_ASSERT_EQUAL_UINT32(7050000, device.profiles[0].freq);
}

static void test_controls_only_keeps_15_khz_offset(void)
{
    device.profiles[1].operating_mode = OPERATING_MODE_CONTROLS_ONLY;
    sbitx_program_dial(&device);
    sbitx_set_bfo(&device, 40034300);
    TEST_ASSERT_EQUAL_UINT32(6978000, clocks[2] - clocks[1] + 15000);
}

static void test_zero_uses_board_default_immediately(void)
{
    device.hw_profile = HW_PROFILE_ZBITX;
    sbitx_set_bfo(&device, 40049500);
    sbitx_set_bfo(&device, 0);
    TEST_ASSERT_EQUAL_UINT32(0, saved);
    TEST_ASSERT_EQUAL_UINT32(ZBITX_BFO_FREQUENCY, device.bfo_frequency);
    TEST_ASSERT_EQUAL_UINT32(ZBITX_BFO_FREQUENCY, clocks[1]);
    TEST_ASSERT_EQUAL_UINT32(6978000, clocks[2] - clocks[1] + 24000);
}

static void test_same_bfo_leaves_clocks_alone(void)
{
    sbitx_set_bfo(&device, SBITX_BFO_FREQUENCY);
    TEST_ASSERT_EQUAL(0, writes);
    TEST_ASSERT_FALSE(device.cfg_radio_dirty);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_active_dial_tracks_bfo);
    RUN_TEST(test_controls_only_keeps_15_khz_offset);
    RUN_TEST(test_zero_uses_board_default_immediately);
    RUN_TEST(test_same_bfo_leaves_clocks_alone);
    return UNITY_END();
}
