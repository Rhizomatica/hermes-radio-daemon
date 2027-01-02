/* modem_audio_test - the transport-independent modem audio path.
 *
 * What rtp_audio_test does not reach: RX sinks (fan-out, removal), one
 * modem holding PTT against another, keying from one thread while feeding
 * from another (as a linked-in modem does), and an immediate unkey. */

#include <pthread.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "radio.h"
#include "radio_backend.h"
#include "radio_media.h"
#include "modem_audio.h"
#include "unity.h"
#include "fff.h"

/* The daemon side modem_audio drives, faked: fff records each call and its
 * arguments; pushing also counts the samples. */
DEFINE_FFF_GLOBALS;
FAKE_VALUE_FUNC(int, radio_backend_claim_ptt, radio *, ptt_source, long);
FAKE_VOID_FUNC(radio_backend_end_ptt, radio *, ptt_source, long);
/* the radio is nobody's (radio:owner): every keyer may key */
FAKE_VALUE_FUNC(bool, radio_backend_ptt_free, const radio *, ptt_source, long);
FAKE_VOID_FUNC(radio_media_push_tx_audio, radio *, const int16_t *, size_t);

static size_t npushed;
static void count_pushed(radio *radio_h, const int16_t *samples, size_t nsamples)
{
    (void) radio_h; (void) samples;
    npushed += nsamples;
}

static size_t sink_a, sink_b;
static void count_a(const int16_t *pcm, size_t n, void *user) { (void) pcm; (void) user; sink_a += n; }
static void count_b(const int16_t *pcm, size_t n, void *user) { (void) pcm; (void) user; sink_b += n; }

static void *feeder(void *arg)
{
    int16_t pcm[MODEM_AUDIO_FRAME] = { 0 };
    for (int i = 0; i < 50; i++)
    {
        modem_audio_tx_feed(pcm, MODEM_AUDIO_FRAME);
        usleep(1000);
    }
    (void) arg;
    return NULL;
}

static radio r;
static int16_t blk[480];

void setUp(void)
{
    RESET_FAKE(radio_backend_claim_ptt);
    RESET_FAKE(radio_backend_end_ptt);
    RESET_FAKE(radio_media_push_tx_audio);
    RESET_FAKE(radio_backend_ptt_free);
    FFF_RESET_HISTORY();
    radio_backend_ptt_free_fake.return_val = true;
    radio_media_push_tx_audio_fake.custom_fake = count_pushed;
    npushed = sink_a = sink_b = 0;
    modem_audio_init(&r);
}

void tearDown(void)
{
    modem_audio_shutdown();
    modem_audio_remove_rx_sink(count_a, NULL);
    modem_audio_remove_rx_sink(count_b, NULL);
}

static void test_rx_ignored_while_stopped(void)
{
    modem_audio_shutdown();
    modem_audio_add_rx_sink(count_a, NULL);
    modem_audio_push_rx(blk, 480, 48000);
    TEST_ASSERT_FALSE(modem_audio_running());
    TEST_ASSERT_EQUAL_size_t(0, sink_a);
}

/* RX: every sink gets the 8 kHz block; a removed one gets nothing. */
static void test_rx_sinks(void)
{
    modem_audio_add_rx_sink(count_a, NULL);
    modem_audio_add_rx_sink(count_b, NULL);
    modem_audio_push_rx(blk, 480, 48000);
    TEST_ASSERT_EQUAL_size_t(80, sink_a);
    TEST_ASSERT_EQUAL_size_t(80, sink_b);
    modem_audio_remove_rx_sink(count_a, NULL);
    modem_audio_push_rx(blk, 480, 48000);
    TEST_ASSERT_EQUAL_size_t_MESSAGE(80, sink_a, "a removed sink still gets audio");
    TEST_ASSERT_EQUAL_size_t(160, sink_b);
}

