/**
 * @file debug_api.c
 * @brief MQTT DEBUG 查询接口 — 响应均发布到 "DEBUG" 主题
 */
#include "config.h"
#include "esp_chip_info.h"

static void send_json_to_debug(cJSON *root) {
    char *js = cJSON_PrintUnformatted(root);
    char topic[64];
    const char *did = ble_get_device_id();
    snprintf(topic, sizeof(topic), "DEBUG/%s", did ? did : "unknown");
    mqtt_client_publish_async(topic, js, 0, false);
    cJSON_free(js);
    cJSON_Delete(root);
}

void send_time_to_debug(void) {
    char buf[32]; sync_time_get_current(buf, sizeof(buf));
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "time");
    cJSON_AddStringToObject(root, "datetime", buf);
    cJSON_AddNumberToObject(root, "timestamp", (double)sync_time_get_timestamp());
    cJSON_AddStringToObject(root, "timezone", sync_time_get_timezone("CST-8"));
    cJSON_AddBoolToObject(root, "synced", sync_time_is_synced());
    send_json_to_debug(root);
}

void send_wifi_to_debug(void) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "wifi_status");
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        cJSON_AddBoolToObject(root, "connected", true);
        cJSON_AddStringToObject(root, "ssid", (const char *)ap.ssid);
        cJSON_AddNumberToObject(root, "rssi", ap.rssi);
        cJSON_AddNumberToObject(root, "channel", ap.primary);
    } else { cJSON_AddBoolToObject(root, "connected", false); }
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    if (netif && esp_netif_get_ip_info(netif, &ip) == ESP_OK) {
        char ips[16]; snprintf(ips, sizeof(ips), IPSTR, IP2STR(&ip.ip));
        cJSON_AddStringToObject(root, "ip", ips);
    }
    send_json_to_debug(root);
}

void send_heap_to_debug(void) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "heap");
    cJSON_AddNumberToObject(root, "free", (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "minimum_free", (double)esp_get_minimum_free_heap_size());
    send_json_to_debug(root);
}

void send_uptime_to_debug(void) {
    int64_t us = esp_timer_get_time(); int64_t s = us / 1000000;
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "uptime");
    cJSON_AddNumberToObject(root, "seconds", (double)s);
    cJSON_AddNumberToObject(root, "days", (int)(s / 86400));
    cJSON_AddNumberToObject(root, "hours", (int)((s % 86400) / 3600));
    cJSON_AddNumberToObject(root, "minutes", (int)((s % 3600) / 60));
    cJSON_AddNumberToObject(root, "secs", (int)(s % 60));
    send_json_to_debug(root);
}

// ============ temp ============
/* 保留 1 位小数（cJSON 直接写 float 会出现 39.300003 之类的尾巴） */
static double round1(float v) {
    return (double)((int)(v * 10.0f + (v < 0 ? -0.5f : 0.5f))) / 10.0;
}

void send_temp_to_debug(void) {
    float celsius = 0.0f, min_c = 0.0f, max_c = 0.0f;
    bool ok = temp_monitor_read(&celsius, &min_c, &max_c);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "temp");
    cJSON_AddStringToObject(root, "core", "p4"); /* C5 无温度 RPC，见 docs.md §23 */
    cJSON_AddBoolToObject(root, "ok", ok);
    if (ok) {
        cJSON_AddNumberToObject(root, "celsius", round1(celsius));
        cJSON_AddNumberToObject(root, "min", round1(min_c));
        cJSON_AddNumberToObject(root, "max", round1(max_c));
    }
    send_json_to_debug(root);
}

