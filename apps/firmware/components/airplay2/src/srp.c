#include "airplay2/srp.h"

#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "mbedtls/bignum.h"
#include "psa/crypto.h"

static const char *TAG = "srp";

/* RFC 5054 3072-bit group, generator 5. */
static const char *N_HEX =
    "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD1"
    "29024E088A67CC74020BBEA63B139B22514A08798E3404DD"
    "EF9519B3CD3A431B302B0A6DF25F14374FE1356D6D51C245"
    "E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7ED"
    "EE386BFB5A899FA5AE9F24117C4B1FE649286651ECE45B3D"
    "C2007CB8A163BF0598DA48361C55D39A69163FA8FD24CF5F"
    "83655D23DCA3AD961C62F356208552BB9ED529077096966D"
    "670C354E4ABC9804F1746C08CA18217C32905E462E36CE3B"
    "E39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9"
    "DE2BCBF6955817183995497CEA956AE515D2261898FA0510"
    "15728E5A8AAAC42DAD33170D04507A33A85521ABDF1CBA64"
    "ECFB850458DBEF0A8AEA71575D060C7DB3970F85A6E1E4C7"
    "ABF5AE8CDB0933D71E8C94E04A25619DCEE3D2261AD2EE6B"
    "F12FFA06D98A0864D87602733EC86A64521F2B18177B200C"
    "BBE117577A615D6C770988C0BAD946E208E24FA074E5AB31"
    "43DB5BFCE0FD108E4B82D120A93AD2CAFFFFFFFFFFFFFFFF";

struct srp_client {
    char *username;
    char *password;
    mbedtls_mpi N, g, a, A, B;
    uint8_t salt[64];
    size_t salt_len;
    uint8_t K[SRP_KEY_BYTES];
    uint8_t M1[SRP_PROOF_BYTES];
    int have_key;
};

static int mpi_to_padded(const mbedtls_mpi *x, uint8_t *out, size_t size)
{
    return mbedtls_mpi_write_binary(x, out, size); /* left-pads with zeros */
}

static int rng_cb(void *ctx, unsigned char *buf, size_t len)
{
    (void)ctx;
    esp_fill_random(buf, len);
    return 0;
}

srp_client_t *srp_client_new(const char *username, const char *password)
{
    srp_client_t *c = calloc(1, sizeof(*c));
    if (!c) {
        return NULL;
    }
    c->username = strdup(username);
    c->password = strdup(password);
    mbedtls_mpi_init(&c->N);
    mbedtls_mpi_init(&c->g);
    mbedtls_mpi_init(&c->a);
    mbedtls_mpi_init(&c->A);
    mbedtls_mpi_init(&c->B);
    if (!c->username || !c->password ||
        mbedtls_mpi_read_string(&c->N, 16, N_HEX) != 0 ||
        mbedtls_mpi_lset(&c->g, 5) != 0) {
        srp_client_free(c);
        return NULL;
    }
    return c;
}

void srp_client_free(srp_client_t *c)
{
    if (!c) {
        return;
    }
    mbedtls_mpi_free(&c->N);
    mbedtls_mpi_free(&c->g);
    mbedtls_mpi_free(&c->a);
    mbedtls_mpi_free(&c->A);
    mbedtls_mpi_free(&c->B);
    free(c->username);
    free(c->password);
    memset(c->K, 0, sizeof(c->K));
    free(c);
}

int srp_client_generate_a(srp_client_t *c, uint8_t A[SRP_N_BYTES])
{
    int ret = mbedtls_mpi_fill_random(&c->a, 64, rng_cb, NULL);
    if (ret != 0) {
        return ret;
    }
    ret = mbedtls_mpi_exp_mod(&c->A, &c->g, &c->a, &c->N, NULL);
    if (ret != 0) {
        return ret;
    }
    return mpi_to_padded(&c->A, A, SRP_N_BYTES);
}

/* H(...) = SHA-512 over concatenated parts (PSA Crypto API). */
static void sha512_parts(uint8_t out[64], int count,
                         const uint8_t *parts[], const size_t lens[])
{
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    psa_hash_setup(&op, PSA_ALG_SHA_512);
    for (int i = 0; i < count; i++) {
        psa_hash_update(&op, parts[i], lens[i]);
    }
    size_t hash_len;
    psa_hash_finish(&op, out, 64, &hash_len);
}

