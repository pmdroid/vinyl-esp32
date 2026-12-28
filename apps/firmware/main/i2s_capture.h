#pragma once
#include "esp_err.h"
#include <stdint.h>

esp_err_t i2s_capture_init(void);
esp_err_t i2s_capture_start(void);
int i2s_capture_read_packed(uint8_t *buffer, int num_frames);
