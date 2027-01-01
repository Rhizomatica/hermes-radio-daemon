# tests/tests.mk - radiod's unit tests, included by the top-level Makefile
#
# One binary per unit, tests/<module>/test_<unit>.c, on Unity
# (tests/unity) with fff (tests/fff) for fakes: the same framework as
# mercury's tests.  Each binary links the sources it tests directly, so a
# test needs nothing installed beyond the daemon's own libraries.  Run from
# the top of the tree (fixtures are tests/fixtures/...):
#
#   make test                  build and run them all
#   make test SANITIZE=asan    under AddressSanitizer + UndefinedBehaviorSanitizer
#   make test SANITIZE=tsan    under ThreadSanitizer
#   make tests/dsp/test_mic_filter && ./tests/dsp/test_mic_filter
#
# Copyright (C) 2026 Rhizomatica
# SPDX-License-Identifier: GPL-3.0-or-later

UNITY_SRC = tests/unity/unity.c
# radiod's modules log through hermes_log (common/radiod_log.h): every test
# links the vendored copy. Nothing starts it, so what the code under test
# logs is dropped (hermes_log drops lines before hermes_log_init).
HERMES_LOG_SRC = vendor/hermes_log/hermes_log.c

SANITIZE ?=
ifeq ($(SANITIZE),asan)
SAN_FLAGS = -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer
else ifeq ($(SANITIZE),tsan)
SAN_FLAGS = -fsanitize=thread -fno-omit-frame-pointer
else ifneq ($(SANITIZE),)
$(error SANITIZE must be asan or tsan, not '$(SANITIZE)')
endif

TEST_CFLAGS = -O0 -g -Wall -Wextra -std=gnu11 -fstack-protector -pthread \
              -I. $(MODULE_INCLUDES) -I/usr/include/iniparser \
              -Itests -Itests/unity -Itests/fff -DUNITY_SUPPORT_64 -DUNITY_INCLUDE_DOUBLE \
              $(SAN_FLAGS)

# SANITIZE comes from the command line, which no prerequisite tracks: this
# stamp holds the value the binaries were built with and changes only with
# it, so switching rebuilds them instead of running stale ones.
TEST_STAMP := tests/.sanitize
ifneq ($(shell cat $(TEST_STAMP) 2>/dev/null),$(SANITIZE)-)
$(shell echo "$(SANITIZE)-" > $(TEST_STAMP))
endif

TEST_BINS = tests/radio/test_backend_selection tests/radio/test_compat_surface \
            tests/radio/test_controls tests/radio/test_dv_codec tests/radio/test_ptt_owner \
            tests/radio/test_profile_rules tests/radio/test_capture_channel tests/radio/test_tx_reserve tests/radio/test_media_play tests/radio/test_dv_playback tests/radio/test_cfg_ale \
            tests/hamlib/test_hamlib_ptt tests/hamlib/test_trx_v1 tests/hamlib/test_hamlib_conf \
            tests/control_interfaces/test_rig_server \
            tests/gui_interface/test_ui_hub tests/gui_interface/test_ws_server \
            tests/gui_interface/test_webrtc_sdp \
            tests/modem/test_rtp_audio tests/modem/test_modem_audio tests/modem/test_beacon \
            tests/modem/test_beacon_tx tests/modem/test_dec_beacon \
            tests/audioio/test_audio_bridge \
            tests/dsp/test_upsample2 tests/dsp/test_stream_resampler tests/dsp/test_mic_filter tests/dsp/test_fm_audio tests/dsp/test_band_clock tests/dsp/test_cessb tests/dsp/test_capture_levels \
            tests/dsp/test_digi_modes tests/dsp/test_digi_log tests/dsp/test_dstar_voice \
            tests/dsp/test_rade_voice tests/dsp/test_dstar_clock_cal tests/dsp/test_pskreporter tests/dsp/test_js8_frame tests/dsp/test_js8_rx tests/dsp/test_js8_msg tests/dsp/test_js8_decode tests/dsp/test_js8_recordings tests/dsp/test_js8_worker tests/dsp/test_js8_tx tests/dsp/test_radae_vocoder tests/dsp/test_rade_offset tests/dsp/test_radae_tail tests/dsp/test_drm \
            tests/sbitx/test_bfo tests/sbitx/test_sbitx_buffer tests/sbitx/test_tx_drain tests/sbitx/test_txcal tests/sbitx/test_sbitx_codec \
            tests/common/test_radiod_log tests/common/test_async_file \
            tests/gps/test_gps_track tests/utils/test_hf_channel tests/modem/test_ale_handoff tests/modem/test_ale_sounding tests/modem/test_wale_tables tests/modem/test_wale_tx tests/modem/test_wale_rx tests/modem/test_wale_link tests/modem/test_wale_audio
# The broadcast plane uses Mercury's codec (libmercury_host.a), so its tests
# need the submodule.  Added here: the test rule reads TEST_BINS as it is
# parsed.
ifeq ($(HAVE_MERCURY),1)
TEST_BINS += tests/modem/test_bcast_link tests/modem/test_bcast_host tests/modem/test_bcast_spool
endif
# The ALE receiver is PC-ALE's decoder: its test needs the submodule.
ifeq ($(HAVE_ALE),1)
TEST_BINS += tests/modem/test_ale_engine tests/modem/test_ale_handshake tests/modem/test_ale_survey tests/modem/test_ale_calls
endif
# Browser audio end to end, against a real libdatachannel peer: only where
# radiod itself builds with WebRTC.
ifeq ($(HAVE_WEBRTC),1)
TEST_BINS += tests/gui_interface/test_webrtc_loop
endif

