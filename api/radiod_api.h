/* radiod_api - what the Go API layer may read and change in radiod
 *
 * The one seam between the Go API handlers (api, built as a
 * c-archive) and the daemon: plain C types, no radiod internals.  Every
 * call is safe from any thread; the setters change the radio exactly as
 * radiod's own commands do (the same radio_backend_* calls), and the
 * profile setters mark user.ini to be saved.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef RADIOD_API_H
#define RADIOD_API_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../radio/station_call.h"
#include "../radio/wale_rank.h"

/* Results of the setters. */
#define RADIOD_API_OK        0
#define RADIOD_API_ENOENT   -1    /* no such profile */
#define RADIOD_API_EINVAL   -2    /* a value the radio does not take */
#define RADIOD_API_EBUSY    -3    /* refused while transmitting */
#define RADIOD_API_ENOTSUP  -4    /* not on this radio or build */
#define RADIOD_API_EIO      -5    /* the rig refused or did not answer (CAT) */
#define RADIOD_API_ENOLINK  -6    /* the modem has no ARQ session up */
#define RADIOD_API_E2BIG    -7    /* too long for one broadcast frame */
#define RADIOD_API_EPROTECT -8    /* the SWR protection has tripped: reset it first */
#define RADIOD_API_ENOPTT   -9    /* this client does not hold PTT */
#define RADIOD_API_EDOWN    -10   /* the broadcast plane is not running */
#define RADIOD_API_ERANGE   -11   /* a value out of the range its format carries */

/* ── radio ── */

/* radiod_api_state's tx_cal_message, with its NUL */
#define RADIOD_API_TX_CAL_MESSAGE_MAX 128

typedef struct {
    uint32_t active_profile;
    bool     tx, tx_valid;
    uint64_t tx_epoch, meter_age_ms;
    uint32_t meter_seq;
    bool     meter_timed, meter_fresh, fwd_valid, swr_valid;
    uint32_t frequency_hz;
    char     mode[8];             /* LSB, USB, CW, FM, AM, DRM, FT8, RTTY, DSTAR */
    int      power;               /* percent */
    /* Meaningful while transmitting; tenths (watts x 10, SWR x 10) as the
     * backends give them: Go divides, so radiod's -Ofast (x / 10.0 becomes
     * x * 0.1) cannot turn 0.3 W into 0.30000000000000004. */
    uint32_t fwd_x10, ref_x10, swr_x10;
    bool     bridge_valid;
    uint16_t fwd_raw, ref_raw;
    uint32_t compensation;
    uint64_t fwd_mw, ref_mw;
    bool     s_meter_valid;
    double   s_meter_db;          /* dB relative to S9 */
    bool     protection;          /* high-SWR protection tripped */
    bool     tx_timed_out;        /* the last transmission was cut by the transmit timeout */
    /* This transmission's alerts, or the last one's; the next key-up clears
     * them. Neither stops a transmission. */
    bool     power_alert;         /* forward power above tx_power_alert_w */
    bool     meter_alert;         /* the power or SWR readings failed */
    bool     digital_voice;
    bool     noise_reduction;     /* the active profile's, on received audio */
    char     backend[8];          /* sbitx, hamlib */
    /* The station clock's error as the FT8 and JS8 stations heard show it
     * (dsp/band_clock.h), ms rounded to RADIOD_API_CLOCK_STEP_MS, positive
     * when fast; meaningful when clock_offset_valid. */
    bool     clock_offset_valid;
    int32_t  clock_offset_ms;
    /* sBitx: the last over's peak against full scale at the power set
     * (1.0: what a full-scale tone gives, at 100 % the PA's peak) and the
     * samples the codec's range cut; meaningful when tx_report_valid. */
    bool     tx_report_valid;
    double   tx_peak;
    uint32_t tx_clipped;
    /* sBitx: the TX power calibration (radiod_api_tx_calibrate): idle,
     * running, done or failed, its steps so far, and why it failed;
     * meaningful when tx_cal_valid. */
    bool     tx_cal_valid;
    char     tx_cal[8];
    uint32_t tx_cal_steps;
    char     tx_cal_message[RADIOD_API_TX_CAL_MESSAGE_MAX];
} radiod_api_state;

