/* ClickHouse telemetry uploader.
 *
 * Periodically collects CPU, memory, audio, WiFi, and stream stats and
 * posts row(s) to ClickHouse Cloud via HTTPS + basic auth.
 *
 * The table must exist before the first upload — run the DDL from docs:
 *   CREATE TABLE vinyl.telemetry ( ... ) ENGINE = MergeTree() ORDER BY (device, ts);
 */

#include "telemetry_upload.h"

#include <inttypes.h>
#include <math.h>
#include <string.h>
#include <sys/time.h>

#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "airplay2/stream.h"
#include "ch_root_cert.h"
#include "config.h"
#include "telemetry.h"

static const char *TAG = "telemetry_upload";

/* ClickHouse connection -------------------------------------------------- */

#ifndef CH_HOST
#define CH_HOST ""
#endif
#ifndef CH_PORT
#define CH_PORT 8443
#endif
#ifndef CH_USER
#define CH_USER ""
#endif
#ifndef CH_PASS
#define CH_PASS ""
#endif
#ifndef CH_DB
#define CH_DB "vinyl"
#endif
#ifndef CH_TABLE
#define CH_TABLE "telemetry"
#endif
#define CH_QUERY "INSERT INTO " CH_DB "." CH_TABLE " FORMAT JSONEachRow"

/* Upload interval in seconds. */
#define UPLOAD_INTERVAL_S  60

/* URL-encode a string for a query parameter (space → %20). */
static void url_encode(const char *src, char *dst, size_t dst_size)
{
    while (*src && dst_size > 4) {
        unsigned char c = (unsigned char)*src;
        if (c == ' ') {
            *dst++ = '%';
            *dst++ = '2';
            *dst++ = '0';
        } else {
            *dst++ = c;
        }
        src++;
        dst_size--;
    }
    *dst = '\0';
}

/* Build a JSON row string for the current snapshot. Returns the row length
 * (excluding NUL) or -1 on truncation. */
static int build_json_row(char *buf, size_t cap)
{
    /* Snapshot audio levels (atomically read + reset). */
    telemetry_snapshot_t snap;
    snap.audio_peak_dbfs = g_telemetry_snap.audio_peak_dbfs;
    snap.audio_rms_dbfs = g_telemetry_snap.audio_rms_dbfs;
    snap.audio_frame_count = g_telemetry_snap.audio_frame_count;
    g_telemetry_snap.audio_peak_dbfs = -120.0f;
    g_telemetry_snap.audio_rms_dbfs = 0.0f;
    g_telemetry_snap.audio_frame_count = 0;

    float avg_dbfs = snap.audio_frame_count > 0
        ? snap.audio_rms_dbfs / (float)snap.audio_frame_count
        : -120.0f;

    /* Counters. */
    uint32_t i2s_frames = g_telemetry.i2s_frames_captured;
    uint32_t i2s_errors  = g_telemetry.i2s_read_errors;
    /* We send totals — ClickHouse can compute deltas with neighbor(). */

    /* Sender stats. */
    uint32_t sent[2], dropped[2], stall_peer[2], stall_lowheap[2];
    stream_get_sender_stats(sent, dropped, stall_peer, stall_lowheap);

    /* WiFi RSSI. */
    int rssi = -127;
    uint8_t snr = 0;
    wifi_ap_record_t ap = { 0 };
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        rssi = ap.rssi;
        snr  = ap.primary ? 0 : 0; /* no SNR in esp_wifi_ap_record_t */
    }

    /* Uptime. */
    int64_t uptime_us = esp_timer_get_time();
    uint32_t uptime_s = (uint32_t)(uptime_us / 1000000);

    /* Heap. */
    uint32_t heap_free  = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    uint32_t heap_min   = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    uint32_t heap_large = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    uint32_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    uint32_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);

    /* CPU — read the idle-time counter delta. We approximate a 60s average
     * (the idle counter wraps so we don't persist it across uploads). */
    static uint32_t prev_idle = 0;
    uint32_t idle_now = ulTaskGetIdleRunTimeCounter();
    float cpu_pct = 0.0f;
    if (prev_idle != 0) {
        uint32_t idle_delta = idle_now - prev_idle;
        /* CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS uses a 1 MHz tick by default.
         * Over 60 s the full counter is ~60 M, so a reasonable fraction means
         * idle_delta / (UPLOAD_INTERVAL_S * 1000000) is the idle fraction. */
        uint64_t total = (uint64_t)UPLOAD_INTERVAL_S * 1000000;
        if (idle_delta < total) {
            cpu_pct = 100.0f - (float)idle_delta * 100.0f / (float)total;
        }
    }
    prev_idle = idle_now;

    /* Detect streaming: sender packet count increased since last upload. */
    static uint32_t prev_sent[2];
    int is_streaming = (sent[0] > prev_sent[0]) ? 1 : 0;
    prev_sent[0] = sent[0];
    prev_sent[1] = sent[1];

    /* Stream bitrate estimate. */
    uint32_t bitrate = is_streaming ? 2304000 : 0;

    /* Version. */
    const esp_app_desc_t *desc = esp_app_get_description();

    /* Timestamp (unix epoch ms). */
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint64_t ts_ms = (uint64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;

    int n = snprintf(buf, cap,
        "{"
        "\"ts\":%llu,"
        "\"device\":\"" DEVICE_NAME "\","
        "\"version\":\"%s\","
        "\"uptime_s\":%lu,"
        "\"streaming\":%d,"
        "\"cpu_pct\":%.1f,"
        "\"heap_free\":%lu,"
        "\"heap_min_free\":%lu,"
        "\"heap_largest\":%lu,"
        "\"psram_free\":%lu,"
        "\"psram_total\":%lu,"
        "\"i2s_frames_total\":%lu,"
        "\"i2s_errors_total\":%lu,"
        "\"audio_dbfs_peak\":%.1f,"
        "\"audio_dbfs_avg\":%.1f,"
        "\"stream_bitrate_bps\":%lu,"
        "\"wifi_rssi\":%d,"
        "\"wifi_snr\":%u,"
        "\"snd0_sent_total\":%lu,"
        "\"snd0_dropped_total\":%lu,"
        "\"snd0_stall_peer_total\":%lu,"
        "\"snd0_stall_lowheap_total\":%lu,"
        "\"snd1_sent_total\":%lu,"
        "\"snd1_dropped_total\":%lu,"
        "\"snd1_stall_peer_total\":%lu,"
        "\"snd1_stall_lowheap_total\":%lu"
        "}",
        (unsigned long long)ts_ms,
        desc->version,
        (unsigned long)uptime_s,
        is_streaming,
        (double)cpu_pct,
        (unsigned long)heap_free,
        (unsigned long)heap_min,
        (unsigned long)heap_large,
        (unsigned long)psram_free,
        (unsigned long)psram_total,
        (unsigned long)i2s_frames,
        (unsigned long)i2s_errors,
        (double)snap.audio_peak_dbfs,
        (double)avg_dbfs,
        (unsigned long)bitrate,
        rssi,
        (unsigned)snr,
        (unsigned long)sent[0], (unsigned long)dropped[0],
        (unsigned long)stall_peer[0], (unsigned long)stall_lowheap[0],
        (unsigned long)sent[1], (unsigned long)dropped[1],
        (unsigned long)stall_peer[1], (unsigned long)stall_lowheap[1]);

    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    return n;
}

