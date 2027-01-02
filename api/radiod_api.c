/* radiod_api - what the Go API layer may read and change in radiod.
 * See radiod_api.h.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "radiod_api.h"
#include "radiod_api_attach.h"
#include "radio.h"

_Static_assert(RADIOD_API_TX_TIMEOUT_MIN_S == TX_TIMEOUT_MIN_S,
               "the C API's transmit timeout minimum is radio.h's");
_Static_assert(RADIOD_API_TX_POWER_ALERT_MAX_W == TX_ALERT_POWER_MAX_W,
               "radiod_api.h and radio.h disagree on the highest power alert");
#include "sbitx/sbitx_txcal.h"
#include "radio_backend.h"
#include "radio_controls.h"
#include "dsp/sbitx_ft8.h"
#include "dsp/js8_station.h"
#include "radio_media.h"
#include "radio_pipeline.h"
#include "radio_websocket.h"
#include "cfg_utils.h"
#include "radiod_log.h"

#define LOG_C "api"
#include "dsp/band_clock.h"
#include "dsp/digi_log.h"
#include "gps/gps.h"
#include "gps/gps_track.h"
#include "websocket/ws_server.h"
#include "webrtc/radio_webrtc.h"
#include "beacon.h"
#include "beacon_tx.h"
#ifdef HAVE_ALE
#include "ale_link.h"
#endif
#ifdef HAVE_MERCURY
#include "mercury_link.h"
#include "mercury_host.h"
#include "bcast_link.h"
#include "bcast_plane.h"
#include "bcast_spool.h"
#endif

#ifndef RADIOD_GIT_HASH
#define RADIOD_GIT_HASH "unknown"
#endif

/* The hermes.v1 connections' class on the daemon's websocket server. */
#define V2_CLASS 1

#define API_MS_PER_S 1000.0   /* seconds (gps_clock, band_clock) to the API's milliseconds */

static radio          *s_radio;
static pthread_mutex_t s_ws_lock = PTHREAD_MUTEX_INITIALIZER;
static ws_server_t    *s_ws;

void radiod_api_attach(void *radio_h)
{
    s_radio = (radio *) radio_h;
}

void radiod_api_attach_ws(void *server)
{
    pthread_mutex_lock(&s_ws_lock);
    s_ws = (ws_server_t *) server;
    pthread_mutex_unlock(&s_ws_lock);
}

const char *radiod_api_version(void)
{
    return RADIOD_GIT_HASH;
}

int radiod_api_digi_send(const char *text)
{
    if (!s_radio || !text)
        return RADIOD_API_ENOTSUP;
    uint16_t mode = s_radio->profiles[s_radio->profile_active_idx].mode;
    if (mode != MODE_FT8 && mode != MODE_JS8 && mode != MODE_CW && mode != MODE_RTTY)
        return RADIOD_API_ENOTSUP;
    if (strlen(text) >= DIGI_TX_MSG_MAX)
        return RADIOD_API_EINVAL;
    if (mode == MODE_FT8 && !sbitx_ft8_can_encode(text))
        return RADIOD_API_EINVAL;
    if (mode == MODE_JS8 && !js8_can_send(s_radio, text))
        return RADIOD_API_EINVAL;   /* no main:callsign, or text that does not pack */
    return digi_tx_queue_push(&s_radio->digi_tx, text) ? RADIOD_API_OK : RADIOD_API_EBUSY;
}

int radiod_api_spectrum_subscribe(long conn_id, int spectrum, bool on)
{
    char status[2];
    int ws;

    if (!s_radio)
        return RADIOD_API_ENOTSUP;
    switch (spectrum)
    {
    case RADIOD_API_SPECTRUM_RX:
    case RADIOD_API_SPECTRUM_TX:
        if (on && !radio_pipeline_supports_spectrum(s_radio, spectrum == RADIOD_API_SPECTRUM_TX))
            return RADIOD_API_ENOTSUP;
        ws = spectrum == RADIOD_API_SPECTRUM_TX ? RADIO_WS_SPECTRUM_TX : RADIO_WS_SPECTRUM_RX;
        break;
    case RADIOD_API_SPECTRUM_MODEM:
        /* Running: mercury has sent a status (truncated here, only asked). */
        if (on && !radiod_api_modem_status(status, sizeof(status)))
            return RADIOD_API_ENOTSUP;
        ws = RADIO_WS_SPECTRUM_MODEM;
        break;
    default:
        return RADIOD_API_EINVAL;
    }
    return radio_websocket_spectrum_subscribe(conn_id, ws, on) == 0 ? RADIOD_API_OK : RADIOD_API_EBUSY;
}

int radiod_api_recording(bool start, const char *stream, bool *rx, bool *tx)
{
    int rc = RADIOD_API_OK;
    if (!s_radio || !stream)
        return RADIOD_API_ENOTSUP;
    if (strcmp(stream, "rx") && strcmp(stream, "tx") && strcmp(stream, "both"))
        return RADIOD_API_EINVAL;
    if (start)
    {
        if (!radio_media_start_recording(s_radio, stream))
            rc = RADIOD_API_EIO;
    }
    else
        radio_media_stop_recording(s_radio, stream);
    if (rx)
        *rx = s_radio->rx_recording.active;
    if (tx)
        *tx = s_radio->tx_recording.active;
    return rc;
}

const char *radiod_api_cors_origins(void)
{
    return s_radio ? s_radio->api_cors_origins : "";
}


/* ── radio ── */

static const char *mode_name(uint16_t m)
{
    switch (m)
    {
    case MODE_LSB:   return "LSB";
    case MODE_USB:   return "USB";
    case MODE_CW:    return "CW";
    case MODE_FM:    return "FM";
    case MODE_AM:    return "AM";
    case MODE_DRM:   return "DRM";
    case MODE_FT8:   return "FT8";
    case MODE_JS8:   return "JS8";
    case MODE_RTTY:  return "RTTY";
    case MODE_DSTAR: return "DSTAR";
    default:         return "USB";
    }
}

static bool mode_value(const char *name, uint16_t *out)
{
    static const struct { const char *n; uint16_t m; } modes[] = {
        { "LSB", MODE_LSB }, { "USB", MODE_USB }, { "CW", MODE_CW }, { "FM", MODE_FM },
        { "AM", MODE_AM }, { "DRM", MODE_DRM }, { "FT8", MODE_FT8 }, { "JS8", MODE_JS8 }, { "RTTY", MODE_RTTY },
        { "DSTAR", MODE_DSTAR },
    };
    for (size_t i = 0; name && i < sizeof(modes) / sizeof(modes[0]); i++)
        if (!strcasecmp(name, modes[i].n))
        {
            *out = modes[i].m;
            return true;
        }
    return false;
}

static bool valid_profile(uint32_t p)
{
    return s_radio && p < s_radio->profiles_count;
}