/* clock_offset_ms's resolution: the estimate is no finer, and a coarser
 * value changes the radio.state topic only when the error does. */
#define RADIOD_API_CLOCK_STEP_MS 100

typedef struct {
    uint32_t profile;
    uint32_t frequency_hz;
    char     mode[8];
    int      power;               /* percent */
    int      volume;              /* percent */
    uint32_t filter_width_hz;     /* 0: the rig's default */
    bool     digital_voice;
    bool     noise_reduction;     /* on the received audio people listen to */
} radiod_api_profile;

/* What radiod keeps once for the station, not per profile (RadioSettings). */
typedef struct {
    uint32_t default_profile;
    int32_t  default_profile_fallback_s; /* -1: never returns to the default */
    uint32_t step_hz;                    /* the tuning step */
    uint32_t swr_limit_x10;              /* SWR x 10 that trips protection */
    bool     has_bfo;                    /* the sBitx; false on Hamlib radios */
    uint32_t bfo_hz;                     /* absolute frequency, when has_bfo */
    uint32_t tx_timeout_s;               /* longest single transmission; 0: none */
    uint32_t tx_power_alert_w;           /* forward power that raises power_alert; 0: none */
} radiod_api_settings;

void     radiod_api_state_get(radiod_api_state *out);
uint32_t radiod_api_profile_count(void);
int      radiod_api_profile_get(uint32_t profile, radiod_api_profile *out);
void     radiod_api_settings_get(radiod_api_settings *out);

int radiod_api_select_profile(uint32_t profile);
int radiod_api_set_frequency(uint32_t profile, uint32_t hz);
int radiod_api_set_mode(uint32_t profile, const char *mode);
int radiod_api_set_power(uint32_t profile, int percent);
int radiod_api_set_volume(uint32_t profile, int percent);
int radiod_api_set_filter_width(uint32_t profile, uint32_t hz);
int radiod_api_set_digital_voice(uint32_t profile, bool on);
int radiod_api_set_noise_reduction(uint32_t profile, bool on);

/* Station-wide settings; each is saved to the configuration. */
int radiod_api_set_default_profile(uint32_t profile);
int radiod_api_set_default_profile_fallback(int32_t seconds);   /* -1: never */
int radiod_api_set_step(uint32_t hz);
int radiod_api_set_swr_limit(uint32_t swr_x10);                  /* >= 10 */
int radiod_api_set_bfo(uint32_t hz);                             /* ENOTSUP on Hamlib */
/* The transmit timeout: 0 (none) or at least RADIOD_API_TX_TIMEOUT_MIN_S
 * (radio.h's TX_TIMEOUT_MIN_S); saved to main:tx_timeout. */
#define RADIOD_API_TX_TIMEOUT_MIN_S 10
int radiod_api_set_tx_timeout(uint32_t seconds);
/* The forward power that raises power_alert: 0 (none) to
 * RADIOD_API_TX_POWER_ALERT_MAX_W watts; saved to main:tx_power_alert. */
#define RADIOD_API_TX_POWER_ALERT_MAX_W 10000
int radiod_api_set_tx_power_alert(uint32_t watts);
/* PTT for hermes.v1 connection conn_id, which then owns it: the radio
 * unkeys when that connection closes, as for any websocket client.
 * on: 0; EPROTECT with the SWR protection tripped; EBUSY while another
 * client (or the daemon) holds PTT. off: 0; ENOPTT when this connection
 * does not hold it (nothing changes). */
/* A disconnect only releases this holder. Explicit PTT off also stops ALE
 * and calibration, even for an operator who did not key the radio. */
void radiod_api_release_ptt(long conn_id);

