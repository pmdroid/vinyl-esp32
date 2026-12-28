#pragma once

#include <stdint.h>
#include <stddef.h>

/* AirPlay 2 control/event channel cipher: every message goes out in blocks
 * of  uint16 LE plaintext-len || ciphertext || 16-byte tag,  AAD = the
 * 2-byte length prefix, nonce = 4 zero bytes || uint64 LE block counter
 * (separate counters per direction). Plaintext per block <= 0x400. */

#define CHANNEL_BLOCK_MAX 0x400

typedef struct {
    uint8_t write_key[32];
    uint8_t read_key[32];
    uint64_t write_ctr;
    uint64_t read_ctr;
} channel_cipher_t;

/* Control channel: HKDF("Control-Salt", Control-{Write,Read}-Encryption-Key)
 * over the pairing shared secret. */
int channel_cipher_init_control(channel_cipher_t *c,
                                const uint8_t *secret, size_t secret_len);

/* Event channel is a reverse channel: our write direction uses the
 * receiver's read key. */
int channel_cipher_init_event(channel_cipher_t *c,
                              const uint8_t *secret, size_t secret_len);

/* Encrypts and sends plaintext over sock (handles block splitting).
 * Returns 0 on success. */
int channel_cipher_send(channel_cipher_t *c, int sock,
                        const uint8_t *plain, size_t len);

/* Reads and decrypts exactly one block from sock into out (cap must be
 * >= CHANNEL_BLOCK_MAX). Returns plaintext length or -1. */
int channel_cipher_recv_block(channel_cipher_t *c, int sock,
                              uint8_t *out, size_t cap);
