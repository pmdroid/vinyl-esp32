#pragma once

#include <stdint.h>
#include <stddef.h>

/* Raw 24-bit PCM ring buffer for Chromecast live audio streaming.
 *
 * The capture task writes raw I2S frames (24-bit stereo interleaved) here
 * as-is; the HTTP stream handler reads them out to the Chromecast.
 *
 * 48 kHz stereo, 352-sample frames (7.33 ms each), 96-frame ring (~0.7 s). */

#define PCM_STREAM_SPF      352
#define PCM_STREAM_CHANNELS 2
#define PCM_STREAM_BPS      3        /* bytes per 24-bit sample */
#define PCM_STREAM_FRAME_BYTES (PCM_STREAM_SPF * PCM_STREAM_CHANNELS * PCM_STREAM_BPS)
#define PCM_STREAM_RING_FRAMES 96

int pcm_stream_ring_init(void);
void pcm_stream_ring_reset(void);

/* Write one frame of 24-bit stereo interleaved PCM. Blocks briefly if full.
 * [len] must equal PCM_STREAM_FRAME_BYTES. */
void pcm_stream_ring_write(const uint8_t *frame, size_t len);

/* Read up to [len] bytes. Returns bytes read, 0 if no data, -1 on error.
 * Blocks up to [timeout_ms]; pass 0 for non-blocking. */
int pcm_stream_ring_read(uint8_t *buf, size_t len, int timeout_ms);

/* Number of readable bytes currently in the ring. */
size_t pcm_stream_ring_available(void);
