/* ale_link - see ale_link.h.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _GNU_SOURCE
#include "ale_link.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "ale_engine.h"
#include "ale_handoff.h"
#include "ale_sounding.h"
#include "ale_survey.h"
#include "modem_audio.h"
#ifdef HAVE_MERCURY
#include "mercury_link.h"
#endif
#include "radio_backend.h"
#include "radiod_log.h"
#include "wale_audio.h"
#include "wale_link.h"
#include "wale_pdu.h"
#include "wale_rx.h"

#define LOG_C "ale"

_Static_assert(MODEM_AUDIO_RATE == ALE_ENGINE_RATE, "modem_audio and the ALE engine share a rate");
_Static_assert(ALE_COMBINE_MAX <= ALE_ENGINE_MAX_KS, "ale:combine holds no more K values than the engine takes");
_Static_assert(ALE_COMBINE_K_MIN >= 2 && ALE_COMBINE_K_MAX <= ALE_ENGINE_MAX_K, "ale:combine K values are ones the engine takes");
_Static_assert(ALE_MODE_USB == MODE_USB && ALE_MODE_LSB == MODE_LSB, "ALE's sidebands are radio.h's modes");
_Static_assert(WALE_AUDIO_RATE == MODEM_AUDIO_RATE, "WALE's audio is modem_audio's");
_Static_assert(ALE_WALE_DEEP == WALE_WAVEFORM_DEEP && ALE_WALE_FAST == WALE_WAVEFORM_FAST,
               "ale:wale_waveform's values are WALE's waveforms");

/* RX audio between the sink (the radio's audio thread) and the worker. */
#define ALE_RING_SECONDS     2
#define ALE_RING_SAMPLES     (ALE_ENGINE_RATE * ALE_RING_SECONDS)
/* The worker's period: it drives the link layer's timers and keeps the
 * transmitter fed (the engine keeps 200 ms queued ahead). */
#define ALE_WORKER_PERIOD_MS 5
/* Dropped audio is reported at most this often. */
#define ALE_DROP_LOG_MS      10000
/* Keyed this long with none of our audio leaving: the radio is released. A
 * CAT rig takes up to a second to key. */
#define ALE_TX_STALL_MS      3000
/* Samples the worker feeds the engine at a time. */
#define ALE_FEED_BLOCK       1024
/* How long an operator's action waits for the worker. */
#define ALE_CMD_TIMEOUT_MS   3000
#define MS_PER_S             1000
#define NS_PER_MS            1000000L
/* A caller's request for data (its AMD) holds for the link that follows
 * within this long: a call on a channel list takes well under a minute. */
#define ALE_DATA_ASK_FRESH_MS     120000
/* An asked-for end of a data link waits for the channel to be quiet this
 * long, longer than the gap between a Mercury frame and the other side's
 * answer, so ALE's terminate cuts neither. */
#define ALE_DATA_SETTLE_MS        10000
/* ALE's TX level on the sBitx. PC-ALE's tones peak at 0.30 of full scale
 * (ale_tool gen: 9759 of 32767), which the sBitx's TX chain reports as 0.34
 * of its full-scale tone: ALE sent 9.4 dB under the power set. 2.9 brings
 * the peak to the full-scale tone (0.87 of full scale here), so the power
 * set is ALE's too, as for every other mode. A Hamlib rig keeps PC-ALE's
 * level: there the audio drives the rig's own ALC, and the IC-7100 was
 * tested at it. */
#define ALE_TX_GAIN_SBITX         2.9
#define ALE_TX_CHUNK              256       /* samples scaled at a time */
#define PCM_MAX                   32767
/* PC-ALE's link idle (ALE_LINK_IDLE_S) while a link is Mercury's: ALE hears
 * no words of its own then, and radiod ends the link itself. */
#define ALE_DATA_LINK_IDLE_S      86400
/* An end of a data link the link layer refused (it was transmitting) is
 * tried again this often. */
#define ALE_DATA_END_RETRY_MS     1000
/* 4G (WALE): the receiver's input for one fed block, at its 9600 Hz. */
#define WALE_RX_BLOCK             (ALE_FEED_BLOCK * WALE_RX_RATE / WALE_AUDIO_RATE + 1)
/* A 4G transmission's peak, of full scale.  The sBitx: its full-scale tone
 * (ALE_TX_GAIN_SBITX's), so the power set is the peak, as for 2G.  A Hamlib
 * rig: PC-ALE's 2G peak, which the IC-7100 was tested at, so the rig's ALC
 * stays out of the 8PSK's peaks. */
#define WALE_TX_PEAK_SBITX        0.87
#define WALE_TX_PEAK_HAMLIB       0.30
/* Transmit audio kept queued ahead of what the radio has played (as PC-ALE's
 * TX_LEAD_SAMPLES: less than a Hamlib rig's 333 ms TX ring). */
#define WALE_TX_LEAD_SAMPLES      (WALE_AUDIO_RATE / 5)
/* After a retune, and after our own transmission, the radio's audio takes
 * this long to be the channel's (the synthesiser, the T/R switch, the
 * AGC): neither the activity detector nor the 4G receiver reads it. On the
 * bench a retune or the end of our TX otherwise reads as a busy channel. */
#define RX_SETTLE_MS              100
#define RX_SETTLE_SAMPLES         (WALE_AUDIO_RATE * RX_SETTLE_MS / MS_PER_S)
/* A capture probe heard holds the channel this long for its request: a
 * probe for 16 channels at the default dwell (784 ms x 18 = 14.1 s) and a
 * Deep request after it. */
#define WALE_CAPTURED_MS          16000
/* Channel file syntax. WALE_CHANNELS_MAX bounds the list in wale_plan. */
#define CHANNEL_LINE_MAX          256
#define CHANNEL_MODE_CHARS        7         /* "USB", "LSB" */
#define CHANNEL_MODE_FMT          "7"

static radio           *s_radio;
static int16_t          s_ring[ALE_RING_SAMPLES];
static _Atomic uint64_t s_head;          /* written by the sink */
static _Atomic uint64_t s_tail;          /* read by the worker */
static _Atomic uint64_t s_dropped;

static ale_engine     *s_engine;
static pthread_t       s_tid;
static _Atomic bool    s_run;
static bool            s_started;
static uint8_t         s_mode;           /* ALE_START_*, the worker's */

/* The operator's channel, put back when ALE releases the radio. */
static uint32_t        s_saved_hz;
static uint16_t        s_saved_mode;
static bool            s_saved_dv;
/* The operator's profile, and the one ALE's signals go out on: the same, but
 * on an sBitx on a voice profile (radio_ale_profile). ALE is on its own, and
 * for a voice link on the operator's (radio_follow). */
static uint32_t        s_home_profile;
static uint32_t        s_ale_profile;
static uint32_t        s_ale_saved_hz;   /* what s_ale_profile had, to put back */
static uint16_t        s_ale_saved_mode;
static bool            s_ale_saved_dv;
static bool            s_voice_link;     /* the link up now is for voice */
static bool            s_dv_by_ale;      /* RADEv2 switched on for a voice hand-off */
static bool            s_dv_wanted;      /* the link up now is for RADEv2 (radio_follow) */
/* Listen mode's channel: a call tries the channel list (PC-ALE calls on
 * each in turn), and the station comes back here after it. */
static uint32_t        s_listen_hz;

/* The link and what it was handed to (on the worker). */
static bool             s_link_up;           /* LINKED, and handed over */
static uint8_t          s_handoff;           /* ALE_HANDOFF_*, while s_link_up */
static bool             s_we_called;         /* the link in the making is our call */
static bool             s_call_data;         /* our call asked for data */
static int              s_call_voice;        /* our call asked for voice: ALE_AMD_VOICE_* */
static char             s_voice_from[ALE_ADDRESS_MAX + 1];  /* a caller that asked for voice */
static int              s_voice_from_mode;   /* ALE_AMD_VOICE_* */
static int64_t          s_voice_from_ms;
static ale_rx_activity  s_rx_activity;       /* a signal on the channel */
static int64_t          s_rx_heard_ms;       /* when it last was (monotonic ms); 0 never */
/* When others were last heard using the channel (wall ms; 0 never): ALE
 * words, or a signal over the noise, while this station is in no call or
 * link of its own and not transmitting. The caller's busy rule reads it. */
static int64_t          s_channel_heard_ms;

static bool wale_in_call(void);

/* Whether the link layer is in no call or link of its own. */
static bool link_layer_idle(void)
{
    if (wale_in_call())
        return false;
    if (!ale_engine_link_running(s_engine))
        return true;                            /* monitor: ALE has no calls */
    ale_link_state ls;
    ale_engine_link_get_state(s_engine, &ls);
    return !strcmp(ls.state, "IDLE") || !strcmp(ls.state, "SCANNING");
}
static char             s_data_from[ALE_ADDRESS_MAX + 1];   /* a caller that asked for data */
static int64_t          s_data_from_ms;
static ale_data_session s_data;
static bool             s_data_ending;       /* ALE's terminate is on its way */
static int64_t          s_data_end_tried_ms; /* when a refused terminate was tried */
static bool             s_answer_pending, s_reject_pending; /* PC-ALE decisions after the tick */
static ale_sounding_rx  s_soundings;         /* other stations' soundings, from the words */
static char             s_answer_peer[ALE_ADDRESS_MAX + 1];
/* The link up now (s_link_up): which ALE, with whom, where. */
static uint8_t          s_link_gen;          /* ALE_GENERATION_*; 0 none */
static char             s_link_peer[ALE_ADDRESS_MAX + 1];
static uint32_t         s_link_hz;

/* 4G: the receiver (always, as the 2G ones), the address table, and the
 * link layer (while the link layer runs and this station has an address). */
static wale_rx         *s_wrx;
static wale_resampler  *s_wres;
static wale_addr_table  s_wtab;
static bool             s_wtab_ok;
static uint16_t         s_wself;
static wale_link       *s_wale;
static struct
{
    int16_t *pcm;                   /* the transmission at 8 kHz */
    size_t   n, fed;
    bool     on;
} s_wtx;
/* our 4G call, over the channel list */
static struct
{
    bool     active;
    bool     retry;                 /* to try the next channel, from the worker */
    uint16_t to;
    uint8_t  traffic;
    uint32_t capture_ms;
    wale_plan plan; /* frozen for the whole call */
    unsigned attempt, left;
    char     text[ALE_AMD_MAX + 1]; /* the AMD sent with it, its hand-off tokens left out */
} s_wcall;
static struct
{
    uint32_t hz;
    uint8_t  mode;                  /* ALE_MODE_* */
    ale_survey survey;
} s_wchan[WALE_CHANNELS_MAX];
static unsigned         s_wchan_n;
static struct {
    ale_survey *channel;
    int64_t ready_ms;
    bool armed, decoded, activity, audio;
} s_dwell;
static uint32_t s_epoch;
/* Samples fed to the 4G receiver (at its 9600 Hz): a retune is placed among
 * them (wale_rx_retune). */
static uint64_t         s_wrx_fed;
static uint64_t         s_rx_fresh;     /* ring position: audio from here is the channel's */
static bool             s_rx_was_tx;

static bool own_tx(void);
static void wale_update_status(ale_link_status *st);
static bool wale_busy(void);
static void wale_link_up(void);
static void wale_link_down(void);

/* ── events ── */
static pthread_mutex_t    s_ev_mutex = PTHREAD_MUTEX_INITIALIZER;
static ale_link_event_rec s_ev[ALE_LINK_EVENTS_MAX];
static uint64_t           s_ev_seq;      /* the newest */

static int64_t wall_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (int64_t) t.tv_sec * MS_PER_S + t.tv_nsec / NS_PER_MS;
}

/* The monotonic clock in ms: radio:ptt_other_ms's, and (cut to 32 bits)
 * the engine's. */
static int64_t mono_ms64(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t) t.tv_sec * MS_PER_S + t.tv_nsec / NS_PER_MS;
}

static uint32_t mono_ms(void)
{
    return (uint32_t) mono_ms64();
}

/* Only the ALE worker writes the live call. Readers get a copy in the
 * ordinary status snapshot, or completed records under the same lock. */
static pthread_mutex_t s_st_mutex = PTHREAD_MUTEX_INITIALIZER;
static station_call s_call, s_history[STATION_CALL_HISTORY];
static uint64_t s_history_count, s_last_id;
static int64_t s_previous_lqa_ms;    /* latest link before the current sweep attempt */

size_t ale_link_history(station_call *out, size_t max)
{
    pthread_mutex_lock(&s_st_mutex);
    size_t n = max < STATION_CALL_HISTORY ? max : STATION_CALL_HISTORY;
    if (n > s_history_count)
        n = s_history_count;
    for (size_t i = 0; i < n; i++)
        out[i] = s_history[(s_history_count - 1 - i) % STATION_CALL_HISTORY];
    pthread_mutex_unlock(&s_st_mutex);
    return n;
}

static void finish_call(const char *why)
{
    if (!s_call.id)
        return;
    if (why)
        snprintf(s_call.reason, sizeof(s_call.reason), "%s", why);
    if (!s_call.reason[0])
        snprintf(s_call.reason, sizeof(s_call.reason), "%s", s_call.linked_ms ? "ended" : "no answer");
    s_call.ended_ms = wall_ms();
    if (s_call.lqa && !s_call.linked_ms)
        s_call.linked_ms = s_previous_lqa_ms;
    pthread_mutex_lock(&s_st_mutex);
    s_history[s_history_count++ % STATION_CALL_HISTORY] = s_call;
    pthread_mutex_unlock(&s_st_mutex);
    s_call = (station_call) {0};
}

