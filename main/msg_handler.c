/**
 * @file msg_handler.c
 * @brief 消息路由与配网 — BLE/UART/MQTT 数据解析
 */
#include "config.h"

// ============ BLE 双向确认（ACK） ============
// 协议：请求/响应消息带 seq（发送方递增）；接收方回 {"type":"ack","seq":N}。
// P4 发送关键消息（wifi_status/provision_result）后登记待确认，2s 无 ack 重发（最多3次），
// 确保 APP 一定能收到（避免消息丢失导致 APP 超时误判）。

static uint32_t s_ble_tx_seq = 0;
typedef struct {
    bool active;
    uint32_t seq;
    char payload[512];
    int retries;
    int64_t last_sent_ms;
} ble_pending_t;
static ble_pending_t s_pending = {0};

static void ble_ack_task(void *arg) {
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (s_pending.active) {
            int64_t now = esp_timer_get_time() / 1000;
            if (now - s_pending.last_sent_ms >= 2000) {
                if (s_pending.retries < 3) {
                    s_pending.retries++;
                    s_pending.last_sent_ms = now;
                    ble_send_data((uint8_t *)s_pending.payload, strlen(s_pending.payload));
                    ESP_LOGI("BLE", "ACK 重发 seq=%u (%d/3)", s_pending.seq, s_pending.retries);
                } else {
                    s_pending.active = false;
                    ESP_LOGW("BLE", "ACK 超时放弃 seq=%u", s_pending.seq);
                }
            }
        }
    }
}

void ble_ack_task_create(void) {
    static bool created = false;
    if (!created) {
        created = true;
        xTaskCreate(ble_ack_task, "ble_ack", 4096, NULL, 4, NULL);
    }
}

/* 发送带 seq 的可确认消息（登记待确认，无 ack 自动重发） */
void ble_send_ackable_message(const char *json_no_seq) {
    if (!json_no_seq || !json_no_seq[0]) return;
    uint32_t seq = ++s_ble_tx_seq;
    cJSON *root = cJSON_Parse(json_no_seq);
    if (!root) {
        ble_send_data((uint8_t *)json_no_seq, strlen(json_no_seq));
        return;
    }
    cJSON_AddNumberToObject(root, "seq", seq);
    char *js = cJSON_PrintUnformatted(root);
    ble_send_data((uint8_t *)js, strlen(js));
    s_pending.active = true;
    s_pending.seq = seq;
    s_pending.retries = 0;
    s_pending.last_sent_ms = esp_timer_get_time() / 1000;
    snprintf(s_pending.payload, sizeof(s_pending.payload), "%s", js ? js : "");
    cJSON_free(js);
    cJSON_Delete(root);
}

/* 收到 ack：清除对应待确认 */
static void ble_handle_ack(uint32_t seq) {
    if (s_pending.active && s_pending.seq == seq) {
        s_pending.active = false;
        ESP_LOGI("BLE", "ACK 确认 seq=%u", seq);
    }
}

/* 收到 APP 消息：带 seq 且非 ack → 回 ack；ack → 处理确认 */
static void ble_handle_incoming(cJSON *json) {
    cJSON *type_item = cJSON_GetObjectItem(json, "type");
    if (type_item == NULL || type_item->valuestring == NULL) return;
    const char *tp = type_item->valuestring;
    cJSON *seq_item = cJSON_GetObjectItem(json, "seq");
    if (seq_item == NULL || seq_item->valueint <= 0) return;
    if (strcmp(tp, "ack") == 0) {
        ble_handle_ack((uint32_t)seq_item->valueint);
        return;
    }
    /* 回 ack（不带 seq，避免互 ack 循环） */
    cJSON *ack = cJSON_CreateObject();
    cJSON_AddStringToObject(ack, "type", "ack");
    cJSON_AddNumberToObject(ack, "seq", seq_item->valueint);
    char *js = cJSON_PrintUnformatted(ack);
    ble_send_data((uint8_t *)js, strlen(js));
    cJSON_free(js);
    cJSON_Delete(ack);
}

