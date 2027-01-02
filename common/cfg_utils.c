/* hermes-radio-daemon - configuration utilities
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

#include <iniparser.h>
#include "modem_clock.h"
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <strings.h>
#include <stdatomic.h>
#include <stdio.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>

#include "cfg_utils.h"
#include "cat_server.h"
#include "radio.h"
#include "bcast_link.h"
#include "bcast_spool.h"
#include "beacon_tx.h"
#include "beacon.h"
#include "dsp/cessb.h"
#include "dsp/rx_denoise.h"
#include "dsp/fm_audio.h"
#include "dsp/pskreporter.h"
#include "dsp/js8_worker.h"

#include "radiod_log.h"

#define LOG_C "cfg"

/* main:drm_tx_gain, the DRM I/Q's level into the TX. 0.68 puts its peaks
 * at full scale, the PA's peak at power 100, where its OFDM averages ~11 dB
 * under them (1.5 W of an sBitx's 18 W). 1.0 lets the PA flatten the peaks
 * by up to 3.4 dB for twice the average power: on the bench (7 MHz, power
 * 100) it read 3.5 W and a receiver decoded every frame, SNR 11.6 dB,
 * against 8.4 dB and no audio at 0.68; 1.4 read 4.5-6 W but dropped a
 * frame and gained no SNR. Above the most, the codec's range clips. */
#define DRM_TX_GAIN_DEFAULT 1.0
#define DRM_TX_GAIN_MAX     4.0

/* Set when init_config_radio replaced core.ini's TX power bands (the old
 * form, or none): cfg_init saves them. */
static bool tx_bands_rewritten;

/* main:transport_prefer: the transport for a station both UUCP and NNCP
 * reach (api/internal/transport DefaultPrefer). */
#define TRANSPORT_PREFER_DEFAULT "nncp"
extern _Atomic bool shutdown_;

static const char *cfg_getstring_alias(dictionary *ini,
                                       const char *primary,
                                       const char *fallback,
                                       const char *default_value)
{
    if (primary && iniparser_find_entry(ini, primary))
        return iniparser_getstring(ini, primary, (char *) default_value);

    if (fallback && iniparser_find_entry(ini, fallback))
        return iniparser_getstring(ini, fallback, (char *) default_value);

    return default_value;
}

static void cfg_copy_string(char *dst, size_t dst_len, const char *src)
{
    if (!dst || dst_len == 0)
        return;

    snprintf(dst, dst_len, "%s", src ? src : "");
}

static int cfg_ptt_type_from_string(const char *value, int default_value)
{
    char *end = NULL;
    long parsed;

    if (!value || !value[0])
        return default_value;

    parsed = strtol(value, &end, 10);
    if (end && *end == '\0')
        return (int) parsed;

    if (!strcasecmp(value, "NONE"))
        return PTT_NONE;
    if (!strcasecmp(value, "RIG") || !strcasecmp(value, "CAT"))
        return PTT_RIG;
    if (!strcasecmp(value, "SERIAL_RTS") || !strcasecmp(value, "RTS"))
        return PTT_SERIAL_RTS;
    if (!strcasecmp(value, "SERIAL_DTR") || !strcasecmp(value, "DTR"))
        return PTT_SERIAL_DTR;
    if (!strcasecmp(value, "PARALLEL"))
        return PTT_PARALLEL;
    if (!strcasecmp(value, "CM108"))
        return PTT_CM108;
    if (!strcasecmp(value, "GPIO"))
        return PTT_GPIO;
    if (!strcasecmp(value, "RIG_MICDATA") ||
        !strcasecmp(value, "MICDATA") ||
        !strcasecmp(value, "DATA"))
        return PTT_RIG_MICDATA;

    return default_value;
}

const char cfg_digi_param_ranges[] =
    "cw_wpm 5-60, cw_pitch 300-1200, rtty_baud 45/50/75, rtty_mark 300-3000, rtty_shift 170/425/850";

bool cfg_digi_param_valid(const char *key, long v)
{
    if (!key)                       return true;
    if (!strcmp(key, "cw_wpm"))     return v >= 5 && v <= 60;
    if (!strcmp(key, "cw_pitch"))   return v >= 300 && v <= 1200;
    if (!strcmp(key, "rtty_baud"))  return v == 45 || v == 50 || v == 75;
    if (!strcmp(key, "rtty_mark"))  return v >= 300 && v <= 3000;
    if (!strcmp(key, "rtty_shift")) return v == 170 || v == 425 || v == 850;
    return true;
}

const char cfg_drm_param_ranges[] =
    "drm_robustness A-D, drm_spectrum 0-5, drm_msc_qam 16/64, drm_protection 0-3, "
    "drm_codec xHE-AAC/HE-AAC/AAC, drm_label 1-16 of A-Z a-z 0-9 space . _ - /";

bool cfg_drm_param_is_key(const char *key)
{
    return key && (!strcmp(key, "drm_robustness") || !strcmp(key, "drm_spectrum") ||
                   !strcmp(key, "drm_msc_qam") || !strcmp(key, "drm_protection") ||
                   !strcmp(key, "drm_codec") || !strcmp(key, "drm_label"));
}

/* The values end up in the transmitter's Dream.ini, so the label is held to
 * characters that can neither end its line nor open a section. */
bool cfg_drm_param_valid(const char *key, const char *v)
{
    char *end;
    long n;

    if (!key || !v)
        return false;
    if (!strcmp(key, "drm_robustness"))
        return toupper((unsigned char) v[0]) >= 'A' && toupper((unsigned char) v[0]) <= 'D' &&
               v[1] == '\0';
    if (!strcmp(key, "drm_codec"))
        return !strcmp(v, "xHE-AAC") || !strcmp(v, "HE-AAC") || !strcmp(v, "AAC");
    if (!strcmp(key, "drm_label")) {
        size_t len = strlen(v);

        if (len == 0 || len > 16)
            return false;
        for (size_t k = 0; k < len; k++) {
            unsigned char c = (unsigned char) v[k];

            if (!isalnum(c) && !strchr(" ._-/", c))
                return false;
        }
        return true;
    }
    n = strtol(v, &end, 10);
    if (end == v || *end != '\0')
        return false;
    if (!strcmp(key, "drm_spectrum"))   return n >= 0 && n <= 5;
    if (!strcmp(key, "drm_msc_qam"))    return n == 16 || n == 64;
    if (!strcmp(key, "drm_protection")) return n >= 0 && n <= 3;
    return false;
}

bool cfg_drm_param_set(radio *radio_h, const char *key, const char *v)
{
    if (!cfg_drm_param_is_key(key) || !cfg_drm_param_valid(key, v))
        return false;
    if (!strcmp(key, "drm_robustness"))      radio_h->drm_robustness = (char) toupper((unsigned char) v[0]);
    else if (!strcmp(key, "drm_spectrum"))   radio_h->drm_spectrum = atoi(v);
    else if (!strcmp(key, "drm_msc_qam"))    radio_h->drm_msc_qam = atoi(v);
    else if (!strcmp(key, "drm_protection")) radio_h->drm_protection = atoi(v);
    else if (!strcmp(key, "drm_codec"))
        snprintf(radio_h->drm_codec, sizeof(radio_h->drm_codec), "%s", v);
    else
        snprintf(radio_h->drm_label, sizeof(radio_h->drm_label), "%s", v);
    return true;
}

bool cfg_drm_param_save(radio *radio_h, const char *key, const char *v)
{
    char entry[64];

    if (!cfg_drm_param_set(radio_h, key, v))
        return false;
    snprintf(entry, sizeof(entry), "main:%s", key);
    if (cfg_set(radio_h, radio_h->cfg_radio, entry, v) != 0)
        HLOGE(LOG_C, "%s: cannot save it to the configuration", entry);
    radio_h->cfg_radio_dirty = true;
    return true;
}

bool cfg_digi_param_set(radio *radio_h, const char *key, long v)
{
    char entry[64], val[24];

    if (!radio_h || !key || !cfg_digi_param_valid(key, v))
        return false;
    if      (!strcmp(key, "cw_wpm"))        radio_h->cw_wpm        = (uint16_t) v;
    else if (!strcmp(key, "cw_pitch"))      radio_h->cw_pitch      = (uint16_t) v;
    else if (!strcmp(key, "rtty_baud"))     radio_h->rtty_baud     = (uint16_t) v;
    else if (!strcmp(key, "rtty_mark"))     radio_h->rtty_mark     = (uint16_t) v;
    else if (!strcmp(key, "rtty_shift"))    radio_h->rtty_shift    = (uint16_t) v;
    else if (!strcmp(key, "dstar_verbose")) radio_h->dstar_verbose = (uint16_t) v;
    else if (!strcmp(key, "dstar_denoise")) radio_h->dstar_denoise = (uint16_t) v;
    else if (!strcmp(key, "dstar_encrypt")) radio_h->dstar_encrypt = (uint16_t) (v != 0);
    else if (!strcmp(key, "rade_encrypt"))  radio_h->rade_encrypt  = (uint16_t) (v != 0);
    else return false;
    if (!strcmp(key, "dstar_encrypt") || !strcmp(key, "rade_encrypt"))
        v = v != 0;
    snprintf(entry, sizeof(entry), "main:%s", key);
    snprintf(val, sizeof(val), "%ld", v);
    if (cfg_set(radio_h, radio_h->cfg_radio, entry, val) != 0)
        HLOGE(LOG_C, "%s: cannot save it to the configuration", entry);
    radio_h->cfg_radio_dirty = true;
    return true;
}

void cfg_save_profile_u32(radio *radio_h, uint32_t profile, const char *field, uint32_t value)
{
    char key[64], val[24];

    snprintf(key, sizeof(key), "profile%u:%s", profile, field);
    snprintf(val, sizeof(val), "%u", value);
    if (cfg_set(radio_h, radio_h->cfg_user, key, val) != 0)
        HLOGE(LOG_C, "%s: cannot save it to the configuration", key);
    radio_h->cfg_user_dirty = true;
}

