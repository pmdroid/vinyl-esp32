#include "i2s_capture.h"
#include "freertos/FreeRTOS.h"
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "sdkconfig.h"

#include "telemetry.h"

static const char *TAG = "i2s_capture";
static i2s_chan_handle_t s_rx_handle = NULL;
static int s_discard_count = 0;
static bool s_running = false;

#define DISCARD_READS 3

esp_err_t i2s_capture_init(void)
{
    if (s_rx_handle) {
        return ESP_OK; /* already initialized — the stream loop re-enters on reconnect */
    }
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 8;
    chan_cfg.dma_frame_num = 511;
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, NULL, &s_rx_handle));

    /* The ESP32-C5 is the I2S MASTER: it drives MCLK, BCLK and WS, and the
     * WM8782 ADC runs in SLAVE mode (board jumpered M/S = slave) so the whole
     * pipeline stays locked to our 48 kHz — the board's native master mode is
     * crystal-driven at 96/192 kHz, which we don't want. MCLK (256fs =
     * 12.288 MHz) feeds the WM8782's system clock input.
     *
     * 32-bit slots, not 24: 3-byte-packed 24-bit RX is fiddly across targets.
     * In I2S/left-justified mode the WM8782 puts its 24 valid bits MSB-first
     * at the top of each slot; we keep the top 24 bits of every 32-bit word in
     * i2s_capture_read_packed().
     *
     * Pins are the ESP32-C5-DevKitC-1 GPIOs free of strapping/flash/UART/USB
     * use (see docs/WIRING-ESP32-C5-WM8782.md). dout is unused (capture only). */
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(48000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
                        I2S_DATA_BIT_WIDTH_32BIT,
                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_4,
            .bclk = GPIO_NUM_5,
            .ws = GPIO_NUM_23,
            .dout = I2S_GPIO_UNUSED,
            .din = GPIO_NUM_24,
            .invert_flags = {0},
        },
    };

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_rx_handle, &std_cfg));
    ESP_LOGI(TAG, "I2S: master 48000 32-bit slots stereo philips (WM8782 slave, 24-bit payload)");
    return ESP_OK;
}

esp_err_t i2s_capture_start(void)
{
    if (s_running) {
        return ESP_OK;
    }
    ESP_ERROR_CHECK(i2s_channel_enable(s_rx_handle));
    s_running = true;
    s_discard_count = 0;
    ESP_LOGI(TAG, "I2S capture started");
    return ESP_OK;
}

int i2s_capture_read_packed(uint8_t *buffer, int num_frames)
{
    /* Read 32-bit slots in chunks, keep the top 24 bits of each sample and
     * pack little-endian 3-byte, which is what the callers expect. */
    static int32_t chunk[256 * 2];
    int frames_done = 0;

    while (frames_done < num_frames) {
        int want = num_frames - frames_done;
        if (want > 256) {
            want = 256;
        }
        size_t bytes_read = 0;
        esp_err_t ret = i2s_channel_read(s_rx_handle, chunk,
                                         (size_t)want * 2 * sizeof(int32_t),
                                         &bytes_read, portMAX_DELAY);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "I2S read failed: %s", esp_err_to_name(ret));
            TELEMETRY_INC(i2s_read_errors);
            return -1;
        }

        int samples = bytes_read / sizeof(int32_t);
        uint8_t *dst = buffer + frames_done * 6;
        for (int i = 0; i < samples; i++) {
            int32_t raw = chunk[i];
            int32_t s24 = raw >> 8; /* 24-bit left-justified: valid bits 31:8 */
            dst[i * 3 + 0] = (uint8_t)(s24 & 0xFF);
            dst[i * 3 + 1] = (uint8_t)((s24 >> 8) & 0xFF);
            dst[i * 3 + 2] = (uint8_t)((s24 >> 16) & 0xFF);
        }
        frames_done += samples / 2;
        if (samples < want * 2) {
            break;
        }
    }

    if (s_discard_count < DISCARD_READS) {
        s_discard_count++;
        ESP_LOGI(TAG, "discard DMA %d/%d", s_discard_count, DISCARD_READS);
        return 0;
    }

    TELEMETRY_ADD(i2s_frames_captured, frames_done);
    return frames_done;
}
