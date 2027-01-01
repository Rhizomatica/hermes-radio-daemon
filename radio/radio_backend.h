/* hermes-radio-daemon - radio backend abstraction
 *
 * Copyright (C) 2024-2025 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef RADIO_BACKEND_H_
#define RADIO_BACKEND_H_

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "radio.h"
#include "radio_controls.h"

typedef struct {
    const char *cfg_radio_path;
    const char *cfg_user_path;
    /* CPU pinning: -1 = no pin, otherwise pin to that CPU. */
    int cpu_nr;
} radio_daemon_runtime;

typedef struct radio_backend_ops {
    const char *name;
    bool (*init)(radio *radio_h);
    void (*shutdown)(radio *radio_h);
    void *(*io_thread)(void *radio_h_v);
    void (*set_frequency)(radio *radio_h, uint32_t frequency, uint32_t profile);
    void (*set_mode)(radio *radio_h, uint16_t mode, uint32_t profile);
    /* Tune the active profile to frequency and mode without saving either
     * (ALE's channels): the profile shows them while ALE runs, and the
     * configuration keeps what the operator set. */
    bool (*retune)(radio *radio_h, uint32_t frequency, uint16_t mode);
    /* Make profile the active one, tuned to frequency and mode, and save
     * none of it (ALE, between its data profile and the voice one). NULL
     * where ALE never changes profile. */
    bool (*borrow_profile)(radio *radio_h, uint32_t profile, uint32_t frequency, uint16_t mode);
    void (*set_txrx_state)(radio *radio_h, bool txrx_state);
    void (*set_bfo)(radio *radio_h, uint32_t frequency);
    void (*set_reflected_threshold)(radio *radio_h, uint32_t ref_threshold);
    void (*set_speaker_volume)(radio *radio_h, uint32_t speaker_level, uint32_t profile);
    void (*set_serial)(radio *radio_h, uint32_t serial);
    void (*set_profile_timeout)(radio *radio_h, int32_t timeout);
    void (*set_power_level)(radio *radio_h, uint16_t power_level, uint32_t profile);
    /* The profile's RADEv2 flag, applied to the radio and not saved:
     * radio_backend_set_digital_voice saves it. */
    void (*set_digital_voice)(radio *radio_h, bool digital_voice, uint32_t profile);
    void (*set_step_size)(radio *radio_h, uint32_t step_size);
    void (*set_tone_generation)(radio *radio_h, bool tone_generation);
    void (*set_profile)(radio *radio_h, uint32_t profile);
    uint32_t (*get_fwd_power)(radio *radio_h);
    uint32_t (*get_ref_power)(radio *radio_h);
    uint32_t (*get_swr)(radio *radio_h);
    /* Reset the radio's own SWR protection, when it latches one (the
     * trx_v1's firmware); NULL when radiod's flag is all there is. */
    void (*reset_protection)(radio *radio_h);
    /* The last forward and reflected power readings, in watts x 10 like
     * get_fwd_power/get_ref_power, without reading the radio again: cheap
     * enough for the status broadcast, which runs several times a second. */
    uint32_t (*last_fwd_power)(radio *radio_h);
    uint32_t (*last_ref_power)(radio *radio_h);
    uint32_t (*last_swr)(radio *radio_h); /* SWR x 10, no device I/O */

    /* ── generic named controls ───────────────────────────────────────
     * Named with the Hamlib token names (see radio_controls.h). The
     * hamlib backend forwards straight to rig_get_level/rig_set_level &
     * friends; the hfsignals backend maps the subset its DSP really has.
     * All return RADIO_CTRL_*. */
    int (*get_level)(radio *radio_h, const char *name, double *out);
    int (*set_level)(radio *radio_h, const char *name, double value);
    int (*get_func)(radio *radio_h, const char *name, int *out);
    int (*set_func)(radio *radio_h, const char *name, int on);
    int (*get_parm)(radio *radio_h, const char *name, double *out);
    int (*set_parm)(radio *radio_h, const char *name, double value);
    size_t (*enumerate_controls)(radio *radio_h, radio_ctrl_info *out, size_t max);

    /* ── typed rig state (the things Hamlib does not model as levels) ── */
    int (*get_vfo)(radio *radio_h, char *out, size_t out_len);
    int (*set_vfo)(radio *radio_h, const char *vfo);
    int (*get_split)(radio *radio_h, int *on, char *tx_vfo, size_t tx_vfo_len);
    int (*set_split)(radio *radio_h, int on, const char *tx_vfo);
    int (*get_split_freq)(radio *radio_h, uint32_t *hz);
    int (*set_split_freq)(radio *radio_h, uint32_t hz);
    int (*get_split_mode)(radio *radio_h, char *mode, size_t mode_len, uint32_t *width);
    int (*set_split_mode)(radio *radio_h, const char *mode, uint32_t width);
    int (*get_rit)(radio *radio_h, int32_t *hz);
    int (*set_rit)(radio *radio_h, int32_t hz);
    int (*get_xit)(radio *radio_h, int32_t *hz);
    int (*set_xit)(radio *radio_h, int32_t hz);
    /* The rig's mode as the rig itself names it, so a data submode
     * (PKTUSB/PKTLSB/DIGU) round-trips instead of being flattened onto the
     * daemon's internal MODE_*. Width in Hz, 0 = rig default. */
    int (*get_mode_name)(radio *radio_h, char *out, size_t out_len, uint32_t *width);
    int (*set_mode_name)(radio *radio_h, const char *mode, uint32_t width);
    /* Receiver filter passband in Hz (0 = rig default / "normal"). */
    int (*get_width)(radio *radio_h, uint32_t *hz);
    int (*set_width)(radio *radio_h, uint32_t hz);
    int (*get_ant)(radio *radio_h, int *ant);
    int (*set_ant)(radio *radio_h, int ant);
    int (*get_mem)(radio *radio_h, int *ch);
    int (*set_mem)(radio *radio_h, int ch);
    int (*get_powerstat)(radio *radio_h, int *on);
    int (*set_powerstat)(radio *radio_h, int on);
    /* Hamlib VFO operation token: "TUNE", "CPY", "XCHG", "TOGGLE",
     * "BAND_UP", "BAND_DOWN", "UP", "DOWN", "FROM_VFO", "TO_VFO", ... */
    int (*vfo_op)(radio *radio_h, const char *op);
    /* Rig-side CW keyer (not the daemon's software CW). */
    int (*send_morse)(radio *radio_h, const char *text);
    int (*stop_morse)(radio *radio_h);
    /* Byte-transparent CAT access to the rig behind this backend, for the
     * native-CAT gateway (cat_server.c): the request frame goes out on the
     * rig's own serial port and whatever the rig answers comes back
     * verbatim. Only a backend with a real CAT rig implements this. */
    int (*cat_raw)(radio *radio_h, const uint8_t *req, size_t req_len,
                   uint8_t *reply, size_t reply_max, size_t *reply_len);
    /* The byte that ends one CAT frame in this rig's dialect (';' for
     * Yaesu/Kenwood/Elecraft, 0xFD for Icom CI-V), so the gateway knows
     * where a client's frame ends. 0 when the backend has no CAT rig. */
    uint8_t (*cat_terminator)(radio *radio_h);

    /* Release PTT with nothing else running: opens just the PTT path from
     * radio.ini, drives it to receive and closes it (radio_daemon
     * --ptt-off, run by systemd after the daemon stops or dies). */
    bool (*force_ptt_off)(radio *radio_h);
    /* rigctld \dump_state payload describing the REAL rig, so remote
     * clients (WSJT-X, fldigi, VARA, Winlink) see true capabilities. */
    int (*dump_state)(radio *radio_h, char *out, size_t out_len);
} radio_backend_ops;

