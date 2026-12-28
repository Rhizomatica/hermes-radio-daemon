/* test_ale_handoff - modem/ale_handoff.c: the data token in AMD text, the
 * ale:answer list, and when a data link ends (no session, a quiet channel,
 * or asked to, once quiet). */

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#include "ale_handoff.h"
#include "wale_pdu.h"
#include "unity.h"

#define START_MS   120000
#define IDLE_MS    60000
#define SETTLE_MS  10000
#define UP_MS      5000000      /* when the test link came up */
#define FRAME_GAP  3000         /* between Mercury's frames in a session */

static const ale_data_limits LIM = { START_MS, IDLE_MS, SETTLE_MS };
static ale_data_session s;

void setUp(void) { ale_data_begin(&s, UP_MS); }
void tearDown(void) {}

static void test_data_token_is_a_whole_word(void)
{
    TEST_ASSERT_TRUE(ale_amd_has_token("^D", ALE_TOKEN_DATA));
    TEST_ASSERT_TRUE(ale_amd_has_token("^Q:2 ^D", ALE_TOKEN_DATA));
    TEST_ASSERT_TRUE(ale_amd_has_token("  ^D  HELLO", ALE_TOKEN_DATA));
    TEST_ASSERT_FALSE(ale_amd_has_token("^DX", ALE_TOKEN_DATA));
    TEST_ASSERT_FALSE(ale_amd_has_token("D", ALE_TOKEN_DATA));
    TEST_ASSERT_FALSE(ale_amd_has_token("QSY 7102", ALE_TOKEN_DATA));
    TEST_ASSERT_FALSE(ale_amd_has_token("", ALE_TOKEN_DATA));
    TEST_ASSERT_FALSE(ale_amd_has_token(NULL, ALE_TOKEN_DATA));
}

/* A 4G call's text: the AMD without the tokens its traffic type carries. */
#define SHORT_OUT 6
#define AMD_OUT   96      /* an AMD (90) and room */
static void test_amd_without_handoff(void)
{
    char out[AMD_OUT];
    ale_amd_without_handoff("^D", out, sizeof out);
    TEST_ASSERT_EQUAL_STRING("", out);
    ale_amd_without_handoff("  ^D  HELLO   THERE ^V:RADE ^Q:2 ", out, sizeof out);
    TEST_ASSERT_EQUAL_STRING("HELLO THERE ^Q:2", out);
    ale_amd_without_handoff("^DX ^V:SSB", out, sizeof out);
    TEST_ASSERT_EQUAL_STRING("^DX", out);
    ale_amd_without_handoff(NULL, out, sizeof out);
    TEST_ASSERT_EQUAL_STRING("", out);
    ale_amd_without_handoff("HELLO THERE", out, SHORT_OUT);
    TEST_ASSERT_EQUAL_STRING("HELLO", out);
}

static void test_answer_list(void)
{
    const char *list = "B0AA, B0AB,b0ac  B0ADX";
    TEST_ASSERT_TRUE(ale_address_in_list(list, "B0AA"));
    TEST_ASSERT_TRUE(ale_address_in_list(list, "B0AB"));
    TEST_ASSERT_TRUE(ale_address_in_list(list, "B0AC"));        /* case ignored */
    TEST_ASSERT_TRUE(ale_address_in_list(list, "B0A"));         /* a first word only */
    TEST_ASSERT_FALSE(ale_address_in_list(list, "B0AE"));
    TEST_ASSERT_FALSE(ale_address_in_list(list, "B0"));         /* shorter than a word */
    TEST_ASSERT_FALSE(ale_address_in_list(list, "B0AAB"));      /* not a whole address in the list */
    TEST_ASSERT_FALSE(ale_address_in_list("", "B0AA"));
    TEST_ASSERT_FALSE(ale_address_in_list(list, ""));
    TEST_ASSERT_TRUE(ale_address_same("SAM", "SAMX"));
    TEST_ASSERT_FALSE(ale_address_same("SA", "SAM"));
}

