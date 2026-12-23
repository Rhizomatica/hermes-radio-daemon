/*---------------------------------------------------------------------------*\

  rade_rx_v2.c

  RADE V2 receiver: rate-Fs IQ samples in, speech features out.
  C port of rx2.py / RADEv2Receiver.

\*---------------------------------------------------------------------------*/

/*
  Copyright (C) 2025 David Rowe

  Redistribution and use in source and binary forms, with or without
  modification, are permitted provided that the following conditions
  are met:

  - Redistributions of source code must retain the above copyright
  notice, this list of conditions and the following disclaimer.

  - Redistributions in binary form must reproduce the above copyright
  notice, this list of conditions and the following disclaimer in the
  documentation and/or other materials provided with the distribution.

  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
  ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
  LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
  A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION OR
  CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
  EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
  PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
  PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
  LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
  NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
  SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

#include "rade_rx_v2.h"
#include "rade_dec_v2_data.h"
#include "rade_v2_constants.h"
#include "rade_dsp.h"
#include <assert.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <float.h>

/* The non-finite input guard tests float bit patterns, which assumes IEEE 754
   binary32 floats (true on all supported platforms).  Fast math options let the
   compiler assume NaN/Inf never occur, which can break other DSP code too. */
_Static_assert(sizeof(float) == 4 && FLT_MANT_DIG == 24 && FLT_MAX_EXP == 128,
               "rade_c requires IEEE 754 binary32 float");
#if defined(__FAST_MATH__) || defined(_M_FP_FAST)
#error "rade_c must not be built with fast math (-ffast-math, -Ofast, /fp:fast)"
#endif

/* NaN or Inf: exponent bits all ones.  A bit test rather than isfinite() so it
   can't be optimised away; independent of byte order. */
static int is_nonfinite(float x) {
    uint32_t u;
    memcpy(&u, &x, sizeof(u));
    return (u & 0x7f800000u) == 0x7f800000u;
}

/*---------------------------------------------------------------------------*\
                            CONSTANTS
\*---------------------------------------------------------------------------*/

#define ALPHA      0.95f    /* Ry_smooth IIR coefficient                     */
#define BETA       0.999f   /* freq_offset / frame sync IIR coefficient      */
/* Upstream PI loop, retaining the daemon's 2 s proportional response.
   Scale Ki by the square of the change in Kp to keep the same damping. */
#define TIMING_KP           0.010f
#define TIMING_KI           5E-5f
#define TIMING_RATE_MAX_PPM 500.0f
#define TSIG       0.38f    /* Signal-detection threshold on |Ry_smooth|     */
#define TSIN       4.0f     /* Sine-wave detection ratio threshold            */
#define TEOO       0.75f    /* EOO smoothed sparsity threshold                */
#define ALPHA_EOO  0.70f    /* IIR coefficient for EOO smoother               */

/* SNR estimation: BPF bandwidth relative to 3 kHz reference               */
/* B_bpf = 1.2 * (w[Nc-1] - w[0]) * Fs / (2*pi)                           */
/* For Nc=14 carriers spaced 62.5 Hz: B_bpf ≈ 975 Hz                       */
/* snr_offset_dB = 10*log10(3000 / B_bpf)                                  */
/* These match radae_v2.py defaults.                                         */
#define SNR_CORR_A  1.24392558f
#define SNR_CORR_B  3.33253932f

/* Timing adjustment threshold (sym_len / 4 = 40) */
#define TIMING_SHIFT  (RADE_V2_SYM_LEN / 4)

/* Finding the carriers (daemon-local; see rade_rx_v2_pos) */
#define SPACING_HZ      ((float)RADE_FS / RADE_V2_M)   /* 62.5 Hz */
#define MAX_OFFSET_HZ   (1.5f * SPACING_HZ + 3.0f)     /* positions further off are not tried */
#define POS_IIR         0.9f     /* score, per frame: ~10 frames, 0.4 s */
#define POS_TAKE        0.5f     /* a score to move to a position */
#define POS_MARGIN      0.25f    /* and its lead over the one in use */
#define POS_SURE        0.6f     /* a score to end the trial, with the same lead, */
#define POS_SURE_SYMS   25       /* for this many symbols (0.5 s) */
#define POS_PROVEN      0.6f     /* a score noise and scrambled frames do not reach (~9 frames) */
#define POS_ENC_SYMS    25       /* encryption seen this long at one position only */
#define POS_ENC_HINT    5        /* or this long, to hold the sound back */
#define POS_WATCH_IIR   0.97f    /* after the trial: ~33 frames, 1.3 s */
#define POS_LOST        0.3f     /* and a score this low starts it again */
#define POS_ALIGN_LEAD  1e-3f    /* frame sync's start on a new position: ~5 frames' lead */

/*---------------------------------------------------------------------------*\
                           INITIALIZATION
\*---------------------------------------------------------------------------*/