/* One DRM setting from [main], checked like digi_config checks it; an
 * invalid one is replaced by the default, loudly. */
static void cfg_drm_param(radio *radio_h, dictionary *ini, const char *key, const char *def)
{
    char entry[64];
    const char *v;

    snprintf(entry, sizeof(entry), "main:%s", key);
    v = iniparser_getstring(ini, entry, def);
    if (!cfg_drm_param_set(radio_h, key, v)) {
        HLOGI(LOG_C, "%s = %s is not valid (%s); using %s",
                entry, v, cfg_drm_param_ranges, def);
        cfg_drm_param_set(radio_h, key, def);
    }
}

/* One digi parameter from [main], checked like digi_config checks it. An
 * out-of-range value (rtty_shift = 0, cw_wpm = 0...) would stall or garble
 * the encoder, so it is replaced by the default, loudly. */
static uint16_t cfg_digi_param(dictionary *ini, const char *key, int def)
{
    char entry[64];
    snprintf(entry, sizeof(entry), "main:%s", key);
    int v = iniparser_getint(ini, entry, def);
    if (!cfg_digi_param_valid(key, v)) {
        HLOGI(LOG_C, "%s = %d is out of range (%s); using %d",
                entry, v, cfg_digi_param_ranges, def);
        v = def;
    }
    return (uint16_t) v;
}

size_t cfg_parse_ale_combine(const char *list, uint8_t *out, size_t max)
{
    size_t n = 0;
    const char *p = list ? list : "";

    while (*p)
    {
        char *end;
        long k = strtol(p, &end, 10);
        if (end == p)                       /* not a number: skip to the next comma */
        {
            while (*end && *end != ',')
                end++;
            HLOGW(LOG_C, "ale:combine: skipping \"%.*s\"", (int) (end - p), p);
        }
        else
        {
            bool repeat = false;
            for (size_t i = 0; i < n; i++)
                repeat |= out[i] == k;
            if (k < ALE_COMBINE_K_MIN || k > ALE_COMBINE_K_MAX)
                HLOGW(LOG_C, "ale:combine: skipping %ld (each K is %d to %d)", k,
                      ALE_COMBINE_K_MIN, ALE_COMBINE_K_MAX);
            else if (repeat)
                HLOGW(LOG_C, "ale:combine: skipping %ld, listed twice", k);
            else if (n == max)
                HLOGW(LOG_C, "ale:combine: skipping %ld, at most %zu values", k, max);
            else
                out[n++] = (uint8_t) k;
        }
        p = end;
        while (*p == ',' || *p == ' ')
            p++;
    }
    return n;
}

bool cfg_mode_from_name(const char *name, uint16_t *mode)
{
    if (!name || !mode)
        return false;

    if      (!strcasecmp(name, "LSB"))   *mode = MODE_LSB;
    else if (!strcasecmp(name, "USB"))   *mode = MODE_USB;
    else if (!strcasecmp(name, "CW"))    *mode = MODE_CW;
    else if (!strcasecmp(name, "FM"))    *mode = MODE_FM;
    else if (!strcasecmp(name, "AM"))    *mode = MODE_AM;
    else if (!strcasecmp(name, "DRM"))   *mode = MODE_DRM;
    else if (!strcasecmp(name, "FT8"))   *mode = MODE_FT8;
    else if (!strcasecmp(name, "JS8"))   *mode = MODE_JS8;
    else if (!strcasecmp(name, "RTTY"))  *mode = MODE_RTTY;
    else if (!strcasecmp(name, "DSTAR")) *mode = MODE_DSTAR;
    else                                 return false;
    return true;
}