typedef struct {
    radio_backend_kind kind;
    const radio_backend_ops *ops;
} radio_backend_selection;

bool radio_backend_detect(const char *cfg_radio_path, radio_backend_selection *selection);
void radio_backend_configure(radio *radio_h, const radio_backend_selection *selection);
int radio_backend_run(const radio_backend_selection *selection,
                      const radio_daemon_runtime *runtime);
int radio_backend_force_ptt_off(const radio_backend_selection *selection,
                                const char *cfg_radio_path);

bool radio_backend_init(radio *radio_h);
void radio_backend_shutdown(radio *radio_h);
void *radio_backend_io_thread(void *radio_h_v);

/* An operator's (or a client's) change: refused, false, while ALE owns the
 * radio (radio:owner); true when it was applied. */
bool radio_backend_set_frequency(radio *radio_h, uint32_t frequency, uint32_t profile);
bool radio_backend_set_mode(radio *radio_h, uint16_t mode, uint32_t profile);
/* ALE's own tuning (radio_backend_ops.retune): not saved, never refused.
 * False when the backend cannot. */
bool radio_backend_retune(radio *radio_h, uint32_t frequency, uint16_t mode);
/* ALE's own change of profile (radio_backend_ops.borrow_profile): the same. */
bool radio_backend_borrow_profile(radio *radio_h, uint32_t profile, uint32_t frequency, uint16_t mode);
/* Whether a client other than ALE may change frequency, mode, filter or
 * profile, and whether it may key (src, id). */
