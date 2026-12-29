/* wale_rx - the 4G ALE (WALE) receiver: see wale_rx.h.
 *
 * Front end: the input is mixed down from 1800 Hz and matched-filtered
 * (the same root raised cosine as the transmitter) into a complex buffer
 * at 4 samples a symbol. Everything after reads that buffer at one sample
 * in 4, at the timing the detector found.
 *
 * Detection (G.5.1.6): the last 5 fixed di-bits of Deep's preamble are
 * Fast's 5 fixed di-bits, so one search finds either. At each candidate
 * timing it scores the 160 symbols both share and the 448 of Deep's whole
 * fixed part, in 16-symbol segments combined without regard to phase (so
 * a carrier offset within a frequency bin costs little), normalised by the
 * signal's energy so the level doesn't matter. The capture probe is
 * scored the same way. The best timing and bin over a short hold wins;
 * then the known symbols give the frequency and phase, and the 4
 * exceptional di-bits say which waveform, M and counter.
 *
 * Deep data (G.5.1.7.2): a RAKE over the channel taps measured on the
 * preamble, then for each 64-symbol group the 16 Walsh words' correlations
 * (descrambled, the 4 repeats summed). The decided word feeds back into
 * the tap estimates, so the RAKE follows fading through the 1.28 s of a
 * PDU.
 *
 * Fast data (G.5.1.8.3): each K block is the 16-symbol Frank sequence
 * twice, so its second half against the probe is a cyclic correlation
 * that gives the channel's taps directly (the first half is the cyclic
 * prefix). Between two K blocks the taps are interpolated, and a
 * max-log BCJR (an MLSE equaliser with soft output) over the BPSK data
 * gives each bit's soft value, the known K symbols closing the trellis at
 * both ends.
 *
 * Both: deinterleave, soft tail-biting Viterbi (wrap-around decoding),
 * CRC.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <complex.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "wale_rx.h"
#include "wale_pdu.h"

/* ── Sizes and limits ──────────────────────────────────────────────── */

#define SPS            WALE_RX_SPS
/* the matched filter reaches this many symbols each side, as the TX's */
#define MF_SPAN        WALE_RRC_SPAN
#define MF_TAPS        (2 * MF_SPAN * SPS + 1)
/* The buffer: 6.8 s at 9600 Hz, more than a preamble and a PDU (1.52 s
 * for Deep) plus the history the detector looks back on. */
#define BUF_SAMPLES    (1u << 16)

/* Preamble geometry, in symbols. */
#define DEEP_FIXED_SYMS   (WALE_DEEP_FIXED * WALE_WALSH_CHIPS)                    /* 448 */
#define COMMON_SYMS       (WALE_FAST_FIXED * WALE_WALSH_CHIPS)                    /* 160 */
#define COMMON_OFF        (DEEP_FIXED_SYMS - COMMON_SYMS)                         /* 288 */
/* A Fast preamble can begin at input sample zero. Leave space before
 * the first real sample in internal indices so the common detector can
 * also evaluate Deep's longer preamble without unsigned underflow. */
#define INPUT_ORIGIN ((uint64_t) COMMON_OFF * SPS)
#define EXC_SYMS          (WALE_EXCEPTIONAL * WALE_WALSH_CHIPS)                   /* 128 */
#define EXC_VALUES        4         /* an exceptional di-bit: 2 bits */

/* Detector: 16-symbol segments, combined without phase. A carrier offset
 * of f turns a segment by 2 pi f 16 / 2400: within a bin of +-20 Hz that
 * is under 50 degrees (0.3 dB). */
#define SEG            16
#define N_BINS         3
#define BIN_HZ         40.0
/* Candidate timings are tried every 2 samples (half a symbol); the peak is
 * then refined to the sample. */
#define DET_STEP       2
/* The preamble's Walsh symbols are each one of 4 patterns (the normal
 * di-bits, scrambled): every 16-symbol window is correlated once against
 * the patterns' halves, and the scores sum those from a ring. The ring
 * holds a window per even sample, back past Deep's fixed part (1792
 * samples) and forward over the common part. */
#define N_PAT          4
#define RING           2048          /* windows: 4096 samples */
/* Score thresholds (1 is a perfect match; noise alone averages 1/SEG =
 * 0.0625). Set from wale_sim's noise-only and -8 dB runs: no false
 * detection in noise, Deep found well below Table G-III's -8 dB. */
#define TH_DEEP        0.16
/* Only check intervening samples when a coarse Deep score is close. */
#define DEEP_NEAR      (0.9 * TH_DEEP)
#define TH_COMMON      0.26
#define TH_PROBE       0.30
/* A detection becomes a transmission only if the channel measured on its
 * whole preamble has at least this SNR (in 3 kHz). Noise alone measures
 * about -16 dB on Deep's 576 symbols and -14 dB on Fast's 288 (the taps
 * fitted to noise); a real preamble measures its SNR, and Tables G-III and
 * G-IV ask for -8 dB (Deep) and 0 dB (Fast) at the least. */
#define TH_SNR_DEEP_DB (-12.0)
#define TH_SNR_FAST_DB (-6.0)
/* The scores' energy is at least this share of the input's slow average
 * power, so a stretch of silence (exact zeros: the radio muted while it
 * transmits, a gap in the stream) is not a perfect match for anything. The
 * average follows the power with this time constant. */
#define FLOOR_FRAC     0.1
#define PAVG_S         0.5
/* After a score over a threshold, keep looking this many samples for a
 * better one (2 symbols). */
#define PEAK_HOLD      8
/* A probe heard again within this many samples is the same probe. */
#define PROBE_GAP      (WALE_RX_RATE / 2)

/* Deep RAKE: taps from 8 symbols before the path the receiver timed itself
 * on to 8 after (3.3 ms each way, beyond the poor channel's 2 ms): that path
 * is the strongest one during the preamble, which may be the later one; the
 * decision-directed update's weight per 64-symbol group (27 ms). */
#define RAKE_PRE       8
#define RAKE_POST      8
#define RAKE_TAPS      (RAKE_PRE + 1 + RAKE_POST)
#define RAKE_ALPHA     0.3
/* The noise and the SNR (and the gate on it) come from the taps from 2
 * symbols before the timed path, not all 8: at a transmission's end the
 * earliest taps catch the preamble's sidelobes off the data, and junk
 * would pass the gate. */
#define SNR_PRE        2
#define DEEP_GROUP     (WALE_DEEP_WALSH_LEN * WALE_DEEP_WALSH_REPEAT)               /* 64 */
#define DEEP_GROUPS    (WALE_CODED_BITS / 4)                                        /* 48 */

/* Fast: the K block's cyclic estimate covers 16 delays, read as 8 before
 * the path the receiver timed itself on to 7 after (as the RAKE's: that
 * path may be the later one); the equaliser keeps the 6 strongest
 * neighbouring ones (memory 5, 32 states). */
#define K_PRE          8
#define FAST_MEM       5
/* the preamble symbols start_transmission measures a tap on: it needs
 * RAKE_PRE known ones before the first */
#define FAST_RAKE_SYMS (WALE_FAST_PREAMBLE_SYMBOLS - RAKE_PRE)                       /* 280 */
/* a tap's power in the K blocks, times what noise alone gives there, from
 * which it counts as a path that came up after the preamble */
#define FAST_NEW_PATH  8.0
#define FAST_STATES    (1 << FAST_MEM)
#define FAST_U         WALE_FAST_DATA_BLOCK                                          /* 96 */
#define FAST_K         WALE_FAST_K_SYMBOLS                                           /* 32 */
#define FAST_PDU_SPAN  (2 * (FAST_U + FAST_K))                                       /* 256 */

/* the bandwidth SNRs are given in */
#define SNR_BW_HZ      3000.0

/* Viterbi: wrap-around decoding runs this many pairs before and after the
 * 96, so the start and end states settle. */
#define VIT_WRAP       48
#define VIT_STATES     256

