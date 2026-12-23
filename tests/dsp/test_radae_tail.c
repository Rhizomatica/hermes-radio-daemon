/* A normal modem release must finish even when no more speech arrives.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <math.h>
#include <stdio.h>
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

/* The receiver takes about half a second to be sure of the carriers. What it
 * decodes meanwhile is played late, not lost: the first words are heard. */
#define IN      160                 /* 20 ms of the modem's 8 kHz */
#define VOICED  0.01f               /* RMS of a 10 ms frame with speech in it */
static void test_first_words_are_played(void)
{
    enum { SPEECH_S = 3, SPEECH = SPEECH_S * RADAE_SPEECH_RATE, FRAME = RADAE_SPEECH_RATE / 100 };
    static float speech[SPEECH], iq[2 * (SPEECH_S + 2) * RADAE_MODEM_RATE], out[2 * SPEECH];
    float y1 = 0, y2 = 0;
    for (int i = 0; i < SPEECH; i++) {      /* a buzz, 120 Hz, one formant that moves */
        const float w = 2 * (float) M_PI * (700 + 300 * sinf(i * 9.0f / RADAE_SPEECH_RATE)) / RADAE_SPEECH_RATE;
        const float y = (i % 133 ? 0 : 1) + 1.96f * cosf(w) * y1 - 0.9604f * y2;
        y2 = y1;
        y1 = y;
        speech[i] = 0.05f * y;
    }
    int n_iq = RADAE_MODEM_RATE / 10, sent = 0, n_out = 0, voiced = 0;
    TEST_ASSERT_TRUE(radae_tx_start(&ctx));
    for (int i = 0; i < 20000 && !(sent == SPEECH && radae_tx_drained(&ctx)); i++) {
        if (sent < SPEECH)
            sent += radae_tx_write_speech(&ctx, speech + sent, SPEECH - sent < FRAME ? SPEECH - sent : FRAME);
        if (sent == SPEECH)
            radae_tx_finish(&ctx);
        n_iq += radae_tx_read_modem_iq(&ctx, iq + 2 * n_iq, IN);
        usleep(500);
    }
    radae_tx_stop(&ctx);
    TEST_ASSERT_GREATER_THAN(SPEECH_S * RADAE_MODEM_RATE, n_iq);
    TEST_ASSERT_TRUE(radae_rx_start(&ctx));
    for (int at = 0; at + IN <= (SPEECH_S + 2) * RADAE_MODEM_RATE; at += IN) {
        radae_rx_write_modem_iq(&ctx, iq + 2 * at, IN);
        usleep(4000);
        n_out += radae_rx_read_speech(&ctx, out + n_out, 2 * SPEECH - n_out);
    }
    usleep(200000);
    n_out += radae_rx_read_speech(&ctx, out + n_out, 2 * SPEECH - n_out);
    radae_rx_stop(&ctx);
    for (int i = 0; i + FRAME <= n_out; i += FRAME) {
        float p = 0;
        for (int k = 0; k < FRAME; k++)
            p += out[i + k] * out[i + k];
        voiced += sqrtf(p / FRAME) > VOICED;
    }
    char what[64];
    snprintf(what, sizeof what, "%d ms of speech heard of %d", voiced * 10, SPEECH_S * 1000);
    TEST_MESSAGE(what);
    TEST_ASSERT_GREATER_THAN_MESSAGE(SPEECH_S * 100 - 40, voiced, what);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_finish_drains_speech_and_one_end_frame);
    RUN_TEST(test_first_words_are_played);
    return UNITY_END();
}
