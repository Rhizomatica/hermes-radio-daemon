/* Read-only TX metering. No device I/O while holding the meter lock.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "radio.h"
#include "include/radio_cmds.h"
#include <string.h>
#include "radiod_log.h"

#define US_PER_MS 1000
#define WATTS_X10 10u   /* fwd_x10 is in tenths of a watt */

/* One radio per daemon. PTT, the poller and SHM run on different threads. */
static pthread_mutex_t meter_lock = PTHREAD_MUTEX_INITIALIZER;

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
        *m = (tx_meter_sample){ .flags = flags, .epoch = epoch,
            .seq = m->seq + 1 };
    }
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
    if (tx && !r->txrx_state)
    {
        r->tx_alerts = 0;
        r->tx_high_polls = 0;
        r->tx_meter_good_ms = (int64_t)(tx_meter_now_us() / US_PER_MS);
    }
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

void tx_meter_poll_ok(radio *r)
{
    r->tx_meter_good_ms = (int64_t)(tx_meter_now_us() / US_PER_MS);
}

/* One poll of the running transmission (under meter_lock). True when it
 * raises the power alert. The transmission goes on. */
static bool power_alert_locked(radio *r, const tx_meter_sample *s)
{
    uint32_t limit = r->tx_power_alert_w;
    if (!limit || !(s->flags & TX_METER_WATTS_OK) ||
        s->fwd_x10 <= (uint64_t)limit * WATTS_X10)
        return false;
    return ++r->tx_high_polls >= TX_ALERT_POWER_POLLS &&
           tx_alert_raise(r, TX_ALERT_POWER);
}

void tx_meter_publish(radio *r, tx_meter_sample s)
{
    bool alert = false;
    pthread_mutex_lock(&meter_lock);
    tx_meter_sample *m = &r->tx_meter;
    const uint32_t active = TX_METER_TX | TX_METER_STATE_OK;
    /* Discard an in-flight poll that spanned unkey/re-key. A failed
     * attempt still replaces the preceding pair and advances seq. */
    if (s.seq == m->seq && s.epoch == m->epoch && (m->flags & active) == active)
    {
        s.flags |= active;
        s.seq++;
        *m = s;
        alert = power_alert_locked(r, &s);
    }
    pthread_mutex_unlock(&meter_lock);
    if (alert)
        HLOGW("radio", "TX power alert: %.1f W forward, above the %u W of tx_power_alert; "
              "the transmission goes on", s.fwd_x10 / (double)WATTS_X10, r->tx_power_alert_w);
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
