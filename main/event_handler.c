/**
 * @file event_handler.c
 * @brief 事件回调 — BLE/WiFi/MQTT事件, 时间同步, OTA, 恢复出厂
 */
#include "config.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "mqtt_signal.h"
#include "v4l2_m2m.h"
#include "wifi.h"

// ============ BLE 事件 ============
void ble_event_handler(ble_event_t *event) {
    switch (event->type) {
    case BLE_EVENT_CONNECTED:
        ESP_LOGI("BLE", "已连接");
        ble_is_connected = true;
        break;
    case BLE_EVENT_NOTIFY_ENABLED:
        ESP_LOGI("BLE", "通知已启用");
        break;
    case BLE_EVENT_DISCONNECTED:
        ESP_LOGI("BLE", "已断开");
        ble_is_connected = false;
        break;
    case BLE_EVENT_DATA_RECEIVED: {
        char *buf = malloc(event->data_received.length + 1);
        if (buf) {
            memcpy(buf, event->data_received.data, event->data_received.length);
            buf[event->data_received.length] = '\0';
            /* 调试: 打印真实收到的原始数据 (含长度) */
            ESP_LOGI("BLE", "收到 %d 字节: [%s]", event->data_received.length, buf);
            analysis_ble_data(buf);
            free(buf);
        }
        break;
    }
    }
}

