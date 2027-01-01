/* PTT ownership: radio_backend_claim_ptt() keys only when nobody else holds
 * PTT, radio_backend_unkey_ptt() unkeys only for the holder, and a holder's
 * release on disconnect still works (radio_backend.c). */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>
#include <time.h>

#include "unity.h"
#include "radio.h"
#include "radio_backend.h"
#include "radiod_api.h"
#include "radiod_api_attach.h"

_Atomic bool shutdown_ = false;
_Atomic bool timer_reset = false;
_Atomic time_t timeout_counter = 0;

const radio_backend_ops hamlib_backend_ops = { .name = "hamlib" };
const radio_backend_ops sbitx_backend_ops = { .name = "hfsignals" };

int radio_daemon_core_run(const radio_backend_selection *selection,
                          const radio_daemon_runtime *runtime)
{
    (void) selection;
    (void) runtime;
    return 0;
}

#include "common/cfg_utils.c"
#include "radio/radio_backend.c"

/* The transmit timeout the watchdog tests use, and their clock's start. */
#define TX_TIMEOUT_TEST_S  60
#define T0_MS              1000000
#define S_TO_MS(s)         ((int64_t) (s) * 1000)

static int keyings;
static bool web_audio_at_key_up;    /* what the backend's DSP sees first */

static void stub_set_txrx_state(radio *radio_h, bool state)
{
    radio_h->txrx_state = state;
    if (state == IN_TX)
        web_audio_at_key_up = radio_h->tx_web_audio;
    keyings++;
}

static int freq_sets, retunes;
static void stub_set_frequency(radio *radio_h, uint32_t f, uint32_t p)
{
    radio_h->profiles[p].freq = f;
    freq_sets++;
}
static bool stub_retune(radio *radio_h, uint32_t f, uint16_t mode)
{
    radio_h->profiles[radio_h->profile_active_idx].freq = f;
    radio_h->profiles[radio_h->profile_active_idx].mode = mode;
    retunes++;
    return true;
}

static const radio_backend_ops stub_ops = {
    .name = "stub",
    .set_txrx_state = stub_set_txrx_state,
    .set_frequency = stub_set_frequency,
    .retune = stub_retune,
};

static radio radio_h;

void setUp(void)
{
    memset(&radio_h, 0, sizeof(radio_h));
    radio_h.backend_ops = &stub_ops;
    radio_h.txrx_state = IN_RX;
    keyings = 0;
    freq_sets = retunes = 0;
    radio_h.profiles_count = 1;
    /* no owner left over from the previous test */
    ptt_owner_src = PTT_SRC_NONE;
    ptt_owner_id = 0;
    /* nor a transmission the watchdog was counting */
    tx_watch_since_ms = 0;
    radio_h.tx_timeout_s = TX_TIMEOUT_TEST_S;
}
void tearDown(void) {}

/* While ALE owns the radio, other clients' tuning and keying are refused;
 * ALE's own are not, and anyone's PTT off asks ALE to stop. */
