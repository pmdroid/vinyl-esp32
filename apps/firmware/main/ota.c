/* OTA update pipeline with rollback and recovery (push mode).
 *
 * A local script sends firmware over TCP port 5001.
 *
 * Protocol (script → ESP32, binary frames over TCP):
 *   OTA_BEGIN: 4-byte magic "OTAB" + u32 LE total_size + 32 raw SHA-256
 *   OTA_CHUNK: 4-byte magic "OTAC" + u32 LE offset + 4096 bytes data
 *   OTA_COMMIT: 4-byte magic "OTAM"
 *   Any other magic or TCP close → abort.
 *
 * Responses (ESP32 → script):
 *   "OTAS" + u8 type + payload
 *   type 0x00 PROGRESS: u8 percentage
 *   type 0x01 COMPLETE: NUL-terminated version string
 *   type 0xFF FAILED:  u16 LE error_code + NUL-terminated description
 */

#include "ota.h"

#include <string.h>
#include <stdbool.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <inttypes.h>
#include <errno.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "psa/crypto.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "config.h"
#include "control.h"

static const char *TAG = "ota";

#define OTA_PORT        5001
#define CHUNK_SIZE      4096
#define OTA_TASK_STACK  8192
#define NVS_NS_OTA      "ota_log"
#define NVS_KEY_RESULT  "last_result"
#define NVS_KEY_DESC    "last_desc"

/* Magic bytes for each frame type. */
#define MAGIC_BEGIN  ((uint32_t)0x4241544F)  /* "OTAB" LE */
#define MAGIC_CHUNK  ((uint32_t)0x4341544F)  /* "OTAC" LE */
#define MAGIC_COMMIT ((uint32_t)0x4D41544F)  /* "OTAM" LE */
#define MAGIC_RESP   ((uint32_t)0x5341544F)  /* "OTAS" LE */

enum ota_state {
    OTA_IDLE,
    OTA_DOWNLOADING,
    OTA_VERIFYING,
    OTA_READY,
    OTA_FAILED,
};

enum resp_type {
    RESP_PROGRESS = 0x00,
    RESP_COMPLETE = 0x01,
    RESP_FAILED   = 0xFF,
};

static volatile enum ota_state s_state = OTA_IDLE;

/* Persist the last OTA result for diagnostics (survives reboot). */
static void persist_result(int code, const char *desc)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_OTA, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_i32(h, NVS_KEY_RESULT, code);
    nvs_set_str(h, NVS_KEY_DESC, desc ? desc : "");
    nvs_commit(h);
    nvs_close(h);
}

int ota_last_result(char *desc_out, size_t desc_cap)
{
    nvs_handle_t h;
    int32_t code = 0;
    if (nvs_open(NVS_NS_OTA, NVS_READONLY, &h) != ESP_OK) {
        if (desc_out && desc_cap) {
            desc_out[0] = '\0';
        }
        return code;
    }
    nvs_get_i32(h, NVS_KEY_RESULT, &code);
    if (desc_out && desc_cap) {
        size_t len = desc_cap;
        if (nvs_get_str(h, NVS_KEY_DESC, desc_out, &len) != ESP_OK) {
            desc_out[0] = '\0';
        }
    }
    nvs_close(h);
    return (int)code;
}

/* Send a typed response frame back to the script. */
static void send_resp(int sock, uint8_t type, const uint8_t *payload,
                      size_t plen)
{
    uint8_t hdr[7];
    memcpy(hdr, "OTAS", 4);
    hdr[4] = type;
    hdr[5] = (uint8_t)(plen & 0xFF);
    hdr[6] = (uint8_t)((plen >> 8) & 0xFF);
    send(sock, hdr, sizeof(hdr), 0);
    if (plen > 0) {
        send(sock, payload, plen, 0);
    }
}

static void send_complete(int sock, const char *version)
{
    send_resp(sock, RESP_COMPLETE, (const uint8_t *)version, strlen(version) + 1);
}

