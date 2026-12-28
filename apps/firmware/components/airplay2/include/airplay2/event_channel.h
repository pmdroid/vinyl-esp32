#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "airplay2/channel_cipher.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* The receiver sends keepalive RTSP requests on its event port; without a
 * 200 for each it eventually stops playing. One task per speaker. */

typedef struct {
    int sock;
    channel_cipher_t cipher;
    TaskHandle_t task;
    volatile bool running;
    uint8_t pending[CHANNEL_BLOCK_MAX];
    size_t pending_len, pending_pos;
} event_channel_t;

int event_channel_start(event_channel_t *ec, const char *ip, int port,
                        const uint8_t *secret, size_t secret_len);
void event_channel_stop(event_channel_t *ec);

/* The receiver POSTs a MediaRemote "sendMediaRemoteCommand" with a 0..1
 * volume scalar on the event channel when the user changes the volume at the
 * HomePod (Home app, touch surface, Siri). Register a callback to apply it;
 * it fires from the event task, so the handler must not touch the RTSP
 * connection directly (marshal it to the session manager). */
typedef void (*event_volume_cb_t)(double scalar);
void event_channel_set_volume_cb(event_volume_cb_t cb);

/* Transport commands (play/pause/...) arrive as a modernMediaRemoteCommand
 * whose "value" string names the command. Fires from the event task with the
 * same threading caveat as the volume callback. */
typedef void (*event_command_cb_t)(const char *value);
void event_channel_set_command_cb(event_command_cb_t cb);
