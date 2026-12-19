idf_component_register(SRCS "main.c"
    PRIV_REQUIRES app_audio app_bt_audio app_config app_cover app_display app_rhythm esp_iris
        esp_mosaico_app_recovery esp-mosaico-bsp esp_mosaico_gsp_bundle esp_mosaico_gsp_iris
        mbedtls nvs_flash log)