static void send_failed(int sock, uint16_t code, const char *desc)
{
    size_t dlen = strlen(desc) + 1;
    uint8_t buf[2 + 128];
    buf[0] = (uint8_t)(code & 0xFF);
    buf[1] = (uint8_t)((code >> 8) & 0xFF);
    size_t copy = dlen > sizeof(buf) - 2 ? sizeof(buf) - 2 : dlen;
    memcpy(buf + 2, desc, copy);
    buf[2 + copy - 1] = '\0';
    send_resp(sock, RESP_FAILED, buf, 2 + copy);
}

/* Validate that the new image has the same project name and a non-downgrade
 * version. Returns 0 on success, negative on failure. */
static int validate_new_image(const esp_partition_t *part)
{
    esp_app_desc_t new_desc;
    if (esp_ota_get_partition_description(part, &new_desc) != ESP_OK) {
        ESP_LOGE(TAG, "cannot read image description from new partition");
        return -1;
    }

    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) {
        ESP_LOGW(TAG, "no running partition; skipping project/version check");
        return 0;
    }

    esp_app_desc_t run_desc;
    if (esp_ota_get_partition_description(running, &run_desc) != ESP_OK) {
        ESP_LOGW(TAG, "cannot read running partition description");
        return 0;
    }

    if (strcmp(new_desc.project_name, run_desc.project_name) != 0) {
        ESP_LOGE(TAG, "project mismatch: new='%s' running='%s'",
                 new_desc.project_name, run_desc.project_name);
        return -1;
    }

    if (strcmp(new_desc.version, run_desc.version) < 0) {
        ESP_LOGE(TAG, "version downgrade rejected: new='%s' running='%s'",
                 new_desc.version, run_desc.version);
        return -1;
    }

    ESP_LOGI(TAG, "image validated: project='%s' version='%s' (running '%s')",
             new_desc.project_name, new_desc.version, run_desc.version);
    return 0;
}

/* Receive exactly `len` bytes into `buf` from `sock`. Returns 0 on success,
 * -1 on timeout or disconnect. */
static int recv_exact(int sock, uint8_t *buf, size_t len, int timeout_ms)
{
    struct timeval tv = {
        .tv_sec = timeout_ms / 1000,
        .tv_usec = (timeout_ms % 1000) * 1000,
    };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(sock, buf + got, len - got, 0);
        if (n <= 0) {
            return -1;
        }
        got += (size_t)n;
    }
    return 0;
}

