/*
 * sBitx RADEv2 Digital Voice Integration
 *
 * Copyright (C) 2024-2025 Rhizomatica
 * Author: Rafael Diniz <rafael@rhizomatica.org>
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3, or (at your option)
 * any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this software; see the file COPYING.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street,
 * Boston, MA 02110-1301, USA.
 *
 * RADEv2 - Radio Autoencoder Version 2, entirely in-process: speech <->
 * features with the LPCNet feature extractor and FARGAN vocoder
 * (radae_vocoder.c, vendor/opus_dnn), features <-> modem signal with the
 * RADE V2 encoder/decoder (vendor/rade_c).
 *
 * main:rade_encrypt scrambles the overs this station sends (dsp/rade_voice.h:
 * the keyed latent mixing, the aux carriers' signalling, and the clipper that
 * takes the scrambled signal back to RADE's PAPR). Every over received goes
 * through the receiver's side of it, which unscrambles with the voice key
 * and mutes encrypted overs it cannot decrypt.
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rade_api.h"
#include "radae_vocoder.h"
#include "rade_voice.h"
#include "sbitx_core.h"
#include "sbitx_radae.h"

#include "radiod_log.h"

#define LOG_C "radae"
/* Enable verbose debug logging when RADAE_DEBUG env var is set to 1 or true */
static int radae_debug = 0;

bool radae_is_debug(void) { return radae_debug != 0; }

// Helper macros for circular buffer operations
#define BUFFER_SIZE(write_idx, read_idx, max_size) \
    (((write_idx) - (read_idx) + (max_size)) % (max_size))

#define BUFFER_FREE(write_idx, read_idx, max_size) \
    ((max_size) - 1 - BUFFER_SIZE(write_idx, read_idx, max_size))

#define RADAE_TX_COMP_CAPACITY       1024
#define RADAE_TX_FEATURE_CAPACITY    256   /* floats per rade_tx() call, at most */
/* A signal lost this long ends an over that sent no end-of-over frame */
#define RADAE_RX_OVER_LOST_S         2

#if RADAE_FRAME_SIZE != RADAE_VOCODER_FRAME
#error "RADAE_FRAME_SIZE must be the vocoder's 10 ms frame"
#endif

// Sample-rate instrumentation: accumulates counts and prints once per second to
// stderr when radae_debug is on. `tag` is a literal string identifying the
// measurement point, `units` is a literal string naming what `n` counts
// (e.g. "samp", "csamp", "B"), `expect` is the nominal rate shown alongside
// the measured one so drift is obvious at a glance.
#define RADAE_RATE_LOG(tag, units, n, expect) do {                             \
    if (radae_debug) {                                                         \
        static uint64_t _st_count = 0;                                         \
        static uint64_t _st_calls = 0;                                         \
        static struct timespec _st_t0 = {0, 0};                                \
        struct timespec _st_now;                                               \
        clock_gettime(CLOCK_MONOTONIC, &_st_now);                              \
        if (_st_t0.tv_sec == 0 && _st_t0.tv_nsec == 0) _st_t0 = _st_now;       \
        _st_count += (uint64_t)(n);                                            \
        _st_calls += 1;                                                        \
        double _st_dt = (_st_now.tv_sec  - _st_t0.tv_sec) +                    \
                        (_st_now.tv_nsec - _st_t0.tv_nsec) / 1e9;              \
        if (_st_dt >= 1.0) {                                                   \
            HLOGD(LOG_C,                                                       \
                "RADAE rate [%s]: %.0f %s/s (%.1f call/s, expect %s)",         \
                (tag), (double)_st_count/_st_dt, (units),                      \
                (double)_st_calls/_st_dt, (expect));                           \
            _st_count = 0;                                                     \
            _st_calls = 0;                                                     \
            _st_t0    = _st_now;                                               \
        }                                                                      \
    }                                                                          \
} while (0)

// TX thread: speech -> features (LPCNet) -> RADEv2 TX -> modem IQ.
static void *radae_tx_thread(void *arg);

_Static_assert(RADE_VOICE_NC == RADE_V2_NC && RADE_VOICE_NS == RADE_V2_NS &&
               RADE_VOICE_LATENT == RADE_V2_LATENT_DIM && RADE_VOICE_NAUX == RADE_V2_NAUX &&
               sizeof(RADE_COMP) == 2 * sizeof(float), "rade_voice.h: RADE V2 layout");

static void radae_tx_hook(void *user, rade_v2_hook_frame *f)
{
    rade_voice_tx_frame((rade_voice_tx *) user, f->z, (float *) f->aux);
}

static void radae_rx_hook(void *user, rade_v2_hook_frame *f)
{
    rade_voice_rx *r = (rade_voice_rx *) user + f->pos;     /* one for each carrier position */
    rade_voice_rx_proof(r, f->clear ? RADE_VC_PROVEN_CLEAR : RADE_VC_UNPROVEN);
    f->align = rade_voice_rx_symbol(r, f->z, (const float *) f->aux, f->sym);
    f->enc   = r->enc_seen;
}

static void radae_rx_over_reset(rade_voice_rx vrx[RADE_V2_NPOS])
{
    for (int i = 0; i < RADE_V2_NPOS; i++)
        rade_voice_rx_reset(&vrx[i]);
}

// RX thread: modem IQ -> RADEv2 RX -> features -> speech (FARGAN).
static void *radae_rx_thread(void *arg);

