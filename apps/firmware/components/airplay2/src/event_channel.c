#include "airplay2/event_channel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#include "esp_log.h"

#include "airplay2/bplist.h"

static const char *TAG = "event_chan";

static event_volume_cb_t s_volume_cb;
static event_command_cb_t s_command_cb;

void event_channel_set_volume_cb(event_volume_cb_t cb)
{
    s_volume_cb = cb;
}

void event_channel_set_command_cb(event_command_cb_t cb)
{
    s_command_cb = cb;
}

static int ec_read(event_channel_t *ec, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        if (ec->pending_pos >= ec->pending_len) {
            int n = channel_cipher_recv_block(&ec->cipher, ec->sock,
                                              ec->pending,
                                              sizeof(ec->pending));
            if (n <= 0) {
                return -1;
            }
            ec->pending_len = (size_t)n;
            ec->pending_pos = 0;
        }
        size_t avail = ec->pending_len - ec->pending_pos;
        size_t take = len - got < avail ? len - got : avail;
        memcpy(buf + got, ec->pending + ec->pending_pos, take);
        ec->pending_pos += take;
        got += take;
    }
    return 0;
}

static int ec_read_line(event_channel_t *ec, char *line, size_t cap)
{
    size_t n = 0;
    for (;;) {
        uint8_t b;
        if (ec_read(ec, &b, 1) != 0) {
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

static void event_task(void *arg)
{
    event_channel_t *ec = arg;
    char line[192];
    char reqline[192];
    char cseq[32];

    while (ec->running) {
        /* request line */
        if (ec_read_line(ec, line, sizeof(line)) < 0) {
            break;
        }
        strlcpy(reqline, line, sizeof(reqline));
        cseq[0] = 0;
        size_t content_length = 0;
        for (;;) {
            int n = ec_read_line(ec, line, sizeof(line));
            if (n < 0) {
                goto done;
            }
            if (n == 0) {
                break;
            }
            if (strncasecmp(line, "CSeq:", 5) == 0) {
                const char *v = line + 5;
                while (*v == ' ') {
                    v++;
                }
                strlcpy(cseq, v, sizeof(cseq));
            } else if (strncasecmp(line, "Content-Length:", 15) == 0) {
                content_length = (size_t)atoi(line + 15);
            }
        }
        /* The receiver POSTs MediaRemote commands on /command; the one we act
         * on is a volume change (a sendMediaRemoteCommand carrying a 0..1
         * "volume" scalar). Capture the small body and parse it; other
         * commands (play/pause/now-playing) are acked and ignored. */
        size_t body_len = content_length;
        uint8_t body[512];
        size_t body_pos = 0;
        while (content_length > 0) {
            uint8_t sink[128];
            size_t n = content_length > sizeof(sink) ? sizeof(sink)
                                                     : content_length;
            if (ec_read(ec, sink, n) != 0) {
                goto done;
            }
            content_length -= n;
            if (body_pos < sizeof(body)) {
                size_t copy = n < sizeof(body) - body_pos ? n
                                                          : sizeof(body) - body_pos;
                memcpy(body + body_pos, sink, copy);
                body_pos += copy;
            }
        }
        if (body_len <= sizeof(body) && strstr(reqline, "POST /command")) {
            bp_node_t *cmd = bp_parse(body, body_pos);
            double scalar;
            if (cmd && bp_get_real(cmd, "volume", &scalar)) {
                /* Volume change carries a 0..1 "volume" real. */
                ESP_LOGI(TAG, "volume command: %.3f", scalar);
                if (s_volume_cb) {
                    s_volume_cb(scalar);
                }
            } else if (cmd) {
                /* Transport (play/pause/...) names the command in "value". */
                bp_node_t *v = bp_dict_get(cmd, "value");
                if (v && v->type == BP_STRING) {
                    ESP_LOGI(TAG, "command: %s", v->u.string.s);
                    if (s_command_cb) {
                        s_command_cb(v->u.string.s);
                    }
                }
            }
            if (cmd) {
                bp_free(cmd);
            }
        }

        char resp[128];
        int rn = snprintf(resp, sizeof(resp),
                          "RTSP/1.0 200 OK\r\nCSeq: %s\r\n"
                          "Server: AirPlay/960.4.3\r\n\r\n",
                          cseq);
        if (channel_cipher_send(&ec->cipher, ec->sock, (uint8_t *)resp,
                                (size_t)rn) != 0) {
            break;
        }
    }
done:
    if (ec->sock >= 0) {
        close(ec->sock);
        ec->sock = -1;
    }
    ec->task = NULL;
    vTaskDelete(NULL);
}

int event_channel_start(event_channel_t *ec, const char *ip, int port,
                        const uint8_t *secret, size_t secret_len)
{
    memset(ec, 0, sizeof(*ec));
    ec->sock = -1;

    if (channel_cipher_init_event(&ec->cipher, secret, secret_len) != 0) {
        return -1;
    }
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
        close(sock);
        return -1;
    }
    int one = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    ec->sock = sock;
    ec->running = true;
    if (xTaskCreatePinnedToCore(event_task, "ap_event", 4096, ec, 10,
                                &ec->task, 0) != pdPASS) {
        close(sock);
        ec->sock = -1;
        ec->running = false;
        return -1;
    }
    ESP_LOGI(TAG, "event channel up to %s:%d", ip, port);
    return 0;
}

void event_channel_stop(event_channel_t *ec)
{
    ec->running = false;
    if (ec->sock >= 0) {
        /* unblocks the reader; the task closes and exits */
        shutdown(ec->sock, SHUT_RDWR);
    }
    for (int i = 0; i < 20 && ec->task; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
