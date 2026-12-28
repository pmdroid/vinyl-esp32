#include "airplay2/ptp.h"

#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/select.h>
#include <errno.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "ptp";

#define PTP_EVENT_PORT   319
#define PTP_GENERAL_PORT 320

#define PTP_MSG_SYNC       0x0
#define PTP_MSG_DELAY_REQ  0x1
#define PTP_MSG_FOLLOW_UP  0x8
#define PTP_MSG_DELAY_RESP 0x9
#define PTP_MSG_ANNOUNCE   0xB
#define PTP_MSG_SIGNALING  0xC

#define PTP_LOCAL_PORT_NUMBER 0x8001

/* Offset smoothing mirrors the Go reference: full-weight acquisition for the
 * first second, 1/16 afterwards, negative jitter clamped at -2.5ms and
 * attenuated 1/256 (treated as network delay). */
#define SMOOTH_CLAMP_NS     (-2500000LL)
#define SMOOTH_SLOW_DIV     16
#define SMOOTH_DRIFT_DIV    256
#define SMOOTH_ACQUIRE_NS   1000000000LL

#define SYNC_CACHE_SIZE 16

typedef struct {
    uint16_t seq;
    uint64_t local_ns;
    bool populated;
    bool consumed;
} sync_record_t;

static struct {
    int event_sock;
    int general_sock;
    uint64_t clock_id;
    struct in_addr peer;
    struct sockaddr_in sync_src; /* where Delay_Req goes (last Sync source) */
    bool have_sync_src;

    sync_record_t sync_cache[SYNC_CACHE_SIZE];
    int sync_cache_pos;

    volatile int64_t offset_ns;
    volatile bool offset_valid;
    int64_t smoothed_offset_ns;
    int64_t acquire_start_ns;
    volatile uint64_t gm_clock_id;
    volatile bool gm_valid;

    TaskHandle_t task;
    volatile bool running;
} s;

static uint64_t now_ns(void)
{
    return (uint64_t)esp_timer_get_time() * 1000ULL;
}

/* ---------- packet builders (byte layouts match the Go reference) -------- */

static void fill_common(uint8_t *pkt, size_t len, uint8_t msg_type,
                        uint16_t seq, uint8_t control, uint8_t interval)
{
    pkt[0] = 0x10 | msg_type;
    pkt[1] = 0x02;
    pkt[2] = (uint8_t)(len >> 8);
    pkt[3] = (uint8_t)len;
    pkt[6] = 0x04;
    pkt[7] = 0x08;
    for (int i = 0; i < 8; i++) {
        pkt[20 + i] = (uint8_t)(s.clock_id >> (8 * (7 - i)));
    }
    pkt[28] = PTP_LOCAL_PORT_NUMBER >> 8;
    pkt[29] = PTP_LOCAL_PORT_NUMBER & 0xFF;
    pkt[30] = (uint8_t)(seq >> 8);
    pkt[31] = (uint8_t)seq;
    pkt[32] = control;
    pkt[33] = interval;
}

static void put_be64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)(v >> (8 * (7 - i)));
    }
}

static void send_to(int sock, int port, const uint8_t *pkt, size_t len)
{
    struct sockaddr_in to = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr = s.peer,
    };
    sendto(sock, pkt, len, 0, (struct sockaddr *)&to, sizeof(to));
}

static void send_announce(uint16_t seq)
{
    uint8_t pkt[76] = { 0 };
    fill_common(pkt, sizeof(pkt), PTP_MSG_ANNOUNCE, seq, 0x05, 0xFE);
    pkt[44] = 0;
    pkt[45] = 37;
    pkt[47] = 250;
    pkt[48] = 248;
    pkt[49] = 0x21;
    pkt[50] = 0x43;
    pkt[51] = 0x6A;
    pkt[52] = 240;
    put_be64(pkt + 53, s.clock_id);
    pkt[63] = 0xA0;
    pkt[65] = 0x08;
    pkt[67] = 0x08;
    put_be64(pkt + 68, s.clock_id);
    send_to(s.general_sock, PTP_GENERAL_PORT, pkt, sizeof(pkt));
}

static void send_sync(uint16_t seq)
{
    uint8_t pkt[44] = { 0 };
    fill_common(pkt, sizeof(pkt), PTP_MSG_SYNC, seq, 0x00, 0xFD);
    pkt[6] = 0x06;
    send_to(s.event_sock, PTP_EVENT_PORT, pkt, sizeof(pkt));
}

