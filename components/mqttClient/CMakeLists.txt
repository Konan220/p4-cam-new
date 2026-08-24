idf_component_register(
    SRCS "mqttClient.c"
    INCLUDE_DIRS "include"
    REQUIRES mqtt nvs_flash nvskv bles
)
