/**
 * @file webrtc_app.h
 * @brief WebRTC 摄像头启动接口 (main 侧调用)
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 启动 WebRTC 摄像头 (官方 esp_webrtc + esp_capture + MQTT 信令)
 * @param[in] room_id 房间号 (设备 ID), 用于拼 MQTT topic
 * @return 0 成功
 */
int webrtc_app_start(const char *room_id);

/**
 * @brief 停止并释放 WebRTC 摄像头
 */
void webrtc_app_stop(void);

/**
 * @brief 是否已连接对端
 */
bool webrtc_app_is_connected(void);

#ifdef __cplusplus
}
#endif