bool radio_backend_tuning_free(const radio *radio_h);
void radio_backend_set_txrx_state(radio *radio_h, bool txrx_state);

/* PTT ownership. Every key request names who made it; the daemon remembers
 * the last one, and when that client goes away without unkeying (a modem
 * killed mid-transmission, a dropped rigctld/CAT/websocket connection) its
 * transport calls radio_backend_release_ptt(), which unkeys only if that
 * client still owns PTT. radio_backend_set_txrx_state() is the daemon's own
 * request (SWR trip, digital-mode pump): PTT_SRC_INTERNAL. */
typedef enum {
    PTT_SRC_NONE = 0,
    PTT_SRC_INTERNAL,
    PTT_SRC_SHM,        /* hermes_shm controller, id = client pid       */
    PTT_SRC_RIGCTLD,    /* rigctld server, id = connection fd           */
    PTT_SRC_CAT,        /* CAT server (emulate), id = connection fd     */
    PTT_SRC_WEBSOCKET,  /* websocket, id = connection id (ws_conn_id)   */
    PTT_SRC_MODEM,      /* a modem (modem_audio): RTP SSRC, or < 0 linked in */
    PTT_SRC_TXCAL,      /* the TX power calibration (sbitx_txcal.h), id 0 */
} ptt_source;

/* ALE's PTT id with modem_audio (modem/ale_link.c), beside mercury's -1. */
#define ALE_LINK_PTT_ID (-2L)

/* Keying by someone other than ALE is refused while ALE owns the radio
 * (RADIO_OWNER_ALE_FULL; see radio_backend_ptt_free); unkeying never is, and
 * one from someone else then also asks ALE to stop (radio:ale_stop_asked),
 * unless it only ends that client's own over, begun before ALE took the
 * radio back, or comes from a modem. */
void radio_backend_set_ptt(radio *radio_h, bool txrx_state,
                           ptt_source src, long id);
bool radio_backend_claim_ale(radio *radio_h);
/* Close a voice handoff to new PTT holders only once the current over ends. */
bool radio_backend_reclaim_ale_voice(radio *radio_h);
/* ALE permits only the active handoff service and its own signalling. */
bool radio_backend_ptt_free(const radio *radio_h, ptt_source src, long id);
/* (src, id) finished its transmission: unkey if it still owns PTT. */
void radio_backend_end_ptt(radio *radio_h, ptt_source src, long id);
/* Unkey if (src, id) still owns PTT. Returns true when it did. */
bool radio_backend_release_ptt(radio *radio_h, ptt_source src, long id,
                               const char *why);
