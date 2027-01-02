/*
 * sBitx controller
 *
 * Copyright (C) 2023-2024 Rafael Diniz, Ashhar Farhan and Fadi Jerji
 * Authors: Rafael Diniz <rafael@rhizomatica.org>
 *          Fadi Jerji <fadi.jerji@rhizomatica.org>
 *          Ashhar Farhan <afarhan@gmail.com>
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3, or (at your option)
 * any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this software; see the file COPYING.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street,
 * Boston, MA 02110-1301, USA.
 *
 * Based on https://github.com/afarhan/sbitx/blob/main/sbitx.c and Jerji's
 * code
 */

#define _GNU_SOURCE             /* sched_getcpu, CPU_SET, pthread_attr_setaffinity_np */
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <alsa/asoundlib.h>
#include <complex.h>
#include <fftw3.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sched.h>
#include <string.h>
#include <time.h>
#include <unistd.h>


#define USE_FFTW
#define LIBCSDR_GPL
#include <fft_fftw.h>
#include <libcsdr.h>
#include <libcsdr_gpl.h>
#include "fm_audio.h"
#include "ssb_response.h"
#include <specbleach_denoiser.h>

#include "upsample2.h"
#include "stream_resampler.h"


#include "sbitx_dsp.h"
#include "cfg_utils.h"
#include "dstar_clock_cal.h"
#include "radiod_cpus.h"
#include "sbitx_core.h"
#include "sbitx_alsa.h"
#include "sbitx_buffer.h"
#include "ring_buffer.h"
#include "sbitx_radae.h"
#include "sbitx_drm.h"
#include "sbitx_ft8.h"
#include "js8_worker.h"
#include "js8_tx.h"
#include "js8_station.h"
#include "sbitx_cw.h"
#include "sbitx_rtty.h"
#include "sbitx_txcal.h"
#include "sbitx_dstar.h"
#include "dstar_voice.h"
#include "digi_log.h"
#include "rx_denoise.h"
#include "cessb.h"
#include "radiod_log.h"

#define LOG_C "dsp"
#include <sys/time.h>
#include <mbelib-neo/mbelib.h>

// set 0 for production
#ifndef DEBUG_DSP_
#define DEBUG_DSP_ 0
#endif

 // we read the mode sample format from here
extern snd_pcm_format_t format;

extern _Atomic bool shutdown_;

static radio *radio_h_dsp;


#define MAX_BINS 2048
#define TUNED_BINS 512

#define MAX_SAMPLE_VALUE 8388607.0 // (2 ^ 23) - 1,  signed(?) 24 bits packed in a SIGNED 32 LE

/* The TX output's scale before the drive (sbitx_txcal.h), per kind of
 * signal, so that each one's peaks reach full scale: what a steady tone at
 * TX_AUDIO_LIMIT gives through the voice path at the voice scale. At power
 * 100 that is the PA's peak power on the band. Measured with the TX peak
 * report (tx_peak) on an sBitx at 7.05 MHz:
 * - the full-scale tone read 1.00 at TX_SCALE_VOICE;
 * - RADE V2 (speech, encrypted, its OFDM after RADE's clipper) read 0.331 at
 *   the 720 it had, so 720 / 0.331;
 * - D-STAR (its GMSK through the FM modulator, constant envelope) read 0.308
 *   at the 580 it had, so 580 / 0.308. */
#define TX_SCALE_VOICE  4000.0
#define TX_SCALE_RADE   2175.0
#define TX_SCALE_DSTAR  1883.0

/* The voice chain's audio limiter (tx_process_chain), and so the envelope a
 * steady full-scale tone gives: every mode's full scale, and controlled-
 * envelope SSB's ceiling. At 100 % a mode's peaks reach what this tone
 * gives, the PA's peak (sbitx_txcal.h). */
#define TX_AUDIO_LIMIT   0.95
/* The DSP's sample rate, and the TX power calibration's tone: inside any
 * voice profile's passband. */
#define TX_RATE_HZ       96000.0
#define TX_CAL_TONE_HZ   1000.0
/* The tone the FT8 and JS8 encoders write peaks at 1. */
#define DIGI_UNIT_TONE_PEAK 1.0f
/* The peak of vfo_read()'s sine (vfo_init_phase_table): 2^30. */
#define VFO_TONE_PEAK    1073741824.0

/* The TX peak report of the over (radio.h, tx_peak_*): reset as it keys,
 * and counted from TX_PEAK_SETTLE_BLOCKS blocks in, once the filter has
 * settled: its start-up ringing put a full-scale tone at 1.057. */
#define TX_PEAK_SETTLE_BLOCKS 2
static uint32_t tx_over_blocks;
/* The TX filter's peak gain, for the full scale: set where the filter is
 * tuned (dsp_set_filters), not per block. */
static _Atomic double tx_filter_peak_gain;
/* The FM carrier's amplitude: the full-scale tone's peak, which a real
 * tone puts half into the complex half the filter keeps (see the FM TX). */
#define FM_TX_CARRIER_SCALE (TX_AUDIO_LIMIT / 2.0f)

/* The FM audio chains run at the DSP's rate. */
#define FM_AUDIO_RATE_HZ 96000u

/* A profile's TX or RX emphasis (FM_EMPHASIS_*): as set, or on for voice
 * and off for data. */
static bool fm_emphasis_on(uint16_t e, bool voice)
{
    return e == FM_EMPHASIS_DEFAULT ? voice : e == FM_EMPHASIS_ON;
}

/* FM RX clipping on a carrier (noise alone always clips) is logged at most
 * this often, and only when it happened: the far end deviates past
 * 1 / FM_RX_LEVEL_AT_DEVIATION of the profile's fm_deviation. */
#define FM_RX_CLIP_REPORT_S 5
#define FM_RX_CLIP_REPORT_BLOCKS (FM_RX_CLIP_REPORT_S * FM_AUDIO_RATE_HZ / (MAX_BINS / 2))
static double   tx_over_peak_fs;
static double   tx_over_peak_codec;
static uint32_t tx_over_clipped;


fftw_complex *fft_freq;
fftw_complex *fft_time;
fftw_complex *fft_out;		// holds the incoming samples in freq domain (for rx as well as tx)
fftw_complex *fft_in;			// holds the incoming samples in time domain (for rx as well as tx)
fftw_complex *fft_m;			// holds previous samples for overlap and discard convolution
fftw_complex *buffer_filter;  // holds filter fft
fftw_plan plan_fwd, plan_tx, plan_rev;
fftw_plan fwd_filter_plan, rev_filter_plan;

static struct filter *rx_filter;	// rx convolution filter
static struct filter *tx_filter;	// tx convolution filter
/* Controlled-envelope SSB (cessb.h) on mic voice, with main:tx_cessb_db.
 * It works on the complex envelope, so the sideband-filtered spectrum is
 * also taken back to time unrotated (cessb_plan into cessb_env) and mixed
 * up to the IF in time instead: TUNED_BINS of MAX_BINS is a quarter of the
 * rate, the mixer j^n (n from the block start, a multiple of 4). Made
 * only when tx_cessb_db is set (it is read once, at start-up). cessb_h is
 * the block's copy of the TX filter with the other sideband's half zeroed,
 * as fft_out is; cessb_was_on says whether the last block went through it,
 * so it starts from reset filters whenever it starts within an over. */
static cessb        *tx_cessb;
static fftw_complex *cessb_env;
static fftw_plan     cessb_plan;
static double complex cessb_h[MAX_BINS];
static bool          cessb_was_on;

struct vfo tone; // vfo

_Atomic bool tx_starting = false;
_Atomic bool rx_starting = false;

// RADAE digital voice context
static radae_context radae_ctx;
static _Atomic bool radae_tx_active = false;

// See sbitx_dsp.h for contract; kept out-of-line here because radae_ctx
// is deliberately file-private.  We also require radae_tx_active so
// we don't signal into a pipeline that never ran any speech (first
// PTT in a fresh DV session would otherwise emit a bogus EOO).
/* 96 kHz TX modem samples waiting in the RADE FIFO, and a pending flush of
 * the resamplers after the EOO (see dsp_process_digital_voice_tx). */
static _Atomic int radae_tx_fifo_n = 0;
static _Atomic bool radae_tx_flush = false;

unsigned dsp_radae_tx_wait_drained(unsigned max_ms)
{
    unsigned waited = 0;
    for (; waited < max_ms && (!radae_tx_drained(&radae_ctx) || radae_tx_fifo_n > 0 ||
                               radae_tx_flush); waited += 5)
        usleep(5000);
    return waited;
}

bool dsp_radae_tx_emit_eoo_if_dv(void)
{
    if (!radae_tx_active)
        return false;
    if (!radio_h_dsp ||
        !radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].digital_voice)
        return false;
    if (!radae_tx_emit_eoo(&radae_ctx))
        return false;
    radae_tx_flush = true;       /* the EOO's tail sits in the filter look-ahead */
    return true;
}

void dsp_radae_tx_end_over(void)
{
    if (!radae_tx_active)
        return;
    radae_tx_stop(&radae_ctx);
    radae_tx_active = false;
}

// Buffers for RADAE sample rate conversion
static float radae_speech_out[2048];    // 16kHz speech output
static float radae_modem_iq[4096];      // 8kHz complex IQ (interleaved I,Q)
static double radae_baseband_i[2048];   // 96kHz I component (complex IQ, upsampled)
static double radae_baseband_q[2048];   // 96kHz Q component (complex IQ, upsampled)

/* RADE rate conversion. The old per-block linear resamplers took 170 speech
 * and 85 modem samples from each 1024-sample block (1024 is not a multiple
 * of 6 or 12): 15937.5 / 7968.75 Hz instead of 16 / 8 kHz. They stretched
 * time inside every block, had no anti-alias filter, and left 4 zero
 * samples at the end of every TX modem block and every RX speech block.
 * These keep their state across blocks; FIFOs hand out whole blocks. */
enum { RADAE_CHUNK = 256, RADAE_FIFO = 1024 + RADAE_CHUNK * 12 + 64 };
static stream_resampler radae_tx_speech_rs;   /* 96k -> 16k */
static stream_resampler radae_tx_i_rs, radae_tx_q_rs;   /* 8k -> 96k */
static stream_resampler radae_rx_i_rs, radae_rx_q_rs;   /* 96k -> 8k */
static stream_resampler radae_rx_speech_rs;   /* 16k -> 96k */
static bool radae_rs_ready = false;
static float radae_tx_fifo_i[RADAE_FIFO], radae_tx_fifo_q[RADAE_FIFO];
static float radae_rx_fifo[RADAE_FIFO];
static int radae_rx_fifo_n = 0;

/* With no decoded speech for this long the over has ended (the decoder
 * plays muted overs as zeros, so speech stops only without sync), and the
 * 16k -> 96k resampler drops what it holds of the last over's end: kept,
 * it played as a ~3 ms click at the start of the next over.  Well above a
 * RADE modem frame (120 ms), the longest gap between bursts of speech. */
#define RADAE_RX_IDLE_RESET_S   0.5
#define RADAE_RX_DSP_RATE       96000   /* the sBitx DSP's sample rate */
static uint32_t radae_rx_idle = 0;      /* samples with no speech, to the reset */

static bool radae_rs_init(void)
{
    if (radae_rs_ready)
        return true;
    radae_rs_ready =
        stream_resampler_init(&radae_tx_speech_rs, 1, 6, 0.015f) &&
        stream_resampler_init(&radae_tx_i_rs, 12, 1, 0.01f) &&
        stream_resampler_init(&radae_tx_q_rs, 12, 1, 0.01f) &&
        stream_resampler_init(&radae_rx_i_rs, 1, 12, 0.01f) &&
        stream_resampler_init(&radae_rx_q_rs, 1, 12, 0.01f) &&
        stream_resampler_init(&radae_rx_speech_rs, 6, 1, 0.015f);
    return radae_rs_ready;
}

static dcblock_preserve_t rx_dc_state = {0.0f, 0.0f};
static dcblock_preserve_t tx_dc_state = {0.0f, 0.0f};

/* The receiver's noise reduction, as on the Hamlib rigs (rx_denoise.h). */
static rx_denoise nr_rx;

static void tx_process_chain(float *audio_buf, int n);

static float rx_float_buf[1024];
static float rx_float_out[1024];

typedef struct {
    float b0, b1, b2, a1, a2;
    float z1, z2;
} biquad;

static biquad tx_eq_lowshelf;
static biquad tx_eq_peaking;
static biquad tx_eq_highshelf;
static biquad tx_preemp;
static bool tx_eq_init_done = false;

static float tx_comp_env;
static bool tx_comp_init_done = false;

static float fm_last_phase = 0.0f;
/* The FM audio chains (fm_audio.h), set up from the profile each block. */
static fm_audio fm_rx_audio;
static fm_squelch fm_rx_squelch;
static fm_audio fm_tx_audio;
static complexf fm_last_iq = {0.0f, 0.0f};
static float *fm_demod_temp = NULL;
static bool fm_demod_ready = false;
static float fm_audio_buf[2048];

static float tx_float_buf[1024];
static float tx_float_out[1024];

/* 48 kHz loopback -> 96 kHz TX interpolator, history kept across blocks */
static upsample2 loop_up;
static bool loop_up_ready = false;

/* Test dump hooks: the dump runs while the trigger file exists and closes
 * as soon as it is removed. Returns the (possibly new or closed) file.
 * Hooks that only ever opened wrote until radiod restarted. */
static FILE *dump_follow_trigger(FILE *fp, const char *trigger, const char *path, const char *name)
{
    bool want = access(trigger, F_OK) == 0;
    if (fp == NULL && want) {
        fp = fopen(path, "wb");
        if (fp)
            HLOGI(LOG_C, "%s dump: writing %s", name, path);
    } else if (fp != NULL && !want) {
        fclose(fp);
        fp = NULL;
        HLOGI(LOG_C, "%s dump closed", name);
    }
    return fp;
}

static void maybe_dump_tx_modem_iq(const float *iq_samples, int n_complex_samples)
{
    static FILE *dump_fp = NULL;

    if (!iq_samples || n_complex_samples <= 0)
        return;

    dump_fp = dump_follow_trigger(dump_fp, "/tmp/radae_tx_dump", "/tmp/tx_clip.cf32",
                                  "RADAE TX (complex)");
    if (!dump_fp)
        return;

    fwrite(iq_samples, sizeof(float), (size_t)n_complex_samples * 2U, dump_fp);
}

// Digital voice TX preparation using RADAE.
//
// Loads fft_in (and fft_m for overlap-save) with upsampled complex RADAE IQ so
// the normal SSB TX pipeline (FFT -> tx_filter -> zero sideband -> TUNED_BINS
// rotate -> IFFT -> creal) places the OFDM at the same IF (+/-24 kHz) the
// analog front end expects for voice.  Key differences vs. real-audio load:
//
//   - Both I and Q are kept (fft_in real=I, imag=Q).  RADAE V2 is complex
//     baseband with asymmetric spectrum; dropping Q halves energy and
//     introduces a mirror image.
//   - For LSB profiles we conjugate (flip Q sign), which puts the positive-
//     baseband OFDM content on the *negative* side of the FFT.  That way the
//     SSB zero-sideband step (LSB zeros positive freqs) keeps the signal
//     instead of destroying it.
//
// RADAE's LPCNet front end takes 16 kHz speech from the mic/loopback, so the
// speech feed is resampled to that.
static void dsp_prepare_digital_voice_tx(double *signal_input_f, uint32_t block_size, bool input_is_48k_stereo)
{
    // Race guard: an ALSA block can start while txrx_state == IN_TX but
    // still be in-flight when tr_switch flips to IN_RX and calls
    // dsp_radae_tx_end_over (clearing radae_tx_active).  Without this
    // check, the lazy-start below would spuriously re-fire radae_tx_start
    // at PTT-off and leave the pipeline in a confused flow-enabled state
    // for the next PTT.
    if (!radae_tx_active &&
        radio_h_dsp && radio_h_dsp->txrx_state != IN_TX)
        return;

    if (!radae_rs_init())
        return;

    if (!radae_tx_active) {
        radae_tx_start(&radae_ctx);
        radae_tx_active = true;
        stream_resampler_reset(&radae_tx_speech_rs);
        stream_resampler_reset(&radae_tx_i_rs);
        stream_resampler_reset(&radae_tx_q_rs);
        radae_tx_fifo_n = 0;
        radae_tx_flush = false;
    }

    // signal_input_f is always 96 kHz (upsampled from loopback in the caller)
    (void)input_is_48k_stereo;
    {
        float speech96[block_size];
        for (uint32_t k = 0; k < block_size; k++)
            speech96[k] = (float) signal_input_f[k];
        size_t ns = stream_resampler_run(&radae_tx_speech_rs, speech96, block_size);
        if (ns)
            radae_tx_write_speech(&radae_ctx, radae_tx_speech_rs.out, (int) ns);
    }

    // Upsample the modem IQ into the FIFO until it holds a whole block;
    // undersupply is fine -- we zero-pad.
    int fifo_n = radae_tx_fifo_n;
    while (fifo_n < (int) block_size) {
        int want = ((int) block_size - fifo_n) / 12 + 2;
        if (want > RADAE_CHUNK)
            want = RADAE_CHUNK;
        float iq_i_8k[RADAE_CHUNK + 64], iq_q_8k[RADAE_CHUNK + 64];
        int got = radae_tx_read_modem_iq(&radae_ctx, radae_modem_iq, want);
        if (got > 0) {
            for (int k = 0; k < got; k++) {
                iq_i_8k[k] = radae_modem_iq[k * 2];
                iq_q_8k[k] = radae_modem_iq[k * 2 + 1];
            }
            maybe_dump_tx_modem_iq(radae_modem_iq, got);
        } else if (radae_tx_flush && radae_tx_drained(&radae_ctx)) {
            /* The modem has nothing left: push zeros through so the
             * EOO's last samples leave the filters' look-ahead. */
            got = radae_tx_i_rs.taps_len / radae_tx_i_rs.interp + 4;
            if (got > RADAE_CHUNK + 64)
                got = RADAE_CHUNK + 64;
            memset(iq_i_8k, 0, (size_t) got * sizeof(float));
            memset(iq_q_8k, 0, (size_t) got * sizeof(float));
            radae_tx_flush = false;
        } else {
            break;
        }
        size_t ni = stream_resampler_run(&radae_tx_i_rs, iq_i_8k, (size_t) got);
        size_t nq = stream_resampler_run(&radae_tx_q_rs, iq_q_8k, (size_t) got);
        size_t m = ni < nq ? ni : nq;
        if (m > (size_t) (RADAE_FIFO - fifo_n))
            m = (size_t) (RADAE_FIFO - fifo_n);
        memcpy(radae_tx_fifo_i + fifo_n, radae_tx_i_rs.out, m * sizeof(float));
        memcpy(radae_tx_fifo_q + fifo_n, radae_tx_q_rs.out, m * sizeof(float));
        fifo_n += (int) m;
    }
    int n = fifo_n < (int) block_size ? fifo_n : (int) block_size;
    for (int k = 0; k < n; k++) {
        radae_baseband_i[k] = radae_tx_fifo_i[k];
        radae_baseband_q[k] = radae_tx_fifo_q[k];
    }
    fifo_n -= n;
    if (fifo_n > 0) {
        memmove(radae_tx_fifo_i, radae_tx_fifo_i + n, (size_t) fifo_n * sizeof(float));
        memmove(radae_tx_fifo_q, radae_tx_fifo_q + n, (size_t) fifo_n * sizeof(float));
    }
    radae_tx_fifo_n = fifo_n;

    bool is_lsb = (radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].mode == MODE_LSB);
    double q_sign = is_lsb ? -1.0 : 1.0;

    // Overlap-save: fft_in[0..MAX_BINS/2) was just filled from previous block's
    // fft_m via memcpy in the caller.  We fill the *new* half (MAX_BINS/2..MAX_BINS)
    // and update fft_m for the next block.
    for (int k = 0; k < n; k++) {
        __real__ fft_m[k]               = radae_baseband_i[k];
        __imag__ fft_m[k]               = q_sign * radae_baseband_q[k];
        __real__ fft_in[MAX_BINS/2 + k] = radae_baseband_i[k];
        __imag__ fft_in[MAX_BINS/2 + k] = q_sign * radae_baseband_q[k];

        RADAE_AMPL_LOG("tx_dv baseband96k_i", radae_baseband_i[k]);
    }
    for (int k = n; k < (int)block_size; k++) {
        fft_m[k]               = 0;
        fft_in[MAX_BINS/2 + k] = 0;
    }
}

