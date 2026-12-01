#pragma once

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/err.h"
#include "lwip/sys.h"
#include "nvs_flash.h"
#include "nvskv.h"
#include "syncTime.h"
#include <stdbool.h>
#include <stdio.h>

// 你的 Wi-Fi 凭证
#define EXAMPLE_ESP_MAXIMUM_RETRY 5         // 最大重连次数
#define WIFI_NAME                 "DDY"    // 设备主机名的前缀（对齐 BLE 设备名前缀）

// 事件组位定义
#define WIFI_CONNECTED_BIT    BIT0
#define WIFI_FAIL_BIT         BIT1
#define WIFI_DISCONNECTED_BIT BIT2   /* STA_DISCONNECTED 已到达（配网中断旧连接后等它） */

typedef enum {
    WIFI_EVENT_CONNECTING,
    WIFI_EVENT_CONNECTED,
    WIFI_EVENT_DISCONNECTED,
    WIFI_EVENT_GOT_IP,
    WIFI_EVENT_FAILED
} my_wifi_event_t;

// 回调函数类型定义
typedef void (*wifi_callback_t)(my_wifi_event_t event, void *data);
void init_wifi(wifi_callback_t callback);
void deinit_wifi(void);

/**
 * @brief 停止 WiFi 自动重连（BLE 配网时调用）
 * 收到 BLE who（App 开始配网）后置位：WiFi 断开后不再自动重连旧账号密码，
 * 避免一直重连旧 WiFi 干扰配网流程。init_wifi 重新配网后自动复位。
 */
void wifi_stop_auto_reconnect(void);

/**
 * @brief 是否已获得 IPv4 地址
 * 仅 `esp_wifi_sta_get_ap_info()` 只能判断"已关联"；关联成功但 DHCP 失败时
 * 它仍返回 ESP_OK，因此监控/重连逻辑必须额外判断本函数。
 */
bool wifi_has_ip(void);

/* STA MAC (走 ESP-Hosted 向 C5 查询; 供 MQTT info.mac 上报)。
 * 失败返回 false, mac 内容未定义。 */
bool wifi_get_sta_mac(uint8_t mac[6]);

/* ==================== WiFi 扫描（配网用，结果由 BLE 回传 App） ==================== */

/** 扫描结果回调：json 形如 {"type":"wifi_list","list":[{"ssid","rssi","bssid","auth"},...]} */
typedef void (*wifi_scan_result_callback_t)(const char *json);

/**
 * @brief 主动扫描周围 AP（配网时由 App 经 BLE 触发）
 * @param cb 扫描完成回调（异步，SCAN_DONE 后触发）
 * @return ESP_OK 扫描已启动；其他失败
 */
esp_err_t wifi_scan_aps(wifi_scan_result_callback_t cb);