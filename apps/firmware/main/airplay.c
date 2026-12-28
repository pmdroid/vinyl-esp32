#include "airplay.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "airplay2/bplist.h"
#include "config.h"
#include "airplay2/pairing.h"

static const char *TAG = "airplay";

#if STREAM_CODEC_ALAC
#include "airplay2/alac_codec.h"
#define STREAM_AUDIO_FORMAT AIRPLAY_AUDIO_FORMAT_ALAC48000_24_2
#define STREAM_CT AIRPLAY_COMPRESSION_ALAC
#define STREAM_SSRC STREAM_SSRC_ALAC48000_24
#else
#define STREAM_AUDIO_FORMAT AIRPLAY_AUDIO_FORMAT_PCM48000_24_2
#define STREAM_CT AIRPLAY_COMPRESSION_PCM
#define STREAM_SSRC STREAM_SSRC_PCM48000_24
#endif

int airplay_connect(airplay_session_t *sess)
{
    sess->local_control_sock = -1;
    sess->stream_id = -1;

    if (rtsp_connect(&sess->conn, sess->ip, sess->port) != 0) {
        return -1;
    }

    if (pairing_transient_pair_setup(&sess->conn, sess->ip, sess->port,
                                     sess->secret) != 0) {
        ESP_LOGE(TAG, "%s: pairing failed", sess->ip);
        rtsp_close(&sess->conn);
        return -1;
    }
    if (rtsp_enable_encryption(&sess->conn, sess->secret,
                               sizeof(sess->secret)) != 0) {
        rtsp_close(&sess->conn);
        return -1;
    }

    sess->session_num = esp_random();
    snprintf(sess->rtsp_url, sizeof(sess->rtsp_url), "rtsp://%s/%u",
             sess->conn.local_ip, (unsigned)sess->session_num);

    rtsp_response_t resp;
    if (rtsp_request(&sess->conn, "GET", "/info", NULL, NULL, NULL, 0,
                     &resp) != 0 ||
        resp.status_code != 200) {
        ESP_LOGE(TAG, "%s: GET /info failed", sess->ip);
        rtsp_response_free(&resp);
        rtsp_close(&sess->conn);
        return -1;
    }
    rtsp_response_free(&resp);

    sess->connected = true;
    ESP_LOGI(TAG, "%s: connected and encrypted (session %u)", sess->ip,
             (unsigned)sess->session_num);
    return 0;
}

static int do_plist_request(airplay_session_t *sess, const char *method,
                            const char *url, bp_node_t *body /* consumed */,
                            rtsp_response_t *resp)
{
    uint8_t *data = NULL;
    size_t data_len = 0;
    int ret = bp_serialize(body, &data, &data_len);
    bp_free(body);
    if (ret != 0) {
        return -1;
    }
    ret = rtsp_request(&sess->conn, method, url, NULL, NULL, data, data_len,
                       resp);
    free(data);
    return ret;
}

/* Base SETUP, mirroring the Go sender's PTP variant: a Mac-identity sender,
 * ekey/eiv/et present, timingPeerInfo/-List naming our local address. */