/* Key for (src, id) unless another client (or the daemon) holds PTT, in one
 * step under the PTT lock: 0, or -1 when someone else holds it. (src, id)
 * holding it already is 0. */
int radio_backend_claim_ptt(radio *radio_h, ptt_source src, long id);
/* Unkey because (src, id), which holds PTT, asked to: true when it did,
 * false (and nothing changes) when it does not hold it. */
bool radio_backend_unkey_ptt(radio *radio_h, ptt_source src, long id);
/* True while (src, id) holds PTT and the radio transmits. */
bool radio_backend_holds_ptt(radio *radio_h, ptt_source src, long id);
/* A websocket connection negotiated a WebRTC microphone (on), or no longer has
 * one. While it keys the sBitx, the station's microphone stays off the air. */
#define RADIO_WEB_MICS_MAX 16
void radio_backend_web_mic(long conn, bool on);
/* Recheck the connection and queue its PCM as one operation with respect to PTT. */
bool radio_backend_queue_web_audio(radio *r, long conn, const int16_t *samples, size_t n);
void radio_backend_set_bfo(radio *radio_h, uint32_t frequency);
void radio_backend_set_reflected_threshold(radio *radio_h, uint32_t ref_threshold);
/* The transmit timeout, seconds (0: none; else at least TX_TIMEOUT_MIN_S,
 * which the caller checks); saved to main:tx_timeout. */
void radio_backend_set_tx_timeout(radio *radio_h, uint32_t seconds);
/* The forward power above which the radio reports an alert, in watts (0:
 * none), saved to main:tx_power_alert. It never stops a transmission. */
void radio_backend_set_tx_power_alert(radio *radio_h, uint32_t watts);
/* Unkeys a transmission longer than tx_timeout_s (radio.h); one check at
 * now_ms (monotonic), run every TX_WATCHDOG_TICK_MS by
 * radio_backend_tx_watchdog_thread until shutdown_. */
void radio_backend_tx_watchdog(radio *radio_h, int64_t now_ms);
void *radio_backend_tx_watchdog_thread(void *radio_h_v);
void radio_backend_set_speaker_volume(radio *radio_h, uint32_t speaker_level, uint32_t profile);
void radio_backend_set_serial(radio *radio_h, uint32_t serial);
void radio_backend_set_profile_timeout(radio *radio_h, int32_t timeout);
void radio_backend_set_power_level(radio *radio_h, uint16_t power_level, uint32_t profile);
/* Digital voice ON/OFF, in the codec main:digital_voice_codec selects:
 * RADEv2 (the profile's digital_voice flag) or D-STAR (the profile in
 * MODE_DSTAR). Refused (false) while transmitting. Read it back with
 * radio_backend_get_digital_voice, never from the flag. */
bool radio_backend_set_digital_voice(radio *radio_h, bool digital_voice, uint32_t profile);
bool radio_backend_get_digital_voice(const radio *radio_h, uint32_t profile);
/* ALE's own switch of it, for its signals and its voice links: not saved, so
 * that the configuration keeps the operator's while ALE has the radio. ON is
 * RADEv2, which is what a link asks for: refused under D-STAR, where OFF
 * takes the profile out of MODE_DSTAR. Refused while transmitting. */
bool radio_backend_borrow_digital_voice(radio *radio_h, bool digital_voice, uint32_t profile);
/* Whether this backend can run the codec (DV_CODEC_*) as digital voice. */
bool radio_backend_dv_codec_supported(const radio *radio_h, uint16_t codec);
/* Switch codec; profiles with digital voice ON stay ON. False when the
 * backend can't run it, or while transmitting. */