static void send_follow_up(uint16_t seq, uint64_t origin_ns)
{
    static const uint8_t tlv1[] = { 0x00, 0x03, 0x00, 0x1c, 0x00,
                                    0x80, 0xc2, 0x00, 0x00, 0x01 };
    static const uint8_t tlv2[] = { 0x00, 0x03, 0x00, 0x10, 0x00,
                                    0x0d, 0x93, 0x00, 0x00, 0x04 };
    uint8_t pkt[96] = { 0 };
    fill_common(pkt, sizeof(pkt), PTP_MSG_FOLLOW_UP, seq, 0x02, 0xFD);
    uint64_t secs = origin_ns / 1000000000ULL;
    uint32_t nanos = (uint32_t)(origin_ns % 1000000000ULL);
    pkt[34] = (uint8_t)(secs >> 40);
    pkt[35] = (uint8_t)(secs >> 32);
    pkt[36] = (uint8_t)(secs >> 24);
    pkt[37] = (uint8_t)(secs >> 16);
    pkt[38] = (uint8_t)(secs >> 8);
    pkt[39] = (uint8_t)secs;
    pkt[40] = (uint8_t)(nanos >> 24);
    pkt[41] = (uint8_t)(nanos >> 16);
    pkt[42] = (uint8_t)(nanos >> 8);
    pkt[43] = (uint8_t)nanos;
    memcpy(pkt + 44, tlv1, sizeof(tlv1));
    memcpy(pkt + 76, tlv2, sizeof(tlv2));
    put_be64(pkt + 86, s.clock_id);
    send_to(s.general_sock, PTP_GENERAL_PORT, pkt, sizeof(pkt));
}

static void send_delay_req(uint16_t seq)
{
    uint8_t pkt[44] = { 0 };
    fill_common(pkt, sizeof(pkt), PTP_MSG_DELAY_REQ, seq, 0x00, 0xFD);
    struct sockaddr_in to;
    if (s.have_sync_src) {
        to = s.sync_src;
    } else {
        to = (struct sockaddr_in){
            .sin_family = AF_INET,
            .sin_port = htons(PTP_EVENT_PORT),
            .sin_addr = s.peer,
        };
    }
    sendto(s.event_sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&to,
           sizeof(to));
}

static void send_signaling_apple(uint16_t seq)
{
    static const uint8_t tlvs[] = {
        0x00, 0x03, 0x00, 0x16, 0x00, 0x0d, 0x93, 0x00, 0x00, 0x01,
        0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x27, 0x10, 0x00, 0x00,
        0x27, 0x10, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x03, 0x00, 0x20, 0x00, 0x0d, 0x93, 0x00, 0x00, 0x05,
        0x00, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x27, 0x10,
        0x00, 0x00, 0x27, 0x10, 0x00, 0x00, 0x27, 0x10, 0x00, 0x00,
        0x27, 0x10, 0x00, 0x00, 0x00, 0x00,
    };
    uint8_t pkt[44 + sizeof(tlvs)];
    memset(pkt, 0, sizeof(pkt));
    fill_common(pkt, sizeof(pkt), PTP_MSG_SIGNALING, seq, 0x05, 0x80);
    memcpy(pkt + 44, tlvs, sizeof(tlvs));
    send_to(s.general_sock, PTP_GENERAL_PORT, pkt, sizeof(pkt));
}

static void send_signaling_interval(uint16_t seq)
{
    static const uint8_t tlv[] = { 0x00, 0x03, 0x00, 0x0c, 0x00, 0x80,
                                   0xc2, 0x00, 0x00, 0x02, 0x7e, 0x7e,
                                   0x7e, 0x03, 0x00, 0x00 };
    uint8_t pkt[44 + sizeof(tlv)];
    memset(pkt, 0, sizeof(pkt));
    fill_common(pkt, sizeof(pkt), PTP_MSG_SIGNALING, seq, 0x05, 0x80);
    memcpy(pkt + 44, tlv, sizeof(tlv));
    send_to(s.general_sock, PTP_GENERAL_PORT, pkt, sizeof(pkt));
}

/* ---------- receive path ---------- */

static void record_sync(uint16_t seq, uint64_t recv_ns)
{
    s.sync_cache[s.sync_cache_pos] = (sync_record_t){
        .seq = seq, .local_ns = recv_ns, .populated = true,
    };
    s.sync_cache_pos = (s.sync_cache_pos + 1) % SYNC_CACHE_SIZE;
}

