idf_component_register(
    SRCS "wifi.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_netif esp_wifi nvs_flash syncTime nvskv esp_timer espressif__esp_hosted espressif__cjson
)
