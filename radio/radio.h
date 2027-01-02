/* hermes-radio-daemon - generic radio control daemon
 *
 * Copyright (C) 2024-2025 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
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
 */

#ifndef RADIO_H_
#define RADIO_H_

#define CFG_RADIO_PATH "/etc/hermes/core.ini"
#define CFG_USER_PATH "/etc/hermes/user.ini"

/* main:capture_channel */
#define CAPTURE_CHANNEL_STEREO 0
#define CAPTURE_CHANNEL_LEFT   1
#define CAPTURE_CHANNEL_RIGHT  2

#define CFG_WEBSOCKET_PATH "/etc/hermes/web"
#define CFG_SSL_CERT "/etc/ssl/certs/hermes.radio.crt"
#define CFG_SSL_KEY "/etc/ssl/private/hermes.radio.key"

/* main:sos_recipients: up to 8 station names of 32 characters, commas
 * between them (api-rest.yaml UucpName). */
#define RADIO_SOS_RECIPIENTS_LEN 272

/* The caller's settings (main:caller_*, api/internal/caller), from
 * docs/api-design/hf-channel-access.md §12. */
/* the central server's TCP calls, as caller.sh made them (EMAIL_SERVER_DELAY) */
#define CALLER_CENTRAL_INTERVAL_S_DEFAULT 315
/* attempts at a station before waiting for new traffic for it: with the
 * waits below (1, 2, 4, 8 minutes), a quarter of an hour of trying */
#define CALLER_RETRIES_DEFAULT            5
#define CALLER_RETRIES_MAX                20
/* the wait before the second attempt, longer than an ALE call and its
 * handshake; each later wait is twice the one before */
#define CALLER_RETRY_INTERVAL_S_DEFAULT   60
/* how long after hearing others on the channel a call waits: covers the gap
 * between a link's end and the gateway's next call, and the quiet moments
 * within a Mercury session (hf-channel-access §12 busy_hold_s) */
#define CALLER_BUSY_HOLD_S_DEFAULT        30
#define CALLER_INTERVAL_S_MAX             86400

/* ale:combine: the most K values the ALE combining receiver runs at once,
 * and the default list (modem/ale_engine.h). */
#define ALE_COMBINE_MAX      4
#define ALE_COMBINE_DEFAULT  "4,8,16"
/* ale:start, what ALE does at startup (and ale.start's modes): monitor only
 * logs what its receivers decode; listen and scan run the link layer, which
 * owns the radio (RADIO_OWNER_*). */
#define ALE_START_MONITOR 0
#define ALE_START_LISTEN  1
#define ALE_START_SCAN    2
/* ale:handoff, what an established link gives the channel to: nothing (ALE
 * keeps the radio), or voice in ale:voice_mode on the channel.  A call
 * whose AMD asks for data (modem/ale_handoff.h) is handed to Mercury
 * whatever this says (ALE_HANDOFF_DATA, never a setting). */
#define ALE_HANDOFF_NONE  0
#define ALE_HANDOFF_VOICE 1
#define ALE_HANDOFF_DATA  2
#define ALE_VOICE_SSB     0
#define ALE_VOICE_RADE    1
#define ALE_PATH_MAX      256
#define ALE_CHANNEL_FILE_DEFAULT "/etc/hermes/ale-channels.ale"
#include "wale_rank.h"
#include "scan_meter.h"
#define ALE_LQA_FILE_DEFAULT     "/var/lib/hermes/ale-lqa.dat"
/* ale:scan_dwell_ms: time on each channel while scanning.  A scanning call
 * gives each channel two word periods (2 x 392 ms, PC-ALE's C x 2 x Trw), and
 * the receivers decode whole words: a dwell of two word periods sees a whole
 * one on the right channel (on the bench 400 ms missed every call). */
#define ALE_SCAN_DWELL_MS_DEFAULT 784
#define ALE_SCAN_DWELL_MS_MIN     100
#define ALE_SCAN_DWELL_MS_MAX     10000
/* ale:tx_tail_ms: the silence a transmission ends with, for the rig's own
 * audio latency */
#define ALE_TX_TAIL_MS_SBITX  120   /* its codec: the ALSA buffer */
#define ALE_TX_TAIL_MS_HAMLIB 300   /* a USB codec and the rig's TX chain: an IC-7100 cut the last word at 120 */
#define ALE_TX_TAIL_MS_MAX     1000
/* ale:accept_timeout_s: a call not accepted in this long is dropped */
#define ALE_ACCEPT_TIMEOUT_S_DEFAULT 20
#define ALE_ACCEPT_TIMEOUT_S_MAX     300
/* ale:answer: the addresses whose calls are answered without ale.accept
 * (a remote: its gateway; the gateway: its remotes), commas or spaces
 * between them; room for a network's tens of stations. */
#define ALE_ANSWER_LEN               512
/* ale:data_start_timeout_s: a data link on which no Mercury frame goes out
 * in this long ends.  Mercury's connect starts at once on the caller, but
 * the callee keys only once it has decoded a connect frame, which takes
 * several tries on a poor channel. */
#define ALE_DATA_START_TIMEOUT_S_DEFAULT 120
/* ale:data_idle_timeout_s: a data link on which nothing has been sent for
 * this long ends.  During a session one side or the other keys every few
 * seconds (frames and their acknowledgements); a long quiet means it is
 * over and the caller's end did not reach us. */
#define ALE_DATA_IDLE_TIMEOUT_S_DEFAULT  60
/* ale:voice_idle_timeout_s: a voice link with nobody keying and nothing
 * heard for this long ends (the pause of a conversation, as hf-channel-
 * access.md's voice_hold_s). */
#define ALE_VOICE_IDLE_TIMEOUT_S_DEFAULT 120
/* the bounds of the data and voice timeouts */
#define ALE_DATA_TIMEOUT_S_MIN           10
#define ALE_DATA_TIMEOUT_S_MAX           3600

/* 4G ALE (WALE, modem/wale_link.h).  ale:generation, the calls this
 * station places: 2g (PC-ALE) or 4g (WALE, to stations in the address
 * table); calls of both are answered whatever it says. */
#define ALE_GENERATION_2G 2
#define ALE_GENERATION_4G 4
/* ale:wale_address_file: the network's WALE addresses, one "CALLSIGN
 * number" a line (modem/wale_pdu.h); this station's is ale:self_address's */
#define ALE_WALE_ADDRESS_FILE_DEFAULT "/etc/hermes/wale-addresses"
/* ale:wale_waveform, our calls' and soundings': deep or fast (answers go in
 * the call's) */
#define ALE_WALE_DEEP 0
#define ALE_WALE_FAST 1
#define ALE_WALE_AUTO 2
/* A call or a sounding whose waveform the operator does not give: the one
 * ale:wale_waveform says */
