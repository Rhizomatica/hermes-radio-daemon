/* hermes-radio-daemon - generic media bridge
 *
 * Copyright (C) 2024-2025 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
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
 */

#define _GNU_SOURCE

#include <alsa/asoundlib.h>
#include <errno.h>
#include <fftw3.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "radio_media.h"
#include "radio_backend.h"
#include "media_play.h"
#include "radio_pipeline.h"
#include "audio_bridge.h"
#include "shm_audio.h"
#include "loop_audio.h"
#include "modem_audio.h"

#include "radiod_log.h"

#define LOG_C "media"
extern _Atomic bool shutdown_;

#define DEFAULT_PERIOD_FRAMES 160
#define DEFAULT_QUEUE_SAMPLES 16000
/* At 48 kHz, 256 bins of a 4096-point FFT span 3 kHz at 11.72 Hz/bin.
 * A half-window hop produces 23.44 frames/s for the 20 Hz publisher.
 * Scale down the window on slower rings to keep the passband and cadence. */
#define MAX_SPECTRUM_FFT 4096
static size_t spectrum_size = MAX_SPECTRUM_FFT;
static float spectrum_window[MAX_SPECTRUM_FFT];
static struct spectrum_buffer {
    int16_t samples[MAX_SPECTRUM_FFT];
    size_t count;
    uint32_t profile, generation;
    uint16_t mode;
} spectrum_buffers[2];

typedef struct {
    radio *radio_h;
    bool capture;
} media_thread_ctx;

/* Spectrum FFT plan is built once per process (capture and playback threads
 * both run compute_spectrum, so the plan + I/O buffers are guarded by a
 * mutex). Rebuilding the plan per audio frame as the previous code did
 * caused mutex contention inside FFTW's planner and pointless allocations. */
static fftwf_plan        g_spectrum_plan;
static float             g_spectrum_in[MAX_SPECTRUM_FFT];
static fftwf_complex     g_spectrum_out[(MAX_SPECTRUM_FFT / 2) + 1];
static pthread_mutex_t   g_spectrum_plan_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool              g_spectrum_plan_ready = false;

static bool stream_matches(const char *stream_name, const char *candidate);

static void wav_write_header(FILE *fp, uint32_t sample_rate, uint32_t data_bytes)
{
    uint16_t audio_format = 1;
    uint16_t num_channels = 1;
    uint16_t bits_per_sample = 16;
    uint32_t byte_rate = sample_rate * num_channels * bits_per_sample / 8;
    uint16_t block_align = num_channels * bits_per_sample / 8;
    uint32_t riff_size = 36 + data_bytes;

    rewind(fp);
    fwrite("RIFF", 1, 4, fp);
    fwrite(&riff_size, sizeof(riff_size), 1, fp);
    fwrite("WAVEfmt ", 1, 8, fp);

    uint32_t fmt_chunk_size = 16;
    fwrite(&fmt_chunk_size, sizeof(fmt_chunk_size), 1, fp);
    fwrite(&audio_format, sizeof(audio_format), 1, fp);
    fwrite(&num_channels, sizeof(num_channels), 1, fp);
    fwrite(&sample_rate, sizeof(sample_rate), 1, fp);
    fwrite(&byte_rate, sizeof(byte_rate), 1, fp);
    fwrite(&block_align, sizeof(block_align), 1, fp);
    fwrite(&bits_per_sample, sizeof(bits_per_sample), 1, fp);
    fwrite("data", 1, 4, fp);
    fwrite(&data_bytes, sizeof(data_bytes), 1, fp);
}

static bool ensure_directory(const char *path)
{
    if (!path[0])
        return false;

    if (mkdir(path, 0775) == 0 || errno == EEXIST)
        return true;

    HLOGE(LOG_C, "mkdir(%s) failed: %s", path, strerror(errno));
    return false;
}

static bool ring_init(audio_ring_buffer *ring, size_t capacity)
{
    ring->samples = calloc(capacity, sizeof(int16_t));
    if (!ring->samples)
        return false;

    ring->capacity = capacity;
    ring->read_pos = 0;
    ring->write_pos = 0;
    ring->count = 0;
    pthread_mutex_init(&ring->mutex, NULL);
    pthread_cond_init(&ring->cond, NULL);
    return true;
}

static void ring_destroy(audio_ring_buffer *ring)
{
    if (!ring->samples)
        return;
    free(ring->samples);
    ring->samples = NULL;
    ring->capacity = 0;
    ring->count = 0;
    pthread_mutex_destroy(&ring->mutex);
    pthread_cond_destroy(&ring->cond);
}

static size_t ring_pop(audio_ring_buffer *ring, int16_t *samples, size_t max_samples)
{
    size_t out = 0;

    if (!ring->samples || !ring->capacity || !samples || !max_samples)
        return 0;

    pthread_mutex_lock(&ring->mutex);
    while (out < max_samples && ring->count > 0)
    {
        samples[out++] = ring->samples[ring->read_pos];
        ring->read_pos = (ring->read_pos + 1) % ring->capacity;
        ring->count--;
    }
    pthread_mutex_unlock(&ring->mutex);
    return out;
}

