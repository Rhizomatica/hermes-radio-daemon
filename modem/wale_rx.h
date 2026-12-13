/* wale_rx - the 4G ALE (WALE) receiver, MIL-STD-188-141D Appendix G:
 * capture probe and preamble detection for both waveforms, Deep WALE's
 * Walsh demodulation, Fast WALE's channel estimate and equaliser, the
 * tail-biting Viterbi decoder and the CRC. Phase 2 of docs/WALE-PLAN.md;
 * the transmit side is wale_tx.h.
 *
 * Audio goes in as real samples at WALE_RX_RATE (4 samples a symbol), the
 * 1800 Hz subcarrier at the nominal place; events come out through a
 * callback, from the thread that feeds the audio.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WALE_RX_H
#define WALE_RX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wale_tables.h"
#include "wale_tx.h"

/* The receiver's input rate: 4 samples a symbol. */
#define WALE_RX_SPS   4
#define WALE_RX_RATE  (WALE_SYMBOL_RATE * WALE_RX_SPS)

typedef enum {
    WALE_RX_PROBE,      /* a capture probe started: a call is coming */
    WALE_RX_PDU,        /* a PDU, decoded (crc_ok says whether it checks) */
} wale_rx_kind;

typedef struct {
    wale_rx_kind kind;
    uint64_t sample;        /* input sample where it starts (the preamble, or the probe) */
    double freq_hz;         /* the carrier's offset from 1800 Hz (a PDU's; 0 for a probe) */
    double snr_db;          /* in 3 kHz, from the known symbols (a PDU's; 0 for a probe) */
    /* WALE_RX_PDU only */
    int waveform;           /* WALE_WAVEFORM_DEEP or _FAST */
    bool more;              /* the preamble's M bit */
    unsigned counter;       /* Deep's preamble counter */
    unsigned index;         /* the PDU's place in its transmission, from 0 */
    uint8_t pdu[WALE_PDU_OCTETS];
    bool crc_ok;
} wale_rx_event;

typedef void (*wale_rx_cb)(const wale_rx_event *ev, void *user);

typedef struct wale_rx wale_rx;

wale_rx *wale_rx_new(wale_rx_cb cb, void *user);
void wale_rx_free(wale_rx *rx);

/* Feed n samples at WALE_RX_RATE. Events are reported from inside. */
void wale_rx_feed(wale_rx *rx, const float *x, size_t n);

/* Feed silence long enough to finish anything under way (end of a file). */
void wale_rx_flush(wale_rx *rx);

/* The input from sample `from` on (counted from the first sample fed) is
 * another channel's, or the channel's again after our own transmission:
 * what is under way is dropped, and the search starts afresh there. A
 * probe, or a preamble whose shared part (Fast's whole preamble, Deep's
 * last 9 Walsh symbols) is only partly in the new audio, is not reported;
 * a Deep preamble that began before `from` is, read from `from` on, so its
 * event's sample may be earlier than `from`. The probe heard before does
 * not hold back the next report. */
void wale_rx_retune(wale_rx *rx, uint64_t from);

/* ── Blocks, exposed for the tests ─────────────────────────────────── */

/* Soft tail-biting Viterbi decoding of the K = 9 code: soft[n] for coded
 * bit n (before interleaving), positive for a 1. Writes the 96 PDU bits in
 * the order sent. */
void wale_viterbi(const float soft[WALE_CODED_BITS], uint8_t bits[WALE_PDU_BITS]);

/* Soft values of the 192 interleaved bits, in the order sent, to the PDU
 * octets (deinterleave, decode, pack); returns whether the CRC checks. */
bool wale_decode_soft(const float il_soft[WALE_CODED_BITS], uint8_t pdu[WALE_PDU_OCTETS]);

#endif
