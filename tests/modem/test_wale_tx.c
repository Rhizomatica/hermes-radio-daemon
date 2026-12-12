/* test_wale_tx - the WALE transmit chain (modem/wale_tx.c). Each block is
 * checked by undoing it: the CRC by its residue, the code against its
 * circular form, the interleaver by its inverse, the preamble and the
 * Deep and Fast data by descrambling and Walsh correlation back to the
 * bits, and the modulator by a matched filter back to the symbols, with
 * its spectrum inside the 3 kHz channel. */

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "wale_tables.h"
#include "wale_tx.h"

void setUp(void) {}
void tearDown(void) {}

/* A fixed LCG, so the test repeats. */
static uint32_t rnd(void)
{
    static uint64_t x = 0x9E3779B97F4A7C15ULL;
    x = x * 6364136223846793005ULL + 1442695040888963407ULL;
    return (uint32_t) (x >> 33);
}

static void random_pdu(uint8_t pdu[WALE_PDU_OCTETS])
{
    for (int i = 0; i < WALE_PDU_OCTETS; i++)
        pdu[i] = (uint8_t) rnd();
    wale_crc_fill(pdu);
}

#define REPS 50

/* ── CRC ───────────────────────────────────────────────────────────── */

/* The CRC goes out MSB first after the 80 data bits, and the register run
 * over all 96 bits (not inverted) ends on the same value for any PDU. A
 * single bit flipped anywhere is caught. */
static void test_crc(void)
{
    uint16_t residue = 0;
    for (int rep = 0; rep < REPS; rep++)
    {
        uint8_t pdu[WALE_PDU_OCTETS], bits[WALE_PDU_BITS];
        random_pdu(pdu);
        TEST_ASSERT_TRUE(wale_crc_ok(pdu));
        wale_pdu_bits(pdu, bits);
        uint16_t crc = wale_crc(pdu);
        for (int k = 0; k < 16; k++)
            TEST_ASSERT_EQUAL_UINT8((crc >> (15 - k)) & 1u, bits[80 + k]);

        uint16_t reg = WALE_CRC_INIT;
        for (int i = 0; i < WALE_PDU_BITS; i++)
        {
            unsigned fb = ((reg >> 15) & 1u) ^ bits[i];
            reg = (uint16_t) (reg << 1);
            if (fb)
                reg ^= WALE_CRC_POLY;
        }
        if (rep == 0)
            residue = reg;
        TEST_ASSERT_EQUAL_HEX16(residue, reg);

        int b = (int) (rnd() % WALE_PDU_BITS);
        pdu[b / 8] ^= (uint8_t) (1u << (b % 8));
        TEST_ASSERT_FALSE(wale_crc_ok(pdu));
    }
}

/* G.5.2.2 gives STANAG 5066's C code for the CRC: the reflected
 * polynomial, each octet least significant bit first, preset to all ones
 * and inverted, the result's low octet first. Ours must fill the same
 * octets. */
#define CRC_STD_POLY_REFLECTED 0x9299u

static uint16_t crc_standard(const uint8_t *data, int n)
{
    uint16_t crc = WALE_CRC_INIT;
    for (int j = 0; j < n; j++)
        for (unsigned i = 0x01; i <= 0x80; i <<= 1)
        {
            unsigned bit = (crc & 1u) ^ ((data[j] & i) ? 1u : 0u);
            crc >>= 1;
            if (bit)
                crc ^= CRC_STD_POLY_REFLECTED;
        }
    return (uint16_t) ~crc;
}

static void test_crc_standard_code(void)
{
    for (int rep = 0; rep < REPS; rep++)
    {
        uint8_t pdu[WALE_PDU_OCTETS];
        random_pdu(pdu);
        uint16_t c = crc_standard(pdu, WALE_PDU_CRC_OCTET);
        TEST_ASSERT_EQUAL_HEX8(c & 0xFFu, pdu[WALE_PDU_CRC_OCTET]);
        TEST_ASSERT_EQUAL_HEX8(c >> 8, pdu[WALE_PDU_CRC_OCTET + 1]);
    }
}

/* ── FEC ───────────────────────────────────────────────────────────── */

/* The register procedure of G.5.1.1 is the circular code: pair n has bit
 * (n + 8) mod 96 the newest. */