int rade_rx_v2_init(rade_rx_v2_state *rx, int bpf_en) {
    memset(rx, 0, sizeof(*rx));

    /* Load ML model weights */
    if (init_radedecv2(&rx->dec_model, radedecv2_arrays) != 0)
        return -1;
    if (init_radesync(&rx->sync_model, radesync_arrays) != 0)
        return -1;

    /* Initialise sub-components */
    rade_v2_ofdm_init(&rx->ofdm);
    rade_init_decoder_v2(&rx->dec_state);

    rx->timing_adj = 1;
    rx->carrier_pos = RADE_V2_POS_CENTRE;

    /* BPF */
    rx->bpf_en = bpf_en;
    if (bpf_en) {
        /* B_bpf = 1.2 * carrier_bandwidth, centre = 1500 Hz; daemon-local:
           over the aux carriers too, and 1.4 times, so the filter's edge
           leaves them alone */
        float w0 = rx->ofdm.w_aux[0];
        float wN = rx->ofdm.w_aux[1];
        float bandwidth  = 1.4f * (wN - w0) * (float)RADE_FS / (2.0f * (float)M_PI);
        float centre     = (wN + w0) * (float)RADE_FS / (2.0f * (float)M_PI) / 2.0f;
        rade_bpf_init(&rx->bpf, RADE_BPF_NTAP, (float)RADE_FS, bandwidth, centre,
                      RADE_V2_SYM_LEN + RADE_BPF_NTAP);
        /* SNR offset: 10*log10(3000/B_bpf) */
        rx->snr_offset_dB = 10.0f * log10f(3000.0f / (bandwidth + 1e-12f));
    } else {
        /* Estimate offset based on nominal bandwidth */
        float Rs_dash = (float)RADE_FS / RADE_V2_M;
        float bandwidth = 1.2f * Rs_dash * (RADE_V2_NC - 1);
        rx->snr_offset_dB = 10.0f * log10f(3000.0f / (bandwidth + 1e-12f));
    }
    rx->snr_corr_a = SNR_CORR_A;
    rx->snr_corr_b = SNR_CORR_B;

    /* State machine */
    rx->state    = RADE_RX_V2_IDLE;
    rx->hangover = 75;
    rx->nin      = RADE_V2_SYM_LEN;

    /* AGC on by default. Target RMS is the nominal peak level (1.0) backed
       off by the ~3dB PAPR, matching radae_v2.py's agc_target. */
    rx->agc_en     = 1;
    rx->agc_target = 1.0f * powf(10.0f, -3.0f / 20.0f);
    rx->agc_power  = rx->agc_target * rx->agc_target;

    /* Phase rotator starts at 1+0j */
    rx->rx_phase.real = 1.0f;
    rx->rx_phase.imag = 0.0f;

    return 0;
}

/*---------------------------------------------------------------------------*\
                           QUERY FUNCTIONS
\*---------------------------------------------------------------------------*/

int rade_rx_v2_nin(const rade_rx_v2_state *rx) {
    return rx->nin;
}

int rade_rx_v2_nin_max(void) {
    return RADE_V2_SYM_LEN + TIMING_SHIFT;
}

int rade_rx_v2_n_features_out(void) {
    return RADE_V2_FEATURES_OUT;
}

/*---------------------------------------------------------------------------*\
                           AUTOCORRELATION
\*---------------------------------------------------------------------------*/

/* CP autocorrelation over sym_len offsets.
   For offset gamma: correlate y_cp = buf[sym_len+gamma-Ncp .. sym_len+gamma-1]
   with y_m = buf[sym_len+gamma-Ncp+M .. sym_len+gamma+M-1].
   Normalised result stored in Ry_norm, IIR-smoothed into Ry_smooth. */
static void compute_autocorr(rade_rx_v2_state *rx) {
    int M       = RADE_V2_M;
    int Ncp     = RADE_V2_NCP;
    int sym_len = RADE_V2_SYM_LEN;

    for (int gamma = 0; gamma < sym_len; gamma++) {
        int idx = sym_len + gamma;
        /* y_cp: Ncp samples ending at rx_buf[idx-1] */
        /* y_m:  Ncp samples ending at rx_buf[idx+M-1] */
        RADE_COMP Ry    = {0.0f, 0.0f};
        float     D_cp  = 0.0f;
        float     D_m   = 0.0f;

        assert(idx - Ncp >= 0 && idx - Ncp + M + Ncp - 1 < RADE_V2_RX_BUF_SIZE);
        for (int k = 0; k < Ncp; k++) {
            RADE_COMP a = rx->rx_buf[idx - Ncp + k];
            RADE_COMP b = rx->rx_buf[idx - Ncp + M + k];
            /* Ry += a * conj(b) */
            Ry.real += a.real * b.real + a.imag * b.imag;
            Ry.imag += a.imag * b.real - a.real * b.imag;
            D_cp += a.real * a.real + a.imag * a.imag;
            D_m  += b.real * b.real + b.imag * b.imag;
        }
        float D = D_cp + D_m + 1e-12f;
        rx->Ry_norm[gamma].real = 2.0f * Ry.real / D;
        rx->Ry_norm[gamma].imag = 2.0f * Ry.imag / D;

        /* IIR smooth */
        rx->Ry_smooth[gamma].real = ALPHA * rx->Ry_smooth[gamma].real
                                    + (1.0f - ALPHA) * rx->Ry_norm[gamma].real;
        rx->Ry_smooth[gamma].imag = ALPHA * rx->Ry_smooth[gamma].imag
                                    + (1.0f - ALPHA) * rx->Ry_norm[gamma].imag;
    }
}