/* Process a single OTA push session over an accepted TCP socket. */
static void handle_push_session(int client_sock)
{
    esp_ota_handle_t ota_handle = 0;
    const esp_partition_t *update_part = NULL;
    psa_hash_operation_t sha_ctx = PSA_HASH_OPERATION_INIT;
    uint8_t expected_sha[32];
    uint32_t total_size = 0;
    uint32_t received = 0;
    int result_code = OTA_ERR_NONE;
    const char *result_desc = "success";
    uint8_t chunk_buf[CHUNK_SIZE];

    /* 5-second timeout for the initial BEGIɴ frame. */
    uint8_t hdr[4 + 4 + 32]; /* magic + total_size + sha256 */
    if (recv_exact(client_sock, hdr, sizeof(hdr), 5000) != 0) {
        ESP_LOGE(TAG, "timeout waiting for OTA_BEGIN");
        return;
    }

    uint32_t magic;
    memcpy(&magic, hdr, 4);
    if (magic != MAGIC_BEGIN) {
        ESP_LOGE(TAG, "expected OTA_BEGIN got 0x%08" PRIx32, magic);
        return;
    }
    memcpy(&total_size, hdr + 4, 4);
    memcpy(expected_sha, hdr + 8, 32);

    if (total_size == 0 || total_size > 0x400000) {
        ESP_LOGE(TAG, "invalid total_size %" PRIu32, total_size);
        send_failed(client_sock, OTA_ERR_INVALID_IMAGE, "invalid image size");
        result_code = OTA_ERR_INVALID_IMAGE;
        result_desc = "invalid image size";
        goto done;
    }

    update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part) {
        ESP_LOGE(TAG, "no OTA partition available");
        send_failed(client_sock, OTA_ERR_PARTITION_FULL, "no OTA partition");
        result_code = OTA_ERR_PARTITION_FULL;
        result_desc = "no OTA partition available";
        goto done;
    }

    if (esp_ota_begin(update_part, total_size, &ota_handle) != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed");
        send_failed(client_sock, OTA_ERR_WRITE_FAILURE, "ota begin failed");
        result_code = OTA_ERR_WRITE_FAILURE;
        result_desc = "esp_ota_begin failed";
        goto done;
    }

    if (psa_hash_setup(&sha_ctx, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        ESP_LOGE(TAG, "SHA-256 setup failed");
        result_code = OTA_ERR_INTERNAL;
        result_desc = "SHA-256 setup failed";
        goto done;
    }
    s_state = OTA_DOWNLOADING;
    ESP_LOGI(TAG, "OTA push: %" PRIu32 " bytes → %s", total_size,
             update_part->label);

    /* Receive chunks. Timeout per chunk: 10 seconds. */
    uint8_t last_pct = 0;
    while (received < total_size) {
        if (recv_exact(client_sock, hdr, 4 + 4, 10000) != 0) {
            ESP_LOGE(TAG, "timeout reading chunk header at offset %" PRIu32,
                     received);
            send_failed(client_sock, OTA_ERR_WRITE_FAILURE, "chunk read timeout");
            result_code = OTA_ERR_WRITE_FAILURE;
            result_desc = "chunk header timeout";
            goto abort_ota;
        }

        memcpy(&magic, hdr, 4);
        uint32_t offset;
        memcpy(&offset, hdr + 4, 4);

        if (magic == MAGIC_COMMIT) {
            /* Early commit — script decided to finalize. */
            if (received < total_size) {
                ESP_LOGW(TAG, "early commit at %" PRIu32 "/%" PRIu32,
                         received, total_size);
                result_code = OTA_ERR_INTERNAL;
                result_desc = "early commit, image incomplete";
                send_failed(client_sock, OTA_ERR_INTERNAL, result_desc);
                goto abort_ota;
            }
            goto verify;
        }

        if (magic != MAGIC_CHUNK) {
            ESP_LOGE(TAG, "unexpected magic 0x%08" PRIx32 " at offset %" PRIu32,
                     magic, received);
            result_code = OTA_ERR_INTERNAL;
            result_desc = "unexpected frame";
            send_failed(client_sock, OTA_ERR_INTERNAL, result_desc);
            goto abort_ota;
        }

        if (offset != received) {
            ESP_LOGE(TAG, "offset mismatch: expected %" PRIu32 " got %" PRIu32,
                     received, offset);
            result_code = OTA_ERR_INTERNAL;
            result_desc = "offset mismatch";
            send_failed(client_sock, OTA_ERR_INTERNAL, result_desc);
            goto abort_ota;
        }

        uint32_t chunk_len = total_size - received;
        if (chunk_len > CHUNK_SIZE) {
            chunk_len = CHUNK_SIZE;
        }

        if (recv_exact(client_sock, chunk_buf, chunk_len, 10000) != 0) {
            ESP_LOGE(TAG, "timeout reading chunk data at offset %" PRIu32,
                     received);
            result_code = OTA_ERR_WRITE_FAILURE;
            result_desc = "chunk data timeout";
            send_failed(client_sock, OTA_ERR_WRITE_FAILURE, result_desc);
            goto abort_ota;
        }

        if (psa_hash_update(&sha_ctx, chunk_buf, chunk_len) != PSA_SUCCESS) {
            ESP_LOGE(TAG, "SHA-256 update failed");
            result_code = OTA_ERR_INTERNAL;
            result_desc = "SHA-256 update failed";
            goto abort_ota;
        }

        esp_err_t err = esp_ota_write(ota_handle, chunk_buf, chunk_len);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write at %" PRIu32 " failed: %s",
                     received, esp_err_to_name(err));
            result_code = OTA_ERR_WRITE_FAILURE;
            result_desc = "flash write failed";
            send_failed(client_sock, OTA_ERR_WRITE_FAILURE, result_desc);
            goto abort_ota;
        }

        received += chunk_len;
        uint8_t pct = (uint8_t)(received * 100 / total_size);
        if (pct != last_pct) {
            last_pct = pct;
            if (pct % 10 == 0) {
                ESP_LOGI(TAG, "OTA push: %u%% (%" PRIu32 "/%" PRIu32 ")",
                         pct, received, total_size);
            }
        }
    }

    /* All chunks received — expect OTA_COMMIT to finalize. */
    if (recv_exact(client_sock, hdr, 4, 5000) != 0) {
        ESP_LOGW(TAG, "no OTA_COMMIT after last chunk; proceeding to verify");
    } else {
        memcpy(&magic, hdr, 4);
        if (magic != MAGIC_COMMIT) {
            ESP_LOGW(TAG, "expected OTA_COMMIT got 0x%08" PRIx32 ", verifying anyway",
                     magic);
        }
    }

