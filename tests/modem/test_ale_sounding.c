/* test_ale_sounding - modem/ale_sounding.c: other stations' soundings put
 * together from the words heard: a short and a long address, TIS and TWAS,
 * a conclusion after TO (a call) left out, a repeat reported once, the
 * end of the stream completing one, and fill words. */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "ale_sounding.h"
#include "unity.h"

#define W ALE_SOUNDING_WORD_SAMPLES
#define START (W * 100)            /* a stream position well into a run */

static ale_sounding_rx rx;
static ale_sounding got;
static uint64_t at;                /* the end of the last word fed */

void setUp(void)
{
    ale_sounding_reset(&rx);
    memset(&got, 0, sizeof(got));
    at = START;
}
void tearDown(void) {}

/* One word, a word period after the last. */
static bool word(uint8_t preamble, const char *text3, uint8_t votes)
{
    at += W;
    return ale_sounding_word(&rx, preamble, text3, votes, at, &got);
}

static bool quiet(void)
{
    return ale_sounding_flush(&rx, at + 2 * W, &got);
}

static void test_short_address_twas(void)
{
    TEST_ASSERT_FALSE(word(ALE_PREAMBLE_TWAS, "SAM", 48));
    TEST_ASSERT_FALSE(ale_sounding_flush(&rx, at + W, &got));     /* not yet: the next word could follow */
    TEST_ASSERT_TRUE(quiet());
    TEST_ASSERT_EQUAL_STRING("SAM", got.addr);
    TEST_ASSERT_EQUAL_UINT8(ALE_PREAMBLE_TWAS, got.preamble);
    TEST_ASSERT_EQUAL_UINT8(48, got.unanimous);
}

static void test_long_address_tis_with_fill(void)
{
    word(ALE_PREAMBLE_TIS, "B0A", 47);
    word(ALE_PREAMBLE_DATA, "H@@", 41);
    TEST_ASSERT_TRUE(quiet());
    TEST_ASSERT_EQUAL_STRING("B0AH", got.addr);
    TEST_ASSERT_EQUAL_UINT8(ALE_PREAMBLE_TIS, got.preamble);
    TEST_ASSERT_EQUAL_UINT8(41, got.unanimous);                    /* the weakest word */

    setUp();
    word(ALE_PREAMBLE_TWAS, "PU2", 48);
    word(ALE_PREAMBLE_DATA, "UIT", 48);
    word(ALE_PREAMBLE_REP, "X@@", 48);
    TEST_ASSERT_TRUE(quiet());
    TEST_ASSERT_EQUAL_STRING("PU2UITX", got.addr);
}

/* A call (TO ... TIS caller) or a link's end (TO ... TWAS self) is not a
 * sounding; a sounding after a quiet while is. */
static void test_conclusion_after_to_is_left_out(void)
{
    word(ALE_PREAMBLE_TO, "BOB", 48);
    word(ALE_PREAMBLE_TO, "BOB", 48);
    word(ALE_PREAMBLE_TIS, "SAM", 48);
    TEST_ASSERT_FALSE(quiet());
    word(ALE_PREAMBLE_TO, "SAM", 48);
    word(ALE_PREAMBLE_TWAS, "BOB", 48);
    TEST_ASSERT_FALSE(quiet());

    at += ALE_SOUNDING_AFTER_TO_SAMPLES;
    word(ALE_PREAMBLE_TWAS, "BOB", 48);
    TEST_ASSERT_TRUE(quiet());
    TEST_ASSERT_EQUAL_STRING("BOB", got.addr);
}

/* The bench's response (09:25:13-15): TO B0A, DATA H@@, its second copy
 * unseen, then TIS B0A, DATA A@@, three word periods after the last word
 * seen. It is the station called answering, not a sounding. */
static void test_response_after_unseen_to_copy(void)
{
    word(ALE_PREAMBLE_TO, "B0A", 48);
    word(ALE_PREAMBLE_DATA, "H@@", 48);
    at += 2 * W;                                                   /* the second copy, not reported */
    TEST_ASSERT_FALSE(word(ALE_PREAMBLE_TIS, "B0A", 48));
    word(ALE_PREAMBLE_DATA, "A@@", 48);
    TEST_ASSERT_FALSE(quiet());
}

/* A redundant sounding repeats its word, and the same station soon after
 * is one sounding; a TIS after a TWAS, or another station, is a new one. */
static void test_repeats_are_one_sounding(void)
{
    for (int i = 0; i < 5; i++)
        TEST_ASSERT_FALSE(word(ALE_PREAMBLE_TWAS, "SAM", 48));
    TEST_ASSERT_TRUE(quiet());
    at += 4 * W;
    word(ALE_PREAMBLE_TWAS, "SAM", 48);
    TEST_ASSERT_FALSE(quiet());

    word(ALE_PREAMBLE_TIS, "SAM", 48);
    TEST_ASSERT_TRUE(quiet());
    TEST_ASSERT_EQUAL_UINT8(ALE_PREAMBLE_TIS, got.preamble);
    word(ALE_PREAMBLE_TWAS, "BOB", 48);
    TEST_ASSERT_TRUE(quiet());
    TEST_ASSERT_EQUAL_STRING("BOB", got.addr);

    at += ALE_SOUNDING_REPEAT_SAMPLES;
    word(ALE_PREAMBLE_TWAS, "BOB", 48);
    TEST_ASSERT_TRUE(quiet());                                     /* long enough after: again */
}

/* The next station's word completes the one before at once. */
static void test_next_word_completes(void)
{
    word(ALE_PREAMBLE_TWAS, "SAM", 48);
    TEST_ASSERT_TRUE(word(ALE_PREAMBLE_TIS, "BOB", 48));
    TEST_ASSERT_EQUAL_STRING("SAM", got.addr);
    TEST_ASSERT_TRUE(quiet());
    TEST_ASSERT_EQUAL_STRING("BOB", got.addr);
}

/* An extension word too late is not part of it; an address that is not a
 * station's is left out. */
static void test_late_words_and_bad_addresses(void)
{
    word(ALE_PREAMBLE_TIS, "SAM", 48);
    at += 2 * W;
    TEST_ASSERT_TRUE(word(ALE_PREAMBLE_DATA, "XYZ", 48));
    TEST_ASSERT_EQUAL_STRING("SAM", got.addr);

    word(ALE_PREAMBLE_TIS, "@@@", 48);
    TEST_ASSERT_FALSE(quiet());
    word(ALE_PREAMBLE_TIS, "A?B", 48);
    TEST_ASSERT_FALSE(quiet());
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_short_address_twas);
    RUN_TEST(test_long_address_tis_with_fill);
    RUN_TEST(test_conclusion_after_to_is_left_out);
    RUN_TEST(test_response_after_unseen_to_copy);
    RUN_TEST(test_repeats_are_one_sounding);
    RUN_TEST(test_next_word_completes);
    RUN_TEST(test_late_words_and_bad_addresses);
    return UNITY_END();
}
