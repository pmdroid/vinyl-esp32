# Optional ClickHouse telemetry

Uploads are off by default. Set CH_HOST, CH_USER and CH_PASS in your ignored main/config_local.h to enable HTTPS uploads. Use a dedicated account with insert access only. Keep compiled firmware private because it contains these values. The default port is 8443. Create the database and table before enabling uploads.

```sql
CREATE DATABASE IF NOT EXISTS vinyl;
CREATE TABLE IF NOT EXISTS vinyl.telemetry (
    ts DateTime64(3) CODEC(Delta, ZSTD),
    device String,
    version String,
    uptime_s UInt32,
    streaming UInt8,
    cpu_pct Float32,
    heap_free UInt32,
    heap_min_free UInt32,
    heap_largest UInt32,
    psram_free UInt32,
    psram_total UInt32,
    i2s_frames_total UInt64,
    i2s_errors_total UInt64,
    audio_dbfs_peak Float32,
    audio_dbfs_avg Float32,
    stream_bitrate_bps UInt32,
    wifi_rssi Int8,
    wifi_snr UInt8,
    snd0_sent_total UInt64,
    snd0_dropped_total UInt64,
    snd0_stall_peer_total UInt64,
    snd0_stall_lowheap_total UInt64,
    snd1_sent_total UInt64,
    snd1_dropped_total UInt64,
    snd1_stall_peer_total UInt64,
    snd1_stall_lowheap_total UInt64
) ENGINE = MergeTree()
ORDER BY (device, ts)
TTL toDate(ts) + INTERVAL 90 DAY DELETE
SETTINGS index_granularity = 8192;
```
