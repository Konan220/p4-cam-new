idf_component_register(
    SRCS "bles.c"
    INCLUDE_DIRS "include"
    REQUIRES nvs_flash bt nvskv espressif__esp_hosted
)
