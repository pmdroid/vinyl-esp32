#pragma once

#include <stdint.h>

/* Monotonic counters — written by hot paths (I2S ISR, capture loop).
 * Sampled by the upload task. */
typedef struct {
    uint32_t i2s_frames_captured;
    uint32_t i2s_read_errors;
} telemetry_counters_t;

extern volatile telemetry_counters_t g_telemetry;

#define TELEMETRY_INC(field) do { g_telemetry.field++; } while (0)
#define TELEMETRY_ADD(field, n) do { g_telemetry.field += (n); } while (0)

/* Live sampled values — written by capture loop & upload task. */
typedef struct {
    float audio_peak_dbfs;
    float audio_rms_dbfs;
    int   audio_frame_count;
} telemetry_snapshot_t;

extern telemetry_snapshot_t g_telemetry_snap;

/* Called by capture_task every frame to feed the running peak/RMS. */
void telemetry_feed_audio(float dbfs);
