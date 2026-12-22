/* wale_tx - the 4G ALE (WALE) transmit chain (see wale_tx.h).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "wale_tx.h"

#include <math.h>
#include <string.h>

#define CRC_DATA_BITS  (WALE_PDU_CRC_OCTET * 8)   /* 80 */
#define CONV_PRELOAD   (WALE_CONV_K - 1)          /* 8 */
#define CONV_MASK      ((1u << WALE_CONV_K) - 1u)
#define BITS_PER_QUAD  4
/* The Fast scrambler's cells: the feedback enters x^8; the tap is x^4. */
#define FAST_SCR_TOP   (WALE_FAST_SCRAMBLER_BITS - 1)
#define FAST_SCR_TAP   4
/* BPSK as 8PSK (Table G-X): bit 1 is symbol 4. */
#define FAST_BIT_ONE_SYMBOL 4

static int parity(unsigned x)
{
    return __builtin_popcount(x) & 1;
}

static uint8_t reverse8(uint8_t b)
{
    uint8_t r = 0;
    for (int i = 0; i < 8; i++)
        r |= (uint8_t) (((b >> i) & 1u) << (7 - i));
    return r;
}

/* ── PDU bits ──────────────────────────────────────────────────────── */

void wale_pdu_bits(const uint8_t pdu[WALE_PDU_OCTETS], uint8_t bits[WALE_PDU_BITS])
{
    for (int i = 0; i < WALE_PDU_BITS; i++)
        bits[i] = (pdu[i / 8] >> (i % 8)) & 1u;    /* least significant first */
}

/* The register over n bits in the order sent, MSB-first, no inversion. */
static uint16_t crc_run(const uint8_t *bits, int n)
{
    uint16_t crc = WALE_CRC_INIT;
    for (int i = 0; i < n; i++)
    {
        unsigned fb = ((crc >> 15) & 1u) ^ bits[i];
        crc = (uint16_t) (crc << 1);
        if (fb)
            crc ^= WALE_CRC_POLY;
    }
    return crc;
}

uint16_t wale_crc(const uint8_t pdu[WALE_PDU_OCTETS])
{
    uint8_t bits[WALE_PDU_BITS];
    wale_pdu_bits(pdu, bits);
    return (uint16_t) ~crc_run(bits, CRC_DATA_BITS);
}

void wale_crc_fill(uint8_t pdu[WALE_PDU_OCTETS])
{
    uint16_t crc = wale_crc(pdu);
    pdu[WALE_PDU_CRC_OCTET]     = reverse8((uint8_t) (crc >> 8));
    pdu[WALE_PDU_CRC_OCTET + 1] = reverse8((uint8_t) crc);
}

bool wale_crc_ok(const uint8_t pdu[WALE_PDU_OCTETS])
{
    uint16_t crc = wale_crc(pdu);
    return pdu[WALE_PDU_CRC_OCTET] == reverse8((uint8_t) (crc >> 8)) &&
           pdu[WALE_PDU_CRC_OCTET + 1] == reverse8((uint8_t) crc);
}

/* ── FEC ───────────────────────────────────────────────────────────── */

void wale_encode(const uint8_t bits[WALE_PDU_BITS], uint8_t coded[WALE_CODED_BITS])
{
    unsigned reg = 0;   /* bit d: the input d bits ago */
    int out = 0;
    for (int i = 0; i < WALE_PDU_BITS + CONV_PRELOAD; i++)
    {
        /* the first eight preload; the eight saved go in again at the end */
        reg = ((reg << 1) | bits[i % WALE_PDU_BITS]) & CONV_MASK;
        if (i < CONV_PRELOAD)
            continue;
        coded[out++] = (uint8_t) parity(reg & WALE_CONV_T1_DELAYS);
        coded[out++] = (uint8_t) parity(reg & WALE_CONV_T2_DELAYS);
    }
}