verify:
    s_state = OTA_VERIFYING;
    ESP_LOGI(TAG, "OTA download complete, verifying...");

    /* Check SHA-256. */
    uint8_t computed_sha[32];
    size_t hash_len;
    if (psa_hash_finish(&sha_ctx, computed_sha, sizeof(computed_sha), &hash_len)
        != PSA_SUCCESS || hash_len != 32) {
        ESP_LOGE(TAG, "SHA-256 finish failed");
        result_code = OTA_ERR_INTERNAL;
        result_desc = "SHA-256 finish failed";
        goto abort_ota;
    }
    if (memcmp(computed_sha, expected_sha, 32) != 0) {
        ESP_LOGE(TAG, "SHA-256 mismatch");
        result_code = OTA_ERR_INVALID_IMAGE;
        result_desc = "SHA-256 checksum mismatch";
        send_failed(client_sock, OTA_ERR_INVALID_IMAGE, result_desc);
        goto abort_ota;
    }

    if (esp_ota_end(ota_handle) != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed");
        result_code = OTA_ERR_WRITE_FAILURE;
        result_desc = "esp_ota_end failed";
        send_failed(client_sock, OTA_ERR_WRITE_FAILURE, result_desc);
        goto done;
    }
    ota_handle = 0;

    if (validate_new_image(update_part) != 0) {
        result_code = OTA_ERR_VERSION_DOWNGRADE;
        result_desc = "version downgrade or project mismatch";
        send_failed(client_sock, OTA_ERR_VERSION_DOWNGRADE, result_desc);
        /* Erase validated-but-rejected partition so it's available again. */
        esp_partition_erase_range(update_part, 0, update_part->size);
        goto done;
    }

    s_state = OTA_READY;
    ESP_LOGI(TAG, "OTA image verified, committing...");

    if (esp_ota_set_boot_partition(update_part) != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed");
        result_code = OTA_ERR_WRITE_FAILURE;
        result_desc = "boot partition set failed";
        send_failed(client_sock, OTA_ERR_WRITE_FAILURE, result_desc);
        goto done;
    }

    esp_app_desc_t desc;
    if (esp_ota_get_partition_description(update_part, &desc) == ESP_OK) {
        send_complete(client_sock, desc.version);
    } else {
        send_complete(client_sock, "unknown");
    }
    result_code = OTA_ERR_NONE;
    result_desc = "success";
    persist_result(OTA_ERR_NONE, "success");

    ESP_LOGI(TAG, "OTA complete, rebooting in 1 second...");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return;

abort_ota:
    if (ota_handle) {
        esp_ota_abort(ota_handle);
        ota_handle = 0;
    }
    /* Erase partial slot so the partition is clean for the next attempt. */
    if (update_part) {
        esp_partition_erase_range(update_part, 0, update_part->size);
    }

done:
    psa_hash_abort(&sha_ctx);
    if (ota_handle) {
        esp_ota_end(ota_handle);
    }
    s_state = OTA_IDLE;
    persist_result(result_code, result_desc);
}

