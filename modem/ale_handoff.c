/* ale_handoff - see ale_handoff.h.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "ale_handoff.h"
#include "wale_pdu.h"

bool ale_requires_rade(uint8_t traffic, bool default_rade)
{
    switch (traffic)
    {
    case WALE_TRAFFIC_RADE: return true;
    case WALE_TRAFFIC_VOICE:
    case WALE_TRAFFIC_MERCURY:
    case WALE_TRAFFIC_LQA: return false;
    default: return default_rade;
    }
}

#include <ctype.h>
#include <stdlib.h>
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

static int by_level(const void *x, const void *y)
{
    float a = *(const float *) x, b = *(const float *) y;
    return (a > b) - (a < b);
}

/* A block's level against the floor, the block itself among the minute's. */
static bool over_floor(ale_rx_activity *a, double level)
{
    a->level[a->next] = (float) level;
    a->next = (a->next + 1) % ALE_RX_FLOOR_BLOCKS;
    if (a->count < ALE_RX_FLOOR_BLOCKS)
        a->count++;
    float sorted[ALE_RX_FLOOR_BLOCKS];
    memcpy(sorted, a->level, a->count * sizeof(sorted[0]));
    qsort(sorted, a->count, sizeof(sorted[0]), by_level);
    double floor = sorted[(size_t) ((double) (a->count - 1) * ALE_RX_FLOOR_QUANTILE)];
    if (floor < ALE_RX_FLOOR_MIN)
        floor = ALE_RX_FLOOR_MIN;
    return level > floor * ALE_RX_ACTIVE_OVER_FLOOR;
}

bool ale_rx_activity_block(ale_rx_activity *a, const int16_t *pcm, size_t n)
{
    bool active = false;
    for (size_t i = 0; i < n; i++)
    {
        a->sum += (double) pcm[i] * pcm[i];
        if (++a->samples < ALE_RX_BLOCK)
            continue;
        active = over_floor(a, a->sum / ALE_RX_BLOCK);
        a->sum = 0;
        a->samples = 0;
    }
    return active;
}

bool ale_handoff_is_data(bool we_asked, bool they_asked, bool peer_listed)
{
    return we_asked || they_asked || peer_listed;
}

void ale_data_begin(ale_data_session *s, int64_t now_ms)
{
    s->up_ms = now_ms;
    s->arq_active = false;
    s->arq_last_ms = 0;
    s->started = false;
    s->end_asked = false;
}

void ale_data_arq(ale_data_session *s, bool active, int64_t now_ms)
{
    if (s->arq_active && !active)
    {
        s->end_asked = true;
        s->arq_last_ms = now_ms;
    }
    s->arq_active = active;
    if (active)
        s->started = true;
}

int ale_data_check(ale_data_session *s, const ale_data_limits *l, int64_t now_ms,
                   bool keyed, int64_t last_ms)
{
    if (s->arq_active)
        return ALE_DATA_GO_ON;
    if (s->arq_last_ms > last_ms)
        last_ms = s->arq_last_ms;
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

int ale_dv_next(bool wanted, bool on, bool sending, bool radio_tx)
{
    if (radio_tx)
        return ALE_DV_KEEP;
    if (wanted && !sending)
        return on ? ALE_DV_KEEP : ALE_DV_SWITCH_ON;
    return on ? ALE_DV_SWITCH_OFF : ALE_DV_KEEP;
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