static bool consume_sync(uint16_t seq, uint64_t *local_ns)
{
    for (int i = 0; i < SYNC_CACHE_SIZE; i++) {
        sync_record_t *rec = &s.sync_cache[i];
        if (rec->populated && !rec->consumed && rec->seq == seq) {
            rec->consumed = true;
            *local_ns = rec->local_ns;
            return true;
        }
    }
    return false;
}

static void update_offset(int64_t raw_offset)
{
    if (!s.offset_valid) {
        s.smoothed_offset_ns = raw_offset;
        s.acquire_start_ns = (int64_t)now_ns();
        s.offset_ns = raw_offset;
        s.offset_valid = true;
        return;
    }
    int64_t jitter = raw_offset - s.smoothed_offset_ns;
    int64_t elapsed = (int64_t)now_ns() - s.acquire_start_ns;
    if (jitter < 0) {
        if (jitter < SMOOTH_CLAMP_NS) {
            jitter = SMOOTH_CLAMP_NS;
        }
        s.smoothed_offset_ns += jitter / SMOOTH_DRIFT_DIV;
    } else if (elapsed < SMOOTH_ACQUIRE_NS) {
        s.smoothed_offset_ns += jitter;
    } else {
        s.smoothed_offset_ns += jitter / SMOOTH_SLOW_DIV;
    }
    s.offset_ns = s.smoothed_offset_ns;
}

static uint64_t ptp_ts_to_ns(const uint8_t *b)
{
    uint64_t secs = ((uint64_t)b[0] << 40) | ((uint64_t)b[1] << 32) |
                    ((uint64_t)b[2] << 24) | ((uint64_t)b[3] << 16) |
                    ((uint64_t)b[4] << 8) | (uint64_t)b[5];
    uint32_t nanos = ((uint32_t)b[6] << 24) | ((uint32_t)b[7] << 16) |
                     ((uint32_t)b[8] << 8) | (uint32_t)b[9];
    return secs * 1000000000ULL + nanos;
}

static void handle_message(const uint8_t *pkt, int len,
                           const struct sockaddr_in *from,
                           uint16_t *signaling_reply_seq)
{
    if (len < 34 || from->sin_addr.s_addr != s.peer.s_addr) {
        return;
    }
    uint8_t msg_type = pkt[0] & 0x0F;
    uint16_t seq = ((uint16_t)pkt[30] << 8) | pkt[31];

    if (msg_type == PTP_MSG_ANNOUNCE && len >= 64) {
        uint64_t gm = 0;
        for (int i = 0; i < 8; i++) {
            gm = (gm << 8) | pkt[53 + i];
        }
        if (gm != 0) {
            if (!s.gm_valid) {
                ESP_LOGI(TAG, "grandmaster %016llx", (unsigned long long)gm);
            }
            s.gm_clock_id = gm;
            s.gm_valid = true;
        }
    }

    switch (msg_type) {
    case PTP_MSG_SYNC: {
        uint64_t local = now_ns();
        record_sync(seq, local);
        s.sync_src = *from;
        s.sync_src.sin_port = htons(PTP_EVENT_PORT);
        s.have_sync_src = true;
        /* One-step clock: origin timestamp in the Sync itself. */
        if (len >= 44) {
            uint64_t origin = ptp_ts_to_ns(pkt + 34);
            if (origin > 0) {
                uint64_t cached;
                consume_sync(seq, &cached);
                update_offset((int64_t)origin - (int64_t)local);
            }
        }
        break;
    }
    case PTP_MSG_FOLLOW_UP: {
        if (len < 44) {
            break;
        }
        uint64_t origin = ptp_ts_to_ns(pkt + 34);
        uint64_t local;
        if (consume_sync(seq, &local)) {
            update_offset((int64_t)origin - (int64_t)local);
        }
        break;
    }
    case PTP_MSG_SIGNALING:
        *signaling_reply_seq = seq + 1;
        break;
    default:
        break;
    }
}

/* ---------- task ---------- */

static int bind_udp(int port)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return -1;
    }
    int one = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind %d failed: errno %d", port, errno);
        close(sock);
        return -1;
    }
    return sock;
}