static void test_encoder_is_tail_biting(void)
{
    for (int rep = 0; rep < REPS; rep++)
    {
        uint8_t bits[WALE_PDU_BITS], coded[WALE_CODED_BITS];
        for (int i = 0; i < WALE_PDU_BITS; i++)
            bits[i] = rnd() & 1u;
        wale_encode(bits, coded);
        for (int n = 0; n < WALE_PDU_BITS; n++)
        {
            unsigned reg = 0;
            for (int d = 0; d < WALE_CONV_K; d++)
                reg |= (unsigned) bits[(n + 8 - d + WALE_PDU_BITS) % WALE_PDU_BITS] << d;
            TEST_ASSERT_EQUAL_UINT8(__builtin_popcount(reg & WALE_CONV_T1_DELAYS) & 1, coded[2 * n]);
            TEST_ASSERT_EQUAL_UINT8(__builtin_popcount(reg & WALE_CONV_T2_DELAYS) & 1, coded[2 * n + 1]);
        }
    }
}

static void test_interleaver(void)
{
    uint8_t coded[WALE_CODED_BITS], il[WALE_CODED_BITS];
    for (int i = 0; i < WALE_CODED_BITS; i++)
        coded[i] = (uint8_t) i;      /* positions, not bits: a permutation test */
    wale_interleave(coded, il);
    TEST_ASSERT_EQUAL_UINT8(0, il[0]);
    TEST_ASSERT_EQUAL_UINT8(1, il[25]);
    TEST_ASSERT_EQUAL_UINT8(8, il[200 % WALE_CODED_BITS]);
    for (int n = 0; n < WALE_CODED_BITS; n++)
        TEST_ASSERT_EQUAL_UINT8(n, il[(n * WALE_INTERLEAVE_STEP) % WALE_CODED_BITS]);
}

/* ── Scramblers ────────────────────────────────────────────────────── */

/* Fast: the first symbol is the start state's, 1; 3 shifts a symbol on a
 * 511-state cycle repeat after 511 symbols, and not before. */
static void test_fast_scrambler(void)
{
    wale_fast_scrambler s;
    wale_fast_scrambler_reset(&s);
    static uint8_t seq[2 * 511];
    for (int i = 0; i < 2 * 511; i++)
        seq[i] = wale_fast_scrambler_next(&s);
    TEST_ASSERT_EQUAL_UINT8(1, seq[0]);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(seq, seq + 511, 511);
    TEST_ASSERT_EQUAL_HEX16(WALE_FAST_SCRAMBLER_INIT, s.state);
    for (int p = 1; p < 511; p++)
        if (511 % p == 0)
            TEST_ASSERT_TRUE(memcmp(seq, seq + p, 511) != 0);
}

/* Deep: reset gives the same run again; the symbols are spread over all
 * eight values. */
static void test_deep_scrambler(void)
{
    wale_deep_scrambler a, b;
    wale_deep_scrambler_reset(&a);
    wale_deep_scrambler_reset(&b);
    unsigned count[WALE_PSK_ORDER] = { 0 };
    const int n = 8 * WALE_DEEP_PDU_SYMBOLS;
    for (int i = 0; i < n; i++)
    {
        uint8_t x = wale_deep_scrambler_next(&a);
        TEST_ASSERT_EQUAL_UINT8(x, wale_deep_scrambler_next(&b));
        count[x]++;
    }
    for (int k = 0; k < WALE_PSK_ORDER; k++)
        TEST_ASSERT_UINT_WITHIN(n / WALE_PSK_ORDER / 10, n / WALE_PSK_ORDER, count[k]);
}

/* ── Symbols ───────────────────────────────────────────────────────── */

/* The di-bit of 32 preamble chips: take nScramble off and match the sets. */
static int read_dibit(const uint8_t *sym, bool exceptional)
{
    for (unsigned d = 0; d < 4; d++)
    {
        bool match = true;
        for (int j = 0; j < WALE_WALSH_CHIPS && match; j++)
        {
            uint8_t chip = (uint8_t) ((sym[j] + WALE_PSK_ORDER - wale_preamble_scramble[j]) % WALE_PSK_ORDER);
            uint8_t want = exceptional ? wale_walsh_exceptional[d][j % WALE_EXCEPTIONAL_LEN]
                                       : wale_walsh_normal[d][j % WALE_NORMAL_LEN];
            match = chip == want;
        }
        if (match)
            return (int) d;
    }
    return -1;
}