#define NEG_INF        (-1e30f)
/* the noise measured is at least this (per symbol sample), so a stretch of
 * exact zeros doesn't divide by zero */
#define NOISE_MIN      1e-12
/* the state's oldest bit, the one that leaves on the next step */
#define VIT_OLDEST     (WALE_CONV_K - 2)
/* wale_rx_flush feeds silence in chunks this long, a Deep preamble and
 * PDU's worth and this many symbols more (the filters' run-out) */
#define FLUSH_CHUNK    960
#define FLUSH_EXTRA    64

typedef enum { ST_SEARCH, ST_PREAMBLE, ST_DATA } rx_state;

struct wale_rx {
    wale_rx_cb cb;
    void *user;

    /* front end */
    float mf[MF_TAPS];
    float complex hist[MF_TAPS];
    int hist_at;
    uint64_t n_in;                 /* samples fed */
    double nco;                    /* the mixer's phase, radians */

    /* matched-filter output: bb[i] is input sample base + i */
    float complex *bb;
    size_t len;
    uint64_t base;

    /* references: the symbols as unit phasors */
    float complex deep_fixed[DEEP_FIXED_SYMS];
    float complex capture[WALE_CAPTURE_LEN];
    float complex exc[EXC_VALUES][WALE_WALSH_CHIPS];
    float complex bin_rot[N_BINS][SEG];

    /* the windows' correlations with the patterns' halves, and energies */
    float complex (*wc)[N_BINS][N_PAT][2];
    float *we;
    uint64_t c_next;               /* the next window to compute (even) */
    double pavg;                   /* slow average of |bb|^2 */
    float complex pat[N_BINS][N_PAT][2][SEG];   /* conj(pattern) times the bin's turn */

    /* search */
    rx_state st;
    uint64_t scan;                 /* next candidate: the common part's first sample */
    bool peak;
    uint64_t peak_first;
    double peak_score;
    uint64_t peak_t;
    uint64_t resume;               /* where the search goes on if the peak is rejected */
    int peak_bin;
    bool probe_on;
    uint64_t probe_last;
    uint64_t fresh;                /* the search reads nothing before this (wale_rx_retune) */

    /* the transmission being received */
    uint64_t t0;                   /* the preamble's first sample */
    double freq;                   /* Hz from nominal */
    double phase0;                 /* at t0 */
    int waveform;
    bool more;
    unsigned counter;
    unsigned pdu_index;
    unsigned msg_left;             /* message PDUs still to come, by the last one's countdown */
    float complex rake[RAKE_TAPS];
    double noise;                  /* per complex symbol sample */
    double snr_db;
    wale_deep_scrambler dscr;
};

/* ── Small helpers ─────────────────────────────────────────────────── */

static float complex phasor(unsigned sym)
{
    double a = M_PI / 4.0 * (sym % WALE_PSK_ORDER);
    return (float) cos(a) + I * (float) sin(a);
}

static int parity(unsigned x)
{
    return __builtin_popcount(x) & 1;
}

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

/* The buffer's sample at absolute index i (0 outside it). */
static inline float complex Y(const wale_rx *rx, uint64_t i)
{
    if (i < rx->base || i >= rx->base + rx->len)
        return 0;
    return rx->bb[i - rx->base];
}

/* Symbol n of the transmission at t0, the carrier offset taken off. */
static inline float complex Z(const wale_rx *rx, long n)
{
    long i = (long) rx->t0 + n * SPS;
    if (i < 0)
        return 0;
    double a = -2.0 * M_PI * rx->freq * (double) n / WALE_SYMBOL_RATE;
    return Y(rx, (uint64_t) i) * ((float) cos(a) + I * (float) sin(a));
}

/* ── Decoding ──────────────────────────────────────────────────────── */

void wale_viterbi(const float soft[WALE_CODED_BITS], uint8_t bits[WALE_PDU_BITS])
{
    enum { STEPS = WALE_PDU_BITS + 2 * VIT_WRAP };
    static const unsigned mask9 = (1u << WALE_CONV_K) - 1u;
    float m[VIT_STATES], nm[VIT_STATES];
    uint8_t dec[STEPS][VIT_STATES];
    uint8_t out1[1u << WALE_CONV_K], out2[1u << WALE_CONV_K];
    for (unsigned r = 0; r <= mask9; r++)
    {
        out1[r] = (uint8_t) parity(r & WALE_CONV_T1_DELAYS);
        out2[r] = (uint8_t) parity(r & WALE_CONV_T2_DELAYS);
    }
    for (int s = 0; s < VIT_STATES; s++)
        m[s] = 0.0f;

    for (int i = 0; i < STEPS; i++)
    {
        int p = ((i - VIT_WRAP) % WALE_PDU_BITS + WALE_PDU_BITS) % WALE_PDU_BITS;
        float a = soft[2 * p], b = soft[2 * p + 1];
        for (int s = 0; s < VIT_STATES; s++)
            nm[s] = NEG_INF;
        for (int prev = 0; prev < VIT_STATES; prev++)
            for (unsigned bit = 0; bit < 2; bit++)
            {
                unsigned r = (((unsigned) prev << 1) | bit) & mask9;
                int next = (int) (r & (VIT_STATES - 1));
                float v = m[prev] + (out1[r] ? a : -a) + (out2[r] ? b : -b);
                if (v > nm[next])
                {
                    nm[next] = v;
                    dec[i][next] = (uint8_t) (prev >> VIT_OLDEST);   /* the bit that left */
                }
            }
        float top = NEG_INF;
        for (int s = 0; s < VIT_STATES; s++)
            if (nm[s] > top)
                top = nm[s];
        for (int s = 0; s < VIT_STATES; s++)
            m[s] = nm[s] - top;
    }

    int s = 0;
    for (int k = 1; k < VIT_STATES; k++)
        if (m[k] > m[s])
            s = k;
    for (int i = STEPS - 1; i >= 0; i--)
    {
        int p = ((i - VIT_WRAP) % WALE_PDU_BITS + WALE_PDU_BITS) % WALE_PDU_BITS;
        /* pair p is computed with bit (p + 8) mod 96 the newest */
        if (i >= VIT_WRAP && i < VIT_WRAP + WALE_PDU_BITS)
            bits[(p + WALE_CONV_K - 1) % WALE_PDU_BITS] = (uint8_t) (s & 1);
        s = (s >> 1) | (dec[i][s] << VIT_OLDEST);
    }
}

bool wale_decode_soft(const float il_soft[WALE_CODED_BITS], uint8_t pdu[WALE_PDU_OCTETS])
{
    float coded[WALE_CODED_BITS];
    uint8_t bits[WALE_PDU_BITS];
    /* coded bit n went to location (25 n) mod 192 */
    for (int n = 0; n < WALE_CODED_BITS; n++)
        coded[n] = il_soft[(n * WALE_INTERLEAVE_STEP) % WALE_CODED_BITS];
    wale_viterbi(coded, bits);
    memset(pdu, 0, WALE_PDU_OCTETS);
    for (int i = 0; i < WALE_PDU_BITS; i++)
        pdu[i / 8] |= (uint8_t) (bits[i] << (i % 8));   /* least significant first */
    return wale_crc_ok(pdu);
}

/* ── Detection ─────────────────────────────────────────────────────── */

/* Score n symbols of ref against the buffer from sample t, bin b: the sum
 * of the segments' |correlation|^2 over SEG times the energy. */
static double seg_score(const wale_rx *rx, uint64_t t, const float complex *ref, int n, int b)
{
    double num = 0.0, e = 0.0;
    for (int s0 = 0; s0 < n; s0 += SEG)
    {
        float complex c = 0;
        for (int j = 0; j < SEG; j++)
        {
            float complex y = Y(rx, t + (uint64_t) (s0 + j) * SPS);
            c += y * conjf(ref[s0 + j]) * rx->bin_rot[b][j];
            e += crealf(y * conjf(y));
        }
        num += crealf(c * conjf(c));
    }
    double floor = FLOOR_FRAC * rx->pavg * n;
    if (e < floor)
        e = floor;
    return e > 0.0 ? num / (SEG * e) : 0.0;
}

