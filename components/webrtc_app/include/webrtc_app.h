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

/**
 * @brief offer relay 兜底 (2026-10-09 S3 引入, 本次对齐) — esp_peer gather 竞态缓解
 *
 * 时序竞态下 TURN 分配成功但 SDP 未包含 relay 候选 → 跨网(蜂窝)对端
 * 拿不到设备中继地址。mqtt_signal 在发送 offer 前调用:
 *   - 缺 relay 且可重试 → 返回 true (吞掉本次 offer, 内部异步重建再 gather)
 *   - 重试耗尽/无法重建 → 返回 false (强发保底, 最坏退化为原行为)
 */
bool webrtc_app_offer_wants_renegotiate(void);

/**
 * @brief offer 已带 relay 候选发出 → 清零重试计数
 */
void webrtc_app_offer_relay_ok(void);

#ifdef __cplusplus
}
#endif