/* POST one or more JSON rows to ClickHouse. */
static esp_err_t ch_post(const char *body)
{
    /* Build the full URL with the query parameter URL-encoded. */
    char encoded[256];
    url_encode(CH_QUERY, encoded, sizeof(encoded));

    char url[512];
    int n = snprintf(url, sizeof(url),
                     CH_HOST ":%d/?query=%s", CH_PORT, encoded);
    if (n < 0 || (size_t)n >= sizeof(url)) {
        return ESP_FAIL;
    }

    esp_http_client_config_t cfg = {
        .url            = url,
        .username       = CH_USER,
        .password       = CH_PASS,
        .auth_type      = HTTP_AUTH_TYPE_BASIC,
        .timeout_ms     = 10000,
        .cert_pem       = ISRG_ROOT_X1_PEM,
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGE(TAG, "http client init failed");
        return ESP_FAIL;
    }

    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "Content-Type", "text/plain");
    esp_http_client_set_post_field(client, body, (int)strlen(body));

    esp_err_t err = esp_http_client_perform(client);
    if (err != ESP_OK) {
        int status = esp_http_client_get_status_code(client);
        ESP_LOGW(TAG, "POST failed: %s (HTTP %d, body: %.120s)",
                 esp_err_to_name(err), status, body);
    } else {
        int status = esp_http_client_get_status_code(client);
        if (status >= 200 && status < 300) {
            ESP_LOGI(TAG, "upload OK (HTTP %d)", status);
        } else {
            ESP_LOGW(TAG, "upload returned HTTP %d", status);
            err = ESP_FAIL;
        }
    }

    esp_http_client_cleanup(client);
    return err;
}

static void upload_task(void *arg)
{
    (void)arg;
    char row[1024];

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(UPLOAD_INTERVAL_S * 1000));

        int len = build_json_row(row, sizeof(row));
        if (len < 0) {
            ESP_LOGW(TAG, "row too large for buffer (%zu)", sizeof(row));
            continue;
        }

        ch_post(row);
    }
}

esp_err_t telemetry_upload_start(void)
{
    if (!CH_HOST[0] || !CH_USER[0] || !CH_PASS[0]) {
        ESP_LOGI(TAG, "Telemetry upload disabled");
        return ESP_OK;
    }
    TaskHandle_t task;
    if (xTaskCreate(upload_task, "telemetry_up", 6144, NULL, 2, &task)
        != pdPASS) {
        ESP_LOGE(TAG, "task creation failed");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "upload task started (every %ds to " CH_HOST ":%d/" CH_DB "."
             CH_TABLE ")", UPLOAD_INTERVAL_S, CH_PORT);
    return ESP_OK;
}