// ============ UART ============
void uart1_rx_callback(const uint8_t *data, size_t length) {
    char line[LINE_BUF_SIZE];
    size_t copy_len = (length < sizeof(line)) ? length : sizeof(line) - 1;
    memcpy(line, data, copy_len);
    line[copy_len] = '\0';

    cJSON *json = cJSON_Parse(line);
    if (json == NULL) {
        ESP_LOGW("UART1", "Received non-JSON data: %s", line);
    } else {
        cJSON_Delete(json);
        analysis_uart_data(line);
    }

    /* BLE 调试转发：蓝牙已连接时把 MCU 原始回复转发给 App（蓝牙调试功能，双向）
     * 协议: 设备→App {"type":"uart_rx","data":"<MCU原始行>"} */
    if (ble_is_connected) {
        cJSON *fwd = cJSON_CreateObject();
        cJSON_AddStringToObject(fwd, "type", "uart_rx");
        cJSON_AddStringToObject(fwd, "data", line);
        char *fjs = cJSON_PrintUnformatted(fwd);
        if (fjs) {
            ble_send_data((uint8_t *)fjs, strlen(fjs));
            cJSON_free(fjs);
        }
        cJSON_Delete(fwd);
    }
}

void analysis_uart_data(const char *data) {
    cJSON *json = cJSON_Parse(data);
    if (json == NULL) { ESP_LOGW("UART1", "JSON解析失败: %s", data); return; }
    cJSON *type_item = cJSON_GetObjectItem(json, "type");
    if (type_item == NULL || type_item->valuestring == NULL) {
        ESP_LOGI("UART1", "非消息JSON(无type), 忽略: %s", data);
        cJSON_Delete(json);
        return;
    }
    ESP_LOGI("UART1", "收到MCU消息 type=%s", type_item->valuestring);

    /* MCU -> 云端桥接: 下位机对设置的回复 (config_result/status 等) 原样发布到
     * device/{device_id}/event, EMQX rule report(device/+/event) -> 后端
     * /webhook/report -> WebSocket -> App 确认“设备已确认，设置生效”。
     * 断线时 mqtt_client_publish_async 内部丢弃并告警, 不影响 UART1 接收。
     * 完整载荷降为 DEBUG (含 JSON 可能较长, 正常时无需刷屏) */
    char *js = cJSON_PrintUnformatted(json);
    if (js) {
        const char *did = ble_get_device_id();
        char topic[64];
        snprintf(topic, sizeof(topic), "device/%s/event", (did && did[0]) ? did : "unknown");
        mqtt_client_publish_async(topic, js, 1, false);
        ESP_LOGD("UART1", "-> MQTT %s: %s", topic, js);
        cJSON_free(js);
    }
    cJSON_Delete(json);
}

// ============ BLE ============
/**
 * BLE 配网协议（与 Flutter App ble_provision_service.dart 对齐）：
 *   App→设备  {"type":"who"}                         → 设备返回 deviceid/device
 *   App→设备  {"type":"scan_wifi"}                   → 设备扫描后逐个回传（硬件扫描）
 *   设备→App  {"type":"wifi_item","ssid","rssi","bssid","auth"}  逐个 WiFi
 *   设备→App  {"type":"wifi_list_done"}              扫描结束标记
 *   App→设备  {"type":"wifi_config","ssid":"..","pwd":".."}
 *   App→设备  {"type":"activate","mqtt":{"host","port","client_id","username","password"}}
 *   设备→App  {"type":"wifi_status","status":"connected"|"failed"}
 *   设备→App  {"type":"provision_result","result":"success"|"error"}
 */

/* WiFi 扫描结果（wifi.c 异步回调）→ 通过 BLE 发送给 App */
static void wifi_scan_result_cb(const char *json) {
    if (json) {
        ESP_LOGI("BLE", "发送WiFi列表");
        ble_send_data((uint8_t *)json, strlen(json));
    }
}

