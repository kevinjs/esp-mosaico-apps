idf_component_register(SRCS "app_bt_audio.c" "app_bt_media.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES app_audio bt log esp_timer)
