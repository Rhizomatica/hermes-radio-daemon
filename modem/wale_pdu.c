/* wale_pdu - see wale_pdu.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "wale_pdu.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define PROTO_SHIFT   WALE_PDU_PROTO_SHIFT
#define TYPE_SHIFT    WALE_PDU_TYPE_SHIFT
#define TYPE_MASK     WALE_PDU_TYPE_MASK
#define V_BIT         WALE_PDU_V_BIT
#define M_BIT         WALE_PDU_M_BIT
/* Octet 1: the 6-bit field in bits 7-2, EC in 1-0. */
#define FIELD6_SHIFT  2
#define EC_MASK       0x3u
/* Where the fields are. */
#define OCT_HEAD      0
#define OCT_FIELD     1
#define OCT_CALLER    2
#define OCT_CALLED    4
#define OCT_COUNT     4       /* Status: in place of the called address */
#define OCT_VEC_A     6
#define OCT_VEC_B     8
#define BYTE_BITS     8
#define BYTE_MASK     0xFFu

#define LINE_MAX_CHARS 256

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t) (v >> BYTE_BITS);      /* MSB first (Figures G-13 to G-17) */
    p[1] = (uint8_t) (v & BYTE_MASK);
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t) (p[0] << BYTE_BITS | p[1]);
}

static bool known_type(uint8_t type)
{
    return type == WALE_LSU_REQ || type == WALE_LSU_CONF || type == WALE_LSU_TERM
        || type == WALE_LSU_REQ1 || type == WALE_LSU_STATUS;
}

bool wale_lsu_pack(const wale_lsu *l, uint8_t pdu[WALE_PDU_OCTETS])
{
    if (!known_type(l->type) || l->code > WALE_FIELD6_MAX || l->ec > EC_MASK)
        return false;
    memset(pdu, 0, WALE_PDU_OCTETS);
    pdu[OCT_HEAD] = (uint8_t) (WALE_PROTO_LSU << PROTO_SHIFT | l->type << TYPE_SHIFT
                               | (l->override ? V_BIT : 0) | (l->more ? M_BIT : 0));
    /* Term has 0 0 where the others have EC */
    pdu[OCT_FIELD] = (uint8_t) (l->code << FIELD6_SHIFT | (l->type == WALE_LSU_TERM ? 0 : l->ec));
    put16(pdu + OCT_CALLER, l->caller);
    switch (l->type)
    {
    case WALE_LSU_REQ:
    case WALE_LSU_CONF:
        put16(pdu + OCT_CALLED, l->called);
        put16(pdu + OCT_VEC_A, l->vec_a);
        put16(pdu + OCT_VEC_B, l->vec_b);
        break;
    case WALE_LSU_REQ1:
        put16(pdu + OCT_CALLED, l->called);
        put16(pdu + OCT_VEC_A, l->vec_a);
        break;
    case WALE_LSU_TERM:
        put16(pdu + OCT_CALLED, l->called);
        break;
    case WALE_LSU_STATUS:
        pdu[OCT_COUNT] = l->count;
        put16(pdu + OCT_VEC_A, l->vec_a);
        break;
    }
    wale_crc_fill(pdu);
    return true;
}

bool wale_lsu_parse(const uint8_t pdu[WALE_PDU_OCTETS], wale_lsu *l)
{
    memset(l, 0, sizeof(*l));
    if (pdu[OCT_HEAD] >> PROTO_SHIFT != WALE_PROTO_LSU)
        return false;
    l->type = (uint8_t) (pdu[OCT_HEAD] >> TYPE_SHIFT & TYPE_MASK);
    if (!known_type(l->type))
        return false;
    l->override = pdu[OCT_HEAD] & V_BIT;
    l->more = pdu[OCT_HEAD] & M_BIT;
    l->code = (uint8_t) (pdu[OCT_FIELD] >> FIELD6_SHIFT);
    l->ec = l->type == WALE_LSU_TERM ? 0 : (uint8_t) (pdu[OCT_FIELD] & EC_MASK);
    l->caller = get16(pdu + OCT_CALLER);
    if (l->type == WALE_LSU_STATUS)
        l->count = pdu[OCT_COUNT];
    else
        l->called = get16(pdu + OCT_CALLED);
    if (l->type == WALE_LSU_REQ || l->type == WALE_LSU_CONF || l->type == WALE_LSU_REQ1
        || l->type == WALE_LSU_STATUS)
        l->vec_a = get16(pdu + OCT_VEC_A);
    if (l->type == WALE_LSU_REQ || l->type == WALE_LSU_CONF)
        l->vec_b = get16(pdu + OCT_VEC_B);
    return true;
}

