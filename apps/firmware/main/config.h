#pragma once

/*
 * Build-time tunables. Secrets (WiFi creds, AirPlay pairing keys) go in
 * config_local.h (gitignored, copy from config_local.h.example).
 */

/* Optional local dev overrides for secrets */
#ifndef __has_include
#define __has_include(x) 0
#endif
#if __has_include("config_local.h")
#include "config_local.h"
#endif

/* WiFi — defaults warn at compile time if config_local.h is missing */
#ifndef WIFI_SSID
#define WIFI_SSID           ""
#pragma message "WIFI_SSID not defined — set in config_local.h"
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD       ""
#pragma message "WIFI_PASSWORD not defined — set in config_local.h"
#endif

/* Prefer 5 GHz on the dual-band ESP32-C5. We keep both bands enabled and let
 * the driver pick a 5 GHz AP whenever its RSSI is within this many dB of the
 * best 2.4 GHz AP — so 5 GHz wins in normal conditions but we still fall back
 * to 2.4 GHz if 5 GHz is far weaker or absent (mesh node out of 5 GHz range).
 * Larger = prefer 5 GHz harder (risk locking onto a weak 5 GHz AP); 0 = no
 * preference. 20 dB is a strong-but-safe bias for steady audio TCP. */
#define WIFI_PREFER_5GHZ_RSSI_DB  20

/* AirPlay 2 receiver: RTSP runs on port 7000. */
#define AIRPLAY_TARGET_PORT 7000
#define DEVICE_NAME         "Vinyl Bridge"

/* Startup volume sent to speakers (dB attenuation, 0 = full).
 * Chromecast maps this linearly: -30 dB → 0.0 scalar (muted). */
#define AIRPLAY_VOLUME_DB   (-30.0f)

/* Pairing identity — supplied by config_local.h. Default to empty so a
 * missing config_local.h produces a clear linker/compiler error. */
#ifndef AIRPLAY_TARGET_IP
#define AIRPLAY_TARGET_IP   ""
#endif
#ifndef AIRPLAY_TARGET_IP_R
#define AIRPLAY_TARGET_IP_R ""
#endif
#ifndef AIRPLAY_TARGET_ID
#define AIRPLAY_TARGET_ID   "00:00:00:00:00:00"
#endif
#ifndef AIRPLAY_TARGET_ID_R
#define AIRPLAY_TARGET_ID_R "00:00:00:00:00:00"
#endif
#ifndef AIRPLAY_DEVICE_ID
#define AIRPLAY_DEVICE_ID   "0000000000000000"
#endif
#ifndef AIRPLAY_SETUP_KEYS
#define AIRPLAY_SETUP_KEYS  ""
#endif

/* Signal gating: the AirPlay session only opens once the line-in RMS exceeds
 * AUDIO_START_THRESHOLD_DB for AUDIO_START_HOLD_MS, and closes again after
 * AUDIO_STOP_TIMEOUT_SEC below AUDIO_STOP_THRESHOLD_DB (dBFS, 24-bit input).
 * Vinyl surface noise sits around -55..-65 dBFS; music is well above -40. */
#define AUDIO_START_THRESHOLD_DB  (-45.0)
#define AUDIO_START_HOLD_MS       250
#define AUDIO_STOP_THRESHOLD_DB   (-52.0)
#define AUDIO_STOP_TIMEOUT_SEC    15
