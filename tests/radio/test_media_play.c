/* media_play_block: nothing of a block is lost on the way to the sound card.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <string.h>
#include "unity.h"
#include "radio/media_play.h"

enum { FRAMES = 480 };
static int16_t in[FRAMES], out[2 * FRAMES];
static size_t n_out;
static const snd_pcm_sframes_t *script;     /* what each write answers; 0 ends it: all */
static int recovers, recover_answer;

/* The sound card: these stand in for libasound's. */
snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t *pcm, const void *buf, snd_pcm_uframes_t n)
{
    (void) pcm;
    snd_pcm_sframes_t r = *script ? *script++ : (snd_pcm_sframes_t) n;
    if (r > 0)
    {
        TEST_ASSERT_LESS_OR_EQUAL(n, r);
        memcpy(out + n_out, buf, (size_t) r * sizeof(*out));
        n_out += (size_t) r;
    }
    return r;
}

int snd_pcm_recover(snd_pcm_t *pcm, int err, int silent)
{
    (void) pcm; (void) err; (void) silent;
    recovers++;
    return recover_answer;
}

void setUp(void)
{
    for (int i = 0; i < FRAMES; i++)
        in[i] = (int16_t) (i + 1);
    n_out = 0;
    recovers = recover_answer = 0;
}
void tearDown(void) {}

static void test_block_survives_underruns_and_short_writes(void)
{
    static const snd_pcm_sframes_t s[] = { -EPIPE, 100, -EPIPE, -EAGAIN, 200, 0 };
    unsigned underruns = 0;
    script = s;
    TEST_ASSERT_EQUAL_INT(0, media_play_block(NULL, in, FRAMES, &underruns));
    TEST_ASSERT_EQUAL_size_t(FRAMES, n_out);
    TEST_ASSERT_EQUAL_INT16_ARRAY(in, out, FRAMES);
    TEST_ASSERT_EQUAL_UINT(2, underruns);
    TEST_ASSERT_EQUAL_INT(2, recovers);
}

static void test_hard_error_is_returned(void)
{
    static const snd_pcm_sframes_t s[] = { -EIO, 0 };
    unsigned underruns = 0;
    script = s;
    recover_answer = -EIO;
    TEST_ASSERT_EQUAL_INT(-EIO, media_play_block(NULL, in, FRAMES, &underruns));
    TEST_ASSERT_EQUAL_UINT(0, underruns);
}

/* A card that never takes anything does not hold the thread for ever. */
static void test_gives_up(void)
{
    static snd_pcm_sframes_t s[MEDIA_PLAY_TRIES + 1];
    unsigned underruns = 0;
    for (int i = 0; i < MEDIA_PLAY_TRIES; i++)
        s[i] = -EPIPE;
    script = s;
    TEST_ASSERT_EQUAL_INT(0, media_play_block(NULL, in, FRAMES, &underruns));
    TEST_ASSERT_EQUAL_size_t(0, n_out);
    TEST_ASSERT_EQUAL_UINT(MEDIA_PLAY_TRIES, underruns);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_block_survives_underruns_and_short_writes);
    RUN_TEST(test_hard_error_is_returned);
    RUN_TEST(test_gives_up);
    return UNITY_END();
}
