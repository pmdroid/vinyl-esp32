#pragma once

#include <stdint.h>
#include <stddef.h>

#include "airplay2/rtsp.h"

#define PAIRING_SECRET_BYTES 64 /* SRP session key K */

/* Transient pair-setup (HomePod, fixed PIN 3939): SRP M1..M4 over plaintext
 * HTTP POSTs on the RTSP connection. On success writes the 64-byte shared
 * secret (the SRP session key); the first 32 bytes double as the audio shk. */
int pairing_transient_pair_setup(rtsp_conn_t *c, const char *host, int port,
                                 uint8_t secret[PAIRING_SECRET_BYTES]);