#define ALE_WALE_CONFIGURED (-1)
/* ale:wale_response_ms: how long a call waits for its confirm.  Table
 * G-II's t_response is 2 s, 0.3 s more than T_confirm and a Deep LSU_Conf
 * take on the air; a radio's key-up, the TX tail and the receiver's decoding
 * take more than that, so 2 s more. */
#define ALE_WALE_RESPONSE_MS_DEFAULT 4000
#define ALE_WALE_RESPONSE_MS_MIN     1000
#define ALE_WALE_RESPONSE_MS_MAX     30000
/* ale:wale_tune_ms: t_tune, the network's longest time from a radio's last
 * transmitted sample to its hearing the channel again; a station answers a
 * call this plus T_handshake (100 ms) after it.  Table G-II's 40 ms is a
 * synthesiser's; a radio keyed over CAT drains its audio and unkeys far
 * later (an IC-7100 over Hamlib missed every 140 ms confirm on the bench).
 * The same on every station of a network. */
#define ALE_WALE_TUNE_MS_DEFAULT     300
#define ALE_WALE_TUNE_MS_MAX         2000

/* each K: words combined, 2 to 16 (12.5 s of a 32-word call holds 32) */
#define ALE_COMBINE_K_MIN    2
#define ALE_COMBINE_K_MAX    16

/* Who may tune and key the radio (radio:owner): everyone, or ALE while it
 * runs.  ALE_FULL: ALE alone tunes and keys (listening, scanning, calling,
 * handshake); ALE_CHANNEL: ALE keeps the channel (frequency, mode, filter)
 * and permits voice PTT. ALE_DATA reserves PTT for Mercury. */
#define RADIO_OWNER_NONE         0
#define RADIO_OWNER_ALE_FULL     1
#define RADIO_OWNER_ALE_CHANNEL  2
#define RADIO_OWNER_ALE_DATA     3
#define MERCURY_LINK_PTT_ID (-1L)  /* in-process Mercury, distinct from RTP SSRCs */

#include <stdbool.h>
#include <stdint.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>

#include <iniparser.h>
#include "include/tx_meter.h"

/* Radio mode definitions. SHM and websocket carry these as integer indices. */
#define MODE_LSB  0
#define MODE_USB  1
#define MODE_CW   2
#define MODE_FM   3
#define MODE_AM   4
#define MODE_DRM  5
#define MODE_FT8  6
#define MODE_RTTY 7
#define MODE_DSTAR 8
#define MODE_JS8  9   /* JS8, main:js8_submodes (dsp/js8_worker.h, dsp/js8_tx.h) */

/* What a profile's digital voice runs (main:digital_voice_codec). RADEv2
 * rides on the profile's SSB mode; D-STAR is a mode of its own, so with
 * DV_CODEC_DSTAR, digital voice ON puts the profile in MODE_DSTAR and OFF
 * puts it back in the mode it had (radio_profile.dv_restore_mode). */
#define DV_CODEC_RADEV2 0
#define DV_CODEC_DSTAR  1

/* Per-profile "operating mode". For the hfsignals backend it selects the
 * ALSA/DSP signal path. For the hamlib backend it picks voice vs data SSB on
 * the rig: FULL_VOICE → USB/LSB; anything else → PKTUSB/PKTLSB (DATA-U/L). */
#define OPERATING_MODE_FULL_VOICE     0 /* IO+ALSA+DSP, TX from MIC */
#define OPERATING_MODE_FULL_LOOPBACK  1 /* IO+ALSA+DSP, TX from ALSA loopback */
#define OPERATING_MODE_CONTROLS_ONLY  2 /* just IO, no ALSA */
#define OPERATING_MODE_EXTERNAL_DSP   3 /* IO+ALSA, signal to external DSP */

/* AGC settings */
#define AGC_OFF    0
#define AGC_SLOW   1
#define AGC_MEDIUM 2
#define AGC_FAST   3

/* Compressor settings */
#define COMPRESSOR_OFF 0
#define COMPRESSOR_ON  1

/* Pre-emphasis (TX) and noise reduction (RX) toggles */
#define TX_PREEMPHASIS_OFF  0
#define TX_PREEMPHASIS_ON   1
#define NOISE_REDUCTION_OFF 0
#define NOISE_REDUCTION_ON  1

/* FM emphasis (profileN:fm_tx_emphasis and fm_rx_emphasis, sBitx): unset
 * takes the profile kind's default, on for voice and off for data
 * (dsp/fm_audio.h). */
#define FM_EMPHASIS_DEFAULT 0
#define FM_EMPHASIS_ON      1
#define FM_EMPHASIS_OFF     2

/* TX/RX states */
#define IN_RX 0
#define IN_TX 1

/* The transmit timeout (main:tx_timeout, seconds; 0: none).  Five minutes
 * is longer than any over the station sends on its own (a Mercury frame, an
 * ALE call, an FT8 slot, a CW message) and than most voice overs, and short
 * enough to stop a key that got stuck.  Below the minimum a setting would
 * cut ordinary overs, so it is raised to it. */
#define TX_TIMEOUT_DEFAULT_S     300
#define TX_TIMEOUT_MIN_S         10
/* How often radio_backend_tx_watchdog runs: the timeout is this late at most. */
#define TX_WATCHDOG_TICK_MS      250

/* Transmit alerts.  They only tell: nothing here unkeys the radio (the SWR
 * protection does that on its own).
 * TX_ALERT_POWER: the forward power read above main:tx_power_alert watts
 * (0: no alert) in TX_ALERT_POWER_POLLS polls of one transmission; one alone
 * may be a glitch of the meter.
 * TX_ALERT_METER: no good power and SWR reading for TX_ALERT_METER_MS while
 * transmitting, which is several polls on every backend. */
#define TX_ALERT_POWER           1u
#define TX_ALERT_METER           2u
#define TX_ALERT_POWER_DEFAULT_W 0
#define TX_ALERT_POWER_MAX_W     10000
#define TX_ALERT_POWER_POLLS     2
#define TX_ALERT_METER_MS        2000

/* Encoder rotation speed (sbitx hardware only) */
#define ENC_FAST 1
#define ENC_SLOW 5

/* SWR protection: ~400 ms before pulling TX on sustained high SWR */
#define REF_PEAK_REMOVAL 10

/* sbitx GPIO pin numbers — hardware-internal but referenced by both
 * sbitx_gpio.c and the hfsignals backend init code. */
#define ENC1_A    9
#define ENC1_B   10
#define ENC1_SW  11
#define ENC2_A   17
#define ENC2_B   27
#define ENC2_SW  22

#define PTT       4
#define DASH      5
#define TX_LINE  23
#define TX_POWER 16
#define LPF_A    24
#define LPF_B    25
#define LPF_C     8
#define LPF_D     7

#define ZBITX_RX_LINE 15
#define ZBITX_LPF_E   12

