#pragma once
#include "esp_err.h"
#include "cJSON.h"

/* Background system-stats sampler: every few seconds it records CPU load and
 * free memory into a rolling in-RAM history (the last ~10 minutes), so the app
 * can read recent behaviour back for verification. */
esp_err_t sysstats_start(void);

/* Build a JSON snapshot: live values plus the recorded history, limited to the
 * last max_minutes (<= 0 means the full retained window). Caller owns and must
 * cJSON_Delete() the returned object. */
cJSON *sysstats_json(int max_minutes);