void wale_interleave(const uint8_t coded[WALE_CODED_BITS], uint8_t out[WALE_CODED_BITS])
{
    for (int n = 0; n < WALE_CODED_BITS; n++)
        out[(n * WALE_INTERLEAVE_STEP) % WALE_CODED_BITS] = coded[n];
}

void wale_pdu_to_interleaved(const uint8_t pdu[WALE_PDU_OCTETS], uint8_t out[WALE_CODED_BITS])
{
    uint8_t bits[WALE_PDU_BITS], coded[WALE_CODED_BITS];
    wale_pdu_bits(pdu, bits);
    wale_encode(bits, coded);
    wale_interleave(coded, out);
}

/* ── Scramblers ────────────────────────────────────────────────────── */

void wale_deep_scrambler_reset(wale_deep_scrambler *s)
{
    memcpy(s->bits, wale_deep_scrambler_init, sizeof(s->bits));
}

uint8_t wale_deep_scrambler_next(wale_deep_scrambler *s)
{
    for (int j = 0; j < WALE_DEEP_SCRAMBLER_SHIFTS; j++)
    {
        uint8_t out = s->bits[WALE_DEEP_SCRAMBLER_BITS - 1];
        uint8_t tap = s->bits[WALE_DEEP_SCRAMBLER_TAP];
        memmove(s->bits + 1, s->bits, WALE_DEEP_SCRAMBLER_BITS - 1);
        s->bits[0] = out ^ tap;
    }
    return (uint8_t) ((s->bits[2] << 2) + (s->bits[1] << 1) + s->bits[0]);
}

void wale_fast_scrambler_reset(wale_fast_scrambler *s)
{
    s->state = WALE_FAST_SCRAMBLER_INIT;
}

uint8_t wale_fast_scrambler_next(wale_fast_scrambler *s)
{
    uint8_t sym = (uint8_t) (s->state & 7u);    /* x^2 x^1 x^0 */
    for (int k = 0; k < WALE_FAST_SCRAMBLER_SHIFTS; k++)
    {
        unsigned in = (s->state ^ (s->state >> FAST_SCR_TAP)) & 1u;
        s->state = (uint16_t) ((s->state >> 1) | (in << FAST_SCR_TOP));
    }
    return sym;
}

/* ── Symbols ───────────────────────────────────────────────────────── */

/* One preamble di-bit: 32 chips, each added to nScramble. */
static void preamble_dibit(uint8_t *sym, unsigned d, bool exceptional)
{
    for (int j = 0; j < WALE_WALSH_CHIPS; j++)
    {
        uint8_t chip = exceptional ? wale_walsh_exceptional[d][j % WALE_EXCEPTIONAL_LEN]
                                   : wale_walsh_normal[d][j % WALE_NORMAL_LEN];
        sym[j] = (uint8_t) ((chip + wale_preamble_scramble[j]) % WALE_PSK_ORDER);
    }
}

size_t wale_preamble(uint8_t *sym, int waveform, bool more, unsigned counter)
{
    bool deep = waveform == WALE_WAVEFORM_DEEP;
    const uint8_t *fixed = deep ? wale_deep_preamble_fixed : wale_fast_preamble_fixed;
    size_t n_fixed = deep ? WALE_DEEP_FIXED : WALE_FAST_FIXED, n = 0;
    if (counter > WALE_DEEP_COUNTER_MAX)
        counter = WALE_DEEP_COUNTER_MAX;

    for (size_t i = 0; i < n_fixed; i++, n += WALE_WALSH_CHIPS)
        preamble_dibit(sym + n, fixed[i], false);

    /* the waveform, M, then Deep's counter C1 C0 (Fast: 0, 0) */
    unsigned ex[WALE_EXCEPTIONAL] = {
        deep ? WALE_WAVEFORM_DEEP : WALE_WAVEFORM_FAST, more ? 1u : 0u,
        deep ? (counter >> 2) & 3u : 0u, deep ? counter & 3u : 0u,
    };
    for (int i = 0; i < WALE_EXCEPTIONAL; i++, n += WALE_WALSH_CHIPS)
        preamble_dibit(sym + n, ex[i], true);
    return n;
}

