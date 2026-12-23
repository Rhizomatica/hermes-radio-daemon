/* rtp_audio - radio <-> modem audio as ka9q-radio style RTP multicast.
 * See rtp_audio.h and docs/RTP-AUDIO.md. */

#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "rtp_audio.h"
#include "modem_audio.h"
#include "radio_backend.h"

#include "radiod_log.h"

#define LOG_C "rtp"
/* ka9q-radio status.h type codes (only those we send). */
enum {
    TLV_EOL = 0,
    TLV_GPS_TIME = 3,
    TLV_DESCRIPTION = 4,
    TLV_RTP_TIMESNAP = 8,
    TLV_OUTPUT_SSRC = 18,
    TLV_OUTPUT_SAMPRATE = 20,
    TLV_RADIO_FREQUENCY = 33,
    TLV_OUTPUT_CHANNELS = 49,
    TLV_RTP_PT = 105,
    TLV_OUTPUT_ENCODING = 107,
};
#define PKT_STATUS     0         /* first byte of a status packet */
#define ENC_S16BE      2         /* ka9q enum encoding */

#define STATUS_INTERVAL_NS 500000000LL
#define RX_RING_SAMPLES    8000   /* 1 s at 8 kHz between audio and sender thread */

/* GPS epoch on the unix time scale, and GPS-UTC leap seconds (ka9q misc.h). */
#define GPS_EPOCH_UNIX 315964800LL
#define GPS_UTC_OFFSET 18LL


/* ── state ── */

static radio          *s_radio;
static _Atomic bool    s_started;
static _Atomic bool    s_run;
static pthread_t       s_tid;
static int             s_fd = -1;
static struct sockaddr_in s_data_addr, s_status_addr;

static pthread_mutex_t s_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_cond;
static int16_t         s_ring[RX_RING_SAMPLES];
static size_t          s_rd, s_count;
static uint32_t        s_dropped;       /* samples lost to a full ring */

static uint32_t        s_ssrc;
static uint16_t        s_seq;
static uint32_t        s_ts;            /* timestamp of the next packet */
static bool            s_marker;
static int64_t         s_snap_ns;       /* wall clock at the last packet sent */
static uint32_t        s_snap_ts;       /* ...and its RTP timestamp */

static int64_t now_ns(clockid_t clk)
{
    struct timespec t;
    clock_gettime(clk, &t);
    return (int64_t) t.tv_sec * 1000000000LL + t.tv_nsec;
}

static uint32_t random32(void)
{
    uint32_t r;
    if (getrandom(&r, sizeof(r), 0) != sizeof(r))
        r = (uint32_t) now_ns(CLOCK_REALTIME) ^ (uint32_t) getpid();
    return r;
}

/* ── status TLVs (ka9q-radio encoding) ── */

static void tlv_int(uint8_t **bp, int type, uint64_t x)
{
    uint8_t *cp = *bp;
    int len = 8;

    *cp++ = (uint8_t) type;
    while (len > 0 && (x >> 56) == 0)   /* strip leading zero bytes; 0 -> length 0 */
    {
        x <<= 8;
        len--;
    }
    *cp++ = (uint8_t) len;
    for (int i = 0; i < len; i++, x <<= 8)
        *cp++ = (uint8_t) (x >> 56);
    *bp = cp;
}

static void tlv_double(uint8_t **bp, int type, double v)
{
    uint64_t x;
    memcpy(&x, &v, sizeof(x));
    tlv_int(bp, type, x);
}

static void tlv_string(uint8_t **bp, int type, const char *s)
{
    size_t len = strlen(s);
    uint8_t *cp = *bp;

    if (len > 127)
        len = 127;
    *cp++ = (uint8_t) type;
    *cp++ = (uint8_t) len;
    memcpy(cp, s, len);
    *bp = cp + len;
}

