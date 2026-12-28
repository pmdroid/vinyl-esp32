#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "airplay2/channel_cipher.h"

/* RTSP/HTTP client on one TCP connection to the receiver, optionally
 * switched to the AirPlay 2 channel cipher after pairing (everything on the
 * connection is encrypted from that point, both directions). */

#define RTSP_MAX_HEADERS 16

typedef struct {
    int status_code;
    /* malloc'd body (caller frees via rtsp_response_free) */
    uint8_t *body;
    size_t body_len;
    char session[64];
} rtsp_response_t;

typedef struct {
    int sock;
    bool encrypted;
    channel_cipher_t cipher;
    uint32_t cseq;
    char session[64];
    char dacp_id[20];
    char active_remote[16];
    char local_ip[16];
    /* decrypted-but-unread plaintext from the last cipher block */
    uint8_t pending[CHANNEL_BLOCK_MAX];
    size_t pending_len, pending_pos;
} rtsp_conn_t;

int rtsp_connect(rtsp_conn_t *c, const char *ip, int port);
void rtsp_close(rtsp_conn_t *c);

/* Switches the connection to the channel cipher (call once, after
 * transient pair-setup succeeded on this same connection). */
int rtsp_enable_encryption(rtsp_conn_t *c, const uint8_t *secret,
                           size_t secret_len);

/* Plaintext-side HTTP/1.1 POST used by /pair-setup (before encryption). */
int rtsp_post_http(rtsp_conn_t *c, const char *host, int port,
                   const char *path, const char *extra_header,
                   const uint8_t *body, size_t body_len,
                   rtsp_response_t *resp);

/* RTSP request; content_type/body may be NULL. extra_header is one
 * preformatted "Key: value\r\n" line or NULL. */
int rtsp_request(rtsp_conn_t *c, const char *method, const char *url,
                 const char *content_type, const char *extra_header,
                 const uint8_t *body, size_t body_len,
                 rtsp_response_t *resp);

void rtsp_response_free(rtsp_response_t *resp);
