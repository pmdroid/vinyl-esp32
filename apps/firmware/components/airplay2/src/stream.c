#include "airplay2/stream.h"

#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/time.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "airplay2/hap_crypto.h"

#if STREAM_CODEC_ALAC
#include "airplay2/alac_codec.h"
#endif

static const char *TAG = "stream";

#define MAX_SENDERS 2

/* Persistent sender counters (pair_sender_task copies its per-task stats
 * here at each log interval and on teardown). Read by sysstats for /api/stats
 * without coupling the component to the application's telemetry module. */
static struct {
    uint32_t sent[MAX_SENDERS];
    uint32_t dropped[MAX_SENDERS];
    uint32_t stall_peer[MAX_SENDERS];
    uint32_t stall_lowheap[MAX_SENDERS];
} s_sender_stats;

/* TCP frame: u16 BE frame-len || 12-byte header || ciphertext || tag || nonce8.
 * HomePods expect frame-len to include the two length bytes. */
#define PKT_OVERHEAD (2 + 12 + 16 + 8)
#if STREAM_CODEC_ALAC
#define PAYLOAD_MAX ALAC_MAX_FRAME_BYTES
#else
#define PAYLOAD_MAX STREAM_FRAME_BYTES
#endif
#define PKT_MAX (PKT_OVERHEAD + PAYLOAD_MAX)

/* A peer that accepts zero bytes of a pending packet for this long is gone
 * (HomePods read continuously in buffered mode); fail the session so the
 * manager can tear down and re-pair instead of wedging both speakers. */
#define PEER_DEAD_US (4 * 1000000LL)

#define STATS_PERIOD_US (4 * 1000000LL)

/* Ring indices are uint32_t on purpose: 64-bit loads/stores are not atomic
 * on the 32-bit core, and the capture task can preempt the pump mid-read.
 * 2^32 frames at 7.33ms/frame is about a year of uptime; unsigned
 * subtraction keeps lag math correct across wrap. */
static struct {
    uint8_t *frames; /* STREAM_RING_FRAMES * STREAM_SLOT_BYTES */
    volatile uint32_t widx;
    TaskHandle_t task;
    stream_sender_t *senders[MAX_SENDERS];
} ring;

/* Per-speaker pump state: each side advances through the shared ring at
 * its own pace, so a stalled speaker skips its own frames while the
 * healthy one stays gapless (both share seq0/ts0 and the PTP anchor, so
 * the pair stays sample-locked). */
typedef struct {
    stream_sender_t *snd;
    hap_chacha_ctx ctx;
    uint32_t read_idx; /* capture-frame index of the packet in pkt[] */
    uint8_t *pkt;
    size_t len; /* total bytes of the pending packet */
    size_t off;
    bool pending;
    int64_t last_progress_us;
    uint32_t sent;
    uint32_t dropped;
    uint32_t period_bytes;   /* TCP bytes this stats period */
    uint32_t partial;        /* partial send()s (socket buffer near full) */
    uint32_t stall_peer;     /* send stalled, heap healthy -> slow peer/RF */
    uint32_t stall_lowheap;  /* send stalled while largest block < 2KB */
} pump_side_t;

/* Copies the codec payload for frame `idx` out of the ring into `scratch`
 * (tear-checked). Returns payload length, or 0 to retry (torn read). The
 * payload is already encoded once by the capture task. */
static int payload_for(uint32_t idx, uint8_t *scratch, const uint8_t **out)
{
    const uint8_t *slot =
        ring.frames + (size_t)(idx % STREAM_RING_FRAMES) * STREAM_SLOT_BYTES;
    uint16_t len;
    memcpy(&len, slot, 2);
    if (len == 0 || len > STREAM_PAYLOAD_MAX) {
        return 0; /* torn / not yet written; reskip next pass */
    }
    memcpy(scratch, slot + 2, len);
    if (ring.widx - idx > STREAM_RING_FRAMES - 2) {
        return 0; /* writer caught us mid-copy; reskip next pass */
    }
    *out = scratch;
    return len;
}

#if !CONFIG_SPIRAM
/* No PSRAM: keep the small ring in static BSS so it is never carved out of the
 * heap — keeps the ~52KB out of the allocator entirely, reducing fragmentation
 * that starves lwIP/WiFi pbuf allocations. */
static uint8_t s_ring_storage[(size_t)STREAM_RING_FRAMES * STREAM_SLOT_BYTES];
#endif

