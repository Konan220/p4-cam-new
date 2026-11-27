/**
 * @file mqtt_signal.h
 * @brief MQTT 信令实现 (esp_peer_signaling_impl_t)
 */
#pragma once

#include "esp_peer_signaling.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief MQTT 信令额外配置
 */
typedef struct {
    char room_id[64];   /*!< 房间号 */
} mqtt_signal_cfg_t;

/**
 * @brief 获取 MQTT 信令实现
 */
const esp_peer_signaling_impl_t *mqtt_signaling_get_impl(void);

/**
 * @brief MQTT 已连接 (由 main 的 mqtt_client 事件回调触发)
 * 内部: 订阅 device/{room}/cmd + 上报 ICE 信息 + 信令已连接
 */
void mqtt_signal_on_connected(void);

/**
 * @brief 收到发往 device/{room}/cmd 的信令消息 (由 main 的 mqtt_client 事件回调按 type 路由)
 * @param topic 原始主题 (如 device/DDY_xxx/cmd)
 * @param data 消息内容 (NULL 结尾 JSON)
 */
void mqtt_signal_on_data(const char *topic, const char *data);

/**
 * @brief 本次 join 是否声明中继模式 (浏览器 iceTransportPolicy=relay)
 * relay=true: 设备只用 STUN(srflx), 由浏览器侧 TURN 中继;
 * relay=false: P2P 模式, 设备 STUN+TURN 双保险。
 */
bool mqtt_signal_relay_only(void);

#ifdef __cplusplus
}
#endif