size_t wale_deep_pdu(uint8_t *sym, const uint8_t il[WALE_CODED_BITS], wale_deep_scrambler *s)
{
    size_t n = 0;
    for (int q = 0; q < WALE_CODED_BITS; q += BITS_PER_QUAD)
    {
        /* the first bit from the interleaver is the quad-bit's MSB */
        unsigned quad = (unsigned) (il[q] << 3 | il[q + 1] << 2 | il[q + 2] << 1 | il[q + 3]);
        for (int r = 0; r < WALE_DEEP_WALSH_REPEAT; r++)
            for (int j = 0; j < WALE_DEEP_WALSH_LEN; j++)
                sym[n++] = (uint8_t) ((wale_deep_walsh[quad][j] + wale_deep_scrambler_next(s)) %
                                      WALE_PSK_ORDER);
    }
    return n;
}

size_t wale_fast_k(uint8_t *sym)
{
    for (int r = 0; r < WALE_FAST_PROBE_REPEAT; r++)
        memcpy(sym + r * WALE_FAST_PROBE_LEN, wale_fast_probe, WALE_FAST_PROBE_LEN);
    return WALE_FAST_K_SYMBOLS;
}

size_t wale_fast_pdu(uint8_t *sym, const uint8_t il[WALE_CODED_BITS])
{
    wale_fast_scrambler s;
    wale_fast_scrambler_reset(&s);
    size_t n = 0;
    for (int b = 0; b < WALE_CODED_BITS; b++)
    {
        if (b > 0 && b % WALE_FAST_DATA_BLOCK == 0)
            wale_fast_scrambler_reset(&s);   /* each data block starts it again */
        uint8_t bpsk = il[b] ? FAST_BIT_ONE_SYMBOL : 0;
        sym[n++] = (uint8_t) ((bpsk + wale_fast_scrambler_next(&s)) % WALE_PSK_ORDER);
        if ((b + 1) % WALE_FAST_DATA_BLOCK == 0)
            n += wale_fast_k(sym + n);
    }
    return n;
}

size_t wale_capture_blocks(uint8_t *sym, unsigned blocks)
{
    for (unsigned b = 0; b < blocks; b++)
        memcpy(sym + (size_t) b * WALE_CAPTURE_LEN, wale_capture, WALE_CAPTURE_LEN);
    return (size_t) blocks * WALE_CAPTURE_LEN;
}

size_t wale_tlc_blocks(uint8_t *sym, unsigned blocks)
{
    size_t n = (size_t) blocks * WALE_TLC_BLOCK;
    for (size_t i = 0; i < n; i++)
        sym[i] = wale_tlc[i % WALE_TLC_LEN];
    return n;
}

/* ── A transmission ────────────────────────────────────────────────── */

size_t wale_tx_symbol_count(const wale_tx_opts *o, size_t n_pdus)
{
    bool deep = o->waveform == WALE_WAVEFORM_DEEP;
    size_t n = o->capture_blocks ? (size_t) o->capture_blocks * WALE_CAPTURE_LEN
                                 : (size_t) o->tlc_blocks * WALE_TLC_BLOCK;
    if (deep)
        return n + WALE_DEEP_PREAMBLE_SYMBOLS + n_pdus * WALE_DEEP_PDU_SYMBOLS;
    return n + WALE_FAST_PREAMBLE_SYMBOLS + WALE_FAST_K_SYMBOLS + n_pdus * WALE_FAST_PDU_SYMBOLS;
}

