idf_component_register(
    SRCS "syncTime.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer lwip nvskv
)
