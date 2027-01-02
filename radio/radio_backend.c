/* hermes-radio-daemon - radio backend abstraction
 *
 * Copyright (C) 2024-2025 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "cfg_utils.h"
#include "radio_controls.h"
#include "radio_backend.h"
#include "radio_media.h"
#include "radio_daemon_core.h"
#include "rig_server.h"
#include "cat_server.h"

#include "radiod_log.h"

#define LOG_C "radio"

#define MS_PER_S  1000
#define NS_PER_MS 1000000L
/* Timer reset flag — defined by hamlib/radio_hamlib.c (used only by hamlib's
 * profile-timeout io thread; harmless when hfsignals backend is selected). */
extern _Atomic bool timer_reset;
extern _Atomic bool shutdown_;

/* Each backend TU defines its own const radio_backend_ops; we just pick one
 * here based on the radio_backend kind from cfg. No backend-implementation
 * function is exposed by name — the vtable is the only contract. */
extern const radio_backend_ops hamlib_backend_ops;
extern const radio_backend_ops sbitx_backend_ops;

static const radio_backend_ops *radio_backend_ops_for_kind(radio_backend_kind kind)
{
    switch (kind)
    {
    case RADIO_BACKEND_HFSIGNALS:
        return &sbitx_backend_ops;
    case RADIO_BACKEND_HAMLIB:
    default:
        return &hamlib_backend_ops;
    }
}

static const radio_backend_ops *radio_backend_ops_from_radio(const radio *radio_h)
{
    if (!radio_h || !radio_h->backend_ops)
        return NULL;

    return radio_h->backend_ops;
}

bool radio_backend_detect(const char *cfg_radio_path, radio_backend_selection *selection)
{
    if (!selection)
        return false;

    selection->kind = RADIO_BACKEND_HAMLIB;
    cfg_detect_backend(cfg_radio_path, &selection->kind);
    selection->ops = radio_backend_ops_for_kind(selection->kind);
    return selection->ops != NULL;
}

void radio_backend_configure(radio *radio_h, const radio_backend_selection *selection)
{
    if (!radio_h || !selection)
        return;

    radio_h->backend_kind = selection->kind;
    radio_h->backend_ops = selection->ops;
}

int radio_backend_run(const radio_backend_selection *selection,
                      const radio_daemon_runtime *runtime)
{
    if (!selection || !selection->ops || !runtime)
        return -1;

    /* Both backends now run through the same daemon-core loop. The
     * backend's init op handles backend-specific bring-up
     * (hamlib_init / sbitx hw_init+dsp_init+sound_system_init). */
    return radio_daemon_core_run(selection, runtime);
}

int radio_backend_force_ptt_off(const radio_backend_selection *selection,
                                const char *cfg_radio_path)
{
    static radio radio_h;

    if (!selection || !selection->ops || !selection->ops->force_ptt_off)
        return -1;

    memset(&radio_h, 0, sizeof(radio_h));
    radio_backend_configure(&radio_h, selection);
    pthread_mutex_init(&radio_h.cfg_mutex, NULL);
    if (!init_config_radio(&radio_h, cfg_radio_path))
        return -1;
    radio_backend_configure(&radio_h, selection);

    bool ok = selection->ops->force_ptt_off(&radio_h);
    close_config_radio(&radio_h);
    HLOGI(LOG_C, "PTT off %s", ok ? "sent" : "FAILED");
    return ok ? 0 : -1;
}

bool radio_backend_init(radio *radio_h)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    bool ok = ops && ops->init ? ops->init(radio_h) : false;
    /* Both network servers come up after the backend, because each asks the
     * open rig what it can do. */
    rig_server_start(radio_h);
    cat_server_start(radio_h);
    return ok;
}

void radio_backend_shutdown(radio *radio_h)
{
    cat_server_stop();
    rig_server_stop();
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->shutdown)
        ops->shutdown(radio_h);
}

void *radio_backend_io_thread(void *radio_h_v)
{
    radio *radio_h = (radio *) radio_h_v;
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);

    if (!ops || !ops->io_thread)
        return NULL;

    return ops->io_thread(radio_h_v);
}

bool radio_backend_tuning_free(const radio *radio_h)
{
    return radio_h->owner == RADIO_OWNER_NONE;
}

bool radio_backend_ptt_free(const radio *radio_h, ptt_source src, long id)
{
    const uint8_t owner = radio_h->owner;
    if (owner == RADIO_OWNER_NONE || (src == PTT_SRC_MODEM && id == ALE_LINK_PTT_ID))
        return true;
    const bool mercury = src == PTT_SRC_MODEM &&
        (id == MERCURY_LINK_PTT_ID || (id >= 0 && radio_h->mercury_rtp_id == (uint64_t) id + 1));
    if (owner == RADIO_OWNER_ALE_DATA)
        return mercury;
    if (owner != RADIO_OWNER_ALE_CHANNEL)
        return false;
    return src == PTT_SRC_WEBSOCKET || src == PTT_SRC_RIGCTLD || src == PTT_SRC_CAT ||
           src == PTT_SRC_SHM || (src == PTT_SRC_MODEM && id >= 0 && !mercury);
}

/* An operator's change while ALE owns the radio: refused, and said so once
 * per run of them, as a client may retry. */
static bool tuning_refused(radio *radio_h, const char *what)
{
    static _Atomic bool logged;
    if (radio_backend_tuning_free(radio_h))
    {
        atomic_store(&logged, false);
        return false;
    }
    if (!atomic_exchange(&logged, true))
        HLOGW(LOG_C, "%s refused: ALE owns the radio (ale.stop releases it)", what);
    return true;
}