static void start_call(const char *peer, uint8_t gen, bool incoming, uint8_t service, bool rade)
{
    finish_call("superseded");
    s_previous_lqa_ms = 0;
    const int64_t now = wall_ms();
    s_last_id = (uint64_t) now > s_last_id ? (uint64_t) now : s_last_id + 1;
    s_call = (station_call) { .id = s_last_id, .started_ms = now, .generation = gen,
                              .incoming = incoming, .service = service, .rade = rade };
    snprintf(s_call.peer, sizeof(s_call.peer), "%s", peer);
}

static void push_event(const ale_link_event_rec *in)
{
    pthread_mutex_lock(&s_ev_mutex);
    ale_link_event_rec *r = &s_ev[s_ev_seq % ALE_LINK_EVENTS_MAX];
    *r = *in;
    if (!r->generation)
        r->generation = ALE_GENERATION_2G;
    if (s_call.id && r->generation == s_call.generation &&
        (r->kind == ALE_EV_CALL || r->kind == ALE_EV_LINKED || r->kind == ALE_EV_TERMINATED ||
         r->kind == ALE_EV_STATE || (r->kind == ALE_EV_AMD && ale_address_same(s_call.peer, r->peer))))
    {
        r->call_id = s_call.id;
        if (r->kind == ALE_EV_TERMINATED && (!s_call.linked_ms || !s_call.reason[0]))
            snprintf(s_call.reason, sizeof(s_call.reason), "%s", r->text);
    }
    r->seq = ++s_ev_seq;
    r->time_ms = wall_ms();
    pthread_mutex_unlock(&s_ev_mutex);
}

size_t ale_link_events_since(uint64_t after, ale_link_event_rec *out, size_t max, uint64_t *last)
{
    size_t n = 0;
    pthread_mutex_lock(&s_ev_mutex);
    uint64_t oldest = s_ev_seq > ALE_LINK_EVENTS_MAX ? s_ev_seq - ALE_LINK_EVENTS_MAX + 1 : 1;
    for (uint64_t seq = after + 1 < oldest ? oldest : after + 1; seq <= s_ev_seq && n < max; seq++)
        out[n++] = s_ev[(seq - 1) % ALE_LINK_EVENTS_MAX];
    if (last)
        *last = s_ev_seq;
    pthread_mutex_unlock(&s_ev_mutex);
    return n;
}

/* ── status ── */
static ale_link_status s_st;

void ale_link_get_status(ale_link_status *out)
{
    pthread_mutex_lock(&s_st_mutex);
    *out = s_st;
    pthread_mutex_unlock(&s_st_mutex);
    out->samples_heard = atomic_load(&s_tail);
    out->samples_dropped = atomic_load(&s_dropped);
}

static void update_status(void)
{
    ale_link_state ls;
    ale_engine_link_get_state(s_engine, &ls);
    /* An engine can return to idle without a termination callback, e.g.
     * a failed handshake. A WALE retry across channels remains one call. */
    if (s_call.id && !s_link_up && !s_wcall.active && !wale_busy() &&
        (!strcmp(ls.state, "IDLE") || !strcmp(ls.state, "SCANNING") || !strcmp(ls.state, "OFF")))
        finish_call(NULL);
    pthread_mutex_lock(&s_st_mutex);
    s_st.mode = s_mode;
    snprintf(s_st.state, sizeof(s_st.state), "%s", ls.state);
    snprintf(s_st.self, sizeof(s_st.self), "%s", s_radio->ale_self);
    snprintf(s_st.peer, sizeof(s_st.peer), "%s", ls.peer);
    s_st.hz = s_mode == ALE_START_MONITOR ? s_radio->profiles[s_radio->profile_active_idx].freq : ls.hz;
    s_st.sideband = s_mode == ALE_START_MONITOR ? s_radio->profiles[s_radio->profile_active_idx].mode : ls.mode;
    s_st.transmitting = ls.transmitting;
    s_st.link_seconds = ls.link_seconds;
    s_st.votes = ls.votes;
    s_st.channels = ls.channels;
    s_st.owner = s_radio->owner;
    s_st.handoff = s_link_up ? s_handoff : ALE_HANDOFF_NONE;
    s_st.channel_heard_ms = s_channel_heard_ms;
    s_st.generation = ALE_GENERATION_2G;
    s_st.call_waiting = ls.call_waiting;    /* one from ale:answer is accepted before we get here */
    wale_update_status(&s_st);
    if (s_call.id && !s_call.linked_ms && s_st.hz)
        s_call.hz = s_st.hz;
    s_st.call = s_call;
    s_st.ending = s_link_up && (s_data_ending || s_data.end_asked);
    /* A timeout's LSU_Term ends a channel attempt, not the whole call.
     * The operator can still cancel the remaining attempts. */
    if (s_wale && (wale_link_state(s_wale) == WALE_TERMINATING ||
        (s_call.lqa && !s_call.incoming && wale_link_state(s_wale) == WALE_LINKED)))
        s_st.ending = !s_wcall.active;
    s_st.voice_ready = s_voice_link && s_st.owner == RADIO_OWNER_ALE_CHANNEL &&
                       !s_st.ending && !s_radio->swr_protection_enabled;
    s_st.arq_active = s_link_up && s_handoff == ALE_HANDOFF_DATA && s_data.arq_active;
    s_st.rade_sync = false;
    s_st.rade_snr_db = 0;
    if (s_voice_link && s_dv_by_ale && !own_tx())
    {
        int64_t last = s_radio->rade_sync_ms;
        if (last > s_data.up_ms && mono_ms64() - last < 1000)
        {
            s_st.rade_sync = true;
            s_st.rade_snr_db = s_radio->rade_snr_db;
        }
    }
    pthread_mutex_unlock(&s_st_mutex);
}

/* ── the engine's callbacks (on the worker) ── */

static const char *sounding_name(uint8_t preamble)
{
    return preamble == ALE_PREAMBLE_TWAS ? "TWAS" : "TIS";
}

/* Another station's sounding: an event, and the log. */
static void report_sounding(const ale_sounding *s)
{
    if (!strcmp(s->addr, s_radio->ale_self))
        return;                                 /* our own, heard back */
    if (ale_engine_link_running(s_engine))
    {
        ale_link_state ls;
        ale_engine_link_get_state(s_engine, &ls);
        if (strcmp(ls.state, "IDLE") && strcmp(ls.state, "SCANNING"))
            return;                             /* a call's conclusion: we are in it */
    }
    ale_link_event_rec r;
    memset(&r, 0, sizeof(r));
    r.kind = ALE_LINK_EV_SOUNDING;
    snprintf(r.peer, sizeof(r.peer), "%s", s->addr);
    snprintf(r.text, sizeof(r.text), "%s", sounding_name(s->preamble));
    r.unanimous = s->unanimous;
    pthread_mutex_lock(&s_st_mutex);
    r.hz = s_st.hz;
    pthread_mutex_unlock(&s_st_mutex);
    push_event(&r);
    HLOGI(LOG_C, "sounding from %s on %u Hz (%s: %s), %u/48 unanimous votes", s->addr, r.hz,
          sounding_name(s->preamble),
          s->preamble == ALE_PREAMBLE_TWAS ? "here, not taking calls" : "here, calls welcome",
          s->unanimous);
}

static void on_word(const ale_word_event *ev, void *user)
{
    (void) user;
    if (s_dwell.armed)
        s_dwell.decoded = true;
    ale_link_event_rec r;
    memset(&r, 0, sizeof(r));
    r.kind = ALE_LINK_EV_WORD;
    snprintf(r.peer, sizeof(r.peer), "%s", ev->text);
    r.combined = ev->combined;
    r.preamble = ev->preamble;
    r.unanimous = ev->unanimous;
    push_event(&r);
    if (!s_link_up && link_layer_idle())
        s_channel_heard_ms = wall_ms();         /* someone else's ALE */
    if (s_wale && !own_tx())
        wale_link_heard(s_wale, mono_ms64());   /* busy, for 4G's LBT */
    ale_sounding s;
    if (!ev->combined   /* the combining receivers repeat the stock one's words */
        && ale_sounding_word(&s_soundings, ev->preamble, ev->text, ev->unanimous, ev->end_sample, &s))
        report_sounding(&s);
    if (ev->combined)
        HLOGI(LOG_C, "%s %s: combining %u words, %u/48 unanimous votes, tone %.1f dB over the others",
              ale_preamble_name(ev->preamble), ev->text, ev->combined, ev->unanimous, ev->tone_snr_db);
    else
        HLOGI(LOG_C, "%s %s: stock receiver, %u/48 unanimous votes, %u corrected",
              ale_preamble_name(ev->preamble), ev->text, ev->unanimous, ev->fec_errors);
}

static bool can_serve(uint8_t traffic)
{
    const bool default_rade = s_radio->ale_handoff == ALE_HANDOFF_VOICE &&
                              s_radio->ale_voice_mode == ALE_VOICE_RADE;
    return s_radio->digital_voice_codec == DV_CODEC_RADEV2 || !ale_requires_rade(traffic, default_rade);
}

/* PC-ALE emits a call's AMD immediately before the alert. Use the same
 * service priority here and at handoff, including listed data callers. */
static uint8_t traffic_2g(const char *peer, bool outgoing)
{
    const int64_t now = mono_ms64();
    const bool they_asked = s_data_from[0] && ale_address_same(s_data_from, peer)
                            && now - s_data_from_ms < ALE_DATA_ASK_FRESH_MS;
    const int they_voice = s_voice_from[0] && ale_address_same(s_voice_from, peer)
                           && now - s_voice_from_ms < ALE_DATA_ASK_FRESH_MS ? s_voice_from_mode
                                                                             : ALE_AMD_VOICE_NONE;
    const int voice = outgoing ? s_call_voice : they_voice;
    const bool listed = !outgoing && voice == ALE_AMD_VOICE_NONE && ale_address_in_list(s_radio->ale_answer, peer);
    if (ale_handoff_is_data(outgoing && s_call_data, they_asked, listed))
        return WALE_TRAFFIC_MERCURY;
    if (voice == ALE_AMD_VOICE_RADE)
        return WALE_TRAFFIC_RADE;
    return voice == ALE_AMD_VOICE_SSB ? WALE_TRAFFIC_VOICE : WALE_TRAFFIC_NONE;
}

static void on_link_event(const ale_link_event *ev, void *user)
{
    (void) user;
    if (ev->kind == ALE_EV_STATUS)
    {
        HLOGD(LOG_C, "%s", ev->text);
        return;
    }
    ale_link_event_rec r;
    memset(&r, 0, sizeof(r));
    if (ev->kind == ALE_EV_CALL)
        start_call(ev->peer, ALE_GENERATION_2G, true, ALE_HANDOFF_NONE, false);
    r.kind = ev->kind;
    snprintf(r.peer, sizeof(r.peer), "%s", ev->peer);
    snprintf(r.text, sizeof(r.text), "%s", ev->text);
    r.hz = ev->hz;
    push_event(&r);
    switch (ev->kind)
    {
    case ALE_EV_STATE:      HLOGI(LOG_C, "state %s", ev->text); break;
    case ALE_EV_CALL:
    {
        s_we_called = s_call_data = false;  /* a call to us: ours, if any, is over */
        s_call_voice = ALE_AMD_VOICE_NONE;
        if (!can_serve(traffic_2g(ev->peer, false)))
        {
            s_reject_pending = true;
            HLOGI(LOG_C, "declining %s: RADEv2 unavailable", ev->peer);
            break;
        }
        bool listed = !s_radio->ale_auto_respond && ale_address_in_list(s_radio->ale_answer, ev->peer);
        HLOGI(LOG_C, "call from %s%s", ev->peer, s_radio->ale_auto_respond ? ""
              : listed ? " (in ale:answer: answering it)" : " (ale.accept answers it)");
        if (listed || (s_radio->ale_auto_respond && s_radio->digital_voice_codec != DV_CODEC_RADEV2))
        {
            s_answer_pending = true;        /* accepted after the tick */
            snprintf(s_answer_peer, sizeof(s_answer_peer), "%s", ev->peer);
        }
        break;
    }
    case ALE_EV_LINKED:     HLOGI(LOG_C, "linked with %s", ev->peer); break;
    case ALE_EV_TERMINATED: HLOGI(LOG_C, "link with %s ended: %s", ev->peer, ev->text); break;
    case ALE_EV_AMD:
        HLOGI(LOG_C, "AMD from %s: %s", ev->peer, ev->text);
        if (ale_amd_has_token(ev->text, ALE_TOKEN_DATA))
        {
            snprintf(s_data_from, sizeof(s_data_from), "%s", ev->peer);
            s_data_from_ms = mono_ms64();
        }
        if ((s_voice_from_mode = ale_amd_voice(ev->text)) != ALE_AMD_VOICE_NONE)
        {
            snprintf(s_voice_from, sizeof(s_voice_from), "%s", ev->peer);
            s_voice_from_ms = mono_ms64();
        }
        break;
    case ALE_EV_CHANNEL:    HLOGD(LOG_C, "tuned to %u Hz", ev->hz); break;
    default: break;
    }
}

