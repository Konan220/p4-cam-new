
# Core esp_webrtc component sources only (官方信令 impl 已裁剪, 本项目用 MQTT 信令 mqtt_signal)
set(component_srcdirs "src")

idf_component_register(
    SRC_DIRS ${component_srcdirs}
    INCLUDE_DIRS ./include
    REQUIRES esp_http_client esp_websocket_client esp_netif webrtc_utils espressif__cjson esp_timer
             espressif__esp_capture espressif__esp_video espressif__media_lib_sal espressif__esp_peer
)
