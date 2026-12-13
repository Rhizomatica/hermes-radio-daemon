/* wale_pdu - the link setup PDUs of 4G ALE (WALE), MIL-STD-188-141D
 * Appendix G.5.5.1 (Figures G-13 to G-17), and the table of WALE
 * addresses. Phase 3 of docs/WALE-PLAN.md.
 *
 * A PDU is 12 octets, sent first to last, each least significant bit first
 * (wale_tx.h); the figures draw bit 7 on the left. Every link setup PDU
 * starts with the protocol (bits 7-5: 010), its type (bits 4-2) and VM
 * (bit 1 V, override; bit 0 M, more PDUs follow in this transmission).
 *
 * Addresses are 16-bit numbers (G.5.3); the callsigns people use map to
 * them through a table each network keeps (ale:wale_address_file), one
 * "CALLSIGN number" a line.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WALE_PDU_H
#define WALE_PDU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wale_tx.h"

/* G.5.5.1: the protocol of the link setup PDUs, and their types. */
#define WALE_PROTO_LSU      2
/* Octet 0: the protocol in bits 7-5, the type in 4-2, V in 1, M in 0. */
#define WALE_PDU_PROTO_SHIFT 5
#define WALE_PDU_TYPE_SHIFT  2
#define WALE_PDU_TYPE_MASK   0x7u
#define WALE_PDU_V_BIT       0x2u
#define WALE_PDU_M_BIT       0x1u
#define WALE_LSU_REQ        0     /* Figure G-13: two-way request */
#define WALE_LSU_CONF       1     /* Figure G-14: confirm */
#define WALE_LSU_TERM       2     /* Figure G-15: terminate */
#define WALE_LSU_REQ1       4     /* Figure G-16: one-way request */
#define WALE_LSU_STATUS     7     /* Figure G-17: sounding and status report */

/* G.5.5.1.2, Table G-XII: traffic types (6 bits). 51 to 60 are for vendors,
 * "non-interoperable": radiod's own hand-offs go there. */
#define WALE_TRAFFIC_NONE        0
#define WALE_TRAFFIC_VOICE       1     /* analog voice: SSB */
#define WALE_TRAFFIC_LQA         62    /* an LQA exchange (G.5.5.10.2) */
#define WALE_TRAFFIC_MERCURY     51    /* radiod: data, Mercury's ARQ */
#define WALE_TRAFFIC_RADE        52    /* radiod: digital voice, RADEv2 */

/* G.5.5.1.3, Table G-XIII: equipment capability. Ours is a 3 kHz radio. */
#define WALE_EC_3KHZ        0

/* G.5.5.1.5 and G.4.2.1.2.1: sub-channel vectors of 1.5 kHz elements
 * across 24 kHz, the assigned frequency between elements 7 and 8. A 3 kHz
 * channel is those two. */
#define WALE_SUBCH_3KHZ     0x0180u

/* G.5.5.1.6: the SNR field is the 3 kHz SNR in dB plus 10, 0 to 63. */
#define WALE_SNR_OFFSET_DB  10
#define WALE_SNR_FIELD_MAX  63

/* G.5.5.1.7, Table G-XIV: why a link ends (6 bits). */
#define WALE_REASON_NO_MORE_TRAFFIC 0
#define WALE_REASON_NO_RESPONSE     1
#define WALE_REASON_NOT_EQUIPPED    2
#define WALE_REASON_RELINK          3
#define WALE_REASON_PREEMPTED       4
/* 32 to 63 are for vendors: radiod's "the call is refused" (ale.reject),
 * sent by the station called in place of its LSU_Conf, as 2G's TWAS
 * reply. */
#define WALE_REASON_REFUSED         32

/* G.5.5.1.8, Table G-XV: a station's status after this transmission. 32 to
 * 63 are for vendors: radiod's TWAS sounding ("here, but not taking
 * calls") is one. */
#define WALE_STATUS_OFF          0
#define WALE_STATUS_RX_ONLY      1
#define WALE_STATUS_NORMAL       3
#define WALE_STATUS_NO_CALLS     32

/* The 6-bit fields' largest value. */
#define WALE_FIELD6_MAX     63

typedef struct {
    uint8_t  type;          /* WALE_LSU_* */
    bool     override;      /* V */
    bool     more;          /* M: more PDUs follow in this transmission */
    uint8_t  ec;            /* WALE_EC_*: Req, Conf, Req1, Status */
    uint8_t  code;          /* the 6-bit field: Req, Req1 traffic type;
                             * Conf SNR field; Term reason; Status status */
    uint16_t caller;
    uint16_t called;        /* not in Status */
    uint16_t vec_a;         /* Req assigned, Conf Tx, Req1 Tx, Status assigned */
    uint16_t vec_b;         /* Req occupied, Conf Rx */
    uint8_t  count;         /* Status only */
} wale_lsu;

/* Write a link setup PDU, its CRC in. False if a field is out of range or
 * the type is not one above. */
bool wale_lsu_pack(const wale_lsu *l, uint8_t pdu[WALE_PDU_OCTETS]);
/* Read one; false if it is not a link setup PDU of a type above (the CRC
 * is not checked here: wale_rx did). */
bool wale_lsu_parse(const uint8_t pdu[WALE_PDU_OCTETS], wale_lsu *l);