static void send_status(void)
{
    uint8_t pkt[256], *bp = pkt;
    char desc[96];
    const char *backend = !s_radio ? "radio"
                        : s_radio->backend_kind == RADIO_BACKEND_HAMLIB ? "hamlib" : "sbitx";
    double freq = 0.0;

    if (s_radio)
    {
        const uint32_t active = s_radio->profile_active_idx;    /* as an index, GCC reads it as if not atomic */
        freq = (double) s_radio->profiles[active].freq;
    }
    snprintf(desc, sizeof(desc), "hermes-radio-daemon %s", backend);

    pthread_mutex_lock(&s_mutex);
    int64_t snap_ns = s_snap_ns;
    uint32_t snap_ts = s_snap_ts;
    pthread_mutex_unlock(&s_mutex);
    if (!snap_ns)                       /* nothing sent yet: the next packet's */
    {
        snap_ns = now_ns(CLOCK_REALTIME);
        snap_ts = s_ts;
    }

    *bp++ = PKT_STATUS;
    tlv_int(&bp, TLV_GPS_TIME,
            (uint64_t) (snap_ns - (GPS_EPOCH_UNIX - GPS_UTC_OFFSET) * 1000000000LL));
    tlv_string(&bp, TLV_DESCRIPTION, desc);
    tlv_int(&bp, TLV_RTP_TIMESNAP, snap_ts);
    tlv_int(&bp, TLV_OUTPUT_SSRC, s_ssrc);
    tlv_int(&bp, TLV_OUTPUT_SAMPRATE, RTP_AUDIO_RATE);
    tlv_double(&bp, TLV_RADIO_FREQUENCY, freq);
    tlv_int(&bp, TLV_OUTPUT_CHANNELS, 1);
    tlv_int(&bp, TLV_RTP_PT, RTP_AUDIO_PT);
    tlv_int(&bp, TLV_OUTPUT_ENCODING, ENC_S16BE);
    *bp++ = TLV_EOL;

    if (sendto(s_fd, pkt, (size_t) (bp - pkt), 0,
               (struct sockaddr *) &s_status_addr, sizeof(s_status_addr)) < 0)
        HLOGI(LOG_C, "status send: %s", strerror(errno));
}

static void send_frame(const int16_t *pcm, uint32_t skipped)
{
    uint8_t pkt[12 + RTP_AUDIO_FRAME * 2];

    s_ts += skipped;                    /* the modem sees the gap, not a splice */
    pkt[0] = 0x80;                      /* V=2, no padding/extension/CSRC */
    pkt[1] = (uint8_t) ((s_marker ? 0x80 : 0) | RTP_AUDIO_PT);
    pkt[2] = (uint8_t) (s_seq >> 8);
    pkt[3] = (uint8_t) s_seq;
    pkt[4] = (uint8_t) (s_ts >> 24);
    pkt[5] = (uint8_t) (s_ts >> 16);
    pkt[6] = (uint8_t) (s_ts >> 8);
    pkt[7] = (uint8_t) s_ts;
    pkt[8] = (uint8_t) (s_ssrc >> 24);
    pkt[9] = (uint8_t) (s_ssrc >> 16);
    pkt[10] = (uint8_t) (s_ssrc >> 8);
    pkt[11] = (uint8_t) s_ssrc;
    for (int i = 0; i < RTP_AUDIO_FRAME; i++)
    {
        pkt[12 + 2 * i] = (uint8_t) ((uint16_t) pcm[i] >> 8);
        pkt[13 + 2 * i] = (uint8_t) pcm[i];
    }

    if (sendto(s_fd, pkt, sizeof(pkt), 0,
               (struct sockaddr *) &s_data_addr, sizeof(s_data_addr)) < 0
        && errno != EAGAIN && errno != ENOBUFS)
        HLOGI(LOG_C, "send: %s", strerror(errno));

    pthread_mutex_lock(&s_mutex);
    s_snap_ns = now_ns(CLOCK_REALTIME);
    s_snap_ts = s_ts;
    pthread_mutex_unlock(&s_mutex);

    s_marker = false;
    s_seq++;
    s_ts += RTP_AUDIO_FRAME;
}