// Digital voice RX processing using RADAE
// Takes 96kHz complex IQ from SSB demod (I and Q arrays), outputs decoded speech
static void dsp_process_digital_voice_rx(double *rx_baseband_i, double *rx_baseband_q, uint32_t block_size, double *speech_out)
{
    // Resample 96kHz complex IQ to 8kHz for RADAE modem
    // SSB demod (IFFT of filtered/rotated signal) produces complex output;
    // RADAE OFDM needs both I and Q to decode properly.
    if (!radae_rs_init()) {
        memset(speech_out, 0, block_size * sizeof(double));
        return;
    }
    // On LSB the over sits below the dial, mirrored, as the TX side sends
    // it (it conjugates for LSB): conjugate it back, or RADE sees its
    // carriers in reverse order and barely holds sync.
    const bool is_lsb = (radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].mode == MODE_LSB);
    const float q_sign = is_lsb ? -1.0f : 1.0f;
    size_t modem_len_i, modem_len_q;
    {
        float in_i[block_size], in_q[block_size];
        for (uint32_t k = 0; k < block_size; k++) {
            in_i[k] = (float) rx_baseband_i[k];
            in_q[k] = q_sign * (float) rx_baseband_q[k];
        }
        modem_len_i = stream_resampler_run(&radae_rx_i_rs, in_i, block_size);
        modem_len_q = stream_resampler_run(&radae_rx_q_rs, in_q, block_size);
    }
    const float *modem_8k_i = radae_rx_i_rs.out;
    const float *modem_8k_q = radae_rx_q_rs.out;
    int modem_len = (int) (modem_len_i < modem_len_q ? modem_len_i : modem_len_q);
    if (modem_len > (int) (sizeof(radae_modem_iq) / sizeof(radae_modem_iq[0]) / 2))
        modem_len = (int) (sizeof(radae_modem_iq) / sizeof(radae_modem_iq[0]) / 2);

    // Amplitude of the complex baseband entering the RADAE decoder
    for (int i = 0; i < modem_len; i++) {
        RADAE_AMPL_LOG("rx_dv baseband_in", modem_8k_i[i]);
    }

    // Optional raw 8 kHz complex float32 dump (interleaved I,Q) that feeds the
    // RADAE RX. Runs while /tmp/radae_rx_dump exists (checked once per
    // call; removing it closes the dump). Lets us capture a live over-the-air signal
    // and offline-decode it with radae_rxe2.py to separate a pipeline
    // issue from a sync/SNR issue.
    {
        static FILE *dump_fp = NULL;
        dump_fp = dump_follow_trigger(dump_fp, "/tmp/radae_rx_dump", "/tmp/radae_rx_dump.cf32",
                                      "RADAE RX (complex)");
        if (dump_fp) {
            // Write interleaved complex samples for offline analysis
            for (int i = 0; i < modem_len; i++) {
                fwrite(&modem_8k_i[i], sizeof(float), 1, dump_fp);
                fwrite(&modem_8k_q[i], sizeof(float), 1, dump_fp);
            }
        }
    }

    // Create interleaved complex IQ for RADAE
    for (int i = 0; i < modem_len; i++) {
        radae_modem_iq[i*2] = modem_8k_i[i];     // I component
        radae_modem_iq[i*2+1] = modem_8k_q[i];   // Q component
    }

    // Feed modem IQ to RADAE RX
    radae_rx_write_modem_iq(&radae_ctx, radae_modem_iq, modem_len);

    // Decoded 16 kHz speech -> 96 kHz, through a FIFO so every block gets
    // exactly block_size samples while speech lasts.
    while (radae_rx_fifo_n < (int) block_size) {
        int want = ((int) block_size - radae_rx_fifo_n) / 6 + 2;
        if (want > RADAE_CHUNK)
            want = RADAE_CHUNK;
        int speech_samples = radae_rx_read_speech(&radae_ctx, radae_speech_out, want);
        if (speech_samples <= 0)
            break;
        // Amplitude of the 16 kHz speech the decoder produced. If rx_dv
        // baseband_in is non-zero but speech_out stays at 0, the RADAE
        // decoder is receiving signal but failing to sync/decode.
        for (int i = 0; i < speech_samples; i++) {
            RADAE_AMPL_LOG("rx_dv speech_out", radae_speech_out[i]);
        }
        size_t m = stream_resampler_run(&radae_rx_speech_rs, radae_speech_out,
                                        (size_t) speech_samples);
        if (m > (size_t) (RADAE_FIFO - radae_rx_fifo_n))
            m = (size_t) (RADAE_FIFO - radae_rx_fifo_n);
        memcpy(radae_rx_fifo + radae_rx_fifo_n, radae_rx_speech_rs.out, m * sizeof(float));
        radae_rx_fifo_n += (int) m;
    }

    if (radae_rx_fifo_n > 0) {
        radae_rx_idle = 0;
        int n = radae_rx_fifo_n < (int) block_size ? radae_rx_fifo_n : (int) block_size;
        for (int i = 0; i < n; i++)
            speech_out[i] = radae_rx_fifo[i];
        if (n < (int) block_size)
            memset(speech_out + n, 0, (block_size - (uint32_t) n) * sizeof(double));
        radae_rx_fifo_n -= n;
        if (radae_rx_fifo_n > 0)
            memmove(radae_rx_fifo, radae_rx_fifo + n, (size_t) radae_rx_fifo_n * sizeof(float));

        // Amplitude of the 96 kHz speech heading to the speaker ALSA device,
        // post scale to int32. This is what the user would actually hear.
        for (int i = 0; i < (int)block_size; i++) {
            RADAE_AMPL_LOG("rx_dv speaker_i32", (int64_t)(speech_out[i] * MAX_SAMPLE_VALUE));
        }
    } else {
        // No speech output yet
        memset(speech_out, 0, block_size * sizeof(double));
        if (radae_rx_idle < (uint32_t) (RADAE_RX_IDLE_RESET_S * RADAE_RX_DSP_RATE)) {
            radae_rx_idle += block_size;
            if (radae_rx_idle >= (uint32_t) (RADAE_RX_IDLE_RESET_S * RADAE_RX_DSP_RATE))
                stream_resampler_reset(&radae_rx_speech_rs);
        }
    }
}

/* ─── Digital-mode RX decode (hfsignals) ─────────────────────────
 *
 * The FT8/CW/RTTY decoders all want 12 kHz mono float audio. The voice
 * RX chain produces demodulated USB audio at 96 kHz; we decimate 8:1
 * here (csdr polyphase) and feed the active mode's decoder, logging
 * decodes to the digi spool the same way the TX path does. Decoders
 * live in dsp/sbitx_{ft8,cw,rtty}.c. */
/* A transmitted digital-mode message, at the active profile's frequency. */
static void digi_tx_log(const char *mode, const char *text, int offset_hz)
{
    digi_log_entry e = {
        .mode = mode, .dir = "tx",
        .freq_hz = radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].freq,
        .text = text, .has_offset = offset_hz > 0, .offset_hz = offset_hz,
    };
    digi_log_add(&e);
}

/* A line from the RTTY skimmer, at the station's own mark tone. */
static void digi_rtty_line_cb(const sbitx_rtty_rx_line *l, void *user)
{
    digi_log_entry e = {
        .mode = "RTTY", .dir = "rx", .freq_hz = (uint64_t) *(const int *) user * 1000, .text = l->text,
        .has_offset = true, .offset_hz = (int) lrintf(l->mark_hz),
    };
    digi_log_add(&e);
}

/* A line from the CW skimmer, at the station's own pitch. */
static void digi_cw_line_cb(const sbitx_cw_rx_line *l, void *user)
{
    digi_log_entry e = {
        .mode = "CW", .dir = "rx", .freq_hz = (uint64_t) *(const int *) user * 1000, .text = l->text,
        .has_offset = true, .offset_hz = (int) lrintf(l->pitch_hz),
        .has_snr = true, .snr_db = l->snr_db,
    };
    digi_log_add(&e);
}

#define DIGI_RX_DECIM   8           /* 96 kHz -> 12 kHz */
#define DIGI_RX_RATE    12000
#define FT8_RX_SLOT_S   15

/* ── D-STAR DV state ──────────────────────────────────────────────
 * RX: FM discriminator at 96 kHz -> 24 kHz -> modem -> AMBE decode ->
 * 8 kHz PCM FIFO -> 96 kHz speaker.
 * TX: mic 96 kHz -> 8 kHz -> AMBE encode -> 12-byte DV frames -> GMSK
 * at 24 kHz -> 96 kHz -> FM modulator. */
#define DSTAR_RX_DECIM  4           /* 96 kHz -> 24 kHz */
#define DSTAR_RX_RATE   24000

static sbitx_dstar_rx *dstar_rx;
static sbitx_dstar_tx *dstar_tx;

/* Running sampling-clock estimate in ppm, seeded from dstar_clock_ppm and
 * then trimmed from the modem's own sync timing while a signal is present.
 * The config value is only a starting point: it saves the loop from having
 * to converge from zero at the start of every session, which would garble
 * the first seconds of an over. */
static double dstar_clock_track;
static bool   dstar_clock_seeded;

/* ── automatic clock tracking ──────────────────────────────────────────
 *
 * GMSK at 4800 baud puts a line at the symbol rate in the SQUARED
 * discriminator signal. Measuring where that line actually sits tells us
 * how far our sampling clock is from the transmitter's, with no dependence
 * on the modem's internal state -- unlike the data-sync interval, which
 * reads ~99 ppm low because the sync correlator accepts the earliest
 * position in its +/-1 sample window.
 *
 * The line is only 5-12 dB above the noise floor, so it needs coherent
 * integration: a bank of DFT bins around 4800 Hz accumulated over a 2 s
 * window. Each bin is advanced by a recursive phasor rotation, which keeps
 * the per-sample cost to a complex multiply-accumulate per bin and spreads
 * the work evenly across DSP blocks instead of bursting once per window.
 * Measured against the reference capture this reads +281..+313 ppm where
 * the decode optimum is +301. */
#define DSTAR_TRK_F0        4800.0     /* symbol rate, Hz */
#define DSTAR_TRK_SPAN      3.0        /* +/- Hz scanned (~ +/-625 ppm) */
#define DSTAR_TRK_BINS      25         /* 0.25 Hz spacing */
#define DSTAR_TRK_WINDOW    48000      /* 2 s at 24 kHz */
#define DSTAR_TRK_MIN_RATIO 3.0        /* peak/median needed to believe it */
#define DSTAR_TRK_MAX_STEP  25.0       /* ppm of slew per window */

static float  trk_acc_re[DSTAR_TRK_BINS], trk_acc_im[DSTAR_TRK_BINS];
static float  trk_ph_re[DSTAR_TRK_BINS],  trk_ph_im[DSTAR_TRK_BINS];
static float  trk_rot_re[DSTAR_TRK_BINS], trk_rot_im[DSTAR_TRK_BINS];
static int    trk_n;
static float  trk_dc;
static bool   trk_ready;

static void dstar_track_reset(void)
{
    for (int b = 0; b < DSTAR_TRK_BINS; b++) {
        double f = DSTAR_TRK_F0 - DSTAR_TRK_SPAN
                 + 2.0 * DSTAR_TRK_SPAN * b / (DSTAR_TRK_BINS - 1);
        double w = -2.0 * M_PI * f / (double) DSTAR_RX_RATE;
        trk_rot_re[b] = (float) cos(w);
        trk_rot_im[b] = (float) sin(w);
        trk_ph_re[b] = 1.0f;
        trk_ph_im[b] = 0.0f;
        trk_acc_re[b] = 0.0f;
        trk_acc_im[b] = 0.0f;
    }
    trk_n = 0;
    trk_ready = true;
}

/* Feed the corrected 24 kHz stream; returns true and sets *ppm when a
 * window completed with a believable line. The value is the RESIDUAL error
 * of the stream as currently corrected, so it is added to the estimate. */
static bool dstar_track_feed(const float *x, int n, double *ppm)
{
    if (!trk_ready)
        dstar_track_reset();

    for (int i = 0; i < n; i++) {
        float y = x[i] * x[i];
        trk_dc += 0.0005f * (y - trk_dc);     /* the line rides on a DC pedestal */
        y -= trk_dc;

        for (int b = 0; b < DSTAR_TRK_BINS; b++) {
            trk_acc_re[b] += y * trk_ph_re[b];
            trk_acc_im[b] += y * trk_ph_im[b];
            float pr = trk_ph_re[b] * trk_rot_re[b] - trk_ph_im[b] * trk_rot_im[b];
            float pi = trk_ph_re[b] * trk_rot_im[b] + trk_ph_im[b] * trk_rot_re[b];
            trk_ph_re[b] = pr;
            trk_ph_im[b] = pi;
        }
        trk_n++;
    }

    if (trk_n < DSTAR_TRK_WINDOW)
        return false;

    float mag[DSTAR_TRK_BINS];
    int peak = 0;
    for (int b = 0; b < DSTAR_TRK_BINS; b++) {
        mag[b] = sqrtf(trk_acc_re[b] * trk_acc_re[b] + trk_acc_im[b] * trk_acc_im[b]);
        if (mag[b] > mag[peak])
            peak = b;
    }

    float sorted[DSTAR_TRK_BINS];
    memcpy(sorted, mag, sizeof(sorted));
    for (int a = 0; a < DSTAR_TRK_BINS; a++)
        for (int b = a + 1; b < DSTAR_TRK_BINS; b++)
            if (sorted[b] < sorted[a]) { float t = sorted[a]; sorted[a] = sorted[b]; sorted[b] = t; }
    float median = sorted[DSTAR_TRK_BINS / 2];

    bool believable = (median > 0.0f) && (mag[peak] / median >= DSTAR_TRK_MIN_RATIO)
                    && (peak > 0) && (peak < DSTAR_TRK_BINS - 1);

    double result = 0.0;
    if (believable) {
        /* Parabolic interpolation for sub-bin resolution. */
        float a = mag[peak - 1], b0 = mag[peak], c = mag[peak + 1];
        double denom = (double) (a - 2.0f * b0 + c);
        double delta = (denom != 0.0) ? 0.5 * (double) (a - c) / denom : 0.0;
        if (delta < -1.0) delta = -1.0;
        if (delta >  1.0) delta =  1.0;
        double spacing = 2.0 * DSTAR_TRK_SPAN / (DSTAR_TRK_BINS - 1);
        double f = DSTAR_TRK_F0 - DSTAR_TRK_SPAN + spacing * ((double) peak + delta);
        /* A line below 4800 means our samples run long: correct upward. */
        result = -(f - DSTAR_TRK_F0) / DSTAR_TRK_F0 * 1e6;
    }

    dstar_track_reset();

    if (!believable)
        return false;

    *ppm = result;
    return true;
}

/* ── automatic clock calibration (dstar_clock_cal.h) ───────────────────
 *
 * Baud-line readings taken while frames decode feed the calibration;
 * between overs, when the modem has lost sync or seen the end of
 * transmission and a step in the resampling rate costs nothing, the
 * correction moves to what they agree on, and is saved as
 * main:dstar_clock_ppm so the next start begins calibrated.
 * main:dstar_clock_auto = 0 keeps dstar_clock_ppm as configured. */
static dstar_clock_cal dstar_cal;

static void dstar_cal_apply(void)
{
    if (!radio_h_dsp->dstar_clock_auto)
        return;
    long ppm = 0;
    double m = 0, spread = 0;
    switch (dstar_clock_cal_decide(&dstar_cal, dstar_clock_track, &ppm, &m, &spread)) {
    case DSTAR_CAL_HOLD:
        return;
    case DSTAR_CAL_DISAGREE:
        if (radio_h_dsp->dstar_verbose)
            HLOGI(LOG_C, "DSTAR: clock readings disagree (median %+.0f ppm, spread %.0f), held at %+.0f",
                    m, spread, dstar_clock_track);
        return;
    case DSTAR_CAL_MOVE:
        break;
    }
    HLOGI(LOG_C, "DSTAR: clock calibrated %+.0f -> %+ld ppm (%d readings, spread %.0f)",
            dstar_clock_track, ppm, dstar_cal.n, spread);
    dstar_clock_track = (double) ppm;
    radio_h_dsp->dstar_clock_ppm = (int32_t) ppm;
    char val[16];
    snprintf(val, sizeof(val), "%ld", ppm);
    if (cfg_set(radio_h_dsp, radio_h_dsp->cfg_radio, "main:dstar_clock_ppm", val) == 0)
        radio_h_dsp->cfg_radio_dirty = true;
}

static mbe_parms dstar_rx_cur, dstar_rx_prev, dstar_rx_enh, dstar_rx_prevsyn;
static mbe_parms dstar_tx_cur, dstar_tx_prev, dstar_tx_enh;
/* The AMBE encoder's analysis state (mbelib-neo keeps it in a caller-owned
 * context). Allocated once, reset at the start of every over. */
static mbe_ambe2400_encoder *dstar_tx_enc;
static void dsp_dstar_tx_reset_encoder(void);

/* Decoded voice sits in the project's ring buffer (sbitx/ring_buffer.c), the
 * same mmap'd double-mapped buffer the rest of the audio path uses. The
 * double mapping matters here: the fractional read position needs samples
 * [idx] and [idx+1] to be adjacent in memory, which a wrapping index buffer
 * cannot promise. Order 17 = 131072 bytes = 32768 floats = 4.1 s at 8 kHz.
 *
 * Producer (the AMBE callback) and consumer (the render loop below) both run
 * on the DSP thread inside dsp_process_rx, so no locking is needed. */
#define DSTAR_PCM_RB_ORDER 17
/* Prebuffer before playback starts: 4 AMBE frames = 80 ms at 8 kHz. Enough
 * to absorb the 20 ms burst cadence and a late frame, small enough not to be
 * noticed in conversation. */
#define DSTAR_PCM_PREBUF 640
static struct ring_buffer dstar_pcm_rb;
static bool  dstar_pcm_rb_ready;
static bool  dstar_playing;

static inline int dstar_pcm_count(void)
{
    return dstar_pcm_rb_ready
         ? (int) (ring_buffer_count_bytes(&dstar_pcm_rb) / sizeof(float))
         : 0;
}

static float dstar_mic8k[160];
static int   dstar_mic8k_n;
static stream_resampler dstar_mic_rs;          /* 96k -> 8k mic */
static bool  dstar_mic_rs_ready = false;

/* D-STAR TX upsampler state (24 kHz GMSK -> 96 kHz). It must start every
 * over fresh: left over from the previous over, the FIFO still holds its
 * tail and the fractional position is mid-stream, and the next over came
 * out ~50 ppm off in symbol timing at the far end (0 ppm on the first
 * over after a restart, -41..-57 ppm on every later one), which broke up
 * sBitx-to-sBitx D-STAR. */
static float  gmsk_fifo[4096];
static int    gmsk_fifo_n;
static double tx_up_pos;
static bool  dstar_tx_keyed;
/* Set when the EOT is queued, cleared by dsp_dstar_tx_end_over(). While
 * set, no further mic frame may start an over: the DSP thread runs one
 * more TX block after PTT-off, and that block used to queue a fresh
 * header, leaving dstar_tx_keyed true across the end of the over. Every
 * later over then went out with no preamble and no header (no callsigns,
 * no encrypted flag), and the far end had to lock on data sync alone. */
static bool dstar_tx_eot_latched;
/* The over being transmitted (header, superframe position, encryption) and
 * the one being received (is it encrypted, and its keystream position). */
static dstar_voice_tx dstar_vtx;
static dstar_voice_rx dstar_vrx;


static void dstar_pcm_fifo_put(const float *pcm, int n)
{
    if (!dstar_pcm_rb_ready)
        return;

    size_t want = (size_t) n * sizeof(float);

    /* Overrun means the consumer stalled; drop the oldest audio rather than
     * the newest so the operator keeps hearing the live end of the over. */
    while (ring_buffer_count_free_bytes(&dstar_pcm_rb) < want) {
        size_t drop = want - ring_buffer_count_free_bytes(&dstar_pcm_rb);
        size_t have = ring_buffer_count_bytes(&dstar_pcm_rb);
        if (drop > have) drop = have;
        if (drop == 0) return;
        ring_buffer_read_advance(&dstar_pcm_rb, drop);
    }

    memcpy(ring_buffer_write_address(&dstar_pcm_rb), pcm, want);
    ring_buffer_write_advance(&dstar_pcm_rb, want);
}


static long dstar_rx_frame_count;

/* A lock is only trusted -- and played -- once it is confirmed: by a
 * header whose CRC checks, or by a second data sync one superframe after
 * the first. The demodulator accepts a 24-bit data sync with 2 bit errors,
 * which noise matches every ~10 s; unconfirmed, such a lock played up to
 * 150 frames (3 s) of noise as speech before it was dropped -- the
 * artifacts heard between overs -- and an over whose header was missed
 * played its first frames before it could be classified, which for an
 * encrypted over is ciphertext. */
static bool dstar_rx_confirmed;
static int  dstar_rx_syncs;

static void dstar_rx_unconfirm(void)
{
    dstar_rx_confirmed = false;
    dstar_rx_syncs = 0;
}

static void dstar_rx_data_cb(void *user, const uint8_t *frame)
{
    (void)user;
    char ambe_d[49];
    short pcm[160];
    float pcmf[160];
    mbe_process_result res;

    /* FEC decode, then decrypt if the over is encrypted; an encrypted over
     * this station cannot decrypt is muted rather than played as noise. */
    const uint16_t fc = sbitx_dstar_rx_frame_index(dstar_rx);
    bool play = dstar_voice_rx_frame(&dstar_vrx, frame, fc, ambe_d, &res);
    if (fc == 0 && dstar_rx_syncs < 2 && ++dstar_rx_syncs == 2)
        dstar_rx_confirmed = true;       /* second data sync, in place */
    if (!dstar_rx_confirmed)
        play = false;
    radio_h_dsp->dstar_rx_crypto = (uint16_t) dstar_vrx.status;
    if (play)
        mbe_processAmbe2400Data(pcm, &res, ambe_d, &dstar_rx_cur, &dstar_rx_prev, &dstar_rx_enh);

    if (radio_h_dsp->dstar_verbose) {
        HLOGI(LOG_C, "DSTAR data #%ld: ambe %02x %02x %02x %02x %02x %02x %02x %02x %02x"
                        " slow %02x%02x%02x fec_errs=%d crypto=%d",
                dstar_rx_frame_count, frame[0], frame[1], frame[2], frame[3], frame[4],
                frame[5], frame[6], frame[7], frame[8], frame[9], frame[10], frame[11],
                res.total_errors, (int) dstar_vrx.status);
    }
    dstar_rx_frame_count++;

    /* Silence frames (b0 == 127) would render as loud comfort noise; emit
     * true silence instead. */
    if (!play ||
        (ambe_d[0] && ambe_d[1] && ambe_d[2] && ambe_d[3] && ambe_d[4] && ambe_d[5] && ambe_d[48])) {
        for (int i = 0; i < 160; i++)
            pcmf[i] = 0.0f;
    } else {
        for (int i = 0; i < 160; i++)
            pcmf[i] = ((float)pcm[i] / 32768.0f);
    }

    dstar_pcm_fifo_put(pcmf, 160);
}

/* Copy a D-STAR callsign field, replacing every byte outside printable ASCII
 * with '?'. D-STAR callsigns are A-Z, 0-9, '/' and space; anything else means
 * the header did not decode cleanly, and must not reach a consumer that
 * assumes valid UTF-8. */
static void dstar_publish_callsign(char *dst, size_t dst_len, const char *src)
{
    size_t i = 0;
    for (; src[i] != '\0' && i + 1 < dst_len; i++) {
        unsigned char ch = (unsigned char) src[i];
        dst[i] = (ch >= 0x20 && ch < 0x7f) ? (char) ch : '?';
    }
    dst[i] = '\0';
}

