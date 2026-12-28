#include "chromecast.h"

#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cJSON.h"
#include "config.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"

static const char *TAG = "chromecast";

static char s_last_error[128];

const char *chromecast_last_error(void)
{
    return s_last_error[0] ? s_last_error : NULL;
}

static void set_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_error(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vsnprintf(s_last_error, sizeof(s_last_error), fmt, args);
    va_end(args);
    ESP_LOGW(TAG, "%s", s_last_error);
}

#define CAST_PORT             8009
#define CAST_RECV_BUF         4096
#define CAST_NS_CONNECTION    "urn:x-cast:com.google.cast.tp.connection"
#define CAST_NS_RECEIVER      "urn:x-cast:com.google.cast.receiver"
#define CAST_NS_MEDIA         "urn:x-cast:com.google.cast.media"
#define CAST_APP_DEFAULT      "CC1AD845"
/* Cast protocol: protocol_version is the enum CASTV2_1_0 = 0 (varint, not string). */
#define CAST_PROTO_VERSION    0
#define CAST_CONNECT_MSG \
    "{\"type\": \"CONNECT\", \"origin\": {}, \"userAgent\": \"VinylBridge\"," \
    "\"senderInfo\": {\"sdkType\": 2, \"version\": \"15.605.1.3\"," \
    "\"browserVersion\": \"44.0.2403.30\", \"platform\": 4," \
    "\"systemVersion\": \"ESP32-C5\"," \
    "\"connectionType\": 1}}"

typedef struct {
    void *ssl;  /* mbedtls_ssl_context * */
} cast_tls_t;

/* ---------------- protobuf encoder ---------------- */

static int pb_varint(uint8_t *buf, int pos, uint64_t val)
{
    while (val >= 0x80) {
        buf[pos++] = (uint8_t)(val | 0x80);
        val >>= 7;
    }
    buf[pos++] = (uint8_t)val;
    return pos;
}

static int pb_string(uint8_t *buf, int pos, int field_num,
                     const char *str, int len)
{
    int tag = (field_num << 3) | 2;
    pos = pb_varint(buf, pos, (uint64_t)tag);
    pos = pb_varint(buf, pos, (uint64_t)len);
    memcpy(buf + pos, str, len);
    return pos + len;
}

static int pb_varint_field(uint8_t *buf, int pos, int field_num, uint64_t val)
{
    int tag = (field_num << 3) | 0;
    pos = pb_varint(buf, pos, (uint64_t)tag);
    pos = pb_varint(buf, pos, val);
    return pos;
}

static int encode_cast_message(uint8_t *buf,
                               const char *source_id,
                               const char *dest_id,
                               const char *ns,
                               const char *json_payload)
{
    int pos = 0;
    /* Field 1 (protocol_version): varint enum CASTV2_1_0 = 0 */
    pos = pb_varint_field(buf, pos, 1, CAST_PROTO_VERSION);
    pos = pb_string(buf, pos, 2, source_id, (int)strlen(source_id));
    pos = pb_string(buf, pos, 3, dest_id, (int)strlen(dest_id));
    pos = pb_string(buf, pos, 4, ns, (int)strlen(ns));
    pos = pb_varint_field(buf, pos, 5, 0); /* STRING = 0 */
    pos = pb_string(buf, pos, 6, json_payload, (int)strlen(json_payload));
    return pos;
}

/* ---------------- protobuf decoder ---------------- */

static int decode_cast_payload(const uint8_t *data, size_t len,
                               char *out, size_t out_cap)
{
    size_t pos = 0;
    int payload_len = -1;

    while (pos < len) {
        uint64_t tag = 0;
        int shift = 0;
        while (pos < len) {
            uint8_t b = data[pos++];
            tag |= (uint64_t)(b & 0x7F) << shift;
            if ((b & 0x80) == 0) break;
            shift += 7;
        }
        int field_num = (int)(tag >> 3);
        int wire_type = (int)(tag & 0x07);

        if (wire_type == 0) {
            while (pos < len && (data[pos] & 0x80)) pos++;
            pos++;
        } else if (wire_type == 2) {
            uint64_t l = 0;
            int ls = 0;
            while (pos < len) {
                uint8_t b = data[pos++];
                l |= (uint64_t)(b & 0x7F) << ls;
                if ((b & 0x80) == 0) break;
                ls += 7;
            }
            if (pos + l > len) break;

            if (field_num == 6 && (int)l > 0) {
                payload_len = (int)l;
                size_t copy = l < out_cap - 1 ? (size_t)l : out_cap - 1;
                memcpy(out, data + pos, copy);
                out[copy] = '\0';
                return payload_len;
            }
            pos += (size_t)l;
        } else {
            break;
        }
    }
    return payload_len;
}

