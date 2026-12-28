idf_component_register(
    SRCS
        "app_main.c"
        "wifi.c"
        "i2s_capture.c"
        "sysstats.c"
        "airplay.c"
        "webapi.c"
        "capture_tap.c"
        "control.c"
        "ota.c"
        "telemetry.c"
        "telemetry_upload.c"
        "chromecast.c"
        "pcm24_stream.c"
    INCLUDE_DIRS "."
    REQUIRES driver esp_wifi esp_netif nvs_flash mbedtls esp_timer esp_driver_i2s airplay2 esp_http_client
    PRIV_REQUIRES esp_event esp_audio_codec esp_http_server mdns espressif__cjson esp_partition app_update
)

# The firmware encodes via Espressif's esp_audio_codec component (see idf_component.yml).
