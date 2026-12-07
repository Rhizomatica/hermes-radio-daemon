/* fm_audio - the audio side of the sBitx FM path: what goes into the FM
 * modulator and what comes out of the discriminator.
 *
 * Two kinds of profile, told apart by operating_mode:
 *
 *  - data (loopback or external DSP: Mercury and other modems) is flat:
 *    20 Hz to 3.5 kHz within a fraction of a dB, TX and RX, with no limiter
 *    and no gain that moves. A modem's full-scale sample is the profile's
 *    peak deviation, never more.
 *  - voice (the mic) is 300 Hz to 3 kHz, with a deviation limiter after the
 *    pre-emphasis, as every FM rig's mic path has.
 *
 * Emphasis is the standard 750 us (+6 dB/octave from 212 Hz), the TX
 * pre-emphasis and the RX de-emphasis exact inverses, so two sBitx are flat
 * end to end either way. TX and RX are set apart, per profile
 * (fm_tx_emphasis, fm_rx_emphasis), because rigs differ: some FM-D modes
 * de-emphasise on RX but send flat. Both are on by default for voice and
 * off for data.
 *  - The RX de-emphasis is normalised at 1 kHz, the reference FM rigs give
 *    their deviation at, so a rig's 1 kHz at the peak deviation reads
 *    FM_RX_LEVEL_AT_DEVIATION, as it does with no emphasis.
 *  - The TX pre-emphasis is normalised at 1 kHz for voice too (its limiter
 *    holds the boosted highs). Data normalises it at the top of the data
 *    band instead, so a modem's full scale never goes past the peak
 *    deviation; two sBitx with both on are then flat end to end, but
 *    FM_DATA_EMPHASIS_LOSS_DB down.
 *
 * Units: the TX output is fmmod_fc()'s input (phase step / pi: a sample of
 * x deviates x * fs / 2 Hz); the RX input is fmdemod_quadri_cf()'s output
 * (FM_DISCRIMINATOR_K times the sine of the phase step, so
 * FM_DISCRIMINATOR_K * 2 pi f / fs for small steps).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef FM_AUDIO_H
#define FM_AUDIO_H

#include <stdbool.h>
#include <stddef.h>

/* Peak deviation by default: 5 kHz for voice (25 kHz channels, what FM
 * voice rigs use on 10 m); 2.5 kHz for data, so a 12.5 kHz channel holds
 * it (Carson: 2 x (2.5 + 3.5) = 12 kHz, inside the +-6 kHz RF filter). */
#define FM_DEVIATION_VOICE_DEFAULT_HZ 5000
#define FM_DEVIATION_DATA_DEFAULT_HZ  2500
/* The deviations a profile may set: below 500 Hz the audio is in the
 * noise, above 8 kHz it is past what the +-bpf_high RF filter keeps. */
#define FM_DEVIATION_MIN_HZ 500
#define FM_DEVIATION_MAX_HZ 8000

/* The emphasis time constant: 750 us, the zero at 212 Hz. */
#define FM_EMPHASIS_TAU_S 750e-6
/* Where the pre-emphasis stops rising (its pole), far above the audio so
 * the band sees a plain +6 dB/octave; the de-emphasis has its zero here. */
#define FM_EMPHASIS_SHELF_HZ 20000.0
/* Voice TX and every RX normalise the emphasis here: rigs give their
 * deviation at 1 kHz. */
#define FM_EMPHASIS_REF_HZ 1000.0
/* Data TX normalises it at FM_DATA_TOP_HZ instead, this much under the
 * 1 kHz reference: 20 log10(|1 + j 2 pi 3500 tau| / |1 + j 2 pi 1000 tau|). */
#define FM_DATA_EMPHASIS_LOSS_DB 10.7

/* Data: flat from a DC block at 20 Hz (the discriminator reads a frequency
 * offset as DC) to a 4th-order Butterworth low-pass at 5 kHz, which is
 * -0.24 dB at 3.5 kHz, the top of the band a modem uses (Mercury: 94 to
 * 2844 Hz). The emphasis, when on, is normalised at that top. */
#define FM_DATA_HIGHPASS_HZ 20.0
#define FM_DATA_LOWPASS_HZ  5000.0
#define FM_DATA_TOP_HZ      3500.0