// ============ reset ============
void send_reset_to_debug(void) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "reset");
    esp_reset_reason_t reason = esp_reset_reason();
    const char *desc = "unknown";
    switch (reason) {
        case ESP_RST_POWERON:  desc = "power_on";   break;
        case ESP_RST_EXT:      desc = "external";    break;
        case ESP_RST_SW:       desc = "software";    break;
        case ESP_RST_PANIC:    desc = "panic";       break;
        case ESP_RST_INT_WDT:  desc = "int_wdt";     break;
        case ESP_RST_TASK_WDT: desc = "task_wdt";     break;
        case ESP_RST_WDT:      desc = "other_wdt";   break;
        case ESP_RST_DEEPSLEEP:desc = "deep_sleep";  break;
        case ESP_RST_BROWNOUT: desc = "brownout";    break;
        case ESP_RST_SDIO:     desc = "sdio";        break;
        default: break;
    }
    cJSON_AddNumberToObject(root, "reason", (int)reason);
    cJSON_AddStringToObject(root, "desc", desc);
    send_json_to_debug(root);
}

// ============ sysinfo ============
void send_sysinfo_to_debug(void) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "sysinfo");
    cJSON_AddStringToObject(root, "firmware", FIRMWARE_VERSION);
    cJSON_AddStringToObject(root, "device_type", DEVICE_TYPE);
    cJSON_AddStringToObject(root, "device_name", ble_get_device_name());
    cJSON_AddStringToObject(root, "device_id", ble_get_device_id());
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    cJSON_AddNumberToObject(root, "chip_cores", chip.cores);
    const char *model = "unknown";
    switch (chip.model) {
        case CHIP_ESP32:   model = "ESP32";   break;
        case CHIP_ESP32S2: model = "ESP32S2"; break;
        case CHIP_ESP32S3: model = "ESP32S3"; break;
        case CHIP_ESP32C3: model = "ESP32C3"; break;
        case CHIP_ESP32C6: model = "ESP32C6"; break;
        case CHIP_ESP32P4: model = "ESP32P4"; break;
        default: break;
    }
    cJSON_AddStringToObject(root, "chip_model", model);
    cJSON_AddNumberToObject(root, "chip_rev", chip.revision);
    cJSON_AddStringToObject(root, "idf_version", esp_get_idf_version());
    cJSON_AddNumberToObject(root, "heap_free", (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "heap_min_free", (double)esp_get_minimum_free_heap_size());
    cJSON_AddBoolToObject(root, "ble_connected", ble_is_connected);
    cJSON_AddBoolToObject(root, "time_synced", sync_time_is_synced());
    int64_t s = esp_timer_get_time() / 1000000;
    cJSON_AddNumberToObject(root, "uptime_s", (double)s);
    send_json_to_debug(root);
}

// ============ tasks ============
void send_tasks_to_debug(void) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "tasks");
    cJSON_AddNumberToObject(root, "count", (int)uxTaskGetNumberOfTasks());
#if CONFIG_FREERTOS_USE_TRACE_FACILITY
    cJSON *arr = cJSON_AddArrayToObject(root, "list");
    UBaseType_t n = uxTaskGetNumberOfTasks();
    TaskStatus_t *tasks = malloc(sizeof(TaskStatus_t) * n);
    if (tasks) {
        /* 运行时间计数器类型由 CONFIG_FREERTOS_RUN_TIME_COUNTER_TYPE_U64 决定 */
        configRUN_TIME_COUNTER_TYPE total_runtime;
        n = uxTaskGetSystemState(tasks, n, &total_runtime);
        for (UBaseType_t i = 0; i < n; i++) {
            cJSON *t = cJSON_CreateObject();
            cJSON_AddStringToObject(t, "name", tasks[i].pcTaskName);
            cJSON_AddNumberToObject(t, "prio", (int)tasks[i].uxCurrentPriority);
            cJSON_AddNumberToObject(t, "stack_hwm", (int)tasks[i].usStackHighWaterMark);
            const char *st =
                tasks[i].eCurrentState == eRunning  ? "RUN"  :
                tasks[i].eCurrentState == eReady    ? "RDY"  :
                tasks[i].eCurrentState == eBlocked  ? "BLK"  :
                tasks[i].eCurrentState == eSuspended? "SUS"  :
                tasks[i].eCurrentState == eDeleted  ? "DEL"  : "?";
            cJSON_AddStringToObject(t, "state", st);
            cJSON_AddItemToArray(arr, t);
        }
        free(tasks);
    }
#endif
    send_json_to_debug(root);
}
