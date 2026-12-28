#pragma once

#include "esp_err.h"
#include "esp_log.h"

/* CHECK_NULL: log and return -1 if ptr is NULL.
 * Example: CHECK_NULL("wifi", s_rx_handle); */
#define CHECK_NULL(domain, ptr) do { \
    if (!(ptr)) { \
        ESP_LOGE(domain, "%s:%d: null " #ptr, __FILE__, __LINE__); \
        return -1; \
    } \
} while (0)

/* CHECK_ERR: evaluate expr (an esp_err_t expression), log and return the
 * error code if it is not ESP_OK.
 * Example: CHECK_ERR("i2s", i2s_channel_enable(s_rx_handle)); */
#define CHECK_ERR(domain, expr) do { \
    esp_err_t __err = (expr); \
    if (__err != ESP_OK) { \
        ESP_LOGE(domain, "%s:%d: " #expr " failed: %s", __FILE__, __LINE__, \
                 esp_err_to_name(__err)); \
        return __err; \
    } \
} while (0)