$(TEST_BINS): $(UNITY_SRC) $(HERMES_LOG_SRC) tests/unity/unity.h tests/test_util.h $(TEST_STAMP)

# The sanitizers' runtime options: stack traces for UBSan, and TSan's
# suppressions for races inside libraries (tests/sanitizer-suppressions).
TEST_ENV = UBSAN_OPTIONS=print_stacktrace=1 \
           TSAN_OPTIONS="suppressions=$(CURDIR)/tests/sanitizer-suppressions/tsan.supp second_deadlock_stack=1"

# Every binary runs, failing or not; the target fails if any did.
test: $(TEST_BINS)
	@failed=""; \
	for t in $(TEST_BINS); do \
	    echo "== $$t"; \
	    $(TEST_ENV) ./$$t || failed="$$failed $$t"; \
	done; \
	if [ -n "$$failed" ]; then echo "FAILED:$$failed"; exit 1; fi; \
	echo "== all $(words $(TEST_BINS)) test binaries passed"

# The Go API layer's unit tests (api): the stub build, no C,
# under the race detector.
# -race needs a 48-bit address space; on a Raspberry Pi kernel (39-bit VMA)
# run "make go-test GO_TEST_FLAGS=".
GO_TEST_FLAGS ?= -race
go-test:
	cd api && go test $(GO_TEST_FLAGS) -count=1 ./...

# Integration tests (tests/integration, Go): the real radio_daemon on
# Hamlib's dummy rig, driven over its websocket, rigctl and (with mercury
# linked in) mercury's TNC ports.  Needs go; go.mod names the toolchain.
integration-test: radio_daemon
	cd tests/integration && RADIOD_BIN=$(CURDIR)/radio_daemon go test -count=1 ./...

# ── radio/ ──────────────────────────────────────────────────────
tests/radio/test_backend_selection: tests/radio/test_backend_selection.c common/cfg_utils.c common/cfg_utils.h \
                                    radio/radio_backend.c radio/tx_meter.c include/tx_meter.h radio/radio_backend.h radio/radio_daemon_core.h \
                                    hamlib/radio_hamlib.h radio/radio.h \
                                    tests/fixtures/backend-default.ini tests/fixtures/backend-zbitx.ini
	$(CC) $(TEST_CFLAGS) $< radio/tx_meter.c control_interfaces/rig_server.c radio/radio_controls.c control_interfaces/cat_server.c \
	      $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -liniparser -lpthread -lm

tests/radio/test_compat_surface: tests/radio/test_compat_surface.c control_interfaces/radio_shm.c control_interfaces/radio_shm.h radio/tx_meter.c include/tx_meter.h \
                                 radio/radio_pipeline.c radio/radio_pipeline.h radio/radio_backend.h radio/radio.h \
                                 sbitx/sbitx_meter.h utils/tx_meter_client.c utils/tx_meter_client.h \
                                 common/shm_utils.h include/sbitx_io.h include/radio_cmds.h
	$(CC) $(TEST_CFLAGS) $< radio/tx_meter.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lpthread

tests/radio/test_controls: tests/radio/test_controls.c radio/radio_controls.c radio/radio_controls.h \
                           radio/radio_backend.c radio/tx_meter.c include/tx_meter.h radio/radio_backend.h control_interfaces/cat_server.c \
                           control_interfaces/cat_server.h common/cfg_utils.c common/cfg_utils.h radio/radio.h
	$(CC) $(TEST_CFLAGS) $< radio/tx_meter.c control_interfaces/rig_server.c control_interfaces/cat_server.c \
	      $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -liniparser -lpthread -lm

tests/radio/test_capture_channel: tests/radio/test_capture_channel.c radio/radio_media.h
	$(CC) $(TEST_CFLAGS) $< $(UNITY_SRC) -o $@

tests/radio/test_media_play: tests/radio/test_media_play.c radio/media_play.h
	$(CC) $(TEST_CFLAGS) $< $(UNITY_SRC) -o $@

tests/radio/test_tx_reserve: tests/radio/test_tx_reserve.c radio/radio_media.h
	$(CC) $(TEST_CFLAGS) $< $(UNITY_SRC) -o $@

tests/radio/test_dv_playback: tests/radio/test_dv_playback.c radio/radio_media.c radio/radio_media.h radio/radio.h radio/tx_meter.c include/tx_meter.h \
                              audioio/audio_bridge.c audioio/audio_bridge.h dsp/rx_denoise.c
	$(CC) $(TEST_CFLAGS) -I/usr/include/csdr -ffunction-sections -fdata-sections $< radio/tx_meter.c audioio/audio_bridge.c \
	      dsp/rx_denoise.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -Wl,--gc-sections,--wrap=snd_pcm_writei,--wrap=usleep \
	      -lasound -lcsdr -lfftw3f -lspecbleach -lm

tests/radio/test_dv_codec: tests/radio/test_dv_codec.c common/cfg_utils.c common/cfg_utils.h \
                           radio/radio_backend.c radio/tx_meter.c include/tx_meter.h radio/radio_backend.h radio/radio.h
	$(CC) $(TEST_CFLAGS) $< radio/tx_meter.c control_interfaces/rig_server.c radio/radio_controls.c control_interfaces/cat_server.c \
	      $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -liniparser -lpthread -lm