bool radio_backend_set_frequency(radio *radio_h, uint32_t frequency, uint32_t profile)
{
    if (tuning_refused(radio_h, "frequency change"))
        return false;
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->set_frequency)
        ops->set_frequency(radio_h, frequency, profile);
    return true;
}

bool radio_backend_retune(radio *radio_h, uint32_t frequency, uint16_t mode)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    return ops && ops->retune && ops->retune(radio_h, frequency, mode);
}

bool radio_backend_borrow_profile(radio *radio_h, uint32_t profile, uint32_t frequency, uint16_t mode)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    return profile < radio_h->profiles_count && ops && ops->borrow_profile
           && ops->borrow_profile(radio_h, profile, frequency, mode);
}

static void ptt_check_ownerless(radio *radio_h);

bool radio_backend_set_mode(radio *radio_h, uint16_t mode, uint32_t profile)
{
    if (tuning_refused(radio_h, "mode change"))
        return false;
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->set_mode)
        ops->set_mode(radio_h, mode, profile);
    ptt_check_ownerless(radio_h);
    return true;
}

/* Serialises every PTT change with the owner bookkeeping, so a release can
 * never unkey a transmission that another client started in between. */
static pthread_mutex_t ptt_lock = PTHREAD_MUTEX_INITIALIZER;
static ptt_source ptt_owner_src = PTT_SRC_NONE;
static long ptt_owner_id = 0;
/* Key-ups from receive (ptt_apply), under ptt_lock: the transmit watchdog
 * restarts its count at each, however short the receive between them. */
static uint32_t ptt_keyups = 0;

static const char *ptt_source_name(ptt_source src)
{
    switch (src)
    {
    case PTT_SRC_INTERNAL:  return "internal";
    case PTT_SRC_SHM:       return "shm pid";
    case PTT_SRC_RIGCTLD:   return "rigctld fd";
    case PTT_SRC_CAT:       return "cat fd";
    case PTT_SRC_WEBSOCKET: return "websocket conn";
    case PTT_SRC_MODEM:     return "modem";
    case PTT_SRC_TXCAL:     return "TX calibration";
    default:                return "none";
    }
}

/* ALE's own keying is a modem's (modem_audio); the daemon's (an SWR trip) is
 * internal. */
static bool is_ale(ptt_source src, long id)
{
    return src == PTT_SRC_MODEM && id == ALE_LINK_PTT_ID;
}

static int64_t mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t) t.tv_sec * MS_PER_S + t.tv_nsec / NS_PER_MS;
}

/* The last over by anyone but ALE not ended by its client yet (under
 * ptt_lock): ALE may take the radio back before its PTT off arrives. */
static ptt_source other_src = PTT_SRC_NONE;
static long other_id;
static bool ale_keyed;          /* ALE's over is the one on */

/* A PTT off while ALE has the radio to itself. True when it is only the end
 * of that client's own over, begun before ALE took the radio back, or a
 * modem's, which nobody's hand is on: ALE goes on, and only that client's
 * over is unkeyed. Anyone else's is the unconditional kill. */
static bool ends_only_its_own(ptt_source src, long id)
{
    bool own = false;

    pthread_mutex_lock(&ptt_lock);
    if (src == other_src && id == other_id)
    {
        own = true;
        other_src = PTT_SRC_NONE;
        other_id = 0;
    }
    pthread_mutex_unlock(&ptt_lock);
    return own || src == PTT_SRC_MODEM;
}

/* The websocket connections whose WebRTC session carries a microphone, under
 * ptt_lock; 0: a free slot. Known before the first packet: a browser may keep
 * its track disabled until its key-up is granted. */
static long web_mics[RADIO_WEB_MICS_MAX];

static int web_mic_slot(long conn)
{
    for (int i = 0; i < RADIO_WEB_MICS_MAX; i++)
        if (web_mics[i] == conn)
            return i;
    return -1;
}

void radio_backend_web_mic(long conn, bool on)
{
    if (conn <= 0)
        return;
    pthread_mutex_lock(&ptt_lock);
    int i = web_mic_slot(conn);
    if (on && i < 0 && (i = web_mic_slot(0)) >= 0)
        web_mics[i] = conn;
    else if (!on && i >= 0)
        web_mics[i] = 0;
    pthread_mutex_unlock(&ptt_lock);
}

/* Under ptt_lock, with the owner already updated: keying records its owner
 * first, unkeying clears it first. */
static void ptt_apply(radio *radio_h, bool txrx_state)
{
    /* read before the backend lookup, whose NULL check would make GCC
     * take radio_h for possibly NULL here (-Wstringop-overflow) */
    if (txrx_state == IN_TX && radio_h->txrx_state == IN_RX)
        ptt_keyups++;
    /* Before the backend keys: its DSP asks from the first block on, and the
     * browser's packets wait for ptt_lock until the key-up is done. A client
     * that sends no audio (the station's own screen) means the station's
     * microphone. */
    if (txrx_state == IN_TX)
        radio_h->tx_web_audio = ptt_owner_src == PTT_SRC_WEBSOCKET && ptt_owner_id > 0 &&
                                 web_mic_slot(ptt_owner_id) >= 0;
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->set_txrx_state)
        ops->set_txrx_state(radio_h, txrx_state);
    if (radio_h->txrx_state != IN_TX)
        radio_h->tx_web_audio = false;      /* unkeyed, or the key-up refused */
    if (txrx_state == IN_TX)
    {
        ale_keyed = is_ale(ptt_owner_src, ptt_owner_id);
        if (!ale_keyed && ptt_owner_src != PTT_SRC_INTERNAL)
        {
            other_src = ptt_owner_src;
            other_id = ptt_owner_id;
        }
    }
    else
    {
        if (!ale_keyed)
        {
            other_src = PTT_SRC_NONE;       /* that over has ended */
            other_id = 0;
        }
        ale_keyed = false;
    }
    /* radio:ptt_other_*, for ALE's data hand-off */
    if (txrx_state == IN_TX ? !is_ale(ptt_owner_src, ptt_owner_id)
                            : atomic_load(&radio_h->ptt_other_keyed))
    {
        atomic_store(&radio_h->ptt_other_ms, mono_ms());
        atomic_store(&radio_h->ptt_other_keyed, txrx_state == IN_TX);
    }
}

