/* Vinyl Bridge: WM8782 line-in (I2S) -> AirPlay 2 buffered PCM 24/48 to a
 * HomePod stereo pair. Built for the ESP32-C5-DevKitC-1.
 *
 * ESP32-C5 single-core RISC-V 240 MHz, ESP-IDF 6.0.1, FreeRTOS.
 *
 * Task layout (the ESP32-C5 is single-core, so APP_AUDIO_CORE is no-affinity
 * and the scheduler runs everything on one core by priority):
 *   WiFi/lwIP, session manager (pairing, RTSP, anchors, feedback), PTP clock
 *   task, event channel tasks — control plane.
 *   I2S capture + signal gate (prio 23), one sender task per speaker
 *   (prio 20: ChaCha20-Poly1305 + TCP) — audio plane, above the senders so
 *   DMA never waits on crypto.
 *
 * Audio flows capture -> shared frame ring -> two senders. Both speakers
 * get identical seq/timestamps and one shared PTP anchor, which is what
 * keeps a stereo pair sample-locked.
 */

#include <math.h>
#include <string.h>

#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "airplay.h"
#include "airplay2/alac_codec.h"
#include "capture_tap.h"
#include "chromecast.h"
#include "config.h"
#include "control.h"
#include "i2s_capture.h"
#include "ota.h"
#include "pcm24_stream.h"
#include "airplay2/ptp.h"
#include "airplay2/stream.h"
#include "sysstats.h"
#include "telemetry.h"
#include "telemetry_upload.h"
#include "webapi.h"
#include "wifi.h"

static const char *TAG = "app";

/* Anchor lead must cover RECORD/FLUSHBUFFERED/SETRATEANCHORTIME for both
 * speakers; it is also the bridge's end-to-end latency. */
#define ANCHOR_LEAD_MS 4000
#define PAIR_SETTLE_MS 1500

#define SIGNAL_ON_BIT  BIT0
#define SIGNAL_OFF_BIT BIT1
#define SIGNAL_VOL_BIT BIT2

static EventGroupHandle_t s_gate_events;
static volatile bool s_streaming;
static volatile bool s_paused;

static airplay_session_t s_sess[CONTROL_MAX_TARGETS];
static chromecast_session_t s_cc_sess[CONTROL_MAX_TARGETS];

/* How many sessions the current run started; cached so stop_sessions tears
 * down exactly what start_sessions brought up. */
static int s_active_count;

/* Which type spans s_active_count: true = Chromecast, false = AirPlay. */
static bool s_active_is_cc;

/* Cached bridge IPv4 for constructing stream URLs. */
static char s_bridge_ip[16];

/* ---------------- helpers ---------------- */

static void cache_bridge_ip(void)
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif) {
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(netif, &info) == ESP_OK) {
            esp_ip4addr_ntoa(&info.ip, s_bridge_ip, sizeof(s_bridge_ip));
        }
    }
    if (s_bridge_ip[0] == '\0') {
        strlcpy(s_bridge_ip, "127.0.0.1", sizeof(s_bridge_ip));
    }
}

static float db_to_cast_scalar(float db)
{
    /* Chromecast uses 0.0=mute, 1.0=max. Map dB attenuation linearly:
     *   0 dB → 1.0,  -30 dB → 0.0 */
    float s = 1.0f + db / 30.0f;
    if (s < 0.0f) s = 0.0f;
    if (s > 1.0f) s = 1.0f;
    return s;
}

/* ---------------- control event handler ---------------- */

static void on_control_event(control_event_t evt, void *ctx)
{
    (void)ctx;
    switch (evt) {
    case CONTROL_EVENT_PLAY:
        xEventGroupSetBits(s_gate_events, SIGNAL_ON_BIT);
        break;
    case CONTROL_EVENT_STOP:
        xEventGroupSetBits(s_gate_events, SIGNAL_OFF_BIT);
        break;
    case CONTROL_EVENT_CONFIGURE:
        if (s_streaming) {
            /* restart the live session on the new targets/volume: OFF breaks
             * the manager out of its keepalive loop, ON re-arms it. */
            xEventGroupSetBits(s_gate_events, SIGNAL_OFF_BIT | SIGNAL_ON_BIT);
        }
        break;
    }
}

