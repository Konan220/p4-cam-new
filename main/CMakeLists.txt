idf_component_register(SRCS "main.c" "globals.c" "event_handler.c" "msg_handler.c" "debug_api.c" "cpu_stats.c" "temp_monitor.c" "stun_guard.c" "mcu_work.c"
                    INCLUDE_DIRS "."
                    REQUIRES mcu_link mcu_ota nvskv wifi syncTime mqttClient httpOta bles cjson esp_netif esp_timer webrtc_app esp_webrtc camera_capture cos_upload ws2812 espressif__media_lib_sal esp_driver_tsens espressif__esp_peer)

# 2026-10-27: 预编译 esp_peer 的 stun_parse_msg_buf() 不校验 magic cookie /
# 实际收包长度，收到 DTLS(16 FE FD) 会把 length 当 0xFEFD 导致越界 Load access fault。
# 链接期把库内调用重定向到 main/stun_guard.c 的 __wrap_stun_parse_msg_buf 做边界校验。
idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=stun_parse_msg_buf" APPEND)
