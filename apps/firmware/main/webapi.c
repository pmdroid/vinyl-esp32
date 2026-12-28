/* HTTP control API + mDNS for the Vinyl Bridge.
 *
 * mDNS does double duty: it advertises _vinylbridge._tcp so the Android app can
 * find this device for configuration, and it browses _airplay._tcp and
 * _googlecast._tcp to discover AirPlay receivers and Chromecast devices.
 *
 * REST API (port 80):
 *   GET  /api/status    -> { name, streaming, volume_db, targets:[...] }
 *   GET  /api/speakers  -> { speakers:[ {name, ip, device_id, port, type, model...} ] }
 *   POST /api/select    <- { speakers:[ {name, ip, device_id, port, type} ] } (1-2)
 *   POST /api/play      -> force a session open
 *   POST /api/stop      -> force a session closed
 *   POST /api/volume    <- { db: -15.0 }
 *   GET  /api/stats[?minutes=N] -> { uptime_s, cpu_pct, heap:{...},
 *                                    history:[ {t,cpu,heap,psram} ] }
 */

#include "webapi.h"

#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "mdns.h"

#include "chromecast.h"
#include "config.h"
#include "control.h"
#include "ota.h"
#include "pcm24_stream.h"
#include "sysstats.h"

static const char *TAG = "webapi";

#define MDNS_HOSTNAME      "vinyl-bridge"
#define MDNS_SERVICE_TYPE  "_vinylbridge"
#define MDNS_PROTO         "_tcp"
#define HTTP_PORT          80

/* ---------------- mDNS ---------------- */

static esp_err_t mdns_start(void)
{
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_init failed: %s", esp_err_to_name(err));
        return err;
    }
    mdns_hostname_set(MDNS_HOSTNAME);
    mdns_instance_name_set(DEVICE_NAME);

    mdns_txt_item_t txt[] = {
        { "name", DEVICE_NAME },
        { "version", "1" },
    };
    mdns_service_add(DEVICE_NAME, MDNS_SERVICE_TYPE, MDNS_PROTO, HTTP_PORT,
                     txt, sizeof(txt) / sizeof(txt[0]));
    ESP_LOGI(TAG, "mDNS up: %s.local advertises %s.%s:%d",
             MDNS_HOSTNAME, MDNS_SERVICE_TYPE, MDNS_PROTO, HTTP_PORT);
    return ESP_OK;
}

/* Pull the AirPlay deviceID out of a result's TXT records, if present. */
static const char *txt_lookup(const mdns_result_t *r, const char *key)
{
    for (size_t i = 0; i < r->txt_count; i++) {
        if (r->txt[i].key && strcmp(r->txt[i].key, key) == 0) {
            return r->txt[i].value ? r->txt[i].value : "";
        }
    }
    return NULL;
}

/* Browse _airplay._tcp and return the discovered receivers as a JSON array.
 * Caller owns the returned cJSON. */
