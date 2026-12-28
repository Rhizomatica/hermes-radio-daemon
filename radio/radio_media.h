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

#ifndef RADIO_MEDIA_H_
#define RADIO_MEDIA_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <pthread.h>
#include <string.h>

#include "radio.h"

#define MEDIA_MONO   1          /* the daemon rings' channel count */
#define MEDIA_STEREO 2          /* a stereo codec, one channel kept */

/* Keep channel `ch` (0 left, 1 right) of `frames` interleaved stereo frames,
 * in place, as mono (main:capture_channel). */
static inline void media_pick_channel(int16_t *buf, size_t frames, unsigned ch)
{
    for (size_t i = 0; i < frames; i++)
        buf[i] = buf[MEDIA_STEREO * i + ch];
}

/* The microphone must still be keyed under the same queue lock used to
 * flush it on release. Modem transports may prebuffer before keying. */
static inline bool media_ring_push(audio_ring_buffer *q, const int16_t *samples,
                                   size_t n, const radio *require_tx)
{
    if (!q->samples || !q->capacity || !samples || !n)
        return false;

    /* Keep the newest samples on overflow. Bound work under the PTT lock. */
    if (n > q->capacity) {
        samples += n - q->capacity;
        n = q->capacity;
    }
    pthread_mutex_lock(&q->mutex);
    if (require_tx && require_tx->txrx_state != IN_TX) {
        pthread_mutex_unlock(&q->mutex);
        return false;
    }
    size_t first = q->capacity - q->write_pos;
    if (first > n)
        first = n;
    memcpy(q->samples + q->write_pos, samples, first * sizeof(*samples));
    if (n > first)
        memcpy(q->samples, samples + first, (n - first) * sizeof(*samples));
    q->write_pos = (q->write_pos + n) % q->capacity;
    if (n >= q->capacity - q->count) {
        q->count = q->capacity;
        q->read_pos = q->write_pos;
    } else {
        q->count += n;
    }
    pthread_cond_signal(&q->cond);
    pthread_mutex_unlock(&q->mutex);
    return true;
}

/* The CAT poll and PTT commands both publish rig state. Serialize the
 * release with the next key, even if playback sleeps through the RX interval.
 * An encoder already running must check its generation under the queue lock. */
static inline void media_clear_queue(audio_ring_buffer *q)
{
    if (!q->samples)
        return;
    pthread_mutex_lock(&q->mutex);
    q->read_pos = q->write_pos;
    q->count = 0;
    pthread_mutex_unlock(&q->mutex);
}

/* The sBitx is back in receive, whoever unkeyed it. Its DSP no longer pulls
 * browser audio: the last packet must not play at the next key-up, nor may
 * that over inherit whose speech this one carried. */
static inline void media_sbitx_unkeyed(radio *r)
{
    r->tx_web_audio = false;
    if (r->enable_audio_bridge && r->media_rings_ready)
        media_clear_queue(&r->tx_audio_ring);
}

static inline void media_set_hamlib_ptt_checked(radio *r, bool state, bool known)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    bool released = r->txrx_state == IN_TX && state == IN_RX;
    /* A quick re-key can skip the idle poll that clears the meters. */
    if (r->txrx_state == IN_RX && state == IN_TX)
        r->hamlib_swr_x10 = 0;
    tx_meter_state(r, state, known);
    if (released)
    {
        ++r->tx_generation;
        if (r->media_rings_ready)
        {
            media_clear_queue(&r->tx_radae_ring);
            media_clear_queue(&r->tx_dstar_ring);
            radio_profile *p = &r->profiles[r->profile_active_idx];
            if (r->audio_half_duplex || p->digital_voice || p->mode == MODE_DSTAR)
                media_clear_queue(&r->tx_audio_ring);
        }
    }
    pthread_mutex_unlock(&lock);
}

static inline void media_set_hamlib_ptt(radio *r, bool state)
{
    media_set_hamlib_ptt_checked(r, state, true);
}