tests/radio/test_cfg_ale: tests/radio/test_cfg_ale.c common/cfg_utils.c common/cfg_utils.h \
                          radio/radio_backend.c radio/tx_meter.c include/tx_meter.h radio/radio_backend.h radio/radio.h
	$(CC) $(TEST_CFLAGS) $< radio/tx_meter.c control_interfaces/rig_server.c radio/radio_controls.c control_interfaces/cat_server.c \
	      $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -liniparser -lpthread -lm

tests/radio/test_ptt_owner: tests/radio/test_ptt_owner.c common/cfg_utils.c common/cfg_utils.h \
                            api/radiod_api.c api/radiod_api.h api/radiod_api_attach.h \
                            radio/radio_backend.c radio/tx_meter.c include/tx_meter.h radio/radio_backend.h radio/radio_media.h radio/radio.h
	$(CC) $(TEST_CFLAGS) -ffunction-sections -fdata-sections $< radio/tx_meter.c api/radiod_api.c \
	      control_interfaces/rig_server.c radio/radio_controls.c control_interfaces/cat_server.c \
	      $(UNITY_SRC) $(HERMES_LOG_SRC) -Wl,--gc-sections -o $@ -liniparser -lpthread -lm

tests/radio/test_profile_rules: tests/radio/test_profile_rules.c radio/radio.h
	$(CC) $(TEST_CFLAGS) $< $(UNITY_SRC) -o $@

# ── hamlib/ ─────────────────────────────────────────────────────
tests/hamlib/test_hamlib_ptt: tests/hamlib/test_hamlib_ptt.c hamlib/radio_hamlib.c control_interfaces/rig_server.c radio/tx_meter.c include/tx_meter.h \
                              control_interfaces/rig_server.h radio/radio_controls.c radio/radio_backend.c \
                              radio/radio_backend.h common/cfg_utils.c radio/radio.h
	$(CC) $(TEST_CFLAGS) $< radio/tx_meter.c control_interfaces/rig_server.c control_interfaces/cat_server.c \
	      hamlib/trx_v1.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lhamlib -liniparser -lpthread -lm

tests/hamlib/test_trx_v1: tests/hamlib/test_trx_v1.c hamlib/trx_v1.c hamlib/trx_v1.h hamlib/radio_hamlib.c radio/tx_meter.c include/tx_meter.h \
                          control_interfaces/rig_server.c radio/radio_controls.c radio/radio_backend.c \
                          radio/radio_backend.h common/cfg_utils.c radio/radio.h
	$(CC) $(TEST_CFLAGS) $< radio/tx_meter.c control_interfaces/rig_server.c control_interfaces/cat_server.c \
	      $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lhamlib -liniparser -lpthread -lm

tests/hamlib/test_hamlib_conf: tests/hamlib/test_hamlib_conf.c hamlib/hamlib_conf.h
	$(CC) $(TEST_CFLAGS) $< $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@

# ── control_interfaces/ ─────────────────────────────────────────
tests/control_interfaces/test_rig_server: tests/control_interfaces/test_rig_server.c control_interfaces/rig_server.c \
                                          control_interfaces/rig_server.h radio/radio_controls.c \
                                          radio/radio_backend.c radio/tx_meter.c include/tx_meter.h common/cfg_utils.c radio/radio.h
	$(CC) $(TEST_CFLAGS) $< radio/tx_meter.c control_interfaces/rig_server.c control_interfaces/cat_server.c \
	      $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -liniparser -lpthread -lm

# ── gui_interface/ ──────────────────────────────────────────────
tests/gui_interface/test_ui_hub: tests/gui_interface/test_ui_hub.c gui_interface/ui_hub.c gui_interface/ui_hub.h
	$(CC) $(TEST_CFLAGS) $< gui_interface/ui_hub.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lpthread

tests/gui_interface/test_webrtc_sdp: tests/gui_interface/test_webrtc_sdp.c gui_interface/webrtc/webrtc_sdp.c \
                                    gui_interface/webrtc/webrtc_sdp.h
	$(CC) $(TEST_CFLAGS) $< gui_interface/webrtc/webrtc_sdp.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@

tests/gui_interface/test_webrtc_loop: tests/gui_interface/test_webrtc_loop.c gui_interface/webrtc/radio_webrtc.c \
                                     gui_interface/webrtc/radio_webrtc.h gui_interface/webrtc/webrtc_sdp.c
	$(CC) $(TEST_CFLAGS) -DHAVE_WEBRTC=1 $(WEBRTC_CFLAGS) $< gui_interface/webrtc/radio_webrtc.c \
	    gui_interface/webrtc/webrtc_sdp.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ $(WEBRTC_LIBS) -lm

WS_SERVER_SRCS = gui_interface/websocket/ws_server.c gui_interface/websocket/ws_frame.c \
                 gui_interface/websocket/ws_crypto.c gui_interface/websocket/ws_tls.c
tests/gui_interface/test_ws_server: tests/gui_interface/test_ws_server.c $(WS_SERVER_SRCS) \
                                    gui_interface/websocket/ws_server.h
	$(CC) $(TEST_CFLAGS) -DWS_HAVE_OPENSSL=1 -Igui_interface $< $(WS_SERVER_SRCS) $(UNITY_SRC) $(HERMES_LOG_SRC) \
	      -o $@ -lssl -lcrypto -lpthread

