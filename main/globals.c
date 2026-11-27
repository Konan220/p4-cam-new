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
        /* ⚠️ 必须同时判断"已关联"和"已拿 IP"：
         * esp_wifi_sta_get_ap_info() 在关联成功但 DHCP 失败时仍返回 ESP_OK，
         * 只看它会认为网络正常（2026-10-25 实测设备卡在"已关联无 IP"永不恢复）。 */
        bool associated = (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK);
        bool has_ip = wifi_has_ip();
        if (!associated || !has_ip) {
            fail_count++;
            if (fail_count >= 3) {  // 连续 3 次（45s）才判定异常，避免 DHCP 慢时误重连
                ESP_LOGW("WIFI_STATUS", "WiFi异常(%s)，尝试重连...",
                         associated ? "已关联但无IP" : "关联丢失");
                esp_wifi_disconnect();
                vTaskDelay(200 / portTICK_PERIOD_MS);  // 等 disconnect 完成再发起连接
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
