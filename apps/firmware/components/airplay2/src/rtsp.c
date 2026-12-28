#include "airplay2/rtsp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>

#include "esp_log.h"
#include "esp_random.h"

static const char *TAG = "rtsp";

#define USER_AGENT          "AirPlay/550.10"
#define USER_AGENT_PAIRING  "AirPlay/320.20"

int rtsp_connect(rtsp_conn_t *c, const char *ip, int port)
{
    memset(c, 0, sizeof(*c));
    c->sock = -1;

    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock < 0) {
        return -1;
    }
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
    };
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1 ||
        connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "connect %s:%d failed: errno %d", ip, port, errno);
        close(sock);
        return -1;
    }
    int one = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    struct timeval tv = { .tv_sec = 10 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in local;
    socklen_t llen = sizeof(local);
    if (getsockname(sock, (struct sockaddr *)&local, &llen) == 0) {
        inet_ntop(AF_INET, &local.sin_addr, c->local_ip, sizeof(c->local_ip));
    }

    /* Per-connection client identity headers (Go: randHex(8)/randUint32) */
    uint8_t rnd[8];
    esp_fill_random(rnd, sizeof(rnd));
    snprintf(c->dacp_id, sizeof(c->dacp_id),
             "%02X%02X%02X%02X%02X%02X%02X%02X",
             rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5], rnd[6], rnd[7]);
    snprintf(c->active_remote, sizeof(c->active_remote), "%u",
             (unsigned)esp_random());

    c->sock = sock;
    return 0;
}

void rtsp_close(rtsp_conn_t *c)
{
    if (c->sock >= 0) {
        close(c->sock);
        c->sock = -1;
    }
}

int rtsp_enable_encryption(rtsp_conn_t *c, const uint8_t *secret,
                           size_t secret_len)
{
    if (channel_cipher_init_control(&c->cipher, secret, secret_len) != 0) {
        return -1;
    }
    c->encrypted = true;
    c->pending_len = c->pending_pos = 0;
    return 0;
}

/* ---- buffered reads through the (optional) cipher ---- */

static int conn_read(rtsp_conn_t *c, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        if (c->encrypted) {
            if (c->pending_pos >= c->pending_len) {
                int n = channel_cipher_recv_block(&c->cipher, c->sock,
                                                  c->pending,
                                                  sizeof(c->pending));
                if (n <= 0) {
                    return -1;
                }
                c->pending_len = (size_t)n;
                c->pending_pos = 0;
            }
            size_t avail = c->pending_len - c->pending_pos;
            size_t take = len - got < avail ? len - got : avail;
            memcpy(buf + got, c->pending + c->pending_pos, take);
            c->pending_pos += take;
            got += take;
        } else {
            ssize_t n = recv(c->sock, buf + got, len - got, 0);
            if (n <= 0) {
                return -1;
            }
            got += (size_t)n;
        }
    }
    return 0;
}

static int conn_read_line(rtsp_conn_t *c, char *line, size_t cap)
{
    size_t n = 0;
    for (;;) {
        uint8_t b;
        if (conn_read(c, &b, 1) != 0) {
            return -1;
        }
        if (b == '\n') {
            break;
        }
        if (b != '\r' && n + 1 < cap) {
            line[n++] = (char)b;
        }
    }
    line[n] = 0;
    return (int)n;
}

static int conn_write(rtsp_conn_t *c, const uint8_t *buf, size_t len)
{
    if (c->encrypted) {
        return channel_cipher_send(&c->cipher, c->sock, buf, len);
    }
    while (len > 0) {
        ssize_t n = send(c->sock, buf, len, 0);
        if (n <= 0) {
            return -1;
        }
        buf += n;
        len -= n;
    }
    return 0;
}

/* ---- response parsing (shared by HTTP and RTSP: same wire shape) ---- */