static void recording_init(wav_recording *rec)
{
    memset(rec, 0, sizeof(*rec));
    pthread_mutex_init(&rec->mutex, NULL);
}

static void recording_close(wav_recording *rec)
{
    pthread_mutex_lock(&rec->mutex);
    if (rec->fp)
    {
        wav_write_header(rec->fp, rec->sample_rate, rec->data_bytes);
        fclose(rec->fp);
        rec->fp = NULL;
    }
    rec->path[0] = '\0';
    rec->sample_rate = 0;
    rec->data_bytes = 0;
    rec->active = false;
    pthread_mutex_unlock(&rec->mutex);
}

static bool recording_open(wav_recording *rec, const char *dir_path, const char *prefix,
                           uint32_t sample_rate)
{
    time_t now = time(NULL);
    struct tm tm_now;
    char timestamp[64];

    if (!ensure_directory(dir_path))
        return false;

    localtime_r(&now, &tm_now);
    strftime(timestamp, sizeof(timestamp), "%Y%m%d-%H%M%S", &tm_now);

    pthread_mutex_lock(&rec->mutex);
    if (rec->fp)
    {
        pthread_mutex_unlock(&rec->mutex);
        return true;
    }

    snprintf(rec->path, sizeof(rec->path), "%s/%s-%s.wav", dir_path, prefix, timestamp);
    rec->fp = fopen(rec->path, "wb");
    if (!rec->fp)
    {
        HLOGE(LOG_C, "cannot open %s: %s", rec->path, strerror(errno));
        rec->path[0] = '\0';
        pthread_mutex_unlock(&rec->mutex);
        return false;
    }

    rec->sample_rate = sample_rate;
    rec->data_bytes = 0;
    rec->active = true;
    wav_write_header(rec->fp, rec->sample_rate, 0);
    pthread_mutex_unlock(&rec->mutex);
    return true;
}

static void recording_write(wav_recording *rec, const int16_t *samples, size_t nsamples)
{
    pthread_mutex_lock(&rec->mutex);
    if (rec->fp && rec->active && nsamples > 0)
    {
        size_t wrote = fwrite(samples, sizeof(int16_t), nsamples, rec->fp);
        rec->data_bytes += (uint32_t) (wrote * sizeof(int16_t));
        fflush(rec->fp);
    }
    pthread_mutex_unlock(&rec->mutex);
}

static void recording_destroy(wav_recording *rec)
{
    recording_close(rec);
    pthread_mutex_destroy(&rec->mutex);
}

static snd_pcm_t *open_pcm_device(const char *device, snd_pcm_stream_t stream,
                                  uint32_t sample_rate, unsigned channels)
{
    snd_pcm_t *pcm = NULL;
    int err = snd_pcm_open(&pcm, device, stream, 0);
    if (err < 0)
    {
        HLOGE(LOG_C, "snd_pcm_open(%s) failed: %s",
                device, snd_strerror(err));
        return NULL;
    }

    /* Negotiate format/channels/rate explicitly but let ALSA choose the
     * period/buffer. Forcing a concrete period/buffer here breaks shared
     * devices: when this is the first client to open a dsnoop/dmix it pins the
     * shared buffer to our size and later clients (e.g. mercury) fail to
     * attach with -ENODEV. The field HERMES asound.conf likewise sets no
     * period/buffer on its dsnoop/dmix slaves. (The old -EIO this code worked
     * around came from snd_pcm_set_params' latency arg, not from leaving the
     * period unset.) S16_LE / mono / RW_INTERLEAVED is the daemon ring format;
     * plug/dsnoop convert where the codec differs. */
    snd_pcm_hw_params_t *hw;
    snd_pcm_hw_params_alloca(&hw);

    unsigned int rate = sample_rate;

    /* Cap the ALSA ring at ~40 ms (period ~10 ms), like mercury. Left to itself
     * the codec negotiates ~2 s (96000 frames @ 48 kHz). With the full-duplex
     * keep-open design the playback ring is kept full of silence during RX, so a
     * large buffer means TX audio only reaches the air a whole buffer-depth AFTER
     * PTT — seconds of dead air then a time-shifted frame the far end can't
     * decode. A small bounded buffer keeps PTT->on-air latency low. */
    unsigned int buffer_time = 40000;   /* us */
    unsigned int period_time = 10000;   /* us */

    if ((err = snd_pcm_hw_params_any(pcm, hw)) < 0 ||
        (err = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
        (err = snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE)) < 0 ||
        (err = snd_pcm_hw_params_set_channels(pcm, hw, channels)) < 0 ||
        (err = snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, 0)) < 0 ||
        (err = snd_pcm_hw_params_set_period_time_near(pcm, hw, &period_time, 0)) < 0 ||
        (err = snd_pcm_hw_params_set_buffer_time_near(pcm, hw, &buffer_time, 0)) < 0 ||
        (err = snd_pcm_hw_params(pcm, hw)) < 0)
    {
        HLOGE(LOG_C, "hw_params(%s) failed: %s",
                device, snd_strerror(err));
        snd_pcm_close(pcm);
        return NULL;
    }

    snd_pcm_prepare(pcm);
    return pcm;
}

