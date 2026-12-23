/* Digital voice ON/OFF in each main:digital_voice_codec: RADEv2 is the
 * profile's digital_voice flag, D-STAR is the profile in MODE_DSTAR. */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>
#include <time.h>

#include "unity.h"
#include "radio.h"
#include "radio_backend.h"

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

/* the backend side as the sbitx does it: store the value */
static void stub_set_mode(radio *radio_h, uint16_t mode, uint32_t profile)
{
    radio_h->profiles[profile].mode = mode;
}

static void stub_set_digital_voice(radio *radio_h, bool dv, uint32_t profile)
{
    radio_h->profiles[profile].digital_voice = dv;
}

static bool stub_retune(radio *radio_h, uint32_t frequency, uint16_t mode)
{
    radio_h->profiles[radio_h->profile_active_idx].freq = frequency;
    radio_h->profiles[radio_h->profile_active_idx].mode = mode;
    return true;
}

static const radio_backend_ops stub_ops = {
    .name = "stub",
    .set_mode = stub_set_mode,
    .retune = stub_retune,
    .set_digital_voice = stub_set_digital_voice,
};

static radio radio_h;

static void setup(uint16_t codec)
{
    if (radio_h.cfg_user)
        iniparser_freedict(radio_h.cfg_user);
    if (radio_h.cfg_radio)
        iniparser_freedict(radio_h.cfg_radio);
    memset(&radio_h, 0, sizeof(radio_h));
    pthread_mutex_init(&radio_h.cfg_mutex, NULL);
    radio_h.cfg_user = dictionary_new(0);
    radio_h.cfg_radio = dictionary_new(0);
    iniparser_set(radio_h.cfg_radio, "main", NULL);
    iniparser_set(radio_h.cfg_user, "profile0", NULL);
    iniparser_set(radio_h.cfg_user, "profile1", NULL);
    radio_h.backend_kind = RADIO_BACKEND_HFSIGNALS;
    radio_h.backend_ops = &stub_ops;
    radio_h.digital_voice_codec = codec;
    radio_h.profiles_count = 2;
    radio_h.profiles[0].mode = MODE_USB;
    radio_h.profiles[1].mode = MODE_LSB;
    radio_h.profiles[1].dv_restore_mode = MODE_USB;
    radio_h.txrx_state = IN_RX;
}

static const char *user_key(const char *key)
{
    return iniparser_getstring(radio_h.cfg_user, key, "");
}

static void test_radev2(void)
{
    setup(DV_CODEC_RADEV2);
    TEST_ASSERT_TRUE(radio_backend_set_digital_voice(&radio_h, true, 1));
    TEST_ASSERT_TRUE(radio_h.profiles[1].digital_voice);
    TEST_ASSERT_EQUAL_INT64(MODE_LSB, radio_h.profiles[1].mode);
    TEST_ASSERT_TRUE(radio_backend_get_digital_voice(&radio_h, 1));
    TEST_ASSERT_EQUAL_STRING("1", user_key("profile1:digital_voice"));
    TEST_ASSERT_TRUE(radio_h.cfg_user_dirty);
    TEST_ASSERT_TRUE(radio_backend_set_digital_voice(&radio_h, false, 1));
    TEST_ASSERT_FALSE(radio_backend_get_digital_voice(&radio_h, 1));
    TEST_ASSERT_EQUAL_STRING("0", user_key("profile1:digital_voice"));
}

/* ALE switches digital voice off for its signals and on for a voice link: the
 * configuration keeps the operator's setting, in case radiod never gets to
 * put it back (a power cut). */
static void test_borrowed_is_not_saved(void)
{
    setup(DV_CODEC_RADEV2);
    TEST_ASSERT_TRUE(radio_backend_set_digital_voice(&radio_h, true, 1));
    radio_h.cfg_user_dirty = false;
    TEST_ASSERT_TRUE(radio_backend_borrow_digital_voice(&radio_h, false, 1));
    TEST_ASSERT_FALSE(radio_backend_get_digital_voice(&radio_h, 1));
    TEST_ASSERT_EQUAL_STRING("1", user_key("profile1:digital_voice"));
    TEST_ASSERT_TRUE(radio_backend_borrow_digital_voice(&radio_h, true, 0));
    TEST_ASSERT_TRUE(radio_backend_get_digital_voice(&radio_h, 0));
    TEST_ASSERT_EQUAL_STRING("", user_key("profile0:digital_voice"));
    TEST_ASSERT_FALSE(radio_h.cfg_user_dirty);

    radio_h.txrx_state = IN_TX;
    TEST_ASSERT_FALSE(radio_backend_borrow_digital_voice(&radio_h, false, 0));
    TEST_ASSERT_TRUE(radio_backend_get_digital_voice(&radio_h, 0));
}