static void dstar_rx_header_cb(void *user, const uint8_t *header)
{
    (void)user;
    char rpt1[9], rpt2[9], urcall[9], mycall[9], suffix[5];

    memcpy(rpt1, header + 3, 8);   rpt1[8] = '\0';
    memcpy(rpt2, header + 11, 8);  rpt2[8] = '\0';
    memcpy(urcall, header + 19, 8); urcall[8] = '\0';
    memcpy(mycall, header + 27, 8); mycall[8] = '\0';
    memcpy(suffix, header + 35, 4); suffix[4] = '\0';

    /* Publish it for the web panel and any other client, keeping only
     * printable ASCII. A header that fails its CRC still reaches this
     * callback, and the callsign bytes are then arbitrary. Anything >= 0x80 is
     * invalid UTF-8 on its own, so letting it through produced an invalid
     * WebSocket TEXT frame and every strict client dropped the connection with
     * status 1007 -- one garbled header broke the whole status stream, not just
     * the D-STAR display. Sanitising here rather than in the JSON builder also
     * protects the SHM readers and the log line below. */
    dstar_publish_callsign(radio_h_dsp->dstar_rx_rpt1,   sizeof(radio_h_dsp->dstar_rx_rpt1),   rpt1);
    dstar_publish_callsign(radio_h_dsp->dstar_rx_rpt2,   sizeof(radio_h_dsp->dstar_rx_rpt2),   rpt2);
    dstar_publish_callsign(radio_h_dsp->dstar_rx_urcall, sizeof(radio_h_dsp->dstar_rx_urcall), urcall);
    dstar_publish_callsign(radio_h_dsp->dstar_rx_mycall, sizeof(radio_h_dsp->dstar_rx_mycall), mycall);
    dstar_publish_callsign(radio_h_dsp->dstar_rx_suffix, sizeof(radio_h_dsp->dstar_rx_suffix), suffix);
    radio_h_dsp->dstar_rx_heard++;
    dstar_voice_rx_header(&dstar_vrx, header);
    bool crc_ok;
    {
        uint16_t crc = sbitx_dstar_crc16(header, SBITX_DSTAR_HEADER_BYTES - 2U);
        crc_ok = header[SBITX_DSTAR_HEADER_BYTES - 2U] == (uint8_t) (crc & 0xFFU) &&
                 header[SBITX_DSTAR_HEADER_BYTES - 1U] == (uint8_t) (crc >> 8);
        if (crc_ok)
            dstar_rx_confirmed = true;
    }

    if (radio_h_dsp->dstar_verbose) {
        HLOGI(LOG_C, "DSTAR header: flags=0x%02x%02x%02x rpt1=%s rpt2=%s ur=%s my=%s suf=%s",
                header[0], header[1], header[2],
                radio_h_dsp->dstar_rx_rpt1, radio_h_dsp->dstar_rx_rpt2,
                radio_h_dsp->dstar_rx_urcall, radio_h_dsp->dstar_rx_mycall,
                radio_h_dsp->dstar_rx_suffix);
    }
    dstar_rx_frame_count = 0;


    /* Same helper as the Hamlib backend and both TX paths, so a header is
     * logged identically everywhere. It sanitises the raw bytes itself. */
    digi_log_dstar_header(header, SBITX_DSTAR_HEADER_BYTES, "rx",
                          radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].freq,
                          dstar_vrx.hdr_enc, crc_ok);
}

/* Every header burst the modem collected, decoded or not. The fields that
 * are the same in every over from one station (flags, calls, suffix) show
 * how many bits a failed decode got wrong. */
static uint8_t dstar_hdr_ref[SBITX_DSTAR_HEADER_BYTES];
static bool    dstar_hdr_ref_valid;

static void dstar_rx_burst_debug_cb(void *user, const uint8_t *h, bool crc_ok, bool soft,
                                    int32_t corr)
{
    (void)user;
    if (!radio_h_dsp->dstar_verbose)
        return;
    char fixed[24] = "?";
    if (dstar_hdr_ref_valid) {
        int errs = 0;
        for (int i = 0; i < SBITX_DSTAR_HEADER_BYTES - 2; i++)
            if (i < 3 || i >= 19)
                errs += __builtin_popcount((unsigned) (h[i] ^ dstar_hdr_ref[i]));
        snprintf(fixed, sizeof(fixed), "%d", errs);
    }
    char hex[2 * SBITX_DSTAR_HEADER_BYTES + 1];
    for (int i = 0; i < SBITX_DSTAR_HEADER_BYTES; i++)
        snprintf(hex + 2 * i, 3, "%02x", h[i]);
    HLOGI(LOG_C, "DSTAR header burst: crc=%s via=%s frame_corr=%d fixed_field_bit_errs=%s bytes=%s",
            crc_ok ? "ok" : "BAD", crc_ok ? (soft ? "soft" : "hard") : "-", (int) corr, fixed, hex);
    if (crc_ok) {
        memcpy(dstar_hdr_ref, h, sizeof(dstar_hdr_ref));
        dstar_hdr_ref_valid = true;
    }
}

/* What the header machinery did during the over that just ended. */
static sbitx_dstar_rx_stats dstar_stats_prev;

static void dstar_log_over_stats(void)
{
    sbitx_dstar_rx_stats st;
    sbitx_dstar_rx_get_stats(dstar_rx, &st);
    if (radio_h_dsp->dstar_verbose)
        HLOGI(LOG_C, "DSTAR over headers: bursts=%u ok=%u (soft %u) bad=%u, "
                "locked via data sync=%u, slow-data headers=%u",
                st.frame_sync - dstar_stats_prev.frame_sync,
                st.header_ok - dstar_stats_prev.header_ok,
                st.header_soft_ok - dstar_stats_prev.header_soft_ok,
                st.header_bad - dstar_stats_prev.header_bad,
                st.data_sync - dstar_stats_prev.data_sync,
                st.header_slow - dstar_stats_prev.header_slow);
    dstar_stats_prev = st;
}

static void dstar_rx_lost_cb(void *user)
{
    (void)user;
    if (radio_h_dsp->dstar_verbose)
        HLOGI(LOG_C, "DSTAR: lost sync (got %ld frames)%s", dstar_rx_frame_count,
                dstar_rx_confirmed ? "" : " -- never confirmed, muted (false sync on noise)");
    dstar_log_over_stats();
    dstar_cal_apply();
    dstar_rx_unconfirm();
    if (dstar_pcm_rb_ready)
        ring_buffer_clear(&dstar_pcm_rb);   /* drop stale audio on loss of lock */
    dstar_playing = false;                  /* and re-prebuffer before speaking */
    dstar_voice_rx_reset(&dstar_vrx);
    radio_h_dsp->dstar_rx_crypto = DSTAR_VC_CLEAR;
}

static void dstar_rx_eot_cb(void *user)
{
    (void)user;
    if (radio_h_dsp->dstar_verbose)
        HLOGI(LOG_C, "DSTAR: end of transmission (rx'd %ld frames)", dstar_rx_frame_count);
    dstar_log_over_stats();
    dstar_cal_apply();
    dstar_rx_unconfirm();
    dstar_voice_rx_reset(&dstar_vrx);
    radio_h_dsp->dstar_rx_crypto = DSTAR_VC_CLEAR;
}

static void dsp_dstar_init(void)
{
    if (!dstar_pcm_rb_ready) {
        ring_buffer_create(&dstar_pcm_rb, DSTAR_PCM_RB_ORDER);
        dstar_pcm_rb_ready = true;
    }

    if (!dstar_clock_seeded) {
        dstar_clock_track = (double) radio_h_dsp->dstar_clock_ppm;
        dstar_clock_seeded = true;
    }

    /* Report the settings actually in force, once. These come from
     * main:dstar_* in core.ini, and a key placed after another section
     * header (the installed file has [tx_band0..7] after [main]) is read
     * as that section's key instead — the daemon then runs on defaults,
     * with polarity +1 and verbose 0, which decodes nothing and says
     * nothing about why. Printing them makes that visible immediately. */
    static bool dstar_cfg_logged = false;
    if (!dstar_cfg_logged) {
        dstar_cfg_logged = true;
        HLOGI(LOG_C, "DSTAR: polarity=%+.0f deviation=%u Hz clock_ppm=%+d rx_gain=%.2f "
                "af_gain=%.2f tx_gain=%.2f verbose=%u denoise=%u mycall=%s urcall=%s",
                radio_h_dsp->dstar_rx_polarity,
                (unsigned) radio_h_dsp->dstar_deviation,
                (int) radio_h_dsp->dstar_clock_ppm,
                radio_h_dsp->dstar_rx_gain,
                radio_h_dsp->dstar_af_gain,
                radio_h_dsp->dstar_tx_gain,
                (unsigned) radio_h_dsp->dstar_verbose,
                (unsigned) radio_h_dsp->dstar_denoise,
                radio_h_dsp->dstar_mycall, radio_h_dsp->dstar_urcall);
    }

    if (dstar_rx == NULL) {
        dstar_rx = sbitx_dstar_rx_new();
        sbitx_dstar_rx_set_cbs(dstar_rx, dstar_rx_header_cb, dstar_rx_data_cb,
                               dstar_rx_lost_cb, dstar_rx_eot_cb, NULL);
        sbitx_dstar_rx_set_polarity(dstar_rx, radio_h_dsp->dstar_rx_polarity);
        sbitx_dstar_rx_set_burst_debug(dstar_rx, dstar_rx_burst_debug_cb);
        mbe_initMbeParms(&dstar_rx_cur, &dstar_rx_prev, &dstar_rx_enh);
        memset(&dstar_rx_prevsyn, 0, sizeof(dstar_rx_prevsyn));
        dstar_rx_prevsyn.L = 15;
        dstar_rx_prevsyn.mutingThreshold = MBE_MUTING_THRESHOLD_AMBE;
    }
    if (dstar_tx == NULL) {
        dstar_tx = sbitx_dstar_tx_new();
        dstar_tx_enc = mbe_ambe2400EncoderAlloc();
        if (dstar_tx_enc == NULL)
            HLOGE(LOG_C, "DSTAR: cannot allocate the AMBE encoder; TX will be silent");
        dsp_dstar_tx_reset_encoder();
    }
}

/* Start the AMBE encoder afresh, as mbelib-neo prescribes for restarting a
 * stream: reset the analysis context and the parameter prediction state. */
static void dsp_dstar_tx_reset_encoder(void)
{
    mbe_ambe2400EncoderReset(dstar_tx_enc);
    mbe_initMbeParms(&dstar_tx_cur, &dstar_tx_prev, &dstar_tx_enh);
    memset(&dstar_tx_prev, 0, sizeof(dstar_tx_prev));
    dstar_tx_prev.mutingThreshold = MBE_MUTING_THRESHOLD_AMBE;
}

/* Build and queue a DV header from the configured callsigns. */
static long dstar_tx_frame_count;

static void dsp_dstar_tx_send_header(void)
{
    /* A new over is a new stream: don't let it start from the tail of the
     * previous one's analysis and prediction state. */
    dsp_dstar_tx_reset_encoder();
    dstar_voice_tx_begin(&dstar_vtx, radio_h_dsp->dstar_mycall, radio_h_dsp->dstar_urcall,
                         radio_h_dsp->dstar_encrypt != 0);
    sbitx_dstar_tx_header(dstar_tx, dstar_vtx.header);
    /* Our own header, so its CRC is good by construction. */
    digi_log_dstar_header(dstar_vtx.header, SBITX_DSTAR_HEADER_BYTES, "tx",
                          radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].freq,
                          dstar_vtx.encrypt, true);
    dstar_tx_frame_count = 0;
    if (radio_h_dsp->dstar_verbose)
        HLOGI(LOG_C, "DSTAR tx: header queued (my=%.8s ur=%.8s encrypted=%d)",
                radio_h_dsp->dstar_mycall, radio_h_dsp->dstar_urcall, (int) dstar_vtx.encrypt);
}

/* Feed one 20 ms mic frame into the AMBE encoder and queue the DV frame. */
static void dsp_dstar_tx_encode_frame(const float *mic8k)
{
    char ambe_d[49];
    uint8_t frame[SBITX_DSTAR_FRAME_BYTES];
    const float *src = mic8k;

    /* In-speech noise reduction front-end (libspecbleach, 8 kHz). Runtime
     * tunable via dstar_denoise (0 disables). */
    static specbleach_denoiser *nr = NULL;
    static uint32_t nr_latency;
    static uint32_t nr_total;
    float denoised[160];
    if (radio_h_dsp->dstar_denoise && nr == NULL) {
        nr = specbleach_denoiser_initialize(8000, 20.0f, 0u);
        if (nr != NULL) {
            SpecbleachDenoiserParameters p = specbleach_denoiser_get_default_parameters();
            p.learn_noise = SPECBLEACH_LEARN_OFF;
            p.residual_listen = false;
            p.reduction_gain = 0.25f;
            p.smoothing_factor = 0.30f;
            p.whitening_factor = 0.15f;
            p.adaptive_noise = true;
            p.noise_estimation_method = SPECBLEACH_NOISE_ESTIMATION_MARTIN;
            p.masking_depth = 0.5f;
            p.suppression_strength = 0.6f;
            p.aggressiveness = 0.0f;
            p.tonal_reduction_gain = 0.0f;
            specbleach_denoiser_load_parameters(nr, &p, sizeof(p));
            nr_latency = specbleach_denoiser_get_latency(nr);
        }
    }
    if (radio_h_dsp->dstar_denoise && nr != NULL) {
        specbleach_denoiser_process(nr, 160, mic8k, denoised);
        nr_total += 160;
        if (nr_total > nr_latency)
            src = denoised;
    }

    if (mbe_encodeAmbe2400Parms(dstar_tx_enc, src, ambe_d, &dstar_tx_cur, &dstar_tx_prev) < 0)
        return;   /* no encoder context: send nothing rather than garbage */
    dstar_voice_tx_frame(&dstar_vtx, ambe_d, frame);
    sbitx_dstar_tx_frame(dstar_tx, frame);
    mbe_moveMbeParms(&dstar_tx_cur, &dstar_tx_prev);

    if (radio_h_dsp->dstar_verbose && (dstar_tx_frame_count % 25) == 0)
        HLOGI(LOG_C, "DSTAR tx: frame #%ld (denoise=%d, gamma=%.2f)",
                dstar_tx_frame_count, radio_h_dsp->dstar_denoise, dstar_tx_cur.gamma);
    dstar_tx_frame_count++;
}

/* PTT-off hook (called from tr_switch before PA drive drops): queue the
 * end-of-transmission pattern so the remote decoder sees a clean EOT.
 * Returns true iff a D-STAR TX was in progress. */
bool dsp_dstar_tx_emit_eot_if_active(void)
{
    if (!dstar_tx_keyed)
        return false;

    sbitx_dstar_tx_eot(dstar_tx);
    dstar_tx_keyed = false;
    dstar_tx_eot_latched = true;
    if (radio_h_dsp->dstar_verbose)
        HLOGI(LOG_C, "DSTAR tx: EOT queued (%ld frames sent)", dstar_tx_frame_count);
    return true;
}

/* The EOT is queued behind whatever the modem still holds -- at the start
 * of an over the preamble and header delay the voice frames, and at
 * exactly real time that backlog never drains -- so it reaches the air
 * only once the modem queue and the GMSK FIFO are empty. A fixed 150 ms
 * cut it off most of the time, and the receiver went on decoding noise
 * until it lost sync. Returns the ms waited. */
unsigned dsp_dstar_tx_wait_drained(unsigned max_ms)
{
    unsigned waited = 0;
    while (waited < max_ms && dstar_tx != NULL &&
           (sbitx_dstar_tx_pending(dstar_tx) || gmsk_fifo_n > 1)) {
        /* > 1, not > 0: the interpolator needs two samples to advance, so
         * the very last one stays in the FIFO (already rendered) for good. */
        usleep(5000);
        waited += 5;
    }
    return waited;
}

void dsp_dstar_tx_end_over(void)
{
    if (dstar_tx != NULL)
        sbitx_dstar_tx_reset(dstar_tx);
    dstar_mic8k_n = 0;
    gmsk_fifo_n = 0;
    tx_up_pos = 0.0;
    dstar_tx_keyed = false;          /* the next over starts with a header */
    dstar_tx_eot_latched = false;
    if (dstar_mic_rs_ready)
        stream_resampler_reset(&dstar_mic_rs);   /* no last-over mic in the next */
}

/* True while an FT8/CW/RTTY message is still being clocked out (updated
 * every TX block); the sBitx control loop keys and unkeys around it. */
static _Atomic bool digi_tx_sending = false;
/* A new transmission began: drop what an unkeyed one left unsent. */
static bool digi_tx_new_over = false;

bool dsp_digi_tx_busy(void)
{
    return digi_tx_sending;
}

/* FT8 decodes run here, not on the DSP thread: a decode takes a few hundred
 * ms on a Pi 4 (more with ft8_js8's passes), and the DSP thread has ~21 ms
 * of codec buffer. The DSP thread copies each window into post; the worker
 * swaps it for work and decodes that. A window posted while the last one
 * is still waiting replaces it: when the decoder falls behind, the newest
 * window is the one decoded (the windows overlap by 13 s), and the skips
 * are logged. The DSP thread never waits for the lock: if the worker
 * holds it (only to swap), the window is skipped too. The worker runs at
 * normal priority on the CPUs radiod had before -c, but the DSP thread's. */
static struct {
    pthread_mutex_t lock;
    pthread_cond_t  wake;
    bool            tried, started, pending;
    float          *post, *work;
    int             n;
    double          window_start;
    uint64_t        freq_hz;
    atomic_uint     skipped;            /* windows not decoded */
} g_ft8w = { .lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER };

static void *ft8_worker(void *arg)
{
    (void) arg;
    static sbitx_ft8_decode_result res[50];
    unsigned logged = 0;
    time_t last_log = 0;

    for (;;) {
        pthread_mutex_lock(&g_ft8w.lock);
        while (!g_ft8w.pending)
            pthread_cond_wait(&g_ft8w.wake, &g_ft8w.lock);
        float *buf = g_ft8w.post;
        g_ft8w.post = g_ft8w.work;
        g_ft8w.work = buf;
        g_ft8w.pending = false;
        double start = g_ft8w.window_start;
        uint64_t freq = g_ft8w.freq_hz;
        int n = g_ft8w.n;
        pthread_mutex_unlock(&g_ft8w.lock);

        int nres = sbitx_ft8_decode_at(buf, n, start, res, 50);
        sbitx_ft8_log_decodes(res, nres, start, freq);

        unsigned skipped = atomic_load(&g_ft8w.skipped);
        time_t now = time(NULL);
        if (skipped != logged && now - last_log >= 60) {
            HLOGW(LOG_C, "FT8: %u windows not decoded, the decoder is behind (%u in all)",
                  skipped - logged, skipped);
            logged = skipped;
            last_log = now;
        }
    }
    return NULL;
}

static bool ft8_worker_start(int samples)
{
    pthread_attr_t attr;
    struct sched_param sp = { 0 };
    cpu_set_t cpus;
    int dsp_cpu = sched_getcpu();
    pthread_t t;

    g_ft8w.post = calloc((size_t) samples, sizeof(float));
    g_ft8w.work = calloc((size_t) samples, sizeof(float));
    if (!g_ft8w.post || !g_ft8w.work) {
        free(g_ft8w.post);
        free(g_ft8w.work);
        g_ft8w.post = g_ft8w.work = NULL;
        return false;
    }

    pthread_attr_init(&attr);
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&attr, SCHED_OTHER);
    pthread_attr_setschedparam(&attr, &sp);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    /* off the DSP core, on what radiod may use; if that leaves nothing,
     * wherever the thread is let run */
    if (radiod_unpinned_cpus(&cpus)) {
        if (dsp_cpu >= 0)
            CPU_CLR(dsp_cpu, &cpus);
        if (CPU_COUNT(&cpus) > 0)
            pthread_attr_setaffinity_np(&attr, sizeof(cpus), &cpus);
    }

    bool ok = pthread_create(&t, &attr, ft8_worker, NULL) == 0;
    pthread_attr_destroy(&attr);
    if (!ok) {
        free(g_ft8w.post);
        free(g_ft8w.work);
        g_ft8w.post = g_ft8w.work = NULL;
        return false;
    }
    HLOGI(LOG_C, "FT8 decodes on their own thread, off CPU %d", dsp_cpu);
    return true;
}

/* Hand a window to the worker: the DSP thread copies it and goes on. */
static void ft8_worker_post(const float *slot, int n, double window_start, uint64_t freq_hz)
{
    if (pthread_mutex_trylock(&g_ft8w.lock) != 0) {
        atomic_fetch_add(&g_ft8w.skipped, 1);
        return;
    }
    if (g_ft8w.pending)                 /* the last is still waiting: this one replaces it */
        atomic_fetch_add(&g_ft8w.skipped, 1);
    memcpy(g_ft8w.post, slot, (size_t) n * sizeof(float));
    g_ft8w.n = n;
    g_ft8w.window_start = window_start;
    g_ft8w.freq_hz = freq_hz;
    g_ft8w.pending = true;
    pthread_cond_signal(&g_ft8w.wake);
    pthread_mutex_unlock(&g_ft8w.lock);
}

static void dsp_digi_rx_decode(uint16_t mode, const float *audio96k, int n96, int freq_khz)
{
    static stream_resampler dec;
    static bool dec_ready = false;

    if (mode != MODE_FT8 && mode != MODE_JS8 && mode != MODE_CW && mode != MODE_RTTY)
        return;

    /* Decimate 96 kHz -> 12 kHz with the filter state kept across blocks.
     * csdr's rational_resampler_ff() called once per block with only that
     * block used 952 of every 1024 samples: 7% of the audio vanished every
     * 10.7 ms, FT8 never decoded, and CW/RTTY timing jumped ~94 times a
     * second. */
    if (!dec_ready && !(dec_ready = stream_resampler_init(&dec, 1, DIGI_RX_DECIM, 0.02f)))
        return;
    int n12 = (int) stream_resampler_run(&dec, audio96k, (size_t) n96);
    if (n12 <= 0)
        return;
    const float *out12 = dec.out;

    if (mode == MODE_CW) {
        static bool inited = false;
        if (!inited) { sbitx_cw_init(radio_h_dsp->cw_wpm, radio_h_dsp->cw_pitch); inited = true; }
        sbitx_cw_rx_feed(out12, n12, digi_cw_line_cb, &freq_khz);
    }
    else if (mode == MODE_RTTY) {
        sbitx_rtty_rx_feed(out12, n12, radio_h_dsp->rtty_baud, radio_h_dsp->rtty_shift,
                           digi_rtty_line_cb, &freq_khz);
    }
    else if (mode == MODE_JS8) {   /* its worker keeps the windows */
        js8_worker_feed(out12, n12, digi_log_now(), (uint64_t) freq_khz * 1000);
    }
    else if (mode == MODE_FT8) {
        static bool inited = false;
        if (!inited) { sbitx_ft8_init(); inited = true; }
        static float *slot = NULL; static int slotn = 0;
        static const int slot_cap = DIGI_RX_RATE * (FT8_RX_SLOT_S + 1);
        if (!slot) { slot = calloc(slot_cap, sizeof(float)); if (!slot) return; }
        for (int i = 0; i < n12 && slotn < slot_cap; i++)
            slot[slotn++] = out12[i];
        int slot_samples = DIGI_RX_RATE * FT8_RX_SLOT_S;
        if (slotn >= slot_samples) {
            /* The newest sample has just arrived, so the window's first
             * sample is slotn samples old. Read the clock HERE, before the
             * decode: reading it afterwards made every entry late by the
             * decode time (a few hundred ms on a Pi 4), and because that
             * varies with load, two overlapping windows of one transmission
             * could land more than the 1.5 s dedup tolerance apart and log
             * it twice. Overlapping windows decode the same transmission
             * more than once; sbitx_ft8_log_decodes() keeps one entry. */
            const double window_start = digi_log_now() - (double) slotn / DIGI_RX_RATE;
            if (!g_ft8w.tried) {        /* once: not a thread start every 2 s */
                g_ft8w.tried = true;
                g_ft8w.started = ft8_worker_start(slot_samples);
            }
            if (g_ft8w.started) {
                ft8_worker_post(slot, slot_samples, window_start, (uint64_t) freq_khz * 1000);
            } else {                    /* no thread: decode here, as before */
                static sbitx_ft8_decode_result res[50];
                int nres = sbitx_ft8_decode_at(slot, slot_samples, window_start, res, 50);
                sbitx_ft8_log_decodes(res, nres, window_start, (uint64_t) freq_khz * 1000);
            }
            /* Slide by only 2 s. FT8 here isn't UTC-slot-aligned, so the
             * ~12.6 s burst sits at an arbitrary offset in the 15 s window;
             * a small step guarantees some window contains the full burst
             * (the decoder searches time offset within the window). */
            int shift = DIGI_RX_RATE * 2;
            memmove(slot, slot + shift, (slotn - shift) * sizeof(float));
            slotn -= shift;
        }
    }
}