/* ---------------- capture + signal gate ---------------- */

static float frame_dbfs(const uint8_t *frame)
{
    int64_t acc = 0;
    for (int i = 0; i < STREAM_SPF * STREAM_CHANNELS; i++) {
        const uint8_t *p = frame + i * 3;
        int32_t v = (int32_t)p[0] | ((int32_t)p[1] << 8) |
                    ((int32_t)p[2] << 16);
        if (v & 0x800000) {
            v |= ~0xFFFFFF;
        }
        acc += (int64_t)v * v;
    }
    if (acc == 0) {
        return -138.47f;
    }
    float mean_sq = (float)acc / (STREAM_SPF * STREAM_CHANNELS);
    return 10.0f * log10f(mean_sq) - 138.47f;
}

static void capture_task(void *arg)
{
    static uint8_t frame[STREAM_FRAME_BYTES];
#if STREAM_CODEC_ALAC
    static uint8_t encbuf[ALAC_MAX_FRAME_BYTES];
#endif

    bool gate_open = false;
    int64_t loud_since_us = 0;
    int64_t quiet_since_us = 0;
    uint32_t stream_log_frames = 0;
    int64_t stream_log_start_us = 0;
    float stream_log_max_db = -120.0f;

    for (;;) {
        int got = i2s_capture_read_packed(frame, STREAM_SPF);
        if (got < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (got < STREAM_SPF) {
            continue;
        }

        float db = frame_dbfs(frame);
        telemetry_feed_audio(db);
        int64_t now = esp_timer_get_time();

        capture_tap_feed(frame, STREAM_FRAME_BYTES);

        /* Feed PCM ring for Chromecast streaming: raw 24-bit PCM as-is. */
        pcm_stream_ring_write(frame, STREAM_FRAME_BYTES);

        if (!gate_open) {
            if (db > AUDIO_START_THRESHOLD_DB) {
                if (loud_since_us == 0) {
                    loud_since_us = now;
                } else if (now - loud_since_us >
                           (int64_t)AUDIO_START_HOLD_MS * 1000) {
                    gate_open = true;
                    quiet_since_us = 0;
                    ESP_LOGI(TAG, "signal detected (%.1f dBFS), opening", db);
                    xEventGroupSetBits(s_gate_events, SIGNAL_ON_BIT);
                }
            } else {
                loud_since_us = 0;
            }
        } else {
            if (db < AUDIO_STOP_THRESHOLD_DB) {
                if (quiet_since_us == 0) {
                    quiet_since_us = now;
                } else if (now - quiet_since_us >
                           (int64_t)AUDIO_STOP_TIMEOUT_SEC * 1000000) {
                    gate_open = false;
                    loud_since_us = 0;
                    ESP_LOGI(TAG, "silence timeout, closing");
                    xEventGroupSetBits(s_gate_events, SIGNAL_OFF_BIT);
                }
            } else {
                quiet_since_us = 0;
            }
        }

        if (s_streaming) {
            if (s_paused) {
                memset(frame, 0, STREAM_FRAME_BYTES);
            }
#if STREAM_CODEC_ALAC
            int enc = alac_encode_frame(frame, STREAM_FRAME_BYTES, encbuf);
            if (enc > 0) {
                stream_ring_write(encbuf, (uint16_t)enc);
            }
#else
            stream_ring_write(frame, STREAM_FRAME_BYTES);
#endif
            if (stream_log_start_us == 0) {
                stream_log_start_us = now;
                stream_log_max_db = db;
            }
            if (db > stream_log_max_db) {
                stream_log_max_db = db;
            }
            stream_log_frames += STREAM_SPF;
            if (now - stream_log_start_us >= 1000000) {
                ESP_LOGI(TAG,
                         "capture -> ring: %u samples, latest %.1f dBFS, peak %.1f dBFS",
                         (unsigned)stream_log_frames, db, stream_log_max_db);
                stream_log_frames = 0;
                stream_log_start_us = now;
                stream_log_max_db = -120.0f;
            }
        } else {
            stream_log_frames = 0;
            stream_log_start_us = 0;
            stream_log_max_db = -120.0f;
        }
    }
}

/* ---------------- session manager ---------------- */

static void make_group_uuid(char *out, size_t cap)
{
    uint8_t b[16];
    esp_fill_random(b, sizeof(b));
    b[6] = (b[6] & 0x0F) | 0x40;
    b[8] = (b[8] & 0x3F) | 0x80;
    snprintf(out, cap,
             "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-"
             "%02X%02X%02X%02X%02X%02X",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9],
             b[10], b[11], b[12], b[13], b[14], b[15]);
}

