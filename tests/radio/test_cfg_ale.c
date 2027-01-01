/* ale:combine, the K values of the ALE combining receiver (cfg_parse_ale_combine),
 * and the 4G (WALE) settings. */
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

void setUp(void) {}
void tearDown(void) {}

static void test_default_list(void)
{
    uint8_t k[ALE_COMBINE_MAX];
    TEST_ASSERT_EQUAL_size_t(3, cfg_parse_ale_combine(ALE_COMBINE_DEFAULT, k, ALE_COMBINE_MAX));
    TEST_ASSERT_EQUAL_UINT8(4, k[0]);
    TEST_ASSERT_EQUAL_UINT8(8, k[1]);
    TEST_ASSERT_EQUAL_UINT8(16, k[2]);
}

static void test_bad_values_and_repeats_are_skipped(void)
{
    uint8_t k[ALE_COMBINE_MAX];
    TEST_ASSERT_EQUAL_size_t(2, cfg_parse_ale_combine("1, 4, x, 17, 4, 8", k, ALE_COMBINE_MAX));
    TEST_ASSERT_EQUAL_UINT8(4, k[0]);
    TEST_ASSERT_EQUAL_UINT8(8, k[1]);
}

static void test_at_most_max_values(void)
{
    uint8_t k[ALE_COMBINE_MAX];
    TEST_ASSERT_EQUAL_size_t(ALE_COMBINE_MAX, cfg_parse_ale_combine("2,3,4,5,6,7", k, ALE_COMBINE_MAX));
    TEST_ASSERT_EQUAL_UINT8(5, k[ALE_COMBINE_MAX - 1]);
}

static void test_empty_list(void)
{
    uint8_t k[ALE_COMBINE_MAX];
    TEST_ASSERT_EQUAL_size_t(0, cfg_parse_ale_combine("", k, ALE_COMBINE_MAX));
    TEST_ASSERT_EQUAL_size_t(0, cfg_parse_ale_combine(NULL, k, ALE_COMBINE_MAX));
}

#define SHIPPED_CONFIG "config/core.ini"

static radio s_r;

static void load(const char *path)
{
    memset(&s_r, 0, sizeof(s_r));
    pthread_mutex_init(&s_r.cfg_mutex, NULL);
    TEST_ASSERT_TRUE(init_config_radio(&s_r, path));
}

/* The shipped core.ini: 2G calls, Deep, the defaults. */
static void test_wale_shipped(void)
{
    load(SHIPPED_CONFIG);
    TEST_ASSERT_EQUAL_INT(0, s_r.sbitx_modem_clock_ppm);
    TEST_ASSERT_EQUAL_UINT32(0, s_r.tx_guard_watts);
    TEST_ASSERT_EQUAL_UINT8(ALE_GENERATION_2G, s_r.ale_generation);
    TEST_ASSERT_EQUAL_UINT8(ALE_WALE_DEEP, s_r.ale_wale_waveform);
    TEST_ASSERT_EQUAL_UINT32(ALE_WALE_RESPONSE_MS_DEFAULT, s_r.ale_wale_response_ms);
    TEST_ASSERT_EQUAL_UINT32(ALE_WALE_TUNE_MS_DEFAULT, s_r.ale_wale_tune_ms);
    TEST_ASSERT_EQUAL_STRING(ALE_WALE_ADDRESS_FILE_DEFAULT, s_r.ale_wale_address_file);
    close_config_radio(&s_r);
}