bool radio_backend_set_digital_voice_codec(radio *radio_h, uint16_t codec);
void radio_backend_set_step_size(radio *radio_h, uint32_t step_size);
void radio_backend_set_tone_generation(radio *radio_h, bool tone_generation);
/* Refused (false) while ALE owns the radio, as set_frequency. */
bool radio_backend_set_profile(radio *radio_h, uint32_t profile);
uint32_t radio_backend_get_fwd_power(radio *radio_h);
uint32_t radio_backend_get_ref_power(radio *radio_h);
uint32_t radio_backend_get_swr(radio *radio_h);
/* Clear the SWR protection (swr_protection_enabled), and the radio's own
 * when it has one, so TX can key again. */
void radio_backend_reset_protection(radio *radio_h);
/* The last power readings in watts x 10, without radio I/O (see the ops). */
uint32_t radio_backend_last_fwd_power(radio *radio_h);
uint32_t radio_backend_last_ref_power(radio *radio_h);
uint32_t radio_backend_last_swr(radio *radio_h);

/* Generic named controls. See radio_controls.h for the vocabulary. */
int radio_backend_get_level(radio *radio_h, const char *name, double *out);
int radio_backend_set_level(radio *radio_h, const char *name, double value);
int radio_backend_get_func(radio *radio_h, const char *name, int *out);
int radio_backend_set_func(radio *radio_h, const char *name, int on);
int radio_backend_get_parm(radio *radio_h, const char *name, double *out);
int radio_backend_set_parm(radio *radio_h, const char *name, double value);
size_t radio_backend_enumerate_controls(radio *radio_h, radio_ctrl_info *out, size_t max);

int radio_backend_get_vfo(radio *radio_h, char *out, size_t out_len);
int radio_backend_set_vfo(radio *radio_h, const char *vfo);
int radio_backend_get_split(radio *radio_h, int *on, char *tx_vfo, size_t tx_vfo_len);
int radio_backend_set_split(radio *radio_h, int on, const char *tx_vfo);
int radio_backend_get_split_freq(radio *radio_h, uint32_t *hz);
int radio_backend_set_split_freq(radio *radio_h, uint32_t hz);
int radio_backend_get_split_mode(radio *radio_h, char *mode, size_t mode_len, uint32_t *width);
int radio_backend_set_split_mode(radio *radio_h, const char *mode, uint32_t width);
int radio_backend_get_rit(radio *radio_h, int32_t *hz);
int radio_backend_set_rit(radio *radio_h, int32_t hz);
int radio_backend_get_xit(radio *radio_h, int32_t *hz);
int radio_backend_set_xit(radio *radio_h, int32_t hz);
int radio_backend_get_mode_name(radio *radio_h, char *out, size_t out_len, uint32_t *width);
int radio_backend_set_mode_name(radio *radio_h, const char *mode, uint32_t width);  /* EBUSY while ALE owns the radio */
int radio_backend_get_width(radio *radio_h, uint32_t *hz);
int radio_backend_set_width(radio *radio_h, uint32_t hz);  /* EBUSY while ALE owns the radio */
int radio_backend_get_ant(radio *radio_h, int *ant);
int radio_backend_set_ant(radio *radio_h, int ant);
int radio_backend_get_mem(radio *radio_h, int *ch);
int radio_backend_set_mem(radio *radio_h, int ch);
int radio_backend_get_powerstat(radio *radio_h, int *on);
int radio_backend_set_powerstat(radio *radio_h, int on);
int radio_backend_vfo_op(radio *radio_h, const char *op);
int radio_backend_send_morse(radio *radio_h, const char *text);
int radio_backend_stop_morse(radio *radio_h);
int radio_backend_dump_state(radio *radio_h, char *out, size_t out_len);
int radio_backend_cat_raw(radio *radio_h, const uint8_t *req, size_t req_len,
                          uint8_t *reply, size_t reply_max, size_t *reply_len);
uint8_t radio_backend_cat_terminator(radio *radio_h);
void radio_backend_reset_timeout_timer(void);

#endif /* RADIO_BACKEND_H_ */