static bp_node_t *build_base_setup(airplay_session_t *sess,
                                   const char *group_uuid)
{
    uint8_t ekey[16], eiv[16];
    esp_fill_random(ekey, sizeof(ekey));
    esp_fill_random(eiv, sizeof(eiv));

    bp_node_t *d = bp_dict();
    bp_dict_set(d, "deviceID", bp_string(sess->device_id));
    bp_dict_set(d, "macAddress", bp_string(sess->device_id));
    bp_dict_set(d, "name", bp_string(DEVICE_NAME));
    bp_dict_set(d, "sessionUUID", bp_string(group_uuid));
    bp_dict_set(d, "groupContainsGroupLeader", bp_bool(false));
    bp_dict_set(d, "isMultiSelectAirPlay", bp_bool(true));
    bp_dict_set(d, "model", bp_string("MacBookPro18,3"));
    bp_dict_set(d, "osName", bp_string("Mac OS X"));
    bp_dict_set(d, "osVersion", bp_string("15.5"));
    bp_dict_set(d, "osBuildVersion", bp_string("24F74"));
    bp_dict_set(d, "sourceVersion", bp_string("960.4.3"));
    bp_dict_set(d, "groupUUID", bp_string(group_uuid));
    bp_dict_set(d, "senderSupportsRelay", bp_bool(true));
    bp_dict_set(d, "statsCollectionEnabled", bp_bool(false));
    bp_dict_set(d, "timingProtocol", bp_string("PTP"));
    bp_dict_set(d, "ekey", bp_data(ekey, sizeof(ekey)));
    bp_dict_set(d, "eiv", bp_data(eiv, sizeof(eiv)));
    bp_dict_set(d, "et", bp_int(0));

    bp_node_t *peer = bp_dict();
    bp_node_t *addrs = bp_array();
    bp_array_append(addrs, bp_string(sess->conn.local_ip));
    bp_dict_set(peer, "Addresses", addrs);
    bp_dict_set(peer, "ID", bp_string(group_uuid));
    bp_dict_set(peer, "SupportsClockPortMatchingOverride", bp_bool(true));
    bp_dict_set(d, "timingPeerInfo", peer);

    bp_node_t *peer2 = bp_dict();
    bp_node_t *addrs2 = bp_array();
    bp_array_append(addrs2, bp_string(sess->conn.local_ip));
    bp_dict_set(peer2, "Addresses", addrs2);
    bp_dict_set(peer2, "ID", bp_string(group_uuid));
    bp_dict_set(peer2, "SupportsClockPortMatchingOverride", bp_bool(true));
    bp_node_t *peer_list = bp_array();
    bp_array_append(peer_list, peer2);
    bp_dict_set(d, "timingPeerList", peer_list);

    return d;
}

/* A local UDP control socket: never used for buffered audio, but SETUP
 * advertises its port and receivers expect it to exist. */
static int bind_control_socket(airplay_session_t *sess, int *port_out)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return -1;
    }
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(sock);
        return -1;
    }
    socklen_t alen = sizeof(addr);
    if (getsockname(sock, (struct sockaddr *)&addr, &alen) != 0) {
        close(sock);
        return -1;
    }
    sess->local_control_sock = sock;
    *port_out = ntohs(addr.sin_port);
    return 0;
}

