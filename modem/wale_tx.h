/* wale_tx - the 4G ALE (WALE) transmit chain, MIL-STD-188-141D Appendix G:
 * PDU bits and CRC, the tail-biting code, the interleaver, Deep and Fast
 * WALE's preambles and data, the capture probe and TLC blocks, and the
 * 8PSK modulator. Phase 1 of docs/WALE-PLAN.md; the tables are in
 * wale_tables.h.
 *
 * Where the standard leaves a choice open (WALE-PLAN section 9) the
 * reading taken is said at the function.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WALE_TX_H
#define WALE_TX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wale_tables.h"

/* A PDU as sent: 12 octets, the first first, each least significant bit
 * first (G.5.2); octets 10 and 11 hold the CRC. */
#define WALE_PDU_OCTETS     12
#define WALE_PDU_CRC_OCTET  10

/* The modulator's output rate: 20 samples a symbol. */
#define WALE_TX_RATE        48000
#define WALE_TX_SPS         (WALE_TX_RATE / WALE_SYMBOL_RATE)
/* The RRC filter reaches this many symbols each side of its peak. */
#define WALE_RRC_SPAN       8
#define WALE_RRC_TAPS       (2 * WALE_RRC_SPAN * WALE_TX_SPS + 1)
/* The output's level. A WALE call through the RRC peaks some 6.5 dB over
 * its RMS (the Walsh chips are 0 and 4 only), so at this the audio stays
 * within +-0.8 (test_wale_tx), with room below the codec's clip. */
#define WALE_TX_LEVEL       0.5

/* Most PDUs in one transmission (G.5.1.7.1's preamble counter counts to
 * 16 preambles; one preamble carries any number of PDUs, but a link setup
 * sends one or two). */
#define WALE_TX_MAX_PDUS    16
/* The Deep preamble counter, C1 C0: 0 to 15. */
#define WALE_DEEP_COUNTER_MAX 15

/* Symbols of each section. */
#define WALE_DEEP_PREAMBLE_SYMBOLS ((WALE_DEEP_FIXED + WALE_EXCEPTIONAL) * WALE_WALSH_CHIPS)   /* 576 */
#define WALE_FAST_PREAMBLE_SYMBOLS ((WALE_FAST_FIXED + WALE_EXCEPTIONAL) * WALE_WALSH_CHIPS)   /* 288 */
#define WALE_FAST_K_SYMBOLS        (WALE_FAST_PROBE_LEN * WALE_FAST_PROBE_REPEAT)             /* 32 */
#define WALE_DEEP_PDU_SYMBOLS      (WALE_CODED_BITS / 4 * WALE_DEEP_WALSH_LEN * WALE_DEEP_WALSH_REPEAT) /* 3072 */
#define WALE_FAST_PDU_SYMBOLS      (2 * (WALE_FAST_DATA_BLOCK + WALE_FAST_K_SYMBOLS))         /* 256 */

/* ── PDU bits ──────────────────────────────────────────────────────── */

/* The CRC of the first 80 bits of pdu, taken in the order they are sent
 * (WALE-PLAN 9, point 3), preset to all ones and inverted (G.5.2.2). */
uint16_t wale_crc(const uint8_t pdu[WALE_PDU_OCTETS]);
/* Write the CRC into octets 10 and 11: its MSB into octet 10's LSB, so it
 * goes out MSB first. */
void wale_crc_fill(uint8_t pdu[WALE_PDU_OCTETS]);
bool wale_crc_ok(const uint8_t pdu[WALE_PDU_OCTETS]);

/* The 96 bits of pdu (0 or 1 each) in the order they are sent. */
void wale_pdu_bits(const uint8_t pdu[WALE_PDU_OCTETS], uint8_t bits[WALE_PDU_BITS]);

/* ── FEC ───────────────────────────────────────────────────────────── */

/* G.5.1.1: the K = 9, rate 1/2 tail-biting code. The first eight bits
 * preload the register, output starts with the ninth, and the eight saved
 * bits go in last: so pair n is computed with bit (n + 8) mod 96 the
 * newest. b0 (T1) then b1 (T2) for each pair. */
void wale_encode(const uint8_t bits[WALE_PDU_BITS], uint8_t coded[WALE_CODED_BITS]);

/* G.5.1.2: coded bit n into location (25 n) mod 192; out is sent from
 * location 0. */