/* ── messages ── */

#define OCT_MSG_CONTROL   0
#define OCT_MSG_COUNTDOWN 1
#define OCT_MSG_DATA      2
#define OCT_HDR_ZERO      1     /* Msg_Hdr: all 0 */
#define OCT_HDR_SENDER    2
#define OCT_HDR_RECIPIENT 4
#define OCT_HDR_PURPOSE   6
#define TEXT_CHAR_MASK    0x7Fu
#define PARITY_BIT        0x80u

bool wale_msg_pack(const wale_msg_pdu *m, uint8_t pdu[WALE_PDU_OCTETS])
{
    if ((m->proto != WALE_PROTO_TEXT && m->proto != WALE_PROTO_BINARY) || m->padding > WALE_MSG_PAD_MASK)
        return false;
    memset(pdu, 0, WALE_PDU_OCTETS);
    pdu[OCT_MSG_CONTROL] = (uint8_t) (m->proto << PROTO_SHIFT | m->padding << WALE_MSG_PAD_SHIFT
                                      | (m->som ? WALE_MSG_SOM : 0) | (m->eom ? WALE_MSG_EOM : 0));
    pdu[OCT_MSG_COUNTDOWN] = m->countdown;
    memcpy(pdu + OCT_MSG_DATA, m->data, WALE_MSG_OCTETS);
    wale_crc_fill(pdu);
    return true;
}

bool wale_msg_parse(const uint8_t pdu[WALE_PDU_OCTETS], wale_msg_pdu *m)
{
    memset(m, 0, sizeof(*m));
    m->proto = (uint8_t) (pdu[OCT_MSG_CONTROL] >> PROTO_SHIFT);
    if (m->proto != WALE_PROTO_TEXT && m->proto != WALE_PROTO_BINARY)
        return false;
    m->padding = (uint8_t) (pdu[OCT_MSG_CONTROL] >> WALE_MSG_PAD_SHIFT & WALE_MSG_PAD_MASK);
    m->som = pdu[OCT_MSG_CONTROL] & WALE_MSG_SOM;
    m->eom = pdu[OCT_MSG_CONTROL] & WALE_MSG_EOM;
    m->countdown = pdu[OCT_MSG_COUNTDOWN];
    memcpy(m->data, pdu + OCT_MSG_DATA, WALE_MSG_OCTETS);
    return true;
}

bool wale_msg_hdr_pack(const wale_msg_hdr *h, uint8_t pdu[WALE_PDU_OCTETS])
{
    memset(pdu, 0, WALE_PDU_OCTETS);
    /* Figure G-28 draws its first octet 011 000 01: the M bit is set, as
     * the message follows */
    pdu[OCT_HEAD] = (uint8_t) (WALE_PROTO_UTILITY << PROTO_SHIFT | WALE_UTIL_MSG_HDR << TYPE_SHIFT | M_BIT);
    pdu[OCT_HDR_ZERO] = 0;
    put16(pdu + OCT_HDR_SENDER, h->sender);
    put16(pdu + OCT_HDR_RECIPIENT, h->recipient);
    memcpy(pdu + OCT_HDR_PURPOSE, h->purpose, WALE_MSG_PURPOSE_OCTETS);
    wale_crc_fill(pdu);
    return true;
}

bool wale_msg_hdr_parse(const uint8_t pdu[WALE_PDU_OCTETS], wale_msg_hdr *h)
{
    memset(h, 0, sizeof(*h));
    if (pdu[OCT_HEAD] >> PROTO_SHIFT != WALE_PROTO_UTILITY
        || (pdu[OCT_HEAD] >> TYPE_SHIFT & TYPE_MASK) != WALE_UTIL_MSG_HDR)
        return false;
    h->sender = get16(pdu + OCT_HDR_SENDER);
    h->recipient = get16(pdu + OCT_HDR_RECIPIENT);
    memcpy(h->purpose, pdu + OCT_HDR_PURPOSE, WALE_MSG_PURPOSE_OCTETS);
    return true;
}

