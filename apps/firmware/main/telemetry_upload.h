#pragma once

#include "esp_err.h"

/* Start the ClickHouse telemetry upload task. Posts a snapshot of CPU,
 * memory, audio, WiFi, and stream stats every 60 seconds. */
esp_err_t telemetry_upload_start(void);
