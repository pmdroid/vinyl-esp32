#pragma once

#include <stdint.h>
#include <stdbool.h>

/* Minimal IEEE 802.1AS-over-UDP client matching what HomePods expect from
 * an AirPlay 2 sender: we announce briefly, answer signaling, send delay
 * requests, and slave our clock to the pair's grandmaster via Sync/FollowUp
 * origin timestamps. */

typedef struct {
    uint64_t timeline_id; /* grandmaster clock identity */
    uint64_t seconds;
    uint64_t fraction;    /* 2^64 fractions of a second */
} ptp_anchor_t;

/* Starts the PTP task (binds UDP 319/320). peer_ip: the HomePod the clock
 * follows (any member of the pair works; announces carry the GM identity). */
int ptp_start(const char *peer_ip);
void ptp_stop(void);

bool ptp_ready(void);
bool ptp_wait_ready(int timeout_ms);

/* Network time (= local + smoothed offset) lead_ms in the future. */
bool ptp_anchor_after(int lead_ms, ptp_anchor_t *out);
