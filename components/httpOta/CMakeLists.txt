idf_component_register(
    SRCS "httpOta.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_client esp_https_ota nvs_flash app_update mbedtls esp_timer
)