static void ptp_task(void *arg)
{
    uint16_t signaling_seq = 0, announce_seq = 1, sync_seq = 1, delay_seq = 0;
    int sync_pairs = 0;
    uint64_t last_announce = 0, last_signaling = 0, last_sync = 0,
             last_delay = 0;

    send_signaling_apple(signaling_seq++);
    send_announce(announce_seq++);
    last_announce = last_signaling = now_ns();

    while (s.running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s.event_sock, &rfds);
        FD_SET(s.general_sock, &rfds);
        int maxfd = s.event_sock > s.general_sock ? s.event_sock
                                                  : s.general_sock;
        struct timeval tv = { .tv_usec = 50 * 1000 };
        int n = select(maxfd + 1, &rfds, NULL, NULL, &tv);

        uint16_t signaling_reply = 0;
        if (n > 0) {
            uint8_t buf[512];
            struct sockaddr_in from;
            socklen_t flen;
            for (int pass = 0; pass < 2; pass++) {
                int sock = pass == 0 ? s.event_sock : s.general_sock;
                if (!FD_ISSET(sock, &rfds)) {
                    continue;
                }
                flen = sizeof(from);
                int got = recvfrom(sock, buf, sizeof(buf), MSG_DONTWAIT,
                                   (struct sockaddr *)&from, &flen);
                if (got > 0) {
                    handle_message(buf, got, &from, &signaling_reply);
                }
            }
        }
        if (signaling_reply != 0) {
            send_signaling_interval(signaling_reply);
        }

        uint64_t now = now_ns();
        if (announce_seq <= 3 && now - last_announce >= 1000000000ULL) {
            send_announce(announce_seq++);
            last_announce = now;
        }
        if (now - last_signaling >= 3000000000ULL) {
            send_signaling_apple(signaling_seq++);
            last_signaling = now;
        }
        if (sync_pairs < 2 && now - last_sync >= 250000000ULL) {
            send_sync(sync_seq);
            send_follow_up(sync_seq, now);
            sync_seq++;
            sync_pairs++;
            last_sync = now;
        }
        if (s.offset_valid && now - last_delay >= 250000000ULL) {
            send_delay_req(delay_seq++);
            last_delay = now;
        }
    }

    close(s.event_sock);
    close(s.general_sock);
    s.event_sock = s.general_sock = -1;
    vTaskDelete(NULL);
}

int ptp_start(const char *peer_ip)
{
    if (s.running) {
        return 0;
    }
    memset(&s, 0, sizeof(s));
    if (inet_pton(AF_INET, peer_ip, &s.peer) != 1) {
        return -1;
    }
    s.event_sock = bind_udp(PTP_EVENT_PORT);
    s.general_sock = bind_udp(PTP_GENERAL_PORT);
    if (s.event_sock < 0 || s.general_sock < 0) {
        if (s.event_sock >= 0) {
            close(s.event_sock);
        }
        if (s.general_sock >= 0) {
            close(s.general_sock);
        }
        return -1;
    }
    uint64_t r;
    esp_fill_random(&r, sizeof(r));
    s.clock_id = r;
    s.running = true;

    /* Timing matters more than throughput here: the PTP task runs on core 0
     * with the network stack so offset timestamps see consistent latency. */
    if (xTaskCreatePinnedToCore(ptp_task, "ptp", 4096, NULL, 18, NULL, 0) !=
        pdPASS) {
        s.running = false;
        close(s.event_sock);
        close(s.general_sock);
        return -1;
    }
    ESP_LOGI(TAG, "PTP clock %016llx following %s",
             (unsigned long long)s.clock_id, peer_ip);
    return 0;
}

void ptp_stop(void)
{
    s.running = false;
    vTaskDelay(pdMS_TO_TICKS(150)); /* let the task close its sockets */
}

bool ptp_ready(void)
{
    return s.offset_valid && s.gm_valid;
}

bool ptp_wait_ready(int timeout_ms)
{
    int waited = 0;
    while (waited < timeout_ms) {
        if (ptp_ready()) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
        waited += 50;
    }
    return ptp_ready();
}

static uint64_t ns_to_frac64(uint64_t ns)
{
    uint64_t hi = (ns << 32) / 1000000000ULL;
    uint64_t rem = (ns << 32) % 1000000000ULL;
    return (hi << 32) | ((rem << 32) / 1000000000ULL);
}

bool ptp_anchor_after(int lead_ms, ptp_anchor_t *out)
{
    if (!ptp_ready()) {
        return false;
    }
    int64_t master = (int64_t)now_ns() + s.offset_ns +
                     (int64_t)lead_ms * 1000000LL;
    if (master < 0) {
        return false;
    }
    out->timeline_id = s.gm_clock_id;
    out->seconds = (uint64_t)master / 1000000000ULL;
    out->fraction = ns_to_frac64((uint64_t)master % 1000000000ULL);
    return true;
}