/* ---------------- I/O helpers ---------------- */

static int tls_read(cast_tls_t *tls, uint8_t *buf, size_t len)
{
    int r = mbedtls_ssl_read((mbedtls_ssl_context *)tls->ssl, buf, len);
    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
        return 0;
    }
    return r;
}

static int tls_write(cast_tls_t *tls, const uint8_t *buf, size_t len)
{
    int r = mbedtls_ssl_write((mbedtls_ssl_context *)tls->ssl, buf, len);
    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
        return 0;
    }
    return r;
}

static char *read_cast_message(cast_tls_t *tls, int timeout_ms)
{
    uint8_t hdr[4];
    int total = 0;
    int64_t deadline = esp_timer_get_time() / 1000 + timeout_ms;

    while (total < 4) {
        int64_t remaining = deadline - esp_timer_get_time() / 1000;
        if (remaining <= 0) return NULL;
        int r = tls_read(tls, hdr + total, 4 - total);
        if (r < 0) return NULL;
        if (r == 0) { vTaskDelay(pdMS_TO_TICKS(50)); continue; }
        total += r;
    }
    uint32_t msg_len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) |
                        ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    if (msg_len == 0 || msg_len > 65536) return NULL;

    uint8_t *msg = malloc(msg_len);
    if (!msg) return NULL;

    total = 0;
    while (total < (int)msg_len) {
        int64_t remaining = deadline - esp_timer_get_time() / 1000;
        if (remaining <= 0) { free(msg); return NULL; }
        int r = tls_read(tls, msg + total, (int)msg_len - total);
        if (r < 0) { free(msg); return NULL; }
        if (r == 0) { vTaskDelay(pdMS_TO_TICKS(50)); continue; }
        total += r;
    }

    char *out = malloc(CAST_RECV_BUF);
    if (!out) { free(msg); return NULL; }

    int plen = decode_cast_payload(msg, msg_len, out, CAST_RECV_BUF);
    free(msg);
    if (plen < 0) { free(out); return NULL; }
    return out;
}

static int send_cast_message(cast_tls_t *tls,
                             const char *source_id,
                             const char *dest_id,
                             const char *ns,
                             const char *json_payload)
{
    uint8_t buf[2048];
    int pb_len = encode_cast_message(buf, source_id, dest_id, ns, json_payload);

    uint8_t wire[4 + 2048];
    wire[0] = (uint8_t)(pb_len >> 24);
    wire[1] = (uint8_t)(pb_len >> 16);
    wire[2] = (uint8_t)(pb_len >> 8);
    wire[3] = (uint8_t)(pb_len);
    memcpy(wire + 4, buf, pb_len);

    size_t total = 0;
    size_t to_send = (size_t)(4 + pb_len);
    while (total < to_send) {
        int r = tls_write(tls, wire + total, to_send - total);
        if (r < 0) return -1;
        if (r == 0) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }
        total += r;
    }
    return 0;
}