const char *cfg_mode_name(uint16_t mode)
{
    switch (mode)
    {
    case MODE_LSB:   return "LSB";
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

bool cfg_dv_codec_from_name(const char *name, uint16_t *codec)
{
    if (!name || !codec)
        return false;

    if (!strcasecmp(name, "RADEV2") || !strcasecmp(name, "RADE"))
        *codec = DV_CODEC_RADEV2;
    else if (!strcasecmp(name, "DSTAR") || !strcasecmp(name, "D-STAR"))
        *codec = DV_CODEC_DSTAR;
    else
        return false;
    return true;
}

const char *cfg_dv_codec_name(uint16_t codec)
{
    return codec == DV_CODEC_DSTAR ? "DSTAR" : "RADEV2";
}

radio_backend_kind cfg_backend_kind_from_string(const char *backend_name)
{
    if (!backend_name)
        return RADIO_BACKEND_HAMLIB;

    if (!strcmp(backend_name, "hfsignals") ||
        !strcmp(backend_name, "sbitx") ||
        !strcmp(backend_name, "zbitx"))
        return RADIO_BACKEND_HFSIGNALS;

    return RADIO_BACKEND_HAMLIB;
}

bool cfg_detect_backend(const char *cfg_radio, radio_backend_kind *backend_kind)
{
    dictionary *ini;
    const char *backend;

    if (!backend_kind)
        return false;

    *backend_kind = RADIO_BACKEND_HAMLIB;

    ini = iniparser_load(cfg_radio);
    if (!ini)
        return false;

    backend = iniparser_getstring(ini, "main:radio_backend", "hamlib");
    *backend_kind = cfg_backend_kind_from_string(backend);

    iniparser_freedict(ini);
    return true;
}

/* profileN:fm_ctcss_tx / fm_ctcss_rx: a tone in Hz (88.5), kept in tenths
 * of a Hz; unset, 0 or out of the tones' range (a typo, 885): none. */
static uint16_t ctcss_from_cfg(dictionary *ini, const char *key)
{
    double hz = iniparser_getdouble(ini, key, 0.0);
    if (hz == 0.0)
        return 0;
    if (!fm_ctcss_valid(hz))
    {
        HLOGW(LOG_C, "%s = %g Hz is not a CTCSS tone (%.1f to %.1f Hz); no tone",
              key, hz, FM_CTCSS_MIN_HZ, FM_CTCSS_MAX_HZ);
        return 0;
    }
    return (uint16_t) lround(hz * 10.0);
}

/* profileN:fm_tx_emphasis / fm_rx_emphasis: ON or 1, OFF or 0; anything
 * else (unset) the profile kind's default. */
static uint16_t fm_emphasis_from_cfg(const char *s)
{
    if (!strcasecmp(s, "ON") || !strcmp(s, "1"))
        return FM_EMPHASIS_ON;
    if (!strcasecmp(s, "OFF") || !strcmp(s, "0"))
        return FM_EMPHASIS_OFF;
    return FM_EMPHASIS_DEFAULT;
}

/* Digital voice survives a change of main:digital_voice_codec made in the
 * file: under DSTAR, a profile saved with digital_voice = 1 comes up in
 * D-STAR; under RADEV2, a profile in D-STAR because of digital voice
 * (dv_restore_mode set) comes up in its old mode with digital_voice = 1. */
static void cfg_carry_digital_voice(radio *radio_h)
{
    for (uint32_t k = 0; k < radio_h->profiles_count; k++)
    {
        radio_profile *p = &radio_h->profiles[k];
        char key[64];
        char restore_key[64];
        const char *restore;

        snprintf(restore_key, sizeof(restore_key), "profile%u:dv_restore_mode", k);
        restore = iniparser_getstring(radio_h->cfg_user, restore_key, "");

        if (radio_h->digital_voice_codec == DV_CODEC_DSTAR && p->digital_voice)
        {
            p->digital_voice = false;
            snprintf(key, sizeof(key), "profile%u:digital_voice", k);
            cfg_set(radio_h, radio_h->cfg_user, key, "0");
            if (p->mode != MODE_DSTAR)
            {
                p->dv_restore_mode = p->mode;
                cfg_set(radio_h, radio_h->cfg_user, restore_key, cfg_mode_name(p->mode));
                p->mode = MODE_DSTAR;
                snprintf(key, sizeof(key), "profile%u:mode", k);
                cfg_set(radio_h, radio_h->cfg_user, key, "DSTAR");
            }
            radio_h->cfg_user_dirty = true;
        }
        else if (radio_h->digital_voice_codec == DV_CODEC_RADEV2 &&
                 p->mode == MODE_DSTAR && restore[0] != '\0')
        {
            p->mode = p->dv_restore_mode;
            snprintf(key, sizeof(key), "profile%u:mode", k);
            cfg_set(radio_h, radio_h->cfg_user, key, cfg_mode_name(p->mode));
            cfg_set(radio_h, radio_h->cfg_user, restore_key, "");
            p->digital_voice = true;
            snprintf(key, sizeof(key), "profile%u:digital_voice", k);
            cfg_set(radio_h, radio_h->cfg_user, key, "1");
            radio_h->cfg_user_dirty = true;
        }
    }
}

bool cfg_init(radio *radio_h, const char *cfg_radio, const char *cfg_user,
              pthread_t *config_tid)
{
    pthread_mutex_init(&radio_h->cfg_mutex, NULL);
    digi_tx_queue_init(&radio_h->digi_tx);
    snprintf(radio_h->cfg_radio_path, sizeof(radio_h->cfg_radio_path), "%s", cfg_radio);
    snprintf(radio_h->cfg_user_path, sizeof(radio_h->cfg_user_path), "%s", cfg_user);

    if (!init_config_radio(radio_h, cfg_radio) ||
        !init_config_user(radio_h, cfg_user))
    {
        close_config_radio(radio_h);
        close_config_user(radio_h);
        pthread_mutex_destroy(&radio_h->cfg_mutex);
        return false;
    }

    /* nothing to write back, unless the TX power bands were replaced */
    radio_h->cfg_radio_dirty = tx_bands_rewritten;
    radio_h->cfg_user_dirty  = false;

    cfg_carry_digital_voice(radio_h);

    if (pthread_create(config_tid, NULL, config_thread, (void *) radio_h) != 0)
    {
        close_config_radio(radio_h);
        close_config_user(radio_h);
        pthread_mutex_destroy(&radio_h->cfg_mutex);
        return false;
    }

    return true;
}

bool cfg_shutdown(radio *radio_h, pthread_t *config_tid)
{
    pthread_join(*config_tid, NULL);

    close_config_radio(radio_h);
    close_config_user(radio_h);
    digi_tx_queue_destroy(&radio_h->digi_tx);

    return true;
}

/* Write whichever config changed.  Each flag is cleared before its write,
 * so a change made while the file is being written marks it dirty again. */
static void flush_config(radio *radio_h)
{
    if (atomic_exchange(&radio_h->cfg_radio_dirty, false))
        write_config_radio(radio_h, radio_h->cfg_radio_path);

    if (atomic_exchange(&radio_h->cfg_user_dirty, false))
        write_config_user(radio_h, radio_h->cfg_user_path);
}

void *config_thread(void *radio_h_v)
{
    radio *radio_h = (radio *) radio_h_v;

    while (!shutdown_)
    {
        flush_config(radio_h);
        sleep(CFG_FLUSH_INTERVAL_S);
    }

    /* A change from the last seconds before shutdown (a retune, then the
     * station is stopped) is still saved. */
    flush_config(radio_h);
    return NULL;
}

/* The sBitx's TX power bands as shipped (config/core.ini carries the
 * same; a test holds them equal): each scale is the geometric mean of the
 * peak drives two sBitx measured with tx_calibrate on 2026-11-15, an old
 * board with less gain and a new one with more, within 1.5 dB of each. A
 * core.ini whose bands are missing, or from before scale meant the PA's
 * peak (no calibrated key: 1.5 at 7 MHz, some 3 times this drive), gets
 * these instead, saved. */
const power_settings cfg_tx_band_defaults[] = {
    {  1000000,  2000000, 0.73, false },   /* LPF_D: 0.79 and 0.67 at 1.9 MHz */
    {  2000000,  4000000, 0.67, false },   /*        0.75, 0.60 at 3.0 MHz */
    {  4000000,  5700000, 0.53, false },   /*        0.63, 0.45 at 5.0 MHz */
    {  5700000,  6800000, 0.49, false },   /* LPF_C: 0.56, 0.42 at 6.2 MHz */
    {  6800000,  8000000, 0.40, false },   /*        0.45, 0.35 at 7.05 MHz */
    {  8000000, 10500000, 0.45, false },   /* LPF_B: 0.50, 0.40 at 9.2 MHz */
    { 10500000, 14500000, 0.65, false },   /*        0.71, 0.60 at 12.5 MHz */
    { 14500000, 18500000, 0.61, false },   /*        0.71, 0.53 at 16.5 MHz */
    { 18500000, 22000000, 0.77, false },   /* LPF_A: 0.75, 0.79 at 20.2 MHz */
    { 22000000, 35000000, 0.94, false },   /*        1.06, 0.84 at 28 MHz */
};
const uint32_t cfg_tx_band_defaults_n =
    (uint32_t) (sizeof(cfg_tx_band_defaults) / sizeof(cfg_tx_band_defaults[0]));

/* The keys a tx_band section holds. */
static const char *const tx_band_keys[] = { "f_start", "f_stop", "scale", "calibrated" };
#define TX_BAND_KEYS (sizeof(tx_band_keys) / sizeof(tx_band_keys[0]))

/* Missing or old-form bands out of ini, cfg_tx_band_defaults in. */
static void tx_bands_replace_if_old(dictionary *ini)
{
    char key[64], val[32];
    uint32_t present = 0;
    bool old = false;
    for (uint32_t k = 0; k < MAX_CAL_BANDS; k++)
    {
        snprintf(key, sizeof(key), "tx_band%u", k);
        if (!iniparser_find_entry(ini, key))
            continue;
        present++;
        snprintf(key, sizeof(key), "tx_band%u:calibrated", k);
        if (!iniparser_find_entry(ini, key))
            old = true;
    }
    if (present && !old)
        return;

    HLOGW(LOG_C, "TX power bands (tx_band*): %s; using the shipped ones, saved to the "
          "configuration. tx_calibrate measures this radio's",
          present ? "the old form, whose scale is not the PA's peak drive" : "none");
    for (uint32_t k = 0; k < MAX_CAL_BANDS; k++)
    {
        for (size_t j = 0; j < TX_BAND_KEYS; j++)
        {
            snprintf(key, sizeof(key), "tx_band%u:%s", k, tx_band_keys[j]);
            iniparser_unset(ini, key);
        }
        snprintf(key, sizeof(key), "tx_band%u", k);
        iniparser_unset(ini, key);
    }
    for (uint32_t k = 0; k < cfg_tx_band_defaults_n; k++)
    {
        const power_settings *d = &cfg_tx_band_defaults[k];
        snprintf(key, sizeof(key), "tx_band%u", k);
        iniparser_set(ini, key, NULL);
        snprintf(key, sizeof(key), "tx_band%u:f_start", k);
        snprintf(val, sizeof(val), "%d", d->f_start);
        iniparser_set(ini, key, val);
        snprintf(key, sizeof(key), "tx_band%u:f_stop", k);
        snprintf(val, sizeof(val), "%d", d->f_stop);
        iniparser_set(ini, key, val);
        snprintf(key, sizeof(key), "tx_band%u:scale", k);
        snprintf(val, sizeof(val), "%.2f", d->scale);
        iniparser_set(ini, key, val);
        snprintf(key, sizeof(key), "tx_band%u:calibrated", k);
        iniparser_set(ini, key, "0");
    }
    tx_bands_rewritten = true;
}

/* The LPF a frequency transmits through (lpf_set), 0 for none. */
static int tx_lpf_segment(uint32_t hz)
{
    if (hz < LPF_D_MAX_HZ) return 1;
    if (hz < LPF_C_MAX_HZ) return 2;
    if (hz < LPF_B_MAX_HZ) return 3;
    if (hz < LPF_A_MAX_HZ) return 4;
    return 0;
}

bool cfg_tx_bands_check(const power_settings *b, uint32_t n, char *why, size_t len)
{
    if (n == 0)
    {
        snprintf(why, len, "none: the sBitx transmits nothing");
        return false;
    }
    for (uint32_t k = 0; k < n; k++)
    {
        if (b[k].f_start < 0 || b[k].f_stop <= b[k].f_start)
        {
            snprintf(why, len, "tx_band%u: f_start %d, f_stop %d is no range", k, b[k].f_start, b[k].f_stop);
            return false;
        }
        if (!(b[k].scale > 0.0))
        {
            snprintf(why, len, "tx_band%u: scale %g transmits nothing", k, b[k].scale);
            return false;
        }
        int lpf = tx_lpf_segment((uint32_t) b[k].f_start);
        if (lpf != tx_lpf_segment((uint32_t) b[k].f_stop - 1))
        {
            snprintf(why, len, "tx_band%u (%d-%d Hz) crosses a low-pass filter edge: "
                     "one scale cannot serve both filters", k, b[k].f_start, b[k].f_stop);
            return false;
        }
        if (k > 0 && b[k].f_start != b[k - 1].f_stop)
        {
            snprintf(why, len, "tx_band%u starts at %d Hz, tx_band%u ends at %d Hz: "
                     "a gap or an overlap", k, b[k].f_start, k - 1, b[k - 1].f_stop);
            return false;
        }
    }
    return true;
}

bool init_config_radio(radio *radio_h, const char *ini_name)
{
    dictionary *ini;
    const char *s;
    int i;
    uint16_t codec;

    radio_h->cfg_radio = NULL;
    ini = iniparser_load(ini_name);
    if (!ini)
    {
        HLOGE(LOG_C, "cannot parse radio config: %s", ini_name);
        return false;
    }
    radio_h->cfg_radio = ini;
    radio_h->backend_kind = cfg_backend_kind_from_string(
        iniparser_getstring(ini, "main:radio_backend", "hamlib"));

    /* Hamlib rig model, or trx_v1 (RADIO_MODEL_TRXV1) */
    s = cfg_getstring_alias(ini, "main:radio_model", "main:hamlib_model", "1");
    radio_h->hamlib_model = !strcasecmp(s, RADIO_MODEL_TRXV1_NAME)
                            ? RADIO_MODEL_TRXV1 : (int) strtol(s, NULL, 0);

    /* Rig port */
    s = cfg_getstring_alias(ini, "main:rig_pathname", "main:rig_path", "");
    cfg_copy_string(radio_h->rig_pathname, sizeof(radio_h->rig_pathname), s);

    /* Serial rate */
    i = iniparser_getint(ini, "main:serial_rate", 9600);
    radio_h->serial_rate = i;

    /* PTT type. A Hamlib rig without ptt_type used to get PTT_NONE, which
     * Hamlib takes as "no PTT": rig_set_ptt() then returns OK without
     * keying and rig_get_ptt() echoes the cache, so transmit requests
     * (Mercury over hermes_shm, rigctld T 1) looked fine and sent nothing.
     * Default to CAT keying, which every Hamlib rig has; an explicit NONE
     * (VOX setups) is still honoured, with a warning. */
    s = cfg_getstring_alias(ini, "main:ptt_type", "main:ptt_mode", "");
    radio_h->ptt_type = cfg_ptt_type_from_string(
        s, radio_h->backend_kind == RADIO_BACKEND_HAMLIB ? PTT_RIG : PTT_NONE);
    if (radio_h->backend_kind == RADIO_BACKEND_HAMLIB && radio_h->ptt_type == PTT_NONE)
        HLOGI(LOG_C, "ptt_type = NONE: transmit requests will not key the rig");

    /* PTT port */
    s = cfg_getstring_alias(ini, "main:ptt_pathname", "main:ptt_path", "");
    cfg_copy_string(radio_h->ptt_pathname, sizeof(radio_h->ptt_pathname), s);

    /* Extra Hamlib settings, "key=value[,key=value...]" as rigctl --set-conf
     * takes them (hamlib/hamlib_conf.h). */
    s = iniparser_getstring(ini, "main:hamlib_conf", "");
    cfg_copy_string(radio_h->hamlib_conf, sizeof(radio_h->hamlib_conf), s);

    /* Hamlib's own log on stderr (the journal): 0 none, 1 bug, 2 error,
     * 3 warning (the default), 4 verbose, 5 trace (every CAT command and
     * reply, in hex), 6 cache; timestamped from 4 up. Mercury's key. */
    i = iniparser_getint(ini, "main:hamlib_log_level", HAMLIB_LOG_LEVEL_DEFAULT);
    radio_h->hamlib_log_level = i < HAMLIB_LOG_LEVEL_MIN ? HAMLIB_LOG_LEVEL_MIN
                              : i > HAMLIB_LOG_LEVEL_MAX ? HAMLIB_LOG_LEVEL_MAX : i;

    /* Serial number (informational) */
    i = iniparser_getint(ini, "main:serial_number", 0);
    radio_h->serial_number = (uint32_t) i;

    /* SWR reflected threshold (vswr * 10) */
    i = iniparser_getint(ini, "main:reflected_threshold", 25);
    radio_h->reflected_threshold = (uint32_t) i;

    /* Transmit timeout, seconds (0: none); radio.h */
    i = iniparser_getint(ini, "main:tx_timeout", TX_TIMEOUT_DEFAULT_S);
    if (i < 0)
        i = 0;
    else if (i > 0 && i < TX_TIMEOUT_MIN_S)
    {
        HLOGW(LOG_C, "main:tx_timeout = %d is below %d s; using %d", i, TX_TIMEOUT_MIN_S, TX_TIMEOUT_MIN_S);
        i = TX_TIMEOUT_MIN_S;
    }
    radio_h->tx_timeout_s = (uint32_t) i;

    /* Forward power that raises an alert, watts (0: none); radio.h */
    i = iniparser_getint(ini, "main:tx_power_alert", TX_ALERT_POWER_DEFAULT_W);
    if (i < 0 || i > TX_ALERT_POWER_MAX_W)
    {
        HLOGW(LOG_C, "main:tx_power_alert = %d is not from 0 to %d W; no power alert", i, TX_ALERT_POWER_MAX_W);
        i = 0;
    }
    radio_h->tx_power_alert_w = (uint32_t) i;

    /* BFO (stored for API compat; not used with Hamlib) */
    i = iniparser_getint(ini, "main:bfo", 0);
    radio_h->bfo_frequency = (uint32_t) i;

    /* SHM control */
    int b = iniparser_getboolean(ini, "main:enable_shm_control", 1);
    radio_h->enable_shm_control = (bool) b;

    /* Websocket / media bridge */
    b = iniparser_getboolean(ini, "main:enable_websocket", 0);
    radio_h->enable_websocket = (bool) b;

    /* rigctld server for hamlib-compatible remote control */
    b = iniparser_getboolean(ini, "main:rig_server_enable", 0);
    radio_h->rig_server_enable = (bool) b;
    i = iniparser_getint(ini, "main:rig_server_port", 4532);
    radio_h->rig_server_port = i;

    /* Native-CAT gateway: the port a Windows logger reaches through a virtual
     * COM port. Mode: auto (passthrough when the backend has a CAT rig, else
     * TS-2000 emulation), passthrough, or emulate. */
    b = iniparser_getboolean(ini, "main:cat_server_enable", 0);
    radio_h->cat_server_enable = (bool) b;
    i = iniparser_getint(ini, "main:cat_server_port", 4534);
    radio_h->cat_server_port = i;
    s = iniparser_getstring(ini, "main:cat_server_bind", "");
    cfg_copy_string(radio_h->cat_server_bind, sizeof(radio_h->cat_server_bind), s);
    i = iniparser_getint(ini, "main:cat_reply_timeout_ms", 250);
    radio_h->cat_reply_timeout_ms = i;
    s = iniparser_getstring(ini, "main:cat_server_mode", "auto");
    if (!strcasecmp(s, "passthrough"))
        radio_h->cat_server_mode = CAT_SERVER_MODE_PASSTHROUGH;
    else if (!strcasecmp(s, "emulate"))
        radio_h->cat_server_mode = CAT_SERVER_MODE_EMULATE;
    else
        radio_h->cat_server_mode = CAT_SERVER_MODE_AUTO;

    b = iniparser_getboolean(ini, "main:enable_audio_bridge", 0);
    radio_h->enable_audio_bridge = (bool) b;

    b = iniparser_getboolean(ini, "main:enable_shm_audio", 0);
    radio_h->enable_shm_audio = (bool) b;

    b = iniparser_getboolean(ini, "main:audio_half_duplex", 0);
    radio_h->audio_half_duplex = (bool) b;

    b = iniparser_getboolean(ini, "main:enable_loop_audio", 0);
    radio_h->enable_loop_audio = (bool) b;

    b = iniparser_getboolean(ini, "main:enable_rtp_audio", 0);
    radio_h->enable_rtp_audio = (bool) b;
    s = iniparser_getstring(ini, "main:rtp_rx_group", "239.255.72.1");
    snprintf(radio_h->rtp_rx_group, sizeof(radio_h->rtp_rx_group), "%s", s);
    s = iniparser_getstring(ini, "main:rtp_tx_group", "239.255.72.2");
    snprintf(radio_h->rtp_tx_group, sizeof(radio_h->rtp_tx_group), "%s", s);
    s = iniparser_getstring(ini, "main:rtp_iface", "lo");
    snprintf(radio_h->rtp_iface, sizeof(radio_h->rtp_iface), "%s", s);
    i = iniparser_getint(ini, "main:rtp_ttl", 0);
    radio_h->rtp_ttl = i;

    b = iniparser_getboolean(ini, "main:api_v2_enable", 0);
    radio_h->api_v2_enable = (bool) b;
    s = iniparser_getstring(ini, "main:api_cors_origins", "*");
    snprintf(radio_h->api_cors_origins, sizeof(radio_h->api_cors_origins), "%s", s);
    i = iniparser_getint(ini, "main:webrtc_max_sessions", 4);
    radio_h->webrtc_max_sessions = i < 1 ? 1 : i;
    i = iniparser_getint(ini, "main:webrtc_udp_min", 50000);
    radio_h->webrtc_udp_min = (uint16_t) (i >= 1024 && i <= 65535 ? i : 50000);
    i = iniparser_getint(ini, "main:webrtc_udp_max", 50099);
    radio_h->webrtc_udp_max = (uint16_t) (i >= radio_h->webrtc_udp_min && i <= 65535 ?
                                          i : radio_h->webrtc_udp_min + 99);
    s = iniparser_getstring(ini, "main:webrtc_bind_address", "");
    snprintf(radio_h->webrtc_bind_address, sizeof(radio_h->webrtc_bind_address), "%s", s);

    b = iniparser_getboolean(ini, "main:enable_mercury", MERCURY_ENABLE_DEFAULT);
    radio_h->enable_mercury = (bool) b;

    radio_h->enable_ale = (bool) iniparser_getboolean(ini, "ale:enable_ale", 0);
    radio_h->ale_stock_receiver = (bool) iniparser_getboolean(ini, "ale:stock_receiver", 1);
    s = iniparser_getstring(ini, "ale:combine", ALE_COMBINE_DEFAULT);
    radio_h->ale_combine_count = (uint8_t) cfg_parse_ale_combine(s, radio_h->ale_combine,
                                                                 ALE_COMBINE_MAX);
    s = iniparser_getstring(ini, "ale:self_address", "");
    snprintf(radio_h->ale_self, sizeof(radio_h->ale_self), "%s", s);
    s = iniparser_getstring(ini, "ale:channel_file", ALE_CHANNEL_FILE_DEFAULT);
    snprintf(radio_h->ale_channel_file, sizeof(radio_h->ale_channel_file), "%s", s);
    s = iniparser_getstring(ini, "ale:lqa_file", ALE_LQA_FILE_DEFAULT);
    snprintf(radio_h->ale_lqa_file, sizeof(radio_h->ale_lqa_file), "%s", s);
    i = iniparser_getint(ini, "ale:lqa_max_age_h", WALE_MAX_AGE_DEFAULT_H);
    radio_h->ale_lqa_max_age_h = i > 0 && i <= WALE_MAX_AGE_LIMIT_H ? i : WALE_MAX_AGE_DEFAULT_H;
    i = iniparser_getint(ini, "ale:noise_max_age_min", WALE_NOISE_MAX_AGE_MIN);
    radio_h->ale_noise_max_age_min = i > 0 && i <= 1440 ? i : WALE_NOISE_MAX_AGE_MIN;
    i = iniparser_getint(ini, "ale:noise_margin_db", WALE_NOISE_MARGIN_DB);
    radio_h->ale_noise_margin_db = i >= 0 && i <= 120 ? i : WALE_NOISE_MARGIN_DB;
    i = iniparser_getint(ini, "ale:scan_dwell_ms", ALE_SCAN_DWELL_MS_DEFAULT);
    radio_h->ale_scan_dwell_ms = (uint32_t) (i >= ALE_SCAN_DWELL_MS_MIN && i <= ALE_SCAN_DWELL_MS_MAX
                                             ? i : ALE_SCAN_DWELL_MS_DEFAULT);
    radio_h->ale_auto_respond = (bool) iniparser_getboolean(ini, "ale:auto_respond", 0);
    i = iniparser_getint(ini, "ale:accept_timeout_s", ALE_ACCEPT_TIMEOUT_S_DEFAULT);
    radio_h->ale_accept_timeout_s = (uint32_t) (i > 0 && i <= ALE_ACCEPT_TIMEOUT_S_MAX
                                                ? i : ALE_ACCEPT_TIMEOUT_S_DEFAULT);
    radio_h->ale_auto_sounding = (bool) iniparser_getboolean(ini, "ale:auto_sounding", 0);
    {
        const int tail = radio_h->backend_kind == RADIO_BACKEND_HAMLIB ? ALE_TX_TAIL_MS_HAMLIB
                                                                        : ALE_TX_TAIL_MS_SBITX;
        i = iniparser_getint(ini, "ale:tx_tail_ms", tail);
        radio_h->ale_tx_tail_ms = (uint32_t) (i >= 0 && i <= ALE_TX_TAIL_MS_MAX ? i : tail);
    }
    s = iniparser_getstring(ini, "ale:start", "monitor");
    radio_h->ale_start = !strcasecmp(s, "scan") ? ALE_START_SCAN
                       : !strcasecmp(s, "listen") ? ALE_START_LISTEN : ALE_START_MONITOR;
    s = iniparser_getstring(ini, "ale:handoff", "voice");
    radio_h->ale_handoff = !strcasecmp(s, "none") ? ALE_HANDOFF_NONE : ALE_HANDOFF_VOICE;
    s = iniparser_getstring(ini, "ale:voice_mode", "ssb");
    radio_h->ale_voice_mode = !strcasecmp(s, "rade") ? ALE_VOICE_RADE : ALE_VOICE_SSB;
    s = iniparser_getstring(ini, "ale:sounding", "tis");
    radio_h->ale_sounding_twas = !strcasecmp(s, "twas");
    s = iniparser_getstring(ini, "ale:answer", "");
    snprintf(radio_h->ale_answer, sizeof(radio_h->ale_answer), "%s", s);
    i = iniparser_getint(ini, "ale:data_start_timeout_s", ALE_DATA_START_TIMEOUT_S_DEFAULT);
    radio_h->ale_data_start_timeout_s = (uint32_t) (i >= ALE_DATA_TIMEOUT_S_MIN && i <= ALE_DATA_TIMEOUT_S_MAX
                                                    ? i : ALE_DATA_START_TIMEOUT_S_DEFAULT);
    i = iniparser_getint(ini, "ale:data_idle_timeout_s", ALE_DATA_IDLE_TIMEOUT_S_DEFAULT);
    radio_h->ale_data_idle_timeout_s = (uint32_t) (i >= ALE_DATA_TIMEOUT_S_MIN && i <= ALE_DATA_TIMEOUT_S_MAX
                                                   ? i : ALE_DATA_IDLE_TIMEOUT_S_DEFAULT);
    i = iniparser_getint(ini, "ale:voice_idle_timeout_s", ALE_VOICE_IDLE_TIMEOUT_S_DEFAULT);
    radio_h->ale_voice_idle_timeout_s = (uint32_t) (i >= ALE_DATA_TIMEOUT_S_MIN && i <= ALE_DATA_TIMEOUT_S_MAX
                                                    ? i : ALE_VOICE_IDLE_TIMEOUT_S_DEFAULT);
    s = iniparser_getstring(ini, "ale:generation", "2g");
    radio_h->ale_generation = !strcasecmp(s, "4g") ? ALE_GENERATION_4G : ALE_GENERATION_2G;
    s = iniparser_getstring(ini, "ale:wale_address_file", ALE_WALE_ADDRESS_FILE_DEFAULT);
    snprintf(radio_h->ale_wale_address_file, sizeof(radio_h->ale_wale_address_file), "%s", s);
    s = iniparser_getstring(ini, "ale:wale_waveform", "deep");
    radio_h->ale_wale_waveform = !strcasecmp(s, "auto") ? ALE_WALE_AUTO :
                                 !strcasecmp(s, "fast") ? ALE_WALE_FAST : ALE_WALE_DEEP;
    i = iniparser_getint(ini, "ale:wale_response_ms", ALE_WALE_RESPONSE_MS_DEFAULT);
    radio_h->ale_wale_response_ms = (uint32_t) (i >= ALE_WALE_RESPONSE_MS_MIN && i <= ALE_WALE_RESPONSE_MS_MAX
                                                ? i : ALE_WALE_RESPONSE_MS_DEFAULT);
    i = iniparser_getint(ini, "ale:wale_tune_ms", ALE_WALE_TUNE_MS_DEFAULT);
    radio_h->ale_wale_tune_ms = (uint32_t) (i >= 0 && i <= ALE_WALE_TUNE_MS_MAX ? i : ALE_WALE_TUNE_MS_DEFAULT);
    s = iniparser_getstring(ini, "main:mercury_config", MERCURY_CONFIG_DEFAULT);
    snprintf(radio_h->mercury_config, sizeof(radio_h->mercury_config), "%s", s);
    s = iniparser_getstring(ini, "main:mercury_args", MERCURY_ARGS_DEFAULT);
    snprintf(radio_h->mercury_args, sizeof(radio_h->mercury_args), "%s", s);

    radio_h->broadcast_enable = iniparser_getboolean(ini, "main:broadcast_enable", 0) != 0;
    s = iniparser_getstring(ini, "main:broadcast_host", BCAST_LINK_DEFAULT_HOST);
    snprintf(radio_h->broadcast_host, sizeof(radio_h->broadcast_host), "%s", s);
    radio_h->broadcast_port = iniparser_getint(ini, "main:broadcast_port", BCAST_LINK_DEFAULT_PORT);
    radio_h->broadcast_mode = iniparser_getint(ini, "main:broadcast_mode", BCAST_LINK_DEFAULT_MODE);
    s = iniparser_getstring(ini, "main:broadcast_tx_dir", BCAST_SPOOL_DEFAULT_TX_DIR);
    snprintf(radio_h->broadcast_tx_dir, sizeof(radio_h->broadcast_tx_dir), "%s", s);
    s = iniparser_getstring(ini, "main:broadcast_rx_dir", BCAST_SPOOL_DEFAULT_RX_DIR);
    snprintf(radio_h->broadcast_rx_dir, sizeof(radio_h->broadcast_rx_dir), "%s", s);

    radio_h->beacon_enable = iniparser_getboolean(ini, "main:beacon_enable", 0) != 0;
    i = iniparser_getint(ini, "main:beacon_interval_s", BEACON_INTERVAL_DEFAULT_S);
    radio_h->beacon_interval_s = i >= BEACON_INTERVAL_MIN_S ? i : BEACON_INTERVAL_MIN_S;
    s = iniparser_getstring(ini, "main:callsign", "");
    snprintf(radio_h->callsign, sizeof(radio_h->callsign), "%s", s);
    {
        const char *lat = iniparser_getstring(ini, "main:station_latitude", "");
        const char *lon = iniparser_getstring(ini, "main:station_longitude", "");
        char *end1 = NULL, *end2 = NULL;
        double la = strtod(lat, &end1), lo = strtod(lon, &end2);
        radio_h->has_station_position = lat[0] && lon[0] && end1 && !*end1 && end2 && !*end2 &&
                                        fabs(la) <= BEACON_LAT_MAX_DEG && fabs(lo) <= BEACON_LON_MAX_DEG;
        radio_h->station_latitude = radio_h->has_station_position ? la : 0;
        radio_h->station_longitude = radio_h->has_station_position ? lo : 0;
    }
    i = iniparser_getint(ini, "main:beacon_emergency_interval_s", BEACON_EMERGENCY_INTERVAL_DEFAULT_S);
    radio_h->beacon_emergency_interval_s = i >= BEACON_EMERGENCY_INTERVAL_MIN_S ? i : BEACON_EMERGENCY_INTERVAL_MIN_S;
    s = iniparser_getstring(ini, "main:sos_recipients", "");
    snprintf(radio_h->sos_recipients, sizeof(radio_h->sos_recipients), "%s", s);

    radio_h->pskreporter_enable = iniparser_getboolean(ini, "main:pskreporter_enable", 0) != 0;
    s = iniparser_getstring(ini, "main:pskreporter_server", PSKREPORTER_DEFAULT_SERVER);
    snprintf(radio_h->pskreporter_server, sizeof(radio_h->pskreporter_server), "%s", s);
    s = iniparser_getstring(ini, "main:pskreporter_antenna", "");
    snprintf(radio_h->pskreporter_antenna, sizeof(radio_h->pskreporter_antenna), "%s", s);

    s = iniparser_getstring(ini, "main:js8_submodes", "normal");
    radio_h->js8_submodes = 0;
    static const char *const js8_names[JS8_SUBMODES] = JS8_SUBMODE_NAMES;
    for (int sub = 0; sub < JS8_SUBMODES; sub++) {
        const char *name = js8_names[sub];
        size_t len = strlen(name);
        for (const char *p = s; *p; p++)
            if (!strncasecmp(p, name, len) && (p == s || p[-1] == ',' || p[-1] == ' ') &&
                (p[len] == '\0' || p[len] == ',' || p[len] == ' '))
                radio_h->js8_submodes |= 1u << sub;
    }
    if (!radio_h->js8_submodes)
        radio_h->js8_submodes = JS8_SUBMODES_DEFAULT;

    s = iniparser_getstring(ini, "main:transport_prefer", TRANSPORT_PREFER_DEFAULT);
    snprintf(radio_h->transport_prefer, sizeof(radio_h->transport_prefer), "%s", s);
    s = iniparser_getstring(ini, "main:uucico_air_options", "");
    snprintf(radio_h->uucico_air_options, sizeof(radio_h->uucico_air_options), "%s", s);
    s = iniparser_getstring(ini, "main:uucico_tcp_systems", "");
    snprintf(radio_h->uucico_tcp_systems, sizeof(radio_h->uucico_tcp_systems), "%s", s);
    radio_h->caller_enable = iniparser_getboolean(ini, "main:caller_enable", 0) != 0;
    i = iniparser_getint(ini, "main:caller_central_interval_s", CALLER_CENTRAL_INTERVAL_S_DEFAULT);
    radio_h->caller_central_interval_s = (uint32_t) (i >= 0 && i <= CALLER_INTERVAL_S_MAX
                                                     ? i : CALLER_CENTRAL_INTERVAL_S_DEFAULT);
    i = iniparser_getint(ini, "main:caller_poll_s", 0);
    radio_h->caller_poll_s = (uint32_t) (i >= 0 && i <= CALLER_INTERVAL_S_MAX ? i : 0);
    i = iniparser_getint(ini, "main:caller_retries", CALLER_RETRIES_DEFAULT);
    radio_h->caller_retries = (uint32_t) (i >= 1 && i <= CALLER_RETRIES_MAX ? i : CALLER_RETRIES_DEFAULT);
    i = iniparser_getint(ini, "main:caller_retry_interval_s", CALLER_RETRY_INTERVAL_S_DEFAULT);
    radio_h->caller_retry_interval_s = (uint32_t) (i >= 1 && i <= CALLER_INTERVAL_S_MAX
                                                   ? i : CALLER_RETRY_INTERVAL_S_DEFAULT);
    i = iniparser_getint(ini, "main:caller_busy_hold_s", CALLER_BUSY_HOLD_S_DEFAULT);
    radio_h->caller_busy_hold_s = (uint32_t) (i >= 0 && i <= CALLER_INTERVAL_S_MAX
                                              ? i : CALLER_BUSY_HOLD_S_DEFAULT);

    s = iniparser_getstring(ini, "main:log_level", RADIOD_LOG_LEVEL_DEFAULT);
    snprintf(radio_h->log_level, sizeof(radio_h->log_level), "%s", s);
    s = iniparser_getstring(ini, "main:log_component_levels", "");
    snprintf(radio_h->log_component_levels, sizeof(radio_h->log_component_levels), "%s", s);
    s = iniparser_getstring(ini, "main:log_file", "");
    snprintf(radio_h->log_file, sizeof(radio_h->log_file), "%s", s);
    b = iniparser_getboolean(ini, "main:log_jsonl", 0);
    radio_h->log_jsonl = (bool) b;
    b = iniparser_getboolean(ini, "main:log_utc", 0);
    radio_h->log_utc = (bool) b;

    s = iniparser_getstring(ini, "main:capture_device", "default");
    snprintf(radio_h->capture_device, sizeof(radio_h->capture_device), "%s", s);

    s = iniparser_getstring(ini, "main:playback_device", "default");
    snprintf(radio_h->playback_device, sizeof(radio_h->playback_device), "%s", s);

    /* snd-aloop modem bridge devices (loop_audio). Empty -> disabled. */
    s = iniparser_getstring(ini, "main:loop_capture_device", "");
    snprintf(radio_h->loop_capture_device, sizeof(radio_h->loop_capture_device), "%s", s);
    s = iniparser_getstring(ini, "main:loop_playback_device", "");
    snprintf(radio_h->loop_playback_device, sizeof(radio_h->loop_playback_device), "%s", s);

    /* Operator-side headset. Empty -> headset path disabled. */
    s = iniparser_getstring(ini, "main:headset_capture_device", "");
    snprintf(radio_h->headset_capture_device,
             sizeof(radio_h->headset_capture_device), "%s", s);
    s = iniparser_getstring(ini, "main:headset_playback_device", "");
    snprintf(radio_h->headset_playback_device,
             sizeof(radio_h->headset_playback_device), "%s", s);
    i = iniparser_getint(ini, "main:headset_sample_rate", 48000);
    radio_h->headset_sample_rate = (uint32_t) i;

    i = iniparser_getint(ini, "main:audio_sample_rate", 48000);
    radio_h->audio_sample_rate = (uint32_t) i;

    /* Rate at which the rig-facing ALSA device is opened. 0 means "same as
     * audio_sample_rate" (legacy behaviour). Set this when the rig USB codec
     * forces a specific rate (e.g. 48000) that differs from the daemon ring
     * rate; the audio_bridge resamples between them. */
    i = iniparser_getint(ini, "main:rig_audio_rate", 0);
    radio_h->rig_audio_rate = (uint32_t) i;

    /* Which channel of a stereo rig codec is the radio, named as mercury's
     * main:capture_channel: left, right, or stereo (both averaged, radiod's
     * behaviour before the setting). A PC sound card's line input may have
     * the radio on one channel only, and averaging in the other buried it. */
    s = iniparser_getstring(ini, "main:capture_channel", "stereo");
    if (!strcasecmp(s, "left"))
        radio_h->capture_channel = CAPTURE_CHANNEL_LEFT;
    else if (!strcasecmp(s, "right"))
        radio_h->capture_channel = CAPTURE_CHANNEL_RIGHT;
    else
    {
        if (strcasecmp(s, "stereo"))
            HLOGW(LOG_C, "main:capture_channel '%s' is not left, right or stereo: using stereo", s);
        radio_h->capture_channel = CAPTURE_CHANNEL_STEREO;
    }

    /* 480 samples = 10 ms at 48 kHz. The spectrum accumulates periods. */
    i = iniparser_getint(ini, "main:audio_period_size", 480);
    radio_h->audio_period_size = (uint32_t) i;

    i = iniparser_getint(ini, "main:audio_queue_samples", 16000);
    radio_h->audio_queue_samples = (uint32_t) i;

    radio_h->digi_tx_gain = (float) iniparser_getdouble(ini, "main:digi_tx_gain", 1.0);
    if (radio_h->digi_tx_gain <= 0.0f)
        radio_h->digi_tx_gain = 1.0f;

    radio_h->cw_wpm     = cfg_digi_param(ini, "cw_wpm", 20);
    radio_h->cw_pitch   = cfg_digi_param(ini, "cw_pitch", 700);
    radio_h->rtty_baud  = cfg_digi_param(ini, "rtty_baud", 45);
    radio_h->rtty_mark  = cfg_digi_param(ini, "rtty_mark", 1585);
    radio_h->rtty_shift = cfg_digi_param(ini, "rtty_shift", 170);

    i = iniparser_getint(ini, "main:dstar_deviation", 1200);
    radio_h->dstar_deviation = (uint16_t) i;
    radio_h->dstar_tx_gain = (float) iniparser_getdouble(ini, "main:dstar_tx_gain", 1.0);
    radio_h->dstar_rx_gain = (float) iniparser_getdouble(ini, "main:dstar_rx_gain", 1.0);
    radio_h->dstar_rx_polarity = (float) iniparser_getdouble(ini, "main:dstar_polarity", 1.0);
    s = iniparser_getstring(ini, "main:dstar_mycall", "N0CALL  ");
    snprintf(radio_h->dstar_mycall, sizeof(radio_h->dstar_mycall), "%-8s", s);
    s = iniparser_getstring(ini, "main:dstar_urcall", "CQCQCQ  ");
    snprintf(radio_h->dstar_urcall, sizeof(radio_h->dstar_urcall), "%-8s", s);
    radio_h->dstar_af_gain = (float) iniparser_getdouble(ini, "main:dstar_af_gain", 1.0);
    i = iniparser_getint(ini, "main:sbitx_modem_clock_ppm", 0);
    if (i < -MODEM_CLOCK_MAX_PPM || i > MODEM_CLOCK_MAX_PPM)
    {
        HLOGW(LOG_C, "Ignoring sbitx_modem_clock_ppm outside +/- %d", MODEM_CLOCK_MAX_PPM);
        i = 0;
    }
    radio_h->sbitx_modem_clock_ppm = i;
    i = iniparser_getint(ini, "main:dstar_clock_ppm", 0);
    radio_h->dstar_clock_ppm = (int32_t) i;
    i = iniparser_getint(ini, "main:dstar_clock_auto", 1);
    radio_h->dstar_clock_auto = (uint16_t) (i != 0);

    /* A board measurement supersedes both legacy seeds. Explicit zero
     * is meaningful. Malformed input must not erase a valid legacy trim. */
    radio_h->sbitx_clock_shared = false;
    s = iniparser_getstring(ini, "main:sbitx_clock_ppm", NULL);
    if (s && radio_h->backend_kind == RADIO_BACKEND_HFSIGNALS)
    {
        char *end;
        long ppm = strtol(s, &end, 10);
        if (end == s || *end || ppm < -MODEM_CLOCK_MAX_PPM || ppm > MODEM_CLOCK_MAX_PPM)
            HLOGW(LOG_C, "Invalid sbitx_clock_ppm, using individual clock settings");
        else
        {
            radio_h->sbitx_clock_shared = true;
            radio_h->sbitx_modem_clock_ppm = (int32_t)ppm;
            radio_h->dstar_clock_ppm = (int32_t)ppm;
            HLOGI(LOG_C, "Shared codec clock correction %+ld ppm for modem and D-STAR", ppm);
        }
    }
    i = iniparser_getint(ini, "main:mic_highpass_hz", 200);
    radio_h->mic_highpass_hz = (uint32_t) (i < 0 ? 0 : i);
    i = iniparser_getint(ini, "main:tx_cessb_db", CESSB_DEFAULT_DB);
    radio_h->tx_cessb_db = (uint32_t) (i < 0 ? 0 : i > CESSB_MAX_DB ? CESSB_MAX_DB : i);
    i = iniparser_getint(ini, "main:dstar_verbose", 0);
    radio_h->dstar_verbose = (uint16_t) i;
    i = iniparser_getint(ini, "main:dstar_denoise", 1);
    radio_h->dstar_denoise = (uint16_t) i;
    {
        double v = iniparser_getdouble(ini, "main:rx_noise_reduction_db", RX_DENOISE_REDUCTION_DB);
        if (!isfinite(v))       /* "nan" would start a new denoiser every block */
            v = RX_DENOISE_REDUCTION_DB;
        radio_h->rx_nr_reduction_db = (float) (v < 0.0 ? 0.0 : v > 40.0 ? 40.0 : v);
        v = iniparser_getdouble(ini, "main:rx_noise_reduction_strength", RX_DENOISE_STRENGTH);
        if (!isfinite(v))
            v = RX_DENOISE_STRENGTH;
        radio_h->rx_nr_strength = (float) (v < 0.0 ? 0.0 : v > 1.0 ? 1.0 : v);
    }
    i = iniparser_getint(ini, "main:dstar_encrypt", 0);
    radio_h->dstar_encrypt = (uint16_t) i;
    i = iniparser_getint(ini, "main:rade_encrypt", 0);
    radio_h->rade_encrypt = (uint16_t) (i != 0);
    s = iniparser_getstring(ini, "main:digital_voice_codec", "RADEV2");
    codec = DV_CODEC_RADEV2;
    if (!cfg_dv_codec_from_name(s, &codec))
        HLOGI(LOG_C, "unknown digital_voice_codec \"%s\", using RADEV2", s ? s : "");
    if (codec == DV_CODEC_DSTAR && radio_h->backend_kind == RADIO_BACKEND_HAMLIB)
    {
        HLOGI(LOG_C, "DSTAR digital voice needs the sbitx backend, using RADEV2");
        codec = DV_CODEC_RADEV2;
    }
    radio_h->digital_voice_codec = codec;
    s = iniparser_getstring(ini, "main:voice_key_file", "");
    snprintf(radio_h->voice_key_file, sizeof(radio_h->voice_key_file), "%s", s);

    s = iniparser_getstring(ini, "main:recording_dir", "/var/lib/hermes-radio-daemon");
    snprintf(radio_h->recording_dir, sizeof(radio_h->recording_dir), "%s", s);

    /* websocket_url: full listener URL. Default = plaintext WS on
     * 0.0.0.0:8080. Use wss://host:port to terminate TLS using
     * CFG_SSL_CERT / CFG_SSL_KEY. */
    s = iniparser_getstring(ini, "main:websocket_url", "ws://0.0.0.0:8080");
    snprintf(radio_h->websocket_url, sizeof(radio_h->websocket_url), "%s", s);

    /* ── sbitx hardware-only knobs (ignored by hamlib backend) ──── */
    s = iniparser_getstring(ini, "main:hw_profile", NULL);
    radio_h->hw_profile = HW_PROFILE_UNKNOWN;
    if (s)
    {
        if (!strcasecmp(s, "zbitx"))      radio_h->hw_profile = HW_PROFILE_ZBITX;
        else if (!strcasecmp(s, "sbitx")) radio_h->hw_profile = HW_PROFILE_SBITX;
    }

    i = iniparser_getint(ini, "main:bridge_compensation", 100);
    radio_h->bridge_compensation = i > 0 ? (uint32_t)i : 0;

    s = iniparser_getstring(ini, "main:i2c_dev", "");
    snprintf(radio_h->i2c_device, sizeof(radio_h->i2c_device), "%s", s);

    s = iniparser_getstring(ini, "main:dream_path", "/usr/bin/dream");
    snprintf(radio_h->dream_path, sizeof(radio_h->dream_path), "%s", s);

    cfg_drm_param(radio_h, ini, "drm_robustness", "B");
    cfg_drm_param(radio_h, ini, "drm_spectrum", "3");
    cfg_drm_param(radio_h, ini, "drm_msc_qam", "16");
    cfg_drm_param(radio_h, ini, "drm_protection", "1");
    cfg_drm_param(radio_h, ini, "drm_codec", "xHE-AAC");
    cfg_drm_param(radio_h, ini, "drm_label", "HERMES");
    {
        double g = iniparser_getdouble(ini, "main:drm_tx_gain", DRM_TX_GAIN_DEFAULT);
        radio_h->drm_tx_gain = (float) (isfinite(g) && g > 0.0 && g <= DRM_TX_GAIN_MAX ? g : DRM_TX_GAIN_DEFAULT);
    }

    /* tx_band0, tx_band1, ... — per-band TX power calibration (sbitx
     * hardware), up to the first number missing. */
    {
        tx_bands_replace_if_old(ini);
        uint32_t n = 0;
        while (n < MAX_CAL_BANDS)
        {
            char key[64];
            snprintf(key, sizeof(key), "tx_band%u", n);
            if (!iniparser_find_entry(ini, key))
                break;
            power_settings *b = &radio_h->band_power[n];
            snprintf(key, sizeof(key), "tx_band%u:f_start", n);
            b->f_start = iniparser_getint(ini, key, -1);
            snprintf(key, sizeof(key), "tx_band%u:f_stop", n);
            b->f_stop = iniparser_getint(ini, key, -1);
            snprintf(key, sizeof(key), "tx_band%u:scale", n);
            b->scale = iniparser_getdouble(ini, key, 0.0);
            snprintf(key, sizeof(key), "tx_band%u:calibrated", n);
            b->calibrated = iniparser_getboolean(ini, key, 0) == 1;
            n++;
        }
        radio_h->band_power_count = n;
        radio_h->band_power_gen++;

        char why[RADIO_MESSAGE_MAX];
        if (!cfg_tx_bands_check(radio_h->band_power, n, why, sizeof(why)))
            HLOGW(LOG_C, "TX power bands (tx_band*): %s", why);
    }

    return true;
}

bool init_config_user(radio *radio_h, const char *ini_name)
{
    dictionary *ini;
    const char *s;
    int i;
    int b;
    uint16_t mode_v;

    radio_h->cfg_user = NULL;
    ini = iniparser_load(ini_name);
    if (!ini)
    {
        HLOGE(LOG_C, "cannot parse user config: %s", ini_name);
        return false;
    }
    radio_h->cfg_user = ini;

    i = iniparser_getint(ini, "main:current_profile", 0);
    radio_h->profile_active_idx = (uint32_t) i;

    i = iniparser_getint(ini, "main:default_profile", 0);
    radio_h->profile_default_idx = (uint32_t) i;

    i = iniparser_getint(ini, "main:default_profile_fallback_timeout", -1);
    radio_h->profile_timeout = (int32_t) i;

    i = iniparser_getint(ini, "main:step_size", 100);
    radio_h->step_size = (uint32_t) i;

    b = iniparser_getboolean(ini, "main:tone_generation", 0);
    radio_h->tone_generation = (bool) b;

    s = iniparser_getstring(ini, "main:mercury_listen_mode", "");
    snprintf(radio_h->mercury_listen_mode, sizeof(radio_h->mercury_listen_mode), "%s", s);

    /* Count profile sections (everything except [main]) */
    int sec_count = iniparser_getnsec(ini) - 1;
    if (sec_count <= 0)
        sec_count = 1;
    if (sec_count > MAX_RADIO_PROFILES)
        sec_count = MAX_RADIO_PROFILES;
    radio_h->profiles_count = (uint32_t) sec_count;

    for (int k = 0; k < sec_count && k < MAX_RADIO_PROFILES; k++)
    {
        char key[64];

        snprintf(key, sizeof(key), "profile%d:freq", k);
        i = iniparser_getint(ini, key, 7000000);
        radio_h->profiles[k].freq = (uint32_t) i;

        snprintf(key, sizeof(key), "profile%d:mode", k);
        s = iniparser_getstring(ini, key, "USB");
        mode_v = MODE_USB;
        cfg_mode_from_name(s, &mode_v);
        radio_h->profiles[k].mode = mode_v;

        snprintf(key, sizeof(key), "profile%d:speaker_level", k);
        i = iniparser_getint(ini, key, 50);
        radio_h->profiles[k].speaker_level = (uint32_t) i;

        snprintf(key, sizeof(key), "profile%d:power_level_percentage", k);
        i = iniparser_getint(ini, key, 100);
        radio_h->profiles[k].power_level_percentage = (uint16_t) i;

        snprintf(key, sizeof(key), "profile%d:agc", k);
        s = iniparser_getstring(ini, key, "OFF");
        if (!strcmp(s, "SLOW"))        radio_h->profiles[k].agc = AGC_SLOW;
        else if (!strcmp(s, "MEDIUM")) radio_h->profiles[k].agc = AGC_MEDIUM;
        else if (!strcmp(s, "FAST"))   radio_h->profiles[k].agc = AGC_FAST;
        else                           radio_h->profiles[k].agc = AGC_OFF;

        snprintf(key, sizeof(key), "profile%d:compressor", k);
        s = iniparser_getstring(ini, key, "OFF");
        /* ON, or 1 as the sBitx's controls save it */
        radio_h->profiles[k].compressor =
            (!strcasecmp(s, "ON") || !strcmp(s, "1")) ? COMPRESSOR_ON : COMPRESSOR_OFF;

        snprintf(key, sizeof(key), "profile%d:digital_voice", k);
        int b2 = iniparser_getboolean(ini, key, 0);
        radio_h->profiles[k].digital_voice = (bool) b2;

        /* The mode D-STAR digital voice goes back to; USB, as HERMES uses on
         * every band, when there is none. */
        snprintf(key, sizeof(key), "profile%d:dv_restore_mode", k);
        mode_v = MODE_USB;
        cfg_mode_from_name(iniparser_getstring(ini, key, ""), &mode_v);
        radio_h->profiles[k].dv_restore_mode = mode_v;

        /* sbitx-only profile knobs (ignored by hamlib backend) */
        snprintf(key, sizeof(key), "profile%d:operating_mode", k);
        radio_h->profiles[k].operating_mode = (uint16_t)
            iniparser_getint(ini, key, OPERATING_MODE_FULL_VOICE);

        snprintf(key, sizeof(key), "profile%d:mic_level", k);
        radio_h->profiles[k].mic_level = (uint32_t) iniparser_getint(ini, key, 0);

        snprintf(key, sizeof(key), "profile%d:rx_level", k);
        radio_h->profiles[k].rx_level = (uint32_t) iniparser_getint(ini, key, 100);

        snprintf(key, sizeof(key), "profile%d:tx_level", k);
        radio_h->profiles[k].tx_level = (uint32_t) iniparser_getint(ini, key, 0);

        snprintf(key, sizeof(key), "profile%d:bpf_low", k);
        radio_h->profiles[k].bpf_low = (uint32_t) iniparser_getint(ini, key, 50);

        snprintf(key, sizeof(key), "profile%d:bpf_high", k);
        radio_h->profiles[k].bpf_high = (uint32_t) iniparser_getint(ini, key, 3000);

        /* Rig filter passband. 0 = leave the rig at its default width for the
         * mode; on hfsignals it is derived from the bpf pair above. */
        snprintf(key, sizeof(key), "profile%d:filter_width", k);
        radio_h->profiles[k].filter_width = (uint32_t) iniparser_getint(ini, key, 0);

        snprintf(key, sizeof(key), "profile%d:enable_knob_volume", k);
        radio_h->profiles[k].enable_knob_volume = iniparser_getboolean(ini, key, 1);

        snprintf(key, sizeof(key), "profile%d:enable_knob_frequency", k);
        radio_h->profiles[k].enable_knob_frequency = iniparser_getboolean(ini, key, 1);

        snprintf(key, sizeof(key), "profile%d:enable_ptt", k);
        radio_h->profiles[k].enable_ptt = iniparser_getboolean(ini, key, 1);

        snprintf(key, sizeof(key), "profile%d:tx_preemphasis", k);
        s = iniparser_getstring(ini, key, "OFF");
        radio_h->profiles[k].tx_preemphasis =
            !strcasecmp(s, "ON") ? TX_PREEMPHASIS_ON : TX_PREEMPHASIS_OFF;

        snprintf(key, sizeof(key), "profile%d:fm_deviation", k);
        radio_h->profiles[k].fm_deviation = (uint32_t) iniparser_getint(ini, key, 0);

        snprintf(key, sizeof(key), "profile%d:fm_tx_emphasis", k);
        radio_h->profiles[k].fm_tx_emphasis = fm_emphasis_from_cfg(iniparser_getstring(ini, key, ""));

        snprintf(key, sizeof(key), "profile%d:fm_rx_emphasis", k);
        radio_h->profiles[k].fm_rx_emphasis = fm_emphasis_from_cfg(iniparser_getstring(ini, key, ""));

        snprintf(key, sizeof(key), "profile%d:fm_squelch", k);
        {
            int sq = iniparser_getint(ini, key, 0);
            radio_h->profiles[k].fm_squelch = sq <= 0 ? 0 :
                sq < FM_SQUELCH_MIN_DB ? FM_SQUELCH_MIN_DB :
                sq > FM_SQUELCH_MAX_DB ? FM_SQUELCH_MAX_DB : (uint16_t) sq;
        }

        snprintf(key, sizeof(key), "profile%d:fm_ctcss_tx", k);
        radio_h->profiles[k].fm_ctcss_tx = ctcss_from_cfg(ini, key);
        snprintf(key, sizeof(key), "profile%d:fm_ctcss_rx", k);
        radio_h->profiles[k].fm_ctcss_rx = ctcss_from_cfg(ini, key);

        snprintf(key, sizeof(key), "profile%d:noise_reduction", k);
        s = iniparser_getstring(ini, key, "OFF");
        radio_h->profiles[k].noise_reduction =
            (!strcasecmp(s, "ON") || !strcmp(s, "1")) ? NOISE_REDUCTION_ON : NOISE_REDUCTION_OFF;
    }

    if (radio_h->profile_active_idx >= radio_h->profiles_count)
        radio_h->profile_active_idx = 0;

    if (radio_h->profile_default_idx >= radio_h->profiles_count)
        radio_h->profile_default_idx = 0;

    return true;
}

static bool write_config_common(radio *radio_h, dictionary *dict,
                                const char *ini_name)
{
    char *bp = NULL;
    size_t sz = 0;

    FILE *stream = open_memstream(&bp, &sz);
    if (!stream)
        return false;

    pthread_mutex_lock(&radio_h->cfg_mutex);
    iniparser_dump_ini(dict, stream);
    pthread_mutex_unlock(&radio_h->cfg_mutex);

    fclose(stream);

    /* A new file beside it, then renamed over it: a power cut or a full disk
     * mid-write leaves the old config whole, never a truncated one.  Beside
     * the file a symlink points to, so the link stays; with its mode and
     * owner, so whoever could read it still can. */
    char real[PATH_MAX], tmp[PATH_MAX + sizeof(CFG_TMP_SUFFIX)];
    const char *target = realpath(ini_name, real) ? real : ini_name;
    snprintf(tmp, sizeof(tmp), "%s" CFG_TMP_SUFFIX, target);
    struct stat st;
    bool have_st = stat(target, &st) == 0;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, have_st ? (st.st_mode & CFG_MODE_BITS) : CFG_FILE_MODE_NEW);
    FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!f)
    {
        HLOGE(LOG_C, "%s: cannot write the configuration", tmp);
        if (fd >= 0)
            close(fd);
        free(bp);
        return false;
    }
    if (have_st)
    {
        if (fchmod(fd, st.st_mode & CFG_MODE_BITS) != 0 || fchown(fd, st.st_uid, st.st_gid) != 0)
            HLOGW(LOG_C, "%s: cannot keep the configuration's mode or owner", tmp);
    }
    bool ok = fwrite(bp, 1, sz, f) == sz;
    ok = fflush(f) == 0 && ok;
    ok = fsync(fileno(f)) == 0 && ok;
    ok = fclose(f) == 0 && ok;
    free(bp);
    if (!ok || rename(tmp, target) != 0)
    {
        HLOGE(LOG_C, "%s: cannot save the configuration", target);
        unlink(tmp);
        return false;
    }
    return true;
}