/*---------------------------------------------------------------------------*\
                           SIGNAL DETECTION
\*---------------------------------------------------------------------------*/

/* Find argmax|Ry_smooth|, compute Ry_max/Ry_min, signal and sine flags.
   Also updates snr_est_dB. */
static void detect_signal(rade_rx_v2_state *rx, int *sig_det, int *sine_det) {
    int sym_len = RADE_V2_SYM_LEN;

    float max_val = -1.0f;
    float min_val =  1e30f;
    int   max_idx = 0;

    for (int g = 0; g < sym_len; g++) {
        float mag = sqrtf(rx->Ry_smooth[g].real * rx->Ry_smooth[g].real
                        + rx->Ry_smooth[g].imag * rx->Ry_smooth[g].imag);
        if (mag > max_val) { max_val = mag; max_idx = g; }
        if (mag < min_val) { min_val = mag; }
    }

    rx->delta_hat_g = max_idx;
    rx->Ry_max = max_val;
    rx->Ry_min = min_val;

    *sig_det  = (max_val > TSIG);
    *sine_det = (max_val / (min_val + 1e-12f) < TSIN);

    /* SNR estimate */
    float rho = max_val;
    if (rho >= 1.0f) rho = 1.0f - 1e-6f;
    if (rho <= 0.0f) rho = 1e-6f;
    float snr_raw = 10.0f * log10f(rho / (1.0f - rho)) - rx->snr_offset_dB;
    rx->snr_est_dB = rx->snr_corr_a * snr_raw + rx->snr_corr_b;
}

/*---------------------------------------------------------------------------*\
                           SYMBOL EXTRACTION
\*---------------------------------------------------------------------------*/

/* Freq-correct one symbol, shift it into rx_i[2*sym_len], save TD portion.
   Returns nothing; updates rx->rx_i, rx->rx_phase. */
static void extract_symbol(rade_rx_v2_state *rx) {
    int sym_len = RADE_V2_SYM_LEN;
    int Ncp     = RADE_V2_NCP;

    int delta_hat_rx = (int)rx->delta_hat - Ncp;
    float omega = 2.0f * (float)M_PI * rx->freq_offset / (float)RADE_FS;

    rx->rot = (rx->rot + sym_len) % RADE_V2_M;

    /* Shift rx_i left by one symbol */
    memmove(rx->rx_i, &rx->rx_i[sym_len], sizeof(RADE_COMP) * sym_len);

    int st = sym_len + delta_hat_rx;
    assert(st >= 0 && st + sym_len <= RADE_V2_RX_BUF_SIZE);

    /* Apply continuous phase rotation, store in rx_i[sym_len..] */
    for (int n = 0; n < sym_len; n++) {
        /* rx_phase *= exp(-j*omega) */
        RADE_COMP pstep;
        pstep.real =  cosf(-omega);
        pstep.imag =  sinf(-omega);
        rx->rx_phase = rade_cmul(rx->rx_phase, pstep);

        RADE_COMP samp = rx->rx_buf[st + n];
        rx->rx_i[sym_len + n] = rade_cmul(rx->rx_phase, samp);

    }

    /* Normalise phase magnitude to prevent drift */
    float pmag = sqrtf(rx->rx_phase.real * rx->rx_phase.real
                     + rx->rx_phase.imag * rx->rx_phase.imag);
    rx->rx_phase.real /= pmag;
    rx->rx_phase.imag /= pmag;
}

/*---------------------------------------------------------------------------*\
                           CARRIER POSITION
\*---------------------------------------------------------------------------*/

static float pos_hz(int pos) {
    return (float)(pos - RADE_V2_POS_CENTRE) * SPACING_HZ;
}

float rade_rx_v2_freq_offset(const rade_rx_v2_state *rx) {
    return rx->freq_offset + pos_hz(rx->carrier_pos);
}

static int pos_allowed(const rade_rx_v2_state *rx, int pos) {
    return fabsf(rx->freq_offset + pos_hz(pos)) <= MAX_OFFSET_HZ;
}

static float pos_score(const rade_rx_v2_pos *p) {
    return fmaxf(fabsf(p->score[0]), fabsf(p->score[1]));
}

