/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "unity.h"
#include "ssb_response.h"

void setUp(void) {}
void tearDown(void) {}

static void test_edges_and_centres(void)
{
    /* Work in FFT bins. Each two-bin shoulder has its half point one
     * bin from the edge and joins the plateau at unity. */
    const double want[] = {0, 0, .5, 1, 1, 1, .5, 0, 0};
    for (int i = 0; i < 9; i++)
        TEST_ASSERT_DOUBLE_WITHIN(1e-12, want[i], ssb_response(1 + i, 2, 8, 2));
}

static void test_sidebands_mirror(void)
{
    const double edges[][2] = {{100,3000}, {0,3500}, {0,3100}, {500,600}};
    for (int i = 0; i < 4; i++)
    {
        double low = edges[i][0], high = edges[i][1];
        for (int hz = -100; hz < 4000; hz++)
        {
            double usb = ssb_response(hz, low, high, 93.75);
            double lsb = ssb_response(-hz, -high, -low, 93.75);
            TEST_ASSERT_DOUBLE_WITHIN(1e-12, usb, lsb);
            TEST_ASSERT_DOUBLE_WITHIN(1e-12, usb, ssb_response(low + high - hz, low, high, 93.75));
            TEST_ASSERT_TRUE(usb >= 0 && usb <= 1);
            if (hz <= low || hz >= high)
                TEST_ASSERT_EQUAL_DOUBLE(0, usb);
        }
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_edges_and_centres);
    RUN_TEST(test_sidebands_mirror);
    return UNITY_END();
}