void radiod_api_state_get(radiod_api_state *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_radio)
        return;
    radio *r = s_radio;
    uint32_t a = r->profile_active_idx;
    if (a >= r->profiles_count)
        a = 0;
    out->active_profile = a;
    /* No CAT/bridge reads here. All meter fields and TX state come
     * from one publication, even across physical PTT edges. */
    tx_meter_sample m = tx_meter_read(r);
    tx_meter_status v = tx_meter_evaluate(&m, tx_meter_now_us());
    out->tx = v.tx;
    out->tx_valid = v.known;
    out->tx_epoch = m.epoch;
    out->meter_seq = m.seq;
    out->meter_timed = v.timed;
    out->meter_age_ms = v.age_ms;
    out->meter_fresh = v.fresh;
    out->fwd_valid = v.fwd;
    out->swr_valid = v.swr;
    out->fwd_x10 = v.fwd ? m.fwd_x10 : 0;
    out->swr_x10 = v.swr ? m.swr_x10 : 0;
    out->bridge_valid = v.bridge;
    out->fwd_raw = v.bridge ? m.fwd_raw : 0;
    out->ref_raw = v.bridge ? m.ref_raw : 0;
    out->compensation = v.bridge ? m.compensation : 0;
    out->fwd_mw = tx_meter_bridge_mw(out->fwd_raw, out->compensation);
    out->ref_mw = tx_meter_bridge_mw(out->ref_raw, out->compensation);
    out->ref_x10 = v.fwd && v.swr ? m.ref_x10 : 0;
    out->frequency_hz = r->profiles[a].freq;
    snprintf(out->mode, sizeof(out->mode), "%s", mode_name(r->profiles[a].mode));
    out->power = r->profiles[a].power_level_percentage;
    int32_t s = r->s_meter_db;
    out->s_meter_valid = s > -200;
    out->s_meter_db = s;
    out->protection = r->swr_protection_enabled;
    out->tx_timed_out = r->tx_timed_out;
    uint32_t alerts = r->tx_alerts;
    out->power_alert = alerts & TX_ALERT_POWER;
    out->meter_alert = alerts & TX_ALERT_METER;
    out->digital_voice = radio_backend_get_digital_voice(r, a);
    out->noise_reduction = r->profiles[a].noise_reduction == NOISE_REDUCTION_ON;
    snprintf(out->backend, sizeof(out->backend), "%s",
             r->backend_kind == RADIO_BACKEND_HFSIGNALS ? "sbitx" : "hamlib");
    double clock_s;
    int decodes;
    if (band_clock_get(&clock_s, &decodes)) {
        out->clock_offset_valid = true;
        out->clock_offset_ms = (int32_t) lround(clock_s * API_MS_PER_S / RADIOD_API_CLOCK_STEP_MS)
                               * RADIOD_API_CLOCK_STEP_MS;
    }
    if (r->backend_kind == RADIO_BACKEND_HFSIGNALS) {
        out->tx_report_valid = true;
        out->tx_peak = r->tx_peak_fs;
        out->tx_clipped = r->tx_clipped;
        out->tx_cal_valid = true;
        snprintf(out->tx_cal, sizeof(out->tx_cal), "%s", tx_cal_state_name(r->tx_cal_status));
        out->tx_cal_steps = r->tx_cal_steps;
        if (r->tx_cal_status == TX_CAL_FAILED)
            snprintf(out->tx_cal_message, sizeof(out->tx_cal_message), "%s", r->tx_cal_message);
    }
}

uint32_t radiod_api_profile_count(void)
{
    return s_radio ? s_radio->profiles_count : 0;
}

int radiod_api_profile_get(uint32_t p, radiod_api_profile *out)
{
    memset(out, 0, sizeof(*out));
    if (!valid_profile(p))
        return RADIOD_API_ENOENT;
    radio *r = s_radio;
    out->profile = p;
    out->frequency_hz = r->profiles[p].freq;
    snprintf(out->mode, sizeof(out->mode), "%s", mode_name(r->profiles[p].mode));
    out->power = r->profiles[p].power_level_percentage;
    out->volume = (int) r->profiles[p].speaker_level;
    out->filter_width_hz = r->profiles[p].filter_width;
    out->digital_voice = radio_backend_get_digital_voice(r, p);
    out->noise_reduction = r->profiles[p].noise_reduction == NOISE_REDUCTION_ON;
    return RADIOD_API_OK;
}

int radiod_api_select_profile(uint32_t p)
{
    if (!valid_profile(p))
        return RADIOD_API_ENOENT;
    if (s_radio->txrx_state == IN_TX)
        return RADIOD_API_EBUSY;
    return radio_backend_set_profile(s_radio, p) ? RADIOD_API_OK : RADIOD_API_EBUSY;
}

int radiod_api_set_frequency(uint32_t p, uint32_t hz)
{
    if (!valid_profile(p))
        return RADIOD_API_ENOENT;
    return radio_backend_set_frequency(s_radio, hz, p) ? RADIOD_API_OK : RADIOD_API_EBUSY;
}

int radiod_api_set_mode(uint32_t p, const char *mode)
{
    uint16_t m;
    if (!valid_profile(p))
        return RADIOD_API_ENOENT;
    if (!mode_value(mode, &m))
        return RADIOD_API_EINVAL;
    return radio_backend_set_mode(s_radio, m, p) ? RADIOD_API_OK : RADIOD_API_EBUSY;
}

int radiod_api_set_power(uint32_t p, int percent)
{
    if (!valid_profile(p))
        return RADIOD_API_ENOENT;
    if (percent < 0 || percent > 100)
        return RADIOD_API_EINVAL;
    radio_backend_set_power_level(s_radio, (uint16_t) percent, p);
    return RADIOD_API_OK;
}

int radiod_api_set_volume(uint32_t p, int percent)
{
    if (!valid_profile(p))
        return RADIOD_API_ENOENT;
    if (percent < 0 || percent > 100)
        return RADIOD_API_EINVAL;
    radio_backend_set_speaker_volume(s_radio, (uint32_t) percent, p);
    return RADIOD_API_OK;
}

/* The rig's filter follows only the active profile; another profile keeps
 * the width for when it is selected. */
int radiod_api_set_filter_width(uint32_t p, uint32_t hz)
{
    if (!valid_profile(p))
        return RADIOD_API_ENOENT;
    if (p == s_radio->profile_active_idx)
    {
        int rc = radio_backend_set_width(s_radio, hz);
        if (rc != 0)
            return RADIOD_API_ENOTSUP;
    }
    s_radio->profiles[p].filter_width = hz;
    cfg_save_profile_u32(s_radio, p, "filter_width", hz);
    return RADIOD_API_OK;
}

int radiod_api_set_digital_voice(uint32_t p, bool on)
{
    if (!valid_profile(p))
        return RADIOD_API_ENOENT;
    return radio_backend_set_digital_voice(s_radio, on, p) ? RADIOD_API_OK : RADIOD_API_EBUSY;
}

