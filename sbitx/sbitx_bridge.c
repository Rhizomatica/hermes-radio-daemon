/* sBitx audio bridge - ring buffers for websocket audio streaming
 *
 * Copyright (C) 2024-2025 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "sbitx_core.h"
#include "radio_media.h"

void sbitx_bridge_push_rx(radio *radio_h, const int16_t *samples, size_t nsamples)
{
    sbitx_bridge_push_rx_split(radio_h, samples, samples, nsamples);
}

void sbitx_bridge_push_rx_split(radio *radio_h, const int16_t *listen,
                                const int16_t *digi, size_t nsamples)
{
    media_ring_push(&radio_h->rx_audio_ring, listen, nsamples, NULL);
    media_ring_push(&radio_h->rx_digi_ring, digi, nsamples, NULL);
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