# ── modem/ ──────────────────────────────────────────────────────
BCAST_TEST_FLAGS = -I$(MERCURY_DIR)/datalink_broadcast
tests/modem/test_bcast_link: tests/modem/test_bcast_link.c modem/bcast_link.c modem/bcast_link.h \
                             modem/beacon.c modem/beacon.h $(MERCURY_LIBS)
	$(CC) $(TEST_CFLAGS) $(BCAST_TEST_FLAGS) $< modem/bcast_link.c modem/beacon.c $(UNITY_SRC) \
	      $(HERMES_LOG_SRC) $(MERCURY_LIBS) $(MERCURY_LDFLAGS) -o $@ -lpthread -lm
tests/modem/test_bcast_host: tests/modem/test_bcast_host.c modem/bcast_link.c modem/bcast_link.h \
                             $(MERCURY_LIBS)
	$(CC) $(TEST_CFLAGS) $(BCAST_TEST_FLAGS) $< modem/bcast_link.c $(UNITY_SRC) \
	      $(HERMES_LOG_SRC) $(MERCURY_LIBS) $(MERCURY_LDFLAGS) -o $@ -lpthread -lm
tests/modem/test_bcast_spool: tests/modem/test_bcast_spool.c modem/bcast_spool.c modem/bcast_spool.h \
                              modem/bcast_link.c modem/bcast_link.h $(MERCURY_LIBS)
	$(CC) $(TEST_CFLAGS) $(BCAST_TEST_FLAGS) $< modem/bcast_spool.c modem/bcast_link.c $(UNITY_SRC) \
	      $(HERMES_LOG_SRC) $(MERCURY_LIBS) $(MERCURY_LDFLAGS) -o $@ -lpthread -lm
tests/modem/test_beacon_tx: tests/modem/test_beacon_tx.c modem/beacon_tx.c modem/beacon_tx.h \
                            modem/beacon.c modem/beacon.h dsp/digi_log.c dsp/digi_log.h \
                            gps/gps_track.c gps/gps_track.h
	$(CC) $(TEST_CFLAGS) -Idsp -Igps $< modem/beacon_tx.c modem/beacon.c dsp/digi_log.c gps/gps_track.c \
	      $(UNITY_SRC) \
	      $(HERMES_LOG_SRC) -o $@ -lpthread -lm -liniparser

# The handler, built to drop into the test's own directory.
DEC_BEACON_TEST_DIR = $(CURDIR)/tests/modem/dec_beacon.drop
DEC_BEACON_TEST_FLAGS = -DBEACON_DROP_DIR='"$(DEC_BEACON_TEST_DIR)"'
tests/modem/dec_beacon_t: handlers/dec_beacon.c modem/beacon.c modem/beacon.h
	$(CC) $(TEST_CFLAGS) $(DEC_BEACON_TEST_FLAGS) -Imodem handlers/dec_beacon.c modem/beacon.c -o $@
tests/modem/test_dec_beacon: tests/modem/test_dec_beacon.c tests/modem/dec_beacon_t modem/beacon.c modem/beacon.h
	$(CC) $(TEST_CFLAGS) $(DEC_BEACON_TEST_FLAGS) -DDEC_BEACON_BIN='"$(CURDIR)/tests/modem/dec_beacon_t"' \
	      $< modem/beacon.c $(UNITY_SRC) -o $@

tests/modem/test_beacon: tests/modem/test_beacon.c modem/beacon.c modem/beacon.h
	$(CC) $(TEST_CFLAGS) $< modem/beacon.c $(UNITY_SRC) -o $@

tests/modem/test_rtp_audio: tests/modem/test_rtp_audio.c modem/rtp_audio.c modem/rtp_audio.h \
                            modem/modem_audio.c modem/modem_audio.h modem/modem_clock.h radio/radio.h
	$(CC) $(TEST_CFLAGS) $< modem/rtp_audio.c modem/modem_audio.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lpthread -lm

# C++ (the engine and PC-ALE) under the same sanitizer as the test.
tests/modem/test_ale_handshake: tests/modem/test_ale_handshake.c $(ALE_SRCS) modem/ale_engine.h modem/wale_history.hpp radio/wale_rank.h
	$(CC) $(TEST_CFLAGS) -c $< -o $@.o
	$(CC) $(TEST_CFLAGS) -c $(UNITY_SRC) -o $@.unity.o
	$(CXX) -O1 -g -std=c++17 -w $(SAN_FLAGS) -pthread $(ALE_CXXFLAGS_INC) \
	    $@.o $@.unity.o $(ALE_SRCS) -o $@ -lm
	rm -f $@.o $@.unity.o

tests/modem/test_ale_engine: tests/modem/test_ale_engine.c $(ALE_SRCS) modem/ale_engine.h modem/wale_history.hpp radio/wale_rank.h
	$(CC) $(TEST_CFLAGS) -c $< -o $@.o
	$(CC) $(TEST_CFLAGS) -c $(UNITY_SRC) -o $@.unity.o
	$(CXX) -O1 -g -std=c++17 -Wall $(SAN_FLAGS) -pthread $(ALE_CXXFLAGS_INC) \
	    $@.o $@.unity.o $(ALE_SRCS) -o $@ -lm
	rm -f $@.o $@.unity.o