/* A tight close/reopen loop on a hard codec error is dangerous on the FT-710:
 * its C-Media codec shares a full-speed USB hub TT with the CP2105 CAT serial,
 * and repeated stream reconfiguration provokes back-to-back USB device resets
 * ("reset full-speed USB device") that can cascade until the host loses the bus
 * (it has taken a station off the network). So reopen at most a handful of times
 * with capped exponential backoff, then GIVE UP — the audio bridge goes dead but
 * the daemon and its networking stay alive, leaving the device quiescent so the
 * problem can be diagnosed instead of crash-looping an unattended station. */
#define MEDIA_REOPEN_MAX_ATTEMPTS 6
static void media_backoff_sleep(int attempt)
{
    /* attempt 1..N -> 1,2,4,8,16,16 s */
    int shift = attempt - 1;
    if (shift > 4)
        shift = 4;
    usleep((useconds_t) 1000000u << shift);
}

/* Serialise codec reconfiguration (open/close) against CAT on a shared USB hub.
 * Held only around the actual snd_pcm open/close (the USB control transfers that
 * change the device altsetting) — never while streaming or sleeping. No-op when
 * the backend exposes no CAT lock (radio_h->cat_bus_lock == NULL). */
static void media_bus_lock(radio *radio_h)
{
    if (radio_h->cat_bus_lock)
        pthread_mutex_lock(radio_h->cat_bus_lock);
}

static void media_bus_unlock(radio *radio_h)
{
    if (radio_h->cat_bus_lock)
        pthread_mutex_unlock(radio_h->cat_bus_lock);
}

/* open_pcm_device serialised against CAT (see media_bus_lock). */
static snd_pcm_t *open_pcm_bus(radio *radio_h, const char *device,
                               snd_pcm_stream_t stream, uint32_t rate,
                               unsigned channels)
{
    snd_pcm_t *pcm;
    media_bus_lock(radio_h);
    pcm = open_pcm_device(device, stream, rate, channels);
    media_bus_unlock(radio_h);
    return pcm;
}

/* snd_pcm_close serialised against CAT. */
static void close_pcm_bus(radio *radio_h, snd_pcm_t *pcm)
{
    if (!pcm)
        return;
    media_bus_lock(radio_h);
    snd_pcm_close(pcm);
    media_bus_unlock(radio_h);
}

static void update_spectrum_locked(radio *radio_h, bool tx, const float *bins)
{
    float *dst = tx ? radio_h->tx_spectrum : radio_h->rx_spectrum;

    pthread_mutex_lock(&radio_h->spectrum_mutex);
    memcpy(dst, bins, sizeof(float) * WATERFALL_BINS);
    if (tx)
    {
        radio_h->tx_spectrum_seq++;
        radio_h->tx_spectrum_valid = true;
    }
    else
    {
        radio_h->rx_spectrum_seq++;
        radio_h->rx_spectrum_valid = true;
    }
    pthread_mutex_unlock(&radio_h->spectrum_mutex);
}

/* With g_spectrum_plan_mutex held. */
static void compute_spectrum(radio *radio_h, bool tx, const struct spectrum_buffer *acc)
{
    static const float floor_db = -120.0f;
    float bins[WATERFALL_BINS];

    for (size_t i = 0; i < spectrum_size; i++)
        g_spectrum_in[i] = acc->samples[i] * spectrum_window[i];

    fftwf_execute(g_spectrum_plan);

    for (size_t i = 0; i < WATERFALL_BINS; i++)
    {
        float re = g_spectrum_out[i][0];
        float im = g_spectrum_out[i][1];
        float mag = (re * re) + (im * im);
        float db = 10.0f * log10f(mag + 1.0e-12f);
        bins[i] = db < floor_db ? floor_db : db;
    }

    /* Lower-sideband modes (LSB, and DATA-L which is LSB-based) mirror the audio
     * spectrum relative to RF: audio frequency f sits at carrier - f, so a raw
     * audio FFT reads backwards on the waterfall. Flip the bins so the display
     * is RF-correct (low frequency on the left). USB-family modes need no flip. */
    if (acc->mode == MODE_LSB)
    {
        for (size_t i = 0; i < WATERFALL_BINS / 2; i++)
        {
            float t = bins[i];
            bins[i] = bins[WATERFALL_BINS - 1 - i];
            bins[WATERFALL_BINS - 1 - i] = t;
        }
    }

    radio_h->spectrum_sample_rate = radio_h->audio_sample_rate;
    update_spectrum_locked(radio_h, tx, bins);
}

