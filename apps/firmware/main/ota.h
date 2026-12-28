#pragma once

#include "esp_err.h"

/* OTA error codes returned to the flashing script and exposed in diagnostics. */
enum {
    OTA_ERR_NONE = 0,
    OTA_ERR_INVALID_IMAGE,
    OTA_ERR_PARTITION_FULL,
    OTA_ERR_VERSION_DOWNGRADE,
    OTA_ERR_WRITE_FAILURE,
    OTA_ERR_INTERNAL,
};

/* Run the 15-second self-test on first boot after OTA. If all checks pass,
 * calls esp_ota_mark_app_valid_cancel_rollback(). If any check fails, the
 * function returns and the bootloader auto-rollbacks on next reset. */
void ota_selftest(void);

/* Start the OTA TCP push server on port 5001. Non-blocking — spawns a
 * dedicated FreeRTOS task that accepts one client at a time. */
esp_err_t ota_server_start(void);

/* Return the last OTA result (persisted in NVS, survives reboot). */
int ota_last_result(char *desc_out, size_t desc_cap);