int airplay_setup(airplay_session_t *sess, const char *group_uuid,
                  float volume_db, bool start_ptp)
{
    rtsp_response_t resp = { 0 };

    /* ---- base SETUP ---- */
    if (do_plist_request(sess, "SETUP", sess->rtsp_url,
                         build_base_setup(sess, group_uuid), &resp) != 0 ||
        resp.status_code != 200 || !resp.body) {
        ESP_LOGE(TAG, "%s: base SETUP failed (%d)", sess->ip,
                 resp.status_code);
        rtsp_response_free(&resp);
        return -1;
    }
    bp_node_t *base = bp_parse(resp.body, resp.body_len);
    rtsp_response_free(&resp);
    int64_t event_port = 0;
    if (base) {
        bp_get_int(base, "eventPort", &event_port);
        bp_free(base);
    }
    sess->event_port = (int)event_port;
    ESP_LOGI(TAG, "%s: base SETUP ok, eventPort=%d", sess->ip,
             sess->event_port);

    if (sess->event_port > 0) {
        if (event_channel_start(&sess->events, sess->ip, sess->event_port,
                                sess->secret, sizeof(sess->secret)) != 0) {
            ESP_LOGW(TAG, "%s: event channel failed (continuing)", sess->ip);
        }
    }

    /* The receiver only admits us to its timing group once we both appear
     * in SETUP and speak PTP; start the clock before the stream SETUP like
     * the reference sender does. */
    if (start_ptp) {
        if (ptp_start(sess->ip) != 0) {
            ESP_LOGW(TAG, "%s: PTP start failed (anchor will be rejected)",
                     sess->ip);
        }
    }

    /* ---- stream SETUP (buffered PCM 24/48 stereo) ---- */
    int control_port = 0;
    if (bind_control_socket(sess, &control_port) != 0) {
        return -1;
    }

    bp_node_t *stream = bp_dict();
    bp_dict_set(stream, "type", bp_int(AIRPLAY_STREAM_TYPE_BUFFERED));
    bp_dict_set(stream, "audioMode", bp_string("default"));
    bp_dict_set(stream, "audioFormat", bp_int(STREAM_AUDIO_FORMAT));
    bp_dict_set(stream, "ct", bp_int(STREAM_CT));
#if STREAM_CODEC_ALAC
    {
        uint8_t cookie[ALAC_COOKIE_MAX];
        int clen = alac_magic_cookie(cookie, sizeof(cookie));
        if (clen > 0) {
            bp_dict_set(stream, "asc", bp_data(cookie, clen));
        } else {
            ESP_LOGE(TAG, "%s: ALAC cookie unavailable", sess->ip);
        }
    }
#endif
    bp_dict_set(stream, "isMedia", bp_bool(true));
    bp_dict_set(stream, "shk", bp_data(sess->secret, 32));
    bp_dict_set(stream, "spf", bp_int(STREAM_SPF));
    bp_dict_set(stream, "sr", bp_int(STREAM_SAMPLE_RATE));
    bp_dict_set(stream, "supportsDynamicStreamID", bp_bool(true));
    bp_dict_set(stream, "streamConnectionID", bp_int(sess->session_num));
    bp_dict_set(stream, "controlPort", bp_int(control_port));
    bp_dict_set(stream, "latencyMin", bp_int(STREAM_SAMPLE_RATE / 2));
    /* Must exceed the 4s playout anchor lead (app_main ANCHOR_LEAD_MS) so the
     * receiver — especially the stereo follower — sizes its buffer to read
     * the full lead ahead instead of capping read-ahead and stalling its TCP
     * receive window. */
    bp_dict_set(stream, "latencyMax", bp_int(STREAM_SAMPLE_RATE * 5));
    bp_node_t *streams = bp_array();
    bp_array_append(streams, stream);
    bp_node_t *body = bp_dict();
    bp_dict_set(body, "streams", streams);

    if (do_plist_request(sess, "SETUP", sess->rtsp_url, body, &resp) != 0 ||
        resp.status_code != 200 || !resp.body) {
        ESP_LOGE(TAG, "%s: stream SETUP failed (%d)", sess->ip,
                 resp.status_code);
        rtsp_response_free(&resp);
        return -1;
    }
    bp_node_t *sr = bp_parse(resp.body, resp.body_len);
    rtsp_response_free(&resp);
    sess->data_port = 0;
    if (sr) {
        bp_node_t *arr = bp_dict_get(sr, "streams");
        if (arr && arr->type == BP_ARRAY) {
            for (size_t i = 0; i < arr->u.array.count; i++) {
                bp_node_t *st = arr->u.array.items[i];
                int64_t type = 0;
                bp_get_int(st, "type", &type);
                if (type == AIRPLAY_STREAM_TYPE_BUFFERED) {
                    int64_t v;
                    if (bp_get_int(st, "dataPort", &v)) {
                        sess->data_port = (int)v;
                    }
                    if (bp_get_int(st, "streamID", &v)) {
                        sess->stream_id = v;
                    }
                }
            }
        }
        bp_free(sr);
    }
    if (sess->data_port <= 0) {
        ESP_LOGE(TAG, "%s: stream SETUP response missing dataPort", sess->ip);
        return -1;
    }
    ESP_LOGI(TAG, "%s: stream SETUP ok, streamID=%lld dataPort=%d", sess->ip,
             (long long)sess->stream_id, sess->data_port);

    /* ---- SETPEERS: receiver first, then us ---- */
    bp_node_t *peers = bp_array();
    bp_array_append(peers, bp_string(sess->ip));
    bp_array_append(peers, bp_string(sess->conn.local_ip));
    if (do_plist_request(sess, "SETPEERS", sess->rtsp_url, peers, &resp) ==
        0) {
        if (resp.status_code != 200) {
            ESP_LOGW(TAG, "%s: SETPEERS returned %d (continuing)", sess->ip,
                     resp.status_code);
        }
        rtsp_response_free(&resp);
    }

    if (airplay_set_volume(sess, volume_db) != 0) {
        ESP_LOGW(TAG, "%s: set volume failed (continuing)", sess->ip);
    }

    return 0;
}

