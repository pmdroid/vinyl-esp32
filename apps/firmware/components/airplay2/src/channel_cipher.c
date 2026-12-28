#include "airplay2/channel_cipher.h"

#include <string.h>
#include <sys/socket.h>

#include "esp_log.h"
#include "airplay2/hap_crypto.h"

static const char *TAG = "chan_cipher";

static int init_keys(channel_cipher_t *c, const uint8_t *secret,
                     size_t secret_len, const char *salt,
                     const char *write_info, const char *read_info)
{
    memset(c, 0, sizeof(*c));
    if (hap_hkdf_sha512(secret, secret_len, salt, write_info,
                        c->write_key, 32) != 0 ||
        hap_hkdf_sha512(secret, secret_len, salt, read_info,
                        c->read_key, 32) != 0) {
        return -1;
    }
    return 0;
}

int channel_cipher_init_control(channel_cipher_t *c,
                                const uint8_t *secret, size_t secret_len)
{
    return init_keys(c, secret, secret_len, "Control-Salt",
                     "Control-Write-Encryption-Key",
                     "Control-Read-Encryption-Key");
}

int channel_cipher_init_event(channel_cipher_t *c,
                              const uint8_t *secret, size_t secret_len)
{
    return init_keys(c, secret, secret_len, "Events-Salt",
                     "Events-Read-Encryption-Key",
                     "Events-Write-Encryption-Key");
}

static int send_all(int sock, const uint8_t *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = send(sock, buf, len, 0);
        if (n <= 0) {
            return -1;
        }
        buf += n;
        len -= n;
    }
    return 0;
}

static int recv_all(int sock, uint8_t *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = recv(sock, buf, len, 0);
        if (n <= 0) {
            return -1;
        }
        buf += n;
        len -= n;
    }
    return 0;
}

int channel_cipher_send(channel_cipher_t *c, int sock,
                        const uint8_t *plain, size_t len)
{
    uint8_t block[2 + CHANNEL_BLOCK_MAX + 16];

    while (len > 0) {
        size_t n = len > CHANNEL_BLOCK_MAX ? CHANNEL_BLOCK_MAX : len;
        block[0] = (uint8_t)(n & 0xFF);
        block[1] = (uint8_t)(n >> 8);

        uint8_t nonce[12] = { 0 };
        for (int i = 0; i < 8; i++) {
            nonce[4 + i] = (uint8_t)(c->write_ctr >> (8 * i));
        }
        if (hap_chachapoly_seal(c->write_key, nonce, block, 2, plain, n,
                                block + 2) != 0) {
            return -1;
        }
        c->write_ctr++;
        if (send_all(sock, block, 2 + n + 16) != 0) {
            return -1;
        }
        plain += n;
        len -= n;
    }
    return 0;
}

int channel_cipher_recv_block(channel_cipher_t *c, int sock,
                              uint8_t *out, size_t cap)
{
    uint8_t hdr[2];
    if (recv_all(sock, hdr, 2) != 0) {
        return -1;
    }
    size_t n = (size_t)hdr[0] | ((size_t)hdr[1] << 8);
    if (n > CHANNEL_BLOCK_MAX || n > cap) {
        ESP_LOGE(TAG, "encrypted block too large: %zu", n);
        return -1;
    }

    uint8_t block[CHANNEL_BLOCK_MAX + 16];
    if (recv_all(sock, block, n + 16) != 0) {
        return -1;
    }

    uint8_t nonce[12] = { 0 };
    for (int i = 0; i < 8; i++) {
        nonce[4 + i] = (uint8_t)(c->read_ctr >> (8 * i));
    }
    if (hap_chachapoly_open(c->read_key, nonce, hdr, 2, block, n + 16,
                            out) != 0) {
        ESP_LOGE(TAG, "channel decrypt failed (block %llu)",
                 (unsigned long long)c->read_ctr);
        return -1;
    }
    c->read_ctr++;
    return (int)n;
}