static uint8_t odd_parity(uint8_t c)
{
    unsigned ones = 0;
    for (uint8_t v = c; v; v >>= 1)
        ones += v & 1u;
    return ones % 2 ? c : (uint8_t) (c | PARITY_BIT);
}

char wale_text_char(uint8_t octet)
{
    uint8_t c = octet & TEXT_CHAR_MASK;
    return odd_parity(c) == octet ? (char) c : WALE_TEXT_LOST;
}

size_t wale_msg_split(uint8_t proto, const uint8_t *msg, size_t len,
                      uint8_t (*pdus)[WALE_PDU_OCTETS], size_t max)
{
    if (proto != WALE_PROTO_TEXT && proto != WALE_PROTO_BINARY)
        return 0;
    size_t n = (len + WALE_MSG_OCTETS - 1) / WALE_MSG_OCTETS;
    if (n == 0 || n > max || n > WALE_MSG_MAX_PDUS)
        return 0;
    for (size_t i = 0; i < len; i++)
        if (proto == WALE_PROTO_TEXT && msg[i] > TEXT_CHAR_MASK)
            return 0;
    for (size_t p = 0; p < n; p++)
    {
        /* the padding: NUL characters for text, 0 octets for binary */
        wale_msg_pdu m = { .proto = proto, .som = p == 0, .eom = p == n - 1,
                           .countdown = (uint8_t) (n - 1 - p) };
        if (proto == WALE_PROTO_TEXT)
            memset(m.data, odd_parity(0), WALE_MSG_OCTETS);
        size_t at = p * WALE_MSG_OCTETS, k = len - at < WALE_MSG_OCTETS ? len - at : WALE_MSG_OCTETS;
        for (size_t i = 0; i < k; i++)
            m.data[i] = proto == WALE_PROTO_TEXT ? odd_parity(msg[at + i]) : msg[at + i];
        if (m.eom)
            m.padding = (uint8_t) (WALE_MSG_OCTETS - k);
        wale_msg_pack(&m, pdus[p]);
    }
    return n;
}

uint8_t wale_snr_field(double snr_db)
{
    double v = floor(snr_db + 0.5) + WALE_SNR_OFFSET_DB;
    if (!(v > 0))
        return 0;                       /* below -10 dB (or not a number) */
    return v > WALE_SNR_FIELD_MAX ? WALE_SNR_FIELD_MAX : (uint8_t) v;
}

int wale_snr_db(uint8_t field)
{
    return (int) field - WALE_SNR_OFFSET_DB;
}

const char *wale_lsu_name(uint8_t type)
{
    switch (type)
    {
    case WALE_LSU_REQ:    return "LSU_Req";
    case WALE_LSU_CONF:   return "LSU_Conf";
    case WALE_LSU_TERM:   return "LSU_Term";
    case WALE_LSU_REQ1:   return "LSU_Req1";
    case WALE_LSU_STATUS: return "LSU_Status";
    default:              return "?";
    }
}

const char *wale_reason_name(uint8_t reason)
{
    switch (reason)
    {
    case WALE_REASON_NO_MORE_TRAFFIC: return "NO_MORE_TRAFFIC";
    case WALE_REASON_NO_RESPONSE:     return "NO_RESPONSE";
    case WALE_REASON_NOT_EQUIPPED:    return "NOT_EQUIPPED";
    case WALE_REASON_RELINK:          return "RELINK";
    case WALE_REASON_PREEMPTED:       return "PREEMPTED";
    case WALE_REASON_REFUSED:         return "REFUSED";
    default:                          return "reserved";
    }
}

/* ── addresses ── */

static void set_err(char *err, size_t len, const char *fmt, int line, const char *what)
{
    if (err && len)
        snprintf(err, len, fmt, line, what);
}

static bool name_valid(const char *s)
{
    size_t n = strlen(s);
    if (n == 0 || n > WALE_NAME_MAX)
        return false;
    /* an ALE address's characters (A.5.2.4.2), so the same name calls a
     * station in 2G and 4G */
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char) s[i]) && s[i] != '@' && s[i] != '?')
            return false;
    return true;
}

static bool same_name(const char *a, const char *b)
{
    return strcasecmp(a, b) == 0;
}

