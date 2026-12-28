#include "airplay2/pairing.h"

#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "airplay2/srp.h"
#include "airplay2/tlv8.h"

static const char *TAG = "pairing";

#define HOMEPOD_PIN "3939"

#define METHOD_PAIR_SETUP 0x00
#define STATE_M1 0x01
#define STATE_M2 0x02
#define STATE_M3 0x03
#define STATE_M4 0x04
#define FLAG_TRANSIENT 0x10

/* X-Apple-HKP: 4 marks transient pair-setup. */
#define HKP_HEADER "X-Apple-HKP: 4\r\n"

static const char *err_name(uint8_t code)
{
    switch (code) {
    case 0x02: return "authentication (wrong PIN or SRP mismatch)";
    case 0x03: return "backoff (too many attempts, wait and retry)";
    case 0x06: return "unavailable";
    case 0x07: return "invalid request";
    default:   return "unknown";
    }
}

static int check_tlv_error(const uint8_t *body, size_t len, const char *msg)
{
    uint8_t scratch[4];
    const uint8_t *err;
    int n = tlv8_find(body, len, TLV_ERROR, scratch, sizeof(scratch), &err);
    if (n > 0) {
        ESP_LOGE(TAG, "%s error: code=%d %s", msg, err[0], err_name(err[0]));
        return -1;
    }
    return 0;
}

int pairing_transient_pair_setup(rtsp_conn_t *c, const char *host, int port,
                                 uint8_t secret[PAIRING_SECRET_BYTES])
{
    int ret = -1;
    srp_client_t *srp = NULL;
    rtsp_response_t resp = { 0 };
    uint8_t *m3 = NULL;
    /* B (384) merged from TLV fragments */
    uint8_t *scratch = malloc(SRP_N_BYTES + 16);
    uint8_t *A = malloc(SRP_N_BYTES);
    if (!scratch || !A) {
        goto out;
    }

    /* M1: method=pair-setup, state=1, flags=transient */
    uint8_t m1[16];
    int m1_len = 0;
    const uint8_t method = METHOD_PAIR_SETUP, st1 = STATE_M1,
                  flags = FLAG_TRANSIENT;
    m1_len = tlv8_add(m1, m1_len, sizeof(m1), TLV_METHOD, &method, 1);
    m1_len = tlv8_add(m1, m1_len, sizeof(m1), TLV_STATE, &st1, 1);
    m1_len = tlv8_add(m1, m1_len, sizeof(m1), TLV_FLAGS, &flags, 1);

    ESP_LOGI(TAG, "pair-setup M1 (transient SRP, PIN %s)", HOMEPOD_PIN);
    if (rtsp_post_http(c, host, port, "/pair-setup", HKP_HEADER,
                       m1, m1_len, &resp) != 0 ||
        resp.status_code != 200 || !resp.body) {
        ESP_LOGE(TAG, "M1 POST failed (status %d)", resp.status_code);
        goto out;
    }
    if (check_tlv_error(resp.body, resp.body_len, "M2") != 0) {
        goto out;
    }

    const uint8_t *salt, *B;
    int salt_len = tlv8_find(resp.body, resp.body_len, TLV_SALT,
                             scratch, 16, &salt);
    /* B can be fragmented; merge into scratch+16 territory: reuse scratch
     * after salt is copied out */
    uint8_t salt_copy[16];
    if (salt_len <= 0 || salt_len > (int)sizeof(salt_copy)) {
        ESP_LOGE(TAG, "M2 missing salt");
        goto out;
    }
    memcpy(salt_copy, salt, salt_len);
    int B_len = tlv8_find(resp.body, resp.body_len, TLV_PUBLIC_KEY,
                          scratch, SRP_N_BYTES + 16, &B);
    if (B_len <= 0) {
        ESP_LOGE(TAG, "M2 missing public key");
        goto out;
    }

    /* SRP: A = g^a, then K + M1 proof from salt/B. The two 3072-bit modexps
     * run on the RSA accelerator; still the slowest part of session setup. */
    srp = srp_client_new("Pair-Setup", HOMEPOD_PIN);
    if (!srp || srp_client_generate_a(srp, A) != 0) {
        ESP_LOGE(TAG, "SRP A generation failed");
        goto out;
    }
    uint8_t proof[SRP_PROOF_BYTES];
    if (srp_client_process_b(srp, salt_copy, salt_len, B, B_len, proof) != 0) {
        ESP_LOGE(TAG, "SRP process B failed");
        goto out;
    }
    rtsp_response_free(&resp);

    /* M3: state=3, A (padded 384, fragmented), M1 proof */
    size_t m3_cap = 8 + SRP_N_BYTES + 8 + SRP_PROOF_BYTES + 8;
    m3 = malloc(m3_cap);
    if (!m3) {
        goto out;
    }
    int m3_len = 0;
    const uint8_t st3 = STATE_M3;
    m3_len = tlv8_add(m3, m3_len, m3_cap, TLV_STATE, &st3, 1);
    m3_len = tlv8_add(m3, m3_len, m3_cap, TLV_PUBLIC_KEY, A, SRP_N_BYTES);
    m3_len = tlv8_add(m3, m3_len, m3_cap, TLV_PROOF, proof, SRP_PROOF_BYTES);
    if (m3_len < 0) {
        goto out;
    }

    ESP_LOGI(TAG, "pair-setup M3 (A + proof)");
    if (rtsp_post_http(c, host, port, "/pair-setup", HKP_HEADER,
                       m3, (size_t)m3_len, &resp) != 0 ||
        resp.status_code != 200 || !resp.body) {
        ESP_LOGE(TAG, "M3 POST failed (status %d)", resp.status_code);
        goto out;
    }
    if (check_tlv_error(resp.body, resp.body_len, "M4") != 0) {
        goto out;
    }

    const uint8_t *state, *m2_proof;
    if (tlv8_find(resp.body, resp.body_len, TLV_STATE, scratch, 4,
                  &state) != 1 || state[0] != STATE_M4) {
        ESP_LOGE(TAG, "M4 unexpected state");
        goto out;
    }
    int m2_len = tlv8_find(resp.body, resp.body_len, TLV_PROOF,
                           scratch, SRP_PROOF_BYTES + 16, &m2_proof);
    if (m2_len <= 0 ||
        srp_client_verify_m2(srp, m2_proof, (size_t)m2_len) != 0) {
        ESP_LOGE(TAG, "M4 server proof verification failed");
        goto out;
    }

    /* Transient pairing ends here: K is the shared secret. */
    memcpy(secret, srp_client_session_key(srp), PAIRING_SECRET_BYTES);
    ESP_LOGI(TAG, "transient pair-setup complete");
    ret = 0;

out:
    rtsp_response_free(&resp);
    srp_client_free(srp);
    free(m3);
    free(A);
    free(scratch);
    return ret;
}