/* One modem at a time. */
static void test_one_modem_at_a_time(void)
{
    TEST_ASSERT_TRUE_MESSAGE(modem_audio_tx_begin(-1), "first keyer refused");
    TEST_ASSERT_EQUAL_INT(1, radio_backend_claim_ptt_fake.call_count);
    TEST_ASSERT_EQUAL_INT(PTT_SRC_MODEM, radio_backend_claim_ptt_fake.arg1_val);
    TEST_ASSERT_EQUAL_INT64(-1, radio_backend_claim_ptt_fake.arg2_val);
    TEST_ASSERT_TRUE_MESSAGE(modem_audio_tx_begin(-1), "re-key by the holder refused");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, radio_backend_claim_ptt_fake.call_count, "a re-key switched PTT again");
    TEST_ASSERT_FALSE_MESSAGE(modem_audio_tx_begin(4242), "a second modem keyed over the first");
    TEST_ASSERT_TRUE(modem_audio_tx_keyed_by(-1));
    TEST_ASSERT_FALSE(modem_audio_tx_keyed_by(4242));
}

/* Key on one thread, feed from another: all of it reaches the radio. */
static void test_feed_from_another_thread(void)
{
    TEST_ASSERT_TRUE(modem_audio_tx_begin(-1));
    pthread_t t;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&t, NULL, feeder, NULL));
    pthread_join(t, NULL);
    TEST_ASSERT_EQUAL_size_t(50 * MODEM_AUDIO_FRAME * 6, npushed);
}

static int cancel_before_claim_returns(radio *r, ptt_source src, long id)
{
    (void) r;
    (void) src;
    modem_audio_tx_unkey_by(id, "cancel while keying");
    return 0;
}

static void test_unkey_while_claiming(void)
{
    radio_backend_claim_ptt_fake.custom_fake = cancel_before_claim_returns;
    TEST_ASSERT_FALSE(modem_audio_tx_begin(42));
    TEST_ASSERT_FALSE(modem_audio_tx_keyed_by(42));
    TEST_ASSERT_EQUAL_INT(1, radio_backend_end_ptt_fake.call_count);
    TEST_ASSERT_EQUAL_INT64(42, radio_backend_end_ptt_fake.arg2_val);
    radio_backend_claim_ptt_fake.custom_fake = NULL;
    TEST_ASSERT_TRUE(modem_audio_tx_begin(42));
}

/* Immediate unkey (a linked modem's key(false)): no drain wait, and what
 * comes after it is dropped. */
static void test_immediate_unkey(void)
{
    TEST_ASSERT_TRUE(modem_audio_tx_begin(-1));
    modem_audio_tx_unkey_by(4242, "stale cancellation");
    TEST_ASSERT_TRUE(modem_audio_tx_keyed_by(-1));
    TEST_ASSERT_EQUAL_INT(0, radio_backend_end_ptt_fake.call_count);
    modem_audio_tx_unkey_by(-1, "ended");
    TEST_ASSERT_EQUAL_INT(1, radio_backend_end_ptt_fake.call_count);
    TEST_ASSERT_EQUAL_INT64(-1, radio_backend_end_ptt_fake.arg2_val);
    TEST_ASSERT_FALSE(modem_audio_tx_active());
    modem_audio_tx_feed(blk, 160);
    TEST_ASSERT_EQUAL_size_t_MESSAGE(0, npushed, "fed while unkeyed");
    TEST_ASSERT_TRUE_MESSAGE(modem_audio_tx_begin(4242), "another modem refused after the unkey");
}

/* The embedded backend drains the DSP and codec before it drops PTT.
 * Pull a block during that callback, including on a cancelled claim. */
static void check_silent_tail(radio *rig, ptt_source src, long id)
{
    (void) rig;
    (void) id;
    TEST_ASSERT_EQUAL(PTT_SRC_MODEM, src);
    int16_t out[512];
    memset(out, 0x55, sizeof out);
    TEST_ASSERT_EQUAL_size_t(512, modem_audio_pop_tx(out, 512));
    for (size_t i = 0; i < 512; ++i)
        TEST_ASSERT_EQUAL_INT16(0, out[i]);
}