/* Where the sBitx switches its TX low-pass filters (lpf_set). Not HF
 * Signals' 5.5/10.5/18.5/30 MHz: the filters on our boards are retuned for
 * channels outside the amateur bands, and at upstream's edges they took
 * most of the power there. A TX power calibration band (tx_bandN) must not
 * cross one: the PA's gain changes with the filter. */
#define LPF_D_MAX_HZ   5700000U   /* LPF_D below this */
#define LPF_C_MAX_HZ   8000000U   /* LPF_C below this */
#define LPF_B_MAX_HZ  18500000U   /* LPF_B below this */
#define LPF_A_MAX_HZ  35000000U   /* LPF_A below this; no filter above */

#define SBITX_BFO_FREQUENCY 40035000U
#define ZBITX_BFO_FREQUENCY 40048000U

/* Maximum number of radio profiles. SHM wire format packs profile in the
 * upper 2 bits of cmd[4] (radio_cmds.h), so SHM clients can only address
 * profiles 0..3 directly in per-profile commands. Profiles 4..8 are
 * reachable via CMD_SET_PROFILE and via the websocket API. */
#define MAX_RADIO_PROFILES 9
#define MAX_CAL_BANDS      16

#define AUDIO_DEVICE_NAME_MAX 256
#define WEBSOCKET_URL_MAX     256
#define RECORDING_PATH_MAX    512
#define WATERFALL_BINS        256
#define RADIO_MESSAGE_MAX     128
#define CONFIG_PATH_MAX       512
#define BACKEND_PATH_MAX      512

#define DIGI_TX_QUEUE_DEPTH 16
#define DIGI_TX_MSG_MAX     256

typedef struct {
    int16_t *samples;
    size_t capacity;
    size_t read_pos;
    size_t write_pos;
    size_t count;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
} audio_ring_buffer;

typedef struct {
    FILE *fp;
    char path[RECORDING_PATH_MAX];
    uint32_t sample_rate;
    uint32_t data_bytes;
    pthread_mutex_t mutex;
    bool active;
} wav_recording;

/* Encoder state (sbitx hardware front panel only) */
typedef struct {
    int pin_a, pin_b;
    int speed;
    int prev_state;
    int history;
} encoder;

/* Per-band TX power calibration (sbitx hardware only): scale is the drive
 * at which the PA gives its most power on the band, what 100 % sends;
 * calibrated is true once this radio measured it (tx_calibrate), false
 * for the shipped default. */
typedef struct {
    int    f_start;
    int    f_stop;
    double scale;
    bool   calibrated;
} power_settings;

/* A TX power calibration (tx_calibrate) */
typedef enum {
    TX_CAL_IDLE = 0,
    TX_CAL_RUNNING,
    TX_CAL_DONE,
    TX_CAL_FAILED,
} tx_cal_state;

/* Hardware variant (sbitx vs zbitx — different GPIO + BFO) */
typedef enum {
    HW_PROFILE_UNKNOWN = 0,
    HW_PROFILE_SBITX,
    HW_PROFILE_ZBITX,
} hw_profile_t;

/* PTT type values (mirrors Hamlib ptt_type_t values) */
#define PTT_NONE        0
#define PTT_RIG         1
#define PTT_SERIAL_RTS  2
#define PTT_SERIAL_DTR  3
#define PTT_PARALLEL    4
#define PTT_CM108       5
#define PTT_GPIO        6
#define PTT_RIG_MICDATA 7

/* main:radio_model = trx_v1: the HERMES trx_v1 (uBitx v6), whose CAT
 * protocol Hamlib does not know, on the hamlib backend with radiod's own
 * driver (hamlib/trx_v1.h). Not a Hamlib model number: those are positive. */
#define RADIO_MODEL_TRXV1      (-1)
#define RADIO_MODEL_TRXV1_NAME "trx_v1"

/* main:hamlib_log_level: Hamlib's rig_debug_level_e, RIG_DEBUG_NONE (0) to
 * RIG_DEBUG_CACHE (6). The default is RIG_DEBUG_WARN, what radiod always
 * used; RIG_DEBUG_TRACE (5) logs every CAT command and reply. From
 * RIG_DEBUG_VERBOSE (4) up, Hamlib timestamps its lines. */
#define HAMLIB_LOG_LEVEL_MIN       0
#define HAMLIB_LOG_LEVEL_DEFAULT   3
#define HAMLIB_LOG_LEVEL_TIMESTAMP 4
#define HAMLIB_LOG_LEVEL_MAX       6

typedef enum {
    RADIO_BACKEND_HAMLIB    = 0,
    RADIO_BACKEND_HFSIGNALS = 1,
} radio_backend_kind;

struct radio_backend_ops;
struct radio_pipeline_descriptor;

/* Outbound digi-mode text queue. Filled by the websocket digi_send handler;
 * drained by the FT8/CW/RTTY TX paths. When empty, the digi TX path stays
 * idle (PTT off). */
typedef struct {
    char msgs[DIGI_TX_QUEUE_DEPTH][DIGI_TX_MSG_MAX];
    int  head;
    int  tail;
    int  count;
    pthread_mutex_t mutex;
} digi_tx_queue;

/* Per-profile radio configuration */
typedef struct {
    _Atomic uint32_t freq;

    /* sbitx ALSA path: full / loopback / controls-only / external. On the
     * hamlib backend it picks voice vs data SSB (USB↔PKTUSB, LSB↔PKTLSB). */
    uint16_t operating_mode;

    _Atomic uint16_t mode;                   /* MODE_* */
    _Atomic uint16_t agc;                    /* AGC_* */
    _Atomic uint16_t compressor;             /* COMPRESSOR_* */

    /* ALSA mixer levels (0..100). Used by sbitx ALSA path. */
    _Atomic uint32_t mic_level;
    _Atomic uint32_t rx_level;
    _Atomic uint32_t speaker_level;
    _Atomic uint32_t tx_level;

    /* DSP band-pass filter (Hz). Read once at profile load by sbitx DSP. */
    uint32_t bpf_low;
    uint32_t bpf_high;

    /* Receiver filter passband in Hz, 0 = rig default ("normal"). On the
     * hamlib backend this is the width argument of rig_set_mode; on the
     * hfsignals backend it is bpf_high - bpf_low. Kept per profile so a
     * profile switch restores the operator's filter along with the mode. */
    _Atomic uint32_t filter_width;

    _Atomic uint16_t power_level_percentage; /* 0..100 */

    /* Front-panel knob/PTT enables (sbitx hardware) */
    bool enable_knob_volume;
    bool enable_knob_frequency;
    bool enable_ptt;

    _Atomic uint16_t tx_preemphasis;         /* TX_PREEMPHASIS_* */

    /* FM (sBitx): the peak deviation in Hz, 0 for the default of the
     * profile's kind, and the 750 us TX pre- and RX de-emphasis,
     * FM_EMPHASIS_* each (fm_audio.h). */
    _Atomic uint32_t fm_deviation;
    _Atomic uint16_t fm_tx_emphasis;
    _Atomic uint16_t fm_rx_emphasis;
    /* FM voice squelch: opens at this SNR in dB (FM_SQUELCH_MIN_DB..MAX_DB,
     * fm_audio.h), 0 for none. Voice profiles only. */
    _Atomic uint16_t fm_squelch;
    /* FM CTCSS, voice profiles only: the tone sent and the tone the
     * squelch wants, in tenths of a Hz (885 for 88.5 Hz), 0 for none. */
    _Atomic uint16_t fm_ctcss_tx;
    _Atomic uint16_t fm_ctcss_rx;
    _Atomic uint16_t noise_reduction;        /* NOISE_REDUCTION_* */

    _Atomic bool digital_voice;
    /* The mode D-STAR digital voice returns to when switched off. */
    _Atomic uint16_t dv_restore_mode;
} radio_profile;