static void stop_sessions(void)
{
    s_streaming = false;
    control_persist_volume();

    if (s_active_is_cc) {
        for (int i = 0; i < s_active_count; i++) {
            chromecast_teardown(&s_cc_sess[i]);
        }
    } else {
        for (int i = 0; i < s_active_count; i++) {
            airplay_teardown(&s_sess[i]);
        }
        ptp_stop();
    }
    s_active_count = 0;
}

static int start_airplay_sessions(speaker_t *targets, int count)
{
    char group_uuid[40];
    make_group_uuid(group_uuid, sizeof(group_uuid));

    memset(s_sess, 0, sizeof(s_sess));
    s_active_count = count;
    s_active_is_cc = false;
    for (int i = 0; i < count; i++) {
        strlcpy(s_sess[i].ip, targets[i].ip, sizeof(s_sess[i].ip));
        strlcpy(s_sess[i].device_id, targets[i].device_id,
                sizeof(s_sess[i].device_id));
        s_sess[i].port = targets[i].port ? targets[i].port : AIRPLAY_TARGET_PORT;
    }

    for (int i = 0; i < count; i++) {
        if (airplay_connect(&s_sess[i]) != 0) goto fail;
        if (airplay_setup(&s_sess[i], group_uuid, control_get_volume_db(),
                          i == 0) != 0) goto fail;
    }

    if (count > 1) {
        ESP_LOGI(TAG, "letting stereo pair settle for %d ms", PAIR_SETTLE_MS);
        vTaskDelay(pdMS_TO_TICKS(PAIR_SETTLE_MS));
    }

    if (!ptp_wait_ready(5000)) {
        ESP_LOGW(TAG, "PTP not locked yet; anchor may be rejected");
    }

    uint32_t seq0 = esp_random() & 0xFFFF;
    uint32_t ts0 = 22050 + STREAM_SAMPLE_RATE;

    ptp_anchor_t anchor = { 0 };
    if (!ptp_anchor_after(ANCHOR_LEAD_MS, &anchor)) {
        ESP_LOGW(TAG, "no PTP anchor available, sending zero anchor");
    }

    stream_ring_reset();
    for (int i = 0; i < count; i++) {
        if (airplay_start_playback(&s_sess[i], seq0, ts0, &anchor) != 0) {
            goto fail;
        }
    }

    s_paused = false;
    s_streaming = true;
    if (count > 1) {
        ESP_LOGI(TAG, "streaming to %s + %s (group %s)", s_sess[0].ip,
                 s_sess[1].ip, group_uuid);
    } else {
        ESP_LOGI(TAG, "streaming to %s (group %s)", s_sess[0].ip, group_uuid);
    }
    return 0;

fail:
    stop_sessions();
    return -1;
}