/* A new signal: start on the carriers nearest the last one's, and try all. */
static void start_probe(rade_rx_v2_state *rx, int keep_pos) {
    for (int i = 0; i < RADE_V2_NPOS; i++) {
        const int proven = keep_pos && rx->pos[i].proven;
        memset(&rx->pos[i], 0, sizeof(rx->pos[i]));
        rx->pos[i].proven = proven;
        rade_init_decoder_v2(&rx->pos[i].dec[0]);
        rade_init_decoder_v2(&rx->pos[i].dec[1]);
        if (!keep_pos && fabsf(rx->freq_offset + pos_hz(i) - rx->last_offset) <
                         fabsf(rade_rx_v2_freq_offset(rx) - rx->last_offset))
            rx->carrier_pos = i;
    }
    rx->probing  = 1;
    rx->settled  = 0;
    rx->hook_enc = 0;
}

int rade_rx_v2_pos_known(const rade_rx_v2_state *rx) {
    const rade_rx_v2_pos *p = &rx->pos[rx->carrier_pos];
    /* an encrypted signal on other carriers: what is here is its noise */
    for (int i = 0; i < RADE_V2_NPOS; i++)
        if (rx->probing && !p->proven && p->enc_run == 0 && rx->pos[i].enc_run >= POS_ENC_HINT)
            return 0;
    return p->proven || p->align >= 0;
}

/* rx_i moved to carrier position pos, demodulated and through the hook. */
static void demod_at(rade_rx_v2_state *rx, int pos) {
    rade_rx_v2_pos *p = &rx->pos[pos];
    const int k = pos - RADE_V2_POS_CENTRE;
    const int time_offset = -16;

    /* one carrier spacing is one turn in M samples */
    RADE_COMP turn = rade_cexp(-2.0f * (float)M_PI * k / RADE_V2_M);
    RADE_COMP ph   = rade_cexp(-2.0f * (float)M_PI * k * rx->rot / RADE_V2_M);
    for (int n = 0; n < 2 * RADE_V2_SYM_LEN; n++) {
        rx->rx_pos[n] = k ? rade_cmul(rx->rx_i[n], ph) : rx->rx_i[n];
        ph = rade_cmul(ph, turn);
    }
    rade_v2_ofdm_demod_frame(&rx->ofdm, p->z, p->aux, rx->rx_pos, time_offset);

    p->align = -1;
    if (rx->latent_hook) {
        rade_v2_hook_frame f = { p->z, p->aux, (uint32_t) rx->s, -1, pos, 0, p->proven };
        rx->latent_hook(rx->latent_hook_user, &f);
        p->align   = f.align;
        p->enc_run = f.enc ? p->enc_run + 1 : 0;
    }
}

static void move_to(rade_rx_v2_state *rx, int pos) {
    rade_rx_v2_pos *p = &rx->pos[pos];
    const int parity = fabsf(p->score[1]) > fabsf(p->score[0]);

    rx->carrier_pos     = pos;
    rx->settled         = 0;
    rx->dec_state       = p->dec[parity];
    rx->frame_sync_even = parity ? 0.0f : POS_ALIGN_LEAD;
    rx->frame_sync_odd  = parity ? POS_ALIGN_LEAD : 0.0f;
    rx->eoo_smooth      = 0.0f;
    if (rx->verbose)
        fprintf(stderr, "sync: moved to carrier position %+d, freq_offset=%.2f Hz\n",
                pos - RADE_V2_POS_CENTRE, rade_rx_v2_freq_offset(rx));
}

/* Try every position on this symbol, and move to one that decodes better. */
static void probe_positions(rade_rx_v2_state *rx) {
    const int parity = rx->s & 1;
    int best = rx->carrier_pos, enc = -1, n_enc = 0;
    float others = 0.0f;


    for (int i = 0; i < RADE_V2_NPOS; i++) {
        rade_rx_v2_pos *p = &rx->pos[i];
        if (!pos_allowed(rx, i)) {
            p->score[0] = p->score[1] = 0.0f;
            p->enc_run  = 0;
            continue;
        }
        demod_at(rx, i);
        if (p->align != 0) {       /* not known to be the other alignment */
            float dec_features[RADE_V2_FRAMES_PER_STEP * RADE_V2_NUM_FEATURES];
            rade_core_decoder_v2(&p->dec[parity], &rx->dec_model, dec_features, p->z, 0);
            p->score[parity] = POS_IIR * p->score[parity] +
                               (1.0f - POS_IIR) * dec_features[RADE_V2_NUM_USED_FEATURES];
        }
        if (pos_score(p) > POS_PROVEN)
            p->proven = 1;
        if (pos_score(p) > pos_score(&rx->pos[best]))
            best = i;
        if (p->enc_run >= POS_ENC_SYMS) {
            enc = i;
            n_enc++;
        }
    }

    rade_rx_v2_pos *cur = &rx->pos[rx->carrier_pos];
    if (best != rx->carrier_pos && pos_score(&rx->pos[best]) > POS_TAKE &&
        pos_score(&rx->pos[best]) > pos_score(cur) + POS_MARGIN)
        move_to(rx, best);
    else if (n_enc == 1 && cur->enc_run == 0 && pos_score(cur) < POS_TAKE)
        move_to(rx, enc);          /* encrypted, so nothing there decodes yet */

    cur = &rx->pos[rx->carrier_pos];
    for (int i = 0; i < RADE_V2_NPOS; i++)
        if (i != rx->carrier_pos)
            others = fmaxf(others, pos_score(&rx->pos[i]));
    if ((pos_score(cur) > POS_SURE && pos_score(cur) > others + POS_MARGIN) ||
        (n_enc == 1 && enc == rx->carrier_pos))
        rx->settled++;
    else
        rx->settled = 0;
    if (rx->settled >= POS_SURE_SYMS) {
        rx->probing     = 0;
        rx->pos_score   = pos_score(cur) > POS_SURE ? -1.0f : 0.0f;
        rx->last_offset = rade_rx_v2_freq_offset(rx);
    }
}