static void *capture_thread(void *ctx_v)
{
    media_thread_ctx *ctx = (media_thread_ctx *) ctx_v;
    radio *radio_h = ctx->radio_h;
    uint32_t ring_rate   = radio_h->audio_sample_rate ? radio_h->audio_sample_rate : 48000;
    uint32_t native_rate = radio_h->rig_audio_rate ? radio_h->rig_audio_rate : ring_rate;
    uint32_t frames = radio_h->audio_period_size ? radio_h->audio_period_size : DEFAULT_PERIOD_FRAMES;
    /* one channel of a stereo codec (main:capture_channel), or mono, ALSA
     * averaging the two (stereo) */
    unsigned channels = radio_h->capture_channel == CAPTURE_CHANNEL_STEREO ? MEDIA_MONO : MEDIA_STEREO;
    unsigned pick = radio_h->capture_channel == CAPTURE_CHANNEL_RIGHT ? 1 : 0;
    int16_t *buffer = calloc((size_t) frames * channels, sizeof(int16_t));
    snd_pcm_t *pcm;
    audio_bridge bridge;

    if (!buffer)
        return NULL;

    if (!audio_bridge_init(&bridge, native_rate, ring_rate)) {
        HLOGE(LOG_C, "audio_bridge_init(capture) failed");
        free(buffer);
        return NULL;
    }

    pcm = NULL;   /* opened lazily below: half-duplex owns the codec only in RX */
    HLOGI(LOG_C, "capture %s @ %u Hz -> ring @ %u Hz (half-duplex=%d, channel %s)",
            radio_h->capture_device, native_rate, ring_rate,
            (int) radio_h->audio_half_duplex,
            channels == MEDIA_MONO ? "stereo" : pick ? "right" : "left");

    int hard_errors = 0;
    while (!shutdown_)
    {
        /* In half-duplex the capture stream may only hold the codec during RX
         * (the FT-710 shared-hub limitation). Full-duplex always wants it. */
        bool want = !radio_h->audio_half_duplex || (radio_h->txrx_state == IN_RX);

        if (!want)
        {
            if (pcm)
            {
                snd_pcm_drop(pcm);          /* release the codec for playback */
                snd_pcm_close(pcm);
                pcm = NULL;
            }
            radio_h->media_capture_holds_codec = false;
            hard_errors = 0;
            usleep(10000);
            continue;
        }

        if (!pcm)
        {
            /* Wait for the playback side to release the codec before grabbing it
             * — only one isoc stream at a time on the shared hub. */
            if (radio_h->audio_half_duplex && radio_h->media_playback_holds_codec)
            {
                usleep(10000);
                continue;
            }
            if (hard_errors)
                media_backoff_sleep(hard_errors);   /* capped: never storm the bus */
            if (shutdown_)
                break;
            pcm = open_pcm_bus(radio_h, radio_h->capture_device,
                               SND_PCM_STREAM_CAPTURE, native_rate, channels);
            if (!pcm)
            {
                if (hard_errors < 1000)
                    hard_errors++;
                if (hard_errors <= MEDIA_REOPEN_MAX_ATTEMPTS)
                    HLOGE(LOG_C, "capture open %s failed "
                            "(attempt %d)", radio_h->capture_device, hard_errors);
                continue;
            }
            radio_h->media_capture_holds_codec = true;
            if (hard_errors)
                HLOGI(LOG_C, "capture %s open again (attempt %d)",
                        radio_h->capture_device, hard_errors + 1);
            hard_errors = 0;
            continue;
        }

        snd_pcm_sframes_t got = snd_pcm_readi(pcm, buffer, frames);
        if (got == -EPIPE)
        {
            snd_pcm_prepare(pcm);
            continue;
        }
        if (got == -EAGAIN || got == 0)
        {
            /* Virtual ALSA devices (e.g. `null`) return 0 immediately
             * instead of blocking for the period; sleep one period to
             * avoid a 100% CPU spin. Real codecs never hit this path. */
            usleep(2000);
            continue;
        }
        if (got < 0)
        {
            /* snd_pcm_recover handles xrun (-EPIPE) and suspend (-ESTRPIPE) in
             * place. Harder errors (-EIO/-ENODEV) need a fresh stream: close,
             * drop the codec claim, and let the top of the loop reopen with
             * capped backoff (media_backoff_sleep) — self-healing, never storms. */
            if (snd_pcm_recover(pcm, (int) got, 1) == 0)
                continue;

            if (hard_errors < 1000)
                hard_errors++;
            if (hard_errors <= MEDIA_REOPEN_MAX_ATTEMPTS)
                HLOGE(LOG_C, "capture read failed: %s — reopening %s "
                        "(attempt %d)", snd_strerror((int) got),
                        radio_h->capture_device, hard_errors);
            close_pcm_bus(radio_h, pcm);
            pcm = NULL;
            radio_h->media_capture_holds_codec = false;
            continue;
        }

        /* Success: clear the failure streak. Pushes to rx_audio_ring at ring_rate
         * (after resample), taps recording and feeds the spectrum FFT. */
        hard_errors = 0;
        if (channels == MEDIA_STEREO)
            media_pick_channel(buffer, (size_t) got, pick);
        audio_bridge_push_rx_native(&bridge, radio_h, buffer, (size_t) got);
    }

    if (pcm)
    {
        snd_pcm_drop(pcm);
        snd_pcm_close(pcm);
    }
    radio_h->media_capture_holds_codec = false;
    audio_bridge_shutdown(&bridge);
    free(buffer);
    return NULL;
}