static cJSON *discover_speakers(void)
{
    cJSON *arr = cJSON_CreateArray();
    mdns_result_t *results = NULL;

    /* ---- AirPlay receivers ---- */
    esp_err_t err = mdns_query_ptr("_airplay", "_tcp", 2500, 20, &results);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "airplay query failed: %s", esp_err_to_name(err));
    } else {
        for (mdns_result_t *r = results; r != NULL; r = r->next) {
            char ip[16] = { 0 };
            for (mdns_ip_addr_t *a = r->addr; a != NULL; a = a->next) {
                if (a->addr.type == ESP_IPADDR_TYPE_V4) {
                    esp_ip4addr_ntoa(&a->addr.u_addr.ip4, ip, sizeof(ip));
                    break;
                }
            }
            if (ip[0] == '\0') continue;

            cJSON *sp = cJSON_CreateObject();
            cJSON_AddStringToObject(sp, "type", "airplay");
            cJSON_AddStringToObject(sp, "name",
                                     r->instance_name ? r->instance_name : "AirPlay");
            cJSON_AddStringToObject(sp, "ip", ip);
            cJSON_AddNumberToObject(sp, "port", r->port ? r->port : 7000);
            const char *did = txt_lookup(r, "deviceid");
            cJSON_AddStringToObject(sp, "device_id", did ? did : "");
            const char *model = txt_lookup(r, "model");
            if (model) {
                cJSON_AddStringToObject(sp, "model", model);
            }
            const char *tsid = txt_lookup(r, "tsid");
            if (tsid && tsid[0]) {
                cJSON_AddStringToObject(sp, "tsid", tsid);
            }
            const char *gid = txt_lookup(r, "gid");
            if (gid && gid[0]) {
                cJSON_AddStringToObject(sp, "gid", gid);
            }
            const char *pgid = txt_lookup(r, "pgid");
            if (pgid && pgid[0]) {
                cJSON_AddStringToObject(sp, "pgid", pgid);
            }
            const char *igl = txt_lookup(r, "igl");
            cJSON_AddBoolToObject(sp, "leader", igl && igl[0] == '1');
            cJSON_AddItemToArray(arr, sp);
        }
        mdns_query_results_free(results);
        results = NULL;
    }

    /* ---- Chromecast devices ---- */
    err = mdns_query_ptr("_googlecast", "_tcp", 2500, 20, &results);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "chromecast query failed: %s", esp_err_to_name(err));
    } else {
        for (mdns_result_t *r = results; r != NULL; r = r->next) {
            char ip[16] = { 0 };
            for (mdns_ip_addr_t *a = r->addr; a != NULL; a = a->next) {
                if (a->addr.type == ESP_IPADDR_TYPE_V4) {
                    esp_ip4addr_ntoa(&a->addr.u_addr.ip4, ip, sizeof(ip));
                    break;
                }
            }
            if (ip[0] == '\0') continue;

            cJSON *sp = cJSON_CreateObject();
            cJSON_AddStringToObject(sp, "type", "chromecast");
            cJSON_AddStringToObject(sp, "name",
                                     r->instance_name ? r->instance_name : "Chromecast");
            cJSON_AddStringToObject(sp, "ip", ip);
            cJSON_AddNumberToObject(sp, "port", r->port ? r->port : 8009);
            const char *did = txt_lookup(r, "id");
            cJSON_AddStringToObject(sp, "device_id", did ? did : "");
            const char *model = txt_lookup(r, "md");
            if (model) {
                cJSON_AddStringToObject(sp, "model", model);
            }
            /* Google Cast TXT has 'ca' as a numeric device type:
             * 1 = Chromecast Audio, 3 = Chromecast Ultra, 7 = Google Home,
             * etc. Map to a readable string. */
            const char *ca_str = txt_lookup(r, "ca");
            int ca = ca_str ? atoi(ca_str) : 0;
            const char *cast_type = "unknown";
            switch (ca) {
            case 1:  cast_type = "audio"; break;
            case 3:  cast_type = "video"; break;
            case 7:  cast_type = "speaker"; break;
            case 11: cast_type = "display"; break;
            default: break;
            }
            cJSON_AddStringToObject(sp, "cast_type", cast_type);
            cJSON_AddNumberToObject(sp, "cast_port", 8009);
            cJSON_AddItemToArray(arr, sp);
        }
        mdns_query_results_free(results);
    }

    return arr;
}

/* ---------------- HTTP helpers ---------------- */

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return ESP_OK;
}

static cJSON *targets_json(void)
{
    speaker_t list[CONTROL_MAX_TARGETS];
    int n = control_get_targets(list);
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        cJSON *sp = cJSON_CreateObject();
        cJSON_AddStringToObject(sp, "name", list[i].name);
        cJSON_AddStringToObject(sp, "ip", list[i].ip);
        cJSON_AddStringToObject(sp, "device_id", list[i].device_id);
        cJSON_AddNumberToObject(sp, "port", list[i].port);
        cJSON_AddStringToObject(sp, "type",
                                list[i].type == SPEAKER_TYPE_CHROMECAST ?
                                "chromecast" : "airplay");
        if (list[i].cast_type[0]) {
            cJSON_AddStringToObject(sp, "cast_type", list[i].cast_type);
        }
        cJSON_AddNumberToObject(sp, "cast_port", list[i].cast_port);
        cJSON_AddItemToArray(arr, sp);
    }
    return arr;
}

static cJSON *status_json(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "name", DEVICE_NAME);
    cJSON_AddBoolToObject(root, "streaming", control_is_streaming());
    cJSON_AddNumberToObject(root, "volume_db", control_get_volume_db());
    cJSON_AddItemToObject(root, "targets", targets_json());
    const char *cc_err = chromecast_last_error();
    if (cc_err) {
        cJSON_AddStringToObject(root, "chromecast_error", cc_err);
    }
    return root;
}

/* Read the request body into buf (NUL-terminated), capped at cap-1 bytes. */
static int read_body(httpd_req_t *req, char *buf, size_t cap)
{
    size_t want = req->content_len;
    if (want > cap - 1) {
        want = cap - 1;
    }
    size_t total = 0;
    while (total < want) {
        int r = httpd_req_recv(req, buf + total, want - total);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            break;
        }
        total += r;
    }
    buf[total] = '\0';
    return (int)total;
}

/* ---------------- handlers ---------------- */

static esp_err_t status_get(httpd_req_t *req)
{
    return send_json(req, status_json());
}

static esp_err_t speakers_get(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "speakers", discover_speakers());
    return send_json(req, root);
}