// - signal_input: 96 kHz mono from radio, get the "slice" between 24 kHz and 27 kHz (USB) or 21 kHz to 24 kHz (LSB), and bring this slice to 0 and 3 kHz
// - out output_speaker: 96 kHz mono output for speaker
// - out output_loopback: 48 kHz stereo for loopback input
// - out output_tx: NULL buffer
// - block_size: number of samples
/* RADAE runs only while the active profile is a digital-voice (RADE) one.
 * Started unconditionally at dsp_init, it kept its decoder thread (then
 * also two lpcnet_demo helper processes) running on every data profile, all
 * on the daemon's one core, and every PTT-off rebuilt its model (radae_rx_flush makes the RX
 * thread rade_close + rade_open) on that core while the DSP thread had
 * ~21 ms of codec buffer left. The codec underran, around the switch and in
 * the middle of transmissions: on the bench (23 Sep 2026) every data burst
 * the peer failed to decode had an underrun mid-burst. Runs in the DSP
 * thread, so it is ordered with the RADAE use below; the start or stop
 * costs once per profile change. */
static void dsp_radae_follow_profile(void)
{
    static bool init_failed = false;
    bool dv = radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].digital_voice;

    if (dv && !radae_ctx.initialized && !init_failed)
    {
        HLOGI(LOG_C, "Starting RADAE digital voice (digital-voice profile active)");
        if (!radae_init(&radae_ctx, radio_h_dsp))
        {
            HLOGE(LOG_C, "RADAE initialization failed, digital voice will not be available");
            init_failed = true;
            return;
        }
        radae_rx_start(&radae_ctx);
    }
    else if (!dv && radae_ctx.initialized)
    {
        HLOGI(LOG_C, "Stopping RADAE digital voice (no digital-voice profile active)");
        radae_shutdown(&radae_ctx);
        radae_tx_active = false;
        init_failed = false;
    }
}

/* DRM: Dream works at 48 kHz, the DSP at 96 kHz. Each direction has its
 * resamplers, made once. */
static stream_resampler drm_rx_down_i, drm_rx_down_q, drm_rx_up;
static stream_resampler drm_tx_down, drm_tx_up_i, drm_tx_up_q;
static bool drm_rs_ready;
static float drm_rx_fifo[8192];         /* decoded audio at 96 kHz */
static size_t drm_rx_fifo_n;
static float drm_tx_fifo_i[8192], drm_tx_fifo_q[8192];  /* IQ at 96 kHz */
static size_t drm_tx_fifo_n;

static bool drm_resamplers(void)
{
    if (!drm_rs_ready)
        drm_rs_ready = stream_resampler_init(&drm_rx_down_i, 1, 2, 0.05f) &&
                       stream_resampler_init(&drm_rx_down_q, 1, 2, 0.05f) &&
                       stream_resampler_init(&drm_rx_up, 2, 1, 0.05f) &&
                       stream_resampler_init(&drm_tx_down, 1, 2, 0.05f) &&
                       stream_resampler_init(&drm_tx_up_i, 2, 1, 0.05f) &&
                       stream_resampler_init(&drm_tx_up_q, 2, 1, 0.05f);
    return drm_rs_ready;
}

static void drm_dir(char *buf, size_t len, const char *which)
{
    snprintf(buf, len, "%s/drm-%s", radio_h_dsp->recording_dir, which);
}

/* Dream's transmitter starts with a transmission in DRM and stops after it */
static void drm_tx_begin(void)
{
    sbitx_drm_tx_config c;
    char dir[RECORDING_PATH_MAX + 16];

    memset(&c, 0, sizeof(c));
    c.robustness = radio_h_dsp->drm_robustness;
    c.spectrum = radio_h_dsp->drm_spectrum;
    c.msc_qam = radio_h_dsp->drm_msc_qam;
    c.protection = radio_h_dsp->drm_protection;
    snprintf(c.codec, sizeof(c.codec), "%s", radio_h_dsp->drm_codec);
    snprintf(c.label, sizeof(c.label), "%s", radio_h_dsp->drm_label);
    drm_dir(dir, sizeof(dir), "tx");
    drm_tx_fifo_n = 0;
    if (drm_rs_ready) {
        stream_resampler_reset(&drm_tx_down);
        stream_resampler_reset(&drm_tx_up_i);
        stream_resampler_reset(&drm_tx_up_q);
    }
    sbitx_drm_tx_start(radio_h_dsp->dream_path, dir, &c);
}