static void tx_store_modem_iq(radae_context *ctx, const RADE_COMP *samples, int n_complex)
{
    if (!ctx || !samples || n_complex <= 0)
        return;

    pthread_mutex_lock(&ctx->tx_mutex);

    /* A stop/rekey while the encoder was working invalidates its output. */
    if (!ctx->tx_running || ctx->tx_reset_requested) {
        pthread_mutex_unlock(&ctx->tx_mutex);
        return;
    }
    int free_complex = BUFFER_FREE(ctx->tx_modem_buffer_write_idx,
                                   ctx->tx_modem_buffer_read_idx,
                                   RADAE_MODEM_BUFFER_SIZE * 2) / 2;
    int to_write = (n_complex < free_complex) ? n_complex : free_complex;

    for (int i = 0; i < to_write; i++) {
        ctx->tx_modem_buffer[ctx->tx_modem_buffer_write_idx] = samples[i].real;
        ctx->tx_modem_buffer_write_idx = (ctx->tx_modem_buffer_write_idx + 1) % (RADAE_MODEM_BUFFER_SIZE * 2);
        ctx->tx_modem_buffer[ctx->tx_modem_buffer_write_idx] = samples[i].imag;
        ctx->tx_modem_buffer_write_idx = (ctx->tx_modem_buffer_write_idx + 1) % (RADAE_MODEM_BUFFER_SIZE * 2);
    }

    pthread_mutex_unlock(&ctx->tx_mutex);

    RADAE_RATE_LOG("tx_out ctx->radio", "csamp", to_write, "8000 csamp/s");
}

static void rx_store_speech_pcm(radae_context *ctx, const int16_t *pcm_samples, int n_samples)
{
    if (!ctx || !pcm_samples || n_samples <= 0)
        return;

    pthread_mutex_lock(&ctx->rx_mutex);

    int free_space = BUFFER_FREE(ctx->rx_speech_buffer_write_idx,
                                 ctx->rx_speech_buffer_read_idx,
                                 RADAE_SPEECH_BUFFER_SIZE);
    int to_write = (n_samples < free_space) ? n_samples : free_space;

    for (int i = 0; i < to_write; i++) {
        ctx->rx_speech_buffer[ctx->rx_speech_buffer_write_idx] = (float)pcm_samples[i] / 32768.0f;
        ctx->rx_speech_buffer_write_idx = (ctx->rx_speech_buffer_write_idx + 1) % RADAE_SPEECH_BUFFER_SIZE;
    }

    pthread_mutex_unlock(&ctx->rx_mutex);

    RADAE_RATE_LOG("rx_out ctx->radio", "samp", to_write, "16000 samp/s");
}

static struct rade *radae_open_tx_session(void)
{
    int flags = radae_debug ? 0 : RADE_VERBOSE_0;
    struct rade *tx_rade = rade_open(RADAE_MODEL_NAME, RADE_MODE_V2 | flags);

    if (!tx_rade)
        HLOGE(LOG_C, "RADAE TX: failed to open vendored C encoder");
    return tx_rade;
}

static struct rade *radae_open_rx_session(void)
{
    int flags = radae_debug ? 0 : RADE_VERBOSE_0;
    struct rade *rx_rade = rade_open(RADAE_MODEL_NAME, RADE_MODE_V2 | flags);

    if (!rx_rade)
        HLOGE(LOG_C, "RADAE RX: failed to open vendored C decoder");
    return rx_rade;
}

static bool radae_reset_tx_session(struct rade **tx_rade)
{
    if (*tx_rade)
        rade_close(*tx_rade);
    *tx_rade = radae_open_tx_session();
    return *tx_rade != NULL;
}

static bool radae_reset_rx_session(struct rade **rx_rade)
{
    if (*rx_rade)
        rade_close(*rx_rade);
    *rx_rade = radae_open_rx_session();
    return *rx_rade != NULL;
}

bool radae_init(radae_context *ctx, radio *radio_h)
{
    memset(ctx, 0, sizeof(radae_context));

    ctx->radio_h = radio_h;

    pthread_mutex_init(&ctx->tx_mutex, NULL);
    pthread_mutex_init(&ctx->rx_mutex, NULL);
    pthread_cond_init(&ctx->tx_cond, NULL);
    pthread_cond_init(&ctx->rx_cond, NULL);

    ctx->tx_speech_buffer = (float *)calloc(RADAE_SPEECH_BUFFER_SIZE, sizeof(float));
    if (!ctx->tx_speech_buffer) {
        HLOGE(LOG_C, "Failed to allocate TX speech buffer");
        goto cleanup_mutex;
    }

    ctx->tx_modem_buffer = (float *)calloc(RADAE_MODEM_BUFFER_SIZE * 2, sizeof(float));
    if (!ctx->tx_modem_buffer) {
        HLOGE(LOG_C, "Failed to allocate TX modem buffer");
        goto cleanup_tx_speech;
    }

    ctx->rx_modem_buffer = (float *)calloc(RADAE_MODEM_BUFFER_SIZE * 2, sizeof(float));
    if (!ctx->rx_modem_buffer) {
        HLOGE(LOG_C, "Failed to allocate RX modem buffer");
        goto cleanup_tx_modem;
    }

    ctx->rx_speech_buffer = (float *)calloc(RADAE_SPEECH_BUFFER_SIZE, sizeof(float));
    if (!ctx->rx_speech_buffer) {
        HLOGE(LOG_C, "Failed to allocate RX speech buffer");
        goto cleanup_rx_modem;
    }

    char *dbg = getenv("RADAE_DEBUG");
    if (dbg && (strcmp(dbg, "1") == 0 || dbg[0] == 't' || dbg[0] == 'T')) {
        radae_debug = 1;
        HLOGI(LOG_C, "debug logging enabled");
    }

    rade_initialize();

    ctx->tx_running = false;
    ctx->tx_eoo_only = false;
    ctx->tx_eoo_pending = false;
    ctx->tx_reset_requested = true;
    ctx->rx_running = false;
    ctx->rx_reset_requested = false;
    ctx->shutdown_requested = false;
    ctx->initialized = true;

    if (pthread_create(&ctx->tx_thread, NULL, radae_tx_thread, ctx) != 0) {
        HLOGE(LOG_C, "Failed to create TX thread");
        goto cleanup_rade;
    }

    HLOGI(LOG_C, "Initialized (in-process LPCNet/FARGAN + RADEv2)");
    return true;

cleanup_rade:
    ctx->initialized = false;
    rade_finalize();
    free(ctx->rx_speech_buffer);
cleanup_rx_modem:
    free(ctx->rx_modem_buffer);
cleanup_tx_modem:
    free(ctx->tx_modem_buffer);
cleanup_tx_speech:
    free(ctx->tx_speech_buffer);
cleanup_mutex:
    pthread_mutex_destroy(&ctx->tx_mutex);
    pthread_mutex_destroy(&ctx->rx_mutex);
    pthread_cond_destroy(&ctx->tx_cond);
    pthread_cond_destroy(&ctx->rx_cond);
    return false;
}