static esp_err_t select_post(httpd_req_t *req)
{
    char buf[1024];
    read_body(req, buf, sizeof(buf));

    cJSON *root = cJSON_Parse(buf);
    cJSON *speakers = root ? cJSON_GetObjectItem(root, "speakers") : NULL;
    if (!cJSON_IsArray(speakers)) {
        cJSON_Delete(root);
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "{\"error\":\"expected {speakers:[...]}\"}");
        return ESP_OK;
    }

    speaker_t list[CONTROL_MAX_TARGETS];
    int n = 0;
    cJSON *item;
    cJSON_ArrayForEach(item, speakers) {
        if (n >= CONTROL_MAX_TARGETS) {
            break;
        }
        cJSON *ip = cJSON_GetObjectItem(item, "ip");
        cJSON *did = cJSON_GetObjectItem(item, "device_id");
        cJSON *name = cJSON_GetObjectItem(item, "name");
        cJSON *port = cJSON_GetObjectItem(item, "port");
        cJSON *type = cJSON_GetObjectItem(item, "type");
        if (!cJSON_IsString(ip) || !cJSON_IsString(did)) {
            continue;
        }
        memset(&list[n], 0, sizeof(list[n]));
        strlcpy(list[n].ip, ip->valuestring, sizeof(list[n].ip));
        strlcpy(list[n].device_id, did->valuestring, sizeof(list[n].device_id));
        strlcpy(list[n].name, cJSON_IsString(name) ? name->valuestring : "Speaker",
                sizeof(list[n].name));
        list[n].port = cJSON_IsNumber(port) ? port->valueint :
                       (cJSON_IsString(type) && strcmp(type->valuestring, "chromecast") == 0
                        ? 8009 : 7000);
        if (cJSON_IsString(type) && strcmp(type->valuestring, "chromecast") == 0) {
            list[n].type = SPEAKER_TYPE_CHROMECAST;
        } else {
            list[n].type = SPEAKER_TYPE_AIRPLAY;
        }
        n++;
    }
    cJSON_Delete(root);

    control_set_targets(list, n);
    ESP_LOGI(TAG, "selected %d target(s) via API", n);
    return send_json(req, status_json());
}

static esp_err_t play_post(httpd_req_t *req)
{
    control_request_play();
    return send_json(req, status_json());
}

static esp_err_t stop_post(httpd_req_t *req)
{
    control_request_stop();
    return send_json(req, status_json());
}

static esp_err_t volume_post(httpd_req_t *req)
{
    char buf[128];
    read_body(req, buf, sizeof(buf));
    cJSON *root = cJSON_Parse(buf);
    cJSON *db = root ? cJSON_GetObjectItem(root, "db") : NULL;
    if (cJSON_IsNumber(db)) {
        control_set_volume_db((float)db->valuedouble);
    }
    cJSON_Delete(root);
    return send_json(req, status_json());
}

/* GET /api/stats[?minutes=N]: live CPU/memory plus the recorded history. N
 * limits the history to the last N minutes (default: full retained window). */
static esp_err_t stats_get(httpd_req_t *req)
{
    int minutes = 0;
    size_t qlen = httpd_req_get_url_query_len(req) + 1;
    if (qlen > 1 && qlen <= 64) {
        char q[64];
        char val[12];
        if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
            httpd_query_key_value(q, "minutes", val, sizeof(val)) == ESP_OK) {
            minutes = atoi(val);
        }
    }
    return send_json(req, sysstats_json(minutes));
}

/* GET /api/ota: last OTA result and version info. */
static esp_err_t ota_get(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    char desc[128];
    int code = ota_last_result(desc, sizeof(desc));
    cJSON_AddNumberToObject(root, "code", code);
    cJSON_AddStringToObject(root, "description", desc);

    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running) {
        cJSON_AddStringToObject(root, "running_slot", running->label);
        esp_app_desc_t app_desc;
        if (esp_ota_get_partition_description(running, &app_desc) == ESP_OK) {
            cJSON_AddStringToObject(root, "version", app_desc.version);
            cJSON_AddStringToObject(root, "project", app_desc.project_name);
            cJSON_AddStringToObject(root, "idf_version", app_desc.idf_ver);
        }
    }

    const esp_partition_t *boot = esp_ota_get_boot_partition();
    if (boot) {
        cJSON_AddStringToObject(root, "boot_slot", boot->label);
    }

    return send_json(req, root);
}

/* GET /stream: live 24-bit PCM WAV stream for Chromecast playback.
 * Runs as an async handler so the long-lived stream doesn't block the
 * httpd worker task and other API requests remain responsive. */
typedef struct {
    httpd_req_t *req;
} stream_ctx_t;