int stream_ring_init(void)
{
    size_t bytes = (size_t)STREAM_RING_FRAMES * STREAM_SLOT_BYTES;
#if CONFIG_SPIRAM
    /* Deep ring in PSRAM: the CPU memcpys frames in/out (no DMA), and at
     * ~136 frames/s × ~2KB this is a tiny fraction of PSRAM bandwidth. Keeping
     * it out of internal RAM leaves the whole internal heap for lwIP/WiFi. */
    ring.frames = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    if (!ring.frames) {
        ESP_LOGE(TAG, "ring: PSRAM alloc of %u bytes failed (PSRAM present?)",
                 (unsigned)bytes);
        return -1;
    }
    ESP_LOGI(TAG, "ring: %d frames (~%u ms) in PSRAM, %u bytes",
             STREAM_RING_FRAMES,
             (unsigned)((uint64_t)STREAM_RING_FRAMES * STREAM_SPF * 1000 /
                        STREAM_SAMPLE_RATE),
             (unsigned)bytes);
#else
    ring.frames = s_ring_storage;
    ESP_LOGI(TAG, "ring: %d frames in internal RAM, %u bytes",
             STREAM_RING_FRAMES, (unsigned)bytes);
#endif
    return 0;
}

void stream_ring_reset(void)
{
    ring.widx = 0;
}

void stream_ring_write(const uint8_t *payload, uint16_t len)
{
    if (len > STREAM_PAYLOAD_MAX) {
        return;
    }
    uint32_t idx = ring.widx;
    uint8_t *slot =
        ring.frames + (size_t)(idx % STREAM_RING_FRAMES) * STREAM_SLOT_BYTES;
    memcpy(slot + 2, payload, len);
    memcpy(slot, &len, 2);
    ring.widx = idx + 1; /* publish after the copy */

    if (ring.task) {
        xTaskNotifyGive(ring.task);
    }
}

static int build_packet(stream_sender_t *snd, hap_chacha_ctx *ctx,
                        const uint8_t *payload, int payload_len, uint8_t *pkt,
                        uint32_t idx)
{
    uint32_t seq = (snd->seq0 + idx) & 0xFFFFFF;
    uint32_t ts = snd->ts0 + idx * STREAM_SPF;

    uint16_t total = (uint16_t)(PKT_OVERHEAD + payload_len);
    pkt[0] = (uint8_t)(total >> 8);
    pkt[1] = (uint8_t)total;
    pkt[2] = 0x80;
    pkt[3] = (uint8_t)(seq >> 16);
    pkt[4] = (uint8_t)(seq >> 8);
    pkt[5] = (uint8_t)seq;
    pkt[6] = (uint8_t)(ts >> 24);
    pkt[7] = (uint8_t)(ts >> 16);
    pkt[8] = (uint8_t)(ts >> 8);
    pkt[9] = (uint8_t)ts;
    pkt[10] = (uint8_t)(snd->ssrc >> 24);
    pkt[11] = (uint8_t)(snd->ssrc >> 16);
    pkt[12] = (uint8_t)(snd->ssrc >> 8);
    pkt[13] = (uint8_t)snd->ssrc;

    uint8_t aad[8];
    memcpy(aad, pkt + 6, 8);
    uint64_t n64 = idx;
    uint8_t nonce[12] = { 0 };
    for (int i = 0; i < 8; i++) {
        nonce[4 + i] = (uint8_t)(n64 >> (8 * i));
    }

    if (hap_chachapoly_seal_ctx(ctx, nonce, aad, sizeof(aad), payload,
                                (size_t)payload_len, pkt + 14) != 0) {
        ESP_LOGE(TAG, "%s: encrypt failed", snd->name);
        return -1;
    }
    memcpy(pkt + 14 + payload_len + 16, nonce + 4, 8);
    return 0;
}

static void close_sender(stream_sender_t *snd)
{
    if (!snd) {
        return;
    }
    snd->running = false;
    if (snd->sock >= 0) {
        close(snd->sock);
        snd->sock = -1;
    }
    snd->task = NULL;
}

static bool errno_transient(int err)
{
    /* ENOMEM: ESP lwIP reports transient pbuf shortage this way. */
    return err == EAGAIN || err == EWOULDBLOCK || err == EINTR ||
           err == ENOMEM;
}

/* Pump one side: build the next packet if none is pending, then try one
 * nonblocking send. Returns true if bytes were accepted. Sets *fail on
 * fatal errors. */