/* This symbol on the right carriers: az_hat, aux_hat and rx_sym_td. Returns
   the hook's align. */
static int demod_symbol(rade_rx_v2_state *rx) {
    if (rx->probing) {
        probe_positions(rx);
        /* the last position tried is what rx_pos holds */
        const int k = rx->carrier_pos - RADE_V2_POS_CENTRE;
        for (int n = 0; n < RADE_V2_M; n++) {
            int at = RADE_V2_SYM_LEN + RADE_V2_NCP + n;
            rx->rx_sym_td[n] = rade_cmul(rx->rx_i[at],
                rade_cexp(-2.0f * (float)M_PI * k * ((rx->rot + at) % RADE_V2_M) / RADE_V2_M));
        }
    } else {
        demod_at(rx, rx->carrier_pos);
        memcpy(rx->rx_sym_td, &rx->rx_pos[RADE_V2_SYM_LEN + RADE_V2_NCP], sizeof(rx->rx_sym_td));
    }
    const rade_rx_v2_pos *p = &rx->pos[rx->carrier_pos];
    memcpy(rx->az_hat, p->z, sizeof(rx->az_hat));
    memcpy(rx->aux_hat, p->aux, sizeof(rx->aux_hat));
    rx->hook_enc = p->enc_run > 0;
    return p->align;
}

/*---------------------------------------------------------------------------*\
                           FRAME SYNC + DECODE
\*---------------------------------------------------------------------------*/

/* Run FrameSyncNet, update even/odd accumulators.
   If the winning parity symbol, run the decoder and write features_out.
   Returns 1 if features_out was written. */
static int update_frame_sync_decode(rade_rx_v2_state *rx,
                                    float *features_out, int align) {
    int arch = 0;

    float metric = rade_frame_sync(&rx->sync_model, rx->az_hat, arch);

    int winning = 0;
    if (rx->s % 2) {
        rx->frame_sync_odd = BETA * rx->frame_sync_odd + (1.0f - BETA) * metric;
        winning = (rx->frame_sync_odd > rx->frame_sync_even);
    } else {
        rx->frame_sync_even = BETA * rx->frame_sync_even + (1.0f - BETA) * metric;
        winning = (rx->frame_sync_even > rx->frame_sync_odd);
    }
    if (align >= 0)
        winning = align;   /* the hook knows the frame alignment */

    if (!winning)
        return 0;

    /* Decode latents -> features */
    int frames   = RADE_V2_FRAMES_PER_STEP;
    int num_feat = RADE_V2_NUM_FEATURES;       /* 21 including auxdata */
    int num_used = RADE_V2_NUM_USED_FEATURES;  /* 20 */
    int nb_total = RADE_V2_NB_TOTAL_FEATURES;  /* 36 */

    float dec_features[RADE_V2_FRAMES_PER_STEP * RADE_V2_NUM_FEATURES];
    rade_core_decoder_v2(&rx->dec_state, &rx->dec_model, dec_features, rx->az_hat, arch);

    memset(features_out, 0, sizeof(float) * RADE_V2_FEATURES_OUT);
    for (int f = 0; f < frames; f++) {
        float *dst = &features_out[f * nb_total];
        float *src = &dec_features[f * num_feat];
        if (src[18] < -1.4f) src[18] = -1.4f;   /* limit_pitch, matches radae_v2.py default */
        for (int j = 0; j < num_used; j++)
            dst[j] = src[j];
    }

    /* Store data symbol from first frame (soft decision ±1) */
    rx->data_symbol = dec_features[0 * num_feat + num_used];

    /* The carriers may have been taken wrongly after all, or the signal be
       another one now: try again. An over the hook cannot unscramble yet
       says nothing either way. */
    if (!rx->probing) {
        if (align >= 0 && rx->pos_score == 0.0f)
            rx->pos_score = -1.0f;         /* just unscrambled: judge it from here */
        rx->pos_score = POS_WATCH_IIR * rx->pos_score + (1.0f - POS_WATCH_IIR) * rx->data_symbol;
        if (rx->hook_enc && align < 0)
            rx->pos_score = 0.0f;
        else if (fabsf(rx->pos_score) < POS_LOST)
            start_probe(rx, 1);
    }

    return 1;
}

