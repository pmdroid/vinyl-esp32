#pragma once

#include "esp_err.h"

/* Connects to the configured AP and blocks until an IP is acquired. */
esp_err_t wifi_connect(void);