static void *playback_thread(void *ctx_v)
{
    media_thread_ctx *ctx = (media_thread_ctx *) ctx_v;
    radio *radio_h = ctx->radio_h;
    uint32_t ring_rate   = radio_h->audio_sample_rate ? radio_h->audio_sample_rate : 48000;
    uint32_t native_rate = radio_h->rig_audio_rate ? radio_h->rig_audio_rate : ring_rate;
    uint32_t frames = radio_h->audio_period_size ? radio_h->audio_period_size : DEFAULT_PERIOD_FRAMES;
    int16_t *buffer = calloc(frames, sizeof(int16_t));
    snd_pcm_t *pcm;
    audio_bridge bridge;

    if (!buffer)
        return NULL;

    if (!audio_bridge_init(&bridge, native_rate, ring_rate)) {
        HLOGE(LOG_C, "audio_bridge_init(playback) failed");
        free(buffer);
        return NULL;
    }

    pcm = NULL;   /* opened lazily below: half-duplex owns the codec only in TX */
    HLOGI(LOG_C, "playback %s @ %u Hz <- ring @ %u Hz (half-duplex=%d)",
            radio_h->playback_device, native_rate, ring_rate,
            (int) radio_h->audio_half_duplex);

    int hard_errors = 0;
    media_tx_gaps gaps = { 0 };
    unsigned underruns = 0;     /* of the sound card, in this over */
    media_tx_reserve reserve = { 0 };
    uint32_t generation = radio_h->tx_generation;
    audio_ring_buffer *source = NULL;
    while (!shutdown_)
    {
        /* In half-duplex the playback stream may only hold the codec during TX
         * (the FT-710 shared-hub limitation). Full-duplex always wants it. */
        uint32_t current = radio_h->tx_generation;
        const bool keyed = radio_h->txrx_state == IN_TX;
        if (!keyed || current != generation)
        {
            if (gaps.gaps)
                HLOGW(LOG_C, "TX playback: %u of %u periods short (silence filled in)",
                      gaps.gaps, gaps.periods);
            if (underruns)
                HLOGW(LOG_C, "TX playback: %u sound card underruns", underruns);
            underruns = 0;
            gaps = (media_tx_gaps) { 0 };
            reserve = (media_tx_reserve) { 0 };
            if (source)
                audio_bridge_reset_tx(&bridge);
            source = NULL;
            generation = current;
        }
        bool want = !radio_h->audio_half_duplex || keyed;

        if (!want)
        {
            if (pcm)
            {
                /* Drain the tail of the transmission, then release the codec so
                 * the capture side can reclaim it for RX. */
                snd_pcm_drain(pcm);
                snd_pcm_close(pcm);
                pcm = NULL;
            }
            radio_h->media_playback_holds_codec = false;
            hard_errors = 0;
            usleep(10000);
            continue;
        }

        if (!pcm)
        {
            /* Wait for the capture side to release the codec before grabbing it
             * — only one isoc stream at a time on the shared hub. */
            if (radio_h->audio_half_duplex && radio_h->media_capture_holds_codec)
            {
                usleep(10000);
                continue;
            }
            if (hard_errors)
                media_backoff_sleep(hard_errors);   /* capped: never storm the bus */
            if (shutdown_)
                break;
            pcm = open_pcm_bus(radio_h, radio_h->playback_device,
                               SND_PCM_STREAM_PLAYBACK, native_rate, MEDIA_MONO);
            if (!pcm)
            {
                if (hard_errors < 1000)
                    hard_errors++;
                if (hard_errors <= MEDIA_REOPEN_MAX_ATTEMPTS)
                    HLOGE(LOG_C, "playback open %s failed "
                            "(attempt %d)", radio_h->playback_device, hard_errors);
                continue;
            }
            radio_h->media_playback_holds_codec = true;
            if (hard_errors)
                HLOGI(LOG_C, "playback %s open again (attempt %d)",
                        radio_h->playback_device, hard_errors + 1);
            hard_errors = 0;
            continue;
        }

        /* When digital_voice is active on the hamlib backend, the
         * RADAE pump produces the rig-bound modulated audio into
         * tx_radae_ring; bypass tx_audio_ring (which carries raw
         * browser speech destined for the RADAE encoder). */
        uint32_t prof = radio_h->profile_active_idx;
        bool radae_active = (radio_h->backend_kind == RADIO_BACKEND_HAMLIB) &&
                            radio_h->profiles[prof].digital_voice;
        bool dstar_active = (radio_h->backend_kind == RADIO_BACKEND_HAMLIB) &&
                            radio_h->profiles[prof].mode == MODE_DSTAR;
        size_t got;
        audio_ring_buffer *digital = radae_active ? &radio_h->tx_radae_ring :
                                     dstar_active ? &radio_h->tx_dstar_ring : NULL;
        if (digital != source) {
            audio_bridge_reset_tx(&bridge);
            reserve = (media_tx_reserve) { 0 };
            source = digital;
        }
        if (digital) {
            got = keyed ? audio_bridge_pop_dv_native(&bridge, radio_h, digital, &reserve,
                                                      generation, buffer, frames) : 0;
            if (generation != radio_h->tx_generation || radio_h->txrx_state != IN_TX)
                got = 0;
        } else {
            got = audio_bridge_pop_tx_native(&bridge, radio_h, buffer, frames);
        }
        if (keyed)
            media_tx_gaps_add(&gaps, got, frames);
        if (got == 0)
        {
            memset(buffer, 0, frames * sizeof(int16_t));
            got = frames;
        }
        else if (got < frames)
        {
            memset(buffer + got, 0, (frames - got) * sizeof(int16_t));
            got = frames;
        }

        unsigned lost = 0;
        int err = media_play_block(pcm, buffer, got, &lost);
        if (keyed)
            underruns += lost;
        if (err < 0)
        {
            /* Hard errors (-EIO/-ENODEV from the USB codec): close, drop the
             * codec claim, and let the top of the loop reopen with capped
             * backoff — self-healing, never storms. */
            if (hard_errors < 1000)
                hard_errors++;
            if (hard_errors <= MEDIA_REOPEN_MAX_ATTEMPTS)
                HLOGE(LOG_C, "playback write failed: %s — reopening %s "
                        "(attempt %d)", snd_strerror(err),
                        radio_h->playback_device, hard_errors);
            close_pcm_bus(radio_h, pcm);
            pcm = NULL;
            radio_h->media_playback_holds_codec = false;
            continue;
        }
        hard_errors = 0;
    }

    if (pcm)
    {
        snd_pcm_drain(pcm);
        snd_pcm_close(pcm);
    }
    radio_h->media_playback_holds_codec = false;
    audio_bridge_shutdown(&bridge);
    free(buffer);
    return NULL;
}

