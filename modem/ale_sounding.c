/* ale_sounding - see ale_sounding.h.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "ale_sounding.h"

#include <string.h>

#define ADDRESS_FILL '@'   /* pads an address's last word */

/* A station's address: ALE's basic set, without the wildcards. */
static bool station_address(const char *s)
{
    size_t n = strlen(s);
    if (n == 0 || n > ALE_ADDRESS_MAX)
        return false;
    for (size_t i = 0; i < n; i++)
        if (!((s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9')))
            return false;
    return true;
}

void ale_sounding_reset(ale_sounding_rx *rx)
{
    memset(rx, 0, sizeof(*rx));
}

/* Ends the sounding being put together; true when it is one to report. */
static bool complete(ale_sounding_rx *rx, ale_sounding *out)
{
    if (!rx->cur.preamble)
        return false;
    ale_sounding s = rx->cur;
    uint64_t end = rx->cur_end;
    rx->cur.preamble = 0;
    size_t n = strlen(s.addr);
    while (n && (s.addr[n - 1] == ADDRESS_FILL || s.addr[n - 1] == ' '))
        s.addr[--n] = '\0';
    if (!station_address(s.addr))
        return false;
    bool repeat = rx->have_last && rx->last.preamble == s.preamble && !strcmp(rx->last.addr, s.addr)
                  && end - rx->last_end <= ALE_SOUNDING_REPEAT_SAMPLES;
    rx->last = s;
    rx->last_end = end;
    rx->have_last = true;
    if (repeat)
        return false;
    *out = s;
    return true;
}

bool ale_sounding_word(ale_sounding_rx *rx, uint8_t preamble, const char *text3,
                       uint8_t unanimous, uint64_t end_sample, ale_sounding *out)
{
    const bool next = rx->cur.preamble && end_sample - rx->cur_end <= ALE_SOUNDING_NEXT_SAMPLES;
    if ((preamble == ALE_PREAMBLE_DATA || preamble == ALE_PREAMBLE_REP) && next)
    {
        size_t n = strlen(rx->cur.addr);
        for (int i = 0; i < 3 && n < ALE_ADDRESS_MAX; i++)
            rx->cur.addr[n++] = text3[i];
        rx->cur.addr[n] = '\0';
        rx->cur_end = end_sample;
        if (unanimous < rx->cur.unanimous)
            rx->cur.unanimous = unanimous;
        return false;
    }
    /* the same conclusion word again: a redundant sounding goes on */
    if (preamble == rx->cur.preamble && next && !strncmp(rx->cur.addr, text3, 3))
    {
        rx->cur_end = end_sample;
        return false;
    }
    bool done = complete(rx, out);
    const bool to_address = rx->to_seen && end_sample - rx->to_end <= ALE_SOUNDING_NEXT_SAMPLES;
    if (preamble == ALE_PREAMBLE_TO
        || (to_address && (preamble == ALE_PREAMBLE_DATA || preamble == ALE_PREAMBLE_REP)))
    {
        rx->to_seen = true;             /* a TO word, or the rest of its address */
        rx->to_end = end_sample;
    }
    else if ((preamble == ALE_PREAMBLE_TIS || preamble == ALE_PREAMBLE_TWAS)
             && !(rx->to_seen && end_sample - rx->to_end <= ALE_SOUNDING_AFTER_TO_SAMPLES))
    {
        memcpy(rx->cur.addr, text3, 3);
        rx->cur.addr[3] = '\0';
        rx->cur.preamble = preamble;
        rx->cur.unanimous = unanimous;
        rx->cur_end = end_sample;
    }
    return done;
}

bool ale_sounding_flush(ale_sounding_rx *rx, uint64_t now_sample, ale_sounding *out)
{
    if (!rx->cur.preamble || now_sample - rx->cur_end <= ALE_SOUNDING_NEXT_SAMPLES)
        return false;
    return complete(rx, out);
}