/* The SNR field for a measured SNR, and back (G.5.5.1.6). */
uint8_t wale_snr_field(double snr_db);
int     wale_snr_db(uint8_t field);

const char *wale_lsu_name(uint8_t type);
const char *wale_reason_name(uint8_t reason);

/* ── messages (G.5.6) ──────────────────────────────────────────────── */

/* Table G-XI: the protocol field of the other PDUs. */
#define WALE_PROTO_TEXT     0     /* Figure G-29: Text_Msg */
#define WALE_PROTO_BINARY   1     /* Figure G-30: Binary_Msg */
#define WALE_PROTO_UTILITY  3     /* Figure G-28: Msg_Hdr (type 0), and G.5.7's */
#define WALE_UTIL_MSG_HDR   0

/* A message PDU carries 8 octets of the message; a message is at most 256
 * of them (the countdown is one octet), 2048 octets. Octet 0: the
 * protocol, then the control field (Figure G-31): padding (the unused
 * octets of the last PDU) in bits 4-2, SOM in 1, EOM in 0; octet 1 the
 * countdown, the PDUs that follow in the message. */
#define WALE_MSG_OCTETS      8
#define WALE_MSG_MAX_PDUS    256
#define WALE_MSG_PAD_SHIFT   2
#define WALE_MSG_PAD_MASK    0x7u
#define WALE_MSG_SOM         0x2u
#define WALE_MSG_EOM         0x1u

/* G.5.6.3: a text octet is 7-bit ASCII, its top bit set for odd parity.
 * A character lost (a parity error, or a PDU that failed its CRC) is
 * shown as this, which is not in ALE's 64-character set. */
#define WALE_TEXT_LOST       '~'

typedef struct {
    uint8_t proto;          /* WALE_PROTO_TEXT or _BINARY */
    bool    som, eom;
    uint8_t padding;        /* unused octets at the end of data (eom only) */
    uint8_t countdown;      /* PDUs after this one in the message */
    uint8_t data[WALE_MSG_OCTETS];
} wale_msg_pdu;

/* Figure G-28: a stand-alone message's header. */
#define WALE_MSG_PURPOSE_OCTETS 4
typedef struct {
    uint16_t sender, recipient;
    uint8_t  purpose[WALE_MSG_PURPOSE_OCTETS];   /* locally defined */
} wale_msg_hdr;

bool wale_msg_pack(const wale_msg_pdu *m, uint8_t pdu[WALE_PDU_OCTETS]);
/* False if it is not a Text_Msg or Binary_Msg PDU. */
bool wale_msg_parse(const uint8_t pdu[WALE_PDU_OCTETS], wale_msg_pdu *m);
bool wale_msg_hdr_pack(const wale_msg_hdr *h, uint8_t pdu[WALE_PDU_OCTETS]);
bool wale_msg_hdr_parse(const uint8_t pdu[WALE_PDU_OCTETS], wale_msg_hdr *h);

/* A message as PDUs: text (7-bit ASCII, each octet given odd parity) or
 * binary, len octets (1 or more). Returns the PDUs written, or 0 if len is
 * 0 or they would be more than max (or WALE_MSG_MAX_PDUS), or a text
 * character is not 7-bit. */
size_t wale_msg_split(uint8_t proto, const uint8_t *msg, size_t len,
                      uint8_t (*pdus)[WALE_PDU_OCTETS], size_t max);

/* One text octet: the character, or WALE_TEXT_LOST on a parity error. */
char wale_text_char(uint8_t octet);

/* ── addresses ─────────────────────────────────────────────────────── */

/* Numbers the table refuses: 0x0000 is the "none" of the net control
 * parameter (Table G-II), and 0xFFxx are the standard's broadcast and
 * fill addresses (Figure G-33). */
#define WALE_ADDR_NONE          0x0000u
#define WALE_ADDR_RESERVED_MASK 0xFF00u
#define WALE_NAME_MAX           15     /* as an ALE 2G address */
#define WALE_ADDR_TABLE_MAX     1024   /* entries; a network is far smaller */

typedef struct {
    char     name[WALE_NAME_MAX + 1];
    uint16_t addr;
} wale_addr_entry;

typedef struct {
    wale_addr_entry e[WALE_ADDR_TABLE_MAX];
    size_t n;
} wale_addr_table;

/* Read a table: "NAME number" a line, the number decimal or 0x hex; blank
 * lines and lines from '#' are skipped. A name is 1 to 15 of A-Z 0-9 @ ?
 * (an ALE address: the same name calls in 2G and 4G), kept in upper case.
 * Returns the entries read, or -1 with why in err (a line it cannot read,
 * a name or a number twice, a reserved number). */
int wale_addr_load(wale_addr_table *t, const char *path, char *err, size_t err_len);
/* The same from text in memory (the tests). */
int wale_addr_parse(wale_addr_table *t, const char *text, char *err, size_t err_len);

/* A name's number; false if the table has no such name. */
bool wale_addr_of(const wale_addr_table *t, const char *name, uint16_t *addr);
/* A number's name, or NULL. */
const char *wale_name_of(const wale_addr_table *t, uint16_t addr);
/* A number as text for people: its name, else "#n". */
void wale_addr_text(const wale_addr_table *t, uint16_t addr, char *out, size_t len);

#endif