tests/modem/test_modem_audio: tests/modem/test_modem_audio.c modem/modem_audio.c modem/modem_audio.h modem/modem_clock.h radio/radio.h
	$(CC) $(TEST_CFLAGS) $< modem/modem_audio.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lpthread -lm

# ── audioio/ ────────────────────────────────────────────────────
tests/audioio/test_audio_bridge: tests/audioio/test_audio_bridge.c audioio/audio_bridge.c audioio/audio_bridge.h radio/radio_media.h radio/radio.h \
                                 dsp/rx_denoise.c dsp/rx_denoise.h
	$(CC) $(TEST_CFLAGS) -I/usr/include/csdr $< audioio/audio_bridge.c dsp/rx_denoise.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ \
	    -lcsdr -lfftw3f -lspecbleach -lm

# ── dsp/ ────────────────────────────────────────────────────────
tests/dsp/test_upsample2: tests/dsp/test_upsample2.c dsp/upsample2.c dsp/upsample2.h
	$(CC) $(TEST_CFLAGS) -I/usr/include/csdr $< dsp/upsample2.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lcsdr -lfftw3f -lm

tests/dsp/test_stream_resampler: tests/dsp/test_stream_resampler.c dsp/stream_resampler.c dsp/stream_resampler.h
	$(CC) $(TEST_CFLAGS) -I/usr/include/csdr $< dsp/stream_resampler.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lcsdr -lfftw3f -lm

tests/dsp/test_band_clock: tests/dsp/test_band_clock.c dsp/band_clock.c dsp/band_clock.h
	$(CC) $(TEST_CFLAGS) -Idsp $< dsp/band_clock.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lpthread -lm

tests/modem/test_ale_survey: tests/modem/test_ale_survey.c modem/ale_survey.c modem/ale_survey.h radio/scan_meter.h radio/wale_rank.h
	$(CC) $(TEST_CFLAGS) $< modem/ale_survey.c $(UNITY_SRC) -lfftw3 -lm -o $@

tests/modem/test_ale_sounding: tests/modem/test_ale_sounding.c modem/ale_sounding.c modem/ale_sounding.h modem/ale_engine.h
	$(CC) $(TEST_CFLAGS) -Imodem $< modem/ale_sounding.c $(UNITY_SRC) -o $@

tests/modem/test_ale_calls: tests/modem/test_ale_calls.c modem/ale_link.c modem/ale_link.h modem/ale_handoff.c modem/ale_survey.c modem/wale_link.h radio/station_call.h
	$(CC) $(TEST_CFLAGS) -ffunction-sections -fdata-sections $< modem/ale_handoff.c modem/ale_survey.c $(UNITY_SRC) $(HERMES_LOG_SRC) -Wl,--gc-sections -lm -o $@

tests/modem/test_ale_handoff: tests/modem/test_ale_handoff.c modem/ale_handoff.c modem/ale_handoff.h modem/wale_pdu.h
	$(CC) $(TEST_CFLAGS) -Imodem $< modem/ale_handoff.c $(UNITY_SRC) -o $@ -lm

tests/modem/test_wale_tables: tests/modem/test_wale_tables.c modem/wale_tables.c modem/wale_tables.h
	$(CC) $(TEST_CFLAGS) -Imodem $< modem/wale_tables.c $(UNITY_SRC) -o $@

tests/modem/test_wale_tx: tests/modem/test_wale_tx.c modem/wale_tx.c modem/wale_tx.h modem/wale_tables.c modem/wale_tables.h
	$(CC) $(TEST_CFLAGS) -Imodem $< modem/wale_tx.c modem/wale_tables.c $(UNITY_SRC) -lm -o $@

tests/modem/test_wale_rx: tests/modem/test_wale_rx.c modem/wale_rx.c modem/wale_rx.h modem/wale_pdu.c modem/wale_pdu.h modem/wale_tx.c modem/wale_tx.h modem/wale_tables.c modem/wale_tables.h utils/hf_channel.c utils/hf_channel.h
	$(CC) $(TEST_CFLAGS) -Imodem -Iutils $< modem/wale_rx.c modem/wale_pdu.c modem/wale_tx.c modem/wale_tables.c utils/hf_channel.c $(UNITY_SRC) -lm -o $@

tests/modem/test_wale_link: tests/modem/test_wale_link.c modem/wale_link.c modem/wale_link.h modem/wale_pdu.c modem/wale_pdu.h modem/wale_tx.c modem/wale_tx.h modem/wale_rx.h modem/wale_tables.c modem/wale_tables.h
	$(CC) $(TEST_CFLAGS) -Imodem $< modem/wale_link.c modem/wale_pdu.c modem/wale_tx.c modem/wale_tables.c $(UNITY_SRC) -lm -o $@

tests/modem/test_wale_audio: tests/modem/test_wale_audio.c radio/radio.h modem/wale_link.c modem/wale_link.h modem/wale_audio.c modem/wale_audio.h modem/wale_rx.c modem/wale_rx.h modem/wale_pdu.c modem/wale_pdu.h modem/wale_tx.c modem/wale_tx.h modem/wale_tables.c modem/wale_tables.h
	$(CC) $(TEST_CFLAGS) -Imodem $< modem/wale_link.c modem/wale_audio.c modem/wale_rx.c modem/wale_pdu.c modem/wale_tx.c modem/wale_tables.c $(UNITY_SRC) -lm -o $@