void analysis_ble_data(const char *data) {
    cJSON *json = cJSON_Parse(data);
    if (json == NULL) { ESP_LOGE("BLE", "JSON解析失败"); return; }
    cJSON *type_item = cJSON_GetObjectItem(json, "type");
    if (type_item == NULL) { ESP_LOGE("BLE", "缺少type字段"); cJSON_Delete(json); return; }
    const char *tp = type_item->valuestring;
    if (tp == NULL) { cJSON_Delete(json); return; }

    /* 双向确认：带 seq 的 APP 消息回 ack；ack 消息处理确认 */
    ble_handle_incoming(json);

    /* === 配网：wifi_config（App 协议），兼容旧版 wifi/data 格式 === */
    if (strcmp(tp, "wifi_config") == 0 || strcmp(tp, "wifi") == 0) {
        ESP_LOGI("BLE", "开始配网...");
        app_services_started = false;                 // ① 允许重新启动服务
        if (time_synced_Status) sync_time_deinit();  // ② SNTP 已启动才停
        mqtt_client_deinit();                         // ③ 断开 MQTT
        deinit_wifi();                                // ④ 断开 WiFi
        time_synced = false;
        time_synced_Status = false;
        // 清理 WiFi 监控任务，init_wifi 后由 GOT_IP 重新创建
        if (wifi_status_query_task_handle != NULL) {
            vTaskDelete(wifi_status_query_task_handle);
            wifi_status_query_task_handle = NULL;
        }
        // 清掉旧配置（含 MQTT 配置 → GOT_IP 时不会连旧 broker，等待 activate）
        nvsDel("ssid"); nvsDel("password"); nvsDel("timezone");
        nvsDel("mqtt_host"); nvsDel("mqtt_port"); nvsDel("mqtt_client_id");
        nvsDel("mqtt_username"); nvsDel("mqtt_password");

        /* App 协议：顶层 ssid/pwd；旧版兼容：data.ssid/data.pass */
        cJSON *ssid_item     = cJSON_GetObjectItem(json, "ssid");
        cJSON *password_item = cJSON_GetObjectItem(json, "pwd");
        if (ssid_item == NULL || password_item == NULL) {
            cJSON *data_obj = cJSON_GetObjectItem(json, "data");
            if (data_obj) {
                if (ssid_item == NULL)     ssid_item = cJSON_GetObjectItem(data_obj, "ssid");
                if (password_item == NULL) password_item = cJSON_GetObjectItem(data_obj, "pass");
            }
        }
        cJSON *timezone_item = cJSON_GetObjectItem(json, "timezone");

        if (ssid_item && ssid_item->valuestring && password_item && password_item->valuestring) {
            nvsSet("ssid", ssid_item->valuestring);
            nvsSet("password", password_item->valuestring);
            if (timezone_item && timezone_item->valuestring)
                nvsSet("timezone", timezone_item->valuestring);
            init_wifi(my_wifi_callback);
            ESP_LOGI("BLE", "配网完成，等待 WiFi 连接...");
        } else {
            ESP_LOGE("BLE", "缺少ssid/pwd字段");
            /* 告知 App 配置失败 */
            cJSON *resp = cJSON_CreateObject();
            cJSON_AddStringToObject(resp, "type", "wifi_status");
            cJSON_AddStringToObject(resp, "status", "failed");
            char *js = cJSON_Print(resp);
            ble_send_data((uint8_t *)js, strlen(js));
            cJSON_free(js);
            cJSON_Delete(resp);
        }    } else if (strcmp(tp, "scan_wifi") == 0) {
        /* === 扫描 WiFi：硬件扫描周围热点 → 逐个 BLE 回传 wifi_item，最后 wifi_list_done === */
        ESP_LOGI("BLE", "收到扫描WiFi请求");
        esp_err_t scan_err = wifi_scan_aps(wifi_scan_result_cb);
        if (scan_err != ESP_OK) {
            ESP_LOGE("BLE", "WiFi 扫描启动失败");
            cJSON *res = cJSON_CreateObject();
            cJSON_AddStringToObject(res, "type", "wifi_list_done"); // 结束标记
            char *js = cJSON_Print(res);
            ble_send_data((uint8_t *)js, strlen(js));
            cJSON_free(js);
            cJSON_Delete(res);
        }    } else if (strcmp(tp, "activate") == 0) {
        /* === 激活：保存 broker 地址 → 连 broker → 启动 WebRTC ===
         * client_id / username / password 不存 NVS：连接时由 ble_get_device_id()
         * 按 MAC 每次生成（DDY_{MAC}），与后端 preBind 下发值一致 */
        cJSON *mqtt_obj = cJSON_GetObjectItem(json, "mqtt");
        if (mqtt_obj) {
            cJSON *h = cJSON_GetObjectItem(mqtt_obj, "host");
            cJSON *p = cJSON_GetObjectItem(mqtt_obj, "port");
            if (h && h->valuestring)  nvsSet("mqtt_host", h->valuestring);
            if (p && p->valuestring)  nvsSet("mqtt_port", p->valuestring);

            ESP_LOGI("BLE", "activate: 已保存 MQTT host=%s", (h && h->valuestring) ? h->valuestring : "?");
            /* 回执成功（带 seq + ACK 重发，确保 APP 收到） */
            cJSON *resp = cJSON_CreateObject();
            cJSON_AddStringToObject(resp, "type", "provision_result");
            cJSON_AddStringToObject(resp, "result", "success");
            char *js = cJSON_PrintUnformatted(resp);
            ble_send_ackable_message(js);
            cJSON_free(js);
            cJSON_Delete(resp);

            /* ⚠️ 不要重复启动 MQTT/WebRTC：配网 wifi_config 连上 WiFi 后，GOT_IP 事件已自动
             * 启动 MQTT + WebRTC。这里再次 deinit/init/start 会造成：
             *   ① MQTT 连接闪断重连（重复订阅 cmd）
             *   ② webrtc_app_start 并发 → media_sys_buildup 执行两次 → I2C 总线被占用
             *      → 摄像头初始化失败（attempt 1/5 failed）
             * 仅当 MQTT 未连接时（GOT_IP 启动失败/异常场景）才兜底启动。 */
            if (!mqtt_client_is_connected()) {
                mqtt_client_deinit();
                mqtt_client_init(mqtt_event_handler_cb);
                mqtt_client_start();
                webrtc_app_start(ble_get_device_id());
            }
        } else {
            ESP_LOGE("BLE", "activate 缺少 mqtt 字段");
            cJSON *resp = cJSON_CreateObject();
            cJSON_AddStringToObject(resp, "type", "provision_result");
            cJSON_AddStringToObject(resp, "result", "error");
            char *js = cJSON_PrintUnformatted(resp);
            ble_send_ackable_message(js);
            cJSON_free(js);
            cJSON_Delete(resp);
        }
    } else if (strcmp(tp, "who") == 0) {
        /* === 握手：返回设备信息（App 解析 deviceid / device）===
         * 同时进入配网模式：停止旧 WiFi 自动重连，避免一直重连
         * 旧账号密码干扰配网流程（wifi_stop_auto_reconnect） */
        wifi_stop_auto_reconnect();
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddStringToObject(resp, "type", "who");
        cJSON_AddStringToObject(resp, "deviceid", ble_get_device_id());  // DDY_{MAC}
        cJSON_AddStringToObject(resp, "device", DEVICE_TYPE);            // Video
        cJSON_AddStringToObject(resp, "data", DEVICE_TYPE);              // 兼容旧版
        cJSON_AddStringToObject(resp, "name", ble_get_device_id());      // 兼容旧版
        cJSON_AddStringToObject(resp, "ble_name", ble_get_device_name()); // DDY_Video
        char *js = cJSON_Print(resp);
        ble_send_data((uint8_t *)js, strlen(js));
        cJSON_free(js);
        cJSON_Delete(resp);
    } else if (strcmp(tp, "timezone") == 0) {
        cJSON *tz = cJSON_GetObjectItem(json, "data");
        if (tz && tz->valuestring) sync_time_set_timezone(tz->valuestring);
    } else if (strcmp(tp, "factory_reset") == 0) {
        /* === 蓝牙恢复出厂设置：清 WiFi/MQTT 配置 → 重启（设备回到配网状态）=== */
        ESP_LOGW("BLE", "收到恢复出厂指令");
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddStringToObject(resp, "type", "factory_reset_result");
        cJSON_AddStringToObject(resp, "result", "ok");
        char *js = cJSON_Print(resp);
        ble_send_data((uint8_t *)js, strlen(js));
        cJSON_free(js);
        cJSON_Delete(resp);
        factory_reset_and_restart();
    } else if (strcmp(tp, "uart") == 0 || strcmp(tp, "uart_debug") == 0) {
        /* === 蓝牙 → 串口调试：把 data 字段内容通过 UART1 发给下位机 MCU === */
        cJSON *data_item = cJSON_GetObjectItem(json, "data");
        if (data_item && data_item->valuestring && strlen(data_item->valuestring) > 0) {
            ESP_LOGI("BLE", "UART调试下发: %s", data_item->valuestring);
            /* 行式协议：追加 '\n' 作为一帧结束（与 LINE_END_CHAR 对齐） */
            char out[512];
            int n = snprintf(out, sizeof(out), "%s\n", data_item->valuestring);
            if (n > 0 && n < (int)sizeof(out)) {
                uart1_send_str(out);
            } else {
                uart1_send_str(data_item->valuestring);
            }
            cJSON *resp = cJSON_CreateObject();
            cJSON_AddStringToObject(resp, "type", "uart_result");
            cJSON_AddStringToObject(resp, "result", "ok");
            char *js = cJSON_Print(resp);
            ble_send_data((uint8_t *)js, strlen(js));
            cJSON_free(js);
            cJSON_Delete(resp);
        } else {
            ESP_LOGE("BLE", "uart 调试缺少 data 字段");
        }
    }
    cJSON_Delete(json);
}