/* Whether the profile's received audio is noise-reduced: noise_reduction ON
 * on a voice profile (operating_mode 0), in a mode people listen to. The
 * modem's profile, FT8, RTTY, DRM and digital voice are tones and data,
 * which the denoiser would only smear. The same on every backend. */
static inline bool radio_profile_denoised(const radio_profile *p)
{
    uint16_t m = p->mode;
    return p->noise_reduction == NOISE_REDUCTION_ON && !p->digital_voice &&
           p->operating_mode == OPERATING_MODE_FULL_VOICE &&
           (m == MODE_USB || m == MODE_LSB || m == MODE_AM || m == MODE_FM || m == MODE_CW);
}

#define RADIO_NO_PROFILE UINT32_MAX

/* Whether the profile is for data (a modem: Mercury, ALE's signals) and not
 * for voice. Where a voice profile's speech comes from, the microphone or
 * RTP, does not change what it is. */
static inline bool radio_profile_is_data(const radio_profile *p)
{
    return p->operating_mode == OPERATING_MODE_FULL_LOOPBACK;
}

/* Whether radiod makes the profile's whole transmission itself: FT8, CW and
 * RTTY are typed text, sent as tones into tx_audio_ring. Audio from outside
 * (the ALSA loopback) must stay out of that ring then, or it interleaves
 * with the tones: the codec played FT8 cut up with the loopback's silence,
 * four times too long, and nothing decoded it. */
static inline bool radio_profile_tx_is_text(const radio_profile *p)
{
    uint16_t m = p->mode;
    return m == MODE_FT8 || m == MODE_CW || m == MODE_RTTY;
}

/* Main radio handle. One instance per process; passed to every backend
 * vtable function. Backend-specific fields (rig handle, encoders, hw GPIO
 * mutex) coexist; each backend uses what it needs. */