int radiod_api_ptt(long conn_id, bool on);
void radiod_api_reset_protection(void);
/* sBitx: start (start true) or stop the TX power calibration of the band
 * the active profile's frequency is in (sbitx/sbitx_txcal.h). It keys a
 * full-scale tone a second at a time, so a dummy load or a matched antenna
 * must be on the output; its progress is in radiod_api_state. 0; ENOTSUP
 * on Hamlib; EBUSY while one runs or the radio transmits; EPROTECT with
 * the SWR protection tripped. Stopping is always 0, and so is
 * radiod_api_ptt off while one runs, which stops it. */
int radiod_api_tx_calibrate(bool start);

/* ── radio controls: levels, functions and parameters, in radiod's control
 *    vocabulary (radio/radio_controls.h), from whichever backend drives the
 *    radio (the sBitx, a CAT rig) ── */

#define RADIOD_API_CTRL_LEVEL 0   /* a value: AF, RF, RFPOWER, PREAMP, ... */
#define RADIOD_API_CTRL_FUNC  1   /* on/off: NB, COMP, VOX, ... */
#define RADIOD_API_CTRL_PARM  2   /* rig-wide: BACKLIGHT, ANN, ... */

typedef struct {
    char   name[24];              /* as radio_controls.h names it */
    int    kind;                  /* RADIOD_API_CTRL_* */
    bool   is_float;              /* else an integer (dB, an index, Hz) */
    bool   can_get, can_set;
    double min, max, step;        /* max <= min: the rig gives no range */
} radiod_api_control;

/* The controls this rig has, from its capabilities (no CAT traffic).
 * Returns how many were written, at most max. */
int radiod_api_controls(radiod_api_control *out, int max);

/* Read one control from the rig (one CAT read): its kind and value (0 or 1
 * for a function). ENOTSUP when the rig has no such readable control, EIO
 * when the rig does not answer. */
int radiod_api_control_get(const char *name, int *kind, double *value);

/* Set one control (a function: value != 0 is on). EINVAL outside the
 * control's range when the rig gives one; ENOTSUP, EIO as for get. */
int radiod_api_control_set(const char *name, double value);

/* ── digital modes ── */

typedef struct {
    int  cw_wpm, cw_pitch_hz;
    int  rtty_baud, rtty_shift_hz, rtty_mark_hz;
    char dstar_mycall[16];
    bool dstar_encrypt, dstar_denoise, dstar_verbose;
    bool rade_encrypt;
    char voice_codec[8];          /* RADEV2, DSTAR */
} radiod_api_digi_settings;

void radiod_api_digi_settings_get(radiod_api_digi_settings *out);
/* key is radiod's: cw_wpm, cw_pitch, rtty_baud, rtty_mark, rtty_shift,
 * dstar_verbose, dstar_denoise, dstar_encrypt, rade_encrypt. */
int radiod_api_digi_set(const char *key, long value);
/* Queue text (at most 255 bytes) for the active profile's digital text
 * mode, as it is sent today: 0; ENOTSUP when the active profile is not in
 * FT8, CW or RTTY; EINVAL for FT8 text the modulator cannot carry (free
 * text: 13 characters, A-Z 0-9 space + - . / ?); EBUSY with the queue full.
 * The digi log reports it (dir tx) when it goes out. */
int radiod_api_digi_send(const char *text);

/* ── spectrum (hermes.v1 radio.spectrum.rx / .tx, modem.spectrum.rx) ── */

enum radiod_api_spectrum
{
    RADIOD_API_SPECTRUM_RX,     /* the radio's RX spectrum, kind 3 */
    RADIOD_API_SPECTRUM_TX,     /* the radio's TX spectrum, kind 4 */
    RADIOD_API_SPECTRUM_MODEM,  /* mercury's, kind 3 */
};

/* Subscribe (on) or unsubscribe hermes.v1 connection conn_id to a
 * radiod_api_spectrum: C then sends it the spec's binary frames as that
 * spectrum updates, and drops the subscription when the connection closes.
 * 0; ENOTSUP when this radio's pipeline has no such spectrum, or mercury is
 * not running; EINVAL for another spectrum; EBUSY when every subscription
 * slot is taken. Mercury sends its spectrum only while its feed is on
 * (radiod_api_modem_set_waterfall). */
int radiod_api_spectrum_subscribe(long conn_id, int spectrum, bool on);