void radae_shutdown(radae_context *ctx)
{
    if (!ctx->initialized)
        return;

    ctx->shutdown_requested = true;
    radae_tx_stop(ctx);
    radae_rx_stop(ctx);

    pthread_cond_signal(&ctx->tx_cond);
    pthread_join(ctx->tx_thread, NULL);

    pthread_mutex_destroy(&ctx->tx_mutex);
    pthread_mutex_destroy(&ctx->rx_mutex);
    pthread_cond_destroy(&ctx->tx_cond);
    pthread_cond_destroy(&ctx->rx_cond);

    free(ctx->tx_speech_buffer);
    free(ctx->tx_modem_buffer);
    free(ctx->rx_modem_buffer);
    free(ctx->rx_speech_buffer);

    ctx->initialized = false;
    rade_finalize();
    HLOGI(LOG_C, "Shutdown complete");
}

bool radae_tx_start(radae_context *ctx)
{
    if (!ctx->initialized || ctx->tx_running)
        return false;

    pthread_mutex_lock(&ctx->tx_mutex);
    ctx->tx_speech_buffer_write_idx = 0;
    ctx->tx_speech_buffer_read_idx = 0;
    ctx->tx_modem_buffer_write_idx = 0;
    ctx->tx_modem_buffer_read_idx = 0;
    ctx->tx_eoo_only = false;
    ctx->tx_eoo_pending = false;
    ctx->tx_reset_requested = true;
    ctx->tx_running = true;
    pthread_cond_signal(&ctx->tx_cond);
    pthread_mutex_unlock(&ctx->tx_mutex);

    HLOGI(LOG_C, "RADAE TX: flow enabled");
    return true;
}

void radae_tx_stop(radae_context *ctx)
{
    if (!ctx->tx_running)
        return;

    pthread_mutex_lock(&ctx->tx_mutex);
    ctx->tx_eoo_only = false;
    ctx->tx_eoo_pending = false;
    ctx->tx_running = false;
    pthread_cond_signal(&ctx->tx_cond);
    pthread_mutex_unlock(&ctx->tx_mutex);
    HLOGW(LOG_C, "RADAE TX: flow disabled");
}

bool radae_tx_emit_eoo(radae_context *ctx)
{
    if (!ctx || !ctx->initialized || !ctx->tx_running)
        return false;

    pthread_mutex_lock(&ctx->tx_mutex);
    ctx->tx_speech_buffer_read_idx = ctx->tx_speech_buffer_write_idx;
    ctx->tx_eoo_only = true;
    ctx->tx_eoo_pending = true;
    pthread_cond_signal(&ctx->tx_cond);
    pthread_mutex_unlock(&ctx->tx_mutex);

    if (radae_debug)
        HLOGI(LOG_C, "RADAE TX: EOO requested (queued for in-process encoder)");
    return true;
}

bool radae_tx_finish(radae_context *ctx)
{
    if (!ctx || !ctx->initialized)
        return false;
    pthread_mutex_lock(&ctx->tx_mutex);
    bool active = ctx->tx_running;
    if (active && !ctx->tx_eoo_only) {
        ctx->tx_eoo_pending = true;
        pthread_cond_signal(&ctx->tx_cond);
    }
    pthread_mutex_unlock(&ctx->tx_mutex);
    return active;
}

bool radae_tx_drained(radae_context *ctx)
{
    if (!ctx || !ctx->initialized)
        return true;

    pthread_mutex_lock(&ctx->tx_mutex);
    bool drained = !ctx->tx_eoo_pending &&
                   BUFFER_SIZE(ctx->tx_modem_buffer_write_idx,
                               ctx->tx_modem_buffer_read_idx,
                               RADAE_MODEM_BUFFER_SIZE * 2) == 0;
    pthread_mutex_unlock(&ctx->tx_mutex);
    return drained;
}

bool radae_rx_start(radae_context *ctx)
{
    if (!ctx->initialized || ctx->rx_running)
        return false;

    ctx->rx_running = true;
    ctx->rx_reset_requested = false;
    ctx->rx_modem_buffer_write_idx = 0;
    ctx->rx_modem_buffer_read_idx = 0;
    ctx->rx_speech_buffer_write_idx = 0;
    ctx->rx_speech_buffer_read_idx = 0;

    if (pthread_create(&ctx->rx_thread, NULL, radae_rx_thread, ctx) != 0) {
        HLOGE(LOG_C, "Failed to create RX thread");
        ctx->rx_running = false;
        return false;
    }

    HLOGI(LOG_C, "RADAE RX: Started");
    return true;
}