static void test_borrowed_under_dstar(void)
{
    setup(DV_CODEC_DSTAR);
    for (uint32_t k = 0; k < radio_h.profiles_count; k++)
        TEST_ASSERT_TRUE(radio_backend_set_digital_voice(&radio_h, true, k));
    radio_h.cfg_user_dirty = false;
    /* profile 0 is the active one, 1 is not: each back in the mode it had */
    for (uint32_t k = 0; k < radio_h.profiles_count; k++)
    {
        TEST_ASSERT_TRUE(radio_backend_borrow_digital_voice(&radio_h, false, k));
        TEST_ASSERT_FALSE(radio_backend_get_digital_voice(&radio_h, k));
    }
    TEST_ASSERT_EQUAL_INT64(MODE_USB, radio_h.profiles[0].mode);
    TEST_ASSERT_EQUAL_INT64(MODE_LSB, radio_h.profiles[1].mode);
    TEST_ASSERT_EQUAL_STRING("USB", user_key("profile0:dv_restore_mode"));
    TEST_ASSERT_EQUAL_STRING("LSB", user_key("profile1:dv_restore_mode"));
    /* ON is RADEv2, which D-STAR is not */
    TEST_ASSERT_FALSE(radio_backend_borrow_digital_voice(&radio_h, true, 0));
    TEST_ASSERT_EQUAL_INT64(MODE_USB, radio_h.profiles[0].mode);
    TEST_ASSERT_FALSE(radio_h.cfg_user_dirty);
}

static void test_dstar_round_trip(void)
{
    setup(DV_CODEC_DSTAR);
    TEST_ASSERT_TRUE(radio_backend_set_digital_voice(&radio_h, true, 1));
    TEST_ASSERT_EQUAL_INT64(MODE_DSTAR, radio_h.profiles[1].mode);
    TEST_ASSERT_FALSE(radio_h.profiles[1].digital_voice);
    TEST_ASSERT_TRUE(radio_backend_get_digital_voice(&radio_h, 1));
    TEST_ASSERT_EQUAL_STRING("LSB", user_key("profile1:dv_restore_mode"));
    /* profile 0 is untouched */
    TEST_ASSERT_EQUAL_INT64(MODE_USB, radio_h.profiles[0].mode);
    TEST_ASSERT_FALSE(radio_backend_get_digital_voice(&radio_h, 0));

    TEST_ASSERT_TRUE(radio_backend_set_digital_voice(&radio_h, false, 1));
    TEST_ASSERT_EQUAL_INT64(MODE_LSB, radio_h.profiles[1].mode);
    TEST_ASSERT_FALSE(radio_backend_get_digital_voice(&radio_h, 1));
    TEST_ASSERT_EQUAL_STRING("", user_key("profile1:dv_restore_mode"));
}

static void test_refused_while_transmitting(void)
{
    setup(DV_CODEC_DSTAR);
    radio_h.txrx_state = IN_TX;
    TEST_ASSERT_FALSE(radio_backend_set_digital_voice(&radio_h, true, 1));
    TEST_ASSERT_EQUAL_INT64(MODE_LSB, radio_h.profiles[1].mode);
    /* asking for the state it is already in is not a change */
    TEST_ASSERT_TRUE(radio_backend_set_digital_voice(&radio_h, false, 1));
    TEST_ASSERT_FALSE(radio_backend_set_digital_voice_codec(&radio_h, DV_CODEC_RADEV2));
    TEST_ASSERT_EQUAL_INT64(DV_CODEC_DSTAR, radio_h.digital_voice_codec);
}