void radio_backend_set_ptt(radio *radio_h, bool txrx_state,
                           ptt_source src, long id)
{
    if (src != PTT_SRC_INTERNAL && !is_ale(src, id) && radio_h->owner != RADIO_OWNER_NONE)
    {
        if (txrx_state == IN_RX && radio_h->owner == RADIO_OWNER_ALE_FULL)
        {
            if (ends_only_its_own(src, id))
            {
                radio_backend_end_ptt(radio_h, src, id);
                return;
            }
            atomic_store(&radio_h->ale_stop_asked, true);   /* the unconditional kill */
        }
    }
    pthread_mutex_lock(&ptt_lock);
    if (txrx_state == IN_TX)
    {
        if (!radio_backend_ptt_free(radio_h, src, id))
        {
            pthread_mutex_unlock(&ptt_lock);
            HLOGW(LOG_C, "PTT ON by %s %ld refused: ALE owns the radio", ptt_source_name(src), id);
            return;
        }
        ptt_owner_src = src;
        ptt_owner_id = id;
    }
    else
    {
        ptt_owner_src = PTT_SRC_NONE;
        ptt_owner_id = 0;
    }
    if (src != PTT_SRC_INTERNAL)
        HLOGI(LOG_C, "PTT %s by %s %ld",
               txrx_state == IN_TX ? "ON" : "OFF", ptt_source_name(src), id);
    ptt_apply(radio_h, txrx_state);
    pthread_mutex_unlock(&ptt_lock);
}

void radio_backend_end_ptt(radio *radio_h, ptt_source src, long id)
{
    pthread_mutex_lock(&ptt_lock);
    if (src != PTT_SRC_NONE && ptt_owner_src == src && ptt_owner_id == id)
    {
        ptt_owner_src = PTT_SRC_NONE;
        ptt_owner_id = 0;
        HLOGI(LOG_C, "PTT OFF by %s %ld", ptt_source_name(src), id);
        ptt_apply(radio_h, IN_RX);
    }
    pthread_mutex_unlock(&ptt_lock);
}

int radio_backend_claim_ptt(radio *radio_h, ptt_source src, long id)
{
    int rc = 0;

    pthread_mutex_lock(&ptt_lock);
    if (!radio_backend_ptt_free(radio_h, src, id))
        rc = -1;
    else if (ptt_owner_src != PTT_SRC_NONE && !(ptt_owner_src == src && ptt_owner_id == id))
        rc = -1;
    else if (ptt_owner_src == PTT_SRC_NONE && radio_h->txrx_state == IN_TX)
        rc = -1;                        /* keyed with no owner on record */
    else if (ptt_owner_src == PTT_SRC_NONE)
    {
        ptt_owner_src = src;
        ptt_owner_id = id;
        HLOGI(LOG_C, "PTT ON by %s %ld", ptt_source_name(src), id);
        ptt_apply(radio_h, IN_TX);
    }
    pthread_mutex_unlock(&ptt_lock);
    return rc;
}

/* Serialize the initial ALE takeover with PTT before borrowing a profile. */
bool radio_backend_claim_ale(radio *radio_h)
{
    pthread_mutex_lock(&ptt_lock);
    const bool free = !radio_h->tx_cal_request && radio_h->tx_cal_status != TX_CAL_RUNNING &&
                      radio_h->owner == RADIO_OWNER_NONE &&
                      radio_h->txrx_state == IN_RX && ptt_owner_src == PTT_SRC_NONE;
    if (free)
        radio_h->owner = RADIO_OWNER_ALE_FULL;
    pthread_mutex_unlock(&ptt_lock);
    return free;
}

bool radio_backend_reclaim_ale_voice(radio *radio_h)
{
    pthread_mutex_lock(&ptt_lock);
    const bool idle = (radio_h->owner == RADIO_OWNER_ALE_CHANNEL || radio_h->owner == RADIO_OWNER_ALE_FULL)
                      && ptt_owner_src == PTT_SRC_NONE && radio_h->txrx_state == IN_RX;
    if (idle)
        radio_h->owner = RADIO_OWNER_ALE_FULL;
    pthread_mutex_unlock(&ptt_lock);
    return idle;
}