/* ── the radio, as the engine drives it ── */

/* Everything captured up to now, and RX_SETTLE_MS more, is not the channel
 * as it is now: a retune, or our transmission over. The worker's thread. */
static void rx_restart(void)
{
    uint64_t head = atomic_load_explicit(&s_head, memory_order_acquire);
    uint64_t tail = atomic_load_explicit(&s_tail, memory_order_relaxed);
    s_rx_fresh = head + RX_SETTLE_SAMPLES;
    if (!s_wrx)
        return;
    /* what is still in the ring, and the settling, at the 4G receiver's
     * rate, past what it has had; and its input filter's delay */
    uint64_t ahead = (head - tail + RX_SETTLE_SAMPLES) * WALE_RX_RATE / WALE_AUDIO_RATE;
    wale_rx_retune(s_wrx, s_wrx_fed + ahead + (uint64_t) ceil(wale_resampler_delay(s_wres)));
}

/* Retunes timed (the scan dwell has to be longer than them). */
static uint32_t s_retunes, s_retune_max_ms, s_retune_sum_ms;

/* Finish only complete receive dwells. A call or a mode change discards
 * the partial observation. A missing meter still allows occupancy. */
static void end_dwell(bool complete)
{
    float db = 0;
    bool measured = scan_meter_close(&s_radio->ale_meter, &db);
    if (complete && s_dwell.armed && s_dwell.audio && !own_tx() && !s_call.id)
        ale_survey_record(s_dwell.channel, wall_ms(), s_dwell.decoded, s_dwell.activity, measured, db);
    memset(&s_dwell, 0, sizeof(s_dwell));
}

static void observe_dwell(void)
{
    if (!s_dwell.channel)
        return;
    if (s_mode != ALE_START_SCAN || own_tx() || s_call.id || s_link_up || s_wcall.active)
    {
        end_dwell(false);
        return;
    }
    if (!s_dwell.armed && mono_ms64() >= s_dwell.ready_ms)
    {
        if (++s_epoch == 0)
            ++s_epoch;
        scan_meter_arm(&s_radio->ale_meter, s_epoch);
        s_dwell.armed = true;
    }
}

static bool op_retune(uint32_t hz, uint8_t mode, void *user)
{
    (void) user;
    /* PC-ALE hops even on a one-channel list. A Deep PDU spans more
     * than one default dwell. Keep the receiver's timing when only the
     * survey interval changed, including when a weak probe was missed. */
    const radio_profile *p = &s_radio->profiles[s_radio->profile_active_idx];
    bool same = s_mode == ALE_START_SCAN && s_dwell.armed && !own_tx() &&
                !s_call.id && !s_link_up && !s_wcall.active && s_wchan_n == 1 &&
                s_dwell.channel == &s_wchan[0].survey && s_wchan[0].hz == hz &&
                s_wchan[0].mode == mode && p->freq == hz && p->mode == mode;
    end_dwell(s_mode == ALE_START_SCAN);
    if (same)
    {
        s_dwell.channel = &s_wchan[0].survey;
        s_dwell.ready_ms = mono_ms64();
        return true;
    }
    uint32_t t0 = mono_ms();
    bool ok = radio_backend_retune(s_radio, hz, mode == ALE_MODE_LSB ? MODE_LSB : MODE_USB);
    rx_restart();
    if (ok)
        for (unsigned i = 0; i < s_wchan_n; ++i)
            if (s_wchan[i].hz == hz && s_wchan[i].mode == mode)
            {
                s_dwell.channel = &s_wchan[i].survey;
                s_dwell.ready_ms = mono_ms64() + RX_SETTLE_MS;
                break;
            }
    uint32_t ms = mono_ms() - t0;
    s_retunes++;
    s_retune_sum_ms += ms;
    if (ms > s_retune_max_ms)
        s_retune_max_ms = ms;
    HLOGD(LOG_C, "tuned to %u Hz in %u ms%s", hz, ms, ok ? "" : " (failed)");
    return ok;
}

/* From ALE's profile to the operator's (home) or back, on the channel. */
static void change_profile(bool home)
{
    const uint32_t to = home ? s_home_profile : s_ale_profile;
    const radio_profile *p = &s_radio->profiles[s_radio->profile_active_idx];
    if (!radio_backend_borrow_profile(s_radio, to, p->freq, p->mode))
        HLOGE(LOG_C, "could not change to profile %u", to);
    else
        HLOGI(LOG_C, "on profile %u, %s", to, home ? "the operator's, to talk" : "for ALE's signals");
    rx_restart();
}

/* The profile and RADEv2 as the link up now wants them, switched when the
 * radio is not transmitting: the called station links with its own confirm
 * still going out, and ALE's termination ends the link before the radio has
 * unkeyed. On every turn of the worker, so a switch that had to wait is made
 * then. sending: ALE is about to transmit, which RADEv2 must not carry, nor
 * a voice profile. False when they are not yet as ALE's signals need them. */
static bool radio_follow(bool sending)
{
    const bool two = s_ale_profile != s_home_profile;
    const int where = !two ? ALE_DV_KEEP
                           : ale_dv_next(s_voice_link, s_radio->profile_active_idx == s_home_profile, sending,
                                         s_radio->txrx_state == IN_TX);
    if (where == ALE_DV_SWITCH_ON)
        change_profile(true);       /* before RADEv2 goes on there */
    const int step = ale_dv_next(s_dv_wanted, s_dv_by_ale, sending, s_radio->txrx_state == IN_TX);
    if (step != ALE_DV_KEEP)
    {
        const bool on = step == ALE_DV_SWITCH_ON;
        if (radio_backend_borrow_digital_voice(s_radio, on, s_radio->profile_active_idx))
        {
            s_dv_by_ale = on;
            HLOGI(LOG_C, "RADEv2 %s", on ? "on: the link is for it" : "off");
        }
    }
    if (where == ALE_DV_SWITCH_OFF)
        change_profile(false);      /* RADEv2 is off there by now */
    /* Never offer the microphone until the confirm has drained and the
     * requested profile and codec are in place, including deferred changes. */
    if (s_voice_link)
    {
        const bool ready = !sending && !s_data_ending && s_dv_wanted == s_dv_by_ale &&
                           s_radio->profile_active_idx == s_home_profile &&
                           radio_backend_get_digital_voice(s_radio, s_home_profile) == s_dv_wanted &&
                           (!own_tx() || s_radio->owner == RADIO_OWNER_ALE_CHANNEL);
        s_radio->owner = ready ? RADIO_OWNER_ALE_CHANNEL : RADIO_OWNER_ALE_FULL;
    }
    return !sending || (!s_dv_by_ale && (!two || s_radio->profile_active_idx == s_ale_profile));
}

static bool op_key(bool on, void *user)
{
    (void) user;
    if (!on)
    {
        modem_audio_tx_end();
        return true;
    }
    if (!radio_follow(true) || !modem_audio_tx_begin(ALE_LINK_PTT_ID))
    {
        HLOGW(LOG_C, "cannot key: another client holds PTT");
        return false;
    }
    return true;
}

static void op_tx_audio(const int16_t *pcm, size_t n, void *user)
{
    (void) user;
    if (s_radio->backend_kind == RADIO_BACKEND_HAMLIB)
    {
        modem_audio_tx_feed(pcm, n);
        return;
    }
    int16_t buf[ALE_TX_CHUNK];
    while (n)
    {
        size_t k = n < ALE_TX_CHUNK ? n : ALE_TX_CHUNK;
        for (size_t i = 0; i < k; i++)
        {
            double v = pcm[i] * ALE_TX_GAIN_SBITX;
            buf[i] = (int16_t) (v > PCM_MAX ? PCM_MAX : v < -PCM_MAX ? -PCM_MAX : v);
        }
        modem_audio_tx_feed(buf, k);
        pcm += k;
        n -= k;
    }
}

static uint64_t op_tx_played(void *user)
{
    (void) user;
    return modem_audio_tx_played();
}

/* ── taking and releasing the radio (on the worker) ── */

/* The operator's profile active again, and each profile on its own channel. */
static void give_back_profile(void)
{
    if (s_ale_profile == s_home_profile)
    {
        radio_backend_retune(s_radio, s_saved_hz, s_saved_mode);
        return;
    }
    radio_backend_borrow_profile(s_radio, s_home_profile, s_saved_hz, s_saved_mode);
    s_radio->profiles[s_ale_profile].freq = s_ale_saved_hz;
    s_radio->profiles[s_ale_profile].mode = s_ale_saved_mode;
    if (s_ale_saved_dv)
        radio_backend_borrow_digital_voice(s_radio, true, s_ale_profile);
    s_ale_profile = s_home_profile;
}

static int take_radio(uint8_t mode)
{
    if (!ale_address_valid(s_radio->ale_self))
    {
        HLOGE(LOG_C, "ale:self_address \"%s\" is not an ALE address (1-15 of A-Z 0-9 @ ?)",
              s_radio->ale_self);
        return ALE_LINK_EINVAL;
    }
    const uint32_t signals = radio_ale_profile(s_radio);
    if (signals == RADIO_NO_PROFILE)
    {
        HLOGE(LOG_C, "not started: profile %u is for voice, and no profile is for data (operating_mode 1), "
                     "which ALE's signals need", s_radio->profile_active_idx);
        return ALE_LINK_EINVAL;
    }
    if (!radio_backend_claim_ale(s_radio))
        return ALE_LINK_EBUSY;
    radio_profile *p = &s_radio->profiles[s_radio->profile_active_idx];
    s_home_profile = s_radio->profile_active_idx;
    s_ale_profile = signals;
    s_ale_saved_hz = s_radio->profiles[signals].freq;
    s_ale_saved_mode = s_radio->profiles[signals].mode;
    s_ale_saved_dv = signals != s_home_profile && radio_backend_get_digital_voice(s_radio, signals);
    if (s_ale_saved_dv)
        radio_backend_borrow_digital_voice(s_radio, false, signals);
    s_voice_link = false;
    s_saved_hz = p->freq;
    s_saved_mode = p->mode;
    s_saved_dv = radio_backend_get_digital_voice(s_radio, s_radio->profile_active_idx);
    if (s_saved_dv)
        radio_backend_borrow_digital_voice(s_radio, false, s_radio->profile_active_idx);

    /* ALE signals in USB (channels in ale:channel_file may say otherwise) */
    uint8_t side = ALE_MODE_USB;
    ale_link_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.self, sizeof(cfg.self), "%s", s_radio->ale_self);
    cfg.channel_file = s_radio->ale_channel_file;
    cfg.lqa_file = s_radio->ale_lqa_file;
    cfg.lqa_max_age_h = s_radio->ale_lqa_max_age_h;
    cfg.scan_dwell_ms = s_radio->ale_scan_dwell_ms;
    /* With a different codec the host must inspect AMD before auto-answer. */
    cfg.manual_accept = !s_radio->ale_auto_respond || s_radio->digital_voice_codec != DV_CODEC_RADEV2;
    cfg.accept_timeout_ms = s_radio->ale_accept_timeout_s * MS_PER_S;
    cfg.auto_sounding = s_radio->ale_auto_sounding;
    cfg.auto_sounding_twas = s_radio->ale_sounding_twas;
    cfg.tx_tail_ms = s_radio->ale_tx_tail_ms;
    cfg.start_hz = s_saved_hz;
    cfg.start_mode = side;
    ale_radio_ops ops = { op_retune, op_key, op_tx_audio, op_tx_played, NULL };
    radio_backend_retune(s_radio, s_saved_hz, side == ALE_MODE_LSB ? MODE_LSB : MODE_USB);
    if (s_ale_profile != s_home_profile)
        change_profile(false);
    ale_engine_set_stock(s_engine, 1);            /* the link needs every word */
    if (ale_engine_link_start(s_engine, &cfg, &ops, on_link_event, NULL) != 0)
    {
        give_back_profile();
        s_radio->owner = RADIO_OWNER_NONE;
        return ALE_LINK_EINVAL;
    }
    s_listen_hz = s_saved_hz;
    wale_link_up();
    if (mode == ALE_START_SCAN && !ale_engine_scan(s_engine))
    {
        HLOGW(LOG_C, "no channels to scan in %s; listening on %u Hz", s_radio->ale_channel_file, s_saved_hz);
        mode = ALE_START_LISTEN;
    }
    s_mode = mode;
    HLOGI(LOG_C, "%s as %s; the radio is ALE's until ale.stop",
          mode == ALE_START_SCAN ? "scanning" : "listening", s_radio->ale_self);
    return ALE_LINK_OK;
}

