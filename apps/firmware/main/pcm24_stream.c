#include "pcm24_stream.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "pcm_stream";

static uint8_t *s_ring;
static size_t s_ring_size;
static volatile size_t s_write_idx;
static volatile size_t s_read_idx;
static SemaphoreHandle_t s_data_sem;

int pcm_stream_ring_init(void)
{
    s_ring_size = PCM_STREAM_FRAME_BYTES * PCM_STREAM_RING_FRAMES;
    s_ring = malloc(s_ring_size);
    if (!s_ring) {
        ESP_LOGE(TAG, "failed to allocate %u bytes for PCM ring",
                 (unsigned)s_ring_size);
        return -1;
    }
    memset(s_ring, 0, s_ring_size);
    s_write_idx = 0;
    s_read_idx = 0;
    s_data_sem = xSemaphoreCreateCounting(PCM_STREAM_RING_FRAMES, 0);
    if (!s_data_sem) {
        free(s_ring);
        s_ring = NULL;
        return -1;
    }
    ESP_LOGI(TAG, "ring ready: %u frames, %u bytes total",
             (unsigned)PCM_STREAM_RING_FRAMES, (unsigned)s_ring_size);
    return 0;
}

void pcm_stream_ring_reset(void)
{
    s_write_idx = 0;
    s_read_idx = 0;
    while (xSemaphoreTake(s_data_sem, 0) == pdTRUE) {}
}

void pcm_stream_ring_write(const uint8_t *frame, size_t len)
{
    if (!s_ring || len != PCM_STREAM_FRAME_BYTES) return;

    size_t frame_bytes = PCM_STREAM_FRAME_BYTES;

    /* If ring is full, skip the oldest frame to make room */
    size_t used = ((s_write_idx + s_ring_size - s_read_idx) % s_ring_size)
                  / frame_bytes;
    size_t available = PCM_STREAM_RING_FRAMES - used;
    if (available <= 0) {
        s_read_idx = (s_read_idx + frame_bytes) % s_ring_size;
        xSemaphoreTake(s_data_sem, 0);
    }

    memcpy(s_ring + s_write_idx, frame, frame_bytes);
    s_write_idx = (s_write_idx + frame_bytes) % s_ring_size;
    xSemaphoreGive(s_data_sem);
}

int pcm_stream_ring_read(uint8_t *buf, size_t len, int timeout_ms)
{
    if (!s_ring || len == 0) return -1;

    TickType_t ticks = timeout_ms > 0 ? pdMS_TO_TICKS(timeout_ms) : 0;
    if (xSemaphoreTake(s_data_sem, ticks) != pdTRUE) {
        return 0;
    }

    size_t frame_bytes = PCM_STREAM_FRAME_BYTES;
    size_t copy = len < frame_bytes ? len : frame_bytes;
    size_t tail = s_ring_size - s_read_idx;
    if (copy <= tail) {
        memcpy(buf, s_ring + s_read_idx, copy);
    } else {
        memcpy(buf, s_ring + s_read_idx, tail);
        memcpy(buf + tail, s_ring, copy - tail);
    }
    s_read_idx = (s_read_idx + copy) % s_ring_size;
    return (int)copy;
}

size_t pcm_stream_ring_available(void)
{
    if (!s_ring) return 0;
    return (size_t)uxSemaphoreGetCount(s_data_sem) * PCM_STREAM_FRAME_BYTES;
}