static void test_preambles(void)
{
    static uint8_t sym[WALE_DEEP_PREAMBLE_SYMBOLS];
    TEST_ASSERT_EQUAL(WALE_DEEP_PREAMBLE_SYMBOLS, wale_preamble(sym, WALE_WAVEFORM_DEEP, true, 9));
    for (int i = 0; i < WALE_DEEP_FIXED; i++)
        TEST_ASSERT_EQUAL(wale_deep_preamble_fixed[i], read_dibit(sym + i * WALE_WALSH_CHIPS, false));
    const uint8_t *ex = sym + WALE_DEEP_FIXED * WALE_WALSH_CHIPS;
    TEST_ASSERT_EQUAL(WALE_WAVEFORM_DEEP, read_dibit(ex, true));
    TEST_ASSERT_EQUAL(1, read_dibit(ex + 32, true));          /* M */
    TEST_ASSERT_EQUAL(9 >> 2, read_dibit(ex + 64, true));     /* C1 */
    TEST_ASSERT_EQUAL(9 & 3, read_dibit(ex + 96, true));      /* C0 */

    static uint8_t fast[WALE_FAST_PREAMBLE_SYMBOLS];
    TEST_ASSERT_EQUAL(WALE_FAST_PREAMBLE_SYMBOLS, wale_preamble(fast, WALE_WAVEFORM_FAST, false, 9));
    /* Fast's fixed part is the end of Deep's, symbol for symbol */
    TEST_ASSERT_EQUAL_UINT8_ARRAY(sym + (WALE_DEEP_FIXED - WALE_FAST_FIXED) * WALE_WALSH_CHIPS, fast,
                                  WALE_FAST_FIXED * WALE_WALSH_CHIPS);
    ex = fast + WALE_FAST_FIXED * WALE_WALSH_CHIPS;
    TEST_ASSERT_EQUAL(WALE_WAVEFORM_FAST, read_dibit(ex, true));
    TEST_ASSERT_EQUAL(0, read_dibit(ex + 32, true));
    TEST_ASSERT_EQUAL(0, read_dibit(ex + 64, true));
    TEST_ASSERT_EQUAL(0, read_dibit(ex + 96, true));
}

/* Deep data back to the interleaved bits: descramble, then the G-IX row
 * that matches each 16 chips, the same in all four repeats. */
static void test_deep_pdu_round_trip(void)
{
    static uint8_t sym[2 * WALE_DEEP_PDU_SYMBOLS];
    for (int rep = 0; rep < 5; rep++)
    {
        uint8_t il[2][WALE_CODED_BITS];
        for (int p = 0; p < 2; p++)
            for (int i = 0; i < WALE_CODED_BITS; i++)
                il[p][i] = rnd() & 1u;
        wale_deep_scrambler tx, rx;
        wale_deep_scrambler_reset(&tx);
        size_t n = wale_deep_pdu(sym, il[0], &tx);
        TEST_ASSERT_EQUAL(WALE_DEEP_PDU_SYMBOLS, n);
        n += wale_deep_pdu(sym + n, il[1], &tx);   /* the scrambler runs on */

        wale_deep_scrambler_reset(&rx);
        size_t at = 0;
        for (int p = 0; p < 2; p++)
            for (int q = 0; q < WALE_CODED_BITS / 4; q++)
            {
                uint8_t chips[64];
                for (int j = 0; j < 64; j++, at++)
                    chips[j] = (uint8_t) ((sym[at] + WALE_PSK_ORDER - wale_deep_scrambler_next(&rx)) % WALE_PSK_ORDER);
                int found = -1;
                for (int row = 0; row < 16 && found < 0; row++)
                {
                    bool match = true;
                    for (int j = 0; j < 64 && match; j++)
                        match = chips[j] == wale_deep_walsh[row][j % 16];
                    if (match)
                        found = row;
                }
                TEST_ASSERT_TRUE(found >= 0);
                for (int k = 0; k < 4; k++)
                    TEST_ASSERT_EQUAL_UINT8(il[p][4 * q + k], (found >> (3 - k)) & 1);
            }
    }
}

/* Fast data: U K U K, the K blocks the probe twice, unscrambled; the data
 * descrambled back to 0 and 4, the scrambler starting again at each U. */
