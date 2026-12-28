#include "telemetry.h"

volatile telemetry_counters_t g_telemetry = { 0 };
telemetry_snapshot_t g_telemetry_snap = { -120.0f, -120.0f, 0 };

void telemetry_feed_audio(float dbfs)
{
    telemetry_snapshot_t *s = &g_telemetry_snap;
    if (dbfs > s->audio_peak_dbfs) {
        s->audio_peak_dbfs = dbfs;
    }
    s->audio_rms_dbfs += dbfs;
    s->audio_frame_count++;
}