static bool pump_one(pump_side_t *s, int64_t now, uint8_t *plain, bool *fail)
{
    if (!s->pending) {
        uint32_t widx = ring.widx;
        uint32_t lag = widx - s->read_idx;
        if (lag == 0) {
            return false; /* caught up */
        }
        if (lag > STREAM_RING_FRAMES - 2) {
            /* Drop back to half the ring: hysteresis, so one stall does
             * not turn into a burst of small audible skips. */
            uint32_t skip = lag - STREAM_RING_FRAMES / 2;
            s->read_idx += skip;
            s->dropped += skip;
            ESP_LOGW(TAG, "%s: skipped %u stale frames (lag %u)",
                     s->snd->name, (unsigned)skip, (unsigned)lag);
        }
        const uint8_t *payload;
        int plen = payload_for(s->read_idx, plain, &payload);
        if (plen == 0) {
            return false; /* torn read; reskip next pass */
        }
        if (plen < 0 ||
            build_packet(s->snd, &s->ctx, payload, plen, s->pkt,
                         s->read_idx) != 0) {
            *fail = true;
            return false;
        }
        s->pending = true;
        s->len = PKT_OVERHEAD + (size_t)plen;
        s->off = 0;
        s->last_progress_us = now;
    }

    ssize_t n = send(s->snd->sock, s->pkt + s->off, s->len - s->off, 0);
    if (n > 0) {
        s->off += (size_t)n;
        s->period_bytes += (uint32_t)n;
        s->last_progress_us = now;
        if (s->off < s->len) {
            s->partial++;
        } else {
            s->pending = false;
            s->read_idx++;
            s->sent++;
            if (s->sent == 1) {
                ESP_LOGI(TAG, "%s: first audio frame sent bytes=%u",
                         s->snd->name, (unsigned)s->len);
            }
        }
        return true;
    }
    if (n < 0 && !errno_transient(errno)) {
        ESP_LOGE(TAG, "%s: TCP send failed: errno %d", s->snd->name, errno);
        *fail = true;
        return false;
    }
    if (n < 0) {
        if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 2048) {
            s->stall_lowheap++;
        } else {
            s->stall_peer++;
        }
    }
    if (now - s->last_progress_us > PEER_DEAD_US) {
        ESP_LOGE(TAG, "%s: peer dead (no progress for %lld ms)",
                 s->snd->name,
                 (long long)((now - s->last_progress_us) / 1000));
        *fail = true;
    }
    return false;
}

static void pair_sender_task(void *arg)
{
    (void)arg;
    /* Static so per-session pump buffers never churn the heap. */
    static uint8_t s_pkt[2][PKT_MAX];
    static uint8_t s_plain[STREAM_PAYLOAD_MAX];
    pump_side_t side[2] = { 0 };
    uint8_t *plain = s_plain;
    bool fail = false;

    side[0].snd = ring.senders[0];
    side[1].snd = ring.senders[1];
    side[0].pkt = s_pkt[0];
    side[1].pkt = s_pkt[1];
    hap_chacha_init(&side[0].ctx);
    hap_chacha_init(&side[1].ctx);

    if (!side[0].snd || !side[1].snd) {
        ESP_LOGE(TAG, "pair sender init failed");
        goto done;
    }
    if (hap_chacha_setkey(&side[0].ctx, side[0].snd->key) != 0 ||
        hap_chacha_setkey(&side[1].ctx, side[1].snd->key) != 0) {
        ESP_LOGE(TAG, "pair sender setkey failed");
        goto done;
    }

    for (int i = 0; i < 2; i++) {
        int fl = fcntl(side[i].snd->sock, F_GETFL, 0);
        fcntl(side[i].snd->sock, F_SETFL, fl | O_NONBLOCK);
        side[i].read_idx = ring.widx;
        side[i].last_progress_us = esp_timer_get_time();
    }

    ESP_LOGI(TAG, "pair sender active: %s + %s", side[0].snd->name,
             side[1].snd->name);

    int64_t next_log_us = esp_timer_get_time() + STATS_PERIOD_US;

    while (side[0].snd->running && side[1].snd->running && !fail) {
        int64_t now = esp_timer_get_time();
        bool progress = false;

        progress |= pump_one(&side[0], now, plain, &fail);
        if (!fail) {
            progress |= pump_one(&side[1], now, plain, &fail);
        }

        if (now >= next_log_us) {
            wifi_ap_record_t ap;
            int rssi =
                (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? ap.rssi : 0;
            ESP_LOGI(TAG,
                     "pair: %s %u snt %u drp %ukB/s peer%u lowh%u | %s %u "
                     "snt %u drp %ukB/s peer%u lowh%u | heap %u blk %u rssi %d",
                     side[0].snd->name, (unsigned)side[0].sent,
                     (unsigned)side[0].dropped,
                     (unsigned)(side[0].period_bytes /
                                (STATS_PERIOD_US / 1000000) / 1024),
                     (unsigned)side[0].stall_peer,
                     (unsigned)side[0].stall_lowheap,
                     side[1].snd->name, (unsigned)side[1].sent,
                     (unsigned)side[1].dropped,
                     (unsigned)(side[1].period_bytes /
                                (STATS_PERIOD_US / 1000000) / 1024),
                     (unsigned)side[1].stall_peer,
                     (unsigned)side[1].stall_lowheap,
                     (unsigned)esp_get_free_heap_size(),
                     (unsigned)heap_caps_get_largest_free_block(
                         MALLOC_CAP_8BIT),
                     rssi);
            s_sender_stats.sent[0] = side[0].sent;
            s_sender_stats.dropped[0] = side[0].dropped;
            s_sender_stats.stall_peer[0] = side[0].stall_peer;
            s_sender_stats.stall_lowheap[0] = side[0].stall_lowheap;
            s_sender_stats.sent[1] = side[1].sent;
            s_sender_stats.dropped[1] = side[1].dropped;
            s_sender_stats.stall_peer[1] = side[1].stall_peer;
            s_sender_stats.stall_lowheap[1] = side[1].stall_lowheap;
            side[0].period_bytes = side[1].period_bytes = 0;
            side[0].stall_peer = side[1].stall_peer = 0;
            side[0].stall_lowheap = side[1].stall_lowheap = 0;
            next_log_us = now + STATS_PERIOD_US;
        }

        if (!progress && !fail) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
        }
    }

done:
    /* Copy final counters before the task terminates. */
    s_sender_stats.sent[0] = side[0].sent;
    s_sender_stats.dropped[0] = side[0].dropped;
    s_sender_stats.stall_peer[0] = side[0].stall_peer;
    s_sender_stats.stall_lowheap[0] = side[0].stall_lowheap;
    s_sender_stats.sent[1] = side[1].sent;
    s_sender_stats.dropped[1] = side[1].dropped;
    s_sender_stats.stall_peer[1] = side[1].stall_peer;
    s_sender_stats.stall_lowheap[1] = side[1].stall_lowheap;

    hap_chacha_free(&side[0].ctx);
    hap_chacha_free(&side[1].ctx);
    close_sender(side[0].snd);
    close_sender(side[1].snd);
    ring.senders[0] = NULL;
    ring.senders[1] = NULL;
    ring.task = NULL;
    vTaskDelete(NULL);
}