static bool daemon_audio_bridge_enabled(radio *radio_h)
{
    /* The daemon-owned codec capture/playback threads back the websocket
     * audio bridge (enable_audio_bridge) and the modems: SHM, the snd-aloop
     * loopback, RTP and the in-process modems. A listen-only ALE
     * station needs capture even with every other consumer off. */
    bool needed = radio_h->enable_audio_bridge || radio_h->enable_shm_audio ||
                  radio_h->enable_loop_audio || radio_h->enable_rtp_audio ||
                  radio_h->enable_mercury;
#ifdef HAVE_ALE
    needed = needed || radio_h->enable_ale;
#endif
    if (!needed)
        return false;

    if (!radio_pipeline_has_capability(radio_h, RADIO_PIPELINE_CAP_DAEMON_AUDIO_BRIDGE))
    {
        HLOGI(LOG_C, "ignoring audio bridge for pipeline %s; "
                "media remains on the %s path.",
                radio_pipeline_name(radio_h),
                radio_pipeline_media_owner_name(radio_h));
        return false;
    }

    return true;
}

static bool recording_supported(radio *radio_h, const char *stream_name)
{
    uint32_t caps = radio_pipeline_capabilities(radio_h);

    if (stream_matches(stream_name, "rx"))
        return (caps & RADIO_PIPELINE_CAP_RX_RECORDING) != 0;

    if (stream_matches(stream_name, "tx"))
        return (caps & RADIO_PIPELINE_CAP_TX_RECORDING) != 0;

    if (stream_matches(stream_name, "both"))
        return (caps & (RADIO_PIPELINE_CAP_RX_RECORDING |
                        RADIO_PIPELINE_CAP_TX_RECORDING)) ==
               (RADIO_PIPELINE_CAP_RX_RECORDING |
                RADIO_PIPELINE_CAP_TX_RECORDING);

    return false;
}

bool radio_media_init(radio *radio_h)
{
    uint32_t queue_samples = radio_h->audio_queue_samples ?
                             radio_h->audio_queue_samples : DEFAULT_QUEUE_SAMPLES;

    recording_init(&radio_h->rx_recording);
    recording_init(&radio_h->tx_recording);
    pthread_mutex_init(&radio_h->spectrum_mutex, NULL);
    radio_h->rx_spectrum_seq = 0;
    radio_h->tx_spectrum_seq = 0;
    radio_h->rx_spectrum_valid = false;
    radio_h->tx_spectrum_valid = false;

    pthread_mutex_lock(&g_spectrum_plan_mutex);
    if (!g_spectrum_plan_ready)
    {
        uint32_t rate = radio_h->audio_sample_rate;
        spectrum_size = MAX_SPECTRUM_FFT;
        while (rate && spectrum_size > 2 * WATERFALL_BINS && rate <= 8000 * (spectrum_size / 1024))
            spectrum_size /= 2;
        memset(spectrum_buffers, 0, sizeof spectrum_buffers);
        /* Preserve the coherent gain of the old 2048-point Hann window.
         * Otherwise doubling its length raises a steady tone by 6 dB. */
        const float scale = 2047.0f / ((spectrum_size - 1) * 32768.0f);
        for (size_t i = 0; i < spectrum_size; i++)
            spectrum_window[i] = scale * (0.5f - 0.5f * cosf(2.0f * (float) M_PI * i /
                                                             (spectrum_size - 1)));
        g_spectrum_plan = fftwf_plan_dft_r2c_1d((int)spectrum_size,
                                                g_spectrum_in,
                                                g_spectrum_out,
                                                FFTW_ESTIMATE);
        g_spectrum_plan_ready = (g_spectrum_plan != NULL);
    }
    pthread_mutex_unlock(&g_spectrum_plan_mutex);
    if (!g_spectrum_plan_ready)
        HLOGW(LOG_C, "warning: spectrum FFT plan unavailable");

    if (!ring_init(&radio_h->rx_audio_ring, queue_samples) ||
        !ring_init(&radio_h->tx_audio_ring, queue_samples) ||
        !ring_init(&radio_h->rx_radae_ring, queue_samples) ||
        !ring_init(&radio_h->tx_radae_ring, queue_samples) ||
        !ring_init(&radio_h->rx_dstar_ring, queue_samples) ||
        /* 2 s: the digi pump pulls ~100 ms at a time between decodes */
        !ring_init(&radio_h->rx_digi_ring,
                   (radio_h->audio_sample_rate ? radio_h->audio_sample_rate : 48000) * 2) ||
        !ring_init(&radio_h->tx_dstar_ring, queue_samples))
    {
        HLOGE(LOG_C, "failed to allocate audio queues");
        radio_media_shutdown(radio_h, NULL, NULL);
        return false;
    }

    radio_h->media_rings_ready = true;
    return true;
}

