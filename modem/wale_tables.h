/* wale_tables - the fixed tables of 4G ALE (WALE), MIL-STD-188-141D
 * Appendix G, as phase 0 of docs/WALE-PLAN.md.
 *
 * Every table here is typed from the standard. Its printed pages 304-306
 * and 309-312 are scanned images, as are Figures G-7 (page 303) and G-10
 * (page 311); pages 307 and 308 are text. Each table on a scan was
 * read twice: once by eye from a 400 dpi render, and once by OCR
 * (tesseract) of the same render. Every difference was settled on the
 * zoomed image: the OCR read some 7s as 1s, 0s and a 5 as 9s, and ran some
 * digits together.
 * tests/modem/test_wale_tables checks what has structure (the Walsh sets,
 * the probe block, the preambles) against the rule it follows. The rest
 * (TLC, capture probe, preamble scrambler) is random-looking and rests on
 * the two readings. docs/WALE-PLAN.md section 9 lists what the standard
 * leaves open.
 *
 * Symbols are 8PSK symbol numbers, 0-7: symbol n is exp(j n pi / 4)
 * (Table G-V).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WALE_TABLES_H
#define WALE_TABLES_H

#include <stdint.h>

/* G.5.1.3: 8PSK on an 1800 Hz subcarrier at 2400 symbols/s, both within
 * 10 ppm. */
#define WALE_SUBCARRIER_HZ   1800
#define WALE_SYMBOL_RATE     2400
#define WALE_PSK_ORDER       8
/* G.5.1.9: a root raised cosine with 35 % roll-off is recommended. */
#define WALE_RRC_ROLLOFF     0.35

/* G.5.2: a PDU is 96 bits (protocol 3, protocol-specific 5, payload 72,
 * CRC 16), coded at rate 1/2 to 192 (G.5.1.1). */
#define WALE_PDU_BITS        96
#define WALE_CODED_BITS      192

/* G.5.1.1: constraint length 9, rate 1/2, full tail biting. In Figure G-7
 * the input enters the x^8 cell, so the cell x^k holds the input delayed
 * by 8 - k. As masks of those delays (bit d: the input d bits ago):
 *   b0, T1 = x^8 + x^6 + x^5 + x^4 + 1: delays 0, 2, 3, 4, 8
 *   b1, T2 = x^8 + x^7 + x^6 + x^5 + x^3 + x + 1: delays 0, 1, 2, 3, 5, 7, 8
 * b0 is taken first. */
#define WALE_CONV_K          9
#define WALE_CONV_T1_DELAYS  0x11Du
#define WALE_CONV_T2_DELAYS  0x1AFu

/* G.5.1.2: coded bit n is loaded at (n * 25) mod 192; the array is sent
 * from location 0. */
#define WALE_INTERLEAVE_STEP 25

/* G.5.2.2: CRC-16, x^16 + x^15 + x^12 + x^11 + x^8 + x^6 + x^3 + 1, the
 * register preset to all ones and the CRC inverted before it is sent. Its
 * MSB goes into the LSB of the CRC field's first octet, so it is sent
 * first. */
#define WALE_CRC_POLY        0x9949u
#define WALE_CRC_INIT        0xFFFFu

/* G.5.1.4, Table G-VI: TLC blocks are 32 symbols each, taken in turn from
 * this table, starting at tlc[0] and wrapping around. */
#define WALE_TLC_BLOCK       32
#define WALE_TLC_LEN         256
extern const uint8_t wale_tlc[WALE_TLC_LEN];

/* G.5.1.5, Table G-VII: one capture probe block. */
#define WALE_CAPTURE_LEN     96
extern const uint8_t wale_capture[WALE_CAPTURE_LEN];

/* G.5.1.6, Table G-VIII: preamble di-bits as 32-chip Walsh sequences of
 * symbols 0 and 4. The normal sets repeat a 4-chip sequence 8 times; the
 * exceptional sets (the last four di-bits) repeat an 8-chip one 4 times.
 * Each chip of a 32-chip sequence is added modulo 8 to the same position
 * of wale_preamble_scramble. */