/* Every backend reads the profile's setting as it goes (rx_denoise.h). */
int radiod_api_set_noise_reduction(uint32_t p, bool on)
{
    if (!valid_profile(p))
        return RADIOD_API_ENOENT;
    char key[48];
    snprintf(key, sizeof key, "profile%u:noise_reduction", p);
    s_radio->profiles[p].noise_reduction = on ? NOISE_REDUCTION_ON : NOISE_REDUCTION_OFF;
    if (cfg_set(s_radio, s_radio->cfg_user, key, on ? "ON" : "OFF") != 0)
        HLOGE(LOG_C, "noise_reduction: cannot save it to the configuration");
    s_radio->cfg_user_dirty = true;
    return RADIOD_API_OK;
}

void radiod_api_settings_get(radiod_api_settings *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_radio)
        return;
    radio *r = s_radio;
    out->default_profile = r->profile_default_idx;
    out->default_profile_fallback_s = r->profile_timeout;
    out->step_hz = r->step_size;
    out->swr_limit_x10 = r->reflected_threshold;
    out->has_bfo = r->backend_kind == RADIO_BACKEND_HFSIGNALS;
    out->bfo_hz = out->has_bfo ? r->bfo_frequency : 0;
    out->tx_timeout_s = r->tx_timeout_s;
    out->tx_power_alert_w = r->tx_power_alert_w;
}

int radiod_api_set_default_profile(uint32_t p)
{
    if (!valid_profile(p))
        return RADIOD_API_ENOENT;
    if (s_radio->profile_default_idx == p)
        return RADIOD_API_OK;
    s_radio->profile_default_idx = p;
    char val[16];
    snprintf(val, sizeof(val), "%u", p);
    cfg_set(s_radio, s_radio->cfg_user, "main:default_profile", val);
    s_radio->cfg_user_dirty = true;
    return RADIOD_API_OK;
}

int radiod_api_set_step(uint32_t hz)
{
    if (!s_radio)
        return RADIOD_API_ENOENT;
    if (hz < 1)
        return RADIOD_API_EINVAL;
    radio_backend_set_step_size(s_radio, hz);
    return RADIOD_API_OK;
}

int radiod_api_set_default_profile_fallback(int32_t seconds)
{
    if (!s_radio)
        return RADIOD_API_ENOENT;
    if (seconds < 1 && seconds != -1)
        return RADIOD_API_EINVAL;
    radio_backend_set_profile_timeout(s_radio, seconds);
    return RADIOD_API_OK;
}

int radiod_api_set_swr_limit(uint32_t swr_x10)
{
    if (!s_radio)
        return RADIOD_API_ENOENT;
    if (swr_x10 < 10)
        return RADIOD_API_EINVAL;
    radio_backend_set_reflected_threshold(s_radio, swr_x10);
    return RADIOD_API_OK;
}

int radiod_api_set_tx_timeout(uint32_t seconds)
{
    if (!s_radio)
        return RADIOD_API_ENOENT;
    if (seconds != 0 && seconds < RADIOD_API_TX_TIMEOUT_MIN_S)
        return RADIOD_API_EINVAL;
    radio_backend_set_tx_timeout(s_radio, seconds);
    return RADIOD_API_OK;
}

int radiod_api_set_tx_power_alert(uint32_t watts)
{
    if (!s_radio)
        return RADIOD_API_ENOENT;
    if (watts > RADIOD_API_TX_POWER_ALERT_MAX_W)
        return RADIOD_API_EINVAL;
    radio_backend_set_tx_power_alert(s_radio, watts);
    return RADIOD_API_OK;
}

int radiod_api_set_bfo(uint32_t hz)
{
    if (!s_radio)
        return RADIOD_API_ENOENT;
    if (s_radio->backend_kind != RADIO_BACKEND_HFSIGNALS)
        return RADIOD_API_ENOTSUP;
    radio_backend_set_bfo(s_radio, hz);
    return RADIOD_API_OK;
}

/* A disconnect only releases this holder. Explicit PTT off also stops ALE
 * and calibration, even for an operator who did not key the radio. */
void radiod_api_release_ptt(long conn_id)
{
    if (s_radio)
        /* hermes.v1 PTT ends with the socket, including in AM and DRM.
         * Never stop an unrelated broadcast or a subsequent owner. */
        radio_backend_end_ptt(s_radio, PTT_SRC_WEBSOCKET, conn_id);
}

int radiod_api_ptt(long conn_id, bool on)
{
    if (!s_radio)
        return RADIOD_API_ENOTSUP;
    if (!on) {
        /* PTT off stops a TX calibration too, which holds PTT itself */
        if (s_radio->tx_cal_status == TX_CAL_RUNNING) {
            radiod_api_tx_calibrate(false);
            return RADIOD_API_OK;
        }
        /* and stops ALE, which holds PTT itself (the unconditional kill) */
        if (s_radio->owner == RADIO_OWNER_ALE_FULL) {
            atomic_store(&s_radio->ale_stop_asked, true);
            return RADIOD_API_OK;
        }
        return radio_backend_unkey_ptt(s_radio, PTT_SRC_WEBSOCKET, conn_id) ?
               RADIOD_API_OK : RADIOD_API_ENOPTT;
    }
    if (s_radio->swr_protection_enabled)
        return RADIOD_API_EPROTECT;
    return radio_backend_claim_ptt(s_radio, PTT_SRC_WEBSOCKET, conn_id) == 0 ?
           RADIOD_API_OK : RADIOD_API_EBUSY;
}

void radiod_api_reset_protection(void)
{
    if (s_radio)
        radio_backend_reset_protection(s_radio);
}

int radiod_api_tx_calibrate(bool start)
{
    if (!start) {
        /* only a calibration running or about to start: a stale stop would
         * cancel the next one */
        if (s_radio && (s_radio->tx_cal_status == TX_CAL_RUNNING || s_radio->tx_cal_request))
            s_radio->tx_cal_cancel = true;
        return RADIOD_API_OK;
    }
    if (!s_radio || s_radio->backend_kind != RADIO_BACKEND_HFSIGNALS)
        return RADIOD_API_ENOTSUP;
    if (s_radio->swr_protection_enabled)
        return RADIOD_API_EPROTECT;
    if (s_radio->owner != RADIO_OWNER_NONE || s_radio->tx_cal_status == TX_CAL_RUNNING ||
        s_radio->txrx_state == IN_TX)
        return RADIOD_API_EBUSY;
    s_radio->tx_cal_request = true;
    return RADIOD_API_OK;
}

/* ── browser audio ── */

int radiod_api_rtc_offer(long conn_id, const char *sdp, bool rx, bool tx,
                         char *answer, size_t answer_len)
{
    if (!s_radio)
        return RADIOD_API_ENOTSUP;
    return radio_webrtc_offer(conn_id, sdp, rx, tx, answer, answer_len);
}

void radiod_api_rtc_close(long conn_id)
{
    radio_webrtc_close(conn_id);
}

/* ── rig controls ── */

static int ctrl_rc(int rc)
{
    switch (rc)
    {
    case RADIO_CTRL_OK:      return RADIOD_API_OK;
    case RADIO_CTRL_EINVAL:  return RADIOD_API_EINVAL;
    case RADIO_CTRL_EIO:     return RADIOD_API_EIO;
    default:                 return RADIOD_API_ENOTSUP;
    }
}

