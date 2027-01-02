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
    TEST_ASSERT_FALSE(s_r.sbitx_clock_shared);
    TEST_ASSERT_EQUAL_INT(0, s_r.sbitx_modem_clock_ppm);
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

/* main:tx_power_alert: none as shipped, out of range is none, and a change
 * goes to the configuration to be saved. */
static void test_tx_power_alert(void)
{
    load(SHIPPED_CONFIG);
    TEST_ASSERT_EQUAL_UINT32(0, s_r.tx_power_alert_w);
    radio_backend_set_tx_power_alert(&s_r, 10);
    TEST_ASSERT_EQUAL_UINT32(10, s_r.tx_power_alert_w);
    TEST_ASSERT_EQUAL_STRING("10", iniparser_getstring(s_r.cfg_radio, "main:tx_power_alert", ""));
    TEST_ASSERT_TRUE(s_r.cfg_radio_dirty);
    s_r.cfg_radio_dirty = false;        /* nothing to write on close */
    close_config_radio(&s_r);

    const int w[] = { -1, 10, TX_ALERT_POWER_MAX_W, TX_ALERT_POWER_MAX_W + 1 };
    for (size_t j = 0; j < sizeof(w) / sizeof(w[0]); ++j)
    {
        char path[] = "test_cfg_alert_XXXXXX";
        int fd = mkstemp(path);
        TEST_ASSERT_TRUE(fd >= 0);
        dprintf(fd, "[main]\ntx_power_alert = %d\n", w[j]);
        close(fd);
        load(path);
        unlink(path);
        TEST_ASSERT_EQUAL_UINT32(w[j] < 0 || w[j] > TX_ALERT_POWER_MAX_W ? 0 : w[j], s_r.tx_power_alert_w);
        close_config_radio(&s_r);
    }
}

static void test_shared_codec_clock(void)
{
    static const struct {
        const char *backend, *value;
        bool shared;
        int ppm;
    } cases[] = {
        { "hfsignals", NULL, false, 0 },
        { "hfsignals", "+300", true, 300 },
        { "hfsignals", "0", true, 0 },
        { "sbitx", "-435", true, -435 },
        { "hfsignals", "-1000", true, -1000 },
        { "hfsignals", "1000", true, 1000 },
        { "hfsignals", "1001", false, 0 },
        { "hfsignals", "300ppm", false, 0 },
        { "hfsignals", "4294967296", false, 0 },
        { "hamlib", "300", false, 0 },
    };
    for (size_t j = 0; j < sizeof(cases) / sizeof(cases[0]); ++j)
    {
        char path[] = "test_cfg_shared_clock_XXXXXX";
        int fd = mkstemp(path);
        TEST_ASSERT_TRUE(fd >= 0);
        TEST_ASSERT_TRUE(dprintf(fd, "[main]\nradio_backend = %s\n"
                                 "sbitx_modem_clock_ppm = 45\ndstar_clock_ppm = 290\n"
                                 "dstar_clock_auto = 1\n", cases[j].backend) > 0);
        if (cases[j].value)
            TEST_ASSERT_TRUE(dprintf(fd, "sbitx_clock_ppm = %s\n", cases[j].value) > 0);
        close(fd);
        load(path);
        unlink(path);
        TEST_ASSERT_EQUAL_INT(cases[j].shared, s_r.sbitx_clock_shared);
        TEST_ASSERT_EQUAL_INT(cases[j].shared ? cases[j].ppm : 45, s_r.sbitx_modem_clock_ppm);
        TEST_ASSERT_EQUAL_INT(cases[j].shared ? cases[j].ppm : 290, s_r.dstar_clock_ppm);
        TEST_ASSERT_TRUE(s_r.dstar_clock_auto);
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
    RUN_TEST(test_wale_set_and_out_of_range);
    RUN_TEST(test_modem_clock_limits);
    RUN_TEST(test_tx_power_alert);
    RUN_TEST(test_shared_codec_clock);
    return UNITY_END();
}