static void stream_task(void *arg)
{
    stream_ctx_t *ctx = (stream_ctx_t *)arg;
    static uint8_t buf[PCM_STREAM_FRAME_BYTES * 4];

    for (;;) {
        int r = pcm_stream_ring_read(buf, sizeof(buf), 500);
        if (r < 0) {
            break;
        }
        if (r == 0) {
            memset(buf, 0, PCM_STREAM_FRAME_BYTES);
            r = PCM_STREAM_FRAME_BYTES;
        }
        if (httpd_resp_send_chunk(ctx->req, (const char *)buf, r) != ESP_OK) {
            ESP_LOGW(TAG, "stream: client disconnected");
            break;
        }
    }

    httpd_resp_send_chunk(ctx->req, NULL, 0);
    httpd_req_async_handler_complete(ctx->req);
    free(ctx);
    vTaskDelete(NULL);
}

static esp_err_t stream_get(httpd_req_t *req)
{
    ESP_LOGI(TAG, "stream: client connected");

    struct __attribute__((packed)) {
        char     riff[4];
        uint32_t file_size;
        char     wave[4];
        char     fmt_id[4];
        uint32_t fmt_size;
        uint16_t audio_format;
        uint16_t channels;
        uint32_t sample_rate;
        uint32_t byte_rate;
        uint16_t block_align;
        uint16_t bits_per_sample;
        char     data_id[4];
        uint32_t data_size;
    } wav = {
        .riff = {'R', 'I', 'F', 'F'},
        .file_size = 0xFFFFFFFF,
        .wave = {'W', 'A', 'V', 'E'},
        .fmt_id = {'f', 'm', 't', ' '},
        .fmt_size = 16,
        .audio_format = 1,
        .channels = PCM_STREAM_CHANNELS,
        .sample_rate = 48000,
        .byte_rate = 48000 * PCM_STREAM_CHANNELS * PCM_STREAM_BPS,
        .block_align = PCM_STREAM_CHANNELS * PCM_STREAM_BPS,
        .bits_per_sample = 24,
        .data_id = {'d', 'a', 't', 'a'},
        .data_size = 0xFFFFFFFF,
    };

    httpd_resp_set_type(req, "audio/wav");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");

    /* Transition to async: copy the request handle so the streaming loop
     * can run in a dedicated task without blocking the httpd worker. */
    httpd_req_t *async_req = NULL;
    if (httpd_req_async_handler_begin(req, &async_req) != ESP_OK) {
        ESP_LOGE(TAG, "stream: async handler begin failed");
        return ESP_FAIL;
    }

    if (httpd_resp_send_chunk(async_req ? async_req : req,
                              (const char *)&wav, sizeof(wav)) != ESP_OK) {
        ESP_LOGW(TAG, "stream: failed to send WAV header");
        if (async_req) {
            httpd_req_async_handler_complete(async_req);
        }
        return ESP_FAIL;
    }

    stream_ctx_t *ctx = malloc(sizeof(stream_ctx_t));
    if (!ctx) {
        if (async_req) {
            httpd_resp_send_chunk(async_req, NULL, 0);
            httpd_req_async_handler_complete(async_req);
        }
        return ESP_ERR_NO_MEM;
    }
    ctx->req = async_req;

    xTaskCreate(stream_task, "stream", 4096, ctx, 5, NULL);
    return ESP_OK;
}

static esp_err_t register_handlers(httpd_handle_t server)
{
    const httpd_uri_t routes[] = {
        { .uri = "/api/status",   .method = HTTP_GET,  .handler = status_get },
        { .uri = "/api/speakers", .method = HTTP_GET,  .handler = speakers_get },
        { .uri = "/api/stats",    .method = HTTP_GET,  .handler = stats_get },
        { .uri = "/api/ota",      .method = HTTP_GET,  .handler = ota_get },
        { .uri = "/stream",       .method = HTTP_GET,  .handler = stream_get },
        { .uri = "/api/select",   .method = HTTP_POST, .handler = select_post },
        { .uri = "/api/play",     .method = HTTP_POST, .handler = play_post },
        { .uri = "/api/stop",     .method = HTTP_POST, .handler = stop_post },
        { .uri = "/api/volume",   .method = HTTP_POST, .handler = volume_post },
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        esp_err_t err = httpd_register_uri_handler(server, &routes[i]);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

esp_err_t webapi_start(void)
{
    esp_err_t err = mdns_start();
    if (err != ESP_OK) {
        return err;
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = HTTP_PORT;
    cfg.lru_purge_enable = true;
    cfg.stack_size = 6144;
    cfg.max_uri_handlers = 12;  /* default 8, need 9+ for Chromecast stream */
    /* The BSD socket table is shared with two AirPlay sessions + PTP + mDNS, so
     * keep the control server's footprint small (default is 7). The app makes
     * one short request at a time; LRU-purge recycles idle connections. */
    cfg.max_open_sockets = 3;

    httpd_handle_t server = NULL;
    err = httpd_start(&server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }
    err = register_handlers(server);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "route registration failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "HTTP control API up on port %d", HTTP_PORT);
    return ESP_OK;
}