int srp_client_process_b(srp_client_t *c,
                         const uint8_t *salt, size_t salt_len,
                         const uint8_t *B, size_t B_len,
                         uint8_t M1[SRP_PROOF_BYTES])
{
    if (salt_len > sizeof(c->salt)) {
        return -1;
    }
    memcpy(c->salt, salt, salt_len);
    c->salt_len = salt_len;

    int ret = mbedtls_mpi_read_binary(&c->B, B, B_len);
    if (ret != 0) {
        return ret;
    }

    mbedtls_mpi Bmod, x, v, u, k, S, tmp, exp;
    mbedtls_mpi_init(&Bmod);
    mbedtls_mpi_init(&x);
    mbedtls_mpi_init(&v);
    mbedtls_mpi_init(&u);
    mbedtls_mpi_init(&k);
    mbedtls_mpi_init(&S);
    mbedtls_mpi_init(&tmp);
    mbedtls_mpi_init(&exp);

    uint8_t Apad[SRP_N_BYTES], Bpad[SRP_N_BYTES], Spad[SRP_N_BYTES];
    uint8_t h[64];

    ret = mbedtls_mpi_mod_mpi(&Bmod, &c->B, &c->N);
    if (ret != 0 || mbedtls_mpi_cmp_int(&Bmod, 0) == 0) {
        ret = ret ? ret : -1;
        goto out;
    }

    /* x = H(salt | H(user ":" pass)) */
    {
        size_t ul = strlen(c->username), pl = strlen(c->password);
        uint8_t *up = malloc(ul + 1 + pl);
        if (!up) {
            ret = -1;
            goto out;
        }
        memcpy(up, c->username, ul);
        up[ul] = ':';
        memcpy(up + ul + 1, c->password, pl);
        uint8_t ip[64];
        const uint8_t *p1[] = { up };
        const size_t l1[] = { ul + 1 + pl };
        sha512_parts(ip, 1, p1, l1);
        free(up);
        const uint8_t *p2[] = { c->salt, ip };
        const size_t l2[] = { c->salt_len, sizeof(ip) };
        sha512_parts(h, 2, p2, l2);
        ret = mbedtls_mpi_read_binary(&x, h, sizeof(h));
        if (ret != 0) {
            goto out;
        }
    }

    /* u = H(PAD(A) | PAD(B)) */
    ret = mpi_to_padded(&c->A, Apad, SRP_N_BYTES);
    if (ret != 0) {
        goto out;
    }
    ret = mpi_to_padded(&c->B, Bpad, SRP_N_BYTES);
    if (ret != 0) {
        goto out;
    }
    {
        const uint8_t *p[] = { Apad, Bpad };
        const size_t l[] = { SRP_N_BYTES, SRP_N_BYTES };
        sha512_parts(h, 2, p, l);
        ret = mbedtls_mpi_read_binary(&u, h, sizeof(h));
        if (ret != 0) {
            goto out;
        }
    }

    /* k = H(N | PAD(g)) */
    {
        uint8_t Nb[SRP_N_BYTES], gpad[SRP_N_BYTES];
        ret = mbedtls_mpi_write_binary(&c->N, Nb, SRP_N_BYTES);
        if (ret != 0) {
            goto out;
        }
        memset(gpad, 0, sizeof(gpad));
        gpad[SRP_N_BYTES - 1] = 5;
        const uint8_t *p[] = { Nb, gpad };
        const size_t l[] = { SRP_N_BYTES, SRP_N_BYTES };
        sha512_parts(h, 2, p, l);
        ret = mbedtls_mpi_read_binary(&k, h, sizeof(h));
        if (ret != 0) {
            goto out;
        }
    }

    /* S = (B - k*g^x)^(a + u*x) mod N */
    ret = mbedtls_mpi_exp_mod(&v, &c->g, &x, &c->N, NULL); /* g^x */
    if (ret != 0) {
        goto out;
    }
    ret = mbedtls_mpi_mul_mpi(&tmp, &k, &v); /* k*g^x */
    if (ret != 0) {
        goto out;
    }
    ret = mbedtls_mpi_sub_mpi(&tmp, &Bmod, &tmp); /* B - k*g^x */
    if (ret != 0) {
        goto out;
    }
    ret = mbedtls_mpi_mod_mpi(&tmp, &tmp, &c->N);
    if (ret != 0) {
        goto out;
    }
    ret = mbedtls_mpi_mul_mpi(&exp, &u, &x); /* u*x */
    if (ret != 0) {
        goto out;
    }
    ret = mbedtls_mpi_add_mpi(&exp, &exp, &c->a); /* a + u*x */
    if (ret != 0) {
        goto out;
    }
    ret = mbedtls_mpi_exp_mod(&S, &tmp, &exp, &c->N, NULL);
    if (ret != 0) {
        goto out;
    }

    /* K = H(PAD(S)) */
    ret = mpi_to_padded(&S, Spad, SRP_N_BYTES);
    if (ret != 0) {
        goto out;
    }
    {
        const uint8_t *p[] = { Spad };
        const size_t l[] = { SRP_N_BYTES };
        sha512_parts(c->K, 1, p, l);
    }
    c->have_key = 1;

    /* M1 = H((H(N) xor H(g)) | H(user) | salt | PAD(A) | PAD(B) | K).
     * H(g) is over the single raw byte 0x05, NOT padded. */
    {
        uint8_t Nb[SRP_N_BYTES];
        ret = mbedtls_mpi_write_binary(&c->N, Nb, SRP_N_BYTES);
        if (ret != 0) {
            goto out;
        }
        uint8_t HN[64], Hg[64], HI[64];
        const uint8_t gbyte = 5;
        const uint8_t *pn[] = { Nb };
        const size_t ln[] = { SRP_N_BYTES };
        sha512_parts(HN, 1, pn, ln);
        const uint8_t *pg[] = { &gbyte };
        const size_t lg[] = { 1 };
        sha512_parts(Hg, 1, pg, lg);
        for (int i = 0; i < 64; i++) {
            HN[i] ^= Hg[i];
        }
        const uint8_t *pi[] = { (const uint8_t *)c->username };
        const size_t li[] = { strlen(c->username) };
        sha512_parts(HI, 1, pi, li);

        const uint8_t *pm[] = { HN, HI, c->salt, Apad, Bpad, c->K };
        const size_t lm[] = { 64, 64, c->salt_len, SRP_N_BYTES, SRP_N_BYTES,
                              sizeof(c->K) };
        sha512_parts(c->M1, 6, pm, lm);
        memcpy(M1, c->M1, SRP_PROOF_BYTES);
    }

out:
    mbedtls_mpi_free(&Bmod);
    mbedtls_mpi_free(&x);
    mbedtls_mpi_free(&v);
    mbedtls_mpi_free(&u);
    mbedtls_mpi_free(&k);
    mbedtls_mpi_free(&S);
    mbedtls_mpi_free(&tmp);
    mbedtls_mpi_free(&exp);
    if (ret != 0) {
        ESP_LOGE(TAG, "process B failed: -0x%04x", -ret);
    }
    return ret;
}

int srp_client_verify_m2(srp_client_t *c, const uint8_t *M2, size_t M2_len)
{
    if (!c->have_key || M2_len != 64) {
        return -1;
    }
    uint8_t Apad[SRP_N_BYTES], expect[64];
    if (mpi_to_padded(&c->A, Apad, SRP_N_BYTES) != 0) {
        return -1;
    }
    const uint8_t *p[] = { Apad, c->M1, c->K };
    const size_t l[] = { SRP_N_BYTES, sizeof(c->M1), sizeof(c->K) };
    sha512_parts(expect, 3, p, l);

    /* constant-time compare */
    uint8_t diff = 0;
    for (int i = 0; i < 64; i++) {
        diff |= expect[i] ^ M2[i];
    }
    return diff == 0 ? 0 : -1;
}

const uint8_t *srp_client_session_key(const srp_client_t *c)
{
    return c->have_key ? c->K : NULL;
}