static void test_no_session_ends_at_the_start_timeout(void)
{
    TEST_ASSERT_EQUAL_INT(ALE_DATA_GO_ON, ale_data_check(&s, &LIM, UP_MS + START_MS - 1, false, 0));
    TEST_ASSERT_EQUAL_INT(ALE_DATA_END_NO_START, ale_data_check(&s, &LIM, UP_MS + START_MS, false, 0));
}

static void test_a_session_runs_then_ends_when_quiet(void)
{
    int64_t t = UP_MS + START_MS - 1;
    TEST_ASSERT_EQUAL_INT(ALE_DATA_GO_ON, ale_data_check(&s, &LIM, t, true, t));   /* first frame, late */
    for (int i = 0; i < 100; i++)
    {
        t += FRAME_GAP;
        TEST_ASSERT_EQUAL_INT(ALE_DATA_GO_ON, ale_data_check(&s, &LIM, t, i % 2, t));
    }
    int64_t last = t;
    TEST_ASSERT_EQUAL_INT(ALE_DATA_GO_ON, ale_data_check(&s, &LIM, last + IDLE_MS - 1, false, last));
    TEST_ASSERT_EQUAL_INT(ALE_DATA_END_IDLE, ale_data_check(&s, &LIM, last + IDLE_MS, false, last));
}

static void test_keyed_for_long_is_not_idle(void)
{
    int64_t t = UP_MS + 1000;
    TEST_ASSERT_EQUAL_INT(ALE_DATA_GO_ON, ale_data_check(&s, &LIM, t + 10 * IDLE_MS, true, t));
}

static void test_asked_end_waits_for_quiet(void)
{
    int64_t t = UP_MS + 1000;
    ale_data_check(&s, &LIM, t, true, t);
    s.end_asked = true;
    TEST_ASSERT_EQUAL_INT(ALE_DATA_GO_ON, ale_data_check(&s, &LIM, t + 1, true, t));  /* still sending */
    int64_t off = t + 2000;
    TEST_ASSERT_EQUAL_INT(ALE_DATA_GO_ON, ale_data_check(&s, &LIM, off + SETTLE_MS - 1, false, off));
    TEST_ASSERT_EQUAL_INT(ALE_DATA_END_ASKED, ale_data_check(&s, &LIM, off + SETTLE_MS, false, off));
}

static void test_asked_end_before_any_frame(void)
{
    s.end_asked = true;
    TEST_ASSERT_EQUAL_INT(ALE_DATA_GO_ON, ale_data_check(&s, &LIM, UP_MS + SETTLE_MS - 1, false, 0));
    TEST_ASSERT_EQUAL_INT(ALE_DATA_END_ASKED, ale_data_check(&s, &LIM, UP_MS + SETTLE_MS, false, 0));
}

static void test_keying_before_the_link_is_not_the_session(void)
{
    /* the caller's ALE handshake is ALE's own keying, but a frame of
     * someone else's just before the link must not count either */
    TEST_ASSERT_EQUAL_INT(ALE_DATA_END_NO_START,
                          ale_data_check(&s, &LIM, UP_MS + START_MS, false, UP_MS - 1));
}

/* A link is data when either side asked, or when the peer is one
 * ale:answer answers: its ^D may be lost (one word, sent once). */
static void test_handoff_is_data(void)
{
    TEST_ASSERT_TRUE(ale_handoff_is_data(true, false, false));
    TEST_ASSERT_TRUE(ale_handoff_is_data(false, true, false));
    TEST_ASSERT_TRUE(ale_handoff_is_data(false, false, true));
    TEST_ASSERT_FALSE(ale_handoff_is_data(false, false, false));
}

static void test_rade_required_only_for_rade_voice(void)
{
    TEST_ASSERT_TRUE(ale_requires_rade(WALE_TRAFFIC_RADE, false));
    TEST_ASSERT_TRUE(ale_requires_rade(WALE_TRAFFIC_NONE, true));
    TEST_ASSERT_FALSE(ale_requires_rade(WALE_TRAFFIC_NONE, false));
    TEST_ASSERT_FALSE(ale_requires_rade(WALE_TRAFFIC_VOICE, true));
    TEST_ASSERT_FALSE(ale_requires_rade(WALE_TRAFFIC_MERCURY, true));
    TEST_ASSERT_FALSE(ale_requires_rade(WALE_TRAFFIC_LQA, true));
}