void radae_rx_stop(radae_context *ctx)
{
    if (!ctx->rx_running)
        return;

    ctx->rx_running = false;
    pthread_cond_signal(&ctx->rx_cond);
    pthread_join(ctx->rx_thread, NULL);

    HLOGI(LOG_C, "RADAE RX: Stopped");
}

void radae_rx_flush(radae_context *ctx)
{
    if (!ctx)
        return;

    pthread_mutex_lock(&ctx->rx_mutex);
    ctx->rx_modem_buffer_write_idx = 0;
    ctx->rx_modem_buffer_read_idx = 0;
    ctx->rx_speech_buffer_write_idx = 0;
    ctx->rx_speech_buffer_read_idx = 0;
    ctx->rx_reset_requested = true;
    pthread_cond_signal(&ctx->rx_cond);
    pthread_mutex_unlock(&ctx->rx_mutex);
}

int radae_tx_write_speech(radae_context *ctx, const float *samples, int n_samples)
{
    if (!ctx->tx_running || ctx->tx_eoo_only || !samples || n_samples <= 0)
        return 0;

    pthread_mutex_lock(&ctx->tx_mutex);

    if (!ctx->tx_running || ctx->tx_eoo_only || ctx->tx_eoo_pending) {
        pthread_mutex_unlock(&ctx->tx_mutex);
        return 0;
    }
    int free_space = BUFFER_FREE(ctx->tx_speech_buffer_write_idx,
                                 ctx->tx_speech_buffer_read_idx,
                                 RADAE_SPEECH_BUFFER_SIZE);
    int to_write = (n_samples < free_space) ? n_samples : free_space;

    for (int i = 0; i < to_write; i++) {
        ctx->tx_speech_buffer[ctx->tx_speech_buffer_write_idx] = samples[i];
        ctx->tx_speech_buffer_write_idx = (ctx->tx_speech_buffer_write_idx + 1) % RADAE_SPEECH_BUFFER_SIZE;
    }

    pthread_cond_signal(&ctx->tx_cond);
    pthread_mutex_unlock(&ctx->tx_mutex);

    RADAE_RATE_LOG("tx_in  radio->ctx", "samp", to_write, "16000 samp/s");
    return to_write;
}

int radae_tx_read_modem_iq(radae_context *ctx, float *iq_samples, int max_samples)
{
    if (!ctx->tx_running || !iq_samples || max_samples <= 0)
        return 0;

    pthread_mutex_lock(&ctx->tx_mutex);

    int available = BUFFER_SIZE(ctx->tx_modem_buffer_write_idx,
                                ctx->tx_modem_buffer_read_idx,
                                RADAE_MODEM_BUFFER_SIZE * 2) / 2;
    int to_read = (max_samples < available) ? max_samples : available;

    for (int i = 0; i < to_read * 2; i++) {
        iq_samples[i] = ctx->tx_modem_buffer[ctx->tx_modem_buffer_read_idx];
        ctx->tx_modem_buffer_read_idx = (ctx->tx_modem_buffer_read_idx + 1) % (RADAE_MODEM_BUFFER_SIZE * 2);
    }

    pthread_mutex_unlock(&ctx->tx_mutex);

    RADAE_RATE_LOG("tx_out ctx->radio", "csamp", to_read, "8000 csamp/s");
    return to_read;
}

int radae_rx_write_modem_iq(radae_context *ctx, const float *iq_samples, int n_samples)
{
    if (!ctx->rx_running || !iq_samples || n_samples <= 0)
        return 0;

    pthread_mutex_lock(&ctx->rx_mutex);

    int free_space = BUFFER_FREE(ctx->rx_modem_buffer_write_idx,
                                 ctx->rx_modem_buffer_read_idx,
                                 RADAE_MODEM_BUFFER_SIZE * 2) / 2;
    int to_write = (n_samples < free_space) ? n_samples : free_space;

    for (int i = 0; i < to_write * 2; i++) {
        ctx->rx_modem_buffer[ctx->rx_modem_buffer_write_idx] = iq_samples[i];
        ctx->rx_modem_buffer_write_idx = (ctx->rx_modem_buffer_write_idx + 1) % (RADAE_MODEM_BUFFER_SIZE * 2);
    }

    pthread_cond_signal(&ctx->rx_cond);
    pthread_mutex_unlock(&ctx->rx_mutex);

    RADAE_RATE_LOG("rx_in  radio->ctx", "csamp", to_write, "8000 csamp/s");
    return to_write;
}

int radae_rx_read_speech(radae_context *ctx, float *samples, int max_samples)
{
    if (!ctx->rx_running || !samples || max_samples <= 0)
        return 0;

    pthread_mutex_lock(&ctx->rx_mutex);

    int available = BUFFER_SIZE(ctx->rx_speech_buffer_write_idx,
                                ctx->rx_speech_buffer_read_idx,
                                RADAE_SPEECH_BUFFER_SIZE);
    int to_read = (max_samples < available) ? max_samples : available;

    for (int i = 0; i < to_read; i++) {
        samples[i] = ctx->rx_speech_buffer[ctx->rx_speech_buffer_read_idx];
        ctx->rx_speech_buffer_read_idx = (ctx->rx_speech_buffer_read_idx + 1) % RADAE_SPEECH_BUFFER_SIZE;
    }

    pthread_mutex_unlock(&ctx->rx_mutex);

    RADAE_RATE_LOG("rx_out ctx->radio", "samp", to_read, "16000 samp/s");
    return to_read;
}