int radiod_api_controls(radiod_api_control *out, int max)
{
    static radio_ctrl_info all[RADIO_CTRL_MAX];
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    int n = 0;

    if (!s_radio || max <= 0)
        return 0;
    pthread_mutex_lock(&lock);            /* all[] is too big for a stack */
    size_t got = radio_controls_enumerate(s_radio, all, RADIO_CTRL_MAX);
    for (size_t i = 0; i < got && n < max; i++, n++)
    {
        radiod_api_control *c = &out[n];
        memset(c, 0, sizeof(*c));
        memcpy(c->name, all[i].name, sizeof(c->name) - 1);   /* both RADIO_CTRL_NAME_MAX */
        c->kind = all[i].kind == RADIO_CTRL_FUNC ? RADIOD_API_CTRL_FUNC
                : all[i].kind == RADIO_CTRL_PARM ? RADIOD_API_CTRL_PARM : RADIOD_API_CTRL_LEVEL;
        c->is_float = all[i].is_float;
        c->can_get = all[i].can_get;
        c->can_set = all[i].can_set;
        c->min = all[i].min;
        c->max = all[i].max;
        c->step = all[i].step;
    }
    pthread_mutex_unlock(&lock);
    return n;
}

int radiod_api_control_get(const char *name, int *kind, double *value)
{
    radio_ctrl_info info;
    int rc;

    if (!s_radio || !name || !radio_controls_find(s_radio, name, &info) || !info.can_get)
        return RADIOD_API_ENOTSUP;
    if (info.kind == RADIO_CTRL_FUNC)
    {
        int on = 0;
        rc = radio_backend_get_func(s_radio, name, &on);
        *value = on ? 1.0 : 0.0;
        *kind = RADIOD_API_CTRL_FUNC;
    }
    else if (info.kind == RADIO_CTRL_PARM)
    {
        rc = radio_backend_get_parm(s_radio, name, value);
        *kind = RADIOD_API_CTRL_PARM;
    }
    else
    {
        rc = radio_backend_get_level(s_radio, name, value);
        *kind = RADIOD_API_CTRL_LEVEL;
    }
    if (rc == RADIO_CTRL_OK && !radio_controls_value_ok(*value))
        return RADIOD_API_EIO;               /* a garbled reply: not a number */
    return ctrl_rc(rc);
}

int radiod_api_control_set(const char *name, double value)
{
    radio_ctrl_info info;

    if (!s_radio || !name || !radio_controls_find(s_radio, name, &info) || !info.can_set)
        return RADIOD_API_ENOTSUP;
    if (info.kind == RADIO_CTRL_FUNC)
        return ctrl_rc(radio_backend_set_func(s_radio, name, value != 0.0));
    if (info.max > info.min && (value < info.min || value > info.max))
        return RADIOD_API_EINVAL;
    if (info.kind == RADIO_CTRL_PARM)
        return ctrl_rc(radio_backend_set_parm(s_radio, name, value));
    return ctrl_rc(radio_backend_set_level(s_radio, name, value));
}

/* ── digital modes ── */

void radiod_api_digi_settings_get(radiod_api_digi_settings *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_radio)
        return;
    radio *r = s_radio;
    out->cw_wpm = r->cw_wpm;
    out->cw_pitch_hz = r->cw_pitch;
    out->rtty_baud = r->rtty_baud;
    out->rtty_shift_hz = r->rtty_shift;
    out->rtty_mark_hz = r->rtty_mark;
    snprintf(out->dstar_mycall, sizeof(out->dstar_mycall), "%s", r->dstar_mycall);
    for (size_t n = strlen(out->dstar_mycall); n > 0 && out->dstar_mycall[n - 1] == ' '; n--)
        out->dstar_mycall[n - 1] = '\0';           /* the header pads to 8 */
    out->dstar_encrypt = r->dstar_encrypt != 0;
    out->dstar_denoise = r->dstar_denoise != 0;
    out->dstar_verbose = r->dstar_verbose != 0;
    out->rade_encrypt = r->rade_encrypt != 0;
    snprintf(out->voice_codec, sizeof(out->voice_codec), "%s",
             cfg_dv_codec_name(r->digital_voice_codec));
}

/* As radiod's digi_config command: the ranges cfg_utils enforces on the
 * config file too. */
int radiod_api_digi_set(const char *key, long v)
{
    if (!s_radio || !key)
        return RADIOD_API_ENOENT;
    return cfg_digi_param_set(s_radio, key, v) ? RADIOD_API_OK : RADIOD_API_EINVAL;
}

int radiod_api_set_voice_codec(const char *name)
{
    uint16_t codec;
    if (!s_radio)
        return RADIOD_API_ENOENT;
    if (!name || !cfg_dv_codec_from_name(name, &codec))
        return RADIOD_API_EINVAL;
    if (!radio_backend_dv_codec_supported(s_radio, codec))
        return RADIOD_API_ENOTSUP;
    return radio_backend_set_digital_voice_codec(s_radio, codec) ? RADIOD_API_OK : RADIOD_API_EBUSY;
}

int radiod_api_digi_log(uint64_t after, int max, char *out, size_t out_len)
{
    if (!out || !out_len || max <= 0)
        return 0;
    out[0] = '\0';
    char (*lines)[DIGI_LOG_LINE_MAX] = malloc((size_t) max * DIGI_LOG_LINE_MAX);
    uint64_t *ids = malloc((size_t) max * sizeof(*ids));
    if (!lines || !ids)
    {
        free(lines);
        free(ids);
        return 0;
    }
    int n = digi_log_since(after, lines, ids, max), copied = 0;
    size_t o = 0;
    for (int i = 0; i < n; i++)
    {
        size_t l = strlen(lines[i]);
        if (o + l + 2 > out_len)
            break;
        memcpy(out + o, lines[i], l);
        o += l;
        out[o++] = '\n';
        copied++;
    }
    out[o] = '\0';
    free(lines);
    free(ids);
    return copied;
}

bool radiod_api_digi_log_files(char *out, size_t out_len)
{
    if (!out || !out_len)
        return false;
    return digi_log_files(out, out_len);
}

_Static_assert(sizeof(radiod_api_gps_point) == sizeof(gps_track_point) &&
               offsetof(radiod_api_gps_point, at_ms) == offsetof(gps_track_point, at_ms) &&
               offsetof(radiod_api_gps_point, lat_e7) == offsetof(gps_track_point, lat_e7) &&
               offsetof(radiod_api_gps_point, lon_e7) == offsetof(gps_track_point, lon_e7) &&
               offsetof(radiod_api_gps_point, alt_dm) == offsetof(gps_track_point, alt_dm) &&
               offsetof(radiod_api_gps_point, accuracy_dm) == offsetof(gps_track_point, accuracy_dm) &&
               offsetof(radiod_api_gps_point, fix) == offsetof(gps_track_point, fix) &&
               offsetof(radiod_api_gps_point, emergency) == offsetof(gps_track_point, emergency),
               "radiod_api_gps_point is gps_track_point");