static void *sender_thread(void *arg)
{
    (void) arg;
    int16_t frame[RTP_AUDIO_FRAME];
    int64_t next_status = now_ns(CLOCK_MONOTONIC);

    while (s_run)
    {
        if (now_ns(CLOCK_MONOTONIC) >= next_status)
        {
            send_status();
            next_status += STATUS_INTERVAL_NS;
        }

        pthread_mutex_lock(&s_mutex);
        while (s_run && s_count < RTP_AUDIO_FRAME)
        {
            struct timespec dl = { (time_t) (next_status / 1000000000LL),
                                   (long) (next_status % 1000000000LL) };
            if (pthread_cond_timedwait(&s_cond, &s_mutex, &dl) == ETIMEDOUT)
                break;
        }
        bool have = s_count >= RTP_AUDIO_FRAME;
        uint32_t skipped = 0;
        if (have)
        {
            for (int i = 0; i < RTP_AUDIO_FRAME; i++)
            {
                frame[i] = s_ring[s_rd];
                s_rd = (s_rd + 1) % RX_RING_SAMPLES;
            }
            s_count -= RTP_AUDIO_FRAME;
            skipped = s_dropped;
            s_dropped = 0;
        }
        pthread_mutex_unlock(&s_mutex);

        if (have)
            send_frame(frame, skipped);
    }
    return NULL;
}

/* RX sink (modem_audio): queue the 8 kHz block for the sender thread, which
 * does the network I/O.  On the radio's audio thread; never blocks on the
 * network. */
static void rx_sink(const int16_t *pcm8k, size_t n, void *user)
{
    (void) user;
    pthread_mutex_lock(&s_mutex);
    for (size_t i = 0; i < n; i++)
    {
        if (s_count == RX_RING_SAMPLES)          /* sender stalled: drop oldest */
        {
            s_rd = (s_rd + 1) % RX_RING_SAMPLES;
            s_count--;
            s_dropped++;
        }
        s_ring[(s_rd + s_count) % RX_RING_SAMPLES] = pcm8k[i];
        s_count++;
    }
    if (s_count >= RTP_AUDIO_FRAME)
        pthread_cond_signal(&s_cond);
    pthread_mutex_unlock(&s_mutex);
}

/* ── socket ── */

static bool parse_group(const char *s, uint16_t port, struct sockaddr_in *sa)
{
    memset(sa, 0, sizeof(*sa));
    sa->sin_family = AF_INET;
    sa->sin_port = htons(port);
    return inet_pton(AF_INET, s, &sa->sin_addr) == 1
           && IN_MULTICAST(ntohl(sa->sin_addr.s_addr));
}

/* Output socket for `group` on `iface` (lo when empty or ttl == 0, as
 * ka9q-radio does: TTL 0 never leaves the host). */