static void test_sbitx_no_mic_fallback_during_release(void)
{
    r.backend_kind = RADIO_BACKEND_HFSIGNALS;
    radio_backend_end_ptt_fake.custom_fake = check_silent_tail;
    TEST_ASSERT_EQUAL_size_t(0, modem_audio_pop_tx(blk, 480));
    TEST_ASSERT_TRUE(modem_audio_tx_begin(42));
    TEST_ASSERT_EQUAL_size_t(480, modem_audio_pop_tx(blk, 480));
    modem_audio_tx_unkey("finished");
    TEST_ASSERT_EQUAL_size_t(0, modem_audio_pop_tx(blk, 480));
    radio_backend_claim_ptt_fake.custom_fake = cancel_before_claim_returns;
    TEST_ASSERT_FALSE(modem_audio_tx_begin(42));
    TEST_ASSERT_EQUAL_INT(2, radio_backend_end_ptt_fake.call_count);
    TEST_ASSERT_EQUAL_size_t(0, modem_audio_pop_tx(blk, 480));
    r.backend_kind = RADIO_BACKEND_HAMLIB;
}

/* Shutdown never leaves a modem keyed, and nothing keys after it. */
static void test_shutdown_unkeys(void)
{
    TEST_ASSERT_TRUE(modem_audio_tx_begin(4242));
    modem_audio_shutdown();
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, radio_backend_end_ptt_fake.call_count, "shutdown left PTT on");
    TEST_ASSERT_EQUAL_INT(PTT_SRC_MODEM, radio_backend_end_ptt_fake.arg1_val);
    TEST_ASSERT_EQUAL_INT64(4242, radio_backend_end_ptt_fake.arg2_val);
    TEST_ASSERT_FALSE_MESSAGE(modem_audio_tx_begin(1), "keyed after shutdown");
}

/* Another client asks to unkey while a modem holds PTT: the over ends once
 * what is queued has played, and at the latest at the deadline even if the
 * modem goes on sending. An in-process modem, which nothing polls for, is
 * left alone. */
enum { END_WITHIN_TEST_MS = 50, END_WITHIN_WAIT_US = 80000, QUEUED_SAMPLES = 4800 };

static void test_end_within_drains_then_cuts(void)
{
    TEST_ASSERT_FALSE_MESSAGE(modem_audio_tx_end_within(END_WITHIN_TEST_MS), "ended with no modem keyed");

    /* audio still queued and the modem going on: keyed until the deadline */
    TEST_ASSERT_TRUE(modem_audio_tx_begin(4242));
    r.tx_audio_ring.count = QUEUED_SAMPLES;
    TEST_ASSERT_TRUE(modem_audio_tx_end_within(END_WITHIN_TEST_MS));
    TEST_ASSERT_TRUE(modem_audio_tx_ending());
    TEST_ASSERT_TRUE_MESSAGE(modem_audio_tx_poll(), "cut with audio still queued");
    modem_audio_tx_feed(blk, MODEM_AUDIO_FRAME);
    TEST_ASSERT_TRUE_MESSAGE(modem_audio_tx_ending(), "the modem's audio cancelled the asked end");
    TEST_ASSERT_EQUAL_INT(0, radio_backend_end_ptt_fake.call_count);
    usleep(END_WITHIN_WAIT_US);
    TEST_ASSERT_FALSE_MESSAGE(modem_audio_tx_poll(), "still keyed past the deadline");
    TEST_ASSERT_EQUAL_INT(1, radio_backend_end_ptt_fake.call_count);
    TEST_ASSERT_EQUAL_INT64(4242, radio_backend_end_ptt_fake.arg2_val);

    /* drained before the deadline: unkeyed at once */
    TEST_ASSERT_TRUE(modem_audio_tx_begin(4242));
    r.tx_audio_ring.count = 0;
    TEST_ASSERT_TRUE(modem_audio_tx_end_within(END_WITHIN_TEST_MS));
    TEST_ASSERT_FALSE(modem_audio_tx_poll());
    TEST_ASSERT_EQUAL_INT(2, radio_backend_end_ptt_fake.call_count);

    /* the next over starts with no deadline: the modem's own audio goes on */
    TEST_ASSERT_TRUE(modem_audio_tx_begin(4242));
    r.tx_audio_ring.count = QUEUED_SAMPLES;
    modem_audio_tx_end();
    modem_audio_tx_feed(blk, MODEM_AUDIO_FRAME);
    TEST_ASSERT_FALSE_MESSAGE(modem_audio_tx_ending(), "an old deadline outlived its over");
    modem_audio_tx_unkey("ended");
    r.tx_audio_ring.count = 0;

    /* an in-process modem: not this path's to end */
    TEST_ASSERT_TRUE(modem_audio_tx_begin(-1));
    TEST_ASSERT_FALSE(modem_audio_tx_end_within(END_WITHIN_TEST_MS));
    TEST_ASSERT_FALSE(modem_audio_tx_ending());
}