static void test_fast_pdu_round_trip(void)
{
    uint8_t il[WALE_CODED_BITS], sym[WALE_FAST_PDU_SYMBOLS];
    for (int i = 0; i < WALE_CODED_BITS; i++)
        il[i] = rnd() & 1u;
    TEST_ASSERT_EQUAL(WALE_FAST_PDU_SYMBOLS, wale_fast_pdu(sym, il));
    for (int r = 0; r < 2; r++)
    {
        TEST_ASSERT_EQUAL_UINT8_ARRAY(wale_fast_probe, sym + 96 + r * 16, 16);
        TEST_ASSERT_EQUAL_UINT8_ARRAY(wale_fast_probe, sym + 224 + r * 16, 16);
    }
    wale_fast_scrambler s;
    for (int b = 0; b < WALE_CODED_BITS; b++)
    {
        if (b % WALE_FAST_DATA_BLOCK == 0)
            wale_fast_scrambler_reset(&s);   /* again at each data block */
        int at = b < 96 ? b : b + WALE_FAST_K_SYMBOLS;
        uint8_t x = (uint8_t) ((sym[at] + WALE_PSK_ORDER - wale_fast_scrambler_next(&s)) % WALE_PSK_ORDER);
        TEST_ASSERT_EQUAL_UINT8(il[b] ? 4 : 0, x);
    }
}

/* Whole transmissions: the lengths, and what starts them. */
static void test_transmissions(void)
{
    static uint8_t pdus[2][WALE_PDU_OCTETS], sym[16384];
    random_pdu(pdus[0]);
    random_pdu(pdus[1]);

    wale_tx_opts fast = { .waveform = WALE_WAVEFORM_FAST };
    TEST_ASSERT_EQUAL(576, wale_tx_symbols(&fast, (const uint8_t (*)[WALE_PDU_OCTETS]) pdus, 1, sym, sizeof sym));
    TEST_ASSERT_EQUAL(576 + 256, wale_tx_symbols(&fast, (const uint8_t (*)[WALE_PDU_OCTETS]) pdus, 2, sym, sizeof sym));
    /* the M di-bit says a second PDU follows */
    TEST_ASSERT_EQUAL(1, read_dibit(sym + (WALE_FAST_FIXED + 1) * WALE_WALSH_CHIPS, true));
    /* the K after the preamble */
    TEST_ASSERT_EQUAL_UINT8_ARRAY(wale_fast_probe, sym + WALE_FAST_PREAMBLE_SYMBOLS, 16);

    wale_tx_opts deep = { .waveform = WALE_WAVEFORM_DEEP, .capture_blocks = 3 };
    size_t n = wale_tx_symbols(&deep, (const uint8_t (*)[WALE_PDU_OCTETS]) pdus, 1, sym, sizeof sym);
    TEST_ASSERT_EQUAL(3 * 96 + 576 + 3072, n);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(wale_capture, sym + 2 * 96, 96);
    /* 1.52 s of Deep preamble and data, 3648 symbols */
    TEST_ASSERT_EQUAL(3648, n - 3 * 96);

    wale_tx_opts tlc = { .waveform = WALE_WAVEFORM_DEEP, .tlc_blocks = 9 };
    n = wale_tx_symbols(&tlc, (const uint8_t (*)[WALE_PDU_OCTETS]) pdus, 1, sym, sizeof sym);
    TEST_ASSERT_EQUAL(9 * 32 + 3648, n);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(wale_tlc, sym + 256, 32);   /* the ninth block wraps */

    TEST_ASSERT_EQUAL(0, wale_tx_symbols(&deep, (const uint8_t (*)[WALE_PDU_OCTETS]) pdus, 1, sym, 100));
    TEST_ASSERT_EQUAL(0, wale_tx_symbols(&deep, (const uint8_t (*)[WALE_PDU_OCTETS]) pdus, 0, sym, sizeof sym));
}

/* Real calls, Deep and Fast, peak within 0.8: their Walsh chips make a
 * higher crest than random 8PSK. */