/* ── browser audio (hermes.v1 rtc.offer / rtc.close) ── */

/* The longest answer SDP radiod writes. */
#define RADIOD_API_SDP_MAX 16384

/* Start, or renegotiate, hermes.v1 connection conn_id's WebRTC audio from
 * the browser's SDP offer: rx for the station's receive audio, tx for the
 * browser's microphone (transmitted only while conn_id holds PTT). The
 * answer SDP, with the station's host candidates, goes into answer. 0;
 * EINVAL for an offer with no Opus audio section, or neither rx nor tx;
 * EBUSY with main:webrtc_max_sessions sessions up; EIO when negotiation
 * fails; ENOTSUP when radiod was built without WebRTC or its audio rate is
 * not one Opus takes. The session ends with the connection. */
int radiod_api_rtc_offer(long conn_id, const char *sdp, bool rx, bool tx,
                         char *answer, size_t answer_len);
/* End conn_id's session, if it has one. */
void radiod_api_rtc_close(long conn_id);

/* ── recording ── */

/* Start (start true) or stop recording stream "rx", "tx" or "both" to WAV
 * files in main:recording_dir, as the older protocol's start_recording
 * and stop_recording do; then *rx and *tx say which recordings are on.
 * 0; EINVAL for another stream name; EIO when a file could not be opened. */
int radiod_api_recording(bool start, const char *stream, bool *rx, bool *tx);
int radiod_api_set_voice_codec(const char *name);

/* The digi log's in-memory ring, oldest first: up to max entries after id
 * `after`, each a JSON object (digi_log's line format) separated by '\n',
 * in out (NUL-terminated).  Returns how many. */
int radiod_api_digi_log(uint64_t after, int max, char *out, size_t out_len);

/* The digi log's files on disk, oldest first, separated by '\n' (either may
 * not exist yet); false when out is too small. */
bool radiod_api_digi_log_files(char *out, size_t out_len);

/* Station tracks (gps/gps_track.h): this station's position fixes while
 * main:gps_logging is on, and every position beacon heard from another. */

/* A point of a track. */
typedef struct {
    int64_t  at_ms;         /* unix milliseconds, UTC */
    int32_t  lat_e7;        /* 1e-7 degrees */
    int32_t  lon_e7;
    int32_t  alt_dm;        /* decimetres; RADIOD_API_GPS_NO_ALT unknown */
    uint16_t accuracy_dm;   /* horizontal; RADIOD_API_GPS_NO_ACC unknown */
    uint8_t  fix;           /* 0 none (last known), 2 2D, 3 3D, 4 set by hand */
    uint8_t  emergency;     /* a beacon's emergency code, 0 none */
} radiod_api_gps_point;

#define RADIOD_API_GPS_NO_ALT INT32_MIN
#define RADIOD_API_GPS_NO_ACC UINT16_MAX

/* The points of a track (station NULL or "": this station's; else a
 * callsign) at times since_ms..until_ms, both included, oldest first, at
 * most max into out.  How many; RADIOD_API_EINVAL for a name that is no
 * callsign.  The points of a track have strictly increasing times, so the
 * next page starts 1 ms after the last point's. */
int radiod_api_gps_track_read(const char *station, int64_t since_ms, int64_t until_ms,
                              radiod_api_gps_point *out, int max);

/* How many points a track has at times since_ms..until_ms (two binary
 * searches a file); RADIOD_API_EINVAL as above. */
long radiod_api_gps_track_count(const char *station, int64_t since_ms, int64_t until_ms);

/* radiod_api_gps_track_count for n ranges at once (since_ms[j]..until_ms[j]
 * into out[j]), in one pass over the track's files. 0, or RADIOD_API_EINVAL
 * as above. */
int radiod_api_gps_track_counts(const char *station, int n, const int64_t *since_ms,
                                const int64_t *until_ms, long *out);

/* This station's track files on disk (/gps/files), full paths, oldest
 * first, separated by '\n': the newest RADIOD_API_GPS_TRACK_FILES_MAX, none
 * while there is no directory yet.  False when out is too small (it never is
 * at RADIOD_API_GPS_TRACK_LIST_MAX) or the directory cannot be read.  Their
 * format is in gps/gps_track.h. */