/* An over ends once its digital voice has played too, not only its speech. */
static void test_end_waits_for_the_encoded_voice(void)
{
    audio_ring_buffer *const rings[] = { &r.tx_radae_ring, &r.tx_dstar_ring };
    for (size_t i = 0; i < sizeof(rings) / sizeof(rings[0]); i++)
    {
        TEST_ASSERT_TRUE(modem_audio_tx_begin(4242));
        rings[i]->count = QUEUED_SAMPLES;
        modem_audio_tx_end();
        TEST_ASSERT_TRUE_MESSAGE(modem_audio_tx_poll(), "unkeyed with voice still to play");
        rings[i]->count = 0;
        TEST_ASSERT_FALSE_MESSAGE(modem_audio_tx_poll(), "still keyed with nothing left");
    }
}

static void test_rade_end_requires_current_marker_and_playout(void)
{
    static int16_t samples[QUEUED_SAMPLES];
    r.tx_audio_ring.samples = samples;
    r.tx_audio_ring.capacity = QUEUED_SAMPLES;
    r.profiles[0].digital_voice = true;
    r.txrx_state = IN_TX;
    r.tx_audio_ring.count = QUEUED_SAMPLES;
    TEST_ASSERT_TRUE(modem_audio_tx_begin(4242));
    TEST_ASSERT_EQUAL_size_t(0, r.tx_audio_ring.count);
    modem_audio_tx_feed(blk, MODEM_AUDIO_FRAME);
    modem_audio_tx_end();
    unsigned first = modem_audio_rade_tail();
    TEST_ASSERT_NOT_EQUAL(0, first);
    TEST_ASSERT_TRUE(modem_audio_tx_poll());

    /* A late packet cancels the first end. Its acknowledgement cannot
     * complete the next end, even if both rings are empty. */
    modem_audio_tx_feed(blk, MODEM_AUDIO_FRAME);
    TEST_ASSERT_EQUAL_UINT(0, modem_audio_rade_tail());
    modem_audio_tx_end();
    unsigned second = modem_audio_rade_tail();
    TEST_ASSERT_NOT_EQUAL(0, second);
    TEST_ASSERT_NOT_EQUAL(first, second);
    modem_audio_rade_queued(first);
    TEST_ASSERT_TRUE(modem_audio_tx_poll());
    usleep(END_WITHIN_WAIT_US);
    TEST_ASSERT_TRUE(modem_audio_tx_poll());

    r.tx_radae_ring.count = QUEUED_SAMPLES;
    modem_audio_rade_queued(second);
    TEST_ASSERT_TRUE(modem_audio_tx_poll());
    r.tx_radae_ring.count = 0;
    TEST_ASSERT_TRUE(modem_audio_tx_poll());
    usleep(END_WITHIN_WAIT_US);
    TEST_ASSERT_FALSE(modem_audio_tx_poll());
    TEST_ASSERT_EQUAL_UINT(0, modem_audio_rade_tail());
    TEST_ASSERT_EQUAL_INT(1, radio_backend_end_ptt_fake.call_count);
    r.txrx_state = IN_RX;
    r.profiles[0].digital_voice = false;
    r.tx_audio_ring.samples = NULL;
    r.tx_audio_ring.capacity = 0;
}