tests/utils/test_hf_channel: tests/utils/test_hf_channel.c utils/hf_channel.c utils/hf_channel.h
	$(CC) $(TEST_CFLAGS) -Iutils $< utils/hf_channel.c $(UNITY_SRC) -o $@ -lm

tests/dsp/test_cessb: tests/dsp/test_cessb.c dsp/cessb.c dsp/cessb.h
	$(CC) $(TEST_CFLAGS) -Idsp $< dsp/cessb.c $(UNITY_SRC) -o $@ -lfftw3 -lm

tests/dsp/test_capture_levels: tests/dsp/test_capture_levels.c dsp/capture_levels.c dsp/capture_levels.h
	$(CC) $(TEST_CFLAGS) -Idsp $< dsp/capture_levels.c $(UNITY_SRC) -o $@ -lm

tests/dsp/test_fm_audio: tests/dsp/test_fm_audio.c dsp/fm_audio.c dsp/fm_audio.h
	$(CC) $(TEST_CFLAGS) -Idsp -I/usr/include/csdr $< dsp/fm_audio.c $(UNITY_SRC) -o $@ -lcsdr -lfftw3f -lm

tests/dsp/test_mic_filter: tests/dsp/test_mic_filter.c dsp/mic_filter.c dsp/mic_filter.h
	$(CC) $(TEST_CFLAGS) -Idsp $< dsp/mic_filter.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lm

tests/dsp/test_digi_modes: tests/dsp/test_digi_modes.c dsp/stream_resampler.c dsp/sbitx_cw.c dsp/sbitx_cw.h \
                           dsp/sbitx_rtty.c dsp/sbitx_rtty.h dsp/tone_scan.c dsp/tone_scan.h \
                           dsp/sbitx_ft8.c dsp/sbitx_ft8.h dsp/ft8_js8.c dsp/ft8_js8.h dsp/ft8_subtract.c dsp/ft8_subtract.h \
                           dsp/digi_log.c dsp/digi_log.h dsp/band_clock.c dsp/band_clock.h \
                           $(FT8_TEST_SRCS) $(FT8_TEST_LIBS) $(MM_FSK_SRCS)
	$(CC) $(TEST_CFLAGS) -w -I/usr/include/csdr -Idsp $(FT8_LIB_CPPFLAGS) $(MM_FSK_CPPFLAGS) \
	      $< dsp/stream_resampler.c dsp/sbitx_cw.c dsp/sbitx_rtty.c dsp/tone_scan.c dsp/sbitx_ft8.c dsp/ft8_js8.c dsp/ft8_subtract.c dsp/digi_log.c dsp/band_clock.c \
	      $(FT8_TEST_SRCS) $(MM_FSK_SRCS) $(FT8_TEST_LIBS) $(UNITY_SRC) $(HERMES_LOG_SRC) \
	      -o $@ -lcsdr -lfftw3f -lfftw3 -lpthread -lm

# Not a test: counts what the FT8 decoder finds in a recording (ft8_bench.c),
# to compare decoder changes on real audio.  make ft8-bench
tests/dsp/ft8_bench: tests/dsp/ft8_bench.c dsp/stream_resampler.c dsp/sbitx_ft8.c dsp/sbitx_ft8.h \
                     dsp/ft8_js8.c dsp/ft8_js8.h dsp/ft8_subtract.c dsp/ft8_subtract.h \
                     dsp/digi_log.c dsp/digi_log.h dsp/band_clock.c dsp/band_clock.h $(FT8_TEST_SRCS) $(FT8_TEST_LIBS)
	$(CC) -O2 -g -std=gnu11 -pthread -w $(filter -I%,$(TEST_CFLAGS)) -Idsp -I/usr/include/csdr \
	      $(FT8_LIB_CPPFLAGS) $< dsp/stream_resampler.c dsp/sbitx_ft8.c dsp/ft8_js8.c dsp/ft8_subtract.c dsp/digi_log.c dsp/band_clock.c \
	      $(FT8_TEST_SRCS) $(FT8_TEST_LIBS) $(HERMES_LOG_SRC) -o $@ -lcsdr -lfftw3f -lfftw3 -lpthread -lm

.PHONY: ft8-bench
ft8-bench: tests/dsp/ft8_bench

# The logger: mercury's hermes_log (vendor/hermes_log) as core.ini sets it up.
tests/common/test_radiod_log: tests/common/test_radiod_log.c common/radiod_log.c common/radiod_log.h \
                              $(HERMES_LOG_SRC) vendor/hermes_log/hermes_log.h
	$(CC) $(TEST_CFLAGS) $< common/radiod_log.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lpthread

tests/common/test_async_file: tests/common/test_async_file.c common/async_file.c common/async_file.h
	$(CC) $(TEST_CFLAGS) $< common/async_file.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lpthread

tests/dsp/test_digi_log: tests/dsp/test_digi_log.c dsp/digi_log.c dsp/digi_log.h
	$(CC) $(TEST_CFLAGS) -Idsp $< dsp/digi_log.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lpthread -lm

# DREAM=/path/to/dream also runs the loop through a real Dream
tests/dsp/test_drm: tests/dsp/test_drm.c dsp/dream_proc.c dsp/dream_proc.h dsp/sbitx_drm.c dsp/sbitx_drm.h common/async_file.c common/async_file.h
	$(CC) $(TEST_CFLAGS) -Idsp -Icommon $< dsp/dream_proc.c dsp/sbitx_drm.c common/async_file.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lpthread -lm