static cJSON *expect_json_response(cast_tls_t *tls, const char *type_str,
                                   int timeout_ms)
{
    char *raw = read_cast_message(tls, timeout_ms);
    if (!raw) {
        ESP_LOGE(TAG, "no response received");
        return NULL;
    }
    cJSON *root = cJSON_Parse(raw);
    free(raw);
    if (!root) {
        ESP_LOGE(TAG, "failed to parse response JSON");
        return NULL;
    }
    cJSON *type = cJSON_GetObjectItem(root, "type");
    if (!cJSON_IsString(type) || strcmp(type->valuestring, type_str) != 0) {
        char *dbg = cJSON_PrintUnformatted(root);
        ESP_LOGW(TAG, "expected %s, got %s", type_str,
                 cJSON_IsString(type) ? type->valuestring : "?");
        if (dbg) { ESP_LOGW(TAG, "body: %s", dbg); cJSON_free(dbg); }
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

/* ---------------- TLS lifecycle ---------------- */

static cast_tls_t *tls_connect(const char *host, int port)
{
    cast_tls_t *ctx = calloc(1, sizeof(cast_tls_t));
    if (!ctx) return NULL;

    mbedtls_ssl_context *ssl = calloc(1, sizeof(mbedtls_ssl_context));
    mbedtls_ssl_config *conf = calloc(1, sizeof(mbedtls_ssl_config));
    mbedtls_net_context *net = calloc(1, sizeof(mbedtls_net_context));
    if (!ssl || !conf || !net) {
        free(ssl); free(conf); free(net); free(ctx);
        return NULL;
    }

    mbedtls_net_init(net);
    mbedtls_ssl_init(ssl);
    mbedtls_ssl_config_init(conf);

    char port_str[12];
    snprintf(port_str, sizeof(port_str), "%d", port);

    int ret = mbedtls_net_connect(net, host, port_str, MBEDTLS_NET_PROTO_TCP);
    if (ret != 0) {
        set_error("%s:%d TCP connect failed: -0x%04x", host, port, (unsigned)-ret);
        goto fail;
    }

    ret = mbedtls_ssl_config_defaults(conf, MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM,
                                      MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret != 0) {
        set_error("%s:%d ssl_config_defaults: -0x%04x", host, port, (unsigned)-ret);
        goto fail;
    }

    mbedtls_ssl_conf_authmode(conf, MBEDTLS_SSL_VERIFY_NONE);
    /* In mbedTLS 4.x, the PSA Crypto RNG is used automatically. */

    ret = mbedtls_ssl_setup(ssl, conf);
    if (ret != 0) {
        set_error("%s:%d ssl_setup: -0x%04x", host, port, (unsigned)-ret);
        goto fail;
    }

    ret = mbedtls_ssl_set_hostname(ssl, host);
    if (ret != 0) {
        set_error("%s:%d ssl_set_hostname: -0x%04x", host, port, (unsigned)-ret);
        goto fail;
    }

    mbedtls_ssl_set_bio(ssl, net, mbedtls_net_send, mbedtls_net_recv, NULL);

    while ((ret = mbedtls_ssl_handshake(ssl)) != 0) {
        if (ret != MBEDTLS_ERR_SSL_WANT_READ &&
            ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
            set_error("%s:%d TLS handshake: -0x%04x", host, port, (unsigned)-ret);
            goto fail;
        }
    }

    ctx->ssl = ssl;
    ESP_LOGI(TAG, "TLS connected to %s:%d", host, port);
    return ctx;

fail:
    mbedtls_net_free(net);
    mbedtls_ssl_free(ssl);
    mbedtls_ssl_config_free(conf);
    free(ssl); free(conf); free(net);
    free(ctx);
    return NULL;
}

static void tls_disconnect(cast_tls_t *ctx)
{
    if (!ctx || !ctx->ssl) return;
    mbedtls_ssl_context *ssl = (mbedtls_ssl_context *)ctx->ssl;
    mbedtls_ssl_close_notify(ssl);
    mbedtls_net_context *net = ssl->p_bio;
    int fd = net ? net->fd : -1;
    mbedtls_ssl_free(ssl);
    if (fd >= 0) close(fd);
    free(ssl);
    free(ctx);
}

/* ---------------- helpers ---------------- */

static cast_tls_t *get_tls(chromecast_session_t *sess)
{
    return (cast_tls_t *)sess->tls_ctx;
}

/* ---------------- session API ---------------- */

int chromecast_connect(chromecast_session_t *sess)
{
    if (sess->port <= 0) sess->port = CAST_PORT;

    cast_tls_t *tls = tls_connect(sess->ip, sess->port);
    if (!tls) {
        /* tls_connect already called set_error with details */
        return -1;
    }

    sess->tls_ctx = tls;
    snprintf(sess->source_id, sizeof(sess->source_id), "sender-0");
    snprintf(sess->dest_id, sizeof(sess->dest_id), "receiver-0");
    sess->request_id = 1;

    /* CONNECT to the platform receiver-0 channel with sender info.
     * Fire-and-forget: the Chromecast may or may not echo CONNECT back. */
    if (send_cast_message(tls, sess->source_id, sess->dest_id,
                          CAST_NS_CONNECTION, CAST_CONNECT_MSG) != 0) {
        set_error("%s: CONNECT send failed", sess->ip);
        ESP_LOGE(TAG, "%s: CONNECT send failed", sess->ip);
        tls_disconnect(tls);
        sess->tls_ctx = NULL;
        return -1;
    }

    sess->connected = true;
    ESP_LOGI(TAG, "%s: connected (source %s)", sess->ip, sess->source_id);
    return 0;
}

/* Connect to a destination channel if not already connected. */
static int ensure_channel(chromecast_session_t *sess, const char *dest_id)
{
    cast_tls_t *tls = get_tls(sess);
    if (!tls) return -1;

    if (strcmp(dest_id, "receiver-0") == 0) return 0;

    if (send_cast_message(tls, sess->source_id, dest_id,
                          CAST_NS_CONNECTION, CAST_CONNECT_MSG) != 0) {
        ESP_LOGE(TAG, "%s: CONNECT to %s failed", sess->ip, dest_id);
        return -1;
    }
    /* fire-and-forget per-channel CONNECT */
    ESP_LOGI(TAG, "%s: channel opened to %s", sess->ip, dest_id);
    return 0;
}

int chromecast_setup(chromecast_session_t *sess)
{
    cast_tls_t *tls = get_tls(sess);
    if (!tls) return -1;

    char req[256];
    cJSON *resp;
    char *raw;

    /* GET_STATUS on receiver-0 channel */
    snprintf(req, sizeof(req),
             "{\"type\":\"GET_STATUS\",\"requestId\":%d}", sess->request_id++);
    if (send_cast_message(tls, sess->source_id, sess->dest_id,
                          CAST_NS_RECEIVER, req) != 0) {
        ESP_LOGE(TAG, "%s: GET_STATUS send failed", sess->ip);
        return -1;
    }

    raw = read_cast_message(tls, 5000);
    if (!raw) {
        ESP_LOGE(TAG, "%s: GET_STATUS no response", sess->ip);
        return -1;
    }
    resp = cJSON_Parse(raw);
    free(raw);
    if (!resp) return -1;

    /* Response has type "RECEIVER_STATUS", not "GET_STATUS" */
    cJSON *status = cJSON_GetObjectItem(resp, "status");
    if (status) {
        cJSON *sid = cJSON_GetObjectItem(status, "sessionId");
        cJSON *tid = cJSON_GetObjectItem(status, "transportId");
        if (cJSON_IsString(sid)) {
            strlcpy(sess->session_id, sid->valuestring,
                    sizeof(sess->session_id));
        }
        if (cJSON_IsString(tid)) {
            strlcpy(sess->transport_id, tid->valuestring,
                    sizeof(sess->transport_id));
        }
        cJSON *apps = cJSON_GetObjectItem(status, "applications");
        if (cJSON_IsArray(apps)) {
            cJSON *first = cJSON_GetArrayItem(apps, 0);
            if (first) {
                cJSON *aid = cJSON_GetObjectItem(first, "appId");
                cJSON *at = cJSON_GetObjectItem(first, "transportId");
                if (cJSON_IsString(aid) &&
                    strcmp(aid->valuestring, CAST_APP_DEFAULT) == 0) {
                    sess->app_launched = true;
                    if (cJSON_IsString(at)) {
                        strlcpy(sess->transport_id, at->valuestring,
                                sizeof(sess->transport_id));
                    }
                }
            }
        }
    }
    cJSON_Delete(resp);

    /* LAUNCH Default Media Receiver on receiver-0 if not already running */
    if (!sess->app_launched) {
        snprintf(req, sizeof(req),
                 "{\"type\":\"LAUNCH\",\"requestId\":%d,\"appId\":\"%s\"}",
                 sess->request_id++, CAST_APP_DEFAULT);
        if (send_cast_message(tls, sess->source_id, sess->dest_id,
                              CAST_NS_RECEIVER, req) != 0) {
            ESP_LOGE(TAG, "%s: LAUNCH send failed", sess->ip);
            return -1;
        }

        raw = read_cast_message(tls, 10000);
        if (!raw) {
            ESP_LOGE(TAG, "%s: LAUNCH no response", sess->ip);
            return -1;
        }
        resp = cJSON_Parse(raw);
        free(raw);
        if (resp) {
            /* Response has type "LAUNCH_STATUS" or "RECEIVER_STATUS" */
            cJSON *status_s = cJSON_GetObjectItem(resp, "status");
            if (status_s) {
                cJSON *s_id = cJSON_GetObjectItem(status_s, "sessionId");
                cJSON *t_id = cJSON_GetObjectItem(status_s, "transportId");
                if (cJSON_IsString(s_id)) {
                    strlcpy(sess->session_id, s_id->valuestring,
                            sizeof(sess->session_id));
                }
                if (cJSON_IsString(t_id)) {
                    strlcpy(sess->transport_id, t_id->valuestring,
                            sizeof(sess->transport_id));
                }
            }
            cJSON_Delete(resp);
        }
        sess->app_launched = true;
        ESP_LOGI(TAG, "%s: launched Default Media Receiver", sess->ip);
    } else {
        ESP_LOGI(TAG, "%s: Default Media Receiver already running", sess->ip);
    }

    /* Connect to the app's transport channel before sending media commands */
    if (sess->transport_id[0] &&
        strcmp(sess->transport_id, "receiver-0") != 0) {
        if (ensure_channel(sess, sess->transport_id) != 0) {
            ESP_LOGE(TAG, "%s: failed to open app channel %s", sess->ip,
                     sess->transport_id);
            return -1;
        }
    }

    return 0;
}

int chromecast_start_playback(chromecast_session_t *sess,
                              const char *stream_url)
{
    cast_tls_t *tls = get_tls(sess);
    if (!tls) return -1;

    /* Send LOAD to the app's transport channel (not receiver-0) */
    const char *dest = sess->transport_id[0] ? sess->transport_id :
                       sess->dest_id;

    char load[512];
    snprintf(load, sizeof(load),
             "{\"type\":\"LOAD\",\"requestId\":%d,"
             "\"sessionId\":\"%s\","
             "\"media\":{"
             "\"contentId\":\"%s\","
             "\"contentType\":\"audio/wav\","
             "\"streamType\":\"BUFFERED\""
             "}}",
             sess->request_id++, sess->session_id, stream_url);

    if (send_cast_message(tls, sess->source_id, dest,
                          CAST_NS_MEDIA, load) != 0) {
        ESP_LOGE(TAG, "%s: LOAD send failed", sess->ip);
        return -1;
    }

    char *raw = read_cast_message(tls, 10000);
    if (!raw) {
        ESP_LOGE(TAG, "%s: LOAD no response", sess->ip);
        return -1;
    }
    cJSON *resp = cJSON_Parse(raw);
    free(raw);
    if (!resp) return -1;

    cJSON *status = cJSON_GetObjectItem(resp, "status");
    if (status) {
        cJSON *msid = cJSON_GetObjectItem(status, "mediaSessionId");
        if (cJSON_IsNumber(msid)) {
            sess->media_session_id = msid->valueint;
        }
    }

    cJSON *err_type = cJSON_GetObjectItem(resp, "type");
    if (cJSON_IsString(err_type) && strcmp(err_type->valuestring, "LOAD_FAILED") == 0) {
        ESP_LOGE(TAG, "%s: LOAD failed", sess->ip);
        cJSON_Delete(resp);
        return -1;
    }

    cJSON_Delete(resp);
    ESP_LOGI(TAG, "%s: LOAD sent sessionId=%s dest=%s url=%s",
             sess->ip, sess->session_id, dest, stream_url);
    ESP_LOGI(TAG, "%s: playback started, media session %d",
             sess->ip, sess->media_session_id);
    return 0;
}

int chromecast_feedback(chromecast_session_t *sess)
{
    cast_tls_t *tls = get_tls(sess);
    if (!tls) return -1;

    const char *ping = "{\"type\":\"PING\"}";
    if (send_cast_message(tls, sess->source_id, sess->dest_id,
                          CAST_NS_CONNECTION, ping) != 0) {
        return -1;
    }
    cJSON *resp = expect_json_response(tls, "PONG", 3000);
    if (!resp) return -1;
    cJSON_Delete(resp);
    return 0;
}

int chromecast_set_volume(chromecast_session_t *sess, float scalar)
{
    cast_tls_t *tls = get_tls(sess);
    if (!tls) return -1;

    if (scalar < 0.0f) scalar = 0.0f;
    if (scalar > 1.0f) scalar = 1.0f;

    char req[256];
    snprintf(req, sizeof(req),
             "{\"type\":\"SET_VOLUME\",\"requestId\":%d,"
             "\"volume\":{\"level\":%.2f}}",
             sess->request_id++, scalar);

    if (send_cast_message(tls, sess->source_id, sess->dest_id,
                          CAST_NS_RECEIVER, req) != 0) {
        return -1;
    }
    return 0;
}

void chromecast_teardown(chromecast_session_t *sess)
{
    cast_tls_t *tls = get_tls(sess);
    if (!tls) return;

    if (sess->media_session_id > 0) {
        char stop_req[256];
        snprintf(stop_req, sizeof(stop_req),
                 "{\"type\":\"STOP\",\"requestId\":%d,"
                 "\"mediaSessionId\":%d}",
                 sess->request_id++, sess->media_session_id);
        send_cast_message(tls, sess->source_id, sess->dest_id,
                          CAST_NS_MEDIA, stop_req);
        vTaskDelay(pdMS_TO_TICKS(200));
    }

    send_cast_message(tls, sess->source_id, sess->dest_id,
                      CAST_NS_CONNECTION, "{\"type\":\"CLOSE\"}");
    vTaskDelay(pdMS_TO_TICKS(100));

    tls_disconnect(tls);
    sess->tls_ctx = NULL;
    sess->connected = false;
    sess->app_launched = false;
    sess->media_session_id = 0;
    ESP_LOGI(TAG, "%s: session torn down", sess->ip);
}