static void test_voice_token(void)
{
    TEST_ASSERT_EQUAL_INT(ALE_AMD_VOICE_SSB, ale_amd_voice("^V:SSB"));
    TEST_ASSERT_EQUAL_INT(ALE_AMD_VOICE_RADE, ale_amd_voice("HELLO ^V:RADE"));
    TEST_ASSERT_EQUAL_INT(ALE_AMD_VOICE_SSB, ale_amd_voice("^V:FM"));     /* a mode we lack: SSB */
    TEST_ASSERT_EQUAL_INT(ALE_AMD_VOICE_NONE, ale_amd_voice("^D"));
    TEST_ASSERT_EQUAL_INT(ALE_AMD_VOICE_NONE, ale_amd_voice("V:SSB"));
    TEST_ASSERT_EQUAL_INT(ALE_AMD_VOICE_NONE, ale_amd_voice(""));
    TEST_ASSERT_EQUAL_INT(ALE_AMD_VOICE_NONE, ale_amd_voice(NULL));
}

#define BLOCK 1024                  /* the worker's feed block: 128 ms */
#define NOISE_AMPL 30               /* the radio's noise, peak */
#define SPEECH_AMPL 3000
#define AGC_NOISE_AMPL 2000         /* noise an AGC has brought up */
#define BLOCKS_PER_S 8              /* 7.8 */

static void fill(int16_t *pcm, int ampl)
{
    for (int i = 0; i < BLOCK; i++)
        pcm[i] = (int16_t) ((i % 2 ? 1 : -1) * ampl * ((i * 37) % 11) / 10);
}

/* Speech stands out of the noise; steady noise doesn't, however long. */
static void test_rx_activity(void)
{
    ale_rx_activity a = { 0 };
    int16_t noise[BLOCK], speech[BLOCK];
    fill(noise, NOISE_AMPL);
    fill(speech, SPEECH_AMPL);
    for (int i = 0; i < 500; i++)
        TEST_ASSERT_FALSE(ale_rx_activity_block(&a, noise, BLOCK));
    TEST_ASSERT_TRUE(ale_rx_activity_block(&a, speech, BLOCK));
    for (int i = 0; i < 30 * BLOCKS_PER_S; i++)     /* a long over is a signal to its end */
        TEST_ASSERT_TRUE(ale_rx_activity_block(&a, speech, BLOCK));
    TEST_ASSERT_FALSE(ale_rx_activity_block(&a, noise, BLOCK));
    TEST_ASSERT_FALSE(ale_rx_activity_block(&a, speech, 0));
}

/* The audio comes in pieces of any size: the levels are whole blocks'. */
static void test_rx_activity_pieces(void)
{
    ale_rx_activity a = { 0 };
    int16_t noise[BLOCK], speech[BLOCK];
    fill(noise, NOISE_AMPL);
    fill(speech, SPEECH_AMPL);
    for (int i = 0; i < 100; i++)
        for (int k = 0; k < BLOCK; k += BLOCK / 8)
            TEST_ASSERT_FALSE(ale_rx_activity_block(&a, noise + k, BLOCK / 8));
    for (int k = 0; k < BLOCK; k += BLOCK / 8)
        TEST_ASSERT_EQUAL(k == BLOCK - BLOCK / 8, ale_rx_activity_block(&a, speech + k, BLOCK / 8));
}

/* Noise through a rig's AGC after static crashes: every 6 s it drops 11 dB
 * and climbs back over 2.5 s. That is no signal; one 10 dB over it is. */
