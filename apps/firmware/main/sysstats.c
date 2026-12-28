#include "sysstats.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "ota.h"
#include "telemetry.h"
#include "airplay2/stream.h"

static const char *TAG = "sysstats";

/* 5 s cadence × 120 slots = a 10-minute rolling window. Small enough that a
 * full snapshot is a few KB of JSON. */
#define SAMPLE_INTERVAL_MS 5000
#define SAMPLE_INTERVAL_S  (SAMPLE_INTERVAL_MS / 1000)
#define HISTORY_SAMPLES    120

typedef struct {
    uint32_t uptime_s;
    int16_t  cpu_pct;             /* -1 when run-time stats are unavailable */
    uint32_t heap_internal_free;  /* bytes */
    uint32_t psram_free;          /* bytes, 0 when no PSRAM */
} sample_t;

static sample_t s_ring[HISTORY_SAMPLES];
static uint32_t s_count;          /* total samples ever written (monotonic) */
static SemaphoreHandle_t s_lock;

static int16_t sample_cpu(int64_t now_us, int64_t prev_us, uint32_t *prev_idle)
{
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    /* CPU load over the interval = 1 - idle_time/wall_time. The run-time-stats
     * counter is the esp_timer (µs) base, same as esp_timer_get_time(), and
     * unsigned 32-bit subtraction stays correct across its ~71-min wrap for an
     * interval this short. */
    uint32_t idle_now = (uint32_t)ulTaskGetIdleRunTimeCounter();
    uint32_t didle = idle_now - *prev_idle;
    *prev_idle = idle_now;
    int64_t dt = now_us - prev_us;
    if (dt <= 0) {
        return -1;
    }
    int load = 100 - (int)((int64_t)didle * 100 / dt);
    if (load < 0) load = 0;
    if (load > 100) load = 100;
    return (int16_t)load;
#else
    (void)now_us; (void)prev_us; (void)prev_idle;
    return -1;
#endif
}

static void sampler_task(void *arg)
{
    (void)arg;
    int64_t prev_us = esp_timer_get_time();
    uint32_t prev_idle = 0;
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    prev_idle = (uint32_t)ulTaskGetIdleRunTimeCounter();
#endif
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(SAMPLE_INTERVAL_MS));
        int64_t now_us = esp_timer_get_time();

        sample_t s = {
            .uptime_s = (uint32_t)(now_us / 1000000),
            .cpu_pct = sample_cpu(now_us, prev_us, &prev_idle),
            .heap_internal_free =
                (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
            .psram_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
        };
        prev_us = now_us;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_ring[s_count % HISTORY_SAMPLES] = s;
        s_count++;
        xSemaphoreGive(s_lock);
    }
}

esp_err_t sysstats_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(sampler_task, "sysstats", 3072, NULL, 1, NULL) != pdPASS) {
        return ESP_FAIL;
    }
#if !CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    ESP_LOGW(TAG, "run-time stats disabled; cpu_pct will report -1");
#endif
    ESP_LOGI(TAG, "sampling every %d s, %d-sample (%d min) window",
             SAMPLE_INTERVAL_S, HISTORY_SAMPLES,
             HISTORY_SAMPLES * SAMPLE_INTERVAL_S / 60);
    return ESP_OK;
}

cJSON *sysstats_json(int max_minutes)
{
    cJSON *root = cJSON_CreateObject();
    int64_t now_us = esp_timer_get_time();

    cJSON_AddNumberToObject(root, "uptime_s", (double)(now_us / 1000000));
    cJSON_AddNumberToObject(root, "interval_s", SAMPLE_INTERVAL_S);
    cJSON_AddNumberToObject(root, "window_s", HISTORY_SAMPLES * SAMPLE_INTERVAL_S);

    /* Live memory snapshot (fresh, not the last sample). */
    cJSON *heap = cJSON_CreateObject();
    cJSON_AddNumberToObject(heap, "internal_free",
                            heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(heap, "internal_min",
                            heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(heap, "internal_largest",
                            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(heap, "psram_free",
                            heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(heap, "psram_total",
                            heap_caps_get_total_size(MALLOC_CAP_SPIRAM));
    cJSON_AddItemToObject(root, "heap", heap);

    /* OTA diagnostics: last result and partition info. */
    cJSON *ota_info = cJSON_CreateObject();
    char ota_desc[128];
    int ota_code = ota_last_result(ota_desc, sizeof(ota_desc));
    cJSON_AddNumberToObject(ota_info, "last_code", ota_code);
    cJSON_AddStringToObject(ota_info, "last_desc", ota_desc);
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running) {
        cJSON_AddStringToObject(ota_info, "running", running->label);
    }
    const esp_partition_t *boot = esp_ota_get_boot_partition();
    if (boot) {
        cJSON_AddStringToObject(ota_info, "boot", boot->label);
    }
    cJSON_AddItemToObject(root, "ota", ota_info);

    /* Telemetry counters from capture and stream subsystems. */
    const volatile telemetry_counters_t *t = &g_telemetry;
    cJSON *tel = cJSON_CreateObject();
    cJSON_AddNumberToObject(tel, "i2s_frames", t->i2s_frames_captured);
    cJSON_AddNumberToObject(tel, "i2s_errors", t->i2s_read_errors);
    uint32_t sent[2], dropped[2], stall_peer[2], stall_lowheap[2];
    stream_get_sender_stats(sent, dropped, stall_peer, stall_lowheap);
    cJSON *tx = cJSON_CreateArray();
    for (int i = 0; i < 2; i++) {
        cJSON *s = cJSON_CreateObject();
        cJSON_AddNumberToObject(s, "sent", sent[i]);
        cJSON_AddNumberToObject(s, "dropped", dropped[i]);
        cJSON_AddNumberToObject(s, "stall_peer", stall_peer[i]);
        cJSON_AddNumberToObject(s, "stall_lowheap", stall_lowheap[i]);
        cJSON_AddItemToArray(tx, s);
    }
    cJSON_AddItemToObject(tel, "senders", tx);
    cJSON_AddItemToObject(root, "telemetry", tel);

    int max_samples = HISTORY_SAMPLES;
    if (max_minutes > 0) {
        int want = max_minutes * 60 / SAMPLE_INTERVAL_S;
        if (want < max_samples) {
            max_samples = want;
        }
    }

    cJSON *hist = cJSON_CreateArray();
    int16_t last_cpu = -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t have = s_count < HISTORY_SAMPLES ? s_count : HISTORY_SAMPLES;
    uint32_t take = have < (uint32_t)max_samples ? have : (uint32_t)max_samples;
    for (uint32_t i = 0; i < take; i++) {
        uint32_t idx = (s_count - take + i) % HISTORY_SAMPLES; /* oldest→newest */
        const sample_t *s = &s_ring[idx];
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "t", s->uptime_s);
        cJSON_AddNumberToObject(e, "cpu", s->cpu_pct);
        cJSON_AddNumberToObject(e, "heap", s->heap_internal_free);
        cJSON_AddNumberToObject(e, "psram", s->psram_free);
        cJSON_AddItemToArray(hist, e);
        last_cpu = s->cpu_pct;
    }
    xSemaphoreGive(s_lock);

    cJSON_AddNumberToObject(root, "cpu_pct", last_cpu);
    cJSON_AddItemToObject(root, "history", hist);
    return root;
}