static int start_chromecast_sessions(speaker_t *targets, int count)
{
    char stream_url[128];
    cache_bridge_ip();
    snprintf(stream_url, sizeof(stream_url), "http://%s:80/stream", s_bridge_ip);

    memset(s_cc_sess, 0, sizeof(s_cc_sess));
    s_active_count = count;
    s_active_is_cc = true;
    for (int i = 0; i < count; i++) {
        strlcpy(s_cc_sess[i].ip, targets[i].ip, sizeof(s_cc_sess[i].ip));
        s_cc_sess[i].port = targets[i].cast_port ? targets[i].cast_port : 8009;
    }

    pcm_stream_ring_reset();

    for (int i = 0; i < count; i++) {
        if (chromecast_connect(&s_cc_sess[i]) != 0) {
            ESP_LOGE(TAG, "%s: chromecast connect failed", targets[i].ip);
            goto fail;
        }
    }

    if (count > 1) {
        ESP_LOGI(TAG, "letting cast devices settle for %d ms", PAIR_SETTLE_MS);
        vTaskDelay(pdMS_TO_TICKS(PAIR_SETTLE_MS));
    }

    float db = control_get_volume_db();
    for (int i = 0; i < count; i++) {
        if (chromecast_setup(&s_cc_sess[i]) != 0) {
            ESP_LOGE(TAG, "%s: chromecast setup failed", targets[i].ip);
            goto fail;
        }
        /* Set volume LOW before starting playback to avoid blasting */
        chromecast_set_volume(&s_cc_sess[i], db_to_cast_scalar(db));
        if (chromecast_start_playback(&s_cc_sess[i], stream_url) != 0) {
            ESP_LOGE(TAG, "%s: chromecast start playback failed", targets[i].ip);
            goto fail;
        }
    }

    s_paused = false;
    s_streaming = true;
    if (count > 1) {
        ESP_LOGI(TAG, "streaming to Chromecast %s + %s (url %s)",
                 s_cc_sess[0].ip, s_cc_sess[1].ip, stream_url);
    } else {
        ESP_LOGI(TAG, "streaming to Chromecast %s (url %s)",
                 s_cc_sess[0].ip, stream_url);
    }
    return 0;

fail:
    stop_sessions();
    return -1;
}

static int start_sessions(void)
{
    speaker_t targets[CONTROL_MAX_TARGETS];
    int count = control_get_targets(targets);
    if (count <= 0) {
        ESP_LOGW(TAG, "no targets selected; nothing to stream to");
        return -1;
    }

    /* Route to the appropriate handler based on target type.
     * Mixed AirPlay+Chromecast is not supported in a single session. */
    if (targets[0].type == SPEAKER_TYPE_CHROMECAST) {
        return start_chromecast_sessions(targets, count);
    }
    return start_airplay_sessions(targets, count);
}

static void on_volume_event(double scalar)
{
    if (!s_streaming) {
        return;
    }
    float db;
    if (scalar <= 0.0) {
        db = -144.0f;
    } else {
        if (scalar > 1.0) {
            scalar = 1.0;
        }
        db = -30.0f + 30.0f * (float)scalar;
    }
    control_set_volume_db(db);
}

static void on_command_event(const char *value)
{
    if (strcmp(value, "pause") == 0) {
        s_paused = true;
    } else if (strcmp(value, "play") == 0) {
        s_paused = false;
    } else if (strcmp(value, "playPause") == 0) {
        s_paused = !s_paused;
    } else {
        return;
    }
    ESP_LOGI(TAG, "transport %s -> %s", value, s_paused ? "paused" : "playing");
}