typedef struct {
    /* Selected radio backend */
    radio_backend_kind backend_kind;
    const struct radio_backend_ops *backend_ops;
    _Atomic(const struct radio_pipeline_descriptor *) pipeline;

    /* ── hamlib backend ──────────────────────────────────────────── */
    int  hamlib_model;                /* a Hamlib model, or RADIO_MODEL_TRXV1 */
    char rig_pathname[256];
    int  serial_rate;
    int  ptt_type;
    char ptt_pathname[256];
    char hamlib_conf[256];            /* extra Hamlib settings, "key=value,..." (rigctl --set-conf) */
    int  hamlib_log_level;            /* Hamlib's own log, 0 (none) to 6 (cache), as rigctl -v counts */
    void *rig;                        /* hamlib RIG* (opaque) */
    _Atomic uint32_t hamlib_swr_x10;   /* last measured ratio this TX, 0 if unavailable */
    /* With RADIO_MODEL_TRXV1, radiod's own CAT driver (hamlib/trx_v1.h,
     * a trxv1*) in place of libhamlib's, and rig stays NULL. */
    void *trxv1;

    /* ── sbitx hardware backend ──────────────────────────────────── */
    char i2c_device[64];
    char dream_path[256];
    /* DRM transmission (Dream, dsp/sbitx_drm.h): robustness mode 'A'..'D',
     * spectrum occupancy 0..5 (3: the 10 kHz HF channel), MSC 16 or
     * 64-QAM, protection level 0..3, the service's codec and label, and the
     * I/Q's level into the transmitter */
    char  drm_robustness;
    int   drm_spectrum, drm_msc_qam, drm_protection;
    char  drm_codec[16];
    char  drm_label[17];
    float drm_tx_gain;
    int  i2c_bus;
    pthread_mutex_t i2c_mutex;
    pthread_mutex_t gpio_mutex;
    hw_profile_t hw_profile;
    encoder enc_a;
    encoder enc_b;
    _Atomic int32_t  volume_ticks;
    _Atomic int32_t  tuning_ticks;
    _Atomic uint32_t knob_a_pressed;
    _Atomic uint32_t knob_b_pressed;
    _Atomic bool key_down;            /* PTT button */
    _Atomic bool dash_down;
    _Atomic uint32_t bridge_compensation;
    power_settings band_power[MAX_CAL_BANDS];
    uint32_t band_power_count;
    _Atomic uint32_t band_power_gen;  /* bumped when band_power changes */
    _Atomic bool send_ws_update;      /* embedded DSP signals new state */

    /* TX power calibration (sbitx/sbitx_txcal.h): a command sets
     * tx_cal_request (or tx_cal_cancel), the io tick runs it. While a step
     * is keyed, tx_cal_drive > 0 and the DSP sends its full-scale tone at
     * that drive instead of the profile's audio. */
    _Atomic bool     tx_cal_request;
    _Atomic bool     tx_cal_cancel;
    _Atomic int      tx_cal_status;           /* tx_cal_state */
    _Atomic double   tx_cal_drive;
    _Atomic int      tx_cal_band;             /* the tx_band row, -1 none */
    _Atomic double   tx_cal_scale;            /* the drive found */
    _Atomic uint32_t tx_cal_steps;
    char             tx_cal_message[RADIO_MESSAGE_MAX]; /* why it failed */

    /* The last over's peak (sbitx): against the full-scale tone at the
     * power set (1.0 = what a full-scale tone gives), against the codec's
     * range (1.0 = its full scale), and the samples the codec's range cut. */
    _Atomic float    tx_peak_fs;
    _Atomic float    tx_peak_codec;
    _Atomic uint32_t tx_clipped;

    /* ── shared status ───────────────────────────────────────────── */
    _Atomic bool     txrx_state;              /* IN_RX or IN_TX */
    _Atomic uint32_t reflected_threshold;     /* vswr * 10 */
    /* The transmit timeout (main:tx_timeout): the longest single
     * transmission in seconds, 0 for none.  radio_backend_tx_watchdog unkeys
     * a longer one and sets tx_timed_out, which the next key-up clears. */
    _Atomic uint32_t tx_timeout_s;
    _Atomic bool     tx_timed_out;
    /* The transmit alerts of this transmission or the last one; the next
     * key-up clears them (tx_meter_state). */
    _Atomic uint32_t tx_power_alert_w;        /* main:tx_power_alert, 0: none */
    _Atomic uint32_t tx_alerts;               /* TX_ALERT_* */
    _Atomic uint32_t tx_high_polls;           /* polls above the limit so far */
    _Atomic int64_t  tx_meter_good_ms;        /* last good poll, CLOCK_MONOTONIC */
    _Atomic bool     swr_protection_enabled;
    _Atomic bool     tone_generation;

    pthread_mutex_t  message_mutex;
    char             message[RADIO_MESSAGE_MAX];
    _Atomic bool     message_available;

    /* Power measurements (raw 10-bit ADC for sbitx, watts*10 for hamlib) */
    _Atomic uint32_t fwd_power;
    _Atomic uint32_t ref_power;

    /* RX signal strength (S-meter), dB relative to S9 (S9 = 0): S0 ~ -54,
     * each S-unit 6 dB, positive = over S9. -200 = no reading yet. */
    _Atomic int32_t  s_meter_db;
    scan_meter ale_meter;

    /* Informational */
    _Atomic uint32_t serial_number;
    _Atomic bool     system_is_connected;     /* VARA / modem connection status */
    _Atomic bool     system_is_ok;            /* uucp / system health */

    /* Modem statistics (written by external modem app) */
    _Atomic uint32_t bitrate;
    _Atomic int32_t  snr;
    _Atomic uint32_t bytes_transmitted;
    _Atomic uint32_t bytes_received;

    /* Tuning step (Hz) */
    _Atomic uint32_t step_size;

    /* sbitx local oscillator (BFO) frequency. Hamlib backend stores for
     * config compatibility but doesn't apply. */
    _Atomic uint32_t bfo_frequency;

    /* ── interface enables ───────────────────────────────────────── */
    _Atomic bool enable_shm_control;
    _Atomic bool enable_websocket;
    bool rig_server_enable;
    int rig_server_port;
    /* Native-CAT gateway (cat_server.c): a TCP port speaking the radio's own
     * CAT dialect, for Windows loggers that can only open a COM port. */
    bool cat_server_enable;
    int  cat_server_port;
    int  cat_server_mode;                    /* cat_server_mode enum */
    char cat_server_bind[64];
    /* How long a passthrough transaction waits for the rig to start
     * answering. A command that draws no reply (most "set" commands) costs
     * exactly this much, so it trades logger responsiveness against the risk
     * of missing a slow rig's answer. */
    int  cat_reply_timeout_ms;
    _Atomic bool enable_audio_bridge;
    _Atomic bool enable_shm_audio;   /* bridge codec audio to mercury via POSIX SHM */

    /* Half-duplex codec arbitration. Some rigs (e.g. FT-710) expose their CAT
     * serial and audio codec behind one shared full-speed USB hub; running
     * capture + playback isoc streams at once there overloads the hub and the
     * codec drops out (-ENODEV / USB reset). When set, only one direction holds
     * the codec at a time, switched by txrx_state (HF is half-duplex anyway).
     * The two _holds_codec atomics serialise the RX/TX handoff. */
    _Atomic bool audio_half_duplex;
    _Atomic bool media_capture_holds_codec;
    _Atomic bool media_playback_holds_codec;

    /* Pointer to the backend's CAT-serialisation mutex (the hamlib serial lock),
     * or NULL. The media threads take it around codec open/close/recover so a USB
     * altsetting reconfiguration never races a CAT transaction. On the FT-710 the
     * C-Media codec and the CP2105 CAT serial sit behind ONE full-speed USB hub;
     * a codec reconfig concurrent with serial I/O resets the device. Steady isoc
     * streaming + CAT coexists fine (mercury proves it) — only reconfiguration
     * must be serialised, so this lock is held only briefly, never while streaming. */
    pthread_mutex_t *cat_bus_lock;

    char websocket_url[WEBSOCKET_URL_MAX];   /* full ws:// or wss:// URL */

    char capture_device[AUDIO_DEVICE_NAME_MAX];
    char playback_device[AUDIO_DEVICE_NAME_MAX];
    /* snd-aloop modem bridge (loop_audio): the daemon mirrors codec audio to/from
     * these loopback devices at native rate so mercury (-x alsa) reads/writes the
     * other ends. loop_playback = RX to modem (e.g. hw:1,0); loop_capture = TX
     * from modem (e.g. hw:2,1). Empty -> disabled. */
    _Atomic bool enable_loop_audio;
    char loop_capture_device[AUDIO_DEVICE_NAME_MAX];
    char loop_playback_device[AUDIO_DEVICE_NAME_MAX];
    /* RTP modem link (rtp_audio, docs/RTP-AUDIO.md): the RX stream goes to
     * rtp_rx_group:5004 as ka9q-radio style RTP, the modem's TX stream (with
     * its in-stream PTT) comes from rtp_tx_group:5004, on rtp_iface with
     * rtp_ttl (ttl 0 = loopback only). */
    _Atomic bool enable_rtp_audio;
    char rtp_rx_group[64];
    char rtp_tx_group[64];
    char rtp_iface[32];
    int  rtp_ttl;
    /* Mercury linked in (modem/mercury_link.c): main:enable_mercury runs it
     * in-process on modem_audio, with main:mercury_config as its mercury.ini
     * and main:mercury_args as extra command-line options. */
    _Atomic bool enable_mercury;
#define MERCURY_ENABLE_DEFAULT false
/* The mercury.ini every HERMES Mercury reads, linked in or as its own
 * process (the installer's modem.service passes the same -C): named, so a
 * stray mercury.ini in a working directory cannot take its place. */
#define MERCURY_CONFIG_DEFAULT "/etc/mercury/mercury.ini"
/* No extra options: Mercury in radiod logs at main:log_level, which keeps
 * its timing lines by default (RADIOD_LOG_LEVEL_DEFAULT). */
#define MERCURY_ARGS_DEFAULT ""

    /* The ALE 2G receiver (modem/ale_link.c): ale:enable_ale listens on
     * modem_audio; ale:stock_receiver runs PC-ALE's per-word receiver,
     * ale:combine the combining one at each K listed (ALE_COMBINE_MAX). */
    bool    enable_ale;
    _Atomic uint64_t mercury_rtp_id; /* announced SSRC + 1, zero if unknown */
    _Atomic uint8_t owner;          /* RADIO_OWNER_* */
    /* A PTT off from someone else while ALE owns the radio: ALE stops
     * (radio_backend_set_ptt sets it, modem/ale_link.c clears it). */
    _Atomic bool    ale_stop_asked;
    /* Keying by anyone but ALE (radio_backend.c): whether the radio is keyed
     * for someone else now, and when that last changed (ms, monotonic).  A
     * data hand-off reads Mercury's session from it. */
    _Atomic bool    ptt_other_keyed;
    _Atomic int64_t ptt_other_ms;
    bool    ale_stock_receiver;
    uint8_t ale_combine[ALE_COMBINE_MAX];
    uint8_t ale_combine_count;
    /* The link layer (calls, scanning): ale:self_address, ale:channel_file
     * (PC-ALE's format), ale:lqa_file, ale:scan_dwell_ms, ale:auto_respond
     * (answer calls without ale.accept; off by default),
     * ale:accept_timeout_s, ale:auto_sounding (off by default), ale:start,
     * ale:handoff, ale:voice_mode, ale:answer, ale:data_start_timeout_s,
     * ale:data_idle_timeout_s, ale:voice_idle_timeout_s, ale:sounding (tis
     * or twas). */
    char     ale_self[16];
    char     ale_channel_file[ALE_PATH_MAX];
    char     ale_lqa_file[ALE_PATH_MAX];
    unsigned ale_lqa_max_age_h;
    unsigned ale_noise_max_age_min, ale_noise_margin_db;
    uint32_t ale_scan_dwell_ms;
    bool     ale_auto_respond;
    uint32_t ale_accept_timeout_s;
    bool     ale_auto_sounding;
    uint8_t  ale_start;
    uint8_t  ale_handoff;
    uint8_t  ale_voice_mode;
    char     ale_answer[ALE_ANSWER_LEN];
    uint32_t ale_data_start_timeout_s;
    uint32_t ale_data_idle_timeout_s;
    uint32_t ale_voice_idle_timeout_s;
    bool     ale_sounding_twas;  /* ale:sounding = twas: automatic soundings are TWAS */
    uint32_t ale_tx_tail_ms;
    /* 4G ALE: ale:generation, ale:wale_address_file, ale:wale_waveform,
     * ale:wale_response_ms, ale:wale_tune_ms (ALE_GENERATION_*, ALE_WALE_*) */
    uint8_t  ale_generation;
    char     ale_wale_address_file[ALE_PATH_MAX];
    uint8_t  ale_wale_waveform;
    uint32_t ale_wale_response_ms;
    uint32_t ale_wale_tune_ms;
    /* The /api/v2 REST API and the hermes.v1 websocket (api,
     * Go), on the websocket_url listener.  With sessions they answer any
     * authenticated client; without them loopback only. */
    bool api_v2_enable;
    /* Origins whose browser pages may call /api/v2 cross-origin (CORS,
     * Bearer tokens only): "*" (the default) for any, or scheme://host[:port]
     * entries, space or comma separated; empty: same-origin only. */
    char api_cors_origins[512];
    /* WebRTC audio (hermes.v1 rtc.offer): at most webrtc_max_sessions
     * sessions, media on UDP ports webrtc_udp_min..webrtc_udp_max, bound to
     * webrtc_bind_address ("" for any; the station's Wi-Fi address). */
    int webrtc_max_sessions;
    uint16_t webrtc_udp_min, webrtc_udp_max;
    char webrtc_bind_address[64];
    char mercury_config[256];
    char mercury_args[256];
    /* Mercury's listen mode (its -m, the MODE command): the BroadcastMode
     * name the API last set, user.ini's main:mercury_listen_mode, applied
     * once mercury is up; "" leaves mercury's own (-m in mercury_args). */
    char mercury_listen_mode[16];
    /* The broadcast plane (modem/bcast_link.h, bcast_spool.h):
     * main:broadcast_enable makes radiod Mercury's broadcast client, sending
     * from main:broadcast_tx_dir and receiving into main:broadcast_rx_dir.
     * With Mercury as its own process, on main:broadcast_host:broadcast_port
     * in Mercury's listen mode main:broadcast_mode; with main:enable_mercury,
     * by direct calls at Mercury's own listen mode. */
    bool broadcast_enable;
    char broadcast_host[64];
    int  broadcast_port;
    int  broadcast_mode;
    char broadcast_tx_dir[256];
    char broadcast_rx_dir[256];
    /* Position beacons (modem/beacon_tx.h): main:beacon_enable and
     * main:beacon_interval_s for the regular ones, the station's callsign,
     * its fixed position for when there is no GPS fix, and the beacon
     * interval while an emergency code is set. */
    bool   beacon_enable;
    int    beacon_interval_s;
    char   callsign[16];
    bool   has_station_position;
    double station_latitude, station_longitude;
    int    beacon_emergency_interval_s;
    /* The stations an SOS is also sent to over UUCP or NNCP, comma-separated
     * (main:sos_recipients; api/internal/gps). */
    char   sos_recipients[RADIO_SOS_RECIPIENTS_LEN];
    /* PSKReporter (dsp/pskreporter.h): main:pskreporter_enable reports the
     * stations decoded, from main:callsign at this station's position, to
     * main:pskreporter_server ("host[:port]"), naming
     * main:pskreporter_antenna if set. */
    bool pskreporter_enable;
    char pskreporter_server[128];
    char pskreporter_antenna[64];
    /* JS8 (dsp/js8_worker.h): which submodes MODE_JS8 decodes, a bit per
     * js8_submode, from main:js8_submodes ("normal,slow"). */
    unsigned js8_submodes;
    /* The store-and-forward layer (api/internal/transport): the transport
     * for a station both UUCP and NNCP reach (main:transport_prefer), and
     * uucico's options on a call over the radio (main:uucico_air_options,
     * e.g. "-Y"), left off for the systems of main:uucico_tcp_systems. */
    char transport_prefer[8];
    char uucico_air_options[64];
    char uucico_tcp_systems[256];
    /* The caller (api/internal/caller): radiod calls the stations it holds
     * traffic for, in the schedules' windows, over ALE when ALE owns the
     * radio (main:caller_enable; replaces the gateway's caller.sh). */
    bool     caller_enable;
    uint32_t caller_central_interval_s;  /* main:caller_central_interval_s: the TCP systems; 0 none */
    uint32_t caller_poll_s;              /* main:caller_poll_s: a station not called this long; 0 none */
    uint32_t caller_retries;             /* main:caller_retries */
    uint32_t caller_retry_interval_s;    /* main:caller_retry_interval_s */
    uint32_t caller_busy_hold_s;         /* main:caller_busy_hold_s: no call this soon after others; 0 none */
    /* Logging (common/radiod_log.c, mercury's hermes_log): main:log_level,
     * main:log_component_levels ("hamlib=debug, ws=warn"), main:log_file
     * ("" for none), main:log_jsonl for the file's format and main:log_utc
     * for UTC timestamps. */
    char log_level[16];
/* timing: info and above, and the timing lines under info, which radiod
 * itself does not write; Mercury in radiod does, its transfer summaries
 * ("[TMG] [arq-timing] disconnect reason=... tx_bytes=... rx_bytes=...")
 * that judge every on-air transfer. */
#define RADIOD_LOG_LEVEL_DEFAULT "timing"
    char log_component_levels[256];
    char log_file[256];
    bool log_jsonl;
    bool log_utc;
    /* Optional operator-side headset (hardware) audio path. When both
     * device names are non-empty, the daemon spawns capture+playback threads
     * that mirror the websocket browser audio path onto a local ALSA device. */
    char headset_capture_device[AUDIO_DEVICE_NAME_MAX];
    char headset_playback_device[AUDIO_DEVICE_NAME_MAX];
    _Atomic uint32_t headset_sample_rate;
    /* audio_sample_rate: rate the daemon audio rings carry (consumed by
     * recording, spectrum FFT and the websocket binary frames). */
    _Atomic uint32_t audio_sample_rate;
    /* rig_audio_rate: native rate of the rig-facing ALSA device. Set to 0
     * to mean "same as audio_sample_rate" (back-compat). When different, the
     * audio_bridge resamples between rig native and ring rate. */
    _Atomic uint32_t rig_audio_rate;
    /* capture_channel: which of a stereo rig codec's channels carries the
     * radio (CAPTURE_CHANNEL_*, mercury's names). STEREO opens the capture
     * mono and lets ALSA average the two, as before. */
    uint8_t capture_channel;
    _Atomic uint32_t audio_period_size;
    _Atomic uint32_t audio_queue_samples;

    /* ── digital-mode config ─────────────────────────────────────── */
    _Atomic uint16_t cw_wpm;
    _Atomic uint16_t cw_pitch;
    _Atomic uint16_t rtty_baud;
    _Atomic uint16_t rtty_mark;
    _Atomic uint16_t rtty_shift;

    /* D-STAR DV: FM deviation of the GMSK modulator in Hz (default 1200,
     * the MSK h=0.5 peak deviation for 4800 baud) and TX/RX drive gains.
     * The TX gain maps the modem baseband (±0.0257) onto the FM
     * modulator's deviation. dstar_rx_polarity flips the discriminator
     * sign for rigs that present it inverted (1 normal, -1 inverted). */
    _Atomic uint16_t dstar_deviation;
    float dstar_tx_gain;
    float dstar_rx_gain;
    float dstar_rx_polarity;
    char  dstar_mycall[16];
    char  dstar_urcall[16];
    /* Log D-STAR RX frames/sync to stderr (0 off, 1 on) for bench debugging. */
    _Atomic uint16_t dstar_verbose;
    /* Sample-clock correction for the D-STAR RX chain, in ppm.
     *
     * The rig's 4800 baud symbol clock and the sbitx codec's sampling clock
     * are independent crystals. On this hardware the codec runs ~+300 ppm
     * fast, which walks the symbol phase ~3 samples per 420 ms superframe —
     * and a symbol is only 5 samples at 24 kHz, so the sampling point drifts
     * through the eye in about a second. The modem slices at a fixed phase,
     * so that shows up as a few bit errors per frame: sync holds, the header
     * FEC survives, and the AMBE payload comes out as garble.
     *
     * Positive values speed the decimated stream up. Measure it by finding
     * the baud line in the discriminator stream (it should sit at exactly
     * 4800 Hz) and negating the offset. */
    _Atomic int32_t dstar_clock_ppm;
    _Atomic int32_t sbitx_modem_clock_ppm; /* positive for a fast codec */
    bool sbitx_clock_shared; /* fixed board calibration, set only at startup */
    /* main:dstar_clock_auto: measure dstar_clock_ppm from the overs heard
     * (dsp/sbitx_dsp.c). Persist only in separate mode. Zero locks the seed. */
    _Atomic uint16_t dstar_clock_auto;
    /* sBitx mic high-pass cutoff (Hz), 4th-order Butterworth, applied to the
     * mic before every TX voice path; takes DC and mains hum off. 0 = off. */
    _Atomic uint32_t mic_highpass_hz;
    _Atomic uint32_t tx_cessb_db;          /* controlled-envelope SSB compression, dB; 0 off, CESSB_DEFAULT_DB default */
    /* Audio gain applied to the DECODED D-STAR voice on its way to the
     * speaker and the websocket. Kept separate from dstar_rx_gain, which
     * scales the discriminator signal feeding the modem: one is a listening
     * level, the other is a demodulator input level, and they had been
     * sharing a single knob. */
    float dstar_af_gain;
    /* Run-time tunable: enable the specbleach denoise front-end on the
     * D-STAR TX mic path (1 on, 0 off). */
    _Atomic uint16_t dstar_denoise;
    /* A Hamlib rig's listening audio, on a profile with noise_reduction ON
     * (dsp/rx_denoise.h): how far the noise comes down (dB) and how hard
     * noise is told from signal (0-1). */
    float rx_nr_reduction_db;
    float rx_nr_strength;
    /* Opt-in D-STAR voice encryption (dsp/dstar_voice.h): 1 encrypts every
     * over this station sends, with the key from voice_key_file. Receiving
     * decrypts whenever a key is loaded, whatever this is set to. */
    _Atomic uint16_t dstar_encrypt;
    /* Opt-in RADE V2 voice encryption (dsp/rade_voice.h), the same way: 1
     * scrambles every over this station sends; receiving unscrambles
     * whenever a key is loaded. */
    _Atomic uint16_t rade_encrypt;
    /* Path of the 256-bit voice key (32 raw bytes or 64 hex digits). The key
     * itself is held in dsp/voice_crypto.c, never in this struct. */
    char voice_key_file[256];
    /* Run-time tunable: DV_CODEC_* that digital_voice selects. */
    _Atomic uint16_t digital_voice_codec;

    /* Outbound text queue for FT8/CW/RTTY (filled by digi_send) */
    digi_tx_queue digi_tx;

    /* TX drive gain applied to the digi-mode audio (CW/FT8/RTTY/RADAE)
     * before it reaches the rig. 1.0 = encoder native level; raise to push
     * more audio into the rig USB codec. Clipped at full scale on push. */
    float digi_tx_gain;

    char recording_dir[RECORDING_PATH_MAX];

    /* ── profile management ──────────────────────────────────────── */
    _Atomic uint32_t profile_active_idx;
    _Atomic int32_t  profile_timeout;        /* -1 = disabled */
    _Atomic uint32_t profile_default_idx;
    _Atomic uint32_t profiles_count;
    radio_profile    profiles[MAX_RADIO_PROFILES];

    /* ── configuration ───────────────────────────────────────────── */
    pthread_mutex_t cfg_mutex;
    dictionary     *cfg_radio;
    dictionary     *cfg_user;
    char            cfg_radio_path[CONFIG_PATH_MAX];
    char            cfg_user_path[CONFIG_PATH_MAX];
    _Atomic bool    cfg_radio_dirty;
    _Atomic bool    cfg_user_dirty;

    /* ── media: rings, recording, spectrum ───────────────────────── */
    _Atomic bool media_rings_ready;
    bool media_threads_started;
    _Atomic uint32_t tx_generation;  /* changes on every Hamlib TX -> RX edge */
    audio_ring_buffer rx_audio_ring;
    audio_ring_buffer tx_audio_ring;
    /* The over's speech comes from the browser that keyed it: the sBitx
     * then sends silence, not the station's microphone, while
     * tx_audio_ring is empty. Set at the key-up or with the first packet
     * (radio_backend.c), cleared at every unkey: the station's own PTT keys
     * the sBitx without radio_backend. */
    _Atomic bool tx_web_audio;
    /* RADAE bypass rings (digital voice). When `digital_voice` is active
     * on a backend that doesn't do its own SDR IF processing (hamlib),
     * the RADAE pump consumes tx_audio_ring (browser speech) and produces
     * the modem-real audio into tx_radae_ring, which the rig playback
     * pump then drains in place of tx_audio_ring. RX side is symmetric:
     * capture writes raw rig audio to rx_audio_ring; the RADAE pump
     * consumes that, decodes speech, and writes to rx_radae_ring for the
     * websocket to broadcast. */
    audio_ring_buffer rx_radae_ring;
    audio_ring_buffer tx_radae_ring;
    /* D-STAR bypass rings (same pattern as RADAE): the hamlib D-STAR
     * pump encodes tx_audio_ring speech into GMSK modem audio in
     * tx_dstar_ring (drained by playback in place of tx_audio_ring),
     * and decodes rig audio from rx_audio_ring into rx_dstar_ring for
     * the websocket to broadcast. */
    audio_ring_buffer rx_dstar_ring;
    audio_ring_buffer tx_dstar_ring;
    /* A private copy of the raw RX audio for the hamlib digital-mode pump
     * (FT8/CW/RTTY decoders, D-STAR and RADAE on hamlib). rx_audio_ring is
     * also drained by the websocket audio broadcast, every ~50 ms and with
     * or without clients, so the decoders got part of the audio and FT8
     * never decoded. Allocated by radio_media only (hamlib). */
    audio_ring_buffer rx_digi_ring;
    wav_recording     rx_recording;
    wav_recording     tx_recording;

    pthread_mutex_t spectrum_mutex;
    float           rx_spectrum[WATERFALL_BINS];
    float           tx_spectrum[WATERFALL_BINS];
    _Atomic uint32_t rx_spectrum_seq;
    _Atomic uint32_t tx_spectrum_seq;
    _Atomic bool     rx_spectrum_valid;
    _Atomic bool     tx_spectrum_valid;
    _Atomic uint32_t spectrum_sample_rate;

    /* Last D-STAR header decoded on receive, for display by the web panel and
     * any other client. Written by the DSP's header callback (once per over,
     * or once per superframe when it is reassembled from slow data), read by
     * build_status_json().
     *
     * Deliberately appended at the END of this struct: it lives in shared
     * memory, so a client built against an older layout keeps working as long
     * as nothing before it moves.
     *
     * No lock. Each field is written as a whole fixed-size callsign and the
     * reader only displays it, so the worst a concurrent read can show is one
     * field from the previous over next to one from the current. dstar_rx_heard
     * counts headers so a client can tell a fresh decode from a stale one. */
    char             dstar_rx_mycall[9];
    char             dstar_rx_urcall[9];
    char             dstar_rx_rpt1[9];
    char             dstar_rx_rpt2[9];
    char             dstar_rx_suffix[5];
    _Atomic uint32_t dstar_rx_heard;
    /* dstar_vc_status of the over being received: 0 clear, 1 decrypting,
     * 2 acquiring, 3 encrypted without a key, 4 key mismatch. */
    _Atomic uint16_t dstar_rx_crypto;
    /* rade_vc_status of the RADE V2 over being received, the same codes. */
    _Atomic uint16_t rade_rx_crypto;
    _Atomic int64_t rade_sync_ms;   /* last synced RX block, CLOCK_MONOTONIC */
    _Atomic float rade_snr_db;      /* 3 kHz estimate for that block */
    tx_meter_sample tx_meter; /* accessed only through tx_meter.c */
} radio;