/* Set, and out of range (the default instead). */
static void test_wale_set_and_out_of_range(void)
{
    static const struct { const char *ini; uint8_t gen, wf; uint32_t resp, tune; } c[] = {
        { "[ale]\ngeneration = 4g\nwale_waveform = fast\nwale_response_ms = 6000\nwale_tune_ms = 0\n",
          ALE_GENERATION_4G, ALE_WALE_FAST, 6000, 0 },
        { "[ale]\ngeneration = 4g\nwale_waveform = auto\n",
          ALE_GENERATION_4G, ALE_WALE_AUTO, ALE_WALE_RESPONSE_MS_DEFAULT, ALE_WALE_TUNE_MS_DEFAULT },
        { "[ale]\ngeneration = 3g\nwale_waveform = slow\nwale_response_ms = 10\nwale_tune_ms = -1\n",
          ALE_GENERATION_2G, ALE_WALE_DEEP, ALE_WALE_RESPONSE_MS_DEFAULT, ALE_WALE_TUNE_MS_DEFAULT },
        { "[ale]\nwale_response_ms = 99999\nwale_tune_ms = 99999\n",
          ALE_GENERATION_2G, ALE_WALE_DEEP, ALE_WALE_RESPONSE_MS_DEFAULT, ALE_WALE_TUNE_MS_DEFAULT },
    };
    for (size_t k = 0; k < sizeof(c) / sizeof(c[0]); k++)
    {
        char path[] = "test_cfg_ale_XXXXXX";
        int fd = mkstemp(path);
        TEST_ASSERT_TRUE(fd >= 0);
        size_t n = strlen(c[k].ini);
        TEST_ASSERT_EQUAL_INT((int) n, (int) write(fd, c[k].ini, n));
        close(fd);
        load(path);
        unlink(path);
        TEST_ASSERT_EQUAL_UINT8(c[k].gen, s_r.ale_generation);
        TEST_ASSERT_EQUAL_UINT8(c[k].wf, s_r.ale_wale_waveform);
        TEST_ASSERT_EQUAL_UINT32(c[k].resp, s_r.ale_wale_response_ms);
        TEST_ASSERT_EQUAL_UINT32(c[k].tune, s_r.ale_wale_tune_ms);
        close_config_radio(&s_r);
    }
}

static void test_guard_config(void)
{
    static const char *values[] = { "10", "0", "10W", "-1", "4294967296", "0.5" };
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++)
    {
        char path[] = "test_cfg_guard_XXXXXX";
        int fd = mkstemp(path);
        TEST_ASSERT_TRUE(fd >= 0);
        TEST_ASSERT_TRUE(dprintf(fd, "[main]\ntx_guard_watts = %s\n", values[i]) > 0);
        close(fd);
        load(path);
        unlink(path);
        TEST_ASSERT_EQUAL_UINT32(i == 0 ? 10 : i == 1 ? 0 : UINT32_MAX, s_r.tx_guard_watts);
        TEST_ASSERT_EQUAL_INT(i >= 2, s_r.swr_protection_enabled);
        close_config_radio(&s_r);
    }
}

static void test_guard_swr_config(void)
{
    static const char *values[] = { "11", "100", "-1", "25foo", "0", "10", "101", "4294967321" };
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++)
    {
        char path[] = "test_cfg_guard_XXXXXX";
        int fd = mkstemp(path);
        TEST_ASSERT_TRUE(fd >= 0);
        TEST_ASSERT_TRUE(dprintf(fd, "[main]\ntx_guard_watts = 10\nreflected_threshold = %s\n", values[i]) > 0);
        close(fd);
        load(path);
        unlink(path);
        TEST_ASSERT_EQUAL_UINT32(i == 0 ? 11 : i == 1 ? 100 : 0, s_r.reflected_threshold);
        TEST_ASSERT_EQUAL_INT(i >= 2, s_r.swr_protection_enabled);
        close_config_radio(&s_r);
    }
}

static void test_modem_clock_limits(void)
{
    const int ppm[] = {-1001, -1000, -435, 300, 1000, 1001};
    for (size_t j = 0; j < sizeof(ppm) / sizeof(ppm[0]); ++j)
    {
        char path[] = "test_cfg_clock_XXXXXX";
        int fd = mkstemp(path);
        TEST_ASSERT_TRUE(fd >= 0);
        dprintf(fd, "[main]\nsbitx_modem_clock_ppm = %d\n", ppm[j]);
        close(fd);
        load(path);
        unlink(path);
        TEST_ASSERT_EQUAL_INT(abs(ppm[j]) > 1000 ? 0 : ppm[j], s_r.sbitx_modem_clock_ppm);
        close_config_radio(&s_r);
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_default_list);
    RUN_TEST(test_bad_values_and_repeats_are_skipped);
    RUN_TEST(test_at_most_max_values);
    RUN_TEST(test_empty_list);
    RUN_TEST(test_wale_shipped);
    RUN_TEST(test_guard_config);
    RUN_TEST(test_guard_swr_config);
    RUN_TEST(test_wale_set_and_out_of_range);
    RUN_TEST(test_modem_clock_limits);
    return UNITY_END();
}