/* The playout counter: what has left modem_audio for the radio. */
static void test_tx_played_counts_what_left(void)
{
    int16_t pcm[MODEM_AUDIO_FRAME] = { 0 };
    TEST_ASSERT_TRUE(modem_audio_tx_begin(5));
    TEST_ASSERT_EQUAL_UINT64(0, modem_audio_tx_played());
    for (int i = 0; i < 10; i++)
        modem_audio_tx_feed(pcm, MODEM_AUDIO_FRAME);
    /* the Hamlib path pushes it all on to the radio's ring (faked here) */
    TEST_ASSERT_EQUAL_UINT64(10 * MODEM_AUDIO_FRAME, modem_audio_tx_played());
    modem_audio_tx_unkey("test");
    TEST_ASSERT_EQUAL_UINT64(10 * MODEM_AUDIO_FRAME, modem_audio_tx_played());
    TEST_ASSERT_TRUE(modem_audio_tx_begin(6));
    TEST_ASSERT_EQUAL_UINT64(0, modem_audio_tx_played());
    modem_audio_tx_unkey("test");
}

/* The sBitx's audio loop takes what is queued; when it does not, the over is
 * stalled. */
#define STALL_TEST_MS     100
#define STALL_WAIT_US     150000
#define STALL_POP_SAMPLES 512     /* at 48 kHz: one block of the sBitx's loop */
static void test_tx_stalled_when_nothing_leaves(void)
{
    int16_t pcm[MODEM_AUDIO_FRAME] = { 0 };
    static int16_t out[STALL_POP_SAMPLES];
    r.backend_kind = RADIO_BACKEND_HFSIGNALS;
    TEST_ASSERT_FALSE(modem_audio_tx_stalled(0));       /* not keyed */
    TEST_ASSERT_TRUE(modem_audio_tx_begin(5));
    for (int i = 0; i < 10; i++)
        modem_audio_tx_feed(pcm, MODEM_AUDIO_FRAME);
    TEST_ASSERT_FALSE(modem_audio_tx_stalled(STALL_TEST_MS));
    usleep(STALL_WAIT_US);
    TEST_ASSERT_TRUE(modem_audio_tx_stalled(STALL_TEST_MS));
    TEST_ASSERT_EQUAL_size_t(STALL_POP_SAMPLES, modem_audio_pop_tx(out, STALL_POP_SAMPLES));
    TEST_ASSERT_FALSE(modem_audio_tx_stalled(STALL_TEST_MS));
    modem_audio_tx_unkey("test");
    TEST_ASSERT_FALSE(modem_audio_tx_stalled(0));
    r.backend_kind = RADIO_BACKEND_HAMLIB;
}

/* A 40 ms WALE tail is 1920 samples, not a multiple of the DSP's 512.
 * The producer learns that it drained only on its next poll. */