bool cfg_refresh_voice_key_file(radio *radio_h)
{
    dictionary *disk = iniparser_load(radio_h->cfg_radio_path);
    if (!disk)
        return false;

    const char *s = iniparser_getstring(disk, "main:voice_key_file", "");
    pthread_mutex_lock(&radio_h->cfg_mutex);
    snprintf(radio_h->voice_key_file, sizeof(radio_h->voice_key_file), "%s", s);
    if (radio_h->cfg_radio != NULL && s[0] != '\0')
        iniparser_set(radio_h->cfg_radio, "main:voice_key_file", s);
    pthread_mutex_unlock(&radio_h->cfg_mutex);

    iniparser_freedict(disk);
    return true;
}

bool write_config_radio(radio *radio_h, const char *ini_name)
{
    return write_config_common(radio_h, radio_h->cfg_radio, ini_name);
}

bool write_config_user(radio *radio_h, const char *ini_name)
{
    return write_config_common(radio_h, radio_h->cfg_user, ini_name);
}

int cfg_set(radio *radio_h, dictionary *ini, const char *entry, const char *val)
{
    pthread_mutex_lock(&radio_h->cfg_mutex);
    int ret = iniparser_set(ini, entry, val);
    pthread_mutex_unlock(&radio_h->cfg_mutex);
    return ret;
}

