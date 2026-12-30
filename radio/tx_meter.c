/* TX metering and optional guard. No device I/O while holding the meter lock.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "radio.h"
#include "include/radio_cmds.h"
#include <string.h>
#include "radiod_log.h"

/* One radio per daemon. PTT, the poller and SHM run on different threads. */
static pthread_mutex_t meter_lock = PTHREAD_MUTEX_INITIALIZER;

/* Called only under meter_lock. Never acquire the rig or PTT locks here.
 * Latch on the producer side so a later good poll cannot hide a trip from
 * the watchdog. The existing protection bit blocks further key-ups. */
static void trip(radio *r, const char *why)
{
    if (r->tx_guard_fault)
        return;
    r->tx_guard_fault = why;
    r->swr_protection_enabled = true;
    r->tone_generation = 0;
    r->send_ws_update = true;
    const tx_meter_sample *m = &r->tx_meter;
    HLOGW("radio", "TX guard: %s, epoch %llu seq %u flags 0x%x, forward %u/10 W, SWR %u/10, limits %u W and %u/10",
          why, (unsigned long long) m->epoch, m->seq, m->flags, m->fwd_x10, m->swr_x10,
          r->tx_guard_watts, r->reflected_threshold);
}

/* Check each completed, distinct poll once. A measured zero has no
 * defined SWR. Normalized power and the legacy caches are never watts. */
static void guard_poll(radio *r, uint64_t now)
{
    const tx_meter_sample *m = &r->tx_meter;
    tx_meter_status v = tx_meter_evaluate(m, now);
    uint32_t limit = r->reflected_threshold;
    if (!v.fwd || (m->fwd_x10 && !v.swr))
    {
        trip(r, "invalid or stale TX telemetry");
        return;
    }
    bool high_w = m->fwd_x10 >= r->tx_guard_watts * 10u;
    bool high_swr = m->fwd_x10 && m->swr_x10 >= limit;
    if (!tx_guard_swr_limit_ok(limit))
        trip(r, "SWR limit missing");
    else if (high_w && r->tx_guard_high_w)
        trip(r, "forward power");
    else if (high_swr && r->tx_guard_high_swr)
        trip(r, "SWR");
    r->tx_guard_high_w = high_w;
    r->tx_guard_high_swr = high_swr;
}

/* The watchdog holds ptt_lock, so ordinary CAT key/unkey transitions
 * have finished. Time out the first poll as well as a stalled poller. */
bool tx_guard_cut(radio *r, uint64_t now)
{
    pthread_mutex_lock(&meter_lock);
    const tx_meter_sample *m = &r->tx_meter;
    if (!now)
        now = tx_meter_now_us();  /* sample after taking meter_lock */
    bool known = m->flags & TX_METER_STATE_OK;
    if (r->tx_guard_watts && r->txrx_state == IN_TX)
    {
        uint64_t since = m->started_us ? m->started_us : m->epoch;
        if (!known || !(m->flags & TX_METER_TX))
            trip(r, "unconfirmed TX");
        else if (!since || now < since || now - since >= TX_METER_MAX_AGE_MS * 1000u)
            trip(r, "missing TX telemetry");
    }
    bool cut = r->tx_guard_fault && (!known || r->txrx_state == IN_TX);
    pthread_mutex_unlock(&meter_lock);
    return cut;
}

bool tx_guard_reset(radio *r)
{
    pthread_mutex_lock(&meter_lock);
    bool ok = r->txrx_state == IN_RX && r->tx_meter.flags == TX_METER_STATE_OK &&
              r->tx_guard_watts != UINT32_MAX && tx_guard_swr_limit_ok(r->reflected_threshold);
    if (ok)
    {
        r->tx_guard_fault = NULL;
        r->swr_protection_enabled = false;
        r->send_ws_update = true;
    }
    pthread_mutex_unlock(&meter_lock);
    return ok;
}

static void set_meter_state_locked(radio *r, bool tx, bool known)
{
    uint32_t flags = (tx ? TX_METER_TX : 0) | (known ? TX_METER_STATE_OK : 0);
    tx_meter_sample *m = &r->tx_meter;
    if ((m->flags & (TX_METER_TX | TX_METER_STATE_OK)) != flags)
    {
        uint64_t now = tx_meter_now_us();
        /* Keep the last epoch through RX. A lost PTT observation also
         * breaks continuity, even if the rig next reports TX again. */
        uint64_t epoch = m->epoch;
        if (tx && known)
            epoch = now > epoch ? now : epoch + 1;
        r->tx_guard_high_w = r->tx_guard_high_swr = false;
        *m = (tx_meter_sample){ .flags = flags, .epoch = epoch,
            .seq = m->seq + 1 };
    }
}