// ============ MQTT 事件 ============
void mqtt_event_handler_cb(const mqtt_client_event_t *event) {
    switch (event->type) {
    case MQTT_CLIENT_EVENT_CONNECTED: {
        const char *device_id = ble_get_device_id();
        if (device_id && strlen(device_id) > 0) {
            /* 规范化主题：订阅 device/{device_id}/cmd，上报 device/{device_id}/event */
            char topic[96];
            snprintf(topic, sizeof(topic), "device/%s/cmd", device_id);
            mqtt_client_subscribe(topic, 1);
            cJSON *json = cJSON_CreateObject();
            cJSON_AddStringToObject(json, "type", "info");
            cJSON_AddStringToObject(json, "version", FIRMWARE_VERSION);
            cJSON_AddStringToObject(json, "device", DEVICE_TYPE);
            cJSON_AddStringToObject(json, "name", ble_get_device_name());
            cJSON_AddStringToObject(json, "deviceid", device_id);
            cJSON_AddStringToObject(json, "timezone", sync_time_get_timezone("CST-8"));
            /* B1.2 契约字段 (与参考文档同名, 便于同一套 APP/运维脚本解析):
             * 只新增, 不改动上面已有的 version/device/name/deviceid。 */
            cJSON_AddStringToObject(json, "device_no", device_id);
            cJSON_AddStringToObject(json, "model", DEVICE_TYPE);
            cJSON_AddStringToObject(json, "chip", "esp32p4");
            cJSON_AddStringToObject(json, "firmware", FIRMWARE_VERSION);
            {
                esp_netif_t *nif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
                esp_netif_ip_info_t ipi;
                if (nif != NULL && esp_netif_get_ip_info(nif, &ipi) == ESP_OK && ipi.ip.addr != 0) {
                    char ips[20];
                    snprintf(ips, sizeof(ips), IPSTR, IP2STR(&ipi.ip));
                    cJSON_AddStringToObject(json, "ip", ips);
                }
                uint8_t mac[6];
                if (wifi_get_sta_mac(mac)) {
                    char ms[20];
                    snprintf(ms, sizeof(ms), "%02X%02X%02X%02X%02X%02X",
                             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
                    cJSON_AddStringToObject(json, "mac", ms);
                }
            }
            cJSON_AddNumberToObject(json, "width", M2M_WIDTH);
            cJSON_AddNumberToObject(json, "height", M2M_HEIGHT);
            cJSON_AddNumberToObject(json, "fps", v4l2_m2m_get_fps());
            /* fps 现在是自动阶梯 (20/18/16/15) 的输出值; 平台侧需要能区分
             * "当前 20 是稳态" 和 "被人手动钉在 20", 所以带一个模式位。 */
            cJSON_AddStringToObject(json, "fps_mode", v4l2_m2m_fps_is_manual() ? "manual" : "auto");
            cJSON_AddNumberToObject(json, "fps_min", M2M_FPS_MIN);
            cJSON_AddNumberToObject(json, "fps_max", M2M_FPS_AUTO_MAX);
            {
                int br = v4l2_m2m_get_bitrate();
                if (br > 0) {
                    cJSON_AddNumberToObject(json, "bitrate", br);
                }
            }
            cJSON_AddStringToObject(json, "video_codec", "H264");
            cJSON_AddStringToObject(json, "transport", "webrtc-dtls-srtp");
            char *js = cJSON_Print(json);
            char evt_topic[96];
            snprintf(evt_topic, sizeof(evt_topic), "device/%s/event", device_id);
            mqtt_client_publish_async(evt_topic, js, 0, false);
            cJSON_free(js);
            cJSON_Delete(json);
            /* 重启后回执（2026-11-26）：info(version) 发出后，若本次开机是 OTA 重启，
             * 由这里比对目标版本 → confirm(code, ok|no)。P4 自升级的成功判据落在"重启后"
             * 而不是"写完分区那一刻"。无待确认记录时立即返回。 */
            ota_p4_pending_reconcile();
        }
        /* §5-H.4/H3：P4 自身 info 发完后，按序补发启动期缓存的 MCU 上行
         * （MCU 的 info / boot_rst_* 等，在 MQTT 就绪前已缓存） */
        mcu_uplink_on_connected();
        /* WebRTC 信令复用本 MQTT 连接: 通知订阅 device/{id}/cmd + 上报 ICE/信令已连接 */
        mqtt_signal_on_connected();
        break;
    }
    case MQTT_CLIENT_EVENT_DISCONNECTED:
        break;
    case MQTT_CLIENT_EVENT_DATA_RECEIVED: {
        char *buf = malloc(event->data_received.length + 1);
        if (buf) {
            memcpy(buf, event->data_received.data, event->data_received.length);
            buf[event->data_received.length] = '\0';
            /* 统一主题 device/{device_id}/cmd: 按消息 type 路由.
             * 信令类型 (join/answer/candidate/bye/led) -> mqtt_signal_on_data()
             * 其余业务 (含 night) -> analysis_mqtt_data()
             * ⚠️ 2026-09-25: `night` 从信令通道**迁到业务通道** —— 改为带 code 下发、
             *    设备回 confirm（与 clean/mode/config/capture 同一可靠性模型，App 等回执）*/
            /* ⚠️ 在 cJSON_Delete(root) 之前完成 type 判断:
             * type 指向 cJSON 树内部内存, 删除后即为悬垂指针,
             * 双核下另一核 malloc 可能复用该内存 -> strcmp 读到垃圾
             * -> join 被误判为业务消息 (实测 join 永远走 analysis) */
            bool is_signal = false;
            cJSON *root = cJSON_Parse(buf);
            if (root) {
                cJSON *t = cJSON_GetObjectItem(root, "type");
                const char *type = (t && t->valuestring) ? t->valuestring : NULL;
                is_signal = type &&
                    (strcmp(type, "join") == 0 || strcmp(type, "answer") == 0 ||
                     strcmp(type, "candidate") == 0 || strcmp(type, "bye") == 0 ||
                     strcmp(type, "led") == 0);
                cJSON_Delete(root);
            }
            if (is_signal) {
                mqtt_signal_on_data(event->data_received.topic, buf);
            } else {
                analysis_mqtt_data(buf);
            }
            free(buf);
        }
        break;
    }
    case MQTT_CLIENT_EVENT_PUBLISHED:
        /* 发布确认已在 mqttClient.c 打印 (Message published, msg_id=), 不重复 */
        break;
    case MQTT_CLIENT_EVENT_ERROR:
        ESP_LOGE("MQTT", "错误: %s", event->error.error_message);
        break;
    default:
        break;
    }
}

// ============ WiFi 事件 ============
void my_wifi_callback(my_wifi_event_t event, void *data) {
    switch (event) {
    case WIFI_EVENT_CONNECTING:
        ESP_LOGI("WIFI", "连接中...");
        break;
    case WIFI_EVENT_CONNECTED:
        ESP_LOGI("WIFI", "已连接");
        break;
    case WIFI_EVENT_GOT_IP: {
        ip_event_got_ip_t *ip = (ip_event_got_ip_t *)data;
        ESP_LOGI("WIFI", "IP: " IPSTR, IP2STR(&ip->ip_info.ip));
        if (!time_synced_Status) {
            time_synced_Status = true;
            const char *tz = sync_time_get_timezone("CST-8");
            sync_time_set_callback(time_sync_callback);
            sync_time_init(tz);
        }
        /* ⚠️ 幂等保护：GOT_IP 可能被 esp_hosted(C5) 重复上报（实测出现多次"获得IP地址"）。
         * 无条件重启会导致 MQTT 反复 deinit/init + WebRTC/media_sys 双重初始化
         * （I2C 总线被占用 → 摄像头 init 失败 attempt 1/5 failed）。已启动则跳过。 */
        if (app_services_started) {
            ESP_LOGI("MQTT", "服务已启动，跳过重复初始化");
            break;
        }
        app_services_started = true;
        /* 通过 BLE 通知 App：WiFi 已连接（App 协议：wifi_status/status）
         * ⚠️ 只在首次 GOT_IP 发送：重复的 wifi_status 会被 App 端 _request 单槽误匹配，
         * complete 掉 activate 请求 → 激活失败。必须放在幂等判断之后。 */
        if (ble_is_connected) {
            cJSON *j = cJSON_CreateObject();
            cJSON_AddStringToObject(j, "type", "wifi_status");
            cJSON_AddStringToObject(j, "status", "connected");
            char *js = cJSON_PrintUnformatted(j);
            ble_send_ackable_message(js); /* 带 seq + ACK 重发，确保 APP 收到 */
            cJSON_free(js);
            cJSON_Delete(j);
        }
        /* 连上 WiFi 即连 broker + 启动 WebRTC：
         * broker 地址优先取 NVS mqtt_host（配网激活保存），无则用默认 MQTT_BROKER_URI；
         * 不依赖 nvsExists("mqtt_host") 判断，避免烧录擦除 NVS 后无法自动连 MQTT */
        /* ===== MQTT 生命周期（唯一起点）=====
         * 启动: 只在这里 —— 拿到 IP 才有意义。deinit+init+start 是刻意重建，
         *       保证断线重连后状态干净（esp_mqtt 的会话/订阅不会残留）。
         * 停止: 见 WIFI_EVENT_FAILED、msg_handler 的 wifi_config / factory_reset。
         * 不停止: WIFI_EVENT_DISCONNECTED 不停 MQTT —— 短暂抖动时 esp_mqtt 自己
         *       的重连(10s 起步退避)比"销毁再建"更平滑，且 GOT_IP 会做一次
         *       deinit+init 重建，无需在这里提前停。
         * ⚠️ 真正的坑不是"断开时没停 MQTT"，而是**不该断的时候把 WiFi 断了**：
         *   esp_wifi_disconnect() 会 abort 全部已建立 TCP，esp_mqtt 立刻报
         *   `tcp_read error errno=113` + MQTT_EVENT_ERROR；若之后没人把 WiFi 拉
         *   回来（s_stop_reconnect 未复位），就会变成持续刷错 + 永久离线。
         *   所以凡是"配网流程里的主动断开"，后面都必须有明确的恢复路径。 */
        mqtt_client_deinit();
        mqtt_client_init(mqtt_event_handler_cb);
        mqtt_client_start();
        /* 启动 WebRTC 摄像头 (官方 esp_webrtc + MQTT 信令) */
        webrtc_app_start(ble_get_device_id());
        if (wifi_status_query_task_handle == NULL)
            xTaskCreate(wifi_status_query_task, "wifi_status", 4096, NULL, 5,
                        &wifi_status_query_task_handle);
        break;
    }
    case WIFI_EVENT_DISCONNECTED:
        ESP_LOGI("WIFI", "已断开");
        /* 断线后重连会重新触发 GOT_IP，需要允许重新启动服务。
         * ⚠️ 刻意**不**在这里 mqtt_client_deinit()：短暂抖动时让 esp_mqtt 自己重试
         * 更平滑；真的连不回来会在 WIFI_EVENT_FAILED（重试耗尽）里停掉。 */
        app_services_started = false;
        break;
    case WIFI_EVENT_FAILED:
        ESP_LOGE("WIFI", "连接失败");
        app_services_started = false;
        mqtt_client_deinit();
        if (ble_is_connected) {
            cJSON *j = cJSON_CreateObject();
            cJSON_AddStringToObject(j, "type", "wifi_status");
            cJSON_AddStringToObject(j, "status", "failed");
            char *js = cJSON_Print(j);
            ble_send_data((uint8_t *)js, strlen(js));
            cJSON_free(js);
            cJSON_Delete(j);
        }
        break;
    }
}

// ============ 时间同步回调 ============
void time_sync_callback(struct timeval *tv) {
    char buf[32]; sync_time_get_current(buf, sizeof(buf));
    ESP_LOGI("TIME", "同步完成: %s", buf);
    settimeofday(tv, NULL);
    if (!time_synced) {
        time_synced = true;
    }
    /* §5-H.2/H1-B：刚拿到准时刻，立即给 CH32 下发一次 time（让时间尽快到 MCU） */
    mcu_time_send_now();
}

// ============ 恢复出厂设置 ============
void factory_reset_and_restart(void) {
    ESP_LOGW("FACTORY", "恢复出厂设置...");
    app_services_started = false;
    mqtt_client_deinit();
    if (time_synced_Status) sync_time_deinit();
    deinit_wifi();
    /* 恢复出厂 = 彻底归零：WiFi + 时区 + MQTT 配置全部清除。
     * 之前只清 ssid/password/timezone 漏了 mqtt_* → 设备重启后仍用旧 broker 连接，
     * 且配合持久会话可能反复收到残留 DeleteDevice。 */
    nvsDel("ssid"); nvsDel("password"); nvsDel("timezone");
    nvsDel("mqtt_host"); nvsDel("mqtt_port");
    nvsDel("mqtt_client_id"); nvsDel("mqtt_username"); nvsDel("mqtt_password");
    ESP_LOGI("FACTORY", "已清除全部配置，3秒后重启");
    vTaskDelay(3000 / portTICK_PERIOD_MS);
    esp_restart();
}
