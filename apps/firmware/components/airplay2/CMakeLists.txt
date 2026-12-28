idf_component_register(
    SRCS
        "src/tlv8.c"
        "src/bplist.c"
        "src/hap_crypto.c"
        "src/srp.c"
        "src/channel_cipher.c"
        "src/rtsp.c"
        "src/event_channel.c"
        "src/ptp.c"
        "src/stream.c"
        "src/alac_codec.cpp"
        "src/pairing.c"
    INCLUDE_DIRS "include"
    REQUIRES mbedtls freertos esp_wifi esp_timer heap log lwip
    PRIV_REQUIRES esp_audio_codec
)