static void release_radio(const char *why)
{
    if (!ale_engine_link_running(s_engine))
        return;
    finish_call(why);
    end_dwell(false);
    wale_link_down();
    ale_engine_link_stop(s_engine);
    if (s_retunes)
        HLOGI(LOG_C, "%u retunes, %u ms on average, %u ms at most", s_retunes,
              s_retune_sum_ms / s_retunes, s_retune_max_ms);
    s_retunes = s_retune_sum_ms = s_retune_max_ms = 0;
    modem_audio_tx_unkey_by(ALE_LINK_PTT_ID, "ALE stopped");
    s_dv_wanted = s_voice_link = false;
    give_back_profile();
    radio_follow(false);            /* refused while another client transmits: then from the worker */
    s_radio->owner = RADIO_OWNER_NONE;
    if (s_saved_dv && radio_backend_borrow_digital_voice(s_radio, true, s_radio->profile_active_idx))
        s_dv_by_ale = false;        /* the operator's, not ours to switch off */
    ale_engine_set_stock(s_engine, s_radio->ale_stock_receiver);
    s_link_up = s_we_called = s_call_data = s_data_ending = s_answer_pending = s_reject_pending = false;
    s_link_gen = 0;
    s_link_peer[0] = '\0';
    s_call_voice = ALE_AMD_VOICE_NONE;
    s_voice_from[0] = '\0';
    s_handoff = ALE_HANDOFF_NONE;
    s_data_from[0] = '\0';
    s_mode = ALE_START_MONITOR;
    HLOGI(LOG_C, "%s: the radio is back on %u Hz %s", why, s_saved_hz,
          s_saved_mode == MODE_LSB ? "LSB" : s_saved_mode == MODE_USB ? "USB" : "(its mode)");
}

/* PC-ALE scans after a sounding whatever it did before, and a call may end
 * on another channel of the list: a station that only listens goes back to
 * listening, on its own channel. */
static void keep_listening(void)
{
    if (s_mode != ALE_START_LISTEN)
        return;
    ale_link_state ls;
    ale_engine_link_get_state(s_engine, &ls);
    if (!strcmp(ls.state, "SCANNING"))
        ale_engine_listen(s_engine);
    else if (!strcmp(ls.state, "IDLE") && ls.hz != s_listen_hz
             && ale_engine_tune(s_engine, s_listen_hz, ALE_MODE_USB))
        HLOGI(LOG_C, "back on %u Hz", s_listen_hz);
}

/* End the link up now: PC-ALE's or WALE's. */
static bool end_link(void)
{
    /* A voice hang-up needs the channel for the termination packet.
     * Leave the call up if the operator is still speaking. */
    if (s_voice_link && !radio_backend_reclaim_ale_voice(s_radio))
        return false;
    if (s_link_gen == ALE_GENERATION_4G)
        return s_wale && wale_link_terminate(s_wale, mono_ms64());
    return ale_engine_terminate(s_engine);
}

/* A link just up: to voice or data (others may key on the channel), or
 * nothing.  why: whose call, and what it asked for, for the log. */
static void begin_handoff(uint8_t generation, uint8_t handoff, bool rade, const char *peer,
                          uint32_t hz, const char *why)
{
    if (!s_call.id)
        start_call(peer, generation, !s_we_called, handoff, rade);
    s_call.hz = hz;
    s_call.linked_ms = wall_ms();
    s_call.service = handoff;
    s_call.rade = rade;
    s_call.reason[0] = 0;
    s_link_up = true;
    s_link_gen = generation;
    s_handoff = handoff;
    snprintf(s_link_peer, sizeof(s_link_peer), "%s", peer);
    s_link_hz = hz;
    const int64_t now = mono_ms64();
    ale_data_begin(&s_data, now);
    s_data_ending = false;
    s_data_end_tried_ms = 0;
    s_rx_heard_ms = 0;
    if (handoff == ALE_HANDOFF_NONE)
    {
        HLOGI(LOG_C, "linked with %s on %u Hz (%s): ALE keeps the radio", peer, hz, why);
        return;
    }
    /* ALE hears no words of its own meanwhile: radiod ends the link */
    if (generation == ALE_GENERATION_2G)
        ale_engine_set_link_idle_s(s_engine, ALE_DATA_LINK_IDLE_S);
    if (handoff == ALE_HANDOFF_DATA)
    {
        s_radio->owner = RADIO_OWNER_ALE_DATA;
        HLOGI(LOG_C, "data on %u Hz with %s (%s): the channel is Mercury's until the session ends",
              hz, peer, why);
        return;
    }
    /* a voice link: it stays up while anyone talks (watch_voice) */
    s_voice_link = true;
    s_dv_wanted = rade;
    radio_follow(false);
    HLOGI(LOG_C, "voice on %u Hz with %s (%s, %s)", hz, peer, rade ? "RADEv2" : "SSB", why);
}

/* A PC-ALE link just up. */
static void hand_over(const ale_link_state *ls)
{
    const uint8_t traffic = traffic_2g(ls->peer, s_we_called);
    const uint8_t handoff = traffic == WALE_TRAFFIC_MERCURY ? ALE_HANDOFF_DATA
                          : traffic == WALE_TRAFFIC_NONE ? s_radio->ale_handoff : ALE_HANDOFF_VOICE;
    const bool rade = ale_requires_rade(traffic, s_radio->ale_voice_mode == ALE_VOICE_RADE);
    begin_handoff(ALE_GENERATION_2G, handoff, rade, ls->peer, ls->hz,
                  traffic == WALE_TRAFFIC_NONE ? "ale:handoff" : s_we_called ? "we called" : "they called");
}

/* A voice link: ended when nobody has keyed here and nothing was heard for
 * ale:voice_idle_timeout_s (the peer's hang-up ends it sooner, with its
 * termination). */
static void watch_voice(void)
{
    const uint32_t idle_ms = s_radio->ale_voice_idle_timeout_s * MS_PER_S;
    const ale_data_limits lim = { .start_timeout_ms = idle_ms, .idle_timeout_ms = idle_ms,
                                  .settle_ms = 0 };
    int64_t last = atomic_load(&s_radio->ptt_other_ms);
    if (s_rx_heard_ms > last)
        last = s_rx_heard_ms;
    int action = ale_data_check(&s_data, &lim, mono_ms64(), atomic_load(&s_radio->ptt_other_keyed), last);
    if (action == ALE_DATA_GO_ON || s_data_ending)
        return;
    if (end_link())
    {
        s_data_ending = true;
        snprintf(s_call.reason, sizeof(s_call.reason), "voice idle timeout");
        HLOGI(LOG_C, "ending the voice link with %s: nobody keyed or was heard for %u s", s_link_peer,
              s_radio->ale_voice_idle_timeout_s);
    }
}

/* A data link: ended once its session is over (ale_handoff.h). */
static void watch_data(void)
{
    int64_t now = mono_ms64();
    if (s_data_ending || now - s_data_end_tried_ms < ALE_DATA_END_RETRY_MS)
        return;
    const ale_data_limits lim = {
        .start_timeout_ms = s_radio->ale_data_start_timeout_s * MS_PER_S,
        .idle_timeout_ms = s_radio->ale_data_idle_timeout_s * MS_PER_S,
        .settle_ms = ALE_DATA_SETTLE_MS,
    };
#ifdef HAVE_MERCURY
    /* External RTP Mercury has no session callback. Keep its PTT fallback. */
    char reason[32];
    ale_data_arq(&s_data, mercury_link_busy(reason, sizeof(reason)) == 0 && !strcmp(reason, "arq"), now);
#endif
    int action = ale_data_check(&s_data, &lim, now, atomic_load(&s_radio->ptt_other_keyed),
                                atomic_load(&s_radio->ptt_other_ms));
    if (action == ALE_DATA_GO_ON)
        return;
    if (!end_link())
    {
        if (!s_data_end_tried_ms)
            HLOGW(LOG_C, "could not end the link with %s yet: trying again", s_link_peer);
        s_data_end_tried_ms = now;
        return;
    }
    s_data_ending = true;
    snprintf(s_call.reason, sizeof(s_call.reason), "%s", ale_data_end_reason(action));
    HLOGI(LOG_C, "ending the link with %s: %s", s_link_peer, ale_data_end_reason(action));
}

/* A 4G link handed to nothing: PC-ALE's would end with no ALE word for
 * ALE_LINK_IDLE_S (G.5.5.11.4's t_activity, Table G-II, is the same 30 s);
 * a 4G one hears no words of its own, so it ends after that long. */
static void watch_idle_4g(void)
{
    if (s_data_ending || mono_ms64() - s_data.up_ms < (int64_t) ALE_LINK_IDLE_S * MS_PER_S)
        return;
    if (end_link())
    {
        s_data_ending = true;
        HLOGI(LOG_C, "ending the link with %s: nothing for %u s", s_link_peer, ALE_LINK_IDLE_S);
    }
}

static void watch_link(void)
{
    if (s_handoff == ALE_HANDOFF_DATA)
        watch_data();
    else if (s_handoff == ALE_HANDOFF_VOICE)
        watch_voice();
    else if (s_link_gen == ALE_GENERATION_4G)
        watch_idle_4g();
}

/* The link is down: back to ALE alone. */
static void take_back(void)
{
    s_radio->owner = RADIO_OWNER_ALE_FULL;
    s_dv_wanted = s_voice_link = false;
    radio_follow(false);
    if (s_handoff != ALE_HANDOFF_NONE)
    {
        if (s_link_gen == ALE_GENERATION_2G)
            ale_engine_set_link_idle_s(s_engine, ALE_LINK_IDLE_S);
        HLOGI(LOG_C, "%s link over after %.0f s; ALE has the radio again",
              s_handoff == ALE_HANDOFF_DATA ? "data" : "voice",
              (double) (mono_ms64() - s_data.up_ms) / MS_PER_S);
    }
    s_link_up = s_we_called = s_call_data = s_data_ending = false;
    s_link_gen = 0;
    s_link_peer[0] = '\0';
    s_call_voice = ALE_AMD_VOICE_NONE;
    s_handoff = ALE_HANDOFF_NONE;
    s_data_from[0] = s_voice_from[0] = '\0';
}

static void follow_handoff(void)
{
    if (s_mode == ALE_START_MONITOR)
        return;
    if (s_link_up && s_link_gen == ALE_GENERATION_4G)
    {
        watch_link();               /* WALE's events start and end it */
        return;
    }
    ale_link_state ls;
    ale_engine_link_get_state(s_engine, &ls);
    bool linked = !strcmp(ls.state, "LINKED");
    if (linked && !s_link_up && !ls.transmitting)
        hand_over(&ls);
    else if (linked && s_link_up)
        watch_link();
    else if (!linked && s_link_up)
        take_back();
}

/* Resolve the alert after PC-ALE has finished the tick that delivered AMD. */
static void decide_2g_call(void)
{
    if (s_reject_pending)
    {
        s_reject_pending = s_answer_pending = false;
        s_data_from[0] = s_voice_from[0] = '\0';
        /* reject sends TWAS. An unsupported request gets no automatic TX. */
        if (ale_engine_cancel(s_engine, s_mode == ALE_START_SCAN))
            finish_call("RADEv2 unavailable");
        return;
    }
    if (!s_answer_pending)
        return;
    s_answer_pending = false;
    if (ale_engine_accept(s_engine))
        HLOGI(LOG_C, "answered %s automatically", s_answer_peer);
    else
        HLOGW(LOG_C, "could not answer %s: the call is gone", s_answer_peer);
}

/* ── 4G (WALE) ── */

static void wname(uint16_t addr, char *out, size_t len)
{
    wale_addr_text(&s_wtab, addr, out, len);
}

static const char *waveform_name(int w)
{
    return w == WALE_WAVEFORM_FAST ? "Fast" : "Deep";
}

static const char *traffic_name(uint8_t t)
{
    switch (t)
    {
    case WALE_TRAFFIC_NONE:    return "no traffic";
    case WALE_TRAFFIC_VOICE:   return "voice (SSB)";
    case WALE_TRAFFIC_MERCURY: return "data (Mercury)";
    case WALE_TRAFFIC_RADE:    return "voice (RADEv2)";
    case WALE_TRAFFIC_LQA:     return "an LQA exchange";
    default:                   return "other traffic";
    }
}

/* The traffic a call's AMD tokens ask for (the 2G call's, ale_handoff.h). */
static uint8_t traffic_of_amd(const char *amd)
{
    if (ale_amd_has_token(amd, ALE_TOKEN_DATA))
        return WALE_TRAFFIC_MERCURY;
    switch (ale_amd_voice(amd))
    {
    case ALE_AMD_VOICE_SSB:  return WALE_TRAFFIC_VOICE;
    case ALE_AMD_VOICE_RADE: return WALE_TRAFFIC_RADE;
    default:                 return WALE_TRAFFIC_NONE;
    }
}

/* What the receivers hear now is not the channel: we transmit. */
static bool own_tx(void)
{
    return s_wtx.on || s_radio->txrx_state == IN_TX;
}

static uint32_t channel_hz(void)
{
    if (ale_engine_link_running(s_engine))
    {
        ale_link_state ls;
        ale_engine_link_get_state(s_engine, &ls);
        return ls.hz;
    }
    return s_radio->profiles[s_radio->profile_active_idx].freq;
}