static void test_codec_switch_keeps_digital_voice(void)
{
    setup(DV_CODEC_RADEV2);
    TEST_ASSERT_TRUE(radio_backend_set_digital_voice(&radio_h, true, 1));
    TEST_ASSERT_TRUE(radio_backend_set_digital_voice_codec(&radio_h, DV_CODEC_DSTAR));
    TEST_ASSERT_EQUAL_INT64(MODE_DSTAR, radio_h.profiles[1].mode);
    TEST_ASSERT_FALSE(radio_h.profiles[1].digital_voice);
    TEST_ASSERT_TRUE(radio_backend_get_digital_voice(&radio_h, 1));
    TEST_ASSERT_FALSE(radio_backend_get_digital_voice(&radio_h, 0));
    TEST_ASSERT_EQUAL_STRING("DSTAR", iniparser_getstring(radio_h.cfg_radio, "main:digital_voice_codec", ""));

    TEST_ASSERT_TRUE(radio_backend_set_digital_voice_codec(&radio_h, DV_CODEC_RADEV2));
    TEST_ASSERT_EQUAL_INT64(MODE_LSB, radio_h.profiles[1].mode);
    TEST_ASSERT_TRUE(radio_h.profiles[1].digital_voice);
    TEST_ASSERT_TRUE(radio_backend_get_digital_voice(&radio_h, 1));
}

static void test_hamlib_has_no_dstar_digital_voice(void)
{
    setup(DV_CODEC_RADEV2);
    radio_h.backend_kind = RADIO_BACKEND_HAMLIB;
    TEST_ASSERT_FALSE(radio_backend_dv_codec_supported(&radio_h, DV_CODEC_DSTAR));
    TEST_ASSERT_FALSE(radio_backend_set_digital_voice_codec(&radio_h, DV_CODEC_DSTAR));
    TEST_ASSERT_EQUAL_INT64(DV_CODEC_RADEV2, radio_h.digital_voice_codec);
}

static void test_startup_carries_digital_voice(void)
{
    /* saved under RADEv2, started under DSTAR */
    setup(DV_CODEC_DSTAR);
    radio_h.profiles[1].digital_voice = true;
    cfg_carry_digital_voice(&radio_h);
    TEST_ASSERT_EQUAL_INT64(MODE_DSTAR, radio_h.profiles[1].mode);
    TEST_ASSERT_EQUAL_INT64(MODE_LSB, radio_h.profiles[1].dv_restore_mode);
    TEST_ASSERT_TRUE(radio_backend_get_digital_voice(&radio_h, 1));
    TEST_ASSERT_EQUAL_STRING("LSB", user_key("profile1:dv_restore_mode"));
    TEST_ASSERT_EQUAL_STRING("DSTAR", user_key("profile1:mode"));

    /* then started under RADEV2 again */
    radio_h.digital_voice_codec = DV_CODEC_RADEV2;
    cfg_carry_digital_voice(&radio_h);
    TEST_ASSERT_EQUAL_INT64(MODE_LSB, radio_h.profiles[1].mode);
    TEST_ASSERT_TRUE(radio_h.profiles[1].digital_voice);
    TEST_ASSERT_EQUAL_STRING("LSB", user_key("profile1:mode"));
    TEST_ASSERT_EQUAL_STRING("", user_key("profile1:dv_restore_mode"));

    /* DSTAR picked as a mode, not as digital voice, stays DSTAR */
    setup(DV_CODEC_RADEV2);
    radio_h.profiles[1].mode = MODE_DSTAR;
    cfg_carry_digital_voice(&radio_h);
    TEST_ASSERT_EQUAL_INT64(MODE_DSTAR, radio_h.profiles[1].mode);
    TEST_ASSERT_FALSE(radio_h.profiles[1].digital_voice);
}

void setUp(void) {}
void tearDown(void) {}

static void test_only_ale_can_switch_voice_during_a_call(void)
{
    setup(DV_CODEC_RADEV2);
    radio_h.owner = RADIO_OWNER_ALE_CHANNEL;
    TEST_ASSERT_FALSE(radio_backend_set_digital_voice(&radio_h, true, 1));
    TEST_ASSERT_FALSE(radio_backend_set_digital_voice_codec(&radio_h, DV_CODEC_DSTAR));
    TEST_ASSERT_TRUE(radio_backend_borrow_digital_voice(&radio_h, true, 1));
    TEST_ASSERT_TRUE(radio_backend_get_digital_voice(&radio_h, 1));
    TEST_ASSERT_FALSE(radio_h.cfg_user_dirty);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_radev2);
    RUN_TEST(test_only_ale_can_switch_voice_during_a_call);
    RUN_TEST(test_borrowed_is_not_saved);
    RUN_TEST(test_borrowed_under_dstar);
    RUN_TEST(test_dstar_round_trip);
    RUN_TEST(test_refused_while_transmitting);
    RUN_TEST(test_codec_switch_keeps_digital_voice);
    RUN_TEST(test_hamlib_has_no_dstar_digital_voice);
    RUN_TEST(test_startup_carries_digital_voice);
    return UNITY_END();
}