/* Compute the ring's windows up to the one starting at sample upto. */
static void ring_fill(wale_rx *rx, uint64_t upto)
{
    for (; rx->c_next <= upto; rx->c_next += 2)
    {
        size_t r = (size_t) (rx->c_next / 2) % RING;
        float complex y[SEG];
        float e = 0.0f;
        for (int j = 0; j < SEG; j++)
        {
            y[j] = Y(rx, rx->c_next + (uint64_t) j * SPS);
            e += crealf(y[j] * conjf(y[j]));
        }
        rx->we[r] = e;
        for (int b = 0; b < N_BINS; b++)
            for (int p = 0; p < N_PAT; p++)
                for (int h = 0; h < 2; h++)
                {
                    float complex c = 0;
                    for (int j = 0; j < SEG; j++)
                        c += y[j] * rx->pat[b][p][h][j];
                    rx->wc[r][b][p][h] = c;
                }
    }
}

/* seg_score's value for the n_ws preamble Walsh symbols dibit[] from
 * sample t (even), from the ring. */
static double ring_score(const wale_rx *rx, uint64_t t, const uint8_t *dibit, int n_ws, int b)
{
    double num = 0.0, e = 0.0;
    for (int k = 0; k < n_ws; k++)
        for (int h = 0; h < 2; h++)
        {
            uint64_t i = t + (uint64_t) (k * WALE_WALSH_CHIPS + h * SEG) * SPS;
            size_t r = (size_t) (i / 2) % RING;
            float complex c = rx->wc[r][b][dibit[k]][h];
            num += crealf(c * conjf(c));
            e += rx->we[r];
        }
    double floor = FLOOR_FRAC * rx->pavg * 2 * n_ws * SEG;
    if (e < floor)
        e = floor;
    return e > 0.0 ? num / (SEG * e) : 0.0;
}

static void emit(wale_rx *rx, wale_rx_event *ev)
{
    ev->sample = ev->sample >= INPUT_ORIGIN ? ev->sample - INPUT_ORIGIN : 0;
    if (rx->cb)
        rx->cb(ev, rx->user);
}

/* Per 32-symbol Walsh symbol k of the known part, its correlation with the
 * preamble (after the offset in rx->freq); then a line through their phases. */
static void fit_phase(wale_rx *rx, const uint8_t *pre, int from_ws, int n_ws, double *slope, double *ph0)
{
    double sw = 0, sx = 0, sy = 0, sxx = 0, sxy = 0, prev = 0;
    for (int k = 0; k < n_ws; k++)
    {
        int n0 = (from_ws + k) * WALE_WALSH_CHIPS;
        float complex c = 0;
        for (int j = 0; j < WALE_WALSH_CHIPS; j++)
            c += Z(rx, n0 + j) * conjf(phasor(pre[n0 + j]));
        double a = carg(c), w = cabs(c);
        if (k > 0)
            a = prev + remainder(a - prev, 2.0 * M_PI);
        prev = a;
        double x = n0 + WALE_WALSH_CHIPS / 2.0;
        sw += w; sx += w * x; sy += w * a; sxx += w * x * x; sxy += w * x * a;
    }
    double d = sw * sxx - sx * sx;
    *slope = d != 0.0 ? (sw * sxy - sx * sy) / d : 0.0;     /* radians a symbol */
    *ph0 = sw != 0.0 ? (sy - *slope * sx) / sw : 0.0;
}

/* The real part of symbols n0.. n0+n-1 against ref, with the phase of the
 * line fit_phase found taken off. */
static double coherent(const wale_rx *rx, int n0, const float complex *ref, int n, double slope, double ph0)
{
    float complex c = 0;
    for (int j = 0; j < n; j++)
    {
        double a = -(ph0 + slope * (n0 + j));
        c += Z(rx, n0 + j) * conjf(ref[j]) * ((float) cos(a) + I * (float) sin(a));
    }
    return crealf(c);
}

/* The first symbol of the transmission at t0 whose samples are all from
 * after the last retune. The detector asks that only of the shared part: a
 * Deep preamble may have begun on the channel before, or while our own
 * transmission was ending, and what was heard then is left out of the
 * header's evidence and of the channel's estimate. */
static int clean_from(const wale_rx *rx)
{
    if (rx->fresh <= rx->t0)
        return 0;
    return (int) ((rx->fresh - rx->t0 + SPS - 1) / SPS);
}

/* The detection at t (the common part's first sample) in bin b: read the
 * preamble, measure the channel, start on the data. */