static void *radae_tx_thread(void *arg)
{
    radae_context *ctx = (radae_context *)arg;
    struct rade *tx_rade = NULL;
    radae_analysis *analysis = NULL;
    RADE_COMP tx_out[RADAE_TX_COMP_CAPACITY];
    float features[RADAE_TX_FEATURE_CAPACITY];
    int n_features = 0;             /* floats collected for the next rade_tx() */
    int features_per_tx = 0;
    int16_t pcm_buffer[RADAE_FRAME_SIZE];
    float speech_buffer[RADAE_FRAME_SIZE];
    bool session_ready = false;
    static rade_voice_tx vtx;          /* this over's scrambling, if any */
    static rade_voice_clip clip;

    analysis = radae_analysis_new();
    if (!analysis) {
        HLOGE(LOG_C, "RADAE TX: cannot allocate the LPCNet feature extractor");
        goto cleanup;
    }

    tx_rade = radae_open_tx_session();
    if (!tx_rade)
        goto cleanup;
    if (rade_n_tx_eoo_out(tx_rade) > RADAE_TX_COMP_CAPACITY) {
        HLOGI(LOG_C, "RADAE TX: output buffer too small for EOO frame");
        goto cleanup;
    }
    features_per_tx = rade_n_features_in_out(tx_rade);
    if (features_per_tx > RADAE_TX_FEATURE_CAPACITY || features_per_tx % RADAE_VOCODER_FEATURES) {
        HLOGI(LOG_C, "RADAE TX: unexpected feature payload of %d floats", features_per_tx);
        goto cleanup;
    }

    HLOGI(LOG_C, "RADAE TX: in-process LPCNet + RADEv2 encoder ready");

    while (!ctx->shutdown_requested) {
        if (!ctx->tx_running) {
            n_features = 0;
            session_ready = false;
            pthread_mutex_lock(&ctx->tx_mutex);
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 50 * 1000 * 1000;
            if (ts.tv_nsec >= 1000000000) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&ctx->tx_cond, &ctx->tx_mutex, &ts);
            pthread_mutex_unlock(&ctx->tx_mutex);
            continue;
        }

        bool reset = atomic_exchange(&ctx->tx_reset_requested, false);
        if (!session_ready || reset) {
            if (!radae_reset_tx_session(&tx_rade))
                break;
            /* A new over is a new stream: start the feature extractor afresh. */
            radae_analysis_reset(analysis);
            bool enc = ctx->radio_h->rade_encrypt != 0;
            if (!rade_voice_tx_begin(&vtx, enc, 1.0f))
                HLOGE(LOG_C, "RADAE TX: rade_encrypt is on but no voice key is loaded -- "
                             "sending silence, not clear voice");
            if (vtx.encrypt || vtx.fail_closed)
                rade_set_latent_hook(tx_rade, radae_tx_hook, &vtx);
            rade_voice_clip_reset(&clip);
            if (vtx.encrypt)
                HLOGI(LOG_C, "RADAE TX: encrypted over");
            n_features = 0;
            session_ready = true;
        }

        pthread_mutex_lock(&ctx->tx_mutex);
        if (ctx->tx_reset_requested || !ctx->tx_running) {
            pthread_mutex_unlock(&ctx->tx_mutex);
            continue;
        }
        bool finish = ctx->tx_eoo_pending;
        bool empty = ctx->tx_speech_buffer_read_idx == ctx->tx_speech_buffer_write_idx;
        bool emit_eoo = finish && (ctx->tx_eoo_only || (empty && !n_features));
        if (emit_eoo)
            ctx->tx_eoo_only = true;
        bool eoo_only = ctx->tx_eoo_only;
        pthread_mutex_unlock(&ctx->tx_mutex);

        if (emit_eoo) {
            n_features = 0;
            int n_out = rade_tx_eoo(tx_rade, tx_out);
            if (n_out > 0 && vtx.encrypt)
                rade_voice_clip_run(&clip, (float *) tx_out, n_out);
            if (n_out > 0)
                tx_store_modem_iq(ctx, tx_out, n_out);
            if (vtx.encrypt) {
                /* the clipper's filters still hold the end of the EOO */
                RADE_COMP tail[RADE_VOICE_CLIP_DELAY];
                memset(tail, 0, sizeof(tail));
                rade_voice_clip_run(&clip, (float *) tail, RADE_VOICE_CLIP_DELAY);
                tx_store_modem_iq(ctx, tail, RADE_VOICE_CLIP_DELAY);
            }
            /* Clear the request only once the frame is queued, so
             * radae_tx_drained() cannot see "nothing pending, buffer
             * empty" in between and let PTT drop before it is sent. */
            pthread_mutex_lock(&ctx->tx_mutex);
            if (!ctx->tx_reset_requested)
                ctx->tx_eoo_pending = false;
            pthread_mutex_unlock(&ctx->tx_mutex);
            continue;
        }

        if (eoo_only) {
            n_features = 0;
            struct timespec slp = {0, 10 * 1000 * 1000};
            nanosleep(&slp, NULL);
            continue;
        }

        bool have_frame = false;

        pthread_mutex_lock(&ctx->tx_mutex);
        int available = BUFFER_SIZE(ctx->tx_speech_buffer_write_idx,
                                    ctx->tx_speech_buffer_read_idx,
                                    RADAE_SPEECH_BUFFER_SIZE);
        if (ctx->tx_reset_requested || !ctx->tx_running) {
            pthread_mutex_unlock(&ctx->tx_mutex);
            continue;
        }
        if (available >= RADAE_FRAME_SIZE || finish) {
            int take = available < RADAE_FRAME_SIZE ? available : RADAE_FRAME_SIZE;
            if (take < RADAE_FRAME_SIZE)
                memset(speech_buffer + take, 0, (RADAE_FRAME_SIZE - take) * sizeof(float));
            for (int i = 0; i < take; i++) {
                speech_buffer[i] = ctx->tx_speech_buffer[ctx->tx_speech_buffer_read_idx];
                ctx->tx_speech_buffer_read_idx = (ctx->tx_speech_buffer_read_idx + 1) % RADAE_SPEECH_BUFFER_SIZE;
            }
            have_frame = true;
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 10 * 1000 * 1000;
            if (ts.tv_nsec >= 1000000000) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&ctx->tx_cond, &ctx->tx_mutex, &ts);
        }
        pthread_mutex_unlock(&ctx->tx_mutex);

        if (!have_frame)
            continue;

        for (int i = 0; i < RADAE_FRAME_SIZE; i++) {
            float smp = speech_buffer[i] * 32767.0f;
            if (smp > 32767.0f)
                smp = 32767.0f;
            if (smp < -32768.0f)
                smp = -32768.0f;
            pcm_buffer[i] = (int16_t)smp;
        }
        radae_analysis_frame(analysis, pcm_buffer, &features[n_features]);
        n_features += RADAE_VOCODER_FEATURES;
        RADAE_RATE_LOG("tx_lpcnet", "samp", RADAE_FRAME_SIZE, "16000 samp/s");

        if (n_features == features_per_tx) {
            int n_out = rade_tx(tx_rade, tx_out, features);
            if (n_out > 0 && vtx.encrypt)
                rade_voice_clip_run(&clip, (float *) tx_out, n_out);
            if (n_out > 0)
                tx_store_modem_iq(ctx, tx_out, n_out);
            n_features = 0;
        }
    }