void dsp_process_rx(uint8_t *signal_input, uint8_t *output_speaker, uint8_t *output_loopback, uint8_t *output_tx, uint32_t block_size)
{
    double i_sample;

    int32_t *input_rx = (int32_t *) signal_input;

    dsp_radae_follow_profile();

    /* Back in RX: the samples captured while switching (this block and what
     * waits behind it) hold the transmitter's tail and the relays' click.
     * They are muted, not dropped: dropping them took them out of the codec
     * playback's slack for good (see clear_loopback_buffers). */
    static uint32_t rx_mute_frames = 0;
    if (rx_starting)
    {
        fft_reset_m_bins();
        clear_loopback_buffers();
        rx_mute_frames = block_size + sound_rx_queued_frames();
        // Flush RADAE RX buffers to discard stale data from before TX
        if (radae_ctx.rx_running)
            radae_rx_flush(&radae_ctx);
        rx_starting = false;
    }
    if (rx_mute_frames)
    {
        uint32_t n = rx_mute_frames < block_size ? rx_mute_frames : block_size;
        memset(input_rx, 0, n * sizeof(*input_rx));
        rx_mute_frames -= n;
    }

    //STEP 1: first add the previous M samples to
    memcpy(fft_in, fft_m, MAX_BINS/2 * sizeof(fftw_complex));

    //STEP 2: then add the new set of samples
    // m is the index into incoming samples, starting at zero
    // i is the index into the time samples, picking from
    // the samples added in the previous step
    int i, j = 0;

#if DEBUG_DSP_ == 1
    static double max_i_sample = -100000000;
    static double min_i_sample = 100000000;
#endif
    //gather the samples into a time domain array
    for (i = MAX_BINS / 2; i < MAX_BINS; i++, j++)
    {
        // 24 bit audio samples are packed in MSB in the 32 bit word
        i_sample = (1.0  * (input_rx[j] >> 8)) / MAX_SAMPLE_VALUE;

        {
            static FILE *rawdump = NULL;
            static int rawcheck = 0;
            /* Re-check the trigger once per block rather than per sample:
             * this runs at 96 kHz. Closing on removal keeps a forgotten
             * dump from filling /tmp at 384 kB/s. */
            if ((rawcheck++ & 1023) == 0) {
                bool want = access("/tmp/dstar_raw_dump", F_OK) == 0;
                if (rawdump == NULL && want) {
                    rawdump = fopen("/tmp/dstar_raw.s32", "wb");
                    HLOGI(LOG_C, "DSTAR raw input dump active");
                } else if (rawdump != NULL && !want) {
                    fclose(rawdump);
                    rawdump = NULL;
                    HLOGI(LOG_C, "DSTAR raw input dump closed");
                }
            }
            if (rawdump != NULL)
                fwrite(&input_rx[j], 4, 1, rawdump);
        }

#if DEBUG_DSP_ == 1
        if (max_i_sample < i_sample)
        {
            max_i_sample = i_sample;
            HLOGI(LOG_C, "input_rx %d", input_rx[j]);
            HLOGI(LOG_C, "max_i_sample %f\n", max_i_sample);
        }
        if (min_i_sample > i_sample)
        {
            min_i_sample = i_sample;
            HLOGI(LOG_C, "input_rx %d", input_rx[j]);
            HLOGI(LOG_C, "min_i_sample %f\n", min_i_sample);
        }
#endif

        __real__ fft_m[j] = i_sample;
        __imag__ fft_m[j] = 0;

        __real__ fft_in[i]  = i_sample;
        __imag__ fft_in[i]  = 0;
    }

	// STEP 3: convert the time domain samples to  frequency domain
	fftw_execute(plan_fwd);

	//STEP 4: we rotate the bins around by r-tuned_bin
    for (i = 0; i < MAX_BINS; i++)
    {
        int b =  i + TUNED_BINS;
        if (b >= MAX_BINS)
            b = b - MAX_BINS;
        if (b < 0)
            b = b + MAX_BINS;
        fft_freq[i] = fft_out[b];
    }

	// STEP 5:zero out the other sideband
	uint16_t rx_mode = radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].mode;
	uint16_t orig_rx_mode = rx_mode;   /* FT8/CW/RTTY get rewritten to USB below */
	if (rx_mode == MODE_LSB)
        memset(fft_freq, 0, sizeof(fftw_complex) * (MAX_BINS/2));
	/* D-STAR joins FM/AM/DRM in keeping BOTH halves. Its GMSK carrier sits
	 * on the dial and the signal spans ~±3 kHz around it, so zeroing the
	 * negative half would throw away everything below the dial — half the
	 * modulation — and the discriminator would see noise.
	 *
	 * Keeping both halves still yields a complex (I+jQ) baseband here: STEP 4
	 * already rotated the spectrum down by TUNED_BINS (512 bins = 24 kHz, the
	 * ADC frequency the dial lands on), and that rotation destroys the
	 * Hermitian symmetry a real input had about its own DC. fft_freq[i] is
	 * X[i+512], whose conjugate partner X[-(i+512)] now sits at bin -i-1024,
	 * far outside the ±6 kHz the filter keeps — so the imaginary part after
	 * the IFFT is genuinely non-zero. (A one-sideband cut is only needed for
	 * SSB, where the wanted signal lies entirely on one side of the dial.) */
	else if (rx_mode != MODE_FM && rx_mode != MODE_AM && rx_mode != MODE_DRM && rx_mode != MODE_DSTAR)
        memset((void *) fft_freq + (MAX_BINS/2 * sizeof(fftw_complex)), 0, sizeof(fftw_complex) * (MAX_BINS/2));

	// STEP 6: apply the filter to the signal,
	// in frequency domain we just multiply the filter
	// coefficients with the frequency domain samples
    for (i = 0; i < MAX_BINS; i++)
        fft_freq[i] *= rx_filter->fir_coeff[i];

    //STEP 7: convert back to time domain
    fftw_execute(plan_rev);

    // STEP 7.5: FM demodulation
    if (rx_mode == MODE_FM)
    {
        if (!fm_demod_ready)
        {
            fm_demod_temp = malloc(4 * MAX_BINS * sizeof(float));
            fm_demod_ready = (fm_demod_temp != NULL);
        }

        static complexf fm_iq_buf[1024];
        for (int k = 0; k < MAX_BINS / 2; k++)
        {
            fm_iq_buf[k].i = (float) creal(fft_time[k + (MAX_BINS / 2)]);
            fm_iq_buf[k].q = (float) cimag(fft_time[k + (MAX_BINS / 2)]);
        }

        fm_last_iq = fmdemod_quadri_cf(fm_iq_buf, fm_audio_buf,
                                       MAX_BINS / 2, fm_demod_temp, fm_last_iq);

        /* Flat for data, 300 Hz-3 kHz for voice, de-emphasis by the profile;
         * the profile's deviation reads FM_RX_LEVEL_AT_DEVIATION. */
        radio_profile *fp = &radio_h_dsp->profiles[radio_h_dsp->profile_active_idx];
        bool fm_voice = fp->operating_mode == OPERATING_MODE_FULL_VOICE;

        /* the voice squelch, on the channel's SNR and the CTCSS tone
         * (fm_audio.h), reads the discriminator before its filters; never
         * for a modem, which needs the noise */
        uint16_t sq = fp->fm_squelch, ctcss = fp->fm_ctcss_rx;
        bool fm_squelched = fm_voice && (sq || ctcss);
        static float fm_disc_buf[MAX_BINS / 2];
        if (fm_squelched)
            memcpy(fm_disc_buf, fm_audio_buf, sizeof(fm_disc_buf));
        else
            fm_rx_squelch.rate = 0;   /* set up afresh, closed, when it is next used */
        fm_audio_rx_setup(&fm_rx_audio, fm_voice, fm_emphasis_on(fp->fm_rx_emphasis, fm_voice),
                          fp->fm_deviation, FM_AUDIO_RATE_HZ);
        fm_audio_rx(&fm_rx_audio, fm_audio_buf, fm_audio_buf, MAX_BINS / 2,
                    fm_audio_carrier((const float *) fm_iq_buf, MAX_BINS / 2));

        static unsigned fm_rx_clip_blocks;
        if (++fm_rx_clip_blocks >= FM_RX_CLIP_REPORT_BLOCKS)
        {
            size_t counted;
            unsigned clipped;
            float peak;
            fm_rx_clip_blocks = 0;
            fm_audio_rx_stats(&fm_rx_audio, &counted, &clipped, &peak);
            if (clipped)
                HLOGW(LOG_C, "FM RX: %u of %zu samples with a carrier clipped in %d s, peak %.2f of "
                      "full scale (%.0f Hz deviation against fm_deviation %u%s)",
                      clipped, counted, FM_RX_CLIP_REPORT_S, peak,
                      peak / FM_RX_LEVEL_AT_DEVIATION * fm_rx_audio.deviation_hz,
                      fm_rx_audio.deviation_hz, fm_rx_audio.emphasis ? ", de-emphasis on" : "");
        }

        if (fp->agc != AGC_OFF)
            dsp_process_agc_float(fm_audio_buf);

        if (fm_squelched)
        {
            bool was_open = fm_rx_squelch.open;
            fm_squelch_setup(&fm_rx_squelch, sq, ctcss / 10.0, fm_rx_audio.deviation_hz, FM_AUDIO_RATE_HZ);
            if (fm_squelch_run(&fm_rx_squelch, (const float *) fm_iq_buf, fm_disc_buf,
                               fm_audio_buf, MAX_BINS / 2) != was_open)
                HLOGD(LOG_C, "FM squelch %s: %.1f dB SNR, tone %.0f Hz of deviation (%+.2f Hz off)",
                      fm_rx_squelch.open ? "open" : "closed", fm_rx_squelch.snr_db,
                      fm_rx_squelch.tone_hz, fm_rx_squelch.offset_hz);
        }

        /* the speaker's limiter is voice's: a modem gets what was sent, its
         * peaks included (fm_audio clips only at the codec's full scale) */
        if (fm_voice)
            limit_ff(fm_audio_buf, fm_audio_buf, MAX_BINS / 2, 0.95f);

        int32_t *output_speaker_int = (int32_t *)output_speaker;
        int32_t *output_loopback_int = (int32_t *)output_loopback;
        for (int k = 0; k < block_size; k++)
        {
            output_speaker_int[k] = (int32_t) (fm_audio_buf[k] * MAX_SAMPLE_VALUE);
            if ((k % 2) == 0)
            {
                output_loopback_int[k] = output_speaker_int[k] << 4;
                output_loopback_int[k + 1] = output_loopback_int[k];
            }
            output_speaker_int[k] <<= 8;
        }
        memset(output_tx, 0, block_size * (snd_pcm_format_width(format) / 8));
        return;
    }

    // STEP 7.6: AM demodulation
    if (rx_mode == MODE_AM)
    {
        static complexf am_iq_buf[1024];
        for (int k = 0; k < MAX_BINS / 2; k++)
        {
            am_iq_buf[k].i = (float) creal(fft_time[k + (MAX_BINS / 2)]);
            am_iq_buf[k].q = (float) cimag(fft_time[k + (MAX_BINS / 2)]);
        }

        amdemod_cf(am_iq_buf, fm_audio_buf, MAX_BINS / 2);

        static float am_dc_level = 0.0f;
        am_dc_level = fastdcblock_ff(fm_audio_buf, fm_audio_buf, MAX_BINS / 2, am_dc_level);

        if (radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].agc != AGC_OFF)
            dsp_process_agc_float(fm_audio_buf);

        limit_ff(fm_audio_buf, fm_audio_buf, MAX_BINS / 2, 0.95f);

        int32_t *output_speaker_int = (int32_t *)output_speaker;
        int32_t *output_loopback_int = (int32_t *)output_loopback;
        for (int k = 0; k < block_size; k++)
        {
            output_speaker_int[k] = (int32_t) (fm_audio_buf[k] * MAX_SAMPLE_VALUE);
            if ((k % 2) == 0)
            {
                output_loopback_int[k] = output_speaker_int[k] << 4;
                output_loopback_int[k + 1] = output_loopback_int[k];
            }
            output_speaker_int[k] <<= 8;
        }
        memset(output_tx, 0, block_size * (snd_pcm_format_width(format) / 8));
        return;
    }

    // STEP 7.65: D-STAR DV mode - FM discriminator -> 24 kHz -> modem ->
    // AMBE decode -> 8 kHz PCM -> 96 kHz speaker
    if (rx_mode == MODE_DSTAR)
    {
        dsp_dstar_init();

        /* FM discriminator scratch buffer, shared with the MODE_FM path
         * (lazily allocated on whichever mode runs first). */
        if (!fm_demod_ready)
        {
            fm_demod_temp = malloc(4 * MAX_BINS * sizeof(float));
            fm_demod_ready = (fm_demod_temp != NULL);
        }

        static complexf fm_iq_buf[1024];
        for (int k = 0; k < MAX_BINS / 2; k++)
        {
            fm_iq_buf[k].i = (float) creal(fft_time[k + (MAX_BINS / 2)]);
            fm_iq_buf[k].q = (float) cimag(fft_time[k + (MAX_BINS / 2)]);
        }


        {
            static FILE *iqdbgf = NULL;
            iqdbgf = dump_follow_trigger(iqdbgf, "/tmp/dstar_iq_dump", "/tmp/dstar_iq.s16", "DSTAR IQ");
            if (iqdbgf != NULL) {
                for (int k = 0; k < MAX_BINS / 2; k++) {
                    short sv;
                    float v;
                    v = (float)creal(fft_time[k + (MAX_BINS / 2)]) * 32767.0f;
                    if (v > 32767.0f) v = 32767.0f;
                    if (v < -32767.0f) v = -32767.0f;
                    sv = (short)v; fwrite(&sv, 2, 1, iqdbgf);
                    v = (float)cimag(fft_time[k + (MAX_BINS / 2)]) * 32767.0f;
                    if (v > 32767.0f) v = 32767.0f;
                    if (v < -32767.0f) v = -32767.0f;
                    sv = (short)v; fwrite(&sv, 2, 1, iqdbgf);
                }
            }
        }

        /* Direct atan2 FM discriminator (phase difference per sample,
         * output in Hz). This is the exact method verified offline against
         * the IC-7100 capture; csdr's fmdemod_quadri_cf produced only noise
         * in this DSP path. */
        {
            static float prev_phi = 0.0f;
            static bool  prev_valid = false;
            const float  fs = 96000.0f;
            for (int k = 0; k < MAX_BINS / 2; k++) {
                float phi = atan2f(fm_iq_buf[k].q, fm_iq_buf[k].i);
                float dphi = phi - prev_phi;
                prev_phi = phi;
                if (!prev_valid) {
                    dphi = 0.0f;
                    prev_valid = true;
                }
                while (dphi > (float)M_PI)  dphi -= 2.0f * (float)M_PI;
                while (dphi < -(float)M_PI) dphi += 2.0f * (float)M_PI;
                fm_audio_buf[k] = dphi * fs / (2.0f * (float)M_PI);
            }
        }

        {
            static FILE *dbgf = NULL;
            dbgf = dump_follow_trigger(dbgf, "/tmp/dstar_fm_dump", "/tmp/dstar_fm.s16", "DSTAR fm demod");
            if (dbgf != NULL) {
                for (int k = 0; k < MAX_BINS / 2; k++) {
                    float v = fm_audio_buf[k] * 10.0f;
                    if (v > 32767.0f) v = 32767.0f;
                    if (v < -32767.0f) v = -32767.0f;
                    short sv = (short)v;
                    fwrite(&sv, 2, 1, dbgf);
                }
            }
        }

        /* HF D-STAR: slow frequency drift between stations appears as a
         * discriminator DC offset. Remove it before the modem (the GMSK
         * data has no DC content itself). */
        {
            static float dstar_dc_state = 0.0f;
            dstar_dc_state = fastdcblock_ff(fm_audio_buf, fm_audio_buf, MAX_BINS / 2, dstar_dc_state);
        }

        /* Decimate 96 kHz -> 24 kHz (4:1).
         *
         * This deliberately does NOT use csdr's rational_resampler_ff():
         * that function returns input_processed alongside output_size and
         * cannot consume the last taps_length samples of a block, so
         * calling it per DSP block and ignoring input_processed silently
         * drops ~taps_length input samples every block. For audio that is
         * a small rate error; for a symbol-timed modem it is fatal — the
         * stream jumped forward ~25 samples (5 symbols) ~94 times a
         * second, which left every one of the 5 slicing phases equally
         * bad and put the measured rate at 22.1 kHz instead of 24 kHz.
         * D-STAR then never held bit timing: sync patterns matched only by
         * luck and the AMBE payload was noise.
         *
         * Instead keep the filter history across blocks and run the FIR
         * ourselves, which consumes every input sample and emits exactly
         * MAX_BINS/2/4 outputs per block — a true, continuous 24.000 kHz. */
        static float *rs_taps24 = NULL;
        static int    rs_taps24_len = 0;
        static float *rs_hist24 = NULL;          /* previous block's tail */
        static float  out24[2048];

        if (!rs_taps24) {
            rs_taps24_len = firdes_filter_len(0.05f);
            rs_taps24 = malloc((size_t) rs_taps24_len * sizeof(float));
            rs_hist24 = calloc((size_t) rs_taps24_len, sizeof(float));
            if (rs_taps24)
                rational_resampler_get_lowpass_f(rs_taps24, rs_taps24_len, 1, DSTAR_RX_DECIM,
                                                 WINDOW_BLACKMAN);
        }

        int n24 = 0;
        if (rs_taps24 && rs_hist24) {
            const int T = rs_taps24_len;
            const int n_in = MAX_BINS / 2;
            static float xext[2048 + 512];
            static float filt[2048 + 8];
            static float filt_prev = 0.0f;     /* last output of the previous block */
            static double frac_pos = 0.0;      /* fractional read position */

            /* history (T-1 samples) followed by this block */
            memcpy(xext, rs_hist24, (size_t) (T - 1) * sizeof(float));
            memcpy(xext + (T - 1), fm_audio_buf, (size_t) n_in * sizeof(float));

            /* Anti-alias filter every input sample, so the decimation phase
             * can be chosen freely below. */
            for (int o = 0; o < n_in; o++) {
                const float *w = xext + o;
                float acc = 0.0f;
                for (int k = 0; k < T; k++)
                    acc += w[k] * rs_taps24[k];
                filt[o] = acc * (float) DSTAR_RX_DECIM;
            }

            /* Resample at 4 input samples per output, corrected by
             * dstar_clock_ppm so the rig's 4800 baud lands on exactly 5
             * samples per symbol. Linear interpolation is ample here: the
             * stream is already band-limited to +/-6 kHz at 96 kHz. */
            /* A symbol lasts 20*(1+e) input samples when our sampling clock
             * runs fast by e, so it takes step = 4*(1+e) input samples per
             * output for the modem's fixed 5-samples-per-symbol to hold.
             * (This is a multiply: dividing corrects the wrong way and
             * doubles the error.) dstar_clock_track carries the running
             * estimate, seeded from dstar_clock_ppm. */
            const double step = (double) DSTAR_RX_DECIM *
                                (1.0 + dstar_clock_track * 1e-6);
            while (frac_pos < (double) n_in && n24 < (int) (sizeof(out24) / sizeof(out24[0]))) {
                int    i = (int) frac_pos;              /* 0 == filt_prev */
                double f = frac_pos - (double) i;
                float  a = (i == 0) ? filt_prev : filt[i - 1];
                float  b = filt[i];
                out24[n24++] = (float) ((1.0 - f) * a + f * b);
                frac_pos += step;
            }
            frac_pos -= (double) n_in;
            filt_prev = filt[n_in - 1];

            /* carry the tail so the next block continues the same stream */
            memcpy(rs_hist24, xext + n_in, (size_t) (T - 1) * sizeof(float));
        }

        if (n24 > 0) {
            float *rx24 = out24;
            /* Discriminator in Hz -> ±1.0 per ±5 kHz (matches the offline
             * verification), times the configured gain. */
            float gain = radio_h_dsp->dstar_rx_gain / 20000.0f;
            for (int k = 0; k < n24; k++)
                rx24[k] *= gain;

            /* Debug hook: while /tmp/dstar_rx24_dump exists, dump the 24 kHz
             * discriminator stream for offline analysis. Written as raw
             * float32 so the true excursion is visible -- an earlier s16
             * version clamped to +-1.0 and hid 28% of the samples. The file
             * is closed as soon as the trigger goes away, so a forgotten
             * dump cannot fill /tmp. */
            {
                static FILE *dbgf = NULL;
                bool want = access("/tmp/dstar_rx24_dump", F_OK) == 0;
                if (dbgf == NULL && want) {
                    dbgf = fopen("/tmp/dstar_rx24.f32", "wb");
                    HLOGI(LOG_C, "DSTAR rx24 dump active");
                } else if (dbgf != NULL && !want) {
                    fclose(dbgf);
                    dbgf = NULL;
                    HLOGI(LOG_C, "DSTAR rx24 dump closed");
                }
                if (dbgf != NULL)
                    fwrite(rx24, sizeof(float), (size_t) n24, dbgf);
            }

            sbitx_dstar_rx_process(dstar_rx, rx24, n24);

            /* Trim the clock estimate from the modem's sync timing. The
             * modem can only absorb ~99 ppm itself, so a larger offset
             * (this sbitx runs ~+300 ppm fast) has to be corrected here.
             *
             * The estimate is only REPORTED, never applied: it reads about
             * 99 ppm low because dstar_correlate_data_sync accepts the
             * earliest position in its +/-1 sample window that beats a
             * zeroed correlation, i.e. one sample early every superframe.
             * Live, that walked a good +301 ppm seed down to +1 and took
             * the decode with it. Closing this loop needs an unbiased
             * estimator -- the 4800 Hz line in the squared discriminator
             * signal, which reads this receiver at +281..+313 ppm. */
            /* Automatic clock correction from the 4800 Hz baud line. Gated
             * on the modem actually delivering frames, so receiver noise
             * between overs cannot move the estimate. */
            static long trk_last_frames;
            double trk_ppm;
            if (dstar_track_feed(rx24, n24, &trk_ppm)) {
                /* MEASURED ONLY -- deliberately not applied.
                 *
                 * Tried on the air: the per-window estimates swing +/-400 ppm
                 * (a 2 s window on a line only 5-12 dB above the floor is not
                 * enough integration), and applying them every 2 s yanked the
                 * resampling rate, slipping symbols. Mean FEC errors went from
                 * 1.5 to 2.6, zero-error frames from 270 to 50, headers to 0,
                 * and the audio audibly cut. The static dstar_clock_ppm is
                 * what works.
                 *
                 * To make this usable it needs far longer coherent
                 * integration (8-10 s), a deadband so small residuals are
                 * ignored, and a rate that is ramped rather than stepped --
                 * a timing discontinuity costs more than the error it
                 * corrects. */
                /* Kept for the calibration between overs (above) */
                if (dstar_rx_frame_count != trk_last_frames)
                    dstar_clock_cal_push(&dstar_cal, dstar_clock_track, trk_ppm);
                if (radio_h_dsp->dstar_verbose && dstar_rx_frame_count != trk_last_frames)
                    HLOGI(LOG_C, "DSTAR: baud line reads %+.0f ppm (clock held at %+.0f)",
                            trk_ppm, dstar_clock_track);
                trk_last_frames = dstar_rx_frame_count;
            }

            double err_ppm;
            if (sbitx_dstar_rx_take_clock_error(dstar_rx, &err_ppm)) {
                /* Reported, but only APPLIED when explicitly enabled: this
                 * estimator reads ~99 ppm low because the sync correlator
                 * accepts the earliest position in its +/-1 sample window
                 * that beats a zeroed correlation, one sample early every
                 * superframe. Measured live it walked a good +301 ppm seed
                 * down to +1 and took the decode with it. The unbiased
                 * replacement is a baud-line measurement (the 4800 Hz line
                 * in the squared discriminator signal), which reads this
                 * receiver at +281..+313 ppm consistently. */
                (void) err_ppm;   /* biased low; superseded by the baud-line tracker */
            }
        }

        /* Render the decoded PCM FIFO (8 kHz) to the 96 kHz speaker */
        int32_t *output_speaker_int = (int32_t *)output_speaker;
        int32_t *output_loopback_int = (int32_t *)output_loopback;
        static float pcm_pos = 0.0f;  /* fractional 8 kHz read position */
        const float step = 8000.0f / 96000.0f;

        /* Websocket mirror: 96 kHz -> audio_sample_rate (48 kHz by default). */
        int16_t ws_pcm[2048];
        int     ws_n = 0;
        uint32_t ws_rate = radio_h_dsp->audio_sample_rate;
        int      ws_decim = (ws_rate > 0) ? (int) (96000u / ws_rate) : 0;
        if (ws_decim < 1)
            ws_decim = 1;

        /* Jitter buffer.
         *
         * The modem hands over 160 samples in one burst every 20 ms, while
         * this loop drains 85.33 samples per 10.67 ms block. The average
         * rates match exactly, but without a buffer the FIFO level swings
         * 160 -> 75 -> underrun before the next frame lands, so a hole was
         * punched in the audio roughly every second block (~50 Hz breakup)
         * and the old accounting discarded real samples on the way. Hold a
         * few frames before starting, and once dry, mute and re-fill rather
         * than stuttering. */
        int pcm_avail = dstar_pcm_count();
        const float *pcm_rd = dstar_pcm_rb_ready
                            ? (const float *) ring_buffer_read_address(&dstar_pcm_rb)
                            : NULL;

        if (!dstar_playing && pcm_avail >= DSTAR_PCM_PREBUF)
            dstar_playing = true;

        /* Long-term drift: the rig's codec clock and ours are independent, so
         * the buffer slowly fills or empties. Nudge the read rate instead of
         * waiting for a dropout or an overflow. */
        float rate = step;
        if (dstar_playing) {
            if (pcm_avail > DSTAR_PCM_PREBUF * 3)
                rate = step * 1.002f;          /* running long: catch up */
            else if (pcm_avail < DSTAR_PCM_PREBUF / 2)
                rate = step * 0.998f;          /* running short: ease off */
        }

        for (int k = 0; k < block_size; k++)
        {
            float s = 0.0f;
            if (dstar_playing && pcm_rd != NULL)
            {
                int idx = (int) pcm_pos;
                if (idx + 1 < pcm_avail)
                {
                    /* Linear interpolation for the 8 kHz -> 96 kHz step; the
                     * old zero-order hold added needless harshness. */
                    float f = pcm_pos - (float) idx;
                    s = ((1.0f - f) * pcm_rd[idx] + f * pcm_rd[idx + 1])
                        * radio_h_dsp->dstar_af_gain;
                    pcm_pos += rate;
                }
                else
                {
                    dstar_playing = false;   /* ran dry: mute until refilled */
                }
            }
            if (s > 0.95f) s = 0.95f;
            if (s < -0.95f) s = -0.95f;

            output_speaker_int[k] = (int32_t) (s * MAX_SAMPLE_VALUE);
            if ((k % 2) == 0)
            {
                output_loopback_int[k] = output_speaker_int[k] << 4;
                output_loopback_int[k + 1] = output_loopback_int[k];
            }
            output_speaker_int[k] <<= 8;

            /* Mirror the decoded voice into the websocket RX ring so it can
             * be heard over the network, not only on the rig's own speaker.
             * The embedded DSP path never fed this ring (nothing calls
             * sbitx_bridge_push_rx here), even though the hfsignals pipeline
             * advertises RADIO_PIPELINE_CAP_WS_RX_AUDIO. The ring carries
             * audio_sample_rate, so decimate the 96 kHz speaker stream to
             * that rate. */
            if (ws_decim > 0 && (k % ws_decim) == 0 && ws_n < (int) (sizeof(ws_pcm) / sizeof(ws_pcm[0])))
                ws_pcm[ws_n++] = (int16_t) (s * 32767.0f);

        }

        if (ws_n > 0)
            sbitx_bridge_push_rx(radio_h_dsp, ws_pcm, (size_t) ws_n);

        if (radio_h_dsp->dstar_verbose) {
            static int dbg_blocks = 0;
            static float dbg_peak = 0.0f;
            for (int k = 0; k < (int) block_size; k++) {
                float v = (float) output_speaker_int[k] / (float) (1 << 8) / (float) MAX_SAMPLE_VALUE;
                if (v < 0) v = -v;
                if (v > dbg_peak) dbg_peak = v;
            }
            if (++dbg_blocks >= 94 && (pcm_avail > 0 || dstar_playing || dbg_peak > 0.0f)) {
                HLOGI(LOG_C, "DSTAR audio: ring=%d playing=%d pcm_pos=%.1f peak=%.4f af_gain=%.2f",
                        pcm_avail, (int) dstar_playing, pcm_pos, dbg_peak,
                        radio_h_dsp->dstar_af_gain);
                dbg_blocks = 0;
                dbg_peak = 0.0f;
            }
        }

        /* Consume only what was actually rendered, never more than the FIFO
         * holds — the previous version dropped the whole FIFO on underrun. */
        /* Consume only what was actually rendered, never more than the ring
         * holds -- an earlier version dropped the whole buffer on underrun. */
        if (!dstar_playing && pcm_avail == 0)
            pcm_pos = 0.0f;     /* idle: start the next over from the top */

        if ((int) pcm_pos > 0 && pcm_avail > 0) {
            int consumed = (int) pcm_pos;
            if (consumed > pcm_avail)
                consumed = pcm_avail;
            ring_buffer_read_advance(&dstar_pcm_rb, (size_t) consumed * sizeof(float));
            pcm_pos -= (float) consumed;
        }

        memset(output_tx, 0, block_size * (snd_pcm_format_width(format) / 8));
        return;
    }

    // STEP 7.7: DRM via Dream (sbitx_drm.h): the IQ around the dial at
    // 48 kHz in, the decoded audio back at 96 kHz. Receiving means the over
    // has ended: Dream's transmitter, if one ran, goes (nothing otherwise).
    sbitx_drm_tx_stop();
    if (rx_mode == MODE_DRM)
    {
        static float drm_i[MAX_BINS/2], drm_q[MAX_BINS/2], drm_audio[1024];
        static time_t drm_rx_tried;

        if (!sbitx_drm_rx_running() && drm_resamplers() && time(NULL) - drm_rx_tried >= 5)
        {
            char dir[RECORDING_PATH_MAX + 16];

            /* a Dream that died, or never came up, is tried again every 5 s */
            drm_rx_tried = time(NULL);
            sbitx_drm_rx_stop();
            drm_dir(dir, sizeof(dir), "rx");
            sbitx_drm_rx_start(radio_h_dsp->dream_path, dir);
            drm_rx_fifo_n = 0;
        }

        for (int k = 0; k < MAX_BINS / 2; k++)
        {
            drm_i[k] = (float) creal(fft_time[k + (MAX_BINS / 2)]);
            drm_q[k] = (float) cimag(fft_time[k + (MAX_BINS / 2)]);
        }

        if (drm_rs_ready)
        {
            size_t ni = stream_resampler_run(&drm_rx_down_i, drm_i, MAX_BINS / 2);
            size_t nq = stream_resampler_run(&drm_rx_down_q, drm_q, MAX_BINS / 2);
            sbitx_drm_rx_iq(drm_rx_down_i.out, drm_rx_down_q.out, ni < nq ? ni : nq);

            /* this block's worth of audio, at 96 kHz */
            size_t a = sbitx_drm_rx_audio(drm_audio, block_size / 2);
            if (a)
            {
                size_t u = stream_resampler_run(&drm_rx_up, drm_audio, a);
                size_t room = sizeof(drm_rx_fifo) / sizeof(drm_rx_fifo[0]) - drm_rx_fifo_n;
                if (u > room)
                    u = room;
                memcpy(drm_rx_fifo + drm_rx_fifo_n, drm_rx_up.out, u * sizeof(float));
                drm_rx_fifo_n += u;
            }
        }

        int32_t *output_speaker_int = (int32_t *)output_speaker;
        int32_t *output_loopback_int = (int32_t *)output_loopback;
        size_t use = drm_rx_fifo_n < block_size ? drm_rx_fifo_n : block_size;

        for (int k = 0; k < (int) block_size; k++)
        {
            float v = (size_t) k < use ? drm_rx_fifo[k] : 0.0f;
            output_speaker_int[k] = (int32_t) (v * MAX_SAMPLE_VALUE);
            if ((k % 2) == 0)
            {
                output_loopback_int[k] = output_speaker_int[k] << 4;
                output_loopback_int[k + 1] = output_loopback_int[k];
            }
            output_speaker_int[k] <<= 8;
        }
        drm_rx_fifo_n -= use;
        memmove(drm_rx_fifo, drm_rx_fifo + use, drm_rx_fifo_n * sizeof(float));

        memset(output_tx, 0, block_size * (snd_pcm_format_width(format) / 8));
        return;
    }
    else
    {
        sbitx_drm_rx_stop();            /* out of DRM: Dream's receiver goes */
    }

    // STEP 7.8: FT8 and JS8 - SSB demod + optional decode
    if (rx_mode == MODE_FT8 || rx_mode == MODE_JS8)
    {
        rx_mode = MODE_USB;
    }

    // STEP 7.9: CW mode - SSB demod + tone detection
    if (rx_mode == MODE_CW)
    {
        static bool cw_rx_inited = false;
        if (!cw_rx_inited)
        {
            sbitx_cw_init(radio_h_dsp->cw_wpm, radio_h_dsp->cw_pitch);
            cw_rx_inited = true;
        }

        rx_mode = MODE_USB;
    }

    // STEP 7.10: RTTY mode - SSB demod + FSK detection
    if (rx_mode == MODE_RTTY)
    {
        static bool rtty_rx_inited = false;
        if (!rtty_rx_inited)
        {
            sbitx_rtty_init(radio_h_dsp->rtty_baud, radio_h_dsp->rtty_mark,
                            radio_h_dsp->rtty_shift);
            rtty_rx_inited = true;
        }

        rx_mode = MODE_USB;
    }

	//STEP 8 : Digital voice RX (before voice DSP to get clean complex IQ)
    if (radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].digital_voice)
    {
        static double rx_baseband_i[MAX_BINS/2];
        static double rx_baseband_q[MAX_BINS/2];
        static double speech_out[MAX_BINS/2];

        for (int k = 0; k < MAX_BINS/2; k++)
        {
            rx_baseband_i[k] = creal(fft_time[k + (MAX_BINS/2)]);
            rx_baseband_q[k] = cimag(fft_time[k + (MAX_BINS/2)]);
        }

        dsp_process_digital_voice_rx(rx_baseband_i, rx_baseband_q, block_size, speech_out);

        int32_t *output_speaker_int = (int32_t *)output_speaker;
        int32_t *output_loopback_int = (int32_t *)output_loopback;

        /* FARGAN already produces full-scale PCM. Leave speaker gain to
         * the mixer so loud syllables retain their waveform. */
        for (int k = 0; k < block_size; k++)
        {
            double s = speech_out[k];
            if (s >  0.95) s =  0.95;
            if (s < -0.95) s = -0.95;
            output_speaker_int[k] = (int32_t)(s * MAX_SAMPLE_VALUE);
            output_speaker_int[k] *= 256;

            /* The modem feed carries the channel, as it does on a Hamlib rig,
             * not the decoded speech: ALE has to hear the other station hang
             * up during a digital voice link. */
            if ((k % 2) == 0)
            {
                double ch = rx_baseband_q[k];
                if (ch >  0.95) ch =  0.95;
                if (ch < -0.95) ch = -0.95;
                output_loopback_int[k] = (int32_t)(ch * MAX_SAMPLE_VALUE) * 16;
                output_loopback_int[k + 1] = output_loopback_int[k];
            }
        }

        memset(output_tx, 0, block_size * (snd_pcm_format_width(format) / 8));
        return;
    }

    // STEP 9 : Voice RX DSP chain
    for (int i = 0; i < MAX_BINS / 2; i++)
        rx_float_buf[i] = (float) cimag(fft_time[i + (MAX_BINS / 2)]);

    if (orig_rx_mode == MODE_USB || orig_rx_mode == MODE_LSB)
        scan_meter_ssb(&radio_h_dsp->ale_meter, rx_float_buf, MAX_BINS / 2);

    /* Digital-mode RX decode taps the clean demod here (pre NR/AGC, which
     * would distort FSK/CW timing). No-op for voice/FM/AM/DRM modes. */
    dsp_digi_rx_decode(orig_rx_mode, rx_float_buf, MAX_BINS / 2,
                       (int)(radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].freq / 1000));

    // 9a: DC block
    rx_dc_state = dcblock_ff(rx_float_buf, rx_float_out, MAX_BINS / 2, 0.999f, rx_dc_state);

    // 9b: Noise reduction (libspecbleach adaptive denoiser, rx_denoise.h),
    // back into rx_float_buf, on the profiles radio_profile_denoised says:
    // this audio is the loopback's too, so never on the modem's profile.
    // Without it the DC-blocked audio goes on: it went on without the DC
    // block, which only the denoiser's path used.
    if (radio_profile_denoised(&radio_h_dsp->profiles[radio_h_dsp->profile_active_idx]))
    {
        rx_denoise_run_f(&nr_rx, 96000, radio_h_dsp->rx_nr_reduction_db,
                         radio_h_dsp->rx_nr_strength, rx_float_out, rx_float_buf, MAX_BINS / 2);
    }
    else
    {
        if (nr_rx.sb)
            rx_denoise_reset(&nr_rx);   /* back on, it learns the noise afresh */
        memcpy(rx_float_buf, rx_float_out, (MAX_BINS / 2) * sizeof(float));
    }

    // 9c: AGC
    if (radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].agc != AGC_OFF)
    {
        dsp_process_agc_float(rx_float_buf);
    }

    // 9d: Soft limiter
    limit_ff(rx_float_buf, rx_float_buf, MAX_BINS / 2, 0.95f);

    for (int i = 0; i < MAX_BINS / 2; i++)
        __imag__ (fft_time[i + (MAX_BINS / 2)]) = (double) rx_float_buf[i];

    // STEP 10: output conversion
    int32_t *output_speaker_int = (int32_t *)output_speaker;
    int32_t *output_loopback_int = (int32_t *) output_loopback;
    for (i = 0; i < block_size; i++)
    {
        output_speaker_int[i] = (int32_t) (cimag(fft_time[i+(MAX_BINS/2)]) * MAX_SAMPLE_VALUE);
        if ((i % 2) == 0)
        {
            output_loopback_int[i] = output_speaker_int[i] << 4;
            output_loopback_int[i + 1] = output_loopback_int[i];
        }
        output_speaker_int[i] <<= 8;
    }

    memset(output_tx, 0, block_size * (snd_pcm_format_width(format) / 8));
}

// - signal_input: 96 kHz mono input from mic or 48 kHz stereo input from loopback
// - output_speaker: NULL buffer
// - output_loopback: NULL buffer
// - output_tx: output to tx with the input baseband (eg. 0 to 3 kHz) upconverted to passband in LSB or USB
// - block_size: number of samples, hardcoded to 1024 for now
// - input_is_48k_stereo: if true, input is 48 kHz stereo (loopback), otherwise, 96 kHz mono (mic)
/* A digital mode's tone into the TX: the encoder's peak brought to the full
 * scale, times digi_tx_gain up to 1 (on the sBitx the power level sets the
 * power; more would clip the tone towards a square, its harmonics inside
 * the passband), and kept inside it. */
static float digi_tone_to_tx(float tone, float encoder_peak)
{
    const float full = (float) TX_AUDIO_LIMIT;
    float v = tone * full / encoder_peak * fminf(radio_h_dsp->digi_tx_gain, 1.0f);
    if (v > full)
        v = full;
    else if (v < -full)
        v = -full;
    return v;
}