static bool start_transmission(wale_rx *rx, uint64_t t, int b)
{
    uint8_t pre[WALE_DEEP_PREAMBLE_SYMBOLS];
    /* first as if Deep, to read the exceptional di-bits at the same place either way */
    rx->freq = (b - (N_BINS - 1) / 2) * BIN_HZ;
    rx->t0 = t >= (uint64_t) COMMON_OFF * SPS ? t - (uint64_t) COMMON_OFF * SPS : 0;
    if (t < (uint64_t) COMMON_OFF * SPS)
        return false;
    if (clean_from(rx) > COMMON_OFF)
        return false;   /* the shared part not all after the retune (the detector sees to it) */
    wale_preamble(pre, WALE_WAVEFORM_DEEP, false, 0);

    /* frequency and phase from the 5 shared di-bits (Walsh symbols 9-13) */
    double slope, ph0;
    fit_phase(rx, pre, WALE_DEEP_FIXED - WALE_FAST_FIXED, WALE_FAST_FIXED, &slope, &ph0);
    rx->freq += slope * WALE_SYMBOL_RATE / (2.0 * M_PI);
    fit_phase(rx, pre, WALE_DEEP_FIXED - WALE_FAST_FIXED, WALE_FAST_FIXED, &slope, &ph0);

    /* The exceptional di-bits, coherently, decided together among the values
     * a preamble can carry: the waveform (0 Deep, 1 Fast), M (0 or 1), and
     * Deep's counter or Fast's two zeros. Deep against Fast also weighs
     * Deep's 9 fixed di-bits before the shared part, which a Fast preamble
     * does not have: one di-bit alone flips too often near the threshold.
     * Those 9 are taken a Walsh symbol at a time without their phase (the
     * phase fitted on the shared part does not reach back 120 ms through
     * fading), so the two kinds of evidence are added as log-likelihood
     * ratios, with the signal and noise powers measured on the shared part. */
    double m[WALE_EXCEPTIONAL][EXC_VALUES];
    for (int i = 0; i < WALE_EXCEPTIONAL; i++)
        for (unsigned v = 0; v < EXC_VALUES; v++)
            m[i][v] = coherent(rx, DEEP_FIXED_SYMS + i * WALE_WALSH_CHIPS, rx->exc[v], WALE_WALSH_CHIPS, slope, ph0);
    unsigned m_bit = m[1][1] > m[1][0], c0 = 0, c1 = 0;
    for (unsigned v = 1; v < EXC_VALUES; v++)
    {
        if (m[2][v] > m[2][c0])
            c0 = v;
        if (m[3][v] > m[3][c1])
            c1 = v;
    }
    double amp = coherent(rx, COMMON_OFF, rx->deep_fixed + COMMON_OFF, COMMON_SYMS, slope, ph0) / COMMON_SYMS;
    double pw = 0.0;
    for (int n = COMMON_OFF; n < DEEP_FIXED_SYMS; n++)
        pw += crealf(Z(rx, n) * conjf(Z(rx, n)));
    double s = amp > 0.0 ? amp * amp : 0.0;
    double nz = pw / COMMON_SYMS - s;
    if (nz < NOISE_MIN)
        nz = NOISE_MIN;
    /* per Walsh symbol: noise power L*N, and L^2*S more with the signal */
    const double len = WALE_WALSH_CHIPS, gain = len * s / nz;
    double llr = 0.0;
    for (int k = (clean_from(rx) + WALE_WALSH_CHIPS - 1) / WALE_WALSH_CHIPS; k < WALE_DEEP_FIXED - WALE_FAST_FIXED; k++)
    {
        float complex c = 0;
        for (int j = 0; j < WALE_WALSH_CHIPS; j++)
            c += Z(rx, k * WALE_WALSH_CHIPS + j) * conjf(rx->deep_fixed[k * WALE_WALSH_CHIPS + j]);
        llr += crealf(c * conjf(c)) / (len * nz) * gain / (1.0 + gain) - log1p(gain);
    }
    /* a coherent di-bit: mean L*sqrt(S) if sent, 0 if not, variance L*N/2 */
    llr += 2.0 * sqrt(s) / nz * (m[0][WALE_WAVEFORM_DEEP] + m[2][c0] + m[3][c1]
                                - m[0][WALE_WAVEFORM_FAST] - m[2][0] - m[3][0]);
    rx->waveform = llr >= 0.0 ? WALE_WAVEFORM_DEEP : WALE_WAVEFORM_FAST;
    rx->more = m_bit == 1;
    rx->counter = rx->waveform == WALE_WAVEFORM_DEEP ? c0 << 2 | c1 : 0;

    /* the whole preamble as it was sent */
    int npre;
    if (rx->waveform == WALE_WAVEFORM_DEEP)
        npre = (int) wale_preamble(pre, WALE_WAVEFORM_DEEP, rx->more, rx->counter);
    else
    {
        rx->t0 = t;
        npre = (int) wale_preamble(pre, WALE_WAVEFORM_FAST, rx->more, 0);
    }
    /* the preamble from its first symbol after the retune (the shared part
     * always is), and the taps' reach before it */
    const int clean = clean_from(rx);
    const int ws0 = (clean + WALE_WALSH_CHIPS - 1) / WALE_WALSH_CHIPS;
    const int n_tap0 = clean + RAKE_PRE, n_err0 = clean > RAKE_POST ? clean : RAKE_POST;
    int n_ws = npre / WALE_WALSH_CHIPS;
    fit_phase(rx, pre, ws0, n_ws - ws0, &slope, &ph0);
    rx->freq += slope * WALE_SYMBOL_RATE / (2.0 * M_PI);

    /* the channel's taps over the preamble, and the noise left */
    for (int d = -RAKE_PRE; d <= RAKE_POST; d++)
    {
        float complex h = 0;
        for (int n = n_tap0; n < npre; n++)
            h += Z(rx, n + d) * conjf(phasor(pre[n]));
        rx->rake[d + RAKE_PRE] = h / (float) (npre - n_tap0);
    }
    double noise = 0.0, es = 0.0;
    int cnt = 0;
    for (int n = n_err0; n < npre - SNR_PRE; n++)
    {
        float complex model = 0;
        for (int d = -SNR_PRE; d <= RAKE_POST; d++)
            model += rx->rake[d + RAKE_PRE] * phasor(pre[n - d]);
        float complex e = Z(rx, n) - model;
        noise += crealf(e * conjf(e));
        cnt++;
    }
    for (int k = RAKE_PRE - SNR_PRE; k < RAKE_TAPS; k++)
        es += crealf(rx->rake[k] * conjf(rx->rake[k]));
    rx->noise = cnt ? noise / cnt : 1.0;
    if (rx->noise < NOISE_MIN)
        rx->noise = NOISE_MIN;
    rx->snr_db = 10.0 * log10(es / rx->noise * WALE_SYMBOL_RATE / SNR_BW_HZ);
    if (rx->snr_db < (rx->waveform == WALE_WAVEFORM_DEEP ? TH_SNR_DEEP_DB : TH_SNR_FAST_DB))
        return false;
    rx->phase0 = ph0;
    rx->pdu_index = 0;
    rx->msg_left = 0;
    wale_deep_scrambler_reset(&rx->dscr);
    return true;
}

/* ── Deep data ─────────────────────────────────────────────────────── */

static bool deep_accept(const float soft[WALE_CODED_BITS], uint8_t pdu[WALE_PDU_OCTETS])
{
    /* Accept only known stand-alone link setup PDUs. As in run(), a
     * CRC-protected LSU M bit can end a transmission even if interference
     * set M in the preamble. Keep the primary bytes on failure. */
    uint8_t candidate[WALE_PDU_OCTETS];
    wale_lsu l;
    if (!wale_decode_soft(soft, candidate) || !wale_lsu_parse(candidate, &l) || l.more)
        return false;
    memcpy(pdu, candidate, sizeof(candidate));
    return true;
}

/* A short noise burst can give the wrong Walsh word much more weight
 * than the clean groups. On a failed first PDU, try Viterbi once
 * more if a group's energy is at least twice the mean. Downweight loud
 * groups by their excess power, never amplify a fade. Use the matched
 * filter directly: carrier correction leaves the power unchanged. */
static bool deep_burst_retry(const wale_rx *rx, float soft[WALE_CODED_BITS], uint8_t pdu[WALE_PDU_OCTETS])
{
    double energy[DEEP_GROUPS], mean = 0, peak = 0;
    uint64_t t = rx->t0 + WALE_DEEP_PREAMBLE_SYMBOLS * SPS;
    for (int g = 0; g < DEEP_GROUPS; g++)
    {
        double e = 0;
        for (int j = 0; j < DEEP_GROUP; j++, t += SPS)
        {
            float complex y = Y(rx, t);
            e += crealf(y * conjf(y));
        }
        energy[g] = e;
        mean += e;
        if (e > peak)
            peak = e;
    }
    mean /= DEEP_GROUPS;
    if (mean <= 0 || peak < 2 * mean)
        return false;
    for (int g = 0; g < DEEP_GROUPS; g++)
        if (energy[g] > mean)
            for (int i = 0; i < 4; i++)
                soft[4 * g + i] *= (float) (mean / energy[g]);

    return deep_accept(soft, pdu);
}

static void deep_metrics(const float complex *z, const float complex *sc, double weight,
                         double m[WALE_DEEP_WALSH_LEN])
{
    float complex v[WALE_DEEP_WALSH_LEN] = {0};
    for (int j = 0; j < DEEP_GROUP; j++)
        v[j % WALE_DEEP_WALSH_LEN] += z[j] * conjf(sc[j]);
    for (int q = 0; q < WALE_DEEP_WALSH_LEN; q++)
    {
        float complex c = 0;
        for (int j = 0; j < WALE_DEEP_WALSH_LEN; j++)
            c += wale_deep_walsh[q][j] ? -v[j] : v[j];   /* chip 4 is -1 */
        m[q] += weight * crealf(c * conjf(c)) / DEEP_GROUP;
    }
}

static void deep_soft(const double m[WALE_DEEP_WALSH_LEN], double noise, float soft[4])
{
    /* soft bits, the quad-bit's MSB first: max-log */
    for (int i = 0; i < 4; i++)
    {
        double m1 = NEG_INF, m0 = NEG_INF;
        for (int q = 0; q < WALE_DEEP_WALSH_LEN; q++)
        {
            if ((q >> (3 - i)) & 1)
                m1 = m[q] > m1 ? m[q] : m1;
            else
                m0 = m[q] > m0 ? m[q] : m0;
        }
        soft[i] = (float) ((m1 - m0) / noise);
    }
}

/* Allow four symbols at the end (about 1000 ppm including the preamble)
 * and half a symbol of initial timing uncertainty. Stay inside the
 * matched-filter history and lookahead already needed by the RAKE. */
#define DEEP_SHIFT (4 * SPS)
#define DEEP_TIMINGS (2 * DEEP_SHIFT + 1)
_Static_assert(DEEP_SHIFT <= RAKE_PRE * SPS && DEEP_SHIFT <= RAKE_POST * SPS, "Deep timing range");
/* In white noise the maximum of 16 normalised Walsh powers averages
 * about 3.38 (the 16th harmonic number). Require an average above 5
 * across the 48 groups before spending another Viterbi pass. */
