/* sBitx audio bridge - ring buffers for websocket audio streaming
 *
 * Copyright (C) 2024-2025 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "sbitx_core.h"

static void push_ring(audio_ring_buffer *ring, const int16_t *samples, size_t nsamples);

void sbitx_bridge_push_rx(radio *radio_h, const int16_t *samples, size_t nsamples)
{
    sbitx_bridge_push_rx_split(radio_h, samples, samples, nsamples);
}

void sbitx_bridge_push_rx_split(radio *radio_h, const int16_t *listen,
                                const int16_t *digi, size_t nsamples)
{
    push_ring(&radio_h->rx_audio_ring, listen, nsamples);
    push_ring(&radio_h->rx_digi_ring, digi, nsamples);      /* hamlib digi pump */
}

static void push_ring(audio_ring_buffer *ring, const int16_t *samples, size_t nsamples)
{
    if (!ring->samples || !ring->capacity || !samples || !nsamples)
        return;

    pthread_mutex_lock(&ring->mutex);
    for (size_t i = 0; i < nsamples; i++)
    {
        if (ring->count == ring->capacity)
        {
            ring->read_pos = (ring->read_pos + 1) % ring->capacity;
            ring->count--;
        }
        ring->samples[ring->write_pos] = samples[i];
        ring->write_pos = (ring->write_pos + 1) % ring->capacity;
        ring->count++;
    }
    pthread_cond_signal(&ring->cond);
    pthread_mutex_unlock(&ring->mutex);
}

size_t sbitx_bridge_pop_tx(radio *radio_h, int16_t *samples, size_t max_samples)
{
    audio_ring_buffer *ring = &radio_h->tx_audio_ring;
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