int wale_addr_parse(wale_addr_table *t, const char *text, char *err, size_t err_len)
{
    t->n = 0;
    int line_no = 0;
    const char *p = text;
    while (*p)
    {
        line_no++;
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t) (eol - p) : strlen(p);
        char line[LINE_MAX_CHARS];
        if (len >= sizeof(line))
        {
            set_err(err, err_len, "line %d: %s", line_no, "too long");
            return -1;
        }
        memcpy(line, p, len);
        line[len] = '\0';
        p = eol ? eol + 1 : p + len;

        char *hash = strchr(line, '#');
        if (hash)
            *hash = '\0';
        char name[LINE_MAX_CHARS], num[LINE_MAX_CHARS], extra[LINE_MAX_CHARS];
        int got = sscanf(line, "%255s %255s %255s", name, num, extra);
        if (got <= 0)
            continue;                   /* blank or a comment */
        if (got != 2)
        {
            set_err(err, err_len, "line %d: %s", line_no, "expected \"NAME number\"");
            return -1;
        }
        if (!name_valid(name))
        {
            set_err(err, err_len, "line %d: %s is not a station name", line_no, name);
            return -1;
        }
        char *end;
        errno = 0;
        unsigned long v = strtoul(num, &end, 0);
        if (errno || *end || v > UINT16_MAX)
        {
            set_err(err, err_len, "line %d: %s is not a 16-bit number", line_no, num);
            return -1;
        }
        if (v == WALE_ADDR_NONE || (v & WALE_ADDR_RESERVED_MASK) == WALE_ADDR_RESERVED_MASK)
        {
            set_err(err, err_len, "line %d: %s is reserved (0, and 0xFF00 to 0xFFFF)", line_no, num);
            return -1;
        }
        for (size_t i = 0; i < t->n; i++)
        {
            if (same_name(t->e[i].name, name))
            {
                set_err(err, err_len, "line %d: %s is listed twice", line_no, name);
                return -1;
            }
            if (t->e[i].addr == v)
            {
                set_err(err, err_len, "line %d: its number is %s's too", line_no, t->e[i].name);
                return -1;
            }
        }
        if (t->n == WALE_ADDR_TABLE_MAX)
        {
            set_err(err, err_len, "line %d: %s", line_no, "too many entries");
            return -1;
        }
        wale_addr_entry *e = &t->e[t->n++];
        for (size_t i = 0; name[i]; i++)
            name[i] = (char) toupper((unsigned char) name[i]);
        memcpy(e->name, name, strlen(name) + 1);     /* name_valid: it fits */
        e->addr = (uint16_t) v;
    }
    return (int) t->n;
}

int wale_addr_load(wale_addr_table *t, const char *path, char *err, size_t err_len)
{
    t->n = 0;
    FILE *f = fopen(path, "r");
    if (!f)
    {
        if (err && err_len)
            snprintf(err, err_len, "cannot open %s: %s", path, strerror(errno));
        return -1;
    }
    /* a table is small: read it whole */
    size_t cap = WALE_ADDR_TABLE_MAX * LINE_MAX_CHARS, n = 0;
    char *buf = malloc(cap + 1);
    if (!buf)
    {
        fclose(f);
        if (err && err_len)
            snprintf(err, err_len, "no memory");
        return -1;
    }
    n = fread(buf, 1, cap, f);
    bool longer = !feof(f) && fgetc(f) != EOF;
    fclose(f);
    if (longer)
    {
        free(buf);
        if (err && err_len)
            snprintf(err, err_len, "%s is too long", path);
        return -1;
    }
    buf[n] = '\0';
    int r = wale_addr_parse(t, buf, err, err_len);
    free(buf);
    return r;
}

bool wale_addr_of(const wale_addr_table *t, const char *name, uint16_t *addr)
{
    for (size_t i = 0; i < t->n; i++)
        if (same_name(t->e[i].name, name))
        {
            *addr = t->e[i].addr;
            return true;
        }
    return false;
}

const char *wale_name_of(const wale_addr_table *t, uint16_t addr)
{
    for (size_t i = 0; i < t->n; i++)
        if (t->e[i].addr == addr)
            return t->e[i].name;
    return NULL;
}

void wale_addr_text(const wale_addr_table *t, uint16_t addr, char *out, size_t len)
{
    const char *name = wale_name_of(t, addr);
    if (name)
        snprintf(out, len, "%s", name);
    else
        snprintf(out, len, "#%u", (unsigned) addr);
}
