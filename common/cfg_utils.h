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

#ifndef CFG_UTILS_H_
#define CFG_UTILS_H_

#include <stdbool.h>
#include <pthread.h>
#include <stddef.h>

#include "radio.h"
#include <iniparser.h>

/* Initialize config subsystem and start the writer thread */
bool cfg_init(radio *radio_h, const char *cfg_radio, const char *cfg_user,
              pthread_t *config_tid);

/* Read just the backend selection early, before daemon threads start */
bool cfg_detect_backend(const char *cfg_radio, radio_backend_kind *backend_kind);
radio_backend_kind cfg_backend_kind_from_string(const char *backend_name);

/* MODE_* <-> the names the config files use ("LSB", "DSTAR", ...). An
 * unknown name leaves *mode alone and returns false. */
bool cfg_mode_from_name(const char *name, uint16_t *mode);

/* ale:combine: a comma-separated list of K values, each ALE_COMBINE_K_MIN
 * to ALE_COMBINE_K_MAX; others and repeats are skipped with a warning.
 * Stores at most max of them; returns how many. */
size_t cfg_parse_ale_combine(const char *list, uint8_t *out, size_t max);

/* The ranges the digital-mode modems handle, for cw_wpm, cw_pitch,
 * rtty_baud, rtty_mark and rtty_shift. The one definition: the config file
 * loader and the WebSocket digi_config command both check against it, so a
 * value the API refuses cannot get in through the config file instead.
 * Keys other than these are always valid here. */
bool cfg_digi_param_valid(const char *key, long value);
extern const char cfg_digi_param_ranges[];

/* The DRM transmitter's settings (drm_robustness, drm_spectrum, drm_msc_qam,
 * drm_protection, drm_codec, drm_label), as text. Like cfg_digi_param_valid,
 * the one check for both the config file and digi_config. cfg_drm_param_set
 * stores a valid value in radio_h and returns false, storing nothing, for an
 * invalid one or a key that is not one of these. */
bool cfg_drm_param_valid(const char *key, const char *value);
bool cfg_drm_param_set(radio *radio_h, const char *key, const char *value);
bool cfg_drm_param_is_key(const char *key);
extern const char cfg_drm_param_ranges[];

/* The config thread writes a changed config this often (s). */
#define CFG_FLUSH_INTERVAL_S 2
/* A config is written to its name plus this, then renamed over it. */
#define CFG_TMP_SUFFIX ".new"
/* The permission bits a written config keeps from the one it replaces, and
 * a config's mode when there was none (rw for root, readable by all, as the
 * installer leaves them). */
#define CFG_MODE_BITS      07777
#define CFG_FILE_MODE_NEW  0644

/* Every setting changed at runtime is saved: these change one in radio_h
 * and in the config it was read from, which the config thread writes
 * within CFG_FLUSH_INTERVAL_S.  cfg_digi_param_set takes cw_wpm, cw_pitch,
 * rtty_baud, rtty_mark, rtty_shift, dstar_verbose, dstar_denoise,
 * dstar_encrypt and rade_encrypt; false (nothing changed) for another key or
 * a value out of range.  cfg_drm_param_save is cfg_drm_param_set, saved. */
bool cfg_digi_param_set(radio *radio_h, const char *key, long value);
bool cfg_drm_param_save(radio *radio_h, const char *key, const char *value);
/* profileN:field = value in the user config, saved. */
void cfg_save_profile_u32(radio *radio_h, uint32_t profile, const char *field, uint32_t value);
const char *cfg_mode_name(uint16_t mode);

/* DV_CODEC_* <-> main:digital_voice_codec ("RADEV2" or "DSTAR"). */
bool cfg_dv_codec_from_name(const char *name, uint16_t *codec);
const char *cfg_dv_codec_name(uint16_t codec);

/* Signal the writer thread to exit and wait */
bool cfg_shutdown(radio *radio_h, pthread_t *config_tid);

/* Thread-safe wrapper around iniparser_set */
int cfg_set(radio *radio_h, dictionary *ini, const char *entry, const char *val);

/* The TX power bands (tx_band*), in order: each a range, a drive above
 * zero, inside one low-pass filter (LPF_*_MAX_HZ), and starting where the
 * one before ends. False, with why, at the first that is not. */
bool cfg_tx_bands_check(const power_settings *b, uint32_t n, char *why, size_t len);

/* The sBitx's TX power bands as shipped, which replace a core.ini's when
 * it has none or the old form (no calibrated key). */
extern const power_settings cfg_tx_band_defaults[];
extern const uint32_t cfg_tx_band_defaults_n;

/* Load hardware/radio config from INI file */
bool init_config_radio(radio *radio_h, const char *ini_name);

/* Load user/profile config from INI file */
bool init_config_user(radio *radio_h, const char *ini_name);

/* Write hardware/radio config back to disk */
bool write_config_radio(radio *radio_h, const char *ini_name);

/* Re-read main:voice_key_file from core.ini on disk into radio_h and into
 * the in-memory config, which is what a later config write-back dumps.
 * hermes-voice-key adds the key after the daemon has started; without this
 * the reload would see the startup (empty) path and a write-back would drop
 * the line. Returns false if core.ini can't be read. */
bool cfg_refresh_voice_key_file(radio *radio_h);

/* Write user/profile config back to disk */
bool write_config_user(radio *radio_h, const char *ini_name);

/* Free config dictionaries */
bool close_config_radio(radio *radio_h);
bool close_config_user(radio *radio_h);

/* Background thread that flushes dirty configs every ~2 s */
void *config_thread(void *radio_h_v);

#endif /* CFG_UTILS_H_ */
