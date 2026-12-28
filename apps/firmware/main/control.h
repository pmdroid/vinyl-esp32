#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Control interface between the HTTP/mDNS layer (webapi.c) and the session
 * manager (app_main.c). A "target" is one selected speaker (AirPlay receiver
 * or Chromecast device); the bridge streams to one or two targets. */

#define CONTROL_MAX_TARGETS 2

typedef enum {
    SPEAKER_TYPE_AIRPLAY = 0,
    SPEAKER_TYPE_CHROMECAST = 1,
} speaker_type_t;

typedef struct {
    char name[64];      /* friendly mDNS instance name */
    char ip[16];        /* dotted IPv4 */
    char device_id[24]; /* deviceID (AirPlay TXT) or Chromecast UUID */
    int port;           /* RTSP port (7000) or Cast port (8009) */
    int type;           /* speaker_type_t */
    char cast_type[16]; /* Chromecast: "audio", "video", "speaker", "display" */
    int cast_port;      /* Chromecast Cast protocol port (usually 8009) */
} speaker_t;

/* NVS persistence blob for one atomic save/load of the target list. */
typedef struct {
    int count;
    speaker_t list[CONTROL_MAX_TARGETS];
} targets_blob_t;

/* Events the control module fires so the session manager can react. */
typedef enum {
    CONTROL_EVENT_PLAY,       /* request: start sessions */
    CONTROL_EVENT_STOP,       /* request: stop sessions */
    CONTROL_EVENT_CONFIGURE,  /* targets or volume changed */
} control_event_t;

typedef void (*control_event_handler_t)(control_event_t evt, void *ctx);

/* Register a callback invoked on control events. Called from app_main init. */
void control_set_event_handler(control_event_handler_t cb, void *ctx);

/* Initialize internal state, NVS handles, mutex. Load persisted values. */
void control_init(void);

/* Snapshot the currently selected targets. Returns the count (0..2). */
int control_get_targets(speaker_t out[CONTROL_MAX_TARGETS]);

/* Replace the selected targets (1 or 2), persist to NVS. Fires
 * CONTROL_EVENT_CONFIGURE so the session manager can react. */
int control_set_targets(const speaker_t *list, int count);

/* Force a session open / closed regardless of the line-in signal gate. */
void control_request_play(void);
void control_request_stop(void);

/* Current playback volume (dB attenuation, 0 = full). */
float control_get_volume_db(void);
void control_set_volume_db(float db);

/* True when the session manager has active streams. */
bool control_is_streaming(void);

/* Persist volume to NVS (called at end of playback, not per slider tick). */
void control_persist_volume(void);