tests/dsp/test_dstar_voice: tests/dsp/test_dstar_voice.c dsp/dstar_voice.c dsp/dstar_voice.h \
                            dsp/voice_crypto.c dsp/voice_crypto.h dsp/sbitx_dstar.c dsp/sbitx_dstar.h
	$(CC) $(TEST_CFLAGS) -Idsp $< dsp/dstar_voice.c dsp/voice_crypto.c dsp/sbitx_dstar.c \
	      $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lmbe-neo -lcrypto -lm

tests/dsp/test_rade_voice: tests/dsp/test_rade_voice.c dsp/rade_voice.c dsp/rade_voice.h \
                           dsp/voice_crypto.c dsp/voice_crypto.h
	$(CC) $(TEST_CFLAGS) -Idsp $< dsp/rade_voice.c dsp/voice_crypto.c \
	      $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lcrypto -lm

tests/dsp/test_dstar_clock_cal: tests/dsp/test_dstar_clock_cal.c dsp/dstar_clock_cal.c dsp/dstar_clock_cal.h
	$(CC) $(TEST_CFLAGS) $< dsp/dstar_clock_cal.c $(UNITY_SRC) -o $@ -lm

tests/dsp/test_pskreporter: tests/dsp/test_pskreporter.c dsp/pskreporter_ipfix.c dsp/pskreporter_ipfix.h
	$(CC) $(TEST_CFLAGS) $< dsp/pskreporter_ipfix.c $(UNITY_SRC) -o $@ -lm

tests/dsp/test_js8_frame: tests/dsp/test_js8_frame.c dsp/js8_frame.c dsp/js8_frame.h dsp/js8_ldpc_tables.h
	$(CC) $(TEST_CFLAGS) $< dsp/js8_frame.c $(UNITY_SRC) -o $@ -lm

tests/dsp/test_js8_msg: tests/dsp/test_js8_msg.c dsp/js8_msg.c dsp/js8_msg.h dsp/js8_frame.c dsp/js8_frame.h dsp/js8_jsc_words.h
	$(CC) $(TEST_CFLAGS) $< dsp/js8_msg.c dsp/js8_frame.c $(UNITY_SRC) -o $@ -lpthread -lm

tests/dsp/test_js8_decode: tests/dsp/test_js8_decode.c dsp/js8_decode.c dsp/js8_decode.h dsp/js8_rx.c dsp/ft8_subtract.c dsp/ft8_subtract.h \
                           dsp/js8_msg.c dsp/js8_frame.c dsp/digi_log.c dsp/digi_log.h dsp/band_clock.c dsp/band_clock.h \
                           $(FT8_TEST_SRCS) $(FT8_TEST_LIBS)
	$(CC) $(TEST_CFLAGS) -w -Idsp $(FT8_LIB_CPPFLAGS) $< dsp/js8_decode.c dsp/js8_rx.c dsp/js8_msg.c dsp/ft8_subtract.c \
	      dsp/js8_frame.c dsp/digi_log.c dsp/band_clock.c $(FT8_TEST_SRCS) $(FT8_TEST_LIBS) $(UNITY_SRC) $(HERMES_LOG_SRC) \
	      -o $@ -lpthread -lm

tests/dsp/test_js8_recordings: tests/dsp/test_js8_recordings.c dsp/js8_rx.c dsp/js8_msg.c dsp/js8_frame.c dsp/ft8_subtract.c dsp/ft8_subtract.h \
                              dsp/js8_jsc_words.h tests/fixtures/js8/A_1_4.wav tests/fixtures/js8/A_2_9.wav \
                              tests/fixtures/js8/A_2_1.wav tests/fixtures/js8/E_1_1.wav $(FT8_TEST_SRCS) $(FT8_TEST_LIBS)
	$(CC) $(TEST_CFLAGS) -w -Idsp $(FT8_LIB_CPPFLAGS) $< dsp/js8_rx.c dsp/js8_msg.c dsp/js8_frame.c dsp/ft8_subtract.c \
	      $(FT8_TEST_SRCS) $(FT8_TEST_LIBS) $(UNITY_SRC) -o $@ -lpthread -lm

tests/dsp/test_js8_worker: tests/dsp/test_js8_worker.c dsp/js8_worker.c dsp/js8_worker.h dsp/js8_decode.c dsp/ft8_subtract.c dsp/ft8_subtract.h \
                           dsp/js8_rx.c dsp/js8_msg.c dsp/js8_frame.c dsp/digi_log.c dsp/band_clock.c dsp/band_clock.h tests/fixtures/js8/E_1_1.wav \
                           $(FT8_TEST_SRCS) $(FT8_TEST_LIBS)
	$(CC) $(TEST_CFLAGS) -w -Idsp -Iradio $(FT8_LIB_CPPFLAGS) $< dsp/js8_worker.c dsp/js8_decode.c dsp/js8_rx.c dsp/ft8_subtract.c \
	      dsp/js8_msg.c dsp/js8_frame.c dsp/digi_log.c dsp/band_clock.c $(FT8_TEST_SRCS) $(FT8_TEST_LIBS) $(UNITY_SRC) \
	      $(HERMES_LOG_SRC) -o $@ -lpthread -lm