#define WALE_WALSH_CHIPS     32
#define WALE_NORMAL_LEN      4
#define WALE_EXCEPTIONAL_LEN 8
extern const uint8_t wale_walsh_normal[4][WALE_NORMAL_LEN];
extern const uint8_t wale_walsh_exceptional[4][WALE_EXCEPTIONAL_LEN];
extern const uint8_t wale_preamble_scramble[WALE_WALSH_CHIPS];   /* nScramble */

/* The preambles' fixed di-bits, the last one sent last; then four
 * exceptional di-bits: the waveform (WALE_WAVEFORM_*), the M bit (more
 * PDUs follow), and two more (Deep: the preamble counter, C1 then C0;
 * Fast: 0, 0). Fast's fixed di-bits are Deep's last five. */
#define WALE_DEEP_FIXED      14
#define WALE_FAST_FIXED      5
#define WALE_EXCEPTIONAL     4
#define WALE_WAVEFORM_DEEP   0
#define WALE_WAVEFORM_FAST   1
extern const uint8_t wale_deep_preamble_fixed[WALE_DEEP_FIXED];
extern const uint8_t wale_fast_preamble_fixed[WALE_FAST_FIXED];

/* G.5.1.7.2, Table G-IX: Deep WALE data. The four coded bits, the first
 * from the interleaver as the MSB, pick a 16-chip sequence; it is sent 4
 * times (64 chips), each chip added modulo 8 to a symbol of the 159-bit
 * scrambler below. */
#define WALE_DEEP_WALSH_LEN  16
#define WALE_DEEP_WALSH_REPEAT 4
extern const uint8_t wale_deep_walsh[16][WALE_DEEP_WALSH_LEN];

/* G.5.1.7.2: the Deep WALE data scrambler, a 159-bit shift register with
 * one tap after bit 31. It is set to this state at the start of each
 * transmission and runs on through all its PDUs. It is shifted 16 times
 * per symbol; the symbol is (bit2 << 2) + (bit1 << 1) + bit0. (The page
 * is text, not a scan.) */
#define WALE_DEEP_SCRAMBLER_BITS  159
#define WALE_DEEP_SCRAMBLER_TAP   31
#define WALE_DEEP_SCRAMBLER_SHIFTS 16
extern const uint8_t wale_deep_scrambler_init[WALE_DEEP_SCRAMBLER_BITS];

/* G.5.1.8: Fast WALE. After the preamble, K, 96 data symbols, K, 96 data
 * symbols, K (Figure G-9); K is the 16-symbol probe sent twice, not
 * scrambled. Data bits are BPSK as 8PSK symbols 0 and 4 (Table G-X). */
#define WALE_FAST_PROBE_LEN    16
#define WALE_FAST_PROBE_REPEAT 2
#define WALE_FAST_DATA_BLOCK   96
extern const uint8_t wale_fast_probe[WALE_FAST_PROBE_LEN];

/* G.5.1.8.3.2, Figure G-10: the Fast WALE data scrambler, x^9 + x^4 + 1,
 * nine cells set to 0 0 0 0 0 0 0 0 1 (the 1 in the last cell, x^0) at the
 * start of each data frame, which is each 96-symbol data block (WALE-PLAN
 * 9, point 2). The feedback (the last cell XOR the x^4 tap) enters the
 * first cell. Its symbol is the outputs at x^2, x^1 and x^0, x^2 the MSB
 * (the figure draws them in that order; recordings agree). It is shifted
 * 3 times after each data symbol. */
#define WALE_FAST_SCRAMBLER_BITS   9
#define WALE_FAST_SCRAMBLER_INIT   0x001u   /* bit k: the cell x^k */
#define WALE_FAST_SCRAMBLER_SHIFTS 3

#endif