bool radio_backend_unkey_ptt(radio *radio_h, ptt_source src, long id)
{
    bool unkeyed = false;

    pthread_mutex_lock(&ptt_lock);
    if (src != PTT_SRC_NONE && ptt_owner_src == src && ptt_owner_id == id)
    {
        ptt_owner_src = PTT_SRC_NONE;
        ptt_owner_id = 0;
        HLOGI(LOG_C, "PTT OFF by %s %ld", ptt_source_name(src), id);
        ptt_apply(radio_h, IN_RX);
        unkeyed = true;
    }
    else if (src != PTT_SRC_NONE && ptt_owner_src == PTT_SRC_NONE &&
             radio_h->txrx_state == IN_TX)
    {
        /* a broadcast whose keyer went away: anyone may end it */
        HLOGI(LOG_C, "PTT OFF by %s %ld (it had no owner)", ptt_source_name(src), id);
        ptt_apply(radio_h, IN_RX);
        unkeyed = true;
    }
    pthread_mutex_unlock(&ptt_lock);
    return unkeyed;
}

static bool holds_ptt_locked(radio *r, ptt_source src, long id)
{
    return src != PTT_SRC_NONE && ptt_owner_src == src && ptt_owner_id == id &&
           r->txrx_state == IN_TX;
}

bool radio_backend_holds_ptt(radio *radio_h, ptt_source src, long id)
{
    pthread_mutex_lock(&ptt_lock);
    bool holds = holds_ptt_locked(radio_h, src, id);
    pthread_mutex_unlock(&ptt_lock);
    return holds;
}

/* Serialize admission and the write with unkey, including its queue flush.
 * Recording and FFT work stay outside the PTT critical section. */
bool radio_backend_queue_web_audio(radio *r, long conn, const int16_t *samples, size_t n)
{
    pthread_mutex_lock(&ptt_lock);
    bool queued = holds_ptt_locked(r, PTT_SRC_WEBSOCKET, conn) &&
                  media_ring_push(&r->tx_audio_ring, samples, n, r);
    if (queued)
    {
        r->tx_web_audio = true;
        /* An SWR trip or the station's own key unkeys without ptt_lock: it
         * must not leave the flag for the next over. */
        if (r->txrx_state != IN_TX)
            r->tx_web_audio = false;
    }
    pthread_mutex_unlock(&ptt_lock);
    return queued;
}

/* AM and DRM are broadcast modes: a transmission goes on until someone
 * sends ptt_off (or SWR protection trips), not only while the client that
 * keyed it stays connected. */
static bool ptt_survives_holder(const radio *radio_h)
{
    uint16_t mode;

    if (radio_h->profile_active_idx >= radio_h->profiles_count)
        return false;
    mode = radio_h->profiles[radio_h->profile_active_idx].mode;
    return mode == MODE_AM || mode == MODE_DRM;
}

bool radio_backend_release_ptt(radio *radio_h, ptt_source src, long id,
                               const char *why)
{
    bool released = false;

    pthread_mutex_lock(&ptt_lock);
    if (src != PTT_SRC_NONE && ptt_owner_src == src && ptt_owner_id == id)
    {
        /* no owner from here on: any client's ptt_off ends it, and no
         * modem can claim the transmission */
        ptt_owner_src = PTT_SRC_NONE;
        ptt_owner_id = 0;
        if (ptt_survives_holder(radio_h) && radio_h->txrx_state == IN_TX)
        {
            HLOGI(LOG_C, "PTT stays ON (%s): %s %ld %s while keyed",
                   radio_h->profiles[radio_h->profile_active_idx].mode == MODE_AM ? "AM" : "DRM",
                   ptt_source_name(src), id, why);
        }
        else
        {
            HLOGI(LOG_C, "PTT OFF, %s %ld %s while keyed",
                   ptt_source_name(src), id, why);
            ptt_apply(radio_h, IN_RX);
            released = true;
        }
    }
    pthread_mutex_unlock(&ptt_lock);

    return released;
}

/* A transmission with no owner goes on only in AM and DRM: out of them (a
 * mode or profile change), it ends. */
static void ptt_check_ownerless(radio *radio_h)
{
    pthread_mutex_lock(&ptt_lock);
    if (ptt_owner_src == PTT_SRC_NONE && radio_h->txrx_state == IN_TX &&
        !ptt_survives_holder(radio_h))
    {
        HLOGI(LOG_C, "PTT OFF: it had no owner, and the mode is no longer AM or DRM");
        ptt_apply(radio_h, IN_RX);
    }
    pthread_mutex_unlock(&ptt_lock);
}

void radio_backend_set_txrx_state(radio *radio_h, bool txrx_state)
{
    radio_backend_set_ptt(radio_h, txrx_state, PTT_SRC_INTERNAL, 0);
}

/* ── transmit timeout ─────────────────────────────────────────────────
 * One transmission may last tx_timeout_s at most, whoever keyed it: a
 * websocket or API client, CAT, rigctld, a modem, ALE, or the rig's own
 * front panel.  The watchdog follows txrx_state, so it sees every one of
 * them, and counts from the key-up (ptt_keyups), so a client that re-sends
 * PTT on while keyed does not restart it.  AM and DRM broadcasts are
 * exempt: they stay keyed until someone unkeys them (ptt_survives_holder);
 * so is a TX calibration, which has its own limit. */

static int64_t tx_watch_since_ms = 0;   /* this transmission's start; 0 in receive */
static uint32_t tx_watch_keyups = 0;

/* Power and SWR readings that stopped while transmitting raise an alert,
 * whatever stopped them (the meter, the CAT link, the poller). The
 * transmission goes on. */
static void tx_meter_watch(radio *radio_h, int64_t now)
{
    if (radio_h->txrx_state != IN_TX || tx_watch_since_ms == 0)
        return;
    int64_t good = radio_h->tx_meter_good_ms;
    if (good < tx_watch_since_ms)
        good = tx_watch_since_ms;
    if (now - good >= TX_ALERT_METER_MS && tx_alert_raise(radio_h, TX_ALERT_METER))
        HLOGW(LOG_C, "TX meter alert: no good power and SWR reading for %d ms; "
              "the transmission goes on", TX_ALERT_METER_MS);
}