static void test_call_peak(void)
{
    static uint8_t pdus[2][WALE_PDU_OCTETS], sym[16384];
    static float out[16384 * WALE_TX_SPS + WALE_RRC_TAPS];
    for (int rep = 0; rep < 5; rep++)
        for (int wf = WALE_WAVEFORM_DEEP; wf <= WALE_WAVEFORM_FAST; wf++)
        {
            random_pdu(pdus[0]);
            random_pdu(pdus[1]);
            wale_tx_opts o = { .waveform = wf, .capture_blocks = 2 };
            size_t n = wale_tx_symbols(&o, (const uint8_t (*)[WALE_PDU_OCTETS]) pdus, 2, sym, sizeof sym);
            size_t len = wale_modulate(sym, n, out, sizeof out / sizeof out[0]);
            TEST_ASSERT_TRUE(len > 0);
            for (size_t i = 0; i < len; i++)
                TEST_ASSERT_TRUE_MESSAGE(fabsf(out[i]) < 0.8f, "a call's peak");
        }
}

/* ── The modulator ─────────────────────────────────────────────────── */

#define MOD_SYMBOLS 2000

/* Back to baseband with the same RRC: at each symbol's centre the phase is
 * the symbol's, within a few degrees (RRC twice is Nyquist: no ISI). Random
 * symbols peak within 0.8, and the power is in the channel: under -30 dB
 * outside 1800 Hz +- 1620 Hz (the roll-off's edge) plus a margin. */
static void test_modulator(void)
{
    static uint8_t sym[MOD_SYMBOLS];
    static float out[MOD_SYMBOLS * WALE_TX_SPS + WALE_RRC_TAPS];
    for (int i = 0; i < MOD_SYMBOLS; i++)
        sym[i] = (uint8_t) (rnd() % WALE_PSK_ORDER);
    size_t len = wale_modulate(sym, MOD_SYMBOLS, out, sizeof out / sizeof out[0]);
    TEST_ASSERT_EQUAL(wale_modulated_len(MOD_SYMBOLS), len);
    TEST_ASSERT_EQUAL(0, wale_modulate(sym, MOD_SYMBOLS, out, len - 1));

    double peak = 0.0;
    for (size_t i = 0; i < len; i++)
        if (fabs(out[i]) > peak)
            peak = fabs(out[i]);
    TEST_ASSERT_TRUE_MESSAGE(peak < 0.8, "peak");

    /* the RRC, built here again, for the matched filter */
    static double h[WALE_RRC_TAPS];
    double e = 0.0, beta = WALE_RRC_ROLLOFF;
    for (int k = 0; k < WALE_RRC_TAPS; k++)
    {
        double t = (double) (k - WALE_RRC_SPAN * WALE_TX_SPS) / WALE_TX_SPS;
        if (fabs(t) < 1e-9)
            h[k] = 1.0 - beta + 4.0 * beta / M_PI;
        else
            h[k] = (sin(M_PI * t * (1 - beta)) + 4 * beta * t * cos(M_PI * t * (1 + beta))) /
                   (M_PI * t * (1 - (4 * beta * t) * (4 * beta * t)));
        e += h[k] * h[k];
    }
    double w = 2.0 * M_PI * WALE_SUBCARRIER_HZ / WALE_TX_RATE, worst = 0.0;
    for (int s = WALE_RRC_SPAN; s < MOD_SYMBOLS - WALE_RRC_SPAN; s++)
    {
        /* symbol s peaks at sample s * SPS + the filter's delay */
        size_t c = (size_t) s * WALE_TX_SPS + WALE_RRC_SPAN * WALE_TX_SPS;
        double re = 0.0, im = 0.0;
        for (int k = 0; k < WALE_RRC_TAPS; k++)
        {
            size_t i = c + WALE_RRC_SPAN * WALE_TX_SPS - (size_t) k;
            re += h[k] * out[i] * cos(w * i);
            im -= h[k] * out[i] * sin(w * i);
        }
        double err = atan2(im, re) - M_PI / 4.0 * sym[s];
        err = remainder(err, 2.0 * M_PI);
        if (fabs(err) > worst)
            worst = fabs(err);
    }
    TEST_ASSERT_TRUE_MESSAGE(worst < 3.0 * M_PI / 180.0, "symbol phase within 3 degrees");

    /* the spectrum, in 25 Hz bins (Goertzel) up to 6 kHz */
    double inside = 0.0, outside = 0.0;
    for (double f = 25.0; f < 6000.0; f += 25.0)
    {
        double coef = 2.0 * cos(2.0 * M_PI * f / WALE_TX_RATE), s1 = 0.0, s2 = 0.0;
        for (size_t i = 0; i < len; i++)
        {
            double s0 = out[i] + coef * s1 - s2;
            s2 = s1;
            s1 = s0;
        }
        double p = s1 * s1 + s2 * s2 - coef * s1 * s2;
        if (fabs(f - WALE_SUBCARRIER_HZ) <= 1620.0 + 100.0)
            inside += p;
        else
            outside += p;
    }
    TEST_ASSERT_TRUE_MESSAGE(10.0 * log10(outside / inside) < -30.0, "power outside the channel");
}