#define DEEP_MIN_PEAK 5.0

/* Each group's unknown common phase drops out of the Walsh powers. */
static void deep_reference(wale_deep_scrambler *scr, const float complex *rot, float complex sc[DEEP_GROUP])
{
    for (int j = 0; j < DEEP_GROUP; j++)
        sc[j] = phasor(wale_deep_scrambler_next(scr)) * rot[j];
}

static void deep_timed_metrics(const wale_rx *rx, uint64_t t, double offset, const float complex *sc,
                               double m[WALE_DEEP_WALSH_LEN])
{
    float complex z[DEEP_GROUP];
    double e = 0;
    int k = (int) offset;
    float f = (float) (offset - k);
    t = t - DEEP_SHIFT + k;
    for (int j = 0; j < DEEP_GROUP; j++, t += SPS)
    {
        z[j] = Y(rx, t);
        if (f > 0)
            z[j] += f * (Y(rx, t + 1) - z[j]);
        e += crealf(z[j] * conjf(z[j]));
    }
    deep_metrics(z, sc, 1.0 / fmax(e / DEEP_GROUP, NOISE_MIN), m);
}

/* A sample-clock mismatch of 435 ppm moves the signal by more than
 * 1.3 symbols over a Deep PDU. When the signal is weak, the RAKE can
 * follow noise instead. Fit a single linear timing path to the whole
 * first PDU. Pick it by the strongest Walsh correlation per group,
 * normalised by received energy so loud bursts have no extra vote.
 * Try only the winning path, with the same LSU and CRC checks. */
static bool deep_clock_retry(const wale_rx *rx, uint8_t pdu[WALE_PDU_OCTETS])
{
    float complex rot[DEEP_GROUP];
    for (int j = 0; j < DEEP_GROUP; j++)
    {
        double a = 2.0 * M_PI * rx->freq * j / WALE_SYMBOL_RATE;
        rot[j] = (float) cos(a) + I * (float) sin(a);
    }
    float peak[DEEP_GROUPS][DEEP_TIMINGS] = {0};
    wale_deep_scrambler scr;
    wale_deep_scrambler_reset(&scr);
    uint64_t start = rx->t0 + WALE_DEEP_PREAMBLE_SYMBOLS * SPS;
    for (int g = 0; g < DEEP_GROUPS; g++)
    {
        float complex sc[DEEP_GROUP];
        deep_reference(&scr, rot, sc);
        /* Only the delays reachable at this group plus interpolation. */
        int span = SPS / 2 + (int) ceil((g + 0.5) * (DEEP_SHIFT - SPS / 2) / DEEP_GROUPS);
        for (int k = DEEP_SHIFT - span; k <= DEEP_SHIFT + span; k++)
        {
            double m[WALE_DEEP_WALSH_LEN] = {0};
            deep_timed_metrics(rx, start + g * DEEP_GROUP * SPS, k, sc, m);
            peak[g][k] = (float) m[0];
            for (int q = 1; q < WALE_DEEP_WALSH_LEN; q++)
                if (m[q] > peak[g][k])
                    peak[g][k] = (float) m[q];
        }
    }

    /* Start within half a symbol of the preamble timing, end within
     * four. At group centres the interpolation is strictly interior. */
    double best = DEEP_MIN_PEAK * DEEP_GROUPS;
    int first = -1, last = -1;
    for (int a = DEEP_SHIFT - SPS / 2; a <= DEEP_SHIFT + SPS / 2; a++)
        for (int b = 0; b < DEEP_TIMINGS; b++)
        {
            double total = 0;
            for (int g = 0; g < DEEP_GROUPS; g++)
            {
                double pos = a + (g + 0.5) * (b - a) / DEEP_GROUPS;
                int k = (int) pos;
                total += peak[g][k] + (pos - k) * (peak[g][k + 1] - peak[g][k]);
            }
            if (total > best)
            {
                best = total;
                first = a;
                last = b;
            }
        }
    if (first < 0)
        return false;

    float soft[WALE_CODED_BITS];
    wale_deep_scrambler_reset(&scr);
    for (int g = 0; g < DEEP_GROUPS; g++)
    {
        float complex sc[DEEP_GROUP];
        double m[WALE_DEEP_WALSH_LEN] = {0};
        double pos = first + (g + 0.5) * (last - first) / DEEP_GROUPS;
        deep_reference(&scr, rot, sc);
        deep_timed_metrics(rx, start + g * DEEP_GROUP * SPS, pos, sc, m);
        deep_soft(m, 1.0, soft + 4 * g);
    }
    return deep_accept(soft, pdu);
}

static bool deep_pdu(wale_rx *rx, uint8_t pdu[WALE_PDU_OCTETS])
{
    float soft[WALE_CODED_BITS];
    long n_start = WALE_DEEP_PREAMBLE_SYMBOLS + (long) rx->pdu_index * WALE_DEEP_PDU_SYMBOLS;
    for (int g = 0; g < DEEP_GROUPS; g++)
    {
        long n0 = n_start + (long) g * DEEP_GROUP;
        /* Each tap's 16 Walsh correlations, without its phase, weighted by its
         * power against the noise in a group: the taps' phases come from past
         * decisions, and one fade that leaves them wrong would otherwise
         * keep every decision after it wrong. */
        /* Adjacent taps share all but one sample. Correct each carrier
         * phase once for both the Walsh search and the tap update. */
        float complex z[DEEP_GROUP + RAKE_TAPS - 1];
        for (int j = 0; j < DEEP_GROUP + RAKE_TAPS - 1; j++)
            z[j] = Z(rx, n0 + j - RAKE_PRE);
        float complex sc[DEEP_GROUP];
        double m[WALE_DEEP_WALSH_LEN] = {0};
        int best = 0;
        for (int j = 0; j < DEEP_GROUP; j++)
            sc[j] = phasor(wale_deep_scrambler_next(&rx->dscr));
        for (int k = 0; k < RAKE_TAPS; k++)
        {
            double pk = crealf(rx->rake[k] * conjf(rx->rake[k]));
            double w = pk / (pk + rx->noise / DEEP_GROUP);
            deep_metrics(z + k, sc, w, m);
        }
        for (int q = 1; q < WALE_DEEP_WALSH_LEN; q++)
            if (m[q] > m[best])
                best = q;
        deep_soft(m, rx->noise, soft + 4 * g);
        /* the taps again, from the decided word */
        for (int k = 0; k < RAKE_TAPS; k++)
        {
            float complex e = 0;
            for (int j = 0; j < DEEP_GROUP; j++)
            {
                float complex x = sc[j] * (wale_deep_walsh[best][j % WALE_DEEP_WALSH_LEN] ? -1.0f : 1.0f);
                e += z[j + k] * conjf(x);
            }
            rx->rake[k] = (1.0f - (float) RAKE_ALPHA) * rx->rake[k] + (float) RAKE_ALPHA * e / (float) DEEP_GROUP;
        }
    }
    if (wale_decode_soft(soft, pdu))
        return true;
    return rx->pdu_index == 0 && (deep_burst_retry(rx, soft, pdu) || deep_clock_retry(rx, pdu));
}

/* ── Fast data ─────────────────────────────────────────────────────── */

/* The taps from the K block at symbol kpos: h[d + K_PRE], d = -K_PRE..7. */
static void k_estimate(const wale_rx *rx, long kpos, float complex h[WALE_FAST_PROBE_LEN])
{
    for (int d = -K_PRE; d < WALE_FAST_PROBE_LEN - K_PRE; d++)
    {
        float complex c = 0;
        for (int n = 0; n < WALE_FAST_PROBE_LEN; n++)
        {
            int k = ((n - d) % WALE_FAST_PROBE_LEN + WALE_FAST_PROBE_LEN) % WALE_FAST_PROBE_LEN;
            c += Z(rx, kpos + WALE_FAST_PROBE_LEN + n) * conjf(phasor(wale_fast_probe[k]));
        }
        h[d + K_PRE] = c / (float) WALE_FAST_PROBE_LEN;
    }
}

