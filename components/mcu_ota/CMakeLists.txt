idf_component_register(
    SRCS "mcu_ota.c"
    INCLUDE_DIRS "include"
    REQUIRES mcu_link esp_http_client esp_timer mbedtls
)