cleanup:
    radae_analysis_free(analysis);
    if (tx_rade)
        rade_close(tx_rade);
    HLOGE(LOG_C, "RADAE TX: Thread exiting");
    return NULL;
}

/* Speech decoded while the receiver still checks the carriers, or whether the
 * over is encrypted. If it turns out clear, it is played: the over is heard
 * from its first words, that much later. Otherwise it is dropped. */
/* The receiver needs some 0.4 s of a signal to find it. What it is given while
 * it looks is kept, and decoded again once it knows the timing. */
#define RADAE_RX_BACK_BLOCKS 15             /* blocks of one symbol: 0.3 s; more brings noise in */
#define RADAE_RX_BACK_SYMBOL 160            /* modem samples, as rade_nin() is out of sync */

typedef struct {
    RADE_COMP iq[RADAE_RX_BACK_BLOCKS][RADAE_RX_BACK_SYMBOL];
    int n;                                  /* blocks kept */
    int next;                               /* where the next one goes */
    int left;                               /* samples still to decode again */
} radae_rx_back;

static void radae_rx_back_keep(radae_rx_back *b, const RADE_COMP *iq, int n)
{
    if (n != RADAE_RX_BACK_SYMBOL) {
        b->n = 0;
        return;
    }
    memcpy(b->iq[b->next], iq, sizeof(b->iq[0]));
    b->next = (b->next + 1) % RADAE_RX_BACK_BLOCKS;
    if (b->n < RADAE_RX_BACK_BLOCKS)
        b->n++;
}

/* The next samples to decode again, up to n of them. */
static int radae_rx_back_take(radae_rx_back *b, RADE_COMP *iq, int n)
{
    const int all = RADAE_RX_BACK_BLOCKS * RADAE_RX_BACK_SYMBOL;
    const RADE_COMP *ring = b->iq[0];
    int at = (b->next * RADAE_RX_BACK_SYMBOL + all - b->left) % all;

    if (n > b->left)
        n = b->left;
    for (int i = 0; i < n; i++)
        iq[i] = ring[(at + i) % all];
    b->left -= n;
    return n;
}

/* An encrypted over is unscrambled from its first message on, which takes
 * 1.04 s to come. The modem samples since the lock are kept until then, with
 * the receiver's state at the lock, and decoded again with the over's nonce.
 * There is time for the second one, 1.04 s later, as a weak signal often
 * takes. Longer is not worth the delay: the over is then heard from there. */
#define RADAE_RX_AGAIN_SAMPLES (RADE_MODEM_SAMPLE_RATE * 12 / 5)    /* 2.4 s */

typedef struct {
    void *state;                            /* of the receiver, at the lock */
    RADE_COMP iq[RADAE_RX_AGAIN_SAMPLES];
    int  n;                                 /* samples kept */
    int  at;                                /* the next to decode again, n: none */
    bool open;                              /* keeping: no message so far */
} radae_rx_again;

static void radae_rx_again_keep(radae_rx_again *a, const RADE_COMP *iq, int n)
{
    if (a->n + n > RADAE_RX_AGAIN_SAMPLES)
        a->open = false;
    if (!a->open)
        return;
    memcpy(a->iq + a->n, iq, (size_t) n * sizeof(*iq));
    a->n += n;
    a->at = a->n;
}

static void radae_rx_again_drop(radae_rx_again *a)
{
    a->n = a->at = 0;
    a->open = false;
}

static int radae_rx_again_take(radae_rx_again *a, RADE_COMP *iq, int n)
{
    if (n > a->n - a->at)
        n = a->n - a->at;
    memcpy(iq, a->iq + a->at, (size_t) n * sizeof(*iq));
    a->at += n;
    return n;
}

#define RADAE_RX_HOLD_FRAMES  150     /* vocoder frames of 10 ms: 1.5 s, the oldest go first */
#define RADAE_RX_HOLD_DATA    0.5f    /* the data symbol (+-1) of a frame that decoded */

