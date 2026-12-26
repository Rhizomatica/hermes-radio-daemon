/* mercury_link - mercury linked into the daemon, as a modem_audio transport.
 * See mercury_link.h; the contract is vendor/mercury/host/mercury_host.h. */

#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mercury_link.h"
#include "modem_audio.h"
#include "radio_backend.h"
#include "radiod_log.h"
#include "ui_hub.h"
#include "mercury_host.h"     /* host API and lifecycle (vendor/mercury/host) */

#define LOG_C "mercury-link"

#define MAX_ARGS 32

/* The TX clock: a block every CLOCK_MS, while mercury holds PTT and the
 * radio's capture has gone quiet for RX_QUIET_MS (half-duplex closes it
 * for the whole transmission). */
#define CLOCK_MS     20
#define CLOCK_BLOCK  (8000 / 1000 * CLOCK_MS)
#define RX_QUIET_MS  40

static radio          *s_radio;
static _Atomic bool    s_started;
static pthread_t       s_launcher;
static _Atomic int     s_init_rc = 1;          /* 1 = still starting */
static char            s_argbuf[sizeof(((radio *) 0)->mercury_args)];
static char           *s_argv[MAX_ARGS + 1];
static int             s_argc;
static pthread_mutex_t s_exchange_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int64_t s_last_rx_ms;
static pthread_t       s_clock;
static _Atomic bool    s_clock_run;
/* Held to read while calling into the running engine (the chat and listen
 * mode calls), and to write when it comes up and before it stops. */