static void test_ale_owner_refuses_others(void)
{
    radio_h.owner = RADIO_OWNER_ALE_FULL;
    TEST_ASSERT_FALSE(radio_backend_set_frequency(&radio_h, 7102000, 0));
    TEST_ASSERT_EQUAL_INT(0, freq_sets);
    TEST_ASSERT_TRUE(radio_backend_retune(&radio_h, 7102000, MODE_USB));
    TEST_ASSERT_EQUAL_UINT32(7102000, radio_h.profiles[0].freq);

    TEST_ASSERT_EQUAL_INT(-1, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    radio_backend_set_ptt(&radio_h, IN_TX, PTT_SRC_RIGCTLD, 3);
    TEST_ASSERT_EQUAL_INT(IN_RX, radio_h.txrx_state);
    TEST_ASSERT_FALSE(radio_backend_ptt_free(&radio_h, PTT_SRC_MODEM, MERCURY_LINK_PTT_ID));

    TEST_ASSERT_TRUE(radio_backend_ptt_free(&radio_h, PTT_SRC_MODEM, ALE_LINK_PTT_ID));
    radio_backend_set_ptt(&radio_h, IN_TX, PTT_SRC_MODEM, ALE_LINK_PTT_ID);
    TEST_ASSERT_EQUAL_INT(IN_TX, radio_h.txrx_state);
    TEST_ASSERT_FALSE(atomic_load(&radio_h.ale_stop_asked));

    radio_backend_set_ptt(&radio_h, IN_RX, PTT_SRC_WEBSOCKET, 7);   /* the kill */
    TEST_ASSERT_EQUAL_INT(IN_RX, radio_h.txrx_state);
    TEST_ASSERT_TRUE(atomic_load(&radio_h.ale_stop_asked));
}

/* A client's over still on when ALE takes the radio back: its PTT off ends
 * that over, or nothing once ALE keyed, and ALE goes on. */
static void test_late_ptt_off_does_not_stop_ale(void)
{
    radio_h.owner = RADIO_OWNER_ALE_CHANNEL;
    radio_backend_set_ptt(&radio_h, IN_TX, PTT_SRC_SHM, 42);
    radio_h.owner = RADIO_OWNER_ALE_FULL;
    radio_backend_set_ptt(&radio_h, IN_RX, PTT_SRC_SHM, 42);
    TEST_ASSERT_EQUAL_INT(IN_RX, radio_h.txrx_state);
    TEST_ASSERT_FALSE(atomic_load(&radio_h.ale_stop_asked));

    radio_h.owner = RADIO_OWNER_ALE_CHANNEL;
    radio_backend_set_ptt(&radio_h, IN_TX, PTT_SRC_SHM, 42);
    radio_h.owner = RADIO_OWNER_ALE_FULL;
    radio_backend_set_ptt(&radio_h, IN_TX, PTT_SRC_MODEM, ALE_LINK_PTT_ID);
    radio_backend_set_ptt(&radio_h, IN_RX, PTT_SRC_SHM, 42);
    TEST_ASSERT_EQUAL_INT(IN_TX, radio_h.txrx_state);       /* ALE's own over goes on */
    TEST_ASSERT_FALSE(atomic_load(&radio_h.ale_stop_asked));
    radio_backend_set_ptt(&radio_h, IN_RX, PTT_SRC_MODEM, MERCURY_LINK_PTT_ID);
    TEST_ASSERT_EQUAL_INT(IN_TX, radio_h.txrx_state);
    TEST_ASSERT_FALSE(atomic_load(&radio_h.ale_stop_asked));

    /* an over that ended in the usual way leaves nothing behind */
    radio_backend_set_ptt(&radio_h, IN_RX, PTT_SRC_INTERNAL, 0);
    radio_h.owner = RADIO_OWNER_ALE_CHANNEL;
    radio_backend_set_ptt(&radio_h, IN_TX, PTT_SRC_SHM, 42);
    radio_backend_end_ptt(&radio_h, PTT_SRC_SHM, 42);
    radio_h.owner = RADIO_OWNER_ALE_FULL;
    radio_backend_set_ptt(&radio_h, IN_TX, PTT_SRC_MODEM, ALE_LINK_PTT_ID);
    radio_backend_set_ptt(&radio_h, IN_RX, PTT_SRC_SHM, 42);    /* no over of its own now: the kill */
    TEST_ASSERT_EQUAL_INT(IN_RX, radio_h.txrx_state);
    TEST_ASSERT_TRUE(atomic_load(&radio_h.ale_stop_asked));
}

/* A voice hand-off: others may key on ALE's channel, still not tune. */
static void test_ale_channel_owner_frees_ptt_only(void)
{
    radio_h.owner = RADIO_OWNER_ALE_CHANNEL;
    TEST_ASSERT_FALSE(radio_backend_set_frequency(&radio_h, 7102000, 0));
    TEST_ASSERT_EQUAL_INT(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    TEST_ASSERT_EQUAL_INT(IN_TX, radio_h.txrx_state);
    radio_h.owner = RADIO_OWNER_NONE;
    TEST_ASSERT_TRUE(radio_backend_set_frequency(&radio_h, 7102000, 0));
    TEST_ASSERT_EQUAL_INT(1, freq_sets);
}

static void test_voice_hangup_waits_for_ptt(void)
{
    radio_h.owner = RADIO_OWNER_ALE_CHANNEL;
    TEST_ASSERT_EQUAL_INT(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    TEST_ASSERT_FALSE(radio_backend_reclaim_ale_voice(&radio_h));
    TEST_ASSERT_EQUAL_INT(RADIO_OWNER_ALE_CHANNEL, radio_h.owner);
    TEST_ASSERT_EQUAL_INT(IN_TX, radio_h.txrx_state);
    radio_backend_end_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7);
    TEST_ASSERT_TRUE(radio_backend_reclaim_ale_voice(&radio_h));
    TEST_ASSERT_EQUAL_INT(-1, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    TEST_ASSERT_EQUAL_INT(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_MODEM, ALE_LINK_PTT_ID));
    radio_backend_end_ptt(&radio_h, PTT_SRC_MODEM, ALE_LINK_PTT_ID);
}

static void test_handoff_limits_ptt_to_its_service(void)
{
    TEST_ASSERT_EQUAL_INT(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    TEST_ASSERT_FALSE(radio_backend_claim_ale(&radio_h));
    TEST_ASSERT_TRUE(radio_backend_unkey_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    TEST_ASSERT_TRUE(radio_backend_claim_ale(&radio_h));
    radio_h.owner = RADIO_OWNER_ALE_DATA;
    TEST_ASSERT_EQUAL_INT(-1, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    radio_backend_set_ptt(&radio_h, IN_TX, PTT_SRC_SHM, 1);
    radio_backend_set_txrx_state(&radio_h, IN_TX);
    TEST_ASSERT_EQUAL_INT(IN_RX, radio_h.txrx_state);
    TEST_ASSERT_FALSE(radio_backend_ptt_free(&radio_h, PTT_SRC_MODEM, 0));
    radio_h.mercury_rtp_id = 1; /* Mercury announced SSRC zero */
    TEST_ASSERT_TRUE(radio_backend_ptt_free(&radio_h, PTT_SRC_MODEM, 0));
    TEST_ASSERT_TRUE(radio_backend_ptt_free(&radio_h, PTT_SRC_MODEM, MERCURY_LINK_PTT_ID));
    TEST_ASSERT_FALSE(radio_backend_ptt_free(&radio_h, PTT_SRC_MODEM, 99));
    radio_h.owner = RADIO_OWNER_ALE_CHANNEL;
    TEST_ASSERT_TRUE(radio_backend_ptt_free(&radio_h, PTT_SRC_MODEM, 99));
    TEST_ASSERT_FALSE(radio_backend_ptt_free(&radio_h, PTT_SRC_MODEM, 0));
    TEST_ASSERT_FALSE(radio_backend_ptt_free(&radio_h, PTT_SRC_MODEM, MERCURY_LINK_PTT_ID));
    TEST_ASSERT_FALSE(radio_backend_ptt_free(&radio_h, PTT_SRC_TXCAL, 0));
}

/* radio:ptt_other_*, which a data link reads Mercury's session from: keying
 * and unkeying by anyone but ALE, each with its time; ALE's own keying
 * leaves them alone. */
static void test_keying_by_others_is_recorded(void)
{
    radio_h.owner = RADIO_OWNER_ALE_DATA;
    radio_backend_set_ptt(&radio_h, IN_TX, PTT_SRC_MODEM, ALE_LINK_PTT_ID);
    radio_backend_end_ptt(&radio_h, PTT_SRC_MODEM, ALE_LINK_PTT_ID);
    TEST_ASSERT_FALSE(atomic_load(&radio_h.ptt_other_keyed));
    TEST_ASSERT_EQUAL_INT64(0, atomic_load(&radio_h.ptt_other_ms));

    radio_backend_set_ptt(&radio_h, IN_TX, PTT_SRC_MODEM, MERCURY_LINK_PTT_ID);
    TEST_ASSERT_TRUE(atomic_load(&radio_h.ptt_other_keyed));
    int64_t keyed_at = atomic_load(&radio_h.ptt_other_ms);
    TEST_ASSERT_NOT_EQUAL(0, keyed_at);
    radio_backend_end_ptt(&radio_h, PTT_SRC_MODEM, MERCURY_LINK_PTT_ID);
    TEST_ASSERT_FALSE(atomic_load(&radio_h.ptt_other_keyed));
    TEST_ASSERT_GREATER_OR_EQUAL_INT64(keyed_at, atomic_load(&radio_h.ptt_other_ms));

    radio_h.owner = RADIO_OWNER_ALE_CHANNEL;
    /* a claim (the websocket, rigctld) counts too */
    TEST_ASSERT_EQUAL_INT(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    TEST_ASSERT_TRUE(atomic_load(&radio_h.ptt_other_keyed));
    TEST_ASSERT_TRUE(radio_backend_unkey_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    TEST_ASSERT_FALSE(atomic_load(&radio_h.ptt_other_keyed));
}

static void test_claim_keys_once_and_refuses_others(void)
{
    TEST_ASSERT_EQUAL_INT(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    TEST_ASSERT_EQUAL_INT(IN_TX, radio_h.txrx_state);
    TEST_ASSERT_EQUAL_INT(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, keyings, "the holder claiming again keyed twice");
    TEST_ASSERT_EQUAL_INT(-1, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 8));
    TEST_ASSERT_EQUAL_INT(-1, radio_backend_claim_ptt(&radio_h, PTT_SRC_RIGCTLD, 7));
    TEST_ASSERT_EQUAL_INT(IN_TX, radio_h.txrx_state);
}

static void test_unkey_only_by_the_holder(void)
{
    radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7);
    TEST_ASSERT_FALSE(radio_backend_unkey_ptt(&radio_h, PTT_SRC_WEBSOCKET, 8));
    TEST_ASSERT_EQUAL_INT(IN_TX, radio_h.txrx_state);
    TEST_ASSERT_TRUE(radio_backend_unkey_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    TEST_ASSERT_EQUAL_INT(IN_RX, radio_h.txrx_state);
    TEST_ASSERT_FALSE(radio_backend_unkey_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    TEST_ASSERT_EQUAL_INT(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 8));
}

static void test_keyed_by_someone_else_or_the_daemon(void)
{
    radio_backend_set_ptt(&radio_h, IN_TX, PTT_SRC_SHM, 1234);
    TEST_ASSERT_EQUAL_INT(-1, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    radio_backend_set_ptt(&radio_h, IN_RX, PTT_SRC_SHM, 1234);

    /* keyed with no owner on record (a backend's own state) */
    radio_h.txrx_state = IN_TX;
    TEST_ASSERT_EQUAL_INT(-1, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
}

static void test_disconnect_releases_the_claim(void)
{
    radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7);
    TEST_ASSERT_FALSE(radio_backend_release_ptt(&radio_h, PTT_SRC_WEBSOCKET, 9, "disconnected"));
    TEST_ASSERT_TRUE(radio_backend_release_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7, "disconnected"));
    TEST_ASSERT_EQUAL_INT(IN_RX, radio_h.txrx_state);
}

/* The hermes.v1 contract follows the connection even on a station
 * tuned to a broadcast mode. The transport and Go can both see close. */
static void test_api_disconnect_ends_only_its_own_ptt(void)
{
    const uint16_t modes[] = { MODE_USB, MODE_AM, MODE_DRM };
    radiod_api_attach(&radio_h);
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i)
    {
        radio_h.profiles[0].mode = modes[i];
        radio_backend_web_mic(7, true);
        TEST_ASSERT_EQUAL_INT(RADIOD_API_OK, radiod_api_ptt(7, true));
        TEST_ASSERT_TRUE(radio_h.tx_web_audio);
        radiod_api_release_ptt(8);
        TEST_ASSERT_EQUAL_INT(IN_TX, radio_h.txrx_state);
        radio_backend_web_mic(7, false);
        radiod_api_release_ptt(7);
        TEST_ASSERT_EQUAL_INT(IN_RX, radio_h.txrx_state);
        TEST_ASSERT_FALSE(radio_h.tx_web_audio);

        TEST_ASSERT_EQUAL_INT(RADIOD_API_OK, radiod_api_ptt(8, true));
        TEST_ASSERT_FALSE(radio_h.tx_web_audio);
        radiod_api_release_ptt(7);
        TEST_ASSERT_EQUAL_INT(IN_TX, radio_h.txrx_state);
        radiod_api_release_ptt(8);
        TEST_ASSERT_EQUAL_INT(IN_RX, radio_h.txrx_state);
    }
    /* Physical keying has no socket owner. A delayed close cannot end it. */
    radio_h.txrx_state = IN_TX;
    TEST_ASSERT_EQUAL_INT(RADIOD_API_EBUSY, radiod_api_ptt(8, true));
    radiod_api_release_ptt(8);
    TEST_ASSERT_EQUAL_INT(IN_TX, radio_h.txrx_state);
    radio_h.txrx_state = IN_RX;

    /* Legacy broadcast sources keep their explicit off semantics. */
    TEST_ASSERT_EQUAL_INT(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 9));
    TEST_ASSERT_FALSE(radio_backend_release_ptt(&radio_h, PTT_SRC_WEBSOCKET, 9, "disconnected"));
    radiod_api_release_ptt(8);
    TEST_ASSERT_EQUAL_INT(IN_TX, radio_h.txrx_state);
    TEST_ASSERT_TRUE(radio_backend_unkey_ptt(&radio_h, PTT_SRC_WEBSOCKET, 10));
    radiod_api_attach(NULL);
}

/* Whose microphone may transmit (radio_webrtc): only the holder's, and only
 * while the radio is keyed. */
static void test_holds_only_while_keyed(void)
{
    TEST_ASSERT_FALSE(radio_backend_holds_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7);
    TEST_ASSERT_TRUE(radio_backend_holds_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    TEST_ASSERT_FALSE(radio_backend_holds_ptt(&radio_h, PTT_SRC_WEBSOCKET, 8));
    TEST_ASSERT_FALSE(radio_backend_holds_ptt(&radio_h, PTT_SRC_RIGCTLD, 7));
    /* the daemon unkeyed (an SWR trip): the owner is on record, not keyed */
    radio_h.txrx_state = IN_RX;
    TEST_ASSERT_FALSE(radio_backend_holds_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    radio_h.txrx_state = IN_TX;
    radio_backend_unkey_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7);
    TEST_ASSERT_FALSE(radio_backend_holds_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    TEST_ASSERT_FALSE(radio_backend_holds_ptt(&radio_h, PTT_SRC_NONE, 0));
}

static void test_only_live_web_owner_can_queue_audio(void)
{
    int16_t buf[4], pcm[] = {1, 2, 3, 4, 5, 6};
    audio_ring_buffer *q = &radio_h.tx_audio_ring;
    q->samples = buf;
    q->capacity = 4;
    pthread_mutex_init(&q->mutex, NULL);
    pthread_cond_init(&q->cond, NULL);
    TEST_ASSERT_FALSE(radio_backend_queue_web_audio(&radio_h, 7, pcm, 1));
    TEST_ASSERT_EQUAL(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    TEST_ASSERT_FALSE(radio_backend_queue_web_audio(&radio_h, 8, pcm, 1));
    TEST_ASSERT_EQUAL(0, q->count);
    TEST_ASSERT_TRUE(radio_backend_queue_web_audio(&radio_h, 7, pcm, 3));
    TEST_ASSERT_TRUE(radio_backend_queue_web_audio(&radio_h, 7, pcm + 3, 2));
    TEST_ASSERT_EQUAL(4, q->count);
    TEST_ASSERT_EQUAL(2, buf[q->read_pos]);
    TEST_ASSERT_TRUE(radio_backend_queue_web_audio(&radio_h, 7, pcm, 6));
    for (size_t i = 0; i < 4; ++i)
        TEST_ASSERT_EQUAL(pcm[i+2], buf[(q->read_pos + i) % 4]);
    radio_h.txrx_state = IN_RX; /* protection trip while PTT is still owned */
    media_clear_queue(q);
    TEST_ASSERT_FALSE(radio_backend_queue_web_audio(&radio_h, 7, pcm, 1));
    radio_backend_unkey_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7);
    TEST_ASSERT_FALSE(radio_backend_queue_web_audio(&radio_h, 7, pcm, 1));
    TEST_ASSERT_EQUAL(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_MODEM, 7));
    TEST_ASSERT_FALSE(radio_backend_queue_web_audio(&radio_h, 7, pcm, 1));
    TEST_ASSERT_EQUAL(0, q->count);
    radio_backend_end_ptt(&radio_h, PTT_SRC_MODEM, 7);
    pthread_cond_destroy(&q->cond);
    pthread_mutex_destroy(&q->mutex);
}

/* Whose speech an over carries while the browser's queue is empty: the
 * browser's from the key-up on if it negotiated a microphone, else the
 * station's until a packet comes. */
static bool refuse_key_up;
static void refusing_set_txrx_state(radio *r, bool state)
{
    if (state == IN_RX || !refuse_key_up)
        stub_set_txrx_state(r, state);
}

static void test_web_audio_over(void)
{
    static const radio_backend_ops refusing_ops = { .name = "refusing",
                                                    .set_txrx_state = refusing_set_txrx_state };
    int16_t buf[4], pcm[] = {1, 2};
    audio_ring_buffer *q = &radio_h.tx_audio_ring;
    q->samples = buf;
    q->capacity = 4;
    pthread_mutex_init(&q->mutex, NULL);
    pthread_cond_init(&q->cond, NULL);
    radio_h.enable_audio_bridge = radio_h.media_rings_ready = true;

    /* the station's screen keys, and has no microphone session */
    TEST_ASSERT_EQUAL(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 21));
    TEST_ASSERT_FALSE(web_audio_at_key_up);
    /* another client's audio changes nothing */
    TEST_ASSERT_FALSE(radio_backend_queue_web_audio(&radio_h, 22, pcm, 2));
    TEST_ASSERT_FALSE(radio_h.tx_web_audio);
    radio_backend_unkey_ptt(&radio_h, PTT_SRC_WEBSOCKET, 21);

    /* negotiated, no packet yet; 38 is another session */
    radio_backend_web_mic(22, true);
    radio_backend_web_mic(38, true);
    TEST_ASSERT_EQUAL(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 22));
    TEST_ASSERT_TRUE(web_audio_at_key_up);
    TEST_ASSERT_TRUE(radio_h.tx_web_audio);
    radio_backend_unkey_ptt(&radio_h, PTT_SRC_WEBSOCKET, 22);
    TEST_ASSERT_FALSE(radio_h.tx_web_audio);

    /* legacy PCM: the first packet decides */
    TEST_ASSERT_EQUAL(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 21));
    TEST_ASSERT_FALSE(web_audio_at_key_up);
    TEST_ASSERT_TRUE(radio_backend_queue_web_audio(&radio_h, 21, pcm, 2));
    TEST_ASSERT_TRUE(radio_h.tx_web_audio);
    /* an SWR trip, then the station's own PTT: neither goes through
     * radio_backend, and the station's microphone is back */
    radio_h.txrx_state = IN_RX;
    media_sbitx_unkeyed(&radio_h);
    TEST_ASSERT_EQUAL(0, q->count);
    radio_h.txrx_state = IN_TX;
    TEST_ASSERT_FALSE(radio_h.tx_web_audio);
    radio_backend_unkey_ptt(&radio_h, PTT_SRC_WEBSOCKET, 21);

    /* a refused key-up leaves nothing for the next one */
    radio_h.backend_ops = &refusing_ops;
    refuse_key_up = true;
    radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 22);
    TEST_ASSERT_EQUAL(IN_RX, radio_h.txrx_state);
    TEST_ASSERT_FALSE(radio_h.tx_web_audio);
    refuse_key_up = false;
    radio_backend_unkey_ptt(&radio_h, PTT_SRC_WEBSOCKET, 22);
    radio_h.backend_ops = &stub_ops;

    /* the same number from another kind of client is not that browser */
    TEST_ASSERT_EQUAL(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_RIGCTLD, 22));
    TEST_ASSERT_FALSE(web_audio_at_key_up);
    radio_backend_unkey_ptt(&radio_h, PTT_SRC_RIGCTLD, 22);

    /* its session is over; 38's is not */
    radio_backend_web_mic(22, false);
    TEST_ASSERT_EQUAL(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 22));
    TEST_ASSERT_FALSE(web_audio_at_key_up);
    radio_backend_unkey_ptt(&radio_h, PTT_SRC_WEBSOCKET, 22);
    TEST_ASSERT_EQUAL(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 38));
    TEST_ASSERT_TRUE(web_audio_at_key_up);
    radio_backend_unkey_ptt(&radio_h, PTT_SRC_WEBSOCKET, 38);
    radio_backend_web_mic(38, false);
    pthread_cond_destroy(&q->cond);
    pthread_mutex_destroy(&q->mutex);
}

