/* ale_handoff - see ale_handoff.h.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "ale_handoff.h"

#include <ctype.h>
#include <string.h>

static bool is_sep(char c, const char *seps)
{
    return c && strchr(seps, c);
}

/* Whether the n characters at word are, case ignored, the string s. */
static bool word_is(const char *word, size_t n, const char *s)
{
    if (strlen(s) != n)
        return false;
    for (size_t i = 0; i < n; i++)
        if (toupper((unsigned char) word[i]) != toupper((unsigned char) s[i]))
            return false;
    return true;
}

/* Calls fn on each word of text, until it returns true. */
static bool any_word(const char *text, const char *seps,
                     bool (*fn)(const char *word, size_t n, const char *arg), const char *arg)
{
    const char *p = text ? text : "";
    while (*p)
    {
        while (is_sep(*p, seps))
            p++;
        const char *w = p;
        while (*p && !is_sep(*p, seps))
            p++;
        if (p > w && fn(w, (size_t) (p - w), arg))
            return true;
    }
    return false;
}

bool ale_amd_has_token(const char *amd, const char *token)
{
    return token && *token && any_word(amd, " ", word_is, token);
}

static bool same_n(const char *a, size_t na, const char *b)
{
    size_t nb = strlen(b), n = na < nb ? na : nb;
    if (n == 0 || (na != nb && n != ALE_ADDRESS_WORD))
        return false;
    for (size_t i = 0; i < n; i++)
        if (toupper((unsigned char) a[i]) != toupper((unsigned char) b[i]))
            return false;
    return true;
}

bool ale_address_same(const char *a, const char *b)
{
    return a && b && same_n(a, strlen(a), b);
}

bool ale_address_in_list(const char *list, const char *addr)
{
    return addr && *addr && any_word(list, ", ", same_n, addr);
}

static bool word_starts(const char *word, size_t n, const char *prefix)
{
    size_t k = strlen(prefix);
    if (n < k)
        return false;
    for (size_t i = 0; i < k; i++)
        if (toupper((unsigned char) word[i]) != toupper((unsigned char) prefix[i]))
            return false;
    return true;
}

int ale_amd_voice(const char *amd)
{
    const char *p = amd ? amd : "";
    while (*p)
    {
        while (*p == ' ')
            p++;
        const char *w = p;
        while (*p && *p != ' ')
            p++;
        size_t n = (size_t) (p - w);
        if (n && word_starts(w, n, ALE_TOKEN_VOICE))
            return word_is(w, n, ALE_TOKEN_VOICE_RADE) ? ALE_AMD_VOICE_RADE : ALE_AMD_VOICE_SSB;
    }
    return ALE_AMD_VOICE_NONE;
}

void ale_amd_without_handoff(const char *amd, char *out, size_t len)
{
    if (!len)
        return;
    size_t o = 0;
    const char *p = amd ? amd : "";
    while (*p)
    {
        while (*p == ' ')
            p++;
        const char *w = p;
        while (*p && *p != ' ')
            p++;
        size_t n = (size_t) (p - w);
        if (!n || word_is(w, n, ALE_TOKEN_DATA) || word_starts(w, n, ALE_TOKEN_VOICE))
            continue;
        if (o && o + 1 < len)
            out[o++] = ' ';
        for (size_t i = 0; i < n && o + 1 < len; i++)
            out[o++] = w[i];
    }
    out[o] = '\0';
}

bool ale_rx_activity_block(ale_rx_activity *a, const int16_t *pcm, size_t n)
{
    if (!n)
        return false;
    double p = 0;
    for (size_t i = 0; i < n; i++)
        p += (double) pcm[i] * pcm[i];
    p /= (double) n;
    if (a->floor <= 0 || p < a->floor)
        a->floor = p;
    else
        a->floor += (p - a->floor) * ALE_RX_FLOOR_RISE;
    if (a->floor < ALE_RX_FLOOR_MIN)
        a->floor = ALE_RX_FLOOR_MIN;
    return p > a->floor * ALE_RX_ACTIVE_OVER_FLOOR;
}

bool ale_handoff_is_data(bool we_asked, bool they_asked, bool peer_listed)
{
    return we_asked || they_asked || peer_listed;
}

void ale_data_begin(ale_data_session *s, int64_t now_ms)
{
    s->up_ms = now_ms;
    s->started = false;
    s->end_asked = false;
}

int ale_data_check(ale_data_session *s, const ale_data_limits *l, int64_t now_ms,
                   bool keyed, int64_t last_ms)
{
    if (keyed || last_ms > s->up_ms)
        s->started = true;
    if (keyed)
        return ALE_DATA_GO_ON;
    int64_t quiet_since = last_ms > s->up_ms ? last_ms : s->up_ms;
    if (s->end_asked && now_ms - quiet_since >= l->settle_ms)
        return ALE_DATA_END_ASKED;
    if (!s->started && now_ms - s->up_ms >= l->start_timeout_ms)
        return ALE_DATA_END_NO_START;
    if (s->started && now_ms - quiet_since >= l->idle_timeout_ms)
        return ALE_DATA_END_IDLE;
    return ALE_DATA_GO_ON;
}

const char *ale_data_end_reason(int action)
{
    switch (action)
    {
    case ALE_DATA_END_NO_START: return "no data session started";
    case ALE_DATA_END_IDLE:     return "the data session went quiet";
    case ALE_DATA_END_ASKED:    return "the data session is over";
    default:                    return "";
    }
}
