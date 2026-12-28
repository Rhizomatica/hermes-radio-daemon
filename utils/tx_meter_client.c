/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "tx_meter_client.h"
#include "include/radio_cmds.h"
#include "include/tx_meter.h"
#include <inttypes.h>
#include <string.h>

static bool read_page(controller_conn *conn, uint8_t page, uint32_t *word)
{
    uint8_t cmd[5] = {page, 0, 0, 0, CMD_GET_TX_METER}, reply[5] = {0};
    if (!radio_cmd(conn, cmd, reply) || reply[0] != CMD_RESP_TX_METER_BASE + page)
        return false;
    memcpy(word, reply + 1, 4);
    return true;
}

static bool read_revision(controller_conn *conn, uint32_t *seq, uint64_t *epoch)
{
    uint32_t lo, hi;
    if (!read_page(conn, TM_SEQ, seq) ||
        !read_page(conn, TM_EPOCH_LO, &lo) ||
        !read_page(conn, TM_EPOCH_HI, &hi))
        return false;
    *epoch = ((uint64_t)hi << 32) | lo;
    return true;
}

/* Leave the connector free for PTT-off between pages. The SHM segment
 * survives a daemon restart, so a new TX can have the same sequence but
 * a different monotonic epoch. Check both around the entire payload. */
static bool read_meter(controller_conn *conn, tx_meter_sample *s)
{
    for (unsigned attempt = 0; attempt < 3; attempt++)
    {
        tx_meter_sample sample;
        uint32_t lo, hi, seq;
        uint64_t epoch;
        if (!read_revision(conn, &sample.seq, &sample.epoch) ||
            !read_page(conn, TM_FLAGS, &sample.flags) ||
            !read_page(conn, TM_TIME_LO, &lo) ||
            !read_page(conn, TM_TIME_HI, &hi) ||
            !read_page(conn, TM_FWD, &sample.fwd_x10) ||
            !read_page(conn, TM_SWR, &sample.swr_x10) ||
            !read_revision(conn, &seq, &epoch))
            return false;
        if (sample.seq != seq || sample.epoch != epoch)
            continue;
        sample.started_us = ((uint64_t)hi << 32) | lo;
        *s = sample;
        return true;
    }
    return false;
}

static const char *boolean(bool v) { return v ? "true" : "false"; }

static void print_meter(FILE *out, const tx_meter_sample *s, uint64_t now)
{
    bool timed = s->started_us && now >= s->started_us;
    uint64_t age = timed ? (now - s->started_us) / 1000 : 0;
    bool fresh = timed && age < TX_METER_MAX_AGE_MS;
    bool tx = s->flags & TX_METER_TX;
    bool known = s->flags & TX_METER_STATE_OK;
    bool active = tx && known && fresh && s->epoch && s->started_us >= s->epoch;
    bool fwd = active && (s->flags & TX_METER_WATTS_OK);
    bool swr = active && (s->flags & TX_METER_SWR_OK) && s->swr_x10 >= 10;
    fprintf(out, "{\"tx\":%s,\"tx_valid\":%s,\"tx_epoch\":%" PRIu64
            ",\"seq\":%" PRIu32 ",\"age_ms\":",
            boolean(tx), boolean(known), s->epoch, s->seq);
    if (timed)
        fprintf(out, "%" PRIu64, age);
    else
        fputs("null", out);
    fprintf(out, ",\"fresh\":%s,\"valid\":%s,\"fwd_valid\":%s,\"swr_valid\":%s,"
            "\"fwd_unit\":\"W\",\"swr_unit\":\"ratio\",\"fwd_w\":",
            boolean(fresh), boolean(fwd && swr), boolean(fwd), boolean(swr));
    if (fwd)
        fprintf(out, "%u.%u", s->fwd_x10 / 10, s->fwd_x10 % 10);
    else
        fputs("null", out);
    fputs(",\"swr\":", out);
    if (swr)
        fprintf(out, "%u.%u", s->swr_x10 / 10, s->swr_x10 % 10);
    else
        fputs("null", out);
    fputs("}\n", out);
}

bool tx_meter_client_print(controller_conn *conn, FILE *out)
{
    tx_meter_sample s;
    if (!conn || !read_meter(conn, &s))
        return false;
    print_meter(out, &s, tx_meter_now_us());
    return !ferror(out);
}