void tx_meter_state(radio *r, bool tx, bool known);
void tx_meter_swr_failed(radio *r);
void tx_meter_unconfirmed(radio *r);
tx_meter_sample tx_meter_read(radio *r);
tx_meter_sample tx_meter_begin(radio *r);
void tx_meter_publish(radio *r, tx_meter_sample s);
/* A poll read all the power and SWR values this radio can give. */
void tx_meter_poll_ok(radio *r);

/* Raise a transmit alert; true when it was not up yet, so that the caller
 * logs it once per transmission. */
static inline bool tx_alert_raise(radio *r, uint32_t alert)
{
    if (atomic_fetch_or(&r->tx_alerts, alert) & alert)
        return false;
    r->send_ws_update = true;
    return true;
}
void tx_meter_reply(radio *r, uint8_t page, uint8_t *reply);

/* digi_tx_queue helpers (defined in cfg_utils.c or radio_websocket.c). */
void digi_tx_queue_init(digi_tx_queue *q);
void digi_tx_queue_destroy(digi_tx_queue *q);
bool digi_tx_queue_push(digi_tx_queue *q, const char *text);
bool digi_tx_queue_pop(digi_tx_queue *q, char *out, size_t out_len);
bool digi_tx_queue_pending(digi_tx_queue *q);   /* true if any text is queued */

/* ALE may lend Mercury the channel for a data session. The broadcast
 * plane uses the same modem, but is never part of that session. */
static inline bool radio_broadcast_allowed(const radio *r)
{
    return r->owner == RADIO_OWNER_NONE;
}

/* Whether a modem may transmit on the active profile. On the sBitx, only on
 * a data profile. A Hamlib rig's profile may have no operating_mode set,
 * which reads as voice, and a modem works on it: allowed there. */
static inline bool radio_modem_may_transmit(const radio *r)
{
    const uint32_t active = r->profile_active_idx;
    return r->backend_kind != RADIO_BACKEND_HFSIGNALS || active >= r->profiles_count
           || radio_profile_is_data(&r->profiles[active]);
}

/* The profile ALE's signals go out on: the active one, or on an sBitx's
 * voice profile the first data profile; RADIO_NO_PROFILE if it has none. */
static inline uint32_t radio_ale_profile(const radio *r)
{
    if (radio_modem_may_transmit(r))
        return r->profile_active_idx;
    for (uint32_t k = 0; k < r->profiles_count; k++)
        if (radio_profile_is_data(&r->profiles[k]))
            return k;
    return RADIO_NO_PROFILE;
}

#endif /* RADIO_H_ */