int radiod_api_gps_track_read(const char *station, int64_t since_ms, int64_t until_ms,
                              radiod_api_gps_point *out, int max)
{
    int n = gps_track_read(station, since_ms, until_ms, (gps_track_point *) out, max);
    return n < 0 ? RADIOD_API_EINVAL : n;
}

long radiod_api_gps_track_count(const char *station, int64_t since_ms, int64_t until_ms)
{
    long n = gps_track_count(station, since_ms, until_ms);
    return n < 0 ? RADIOD_API_EINVAL : n;
}

int radiod_api_gps_track_counts(const char *station, int n, const int64_t *since_ms,
                                const int64_t *until_ms, long *out)
{
    return gps_track_counts(station, n, since_ms, until_ms, out) < 0 ? RADIOD_API_EINVAL : 0;
}

bool radiod_api_gps_track_files(char *out, size_t out_len)
{
    return gps_track_files(out, out_len);
}

_Static_assert(RADIOD_API_GPS_TRACK_FILES_MAX == GPS_TRACK_FILES_MAX &&
               RADIOD_API_GPS_TRACK_PATH_MAX >= GPS_TRACK_DIR_MAX + GPS_TRACK_NAME_LEN + 2,
               "the C API's track list fits gps_track_files' longest");

int radiod_api_gps_track_delete(const char *name)
{
    switch (gps_track_delete(name))
    {
    case GPS_TRACK_DELETED:  return RADIOD_API_OK;
    case GPS_TRACK_ENOENT:   return RADIOD_API_ENOENT;
    case GPS_TRACK_EIO:      return RADIOD_API_EIO;
    default:                 return RADIOD_API_EINVAL;
    }
}

/* ── modem ── */

bool radiod_api_modem_status(char *out, size_t out_len)
{
#ifdef HAVE_MERCURY
    return mercury_link_last_status(out, out_len);
#else
    (void) out; (void) out_len;
    return false;
#endif
}

/* ── gps ── */

void radiod_api_gps_get(radiod_api_gps *out)
{
    gps_latest(out);
}


int64_t radiod_api_gps_clock_ms(void)
{
    return llround(gps_clock() * API_MS_PER_S);
}

int radiod_api_gps_settings_set(const radiod_api_gps_settings *s)
{
    return gps_settings_apply(s);
}

/* ── the broadcast plane ── */

int radiod_api_broadcast_get(radiod_api_broadcast *out)
{
    if (!out || !s_radio)
        return RADIOD_API_EINVAL;
#ifdef HAVE_MERCURY
    memset(out, 0, sizeof *out);
    out->running = bcast_plane_running();
    out->ale_hold = !radio_broadcast_allowed(s_radio);
    out->mode = bcast_link_mode(s_radio->broadcast_mode);   /* Mercury's listen mode in process */
    snprintf(out->mode_name, sizeof out->mode_name, "%s", bcast_link_mode_name(out->mode));
    snprintf(out->tx_dir, sizeof out->tx_dir, "%s", s_radio->broadcast_tx_dir);
    snprintf(out->rx_dir, sizeof out->rx_dir, "%s", s_radio->broadcast_rx_dir);
    if (!out->running)
        return RADIOD_API_OK;
    bcast_tx_stats st;
    bcast_link_stats(&st);
    out->connected = st.connected;
    out->state = (int) st.state;
    snprintf(out->name, sizeof out->name, "%s", st.name);
    out->bytes = st.bytes;
    out->pass = st.pass;
    out->passes = st.passes;
    out->frames_per_pass = st.frames_per_pass;
    out->frames_limit = st.frames_limit;
    out->frames_sent = st.frames_sent;
    bcast_spool_current(out->path, sizeof out->path);
    return RADIOD_API_OK;
#else
    return RADIOD_API_ENOTSUP;
#endif
}

int64_t radiod_api_broadcast_frames_per_pass(const char *name, uint64_t len)
{
#ifdef HAVE_MERCURY
    return s_radio && name ? bcast_link_frames_per_pass(bcast_link_mode(s_radio->broadcast_mode), name, (size_t) len) : 0;
#else
    (void) name; (void) len;
    return 0;
#endif
}

void radiod_api_broadcast_file_info(const char *file, char *send_name, size_t cap,
                                    int64_t *frames_limit)
{
#ifdef HAVE_MERCURY
    bcast_spool_send_name(file ? file : "", send_name, cap);
    *frames_limit = bcast_spool_frames_limit(file ? file : "");
#else
    snprintf(send_name, cap, "%s", file ? file : "");
    *frames_limit = -1;
#endif
}

/* ── position beacons ── */

static bool beacon_running(void)
{
#ifdef HAVE_MERCURY
    return beacon_service_running();
#else
    return false;
#endif
}

int radiod_api_beacon_get(radiod_api_beacon *out)
{
    if (!out || !s_radio)
        return RADIOD_API_EINVAL;
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&s_radio->cfg_mutex);
    out->enabled = s_radio->beacon_enable;
    out->interval_s = s_radio->beacon_interval_s;
    snprintf(out->callsign, sizeof out->callsign, "%s", s_radio->callsign);
    out->has_station_position = s_radio->has_station_position;
    out->station_latitude = s_radio->station_latitude;
    out->station_longitude = s_radio->station_longitude;
    out->emergency_interval_s = s_radio->beacon_emergency_interval_s;
    snprintf(out->sos_recipients, sizeof out->sos_recipients, "%s", s_radio->sos_recipients);
    pthread_mutex_unlock(&s_radio->cfg_mutex);
    out->running = beacon_running();
    out->emergency = beacon_emergency();   /* set with or without the plane (the receiver loads it) */
    return RADIOD_API_OK;
}

_Static_assert(RADIOD_API_SOS_RECIPIENTS_LEN == RADIO_SOS_RECIPIENTS_LEN &&
               RADIOD_API_BEACON_FRAME_MAX == BEACON_FULL_BYTES,
               "the C API's beacon sizes are radiod's");

/* A recipient list: station names (A-Z a-z 0-9 _ -) and commas, and it fits. */
static bool recipients_ok(const char *s)
{
    if (strnlen(s, RADIOD_API_SOS_RECIPIENTS_LEN) >= RADIOD_API_SOS_RECIPIENTS_LEN)
        return false;
    for (; *s; s++)
        if (!isalnum((unsigned char) *s) && *s != '_' && *s != '-' && *s != ',')
            return false;
    return true;
}

