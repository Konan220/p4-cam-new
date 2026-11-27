# webrtc_app: WebRTC 摄像头应用层 (官方 esp_webrtc + esp_capture 管道)
# - media_sys:  官方 esp_capture 视频管道 (esp_video_init + v4l2 src + H264)
# - mqtt_signal: esp_peer MQTT 信令实现
# - webrtc_app: esp_webrtc API 启动层
idf_component_register(
    SRCS "src/media_sys.c" "src/mqtt_signal.c" "src/webrtc_app.c" "src/night_mode.c" "src/audio_board.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_webrtc av_render
             espressif__esp_capture espressif__esp_video espressif__esp_cam_sensor
             esp_driver_i2c esp_driver_gpio esp_driver_i2s esp_lcd
             espressif__esp_video_codec espressif__esp_h264
             espressif__media_lib_sal espressif__esp_peer esp_timer mqtt
             nvs_flash espressif__cjson espressif__esp_codec_dev
             mqttClient nvskv ws2812 bles rtc_peer
)