void radio_backend_tx_watchdog(radio *radio_h, int64_t now)
{
    pthread_mutex_lock(&ptt_lock);
    tx_meter_watch(radio_h, now);
    if (radio_h->txrx_state != IN_TX)
    {
        tx_watch_since_ms = 0;
    }
    else if (tx_watch_since_ms == 0 || tx_watch_keyups != ptt_keyups)
    {
        tx_watch_since_ms = now;
        tx_watch_keyups = ptt_keyups;
        atomic_store(&radio_h->tx_timed_out, false);
    }
    else
    {
        uint32_t limit_s = radio_h->tx_timeout_s;
        if (limit_s != 0 && !ptt_survives_holder(radio_h) &&
            ptt_owner_src != PTT_SRC_TXCAL &&
            now - tx_watch_since_ms >= (int64_t) limit_s * MS_PER_S)
        {
            HLOGW(LOG_C, "PTT OFF: transmit timeout, keyed for %u s by %s %ld",
                  limit_s, ptt_source_name(ptt_owner_src), ptt_owner_id);
            ptt_owner_src = PTT_SRC_NONE;
            ptt_owner_id = 0;
            ptt_apply(radio_h, IN_RX);
            atomic_store(&radio_h->tx_timed_out, true);
            tx_watch_since_ms = 0;
        }
    }
    pthread_mutex_unlock(&ptt_lock);
}

void *radio_backend_tx_watchdog_thread(void *radio_h_v)
{
    radio *radio_h = (radio *) radio_h_v;
    const struct timespec tick = {
        .tv_sec = TX_WATCHDOG_TICK_MS / MS_PER_S,
        .tv_nsec = (TX_WATCHDOG_TICK_MS % MS_PER_S) * NS_PER_MS,
    };

    while (!shutdown_)
    {
        radio_backend_tx_watchdog(radio_h, mono_ms());
        nanosleep(&tick, NULL);
    }
    return NULL;
}

void radio_backend_set_tx_timeout(radio *radio_h, uint32_t seconds)
{
    if (seconds == radio_h->tx_timeout_s)
        return;
    radio_h->tx_timeout_s = seconds;

    char val[16];
    snprintf(val, sizeof(val), "%u", seconds);
    if (cfg_set(radio_h, radio_h->cfg_radio, "main:tx_timeout", val) != 0)
        HLOGE(LOG_C, "tx_timeout: cannot save it to the configuration");
    radio_h->cfg_radio_dirty = true;
    HLOGI(LOG_C, "transmit timeout: %u s%s", seconds, seconds ? "" : " (none)");
}

void radio_backend_set_tx_power_alert(radio *radio_h, uint32_t watts)
{
    if (watts == radio_h->tx_power_alert_w)
        return;
    radio_h->tx_power_alert_w = watts;

    char val[16];
    snprintf(val, sizeof(val), "%u", watts);
    if (cfg_set(radio_h, radio_h->cfg_radio, "main:tx_power_alert", val) != 0)
        HLOGE(LOG_C, "tx_power_alert: cannot save it to the configuration");
    radio_h->cfg_radio_dirty = true;
    HLOGI(LOG_C, "TX power alert: %u W%s", watts, watts ? "" : " (none)");
}

void radio_backend_set_bfo(radio *radio_h, uint32_t frequency)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->set_bfo)
        ops->set_bfo(radio_h, frequency);
}

void radio_backend_set_reflected_threshold(radio *radio_h, uint32_t ref_threshold)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->set_reflected_threshold)
        ops->set_reflected_threshold(radio_h, ref_threshold);
}

void radio_backend_set_speaker_volume(radio *radio_h, uint32_t speaker_level, uint32_t profile)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->set_speaker_volume)
        ops->set_speaker_volume(radio_h, speaker_level, profile);
}

void radio_backend_set_serial(radio *radio_h, uint32_t serial)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->set_serial)
        ops->set_serial(radio_h, serial);
}

void radio_backend_set_profile_timeout(radio *radio_h, int32_t timeout)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->set_profile_timeout)
        ops->set_profile_timeout(radio_h, timeout);
}

void radio_backend_set_power_level(radio *radio_h, uint16_t power_level, uint32_t profile)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->set_power_level)
        ops->set_power_level(radio_h, power_level, profile);
}

/* D-STAR digital voice is the profile's mode: ON switches the profile to
 * MODE_DSTAR, remembering the mode it leaves in profileN:dv_restore_mode,
 * and OFF switches back and empties the key. A non-empty key therefore
 * means "in D-STAR because digital voice is on". */
static void set_dstar_digital_voice(radio *radio_h, bool digital_voice, uint32_t profile)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    radio_profile *p = &radio_h->profiles[profile];
    char key[64];

    /* a RADEv2 flag still set would run both codecs */
    if (p->digital_voice && ops && ops->set_digital_voice)
    {
        ops->set_digital_voice(radio_h, false, profile);
        cfg_save_profile_u32(radio_h, profile, "digital_voice", 0);
    }

    snprintf(key, sizeof(key), "profile%u:dv_restore_mode", profile);
    if (digital_voice && p->mode != MODE_DSTAR)
    {
        p->dv_restore_mode = p->mode;
        cfg_set(radio_h, radio_h->cfg_user, key, cfg_mode_name(p->mode));
        radio_h->cfg_user_dirty = true;
        radio_backend_set_mode(radio_h, MODE_DSTAR, profile);
    }
    else if (!digital_voice && p->mode == MODE_DSTAR)
    {
        radio_backend_set_mode(radio_h, p->dv_restore_mode, profile);
        cfg_set(radio_h, radio_h->cfg_user, key, "");
        radio_h->cfg_user_dirty = true;
    }
}

