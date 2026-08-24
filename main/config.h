/**
 * @file config.h
 * @brief 主配置头 — 包含所有组件、全局变量 extern、函数声明
 */
#include "bles.h"
#include "cJSON.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "httpOta.h"
#include "mqttClient.h"
#include "nvskv.h"
#include "syncTime.h"
#include "uart1.h"
#include "wifi.h"
#include "webrtc_app.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define FIRMWARE_VERSION "1.0.0"            // 固件版本号
#define DEVICE_TYPE      BLE_NAME_SUFFIX    // 设备类型 = "Video"

// ============ 全局标志 (globals.c) ============
extern bool time_synced;
extern bool time_synced_Status;
extern bool ota_in_progress;
extern bool ble_is_connected;
extern bool app_services_started; // MQTT/WebRTC 服务是否已启动（GOT_IP 幂等保护）
extern TaskHandle_t wifi_status_query_task_handle;

// ============ 系统任务 (globals.c) ============
void wifi_status_query_task(void *param);
void wifi_reconnect_task(void);

// ============ 消息路由 (msg_handler.c) ============
void uart1_rx_callback(const uint8_t *data, size_t length);
void analysis_uart_data(const char *data);
void analysis_ble_data(const char *data);
void analysis_mqtt_data(const char *data);

// ============ BLE 双向确认 (ACK, msg_handler.c) ============
/* 发送带 seq 的可确认消息（无 ack 自动重发最多 3 次） */
void ble_send_ackable_message(const char *json_no_seq);
/* 启动 BLE ACK 重发检查任务（main.c 调用一次） */
void ble_ack_task_create(void);

// ============ DEBUG API (debug_api.c) ============
void send_time_to_debug(void);
void send_wifi_to_debug(void);
void send_heap_to_debug(void);
void send_uptime_to_debug(void);
void send_reset_to_debug(void);
void send_sysinfo_to_debug(void);
void send_tasks_to_debug(void);

// ============ 事件回调 (event_handler.c) ============
void ble_event_handler(ble_event_t *event);
void mqtt_event_handler_cb(const mqtt_client_event_t *event);
void my_wifi_callback(my_wifi_event_t event, void *data);
void time_sync_callback(struct timeval *tv);
void factory_reset_and_restart(void);