/* ── the transmit timeout ── */

/* A client's transmission is cut tx_timeout_s after its key-up: the client
 * no longer holds PTT, the radio says why, and another may key. */
static void test_tx_timeout_cuts_a_long_transmission(void)
{
    TEST_ASSERT_EQUAL_INT(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    radio_backend_tx_watchdog(&radio_h, T0_MS);
    radio_backend_tx_watchdog(&radio_h, T0_MS + S_TO_MS(TX_TIMEOUT_TEST_S) - 1);
    TEST_ASSERT_EQUAL(IN_TX, radio_h.txrx_state);
    TEST_ASSERT_FALSE(radio_h.tx_timed_out);

    radio_backend_tx_watchdog(&radio_h, T0_MS + S_TO_MS(TX_TIMEOUT_TEST_S));
    TEST_ASSERT_EQUAL(IN_RX, radio_h.txrx_state);
    TEST_ASSERT_TRUE(radio_h.tx_timed_out);
    TEST_ASSERT_FALSE(radio_backend_holds_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    TEST_ASSERT_EQUAL_INT(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 8));

    /* the next transmission's first check clears the flag */
    radio_backend_tx_watchdog(&radio_h, T0_MS + S_TO_MS(TX_TIMEOUT_TEST_S) + 1);
    TEST_ASSERT_FALSE(radio_h.tx_timed_out);
}

/* 0 is no timeout. */
static void test_tx_timeout_zero_is_none(void)
{
    radio_h.tx_timeout_s = 0;
    TEST_ASSERT_EQUAL_INT(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    radio_backend_tx_watchdog(&radio_h, T0_MS);
    radio_backend_tx_watchdog(&radio_h, T0_MS + S_TO_MS(TX_TIMEOUT_DEFAULT_S) * 100);
    TEST_ASSERT_EQUAL(IN_TX, radio_h.txrx_state);
}

/* PTT on again while keyed does not restart the count; a new key-up does,
 * however short the receive before it. */
static void test_tx_timeout_counts_from_the_key_up(void)
{
    radio_backend_set_ptt(&radio_h, IN_TX, PTT_SRC_SHM, 42);
    radio_backend_tx_watchdog(&radio_h, T0_MS);
    radio_backend_set_ptt(&radio_h, IN_TX, PTT_SRC_SHM, 42);
    radio_backend_tx_watchdog(&radio_h, T0_MS + S_TO_MS(TX_TIMEOUT_TEST_S));
    TEST_ASSERT_EQUAL(IN_RX, radio_h.txrx_state);

    radio_backend_set_ptt(&radio_h, IN_TX, PTT_SRC_SHM, 42);
    radio_backend_tx_watchdog(&radio_h, T0_MS + S_TO_MS(TX_TIMEOUT_TEST_S) * 2);
    /* unkeyed and keyed again between two checks */
    radio_backend_set_ptt(&radio_h, IN_RX, PTT_SRC_SHM, 42);
    radio_backend_set_ptt(&radio_h, IN_TX, PTT_SRC_SHM, 42);
    radio_backend_tx_watchdog(&radio_h, T0_MS + S_TO_MS(TX_TIMEOUT_TEST_S) * 3 - 1);
    radio_backend_tx_watchdog(&radio_h, T0_MS + S_TO_MS(TX_TIMEOUT_TEST_S) * 4 - 2);
    TEST_ASSERT_EQUAL(IN_TX, radio_h.txrx_state);
    radio_backend_tx_watchdog(&radio_h, T0_MS + S_TO_MS(TX_TIMEOUT_TEST_S) * 4);
    TEST_ASSERT_EQUAL(IN_RX, radio_h.txrx_state);
}

/* A transmission radiod did not key (the rig's front panel) is cut too. */
static void test_tx_timeout_cuts_any_keying(void)
{
    radio_h.txrx_state = IN_TX;
    radio_backend_tx_watchdog(&radio_h, T0_MS);
    radio_backend_tx_watchdog(&radio_h, T0_MS + S_TO_MS(TX_TIMEOUT_TEST_S));
    TEST_ASSERT_EQUAL(IN_RX, radio_h.txrx_state);
    TEST_ASSERT_TRUE(radio_h.tx_timed_out);
}

/* AM and DRM broadcasts, and a TX calibration, are not cut. */
static void test_tx_timeout_exempts_broadcasts_and_calibration(void)
{
    radio_h.profiles[0].mode = MODE_DRM;
    TEST_ASSERT_EQUAL_INT(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    radio_backend_tx_watchdog(&radio_h, T0_MS);
    radio_backend_tx_watchdog(&radio_h, T0_MS + S_TO_MS(TX_TIMEOUT_TEST_S) * 10);
    TEST_ASSERT_EQUAL(IN_TX, radio_h.txrx_state);
    radio_backend_unkey_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7);

    radio_h.profiles[0].mode = MODE_USB;
    radio_backend_tx_watchdog(&radio_h, T0_MS + S_TO_MS(TX_TIMEOUT_TEST_S) * 11);
    TEST_ASSERT_EQUAL_INT(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_TXCAL, 0));
    radio_backend_tx_watchdog(&radio_h, T0_MS + S_TO_MS(TX_TIMEOUT_TEST_S) * 12);
    radio_backend_tx_watchdog(&radio_h, T0_MS + S_TO_MS(TX_TIMEOUT_TEST_S) * 20);
    TEST_ASSERT_EQUAL(IN_TX, radio_h.txrx_state);
}

static void guard_key(void)
{
    radio_h.tx_guard_watts = 10;
    radio_h.reflected_threshold = 20;
    TEST_ASSERT_EQUAL_INT(0, radio_backend_claim_ptt(&radio_h, PTT_SRC_MODEM, -2));
    tx_meter_state(&radio_h, true, true);
}

static void guard_pair(uint32_t watts, uint32_t swr)
{
    tx_meter_sample s = tx_meter_begin(&radio_h);
    s.flags = TX_METER_WATTS_OK | (swr ? TX_METER_SWR_OK : 0);
    s.fwd_x10 = watts;
    s.swr_x10 = swr;
    tx_meter_publish(&radio_h, s);
}

static void test_guard_needs_two_polls_and_latches(void)
{
    guard_key();
    guard_pair(100, 11);
    for (int i = 0; i < 4; i++)
        radio_backend_tx_watchdog(&radio_h, T0_MS + i);
    TEST_ASSERT_FALSE(radio_h.swr_protection_enabled);
    guard_pair(99, 11);
    guard_pair(109, 11);
    TEST_ASSERT_FALSE(radio_h.swr_protection_enabled);
    guard_pair(101, 11);
    guard_pair(0, 0);
    TEST_ASSERT_EQUAL_STRING("forward power", radio_h.tx_guard_fault);
    radio_backend_reset_protection(&radio_h); /* still in TX */
    TEST_ASSERT_TRUE(radio_h.swr_protection_enabled);
    radio_backend_tx_watchdog(&radio_h, T0_MS + 5);
    TEST_ASSERT_EQUAL_INT(IN_RX, radio_h.txrx_state);
    TEST_ASSERT_EQUAL_INT(PTT_SRC_NONE, ptt_owner_src);
    tx_meter_state(&radio_h, false, false);
    radio_backend_reset_protection(&radio_h);
    TEST_ASSERT_TRUE(radio_h.swr_protection_enabled);
    TEST_ASSERT_EQUAL_INT(-1, radio_backend_claim_ptt(&radio_h, PTT_SRC_WEBSOCKET, 7));
    tx_meter_state(&radio_h, false, true);
    radio_backend_reset_protection(&radio_h);
    TEST_ASSERT_FALSE(radio_h.swr_protection_enabled);
    guard_key();
}

static void test_guard_separate_limits_and_epochs(void)
{
    guard_key();
    guard_pair(100, 15);
    guard_pair(30, 21);
    tx_meter_sample before = tx_meter_begin(&radio_h);
    radio_backend_end_ptt(&radio_h, PTT_SRC_MODEM, -2);
    tx_meter_unconfirmed(&radio_h);
    tx_meter_state(&radio_h, false, true);
    guard_key();
    tx_meter_publish(&radio_h, before);
    guard_pair(30, 21);
    TEST_ASSERT_FALSE(radio_h.swr_protection_enabled);
    guard_pair(0, 0);
    guard_pair(30, 20);
    TEST_ASSERT_FALSE(radio_h.swr_protection_enabled);
    guard_pair(30, 21);
    TEST_ASSERT_EQUAL_STRING("SWR", radio_h.tx_guard_fault);
}

static void test_guard_no_meter_and_stalled_meter(void)
{
    guard_key();
    uint64_t deadline = radio_h.tx_meter.epoch + TX_METER_MAX_AGE_MS * 1000u;
    TEST_ASSERT_FALSE(tx_guard_cut(&radio_h, deadline - 1));
    TEST_ASSERT_TRUE(tx_guard_cut(&radio_h, deadline));
    tx_meter_state(&radio_h, false, true);
    radio_backend_reset_protection(&radio_h);
    tx_meter_state(&radio_h, true, true);
    guard_pair(20, 10);
    TEST_ASSERT_TRUE(tx_guard_cut(&radio_h, radio_h.tx_meter.started_us + TX_METER_MAX_AGE_MS * 1000u));
}

static void test_guard_partial_poll_and_unconfirmed_ptt(void)
{
    guard_key();
    guard_pair(0, 0);
    TEST_ASSERT_FALSE(radio_h.swr_protection_enabled);
    guard_pair(1, 0);
    TEST_ASSERT_TRUE(radio_h.swr_protection_enabled);
    tx_meter_state(&radio_h, false, true);
    radio_backend_reset_protection(&radio_h);
    tx_meter_state(&radio_h, true, true);
    tx_meter_publish(&radio_h, tx_meter_begin(&radio_h));
    TEST_ASSERT_TRUE(radio_h.swr_protection_enabled);
    tx_meter_state(&radio_h, false, true);
    radio_backend_reset_protection(&radio_h);
    tx_meter_state(&radio_h, true, true);
    tx_meter_state(&radio_h, true, false);
    TEST_ASSERT_EQUAL_STRING("lost PTT readback", radio_h.tx_guard_fault);
    TEST_ASSERT_TRUE(tx_guard_cut(&radio_h, tx_meter_now_us()));
}

static void test_guard_off_by_default(void)
{
    tx_meter_state(&radio_h, true, true);
    guard_pair(200, 30);
    guard_pair(200, 30);
    tx_meter_publish(&radio_h, tx_meter_begin(&radio_h));
    TEST_ASSERT_FALSE(tx_guard_cut(&radio_h, UINT64_MAX));
    TEST_ASSERT_FALSE(radio_h.swr_protection_enabled);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_claim_keys_once_and_refuses_others);
    RUN_TEST(test_unkey_only_by_the_holder);
    RUN_TEST(test_keyed_by_someone_else_or_the_daemon);
    RUN_TEST(test_disconnect_releases_the_claim);
    RUN_TEST(test_api_disconnect_ends_only_its_own_ptt);
    RUN_TEST(test_holds_only_while_keyed);
    RUN_TEST(test_only_live_web_owner_can_queue_audio);
    RUN_TEST(test_web_audio_over);
    RUN_TEST(test_ale_owner_refuses_others);
    RUN_TEST(test_late_ptt_off_does_not_stop_ale);
    RUN_TEST(test_ale_channel_owner_frees_ptt_only);
    RUN_TEST(test_handoff_limits_ptt_to_its_service);
    RUN_TEST(test_voice_hangup_waits_for_ptt);
    RUN_TEST(test_keying_by_others_is_recorded);
    RUN_TEST(test_tx_timeout_cuts_a_long_transmission);
    RUN_TEST(test_tx_timeout_zero_is_none);
    RUN_TEST(test_tx_timeout_counts_from_the_key_up);
    RUN_TEST(test_tx_timeout_cuts_any_keying);
    RUN_TEST(test_tx_timeout_exempts_broadcasts_and_calibration);
    RUN_TEST(test_guard_needs_two_polls_and_latches);
    RUN_TEST(test_guard_separate_limits_and_epochs);
    RUN_TEST(test_guard_no_meter_and_stalled_meter);
    RUN_TEST(test_guard_partial_poll_and_unconfirmed_ptt);
    RUN_TEST(test_guard_off_by_default);
    return UNITY_END();
}