/* Switching codec mid-over would cut it without its end: a D-STAR over
 * left without its EOT starts the next one with stale TX state (no
 * preamble or header), and RADEv2 would start mid-transmission. */
static bool digital_voice_may_change(const radio *radio_h)
{
    if (radio_h->txrx_state != IN_TX)
        return true;
    HLOGE(LOG_C, "set_digital_voice: refused while transmitting");
    return false;
}

bool radio_backend_set_digital_voice(radio *radio_h, bool digital_voice, uint32_t profile)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);

    if (!radio_h || profile >= radio_h->profiles_count)
        return false;

    if (radio_backend_get_digital_voice(radio_h, profile) == digital_voice)
        return true;

    if (tuning_refused(radio_h, "digital voice change") || !digital_voice_may_change(radio_h))
        return false;

    if (radio_h->digital_voice_codec == DV_CODEC_DSTAR)
    {
        set_dstar_digital_voice(radio_h, digital_voice, profile);
        return true;
    }

    if (ops && ops->set_digital_voice)
    {
        ops->set_digital_voice(radio_h, digital_voice, profile);
        cfg_save_profile_u32(radio_h, profile, "digital_voice", digital_voice);
    }
    return true;
}

bool radio_backend_borrow_digital_voice(radio *radio_h, bool digital_voice, uint32_t profile)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);

    if (!radio_h || profile >= radio_h->profiles_count)
        return false;

    if (radio_backend_get_digital_voice(radio_h, profile) == digital_voice)
        return true;

    if (!digital_voice_may_change(radio_h))
        return false;

    if (radio_h->digital_voice_codec == DV_CODEC_DSTAR)
    {
        radio_profile *p = &radio_h->profiles[profile];
        if (digital_voice)
            return false;
        if (profile == radio_h->profile_active_idx)
            return radio_backend_retune(radio_h, p->freq, p->dv_restore_mode);
        p->mode = p->dv_restore_mode;
        return true;
    }

    if (ops && ops->set_digital_voice)
        ops->set_digital_voice(radio_h, digital_voice, profile);
    return true;
}

bool radio_backend_get_digital_voice(const radio *radio_h, uint32_t profile)
{
    const radio_profile *p;

    if (!radio_h || profile >= radio_h->profiles_count)
        return false;

    p = &radio_h->profiles[profile];
    if (radio_h->digital_voice_codec == DV_CODEC_DSTAR)
        return p->mode == MODE_DSTAR;
    return p->digital_voice;
}

bool radio_backend_dv_codec_supported(const radio *radio_h, uint16_t codec)
{
    /* The hamlib backend's D-STAR is not a digital voice path yet: a rig
     * without native DV cannot carry 4800 baud GMSK through its SSB audio,
     * and a rig with native DV (IC-7100) wants speech, not the daemon's
     * GMSK. MODE_DSTAR stays selectable there, as a mode. */
    return codec != DV_CODEC_DSTAR || radio_h->backend_kind != RADIO_BACKEND_HAMLIB;
}

bool radio_backend_set_digital_voice_codec(radio *radio_h, uint16_t codec)
{
    bool on[MAX_RADIO_PROFILES];
    uint32_t k;

    if (!radio_h || !radio_backend_dv_codec_supported(radio_h, codec))
        return false;
    if (radio_h->digital_voice_codec == codec)
        return true;
    if (tuning_refused(radio_h, "digital_voice_codec"))
        return false;
    if (radio_h->txrx_state == IN_TX)
    {
        HLOGE(LOG_C, "digital_voice_codec: refused while transmitting");
        return false;
    }

    /* every profile keeps its digital voice ON or OFF, in the new codec */
    for (k = 0; k < radio_h->profiles_count && k < MAX_RADIO_PROFILES; k++)
    {
        on[k] = radio_backend_get_digital_voice(radio_h, k);
        if (on[k])
            radio_backend_set_digital_voice(radio_h, false, k);
    }

    radio_h->digital_voice_codec = codec;
    cfg_set(radio_h, radio_h->cfg_radio, "main:digital_voice_codec",
            cfg_dv_codec_name(codec));
    radio_h->cfg_radio_dirty = true;

    for (k = 0; k < radio_h->profiles_count && k < MAX_RADIO_PROFILES; k++)
        if (on[k])
            radio_backend_set_digital_voice(radio_h, true, k);
    return true;
}

void radio_backend_set_step_size(radio *radio_h, uint32_t step_size)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->set_step_size)
        ops->set_step_size(radio_h, step_size);
}

void radio_backend_set_tone_generation(radio *radio_h, bool tone_generation)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->set_tone_generation)
        ops->set_tone_generation(radio_h, tone_generation);
}

bool radio_backend_set_profile(radio *radio_h, uint32_t profile)
{
    if (tuning_refused(radio_h, "profile change"))
        return false;
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->set_profile)
        ops->set_profile(radio_h, profile);
    ptt_check_ownerless(radio_h);
    return true;
}

uint32_t radio_backend_get_fwd_power(radio *radio_h)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->get_fwd_power)
        return ops->get_fwd_power(radio_h);

    return radio_h ? radio_h->fwd_power : 0;
}

