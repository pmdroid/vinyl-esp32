#pragma once

#include "esp_err.h"

/* Starts mDNS (advertises _vinylbridge._tcp so the Android app can find this
 * device) and the HTTP control API on port 80. Call after WiFi has an IP. */
esp_err_t webapi_start(void);