bool radio_media_start_threads(radio *radio_h, pthread_t *capture_tid, pthread_t *playback_tid)
{
    static media_thread_ctx capture_ctx;
    static media_thread_ctx playback_ctx;
    if (!daemon_audio_bridge_enabled(radio_h))
        return true;

    capture_ctx.radio_h = radio_h;
    capture_ctx.capture = true;
    playback_ctx.radio_h = radio_h;
    playback_ctx.capture = false;

    if (pthread_create(capture_tid, NULL, capture_thread, &capture_ctx) != 0)
    {
        HLOGE(LOG_C, "cannot start capture thread");
        return false;
    }
    if (pthread_create(playback_tid, NULL, playback_thread, &playback_ctx) != 0)
    {
        HLOGE(LOG_C, "cannot start playback thread");
        shutdown_ = true;
        pthread_join(*capture_tid, NULL);
        return false;
    }

    radio_h->media_threads_started = true;
    return true;
}

void radio_media_shutdown(radio *radio_h, pthread_t *capture_tid, pthread_t *playback_tid)
{
    radio_h->media_rings_ready = false;
    if (radio_h->media_threads_started)
    {
        pthread_cond_broadcast(&radio_h->tx_audio_ring.cond);
        pthread_join(*capture_tid, NULL);
        pthread_join(*playback_tid, NULL);
        radio_h->media_threads_started = false;
    }

    recording_destroy(&radio_h->rx_recording);
    recording_destroy(&radio_h->tx_recording);
    ring_destroy(&radio_h->rx_audio_ring);
    ring_destroy(&radio_h->tx_audio_ring);
    ring_destroy(&radio_h->rx_radae_ring);
    ring_destroy(&radio_h->tx_radae_ring);
    ring_destroy(&radio_h->rx_dstar_ring);
    ring_destroy(&radio_h->rx_digi_ring);
    ring_destroy(&radio_h->tx_dstar_ring);
    pthread_mutex_destroy(&radio_h->spectrum_mutex);

    pthread_mutex_lock(&g_spectrum_plan_mutex);
    if (g_spectrum_plan_ready)
    {
        fftwf_destroy_plan(g_spectrum_plan);
        g_spectrum_plan = NULL;
        g_spectrum_plan_ready = false;
    }
    pthread_mutex_unlock(&g_spectrum_plan_mutex);
}

/* Keep RX and TX independent. A dial step can be shorter than one
 * window, so keep collecting audio during tuning. Reset the overlap
 * when the profile, sideband/mode or TX generation changes. */
static void spectrum_accumulate(radio *r, bool tx, const int16_t *samples, size_t nsamples)
{
    pthread_mutex_lock(&g_spectrum_plan_mutex);
    struct spectrum_buffer *acc = &spectrum_buffers[tx];
    uint32_t profile = r->profile_active_idx;
    uint16_t mode = r->profiles[profile].mode;
    uint32_t generation = r->tx_generation;
    if (acc->mode != mode || acc->profile != profile || acc->generation != generation)
    {
        acc->count = 0;
        acc->generation = generation;
        acc->mode = mode;
        acc->profile = profile;
    }
    while (g_spectrum_plan_ready && nsamples)
    {
        size_t take = spectrum_size - acc->count;
        if (take > nsamples)
            take = nsamples;
        memcpy(acc->samples + acc->count, samples, take * sizeof(*samples));
        acc->count += take;
        samples += take;
        nsamples -= take;
        if (acc->count == spectrum_size)
        {
            compute_spectrum(r, tx, acc);
            acc->count = spectrum_size / 2;
            memmove(acc->samples, acc->samples + acc->count, acc->count * sizeof(*samples));
        }
    }
    pthread_mutex_unlock(&g_spectrum_plan_mutex);
}

static void tap_queued_tx(radio *radio_h, const int16_t *samples, size_t nsamples)
{
    /* The embedded bridge taps the recording and spectrum as it takes
     * these samples for the DSP. Do not record each WebRTC packet twice. */
    if (radio_h->backend_kind == RADIO_BACKEND_HFSIGNALS && radio_h->enable_audio_bridge)
        return;

    if (!daemon_audio_bridge_enabled(radio_h))
    {
        recording_write(&radio_h->tx_recording, samples, nsamples);
        spectrum_accumulate(radio_h, true, samples, nsamples);
    }
}

