#pragma once

#include <stdint.h>
#include <stddef.h>

/* SRP-6a client (RFC 5054, 3072-bit group, SHA-512) exactly as Apple's
 * pair-setup uses it: username "Pair-Setup", k and u over padded values,
 * H(g) over the raw generator byte. The 3072-bit modexps run on the ESP32
 * RSA accelerator via mbedtls (CONFIG_MBEDTLS_HARDWARE_MPI). */

#define SRP_N_BYTES   384
#define SRP_KEY_BYTES 64 /* K = SHA-512(PAD(S)) */
#define SRP_PROOF_BYTES 64

typedef struct srp_client srp_client_t;

srp_client_t *srp_client_new(const char *username, const char *password);
void srp_client_free(srp_client_t *c);

/* Generates the ephemeral private key and writes A = g^a mod N, padded. */
int srp_client_generate_a(srp_client_t *c, uint8_t A[SRP_N_BYTES]);

/* Consumes the server's salt and B, computes the session key K and the
 * client proof M1. */
int srp_client_process_b(srp_client_t *c,
                         const uint8_t *salt, size_t salt_len,
                         const uint8_t *B, size_t B_len,
                         uint8_t M1[SRP_PROOF_BYTES]);

/* Verifies the server proof M2 = H(PAD(A) | M1 | K). Returns 0 on match. */
int srp_client_verify_m2(srp_client_t *c, const uint8_t *M2, size_t M2_len);

const uint8_t *srp_client_session_key(const srp_client_t *c); /* 64 bytes */