static int read_response(rtsp_conn_t *c, rtsp_response_t *resp)
{
    memset(resp, 0, sizeof(*resp));

    char line[256];
    if (conn_read_line(c, line, sizeof(line)) < 0) {
        return -1;
    }
    /* "RTSP/1.0 200 OK" or "HTTP/1.1 200 OK" */
    const char *sp = strchr(line, ' ');
    resp->status_code = sp ? atoi(sp + 1) : 0;

    size_t content_length = 0;
    for (;;) {
        int n = conn_read_line(c, line, sizeof(line));
        if (n < 0) {
            return -1;
        }
        if (n == 0) {
            break;
        }
        char *colon = strchr(line, ':');
        if (!colon) {
            continue;
        }
        *colon = 0;
        char *val = colon + 1;
        while (*val == ' ') {
            val++;
        }
        if (strcasecmp(line, "Content-Length") == 0) {
            content_length = (size_t)atoi(val);
        } else if (strcasecmp(line, "Session") == 0) {
            char *semi = strchr(val, ';');
            if (semi) {
                *semi = 0;
            }
            strlcpy(resp->session, val, sizeof(resp->session));
            strlcpy(c->session, val, sizeof(c->session));
        }
    }

    if (content_length > 0) {
        if (content_length > 64 * 1024) {
            return -1;
        }
        resp->body = malloc(content_length);
        if (!resp->body || conn_read(c, resp->body, content_length) != 0) {
            free(resp->body);
            resp->body = NULL;
            return -1;
        }
        resp->body_len = content_length;
    }
    return 0;
}

void rtsp_response_free(rtsp_response_t *resp)
{
    free(resp->body);
    resp->body = NULL;
    resp->body_len = 0;
}

int rtsp_post_http(rtsp_conn_t *c, const char *host, int port,
                   const char *path, const char *extra_header,
                   const uint8_t *body, size_t body_len,
                   rtsp_response_t *resp)
{
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
                     "POST %s HTTP/1.1\r\n"
                     "Host: %s:%d\r\n"
                     "Content-Length: %u\r\n"
                     "Content-Type: application/octet-stream\r\n"
                     "CSeq: %" PRIu32 "\r\n"
                     "User-Agent: %s\r\n"
                     "Connection: keep-alive\r\n"
                     "%s"
                     "\r\n",
                     path, host, port, (unsigned)body_len, ++c->cseq,
                     USER_AGENT_PAIRING, extra_header ? extra_header : "");
    if (n < 0 || (size_t)n >= sizeof(hdr)) {
        return -1;
    }
    if (conn_write(c, (const uint8_t *)hdr, (size_t)n) != 0 ||
        (body_len > 0 && conn_write(c, body, body_len) != 0)) {
        return -1;
    }
    return read_response(c, resp);
}

int rtsp_request(rtsp_conn_t *c, const char *method, const char *url,
                 const char *content_type, const char *extra_header,
                 const uint8_t *body, size_t body_len,
                 rtsp_response_t *resp)
{
    char hdr[640];
    size_t n = 0;

    n += snprintf(hdr + n, sizeof(hdr) - n, "%s %s RTSP/1.0\r\n", method, url);
    n += snprintf(hdr + n, sizeof(hdr) - n,
                  "User-Agent: %s\r\n"
                  "CSeq: %" PRIu32 "\r\n"
                  "DACP-ID: %s\r\n"
                  "Active-Remote: %s\r\n"
                  "Client-Instance: %s\r\n",
                  USER_AGENT, ++c->cseq, c->dacp_id, c->active_remote,
                  c->dacp_id);
    if (c->session[0]) {
        n += snprintf(hdr + n, sizeof(hdr) - n, "Session: %s\r\n", c->session);
    }
    if (extra_header) {
        n += snprintf(hdr + n, sizeof(hdr) - n, "%s", extra_header);
    }
    if (body) {
        n += snprintf(hdr + n, sizeof(hdr) - n,
                      "Content-Type: %s\r\nContent-Length: %u\r\n",
                      content_type ? content_type
                                   : "application/x-apple-binary-plist",
                      (unsigned)body_len);
    }
    if (n + 2 >= sizeof(hdr)) {
        return -1;
    }
    hdr[n++] = '\r';
    hdr[n++] = '\n';

    if (conn_write(c, (const uint8_t *)hdr, n) != 0 ||
        (body && body_len > 0 && conn_write(c, body, body_len) != 0)) {
        ESP_LOGE(TAG, "%s %s: write failed", method, url);
        return -1;
    }
    if (read_response(c, resp) != 0) {
        ESP_LOGE(TAG, "%s %s: read response failed", method, url);
        return -1;
    }
    return 0;
}
