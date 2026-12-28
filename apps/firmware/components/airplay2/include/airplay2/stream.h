#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* Stream codec: 1 = ALAC 24/48 lossless, 0 = raw PCM 24/48. */
#ifndef STREAM_CODEC_ALAC
#define STREAM_CODEC_ALAC 1
#endif

/* Core to pin the audio plane (capture + senders) to. On dual-core targets
 * that is core 1, kept apart from WiFi/lwIP on core 0. The ESP32-C5 is
 * single-core, where pinning to core 1 would assert — use no affinity and let
 * the scheduler run everything on the one core by priority. */
#if CONFIG_FREERTOS_UNICORE
#define APP_AUDIO_CORE  tskNO_AFFINITY
#else
#define APP_AUDIO_CORE  1
#endif

#define STREAM_SAMPLE_RATE  48000
#define STREAM_SPF          352 /* samples per frame */
#define STREAM_CHANNELS     2
#define STREAM_BYTES_PER_SAMPLE 3 /* 24-bit LE PCM */
#define STREAM_FRAME_BYTES  (STREAM_SPF * STREAM_CHANNELS * STREAM_BYTES_PER_SAMPLE)

/* The ring stores per-frame CODEC PAYLOADS (ALAC-encoded, or raw PCM when
 * STREAM_CODEC_ALAC=0) with a 2-byte length prefix, encoded once by the
 * capture task so both senders share one encode. Max payload covers an
 * incompressible ALAC frame (escape ~= raw + small header). */
#define STREAM_PAYLOAD_MAX  (STREAM_FRAME_BYTES + 64)
#define STREAM_SLOT_BYTES   (2 + STREAM_PAYLOAD_MAX)

/* Jitter ring depth. Each frame is 7.33 ms (STREAM_SPF/STREAM_SAMPLE_RATE).
 *
 * With PSRAM (ESP32-C5-N8R8) the ring lives in the 8 MB of external RAM, so we
 * make it seconds-deep: a stalled speaker's frames accumulate here instead of
 * being dropped, out-buffering RF stalls that the old 176 ms ring could not.
 * 384 frames ≈ 2.8 s, comfortably under the 4 s playout anchor (ANCHOR_LEAD_MS)
 * so buffered frames still arrive before their deadline. Tunable 256–512.
 *
 * Without PSRAM, heap is the binding constraint: 24 frames (~176 ms) is the
 * measured sweet spot — growing it re-starved lwIP pbufs and INCREASED drops.
 * The ring is allocated accordingly in stream_ring_init(). */
#if CONFIG_SPIRAM
#define STREAM_RING_FRAMES  384
#else
#define STREAM_RING_FRAMES  24
#endif

/* AirPlay 2 protocol constants. */
#define AIRPLAY_STREAM_TYPE_BUFFERED   103
#define AIRPLAY_COMPRESSION_PCM         1
#define AIRPLAY_COMPRESSION_ALAC        2
#define AIRPLAY_AUDIO_FORMAT_PCM48000_24_2  0x20000ULL   /* bit 17 */
#define AIRPLAY_AUDIO_FORMAT_ALAC48000_24_2 0x200000ULL  /* bit 21 */

/* SSRC carries the codec: audioFormat bit index in the high byte. */
#define STREAM_SSRC_PCM48000_24  0x11000000u /* bit 17 */
#define STREAM_SSRC_ALAC48000_24 0x15000000u /* bit 21 */

typedef struct {
    char ip[16];
    int data_port;
    uint8_t key[32];   /* shk: first 32 bytes of the pairing shared secret */
    uint32_t ssrc;
    uint32_t seq0;     /* shared across the stereo pair */
    uint32_t ts0;

    int sock;
    TaskHandle_t task;
    volatile bool running;
    char name[12];
} stream_sender_t;

int stream_ring_init(void);

/* Resets the ring write index; only call with no senders running. */
void stream_ring_reset(void);

/* Copies one codec payload (encoded once by the capture task) into the ring
 * and wakes the senders. len <= STREAM_PAYLOAD_MAX. */
void stream_ring_write(const uint8_t *payload, uint16_t len);

/* Connects to the speaker's data port and starts the sender task. Senders
 * start at the current ring head, so start them right after ring_reset. */
int stream_sender_start(stream_sender_t *snd);
void stream_sender_stop(stream_sender_t *snd);

/* Read persistent sender statistics (last values from the last pair task).
 * Each array element corresponds to one sender slot. */
void stream_get_sender_stats(uint32_t sent[2], uint32_t dropped[2],
                             uint32_t stall_peer[2],
                             uint32_t stall_lowheap[2]);