static void report_wale_pdu(const wale_rx_event *ev)
{
    ale_link_event_rec r;
    memset(&r, 0, sizeof(r));
    r.kind = ALE_LINK_EV_WALE;
    r.generation = ALE_GENERATION_4G;
    r.hz = channel_hz();
    wale_lsu l;
    wale_msg_pdu m;
    wale_msg_hdr h;
    if (wale_msg_parse(ev->pdu, &m))
    {
        snprintf(r.text, sizeof(r.text), "%s message PDU, %u to come (%s, %.0f dB)",
                 m.proto == WALE_PROTO_TEXT ? "a text" : "a binary", (unsigned) m.countdown,
                 waveform_name(ev->waveform), ev->snr_db);
        push_event(&r);
        HLOGD(LOG_C, "4G %s", r.text);
        return;
    }
    if (wale_msg_hdr_parse(ev->pdu, &h))
    {
        char from[ALE_ADDRESS_MAX + 1], to[ALE_ADDRESS_MAX + 1];
        wname(h.sender, from, sizeof(from));
        wname(h.recipient, to, sizeof(to));
        snprintf(r.peer, sizeof(r.peer), "%s", from);
        if (h.sender != s_wself)
            ale_engine_record_rx(s_engine, from, r.hz, ev->snr_db, wall_ms());
        snprintf(r.text, sizeof(r.text), "Msg_Hdr to %s (%s, %.0f dB)", to, waveform_name(ev->waveform), ev->snr_db);
        push_event(&r);
        HLOGI(LOG_C, "4G from %s: %s", r.peer, r.text);
        return;
    }
    if (!wale_lsu_parse(ev->pdu, &l))
    {
        snprintf(r.text, sizeof(r.text), "a PDU of protocol %u (%s, %.0f dB)",
                 (unsigned) (ev->pdu[0] >> WALE_PDU_PROTO_SHIFT), waveform_name(ev->waveform), ev->snr_db);
        push_event(&r);
        HLOGI(LOG_C, "4G %s", r.text);
        return;
    }
    char from[ALE_ADDRESS_MAX + 1], to[ALE_ADDRESS_MAX + 1];
    wname(l.caller, from, sizeof(from));
    wname(l.called, to, sizeof(to));
    /* who sent it: a confirm comes from the station called; a termination
     * carries the link's addresses whichever end sends it (its caller is
     * reported) */
    snprintf(r.peer, sizeof(r.peer), "%s", l.type == WALE_LSU_CONF ? to : from);
    /* A termination does not identify which end transmitted. Never
     * attribute it to the caller, or fold a peer's SNR into local RX. */
    if (l.type != WALE_LSU_TERM && (l.type == WALE_LSU_CONF ? l.called : l.caller) != s_wself)
        ale_engine_record_rx(s_engine, r.peer, r.hz, ev->snr_db, wall_ms());
    switch (l.type)
    {
    case WALE_LSU_REQ:
    case WALE_LSU_REQ1:
        snprintf(r.text, sizeof(r.text), "%s to %s for %s", wale_lsu_name(l.type), to, traffic_name(l.code));
        break;
    case WALE_LSU_CONF:
        snprintf(r.text, sizeof(r.text), "%s to %s, heard at %d dB", wale_lsu_name(l.type), from,
                 wale_snr_db(l.code));
        break;
    case WALE_LSU_TERM:
        snprintf(r.text, sizeof(r.text), "%s %s-%s, %s", wale_lsu_name(l.type), from, to,
                 wale_reason_name(l.code));
        break;
    default:
        snprintf(r.text, sizeof(r.text), "%s, status %u", wale_lsu_name(l.type), l.code);
        break;
    }
    size_t len = strlen(r.text);
    snprintf(r.text + len, sizeof(r.text) - len, " (%s, %.0f dB)", waveform_name(ev->waveform), ev->snr_db);
    push_event(&r);
    if (l.type == WALE_LSU_TERM)
        HLOGI(LOG_C, "4G heard %s", r.text);
    else
        HLOGI(LOG_C, "4G from %s: %s", r.peer, r.text);
}

static void on_wale_rx(const wale_rx_event *ev, void *user)
{
    (void) user;
    /* Nothing found before the last retune is reported (wale_rx_retune),
     * but a Deep PDU's sample is its preamble's start, which may be from
     * before it: a reply that began before our radio was back on receive,
     * read from its shared part on. */
    if (own_tx())
        return;
    if (s_dwell.armed)
        s_dwell.decoded = true;
    if (!s_link_up && link_layer_idle())
        s_channel_heard_ms = wall_ms();         /* someone else's 4G */
    if (ev->kind == WALE_RX_PROBE)
        HLOGI(LOG_C, "4G capture probe on %u Hz", channel_hz());   /* (its offset and SNR are not measured) */
    else if (!ev->crc_ok)
        HLOGD(LOG_C, "4G %s PDU %u failed its CRC", waveform_name(ev->waveform), ev->index);
    else
        report_wale_pdu(ev);
    if (s_wale)
        wale_link_rx(s_wale, ev, mono_ms64());
}

/* Feed the 4G receiver one block of RX audio. */
static void wale_feed(const int16_t *pcm, size_t n)
{
    static float in[ALE_FEED_BLOCK], out[WALE_RX_BLOCK];
    for (size_t i = 0; i < n; i++)
        in[i] = (float) pcm[i] / PCM_MAX;
    size_t m = wale_resample(s_wres, in, n, out, WALE_RX_BLOCK);
    wale_rx_feed(s_wrx, out, m);
    s_wrx_fed += m;
}

static void wale_tx_clear(void)
{
    free(s_wtx.pcm);
    memset(&s_wtx, 0, sizeof(s_wtx));
}

static void wale_tx_finish(void)
{
    wale_tx_clear();
    if (s_wale)
        wale_link_tx_done(s_wale, mono_ms64());
}

/* Abort our request without leaving a peer that may have decoded it
 * waiting for traffic. During the probe we can stop locally. Once any
 * request audio has gone to the radio, terminate as in WAITING, even
 * if we cut an appended message short. */
static bool wale_terminate(void)
{
    if (wale_link_state(s_wale) == WALE_CALLING)
    {
        const uint64_t probe = (uint64_t) wale_capture_blocks_for(s_wcall.capture_ms)
                               * WALE_CAPTURE_BLOCK_MS * WALE_AUDIO_RATE / MS_PER_S;
        const bool sent = s_wtx.fed > probe;
        modem_audio_tx_unkey_by(ALE_LINK_PTT_ID, "cancelled");
        wale_tx_clear();
        if (sent)
            wale_link_tx_done(s_wale, mono_ms64());
    }
    if (!wale_link_terminate(s_wale, mono_ms64()))
        return false;
    s_wcall.active = s_wcall.retry = false;
    return true;
}

/* Keep the radio fed WALE_TX_LEAD_SAMPLES ahead; done once all has played. */
static void wale_tx_pump(void)
{
    if (!s_wtx.on)
        return;
    if (!modem_audio_tx_keyed_by(ALE_LINK_PTT_ID))
    {
        HLOGW(LOG_C, "4G: the transmission was cut short");
        wale_tx_finish();
        return;
    }
    uint64_t played = modem_audio_tx_played();
    uint64_t ahead = s_wtx.fed - (played < s_wtx.fed ? played : s_wtx.fed);
    if (ahead < WALE_TX_LEAD_SAMPLES && s_wtx.fed < s_wtx.n)
    {
        size_t k = WALE_TX_LEAD_SAMPLES - (size_t) ahead;
        if (k > s_wtx.n - s_wtx.fed)
            k = s_wtx.n - s_wtx.fed;
        if (k == s_wtx.n - s_wtx.fed)
            modem_audio_tx_feed_last(s_wtx.pcm + s_wtx.fed, k);
        else
            modem_audio_tx_feed(s_wtx.pcm + s_wtx.fed, k);
        s_wtx.fed += k;
    }
    if (s_wtx.fed == s_wtx.n && played >= s_wtx.n)
    {
        modem_audio_tx_end();       /* modem_audio_tx_poll unkeys */
        wale_tx_finish();
    }
}

static bool wale_transmit(const wale_tx_opts *o, const uint8_t (*pdus)[WALE_PDU_OCTETS], size_t n, void *user)
{
    (void) user;
    if (s_wtx.on)
        return false;
    double peak = s_radio->backend_kind == RADIO_BACKEND_HAMLIB ? WALE_TX_PEAK_HAMLIB : WALE_TX_PEAK_SBITX;
    size_t len;
    int16_t *pcm = wale_render_8k(o, pdus, n, peak, s_radio->ale_tx_tail_ms, &len);
    if (!pcm)
    {
        HLOGE(LOG_C, "4G: cannot render a transmission");
        return false;
    }
    if (!radio_follow(true) || !modem_audio_tx_begin(ALE_LINK_PTT_ID))
    {
        free(pcm);
        HLOGW(LOG_C, "4G: cannot key: another client holds PTT");
        return false;
    }
    s_wtx.pcm = pcm;
    s_wtx.n = len;
    s_wtx.fed = 0;
    s_wtx.on = true;
    wale_lsu l;
    char from[ALE_ADDRESS_MAX + 1] = "", to[ALE_ADDRESS_MAX + 1] = "";
    if (wale_lsu_parse(pdus[0], &l))
    {
        wname(l.caller, from, sizeof(from));
        wname(l.called, to, sizeof(to));
    }
    HLOGI(LOG_C, "4G: sending %s %s%s%s on %u Hz, %s WALE, %.1f s%s", wale_lsu_name(l.type), from,
          l.type == WALE_LSU_STATUS ? "" : "-", l.type == WALE_LSU_STATUS ? "" : to, channel_hz(),
          waveform_name(o->waveform), (double) len / WALE_AUDIO_RATE,
          o->capture_blocks ? " with its capture probe" : "");
    wale_tx_pump();
    return true;
}

/* A call for us, as a 2G one: answered at once with ale:auto_respond or a
 * caller in ale:answer, else it rings for ale.accept or ale.reject; and
 * only while PC-ALE is in no call of its own (it is held from here). */
static wale_answer wale_accept(uint16_t caller, uint8_t traffic, void *user)
{
    (void) user;
    if (!can_serve(traffic))
    {
        HLOGI(LOG_C, "4G: declining %u: RADEv2 unavailable", caller);
        return WALE_ANSWER_NO;
    }
    if (s_link_up || !ale_engine_hold(s_engine, true))
        return WALE_ANSWER_NO;
    const char *name = wale_name_of(&s_wtab, caller);
    if (s_radio->ale_auto_respond || (name && ale_address_in_list(s_radio->ale_answer, name)))
        return WALE_ANSWER_YES;
    return WALE_ANSWER_ASK;
}

/* A refused WALE request can arrive while a 2G call is ringing.
 * Publish the request, but only close a record opened here. */
static void record_wale_call(const wale_event *ev, ale_link_event_rec *r)
{
    const bool accepted = ev->answered || ev->ringing;
    const bool opened = accepted || !s_call.id;
    if (opened)
    {
        start_call(r->peer, ALE_GENERATION_4G, true,
                   ev->traffic == WALE_TRAFFIC_MERCURY ? ALE_HANDOFF_DATA :
                   ev->traffic == WALE_TRAFFIC_VOICE || ev->traffic == WALE_TRAFFIC_RADE ?
                   ALE_HANDOFF_VOICE : ALE_HANDOFF_NONE, ev->traffic == WALE_TRAFFIC_RADE);
        s_call.hz = r->hz;
        s_call.lqa = ev->traffic == WALE_TRAFFIC_LQA;
        if (s_call.lqa && accepted)
        {
            /* Start listen-before-response with a fresh energy block.
             * Keep the rolling receiver floor, discard the request tail. */
            s_rx_activity.sum = 0;
            s_rx_activity.samples = 0;
        }
        s_call.wale_fast = ev->waveform == WALE_WAVEFORM_FAST;
        s_call.wale_rx_valid = true;
        s_call.wale_rx_db = ev->snr_db;
    }
    r->kind = ALE_EV_CALL;
    snprintf(r->text, sizeof(r->text), "%s", ev->text);
    push_event(r);
    if (opened && !accepted)
        finish_call("busy");
}

