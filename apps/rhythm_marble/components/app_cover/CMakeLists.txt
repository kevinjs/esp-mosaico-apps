idf_component_register(SRCS "app_cover.c"
    INCLUDE_DIRS "include"
    REQUIRES app_config
    PRIV_REQUIRES app_audio esp_http_client esp_wifi esp_netif esp_event espressif__esp_new_jpeg lwip mbedtls freertos heap esp_timer)