static pthread_rwlock_t s_engine_lock = PTHREAD_RWLOCK_INITIALIZER;
static bool             s_engine_up;

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ── radio ops (mercury's TX thread, its UI publisher) ── */

static int key(bool tx, void *user)
{
    (void) user;
    if (tx)
    {
        static _Atomic bool logged;
        if (!radio_modem_may_transmit(s_radio))
        {
            if (!atomic_exchange(&logged, true))
                HLOGW(LOG_C, "transmission refused: profile %u is for voice, Mercury needs a data one",
                      s_radio->profile_active_idx);
            return -1;
        }
        atomic_store(&logged, false);
        return modem_audio_tx_begin(MERCURY_LINK_PTT_ID) ? 0 : -1;
    }
    /* Mercury has already waited out the frame and its tail: unkey now.  Only
     * if mercury holds PTT: it also unkeys once at shutdown, and after a
     * key(true) refused because an RTP modem was on the air. */
    modem_audio_tx_unkey_by(MERCURY_LINK_PTT_ID, "ended");
    return 0;
}

static bool get_frequency(uint64_t *hz, void *user)
{
    (void) user;
    uint32_t active = s_radio->profile_active_idx;
    if (active >= s_radio->profiles_count)
        return false;
    *hz = s_radio->profiles[active].freq;
    return true;
}

/* ── audio: one exchange per block of the radio's audio clock ── */

/* One exchange, from the RX sink or the TX clock; the lock keeps the two
 * from interleaving mercury's TX audio. */
static void exchange(const int16_t *rx, size_t n)
{
    int16_t tx[1024];

    pthread_mutex_lock(&s_exchange_lock);
    mercury_host_audio_exchange(rx, tx, n);
    /* Mercury's audio then silence, all of it while mercury holds PTT. */
    if (modem_audio_tx_keyed_by(MERCURY_LINK_PTT_ID))
        modem_audio_tx_feed(tx, n);
    pthread_mutex_unlock(&s_exchange_lock);
}

static void rx_sink(const int16_t *pcm8k, size_t n, void *user)
{
    (void) user;
    s_last_rx_ms = now_ms();
    while (n)
    {
        size_t chunk = n > 1024 ? 1024 : n;
        exchange(pcm8k, chunk);
        pcm8k += chunk;
        n -= chunk;
    }
}

/* Mercury's TX drains only through the exchange.  A half-duplex radio
 * (main:audio_half_duplex) stops capture while keyed, so the RX sink stops
 * with it: this clock carries the exchange on, at 8 kHz of wall time, until
 * RX blocks flow again. */
static void *tx_clock(void *arg)
{
    struct timespec next;

    (void) arg;
    clock_gettime(CLOCK_MONOTONIC, &next);
    while (s_clock_run)
    {
        next.tv_nsec += CLOCK_MS * 1000000L;
        if (next.tv_nsec >= 1000000000L)
        {
            next.tv_sec++;
            next.tv_nsec -= 1000000000L;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);

        if (modem_audio_tx_keyed_by(MERCURY_LINK_PTT_ID) && !radio_modem_may_transmit(s_radio))
            modem_audio_tx_unkey_by(MERCURY_LINK_PTT_ID, "stopped: the profile changed to a voice one");
        if (modem_audio_tx_keyed_by(MERCURY_LINK_PTT_ID) &&
            now_ms() - s_last_rx_ms > RX_QUIET_MS)
            exchange(NULL, CLOCK_BLOCK);
    }
    return NULL;
}

/* ── UI: everything mercury's own websocket would carry, on radiod's ──
 *
 * Through ui_hub.h, so on every transport radiod has (its websocket now,
 * the Go UI layer later): status, device and radio lists, history (JSON,
 * as is), the spectrum (binary, after UI_HUB_STREAM_MERCURY_SPECTRUM), and
 * the clients' {"command": ...} messages and connects.  The broadcasts run
 * with mercury's UI lock held and only queue a frame, never calling back
 * into mercury_host.h. */

/* Mercury's last status, for the REST API's GET /modem. */
static pthread_mutex_t s_status_lock = PTHREAD_MUTEX_INITIALIZER;
static char            s_status[4096];

static void ui_broadcast_json(const char *json, void *user)
{
    (void) user;
    if (strncmp(json, "{\"type\":\"status\"", 16) == 0)
    {
        pthread_mutex_lock(&s_status_lock);
        snprintf(s_status, sizeof(s_status), "%s", json);
        pthread_mutex_unlock(&s_status_lock);
    }
    ui_hub_broadcast_text(json);
}

bool mercury_link_last_status(char *out, size_t out_len)
{
    bool have;
    if (!out || !out_len)
        return false;
    pthread_mutex_lock(&s_status_lock);
    have = s_started && s_status[0];
    if (have)
        snprintf(out, out_len, "%s", s_status);
    pthread_mutex_unlock(&s_status_lock);
    return have;
}

static void ui_broadcast_binary(const void *data, size_t len, void *user)
{
    (void) user;
    ui_hub_broadcast_stream(UI_HUB_STREAM_MERCURY_SPECTRUM, data, len);
}

static int ui_command(const char *json, size_t len, void *user)
{
    (void) user;
    return mercury_host_ui_command_json(json, len);
}

static void ui_client_connected(void *user)
{
    (void) user;
    mercury_host_ui_client_connected();
}

static const ui_hub_module s_ui_module = {
    .name = "mercury",
    .command_key = "command",           /* mercury's websocket API */
    .stream_type = UI_HUB_STREAM_MERCURY_SPECTRUM,
    .command = ui_command,
    .client_connected = ui_client_connected,
};

static void ui_detach(void)
{
    ui_hub_unregister_module(s_ui_module.name);   /* waits for calls in flight */
    mercury_host_set_ui(NULL);
}

/* ── the running engine (mercury_link.h) ── */

/* Takes the engine for a call: false (nothing to release) if it is down. */
static bool engine_get(void)
{
    pthread_rwlock_rdlock(&s_engine_lock);
    if (s_engine_up)
        return true;
    pthread_rwlock_unlock(&s_engine_lock);
    return false;
}

static void engine_put(void)
{
    pthread_rwlock_unlock(&s_engine_lock);
}

static int mode_index(const char *name)
{
    for (int i = 0; i < mercury_host_mode_count(); i++)
    {
        const char *n = mercury_host_mode_name(i);
        if (n && strcmp(n, name) == 0)
            return i;
    }
    return -1;
}

int mercury_link_listen_mode(char *out, size_t out_len)
{
    if (!engine_get())
        return MERCURY_LINK_DOWN;
    const char *n = mercury_host_mode_name(mercury_host_listen_mode());
    snprintf(out, out_len, "%s", n ? n : "");
    engine_put();
    return n ? MERCURY_HOST_OK : MERCURY_HOST_BAD;
}

int mercury_link_set_listen_mode(const char *name)
{
    if (!engine_get())
        return MERCURY_LINK_DOWN;
    int i = name ? mode_index(name) : -1;
    int rc = i >= 0 && mercury_host_mode_switchable(i) ? mercury_host_set_listen_mode(i)
                                                       : MERCURY_HOST_BAD;
    engine_put();
    return rc;
}

int mercury_link_busy(char *out, size_t out_len)
{
    if (!engine_get())
        return MERCURY_LINK_DOWN;
    const char *why = mercury_host_busy_reason();
    snprintf(out, out_len, "%s", why ? why : "");
    engine_put();
    return MERCURY_HOST_OK;
}

int mercury_link_chat_since(uint64_t after, char *out, size_t out_len, size_t *len, uint64_t *last)
{
    if (!engine_get())
        return MERCURY_LINK_DOWN;
    size_t n = out_len > 1 ? mercury_host_chat_since(after, out, out_len - 1, last) : 0;
    if (out_len)
        out[n] = '\0';
    *len = n;
    engine_put();
    return MERCURY_HOST_OK;
}

int mercury_link_chat_send(const char *plane, const char *text)
{
    if (!engine_get())
        return MERCURY_LINK_DOWN;
    int rc = !strcmp(plane, "bcast") && !radio_broadcast_allowed(s_radio)
             ? MERCURY_HOST_BUSY : mercury_host_chat_send(plane, text);
    engine_put();
    return rc;
}

int mercury_link_command(const char *json)
{
    if (!engine_get())
        return MERCURY_LINK_DOWN;
    int rc = mercury_host_ui_command_json(json, strlen(json));
    engine_put();
    return rc;
}

/* ── the broadcast plane: bcast_link's in-process backend ── */

static void (*s_bcast_on_object)(const uint8_t *data, size_t len, const char *name);
static void (*s_bcast_on_frame)(const uint8_t *frame, size_t len);

static void bcast_rx_object(const uint8_t *data, size_t len, const char *name, bool sealed_ok, void *user)
{
    (void) sealed_ok;
    (void) user;
    if (s_bcast_on_object)
        s_bcast_on_object(data, len, name);
}

static void bcast_rx_frame(const uint8_t *frame, size_t len, int mode, float snr, void *user)
{
    (void) mode;
    (void) snr;
    (void) user;
    if (s_bcast_on_frame)
        s_bcast_on_frame(frame, len);
}

static int bcast_send(const char *name, const uint8_t *data, size_t len, char *err, size_t errlen)
{
    if (!engine_get())
        return EAGAIN;
    int rc = mercury_host_bcast_send(name, data, len, 0, err, errlen);   /* 0: until stopped */
    engine_put();
    return rc == MERCURY_HOST_OK ? 0 : rc == MERCURY_HOST_BUSY ? EBUSY : EINVAL;
}

static void bcast_stop(void)
{
    if (!engine_get())
        return;
    mercury_host_bcast_stop();
    engine_put();
}

static bool bcast_status(bcast_host_status *out)
{
    if (!engine_get())
        return false;
    mercury_host_bcast_stats_t st;
    mercury_host_bcast_stats(&st);
    engine_put();
    const char *s = st.state ? st.state : "";
    out->state = strcmp(s, "sending") == 0 ? BCAST_TX_SENDING
               : strcmp(s, "done") == 0    ? BCAST_TX_DONE
               : strcmp(s, "error") == 0   ? BCAST_TX_ERROR
               : strcmp(s, "idle") == 0    ? BCAST_TX_IDLE
               : BCAST_TX_STOPPED;          /* "stopped", "stopped_by_arq" */
    out->frames_sent = st.frames_sent;
    return true;
}

static int bcast_station_frame(const uint8_t *frame, size_t len, int mode)
{
    if (!engine_get())
        return ENOTCONN;
    int rc = mercury_host_beacon_send(frame, len, mode);
    engine_put();
    return rc == MERCURY_HOST_OK ? 0 : rc == MERCURY_HOST_FULL ? EBUSY : EINVAL;
}

static int bcast_listen_mode(void)
{
    if (!engine_get())
        return -1;
    int m = mercury_host_listen_mode();
    engine_put();
    return m;
}

static int bcast_receive(void (*on_object)(const uint8_t *data, size_t len, const char *name),
                         void (*on_frame)(const uint8_t *frame, size_t len))
{
    if (!engine_get())
        return ENOTCONN;
    int rc;
    if (!on_object && !on_frame)
    {
        rc = mercury_host_set_bcast_rx(NULL);
        s_bcast_on_object = NULL;
        s_bcast_on_frame = NULL;
    }
    else
    {
        s_bcast_on_object = on_object;
        s_bcast_on_frame = on_frame;
        mercury_host_bcast_rx_ops ops = { .on_object = bcast_rx_object, .on_frame = bcast_rx_frame };
        rc = mercury_host_set_bcast_rx(&ops);
    }
    engine_put();
    return rc == MERCURY_HOST_OK ? 0 : EINVAL;
}

static const bcast_link_host s_bcast_host = {
    .send = bcast_send,
    .stop = bcast_stop,
    .status = bcast_status,
    .station_frame = bcast_station_frame,
    .listen_mode = bcast_listen_mode,
    .receive = bcast_receive,
};

const bcast_link_host *mercury_link_bcast_host(void)
{
    return &s_bcast_host;
}

/* The listen mode the API last set (user.ini), once the engine is up. */
static void apply_listen_mode(void)
{
    char name[sizeof(s_radio->mercury_listen_mode)];
    pthread_mutex_lock(&s_radio->cfg_mutex);
    snprintf(name, sizeof(name), "%s", s_radio->mercury_listen_mode);
    pthread_mutex_unlock(&s_radio->cfg_mutex);
    if (!name[0])
        return;
    int rc = mercury_link_set_listen_mode(name);
    if (rc == MERCURY_HOST_OK)
        HLOGI(LOG_C, "listen mode %s", name);
    else
        HLOGW(LOG_C, "cannot set the listen mode to %s (%d); mercury keeps its own", name, rc);
}

/* ── lifecycle ── */

/* mercury_init returns once the engine is up, or blocks until shutdown in
 * its test modes (-t / -r), so it runs on a thread of its own; the engine's
 * threads inherit this thread's CPU mask. radiod started hermes_log first
 * thing in main, so mercury leaves its level, file and shutdown to radiod
 * (mercury_host.h). */
static void *launcher(void *arg)
{
    (void) arg;
    int rc = mercury_init(s_argc, s_argv, s_radio->mercury_config, NULL);
    s_init_rc = rc;
    if (rc == 0)
    {
        pthread_rwlock_wrlock(&s_engine_lock);
        s_engine_up = true;
        pthread_rwlock_unlock(&s_engine_lock);
        apply_listen_mode();
    }
    /* mercury opens its TNC ports before it sets its UI hooks, and returns
     * from mercury_init only after both: a UI client that connected in
     * between got no history or initial state. Give it them now (to every
     * client: mercury's connect frames are state, so a second copy is
     * harmless). Not from ui_broadcast_json: mercury holds its UI lock there. */
    if (rc == 0)
        mercury_host_ui_client_connected();
    if (rc == MERCURY_INIT_CONFIG_ERROR)
        HLOGE(LOG_C, "cannot read %s; the radio runs without mercury", s_radio->mercury_config);
    else if (rc != 0)
        HLOGE(LOG_C, "mercury did not start (%d); the radio runs without it", rc);
    return NULL;
}

static void build_argv(const radio *radio_h)
{
    s_argc = 0;
    s_argv[s_argc++] = "mercury";
    s_argv[s_argc++] = "-C";
    s_argv[s_argc++] = (char *) radio_h->mercury_config;

    snprintf(s_argbuf, sizeof(s_argbuf), "%s", radio_h->mercury_args);
    char *save = NULL;
    for (char *tok = strtok_r(s_argbuf, " \t", &save); tok && s_argc < MAX_ARGS;
         tok = strtok_r(NULL, " \t", &save))
        s_argv[s_argc++] = tok;
    s_argv[s_argc] = NULL;
}

bool mercury_link_start(radio *radio_h, const cpu_set_t *cpus)
{
    if (s_started)
        return true;

    s_radio = radio_h;
    build_argv(radio_h);

    mercury_host_radio_ops ops = { .key = key, .get_frequency = get_frequency, .user = NULL };
    mercury_host_set_radio(&ops);
    mercury_host_ui_ops ui_ops = { .broadcast_json = ui_broadcast_json,
                                   .broadcast_binary = ui_broadcast_binary, .user = NULL };
    mercury_host_set_ui(&ui_ops);
    if (!ui_hub_register_module(&s_ui_module))
        HLOGW(LOG_C, "cannot register with ui_hub; mercury's UI is off");

    if (!modem_audio_init(radio_h) || !modem_audio_add_rx_sink(rx_sink, NULL))
    {
        HLOGE(LOG_C, "no modem audio path; the radio runs without mercury");
        ui_detach();
        mercury_host_set_radio(NULL);
        return false;
    }

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    if (cpus)
        pthread_attr_setaffinity_np(&attr, sizeof(*cpus), cpus);
    s_init_rc = 1;
    s_clock_run = true;
    int err = pthread_create(&s_clock, &attr, tx_clock, NULL);
    if (err == 0)
    {
        err = pthread_create(&s_launcher, &attr, launcher, NULL);
        if (err != 0)
        {
            s_clock_run = false;
            pthread_join(s_clock, NULL);
        }
    }
    pthread_attr_destroy(&attr);
    if (err != 0)
    {
        HLOGE(LOG_C, "cannot start mercury's threads: %s", strerror(err));
        modem_audio_remove_rx_sink(rx_sink, NULL);
        ui_detach();
        mercury_host_set_radio(NULL);
        return false;
    }

    s_started = true;
    HLOGI(LOG_C, "mercury starting (-C %s%s%s)", radio_h->mercury_config,
          radio_h->mercury_args[0] ? " " : "", radio_h->mercury_args);
    return true;
}

void mercury_link_stop(void)
{
    if (!s_started)
        return;
    s_started = false;

    /* No exchange or UI call after these, as mercury_host.h asks of a host. */
    ui_hub_unregister_module(s_ui_module.name);
    modem_audio_remove_rx_sink(rx_sink, NULL);
    s_clock_run = false;
    pthread_join(s_clock, NULL);
    mercury_request_shutdown();                  /* ends a blocking test mode */
    pthread_join(s_launcher, NULL);
    /* After the launcher, which sets it: no API call into the engine from
     * here on, and none still in flight. */
    pthread_rwlock_wrlock(&s_engine_lock);
    s_engine_up = false;
    pthread_rwlock_unlock(&s_engine_lock);
    mercury_shutdown();                          /* no-op if it never started */

    modem_audio_tx_unkey_by(MERCURY_LINK_PTT_ID, "unkeyed at shutdown");
    mercury_host_set_ui(NULL);
    mercury_host_set_radio(NULL);
    pthread_mutex_lock(&s_status_lock);
    s_status[0] = '\0';
    pthread_mutex_unlock(&s_status_lock);
    HLOGI(LOG_C, "mercury stopped");
}