void wale_interleave(const uint8_t coded[WALE_CODED_BITS], uint8_t out[WALE_CODED_BITS]);

/* A PDU (its CRC already in) to the 192 interleaved bits. */
void wale_pdu_to_interleaved(const uint8_t pdu[WALE_PDU_OCTETS], uint8_t out[WALE_CODED_BITS]);

/* ── Symbols ───────────────────────────────────────────────────────── */

/* G.5.1.7.2: the Deep data scrambler's 159-bit register. */
typedef struct {
    uint8_t bits[WALE_DEEP_SCRAMBLER_BITS];
} wale_deep_scrambler;

void    wale_deep_scrambler_reset(wale_deep_scrambler *s);
/* The next scrambling symbol: tri() of the standard. */
uint8_t wale_deep_scrambler_next(wale_deep_scrambler *s);

/* G.5.1.8.3.2: the Fast data scrambler, 9 bits, bit k the cell x^k. */
typedef struct {
    uint16_t state;
} wale_fast_scrambler;

void    wale_fast_scrambler_reset(wale_fast_scrambler *s);
/* The symbol for the next data symbol, then the 3 shifts after it. The
 * symbol is 4 x^2 + 2 x^1 + x^0 (WALE-PLAN 9, point 1). */
uint8_t wale_fast_scrambler_next(wale_fast_scrambler *s);

/* G.5.1.7.1 and G.5.1.8.2: a preamble into sym; returns its symbols.
 * waveform is WALE_WAVEFORM_DEEP or _FAST; more is the M bit (more than one
 * PDU follows); counter is Deep's, the preambles left after this one (0 to
 * WALE_DEEP_COUNTER_MAX; Fast ignores it). */
size_t wale_preamble(uint8_t *sym, int waveform, bool more, unsigned counter);

/* G.5.1.7.2: one PDU's 192 interleaved bits as Deep WALE data, 3072
 * symbols, the scrambler running on. */
size_t wale_deep_pdu(uint8_t *sym, const uint8_t il[WALE_CODED_BITS], wale_deep_scrambler *s);

/* G.5.1.8.3: one PDU's interleaved bits as Fast WALE data: U K U K, 256
 * symbols, after the K that follows the preamble. The scrambler starts
 * again at each 96-symbol data block U, as recordings of other
 * implementations do (WALE-PLAN 9, point 2), and the K blocks are shared:
 * the K closing one PDU opens the next. */
size_t wale_fast_pdu(uint8_t *sym, const uint8_t il[WALE_CODED_BITS]);
/* The Fast probe block K, 32 symbols. */
size_t wale_fast_k(uint8_t *sym);

/* G.5.1.5 and G.5.1.4: capture probe blocks (96 symbols each) and TLC
 * blocks (32 each, walking round Table G-VI). */
size_t wale_capture_blocks(uint8_t *sym, unsigned blocks);
size_t wale_tlc_blocks(uint8_t *sym, unsigned blocks);

/* ── A transmission ────────────────────────────────────────────────── */

typedef struct {
    int      waveform;        /* WALE_WAVEFORM_DEEP or _FAST */
    unsigned capture_blocks;  /* an asynchronous call: capture probe blocks; 0: none */
    unsigned tlc_blocks;      /* otherwise TLC blocks, 0 or more */
} wale_tx_opts;

/* The symbols of one transmission: TLC or the capture probe, one
 * preamble, then the PDUs (their CRCs already in). Returns the symbol
 * count, or 0 if it would not fit in max or the arguments are wrong. */
size_t wale_tx_symbols(const wale_tx_opts *o, const uint8_t (*pdus)[WALE_PDU_OCTETS],
                       size_t n_pdus, uint8_t *sym, size_t max);
/* How many symbols that will be. */
size_t wale_tx_symbol_count(const wale_tx_opts *o, size_t n_pdus);

/* ── The modulator ─────────────────────────────────────────────────── */

/* G.5.1.3 and G.5.1.9: n 8PSK symbols, RRC-shaped (roll-off 0.35), on the
 * 1800 Hz subcarrier at WALE_TX_RATE, real audio at WALE_TX_LEVEL. Writes
 * wale_modulated_len(n) samples, the filter's run-in and run-out
 * included; returns that, or 0 if max is short. */
size_t wale_modulated_len(size_t n);
size_t wale_modulate(const uint8_t *sym, size_t n, float *out, size_t max);

#endif