static void manager_task(void *arg)
{
    for (;;) {
        xEventGroupWaitBits(s_gate_events, SIGNAL_ON_BIT, pdTRUE, pdFALSE,
                            portMAX_DELAY);

        int backoff_ms = 2000;
        while (start_sessions() != 0) {
            ESP_LOGE(TAG, "session start failed, retrying in %d ms",
                     backoff_ms);
            vTaskDelay(pdMS_TO_TICKS(backoff_ms));
            if (backoff_ms < 30000) {
                backoff_ms *= 2;
            }
            if (xEventGroupGetBits(s_gate_events) & SIGNAL_OFF_BIT) {
                break;
            }
        }
        if (!s_streaming) {
            xEventGroupClearBits(s_gate_events, SIGNAL_OFF_BIT);
            continue;
        }

        xEventGroupClearBits(s_gate_events, SIGNAL_VOL_BIT);
        for (;;) {
            EventBits_t bits = xEventGroupWaitBits(s_gate_events,
                                                    SIGNAL_OFF_BIT | SIGNAL_VOL_BIT,
                                                    pdTRUE, pdFALSE,
                                                    pdMS_TO_TICKS(2000));
            if (bits & SIGNAL_OFF_BIT) {
                ESP_LOGI(TAG, "closing sessions (silence)");
                break;
            }
            if (bits & SIGNAL_VOL_BIT) {
                float db = control_get_volume_db();
                ESP_LOGI(TAG, "applying volume %.1f dB to %d speaker(s)", db,
                         s_active_count);
                for (int i = 0; i < s_active_count; i++) {
                    if (s_active_is_cc) {
                        chromecast_set_volume(&s_cc_sess[i],
                                              db_to_cast_scalar(db));
                    } else {
                        airplay_set_volume(&s_sess[i], db);
                    }
                }
            }
            bool feedback_ok = true;
            bool senders_alive = s_active_is_cc; /* Chromecast has no sender tasks */
            for (int i = 0; i < s_active_count; i++) {
                if (s_active_is_cc) {
                    if (chromecast_feedback(&s_cc_sess[i]) != 0) {
                        feedback_ok = false;
                    }
                } else {
                    if (airplay_feedback(&s_sess[i]) != 0) {
                        feedback_ok = false;
                    }
                    if (s_sess[i].sender.task) {
                        senders_alive = true;
                    }
                }
            }
            if (!feedback_ok) {
                ESP_LOGW(TAG, "feedback failed on a speaker, continuing");
            }
            if (!senders_alive) {
                ESP_LOGE(TAG, "session lost (senders stopped)");
                xEventGroupSetBits(s_gate_events, SIGNAL_ON_BIT);
                break;
            }
        }
        stop_sessions();
        ESP_LOGI(TAG, "sessions closed");
    }
}

/* ---------------- control API (delegated to control.c) ---------------- */

bool control_is_streaming(void)
{
    return s_streaming;
}

/* ---------------- init ---------------- */

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    control_init();

    ESP_ERROR_CHECK(wifi_connect());

    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    if (esp_netif_sntp_init(&sntp) == ESP_OK) {
        ESP_LOGI(TAG, "waiting for NTP time sync (5s)...");
        esp_err_t sync_err = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(5000));
        if (sync_err == ESP_OK) {
            ESP_LOGI(TAG, "NTP time synced");
        } else {
            ESP_LOGW(TAG, "NTP sync timeout — clock may be wrong");
        }
    } else {
        ESP_LOGW(TAG, "NTP init failed — clock may be wrong");
    }

    ota_selftest();

    ESP_ERROR_CHECK(webapi_start());

    ESP_ERROR_CHECK(sysstats_start());

    ESP_ERROR_CHECK(telemetry_upload_start());

    ESP_ERROR_CHECK(capture_tap_start());

    ESP_ERROR_CHECK(ota_server_start());

    ESP_ERROR_CHECK(i2s_capture_init());
    ESP_ERROR_CHECK(i2s_capture_start());
    ESP_ERROR_CHECK(stream_ring_init() == 0 ? ESP_OK : ESP_FAIL);
#if STREAM_CODEC_ALAC
    ESP_ERROR_CHECK(alac_encoder_init() == 0 ? ESP_OK : ESP_FAIL);
#endif
    /* PCM24 ring is optional (Chromecast only): warn on failure but don't
     * abort, so a memory-short device can still function as AirPlay-only. */
    if (pcm_stream_ring_init() != 0) {
        ESP_LOGW(TAG, "PCM24 ring init failed — Chromecast streaming unavailable");
    }

    s_gate_events = xEventGroupCreate();
    control_set_event_handler(on_control_event, NULL);
    event_channel_set_volume_cb(on_volume_event);
    event_channel_set_command_cb(on_command_event);

    xTaskCreatePinnedToCore(capture_task, "capture", 10240, NULL, 23, NULL,
                            APP_AUDIO_CORE);
    xTaskCreatePinnedToCore(manager_task, "manager", 12288, NULL, 12, NULL, 0);

    speaker_t _t[CONTROL_MAX_TARGETS];
    int _n = control_get_targets(_t);
    ESP_LOGI(TAG, "%s ready: line-in -> %d selected speaker(s); configure via "
             "http://%s.local/api", DEVICE_NAME, _n, "vinyl-bridge");
}