static void on_wale_event(const wale_event *ev, void *user)
{
    (void) user;
    char peer[ALE_ADDRESS_MAX + 1];
    wname(ev->peer, peer, sizeof(peer));
    ale_link_event_rec r;
    memset(&r, 0, sizeof(r));
    r.generation = ALE_GENERATION_4G;
    r.hz = channel_hz();
    snprintf(r.peer, sizeof(r.peer), "%s", ev->peer ? peer : "");
    switch (ev->kind)
    {
    case WALE_EV_STATE:
        HLOGI(LOG_C, "4G state %s", wale_state_name(ev->state));
        r.kind = ALE_EV_STATE;
        snprintf(r.text, sizeof(r.text), "%s", wale_state_name(ev->state));
        push_event(&r);
        break;
    case WALE_EV_CALL:
        HLOGI(LOG_C, "4G call from %s for %s (%s WALE, %.0f dB)%s%s: %s", peer, traffic_name(ev->traffic),
              waveform_name(ev->waveform), ev->snr_db, ev->text[0] ? " with AMD: " : "", ev->text,
              ev->answered ? "answering it" : ev->ringing ? "ale.accept answers it"
              : "not answered (busy)");
        record_wale_call(ev, &r);
        break;
    case WALE_EV_MESSAGE:
    {
        char to[ALE_ADDRESS_MAX + 1] = "";
        if (ev->to)
            wname(ev->to, to, sizeof(to));
        if (ev->binary)
        {
            /* not AMD: a 4G PDU event says what it was */
            r.kind = ALE_LINK_EV_WALE;
            snprintf(r.text, sizeof(r.text), "a binary message of %zu octets%s%s%s", ev->len,
                     to[0] ? " to " : "", to, ev->lost ? ", part of it lost" : "");
            push_event(&r);
            HLOGI(LOG_C, "4G from %s: %s", peer, r.text);
            break;
        }
        if (ev->to && ev->to != s_wself)
        {
            /* overheard: another station's AMD is a 4G PDU event naming it
             * (its text cut to the event's size; the log has it whole) */
            r.kind = ALE_LINK_EV_WALE;
            snprintf(r.text, sizeof(r.text), "a text message to %s: %s", to, ev->text);
            push_event(&r);
            HLOGI(LOG_C, "4G heard a message from %s to %s: %s%s", peer, to, ev->text,
                  ev->lost ? " (PDUs lost: ~)" : "");
            break;
        }
        r.kind = ALE_EV_AMD;
        snprintf(r.text, sizeof(r.text), "%.*s", ALE_AMD_MAX, ev->text);
        push_event(&r);
        HLOGI(LOG_C, "4G AMD from %s%s%s: %s%s", peer, to[0] ? " to " : "", to, ev->text,
              ev->lost ? " (PDUs lost: ~)" : "");
        break;
    }
    case WALE_EV_LINKED:
    {
        r.kind = ALE_EV_LINKED;
        snprintf(r.text, sizeof(r.text), "%s WALE, %s", waveform_name(ev->waveform), traffic_name(ev->traffic));
        if (ev->traffic == WALE_TRAFFIC_LQA && ev->peer_snr_valid)
            snprintf(r.text, sizeof(r.text), "%s WALE LQA: RX %.1f dB, peer %d dB",
                     waveform_name(ev->waveform), ev->snr_db, ev->peer_snr_db);
        push_event(&r);
        /* Only the link layer knows whether a confirm matches our
         * outstanding request. Overheard confirms are RX evidence only. */
        if (ev->we_called && ev->peer_snr_valid)
            ale_engine_record_confirm(s_engine, peer, r.hz, ev->peer_snr_db, wall_ms());
        if (ev->peer_snr_valid)
            HLOGI(LOG_C, "4G linked with %s (%s WALE, %s; it heard us at %d dB)", peer,
                  waveform_name(ev->waveform), traffic_name(ev->traffic), ev->peer_snr_db);
        else
            HLOGI(LOG_C, "4G linked with %s (%s WALE, %s)", peer, waveform_name(ev->waveform),
                  traffic_name(ev->traffic));
        if (ev->traffic == WALE_TRAFFIC_LQA)
        {
            /* The link engine sends TERM. Keep the scanner held and
             * never route this link to the configured default service. */
            s_call.linked_ms = wall_ms();
            s_call.hz = r.hz;
            s_call.wale_rx_valid = true;
            s_call.wale_rx_db = ev->snr_db;
            s_call.wale_peer_valid = ev->peer_snr_valid;
            s_call.wale_peer_db = ev->peer_snr_db;
            break;
        }
        s_wcall.active = false;
        uint8_t handoff;
        bool rade = false;
        switch (ev->traffic)
        {
        case WALE_TRAFFIC_MERCURY: handoff = ALE_HANDOFF_DATA; break;
        case WALE_TRAFFIC_VOICE:   handoff = ALE_HANDOFF_VOICE; break;
        case WALE_TRAFFIC_RADE:    handoff = ALE_HANDOFF_VOICE; rade = true; break;
        default:
            handoff = s_radio->ale_handoff;
            rade = s_radio->ale_voice_mode == ALE_VOICE_RADE;
            break;
        }
        s_we_called = ev->we_called;
        begin_handoff(ALE_GENERATION_4G, handoff, rade, peer, r.hz,
                      ev->we_called ? "we called" : "they called");
        s_call.wale_fast = ev->waveform == WALE_WAVEFORM_FAST;
        s_call.wale_rx_valid = true;
        s_call.wale_rx_db = ev->snr_db;
        s_call.wale_peer_valid = ev->peer_snr_valid;
        s_call.wale_peer_db = ev->peer_snr_db;
        break;
    }
    case WALE_EV_ENDED:
        r.kind = ALE_EV_TERMINATED;
        snprintf(r.text, sizeof(r.text), "%s", ev->text);
        push_event(&r);
        HLOGI(LOG_C, "4G %s with %s over: %s", s_link_up ? "link" : "call", peer, ev->text);
        if (s_link_up && s_link_gen == ALE_GENERATION_4G)
            take_back();
        if (ev->we_called && s_wcall.active)
        {
            if (ev->end == WALE_END_NO_RESPONSE)
                ale_engine_record_miss(s_engine, peer, r.hz, wall_ms());
            bool again = s_wcall.left > 0 && (ev->end == WALE_END_NO_RESPONSE || ev->end == WALE_END_BUSY ||
                                              ev->end == WALE_END_LQA);
            if (again)
                s_wcall.retry = true;           /* wale_follow */
            else
                s_wcall.active = false;
        }
        break;
    case WALE_EV_SOUNDING:
        r.kind = ALE_LINK_EV_SOUNDING;
        snprintf(r.text, sizeof(r.text), "%s", ev->status == WALE_STATUS_NO_CALLS ? "TWAS" : "TIS");
        push_event(&r);
        HLOGI(LOG_C, "4G sounding from %s on %u Hz (%s WALE, %.0f dB): %s", peer, r.hz,
              waveform_name(ev->waveform), ev->snr_db,
              ev->status == WALE_STATUS_NO_CALLS ? "here, not taking calls" : "here, calls welcome");
        break;
    default:
        break;
    }
}

/* The capture probe a call or sounding of ours starts with (G.5.5.11.2):
 * the dwell times the channels scanned plus 2. */
static uint32_t wale_capture_ms(void)
{
    unsigned c = s_wchan_n ? s_wchan_n : 1;
    return s_radio->ale_scan_dwell_ms * (c + 2);
}

/* ale:channel_file, for 4G calls: "rx_hz[:tx_hz] [USB|LSB] [label]" a line. */
static void wale_load_channels(void)
{
    memset(s_wchan, 0, sizeof(s_wchan));
    s_wchan_n = 0;
    FILE *f = fopen(s_radio->ale_channel_file, "r");
    if (!f)
        return;
    char line[CHANNEL_LINE_MAX];
    while (fgets(line, sizeof(line), f) && s_wchan_n < WALE_CHANNELS_MAX)
    {
        char *hash = strchr(line, '#');
        if (hash)
            *hash = '\0';
        char *p = line, *end;
        while (isspace((unsigned char) *p))
            p++;
        unsigned long hz = strtoul(p, &end, 10);
        if (end == p || !hz || hz > UINT32_MAX)
            continue;
        while (*end && !isspace((unsigned char) *end))
            end++;                          /* past ":tx_hz", if any */
        char mode[CHANNEL_MODE_CHARS + 1] = "";
        sscanf(end, "%" CHANNEL_MODE_FMT "s", mode);
        s_wchan[s_wchan_n].hz = (uint32_t) hz;
        s_wchan[s_wchan_n].mode = !strcasecmp(mode, "LSB") ? ALE_MODE_LSB : ALE_MODE_USB;
        s_wchan_n++;
    }
    fclose(f);
}

/* The worker is the sole writer. Publish the entire address book together
 * for station-directory readers, without holding the status lock over I/O. */
bool ale_link_wale_mapped(const char *peer)
{
    uint16_t addr;
    pthread_mutex_lock(&s_st_mutex);
    bool mapped = peer && s_wtab_ok && s_wself && wale_addr_of(&s_wtab, peer, &addr);
    pthread_mutex_unlock(&s_st_mutex);
    return mapped;
}

static void wale_load_table(void)
{
    char err[160];
    wale_addr_table table = {0};
    int n = wale_addr_load(&table, s_radio->ale_wale_address_file, err, sizeof(err));
    pthread_mutex_lock(&s_st_mutex);
    s_wtab = table;
    s_wtab_ok = n >= 0;
    s_wself = 0;
    if (s_wtab_ok)
        wale_addr_of(&s_wtab, s_radio->ale_self, &s_wself);
    else
        s_wtab.n = 0;
    pthread_mutex_unlock(&s_st_mutex);
    if (!s_wtab_ok)
    {
        HLOGW(LOG_C, "4G addresses: %s: 4G calls are logged, not placed or answered", err);
        return;
    }
    if (!s_wself)
        HLOGW(LOG_C, "4G addresses: %s (ale:self_address) is not in %s: 4G calls are logged, "
              "not placed or answered", s_radio->ale_self, s_radio->ale_wale_address_file);
    else
        HLOGI(LOG_C, "4G addresses: %d in %s; this station is %s, %u", n, s_radio->ale_wale_address_file,
              s_radio->ale_self, s_wself);
}

/* The 4G link layer, beside PC-ALE's: while the link layer runs. */
static void wale_link_up(void)
{
    wale_load_table();
    wale_load_channels();
    if (!s_wtab_ok || !s_wself)
        return;
    wale_link_cfg cfg = {
        .self = s_wself,
        .waveform = s_radio->ale_wale_waveform == ALE_WALE_FAST ? WALE_WAVEFORM_FAST : WALE_WAVEFORM_DEEP,
        .t_lbt_ms = WALE_T_LBT_MS,
        .t_tune_ms = s_radio->ale_wale_tune_ms,
        .t_response_ms = s_radio->ale_wale_response_ms,
        .t_captured_ms = WALE_CAPTURED_MS,
        .t_accept_ms = s_radio->ale_accept_timeout_s * MS_PER_S,
    };
    wale_link_ops ops = { wale_transmit, wale_accept, on_wale_event, NULL };
    s_wale = wale_link_new(&cfg, &ops);
    if (!s_wale)
        HLOGE(LOG_C, "4G: cannot start the link layer");
}

static void wale_link_down(void)
{
    wale_tx_clear();
    memset(&s_wcall, 0, sizeof(s_wcall));
    wale_link_free(s_wale);
    s_wale = NULL;
}

/* The status while 4G has the channel: its state, peer and link. */
static void wale_update_status(ale_link_status *st)
{
    if (!wale_busy())
        return;
    st->generation = ALE_GENERATION_4G;
    wale_state ws = wale_link_state(s_wale);
    /* between the channels of a call going round the list: still calling */
    snprintf(st->state, sizeof(st->state), "%s",
             ws == WALE_IDLE && s_wcall.active ? wale_state_name(WALE_CALLING) : wale_state_name(ws));
    st->peer[0] = '\0';
    uint16_t peer = wale_link_peer(s_wale) ? wale_link_peer(s_wale) : s_wcall.active ? s_wcall.to : 0;
    if (peer)
        wname(peer, st->peer, sizeof(st->peer));
    st->call_waiting = ws == WALE_RINGING;
    st->transmitting = s_wtx.on;
    st->link_seconds = s_link_up ? (uint32_t) ((mono_ms64() - s_data.up_ms) / MS_PER_S) : 0;
}

/* Whether 4G is in a call or link of its own (a capture probe heard is not). */
static bool wale_in_call(void)
{
    if (!s_wale)
        return false;
    wale_state st = wale_link_state(s_wale);
    return st != WALE_IDLE && st != WALE_CAPTURED;
}

/* Whether 4G has the channel: PC-ALE is held meanwhile. */
static bool wale_busy(void)
{
    return s_wale && (wale_link_state(s_wale) != WALE_IDLE || s_wtx.on || s_wcall.active
                      || (s_link_up && s_link_gen == ALE_GENERATION_4G));
}

static void record_wale_retry(const wale_quality *ch, unsigned attempt)
{
    /* A sweep is one contact record, but calling on the next frequency
     * must not report a live link or the previous frequency's SNR. */
    if (s_call.lqa && s_call.linked_ms)
        s_previous_lqa_ms = s_call.linked_ms;
    s_call.linked_ms = 0;
    s_call.hz = ch->hz;
    s_call.reason[0] = 0;
    s_call.wale_rx_valid = s_call.wale_peer_valid = false;
    s_call.wale_fast = ch->fast;
    s_call.wale_attempt = attempt;
}

/* Drive the 4G link layer: timers, the transmitter, a call going round the
 * channels, and PC-ALE's hold.  Before PC-ALE's tick, so a probe just heard
 * stops a scan before it moves on. */
static void wale_follow(void)
{
    if (!s_wale)
        return;
    const int64_t now = mono_ms64();
    wale_link_tick(s_wale, now);
    wale_tx_pump();
    if (s_wcall.retry)
    {
        s_wcall.retry = false;
        s_wcall.left--;
        const wale_quality *ch = &s_wcall.plan.channels[++s_wcall.attempt];
        uint32_t hz = ch->hz;
        char to[ALE_ADDRESS_MAX + 1];
        wname(s_wcall.to, to, sizeof(to));
        if (ale_engine_tune(s_engine, hz, ch->usb ? ALE_MODE_USB : ALE_MODE_LSB)
            && wale_link_call(s_wale, s_wcall.to, s_wcall.traffic, s_wcall.text,
                              ch->fast ? WALE_WAVEFORM_FAST : WALE_WAVEFORM_DEEP,
                              s_wcall.capture_ms, now))
        {
            record_wale_retry(ch, s_wcall.attempt + 1);
            HLOGI(LOG_C, "4G: calling %s again, on %u Hz", to, hz);
        }
        else
        {
            s_wcall.active = false;
            snprintf(s_call.reason, sizeof(s_call.reason), "could not retry on %u Hz", hz);
            HLOGW(LOG_C, "4G: cannot call %s on %u Hz", to, hz);
        }
    }
    bool busy = wale_busy();
    if (busy && !ale_engine_held(s_engine))
        ale_engine_hold(s_engine, true);    /* fails while PC-ALE is in a call: 4G waits */
    else if (!busy && ale_engine_held(s_engine))
    {
        ale_engine_hold(s_engine, false);
        if (s_mode == ALE_START_SCAN)
            ale_engine_scan(s_engine);
    }
}

