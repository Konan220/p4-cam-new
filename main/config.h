/**
 * @file config.h
 * @brief 主配置头 — 包含所有组件、全局变量 extern、函数声明
 */
#include "bles.h"
#include "camera_capture.h"
#include "cos_upload.h"
#include "cJSON.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "httpOta.h"
#include "mcu_link.h"
#include "mcu_ota.h"
#include "mcu_work.h"
#include "mqttClient.h"
#include "night_mode.h"   /* 夜视开关 night 分支（带 code 回执）用 night_mode_set */
#include "nvskv.h"
#include "syncTime.h"
#include "wifi.h"
#include "webrtc_app.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define FIRMWARE_VERSION "1.0.5"            // 固件版本号
#define DEVICE_TYPE      BLE_NAME_SUFFIX    // 设备类型 = BLE_NAME_SUFFIX（当前 "V50_Pro"；MQTT info.device / BLE who.device）

/* 清扫中拒绝 OTA 的兜底窗口（秒）：老版本 CH32 不上报 run_status 时，
 * P4 转发 clean 后在这段时间内按「清扫中」处理（收到 run_status 上报即以 MCU 为准） */
#define MCU_WORK_FALLBACK_WINDOW_S 180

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

// ============ CPU 统计 (cpu_stats.c, 2026-10-20 修复文档) ============
/* 每 30s 打印任务 CPU 占比 (网络核 CPU0 / 媒体核 CPU1 划分验证) */
void cpu_stats_start(void);

// ============ 片内温度 (temp_monitor.c) ============
/* 每 30s 打印 P4 core 温度；C5 无温度 RPC，读不到 C5 片内温度 */
void temp_monitor_start(void);
/* 立即读一次 P4 片内温度；min/max 为开机以来统计（任一指针可为 NULL）。
 * 返回 false = 传感器未就绪且无历史读数 */
bool temp_monitor_read(float *celsius, float *min_celsius, float *max_celsius);

// ============ 消息路由 (msg_handler.c) ============
/* 注：MCU 串口通道（原 uart1_rx_callback/analysis_uart_data）已下沉到组件 mcu_link */
void mcu_raw_uplink_handler(const char *line);   /* mcu_link 上行监听：BLE 调试镜像 */
void analysis_ble_data(const char *data);
void analysis_mqtt_data(const char *data);

// ============ P4 自升级回调桥接 (msg_handler.c) ============
/* main 初始化时注册 httpOta 状态回调（不注册则自升级无法启动）；结果回 confirm(code, ok|no) */
void ota_p4_init(void);
/* 重启后回执：新固件启动 + MQTT 连上并发出 info 之后调用（event_handler.c）；
 * 比对实际运行版本与升级前落盘的目标版本，一致回 ok、不一致回 no(version_mismatch)。
 * 没有待确认记录（本次开机不是 OTA 重启）时立即返回。 */
void ota_p4_pending_reconcile(void);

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
void send_temp_to_debug(void);

// ============ MCU(CH32) 对接（组件 mcu_link = 链路层，mcu_ota = CH32 OTA 中继） ============
// 上行缓存 / time 下发 / confirm 对账 在 mcu_link；CH32 OTA 在 mcu_ota（详见各自 include/*.h）

// ============ 拍照（组件 camera_capture: capture 请求 → 抓帧 JPEG → 本地保存 + 事件上报） ============
bool mcu_uplink_consumer(const char *type, const char *json_line); /* mcu_link 上行业务消费（msg_handler.c） */

// ============ 事件回调 (event_handler.c) ============
void ble_event_handler(ble_event_t *event);
void mqtt_event_handler_cb(const mqtt_client_event_t *event);
void my_wifi_callback(my_wifi_event_t event, void *data);
void time_sync_callback(struct timeval *tv);
void factory_reset_and_restart(void);