void dsp_process_tx(uint8_t *signal_input, uint8_t *output_speaker, uint8_t *output_loopback, uint8_t *output_tx, uint32_t block_size, bool input_is_48k_stereo)
{
    dsp_radae_follow_profile();

    static double loopback_in[512]; // n_samples / 2
    static double signal_input_f[1024]; // n_samples

    int32_t *signal_input_int = (int32_t *) signal_input;
    int32_t *signal_output_int = (int32_t *) output_tx;

    if (block_size != 1024)
    {
        HLOGI(LOG_C, "This code uses 1024 samples for the fft");
        shutdown_ = true;
        return;
    }

    //fix the burst at the start of transmission
    if (tx_starting)
    {
        digi_tx_new_over = true;
        tx_over_blocks = 0;
        tx_over_peak_fs = 0.0;
        tx_over_peak_codec = 0.0;
        tx_over_clipped = 0;
        fft_reset_m_bins();
        clear_loopback_buffers();    /* never the codec's rings: see there */
        cessb_was_on = false;
        if (loop_up_ready)
            upsample2_reset(&loop_up);
        if (radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].mode == MODE_DRM
                && drm_resamplers())
            drm_tx_begin();
        tx_starting = false;
    }

    //first add the previous M samples
    memcpy(fft_in, fft_m, MAX_BINS/2 * sizeof(fftw_complex));

    double i_sample;
    int i, j = 0;
    // prepare data from loopback... 48kHz stereo to 96 kHz mono
    if (radio_h_dsp->tone_generation)
    {
        /* The test tone at full scale, as every other mode's peak: at
         * power 100 it is the PA's peak (sbitx_txcal.h), at 50 half of it. */
        for (i = 0; i < block_size; i++)
        {
            signal_input_f[i] = TX_AUDIO_LIMIT * (double) vfo_read(&tone) / VFO_TONE_PEAK;
        }
    }
    else if (input_is_48k_stereo)
    {
        for (i = 0; i < block_size; i = i + 2)
        {
            /* a modem's full-scale sample is the full scale: under the
             * limiter, which would clip it */
            loopback_in[i/2] = TX_AUDIO_LIMIT * (signal_input_int[i] >> 8) / MAX_SAMPLE_VALUE;
        }

        /* Every input sample in, exactly block_size samples out: see
         * upsample2.c for why this is not csdr's rational_resampler_ff(). */
        if (!loop_up_ready)
            loop_up_ready = (upsample2_init(&loop_up, 0.05f, 512) == 0);

        float loop_f[512];
        float resamp_out[1024];
        for (i = 0; i < block_size / 2; i++)
            loop_f[i] = (float) loopback_in[i];

        if (loop_up_ready)
        {
            upsample2_process(&loop_up, loop_f, block_size / 2, resamp_out);
            for (i = 0; i < block_size; i++)
                signal_input_f[i] = (double) resamp_out[i];
        }
        else
        {
            for (i = 0; i < block_size; i++)
                signal_input_f[i] = 0.0;
        }
    }
    else // mic input from wm8731
    {
        for (i = 0; i < block_size; i++)
        {
            signal_input_f[i] = (1.0 * (signal_input_int[i] >> 8)) / MAX_SAMPLE_VALUE;
        }
    }

    bool digital_voice = radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].digital_voice;
    uint16_t tx_mode = radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].mode;

    // CW TX: pop messages from the digi_tx queue, encode to a 96 kHz
    // audio stream via sbitx_cw_encode (which already does the DDS at
    // cw_pitch with raised-cosine envelope), and feed the FFT TX path.
    // Emits silence when the queue is empty so PTT held with no
    // pending text doesn't loop a stale message.
    const double tx_cal_drive = radio_h_dsp->tx_cal_drive;
    if (tx_cal_drive > 0.0)
    {
        /* TX power calibration (sbitx_txcal.h): a steady full-scale tone */
        static double cal_phase = 0.0;
        for (i = MAX_BINS/2; i < MAX_BINS; i++)
        {
            cal_phase += 2.0 * M_PI * TX_CAL_TONE_HZ / TX_RATE_HZ;
            if (cal_phase > 2.0 * M_PI)
                cal_phase -= 2.0 * M_PI;
            int k = i - MAX_BINS/2;
            fft_in[i] = TX_AUDIO_LIMIT * sin(cal_phase);
            fft_m[k]  = fft_in[i];
        }
    }
    else if (tx_mode == MODE_CW)
    {
        static bool   cw_tx_inited = false;
        /* 8 s of CW audio at 96 kHz, a part of the message at a time:
         * whole words, the next part when this one has gone out
         * (sbitx_cw_encode_part). A longer message was cut at 8 s. */
        static float  cw_audio[96000 * 8];
        static int    cw_audio_len = 0;
        static int    cw_audio_pos = 0;
        static char   cw_text[DIGI_TX_MSG_MAX];
        static const char *cw_rest = "";

        if (!cw_tx_inited)
        {
            sbitx_cw_init(radio_h_dsp->cw_wpm, radio_h_dsp->cw_pitch);
            cw_tx_inited = true;
        }

        if (digi_tx_new_over) {
            cw_audio_pos = cw_audio_len;
            cw_rest = "";                  /* what an unkeyed over left unsent */
            digi_tx_new_over = false;
        }
        if (cw_audio_pos >= cw_audio_len)
        {
            if (!*cw_rest && digi_tx_queue_pop(&radio_h_dsp->digi_tx, cw_text, sizeof(cw_text)))
            {
                cw_rest = cw_text;
                digi_tx_log("CW", cw_text, radio_h_dsp->cw_pitch);
            }
            if (*cw_rest)
            {
                /* Busy from the moment the text leaves the queue: FT8's
                 * encode + 8x upsample takes long enough that io_tick
                 * saw an empty queue and an idle DSP, and unkeyed. */
                digi_tx_sending = true;
                cw_audio_len = sbitx_cw_encode_part(
                    &cw_rest, cw_audio,
                    (int) (sizeof(cw_audio) / sizeof(cw_audio[0])),
                    radio_h_dsp->cw_wpm, radio_h_dsp->cw_pitch);
                cw_audio_pos = 0;
            }
            else
            {
                cw_audio_len = 0;  /* empty queue → silence */
            }
        }

        for (i = MAX_BINS/2; i < MAX_BINS; i++)
        {
            float tone = (cw_audio_pos < cw_audio_len)
                         ? cw_audio[cw_audio_pos++] : 0.0f;
            tone = digi_tone_to_tx(tone, SBITX_CW_TONE_PEAK);
            int k = i - MAX_BINS/2;
            fft_in[i] = (double) tone;
            fft_m[k]  = fft_in[i];
        }
        /* and between parts: the control loop must not unkey there */
        digi_tx_sending = cw_audio_pos < cw_audio_len || *cw_rest;
    }
    // FT8 TX: pop messages from the digi_tx queue, encode to 12 kHz
    // GFSK audio via sbitx_ft8_encode, then upsample 8× to 96 kHz once
    // at message-pop time using a short anti-aliasing FIR. The DSP
    // loop just reads from the pre-expanded buffer like CW and RTTY
    // do — no per-sample interpolation in the hot path.
    else if (tx_mode == MODE_FT8)
    {
        /* 16 s @ 12 kHz scratch buffer for the encoder, then 16 s @
         * 96 kHz for the upsampled signal that the DSP loop drains. */
        static float ft8_audio_12k[192000];
        static float ft8_audio_96k[192000 * 8];
        static int   ft8_audio_96k_len = 0;
        static int   ft8_audio_96k_pos = 0;

        if (digi_tx_new_over) {
            ft8_audio_96k_pos = ft8_audio_96k_len;
            digi_tx_new_over = false;
        }
        if (ft8_audio_96k_pos >= ft8_audio_96k_len)
        {
            char text[DIGI_TX_MSG_MAX];
            if (digi_tx_queue_pop(&radio_h_dsp->digi_tx, text, sizeof(text)))
            {
                /* Busy from the moment the text leaves the queue: FT8's
                 * encode + 8x upsample takes long enough that io_tick
                 * saw an empty queue and an idle DSP, and unkeyed. */
                digi_tx_sending = true;
                /* Center FT8 GFSK tones around 1500 Hz inside the SSB
                 * passband, matching the pattern the RX path expects. */
                int n12 = sbitx_ft8_encode(
                    text, ft8_audio_12k,
                    (int) (sizeof(ft8_audio_12k) / sizeof(ft8_audio_12k[0])),
                    (float) FT8_TX_TONE_HZ);
                if (n12 < 0) {
                    /* Not encodable (free text is at most 13 characters
                     * of A-Z 0-9 space + - . / ?): send and log nothing
                     * rather than a "tx" line for a message never sent. */
                    HLOGE(LOG_C, "FT8 tx: cannot encode \"%s\"", text);
                    n12 = 0;
                }

                /* 8× upsample: zero-stuff then convolve with a small
                 * sinc-windowed lowpass at fc ≈ 5 kHz (well above the
                 * 1500 Hz FT8 carrier, well below the SSB filter edge).
                 * 33-tap symmetric FIR; centre tap is t=0. */
                static const int  NTAPS = 33;
                static const int  HALF  = 16;       /* (NTAPS - 1) / 2 */
                static float taps[33];
                static bool taps_inited = false;
                if (!taps_inited) {
                    /* Windowed sinc: hann × sinc(2*fc/fs * n) where
                     * fc = 5 kHz, fs = 96 kHz. */
                    double sum = 0.0;
                    for (int t = 0; t < NTAPS; t++) {
                        int n = t - HALF;
                        double x = (n == 0) ? 1.0
                                            : sin(2.0 * M_PI * 5000.0 / 96000.0 * n) /
                                              (M_PI * n);
                        double w = 0.5 - 0.5 * cos(2.0 * M_PI * t / (NTAPS - 1));
                        taps[t] = (float) (x * w);
                        sum += taps[t];
                    }
                    /* DC gain → 1 (insertion loss compensated). */
                    for (int t = 0; t < NTAPS; t++) taps[t] /= (float) sum;
                    taps_inited = true;
                }

                int n96 = n12 * 8;
                if (n96 > (int) (sizeof(ft8_audio_96k) / sizeof(ft8_audio_96k[0])))
                    n96 = (int) (sizeof(ft8_audio_96k) / sizeof(ft8_audio_96k[0]));

                memset(ft8_audio_96k, 0, sizeof(float) * n96);
                /* Place 12 kHz samples at every 8th 96 kHz position,
                 * then convolve with the AA FIR. */
                for (int j = 0; j < n96; j++) {
                    if ((j % 8) != 0) continue;
                    float s = ft8_audio_12k[j / 8];
                    for (int t = 0; t < NTAPS; t++) {
                        int idx = j + t - HALF;
                        if (idx >= 0 && idx < n96)
                            ft8_audio_96k[idx] += s * taps[t];
                    }
                }
                /* Compensate for the 1/8 zero-stuffing energy loss. */
                for (int j = 0; j < n96; j++)
                    ft8_audio_96k[j] *= 8.0f;

                ft8_audio_96k_len = n96;
                ft8_audio_96k_pos = 0;

                if (n96 > 0)
                    digi_tx_log("FT8", text, FT8_TX_TONE_HZ);
            }
            else
            {
                ft8_audio_96k_len = 0;  /* empty queue → silence */
            }
        }

        for (i = MAX_BINS/2; i < MAX_BINS; i++)
        {
            float tone = (ft8_audio_96k_pos < ft8_audio_96k_len)
                         ? ft8_audio_96k[ft8_audio_96k_pos++] : 0.0f;
            tone = digi_tone_to_tx(tone, DIGI_UNIT_TONE_PEAK);
            int k = i - MAX_BINS/2;
            fft_in[i] = (double) tone;
            fft_m[k]  = fft_in[i];
        }
        digi_tx_sending = ft8_audio_96k_pos < ft8_audio_96k_len;
    }
    /* JS8 TX: the message's frames, one a period at JS8Call's start delay
     * (silence until then), each 79 tones of continuous-phase FSK made
     * here at 96 kHz a sample at a time: no buffer, even for Slow. */
    else if (tx_mode == MODE_JS8)
    {
        enum { RATE96 = 96000, UP = RATE96 / JS8_SAMPLE_RATE, RAMP96 = RATE96 / 200 };   /* 5 ms */
        static js8_tx_frame frames[JS8_TX_MAX_FRAMES];
        static int          nframes = 0, next = 0, sym96 = 1;
        static js8_submode  sub = JS8_SUB_NORMAL;
        static int          tones[JS8_NN];
        static long         gap = 0, pos = 0, len = 0;   /* 96 kHz samples */
        static double       phase = 0.0, spacing = 0.0;

        if (digi_tx_new_over) {          /* a new over: nothing left of the last */
            next = nframes;
            gap = 0;
            pos = len;
            digi_tx_new_over = false;
        }
        if (gap == 0 && pos >= len) {
            if (next >= nframes) {
                char text[DIGI_TX_MSG_MAX], call[JS8_MSG_CALL_MAX], grid[JS8_GRID_LEN + 1];
                nframes = next = 0;
                if (digi_tx_queue_pop(&radio_h_dsp->digi_tx, text, sizeof(text))) {
                    sub = js8_tx_submode(radio_h_dsp->js8_submodes);
                    if (!js8_station(radio_h_dsp, call, sizeof call, grid))
                        HLOGE(LOG_C, "JS8 tx: no main:callsign; not sent");
                    else if ((nframes = js8_msg_pack(call, grid, text, sub != JS8_SUB_NORMAL, frames,
                                                     JS8_TX_MAX_FRAMES)) <= 0)
                        HLOGE(LOG_C, "JS8 tx: cannot pack \"%s\"", text);
                    else
                        digi_tx_log("JS8", text, JS8_TX_TONE_HZ);
                    if (nframes < 0)
                        nframes = 0;
                }
            }
            const js8_submode_params *p = js8_submode_get(sub);
            if (next < nframes &&
                js8_encode(frames[next].frame, frames[next].type, p->costas, tones)) {
                double now = digi_log_now();
                gap = (long) ((js8_tx_next_start(sub, now) - now) * RATE96);
                if (gap < 0)
                    gap = 0;
                sym96 = p->symbol * UP;
                spacing = (double) JS8_SAMPLE_RATE / p->symbol;
                len = (long) JS8_NN * sym96;
                pos = 0;
                phase = 0.0;
                next++;
            } else {
                next = nframes;
            }
        }

        for (i = MAX_BINS/2; i < MAX_BINS; i++)
        {
            float tone = 0.0f;
            if (gap > 0) {
                gap--;
            } else if (pos < len) {
                phase += 2.0 * M_PI * (JS8_TX_TONE_HZ + tones[pos / sym96] * spacing) / RATE96;
                if (phase > 2.0 * M_PI)
                    phase -= 2.0 * M_PI;
                double ramp = pos < RAMP96 ? 0.5 - 0.5 * cos(M_PI * pos / RAMP96)
                            : pos >= len - RAMP96 ? 0.5 - 0.5 * cos(M_PI * (len - 1 - pos) / RAMP96)
                            : 1.0;
                tone = (float) (ramp * sin(phase));
                pos++;
            }
            tone = digi_tone_to_tx(tone, DIGI_UNIT_TONE_PEAK);
            int k = i - MAX_BINS/2;
            fft_in[i] = (double) tone;
            fft_m[k]  = fft_in[i];
        }
        digi_tx_sending = gap > 0 || pos < len || next < nframes;
    }
    // RTTY TX: FSK modulator. Pulls one message at a time from the
    // websocket digi_tx_queue (filled by `digi_send`); emits silence
    // when the queue is empty so PTT held with no pending text doesn't
    // loop a stale message.
    else if (tx_mode == MODE_RTTY)
    {
        static bool  rtty_inited      = false;
        /* 8 s at 96 kHz, a part of the message at a time (whole words,
         * sbitx_rtty_encode_part): a longer one was cut at 8 s. The old
         * 8192-sample (~0.085 s) buffer truncated RTTY to less than one
         * Baudot character. */
        static float rtty_audio[96000 * 8];
        static int   rtty_audio_len   = 0;
        static int   rtty_audio_pos   = 0;
        static char  rtty_text[DIGI_TX_MSG_MAX];
        static const char *rtty_rest = NULL;     /* NULL: no message going out */

        if (!rtty_inited)
        {
            sbitx_rtty_init(radio_h_dsp->rtty_baud, radio_h_dsp->rtty_mark,
                            radio_h_dsp->rtty_shift);
            rtty_inited = true;
        }

        /* When the previous message has been fully clocked out, see if
         * there's another one waiting. If not, emit silence. */
        if (digi_tx_new_over) {
            rtty_audio_pos = rtty_audio_len;
            rtty_rest = NULL;              /* what an unkeyed over left unsent */
            digi_tx_new_over = false;
        }
        if (rtty_audio_pos >= rtty_audio_len)
        {
            bool first = false;
            if ((!rtty_rest || !*rtty_rest) &&
                digi_tx_queue_pop(&radio_h_dsp->digi_tx, rtty_text, sizeof(rtty_text)))
            {
                rtty_rest = rtty_text;
                first = true;
                /* Also log the outbound message, so `digi_messages` shows what
                 * we transmitted. */
                digi_tx_log("RTTY", rtty_text, radio_h_dsp->rtty_mark);
            }
            if (rtty_rest && (first || *rtty_rest))
            {
                /* Busy from the moment the text leaves the queue: FT8's
                 * encode + 8x upsample takes long enough that io_tick
                 * saw an empty queue and an idle DSP, and unkeyed. */
                digi_tx_sending = true;
                rtty_audio_len = sbitx_rtty_encode_part(
                    &rtty_rest, first, rtty_audio,
                    (int) (sizeof(rtty_audio) / sizeof(rtty_audio[0])),
                    radio_h_dsp->rtty_baud,
                    radio_h_dsp->rtty_mark,
                    radio_h_dsp->rtty_shift);
                rtty_audio_pos = 0;
                if (!*rtty_rest)
                    rtty_rest = NULL;
            }
            else
            {
                rtty_audio_len = 0;  /* empty queue → silence */
            }
        }

        for (i = MAX_BINS/2; i < MAX_BINS; i++)
        {
            float tone = (rtty_audio_pos < rtty_audio_len)
                         ? rtty_audio[rtty_audio_pos++] : 0.0f;
            tone = digi_tone_to_tx(tone, SBITX_RTTY_TONE_PEAK);
            int k = i - MAX_BINS/2;
            fft_in[i] = (double) tone;
            fft_m[k]  = fft_in[i];
        }
        digi_tx_sending = rtty_audio_pos < rtty_audio_len || rtty_rest != NULL;
    }
    // D-STAR TX: mic 96k -> 8k -> AMBE -> GMSK 24k -> 96k -> FM modulator
    else if (tx_mode == MODE_DSTAR)
    {
        dsp_dstar_init();

        /* 1. Decimate mic audio 96k -> 8k and encode 20 ms frames.
         * A real low-pass decimator with its state kept across blocks: the
         * old per-block linear resampler gave 85 samples per 1024 (7968.75
         * Hz, so frames came 0.4% slow), stretched time inside each block
         * and, with no anti-alias filter, folded mic hiss above 4 kHz into
         * the voice band. */
        if (!dstar_mic_rs_ready)
            dstar_mic_rs_ready = stream_resampler_init(&dstar_mic_rs, 1, 12, 0.01f);
        const float *mic8k_buf = NULL;
        int n8 = 0;
        if (dstar_mic_rs_ready) {
            float mic96[block_size];
            for (uint32_t k = 0; k < block_size; k++)
                mic96[k] = (float) signal_input_f[k];
            n8 = (int) stream_resampler_run(&dstar_mic_rs, mic96, block_size);
            mic8k_buf = dstar_mic_rs.out;
        }

        /* Debug hook: touch /tmp/dstar_tx8k_dump to capture exactly what the
         * AMBE encoder is fed, 8 kHz float32 mono. Isolates the audio path
         * (mic/inject -> resample) from the vocoder, which mangles tones and
         * music badly enough to defeat timing measurements made after it. */
        {
            static FILE *tx8kf = NULL;
            bool want8k = access("/tmp/dstar_tx8k_dump", F_OK) == 0;
            if (tx8kf == NULL && want8k) {
                tx8kf = fopen("/tmp/dstar_tx8k.f32", "wb");
                HLOGI(LOG_C, "DSTAR tx8k dump active");
            } else if (tx8kf != NULL && !want8k) {
                fclose(tx8kf);
                tx8kf = NULL;
                HLOGI(LOG_C, "DSTAR tx8k dump closed");
            }
            if (tx8kf != NULL && n8 > 0)
                fwrite(mic8k_buf, sizeof(float), (size_t) n8, tx8kf);
        }
        for (int k = 0; k < n8; k++)
        {
            if (dstar_tx_eot_latched)
                break;                  /* over ended: nothing more until end_over */
            dstar_mic8k[dstar_mic8k_n++] = mic8k_buf[k];
            if (dstar_mic8k_n == 160)
            {
                if (!dstar_tx_keyed)
                {
                    dsp_dstar_tx_send_header();
                    dstar_tx_keyed = true;
                }
                dsp_dstar_tx_encode_frame(dstar_mic8k);
                dstar_mic8k_n = 0;
            }
        }

        /* 2. Pull GMSK baseband at 24 kHz and upsample 4:1 to 96 kHz.
         *
         * The modulator emits whole bytes -- 40 samples each (8 symbols x 5)
         * -- while a block needs block_size/4 = 256 samples, which is not a
         * multiple of 40. Asking it for 256 directly yields 240 and leaves
         * the tail to be zero-filled, and a zero in the FM modulating signal
         * is bare carrier: 0.67 ms of unmodulated transmitter every 10.67 ms
         * block, 6% of the time, forever. A receiver sees a carrier it can
         * never sync to (the IC-7100 shows RX but flickers DV->FM).
         *
         * So generate into a FIFO in the modulator's own 40-sample units and
         * drain exactly what the block needs. */
        static float gmsk24[1024];
        const int need24 = (int) block_size / 4;

        while (gmsk_fifo_n + 64 <= (int) (sizeof(gmsk_fifo) / sizeof(gmsk_fifo[0]))) {
            int got = sbitx_dstar_tx_generate(dstar_tx, gmsk_fifo + gmsk_fifo_n, 64);
            if (got <= 0)
                break;
            gmsk_fifo_n += got;
            if (gmsk_fifo_n >= need24 * 3)
                break;          /* a few blocks of lead is plenty */
        }

        /* Copy a window WITHOUT consuming it: the fractional resampler below
         * decides how much it actually used, and the leftover fraction has
         * to survive to the next block or the clock correction is thrown
         * away one block at a time. */
        const int want24 = need24 + 2;
        int n24 = (gmsk_fifo_n < want24) ? gmsk_fifo_n : want24;
        if (n24 > 0)
            memcpy(gmsk24, gmsk_fifo, (size_t) n24 * sizeof(float));
        for (int k = n24; k < want24; k++)
            gmsk24[k] = (n24 > 0) ? gmsk24[n24 - 1] : 0.0f;
        if (n24 > 0)
            n24 = want24;

        /* Map the modem baseband (±0.0257) to the requested FM deviation.
         * The FM voice path reaches ±5 kHz at full scale after its 0.104
         * gain, so the D-STAR scale factor is deviation/5000 * 0.104 /
         * 0.0257. */
        float dev_gain = (float) radio_h_dsp->dstar_deviation / 5000.0f * 0.104f / 0.0257f;
        dev_gain *= radio_h_dsp->dstar_tx_gain;

        /* Upsample 24 kHz -> 96 kHz with the transmit-side mirror of
         * dstar_clock_ppm.
         *
         * The DAC clock is the same crystal the ADC runs on, ~+301 ppm fast
         * here, so emitting exactly 4 DAC samples per modem sample puts the
         * signal on the air at 4801.4 baud -- measured with an Airspy
         * against the IC-7100's 4800.02. That offset drifts the receiver's
         * sampling point across the 400 ms a slow-data header spans, so the
         * bit errors land in the SAME places every superframe, which is
         * precisely what majority voting cannot repair.
         *
         * Stretching the stream by (1 + ppm) makes a symbol occupy
         * 20*(1+ppm) DAC samples, i.e. exactly 4800 baud once the fast clock
         * has had its way. Linear interpolation also retires the old
         * zero-order-hold staircase. */
        const double tx_up_step = 1.0 / (4.0 * (1.0 + dstar_clock_track * 1e-6));

        for (i = 0; i < block_size; i++)
        {
            int   j = (int) tx_up_pos;
            float g = 0.0f;
            if (j + 1 < n24) {
                float f = (float) (tx_up_pos - (double) j);
                g = (1.0f - f) * gmsk24[j] + f * gmsk24[j + 1];
                tx_up_pos += tx_up_step;
            } else if (n24 > 0) {
                g = gmsk24[n24 - 1];
            }
            tx_float_out[i] = g * dev_gain;
        }
        /* Consume only the whole modem samples the resampler walked past and
         * keep the fraction for next time -- that fraction IS the clock
         * correction (about 0.08 samples per block at +301 ppm). */
        int used = (int) tx_up_pos;
        if (used > gmsk_fifo_n)
            used = gmsk_fifo_n;
        if (used > 0) {
            memmove(gmsk_fifo, gmsk_fifo + used,
                    (size_t) (gmsk_fifo_n - used) * sizeof(float));
            gmsk_fifo_n -= used;
            tx_up_pos -= (double) used;
        }

        static complexf fm_tx_iq[1024];
        fm_last_phase = fmmod_fc(tx_float_out, fm_tx_iq, block_size, fm_last_phase);

        for (i = MAX_BINS/2; i < MAX_BINS; i++)
        {
            int k = i - MAX_BINS/2;
            fft_in[i] = (double) fm_tx_iq[k].i + I * (double) fm_tx_iq[k].q;
            fft_m[k] = fft_in[i];
        }
    }
    // FM TX: pre-emphasis + fmmod
    else if (tx_mode == MODE_FM)
    {
        for (i = 0; i < block_size; i++)
            tx_float_buf[i] = (float) signal_input_f[i];

        /* A modem's full scale (TX_AUDIO_LIMIT on the loopback) or the mic's
         * is the profile's peak deviation: flat with no limiter for data;
         * pre-emphasis, 300 Hz-3 kHz and the deviation limiter for voice. */
        radio_profile *fp = &radio_h_dsp->profiles[radio_h_dsp->profile_active_idx];
        bool fm_voice = fp->operating_mode == OPERATING_MODE_FULL_VOICE;
        double fm_full_scale = (input_is_48k_stereo || radio_h_dsp->tone_generation)
                                   ? TX_AUDIO_LIMIT : 1.0;
        fm_audio_tx_setup(&fm_tx_audio, fm_voice, fm_emphasis_on(fp->fm_tx_emphasis, fm_voice),
                          fp->fm_deviation, FM_AUDIO_RATE_HZ, fm_full_scale);
        fm_audio_tx_ctcss(&fm_tx_audio, fp->fm_ctcss_tx / 10.0);
        fm_audio_tx(&fm_tx_audio, tx_float_buf, tx_float_out, block_size);

        static complexf fm_tx_iq[1024];
        fm_last_phase = fmmod_fc(tx_float_out, fm_tx_iq, block_size, fm_last_phase);
        /* fmmod_fc's carrier has amplitude 1, all of it in one complex
         * half; the power set is the full-scale tone's (TX_AUDIO_LIMIT, a
         * real tone, half of it in the half the filter keeps). Without
         * this the carrier peaked at 2.11 of full scale, 6.5 dB over the
         * power set (on the bench, 3.5 W from 5 %). */
        for (i = 0; i < block_size; i++)
        {
            fm_tx_iq[i].i *= FM_TX_CARRIER_SCALE;
            fm_tx_iq[i].q *= FM_TX_CARRIER_SCALE;
        }

        for (i = MAX_BINS/2; i < MAX_BINS; i++)
        {
            int k = i - MAX_BINS/2;
            fft_in[i] = (double) fm_tx_iq[k].i + I * (double) fm_tx_iq[k].q;
            fft_m[k] = fft_in[i];
        }
    }
    // AM TX: dcblock + DSB/SC + carrier
    else if (tx_mode == MODE_AM)
    {
        for (i = 0; i < block_size; i++)
            tx_float_buf[i] = (float) signal_input_f[i];

        tx_dc_state = dcblock_ff(tx_float_buf, tx_float_out, block_size, 0.999f, tx_dc_state);

        static complexf am_tx_iq[1024];
        for (i = 0; i < block_size; i++)
        {
            am_tx_iq[i].i = tx_float_out[i];
            am_tx_iq[i].q = 0.0f;
        }
        add_dcoffset_cc(am_tx_iq, am_tx_iq, block_size);

        for (i = MAX_BINS/2; i < MAX_BINS; i++)
        {
            int k = i - MAX_BINS/2;
            fft_in[i] = (double) am_tx_iq[k].i + I * (double) am_tx_iq[k].q;
            fft_m[k] = fft_in[i];
        }
    }
    // DRM TX: the audio through Dream's transmitter, its I/Q centred on the
    // dial (sbitx_drm.h), on both halves of the spectrum as AM's. The voice
    // chain (compressor, EQ) stays out: it is not voice that goes out.
    else if (tx_mode == MODE_DRM)
    {
        static float drm_in_48k[1024], drm_i_48k[1024], drm_q_48k[1024];
        float gain = radio_h_dsp->drm_tx_gain;

        for (i = 0; i < block_size; i++)
            tx_float_buf[i] = (float) signal_input_f[i];
        size_t down = drm_rs_ready ? stream_resampler_run(&drm_tx_down, tx_float_buf, block_size) : 0;
        for (size_t k = 0; k < down && k < 1024; k++)
            drm_in_48k[k] = drm_tx_down.out[k];
        sbitx_drm_tx_audio(drm_in_48k, down < 1024 ? down : 1024);

        /* what Dream has, up to this block's worth, at 96 kHz */
        size_t got = sbitx_drm_tx_iq(drm_i_48k, drm_q_48k, block_size / 2);
        if (got && drm_rs_ready) {
            size_t ui = stream_resampler_run(&drm_tx_up_i, drm_i_48k, got);
            size_t uq = stream_resampler_run(&drm_tx_up_q, drm_q_48k, got);
            size_t u = ui < uq ? ui : uq;
            size_t room = sizeof(drm_tx_fifo_i) / sizeof(drm_tx_fifo_i[0]) - drm_tx_fifo_n;
            if (u > room)
                u = room;
            memcpy(drm_tx_fifo_i + drm_tx_fifo_n, drm_tx_up_i.out, u * sizeof(float));
            memcpy(drm_tx_fifo_q + drm_tx_fifo_n, drm_tx_up_q.out, u * sizeof(float));
            drm_tx_fifo_n += u;
        }

        size_t use = drm_tx_fifo_n < block_size ? drm_tx_fifo_n : block_size;
        for (i = MAX_BINS/2; i < MAX_BINS; i++)
        {
            int k = i - MAX_BINS/2;
            double re = (size_t) k < use ? gain * drm_tx_fifo_i[k] : 0.0;
            double im = (size_t) k < use ? gain * drm_tx_fifo_q[k] : 0.0;
            fft_in[i] = re + I * im;
            fft_m[k] = fft_in[i];
        }
        sbitx_drm_tx_sent(use, block_size - use, TX_RATE_HZ);
        drm_tx_fifo_n -= use;
        memmove(drm_tx_fifo_i, drm_tx_fifo_i + use, drm_tx_fifo_n * sizeof(float));
        memmove(drm_tx_fifo_q, drm_tx_fifo_q + use, drm_tx_fifo_n * sizeof(float));
    }
    // SSB/DV voice path
    else
    {
        if (!digital_voice)
    {
        for (i = 0; i < block_size; i++)
            tx_float_buf[i] = (float) signal_input_f[i];

        tx_process_chain(tx_float_buf, block_size);

        for (i = 0; i < block_size; i++)
            signal_input_f[i] = (double) tx_float_buf[i];
    }

    // Digital voice mode using RADAE: load fft_in/fft_m with upsampled complex
    // RADAE IQ, then fall through to the shared SSB pipeline (FFT, filter,
    // zero-sideband, TUNED_BINS rotate, IFFT, DAC) so the OFDM lands at the
    // same IF the analog front end expects for voice.
    if (digital_voice)
    {
        dsp_prepare_digital_voice_tx(signal_input_f, block_size, input_is_48k_stereo);
    }
    else
    {
        if (radae_tx_active)
        {
            // Stop RADAE TX if it was running but digital_voice is now disabled
            radae_tx_stop(&radae_ctx);
            radae_tx_active = false;
        }

#if DEBUG_DSP_ == 1
        static double max_i_sample = -100000000;
        static double min_i_sample = 100000000;
#endif

        //gather the samples into a time domain array
        for (i = MAX_BINS/2; i < MAX_BINS; i++, j++)
        {
            i_sample = signal_input_f[j];

#if DEBUG_DSP_ == 1
            if (max_i_sample < i_sample)
            {
                max_i_sample = i_sample;
                HLOGI(LOG_C, "input_tx %d", signal_input_int[j]);
                HLOGI(LOG_C, "max_tx_sample %f\n", max_i_sample);
            }
            if (min_i_sample > i_sample)
            {
                min_i_sample = i_sample;
                HLOGI(LOG_C, "input_tx %d", signal_input_int[j]);
                HLOGI(LOG_C, "min_tx_sample %f\n", min_i_sample);
            }
#endif

            __real__ fft_m[j] = i_sample;
            __imag__ fft_m[j] = 0;

            __real__ fft_in[i]  = i_sample;
            __imag__ fft_in[i]  = 0;
        }
    }
    }

    //convert to frequency
    fftw_execute(plan_fwd);

    // NOTE: fft_out holds the fft output (in freq domain) of the
    // incoming mic samples
    // the naming is unfortunate

    // apply the filter
    for (i = 0; i < MAX_BINS; i++)
        fft_out[i] *= tx_filter->fir_coeff[i];

    // the usb extends from 0 to MAX_BINS/2 - 1,
    // the lsb extends from MAX_BINS - 1 to MAX_BINS/2 (reverse direction)
    // zero out the other sideband (skip for FM/AM/DRM)

    // TBD: Something strange is going on, this should have been the otherway
    uint16_t tx_mode_for_sb = radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].mode;
    if (tx_mode_for_sb == MODE_LSB)
        memset(fft_out, 0, sizeof(fftw_complex) * (MAX_BINS/2));
    /* D-STAR joins FM/AM/DRM in keeping BOTH halves — the exact mirror of
     * the receive path. Its GMSK sits on the carrier and spans ~±3 kHz, so
     * zeroing the negative half single-sideband's an FM signal: it destroys
     * the symmetry the receiving rig's discriminator needs and throws away
     * half the power. Measured on the air before this fix, our transmitted
     * spectrum was lopsided (+25 dB at +0..1 kHz against +15 dB at -1..0)
     * and the IC-7100 showed a carrier it could never decode. */
    else if (tx_mode_for_sb != MODE_FM && tx_mode_for_sb != MODE_AM &&
             tx_mode_for_sb != MODE_DRM && tx_mode_for_sb != MODE_DSTAR)
        memset((void *) fft_out + (MAX_BINS/2 * sizeof(fftw_complex)), 0, sizeof(fftw_complex) * (MAX_BINS/2));

    /* Controlled-envelope SSB: voice on a sideband only, from the mic or on
     * a voice profile over RTP (on a data profile the 48 kHz input is the
     * modem's or a digital program's audio). Never on the TX calibration's
     * tone, which must stay the plain full-scale tone. */
    const bool data_input = input_is_48k_stereo &&
        radio_profile_is_data(&radio_h_dsp->profiles[radio_h_dsp->profile_active_idx]);
    const bool cessb_on = tx_cessb && radio_h_dsp->tx_cessb_db > 0 &&
                          (tx_mode_for_sb == MODE_USB || tx_mode_for_sb == MODE_LSB) &&
                          !digital_voice && !data_input && !radio_h_dsp->tone_generation &&
                          !(tx_cal_drive > 0.0);
    if (cessb_on && !cessb_was_on)
        cessb_reset(tx_cessb);
    cessb_was_on = cessb_on;
    if (cessb_on)
    {
        /* The envelope's scale: a tone of amplitude a in the audio is a here. */
        const double h_peak = tx_filter_peak_gain;
        const double cessb_scale = MAX_BINS * h_peak / 2.0;
        /* The filter as the sideband above left fft_out: the other half
         * zeroed, so the clipper's splatter there goes completely. */
        const int keep_from = tx_mode_for_sb == MODE_LSB ? MAX_BINS / 2 : 0;
        for (i = 0; i < MAX_BINS; i++)
            cessb_h[i] = (i >= keep_from && i < keep_from + MAX_BINS / 2) ? tx_filter->fir_coeff[i] : 0.0;
        fftw_execute(cessb_plan);
        double complex *env = (double complex *) cessb_env;
        for (i = 0; i < MAX_BINS / 2; i++)
            env[i] = cessb_scale > 0.0 ? env[i + MAX_BINS / 2] / cessb_scale : 0.0;
        cessb_process(tx_cessb, env, cessb_h, h_peak, TX_AUDIO_LIMIT);
        /* Up to the IF: Re(env * j^i), as the rotation below would. */
        _Static_assert(MAX_BINS == 4 * TUNED_BINS && (MAX_BINS / 2) % 4 == 0,
                       "the IF mixer below is j^n: the IF a quarter of the rate, blocks whole periods of it");
        for (i = 0; i < MAX_BINS / 2; i++)
        {
            double complex z = env[i] * cessb_scale;
            double re = (i % 4 == 0) ? creal(z) : (i % 4 == 1) ? -cimag(z)
                      : (i % 4 == 2) ? -creal(z) : cimag(z);
            fft_time[i + MAX_BINS / 2] = re;
        }
    }
    else
    {
        //now rotate to the tx_bin
        for (i = 0; i < MAX_BINS; i++)
        {
            int b = i + TUNED_BINS;
            if (b >= MAX_BINS)
                b = b - MAX_BINS;
            if (b < 0)
                b = b + MAX_BINS;
            fft_freq[b] = fft_out[i];
        }

        //convert back to time domain
        fftw_execute(plan_rev);
    }

    /* The power level is a share of the band's peak power (sbitx_txcal.h);
     * a calibration step sends its own drive. */
    const double multiplier = tx_cal_drive > 0.0 ? tx_cal_drive
        : tx_power_drive(get_band_multiplier(),
                         radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].power_level_percentage);
    RADAE_AMPL_LOG("tx_ssb mult*pct", multiplier);
    // D-STAR is its own mode, which the D-STAR codec sets; RADE is the
    // digital_voice flag on a voice mode.
    const double tx_scale = tx_cal_drive > 0.0 ? TX_SCALE_VOICE
                          : tx_mode_for_sb == MODE_DSTAR ? TX_SCALE_DSTAR
                          : digital_voice ? TX_SCALE_RADE : TX_SCALE_VOICE;
    /* What the full-scale tone gives here: a tone of amplitude a leaves the
     * filter and the IFFT at a times MAX_BINS times the filter's peak gain
     * over 2. The peak report counts against it. */
    const double full = TX_AUDIO_LIMIT * MAX_BINS * tx_filter_peak_gain / 2.0 * TX_SCALE_VOICE * multiplier;
    double peak = 0.0;
    for (i = 0; i < MAX_BINS / 2; i++)
    {
        double _ssb_pre = creal(fft_time[i+(MAX_BINS/2)]);
        RADAE_AMPL_LOG("tx_ssb fft_time_re", _ssb_pre);
        // Clamp to the 24-bit range before the shift: a peak past it
        // would wrap around and flip sign, not clip.
        double v = _ssb_pre * tx_scale * multiplier;
        peak = fmax(peak, fabs(v));
        if (v > MAX_SAMPLE_VALUE)
        {
            v = MAX_SAMPLE_VALUE;
            tx_over_clipped++;
        }
        else if (v < -MAX_SAMPLE_VALUE)
        {
            v = -MAX_SAMPLE_VALUE;
            tx_over_clipped++;
        }
        signal_output_int[i] = (int32_t) v * 256;
        RADAE_AMPL_LOG("tx_ssb dac_int32", signal_output_int[i]);
    }
    if (++tx_over_blocks > TX_PEAK_SETTLE_BLOCKS)
    {
        if (full > 0.0)
            tx_over_peak_fs = fmax(tx_over_peak_fs, peak / full);
        tx_over_peak_codec = fmax(tx_over_peak_codec, peak / MAX_SAMPLE_VALUE);
    }
    radio_h_dsp->tx_peak_fs = (float) tx_over_peak_fs;
    radio_h_dsp->tx_peak_codec = (float) tx_over_peak_codec;
    radio_h_dsp->tx_clipped = tx_over_clipped;

    memset(output_loopback, 0, block_size * (snd_pcm_format_width(format) / 8));
    memset(output_speaker, 0, block_size * (snd_pcm_format_width(format) / 8));
}