#define RADIOD_API_GPS_TRACK_FILES_MAX 65536
#define RADIOD_API_GPS_TRACK_PATH_MAX  (256 + 32)   /* the directory, a name and the '\n' */
#define RADIOD_API_GPS_TRACK_LIST_MAX  \
    ((size_t) RADIOD_API_GPS_TRACK_FILES_MAX * RADIOD_API_GPS_TRACK_PATH_MAX + 1)
bool radiod_api_gps_track_files(char *out, size_t out_len);

/* Deletes one of this station's track files by name (gps-...trk, no path):
 * RADIOD_API_OK; RADIOD_API_EINVAL for no track file's name, RADIOD_API_ENOENT
 * for no such file, RADIOD_API_EIO when it cannot be removed. */
int radiod_api_gps_track_delete(const char *name);

/* ── the broadcast plane (modem/bcast_plane.h), as Mercury's client ──
 * Files dropped in tx_dir go on the air; files received appear in rx_dir.
 * The API's Go code reads and writes those directories itself. */

#define RADIOD_API_BCAST_IDLE     0     /* bcast_tx_state, in the same order */
#define RADIOD_API_BCAST_SENDING  1
#define RADIOD_API_BCAST_DONE     2
#define RADIOD_API_BCAST_STOPPED  3
#define RADIOD_API_BCAST_ERROR    4

typedef struct {
    bool     running;            /* main:broadcast_enable, and it started */
    bool     connected;          /* to Mercury's broadcast port */
    bool     ale_hold;           /* ALE owns the channel, including data handoffs */
    int      mode;               /* Mercury's listen mode index */
    char     mode_name[16];
    char     tx_dir[256], rx_dir[256];
    /* the file on the air */
    int      state;              /* RADIOD_API_BCAST_* */
    char     path[1024];         /* in tx_dir, "" when none */
    char     name[256];          /* what receivers file it under */
    uint64_t bytes;
    int      pass, passes;       /* passes 0: until the file is removed */
    int64_t  frames_per_pass, frames_limit;   /* frames_limit -1: none */
    uint64_t frames_sent;
} radiod_api_broadcast;

/* The plane's state; ENOTSUP in a build without Mercury (no codec). */
int radiod_api_broadcast_get(radiod_api_broadcast *out);

/* Frames one pass of len bytes sent under name takes in the listen mode;
 * 0 when the mode cannot carry files. */
int64_t radiod_api_broadcast_frames_per_pass(const char *name, uint64_t len);

/* What the spool makes of a file name in tx_dir: the name receivers file it
 * under and its frame budget (-1: none), "<name>-<N>_frames.<ext>". */
void radiod_api_broadcast_file_info(const char *file, char *send_name, size_t cap,
                                    int64_t *frames_limit);

/* ── position beacons (modem/beacon_tx.h, docs/BEACON-FORMAT.md) ── */

/* sos_recipients: up to 8 station names of 32 characters, commas between
 * them (radio.h RADIO_SOS_RECIPIENTS_LEN). */
#define RADIOD_API_SOS_RECIPIENTS_LEN 272

/* The longest beacon frame (the full layout, beacon.h BEACON_FULL_BYTES). */
#define RADIOD_API_BEACON_FRAME_MAX 26

typedef struct {
    bool   enabled;              /* main:beacon_enable: the regular beacons */
    int    interval_s;           /* main:beacon_interval_s */
    char   callsign[16];
    bool   has_station_position;
    double station_latitude, station_longitude;
    int    emergency_interval_s;
    int    emergency;            /* the code set, 0 none */
    bool   running;              /* beacons go out (the broadcast plane runs) */
    /* main:sos_recipients: the stations an SOS also goes to over UUCP or
     * NNCP, comma-separated station names */
    char   sos_recipients[RADIOD_API_SOS_RECIPIENTS_LEN];
} radiod_api_beacon;