int airplay_start_playback(airplay_session_t *sess, uint32_t seq0,
                           uint32_t ts0, const ptp_anchor_t *anchor)
{
    rtsp_response_t resp = { 0 };

    /* RECORD with the buffered stream's start position */
    bp_node_t *rec_stream = bp_dict();
    bp_dict_set(rec_stream, "streamID", bp_int((uint64_t)sess->stream_id));
    bp_dict_set(rec_stream, "seq", bp_int(seq0));
    bp_dict_set(rec_stream, "rtpTime", bp_int(ts0));
    bp_dict_set(rec_stream, "rate", bp_real(1.0));
    bp_node_t *rec_streams = bp_array();
    bp_array_append(rec_streams, rec_stream);
    bp_node_t *rec = bp_dict();
    bp_dict_set(rec, "streams", rec_streams);

    if (do_plist_request(sess, "RECORD", sess->rtsp_url, rec, &resp) != 0 ||
        resp.status_code != 200) {
        ESP_LOGE(TAG, "%s: RECORD failed (%d)", sess->ip, resp.status_code);
        rtsp_response_free(&resp);
        return -1;
    }
    rtsp_response_free(&resp);

    /* FLUSHBUFFERED up to just before our first packet. Stereo followers can
     * reject this briefly while tight-sync is still settling, so mirror the
     * older sender and retry before deciding the session is unusable. */
    int flush_status = -1;
    for (int attempt = 1; attempt <= 5; attempt++) {
        bp_node_t *flush = bp_dict();
        bp_dict_set(flush, "flushFromSeq", bp_int(0));
        bp_dict_set(flush, "flushFromTS", bp_int(ts0));
        bp_dict_set(flush, "flushUntilSeq",
                    bp_int((seq0 - 1) & 0xFFFFFF));
        bp_dict_set(flush, "flushUntilTS", bp_int(ts0));
        if (do_plist_request(sess, "FLUSHBUFFERED", sess->rtsp_url, flush,
                             &resp) == 0 &&
            resp.status_code == 200) {
            flush_status = 0;
            rtsp_response_free(&resp);
            break;
        }
        ESP_LOGW(TAG, "%s: FLUSHBUFFERED failed (%d) attempt %d/5",
                 sess->ip, resp.status_code, attempt);
        rtsp_response_free(&resp);
        vTaskDelay(pdMS_TO_TICKS(400));
    }
    if (flush_status != 0) {
        ESP_LOGE(TAG, "%s: FLUSHBUFFERED rejected", sess->ip);
        return -1;
    }

    /* SETRATEANCHORTIME: rtpTime ts0 plays at the anchored network time.
     * Keep retries on the same shared anchor so both speakers arm the same
     * absolute network time. */
    ptp_anchor_t a = *anchor;
    int64_t status = -1;
    for (int attempt = 1; attempt <= 5; attempt++) {
        bp_node_t *rate = bp_dict();
        bp_dict_set(rate, "rate", bp_int(1));
        bp_dict_set(rate, "rtpTime", bp_int(ts0));
        bp_dict_set(rate, "networkTimeFlags", bp_int(0));
        bp_dict_set(rate, "networkTimeTimelineID", bp_int(a.timeline_id));
        bp_dict_set(rate, "networkTimeSecs", bp_int(a.seconds));
        bp_dict_set(rate, "networkTimeFrac", bp_int(a.fraction));
        if (do_plist_request(sess, "SETRATEANCHORTIME", sess->rtsp_url, rate,
                             &resp) != 0 ||
            resp.status_code != 200) {
            ESP_LOGE(TAG, "%s: SETRATEANCHORTIME failed (%d)", sess->ip,
                     resp.status_code);
            rtsp_response_free(&resp);
            return -1;
        }
        status = 0;
        if (resp.body) {
            bp_node_t *sb = bp_parse(resp.body, resp.body_len);
            if (sb) {
                bp_get_int(sb, "status", &status);
                bp_free(sb);
            }
        }
        rtsp_response_free(&resp);
        if (status == 0) {
            break;
        }
        ESP_LOGW(TAG, "%s: SETRATEANCHORTIME status %lld on attempt %d",
                 sess->ip, (long long)status, attempt);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (status != 0) {
        ESP_LOGE(TAG, "%s: SETRATEANCHORTIME rejected (%lld)", sess->ip,
                 (long long)status);
        return -1;
    }

    /* Anchor accepted: open the data connection and start sending. */
    stream_sender_t *snd = &sess->sender;
    memset(snd, 0, sizeof(*snd));
    strlcpy(snd->ip, sess->ip, sizeof(snd->ip));
    snd->data_port = sess->data_port;
    memcpy(snd->key, sess->secret, 32);
    snd->ssrc = STREAM_SSRC;
    snd->seq0 = seq0;
    snd->ts0 = ts0;
    snprintf(snd->name, sizeof(snd->name), "snd_%s",
             strrchr(sess->ip, '.') ? strrchr(sess->ip, '.') + 1 : "x");
    if (stream_sender_start(snd) != 0) {
        return -1;
    }

    ESP_LOGI(TAG, "%s: playback anchored (timeline %016llx sec %llu)",
             sess->ip, (unsigned long long)a.timeline_id,
             (unsigned long long)a.seconds);
    return 0;
}

int airplay_feedback(airplay_session_t *sess)
{
    rtsp_response_t resp;
    if (rtsp_request(&sess->conn, "POST", "/feedback", NULL, NULL, NULL, 0,
                     &resp) != 0) {
        return -1;
    }
    int ok = resp.status_code == 200 ? 0 : -1;
    rtsp_response_free(&resp);
    return ok;
}

int airplay_set_volume(airplay_session_t *sess, float volume_db)
{
    if (volume_db > 0) {
        volume_db = 0;
    } else if (volume_db < -144) {
        volume_db = -144;
    }
    char body[48];
    int n = snprintf(body, sizeof(body), "volume: %f\r\n", volume_db);
    rtsp_response_t resp;
    if (rtsp_request(&sess->conn, "SET_PARAMETER", sess->rtsp_url,
                     "text/parameters", NULL, (const uint8_t *)body,
                     (size_t)n, &resp) != 0) {
        return -1;
    }
    int ok = resp.status_code == 200 ? 0 : -1;
    rtsp_response_free(&resp);
    return ok;
}

void airplay_teardown(airplay_session_t *sess)
{
    stream_sender_stop(&sess->sender);
    event_channel_stop(&sess->events);

    if (sess->connected) {
        rtsp_response_t resp;
        if (rtsp_request(&sess->conn, "TEARDOWN", sess->rtsp_url, NULL, NULL,
                         NULL, 0, &resp) == 0) {
            rtsp_response_free(&resp);
        }
    }
    if (sess->local_control_sock >= 0) {
        close(sess->local_control_sock);
        sess->local_control_sock = -1;
    }
    rtsp_close(&sess->conn);
    sess->connected = false;
    memset(sess->secret, 0, sizeof(sess->secret));
}