/* A 4G call's or sounding's waveform: ALE_WALE_CONFIGURED is ale:wale_waveform's. */
static int waveform_of(int waveform)
{
    return waveform == ALE_WALE_CONFIGURED ? s_radio->ale_wale_waveform : waveform;
}

/* Preview and call setup use the same policy. This runs on the ALE
 * worker and never holds the scanner, changes the dial or keys PTT. */
static void plan_4g(const char *to, int wf, wale_plan *plan)
{
    uint16_t addr;
    *plan = (wale_plan) { .fast = wf == WALE_WAVEFORM_FAST,
                          .auto_waveform = wf == ALE_WALE_AUTO,
                          .noise_dbfs = s_radio->backend_kind == RADIO_BACKEND_HFSIGNALS,
                          .noise_margin_db = s_radio->ale_noise_margin_db,
                          .mapped = s_wale && wale_addr_of(&s_wtab, to, &addr) && addr != s_wself };
    const int64_t now = wall_ms();
    const uint32_t hz = channel_hz();
    if (s_mode == ALE_START_SCAN && s_wchan_n)
    {
        unsigned first = 0;
        for (unsigned i = 0; i < s_wchan_n; i++)
            if (s_wchan[i].hz == hz)
                first = i;
        plan->count = s_wchan_n;
        for (unsigned i = 0; i < s_wchan_n; i++)
        {
            unsigned idx = (first + i) % s_wchan_n;
            plan->channels[i].hz = s_wchan[idx].hz;
            plan->channels[i].usb = s_wchan[idx].mode == ALE_MODE_USB;
            plan->channels[i].survey = ale_survey_read(&s_wchan[idx].survey, now, s_radio->ale_noise_max_age_min);
        }
    }
    else
    {
        plan->count = 1;
        plan->channels[0].hz = hz;
        plan->channels[0].usb = s_radio->profiles[s_radio->profile_active_idx].mode != MODE_LSB;
    }
    ale_engine_rank(s_engine, to, plan, now);
}

/* Our 4G call to `to`, asking for what amd's tokens ask (data, voice) in
 * its traffic type, the rest of amd as its text message, in waveform
 * (ALE_WALE_*). Scan mode uses the shared ranking, starting with the
 * current channel when scores tie. Listen mode stays on the dial. */
static int call_4g(const char *to, const char *amd, int waveform, const wale_selection *lqa)
{
    if (!s_wale)
    {
        HLOGW(LOG_C, "4G: cannot call: this station has no 4G address (ale:wale_address_file)");
        return ALE_LINK_ENOTRUNNING;
    }
    uint16_t addr;
    if (!wale_addr_of(&s_wtab, to, &addr) || addr == s_wself)
    {
        HLOGW(LOG_C, "4G: %s is not in %s", to, s_radio->ale_wale_address_file);
        return ALE_LINK_EINVAL;
    }
    wale_state st = wale_link_state(s_wale);
    if (s_link_up || s_wcall.active || s_wtx.on || (st != WALE_IDLE && st != WALE_CAPTURED))
        return ALE_LINK_EBUSY;
    plan_4g(to, waveform_of(waveform), &s_wcall.plan);
    if (lqa && lqa->count)
    {
        /* Validate the entire selection before taking the scanner or
         * tuning. Never treat an unknown frequency as permission to TX. */
        wale_plan *p = &s_wcall.plan;
        bool matched[WALE_CHANNELS_MAX] = {0};
        unsigned kept = 0;
        for (unsigned i = 0; i < p->count; ++i)
            for (unsigned j = 0; j < lqa->count; ++j)
                if (p->channels[i].hz == lqa->hz[j])
                {
                    if (matched[j])
                        return ALE_LINK_EINVAL; /* ambiguous sideband */
                    matched[j] = true;
                    p->channels[kept++] = p->channels[i];
                    break;
                }
        if (kept != lqa->count)
            return ALE_LINK_EINVAL;
        p->count = kept;
    }
    if (!ale_engine_hold(s_engine, true))
        return ALE_LINK_EBUSY;
    const wale_quality *best = &s_wcall.plan.channels[0];
    const int wf = best->fast ? WALE_WAVEFORM_FAST : WALE_WAVEFORM_DEEP;
    const uint32_t hz = best->hz;
    uint8_t mode = best->usb ? ALE_MODE_USB : ALE_MODE_LSB;
    if (s_mode == ALE_START_SCAN && (hz != channel_hz() ||
        mode != s_radio->profiles[s_radio->profile_active_idx].mode) && !ale_engine_tune(s_engine, hz, mode))
        return ALE_LINK_EBUSY;
    const uint8_t traffic = lqa ? WALE_TRAFFIC_LQA : traffic_of_amd(amd);
    const uint32_t capture = wale_capture_ms();
    char text[ALE_AMD_MAX + 1];
    ale_amd_without_handoff(amd, text, sizeof(text));
    if (!wale_link_call(s_wale, addr, traffic, text, wf, capture, mono_ms64()))
        return ALE_LINK_EBUSY;
    snprintf(s_wcall.text, sizeof(s_wcall.text), "%s", text);
    s_wcall.active = true;
    s_wcall.retry = false;
    s_wcall.to = addr;
    s_wcall.traffic = traffic;
    s_wcall.capture_ms = capture;
    s_wcall.attempt = 0;
    s_wcall.left = s_wcall.plan.count - 1;
    s_call.wale_attempt = 1;
    s_call.wale_channels = s_wcall.left + 1;
    s_call.wale_fast = wf == WALE_WAVEFORM_FAST;
    s_we_called = true;
    s_call_data = traffic == WALE_TRAFFIC_MERCURY;
    s_call_voice = ale_amd_voice(amd);
    HLOGI(LOG_C, "4G: calling %s (%u) on %u Hz for %s, %s WALE, %.1f s capture probe%s%s%s", to, addr, hz,
          traffic_name(traffic), waveform_name(wf), (double) capture / MS_PER_S,
          s_wcall.left ? ", then round the channel list" : "", text[0] ? ", AMD: " : "", text);
    return ALE_LINK_OK;
}

static int sound_4g(bool twas, int waveform)
{
    if (!s_wale)
        return ALE_LINK_ENOTRUNNING;
    if (s_link_up || s_wcall.active || s_wtx.on || wale_link_state(s_wale) != WALE_IDLE
        || !ale_engine_hold(s_engine, true))
        return ALE_LINK_EBUSY;
    int wf = waveform_of(waveform);
    return wale_link_sound(s_wale, twas ? WALE_STATUS_NO_CALLS : WALE_STATUS_NORMAL,
                           wf == ALE_WALE_AUTO ? WALE_WAVEFORM_DEEP : wf,
                           wale_capture_ms(), mono_ms64()) ? ALE_LINK_OK : ALE_LINK_EBUSY;
}

/* ── the operator's actions: a mailbox to the worker ── */

enum { CMD_NONE, CMD_MODE, CMD_CALL, CMD_ACCEPT, CMD_REJECT, CMD_TERMINATE, CMD_SOUND, CMD_RANK, CMD_LQA };

static pthread_mutex_t s_post_mutex = PTHREAD_MUTEX_INITIALIZER;   /* one caller at a time */
static pthread_mutex_t s_cmd_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_cmd_cond = PTHREAD_COND_INITIALIZER;
static struct
{
    uint64_t expected, call_id;
    wale_plan preview;
    wale_selection selection;
    int     op;
    uint8_t mode;                       /* CMD_MODE: ALE_START_*; CMD_SOUND: 1 for TWAS */
    uint8_t gen;                        /* CMD_CALL, CMD_SOUND: ALE_GENERATION_* */
    int     waveform;                   /* CMD_CALL, CMD_SOUND in 4G: ALE_WALE_* */
    char    to[ALE_ADDRESS_MAX + 1];
    char    amd[ALE_AMD_MAX + 1];
    int     result;
    bool    done;
} s_cmd;

static int run_command(void)
{
    if (s_cmd.expected && s_cmd.expected != s_call.id)
        return ALE_LINK_EBUSY;
    if (s_cmd.op == CMD_MODE)
    {
        if (s_cmd.mode != ALE_START_MONITOR && (s_call.id || s_link_up || wale_busy()))
            return ALE_LINK_EBUSY;
        if (s_cmd.mode == ALE_START_MONITOR)
        {
            release_radio("ale.stop");
            return ALE_LINK_OK;
        }
        if (!ale_engine_link_running(s_engine))
            return take_radio(s_cmd.mode);
        if (s_cmd.mode == ALE_START_SCAN)
        {
            if (!ale_engine_scan(s_engine))
                return ALE_LINK_ENOCHANNELS;
        }
        else if (!ale_engine_listen(s_engine))
            return ALE_LINK_EBUSY;
        s_mode = s_cmd.mode;
        return ALE_LINK_OK;
    }
    if (!ale_engine_link_running(s_engine))
        return ALE_LINK_ENOTRUNNING;
    if (s_cmd.op == CMD_RANK)
    {
        plan_4g(s_cmd.to, waveform_of(s_cmd.waveform), &s_cmd.preview);
        return ALE_LINK_OK;
    }
    if (s_cmd.op == CMD_CALL && !can_serve(traffic_of_amd(s_cmd.amd)))
        return ALE_LINK_EINVAL;
    if (s_cmd.op == CMD_LQA)
        return call_4g(s_cmd.to, "", s_cmd.waveform, &s_cmd.selection);
    if (s_cmd.op == CMD_CALL && s_cmd.gen == ALE_GENERATION_4G)
        return call_4g(s_cmd.to, s_cmd.amd, s_cmd.waveform, NULL);
    if (s_cmd.op == CMD_SOUND && s_cmd.gen == ALE_GENERATION_4G)
        return sound_4g(s_cmd.mode != 0, s_cmd.waveform);
    if ((s_cmd.op == CMD_CALL || s_cmd.op == CMD_SOUND) && wale_busy())
        return ALE_LINK_EBUSY;              /* 4G has the channel */
    bool ok = false;
    switch (s_cmd.op)
    {
    case CMD_CALL:      ok = ale_engine_call(s_engine, s_cmd.to, s_cmd.amd[0] ? s_cmd.amd : NULL); break;
    case CMD_ACCEPT:
    case CMD_REJECT:
        /* a 4G call ringing, else PC-ALE's */
        if (s_wale && wale_link_state(s_wale) == WALE_RINGING)
            ok = wale_link_answer(s_wale, s_cmd.op == CMD_ACCEPT, mono_ms64());
        else
            ok = s_cmd.op == CMD_ACCEPT ? ale_engine_accept(s_engine) : ale_engine_reject(s_engine);
        break;
    case CMD_TERMINATE:
        if (s_call.id && s_call.generation == ALE_GENERATION_2G && !s_call.incoming &&
            !s_link_up && ale_engine_cancel(s_engine, s_mode == ALE_START_SCAN))
        {
            modem_audio_tx_unkey_by(ALE_LINK_PTT_ID, "cancelled");
            s_we_called = s_call_data = false;
            s_call_voice = ALE_AMD_VOICE_NONE;
            finish_call("cancelled");
            return ALE_LINK_OK;
        }
        /* a data link ends once its channel is quiet (watch_data) */
        if (s_link_up && s_handoff == ALE_HANDOFF_DATA)
            ok = s_data.end_asked = true;
        else if (s_voice_link)
            ok = !s_data_ending && end_link();
        else if (wale_busy())
            ok = wale_terminate();
        else
            ok = ale_engine_terminate(s_engine);
        if (ok && s_link_up && s_handoff != ALE_HANDOFF_DATA)
            s_data_ending = true;
        break;
    case CMD_SOUND:     ok = ale_engine_sound(s_engine, s_cmd.mode != 0); break;
    default: break;
    }
    if (ok && s_cmd.op == CMD_CALL)
    {
        s_we_called = true;
        s_call_data = ale_amd_has_token(s_cmd.amd, ALE_TOKEN_DATA);
        s_call_voice = ale_amd_voice(s_cmd.amd);
        HLOGI(LOG_C, "calling %s%s%s", s_cmd.to, s_cmd.amd[0] ? " with AMD: " : "", s_cmd.amd);
    }
    return ok ? ALE_LINK_OK : ALE_LINK_EBUSY;
}

static void serve_command(void)
{
    pthread_mutex_lock(&s_cmd_mutex);
    if (s_cmd.op != CMD_NONE && !s_cmd.done)
    {
        /* Allocate before the engine's synchronous callbacks. A refused
         * request never becomes a call and never displaces a live call. */
        const bool placing = s_cmd.op == CMD_CALL || s_cmd.op == CMD_LQA;
        if (placing && s_call.id)
            s_cmd.result = ALE_LINK_EBUSY;
        else
        {
            if (placing)
            {
                if (s_cmd.gen == ALE_GENERATION_AUTO)
                {
                    uint16_t addr;
                    s_cmd.gen = s_wale && wale_addr_of(&s_wtab, s_cmd.to, &addr) ?
                                ALE_GENERATION_4G : ALE_GENERATION_2G;
                }
                int voice = ale_amd_voice(s_cmd.amd);
                start_call(s_cmd.to, s_cmd.gen, false,
                           ale_amd_has_token(s_cmd.amd, ALE_TOKEN_DATA) ? ALE_HANDOFF_DATA :
                           voice ? ALE_HANDOFF_VOICE : ALE_HANDOFF_NONE, voice == ALE_AMD_VOICE_RADE);
                s_call.lqa = s_cmd.op == CMD_LQA;
            }
            s_cmd.result = run_command();
            if (placing && s_cmd.result != ALE_LINK_OK)
                s_call = (station_call) {0};
            if (s_cmd.result == ALE_LINK_OK && s_cmd.op == CMD_REJECT)
                finish_call("rejected");
        }
        s_cmd.call_id = s_call.id;
        update_status();            /* the reply gives the state after the command */
        s_cmd.done = true;
        pthread_cond_broadcast(&s_cmd_cond);
    }
    pthread_mutex_unlock(&s_cmd_mutex);
}

