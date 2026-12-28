#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* Live capture tap.
 *
 * The capture task hands every raw 24-bit/48 kHz line-in frame to this module
 * (capture_tap_feed) before it is ALAC-encoded for AirPlay. A single network
 * client can pull that PCM as a streaming WAV over a dedicated TCP server
 * (port CAPTURE_TAP_PORT), independent of whether an AirPlay session is open or
 * paused. The Android app uses it to record vinyl to FLAC.
 *
 * The tap is served on its own socket, NOT the control httpd, so a long-running
 * recording never blocks /api/status, /api/stats, /api/stop, etc. */

#define CAPTURE_TAP_PORT 8088

/* Allocate the tap ring (in PSRAM when present) and start the TCP server task.
 * Call once at boot, after WiFi is up. */
esp_err_t capture_tap_start(void);

/* Feed one captured frame of raw interleaved 24-bit LE stereo PCM. Cheap no-op
 * when no client is recording; never blocks the capture task. */
void capture_tap_feed(const uint8_t *pcm, size_t len);
