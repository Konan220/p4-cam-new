
# Core esp_webrtc component sources only (官方信令 impl 已裁剪, 本项目用 MQTT 信令 mqtt_signal)
#
# ⚠️ 视频编码路径二选一 (CONFIG_ESP_WEBRTC_VIDEO_ENC_DIRECT):
#    v4l2_m2m.c   : /dev/video0 -> /dev/video11 (V4L2 M2M) -> H.264
#    h264_direct.c: /dev/video0 -> esp_h264_enc_process() -> H.264
#    两者定义**完全相同**的一组 v4l2_m2m_* 符号。若同时进静态库, 链接器按成员
#    提取顺序取第一个满足者 —— "能跑但不可控", 所以这里按配置显式二选一。

set(component_srcs
    "src/esp_webrtc.c"
    "src/esp_peer_signaling.c"
    "src/esp_webrtc_version.c"
    "src/udp_hook.c"
    "src/video_fps.c"
)

if(CONFIG_ESP_WEBRTC_VIDEO_ENC_DIRECT)
    list(APPEND component_srcs "src/h264_direct.c")
else()
    list(APPEND component_srcs "src/v4l2_m2m.c")
endif()

idf_component_register(
    SRCS ${component_srcs}
    INCLUDE_DIRS ./include
    REQUIRES esp_http_client esp_websocket_client esp_netif webrtc_utils espressif__cjson esp_timer
             espressif__esp_capture espressif__esp_video espressif__esp_h264
             espressif__media_lib_sal espressif__esp_peer rtc_peer bles
)
