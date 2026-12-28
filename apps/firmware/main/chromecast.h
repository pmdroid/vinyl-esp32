#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Chromecast Cast v2 protocol session.
 *
 * Connects to a Google Cast device over TLS (port 8009), launches the Default
 * Media Receiver, and loads a live audio stream URL served by this bridge.
 *
 * Protocol: protobuf-encoded CastMessage over a 4-byte-length-prefixed TCP/TLS
 * channel. Uses three namespaces:
 *   urn:x-cast:com.google.cast.tp.connection  (CONNECT, PING, PONG)
 *   urn:x-cast:com.google.cast.receiver        (GET_STATUS, LAUNCH)
 *   urn:x-cast:com.google.cast.media           (LOAD, STOP, SET_VOLUME)
 */

typedef struct {
    char ip[16];
    int port;             /* Cast protocol port (8009) */

    /* TLS state (opaque, managed by chromecast.c) */
    void *tls_ctx;

    char source_id[16];   /* "sender-<n>" */
    char dest_id[16];     /* "receiver-0" */
    char session_id[48];  /* receiver session id from GET_STATUS */
    char transport_id[48];
    int media_session_id;
    int request_id;
    bool connected;
    bool app_launched;
} chromecast_session_t;

/* Open TLS connection, send CONNECT. source_id is auto-generated. */
int chromecast_connect(chromecast_session_t *sess);

/* GET_STATUS + LAUNCH Default Media Receiver (appId "CC1AD845"). */
int chromecast_setup(chromecast_session_t *sess);

/* LOAD live audio stream from our HTTP server. [stream_url] is a full URL
 * like "http://192.0.2.10:8088/stream". */
int chromecast_start_playback(chromecast_session_t *sess,
                              const char *stream_url);

/* PING keepalive. Returns 0 on success, -1 on failure. */
int chromecast_feedback(chromecast_session_t *sess);

/* SET_VOLUME with scalar 0.0..1.0. */
int chromecast_set_volume(chromecast_session_t *sess, float scalar);

/* STOP media + close TLS connection. */
void chromecast_teardown(chromecast_session_t *sess);

/* Returns a static human-readable string describing the last error from
 * any chromecast_* call. NULL if no error has occurred since boot. */
const char *chromecast_last_error(void);
