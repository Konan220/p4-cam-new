idf_component_register(SRCS "main.c" "globals.c" "event_handler.c" "msg_handler.c" "debug_api.c"
                    INCLUDE_DIRS "."
                    REQUIRES nvskv wifi uart1 syncTime mqttClient httpOta bles cjson esp_netif esp_timer webrtc_app espressif__media_lib_sal)
