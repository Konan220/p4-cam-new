# camera_capture: 抓拍组件 (CH32 拍照请求 → 视频帧 → 硬件 JPEG 编码 /dev/video10)
# 经 esp_webrtc (v4l2_m2m) 帧钩子复用视频原始帧, 不另开采集路径、不影响推流;
# 默认消费端 photo_store: MQTT photo 事件上报 + 分片回传网页 + COS 直传（cos_upload; 不留存本地）
idf_component_register(
    SRCS "src/camera_capture.c" "src/photo_store.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_webrtc espressif__esp_video espressif__cjson esp_timer mqttClient bles mbedtls cos_upload
)