static void test_wale_tail_and_real_gap(void)
{
    int16_t pcm[320], out[512];
    for (int i = 0; i < 320; i++)
        pcm[i] = 1000;
    r.backend_kind = RADIO_BACKEND_HFSIGNALS;
    TEST_ASSERT_TRUE(modem_audio_tx_begin(-2));
    modem_audio_tx_feed_last(pcm, 320);
    for (int i = 0; i < 4; i++)
        TEST_ASSERT_EQUAL_size_t(512, modem_audio_pop_tx(out, 512));
    TEST_ASSERT_NOT_EQUAL(0, out[383]);
    for (int i = 384; i < 512; i++)
        TEST_ASSERT_EQUAL_INT16(0, out[i]);
    TEST_ASSERT_EQUAL_UINT64(320, modem_audio_tx_played());
    TEST_ASSERT_EQUAL_size_t(512, modem_audio_pop_tx(out, 512));
    TEST_ASSERT_EQUAL_UINT32(0, modem_audio_tx_underruns());
    TEST_ASSERT_TRUE(modem_audio_tx_poll());
    modem_audio_tx_end();
    TEST_ASSERT_FALSE(modem_audio_tx_poll());

    /* A real gap in the next over must still count. */
    TEST_ASSERT_TRUE(modem_audio_tx_begin(-2));
    modem_audio_tx_feed(pcm, 320);
    for (int i = 0; i < 4; i++)
        modem_audio_pop_tx(out, 512);
    TEST_ASSERT_EQUAL_UINT32(1, modem_audio_tx_underruns());
    modem_audio_tx_feed_last(pcm, 320);
    for (int i = 0; i < 4; i++)
        modem_audio_pop_tx(out, 512);
    TEST_ASSERT_EQUAL_UINT32(1, modem_audio_tx_underruns());
    modem_audio_tx_unkey("test");
    r.backend_kind = RADIO_BACKEND_HAMLIB;
}

/* ALE owns the radio: another modem may not key. */
static void test_no_keying_while_ale_owns_the_radio(void)
{
    radio_backend_ptt_free_fake.return_val = false;
    TEST_ASSERT_FALSE(modem_audio_tx_begin(5));
    TEST_ASSERT_FALSE(modem_audio_tx_active());
    TEST_ASSERT_EQUAL_INT(0, radio_backend_claim_ptt_fake.call_count);
    radio_backend_ptt_free_fake.return_val = true;
    radio_backend_claim_ptt_fake.return_val = -1;
    TEST_ASSERT_FALSE(modem_audio_tx_begin(5));
    TEST_ASSERT_FALSE(modem_audio_tx_active());
}

static int16_t clock_rx[8100];
static size_t received;

static void collect_rx(const int16_t *pcm, size_t n, void *user)
{
    (void)user;
    TEST_ASSERT_TRUE(received + n <= 8100);
    memcpy(clock_rx + received, pcm, n * sizeof(*pcm));
    received += n;
}

/* Compare oscillator phase in the first and last 100 ms. A 300 ppm
 * error at 2500 Hz is 0.6 cycles over 800 ms, easy to detect. */
static double phase_at(const int16_t *pcm, int start, int count, double rate)
{
    double re = 0, im = 0;
    for (int j = start; j < start + count; ++j)
    {
        double a = 2 * M_PI * 2500.0 * j / rate;
        re += pcm[j] * cos(a);
        im -= pcm[j] * sin(a);
    }
    TEST_ASSERT_TRUE(hypot(re, im) > count * 1000.0);
    return atan2(im, re);
}

static void check_clock(int ppm)
{
    static int16_t base[8000], adc[48100], dac[48100];
    r.backend_kind = RADIO_BACKEND_HFSIGNALS;
    r.sbitx_modem_clock_ppm = ppm;
    double rate = 48000.0 * (1000000 + ppm) / 1000000;
    for (size_t j = 0; j < 8000; ++j)
        base[j] = (int16_t)(12000 * sin(2 * M_PI * 2500 * j / 8000));
    for (size_t j = 0; j < 48100; ++j)
        adc[j] = (int16_t)(12000 * sin(2 * M_PI * 2500 * j / rate));

    received = 0;
    TEST_ASSERT_TRUE(modem_audio_add_rx_sink(collect_rx, NULL));
    modem_audio_push_rx(adc, 1, 48000);
    modem_audio_push_rx(adc + 1, 47999, 48000);
    modem_audio_remove_rx_sink(collect_rx, NULL);
    TEST_ASSERT_EQUAL_size_t(48000LL * 1000000 / (1000000 + ppm) / 6, received);
    double rx = phase_at(clock_rx, 7040, 800, 8000) - phase_at(clock_rx, 640, 800, 8000);
    TEST_ASSERT_TRUE(fabs(remainder(rx, 2 * M_PI)) < 0.01);

    size_t frames = (size_t)(48000LL * (1000000 + ppm) / 1000000);
    TEST_ASSERT_TRUE(modem_audio_tx_begin(51));
    modem_audio_tx_feed(base, 17);
    modem_audio_tx_feed(base + 17, 7983);
    TEST_ASSERT_EQUAL_UINT64(0, modem_audio_tx_played());
    TEST_ASSERT_EQUAL_size_t(frames, modem_audio_pop_tx(dac, frames));
    TEST_ASSERT_EQUAL_UINT64(8000, modem_audio_tx_played());
    modem_audio_tx_end();
    TEST_ASSERT_FALSE(modem_audio_tx_poll());
    double tx = phase_at(dac, 42240, 4800, rate) - phase_at(dac, 3840, 4800, rate);
    TEST_ASSERT_TRUE(fabs(remainder(tx, 2 * M_PI)) < 0.01);
    modem_audio_tx_unkey("clock test");
    r.sbitx_modem_clock_ppm = 0;
    r.backend_kind = RADIO_BACKEND_HAMLIB;
}