int stream_sender_start(stream_sender_t *snd)
{
    snd->sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (snd->sock < 0) {
        return -1;
    }
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(snd->data_port),
    };
    if (inet_pton(AF_INET, snd->ip, &addr.sin_addr) != 1 ||
        connect(snd->sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "%s: connect %s:%d failed: errno %d", snd->name,
                 snd->ip, snd->data_port, errno);
        close(snd->sock);
        snd->sock = -1;
        return -1;
    }

    snd->running = true;

    int slot = -1;
    for (int i = 0; i < MAX_SENDERS; i++) {
        if (!ring.senders[i]) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        close(snd->sock);
        snd->sock = -1;
        return -1;
    }

    ring.senders[slot] = snd;

    if (ring.senders[0] && ring.senders[1] && !ring.task) {
        if (xTaskCreatePinnedToCore(pair_sender_task, "ap_pair_send", 8192,
                                    NULL, 20, &ring.task, APP_AUDIO_CORE) != pdPASS) {
            ring.senders[slot] = NULL;
            close(snd->sock);
            snd->sock = -1;
            return -1;
        }
        ring.senders[0]->task = ring.task;
        ring.senders[1]->task = ring.task;
    }

    ESP_LOGI(TAG, "%s: registered stream to %s:%d ssrc=0x%08x seq0=%u ts0=%u",
             snd->name, snd->ip, snd->data_port, (unsigned)snd->ssrc,
             (unsigned)snd->seq0, (unsigned)snd->ts0);
    return 0;
}

void stream_sender_stop(stream_sender_t *snd)
{
    snd->running = false;
    if (ring.task) {
        xTaskNotifyGive(ring.task);
    }
    if (snd->sock >= 0) {
        shutdown(snd->sock, SHUT_RDWR);
    }
    if (!ring.task) {
        for (int i = 0; i < MAX_SENDERS; i++) {
            if (ring.senders[i] == snd) {
                ring.senders[i] = NULL;
            }
        }
        close_sender(snd);
        return;
    }
    for (int i = 0; i < 50 && snd->task; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void stream_get_sender_stats(uint32_t sent[2], uint32_t dropped[2],
                             uint32_t stall_peer[2],
                             uint32_t stall_lowheap[2])
{
    for (int i = 0; i < 2; i++) {
        sent[i] = s_sender_stats.sent[i];
        dropped[i] = s_sender_stats.dropped[i];
        stall_peer[i] = s_sender_stats.stall_peer[i];
        stall_lowheap[i] = s_sender_stats.stall_lowheap[i];
    }
}
