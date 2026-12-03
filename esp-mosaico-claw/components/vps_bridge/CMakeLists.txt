idf_component_register(
    SRCS "vps_bridge.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_config
        espressif__esp_websocket_client
        esp_http_client
        esp_timer
        esp_wifi
        espressif__cjson
        mbedtls
)
