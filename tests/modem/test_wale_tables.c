/* test_wale_tables - the WALE tables typed from MIL-STD-188-141D Appendix G
 * (modem/wale_tables.c), checked against the rules they follow where they
 * have one: the Walsh sets are a Sylvester-Hadamard set, the preamble's
 * sets are its rows cut short, Fast WALE's probe is a Frank sequence,
 * Fast's preamble is the end of Deep's. The random-looking tables (TLC,
 * capture probe, the preamble scrambler) can only be checked for range;
 * they rest on the two readings (wale_tables.h). */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "unity.h"
#include "wale_tables.h"

void setUp(void) {}
void tearDown(void) {}

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

static int parity(unsigned x)
{
    return __builtin_popcount(x) & 1;
}

static void assert_symbols(const uint8_t *s, size_t n, const char *what)
{
    for (size_t i = 0; i < n; i++)
        TEST_ASSERT_TRUE_MESSAGE(s[i] < WALE_PSK_ORDER, what);
}

/* Every symbol is an 8PSK symbol number, every scrambler bit a bit. */
static void test_ranges(void)
{
    assert_symbols(wale_tlc, ARRAY_LEN(wale_tlc), "TLC");
    assert_symbols(wale_capture, ARRAY_LEN(wale_capture), "capture probe");
    assert_symbols(wale_preamble_scramble, ARRAY_LEN(wale_preamble_scramble), "nScramble");
    assert_symbols(wale_fast_probe, ARRAY_LEN(wale_fast_probe), "Fast probe");
    for (size_t i = 0; i < ARRAY_LEN(wale_deep_scrambler_init); i++)
        TEST_ASSERT_TRUE(wale_deep_scrambler_init[i] <= 1);
    for (size_t i = 0; i < ARRAY_LEN(wale_deep_preamble_fixed); i++)
        TEST_ASSERT_TRUE(wale_deep_preamble_fixed[i] <= 3);
    TEST_ASSERT_EQUAL(0, WALE_TLC_LEN % WALE_TLC_BLOCK);
}

/* Table G-IX: row q, chip j is 4 when q & j has odd parity, the Sylvester
 * Hadamard matrix in symbols 0 and 4; so the rows are orthogonal. */
static void test_deep_walsh_is_hadamard(void)
{
    for (unsigned q = 0; q < 16; q++)
        for (unsigned j = 0; j < WALE_DEEP_WALSH_LEN; j++)
            TEST_ASSERT_EQUAL_UINT8_MESSAGE(4 * parity(q & j), wale_deep_walsh[q][j], "Table G-IX");
}

/* Table G-VIII: normal set d is the first 4 chips of G-IX row d; the
 * exceptional set d the first 8 chips of row 4 + d. Both are orthogonal to
 * each other over their 32 chips. */
static void test_preamble_walsh(void)
{
    for (unsigned d = 0; d < 4; d++)
    {
        TEST_ASSERT_EQUAL_UINT8_ARRAY(wale_deep_walsh[d], wale_walsh_normal[d], WALE_NORMAL_LEN);
        TEST_ASSERT_EQUAL_UINT8_ARRAY(wale_deep_walsh[4 + d], wale_walsh_exceptional[d], WALE_EXCEPTIONAL_LEN);
    }
    /* 32 chips each: count the agreements of every pair of the 8 sets */
    for (unsigned a = 0; a < 8; a++)
        for (unsigned b = a + 1; b < 8; b++)
        {
            int agree = 0;
            for (unsigned j = 0; j < WALE_WALSH_CHIPS; j++)
            {
                uint8_t x = a < 4 ? wale_walsh_normal[a][j % WALE_NORMAL_LEN]
                                  : wale_walsh_exceptional[a - 4][j % WALE_EXCEPTIONAL_LEN];
                uint8_t y = b < 4 ? wale_walsh_normal[b][j % WALE_NORMAL_LEN]
                                  : wale_walsh_exceptional[b - 4][j % WALE_EXCEPTIONAL_LEN];
                agree += x == y;
            }
            TEST_ASSERT_EQUAL_MESSAGE(WALE_WALSH_CHIPS / 2, agree, "orthogonal preamble sets");
        }
}

/* G.5.1.8.2: Fast's five fixed di-bits are Deep's last five, so one
 * detector finds either preamble. */