float rade_rx_v2_get_data_symbol(const rade_rx_v2_state *rx) {
    return rx->data_symbol;
}

/*---------------------------------------------------------------------------*\
                           EOO DETECTION
\*---------------------------------------------------------------------------*/

/* Channel sparsity EOO metric, IIR-smooth, threshold. */
static int detect_eoo(rade_rx_v2_state *rx) {
    float metric = rade_v2_ofdm_eoo_metric(&rx->ofdm, rx->rx_sym_td);
    rx->eoo_smooth = ALPHA_EOO * rx->eoo_smooth + (1.0f - ALPHA_EOO) * metric;
    if (rx->eoo_smooth <= TEOO)
        return 0;

    /* Some voiced sounds give a sparse channel estimate even on a clean
       link. The end marker repeats the same pilot six times. On strong
       signals insist on correlation between adjacent symbols too.
       With independent noise, repeated symbols have expected correlation
       S/(S+N). Allow 4 dB below the 3 kHz estimate for the backed-off
       pilot and fading, and cap the requirement for changing channels. */
    const float min_corr = fminf(0.7f, 1.0f / (1.0f + powf(10.0f, (4.0f - rx->snr_est_dB) / 10.0f)));

    /* Magnitude ignores the phase turn between symbols, including any
       whole-carrier offset. Skip the cyclic prefixes. */
    RADE_COMP cross = {0, 0};
    float prev_power = 0.0f, curr_power = 0.0f;
    for (int i = RADE_V2_NCP; i < RADE_V2_SYM_LEN; i++) {
        RADE_COMP prev = rx->rx_i[i];
        RADE_COMP curr = rx->rx_i[i + RADE_V2_SYM_LEN];
        cross = rade_cadd(cross, rade_cmul(rade_cconj(prev), curr));
        prev_power += rade_cabs2(prev);
        curr_power += rade_cabs2(curr);
    }
    return rade_cabs2(cross) > min_corr * min_corr * prev_power * curr_power;
}

/*---------------------------------------------------------------------------*\
                           TIMING ADJUSTMENT
\*---------------------------------------------------------------------------*/

/* Shift delta_hat and rotate Ry_smooth to keep timing centred. */
static int adjust_timing(rade_rx_v2_state *rx) {
    if (!rx->timing_adj)
        return RADE_V2_SYM_LEN;

    int sym_len = RADE_V2_SYM_LEN;
    int shift   = TIMING_SHIFT;
    int nin     = sym_len;

    if (rx->delta_hat > (float)(3 * sym_len / 4)) {
        rx->delta_hat -= (float)shift;
        /* Rotate Ry_smooth left by shift */
        RADE_COMP tmp[TIMING_SHIFT];
        memcpy(tmp, rx->Ry_smooth, sizeof(RADE_COMP) * shift);
        memmove(rx->Ry_smooth, &rx->Ry_smooth[shift], sizeof(RADE_COMP) * (sym_len - shift));
        memcpy(&rx->Ry_smooth[sym_len - shift], tmp, sizeof(RADE_COMP) * shift);
        nin = sym_len + shift;
    } else if (rx->delta_hat < (float)(sym_len / 4)) {
        rx->delta_hat += (float)shift;
        /* Rotate Ry_smooth right by shift */
        RADE_COMP tmp[TIMING_SHIFT];
        memcpy(tmp, &rx->Ry_smooth[sym_len - shift], sizeof(RADE_COMP) * shift);
        memmove(&rx->Ry_smooth[shift], rx->Ry_smooth, sizeof(RADE_COMP) * (sym_len - shift));
        memcpy(rx->Ry_smooth, tmp, sizeof(RADE_COMP) * shift);
        nin = sym_len - shift;
    }

    return nin;
}

/*---------------------------------------------------------------------------*\
                                  AGC
\*---------------------------------------------------------------------------*/

#define AGC_ALPHA 0.99875f  /* IIR filter coeff for AGC power estimate, tau~0.1s @ Fs=8000 */

/* Gain to bring rx_in's RMS to agc_target, clipped to +/-20dB. Power
   estimate is a persistent per-sample IIR average (rx->agc_power) --
   matches radae_v2.py's _compute_gain(). */
static float compute_gain(rade_rx_v2_state *rx, const RADE_COMP *rx_in, int nin) {
    if (!rx->agc_en)
        return 1.0f;

    float p = rx->agc_power;
    for (int i = 0; i < nin; i++) {
        float mag_sq = rx_in[i].real * rx_in[i].real + rx_in[i].imag * rx_in[i].imag;
        p = AGC_ALPHA * p + (1.0f - AGC_ALPHA) * mag_sq;
    }
    rx->agc_power = p;

    float gain = rx->agc_target / (sqrtf(p) + 1e-6f);
    if (gain < 0.1f) gain = 0.1f;
    if (gain > 10.0f) gain = 10.0f;
    return gain;
}

