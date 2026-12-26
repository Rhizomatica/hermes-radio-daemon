/* Receiver-local observations. Only the ALE worker touches the history.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef HERMES_ALE_SURVEY_H
#define HERMES_ALE_SURVEY_H

#include "wale_rank.h"

#define ALE_SURVEY_DWELLS 16

typedef struct {
    int64_t ms;
    bool busy;
    bool has_level;
    float db;
} ale_observation;

typedef struct {
    unsigned next;
    ale_observation recent[ALE_SURVEY_DWELLS];
} ale_survey;

void ale_survey_record(ale_survey *s, int64_t now, bool decoded, bool activity, bool measured, float db);
wale_survey ale_survey_read(const ale_survey *s, int64_t now, unsigned max_age_min);

#endif