static int open_output(const struct sockaddr_in *group, const char *iface, int ttl)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;

    bool loopback = ttl <= 0 || !iface || !iface[0] || !strcmp(iface, "lo");
    unsigned char t = (unsigned char) (ttl < 0 ? 0 : ttl > 255 ? 255 : ttl);
    unsigned char loop = 1;
    struct ip_mreqn mreqn = { .imr_multiaddr = group->sin_addr };

    mreqn.imr_ifindex = (int) if_nametoindex(loopback ? "lo" : iface);
    mreqn.imr_address.s_addr = htonl(loopback ? INADDR_LOOPBACK : INADDR_ANY);
    if (!mreqn.imr_ifindex)
    {
        HLOGI(LOG_C, "no interface %s", loopback ? "lo" : iface);
        close(fd);
        return -1;
    }
    if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &t, sizeof(t)) < 0
        || setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop)) < 0
        || setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &mreqn, sizeof(mreqn)) < 0)
    {
        HLOGI(LOG_C, "multicast setup on %s: %s",
                loopback ? "lo" : iface, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

/* ── TX stream (modem -> radio) ──
 *
 * The modem answers each RX packet with one TX packet while it transmits,
 * so TX arrives at the radio's own sample rate.  PTT is the stream: a
 * marker packet keys, an empty packet ends the transmission (the radio
 * unkeys once what it holds has been played), and 200 ms without a TX
 * packet while keyed unkeys it anyway (a modem that died keyed).  While
 * keyed, only the keying SSRC is heard.  modem_audio does the keying,
 * the resampling and the delivery to the radio. */

#define TX_DEAD_KEYER_MS  200

/* Mercury says who it is: a status packet every 0.5 s on the TX group's
 * status port, whose description starts with this and which names its SSRC.
 * Speech sent over RTP has none, or another description. */
#define MERCURY_DESCRIPTION  "mercury"
#define TLV_EOL              0
#define TLV_DESCRIPTION      4
#define TLV_OUTPUT_SSRC      18
#define SSRC_OCTETS          4

static int             s_tx_fd = -1;
static int             s_tx_status_fd = -1;
static bool            s_have_mercury;  /* s_mercury_ssrc is Mercury's, the TX thread's */
static uint32_t        s_mercury_ssrc;
static pthread_t       s_tx_tid;
static _Atomic bool    s_tx_run;
static bool            s_tx_started;
static bool            s_tx_have_ssrc;  /* s_tx_ssrc holds PTT through modem_audio */
static uint32_t        s_tx_ssrc;       /* the keying SSRC */

/* Minimal RTP parse: version, CSRCs, extension, padding. */
static bool rtp_parse(const uint8_t *p, size_t len, bool *marker, uint32_t *ssrc,
                      const uint8_t **payload, size_t *plen)
{
    if (len < 12 || (p[0] >> 6) != 2 || (p[1] & 0x7f) != RTP_AUDIO_PT)
        return false;
    size_t off = 12 + 4u * (p[0] & 0x0f);
    if (off > len)
        return false;
    if (p[0] & 0x10)
    {
        if (off + 4 > len)
            return false;
        off += 4 + 4u * (size_t) ((p[off + 2] << 8) | p[off + 3]);
        if (off > len)
            return false;
    }
    size_t end = len;
    if (p[0] & 0x20)
    {
        if (p[len - 1] == 0 || p[len - 1] > len - off)
            return false;
        end -= p[len - 1];
    }
    *marker = (p[1] & 0x80) != 0;
    *ssrc = (uint32_t) p[8] << 24 | (uint32_t) p[9] << 16 | (uint32_t) p[10] << 8 | p[11];
    *payload = p + off;
    *plen = end - off;
    return true;
}

static bool we_hold_ptt(void)
{
    return s_tx_have_ssrc && modem_audio_tx_keyed_by((long) s_tx_ssrc);
}

/* A status packet from the TX group: remember Mercury's SSRC. */
static void read_tx_status(const uint8_t *p, size_t len)
{
    bool mercury = false, have_ssrc = false;
    uint32_t ssrc = 0;
    size_t at = 1;                      /* after the packet type, 0: status */
    if (len < 1 || p[0] != 0)
        return;
    while (at + 2 <= len && p[at] != TLV_EOL)
    {
        const uint8_t type = p[at], n = p[at + 1];
        const uint8_t *v = p + at + 2;
        at += 2u + n;
        if (n > 127 || at > len)        /* no value here is that long */
            return;
        if (type == TLV_DESCRIPTION)
            mercury = n >= strlen(MERCURY_DESCRIPTION)
                      && !memcmp(v, MERCURY_DESCRIPTION, strlen(MERCURY_DESCRIPTION));
        else if (type == TLV_OUTPUT_SSRC && n <= SSRC_OCTETS)
        {
            ssrc = 0;
            for (uint8_t i = 0; i < n; i++)
                ssrc = ssrc << 8 | v[i];
            have_ssrc = true;
        }
    }
    if (mercury && have_ssrc)
    {
        s_mercury_ssrc = ssrc;
        s_have_mercury = true;
        s_radio->mercury_rtp_id = (uint64_t) ssrc + 1;
    }
}

/* Whether the stream may key: Mercury's not on a voice profile. Said once
 * per run of refusals, as Mercury tries again. */
static bool may_key(uint32_t ssrc)
{
    static bool logged;
    if (!s_have_mercury || ssrc != s_mercury_ssrc)
        return true;
    if (radio_modem_may_transmit(s_radio))
    {
        logged = false;
        return true;
    }
    if (!logged)
        HLOGW(LOG_C, "Mercury's transmission refused: profile %u is for voice, Mercury needs a data one",
              s_radio->profile_active_idx);
    logged = true;
    return false;
}

static void *tx_thread(void *arg)
{
    (void) arg;
    uint8_t pkt[2048];
    int64_t last_ms = 0;

    while (s_tx_run)
    {
        struct pollfd pfd[2] = { { .fd = s_tx_fd, .events = POLLIN },
                                 { .fd = s_tx_status_fd, .events = POLLIN } };
        int ready = poll(pfd, 2, 10);
        int64_t now = now_ns(CLOCK_MONOTONIC) / 1000000;

        if (ready > 0 && (pfd[1].revents & POLLIN))
        {
            ssize_t len = recv(s_tx_status_fd, pkt, sizeof(pkt), 0);
            if (len > 0)
                read_tx_status(pkt, (size_t) len);
        }
        if (ready > 0 && (pfd[0].revents & POLLIN))
        {
            ssize_t len = recv(s_tx_fd, pkt, sizeof(pkt), 0);
            bool marker;
            uint32_t ssrc;
            const uint8_t *pl;
            size_t plen;
            if (len > 0 && rtp_parse(pkt, (size_t) len, &marker, &ssrc, &pl, &plen)
                && (!we_hold_ptt() || ssrc == s_tx_ssrc))
            {
                if (!we_hold_ptt() && marker && plen > 0)
                {
                    if (!may_key(ssrc) || !modem_audio_tx_begin((long) ssrc))
                        continue;           /* bad TX rate, or another modem holds PTT */
                    s_tx_ssrc = ssrc;
                    s_tx_have_ssrc = true;
                    HLOGI(LOG_C, "TX from ssrc %u keyed", ssrc);
                }
                if (we_hold_ptt())
                {
                    last_ms = now;
                    if (plen == 0)
                        modem_audio_tx_end();
                    else
                    {
                        int16_t pcm[RTP_AUDIO_FRAME];
                        size_t n = plen / 2 > RTP_AUDIO_FRAME ? RTP_AUDIO_FRAME : plen / 2;
                        for (size_t i = 0; i < n; i++)
                            pcm[i] = (int16_t) ((uint16_t) pl[2 * i] << 8 | pl[2 * i + 1]);
                        modem_audio_tx_feed(pcm, n);
                    }
                }
            }
        }

        if (!we_hold_ptt())
            continue;
        /* Keyed before its status said it is Mercury (radiod or Mercury just
         * started), or the profile changed under it. */
        if (!may_key(s_tx_ssrc))
            modem_audio_tx_unkey("stopped: Mercury's, on a voice profile");
        else if (modem_audio_tx_ending())
            modem_audio_tx_poll();          /* unkeys once drained */
        else if (now - last_ms >= TX_DEAD_KEYER_MS)
            modem_audio_tx_unkey("stopped sending while keyed: unkeyed by the 200 ms dead-keyer");
    }

    if (we_hold_ptt())                  /* never leave the radio keyed */
        modem_audio_tx_unkey("unkeyed at shutdown");
    return NULL;
}

static int open_input(const struct sockaddr_in *group, const char *iface, int ttl)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), one = 1;
    if (fd < 0)
        return -1;
    bool loopback = ttl <= 0 || !iface || !iface[0] || !strcmp(iface, "lo");
    struct ip_mreqn m = { .imr_multiaddr = group->sin_addr };
    m.imr_ifindex = (int) if_nametoindex(loopback ? "lo" : iface);
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    /* Bind to the group, not INADDR_ANY: the RX group uses the same port. */
    if (bind(fd, (const struct sockaddr *) group, sizeof(*group)) < 0
        || setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof(m)) < 0)
    {
        HLOGI(LOG_C, "listen on TX group: %s", strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static bool tx_start(radio *radio_h)
{
    struct sockaddr_in tx_addr;
    if (!parse_group(radio_h->rtp_tx_group, RTP_AUDIO_DATA_PORT, &tx_addr))
    {
        HLOGI(LOG_C, "rtp_tx_group '%s' is not an IPv4 multicast address",
                radio_h->rtp_tx_group);
        return false;
    }
    s_tx_fd = open_input(&tx_addr, radio_h->rtp_iface, radio_h->rtp_ttl);
    if (s_tx_fd < 0)
        return false;
    tx_addr.sin_port = htons(RTP_AUDIO_STATUS_PORT);
    s_tx_status_fd = open_input(&tx_addr, radio_h->rtp_iface, radio_h->rtp_ttl);
    if (s_tx_status_fd < 0)
    {
        close(s_tx_fd);
        s_tx_fd = -1;
        return false;
    }
    s_have_mercury = false;
    s_tx_have_ssrc = false;
    s_tx_run = true;
    if (pthread_create(&s_tx_tid, NULL, tx_thread, NULL) != 0)
    {
        s_tx_run = false;
        close(s_tx_status_fd);
        s_tx_status_fd = -1;
        close(s_tx_fd);
        s_tx_fd = -1;
        return false;
    }
    s_tx_started = true;
    HLOGI(LOG_C, "TX stream from %s:%d", radio_h->rtp_tx_group, RTP_AUDIO_DATA_PORT);
    return true;
}

static void tx_stop(void)
{
    if (!s_tx_started)
        return;
    s_tx_run = false;
    pthread_join(s_tx_tid, NULL);
    s_radio->mercury_rtp_id = 0;
    s_tx_started = false;
    close(s_tx_status_fd);
    s_tx_status_fd = -1;
    close(s_tx_fd);
    s_tx_fd = -1;
}

bool rtp_audio_init(radio *radio_h)
{
    if (s_started)
        return true;

    if (!parse_group(radio_h->rtp_rx_group, RTP_AUDIO_DATA_PORT, &s_data_addr))
    {
        HLOGI(LOG_C, "rtp_rx_group '%s' is not an IPv4 multicast address",
                radio_h->rtp_rx_group);
        return false;
    }
    s_status_addr = s_data_addr;
    s_status_addr.sin_port = htons(RTP_AUDIO_STATUS_PORT);

    s_fd = open_output(&s_data_addr, radio_h->rtp_iface, radio_h->rtp_ttl);
    if (s_fd < 0)
        return false;

    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&s_cond, &ca);
    pthread_condattr_destroy(&ca);

    s_radio = radio_h;
    modem_audio_init(radio_h);
    s_rd = s_count = 0;
    s_dropped = 0;
    s_ssrc = random32();
    s_seq = (uint16_t) random32();
    s_ts = random32();
    s_marker = true;
    s_snap_ns = 0;

    s_run = true;
    if (pthread_create(&s_tid, NULL, sender_thread, NULL) != 0)
    {
        HLOGE(LOG_C, "%s: %s", "rtp_audio: pthread_create", strerror(errno));
        s_run = false;
        close(s_fd);
        s_fd = -1;
        pthread_cond_destroy(&s_cond);
        return false;
    }
    s_started = true;
    if (!modem_audio_add_rx_sink(rx_sink, NULL) || !tx_start(radio_h))
    {
        rtp_audio_shutdown();
        return false;
    }
    HLOGI(LOG_C, "RX stream to %s:%d (status :%d), ssrc %u, iface %s ttl %d",
            radio_h->rtp_rx_group, RTP_AUDIO_DATA_PORT, RTP_AUDIO_STATUS_PORT, s_ssrc,
            radio_h->rtp_ttl <= 0 || !radio_h->rtp_iface[0] ? "lo" : radio_h->rtp_iface,
            radio_h->rtp_ttl);
    return true;
}

void rtp_audio_shutdown(void)
{
    if (!s_started)
        return;
    s_started = false;
    modem_audio_remove_rx_sink(rx_sink, NULL);   /* the audio thread stops feeding us */
    tx_stop();

    pthread_mutex_lock(&s_mutex);
    s_run = false;
    pthread_cond_broadcast(&s_cond);
    pthread_mutex_unlock(&s_mutex);
    pthread_join(s_tid, NULL);

    close(s_fd);
    s_fd = -1;
    pthread_cond_destroy(&s_cond);
}
