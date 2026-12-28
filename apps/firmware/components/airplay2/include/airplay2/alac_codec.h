#pragma once

#include <stdint.h>

/* ALAC 24-bit/48kHz stereo encoder, 352 samples/frame, backed by
 * Espressif's Xtensa-optimized esp_audio_codec. */

/* Worst-case encoded frame bound (raw PCM frame can't compress; ALAC adds a
 * small per-frame header). Generous fixed cap for buffer sizing. */
#define ALAC_MAX_FRAME_BYTES (352 * 2 * 3 + 64)

/* esp_audio_codec emits the full ALAC magic cookie (24-byte
 * ALACSpecificConfig + 12-byte channel atom + 12-byte channel layout = 48). */
#define ALAC_COOKIE_MAX 64

#ifdef __cplusplus
extern "C" {
#endif

int alac_encoder_init(void);

/* pcm: packed 24-bit LE interleaved stereo (STREAM_FRAME_BYTES). Returns
 * encoded byte count into out (must hold ALAC_MAX_FRAME_BYTES) or <0. */
int alac_encode_frame(const uint8_t *pcm, int pcm_bytes, uint8_t *out);

/* Copies the encoder's own ALACSpecificConfig for the SETUP "asc" field.
 * Returns the cookie length, or <0 on error. */
int alac_magic_cookie(uint8_t *out, int cap);

#ifdef __cplusplus
}
#endif