void radio_media_push_tx_audio(radio *r, const int16_t *samples, size_t n)
{
    if (radio_pipeline_supports_websocket_tx_audio(r) &&
        media_ring_push(&r->tx_audio_ring, samples, n, NULL))
        tap_queued_tx(r, samples, n);
}

bool radio_media_push_web_audio(radio *r, long conn, const int16_t *samples, size_t n)
{
    if (!radio_pipeline_supports_websocket_tx_audio(r) ||
        !radio_backend_queue_web_audio(r, conn, samples, n))
        return false;
    tap_queued_tx(r, samples, n);
    return true;
}

size_t radio_media_pop_rx_audio(radio *radio_h, int16_t *samples, size_t max_samples)
{
    if (!radio_pipeline_supports_websocket_rx_audio(radio_h))
        return 0;

    return ring_pop(&radio_h->rx_audio_ring, samples, max_samples);
}

/* Embedded-side audio taps. The sbitx ALSA path already writes RX into
 * radio_h->rx_audio_ring via sbitx_bridge_push_rx (and reads TX via
 * sbitx_bridge_pop_tx); these helpers just add the recording write +
 * spectrum compute on top of that flow. The wav_recording mutex makes
 * recording_write zero-overhead when no recording is active. */
void radio_media_tap_rx_audio(radio *radio_h, const int16_t *samples, size_t nsamples)
{
    if (radio_h->rx_recording.active)
        recording_write(&radio_h->rx_recording, samples, nsamples);
    if (radio_pipeline_supports_spectrum(radio_h, false))
        spectrum_accumulate(radio_h, false, samples, nsamples);
    /* Mirror captured RX to mercury over SHM (no-op until shm_audio_init).
     * Non-blocking, so it never stalls the capture thread. */
    if (radio_h->enable_shm_audio)
        shm_audio_push_rx(samples, nsamples);
    if (radio_h->enable_loop_audio)
        loop_audio_push_rx(samples, nsamples);
    /* The hfsignals (sBitx) path taps its modem feed in sbitx_alsa.c instead;
     * this tap also sees its speaker audio when the bridge is enabled. */
    if (radio_h->backend_kind == RADIO_BACKEND_HAMLIB && modem_audio_running())
        modem_audio_push_rx(samples, nsamples, radio_h->audio_sample_rate);
}

void radio_media_tap_tx_audio(radio *radio_h, const int16_t *samples, size_t nsamples)
{
    if (radio_h->tx_recording.active)
        recording_write(&radio_h->tx_recording, samples, nsamples);
    if (radio_pipeline_supports_spectrum(radio_h, true))
        spectrum_accumulate(radio_h, true, samples, nsamples);
}

static bool stream_matches(const char *stream_name, const char *candidate)
{
    return stream_name && !strcmp(stream_name, candidate);
}

bool radio_media_start_recording(radio *radio_h, const char *stream_name)
{
    bool ok = false;
    uint32_t sample_rate = radio_h->audio_sample_rate ? radio_h->audio_sample_rate : 8000;

    if (!recording_supported(radio_h, stream_name))
        return false;

    if (stream_matches(stream_name, "rx"))
        return recording_open(&radio_h->rx_recording, radio_h->recording_dir, "rx", sample_rate);

    if (stream_matches(stream_name, "tx"))
        return recording_open(&radio_h->tx_recording, radio_h->recording_dir, "tx", sample_rate);

    if (stream_matches(stream_name, "both"))
    {
        ok = recording_open(&radio_h->rx_recording, radio_h->recording_dir, "rx", sample_rate);
        ok = recording_open(&radio_h->tx_recording, radio_h->recording_dir, "tx", sample_rate) && ok;
        return ok;
    }

    return false;
}

bool radio_media_stop_recording(radio *radio_h, const char *stream_name)
{
    if (stream_matches(stream_name, "rx"))
    {
        recording_close(&radio_h->rx_recording);
        return true;
    }

    if (stream_matches(stream_name, "tx"))
    {
        recording_close(&radio_h->tx_recording);
        return true;
    }

    if (stream_matches(stream_name, "both"))
    {
        recording_close(&radio_h->rx_recording);
        recording_close(&radio_h->tx_recording);
        return true;
    }

    return false;
}

bool radio_media_get_spectrum(radio *radio_h, bool tx, float *out_bins, size_t bins,
                              uint32_t *seq, uint32_t *sample_rate)
{
    bool valid;

    if (!radio_pipeline_supports_spectrum(radio_h, tx))
        return false;

    if (bins < WATERFALL_BINS)
        return false;

    pthread_mutex_lock(&radio_h->spectrum_mutex);
    valid = tx ? radio_h->tx_spectrum_valid : radio_h->rx_spectrum_valid;
    if (valid)
    {
        memcpy(out_bins, tx ? radio_h->tx_spectrum : radio_h->rx_spectrum,
               sizeof(float) * WATERFALL_BINS);
        if (seq)
            *seq = tx ? radio_h->tx_spectrum_seq : radio_h->rx_spectrum_seq;
        if (sample_rate)
            *sample_rate = radio_h->spectrum_sample_rate;
    }
    pthread_mutex_unlock(&radio_h->spectrum_mutex);

    return valid;
}

uint32_t radio_media_spectrum_fft_size(void)
{
    return (uint32_t)spectrum_size;
}
