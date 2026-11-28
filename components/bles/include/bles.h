#ifndef BLES_H
#define BLES_H

#include "esp_hosted_misc.h"
#include "esp_bt_defs.h"
#include "esp_bt_main.h"
#include "esp_gap_ble_api.h"
#include "esp_gatt_common_api.h"
#include "esp_gatts_api.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "nvs_flash.h"
#include "nvskv.h"
#include <stdbool.h>
#include <stdint.h>

#define BLE_NAME        "DDY" // deviceid 前缀 + MAC，如 DDY_20FEF14FC8FD（与 App 扫描前缀对齐）
#define BLE_NAME_SUFFIX "V50_Pro"  // BLE 广播名后缀，最终设备名 = DDY_V50_Pro

#ifdef __cplusplus
extern "C" {
#endif

// BLE 事件类型
typedef enum {
    BLE_EVENT_CONNECTED,     // 设备连接
    BLE_EVENT_DISCONNECTED,  // 设备断开
    BLE_EVENT_DATA_RECEIVED, // 数据接收
    BLE_EVENT_NOTIFY_ENABLED // 通知启用
} ble_event_type_t;

// BLE 事件结构
typedef struct {
    ble_event_type_t type; // 事件类型
    union {
        struct {
            const uint8_t *data; // 接收到的数据
            uint16_t length;     // 数据长度
        } data_received;         // 数据接收事件数据
    };
} ble_event_t;

// BLE 事件回调函数类型
typedef void (*ble_event_callback_t)(ble_event_t *event);

/**
 * @brief 获取设备名称（每次生成，不存 NVS）
 * @return 设备名称字符串指针，如 Device_Video
 */
const char *ble_get_device_name(void);

/**
 * @brief 获取设备 ID（每次开机从 MAC 自动生成，不存 NVS）
 * @return 设备 ID 字符串指针，如 Device_20FEF14FC8FD（MQTT 凭证用）
 */
const char *ble_get_device_id(void);

/**
 * @brief 初始化 BLE
 * @param callback BLE 事件回调函数
 */
void ble_init(ble_event_callback_t callback);

/**
 * @brief 开始 BLE 广播
 */
void ble_start_advertising(void);

/**
 * @brief 停止 BLE 广播
 */
void ble_stop_advertising(void);

/**
 * @brief 发送通知
 * @param data 要发送的数据
 * @param length 数据长度
 */
void ble_send_data(const uint8_t *data, uint16_t length);

/**
 * @brief 反初始化 BLE
 */
void ble_deinit(void);

/**
 * @brief 视频播放门控: 播放时停止广播 (C5 的 BLE/WiFi 共用 2.4G 射频),
 *        停播后恢复。已建立的 BLE 连接不受影响 (不会断开)。
 * @param suppress true=停止广播, false=恢复广播
 */
void ble_adv_suppress(bool suppress);

/**
 * @brief 当前是否因播放而被抑制广播
 */
bool ble_adv_is_suppressed(void);

#ifdef __cplusplus
}
#endif

#endif // BLES_H