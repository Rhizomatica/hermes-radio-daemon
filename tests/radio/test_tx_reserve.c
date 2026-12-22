/* media_tx_reserve: the reserve digital voice plays from on a rig. */
#include <stdint.h>
#include <stdio.h>
#include "unity.h"
#include "radio/radio_media.h"

void setUp(void) {}
void tearDown(void) {}

enum { RATE = 48000, MS = RATE / MEDIA_MS_PER_S, FRAMES = 10 * MS, BLOCK = 40 * MS,
       BLOCKS = 50, LATE = 25 * MS };

/* An encoder's 40 ms blocks, every third one late: an over plays with no hole,
 * and all of it does. */
static void test_late_blocks_leave_no_hole(void)
{
    media_tx_reserve s = { 0 };
    size_t queued = 0, played = 0, holes = 0;
    int in = 0;
    for (size_t t = 0; played < (size_t) BLOCKS * BLOCK; t += FRAMES)
    {
        TEST_ASSERT_TRUE_MESSAGE(t < (size_t) 2 * BLOCKS * BLOCK, "the over never ended");
        while (in < BLOCKS && (size_t) in * BLOCK + (in % 3 == 2 ? LATE : 0) <= t)
        {
            queued += BLOCK;
            in++;
        }
        size_t n = media_tx_reserve_take(&s, true, queued, FRAMES, RATE);
        queued -= n;
        played += n;
        holes += played && n < FRAMES;
    }
    TEST_ASSERT_EQUAL_size_t(0, holes);
}

/* After a hole the reserve is built again. */
static void test_rebuilt_after_a_hole(void)
{
    media_tx_reserve s = { 0 };
    TEST_ASSERT_EQUAL_size_t(0, media_tx_reserve_take(&s, true, BLOCK, FRAMES, RATE));
    TEST_ASSERT_EQUAL_size_t(FRAMES, media_tx_reserve_take(&s, true, 2 * BLOCK, FRAMES, RATE));
    TEST_ASSERT_EQUAL_size_t(0, media_tx_reserve_take(&s, true, 0, FRAMES, RATE));
    TEST_ASSERT_EQUAL_size_t(0, media_tx_reserve_take(&s, true, BLOCK, FRAMES, RATE));
    TEST_ASSERT_EQUAL_size_t(FRAMES, media_tx_reserve_take(&s, true, 2 * BLOCK, FRAMES, RATE));
}

/* An over shorter than the reserve plays all the same. */
static void test_short_over_plays(void)
{
    media_tx_reserve s = { 0 };
    size_t queued = BLOCK, t = 0;
    for (; queued && t < (size_t) RATE; t += FRAMES)
        queued -= media_tx_reserve_take(&s, true, queued, FRAMES, RATE);
    TEST_ASSERT_EQUAL_size_t(0, queued);
    TEST_ASSERT_TRUE(t <= (size_t) (MEDIA_TX_RESERVE_MAX_MS + 60) * MS);
}

/* Unkeyed: what is left goes at once, and the next over starts afresh. */
static void test_nothing_left_for_the_next_over(void)
{
    media_tx_reserve s = { .playing = true };
    TEST_ASSERT_EQUAL_size_t(FRAMES, media_tx_reserve_take(&s, false, BLOCK, FRAMES, RATE));
    TEST_ASSERT_EQUAL_size_t(5, media_tx_reserve_take(&s, false, 5, FRAMES, RATE));
    TEST_ASSERT_EQUAL_size_t(0, media_tx_reserve_take(&s, true, BLOCK, FRAMES, RATE));
}

/* Gaps are what falls between two sounds: not the start, not the unkeying. */
static void test_gaps_are_between_sounds(void)
{
    media_tx_gaps g = { 0 };
    const size_t got[] = { 0, 0, FRAMES, FRAMES, FRAMES / 2, FRAMES, 0, 0, FRAMES, 5, 0, 0 };
    for (size_t i = 0; i < sizeof(got) / sizeof(got[0]); i++)
        media_tx_gaps_add(&g, got[i], FRAMES);
    TEST_ASSERT_EQUAL_UINT(3, g.gaps);
    TEST_ASSERT_EQUAL_UINT(sizeof(got) / sizeof(got[0]), g.periods);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_late_blocks_leave_no_hole);
    RUN_TEST(test_rebuilt_after_a_hole);
    RUN_TEST(test_short_over_plays);
    RUN_TEST(test_nothing_left_for_the_next_over);
    RUN_TEST(test_gaps_are_between_sounds);
    return UNITY_END();
}
