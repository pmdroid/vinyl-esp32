#include "control.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "config.h"

static const char *TAG = "control";

/* NVS namespace and keys */
#define NVS_NS          "vinyl"
#define NVS_VOL_KEY     "vol_db"
#define NVS_TARGETS_KEY "targets"

/* Event handler registered by app_main for session management to react to
 * control actions (play/stop/configure). */
static control_event_handler_t s_event_handler;
static void *s_event_ctx;

void control_set_event_handler(control_event_handler_t cb, void *ctx)
{
    s_event_handler = cb;
    s_event_ctx = ctx;
}

static void fire(control_event_t evt)
{
    if (s_event_handler) {
        s_event_handler(evt, s_event_ctx);
    }
}

/* Target state — guarded by a mutex because the httpd task writes it and
 * the manager task reads it. */
static SemaphoreHandle_t s_lock;
static speaker_t s_targets[CONTROL_MAX_TARGETS];
static int s_target_count;

/* Volume state */
static float s_volume_db = AIRPLAY_VOLUME_DB;
static float s_volume_persisted = AIRPLAY_VOLUME_DB;

/* ---------------- volume ---------------- */

static void load_volume(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    float db;
    size_t len = sizeof(db);
    if (nvs_get_blob(h, NVS_VOL_KEY, &db, &len) == ESP_OK && len == sizeof(db)) {
        s_volume_db = db;
        s_volume_persisted = db;
        ESP_LOGI(TAG, "restored last volume %.1f dB", db);
    }
    nvs_close(h);
}

static void persist_volume(void)
{
    float db = s_volume_db;
    if (db == s_volume_persisted) {
        return;
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (nvs_set_blob(h, NVS_VOL_KEY, &db, sizeof(db)) == ESP_OK &&
        nvs_commit(h) == ESP_OK) {
        s_volume_persisted = db;
        ESP_LOGI(TAG, "saved volume %.1f dB", db);
    }
    nvs_close(h);
}

float control_get_volume_db(void)
{
    return s_volume_db;
}

void control_set_volume_db(float db)
{
    if (db > 0.0f) {
        db = 0.0f;
    }
    if (db < -144.0f) {
        db = -144.0f;
    }
    s_volume_db = db;
    fire(CONTROL_EVENT_CONFIGURE);
}

void control_persist_volume(void)
{
    persist_volume();
}

/* ---------------- targets ---------------- */

static void seed_default_targets(void)
{
    memset(s_targets, 0, sizeof(s_targets));
    s_target_count = 0;

#if defined(AIRPLAY_TARGET_IP) && defined(AIRPLAY_TARGET_ID)
    if (AIRPLAY_TARGET_IP[0]) {
        strlcpy(s_targets[0].ip, AIRPLAY_TARGET_IP, sizeof(s_targets[0].ip));
        strlcpy(s_targets[0].device_id, AIRPLAY_TARGET_ID,
                sizeof(s_targets[0].device_id));
        strlcpy(s_targets[0].name, "HomePod L", sizeof(s_targets[0].name));
        s_targets[0].port = AIRPLAY_TARGET_PORT;
        s_targets[0].type = SPEAKER_TYPE_AIRPLAY;
        s_target_count = 1;
    }
#endif
#if defined(AIRPLAY_TARGET_IP_R) && defined(AIRPLAY_TARGET_ID_R)
    if (AIRPLAY_TARGET_IP_R[0]) {
        strlcpy(s_targets[1].ip, AIRPLAY_TARGET_IP_R, sizeof(s_targets[1].ip));
        strlcpy(s_targets[1].device_id, AIRPLAY_TARGET_ID_R,
                sizeof(s_targets[1].device_id));
        strlcpy(s_targets[1].name, "HomePod R", sizeof(s_targets[1].name));
        s_targets[1].port = AIRPLAY_TARGET_PORT;
        s_targets[1].type = SPEAKER_TYPE_AIRPLAY;
        s_target_count = 2;
    }
#endif
}

static void load_targets(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        seed_default_targets();
        return;
    }
    targets_blob_t blob;
    size_t len = sizeof(blob);
    if (nvs_get_blob(h, NVS_TARGETS_KEY, &blob, &len) == ESP_OK &&
        len == sizeof(blob) && blob.count >= 0 &&
        blob.count <= CONTROL_MAX_TARGETS) {
        memcpy(s_targets, blob.list, sizeof(s_targets));
        s_target_count = blob.count;
        ESP_LOGI(TAG, "restored %d target(s) from NVS", s_target_count);
    } else {
        seed_default_targets();
    }
    nvs_close(h);
}

static void persist_targets(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    targets_blob_t blob = { 0 };
    blob.count = s_target_count;
    memcpy(blob.list, s_targets, sizeof(blob.list));
    if (nvs_set_blob(h, NVS_TARGETS_KEY, &blob, sizeof(blob)) == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
}

int control_get_targets(speaker_t out[CONTROL_MAX_TARGETS])
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_target_count;
    memcpy(out, s_targets, sizeof(s_targets));
    xSemaphoreGive(s_lock);
    return n;
}

int control_set_targets(const speaker_t *list, int count)
{
    if (count > CONTROL_MAX_TARGETS) {
        count = CONTROL_MAX_TARGETS;
    }
    if (count < 0) {
        count = 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(s_targets, 0, sizeof(s_targets));
    for (int i = 0; i < count; i++) {
        s_targets[i] = list[i];
    }
    s_target_count = count;
    xSemaphoreGive(s_lock);
    persist_targets();

    fire(CONTROL_EVENT_CONFIGURE);
    return 0;
}

/* ---------------- play / stop ---------------- */

void control_request_play(void)
{
    fire(CONTROL_EVENT_PLAY);
}

void control_request_stop(void)
{
    fire(CONTROL_EVENT_STOP);
}

/* ---------------- init ---------------- */

void control_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    load_volume();
    load_targets();
}