int radiod_api_beacon_get(radiod_api_beacon *out);

/* Save the switch, the intervals, the callsign, the fixed position and the
 * SOS recipients (core.ini) and apply them; EINVAL for a callsign the beacon
 * cannot carry, a position out of range, an interval under its minimum or
 * a recipient list with anything but names and commas. */
int radiod_api_beacon_set(const radiod_api_beacon *in);

/* Set the emergency code (1..30) and send at once; 0 clears it (one beacon
 * with code 31).  EINVAL out of range, EDOWN when the plane is not running
 * (nothing would go out). */
int radiod_api_beacon_set_emergency(int code);

/* Send one beacon now; EDOWN when the plane is not running. */
int radiod_api_beacon_send_now(void);

/* The compact beacon this station would send now with code (0..31; 31 is
 * "emergency over"), for the SOS that also goes over UUCP or NNCP to
 * sos_recipients, with or without the broadcast plane.  Its length goes in
 * *len.  EINVAL for a code out of range or out too small, ENOENT when there
 * is no callsign or no position, ERANGE for a position the beacon cannot
 * carry. */
int radiod_api_beacon_frame(int code, uint8_t *out, size_t cap, size_t *len);

typedef struct {
    char   callsign[16];
    double latitude, longitude;
    int    emergency, fix;       /* the beacon's fix: 0 none, 1 2-D, 2 3-D, 3 set by hand */
    bool   has_altitude;
    int    altitude_m;
    double heard_at;             /* unix seconds */
} radiod_api_beacon_station;

/* The stations heard, newest first; returns how many (up to max). */
int radiod_api_beacon_stations(radiod_api_beacon_station *out, int max);

typedef struct {
    char     callsign[16];
    uint32_t frequency_hz;       /* 0 = unknown */
    char     grid[8];            /* "" = none */
    int      bandwidth_hz;       /* 0 = unknown */
    uint64_t services;           /* bit c: service code c heard (docs/BEACON-FORMAT.md §2) */
    double   heard_at;           /* unix seconds */
} radiod_api_beacon_gateway;

/* The gateways heard by their Mercury gateway beacons (layout 2), newest
 * first; returns how many (up to max). */
int radiod_api_beacon_gateways(radiod_api_beacon_gateway *out, int max);

/* ── the store-and-forward layer (api/internal/transport) ── */

typedef struct {
    char prefer[8];                  /* main:transport_prefer: "uucp" or "nncp" */
    char uucico_air_options[64];     /* main:uucico_air_options */
    char uucico_tcp_systems[256];    /* main:uucico_tcp_systems */
    bool     caller_enable;          /* main:caller_* (api/internal/caller) */
    uint32_t caller_central_interval_s;
    uint32_t caller_poll_s;
    uint32_t caller_retries;
    uint32_t caller_retry_interval_s;
    uint32_t caller_busy_hold_s;
} radiod_api_transport;

int radiod_api_transport_get(radiod_api_transport *out);

/* ── modem (mercury linked in) ── */

/* Mercury's last status JSON (its websocket's {"type":"status",...}) into
 * out; false when mercury is not running or has said nothing yet. */
bool radiod_api_modem_status(char *out, size_t out_len);

/* ── gps ── */

/* The station's own position and fix, read from gpsd's JSON socket when
 * main:gps_enable is set (see gps/gps.h).  fix is the spec's code: 0 none,
 * 2 2-D, 3 3-D.  latitude/longitude are valid only when has_position,
 * altitude only when has_altitude, time (unix seconds, UTC) only when
 * has_time. */
typedef struct {
    int      fix;             /* 0 none, 2 2d, 3 3d */
    bool     has_position;
    double   latitude, longitude;
    bool     has_altitude;
    double   altitude_m;
    bool     has_time;
    double   time;            /* unix seconds (UTC) */
} radiod_api_gps_fix;

/* The station's GPS logging settings (GpsSettings in api-rest.yaml).
 * email is set only when has_email.  Sending the position over the air is
 * the beacon's (radiod_api_beacon). */
