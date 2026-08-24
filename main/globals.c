/**
 * @file globals.c
 * @brief 全局变量定义 + 系统维护任务
 */
#include "config.h"

// 全局状态标志
bool time_synced = false;
bool time_synced_Status = false;
bool ota_in_progress = false;
bool ble_is_connected = false;
bool app_services_started = false; // MQTT/WebRTC 服务已启动（GOT_IP 幂等保护）

TaskHandle_t wifi_status_query_task_handle = NULL;

// ============ 联网状态监控任务 ============
void wifi_status_query_task(void *param) {
    const char *ssid = nvsGet("ssid");
    if (ssid == NULL || strlen(ssid) == 0) {
        wifi_status_query_task_handle = NULL;
        vTaskDelete(NULL);
    }
    ESP_LOGI("WIFI_STATUS", "WiFi监控启动: SSID=%s", ssid);
    int fail_count = 0;
    while (true) {
        vTaskDelay(15000 / portTICK_PERIOD_MS);
        wifi_ap_record_t ap_info;
        if (esp_wifi_sta_get_ap_info(&ap_info) != ESP_OK) {
            fail_count++;
            if (fail_count >= 3) {  // 连续 3 次（3 分钟）才判定为断开
                ESP_LOGW("WIFI_STATUS", "WiFi断开，尝试重连...");
                esp_wifi_connect();
                fail_count = 0;
            }
        } else {
            fail_count = 0;  // 连接正常，重置计数
            /* 周期状态降为 DEBUG (15s 一条, 正常时无需刷屏) */
            ESP_LOGD("WIFI_STATUS", "RSSI: %d dBm, ch=%d", ap_info.rssi, ap_info.primary);
        }
    }
}

// ============ WiFi重连入口 ============
void wifi_reconnect_task(void) {
    if (wifi_status_query_task_handle == NULL) {
        xTaskCreate(wifi_status_query_task, "wifi_status", 4096, NULL, 5,
                    &wifi_status_query_task_handle);
    }
}
