/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ale_survey.h"

void ale_survey_record(ale_survey *s, int64_t now, bool decoded, bool activity, bool measured, float db)
{
    /* A persistent interferer may trip the energy detector every dwell.
     * Count it as occupancy and retain its level unless ALE decoded. */
    s->recent[s->next] = (ale_observation){
        .ms = now, .busy = decoded || activity, .has_level = measured && !decoded, .db = db
    };
    s->next = (s->next + 1) % ALE_SURVEY_DWELLS;
}

wale_survey ale_survey_read(const ale_survey *s, int64_t now, unsigned max_age_min)
{
    wale_survey out = {0};
    unsigned busy = 0, levels = 0;
    float sorted[ALE_SURVEY_DWELLS];
    for (unsigned i = 0; i < ALE_SURVEY_DWELLS; ++i)
    {
        const ale_observation *o = &s->recent[i];
        if (!o->ms || o->ms > now || now - o->ms >= max_age_min * 60000LL)
            continue;
        if (o->ms > out.observed_ms)
            out.observed_ms = o->ms;
        ++out.dwells;
        busy += o->busy;
        if (!o->has_level)
            continue;
        if (o->ms > out.noise_ms)
            out.noise_ms = o->ms;
        unsigned j = levels++;
        while (j && o->db < sorted[j - 1])
        {
            sorted[j] = sorted[j - 1];
            --j;
        }
        sorted[j] = o->db;
    }
    if (levels)
        out.noise_db = (sorted[(levels - 1) / 2] + sorted[levels / 2]) / 2;
    if (out.dwells)
        out.occupancy_pct = (100 * busy + out.dwells / 2) / out.dwells;
    return out;
}