uint32_t radio_backend_get_ref_power(radio *radio_h)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->get_ref_power)
        return ops->get_ref_power(radio_h);

    return radio_h ? radio_h->ref_power : 0;
}

uint32_t radio_backend_last_fwd_power(radio *radio_h)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->last_fwd_power)
        return ops->last_fwd_power(radio_h);

    return radio_h ? radio_h->fwd_power : 0;
}

uint32_t radio_backend_last_ref_power(radio *radio_h)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->last_ref_power)
        return ops->last_ref_power(radio_h);

    return radio_h ? radio_h->ref_power : 0;
}

uint32_t radio_backend_last_swr(radio *radio_h)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    return ops && ops->last_swr ? ops->last_swr(radio_h) : 10;
}

uint32_t radio_backend_get_swr(radio *radio_h)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (ops && ops->get_swr)
        return ops->get_swr(radio_h);

    return 10;
}

void radio_backend_reset_protection(radio *radio_h)
{
    const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h);
    if (!radio_h)
        return;
    if (ops && ops->reset_protection)
        ops->reset_protection(radio_h);
    radio_h->swr_protection_enabled = false;
}

/* ── generic control dispatch ─────────────────────────────────────────
 * A backend that does not implement an op simply leaves the slot NULL and
 * the control reports "not supported" rather than lying with a fake value.
 * That is what lets the websocket UI and rigctld clients render only what
 * the connected rig can really do. */

#define BACKEND_OPS() const radio_backend_ops *ops = radio_backend_ops_from_radio(radio_h)

int radio_backend_get_level(radio *radio_h, const char *name, double *out)
{
    BACKEND_OPS();
    if (!ops || !ops->get_level) return RADIO_CTRL_ENOTSUP;
    return ops->get_level(radio_h, name, out);
}

int radio_backend_set_level(radio *radio_h, const char *name, double value)
{
    BACKEND_OPS();
    if (!ops || !ops->set_level) return RADIO_CTRL_ENOTSUP;
    return ops->set_level(radio_h, name, value);
}

int radio_backend_get_func(radio *radio_h, const char *name, int *out)
{
    BACKEND_OPS();
    if (!ops || !ops->get_func) return RADIO_CTRL_ENOTSUP;
    return ops->get_func(radio_h, name, out);
}

int radio_backend_set_func(radio *radio_h, const char *name, int on)
{
    BACKEND_OPS();
    if (!ops || !ops->set_func) return RADIO_CTRL_ENOTSUP;
    return ops->set_func(radio_h, name, on);
}

int radio_backend_get_parm(radio *radio_h, const char *name, double *out)
{
    BACKEND_OPS();
    if (!ops || !ops->get_parm) return RADIO_CTRL_ENOTSUP;
    return ops->get_parm(radio_h, name, out);
}

int radio_backend_set_parm(radio *radio_h, const char *name, double value)
{
    BACKEND_OPS();
    if (!ops || !ops->set_parm) return RADIO_CTRL_ENOTSUP;
    return ops->set_parm(radio_h, name, value);
}

size_t radio_backend_enumerate_controls(radio *radio_h, radio_ctrl_info *out, size_t max)
{
    BACKEND_OPS();
    if (!ops || !ops->enumerate_controls) return 0;
    return ops->enumerate_controls(radio_h, out, max);
}

int radio_backend_get_vfo(radio *radio_h, char *out, size_t out_len)
{
    BACKEND_OPS();
    if (!ops || !ops->get_vfo) return RADIO_CTRL_ENOTSUP;
    return ops->get_vfo(radio_h, out, out_len);
}

int radio_backend_set_vfo(radio *radio_h, const char *vfo)
{
    BACKEND_OPS();
    if (!ops || !ops->set_vfo) return RADIO_CTRL_ENOTSUP;
    return ops->set_vfo(radio_h, vfo);
}

int radio_backend_get_split(radio *radio_h, int *on, char *tx_vfo, size_t tx_vfo_len)
{
    BACKEND_OPS();
    if (!ops || !ops->get_split) return RADIO_CTRL_ENOTSUP;
    return ops->get_split(radio_h, on, tx_vfo, tx_vfo_len);
}

int radio_backend_set_split(radio *radio_h, int on, const char *tx_vfo)
{
    BACKEND_OPS();
    if (!ops || !ops->set_split) return RADIO_CTRL_ENOTSUP;
    return ops->set_split(radio_h, on, tx_vfo);
}

int radio_backend_get_split_freq(radio *radio_h, uint32_t *hz)
{
    BACKEND_OPS();
    if (!ops || !ops->get_split_freq) return RADIO_CTRL_ENOTSUP;
    return ops->get_split_freq(radio_h, hz);
}

int radio_backend_set_split_freq(radio *radio_h, uint32_t hz)
{
    BACKEND_OPS();
    if (!ops || !ops->set_split_freq) return RADIO_CTRL_ENOTSUP;
    return ops->set_split_freq(radio_h, hz);
}

int radio_backend_get_split_mode(radio *radio_h, char *mode, size_t mode_len, uint32_t *width)
{
    BACKEND_OPS();
    if (!ops || !ops->get_split_mode) return RADIO_CTRL_ENOTSUP;
    return ops->get_split_mode(radio_h, mode, mode_len, width);
}

int radio_backend_set_split_mode(radio *radio_h, const char *mode, uint32_t width)
{
    BACKEND_OPS();
    if (!ops || !ops->set_split_mode) return RADIO_CTRL_ENOTSUP;
    return ops->set_split_mode(radio_h, mode, width);
}

