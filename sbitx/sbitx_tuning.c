/* sBitx and zBitx oscillator tuning
 * Copyright (C) 2023-2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include "cfg_utils.h"
#include "sbitx_si5351.h"
#include "radiod_log.h"

uint32_t sbitx_default_bfo(const radio *radio_h)
{
    return radio_h->hw_profile == HW_PROFILE_ZBITX ? ZBITX_BFO_FREQUENCY : SBITX_BFO_FREQUENCY;
}

/* Startup, dial changes, ALE retunes and BFO adjustments must agree on
 * where the carrier falls at the ADC. External controls use a 15 kHz IF. */
void sbitx_program_dial(const radio *radio_h)
{
    const radio_profile *p = &radio_h->profiles[radio_h->profile_active_idx];
    uint32_t offset = p->operating_mode == OPERATING_MODE_CONTROLS_ONLY ? 15000 : 24000;
    si5351bx_setfreq(2, p->freq + radio_h->bfo_frequency - offset);
}

void sbitx_set_bfo(radio *radio_h, uint32_t frequency)
{
    /* Zero in core.ini selects the board default. Keep zero on disk
     * but always program the hardware with the effective frequency. */
    uint32_t effective = frequency ? frequency : sbitx_default_bfo(radio_h);
    if (frequency && effective == radio_h->bfo_frequency)
        return;

    if (effective != radio_h->bfo_frequency)
    {
        radio_h->bfo_frequency = effective;
        si5351bx_setfreq(1, effective);
        /* CLK2 includes the BFO. Move it too, or the effective RF dial
         * shifts by the opposite of the BFO change until the next tune. */
        sbitx_program_dial(radio_h);
    }

    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%u", frequency);
    if (cfg_set(radio_h, radio_h->cfg_radio, "main:bfo", tmp) != 0)
        HLOGE("sbitx", "Error modifying config file");
    radio_h->cfg_radio_dirty = true;
}
