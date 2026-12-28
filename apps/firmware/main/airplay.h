#pragma once

#include <stdint.h>
#include <stdbool.h>

#include "airplay2/rtsp.h"
#include "airplay2/event_channel.h"
#include "airplay2/stream.h"
#include "airplay2/ptp.h"

/* One AirPlay 2 buffered-PCM session to one HomePod. For a stereo pair, run
 * two of these with the same group UUID, seq0/ts0 and PTP anchor. */

typedef struct {
    /* filled by config */
    char ip[16];
    char device_id[24]; /* receiver deviceID from AirPlay TXT record */
    int port;

    /* session state */
    rtsp_conn_t conn;
    uint8_t secret[64];
    uint32_t session_num;
    char rtsp_url[40];
    int event_port;
    int64_t stream_id;
    int data_port;
    int local_control_sock;
    event_channel_t events;
    stream_sender_t sender;
    bool connected;
} airplay_session_t;

/* TCP connect + transient pair-setup + channel cipher + GET /info. */
int airplay_connect(airplay_session_t *sess);

/* Base SETUP (PTP timing) + event channel + stream SETUP (type 103,
 * PCM 24/48) + SETPEERS + volume. start_ptp: start the shared PTP clock
 * against this speaker right after the base SETUP (first speaker only). */
int airplay_setup(airplay_session_t *sess, const char *group_uuid,
                  float volume_db, bool start_ptp);

/* RECORD + FLUSHBUFFERED + SETRATEANCHORTIME with the shared anchor, then
 * starts the audio sender task. */
int airplay_start_playback(airplay_session_t *sess, uint32_t seq0,
                           uint32_t ts0, const ptp_anchor_t *anchor);

int airplay_feedback(airplay_session_t *sess);
int airplay_set_volume(airplay_session_t *sess, float volume_db);

void airplay_teardown(airplay_session_t *sess);