typedef struct {
    bool     logging;
    int32_t  sample_interval_s;  /* >= 1 */
    int32_t  file_period_s;      /* >= 60 */
    bool     has_email;
    char     email[128];
} radiod_api_gps_settings;

typedef struct {
    radiod_api_gps_fix      fix;
    radiod_api_gps_settings settings;
} radiod_api_gps;

/* The latest fix and the settings; never blocks on gpsd. */
void radiod_api_gps_get(radiod_api_gps *out);

/* Now on the track's clock, unix milliseconds (gps_clock in gps/gps.h): the
 * clock this station's track points are stamped with. */
int64_t radiod_api_gps_clock_ms(void);

/* Apply the whole settings (all fields), validate the spec's ranges and
 * save to the configuration.  EINVAL outside the ranges. */
int radiod_api_gps_settings_set(const radiod_api_gps_settings *s);

/* Mercury's listen mode, its broadcast plane and chat (its host API,
 * vendor/mercury/host/mercury_host.h).  ENOTSUP while mercury is not running
 * in this daemon. */

/* The listen mode's name ("DATAC3") into out. */
int radiod_api_modem_listen_mode(char *out, size_t out_len);

/* Set the listen mode by name and save it (user.ini): EINVAL for a mode
 * mercury cannot switch to at run time, EBUSY while an ARQ session or a
 * broadcast holds the modem (radiod_api_modem_busy says which). */
int radiod_api_modem_set_listen_mode(const char *name);

/* What holds the modem: "arq", "broadcast", or "" into out. */
int radiod_api_modem_busy(char *out, size_t out_len);

/* Mercury's TX gain in dB (-20..20) and its spectrum feed, as its UI
 * commands set them; mercury saves them in its mercury.ini.  EINVAL out of
 * range. */
int radiod_api_modem_set_tx_gain(double db);
int radiod_api_modem_set_waterfall(bool on);

/* The chat lines after seq after (0: all mercury holds), oldest first, each
 * one JSON object of mercury's ({"seq","ts","ms","plane","dir","peer",
 * "text"}) and '\n', whole lines only (the rest on the next call), in out
 * (NUL-terminated); *last gets the seq of the last line, after if none.
 * Returns the bytes written, or an error (< 0). */
long radiod_api_modem_chat_since(uint64_t after, char *out, size_t out_len, uint64_t *last);

/* Send one chat line (at most 1024 bytes) on plane "arq" (ENOLINK with no
 * session up, EBUSY while its queue is full) or "broadcast" (one frame in
 * the listen mode: E2BIG when it does not fit; held while an ARQ session is
 * up). */
int radiod_api_modem_chat_send(const char *plane, const char *text);

/* ── to clients (hermes.v1), thread-safe, queue only ── */

int radiod_api_ws_send(long conn_id, const char *data, size_t len);
int radiod_api_ws_broadcast(const char *data, size_t len);
/* Close one connection with a WebSocket close code (1000-4999) and a reason
 * (at most 123 bytes), after the frames already queued for it. The server
 * then runs its close as for any other (HermesWSClose, PTT release). */
int radiod_api_ws_close(long conn_id, int code, const char *reason);

/* ── what Go answers an HTTP request with (HermesHTTP) ──
 * Every pointer malloc'd by Go (C.CString / C.CBytes), freed by C. */
typedef struct {
    int    status;
    char  *content_type;
    char  *extra_headers;         /* "Name: value\r\n" lines */
    char  *body;
    size_t body_len;
} radiod_api_http_out;

/* ── ALE (modem/ale_link.h) ── */