int radiod_api_beacon_set(const radiod_api_beacon *in)
{
    if (!in || !s_radio || !recipients_ok(in->sos_recipients))
        return RADIOD_API_EINVAL;
    uint8_t packed[6];
    if ((in->callsign[0] && !beacon_call_pack(in->callsign, packed)) ||
        strlen(in->callsign) > BEACON_CALL_MAX)
        return RADIOD_API_EINVAL;
    if (in->has_station_position &&
        (!(fabs(in->station_latitude) <= BEACON_LAT_MAX_DEG) ||
         !(fabs(in->station_longitude) <= BEACON_LON_MAX_DEG)))
        return RADIOD_API_EINVAL;
    if (in->emergency_interval_s < BEACON_EMERGENCY_INTERVAL_MIN_S ||
        in->interval_s < BEACON_INTERVAL_MIN_S)
        return RADIOD_API_EINVAL;

    char lat[32] = "", lon[32] = "", every[16], regular[16];
    if (in->has_station_position)
    {
        snprintf(lat, sizeof lat, "%.7f", in->station_latitude);
        snprintf(lon, sizeof lon, "%.7f", in->station_longitude);
    }
    snprintf(every, sizeof every, "%d", in->emergency_interval_s);
    snprintf(regular, sizeof regular, "%d", in->interval_s);
    cfg_set(s_radio, s_radio->cfg_radio, "main:beacon_enable", in->enabled ? "1" : "0");
    cfg_set(s_radio, s_radio->cfg_radio, "main:beacon_interval_s", regular);
    cfg_set(s_radio, s_radio->cfg_radio, "main:callsign", in->callsign);
    cfg_set(s_radio, s_radio->cfg_radio, "main:station_latitude", lat);
    cfg_set(s_radio, s_radio->cfg_radio, "main:station_longitude", lon);
    cfg_set(s_radio, s_radio->cfg_radio, "main:beacon_emergency_interval_s", every);
    cfg_set(s_radio, s_radio->cfg_radio, "main:sos_recipients", in->sos_recipients);
    s_radio->cfg_radio_dirty = true;

    pthread_mutex_lock(&s_radio->cfg_mutex);
    s_radio->beacon_enable = in->enabled;
    s_radio->beacon_interval_s = in->interval_s;
    snprintf(s_radio->callsign, sizeof s_radio->callsign, "%s", in->callsign);
    s_radio->has_station_position = in->has_station_position;
    s_radio->station_latitude = in->has_station_position ? in->station_latitude : 0;
    s_radio->station_longitude = in->has_station_position ? in->station_longitude : 0;
    s_radio->beacon_emergency_interval_s = in->emergency_interval_s;
    snprintf(s_radio->sos_recipients, sizeof s_radio->sos_recipients, "%s", in->sos_recipients);
    pthread_mutex_unlock(&s_radio->cfg_mutex);

    /* the SOS over UUCP or NNCP builds its beacon from these, plane or not */
    beacon_config c;
    pthread_mutex_lock(&s_radio->cfg_mutex);
    beacon_config_of(s_radio, &c);
    pthread_mutex_unlock(&s_radio->cfg_mutex);
    beacon_reconfigure(&c);
    return RADIOD_API_OK;
}

int radiod_api_beacon_set_emergency(int code)
{
    /* Set and saved with or without the plane: without it no beacon goes
     * on the air, and the SOS goes to sos_recipients only. */
    return beacon_set_emergency(code) == 0 ? RADIOD_API_OK : RADIOD_API_EINVAL;
}

int radiod_api_beacon_send_now(void)
{
#ifdef HAVE_MERCURY
    if (!beacon_service_running())
        return RADIOD_API_EDOWN;
    if (!s_radio || !radio_broadcast_allowed(s_radio))
        return RADIOD_API_EBUSY;
    beacon_send_now();
    return RADIOD_API_OK;
#else
    return RADIOD_API_EDOWN;
#endif
}

int radiod_api_beacon_frame(int code, uint8_t *out, size_t cap, size_t *len)
{
    if (!out || !len || code < 0 || code > BEACON_EMERGENCY_COMPACT_MAX || cap < BEACON_COMPACT_BYTES)
        return RADIOD_API_EINVAL;
    int n = beacon_build_now(code, out, BEACON_COMPACT_BYTES);
    if (n < 0)
        return n == BEACON_E_NO_SOURCE ? RADIOD_API_ENOENT : RADIOD_API_ERANGE;
    *len = (size_t) n;
    return RADIOD_API_OK;
}

int radiod_api_beacon_stations(radiod_api_beacon_station *out, int max)
{
    if (!out || max <= 0)
        return 0;
    beacon_station st[BEACON_STATIONS_MAX];
    int n = beacon_stations(st, max < BEACON_STATIONS_MAX ? max : BEACON_STATIONS_MAX);
    for (int i = 0; i < n; i++)
    {
        memset(&out[i], 0, sizeof out[i]);
        snprintf(out[i].callsign, sizeof out[i].callsign, "%s", st[i].callsign);
        out[i].latitude = st[i].lat;
        out[i].longitude = st[i].lon;
        out[i].emergency = st[i].emergency;
        out[i].fix = st[i].fix;
        out[i].has_altitude = st[i].has_altitude;
        out[i].altitude_m = st[i].altitude_m;
        out[i].heard_at = st[i].heard_at;
    }
    return n;
}

int radiod_api_beacon_gateways(radiod_api_beacon_gateway *out, int max)
{
    if (!out || max <= 0)
        return 0;
    beacon_gateway_heard gw[BEACON_GATEWAYS_MAX];
    int n = beacon_gateways(gw, max < BEACON_GATEWAYS_MAX ? max : BEACON_GATEWAYS_MAX);
    for (int i = 0; i < n; i++)
    {
        memset(&out[i], 0, sizeof out[i]);
        snprintf(out[i].callsign, sizeof out[i].callsign, "%.15s", gw[i].callsign);
        out[i].frequency_hz = gw[i].frequency_hz;
        snprintf(out[i].grid, sizeof out[i].grid, "%s", gw[i].grid);
        out[i].bandwidth_hz = gw[i].bandwidth_hz;
        out[i].services = gw[i].services;
        out[i].heard_at = gw[i].heard_at;
    }
    return n;
}

int radiod_api_transport_get(radiod_api_transport *out)
{
    if (!out || !s_radio)
        return RADIOD_API_EINVAL;
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&s_radio->cfg_mutex);
    snprintf(out->prefer, sizeof out->prefer, "%s", s_radio->transport_prefer);
    snprintf(out->uucico_air_options, sizeof out->uucico_air_options, "%s", s_radio->uucico_air_options);
    snprintf(out->uucico_tcp_systems, sizeof out->uucico_tcp_systems, "%s", s_radio->uucico_tcp_systems);
    out->caller_enable = s_radio->caller_enable;
    out->caller_central_interval_s = s_radio->caller_central_interval_s;
    out->caller_poll_s = s_radio->caller_poll_s;
    out->caller_retries = s_radio->caller_retries;
    out->caller_retry_interval_s = s_radio->caller_retry_interval_s;
    out->caller_busy_hold_s = s_radio->caller_busy_hold_s;
    pthread_mutex_unlock(&s_radio->cfg_mutex);
    return RADIOD_API_OK;
}