static void test_rx_activity_agc(void)
{
    ale_rx_activity a = { 0 };
    int16_t pcm[BLOCK];
    const int every = 6 * BLOCKS_PER_S, climb = 5 * BLOCKS_PER_S / 2;
    for (int i = 0; i < 120 * BLOCKS_PER_S; i++)
    {
        int since = i % every;
        double db = since < climb ? -11.0 * (climb - since) / climb : 0;
        fill(pcm, (int) (AGC_NOISE_AMPL * pow(10, db / 20)));
        bool active = ale_rx_activity_block(&a, pcm, BLOCK);
        if (i >= 20 * BLOCKS_PER_S)
            TEST_ASSERT_FALSE(active);
    }
    fill(pcm, (int) (AGC_NOISE_AMPL * 3.2));
    TEST_ASSERT_TRUE(ale_rx_activity_block(&a, pcm, BLOCK));
}

/* A RADEv2 link from its start to its end, as the worker goes through it. */
static void test_digital_voice_waits_for_the_radio(void)
{
    /* the called station links while its confirm is still on the radio */
    TEST_ASSERT_EQUAL(ALE_DV_KEEP, ale_dv_next(true, false, false, true));
    TEST_ASSERT_EQUAL(ALE_DV_SWITCH_ON, ale_dv_next(true, false, false, false));
    TEST_ASSERT_EQUAL(ALE_DV_KEEP, ale_dv_next(true, true, false, false));
    /* the termination: off before it is sent, and not on again under it */
    TEST_ASSERT_EQUAL(ALE_DV_SWITCH_OFF, ale_dv_next(true, true, true, false));
    TEST_ASSERT_EQUAL(ALE_DV_KEEP, ale_dv_next(true, false, true, false));
    TEST_ASSERT_EQUAL(ALE_DV_KEEP, ale_dv_next(true, false, false, true));
    TEST_ASSERT_EQUAL(ALE_DV_KEEP, ale_dv_next(false, false, false, false));
    /* the peer ended the link while the operator talks: off after the over */
    TEST_ASSERT_EQUAL(ALE_DV_KEEP, ale_dv_next(false, true, false, true));
    TEST_ASSERT_EQUAL(ALE_DV_SWITCH_OFF, ale_dv_next(false, true, false, false));
}

static void test_reasons(void)
{
    TEST_ASSERT_EQUAL_STRING("no data session started", ale_data_end_reason(ALE_DATA_END_NO_START));
    TEST_ASSERT_EQUAL_STRING("", ale_data_end_reason(ALE_DATA_GO_ON));
}

static void test_arq_receive_turn_and_disconnect(void)
{
    ale_data_session s;
    ale_data_begin(&s, UP_MS);
    ale_data_arq(&s, true, UP_MS + 1);
    int64_t end = UP_MS + START_MS + IDLE_MS;
    TEST_ASSERT_EQUAL_INT(ALE_DATA_GO_ON, ale_data_check(&s, &LIM, end, false, 0));
    ale_data_arq(&s, false, end);
    TEST_ASSERT_EQUAL_INT(ALE_DATA_GO_ON, ale_data_check(&s, &LIM, end + SETTLE_MS - 1, false, 0));
    TEST_ASSERT_EQUAL_INT(ALE_DATA_END_ASKED, ale_data_check(&s, &LIM, end + SETTLE_MS, false, 0));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_arq_receive_turn_and_disconnect);
    RUN_TEST(test_data_token_is_a_whole_word);
    RUN_TEST(test_amd_without_handoff);
    RUN_TEST(test_answer_list);
    RUN_TEST(test_no_session_ends_at_the_start_timeout);
    RUN_TEST(test_a_session_runs_then_ends_when_quiet);
    RUN_TEST(test_keyed_for_long_is_not_idle);
    RUN_TEST(test_asked_end_waits_for_quiet);
    RUN_TEST(test_asked_end_before_any_frame);
    RUN_TEST(test_keying_before_the_link_is_not_the_session);
    RUN_TEST(test_handoff_is_data);
    RUN_TEST(test_voice_token);
    RUN_TEST(test_rade_required_only_for_rade_voice);
    RUN_TEST(test_rx_activity);
    RUN_TEST(test_rx_activity_pieces);
    RUN_TEST(test_rx_activity_agc);
    RUN_TEST(test_digital_voice_waits_for_the_radio);
    RUN_TEST(test_reasons);
    return UNITY_END();
}
