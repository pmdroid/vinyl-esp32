#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ChaCha20-Poly1305 context for hot-path AEAD (avoids per-call key import). */
typedef struct {
    uint32_t key_id; /* psa_key_id_t */
} hap_chacha_ctx;

#define HAP_CHACHA_CTX_INIT { 0 }

void hap_chacha_init(hap_chacha_ctx *ctx);
int  hap_chacha_setkey(hap_chacha_ctx *ctx, const uint8_t key[32]);
void hap_chacha_free(hap_chacha_ctx *ctx);

/* HKDF-SHA512 (the only KDF AirPlay 2 pairing uses). */
int hap_hkdf_sha512(const uint8_t *ikm, size_t ikm_len,
                    const char *salt, const char *info,
                    uint8_t *out, size_t out_len);

/* ChaCha20-Poly1305 AEAD; ciphertext = enc || 16-byte tag appended. */
int hap_chachapoly_seal(const uint8_t key[32], const uint8_t nonce[12],
                        const uint8_t *aad, size_t aad_len,
                        const uint8_t *plain, size_t plain_len,
                        uint8_t *out /* plain_len + 16 */);

/* Same, but with a caller-owned context (key imported once via
 * hap_chacha_setkey); for hot paths that seal at frame rate. */
int hap_chachapoly_seal_ctx(hap_chacha_ctx *ctx,
                            const uint8_t nonce[12],
                            const uint8_t *aad, size_t aad_len,
                            const uint8_t *plain, size_t plain_len,
                            uint8_t *out /* plain_len + 16 */);

int hap_chachapoly_open(const uint8_t key[32], const uint8_t nonce[12],
                        const uint8_t *aad, size_t aad_len,
                        const uint8_t *cipher, size_t cipher_len, /* incl. tag */
                        uint8_t *out /* cipher_len - 16 */);

/* Right-aligns a label like "PS-Msg05" in a zeroed 12-byte nonce. */
void hap_nonce_from_label(const char *label, uint8_t nonce[12]);