/* Voice: a 2nd-order high-pass at 300 Hz (keeps the low end, and any
 * sub-audible tone, out) and a 4th-order low-pass at 3 kHz, after the
 * limiter on TX so its clipping stays in the channel. */
#define FM_VOICE_HIGHPASS_HZ 300.0
#define FM_VOICE_LOWPASS_HZ  3000.0

/* csdr's fmdemod_quadri_cf() scales its output by this (fmdemod_quadri_K
 * in libcsdr.c, not exported); test_fm_audio checks it. */
#define FM_DISCRIMINATOR_K 0.340447550238101

/* The RX audio level of a signal at the profile's peak deviation: half of
 * full scale, so a louder station or the noise of a weak one has 6 dB
 * before the clip. */
#define FM_RX_LEVEL_AT_DEVIATION 0.5
/* The RX audio is clipped here only so it fits the codec's integers. */
#define FM_RX_CLIP 1.0f

/* A carrier is in the channel when |iq|^2 hardly moves: FM's envelope is
 * constant, noise's is not. Over a block, the variance of |iq|^2 over its
 * mean squared is 1 for noise alone, and (2 snr + 1) / (snr + 1)^2 for a
 * carrier at snr (linear): 0.17 at 10 dB, under this. Below 10 dB the
 * discriminator clicks anyway. */
#define FM_CARRIER_ENVELOPE_VAR 0.2

typedef struct {
    double b0, b1, b2, a1, a2;
    double z1, z2;
} fm_biquad;

typedef struct {
    /* what it was set up for */
    bool     voice;
    bool     emphasis;
    unsigned deviation_hz;
    unsigned rate;
    double   full_scale;   /* TX: the input's full scale; RX: 0 */
    /* the chain: emphasis, high-pass, then two low-pass sections */
    fm_biquad emph;
    fm_biquad hp;
    fm_biquad lp[2];
    double    gain;        /* full-scale input to the output's scale */
    double    limit;       /* TX voice: the limiter's level, 0 = none */
    /* RX, since the last fm_audio_rx_stats(), over the blocks run with a
     * carrier: samples clipped at FM_RX_CLIP, the largest before the clip,
     * and how many samples were counted */
    unsigned  clipped;
    float     peak;
    size_t    counted;
} fm_audio;

/* Set f up for the TX (modulator input) or RX (discriminator output) of a
 * profile at rate, and clear its state; nothing is redone when they
 * are what f was set up for. full_scale is the TX input's full-scale
 * sample (TX_AUDIO_LIMIT for a modem's loopback, 1.0 for the mic); RX
 * ignores it. The deviation is clamped to FM_DEVIATION_MIN..MAX_HZ.
 * A zeroed fm_audio is "set up for nothing", so the first call designs. */
void fm_audio_tx_setup(fm_audio *f, bool voice, bool emphasis, unsigned deviation_hz,
                       unsigned rate, double full_scale);
void fm_audio_rx_setup(fm_audio *f, bool voice, bool emphasis, unsigned deviation_hz,
                       unsigned rate);

/* Run n samples through, in place allowed. RX counts its clipping and
 * peak only when carrier is set (fm_audio_carrier()): with noise alone the
 * discriminator spikes past any level. */
void fm_audio_tx(fm_audio *f, const float *in, float *out, size_t n);
void fm_audio_rx(fm_audio *f, const float *in, float *out, size_t n, bool carrier);

/* Whether n IQ samples (interleaved I, Q: the discriminator's input) hold a
 * carrier at least 10 dB over the noise (FM_CARRIER_ENVELOPE_VAR). */
bool fm_audio_carrier(const float *iq, size_t n);

/* RX, over the samples with a carrier since the last call: how many were
 * counted, how many clipped, and the peak (before the clip, in units of
 * the output); then all cleared. With no de-emphasis the peak over
 * FM_RX_LEVEL_AT_DEVIATION is the far end's peak deviation over the
 * profile's: past 1 / FM_RX_LEVEL_AT_DEVIATION it clips. */
void fm_audio_rx_stats(fm_audio *f, size_t *counted, unsigned *clipped, float *peak);

/* The deviation a profile asks for, or the default for its kind when it
 * asks for none (0). */
unsigned fm_audio_deviation(bool voice, unsigned configured_hz);

/* The chain's gain at freq_hz, as a ratio (for tests and the log). */
double fm_audio_response(const fm_audio *f, double freq_hz);

#endif