static void test_fast_preamble_is_deeps_end(void)
{
    TEST_ASSERT_EQUAL_UINT8_ARRAY(wale_deep_preamble_fixed + WALE_DEEP_FIXED - WALE_FAST_FIXED,
                                  wale_fast_preamble_fixed, WALE_FAST_FIXED);
    /* 18 and 9 Walsh symbols: 240 and 120 ms */
    TEST_ASSERT_EQUAL(240, (WALE_DEEP_FIXED + WALE_EXCEPTIONAL) * WALE_WALSH_CHIPS * 1000 / WALE_SYMBOL_RATE);
    TEST_ASSERT_EQUAL(120, (WALE_FAST_FIXED + WALE_EXCEPTIONAL) * WALE_WALSH_CHIPS * 1000 / WALE_SYMBOL_RATE);
}

/* G.5.1.8.3.1: the 16-symbol probe is the 4 x 4 Frank sequence, phase
 * 2 pi r c / 4 at row r, column c: symbol 2 r c mod 8. Its periodic
 * autocorrelation is zero off peak, what a channel estimate wants. */
static void test_fast_probe_is_frank(void)
{
    for (unsigned r = 0; r < 4; r++)
        for (unsigned c = 0; c < 4; c++)
            TEST_ASSERT_EQUAL_UINT8_MESSAGE((2 * r * c) % 8, wale_fast_probe[4 * r + c], "Frank sequence");
    /* the Fast frame: 288 + 3 x 32 + 2 x 96 = 576 symbols, 240 ms */
    unsigned symbols = (WALE_FAST_FIXED + WALE_EXCEPTIONAL) * WALE_WALSH_CHIPS +
                       3 * WALE_FAST_PROBE_LEN * WALE_FAST_PROBE_REPEAT + 2 * WALE_FAST_DATA_BLOCK;
    TEST_ASSERT_EQUAL(576, symbols);
    TEST_ASSERT_EQUAL(WALE_CODED_BITS, 2 * WALE_FAST_DATA_BLOCK);
}

/* G.5.1.2: (n * 25) mod 192 visits every location once. */
static void test_interleaver_is_a_permutation(void)
{
    bool seen[WALE_CODED_BITS] = { false };
    for (unsigned n = 0; n < WALE_CODED_BITS; n++)
    {
        unsigned at = (n * WALE_INTERLEAVE_STEP) % WALE_CODED_BITS;
        TEST_ASSERT_FALSE(seen[at]);
        seen[at] = true;
    }
}

/* G.5.1.1 and G.5.2.2: the masks are the polynomials as printed. */
static void test_code_and_crc_polynomials(void)
{
    static const unsigned t1[] = { 8, 6, 5, 4, 0 }, t2[] = { 8, 7, 6, 5, 3, 1, 0 };
    static const unsigned crc[] = { 15, 12, 11, 8, 6, 3, 0 };   /* x^16 implied */
    unsigned m = 0;
    for (size_t i = 0; i < ARRAY_LEN(t1); i++)
        m |= 1u << (8 - t1[i]);         /* the cell x^k is delay 8 - k */
    TEST_ASSERT_EQUAL_HEX(WALE_CONV_T1_DELAYS, m);
    m = 0;
    for (size_t i = 0; i < ARRAY_LEN(t2); i++)
        m |= 1u << (8 - t2[i]);
    TEST_ASSERT_EQUAL_HEX(WALE_CONV_T2_DELAYS, m);
    m = 0;
    for (size_t i = 0; i < ARRAY_LEN(crc); i++)
        m |= 1u << crc[i];
    TEST_ASSERT_EQUAL_HEX(WALE_CRC_POLY, m);
}

/* Figure G-10: x^9 + x^4 + 1 is primitive, so the generator as drawn
 * repeats only after 511 shifts. */
static void test_fast_scrambler_period(void)
{
    unsigned s = WALE_FAST_SCRAMBLER_INIT, period = 0;
    do
    {
        unsigned in = (s & 1u) ^ ((s >> 4) & 1u);   /* the last cell XOR the x^4 tap */
        s = (s >> 1) | (in << 8);                   /* into the first cell, x^8 */
        period++;
    } while (s != WALE_FAST_SCRAMBLER_INIT && period < 1024);
    TEST_ASSERT_EQUAL(511, period);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_ranges);
    RUN_TEST(test_deep_walsh_is_hadamard);
    RUN_TEST(test_preamble_walsh);
    RUN_TEST(test_fast_preamble_is_deeps_end);
    RUN_TEST(test_fast_probe_is_frank);
    RUN_TEST(test_interleaver_is_a_permutation);
    RUN_TEST(test_code_and_crc_polynomials);
    RUN_TEST(test_fast_scrambler_period);
    return UNITY_END();
}