tests/gps/test_gps_track: tests/gps/test_gps_track.c gps/gps_track.c gps/gps_track.h
	$(CC) $(TEST_CFLAGS) $< gps/gps_track.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lpthread -lm

tests/dsp/test_js8_tx: tests/dsp/test_js8_tx.c dsp/js8_tx.c dsp/js8_tx.h dsp/js8_msg.c dsp/js8_rx.c dsp/js8_frame.c \
                       dsp/ft8_subtract.c dsp/js8_jsc_words.h $(FT8_TEST_SRCS) $(FT8_TEST_LIBS)
	$(CC) $(TEST_CFLAGS) -w -Idsp $(FT8_LIB_CPPFLAGS) $< dsp/js8_tx.c dsp/js8_msg.c dsp/js8_rx.c dsp/js8_frame.c \
	      dsp/ft8_subtract.c $(FT8_TEST_SRCS) $(FT8_TEST_LIBS) $(UNITY_SRC) -o $@ -lpthread -lm

tests/dsp/test_js8_rx: tests/dsp/test_js8_rx.c dsp/js8_rx.c dsp/js8_rx.h dsp/js8_frame.c dsp/js8_frame.h dsp/ft8_subtract.c dsp/ft8_subtract.h \
                       $(FT8_TEST_SRCS) $(FT8_TEST_LIBS)
	$(CC) $(TEST_CFLAGS) -w -Idsp $(FT8_LIB_CPPFLAGS) $< dsp/js8_rx.c dsp/js8_frame.c dsp/ft8_subtract.c \
	      $(FT8_TEST_SRCS) $(FT8_TEST_LIBS) $(UNITY_SRC) -o $@ -lpthread -lm

# Links the daemon's own objects: the Opus subset needs its per-object flags.
tests/dsp/test_rade_offset: tests/dsp/test_rade_offset.c dsp/radae_vocoder.o $(RADE_C_EMBED_OBJS) $(OPUS_DNN_OBJS)
	$(CC) $(TEST_CFLAGS) $(RADE_C_EMBED_CPPFLAGS) $(OPUS_DNN_CPPFLAGS) -Idsp $< dsp/radae_vocoder.o $(RADE_C_EMBED_OBJS) $(OPUS_DNN_OBJS) $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lpthread -lm

tests/dsp/test_radae_tail: tests/dsp/test_radae_tail.c dsp/sbitx_radae.o dsp/radae_vocoder.o dsp/rade_voice.o dsp/voice_crypto.o $(RADE_C_EMBED_OBJS) $(OPUS_DNN_OBJS)
	$(CC) $(TEST_CFLAGS) -Idsp -Isbitx $< dsp/sbitx_radae.o dsp/radae_vocoder.o dsp/rade_voice.o dsp/voice_crypto.o \
	      $(RADE_C_EMBED_OBJS) $(OPUS_DNN_OBJS) $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lpthread -lcrypto -lm

tests/dsp/test_radae_vocoder: tests/dsp/test_radae_vocoder.c dsp/radae_vocoder.h dsp/radae_vocoder.o $(OPUS_DNN_OBJS)
	$(CC) $(TEST_CFLAGS) $< dsp/radae_vocoder.o $(OPUS_DNN_OBJS) $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lm

# ── sbitx/ ──────────────────────────────────────────────────────
tests/sbitx/test_tx_drain: tests/sbitx/test_tx_drain.c sbitx/sbitx_tx_drain.h sbitx/sbitx_meter.h \
                           radio/tx_meter.c include/tx_meter.h radio/radio.h
	$(CC) $(TEST_CFLAGS) $< radio/tx_meter.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ \
	      -Wl,--wrap=clock_gettime,--wrap=usleep -lpthread -lm

tests/sbitx/test_txcal: tests/sbitx/test_txcal.c sbitx/sbitx_txcal.c sbitx/sbitx_txcal.h \
                       common/cfg_utils.c common/cfg_utils.h radio/radio_backend.c radio/tx_meter.c include/tx_meter.h radio/radio.h config/core.ini \
                       tests/fixtures/tx-bands-old.ini tests/fixtures/tx-bands-calibrated.ini
	$(CC) $(TEST_CFLAGS) $< radio/tx_meter.c sbitx/sbitx_txcal.c control_interfaces/rig_server.c radio/radio_controls.c \
	      control_interfaces/cat_server.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -liniparser -lpthread -lm

tests/sbitx/test_sbitx_buffer: tests/sbitx/test_sbitx_buffer.c sbitx/sbitx_buffer.c sbitx/sbitx_buffer.h \
                               sbitx/ring_buffer.c sbitx/ring_buffer.h
	$(CC) $(TEST_CFLAGS) -Isbitx $< $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lpthread

tests/sbitx/test_sbitx_codec: tests/sbitx/test_sbitx_codec.c sbitx/sbitx_codec.c sbitx/sbitx_codec.h sbitx/sbitx_alsa.h
	$(CC) $(TEST_CFLAGS) -Ivendor/hermes_log -Icommon -Iradio -Isbitx $< sbitx/sbitx_codec.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lpthread

tests/sbitx/test_bfo: tests/sbitx/test_bfo.c sbitx/sbitx_tuning.c sbitx/sbitx_core.h sbitx/sbitx_si5351.h radio/radio.h
	$(CC) $(TEST_CFLAGS) -Isbitx $< sbitx/sbitx_tuning.c $(UNITY_SRC) $(HERMES_LOG_SRC) -o $@ -lpthread
