#include "airplay2/hap_crypto.h"

#include <string.h>

#include "psa/crypto.h"

void hap_chacha_init(hap_chacha_ctx *ctx)
{
    ctx->key_id = 0;
}

int hap_chacha_setkey(hap_chacha_ctx *ctx, const uint8_t key[32])
{
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_CHACHA20_POLY1305);
    psa_set_key_type(&attr, PSA_KEY_TYPE_CHACHA20);

    psa_key_id_t key_id;
    psa_status_t status = psa_import_key(&attr, key, 32, &key_id);
    if (status != PSA_SUCCESS) {
        ctx->key_id = 0;
        return -1;
    }
    ctx->key_id = (uint32_t)key_id;
    return 0;
}

void hap_chacha_free(hap_chacha_ctx *ctx)
{
    if (ctx->key_id != 0) {
        psa_destroy_key(ctx->key_id);
        ctx->key_id = 0;
    }
}

int hap_hkdf_sha512(const uint8_t *ikm, size_t ikm_len,
                    const char *salt, const char *info,
                    uint8_t *out, size_t out_len)
{
    psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
    psa_status_t status;

    status = psa_key_derivation_setup(&op, PSA_ALG_HKDF(PSA_ALG_SHA_512));
    if (status != PSA_SUCCESS) {
        goto exit;
    }

    if (salt && salt[0] != '\0') {
        status = psa_key_derivation_input_bytes(&op,
                    PSA_KEY_DERIVATION_INPUT_SALT,
                    (const uint8_t *)salt, strlen(salt));
        if (status != PSA_SUCCESS) {
            goto exit;
        }
    }

    status = psa_key_derivation_input_bytes(&op,
                PSA_KEY_DERIVATION_INPUT_SECRET,
                ikm, ikm_len);
    if (status != PSA_SUCCESS) {
        goto exit;
    }

    status = psa_key_derivation_input_bytes(&op,
                PSA_KEY_DERIVATION_INPUT_INFO,
                (const uint8_t *)info, strlen(info));
    if (status != PSA_SUCCESS) {
        goto exit;
    }

    status = psa_key_derivation_output_bytes(&op, out, out_len);

exit:
    psa_key_derivation_abort(&op);
    return (status == PSA_SUCCESS) ? 0 : -1;
}

int hap_chachapoly_seal(const uint8_t key[32], const uint8_t nonce[12],
                        const uint8_t *aad, size_t aad_len,
                        const uint8_t *plain, size_t plain_len,
                        uint8_t *out)
{
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_CHACHA20_POLY1305);
    psa_set_key_type(&attr, PSA_KEY_TYPE_CHACHA20);

    psa_key_id_t key_id;
    psa_status_t status = psa_import_key(&attr, key, 32, &key_id);
    if (status != PSA_SUCCESS) {
        return -1;
    }

    size_t out_len = 0;
    status = psa_aead_encrypt(key_id, PSA_ALG_CHACHA20_POLY1305,
                              nonce, 12,
                              aad, aad_len,
                              plain, plain_len,
                              out, plain_len + 16, &out_len);

    psa_destroy_key(key_id);
    return (status == PSA_SUCCESS) ? 0 : -1;
}

int hap_chachapoly_seal_ctx(hap_chacha_ctx *ctx,
                            const uint8_t nonce[12],
                            const uint8_t *aad, size_t aad_len,
                            const uint8_t *plain, size_t plain_len,
                            uint8_t *out)
{
    size_t out_len = 0;
    psa_status_t status = psa_aead_encrypt(ctx->key_id,
                                            PSA_ALG_CHACHA20_POLY1305,
                                            nonce, 12,
                                            aad, aad_len,
                                            plain, plain_len,
                                            out, plain_len + 16, &out_len);
    return (status == PSA_SUCCESS) ? 0 : -1;
}

int hap_chachapoly_open(const uint8_t key[32], const uint8_t nonce[12],
                        const uint8_t *aad, size_t aad_len,
                        const uint8_t *cipher, size_t cipher_len,
                        uint8_t *out)
{
    if (cipher_len < 16) {
        return -1;
    }

    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_CHACHA20_POLY1305);
    psa_set_key_type(&attr, PSA_KEY_TYPE_CHACHA20);

    psa_key_id_t key_id;
    psa_status_t status = psa_import_key(&attr, key, 32, &key_id);
    if (status != PSA_SUCCESS) {
        return -1;
    }

    size_t out_len = 0;
    status = psa_aead_decrypt(key_id, PSA_ALG_CHACHA20_POLY1305,
                              nonce, 12,
                              aad, aad_len,
                              cipher, cipher_len,
                              out, cipher_len - 16, &out_len);

    psa_destroy_key(key_id);
    return (status == PSA_SUCCESS) ? 0 : -1;
}

void hap_nonce_from_label(const char *label, uint8_t nonce[12])
{
    size_t n = strlen(label);
    memset(nonce, 0, 12);
    if (n > 12) {
        n = 12;
    }
    memcpy(nonce + 12 - n, label, n);
}