int radio_backend_get_rit(radio *radio_h, int32_t *hz)
{
    BACKEND_OPS();
    if (!ops || !ops->get_rit) return RADIO_CTRL_ENOTSUP;
    return ops->get_rit(radio_h, hz);
}

int radio_backend_set_rit(radio *radio_h, int32_t hz)
{
    BACKEND_OPS();
    if (!ops || !ops->set_rit) return RADIO_CTRL_ENOTSUP;
    return ops->set_rit(radio_h, hz);
}

int radio_backend_get_xit(radio *radio_h, int32_t *hz)
{
    BACKEND_OPS();
    if (!ops || !ops->get_xit) return RADIO_CTRL_ENOTSUP;
    return ops->get_xit(radio_h, hz);
}

int radio_backend_set_xit(radio *radio_h, int32_t hz)
{
    BACKEND_OPS();
    if (!ops || !ops->set_xit) return RADIO_CTRL_ENOTSUP;
    return ops->set_xit(radio_h, hz);
}

int radio_backend_get_mode_name(radio *radio_h, char *out, size_t out_len, uint32_t *width)
{
    BACKEND_OPS();
    if (!ops || !ops->get_mode_name) return RADIO_CTRL_ENOTSUP;
    return ops->get_mode_name(radio_h, out, out_len, width);
}

int radio_backend_set_mode_name(radio *radio_h, const char *mode, uint32_t width)
{
    BACKEND_OPS();
    if (!ops || !ops->set_mode_name) return RADIO_CTRL_ENOTSUP;
    if (tuning_refused(radio_h, "mode change")) return RADIO_CTRL_EBUSY;
    int rc = ops->set_mode_name(radio_h, mode, width);
    ptt_check_ownerless(radio_h);
    return rc;
}

int radio_backend_get_width(radio *radio_h, uint32_t *hz)
{
    BACKEND_OPS();
    if (!ops || !ops->get_width) return RADIO_CTRL_ENOTSUP;
    return ops->get_width(radio_h, hz);
}

int radio_backend_set_width(radio *radio_h, uint32_t hz)
{
    BACKEND_OPS();
    if (!ops || !ops->set_width) return RADIO_CTRL_ENOTSUP;
    if (tuning_refused(radio_h, "filter change")) return RADIO_CTRL_EBUSY;
    return ops->set_width(radio_h, hz);
}

int radio_backend_get_ant(radio *radio_h, int *ant)
{
    BACKEND_OPS();
    if (!ops || !ops->get_ant) return RADIO_CTRL_ENOTSUP;
    return ops->get_ant(radio_h, ant);
}

int radio_backend_set_ant(radio *radio_h, int ant)
{
    BACKEND_OPS();
    if (!ops || !ops->set_ant) return RADIO_CTRL_ENOTSUP;
    return ops->set_ant(radio_h, ant);
}

int radio_backend_get_mem(radio *radio_h, int *ch)
{
    BACKEND_OPS();
    if (!ops || !ops->get_mem) return RADIO_CTRL_ENOTSUP;
    return ops->get_mem(radio_h, ch);
}

int radio_backend_set_mem(radio *radio_h, int ch)
{
    BACKEND_OPS();
    if (!ops || !ops->set_mem) return RADIO_CTRL_ENOTSUP;
    return ops->set_mem(radio_h, ch);
}

int radio_backend_get_powerstat(radio *radio_h, int *on)
{
    BACKEND_OPS();
    if (!ops || !ops->get_powerstat) return RADIO_CTRL_ENOTSUP;
    return ops->get_powerstat(radio_h, on);
}

int radio_backend_set_powerstat(radio *radio_h, int on)
{
    BACKEND_OPS();
    if (!ops || !ops->set_powerstat) return RADIO_CTRL_ENOTSUP;
    return ops->set_powerstat(radio_h, on);
}

int radio_backend_vfo_op(radio *radio_h, const char *op)
{
    BACKEND_OPS();
    if (!ops || !ops->vfo_op) return RADIO_CTRL_ENOTSUP;
    return ops->vfo_op(radio_h, op);
}

int radio_backend_send_morse(radio *radio_h, const char *text)
{
    BACKEND_OPS();
    if (!ops || !ops->send_morse) return RADIO_CTRL_ENOTSUP;
    return ops->send_morse(radio_h, text);
}

int radio_backend_stop_morse(radio *radio_h)
{
    BACKEND_OPS();
    if (!ops || !ops->stop_morse) return RADIO_CTRL_ENOTSUP;
    return ops->stop_morse(radio_h);
}

int radio_backend_dump_state(radio *radio_h, char *out, size_t out_len)
{
    BACKEND_OPS();
    if (!ops || !ops->dump_state) return RADIO_CTRL_ENOTSUP;
    return ops->dump_state(radio_h, out, out_len);
}

int radio_backend_cat_raw(radio *radio_h, const uint8_t *req, size_t req_len,
                          uint8_t *reply, size_t reply_max, size_t *reply_len)
{
    BACKEND_OPS();
    if (!ops || !ops->cat_raw) return RADIO_CTRL_ENOTSUP;
    return ops->cat_raw(radio_h, req, req_len, reply, reply_max, reply_len);
}

uint8_t radio_backend_cat_terminator(radio *radio_h)
{
    BACKEND_OPS();
    if (!ops || !ops->cat_terminator) return 0;
    return ops->cat_terminator(radio_h);
}

void radio_backend_reset_timeout_timer(void)
{
    timer_reset = true;
}