typedef struct {
    bool     running;            /* built in, ale:enable_ale on */
    uint8_t  mode;               /* 0 monitor, 1 listen, 2 scan (ALE_START_*) */
    char     state[16];          /* OFF, IDLE, SCANNING, CALLING, HANDSHAKE, LINKED, SOUNDING, ERROR;
                                  * with generation 4: IDLE, CAPTURED, LBT, CALLING, WAITING,
                                  * RINGING, CONFIRMING, ANSWERING, LINKED, TERMINATING, SOUNDING */
    char     self[16];
    char     peer[16];           /* "" for none */
    uint32_t frequency_hz;
    bool     usb;                /* else LSB */
    bool     transmitting;
    uint32_t link_seconds;
    uint8_t  votes;
    uint16_t channels;
    uint8_t  owner;              /* 0 none, 1 ALE, 2 ALE's channel (RADIO_OWNER_*) */
    uint8_t  handoff;            /* the link up now went to: 0 nothing, 1 voice, 2 data (ALE_HANDOFF_*) */
    int64_t  channel_heard_ms;   /* others last heard using the channel, ms since the epoch; 0 never */
    bool     auto_respond;
    uint64_t samples_dropped;
    uint8_t  generation;         /* whose state: 2 (2G), or 4 while 4G (WALE) has the channel */
    uint8_t  calls_generation;   /* ale:generation: the calls placed, 2 or 4 */
    station_call call;
    bool     voice_ready;
    bool     ending;
    bool     arq_active;
    bool     rade_sync;
    float    rade_snr_db;
    bool     call_waiting;       /* a call, 2G or 4G, waits for accept or reject */
} radiod_api_ale_state;

void radiod_api_ale_state_get(radiod_api_ale_state *out);

#define RADIOD_API_ALE_EVENT_PEER 16
#define RADIOD_API_ALE_EVENT_TEXT 96
typedef struct {
    uint64_t call_id;
    uint64_t seq;
    int64_t  time_ms;            /* since the epoch */
    uint8_t  kind;               /* 1 state, 2 call, 3 linked, 4 terminated, 5 amd, 6 channel, 100 word,
                                  * 101 sounding (text TIS or TWAS), 102 a 4G PDU heard */
    char     peer[RADIOD_API_ALE_EVENT_PEER];
    char     text[RADIOD_API_ALE_EVENT_TEXT];
    uint32_t frequency_hz;
    uint8_t  combined;           /* a word's: 0 the stock receiver, else K */
    uint8_t  preamble;           /* a word's: 0 DATA .. 7 REP */
    uint8_t  unanimous;
    uint8_t  generation;         /* 2 (2G) or 4 (4G, WALE) */
} radiod_api_ale_event;

/* Up to max events after seq `after`, oldest first; returns how many, or
 * RADIOD_API_ENOTSUP without ALE.  *last: the newest seq. */
int radiod_api_ale_events(uint64_t after, radiod_api_ale_event *out, int max, uint64_t *last);

/* The operator's actions.  RADIOD_API_OK, EBUSY (the state does not allow
 * it), EINVAL (address, text, mode; no self address or no channels to
 * scan), ENOTSUP (no ALE running). */
int radiod_api_ale_start(const char *mode);           /* "listen" or "scan" */
int radiod_api_ale_stop(void);
/* generation: "2g", "4g", or NULL or "" for ale:generation.  waveform: a
 * 4G call's or sounding's, "deep" or "fast", or NULL or "" for
 * ale:wale_waveform; RADIOD_API_EINVAL if given for a 2G one. */
int radiod_api_ale_call(const char *to, const char *amd, const char *generation,
                        const char *waveform, uint64_t *id);   /* amd may be NULL */
int radiod_api_ale_accept(uint64_t expected);
bool radiod_api_ale_wale_mapped(const char *peer);
size_t radiod_api_ale_history(station_call *out, size_t max);
int radiod_api_ale_reject(uint64_t expected);
int radiod_api_ale_terminate(uint64_t expected);
int radiod_api_ale_rank(const char *to, const char *waveform, wale_plan *out);
int radiod_api_ale_lqa(const char *to, const char *waveform, const wale_selection *channels, uint64_t *id);
int radiod_api_ale_sound(bool twas, const char *generation, const char *waveform);   /* TWAS: "here, not taking calls" */

/* ── station ── */

/* main:api_cors_origins as configured ("*", any, when unset; "" for none):
 * the origins whose pages may call /api/v2 cross-origin. Read once; valid
 * for the process. */
const char *radiod_api_cors_origins(void);
const char *radiod_api_version(void);

#endif /* RADIOD_API_H */