bool close_config_radio(radio *radio_h)
{
    if (radio_h->cfg_radio)
        iniparser_freedict(radio_h->cfg_radio);
    return true;
}

bool close_config_user(radio *radio_h)
{
    if (radio_h->cfg_user)
        iniparser_freedict(radio_h->cfg_user);
    return true;
}

/* ───────────────────────────── digi_tx_queue ───────────────────────────── */

void digi_tx_queue_init(digi_tx_queue *q)
{
    pthread_mutex_init(&q->mutex, NULL);
    q->head = q->tail = q->count = 0;
}

void digi_tx_queue_destroy(digi_tx_queue *q)
{
    pthread_mutex_destroy(&q->mutex);
}

bool digi_tx_queue_push(digi_tx_queue *q, const char *text)
{
    if (!text || !text[0])
        return false;

    pthread_mutex_lock(&q->mutex);
    if (q->count == DIGI_TX_QUEUE_DEPTH)
    {
        pthread_mutex_unlock(&q->mutex);
        return false; /* queue full */
    }
    snprintf(q->msgs[q->tail], DIGI_TX_MSG_MAX, "%s", text);
    q->tail = (q->tail + 1) % DIGI_TX_QUEUE_DEPTH;
    q->count++;
    pthread_mutex_unlock(&q->mutex);
    return true;
}

bool digi_tx_queue_pop(digi_tx_queue *q, char *out, size_t out_len)
{
    pthread_mutex_lock(&q->mutex);
    if (q->count == 0)
    {
        pthread_mutex_unlock(&q->mutex);
        return false;
    }
    snprintf(out, out_len, "%s", q->msgs[q->head]);
    q->head = (q->head + 1) % DIGI_TX_QUEUE_DEPTH;
    q->count--;
    pthread_mutex_unlock(&q->mutex);
    return true;
}

bool digi_tx_queue_pending(digi_tx_queue *q)
{
    pthread_mutex_lock(&q->mutex);
    bool has = q->count > 0;
    pthread_mutex_unlock(&q->mutex);
    return has;
}
