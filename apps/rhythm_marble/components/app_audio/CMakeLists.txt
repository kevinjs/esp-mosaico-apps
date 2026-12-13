idf_component_register(SRCS "app_audio.c" "app_audio_fft.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp-mosaico-bsp esp_codec_dev esp_timer log)
