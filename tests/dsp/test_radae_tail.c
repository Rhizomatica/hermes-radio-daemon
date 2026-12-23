/* A normal modem release must finish even when no more speech arrives.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <unistd.h>
#include "sbitx_radae.h"
#include "unity.h"

static radio rig;
static radae_context ctx;

void setUp(void) { TEST_ASSERT_TRUE(radae_init(&ctx, &rig)); }
void tearDown(void) { radae_shutdown(&ctx); }

static void test_finish_drains_speech_and_one_end_frame(void)
{
    /* A 40 ms frame plus a partial one, then six 20 ms EOO symbols. */
    float speech[720] = {0};
    float iq[256];
    for (int over = 0; over < 3; over++) {
        TEST_ASSERT_TRUE(radae_tx_start(&ctx));
        TEST_ASSERT_EQUAL_INT(720, radae_tx_write_speech(&ctx, speech, 720));
        TEST_ASSERT_TRUE(radae_tx_finish(&ctx));
        TEST_ASSERT_EQUAL_INT(0, radae_tx_write_speech(&ctx, speech, 1));
        int got = 0;
        for (int i = 0; i < 2000 && !radae_tx_drained(&ctx); i++) {
            got += radae_tx_read_modem_iq(&ctx, iq, 128);
            usleep(1000);
        }
        TEST_ASSERT_TRUE(radae_tx_drained(&ctx));
        TEST_ASSERT_EQUAL_INT(2 * 320 + 960, got);
        radae_tx_stop(&ctx);
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_finish_drains_speech_and_one_end_frame);
    return UNITY_END();
}