#ifdef HAVE_MERCURY
static int modem_rc(int rc)
{
    switch (rc)
    {
    case MERCURY_HOST_OK:       return RADIOD_API_OK;
    case MERCURY_HOST_BUSY:     return RADIOD_API_EBUSY;
    case MERCURY_HOST_NO_LINK:  return RADIOD_API_ENOLINK;
    case MERCURY_HOST_TOO_LONG: return RADIOD_API_E2BIG;
    case MERCURY_HOST_FULL:     return RADIOD_API_EBUSY;
    case MERCURY_LINK_DOWN:     return RADIOD_API_ENOTSUP;
    default:                    return RADIOD_API_EINVAL;
    }
}
#endif

int radiod_api_modem_listen_mode(char *out, size_t out_len)
{
#ifdef HAVE_MERCURY
    if (!out || !out_len)
        return RADIOD_API_EINVAL;
    return modem_rc(mercury_link_listen_mode(out, out_len));
#else
    (void) out; (void) out_len;
    return RADIOD_API_ENOTSUP;
#endif
}

int radiod_api_modem_set_listen_mode(const char *name)
{
#ifdef HAVE_MERCURY
    if (!s_radio || !name || strlen(name) >= sizeof(s_radio->mercury_listen_mode))
        return RADIOD_API_EINVAL;
    int rc = modem_rc(mercury_link_set_listen_mode(name));
    if (rc == RADIOD_API_OK && strcmp(s_radio->mercury_listen_mode, name) != 0)
    {
        pthread_mutex_lock(&s_radio->cfg_mutex);
        snprintf(s_radio->mercury_listen_mode, sizeof(s_radio->mercury_listen_mode), "%s", name);
        pthread_mutex_unlock(&s_radio->cfg_mutex);
        cfg_set(s_radio, s_radio->cfg_user, "main:mercury_listen_mode", name);
        s_radio->cfg_user_dirty = true;
    }
    return rc;
#else
    (void) name;
    return RADIOD_API_ENOTSUP;
#endif
}

int radiod_api_modem_busy(char *out, size_t out_len)
{
#ifdef HAVE_MERCURY
    if (!out || !out_len)
        return RADIOD_API_EINVAL;
    return modem_rc(mercury_link_busy(out, out_len));
#else
    (void) out; (void) out_len;
    return RADIOD_API_ENOTSUP;
#endif
}

int radiod_api_modem_set_tx_gain(double db)
{
#ifdef HAVE_MERCURY
    if (!(db >= -20.0 && db <= 20.0))
        return RADIOD_API_EINVAL;
    char json[96];
    snprintf(json, sizeof(json), "{\"command\":\"set_tx_gain\",\"value\":\"%.1f\"}", db);
    int rc = mercury_link_command(json);
    return rc == MERCURY_LINK_DOWN ? RADIOD_API_ENOTSUP : rc == 0 ? RADIOD_API_OK : RADIOD_API_EINVAL;
#else
    (void) db;
    return RADIOD_API_ENOTSUP;
#endif
}

int radiod_api_modem_set_waterfall(bool on)
{
#ifdef HAVE_MERCURY
    char json[64];
    snprintf(json, sizeof(json), "{\"command\":\"set_waterfall\",\"value\":\"%s\"}", on ? "on" : "off");
    int rc = mercury_link_command(json);
    return rc == MERCURY_LINK_DOWN ? RADIOD_API_ENOTSUP : rc == 0 ? RADIOD_API_OK : RADIOD_API_EINVAL;
#else
    (void) on;
    return RADIOD_API_ENOTSUP;
#endif
}

long radiod_api_modem_chat_since(uint64_t after, char *out, size_t out_len, uint64_t *last)
{
#ifdef HAVE_MERCURY
    if (!out || !out_len || !last)
        return RADIOD_API_EINVAL;
    size_t n = 0;
    int rc = mercury_link_chat_since(after, out, out_len, &n, last);
    return rc == MERCURY_HOST_OK ? (long) n : modem_rc(rc);
#else
    (void) after; (void) out; (void) out_len; (void) last;
    return RADIOD_API_ENOTSUP;
#endif
}

int radiod_api_modem_chat_send(const char *plane, const char *text)
{
#ifdef HAVE_MERCURY
    if (!plane || !text)
        return RADIOD_API_EINVAL;
    /* The API's plane names; mercury's message_store says "bcast". */
    const char *p = !strcmp(plane, "arq") ? "arq" : !strcmp(plane, "broadcast") ? "bcast" : NULL;
    if (!p)
        return RADIOD_API_EINVAL;
    return modem_rc(mercury_link_chat_send(p, text));
#else
    (void) plane; (void) text;
    return RADIOD_API_ENOTSUP;
#endif
}

/* ── to hermes.v1 clients ── */

int radiod_api_ws_send(long conn_id, const char *data, size_t len)
{
    int rc = -1;
    pthread_mutex_lock(&s_ws_lock);
    if (s_ws)
        rc = ws_server_send_to(s_ws, conn_id, data, len, true);
    pthread_mutex_unlock(&s_ws_lock);
    return rc;
}

int radiod_api_ws_broadcast(const char *data, size_t len)
{
    int rc = -1;
    pthread_mutex_lock(&s_ws_lock);
    if (s_ws)
        rc = ws_server_broadcast_class(s_ws, V2_CLASS, data, len, true);
    pthread_mutex_unlock(&s_ws_lock);
    return rc;
}

int radiod_api_ws_close(long conn_id, int code, const char *reason)
{
    int rc = -1;
    if (code < 1000 || code > 4999)
        return -1;
    pthread_mutex_lock(&s_ws_lock);
    if (s_ws)
        rc = ws_server_close_conn(s_ws, conn_id, (uint16_t) code, reason);
    pthread_mutex_unlock(&s_ws_lock);
    return rc;
}

/* ── ALE ── */

#ifdef HAVE_ALE
static int ale_rc(int rc)
{
    switch (rc)
    {
    case ALE_LINK_OK:          return RADIOD_API_OK;
    case ALE_LINK_EINVAL:
    case ALE_LINK_ENOCHANNELS: return RADIOD_API_EINVAL;
    case ALE_LINK_ENOTRUNNING: return RADIOD_API_ENOTSUP;
    case ALE_LINK_EBUSY:
    case ALE_LINK_ETIMEOUT:
    default:                   return RADIOD_API_EBUSY;
    }
}
#endif

void radiod_api_ale_state_get(radiod_api_ale_state *out)
{
    memset(out, 0, sizeof(*out));
    snprintf(out->state, sizeof(out->state), "OFF");
#ifdef HAVE_ALE
    if (!ale_link_running())
        return;
    ale_link_status st;
    ale_link_get_status(&st);
    out->running = true;
    out->mode = st.mode;
    snprintf(out->state, sizeof(out->state), "%s", st.state);
    snprintf(out->self, sizeof(out->self), "%s", st.self);
    snprintf(out->peer, sizeof(out->peer), "%s", st.peer);
    out->frequency_hz = st.hz;
    out->usb = st.sideband != MODE_LSB;
    out->transmitting = st.transmitting;
    out->link_seconds = st.link_seconds;
    out->votes = st.votes;
    out->channels = st.channels;
    /* Keep the public channel owner stable. handoff identifies its service. */
    out->owner = st.owner == RADIO_OWNER_ALE_DATA ? RADIO_OWNER_ALE_CHANNEL : st.owner;
    out->handoff = st.handoff;
    out->channel_heard_ms = st.channel_heard_ms;
    out->auto_respond = s_radio && s_radio->ale_auto_respond;
    out->samples_dropped = st.samples_dropped;
    out->generation = st.generation;
    out->call_waiting = st.call_waiting;
    out->call = st.call;
    out->ending = st.ending;
    out->voice_ready = st.voice_ready;
    out->arq_active = st.arq_active;
    out->rade_sync = st.rade_sync;
    out->rade_snr_db = st.rade_snr_db;
    out->calls_generation = s_radio ? s_radio->ale_generation : ALE_GENERATION_2G;
#endif
}

