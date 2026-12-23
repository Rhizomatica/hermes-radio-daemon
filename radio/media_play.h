/* hermes-radio-daemon - writing a block to the rig's sound card
 *
 * Copyright (C) 2026 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MEDIA_PLAY_H_
#define MEDIA_PLAY_H_

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>
#include <alsa/asoundlib.h>

#define MEDIA_PLAY_TRIES    20      /* in a row with nothing written, then give up */
#define MEDIA_PLAY_WAIT_US  2000    /* a device that does not block on write */

/* Write all of a mono block. After an underrun, or a write cut short, the rest
 * goes out again: a block dropped here is a jump in the timing of the signal on
 * the air. Returns 0, or the error snd_pcm_recover() could not clear; what is
 * left after MEDIA_PLAY_TRIES is dropped. *underruns counts them. */
static inline int media_play_block(snd_pcm_t *pcm, const int16_t *block, size_t frames,
                                   unsigned *underruns)
{
    for (int tries = 0; frames > 0 && tries < MEDIA_PLAY_TRIES; )
    {
        snd_pcm_sframes_t wrote = snd_pcm_writei(pcm, block, frames);
        if (wrote > 0)
        {
            block += wrote;
            frames -= (size_t) wrote;
            tries = 0;
            continue;
        }
        tries++;
        if (wrote == -EPIPE)
            (*underruns)++;
        if (wrote == -EAGAIN || wrote == 0)
            usleep(MEDIA_PLAY_WAIT_US);
        else if (snd_pcm_recover(pcm, (int) wrote, 1) < 0)
            return (int) wrote;
    }
    return 0;
}

#endif /* MEDIA_PLAY_H_ */