// ============ MQTT 消息路由 ============

/* 上报 config 处理结果 confirm（带原 code）。
 * 协议: {"type":"confirm","code":"<原code>","status":"ok|no"}
 * P4 收到 config 后转发给下位机 MCU (UART1)，输出成功即可上报 ok（不等 MCU 回传）。
 * 发布到 device/{device_id}/event -> EMQX rule report -> 后端 /webhook/report
 * -> 更新操作日志 + WS 推送 App。 */
static void publish_config_confirm(cJSON *cfg, const char *status)
{
    cJSON *code = cJSON_GetObjectItem(cfg, "code");
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "confirm");
    cJSON_AddStringToObject(root, "code", (code && code->valuestring) ? code->valuestring : "");
    cJSON_AddStringToObject(root, "status", status);
    char *js = cJSON_PrintUnformatted(root);
    if (js) {
        const char *did = ble_get_device_id();
        char topic[64];
        snprintf(topic, sizeof(topic), "device/%s/event", (did && did[0]) ? did : "unknown");
        mqtt_client_publish_async(topic, js, 1, false);
        ESP_LOGI("MQTT", "confirm -> %s: %s", topic, js);
        cJSON_free(js);
    }
    cJSON_Delete(root);
}

void analysis_mqtt_data(const char *data) {
    cJSON *json = cJSON_Parse(data);
    if (json == NULL) { ESP_LOGE("MQTT", "JSON解析失败"); return; }
    cJSON *type_item = cJSON_GetObjectItem(json, "type");
    if (type_item == NULL) { ESP_LOGE("MQTT", "缺少type字段"); cJSON_Delete(json); return; }
    const char *tp = type_item->valuestring;
    if (tp == NULL) { cJSON_Delete(json); return; }
    ESP_LOGI("MQTT", "type=%s", tp);

    if (strcmp(tp, "ota") == 0) {
        cJSON *u = cJSON_GetObjectItem(json, "url");
        const char *url = (u && u->valuestring && strlen(u->valuestring) > 0) ? u->valuestring : NULL;
        if (url) {
            ota_in_progress = true;
            start_ota_update_with_url(url);
        } else {
            ESP_LOGE("MQTT", "OTA缺少url字段");
        }
    }
    else if (strcmp(tp, "time") == 0) send_time_to_debug();
    else if (strcmp(tp, "wifi") == 0) send_wifi_to_debug();
    else if (strcmp(tp, "heap") == 0) send_heap_to_debug();
    else if (strcmp(tp, "uptime") == 0) send_uptime_to_debug();
    else if (strcmp(tp, "reset") == 0) send_reset_to_debug();
    else if (strcmp(tp, "sysinfo") == 0) send_sysinfo_to_debug();
    else if (strcmp(tp, "tasks") == 0) send_tasks_to_debug();
    else if (strcmp(tp, "DeleteDevice") == 0) factory_reset_and_restart();
    else if (strcmp(tp, "RestartDevice") == 0) esp_restart();
    else if (strcmp(tp, "timezone") == 0) {
        cJSON *tz = cJSON_GetObjectItem(json, "data");
        if (tz && tz->valuestring) sync_time_set_timezone(tz->valuestring);
    }
    else if (strcmp(tp, "config") == 0 || strcmp(tp, "mode") == 0 || strcmp(tp, "clean") == 0) {
        /* 设备控制指令（设置 config / 模式 mode / 清洁 clean）：视频由 P4 处理，
         * 其余指令转发给下位机 MCU (UART1)。P4 转发输出成功后立即上报
         * confirm（带原 code），不等 MCU 回传，App 端即完成
         * 数据下发 → 设备响应 → 操作成功。 */
        bool sent = false;
        char *js = cJSON_PrintUnformatted(json);
        if (js) {
            /* 行式协议: 追加 '\n' 作为一帧结束 (与 LINE_END_CHAR 对齐) */
            char out[512];
            int n = snprintf(out, sizeof(out), "%s\n", js);
            if (n > 0 && n < (int)sizeof(out)) {
                sent = uart1_send_str(out) >= 0;
                ESP_LOGD("MQTT", "%s -> UART1(MCU): %s", tp, js);
            } else {
                ESP_LOGE("MQTT", "%s 太长或格式化失败 n=%d", tp, n);
            }
            cJSON_free(js);
        }
        /* 上报 confirm：P4 已处理并输出到 MCU，即可视为成功 */
        publish_config_confirm(json, sent ? "ok" : "no");
    }
    cJSON_Delete(json);
}