/* One U block at symbol u0 between the K blocks whose taps are ha and hb:
 * soft values of its 96 bits (positive for a 1). */
static void fast_block(const wale_rx *rx, long u0, const float complex *ha, const float complex *hb,
                       float *soft)
{
    enum { STEPS = FAST_U + FAST_MEM };
    /* the 6 neighbouring taps with the most power */
    int lo = 0;
    double best = -1.0;
    for (int s = 0; s + FAST_MEM < WALE_FAST_PROBE_LEN; s++)
    {
        double e = 0.0;
        for (int i = 0; i <= FAST_MEM; i++)
            e += crealf(ha[s + i] * conjf(ha[s + i])) + crealf(hb[s + i] * conjf(hb[s + i]));
        if (e > best)
        {
            best = e;
            lo = s;
        }
    }
    int dlo = lo - K_PRE;
    /* A K block measures a tap on 16 symbols, noise and all; the preamble
     * measured it on FAST_RAKE_SYMS. Each tap is weighted by the share of its
     * power that is signal, going by the preamble's: a delay with no path adds
     * only noise, but weak taps carry signal too (a radio's filters spread the
     * symbols over several). A path can come up after the preamble, so the K
     * blocks' own power counts too, once it is well over what noise gives. */
    const double k_noise = rx->noise / WALE_FAST_PROBE_LEN;
    float weight[FAST_MEM + 1], sum = 0.0f;
    for (int i = 0; i <= FAST_MEM; i++)
    {
        float complex h = rx->rake[dlo + i + RAKE_PRE], a = ha[lo + i], b = hb[lo + i];
        double path = crealf(h * conjf(h)) - rx->noise / FAST_RAKE_SYMS;
        double now = (crealf(a * conjf(a)) + crealf(b * conjf(b))) / 2.0 - FAST_NEW_PATH * k_noise;
        if (now > path)
            path = now;
        weight[i] = path > 0.0 ? (float) (path / (path + k_noise)) : 0.0f;
        sum += weight[i];
    }
    /* none stands out: the taps as they are */
    float complex ta[FAST_MEM + 1], tb[FAST_MEM + 1];
    for (int i = 0; i <= FAST_MEM; i++)
    {
        ta[i] = (sum > 0.0f ? weight[i] : 1.0f) * ha[lo + i];
        tb[i] = (sum > 0.0f ? weight[i] : 1.0f) * hb[lo + i];
    }

    /* the symbols around the block: K before and after, and the data's scramble */
    float complex sym[FAST_U + 2 * FAST_MEM];   /* index i: symbol u0 - FAST_MEM + i */
    bool data[FAST_U + 2 * FAST_MEM];
    wale_fast_scrambler fs;
    wale_fast_scrambler_reset(&fs);
    for (int i = 0; i < FAST_U + 2 * FAST_MEM; i++)
    {
        int n = i - FAST_MEM;
        data[i] = n >= 0 && n < FAST_U;
        if (data[i])
            sym[i] = phasor(wale_fast_scrambler_next(&fs));
        else
        {
            int ko = n < 0 ? FAST_K + n : n - FAST_U;   /* place within its K block */
            sym[i] = phasor(wale_fast_probe[ko % WALE_FAST_PROBE_LEN]);
        }
    }

    /* the taps through the block: from K before (its second half's middle)
     * to K after */
    double ca = -FAST_K / 2.0 + WALE_FAST_PROBE_LEN / 2.0, cb = FAST_U + FAST_K / 2.0 + WALE_FAST_PROBE_LEN / 2.0;

    float alpha[STEPS + 1][FAST_STATES], beta[STEPS + 1][FAST_STATES];
    for (int k = 0; k <= STEPS; k++)
        for (int s = 0; s < FAST_STATES; s++)
            alpha[k][s] = beta[k][s] = NEG_INF;
    alpha[0][0] = 0.0f;
    beta[STEPS][0] = 0.0f;
    const float inv_n = (float) (1.0 / rx->noise);

    /* step k adds symbol u0 + k (sym index k + FAST_MEM); the state holds
     * the FAST_MEM before it, bit 0 the newest; known symbols are bit 0 */
#define GAMMA(k, s, b, out) do {                                                     \
        int si_ = (k) + FAST_MEM;                                                    \
        long m_ = u0 + (k) + dlo;                                                    \
        double w_ = ((double) (k) + dlo - ca) / (cb - ca);                           \
        float complex y_ = Z(rx, m_), e_ = 0;                                        \
        for (int i_ = 0; i_ <= FAST_MEM; i_++)                                       \
        {                                                                            \
            int bit_ = i_ == 0 ? (b) : (((s) >> (i_ - 1)) & 1);                      \
            float complex x_ = sym[si_ - i_] * (bit_ ? -1.0f : 1.0f);                \
            float complex h_ = ta[i_] + (float) w_ * (tb[i_] - ta[i_]);              \
            e_ += h_ * x_;                                                           \
        }                                                                            \
        float complex r_ = y_ - e_;                                                  \
        (out) = -crealf(r_ * conjf(r_)) * inv_n;                                     \
    } while (0)

    for (int k = 0; k < STEPS; k++)
    {
        bool is_data = data[k + FAST_MEM];
        for (int s = 0; s < FAST_STATES; s++)
        {
            if (alpha[k][s] <= NEG_INF / 2)
                continue;
            for (int b = 0; b <= (is_data ? 1 : 0); b++)
            {
                float g;
                GAMMA(k, s, b, g);
                int ns = ((s << 1) | b) & (FAST_STATES - 1);
                float v = alpha[k][s] + g;
                if (v > alpha[k + 1][ns])
                    alpha[k + 1][ns] = v;
            }
        }
    }
    for (int k = STEPS - 1; k >= 0; k--)
    {
        bool is_data = data[k + FAST_MEM];
        for (int s = 0; s < FAST_STATES; s++)
            for (int b = 0; b <= (is_data ? 1 : 0); b++)
            {
                int ns = ((s << 1) | b) & (FAST_STATES - 1);
                if (beta[k + 1][ns] <= NEG_INF / 2)
                    continue;
                float g;
                GAMMA(k, s, b, g);
                float v = beta[k + 1][ns] + g;
                if (v > beta[k][s])
                    beta[k][s] = v;
            }
    }
    for (int k = 0; k < FAST_U; k++)
    {
        float l[2] = {NEG_INF, NEG_INF};
        for (int s = 0; s < FAST_STATES; s++)
        {
            if (alpha[k][s] <= NEG_INF / 2)
                continue;
            for (int b = 0; b < 2; b++)
            {
                int ns = ((s << 1) | b) & (FAST_STATES - 1);
                if (beta[k + 1][ns] <= NEG_INF / 2)
                    continue;
                float g;
                GAMMA(k, s, b, g);
                float v = alpha[k][s] + g + beta[k + 1][ns];
                if (v > l[b])
                    l[b] = v;
            }
        }
        soft[k] = l[1] - l[0];
    }
#undef GAMMA
}

static bool fast_pdu(wale_rx *rx, uint8_t pdu[WALE_PDU_OCTETS])
{
    float soft[WALE_CODED_BITS];
    float complex h[3][WALE_FAST_PROBE_LEN];
    long k0 = WALE_FAST_PREAMBLE_SYMBOLS + (long) rx->pdu_index * FAST_PDU_SPAN;
    for (int i = 0; i < 3; i++)
        k_estimate(rx, k0 + i * (FAST_U + FAST_K), h[i]);
    fast_block(rx, k0 + FAST_K, h[0], h[1], soft);
    fast_block(rx, k0 + 2 * FAST_K + FAST_U, h[1], h[2], soft + FAST_U);
    return wale_decode_soft(soft, pdu);
}