void tx_guard_ptt_failed(radio *r)
{
    if (!r->tx_guard_watts)
        return;
    pthread_mutex_lock(&meter_lock);
    trip(r, "failed PTT command");
    pthread_mutex_unlock(&meter_lock);
}

void tx_meter_unconfirmed(radio *r)
{
    pthread_mutex_lock(&meter_lock);
    set_meter_state_locked(r, r->txrx_state, false);
    pthread_mutex_unlock(&meter_lock);
}

void tx_meter_state(radio *r, bool tx, bool known)
{
    pthread_mutex_lock(&meter_lock);
    if (r->tx_guard_watts && !known && (tx || r->txrx_state == IN_TX))
        trip(r, "lost PTT readback");
    set_meter_state_locked(r, tx, known);
    r->txrx_state = tx;
    pthread_mutex_unlock(&meter_lock);
}

/* A standalone SWR read (including the protection check) can fail
 * between paired polls. Revoke the ratio without refreshing the age. */
void tx_meter_swr_failed(radio *r)
{
    pthread_mutex_lock(&meter_lock);
    if (r->tx_meter.flags & TX_METER_SWR_OK)
    {
        r->tx_meter.flags &= ~TX_METER_SWR_OK;
        r->tx_meter.swr_x10 = 0;
        r->tx_meter.seq++;
        if (r->tx_guard_watts && r->tx_meter.fwd_x10)
            trip(r, "lost SWR readback");
    }
    pthread_mutex_unlock(&meter_lock);
}

tx_meter_sample tx_meter_begin(radio *r)
{
    pthread_mutex_lock(&meter_lock);
    tx_meter_sample s = { .seq = r->tx_meter.seq, .epoch = r->tx_meter.epoch,
                          .started_us = tx_meter_now_us() };
    pthread_mutex_unlock(&meter_lock);
    return s;
}

void tx_meter_publish(radio *r, tx_meter_sample s)
{
    pthread_mutex_lock(&meter_lock);
    tx_meter_sample *m = &r->tx_meter;
    const uint32_t active = TX_METER_TX | TX_METER_STATE_OK;
    /* Discard an in-flight poll that spanned unkey/re-key. A failed
     * attempt still replaces the preceding pair and advances seq. */
    if (s.seq == m->seq && s.epoch == m->epoch && (m->flags & active) == active)
    {
        s.flags |= active;
        s.seq++;
        /* Even a good poll cannot cover a previous gap between ticks. */
        uint64_t since = m->started_us ? m->started_us : m->epoch;
        *m = s;
        if (r->tx_guard_watts)
        {
            uint64_t now = tx_meter_now_us();
            if (!since || now < since || now - since >= TX_METER_MAX_AGE_MS * 1000u)
                trip(r, "gap in TX telemetry");
            else
                guard_poll(r, now);
        }
    }
    pthread_mutex_unlock(&meter_lock);
}

tx_meter_sample tx_meter_read(radio *r)
{
    pthread_mutex_lock(&meter_lock);
    tx_meter_sample s = r->tx_meter;
    pthread_mutex_unlock(&meter_lock);
    return s;
}

void tx_meter_reply(radio *r, uint8_t page, uint8_t *reply)
{
    tx_meter_sample s = tx_meter_read(r);
    const uint32_t words[TM_PAGES] = {
        [TM_SEQ] = s.seq, [TM_FLAGS] = s.flags,
        [TM_EPOCH_LO] = (uint32_t)s.epoch, [TM_EPOCH_HI] = s.epoch >> 32,
        [TM_TIME_LO] = (uint32_t)s.started_us, [TM_TIME_HI] = s.started_us >> 32,
        [TM_FWD] = s.fwd_x10, [TM_SWR] = s.swr_x10,
        [TM_BRIDGE_RAW] = s.fwd_raw | ((uint32_t)s.ref_raw << 16),
        [TM_COMPENSATION] = s.compensation
    };
    if (page >= TM_PAGES)
    {
        reply[0] = CMD_RESP_WRONG_COMMAND;
        return;
    }
    reply[0] = CMD_RESP_TX_METER_BASE + page;
    memcpy(reply + 1, &words[page], 4);
}