static int post(int op, uint8_t mode, uint8_t gen, int waveform, const char *to, const char *amd,
                uint64_t expected, uint64_t *id, wale_plan *preview, const wale_selection *selection)
{
    if (!s_started)
        return ALE_LINK_ENOTRUNNING;
    pthread_mutex_lock(&s_post_mutex);
    pthread_mutex_lock(&s_cmd_mutex);
    s_cmd.op = op;
    s_cmd.expected = expected;
    s_cmd.mode = mode;
    s_cmd.gen = gen ? gen : s_radio->ale_generation;
    s_cmd.waveform = waveform;
    if (selection)
        s_cmd.selection = *selection;
    snprintf(s_cmd.to, sizeof(s_cmd.to), "%s", to ? to : "");
    snprintf(s_cmd.amd, sizeof(s_cmd.amd), "%s", amd ? amd : "");
    s_cmd.done = false;
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += ALE_CMD_TIMEOUT_MS / MS_PER_S;
    int rc = 0;
    while (!s_cmd.done && rc == 0)
        rc = pthread_cond_timedwait(&s_cmd_cond, &s_cmd_mutex, &until);
    int result = s_cmd.done ? s_cmd.result : ALE_LINK_ETIMEOUT;
    if (id && result == ALE_LINK_OK)
        *id = s_cmd.call_id;
    if (preview && result == ALE_LINK_OK)
        *preview = s_cmd.preview;
    s_cmd.op = CMD_NONE;
    pthread_mutex_unlock(&s_cmd_mutex);
    pthread_mutex_unlock(&s_post_mutex);
    return result;
}

int ale_link_set_mode(uint8_t mode)
{
    if (mode > ALE_START_SCAN)
        return ALE_LINK_EINVAL;
    return post(CMD_MODE, mode, 0, ALE_WALE_CONFIGURED, NULL, NULL, 0, NULL, NULL, NULL);
}

static bool generation_valid(uint8_t gen)
{
    return gen == 0 || gen == ALE_GENERATION_2G || gen == ALE_GENERATION_4G;
}

/* A waveform is 4G's: given at all, the call or sounding has to be 4G. */
static bool waveform_valid(uint8_t gen, int waveform)
{
    if (waveform == ALE_WALE_CONFIGURED)
        return true;
    if (waveform != ALE_WALE_DEEP && waveform != ALE_WALE_FAST && waveform != ALE_WALE_AUTO)
        return false;
    if (!gen)
        gen = s_radio ? s_radio->ale_generation : ALE_GENERATION_2G;
    return gen == ALE_GENERATION_4G;
}

int ale_link_call(const char *to, const char *amd, uint8_t generation, int waveform, uint64_t *id)
{
    if ((generation != ALE_GENERATION_AUTO && !generation_valid(generation)) || !waveform_valid(generation, waveform) || !ale_address_valid(to)
        || (amd && !ale_amd_valid(amd)))
        return ALE_LINK_EINVAL;
    return post(CMD_CALL, 0, generation, waveform, to, amd, 0, id, NULL, NULL);
}

int ale_link_accept(uint64_t expected)    { return post(CMD_ACCEPT, 0, 0, ALE_WALE_CONFIGURED, NULL, NULL, expected, NULL, NULL, NULL); }
int ale_link_reject(uint64_t expected)    { return post(CMD_REJECT, 0, 0, ALE_WALE_CONFIGURED, NULL, NULL, expected, NULL, NULL, NULL); }
int ale_link_terminate(uint64_t expected) { return post(CMD_TERMINATE, 0, 0, ALE_WALE_CONFIGURED, NULL, NULL, expected, NULL, NULL, NULL); }

int ale_link_lqa(const char *to, int waveform, const wale_selection *channels, uint64_t *id)
{
    if (!channels || channels->count > WALE_CHANNELS_MAX || !ale_address_valid(to)
        || !waveform_valid(ALE_GENERATION_4G, waveform))
        return ALE_LINK_EINVAL;
    return post(CMD_LQA, 0, ALE_GENERATION_4G, waveform, to, NULL, 0, id, NULL, channels);
}

int ale_link_rank(const char *to, int waveform, wale_plan *out)
{
    if (!out || !ale_address_valid(to) || !waveform_valid(ALE_GENERATION_4G, waveform))
        return ALE_LINK_EINVAL;
    return post(CMD_RANK, 0, ALE_GENERATION_4G, waveform, to, NULL, 0, NULL, out, NULL);
}

int ale_link_sound(bool twas, uint8_t generation, int waveform)
{
    if (!generation_valid(generation) || !waveform_valid(generation, waveform))
        return ALE_LINK_EINVAL;
    return post(CMD_SOUND, twas, generation, waveform, NULL, NULL, 0, NULL, NULL, NULL);
}

/* ── RX audio and the worker ── */

static void rx_sink(const int16_t *pcm, size_t n, void *user)
{
    (void) user;
    uint64_t head = atomic_load_explicit(&s_head, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&s_tail, memory_order_acquire);
    uint64_t room = ALE_RING_SAMPLES - (head - tail);
    if (n > room)
    {
        atomic_fetch_add_explicit(&s_dropped, n - room, memory_order_relaxed);
        n = (size_t) room;
    }
    for (size_t i = 0; i < n; i++)
        s_ring[(head + i) % ALE_RING_SAMPLES] = pcm[i];
    atomic_store_explicit(&s_head, head + n, memory_order_release);
}

static void *worker(void *arg)
{
    (void) arg;
    int16_t block[ALE_FEED_BLOCK];
    uint64_t dropped_logged = 0;
    uint32_t last_drop_log = 0;
    const struct timespec period = { 0, ALE_WORKER_PERIOD_MS * NS_PER_MS };

    if (s_radio->ale_start != ALE_START_MONITOR)
        take_radio(s_radio->ale_start);

    while (atomic_load(&s_run))
    {
        bool tx = own_tx();
        if (s_rx_was_tx && !tx)
            rx_restart();       /* what follows our TX is the T/R switch's first */
        s_rx_was_tx = tx;
        observe_dwell();
        uint64_t head = atomic_load_explicit(&s_head, memory_order_acquire);
        uint64_t tail = atomic_load_explicit(&s_tail, memory_order_relaxed);
        while (tail < head)
        {
            size_t n = head - tail > ALE_FEED_BLOCK ? ALE_FEED_BLOCK : (size_t) (head - tail);
            const bool settled = tail >= s_rx_fresh;
            if (settled && s_dwell.armed)
                s_dwell.audio = true;
            for (size_t i = 0; i < n; i++)
                block[i] = s_ring[(tail + i) % ALE_RING_SAMPLES];
            tail += n;
            atomic_store_explicit(&s_tail, tail, memory_order_release);
            ale_engine_feed(s_engine, block, n);
            /* not while we transmit: what comes in then is not the channel */
            if (!own_tx() && settled && ale_rx_activity_block(&s_rx_activity, block, n))
            {
                if (s_dwell.armed)
                    s_dwell.activity = true;
                s_rx_heard_ms = mono_ms64();
                if (!s_link_up && link_layer_idle())
                    s_channel_heard_ms = wall_ms();     /* a signal not ours */
                if (s_wale)
                    wale_link_heard(s_wale, s_rx_heard_ms);
            }
            /* Account for this block before it can open an LQA response window. */
            wale_feed(block, n);
        }

        ale_sounding snd;
        if (ale_sounding_flush(&s_soundings, ale_engine_position(s_engine), &snd))
            report_sounding(&snd);
        uint32_t now = mono_ms();
        wale_follow();
        ale_engine_tick(s_engine, now);
        decide_2g_call();
        if (modem_audio_tx_keyed_by(ALE_LINK_PTT_ID))
        {
            modem_audio_tx_poll();      /* unkeys once an ended over has drained */
            if (modem_audio_tx_stalled(ALE_TX_STALL_MS))
            {
                HLOGE(LOG_C, "the radio is keyed and has played nothing of ALE's for %d s", ALE_TX_STALL_MS / 1000);
                release_radio("a transmission stalled");
            }
        }

        if (atomic_exchange(&s_radio->ale_stop_asked, false))
            release_radio("PTT off from another client");
        follow_handoff();
        radio_follow(false);
        keep_listening();
        serve_command();
        update_status();

        uint64_t dropped = atomic_load_explicit(&s_dropped, memory_order_relaxed);
        if (dropped != dropped_logged && now - last_drop_log >= ALE_DROP_LOG_MS)
        {
            HLOGW(LOG_C, "the receiver fell behind: %llu samples of RX audio dropped so far",
                  (unsigned long long) dropped);
            dropped_logged = dropped;
            last_drop_log = now;
        }
        nanosleep(&period, NULL);
    }
    release_radio("shutting down");
    return NULL;
}

static void free_receivers(void)
{
    ale_engine_destroy(s_engine);
    s_engine = NULL;
    wale_rx_free(s_wrx);
    s_wrx = NULL;
    wale_resampler_free(s_wres);
    s_wres = NULL;
}

bool ale_link_start(radio *radio_h, const cpu_set_t *cpus)
{
    if (s_started)
        return true;

    s_radio = radio_h;
    s_engine = ale_engine_create(radio_h->ale_combine, radio_h->ale_combine_count, on_word, NULL);
    if (!s_engine)
    {
        HLOGE(LOG_C, "cannot create the ALE receiver");
        return false;
    }
    if (!radio_h->ale_stock_receiver && !radio_h->ale_combine_count)
        HLOGW(LOG_C, "ale:stock_receiver is off and ale:combine is empty: nothing listens");
    ale_engine_set_stock(s_engine, radio_h->ale_stock_receiver);
    s_mode = ALE_START_MONITOR;
    radio_h->owner = RADIO_OWNER_NONE;
    atomic_store(&radio_h->ale_stop_asked, false);

    s_wrx = wale_rx_new(on_wale_rx, NULL);
    s_wres = wale_rx_resampler_new();
    if (!s_wrx || !s_wres)
    {
        HLOGE(LOG_C, "cannot create the 4G receiver");
        free_receivers();
        return false;
    }
    s_wrx_fed = s_rx_fresh = 0;
    s_rx_was_tx = false;
    wale_load_table();
    ale_sounding_reset(&s_soundings);
    atomic_store(&s_head, 0);
    atomic_store(&s_tail, 0);
    atomic_store(&s_dropped, 0);
    if (!modem_audio_init(radio_h) || !modem_audio_add_rx_sink(rx_sink, NULL))
    {
        HLOGE(LOG_C, "cannot attach to the RX audio");
        free_receivers();
        return false;
    }

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    if (cpus)
        pthread_attr_setaffinity_np(&attr, sizeof(*cpus), cpus);
    atomic_store(&s_run, true);
    s_started = true;
    int rc = pthread_create(&s_tid, &attr, worker, NULL);
    pthread_attr_destroy(&attr);
    if (rc != 0)
    {
        HLOGE(LOG_C, "cannot start the ALE receiver's thread");
        s_started = false;
        atomic_store(&s_run, false);
        modem_audio_remove_rx_sink(rx_sink, NULL);
        free_receivers();
        return false;
    }
    pthread_setname_np(s_tid, "ale");

    char ks[ALE_COMBINE_MAX * 4 + 1] = "";
    size_t len = 0;
    for (unsigned i = 0; i < radio_h->ale_combine_count; i++)
        len += (size_t) snprintf(ks + len, sizeof(ks) - len, "%s%u", i ? "," : "",
                                 radio_h->ale_combine[i]);
    HLOGI(LOG_C, "receivers on: stock %s, combining K = %s, 4G (WALE); calls placed in %s; starting in %s",
          radio_h->ale_stock_receiver ? "on" : "off", len ? ks : "none",
          radio_h->ale_generation == ALE_GENERATION_4G ? "4G" : "2G",
          radio_h->ale_start == ALE_START_SCAN ? "scan" :
          radio_h->ale_start == ALE_START_LISTEN ? "listen" : "monitor");
    return true;
}

void ale_link_stop(void)
{
    if (!s_started)
        return;
    modem_audio_remove_rx_sink(rx_sink, NULL);
    atomic_store(&s_run, false);
    pthread_join(s_tid, NULL);
    HLOGI(LOG_C, "stopped after %.0f s of RX audio (%llu samples dropped)",
          (double) ale_engine_position(s_engine) / ALE_ENGINE_RATE,
          (unsigned long long) atomic_load(&s_dropped));
    free_receivers();
    s_started = false;
}

bool ale_link_running(void)
{
    return s_started;
}
