#include "airplay2/alac_codec.h"

#include <string.h>

#include "esp_log.h"
#include "esp_alac_enc.h"
#include "esp_audio_types.h"

static const char *TAG = "alac";

static void *s_enc;
static int s_out_size;
static uint8_t s_cookie[ALAC_COOKIE_MAX];
static int s_cookie_len;

int alac_encoder_init(void)
{
    if (s_enc) {
        return 0;
    }
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
    esp_alac_enc_config_t cfg = ESP_ALAC_ENC_CONFIG_DEFAULT();
#pragma GCC diagnostic pop
    cfg.sample_rate = ESP_AUDIO_SAMPLE_RATE_48K;
    cfg.channel = ESP_AUDIO_DUAL;
    cfg.bits_per_sample = ESP_AUDIO_BIT24;
    cfg.frame_samples = 352;
    cfg.fast_mode = true; /* less CPU on the audio core; still lossless */

    if (esp_alac_enc_open(&cfg, sizeof(cfg), &s_enc) != ESP_AUDIO_ERR_OK ||
        !s_enc) {
        ESP_LOGE(TAG, "open failed");
        s_enc = NULL;
        return -1;
    }

    int in_size = 0;
    if (esp_alac_enc_get_frame_size(s_enc, &in_size, &s_out_size) !=
        ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "get_frame_size failed");
        esp_alac_enc_close(s_enc);
        s_enc = NULL;
        return -1;
    }
    if (s_out_size > ALAC_MAX_FRAME_BYTES) {
        ESP_LOGE(TAG, "out_size %d > cap %d", s_out_size, ALAC_MAX_FRAME_BYTES);
        esp_alac_enc_close(s_enc);
        s_enc = NULL;
        return -1;
    }

    /* The encoder's own ALACSpecificConfig — guarantees the SETUP cookie's
     * pb/mb/kb match what the encoder actually produces. */
    esp_audio_enc_info_t info;
    memset(&info, 0, sizeof(info));
    if (esp_alac_enc_get_info(s_enc, &info) == ESP_AUDIO_ERR_OK &&
        info.codec_spec_info && info.spec_info_len > 0 &&
        info.spec_info_len <= ALAC_COOKIE_MAX) {
        memcpy(s_cookie, info.codec_spec_info, info.spec_info_len);
        s_cookie_len = info.spec_info_len;
    } else {
        ESP_LOGE(TAG, "no codec_spec_info (len=%u)",
                 (unsigned)info.spec_info_len);
        esp_alac_enc_close(s_enc);
        s_enc = NULL;
        return -1;
    }

    ESP_LOGI(TAG, "encoder ready: in %d out %d cookie %d", in_size,
             s_out_size, s_cookie_len);
    return 0;
}

int alac_encode_frame(const uint8_t *pcm, int pcm_bytes, uint8_t *out)
{
    if (!s_enc) {
        return -1;
    }
    esp_audio_enc_in_frame_t in = {
        .buffer = (uint8_t *)pcm,
        .len = (uint32_t)pcm_bytes,
    };
    esp_audio_enc_out_frame_t outf;
    memset(&outf, 0, sizeof(outf));
    outf.buffer = out;
    outf.len = (uint32_t)s_out_size;
    if (esp_alac_enc_process(s_enc, &in, &outf) != ESP_AUDIO_ERR_OK) {
        return -1;
    }
    return (int)outf.encoded_bytes;
}

int alac_magic_cookie(uint8_t *out, int cap)
{
    if (!s_enc && alac_encoder_init() != 0) {
        return -1;
    }
    /* AirPlay SETUP "asc" wants the bare 24-byte ALACSpecificConfig.
     * esp_audio_codec returns the MP4 atom-wrapped magic cookie
     * (frma+alac atoms, 48 bytes); the config is its trailing 24 bytes. */
    const int CONFIG = 24;
    if (s_cookie_len < CONFIG || cap < CONFIG) {
        return -1;
    }
    memcpy(out, s_cookie + (s_cookie_len - CONFIG), CONFIG);
    return CONFIG;
}