/* TCP server task: accepts one push client at a time. */
static void ota_server_task(void *arg)
{
    (void)arg;
    int listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listen_sock < 0) {
        ESP_LOGE(TAG, "socket() failed: %d", errno);
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(OTA_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };

    if (bind(listen_sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind(:%d) failed: %d", OTA_PORT, errno);
        close(listen_sock);
        vTaskDelete(NULL);
        return;
    }

    if (listen(listen_sock, 1) != 0) {
        ESP_LOGE(TAG, "listen() failed: %d", errno);
        close(listen_sock);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "OTA push server listening on :%d", OTA_PORT);

    for (;;) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_sock = accept(listen_sock,
                                 (struct sockaddr *)&client_addr, &client_len);
        if (client_sock < 0) {
            ESP_LOGW(TAG, "accept() failed: %d", errno);
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        char client_ip[16];
        inet_ntop(AF_INET, &client_addr.sin_addr, client_ip, sizeof(client_ip));
        ESP_LOGI(TAG, "OTA push client connected from %s:%d", client_ip,
                 ntohs(client_addr.sin_port));

        if (control_is_streaming()) {
            ESP_LOGW(TAG, "rejecting OTA push: audio is streaming");
            close(client_sock);
            continue;
        }

        handle_push_session(client_sock);
        close(client_sock);
        ESP_LOGI(TAG, "OTA push session closed, waiting for next client");
    }
}

esp_err_t ota_server_start(void)
{
    if (xTaskCreate(ota_server_task, "ota_srv", OTA_TASK_STACK, NULL, 5, NULL)
        != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* ---------------- Self-test on first boot after OTA ---------------- */

void ota_selftest(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) {
        ESP_LOGW(TAG, "no running partition; skipping self-test");
        return;
    }

    esp_ota_img_states_t ota_state;
    if (esp_ota_get_state_partition(running, &ota_state) != ESP_OK) {
        ESP_LOGW(TAG, "cannot read OTA state; skipping self-test");
        return;
    }

    /* Only self-test when the new image is pending verification. */
    if (ota_state != ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGI(TAG, "OTA state is %d, no self-test needed", ota_state);
        return;
    }

    esp_app_desc_t desc;
    esp_ota_get_partition_description(running, &desc);
    ESP_LOGI(TAG, "self-test: new firmware %s, 15 s to validate...",
             desc.version);

    int64_t deadline = esp_timer_get_time() + 15 * 1000000LL;
    bool passed = true;

    /* Check 1: Wi-Fi is connected to an AP (no scan — the device may be
     * streaming, and a scan would disrupt the radio link). */
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        ESP_LOGI(TAG, "self-test: Wi-Fi connected to %s (rssi %d)",
                 ap.ssid, ap.rssi);
    } else {
        ESP_LOGW(TAG, "self-test: Wi-Fi not connected");
        passed = false;
    }

    /* Check 2: NVS reads succeed for expected keys. */
    nvs_handle_t h;
    if (nvs_open("vinyl", NVS_READONLY, &h) == ESP_OK) {
        float vol;
        size_t len = sizeof(vol);
        if (nvs_get_blob(h, "vol_db", &vol, &len) == ESP_OK) {
            ESP_LOGI(TAG, "self-test: NVS read OK (vol_db=%.1f)", vol);
        } else {
            ESP_LOGW(TAG, "self-test: NVS vol_db read failed (key may be missing)");
            /* Fresh device with no saved volume — not a failure. */
        }
        nvs_close(h);
    } else {
        ESP_LOGI(TAG, "self-test: NVS 'vinyl' namespace not found (fresh device, OK)");
    }

    /* Check 3: no crash in the first 10 seconds. The task WDT covers hangs —
     * if we're still running at this point, we haven't crashed. */
    int64_t now = esp_timer_get_time();
    if (now < deadline) {
        int wait_ms = (int)((deadline - now) / 1000);
        if (wait_ms > 0) {
            vTaskDelay(pdMS_TO_TICKS(wait_ms));
        }
    }

    /* All checks passed — confirm the new firmware. */
    if (passed) {
        esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "self-test passed, firmware marked valid");
        persist_result(OTA_ERR_NONE, "self-test passed");
    } else {
        ESP_LOGW(TAG, "self-test FAILED — not marking valid, rollback on next reset");
        persist_result(OTA_ERR_INTERNAL, "self-test failed");
    }
}
