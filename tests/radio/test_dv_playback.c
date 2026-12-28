/* Exercise the Hamlib playback loop against ALSA null. Control the key
 * edges at write boundaries so even an RX shorter than a period is tested. */
#include "radio/radio_media.c"
#include "unity.h"

_Atomic bool shutdown_;
static radio rig;
static audio_ring_buffer *queue;
static bool rapid, short_first;
static int writes, rx_seen;
static size_t first_periods;

bool radio_pipeline_supports_spectrum(const radio *r, bool tx)
{
    (void) r;
    (void) tx;
    return false;
}

size_t sbitx_bridge_pop_tx(radio *r, int16_t *out, size_t n)
{
    (void) r;
    (void) out;
    (void) n;
    TEST_FAIL_MESSAGE("digital voice read the raw microphone");
    return 0;
}

static void feed(int16_t value, size_t ms)
{
    size_t n = rig.audio_sample_rate * ms / 1000;
    for (size_t i = 0; i < n; ++i)
        media_ring_push(queue, &value, 1, NULL);
}

static void rekey(void)
{
    media_set_hamlib_ptt(&rig, IN_TX);
    feed(-6000, 40);
}

int __wrap_usleep(useconds_t duration)
{
    (void) duration;
    TEST_ASSERT_EQUAL(0, rx_seen++);
    rekey();
    return 0;
}

snd_pcm_sframes_t __wrap_snd_pcm_writei(snd_pcm_t *pcm, const void *buf, snd_pcm_uframes_t n)
{
    (void) pcm;
    const int16_t *samples = buf;
    ++writes;
    if (writes <= (int) first_periods) {
        if (short_first)
            TEST_ASSERT_EQUAL_INT16(0, samples[n / 2]);
        else
            TEST_ASSERT_GREATER_THAN_INT16(5000, samples[n / 2]);
        if (writes == (int) first_periods) {
            if (first_periods == 8)
                TEST_ASSERT_EQUAL_size_t(0, queue->count);
            else
                TEST_ASSERT_GREATER_THAN_size_t(0, queue->count);
            media_set_hamlib_ptt(&rig, IN_RX);
            TEST_ASSERT_EQUAL_size_t(0, queue->count);
            if (rapid)
                rekey();
        }
    } else if (rig.txrx_state == IN_RX) {
        TEST_ASSERT_EQUAL(0, rx_seen++);
        rekey();
    } else if (queue->count == rig.audio_sample_rate / 25) {
        /* Only the first new 40 ms block is queued. Silence until 80 ms. */
        for (size_t i = 0; i < n; ++i)
            TEST_ASSERT_EQUAL_INT16(0, samples[i]);
        feed(-6000, 40);
    } else {
        TEST_ASSERT_LESS_THAN_INT16(-5000, samples[n / 2]);
        shutdown_ = true;
    }
    TEST_ASSERT_LESS_THAN(14, writes);
    return n;
}

static void playback(bool dstar, bool half, unsigned rate, unsigned native, unsigned periods)
{
    memset(&rig, 0, sizeof rig);
    shutdown_ = false;
    writes = rx_seen = 0;
    first_periods = periods;
    rig.backend_kind = RADIO_BACKEND_HAMLIB;
    rig.profiles[0].digital_voice = !dstar;
    rig.profiles[0].mode = dstar ? MODE_DSTAR : MODE_USB;
    rig.audio_period_size = native / 100;
    rig.audio_sample_rate = rate;
    rig.rig_audio_rate = native;
    rig.audio_half_duplex = half;
    strcpy(rig.playback_device, "null");
    queue = dstar ? &rig.tx_dstar_ring : &rig.tx_radae_ring;
    TEST_ASSERT_TRUE(ring_init(queue, rate));
    rig.media_rings_ready = true;
    media_set_hamlib_ptt(&rig, IN_TX);
    feed(6000, short_first ? 40 : 80);
    media_thread_ctx ctx = { .radio_h = &rig };
    playback_thread(&ctx);
    TEST_ASSERT_TRUE(shutdown_);
    TEST_ASSERT_EQUAL(rapid ? 0 : 1, rx_seen);
    TEST_ASSERT_EQUAL(periods + 2 + (half ? 0 : rx_seen), writes);
    ring_destroy(queue);
}

void setUp(void) { rapid = short_first = false; }
void tearDown(void) {}

static void test_rekey_and_rates(void)
{
    for (int dstar = 0; dstar <= 1; ++dstar)
        for (int half = 0; half <= 1; ++half) {
            playback(dstar, half, 48000, 48000, 1);
            playback(dstar, half, 24000, 48000, 8);
            playback(dstar, half, 48000, 24000, 8);
        }
}

static void test_release_during_reserve_and_rapid_rekey(void)
{
    short_first = true;
    playback(false, true, 48000, 48000, 1);
    rapid = true;
    short_first = false;
    playback(true, true, 24000, 48000, 1);
    playback(false, false, 48000, 24000, 1);
}

static void test_embedded_media_lifetime(void)
{
    memset(&rig, 0, sizeof rig);
    rig.backend_kind = RADIO_BACKEND_HFSIGNALS;
    rig.enable_audio_bridge = true;
    rig.audio_queue_samples = 1234;
    for (int i = 0; i < 2; ++i) {
        TEST_ASSERT_TRUE(radio_media_init(&rig));
        TEST_ASSERT_TRUE(rig.media_rings_ready);
        TEST_ASSERT_EQUAL(1234, rig.tx_audio_ring.capacity);
        TEST_ASSERT_EQUAL(1234, rig.rx_audio_ring.capacity);
        TEST_ASSERT_EQUAL(0, rig.tx_audio_ring.count);
        queue = &rig.tx_audio_ring;
        int16_t sample = 42;
        media_ring_push(queue, &sample, 1, NULL);
        TEST_ASSERT_EQUAL(1, queue->count);
        radio_media_shutdown(&rig, NULL, NULL);
        TEST_ASSERT_FALSE(rig.media_rings_ready);
        TEST_ASSERT_NULL(queue->samples);
        TEST_ASSERT_NULL(rig.rx_audio_ring.samples);
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_embedded_media_lifetime);
    RUN_TEST(test_rekey_and_rates);
    RUN_TEST(test_release_during_reserve_and_rapid_rekey);
    return UNITY_END();
}
