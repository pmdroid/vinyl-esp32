#include "capture_tap.h"

#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/stream_buffer.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "sdkconfig.h"

#include "airplay2/stream.h"

static const char *TAG = "capture_tap";

/* Ring sizing: at 48 kHz/2ch/24-bit the source is 288 KB/s. The ring only has
 * to absorb TCP/Wi-Fi jitter while the recording client keeps up on average.
 * With PSRAM we can afford ~1.8 s of slack; without it, stay small on the
 * internal heap (this device has a ~40 KB floor under load). */
#if CONFIG_SPIRAM
#define TAP_RING_BYTES (512 * 1024)
#define TAP_RING_CAPS  MALLOC_CAP_SPIRAM
#else
#define TAP_RING_BYTES (32 * 1024)
#define TAP_RING_CAPS  MALLOC_CAP_DEFAULT
#endif

static StreamBufferHandle_t s_ring;
/* True only while a client is actively being served, so feed() copies nothing
 * the rest of the time. Written by the server task, read by the capture task. */
static volatile bool s_active;
static volatile uint32_t s_dropped; /* bytes dropped on ring-full, for logging */

/* One static TX scratch buffer — there is only ever one recording client. */
static uint8_t s_txbuf[4096];

void capture_tap_feed(const uint8_t *pcm, size_t len)
{
    if (!s_active || s_ring == NULL) {
        return;
    }
    size_t sent = xStreamBufferSend(s_ring, pcm, len, 0);
    if (sent < len) {
        s_dropped += (uint32_t)(len - sent);
    }
}

/* Build the canonical 44-byte WAV header for a streaming (unknown-length) PCM
 * stream. The RIFF/data sizes are left at 0xFFFFFFFF: the client reads until
 * the connection closes, so the declared length is never consulted. */
static void build_wav_header(uint8_t h[44])
{
    const uint32_t rate = STREAM_SAMPLE_RATE;
    const uint16_t channels = STREAM_CHANNELS;
    const uint16_t bits = STREAM_BYTES_PER_SAMPLE * 8;
    const uint16_t block_align = STREAM_CHANNELS * STREAM_BYTES_PER_SAMPLE;
    const uint32_t byte_rate = rate * block_align;

#define LE16(p, v) do { (p)[0] = (uint8_t)(v); (p)[1] = (uint8_t)((v) >> 8); } while (0)
#define LE32(p, v) do { (p)[0] = (uint8_t)(v); (p)[1] = (uint8_t)((v) >> 8); \
                        (p)[2] = (uint8_t)((v) >> 16); (p)[3] = (uint8_t)((v) >> 24); } while (0)
    memcpy(h + 0, "RIFF", 4);
    LE32(h + 4, 0xFFFFFFFFu);
    memcpy(h + 8, "WAVE", 4);
    memcpy(h + 12, "fmt ", 4);
    LE32(h + 16, 16);            /* PCM fmt chunk size */
    LE16(h + 20, 1);            /* PCM */
    LE16(h + 22, channels);
    LE32(h + 24, rate);
    LE32(h + 28, byte_rate);
    LE16(h + 32, block_align);
    LE16(h + 34, bits);
    memcpy(h + 36, "data", 4);
    LE32(h + 40, 0xFFFFFFFFu);
#undef LE16
#undef LE32
}

/* send() the whole buffer, retrying short writes. Returns 0 on success, -1 if
 * the peer is gone or a send times out. */
static int send_all(int sock, const uint8_t *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        int n = send(sock, buf + off, len - off, 0);
        if (n <= 0) {
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

/* Stream the live capture to one connected client until it disconnects. */
static void serve_client(int sock)
{
    /* Drain the (ignored) HTTP request line so the socket RX buffer is clear. */
    char req[256];
    recv(sock, req, sizeof(req) - 1, 0);

    /* Don't let a stalled client wedge the server task forever. */
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    /* Claim the tap: clear stale audio, then open the gate for feed(). */
    xStreamBufferReset(s_ring);
    s_dropped = 0;
    s_active = true;

    static const char resp[] =
        "HTTP/1.0 200 OK\r\n"
        "Content-Type: audio/wav\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: close\r\n"
        "\r\n";
    uint8_t wav[44];
    build_wav_header(wav);

    int rc = send_all(sock, (const uint8_t *)resp, sizeof(resp) - 1);
    if (rc == 0) {
        rc = send_all(sock, wav, sizeof(wav));
    }

    ESP_LOGI(TAG, "recording client connected");
    uint32_t last_drop_log = 0;
    while (rc == 0) {
        size_t n = xStreamBufferReceive(s_ring, s_txbuf, sizeof(s_txbuf),
                                        pdMS_TO_TICKS(1000));
        if (n == 0) {
            continue; /* capture is always running, but guard against stalls */
        }
        rc = send_all(sock, s_txbuf, n);
        if (s_dropped != last_drop_log && (s_dropped - last_drop_log) > 65536) {
            ESP_LOGW(TAG, "client slow: dropped %u bytes total", (unsigned)s_dropped);
            last_drop_log = s_dropped;
        }
    }

    s_active = false;
    ESP_LOGI(TAG, "recording client disconnected (dropped %u bytes)",
             (unsigned)s_dropped);
}

static void server_task(void *arg)
{
    int listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_sock < 0) {
        ESP_LOGE(TAG, "socket() failed");
        vTaskDelete(NULL);
        return;
    }
    int one = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port = htons(CAPTURE_TAP_PORT),
    };
    if (bind(listen_sock, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(listen_sock, 1) != 0) {
        ESP_LOGE(TAG, "bind/listen on :%d failed", CAPTURE_TAP_PORT);
        close(listen_sock);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "capture stream server up on :%d (GET /capture.wav)",
             CAPTURE_TAP_PORT);

    for (;;) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int client = accept(listen_sock, (struct sockaddr *)&peer, &plen);
        if (client < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        serve_client(client);
        close(client);
    }
}

esp_err_t capture_tap_start(void)
{
    if (s_ring) {
        return ESP_OK;
    }
    s_ring = xStreamBufferCreateWithCaps(TAP_RING_BYTES, 1, TAP_RING_CAPS);
    if (!s_ring) {
        ESP_LOGE(TAG, "failed to allocate %d-byte tap ring", TAP_RING_BYTES);
        return ESP_ERR_NO_MEM;
    }
    /* Control-plane priority next to Wi-Fi/lwIP; well below the capture task. */
    if (xTaskCreatePinnedToCore(server_task, "captap", 4096, NULL, 5, NULL, 0)
        != pdPASS) {
        ESP_LOGE(TAG, "failed to start server task");
        return ESP_FAIL;
    }
    return ESP_OK;
}