/* ── The state machine ─────────────────────────────────────────────── */

/* Symbols a PDU needs in the buffer beyond its start, with the RAKE's or
 * the equaliser's reach. */
/* Where PDU slot idx's data starts (Fast: after the K block before it),
 * and where the transmission ends if it has idx PDUs. */
static long slot_start(const wale_rx *rx, unsigned idx)
{
    if (rx->waveform == WALE_WAVEFORM_DEEP)
        return WALE_DEEP_PREAMBLE_SYMBOLS + (long) idx * WALE_DEEP_PDU_SYMBOLS;
    return WALE_FAST_PREAMBLE_SYMBOLS + (long) idx * FAST_PDU_SPAN + FAST_K;
}

static long pdu_end_symbol(const wale_rx *rx)
{
    if (rx->waveform == WALE_WAVEFORM_DEEP)
        return WALE_DEEP_PREAMBLE_SYMBOLS + (long) (rx->pdu_index + 1) * WALE_DEEP_PDU_SYMBOLS + RAKE_POST + 1;
    return WALE_FAST_PREAMBLE_SYMBOLS + (long) (rx->pdu_index + 1) * FAST_PDU_SPAN + FAST_K + FAST_MEM + 1;
}

static void run(wale_rx *rx)
{
    uint64_t end = rx->base + rx->len;
    for (;;)
    {
        if (rx->st == ST_SEARCH)
        {
            uint64_t need = rx->scan + (uint64_t) COMMON_SYMS * SPS;
            if (need + (uint64_t) WALE_CAPTURE_LEN * SPS > end)
                return;
            if (rx->scan < rx->fresh)
                rx->scan = (rx->fresh + 1) & ~(uint64_t) 1;
            uint64_t t = rx->scan;
            uint64_t back = t >= (uint64_t) COMMON_OFF * SPS ? t - (uint64_t) COMMON_OFF * SPS : 0;
            if (rx->c_next < back)
                rx->c_next = back & ~(uint64_t) 1;
            /* the capture probe */
            double pb = 0.0;
            for (int b = 0; b < N_BINS; b++)
            {
                double s = seg_score(rx, t, rx->capture, WALE_CAPTURE_LEN, b);
                if (s > pb)
                    pb = s;
            }
            if (pb >= TH_PROBE)
            {
                if (!rx->probe_on || t - rx->probe_last > PROBE_GAP)
                {
                    wale_rx_event ev = { .kind = WALE_RX_PROBE, .sample = t };
                    emit(rx, &ev);
                }
                rx->probe_on = true;
                rx->probe_last = t;
            }
            /* the preamble: its shared part, and Deep's whole fixed part */
            double best = 0.0;
            int bb = 0;
            ring_fill(rx, t + (uint64_t) (COMMON_SYMS - SEG) * SPS);
            for (int b = 0; b < N_BINS; b++)
            {
                double c = ring_score(rx, t, wale_fast_preamble_fixed, WALE_FAST_FIXED, b);
                /* Deep's whole fixed part starts COMMON_OFF earlier: only
                 * once that is all after a retune */
                double d = t >= (uint64_t) COMMON_OFF * SPS && t - (uint64_t) COMMON_OFF * SPS >= rx->fresh
                               ? ring_score(rx, t - (uint64_t) COMMON_OFF * SPS, wale_deep_preamble_fixed,
                                            WALE_DEEP_FIXED, b)
                               : 0.0;
                /* A weak Deep peak can fall between the half-symbol grid
                 * points. Test the missing samples at the same threshold.
                 * Never look back across the last retune. */
                if (d >= DEEP_NEAR && d < TH_DEEP && !rx->peak)
                {
                    uint64_t start = t - (uint64_t) COMMON_OFF * SPS;
                    if (seg_score(rx, start + 1, rx->deep_fixed, DEEP_FIXED_SYMS, b) >= TH_DEEP ||
                        (start > rx->fresh && seg_score(rx, start - 1, rx->deep_fixed, DEEP_FIXED_SYMS, b) >= TH_DEEP))
                        d = TH_DEEP;   /* let any on-grid peak take precedence */
                }
                /* each against its own threshold, on one scale */
                double s = c / TH_COMMON > d / TH_DEEP ? c / TH_COMMON : d / TH_DEEP;
                if (s > best)
                {
                    best = s;
                    bb = b;
                }
            }
            if (best >= 1.0 && (!rx->peak || best > rx->peak_score))
            {
                if (!rx->peak)
                    rx->peak_first = t;
                rx->peak = true;
                rx->peak_score = best;
                rx->peak_t = t;
                rx->peak_bin = bb;
            }
            if (rx->peak && t - rx->peak_first > PEAK_HOLD)
            {
                /* refine to the sample: the coarse step was 2 */
                uint64_t tb = rx->peak_t;
                double sb = -1.0;
                for (int dt = -1; dt <= 1; dt++)
                {
                    uint64_t tt = rx->peak_t + (uint64_t) dt;
                    if (tt < rx->fresh)
                        continue;
                    double c = seg_score(rx, tt, rx->deep_fixed + COMMON_OFF, COMMON_SYMS, rx->peak_bin);
                    if (c > sb)
                    {
                        sb = c;
                        tb = tt;
                    }
                }
                rx->peak = false;
                rx->peak_t = tb;
                rx->resume = t + DET_STEP;
                rx->st = ST_PREAMBLE;
                continue;
            }
            rx->scan += DET_STEP;
        }
        else if (rx->st == ST_PREAMBLE)
        {
            /* the preamble's end, plus the channel taps' reach */
            if (rx->peak_t + (uint64_t) (COMMON_SYMS + EXC_SYMS + RAKE_POST + 1) * SPS > end)
                return;
            if (start_transmission(rx, rx->peak_t, rx->peak_bin))
                rx->st = ST_DATA;
            else
            {
                rx->st = ST_SEARCH;
                rx->scan = rx->resume;
            }
        }
        else
        {
            if (rx->t0 + (uint64_t) pdu_end_symbol(rx) * SPS > end)
                return;
            wale_rx_event ev = {
                .kind = WALE_RX_PDU, .sample = rx->t0, .freq_hz = rx->freq, .snr_db = rx->snr_db,
                .waveform = rx->waveform, .more = rx->more, .counter = rx->counter,
                .index = rx->pdu_index,
            };
            ev.crc_ok = rx->waveform == WALE_WAVEFORM_DEEP ? deep_pdu(rx, ev.pdu) : fast_pdu(rx, ev.pdu);
            emit(rx, &ev);
            /* The preamble's M says more PDUs follow, but not how many. A
             * link setup PDU says it itself, in its own M bit (wale_pdu.h);
             * a message PDU, in its countdown, so a message PDU that fails
             * its CRC is stepped over while the last one read says more
             * come. Other PDUs are read until one fails its CRC (the slot
             * after the last). The search goes on from where the next slot
             * starts, so a transmission right after is not missed. */
            bool last = !rx->more, go_on;
            if (ev.crc_ok)
            {
                const unsigned proto = ev.pdu[0] >> WALE_PDU_PROTO_SHIFT;
                go_on = true;
                rx->msg_left = 0;
                if (proto == WALE_PROTO_LSU && !(ev.pdu[0] & WALE_PDU_M_BIT))
                    last = true;
                else if (proto == WALE_PROTO_TEXT || proto == WALE_PROTO_BINARY)
                {
                    wale_msg_pdu m;
                    wale_msg_parse(ev.pdu, &m);
                    rx->msg_left = m.countdown;
                }
            }
            else if ((go_on = rx->msg_left > 0))
                rx->msg_left--;
            if (go_on)
                rx->pdu_index++;
            if (!ev.crc_ok && rx->pdu_index == 0)
            {
                /* nothing of it read: the detection may have been early, on
                 * part of the preamble, so search on from just after it */
                rx->scan = rx->resume;
                rx->st = ST_SEARCH;
            }
            else if (last || !go_on || rx->pdu_index >= WALE_TX_MAX_PDUS)
            {
                rx->scan = (rx->t0 + (uint64_t) slot_start(rx, rx->pdu_index) * SPS) & ~(uint64_t) 1;
                rx->st = ST_SEARCH;
            }
        }
    }
}