bool radiod_api_ale_wale_mapped(const char *peer)
{
#ifdef HAVE_ALE
    return ale_link_running() && ale_link_wale_mapped(peer);
#else
    (void) peer;
    return false;
#endif
}

size_t radiod_api_ale_history(station_call *out, size_t max)
{
#ifdef HAVE_ALE
    return ale_link_history(out, max);
#else
    (void) out; (void) max;
    return 0;
#endif
}

int radiod_api_ale_events(uint64_t after, radiod_api_ale_event *out, int max, uint64_t *last)
{
#ifdef HAVE_ALE
    if (!ale_link_running())
        return RADIOD_API_ENOTSUP;
    if (max <= 0)
        return 0;
    ale_link_event_rec rec[ALE_LINK_EVENTS_MAX];
    size_t n = ale_link_events_since(after, rec, (size_t) max < ALE_LINK_EVENTS_MAX ? (size_t) max
                                                 : ALE_LINK_EVENTS_MAX, last);
    for (size_t i = 0; i < n; i++)
    {
        radiod_api_ale_event *o = &out[i];
        memset(o, 0, sizeof(*o));
        o->call_id = rec[i].call_id;
        o->seq = rec[i].seq;
        o->time_ms = rec[i].time_ms;
        o->kind = rec[i].kind;
        snprintf(o->peer, sizeof(o->peer), "%s", rec[i].peer);
        snprintf(o->text, sizeof(o->text), "%s", rec[i].text);
        o->frequency_hz = rec[i].hz;
        o->combined = rec[i].combined;
        o->preamble = rec[i].preamble;
        o->unanimous = rec[i].unanimous;
        o->generation = rec[i].generation;
    }
    return (int) n;
#else
    (void) after; (void) out; (void) max; (void) last;
    return RADIOD_API_ENOTSUP;
#endif
}

int radiod_api_ale_start(const char *mode)
{
#ifdef HAVE_ALE
    if (!mode)
        return RADIOD_API_EINVAL;
    if (!strcmp(mode, "listen"))
        return ale_rc(ale_link_set_mode(ALE_START_LISTEN));
    if (!strcmp(mode, "scan"))
        return ale_rc(ale_link_set_mode(ALE_START_SCAN));
    return RADIOD_API_EINVAL;
#else
    (void) mode;
    return RADIOD_API_ENOTSUP;
#endif
}

#ifdef HAVE_ALE
#define ALE_OR_ENOTSUP(call) return ale_rc(call)
#else
#define ALE_OR_ENOTSUP(call) return RADIOD_API_ENOTSUP
#endif

int radiod_api_ale_stop(void)      { ALE_OR_ENOTSUP(ale_link_set_mode(ALE_START_MONITOR)); }
int radiod_api_ale_accept(uint64_t expected)    { (void) expected; ALE_OR_ENOTSUP(ale_link_accept(expected)); }
int radiod_api_ale_reject(uint64_t expected)    { (void) expected; ALE_OR_ENOTSUP(ale_link_reject(expected)); }
int radiod_api_ale_terminate(uint64_t expected) { (void) expected; ALE_OR_ENOTSUP(ale_link_terminate(expected)); }
#ifdef HAVE_ALE
/* "2g", "4g", or none (ale:generation): ALE_GENERATION_*, 0, or -1 */
static int ale_generation_of(const char *g)
{
    if (!g || !*g)
        return 0;
    if (!strcasecmp(g, "2g"))
        return ALE_GENERATION_2G;
    if (!strcasecmp(g, "4g"))
        return ALE_GENERATION_4G;
    return -1;
}

/* "deep", "fast", "auto" or none (ale:wale_waveform): ALE_WALE_*; *ok false if
 * not one of them */
static int ale_waveform_of(const char *w, bool *ok)
{
    *ok = true;
    if (!w || !*w)
        return ALE_WALE_CONFIGURED;
    if (!strcasecmp(w, "deep"))
        return ALE_WALE_DEEP;
    if (!strcasecmp(w, "fast"))
        return ALE_WALE_FAST;
    if (!strcasecmp(w, "auto"))
        return ALE_WALE_AUTO;
    *ok = false;
    return ALE_WALE_CONFIGURED;
}
#endif

int radiod_api_ale_lqa(const char *to, const char *waveform, const wale_selection *channels, uint64_t *id)
{
#ifdef HAVE_ALE
    bool ok;
    int w = ale_waveform_of(waveform, &ok);
    return ok ? ale_rc(ale_link_lqa(to, w, channels, id)) : RADIOD_API_EINVAL;
#else
    (void) to; (void) waveform; (void) channels; (void) id;
    return RADIOD_API_ENOTSUP;
#endif
}

int radiod_api_ale_rank(const char *to, const char *waveform, wale_plan *out)
{
#ifdef HAVE_ALE
    bool ok;
    int w = ale_waveform_of(waveform, &ok);
    return ok ? ale_rc(ale_link_rank(to, w, out)) : RADIOD_API_EINVAL;
#else
    (void) to; (void) waveform; (void) out;
    return RADIOD_API_ENOTSUP;
#endif
}

int radiod_api_ale_sound(bool twas, const char *generation, const char *waveform)
{
#ifdef HAVE_ALE
    bool ok;
    int g = ale_generation_of(generation);
    int w = ale_waveform_of(waveform, &ok);
    if (g < 0 || !ok)
        return RADIOD_API_EINVAL;
    return ale_rc(ale_link_sound(twas, (uint8_t) g, w));
#else
    (void) twas; (void) generation; (void) waveform;
    return RADIOD_API_ENOTSUP;
#endif
}

int radiod_api_ale_call(const char *to, const char *amd, const char *generation,
                        const char *waveform, uint64_t *id)
{
#ifdef HAVE_ALE
    bool ok;
    int g = generation && !strcmp(generation, "auto") ? ALE_GENERATION_AUTO : ale_generation_of(generation);
    int w = ale_waveform_of(waveform, &ok);
    if (g < 0 || !ok)
        return RADIOD_API_EINVAL;
    return ale_rc(ale_link_call(to, amd, (uint8_t) g, w, id));
#else
    (void) to; (void) amd; (void) generation; (void) waveform; (void) id;
    return RADIOD_API_ENOTSUP;
#endif
}