double get_band_multiplier()
{
    static uint32_t freq_last = 0;
    static uint32_t gen_last = 0;
    static bool     have_last = false;
    static double multiplier = 0;

    uint32_t freq = radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].freq;
    uint32_t gen = radio_h_dsp->band_power_gen;
    if (!have_last || freq_last != freq || gen_last != gen)
    {
        freq_last = freq;
        gen_last = gen;
        have_last = true;
        int k = tx_band_index(radio_h_dsp->band_power, radio_h_dsp->band_power_count, freq);
        multiplier = k < 0 ? 0.0 : radio_h_dsp->band_power[k].scale;

        if (k < 0)
        {
            HLOGE(LOG_C, "Error finding band gain!");
        }
    }

    return multiplier;
}

//zero up the previous 'M' bins
void fft_reset_m_bins()
{

    memset(fft_in, 0, sizeof(fftw_complex) * MAX_BINS);
    memset(fft_out, 0, sizeof(fftw_complex) * MAX_BINS);
    memset(fft_m, 0, sizeof(fftw_complex) * MAX_BINS/2);
    memset(fft_time, 0, sizeof(fftw_complex) * MAX_BINS);
    memset(fft_freq, 0, sizeof(fftw_complex) * MAX_BINS);
}

void dsp_init(radio *radio_h)
{
    radio_h_dsp = radio_h;

    /* before the DSP thread can start a DRM receiver */
    sbitx_drm_init();

    if (radio_h->profiles[radio_h->profile_active_idx].operating_mode == OPERATING_MODE_CONTROLS_ONLY)
        return;

    /* Ring buffers the DSP needs even when no hfsignals ALSA threads are
     * running (e.g. hamlib backend). Idempotent — sound_system_init also
     * calls it on hfsignals. */
    sbitx_buf_init_all();

    fft_m = (fftw_complex*) fftw_malloc(sizeof(fftw_complex) * MAX_BINS/2);
    fft_in = (fftw_complex*) fftw_malloc(sizeof(fftw_complex) * MAX_BINS);
    fft_out = (fftw_complex*) fftw_malloc(sizeof(fftw_complex) * MAX_BINS);

    //create fft complex arrays to convert the frequency back to time
    fft_time = (fftw_complex*) fftw_malloc(sizeof(fftw_complex) * MAX_BINS);
    fft_freq = (fftw_complex*) fftw_malloc(sizeof(fftw_complex) * MAX_BINS);

    fft_reset_m_bins();

    HLOGI(LOG_C, "Creating signal FFT plans");
    plan_rev = fftw_plan_dft_1d(MAX_BINS, fft_freq, fft_time, FFTW_BACKWARD, FFTW_MEASURE);
    plan_fwd = fftw_plan_dft_1d(MAX_BINS, fft_in, fft_out, FFTW_FORWARD, FFTW_MEASURE);

    fft_reset_m_bins();

    rx_filter = filter_new(1024, 1025);
    tx_filter = filter_new(1024, 1025);
    if (radio_h->tx_cessb_db > 0)
    {
        cessb_env = (fftw_complex*) fftw_malloc(sizeof(fftw_complex) * MAX_BINS);
        if (cessb_env)
            cessb_plan = fftw_plan_dft_1d(MAX_BINS, fft_out, cessb_env, FFTW_BACKWARD, FFTW_MEASURE);
        if (cessb_plan)
            tx_cessb = cessb_new(MAX_BINS, tx_filter->M / 2);   /* the filter's delay */
        if (tx_cessb)
            cessb_set_drive_db(tx_cessb, (double) radio_h->tx_cessb_db);
        else
            HLOGW(LOG_C, "controlled-envelope SSB unavailable (out of memory)");
    }

    HLOGI(LOG_C, "Creating filters FFT plans");
    dsp_set_filters();

    // init vfo for tone generation
    vfo_init_phase_table();
    vfo_start(&tone, 1000, 0);

    // RADAE is started by dsp_radae_follow_profile() when a digital-voice
    // profile is active, not here.
}

void dsp_free(radio *radio_h)
{
    if (radio_h->profiles[radio_h->profile_active_idx].operating_mode == OPERATING_MODE_CONTROLS_ONLY)
        return;

    // Shutdown RADAE digital voice subsystem
    radae_shutdown(&radae_ctx);

    fftw_destroy_plan(plan_rev);
    fftw_destroy_plan(plan_fwd);
    if (cessb_plan)
        fftw_destroy_plan(cessb_plan);
    cessb_plan = NULL;
    fftw_free(cessb_env);
    cessb_env = NULL;
    cessb_free(tx_cessb);
    tx_cessb = NULL;
    fftw_destroy_plan(rev_filter_plan);
    fftw_destroy_plan(fwd_filter_plan);
    fftw_free(fft_m);
    fftw_free(fft_in);
    fftw_free(fft_out);
    fftw_free(fft_time);
    fftw_free(fft_freq);
    fftw_free(buffer_filter);
    free(rx_filter);
    free(tx_filter);

    rx_denoise_free(&nr_rx);

    if (loop_up_ready)
    {
        upsample2_free(&loop_up);
        loop_up_ready = false;
    }

    sbitx_drm_shutdown();
    if (drm_rs_ready)
    {
        stream_resampler_free(&drm_rx_down_i);
        stream_resampler_free(&drm_rx_down_q);
        stream_resampler_free(&drm_rx_up);
        stream_resampler_free(&drm_tx_down);
        stream_resampler_free(&drm_tx_up_i);
        stream_resampler_free(&drm_tx_up_q);
        drm_rs_ready = false;
    }
}

