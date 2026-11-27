idf_component_register(
    SRCS "mcu_link.c"
    INCLUDE_DIRS "include"
    REQUIRES uart1 mqttClient bles syncTime cjson esp_timer
)
