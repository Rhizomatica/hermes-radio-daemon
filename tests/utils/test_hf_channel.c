/* hf_channel: the presets are found by name and carry MIL-STD-188-110D
 * Table XVI's channels; the delay is rounded to the nearest sample; a fading
 * path has unit mean power and a Doppler spread whose standard deviation is
 * half the fading bandwidth (Appendix E.5.4); a frozen preset does not
 * move; awgn passes the signal through and one path ignores the delayed
 * input.
 */
#include <math.h>
#include <stdlib.h>

#include "unity.h"
#include "hf_channel.h"

#define MODEM_FS        8000.0   /* RADE's modem rate */
#define DSTAR_FS        24000.0  /* the D-STAR modem's rate */
#define ODD_FS          44100.0  /* a rate where 0.5 ms is not whole samples (22.05) */
#define SLOW_FS         100.0    /* enough for the gains alone, which move at a few Hz */
#define POWER_RUN_S     2000.0   /* long against a 0.1 Hz fade */
#define POWER_TOL       0.1      /* of unit mean power */
#define SPREAD_DRAWS    20       /* channels drawn to measure the spread */
#define SPREAD_TOL      0.1      /* of the expected standard deviation */
#define FROZEN_AT_S     30.0     /* a time well into a run */
#define GAIN_TOL        1e-12

void setUp(void) { srand(1); }
void tearDown(void) {}

static void test_every_preset_is_found_by_name(void)
{
    for (int i = 0; i < hf_channel_n_presets; i++)
        TEST_ASSERT_EQUAL_PTR(&hf_channel_presets[i], hf_channel_find(hf_channel_presets[i].name));
    hf_channel c;
    TEST_ASSERT_NULL(hf_channel_find("ccir-poor"));
    TEST_ASSERT_EQUAL_INT(-1, hf_channel_init(&c, "ccir-poor", MODEM_FS));
}

static void check_preset(const char *name, double delay_ms, double fading_hz)
{
    const hf_channel_preset *p = hf_channel_find(name);
    TEST_ASSERT_NOT_NULL_MESSAGE(p, name);
    TEST_ASSERT_EQUAL_INT_MESSAGE(2, p->paths, name);
    TEST_ASSERT_EQUAL_DOUBLE_MESSAGE(delay_ms, p->delay_ms, name);
    TEST_ASSERT_EQUAL_DOUBLE_MESSAGE(fading_hz, p->fading_hz, name);
}

static void test_table_xvi_channels(void)
{
    check_preset("110d-2ms-0.5", 2.0, 0.5);
    check_preset("110d-2ms-1", 2.0, 1.0);
    check_preset("110d-2ms-5", 2.0, 5.0);
    check_preset("110d-5ms-1", 5.0, 1.0);
    check_preset("110d-5ms-5", 5.0, 5.0);
}

static void test_delay_in_samples(void)
{
    hf_channel c;
    TEST_ASSERT_EQUAL_INT(0, hf_channel_init(&c, "110d-5ms-5", MODEM_FS));
    TEST_ASSERT_EQUAL_INT(40, c.delay);
    TEST_ASSERT_EQUAL_INT(0, hf_channel_init(&c, "good", DSTAR_FS));
    TEST_ASSERT_EQUAL_INT(12, c.delay);
    TEST_ASSERT_EQUAL_INT(0, hf_channel_init(&c, "good", ODD_FS));
    TEST_ASSERT_EQUAL_INT(22, c.delay);
}

static void test_fading_path_has_unit_mean_power(void)
{
    hf_channel c;
    TEST_ASSERT_EQUAL_INT(0, hf_channel_init(&c, "mpg", SLOW_FS));
    double p = 0;
    const size_t n = (size_t) (POWER_RUN_S * SLOW_FS);
    for (size_t i = 0; i < n; i++) {
        double complex g = hf_fader_at(&c.fader[0], i / SLOW_FS);
        p += creal(g) * creal(g) + cimag(g) * cimag(g);
    }
    TEST_ASSERT_DOUBLE_WITHIN(POWER_TOL, 1.0, p / n);
}

static void test_doppler_sigma_is_half_the_fading_bandwidth(void)
{
    const hf_channel_preset *p = hf_channel_find("110d-5ms-5");
    double s2 = 0;
    int n = 0;
    for (int d = 0; d < SPREAD_DRAWS; d++) {
        hf_channel c;
        hf_channel_init(&c, p->name, MODEM_FS);
        for (int path = 0; path < 2; path++)
            for (int k = 0; k < HF_CHANNEL_SINUSOIDS; k++, n++)
                s2 += c.fader[path].f[k] * c.fader[path].f[k];
    }
    const double sigma = p->fading_hz / 2;
    TEST_ASSERT_DOUBLE_WITHIN(SPREAD_TOL * sigma, sigma, sqrt(s2 / n));
}

static void test_frozen_preset_does_not_move(void)
{
    hf_channel c;
    TEST_ASSERT_EQUAL_INT(0, hf_channel_init(&c, "static", MODEM_FS));
    double complex a = hf_channel_out(&c, 0, 1, 1);
    double complex b = hf_channel_out(&c, (size_t) (FROZEN_AT_S * MODEM_FS), 1, 1);
    TEST_ASSERT_DOUBLE_WITHIN(GAIN_TOL, creal(a), creal(b));
    TEST_ASSERT_DOUBLE_WITHIN(GAIN_TOL, cimag(a), cimag(b));
}

static void test_awgn_passes_and_one_path_ignores_the_delay(void)
{
    hf_channel c;
    TEST_ASSERT_EQUAL_INT(0, hf_channel_init(&c, "awgn", MODEM_FS));
    double complex y = hf_channel_out(&c, 123, 0.5 - 0.25 * I, 7);
    TEST_ASSERT_EQUAL_DOUBLE(0.5, creal(y));
    TEST_ASSERT_EQUAL_DOUBLE(-0.25, cimag(y));

    TEST_ASSERT_EQUAL_INT(0, hf_channel_init(&c, "flat", MODEM_FS));
    double complex with = hf_channel_out(&c, 123, 1, 0), without = hf_channel_out(&c, 123, 1, 7);
    TEST_ASSERT_DOUBLE_WITHIN(GAIN_TOL, creal(with), creal(without));
    TEST_ASSERT_DOUBLE_WITHIN(GAIN_TOL, cimag(with), cimag(without));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_every_preset_is_found_by_name);
    RUN_TEST(test_table_xvi_channels);
    RUN_TEST(test_delay_in_samples);
    RUN_TEST(test_fading_path_has_unit_mean_power);
    RUN_TEST(test_doppler_sigma_is_half_the_fading_bandwidth);
    RUN_TEST(test_frozen_preset_does_not_move);
    RUN_TEST(test_awgn_passes_and_one_path_ignores_the_delay);
    return UNITY_END();
}
