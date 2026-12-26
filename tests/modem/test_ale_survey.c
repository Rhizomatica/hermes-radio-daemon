/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ale_survey.h"
#include "scan_meter.h"
#include "unity.h"
#include <complex.h>
#include <fftw3.h>

void setUp(void) {}
void tearDown(void) {}

static void test_late_cat_read_does_not_cross_retune(void)
{
    scan_meter m = 0;
    float db = 0;
    scan_meter_arm(&m, 1);
    uint64_t ticket = atomic_load(&m);
    TEST_ASSERT_FALSE(scan_meter_close(&m, &db));
    scan_meter_arm(&m, 2);
    scan_meter_publish(&m, ticket, -15);
    TEST_ASSERT_FALSE(scan_meter_close(&m, &db));
    scan_meter_arm(&m, 3);
    scan_meter_publish(&m, atomic_load(&m), -200);
    TEST_ASSERT_FALSE(scan_meter_close(&m, &db));
    scan_meter_arm(&m, 4);
    scan_meter_publish(&m, atomic_load(&m), 0);
    TEST_ASSERT_TRUE(scan_meter_close(&m, &db));
    TEST_ASSERT_EQUAL_FLOAT(0, db);
}

static void test_ssb_rms_and_mute(void)
{
    scan_meter m = 0;
    float db = 0;
    enum { N = 2048, IF = 512, AUDIO = 32 };
    static fftw_complex input[N], bins[N], output[N];
    static float block[N/2];
    scan_meter_ssb(&m, block, N/2);
    TEST_ASSERT_FALSE(scan_meter_close(&m, &db));
    scan_meter_arm(&m, 1);
    scan_meter_ssb(&m, block, N/2);
    TEST_ASSERT_FALSE(scan_meter_close(&m, &db));
    /* sbitx_dsp.c steps 3 to 9, with unity gain at the passband centre.
     * A 24 kHz IF and a 1.5 kHz tone land on exact bins at 96 kHz. */
    fftw_plan fwd = fftw_plan_dft_1d(N, input, bins, FFTW_FORWARD, FFTW_ESTIMATE);
    fftw_plan rev = fftw_plan_dft_1d(N, bins, output, FFTW_BACKWARD, FFTW_ESTIMATE);
    for (int side = -1; side <= 1; side += 2)
    {
        for (int i = 0; i < N; ++i)
            input[i] = sin(2 * M_PI * (IF + side * AUDIO) * i / N);
        fftw_execute(fwd);
        fftw_complex tone = bins[IF + side * AUDIO];
        for (int i = 0; i < N; ++i)
            bins[i] = 0;
        bins[(N + side * AUDIO) % N] = tone;
        fftw_execute(rev);
        for (int i = 0; i < N/2; ++i)
            block[i] = (float)cimag(output[i + N/2]);
        scan_meter_arm(&m, 3 + side);
        scan_meter_ssb(&m, block, N/2);
        TEST_ASSERT_TRUE(scan_meter_close(&m, &db));
        TEST_ASSERT_FLOAT_WITHIN(0.01f, -3.01f, db);
    }
    fftw_destroy_plan(fwd);
    fftw_destroy_plan(rev);
}

static void test_floor_excludes_decodes_and_expires_independently(void)
{
    ale_survey s = {0};
    ale_survey_record(&s, 1000, false, false, true, -60);
    ale_survey_record(&s, 2000, false, true, true, -40);
    ale_survey_record(&s, 3000, true, false, true, 10);
    ale_survey_record(&s, 4000, false, false, false, 0);
    wale_survey q = ale_survey_read(&s, 4100, 1);
    TEST_ASSERT_EQUAL_FLOAT(-50, q.noise_db);
    TEST_ASSERT_EQUAL_UINT64(2000, q.noise_ms);
    TEST_ASSERT_EQUAL_UINT64(4000, q.observed_ms);
    TEST_ASSERT_EQUAL_UINT(4, q.dwells);
    TEST_ASSERT_EQUAL_UINT(50, q.occupancy_pct);
    q = ale_survey_read(&s, 62000, 1);
    TEST_ASSERT_EQUAL_UINT64(0, q.noise_ms);
    TEST_ASSERT_EQUAL_UINT(2, q.dwells);
    TEST_ASSERT_EQUAL_UINT(0, ale_survey_read(&s, 64000, 1).dwells);
    TEST_ASSERT_EQUAL_UINT(0, ale_survey_read(&s, 999, 1).dwells);
}

static void test_rolling_window(void)
{
    ale_survey s = {0};
    ale_survey_record(&s, 1, true, false, false, 0);
    for (unsigned i = 1; i <= ALE_SURVEY_DWELLS; ++i)
        ale_survey_record(&s, i + 1, false, false, true, -60);
    wale_survey q = ale_survey_read(&s, 5000, 30);
    TEST_ASSERT_EQUAL_UINT(ALE_SURVEY_DWELLS, q.dwells);
    TEST_ASSERT_EQUAL_UINT(0, q.occupancy_pct);
    TEST_ASSERT_EQUAL_FLOAT(-60, q.noise_db);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_late_cat_read_does_not_cross_retune);
    RUN_TEST(test_ssb_rms_and_mute);
    RUN_TEST(test_floor_excludes_decodes_and_expires_independently);
    RUN_TEST(test_rolling_window);
    return UNITY_END();
}
