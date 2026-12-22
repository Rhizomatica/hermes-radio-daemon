/* wale_audio - WALE on radiod's 8 kHz audio (modem_audio): a rational
 * resampler, 8 kHz up to the receiver's 9600 Hz (6:5) and the modulator's
 * 48 kHz down to 8 kHz (1:6), and a whole transmission rendered at 8 kHz.
 * 2400 symbols/s does not divide 8 kHz, so the modem runs at its own rates
 * behind these (docs/WALE-PLAN.md section 4).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WALE_AUDIO_H
#define WALE_AUDIO_H

#include <stddef.h>
#include <stdint.h>

#include "wale_tx.h"

#define WALE_AUDIO_RATE  8000      /* modem_audio's */

typedef struct wale_resampler wale_resampler;

/* in_rate * up / down = the output's rate; the low-pass runs at
 * in_rate * up, cut at cutoff_hz. NULL on a bad argument or no memory. */
wale_resampler *wale_resampler_new(unsigned up, unsigned down, double in_rate, double cutoff_hz);
void wale_resampler_free(wale_resampler *r);
/* Resample n samples; writes at most max (n * up / down + 1 suffice);
 * returns how many. */
size_t wale_resample(wale_resampler *r, const float *in, size_t n, float *out, size_t max);
/* Samples of delay the filter adds, at the output's rate. */
double wale_resampler_delay(const wale_resampler *r);

/* The receiver's input from modem_audio: 8 kHz up to WALE_RX_RATE. */
wale_resampler *wale_rx_resampler_new(void);

/* A transmission at 8 kHz, ready for modem_audio: the symbols of
 * wale_tx_symbols, modulated, down to 8 kHz, scaled so its peak is
 * peak (of full scale), then tail_ms of silence. Returns the samples
 * (malloc'd, *n_out of them), or NULL. */
int16_t *wale_render_8k(const wale_tx_opts *o, const uint8_t (*pdus)[WALE_PDU_OCTETS], size_t n_pdus,
                        double peak, unsigned tail_ms, size_t *n_out);

#endif