/* ── Feeding ───────────────────────────────────────────────────────── */

wale_rx *wale_rx_new(wale_rx_cb cb, void *user)
{
    wale_rx *rx = calloc(1, sizeof *rx);
    if (!rx)
        return NULL;
    rx->bb = malloc(BUF_SAMPLES * sizeof *rx->bb);
    rx->wc = malloc(RING * sizeof *rx->wc);
    rx->we = calloc(RING, sizeof *rx->we);
    if (!rx->bb || !rx->wc || !rx->we)
    {
        wale_rx_free(rx);
        return NULL;
    }
    rx->cb = cb;
    rx->user = user;

    double e = 0.0;
    for (int k = 0; k < MF_TAPS; k++)
    {
        rx->mf[k] = (float) rrc((double) (k - MF_SPAN * SPS) / SPS, WALE_RRC_ROLLOFF);
        e += rx->mf[k] * rx->mf[k];
    }
    for (int k = 0; k < MF_TAPS; k++)
        rx->mf[k] /= (float) sqrt(e);

    uint8_t pre[WALE_DEEP_PREAMBLE_SYMBOLS];
    wale_preamble(pre, WALE_WAVEFORM_DEEP, false, 0);
    for (int n = 0; n < DEEP_FIXED_SYMS; n++)
        rx->deep_fixed[n] = phasor(pre[n]);
    for (int n = 0; n < WALE_CAPTURE_LEN; n++)
        rx->capture[n] = phasor(wale_capture[n]);
    /* each exceptional di-bit value's 32 symbols, from preambles that carry it */
    static const struct { int wf; bool m; unsigned c; int pos; } src[EXC_VALUES] = {
        { WALE_WAVEFORM_DEEP, false, 0, 0 },   /* value 0 */
        { WALE_WAVEFORM_FAST, false, 0, 0 },   /* value 1 */
        { WALE_WAVEFORM_DEEP, false, 2, 3 },   /* value 2: C0 = 2 */
        { WALE_WAVEFORM_DEEP, false, 3, 3 },   /* value 3: C0 = 3 */
    };
    for (int v = 0; v < EXC_VALUES; v++)
    {
        size_t n = wale_preamble(pre, src[v].wf, src[v].m, src[v].c);
        size_t at = n - EXC_SYMS + (size_t) src[v].pos * WALE_WALSH_CHIPS;
        for (int j = 0; j < WALE_WALSH_CHIPS; j++)
            rx->exc[v][j] = phasor(pre[at + (size_t) j]);
    }
    for (int b = 0; b < N_BINS; b++)
        for (int j = 0; j < SEG; j++)
        {
            double a = -2.0 * M_PI * (b - (N_BINS - 1) / 2) * BIN_HZ * j / WALE_SYMBOL_RATE;
            rx->bin_rot[b][j] = (float) cos(a) + I * (float) sin(a);
        }
    for (int b = 0; b < N_BINS; b++)
        for (int p = 0; p < N_PAT; p++)
            for (int h = 0; h < 2; h++)
                for (int j = 0; j < SEG; j++)
                {
                    int chip = h * SEG + j;
                    unsigned sym = (wale_walsh_normal[p][chip % WALE_NORMAL_LEN] + wale_preamble_scramble[chip]) %
                                   WALE_PSK_ORDER;
                    rx->pat[b][p][h][j] = conjf(phasor(sym)) * rx->bin_rot[b][j];
                }
    rx->st = ST_SEARCH;
    rx->scan = rx->fresh = rx->c_next = INPUT_ORIGIN;
    return rx;
}

void wale_rx_free(wale_rx *rx)
{
    if (!rx)
        return;
    free(rx->bb);
    free(rx->wc);
    free(rx->we);
    free(rx);
}

/* Drop what nothing will read again, to make room. */
static void compact(wale_rx *rx)
{
    uint64_t keep = rx->scan;
    if (rx->st == ST_PREAMBLE)
        keep = rx->peak_t;
    else if (rx->st == ST_DATA)
    {
        /* the PDU under way, from its K block or the RAKE's reach before it */
        long from = slot_start(rx, rx->pdu_index) - FAST_K - RAKE_PRE;
        keep = rx->t0 + (uint64_t) (from > 0 ? from : 0) * SPS;
        /* and where the search resumes if the first PDU fails */
        if (rx->pdu_index == 0 && rx->resume < keep)
            keep = rx->resume;
    }
    uint64_t back = (uint64_t) (COMMON_OFF + RAKE_PRE + SEG) * SPS;
    keep = keep > back ? keep - back : 0;
    if (keep <= rx->base)
        return;
    size_t drop = (size_t) (keep - rx->base);
    if (drop > rx->len)
        drop = rx->len;
    memmove(rx->bb, rx->bb + drop, (rx->len - drop) * sizeof *rx->bb);
    rx->len -= drop;
    rx->base += drop;
}

void wale_rx_feed(wale_rx *rx, const float *x, size_t n)
{
    const double w = 2.0 * M_PI * WALE_SUBCARRIER_HZ / WALE_RX_RATE;
    for (size_t i = 0; i < n; i++)
    {
        /* mix down and filter */
        rx->hist[rx->hist_at] = x[i] * ((float) cos(rx->nco) - I * (float) sin(rx->nco));
        rx->nco += w;
        if (rx->nco > 2.0 * M_PI)
            rx->nco -= 2.0 * M_PI;
        float complex acc = 0;
        int h = rx->hist_at;
        for (int k = 0; k < MF_TAPS; k++)
        {
            acc += rx->mf[k] * rx->hist[h];
            h = h == 0 ? MF_TAPS - 1 : h - 1;
        }
        rx->hist_at = (rx->hist_at + 1) % MF_TAPS;
        rx->n_in++;
        if (rx->len == BUF_SAMPLES)
        {
            run(rx);   /* catch up on what is in, then make room */
            compact(rx);
            if (rx->len == BUF_SAMPLES)
            {
                /* nothing could be dropped: give up what was under way */
                rx->st = ST_SEARCH;
                rx->peak = false;
                rx->scan = (rx->base + rx->len / 2) & ~(uint64_t) 1;
                compact(rx);
            }
        }
        /* the filter's output belongs MF_SPAN symbols back */
        if (rx->n_in > (uint64_t) MF_SPAN * SPS)
        {
            if (rx->len == 0)
                rx->base = INPUT_ORIGIN + rx->n_in - 1 - (uint64_t) MF_SPAN * SPS;
            rx->bb[rx->len++] = acc;
            rx->pavg += (crealf(acc * conjf(acc)) - rx->pavg) / (PAVG_S * WALE_RX_RATE);
        }
    }
    run(rx);
}

void wale_rx_retune(wale_rx *rx, uint64_t from)
{
    from += INPUT_ORIGIN;
    if (from <= rx->fresh)
        return;
    rx->fresh = from;
    rx->st = ST_SEARCH;
    rx->peak = false;
    rx->probe_on = false;
    if (rx->scan < from)
        rx->scan = (from + 1) & ~(uint64_t) 1;
}

void wale_rx_flush(wale_rx *rx)
{
    static const float zero[FLUSH_CHUNK];
    /* the longest wait: a Deep preamble and a PDU */
    size_t total = (size_t) (WALE_DEEP_PREAMBLE_SYMBOLS + WALE_DEEP_PDU_SYMBOLS + FLUSH_EXTRA) * SPS;
    for (size_t done = 0; done < total; done += FLUSH_CHUNK)
        wale_rx_feed(rx, zero, FLUSH_CHUNK);
}