/* Digital voice to a rig: the encoder hands over 40 ms at a time, so playing
 * from its first sound on leaves no margin, and one late block is a hole on the
 * air: the receiver loses its timing. An over starts with this much in reserve,
 * and rebuilds it after a hole. */
#define MEDIA_TX_RESERVE_MS     80
#define MEDIA_TX_RESERVE_MAX_MS 160     /* then play what there is: a short over */
#define MEDIA_MS_PER_S          1000

typedef struct {
    bool     playing;       /* the reserve was reached */
    size_t   waited;        /* samples of silence since there was something to play */
} media_tx_reserve;

/* How many of the `queued` samples to play in a period of `frames`. Not keyed:
 * whatever is left, so that nothing stays for the next over. */
static inline size_t media_tx_reserve_take(media_tx_reserve *s, bool keyed, size_t queued,
                                           size_t frames, uint32_t rate)
{
    const size_t n = queued < frames ? queued : frames;

    if (!keyed)
    {
        *s = (media_tx_reserve) { 0 };
        return n;
    }
    if (!s->playing)
    {
        if (!queued)
            return 0;
        if (queued < (size_t) rate * MEDIA_TX_RESERVE_MS / MEDIA_MS_PER_S &&
            s->waited < (size_t) rate * MEDIA_TX_RESERVE_MAX_MS / MEDIA_MS_PER_S)
        {
            s->waited += frames;
            return 0;
        }
        s->playing = true;
    }
    if (n < frames)
    {
        s->playing = false;
        s->waited = 0;
    }
    return n;
}

/* The gaps of an over: periods the TX queue could not fill, between its first
 * sound and its last. The wait for the sound to start, and for the radio to
 * unkey once it has ended, are not on the air as gaps. */
typedef struct {
    unsigned periods;       /* keyed */
    unsigned gaps;
    unsigned pending;       /* short periods with no sound after them yet */
    bool     sounded;
} media_tx_gaps;

static inline void media_tx_gaps_add(media_tx_gaps *g, size_t got, size_t frames)
{
    g->periods++;
    if (got)
    {
        g->gaps += g->pending;
        g->pending = 0;
        g->sounded = true;
    }
    if (got < frames && g->sounded)
        g->pending++;
}

bool radio_media_init(radio *radio_h);
bool radio_media_start_threads(radio *radio_h, pthread_t *capture_tid, pthread_t *playback_tid);
void radio_media_shutdown(radio *radio_h, pthread_t *capture_tid, pthread_t *playback_tid);

bool radio_media_push_web_audio(radio *radio_h, long conn, const int16_t *samples, size_t nsamples);
void radio_media_push_tx_audio(radio *radio_h, const int16_t *samples, size_t nsamples);
size_t radio_media_pop_rx_audio(radio *radio_h, int16_t *samples, size_t max_samples);

/* Hook for the embedded sBitx audio path: tap RX/TX samples into the
 * WAV recordings (radio_h->rx_recording / tx_recording). Zero-cost when
 * `recording.active == false`. Also computes the spectrum so the
 * waterfall has data on hfsignals. */
void radio_media_tap_rx_audio(radio *radio_h, const int16_t *samples, size_t nsamples);
void radio_media_tap_tx_audio(radio *radio_h, const int16_t *samples, size_t nsamples);

bool radio_media_start_recording(radio *radio_h, const char *stream_name);
bool radio_media_stop_recording(radio *radio_h, const char *stream_name);

bool radio_media_get_spectrum(radio *radio_h, bool tx, float *out_bins, size_t bins,
                              uint32_t *seq, uint32_t *sample_rate);

/* FFT length behind the spectrum bins; the UI uses it to map bins to Hz
 * (bin width = sample_rate / fft_size) and label a real frequency axis. */
uint32_t radio_media_spectrum_fft_size(void);

#endif /* RADIO_MEDIA_H_ */