size_t wale_tx_symbols(const wale_tx_opts *o, const uint8_t (*pdus)[WALE_PDU_OCTETS],
                       size_t n_pdus, uint8_t *sym, size_t max)
{
    if (n_pdus == 0 || n_pdus > WALE_TX_MAX_PDUS ||
        (o->waveform != WALE_WAVEFORM_DEEP && o->waveform != WALE_WAVEFORM_FAST) ||
        wale_tx_symbol_count(o, n_pdus) > max)
        return 0;

    size_t n = o->capture_blocks ? wale_capture_blocks(sym, o->capture_blocks)
                                 : wale_tlc_blocks(sym, o->tlc_blocks);
    n += wale_preamble(sym + n, o->waveform, n_pdus > 1, 0);

    uint8_t il[WALE_CODED_BITS];
    if (o->waveform == WALE_WAVEFORM_DEEP)
    {
        wale_deep_scrambler s;
        wale_deep_scrambler_reset(&s);   /* once a transmission */
        for (size_t p = 0; p < n_pdus; p++)
        {
            wale_pdu_to_interleaved(pdus[p], il);
            n += wale_deep_pdu(sym + n, il, &s);
        }
    }
    else
    {
        n += wale_fast_k(sym + n);
        for (size_t p = 0; p < n_pdus; p++)
        {
            wale_pdu_to_interleaved(pdus[p], il);
            n += wale_fast_pdu(sym + n, il);
        }
    }
    return n;
}

/* ── The modulator ─────────────────────────────────────────────────── */

/* The root raised cosine at t symbols from its peak. */
static double rrc(double t, double beta)
{
    if (fabs(t) < 1e-9)
        return 1.0 - beta + 4.0 * beta / M_PI;
    double edge = 1.0 / (4.0 * beta);
    if (fabs(fabs(t) - edge) < 1e-9)
        return beta / M_SQRT2 * ((1.0 + 2.0 / M_PI) * sin(M_PI / (4.0 * beta)) +
                                 (1.0 - 2.0 / M_PI) * cos(M_PI / (4.0 * beta)));
    return (sin(M_PI * t * (1.0 - beta)) + 4.0 * beta * t * cos(M_PI * t * (1.0 + beta))) /
           (M_PI * t * (1.0 - (4.0 * beta * t) * (4.0 * beta * t)));
}

size_t wale_modulated_len(size_t n)
{
    return n ? (n - 1) * WALE_TX_SPS + WALE_RRC_TAPS : 0;
}

size_t wale_modulate(const uint8_t *sym, size_t n, float *out, size_t max)
{
    size_t len = wale_modulated_len(n);
    if (len == 0 || len > max)
        return 0;

    /* the taps, scaled so the shaped signal's mean power is 1; built on
     * each call (321 of them, nothing beside a transmission) so callers on
     * any thread share no state */
    double taps[WALE_RRC_TAPS], e = 0.0;
    for (int k = 0; k < WALE_RRC_TAPS; k++)
    {
        taps[k] = rrc((double) (k - WALE_RRC_SPAN * WALE_TX_SPS) / WALE_TX_SPS, WALE_RRC_ROLLOFF);
        e += taps[k] * taps[k];
    }
    for (int k = 0; k < WALE_RRC_TAPS; k++)
        taps[k] *= sqrt(WALE_TX_SPS / e);

    double w = 2.0 * M_PI * WALE_SUBCARRIER_HZ / WALE_TX_RATE;
    for (size_t i = 0; i < len; i++)
    {
        /* the symbols whose pulses reach sample i */
        double re = 0.0, im = 0.0;
        long first = ((long) i - WALE_RRC_TAPS + 1 + WALE_TX_SPS - 1) / WALE_TX_SPS;
        if (first < 0)
            first = 0;
        for (long s = first; s < (long) n && (size_t) s * WALE_TX_SPS <= i; s++)
        {
            double h = taps[i - (size_t) s * WALE_TX_SPS];
            double ph = M_PI / 4.0 * sym[s];
            re += h * cos(ph);
            im += h * sin(ph);
        }
        /* Re{(re + j im) e^(j w i)}: RMS WALE_TX_LEVEL / sqrt(2) */
        out[i] = (float) (WALE_TX_LEVEL * (re * cos(w * i) - im * sin(w * i)));
    }
    return len;
}