/* ── Recordings ────────────────────────────────────────────────────── */

/* Two public sample recordings of another WALE implementation (the Signal
 * Identification Wiki's "4G ALE WALE" page: an asynchronous call in Deep
 * WALE, and a confirm in Fast WALE), demodulated with hard decisions. Every
 * symbol of each was read without error, and the PDUs below are what the
 * chain's own inverse decodes from them (exact codewords; their CRCs do not
 * check, so their contents are protected or made up). Built again from
 * those PDUs, this chain must give the recordings' symbols exactly; the
 * symbols are kept as an FNV-1a hash of the sequence. */
#define REC_DEEP_CAPTURE_BLOCKS 150          /* 6 s of capture probe: a 28-channel scan */
#define REC_DEEP_SYMBOLS        18048        /* capture, preamble, 1 PDU */
#define REC_DEEP_FNV1A          0x127d1f85u
#define REC_FAST_SYMBOLS        576          /* preamble, K, 1 PDU */
#define REC_FAST_FNV1A          0x8c4a344eu
#define FNV1A_BASIS             2166136261u
#define FNV1A_PRIME             16777619u

static uint32_t fnv1a(const uint8_t *a, size_t n)
{
    uint32_t h = FNV1A_BASIS;
    for (size_t i = 0; i < n; i++)
        h = (h ^ a[i]) * FNV1A_PRIME;
    return h;
}

static void test_recordings(void)
{
    static const uint8_t deep_pdu[WALE_PDU_OCTETS] = {
        0xe8, 0x89, 0xf5, 0x71, 0xea, 0xe1, 0xf7, 0xb5, 0x47, 0x97, 0xdc, 0x6f,
    };
    static const uint8_t fast_pdu[WALE_PDU_OCTETS] = {
        0x58, 0xdb, 0xca, 0x41, 0x9a, 0x07, 0xc8, 0x54, 0x86, 0x2e, 0x5c, 0x36,
    };
    static uint8_t sym[REC_DEEP_SYMBOLS];
    uint8_t il[WALE_CODED_BITS];

    size_t n = wale_capture_blocks(sym, REC_DEEP_CAPTURE_BLOCKS);
    n += wale_preamble(sym + n, WALE_WAVEFORM_DEEP, false, 0);
    wale_deep_scrambler ds;
    wale_deep_scrambler_reset(&ds);
    wale_pdu_to_interleaved(deep_pdu, il);
    n += wale_deep_pdu(sym + n, il, &ds);
    TEST_ASSERT_EQUAL(REC_DEEP_SYMBOLS, n);
    TEST_ASSERT_EQUAL_HEX32(REC_DEEP_FNV1A, fnv1a(sym, n));

    n = wale_preamble(sym, WALE_WAVEFORM_FAST, false, 0);
    n += wale_fast_k(sym + n);
    wale_pdu_to_interleaved(fast_pdu, il);
    n += wale_fast_pdu(sym + n, il);
    TEST_ASSERT_EQUAL(REC_FAST_SYMBOLS, n);
    TEST_ASSERT_EQUAL_HEX32(REC_FAST_FNV1A, fnv1a(sym, n));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_crc);
    RUN_TEST(test_crc_standard_code);
    RUN_TEST(test_encoder_is_tail_biting);
    RUN_TEST(test_interleaver);
    RUN_TEST(test_fast_scrambler);
    RUN_TEST(test_deep_scrambler);
    RUN_TEST(test_preambles);
    RUN_TEST(test_deep_pdu_round_trip);
    RUN_TEST(test_fast_pdu_round_trip);
    RUN_TEST(test_transmissions);
    RUN_TEST(test_recordings);
    RUN_TEST(test_call_peak);
    RUN_TEST(test_modulator);
    return UNITY_END();
}