typedef struct {
    float f[RADAE_RX_HOLD_FRAMES][RADAE_VOCODER_FEATURES];
    int   n;
} radae_rx_hold;

static void radae_rx_hold_add(radae_rx_hold *h, const float *features)
{
    if (h->n == RADAE_RX_HOLD_FRAMES) {
        memmove(h->f[0], h->f[1], (RADAE_RX_HOLD_FRAMES - 1) * sizeof(h->f[0]));
        h->n--;
    }
    memcpy(h->f[h->n++], features, sizeof(h->f[0]));
}

static void *radae_rx_thread(void *arg)
{
    radae_context *ctx = (radae_context *)arg;
    struct rade *rx_rade = NULL;
    radae_synthesis *synthesis = NULL;
    RADE_COMP *rx_in = NULL;
    float *features_out = NULL;
    int16_t pcm[RADAE_VOCODER_FRAME];
    bool was_synced = false;
    int stats_samples = 0;
    static rade_voice_rx vrxs[RADE_V2_NPOS];   /* unscrambling, and the play gate */
    static radae_rx_hold hold;
    static radae_rx_back back;
    static radae_rx_again again;
    int was_pos = RADE_V2_POS_CENTRE;  /* the carriers the decoder is on */
    rade_vc_status was_crypto = RADE_VC_CLEAR;
    long unsynced = 0;                 /* modem samples since sync was lost */
    bool over_open = false;            /* FARGAN has synthesized this over */

    synthesis = radae_synthesis_new();
    if (!synthesis) {
        HLOGE(LOG_C, "RADAE RX: cannot allocate the FARGAN vocoder");
        goto cleanup;
    }

    rx_rade = radae_open_rx_session();
    if (!rx_rade)
        goto cleanup;
    radae_rx_over_reset(vrxs);
    rade_set_latent_hook(rx_rade, radae_rx_hook, vrxs);

    int rx_frame_capacity = rade_nin_max(rx_rade);
    int feature_capacity = rade_n_features_in_out(rx_rade);
    rx_in = (RADE_COMP *)calloc((size_t)rx_frame_capacity, sizeof(*rx_in));
    features_out = (float *)calloc((size_t)feature_capacity, sizeof(*features_out));
    again.state = malloc(rade_rx_state_size());
    if (!rx_in || !features_out || !again.state) {
        HLOGE(LOG_C, "RADAE RX: Failed to allocate decoder buffers");
        goto cleanup;
    }

    HLOGI(LOG_C, "RADAE RX: in-process RADEv2 decoder + FARGAN ready");

    while (ctx->rx_running && !ctx->shutdown_requested) {
        if (ctx->rx_reset_requested) {
            if (!radae_reset_rx_session(&rx_rade))
                break;
            radae_rx_over_reset(vrxs);
            rade_set_latent_hook(rx_rade, radae_rx_hook, vrxs);
            was_pos = RADE_V2_POS_CENTRE;
            radae_synthesis_reset(synthesis);
            was_synced = false;
            unsynced = 0;
            hold.n = 0;
            back.n = back.left = 0;
            radae_rx_again_drop(&again);
            ctx->rx_reset_requested = false;
        }

        int nin = rade_nin(rx_rade);
        bool have_frame = false;

        pthread_mutex_lock(&ctx->rx_mutex);
        int available = BUFFER_SIZE(ctx->rx_modem_buffer_write_idx,
                                    ctx->rx_modem_buffer_read_idx,
                                    RADAE_MODEM_BUFFER_SIZE * 2) / 2;
        const bool replay = again.at < again.n;
        if (available + back.left + again.n - again.at >= nin) {
            int i = radae_rx_again_take(&again, rx_in, nin);
            for (i += radae_rx_back_take(&back, rx_in + i, nin - i); i < nin; i++) {
                rx_in[i].real = ctx->rx_modem_buffer[ctx->rx_modem_buffer_read_idx];
                ctx->rx_modem_buffer_read_idx = (ctx->rx_modem_buffer_read_idx + 1) % (RADAE_MODEM_BUFFER_SIZE * 2);
                rx_in[i].imag = ctx->rx_modem_buffer[ctx->rx_modem_buffer_read_idx];
                ctx->rx_modem_buffer_read_idx = (ctx->rx_modem_buffer_read_idx + 1) % (RADAE_MODEM_BUFFER_SIZE * 2);
            }
            have_frame = true;
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 10 * 1000 * 1000;
            if (ts.tv_nsec >= 1000000000) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&ctx->rx_cond, &ctx->rx_mutex, &ts);
        }
        pthread_mutex_unlock(&ctx->rx_mutex);

        if (!have_frame)
            continue;

        if (!was_synced)
            radae_rx_back_keep(&back, rx_in, nin);
        else if (!replay)
            radae_rx_again_keep(&again, rx_in, nin);
        int has_eoo_out = 0;
        int n_features = rade_rx(rx_rade, features_out, &has_eoo_out, NULL, rx_in);
        if (has_eoo_out)
            HLOGI(LOG_C, "RADAE RX: end of over");
        /* Log lock changes: without them a receiver that never locks and
         * one that locks but misses the end of over look the same. */
        bool synced = rade_sync(rx_rade) != 0;
        if (synced && !has_eoo_out)
        {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            ctx->radio_h->rade_snr_db = rade_snrdB_3k_est(rx_rade);
            ctx->radio_h->rade_sync_ms = (int64_t) now.tv_sec * 1000 + now.tv_nsec / 1000000;
        }
        else
            ctx->radio_h->rade_sync_ms = 0;
        if (radae_debug && synced) {
            stats_samples += nin;
            if (stats_samples >= RADE_MODEM_SAMPLE_RATE / 2) {
                HLOGI(LOG_C, "RADAE RX: SNR %.1f dB (3 kHz), offset %+.1f Hz, clock %+.0f ppm",
                        (double) rade_snrdB_3k_est(rx_rade), (double) rade_freq_offset(rx_rade),
                        (double) rade_clock_offset_ppm(rx_rade));
                stats_samples = 0;
            }
        }
        if (synced != was_synced) {
            stats_samples = 0;
            /* Locked: decode what came in meanwhile. Lost: start keeping anew. */
            back.left = synced ? back.n * RADAE_RX_BACK_SYMBOL : 0;
            back.n = 0;
            radae_rx_again_drop(&again);
            if (synced) {
                rade_rx_state_save(rx_rade, again.state);
                again.open = true;
            }
            if (synced)
                HLOGI(LOG_C, "RADAE RX: sync (SNR %.1f dB, offset %+.1f Hz)",
                        (double) rade_snrdB_3k_est(rx_rade), (double) rade_freq_offset(rx_rade));
            else {
                HLOGI(LOG_C, "RADAE RX: sync lost%s", has_eoo_out ? " (end of over)" : "");
                HLOGD(LOG_C, "RADAE RX: last sample clock estimate %+.0f ppm",
                        (double) rade_clock_offset_ppm(rx_rade));
            }
            was_synced = synced;
        }
        bool locked = false;
        for (int i = 0; i < RADE_V2_NPOS; i++)
            locked |= vrxs[i].locked;
        if (locked && again.open) {
            again.open = false;
            again.at = 0;
            rade_rx_state_restore(rx_rade, again.state);
            for (int i = 0; i < RADE_V2_NPOS; i++)
                rade_voice_rx_again(&vrxs[i]);
            continue;
        }
        const int pos = rade_rx_carrier_pos(rx_rade);
        if (pos != was_pos && synced)
            HLOGI(LOG_C, "RADAE RX: on other carriers (offset %+.1f Hz)", (double) rade_freq_offset(rx_rade));
        if (pos != was_pos)
            hold.n = 0;                /* decoded on the wrong carriers */
        was_pos = pos;
        const rade_voice_rx *vrx = &vrxs[pos];
        /* A signal lost for 2 s ends the over, as rade_voice_rx_symbol()
         * would decide at the next one. */
        unsynced = synced ? 0 : unsynced + nin;
        if (unsynced > RADAE_RX_OVER_LOST_S * RADE_MODEM_SAMPLE_RATE && vrx->any)
            radae_rx_over_reset(vrxs);
        /* An encrypted over this station cannot decrypt (yet) is muted,
         * not played as noise. */
        const bool known = !synced || rade_rx_carrier_known(rx_rade) || (replay && vrx->locked);
        const bool play = known && rade_voice_rx_play(vrx);
        /* With no over, rade_voice_rx keeps "acquiring" to mute the start
         * of the next; the station reports clear, as D-STAR does. */
        const rade_vc_status crypto = !known ? RADE_VC_ACQUIRING : synced || vrx->any ? vrx->status : RADE_VC_CLEAR;
        if (crypto != was_crypto) {
            static const char *what[] = {"clear", "decrypting", "acquiring",
                                         "encrypted, no voice key: muted",
                                         "encrypted, key mismatch: muted"};
            HLOGI(LOG_C, "RADAE RX: %s", what[crypto <= RADE_VC_BAD_KEY ? crypto : 0]);
            was_crypto = crypto;
        }
        ctx->radio_h->rade_rx_crypto = (uint16_t) crypto;
        if (play && crypto == RADE_VC_CLEAR) {
            for (int k = 0; k < hold.n; k++) {
                int n = radae_synthesis_frame(synthesis, hold.f[k], pcm);
                if (n > 0)
                    rx_store_speech_pcm(ctx, pcm, n);
                over_open = true;
            }
        }
        if (play || !synced || crypto != RADE_VC_ACQUIRING)
            hold.n = 0;                /* played, or never to be */
        const bool decoded = fabsf(rade_rx_get_data_symbol(rx_rade)) > RADAE_RX_HOLD_DATA;
        for (int k = 0; k + RADAE_VOCODER_FEATURES <= n_features; k += RADAE_VOCODER_FEATURES) {
            int n = RADAE_VOCODER_FRAME;
            if (!play && synced && crypto == RADE_VC_ACQUIRING && decoded)
                radae_rx_hold_add(&hold, &features_out[k]);
            if (play) {
                n = radae_synthesis_frame(synthesis, &features_out[k], pcm);
                over_open = true;
            } else
                memset(pcm, 0, sizeof(pcm));
            if (n > 0)
                rx_store_speech_pcm(ctx, pcm, n);
        }
        if (has_eoo_out)
            radae_rx_over_reset(vrxs);   /* the next over starts afresh */
        /* Every over starts from a primed FARGAN, as the first one does:
         * left with the last over's state, the next over's first frame
         * played as a ~10 ms burst.  After this frame's speech: the
         * end-of-over frame still carries the over's last 120 ms. */
        if (over_open && (has_eoo_out || unsynced > RADAE_RX_OVER_LOST_S * RADE_MODEM_SAMPLE_RATE)) {
            radae_synthesis_reset(synthesis);
            over_open = false;
        }
        if (n_features > 0)
            RADAE_RATE_LOG("rx_fargan", "feat", n_features, "decoded features");
    }

cleanup:
    radae_synthesis_free(synthesis);
    free(rx_in);
    free(features_out);
    free(again.state);
    if (rx_rade)
        rade_close(rx_rade);
    HLOGE(LOG_C, "RADAE RX: Thread exiting");
    return NULL;
}