static int tune_filter(struct filter *f, double low, double high, double kaiser_beta, bool symmetric);

void dsp_set_filters()
{
    if (radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].operating_mode == OPERATING_MODE_CONTROLS_ONLY)
        return;

    double bpf_low = (double) radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].bpf_low;
    double bpf_high = (double) radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].bpf_high;
    uint16_t mode = radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].mode;

    if (mode == MODE_DRM)
    {
        /* the channel is centred on the dial: +-bpf_high (5200 for the
         * 10 kHz channel), the same both ways */
        double edge = bpf_high / 96000.0;
        filter_tune(rx_filter, -edge, edge, 5);
        filter_tune(tx_filter, -edge, edge, 5);
    }
    else if (mode == MODE_FM || mode == MODE_AM)
    {
        /* FM and AM have their carrier at the dial (0 Hz here) and their
         * modulation on both sides of it, both of which STEP 5 keeps: the
         * channel is +-bpf_high, the same both ways (bpf_low is not used).
         * It was bpf_low..bpf_high, and bpf_low is unsigned, so the filter
         * kept the upper half only: FM lost half its spectrum on receive and
         * on transmit, AM a sideband. For narrow FM data (+-2.5 kHz
         * deviation, audio to 3 kHz) Carson's rule gives +-5.5 kHz. */
        double edge = bpf_high / 96000.0;
        filter_tune(rx_filter, -edge, edge, 5);
        filter_tune(tx_filter, -edge, edge, 5);
    }
    else if (mode == MODE_DSTAR)
    {
        /* D-STAR DV is GMSK on FM (±1.2 kHz deviation): the passband must
         * keep the carrier (the FM discriminator needs it - the D-STAR
         * spectrum peaks at DC, verified against the Airspy capture) and it
         * must straddle DC, because STEP 5 keeps BOTH spectral halves for
         * DSTAR and the modulation lies on both sides of the dial.
         *
         * RX is deliberately NARROWER than TX. At 4800 baud with ±1.2 kHz
         * deviation, 99% of the GMSK power falls inside ~±2.9 kHz, so a wider
         * passband only adds noise - and an FM discriminator degrades sharply
         * once it nears threshold, so the cost is not gradual. This used to be
         * ±6 kHz, which cost nearly everything: on a preserved IC-7100 capture
         * the live daemon managed 276 frames and never recovered one header,
         * while the same samples through a ±3 kHz front end decoded cleanly.
         *
         * Measured by replaying dstar-captures/sbitx_adc_96k_icom_20260919.s32
         * through an offline replica of this exact chain (see the README and
         * replica.py beside it), as slow-data headers / data-sync locks:
         *
         *     ±6000 Hz    0 hdr,  0 locks,   0 frames
         *     ±4000 Hz    2 hdr, 44 locks, 780 frames
         *     ±3200 Hz    5 hdr, 47 locks, 780 frames
         *     ±2800 Hz    7 hdr, 53 locks, 637 frames
         *
         * ±2800 looks best there, but that capture has the two rigs tuned
         * exactly together. Repeating the sweep against a synthetic carrier
         * offset shows ±2800 has no margin at all, and picks ±3200:
         *
         *     offset    ±2800      ±3000      ±3200      ±3400
         *       ±100    (dead)   591 fr     780 fr     759 fr
         *       ±200    (dead)   427 fr     616 fr     507 fr
         *       ±300    (dead)   360 fr     633 fr     738 fr
         *
         * 200 Hz at 7.1 MHz is only 28 ppm between two rigs - ordinary - so the
         * offset margin is worth more than the last two slow-data headers.
         * Note that NOTHING here survives 400 Hz: the chain has no carrier
         * recovery. The discriminator DC removed just below is a direct
         * measurement of that offset, so re-centring on it is the obvious way
         * to widen this limit without widening the filter.
         *
         * TX stays wide: there the filter shapes our own outgoing GMSK, so
         * passing it undistorted matters more than rejecting noise. */
        filter_tune(rx_filter, -3200.0 / 96000.0, 3200.0 / 96000.0, 5);
        filter_tune(tx_filter, -6000.0 / 96000.0, 6000.0 / 96000.0, 5);
    }
    else if (radio_h_dsp->sbitx_symmetric_ssb && (mode == MODE_USB || mode == MODE_LSB))
    {
        double low = (mode == MODE_LSB ? -bpf_high : bpf_low) / 96000.0;
        double high = (mode == MODE_LSB ? -bpf_low : bpf_high) / 96000.0;
        tune_filter(tx_filter, low, high, 5, true);
        tune_filter(rx_filter, low, high, 5, true);
    }
    else if (mode == MODE_LSB)
    {
        filter_tune(tx_filter, (1.0 * -bpf_high) / 96000.0, (1.0 * -bpf_low) / 96000.0, 5);
        filter_tune(rx_filter, (1.0 * -bpf_high) / 96000.0, (1.0 * -bpf_low) / 96000.0, 5);
    }
    else
    {
        filter_tune(tx_filter, (1.0 * bpf_low) / 96000.0, (1.0 * bpf_high) / 96000.0, 5);
        filter_tune(rx_filter, (1.0 * bpf_low) / 96000.0, (1.0 * bpf_high) / 96000.0, 5);
    }

    double h_max = 0.0;
    for (int k = 0; k < MAX_BINS; k++)
        h_max = fmax(h_max, cabs(tx_filter->fir_coeff[k]));
    tx_filter_peak_gain = h_max;
}


struct filter *filter_new(int input_length, int impulse_length)
{
    struct filter *f = malloc(sizeof(struct filter));
    f->L = input_length;
    f->M = impulse_length;
    f->N = f->L + f->M - 1;
    f->fir_coeff = fftw_alloc_complex(f->N);

    return f;
}

int filter_tune(struct filter *f, double const low, double const high, double const kaiser_beta)
{
    return tune_filter(f, low, high, kaiser_beta, false);
}

static int tune_filter(struct filter *f, double low, double high, double kaiser_beta, bool symmetric)
{
    if(isnan(low) || isnan(high) || isnan(kaiser_beta))
        return -1;

    assert(fabs(low) <= 0.5);
    assert(fabs(high) <= 0.5);

    double gain = 1./((float)f->N);

    double const transition_bins = 4.0;
    double const transition = transition_bins / (double)f->N;
    double const lo_edge = low + transition * 0.5;
    double const hi_edge = high - transition * 0.5;

    for(int n = 0; n < f->N; n++)
    {
        double s;
        if (n <= f->N/2)
            s = (double) n / f->N;
        else
            s = (double) (n-f->N) / f->N;

        double response = 0.0;

        if (symmetric)
            response = ssb_response(s, low, high, transition * 0.5);
        else if (s >= lo_edge && s <= hi_edge)
        {
            response = 1.0;
        }
        else if (s >= low && s < lo_edge)
        {
            double t = (s - low) / transition;
            response = 0.5 * (1.0 - cos(M_PI * t));
        }
        else if (s > hi_edge && s <= high)
        {
            double t = (s - hi_edge) / transition;
            response = 0.5 * (1.0 - cos(M_PI * t));
        }

        f->fir_coeff[n] = gain * response;
    }

    window_filter(f->L, f->M, f->fir_coeff, kaiser_beta);
    return 0;
}

void filter_print(struct filter *f)
{
    HLOGI(LOG_C, "#Filter windowed FIR frequency coefficients");
    for(int n = 0; n < f->N; n++)
    {
        HLOGI(LOG_C, "%d,%.17f,%.17f", n, crealf(f->fir_coeff[n]), cimagf(f->fir_coeff[n]));
    }
}

int window_filter(int const L,int const M,complex double * const response,double const beta)
{
    static int last_N = 0;

    //total length of the convolving samples
    int const N = L + M - 1;

    if (last_N != N)
    {
        if (last_N != 0)
        {
            HLOGI(LOG_C, "Re-creating filters FFT plans");
            fftw_destroy_plan(rev_filter_plan);
            fftw_destroy_plan(fwd_filter_plan);
            fftw_free(buffer_filter);
        }
        buffer_filter = fftw_alloc_complex(N);
        fwd_filter_plan = fftw_plan_dft_1d(N, buffer_filter, buffer_filter, FFTW_FORWARD, FFTW_MEASURE);
        rev_filter_plan = fftw_plan_dft_1d(N, buffer_filter, buffer_filter, FFTW_BACKWARD, FFTW_MEASURE);
        last_N = N;
    }

    // Convert to time domain
    memcpy(buffer_filter, response, N * sizeof(*buffer_filter));
    fftw_execute(rev_filter_plan);

    double kaiser_window[M];
    make_kaiser(kaiser_window,M,beta);

    // Round trip through FFT/IFFT scales by N
    double const gain = 1.;

    //shift the buffer to make it causal
    for(int n = M - 1; n >= 0; n--)
        buffer_filter[n] = buffer_filter[ (n-M/2+N) % N];

    // apply window and gain
    for(int n = M - 1; n >= 0; n--)
        buffer_filter[n] = buffer_filter[n] * kaiser_window[n] * gain;

    // Pad with zeroes on right side
    memset(buffer_filter+M,0,(N-M)*sizeof(*buffer_filter));

    // Now back to frequency domain
    fftw_execute(fwd_filter_plan);

    memcpy(response,buffer_filter,N*sizeof(*response));

    return 0;
}

// Compute an entire Kaiser window
// More efficient than repeatedly calling kaiser(n,M,beta)
int make_kaiser(double * const window,unsigned int const M,double const beta)
{
    assert(window != NULL);
    if(window == NULL)
        return -1;
    // Precompute unchanging partial values
    double const numc = M_PI * beta;
    double const inv_denom = 1. / i0(numc); // Inverse of denominator
    double const pc = 2.0 / (M-1);

    // The window is symmetrical, so compute only half of it and mirror
    // this won't compute the middle value in an odd-length sequence
    for(int n = 0; n < M/2; n++)
    {
        double const p = pc * n  - 1;
        window[M-1-n] = window[n] = i0(numc * sqrtf(1-p*p)) * inv_denom;
    }
    // If sequence length is odd, middle value is unity
    if(M & 1)
        window[(M-1)/2] = 1; // The -1 is actually unnecessary

    return 0;
}

// Modified Bessel function of the 0th kind, used by the Kaiser window
const double i0(double const z)
{
    const double t = (z*z)/4;
    double sum = 1 + t;
    double term = t;
    for(int k = 2; k < 40; k++)
    {
        term *= t/(k*k);
        sum += term;
        if(term < 1e-12 * sum)
            break;
    }
    return sum;
}

void rational_resampler(double * in, int in_size, double * out, int rate, int interpolation_decimation)
{
	if (interpolation_decimation==DECIMATION)
	{
		int index=0;
		for(int i=0;i<in_size;i+=rate)
		{
			*(out+index)=*(in+i);
			index++;
		}
	}
	else if (interpolation_decimation==INTERPOLATION)
	{
		for(int i=0;i<in_size-1;i++)
		{
			for(int j=0;j<rate;j++)
			{
				*(out+i*rate+j)=interpolate_linear(*(in+i),0,*(in+i+1),rate,j);
			}
		}
		for(int j=0;j<rate;j++)
		{
			*(out+(in_size-1)*rate+j)=interpolate_linear(*(in+in_size-2),0,*(in+in_size-1),rate,rate+j);
		}
	}
}

double interpolate_linear(double  a,double a_x,double b,double b_x,double x)
{
	double  return_val;

	return_val=a+(b-a)*(x-a_x)/(b_x-a_x);

	return return_val;
}

//we define one more than needed to cover the boundary of quadrature
#define MAX_PHASE_COUNT (16385)
static int	phase_table[MAX_PHASE_COUNT];
int sampling_freq = 96000;

void vfo_init_phase_table()
{
    for (int i = 0; i < MAX_PHASE_COUNT; i++)
    {
        double d = (M_PI/2) * ((double)i)/((double)MAX_PHASE_COUNT);
        phase_table[i] = (int)(sin(d) * VFO_TONE_PEAK);
    }
}

void vfo_start(struct vfo *v, int frequency_hz, int start_phase)
{
    v->phase_increment = (frequency_hz * 65536) / sampling_freq;
    v->phase = start_phase;
    v->freq_hz = frequency_hz;
}

int vfo_read(struct vfo *v)
{
    int i = 0;
    if (v->phase < 16384)
        i = phase_table[v->phase];
    else if (v->phase < 32768)
        i = phase_table[32767 - v->phase];
    else if (v->phase < 49152)
        i =  -phase_table[v->phase - 32768];
    else
        i = -phase_table[65535- v->phase];

//increment the phase and modulo-65536
    v->phase += v->phase_increment;
    v->phase &= 0xffff;

    return i;
}


void dsp_process_agc_float(float *audio_buf)
{
    static float output_buffer[1024];

    uint16_t agc_setting = radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].agc;
    short hang_time;
    float attack_rate;
    float decay_rate;
    float max_gain;
    float filter_alpha;

    switch (agc_setting)
    {
    case AGC_FAST:
        hang_time = 100;
        attack_rate = 0.05f;
        decay_rate = 0.002f;
        max_gain = 20.0f;
        filter_alpha = 0.99f;
        break;
    case AGC_MEDIUM:
        hang_time = 400;
        attack_rate = 0.02f;
        decay_rate = 0.0005f;
        max_gain = 25.0f;
        filter_alpha = 0.995f;
        break;
    case AGC_SLOW:
    default:
        hang_time = 800;
        attack_rate = 0.005f;
        decay_rate = 0.0001f;
        max_gain = 30.0f;
        filter_alpha = 0.999f;
        break;
    }

    short attack_wait = 0;
    float reference = 0.2f;
    static float last_gain = 1.0f;

    last_gain = agc_ff(audio_buf, output_buffer, MAX_BINS / 2,
                       reference, attack_rate, decay_rate, max_gain,
                       hang_time, attack_wait, filter_alpha, last_gain);

    for (int i = 0; i < MAX_BINS / 2; i++)
        audio_buf[i] = output_buffer[i];
}

static void biquad_design_lowshelf(biquad *bq, float f0, float Q, float gain_db, float fs)
{
    float A = powf(10.0f, gain_db / 40.0f);
    float w0 = 2.0f * (float)M_PI * f0 / fs;
    float cos_w0 = cosf(w0);
    float sin_w0 = sinf(w0);
    float alpha = sin_w0 / (2.0f * Q);
    float sqrtA = sqrtf(A);

    float b0 = A * ((A + 1.0f) - (A - 1.0f) * cos_w0 + 2.0f * sqrtA * alpha);
    float b1 = 2.0f * A * ((A - 1.0f) - (A + 1.0f) * cos_w0);
    float b2 = A * ((A + 1.0f) - (A - 1.0f) * cos_w0 - 2.0f * sqrtA * alpha);
    float a0 = (A + 1.0f) + (A - 1.0f) * cos_w0 + 2.0f * sqrtA * alpha;
    float a1 = -2.0f * ((A - 1.0f) + (A + 1.0f) * cos_w0);
    float a2 = (A + 1.0f) + (A - 1.0f) * cos_w0 - 2.0f * sqrtA * alpha;

    bq->b0 = b0 / a0;
    bq->b1 = b1 / a0;
    bq->b2 = b2 / a0;
    bq->a1 = a1 / a0;
    bq->a2 = a2 / a0;
    bq->z1 = 0.0f;
    bq->z2 = 0.0f;
}

static void biquad_design_peaking(biquad *bq, float f0, float Q, float gain_db, float fs)
{
    float A = powf(10.0f, gain_db / 40.0f);
    float w0 = 2.0f * (float)M_PI * f0 / fs;
    float cos_w0 = cosf(w0);
    float sin_w0 = sinf(w0);
    float alpha = sin_w0 / (2.0f * Q);

    float b0 = 1.0f + alpha * A;
    float b1 = -2.0f * cos_w0;
    float b2 = 1.0f - alpha * A;
    float a0 = 1.0f + alpha / A;
    float a1 = -2.0f * cos_w0;
    float a2 = 1.0f - alpha / A;

    bq->b0 = b0 / a0;
    bq->b1 = b1 / a0;
    bq->b2 = b2 / a0;
    bq->a1 = a1 / a0;
    bq->a2 = a2 / a0;
    bq->z1 = 0.0f;
    bq->z2 = 0.0f;
}

static void biquad_design_highshelf(biquad *bq, float f0, float Q, float gain_db, float fs)
{
    float A = powf(10.0f, gain_db / 40.0f);
    float w0 = 2.0f * (float)M_PI * f0 / fs;
    float cos_w0 = cosf(w0);
    float sin_w0 = sinf(w0);
    float alpha = sin_w0 / (2.0f * Q);
    float sqrtA = sqrtf(A);

    float b0 = A * ((A + 1.0f) + (A - 1.0f) * cos_w0 + 2.0f * sqrtA * alpha);
    float b1 = -2.0f * A * ((A - 1.0f) + (A + 1.0f) * cos_w0);
    float b2 = A * ((A + 1.0f) + (A - 1.0f) * cos_w0 - 2.0f * sqrtA * alpha);
    float a0 = (A + 1.0f) - (A - 1.0f) * cos_w0 + 2.0f * sqrtA * alpha;
    float a1 = 2.0f * ((A - 1.0f) - (A + 1.0f) * cos_w0);
    float a2 = (A + 1.0f) - (A - 1.0f) * cos_w0 - 2.0f * sqrtA * alpha;

    bq->b0 = b0 / a0;
    bq->b1 = b1 / a0;
    bq->b2 = b2 / a0;
    bq->a1 = a1 / a0;
    bq->a2 = a2 / a0;
    bq->z1 = 0.0f;
    bq->z2 = 0.0f;
}

static float biquad_process(biquad *bq, float in)
{
    float out = bq->b0 * in + bq->b1 * bq->z1 + bq->b2 * bq->z2
              - bq->a1 * bq->z1 - bq->a2 * bq->z2;
    bq->z2 = bq->z1;
    bq->z1 = in;
    return out;
}

static void biquad_design_preemphasis(biquad *bq, float f0, float gain_db, float fs)
{
    float A = powf(10.0f, gain_db / 20.0f);
    float w0 = 2.0f * (float)M_PI * f0 / fs;
    float cos_w0 = cosf(w0);
    float sin_w0 = sinf(w0);

    float b0 = 1.0f + A * sin_w0;
    float b1 = A * sin_w0 - cos_w0 * (1.0f + A);
    float b2 = A * cos_w0 * cos_w0 - sin_w0 * (A * cos_w0 + cos_w0);
    float a0 = 1.0f + sin_w0;
    float a1 = sin_w0 - 2.0f * cos_w0;
    float a2 = cos_w0 * cos_w0 - sin_w0 * cos_w0;

    bq->b0 = b0 / a0;
    bq->b1 = b1 / a0;
    bq->b2 = b2 / a0;
    bq->a1 = a1 / a0;
    bq->a2 = a2 / a0;
    bq->z1 = 0.0f;
    bq->z2 = 0.0f;
}

static void tx_eq_init(void)
{
    if (tx_eq_init_done)
        return;

    biquad_design_lowshelf(&tx_eq_lowshelf, 300.0f, 0.707f, 0.0f, 96000.0f);
    biquad_design_peaking(&tx_eq_peaking, 1500.0f, 1.0f, 0.0f, 96000.0f);
    biquad_design_highshelf(&tx_eq_highshelf, 3000.0f, 0.707f, 0.0f, 96000.0f);
    biquad_design_preemphasis(&tx_preemp, 2000.0f, 6.0f, 96000.0f);

    tx_comp_env = 0.0f;
    tx_comp_init_done = true;
    tx_eq_init_done = true;
}

static void tx_process_compressor(float *buf, int n)
{
    const float threshold = 0.1f;
    const float ratio = 4.0f;
    const float knee = 0.05f;
    const float attack_coeff = 0.004f;
    const float release_coeff = 0.0001f;
    const float makeup_db = 6.0f;
    const float makeup = powf(10.0f, makeup_db / 20.0f);

    for (int i = 0; i < n; i++)
    {
        float level = fabsf(buf[i]);
        float coeff = (level > tx_comp_env) ? attack_coeff : release_coeff;
        tx_comp_env = coeff * level + (1.0f - coeff) * tx_comp_env;

        float env_db = 20.0f * log10f(tx_comp_env + 1e-10f);
        float threshold_db = 20.0f * log10f(threshold);
        float knee_half = knee * 0.5f;
        float gain_db;

        float below = env_db - (threshold_db - knee_half);
        if (below <= 0.0f)
        {
            gain_db = 0.0f;
        }
        else if (below < knee)
        {
            float t = below / knee;
            gain_db = (1.0f / ratio - 1.0f) * below * t * 0.5f;
        }
        else
        {
            gain_db = (1.0f / ratio - 1.0f) * (env_db - threshold_db);
        }

        float gain_linear = powf(10.0f, gain_db / 20.0f) * makeup;
        buf[i] *= gain_linear;
    }
}

static void tx_process_chain(float *audio_buf, int n)
{
    tx_eq_init();

    tx_dc_state = dcblock_ff(audio_buf, tx_float_out, n, 0.999f, tx_dc_state);

    bool comp_on = (radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].compressor == COMPRESSOR_ON);
    bool preemp_on = (radio_h_dsp->profiles[radio_h_dsp->profile_active_idx].tx_preemphasis == TX_PREEMPHASIS_ON);

    if (comp_on)
    {
        for (int i = 0; i < n; i++)
        {
            float s = tx_float_out[i];
            s = biquad_process(&tx_eq_lowshelf, s);
            s = biquad_process(&tx_eq_peaking, s);
            s = biquad_process(&tx_eq_highshelf, s);
            audio_buf[i] = s;
        }

        tx_process_compressor(audio_buf, n);
    }
    else
    {
        for (int i = 0; i < n; i++)
            audio_buf[i] = tx_float_out[i];
    }

    if (preemp_on)
    {
        for (int i = 0; i < n; i++)
            audio_buf[i] = biquad_process(&tx_preemp, audio_buf[i]);
    }

    limit_ff(audio_buf, audio_buf, n, (float) TX_AUDIO_LIMIT);
}