static void test_trim_short_over_and_rekey(void)
{
    int16_t pcm[320] = {0}, out[1920];
    pcm[100] = 12000;
    r.backend_kind = RADIO_BACKEND_HFSIGNALS;
    r.sbitx_modem_clock_ppm = -435;
    for (int burst = 0; burst < 2; ++burst)
    {
        TEST_ASSERT_TRUE(modem_audio_tx_begin(51));
        modem_audio_tx_feed(pcm, 320);
        modem_audio_tx_end();
        TEST_ASSERT_EQUAL_size_t(1919, modem_audio_pop_tx(out, 1919));
        TEST_ASSERT_FALSE(modem_audio_tx_poll());
        int peak = 0;
        for (int j = 0; j < 1919; ++j)
            if (out[j] > peak)
                peak = out[j];
        TEST_ASSERT_TRUE(peak > 1000);
    }
    r.sbitx_modem_clock_ppm = 0;
    r.backend_kind = RADIO_BACKEND_HAMLIB;
}

static void test_fast_clock(void) { check_clock(300); }
static void test_slow_clock(void) { check_clock(-435); }
static void test_clock_upper_bound(void) { check_clock(1000); }
static void test_clock_lower_bound(void) { check_clock(-1000); }
static void test_nominal_clock(void) { check_clock(0); }

int main(void)
{
    r.backend_kind = RADIO_BACKEND_HAMLIB;
    r.audio_sample_rate = 48000;
    pthread_mutex_init(&r.tx_audio_ring.mutex, NULL);
    pthread_mutex_init(&r.tx_radae_ring.mutex, NULL);
    pthread_mutex_init(&r.tx_dstar_ring.mutex, NULL);

    UNITY_BEGIN();
    RUN_TEST(test_rx_ignored_while_stopped);
    RUN_TEST(test_rx_sinks);
    RUN_TEST(test_one_modem_at_a_time);
    RUN_TEST(test_feed_from_another_thread);
    RUN_TEST(test_immediate_unkey);
    RUN_TEST(test_unkey_while_claiming);
    RUN_TEST(test_shutdown_unkeys);
    RUN_TEST(test_end_within_drains_then_cuts);
    RUN_TEST(test_end_waits_for_the_encoded_voice);
    RUN_TEST(test_rade_end_requires_current_marker_and_playout);
    RUN_TEST(test_tx_played_counts_what_left);
    RUN_TEST(test_tx_stalled_when_nothing_leaves);
    RUN_TEST(test_wale_tail_and_real_gap);
    RUN_TEST(test_no_keying_while_ale_owns_the_radio);
    RUN_TEST(test_sbitx_no_mic_fallback_during_release);
    RUN_TEST(test_trim_short_over_and_rekey);
    RUN_TEST(test_fast_clock);
    RUN_TEST(test_slow_clock);
    RUN_TEST(test_clock_upper_bound);
    RUN_TEST(test_clock_lower_bound);
    RUN_TEST(test_nominal_clock);
    return UNITY_END();
}