/*---------------------------------------------------------------------------*\
                           MAIN PROCESS FUNCTION
\*---------------------------------------------------------------------------*/

int rade_rx_v2_process(rade_rx_v2_state *rx, float *features_out,
                       const RADE_COMP *rx_in) {
    int sym_len  = RADE_V2_SYM_LEN;
    int buf_size = RADE_V2_RX_BUF_SIZE;
    int nin      = rx->nin;

    /* --- Non-finite input guard ---
       One NaN or Inf sample would get into the AGC, BPF and other IIR states
       and stop the receiver permanently.  As in Opus, test the block energy
       (NaN/Inf, or overflow from absurdly large samples) and replace a bad
       block with silence, which the receiver treats as a short dropout. */
    RADE_COMP rx_zeros[RADE_V2_SYM_LEN + TIMING_SHIFT];
    float energy = 0.0f;
    for (int i = 0; i < nin; i++)
        energy += rx_in[i].real * rx_in[i].real + rx_in[i].imag * rx_in[i].imag;
    if (is_nonfinite(energy)) {
        memset(rx_zeros, 0, sizeof(RADE_COMP) * nin);
        rx_in = rx_zeros;
        rx->n_nonfinite++;
    }

    /* --- BPF --- */
    RADE_COMP rx_filtered[RADE_V2_SYM_LEN + TIMING_SHIFT];
    const RADE_COMP *rx_samples = rx_in;
    if (rx->bpf_en) {
        rade_bpf_process(&rx->bpf, rx_filtered, rx_in, nin);
        rx_samples = rx_filtered;
    }

    /* --- AGC --- */
    RADE_COMP rx_scaled[RADE_V2_SYM_LEN + TIMING_SHIFT];
    float gain = compute_gain(rx, rx_samples, nin);
    rx->gain = gain;
    if (gain != 1.0f) {
        for (int i = 0; i < nin; i++) {
            rx_scaled[i].real = rx_samples[i].real * gain;
            rx_scaled[i].imag = rx_samples[i].imag * gain;
        }
        rx_samples = rx_scaled;
    }

    /* --- Shift rx_buf, append new samples --- */
    memmove(rx->rx_buf, &rx->rx_buf[nin], sizeof(RADE_COMP) * (buf_size - nin));
    memcpy(&rx->rx_buf[buf_size - nin], rx_samples, sizeof(RADE_COMP) * nin);

    /* --- CP autocorrelation --- */
    compute_autocorr(rx);

    /* --- Signal detection --- */
    int sig_det, sine_det;
    detect_signal(rx, &sig_det, &sine_det);

    /* --- State machine --- */
    int valid_output = 0;
    int eoo_flag     = 0;
    int next_state   = rx->state;

    if (rx->state == RADE_RX_V2_IDLE) {
        /* Count consecutive sig_det and not sine_det symbols */
        if (sig_det && !sine_det)
            rx->count++;
        else
            rx->count = 0;

        if (rx->count == 5) {
            /* Acquire: set initial timing/freq from argmax */
            int   dg            = (int)rx->delta_hat_g;
            float delta_phi     = atan2f(rx->Ry_smooth[dg].imag,
                                         rx->Ry_smooth[dg].real);
            rx->delta_hat       = rx->delta_hat_g;
            rx->delta_rate      = 0.0f;
            rx->freq_offset     = -delta_phi * (float)RADE_FS / (2.0f * (float)M_PI * RADE_V2_M);
            rx->count           = 0;
            rx->count1          = 0;
            rx->frame_sync_even = 0.0f;
            rx->frame_sync_odd  = 0.0f;
            rx->eoo_smooth      = 0.0f;
            rx->n_acq++;
            next_state = RADE_RX_V2_SYNC;
            start_probe(rx, 0);

            if (rx->verbose)
                fprintf(stderr, "sync: acquired n_acq=%d delta_hat=%.0f freq_offset=%.2f Hz\n",
                        rx->n_acq, rx->delta_hat, rade_rx_v2_freq_offset(rx));
        }

    } else { /* RADE_RX_V2_SYNC */

        /* IIR-track timing and frequency offset */
        int   dg            = (int)rx->delta_hat_g;
        float delta_phi     = atan2f(rx->Ry_smooth[dg].imag,
                                     rx->Ry_smooth[dg].real);
        rx->freq_offset_g   = -delta_phi * (float)RADE_FS / (2.0f * (float)M_PI * RADE_V2_M);
        /* the measure wraps at half a carrier either way: take the turn
           nearest the running offset */
        rx->freq_offset_g  += SPACING_HZ * roundf((rx->freq_offset - rx->freq_offset_g) / SPACING_HZ);
        /* Learn drift only from a nearby signal peak. During fades the
           correlation peak can be anywhere, so coast at the learned rate. */
        float err = rx->delta_hat_g - rx->delta_hat;
        if (sig_det && fabsf(err) < RADE_V2_NCP) {
            const float limit = TIMING_RATE_MAX_PPM * 1E-6f * RADE_V2_SYM_LEN;
            rx->delta_rate += TIMING_KI * err;
            if (rx->delta_rate >  limit) rx->delta_rate =  limit;
            if (rx->delta_rate < -limit) rx->delta_rate = -limit;
            rx->delta_hat += TIMING_KP * err;
        }
        rx->delta_hat += rx->delta_rate;
        rx->freq_offset     = BETA * rx->freq_offset     + (1.0f - BETA) * rx->freq_offset_g;

        /* Hangover counter */
        if (!sig_det || sine_det)
            rx->count++;
        else
            rx->count = 0;
        if (rx->count == rx->hangover) {
            next_state = RADE_RX_V2_IDLE;
            rx->count  = 0;
            rx->count1 = 0;
        }

        /* Re-acquire check: new signal with different timing or frequency */
        rx->new_sig_delta_hat = (fabsf((float)rx->delta_hat_g - rx->delta_hat) > (float)RADE_V2_NCP);
        rx->new_sig_f_hat     = (fabsf(rx->freq_offset_g - rx->freq_offset) > 5.0f);
        if (sig_det && (rx->new_sig_delta_hat || rx->new_sig_f_hat))
            rx->count1++;
        else
            rx->count1 = 0;
        if (rx->count1 == 5 && !rx->new_sig_f_hat) {
            /* Only the timing moved: a sound card on the way lost or
               repeated a block. Follow it, on the same carriers and with the
               decoder's state: acquiring again mutes half a second more.
               Which of two symbols starts a frame has to be found again. */
            rx->delta_hat       = rx->delta_hat_g;
            rx->count1          = 0;
            rx->frame_sync_even = 0.0f;
            rx->frame_sync_odd  = 0.0f;
            rx->eoo_smooth      = 0.0f;
            rx->n_retimed++;
            if (rx->verbose)
                fprintf(stderr, "sync: timing jumped, delta_hat=%.0f\n", rx->delta_hat);
        } else if (rx->count1 == 5) {
            next_state = RADE_RX_V2_IDLE;
            rx->count  = 0;
            rx->count1 = 0;
        }

        /* Extract freq-corrected symbol */
        extract_symbol(rx);

        /* OFDM demodulate -> az_hat, on the carriers the signal is on */
        int align = demod_symbol(rx);

        /* EOO detection */
        if (detect_eoo(rx)) {
            if (rx->verbose)
                fprintf(stderr, "sync: EOO detected\n");
            rx->count      = 0;
            rx->count1     = 0;
            rx->eoo_smooth = 0.0f;
            /* Zero Ry_smooth to prevent instant re-sync */
            memset(rx->Ry_smooth, 0, sizeof(rx->Ry_smooth));
            next_state = RADE_RX_V2_IDLE;
            eoo_flag   = 1;
        } else {
            /* Frame sync + decode */
            valid_output = update_frame_sync_decode(rx, features_out, align);
            if (valid_output)
                rx->i++;
        }

        /* Timing adjustment */
        rx->nin = adjust_timing(rx);
    }

    /* Symbol counter always advances */
    rx->s++;

    /* Print verbose status */
    if (rx->verbose >= 3) {
        fprintf(stderr, "%4d %4d %s nin: %3d "
                "sig: %d sine: %d c: %2d nsd: %d nsf: %d c1: %2d "
                "fs: %d delta_hat: %3.0f g: %3.0f f_off: %5.2f f_off_g: %5.2f "
                "Ry_max: %5.2f snr: %5.1f dB eoo: %.3f\n",
                rx->s, rx->i,
                (rx->state == RADE_RX_V2_IDLE) ? "idle" : "sync",
                rx->nin, sig_det, sine_det,
                rx->count, rx->new_sig_delta_hat, rx->new_sig_f_hat, rx->count1,
                (rx->frame_sync_odd > rx->frame_sync_even),
                rx->delta_hat, rx->delta_hat_g,
                rade_rx_v2_freq_offset(rx), rx->freq_offset_g,
                rx->Ry_max, rx->snr_est_dB, rx->eoo_smooth);
    } else if (rx->verbose >= 2) {
        fprintf(stderr, "%4d %4d %s sig: %d f_off: %5.2f snr: %5.1f dB eoo: %.3f\n",
                rx->s, rx->i,
                (rx->state == RADE_RX_V2_IDLE) ? "idle" : "sync",
                sig_det, rade_rx_v2_freq_offset(rx), rx->snr_est_dB, rx->eoo_smooth);
    }

    rx->state = next_state;

    /* Reset nin to sym_len when idle */
    if (rx->state == RADE_RX_V2_IDLE)
        rx->nin = sym_len;

    return (valid_output ? 0x1 : 0) | (eoo_flag ? 0x2 : 0);
}

float rade_rx_v2_clock_offset_ppm(const rade_rx_v2_state *rx) {
    return rx->delta_rate * 1E6f / (float)RADE_V2_SYM_LEN;
}
