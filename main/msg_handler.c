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
/* 4 槽待确认 (2026-10-16, 文档 §14.1②): 单槽下相邻两条可确认消息 (配网成功时
 * wifi_status(connected) 紧跟 provision_result(success)) 会互相覆盖重发登记,
 * 前一条丢了就永不重发。各槽独立 2s/3 次重发, 槽满淘汰最旧(last_sent_ms 最小)。 */
#define BLE_ACK_SLOTS 4
#define BLE_PENDING_PAYLOAD 512
typedef struct {
    bool active;
    uint32_t seq;
    char payload[BLE_PENDING_PAYLOAD];
    int retries;
    int64_t last_sent_ms;
} ble_pending_t;
static ble_pending_t s_pending[BLE_ACK_SLOTS];

static void ble_ack_task(void *arg) {
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(500));
        int64_t now = esp_timer_get_time() / 1000;
        for (int i = 0; i < BLE_ACK_SLOTS; i++) {
            if (!s_pending[i].active) continue;
            if (now - s_pending[i].last_sent_ms >= 2000) {
                if (s_pending[i].retries < 3) {
                    s_pending[i].retries++;
                    s_pending[i].last_sent_ms = now;
                    ble_send_data((uint8_t *)s_pending[i].payload, strlen(s_pending[i].payload));
                    ESP_LOGI("BLE", "ACK 重发 seq=%u (%d/3)", s_pending[i].seq, s_pending[i].retries);
                } else {
                    s_pending[i].active = false;
                    ESP_LOGW("BLE", "ACK 超时放弃 seq=%u", s_pending[i].seq);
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
    /* 选槽: 优先空槽; 无空槽淘汰最旧(last_sent_ms 最小, 即最早发出未确认的) */
    int slot = -1;
    for (int i = 0; i < BLE_ACK_SLOTS; i++) {
        if (!s_pending[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        slot = 0;
        for (int i = 1; i < BLE_ACK_SLOTS; i++) {
            if (s_pending[i].last_sent_ms < s_pending[slot].last_sent_ms) slot = i;
        }
        ESP_LOGW("BLE", "ACK 槽满, 淘汰最旧 seq=%u", s_pending[slot].seq);
    }
    s_pending[slot].active = true;
    s_pending[slot].seq = seq;
    s_pending[slot].retries = 0;
    s_pending[slot].last_sent_ms = esp_timer_get_time() / 1000;
    snprintf(s_pending[slot].payload, sizeof(s_pending[slot].payload), "%s", js ? js : "");
    cJSON_free(js);
    cJSON_Delete(root);
}

/* 收到 ack：清除对应待确认 */
static void ble_handle_ack(uint32_t seq) {
    for (int i = 0; i < BLE_ACK_SLOTS; i++) {
        if (s_pending[i].active && s_pending[i].seq == seq) {
            s_pending[i].active = false;
            ESP_LOGI("BLE", "ACK 确认 seq=%u", seq);
            return;
        }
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

// ============ UART / MCU 通道（已下沉到组件 mcu_link，见 components/mcu_link） ============
/* 原 uart1_rx_callback() / analysis_uart_data() 整体下沉：
 *   收行 → JSON 只解析一次 → 内部会话钩子 / §5-A 对账 → 启动期缓存 → MQTT 发布 → sink
 * 本文件只保留与云端/App 语义相关的路由（下行）与配网逻辑。 */

/* MCU 上行监听（mcu_link 的 uplink sink，main.c 注册）：
 * 蓝牙已连接时把 MCU 原始行镜像给 App（蓝牙调试功能，双向）。
 * 协议: 设备→App {"type":"uart_rx","data":"<MCU原始行>"}
 * 注：仅未被内部会话（如 CH32 OTA）消费的行会到这里。 */
void mcu_raw_uplink_handler(const char *line)
{
    if (!ble_is_connected || !line) return;
    cJSON *fwd = cJSON_CreateObject();
    if (!fwd) return;
    cJSON_AddStringToObject(fwd, "type", "uart_rx");
    cJSON_AddStringToObject(fwd, "data", line);
    char *js = cJSON_PrintUnformatted(fwd);
    if (js) {
        ble_send_data((uint8_t *)js, strlen(js));
        cJSON_free(js);
    }
    cJSON_Delete(fwd);
}

/* MCU 上行业务消费（mcu_link 钩子）: CH32 拍照请求 → 视频帧连拍 JPEG
 * 协议: CH32 → P4 {"type":"capture"[,"scene":"cat|bin"][,"count":N]}；
 * 内部消费不上云, 拍照结果由 camera_capture 组件以 MQTT photo 事件上报（带 scene）。
 * 2026-09-11: MCU 触发固定连拍 **3 张**（间隔 1s）; App/MQTT 触发为 1 张（count 字段控张数）。
 * 2026-11-26: 支持 scene（白名单只认 "bin"，其余回落 cat）：
 *   {"type":"capture"}                         → cat ×3（延时判猫/砂量，兼容旧帧）
 *   {"type":"capture","scene":"bin","count":1} → bin ×1（倾倒位便仓照片）
 *   bin 强制 1 张：多张无意义且会挤占只有 2 槽的抓拍队列。 */
bool mcu_uplink_consumer(const char *type, const char *json_line)
{
    if (!type || !json_line) {
        return false;
    }
    /* 运行状态跟踪（2026-11-18）：CH32 在 run_status 变化时上报
     * {"type":"status","run_status":0|1}（0 空闲 / 1 清扫中）。
     * 只记录不消费：仍照常上云（后端 device_event / 使用记录在用）。 */
    if (strcmp(type, "status") == 0) {
        mcu_work_on_uplink(type, json_line);
    }
    if (strcmp(type, "capture") == 0) {
        ESP_LOGI("MCU", "收到拍照请求: %s", json_line);
        const char *scene = "cat";
        int count = 3;
        cJSON *j = cJSON_Parse(json_line);
        if (j) {
            cJSON *sc = cJSON_GetObjectItem(j, "scene");
            if (cJSON_IsString(sc) && sc->valuestring && strcmp(sc->valuestring, "bin") == 0) {
                scene = "bin";
            }
            cJSON *cnt = cJSON_GetObjectItem(j, "count");
            if (cJSON_IsNumber(cnt)) {
                count = cnt->valueint;
                if (count < 1) count = 1;
                if (count > 9) count = 9;
            }
            if (strcmp(scene, "bin") == 0) {
                count = 1;
            }
            cJSON_Delete(j);
        }
        camera_capture_burst_scene(count, 1000, scene);   /* scene 为字符串常量，函数内立即拷贝 */
        return true;   /* 已消费: 不上云、不镜像 BLE */
    }
    /* v3.25: CH32 OTA 应答（ota_ready/ota_skip/OtaNum/ota_success/ota_err）
     * → mcu_ota 组件内部消费（不上云、不镜像 BLE），驱动其帧等待 */
    if (mcu_ota_on_reply(type, json_line)) {
        return true;
    }
    return false;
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
            /* 视频中继 (TURN) 凭据：随 WiFi 一起下发（可选字段，旧流程无则跳过）；
             * 2026-10-09 起后端 preBind 幂等创建账号，App 随配网下发；
             * webrtc 启动时由 load_turn_cfg() 读取（NVS 优先，无则编译默认生产 iotturn 118.195.165.43）。 */
            cJSON *turn = cJSON_GetObjectItem(json, "turn");
            if (turn && cJSON_IsObject(turn)) {
                cJSON *tu = cJSON_GetObjectItem(turn, "user");
                cJSON *tpw = cJSON_GetObjectItem(turn, "pass");
                cJSON *th = cJSON_GetObjectItem(turn, "host");
                cJSON *tq = cJSON_GetObjectItem(turn, "port");
                if (tu && tu->valuestring && tu->valuestring[0]) nvsSet("turn_user", tu->valuestring);
                if (tpw && tpw->valuestring && tpw->valuestring[0]) nvsSet("turn_psw", tpw->valuestring);
                if (th && th->valuestring && th->valuestring[0]) nvsSet("turn_host", th->valuestring);
                if (tq && cJSON_IsNumber(tq)) {
                    char tbuf[8];
                    snprintf(tbuf, sizeof(tbuf), "%d", tq->valueint);
                    nvsSet("turn_port", tbuf);
                }
                ESP_LOGI("BLE", "TURN 凭据已保存 (host=%s)",
                         (th && th->valuestring) ? th->valuestring : "默认");
            }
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
             * 判据用 app_services_started 而非 !mqtt_client_is_connected()
             * (2026-10-16, 文档 §12.1⑪): activate 常在 GOT_IP 刚触发时到达, 此时服务已启动
             * 但 MQTT 还在连接中 -> 原判据误判 -> 二次启动 -> 编码管线损坏。 */
            if (!app_services_started) {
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
            /* 下行统一走 mcu_link 通道门：追加 '\n'、互斥发送；会话（CH32 OTA）独占时返回 false
             * §5-F4：OTA 会话期禁止 BLE 透传交织；需手工验 OTA 请 PC 串口直连 CH32（§16.5） */
            bool sent = mcu_link_send_json(data_item->valuestring);
            cJSON *resp = cJSON_CreateObject();
            cJSON_AddStringToObject(resp, "type", "uart_result");
            cJSON_AddStringToObject(resp, "result", sent ? "ok" : "busy");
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

// ============ P4 自升级（target=esp32）结果桥接（断链修复 2026-09-13） ============
/* 背景：httpOta 组件要求先 init_ota() 注册回调才能启动（否则 start_ota_update_with_url
 * 直接返回 ESP_ERR_INVALID_STATE），而历史上无人调用 → P4 自升级静默失败、云端无回执。
 * 本段职责：
 *   ① ota_p4_init()：main 初始化时注册状态回调（不注册则无法启动）；
 *   ② 失败（重试耗尽/超时，任务退出）→ 守护任务回 confirm(code,no)；
 *   ③ 成功 → **不在重启前回执**，改为重启后由新固件自己上报（见下）。
 * code 来自云端 {"type":"ota","target":"esp32","code":"U…"}，与 MCU 链路同一对账通道
 * （Webhook::feedUpgradeConfirm 按 U 前缀识别）。 */

/* ---- 重启后回执（2026-11-26）----
 * 为什么必须重启后：progress==100 只代表 esp_https_ota_finish() 已把镜像写入 ota_x 分区、
 * 校验通过并切换启动分区 —— **新固件还没跑起来**。真正能证明升级成功的，只有新固件自己
 * 启动、跑起来、把版本号报上去。所以：
 *   ① ota_p4_start() 先把 {code, 目标版本} 落盘（NVS，重启不丢）；
 *   ② 写入/校验完成后只记状态，**不**回 confirm；
 *   ③ 重启后新固件在 MQTT 连上、发出 info(version) 之后调用 ota_p4_pending_reconcile()：
 *      实际 FIRMWARE_VERSION == 目标版本 → confirm(code,ok)；不一致（回滚/串版本）→
 *      confirm(code,no, reason=version_mismatch)；
 *   ④ 重启前就失败的（重试耗尽/超时）→ 清掉待确认记录并回 no。 */
#define P4OTA_KV_CODE "ota_code"    /* nvskv 键名上限 15 字符 */
#define P4OTA_KV_FW   "ota_fw"
#define P4OTA_KV_DONE "ota_done"    /* "1"=镜像已写入+校验并切了启动分区 */

static char          s_p4_ota_code[24];
static char          s_p4_ota_fw[24];     /* 目标版本（重启后比对用） */
static volatile bool s_p4_ota_success;    /* 写入+校验完成（等待重启生效） */

/* 进度上报（2026-11-26）：刷新 3s 节流，App 每 3s 轮询 /device/upgrade-status 显示进度条。
 * 只上报"变化且距上次 >=3s"的点，避免 5% 步进 + 每次分块都把 MQTT 打满。 */
#define P4_OTA_PROGRESS_INTERVAL_MS 3000
static int64_t s_p4_ota_last_report_ms;
static int     s_p4_ota_last_pct = -1;

static void ota_p4_report_progress(int progress)
{
    if (!s_p4_ota_code[0]) return;                     /* 无 code 云端无法对账 */
    /* 封顶 99：下载+写入完成 ≠ 升级成功（还要重启跑新固件 + 版本比对）。
     * 100% 由 ota_p4_pending_reconcile() 在重启后比对版本一致时上报，
     * 避免"进度 100% 但设备还在重启/版本没变"的误导。 */
    if (progress > 99) progress = 99;
    if (progress == s_p4_ota_last_pct) return;
    int64_t now = esp_timer_get_time() / 1000;
    if (now - s_p4_ota_last_report_ms < P4_OTA_PROGRESS_INTERVAL_MS) return;
    s_p4_ota_last_report_ms = now;
    s_p4_ota_last_pct = progress;

    const char *stage = (progress >= 99) ? "installed"
                      : (progress >= 80)  ? "installing"
                                          : "downloading";
    char js[192];
    snprintf(js, sizeof(js),
             "{\"type\":\"ota_progress\",\"target\":\"esp32\",\"code\":\"%s\","
             "\"version\":\"%s\",\"progress\":%d,\"stage\":\"%s\"}",
             s_p4_ota_code, s_p4_ota_fw, progress, stage);
    mcu_event_publish(js);
    ESP_LOGI("OTA", "进度上报 %d%% (%s)", progress, stage);
}

static void ota_p4_pending_save(const char *code, const char *fw)
{
    nvsSet(P4OTA_KV_CODE, code ? code : "");
    nvsSet(P4OTA_KV_FW, fw ? fw : "");
    nvsSet(P4OTA_KV_DONE, "0");   /* 只有跑到 progress==100 才置 1 */
}

/* 写入+校验完成 → 置完成标记。重启后只有它 == "1" 才允许判成功：
 * 否则说明上次 OTA 中途掉电/中断（NVS 记录还在），不能当成功。 */
static void ota_p4_pending_mark_done(void)
{
    nvsSet(P4OTA_KV_DONE, "1");
}

static void ota_p4_pending_clear(void)
{
    nvsDel(P4OTA_KV_CODE);
    nvsDel(P4OTA_KV_FW);
    nvsDel(P4OTA_KV_DONE);
}

static void ota_p4_status_cb(const char *state, int progress, const char *error)
{
    ESP_LOGI("OTA", "P4 自升级: %s (%d%%)%s%s", state, progress,
             error ? " " : "", error ? error : "");
    ota_p4_report_progress(progress);      /* 3s 节流上报进度（App 进度条） */
    if (!error && progress >= 100 && !s_p4_ota_success) {
        s_p4_ota_success = true;
        ota_p4_pending_mark_done();        /* 记"已写入"，重启后才能判成功 */
        /* 写入完成这一帧必须让 App 看到 99：上面的节流可能把 100→99 那次吞掉，
         * 导致进度停在 98（或更早）就直接重启。清节流状态后强制补报 99。 */
        s_p4_ota_last_report_ms = 0;
        s_p4_ota_last_pct = -1;
        ota_p4_report_progress(99);
        /* 不回执：等重启后新固件 ota_p4_pending_reconcile() 上报 */
        ESP_LOGI("OTA", "P4 自升级已写入并校验完成，等待重启后由新固件回 confirm（code=%s）",
                 s_p4_ota_code);
    }
}

void ota_p4_init(void)
{
    esp_err_t e = init_ota(ota_p4_status_cb);
    if (e != ESP_OK) {
        ESP_LOGE("OTA", "httpOta 初始化失败: %s（P4 自升级不可用）", esp_err_to_name(e));
    }
}

/* 重启后回执：新固件启动、MQTT 连上并发出 info 之后调用。
 *
 * ⚠️ 必须在"本次开机的 OTA 未在跑"时才判：MQTT 在下载过程中会重连
 * （mqttClient 10s 半开检测 / 网络抖动），此时跑的还是**旧固件**，
 * 若在此判定会拿旧版本去比目标版本 → 提前回 no + 清掉记录，
 * 导致真正成功后永远回不了 ok。故有下面两道闸。
 *
 * 判定顺序：
 *   ① 无待确认记录 → 本次开机与 OTA 无关，直接返回
 *   ② done != "1"  → 上次 OTA 没写完（中途掉电/中断）→ no(ota_incomplete)
 *   ③ target 空    → 无目标版本可比 → no(version_unknown)，不再当成功
 *   ④ target == 运行版本 → ok；否则 no(version_mismatch)
 */
void ota_p4_pending_reconcile(void)
{
    static bool s_reconciled = false;           /* 本次开机只处理一次 */
    if (s_reconciled) return;
    if (is_ota_in_progress() || s_p4_ota_success) {
        /* 本机正在 OTA / 刚写完等重启：此时跑的还是旧固件，绝不能判定 */
        ESP_LOGI("OTA", "重启后回执跳过：本次开机 OTA 仍在进行/待重启");
        return;
    }

    const char *code = nvsGet(P4OTA_KV_CODE);
    if (!code || !code[0]) return;              /* 无待确认记录 */
    s_reconciled = true;
    char c[24] = {0};
    snprintf(c, sizeof(c), "%s", code);         /* nvsGet 用轮换缓冲，先拷出来再取下一个 */
    const char *fw   = nvsGet(P4OTA_KV_FW);
    char target[24] = {0};
    snprintf(target, sizeof(target), "%s", (fw && fw[0]) ? fw : "");
    const char *done = nvsGet(P4OTA_KV_DONE);
    bool installed = (done && done[0] == '1');
    ota_p4_pending_clear();                     /* 一次性记录，先清后报，避免重复回执 */

    if (!installed) {
        mcu_confirm_publish_ex(c, "no", "ota_incomplete");
        ESP_LOGE("OTA", "重启后回执: 上次 OTA 未写入完成（运行 %s）→ confirm no（code=%s）",
                 FIRMWARE_VERSION, c);
        return;
    }
    if (!target[0]) {
        mcu_confirm_publish_ex(c, "no", "version_unknown");
        ESP_LOGE("OTA", "重启后回执: 云端未下发目标版本，无法确认 → confirm no（code=%s）", c);
        return;
    }
    if (strcmp(target, FIRMWARE_VERSION) == 0) {
        /* 版本比对通过 = 真正的升级完成 → 补报 100%（传输阶段已封顶 99） */
        char js[192];
        snprintf(js, sizeof(js),
                 "{\"type\":\"ota_progress\",\"target\":\"esp32\",\"code\":\"%s\","
                 "\"version\":\"%s\",\"progress\":100,\"stage\":\"installed\"}",
                 c, FIRMWARE_VERSION);
        mcu_event_publish(js);
        mcu_confirm_publish(c, "ok");
        ESP_LOGI("OTA", "重启后回执: 运行版本 %s 已生效 → confirm ok（code=%s）",
                 FIRMWARE_VERSION, c);
    } else {
        mcu_confirm_publish_ex(c, "no", "version_mismatch");
        ESP_LOGE("OTA", "重启后回执: 目标 %s 实际运行 %s → confirm no（code=%s）",
                 target, FIRMWARE_VERSION, c);
    }
}

/* 失败守护：等 is_ota_in_progress() 落回 false 且未成功 → 回 confirm no 后自删。
 *
 * 只看"是否还在跑"，不用时间上限判失败（2026-11-26 修正）：
 * httpOta 单次超时 30min、最多重试 3 次，最坏运行可达 ~90min，
 * 原 40min 上限会在 OTA 仍合法运行时误回 no 并清掉待确认记录。
 * 超过 40min 只打一条告警，继续等 is_running 落回 false（它必然落回）。
 *
 * code 由创建任务时**拷贝传入**：全局 s_p4_ota_code 可能已被后来的新指令覆盖。 */
static void ota_p4_watch_task(void *arg)
{
    char code[24] = {0};
    snprintf(code, sizeof(code), "%s", (const char *)arg);

    int waited_ms = 0;
    bool warned = false;
    while (is_ota_in_progress()) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        waited_ms += 2000;
        if (!warned && waited_ms >= 40 * 60 * 1000) {
            warned = true;
            ESP_LOGW("OTA", "P4 自升级已运行 %d 分钟仍未结束（继续等待，不判失败）",
                     waited_ms / 60000);
        }
    }
    vTaskDelay(pdMS_TO_TICKS(600));   /* 收尾余量 */
    if (!s_p4_ota_success && code[0]) {
        ota_p4_pending_clear();       /* 没重启就没机会回执，清掉避免下次开机误报 */
        mcu_confirm_publish(code, "no");
        ESP_LOGW("OTA", "P4 自升级未成功，已回 confirm no（code=%s）", code);
    }
    vTaskDelete(NULL);
}

/* 启动 P4 自升级；返回 false=未启动（调用方负责回 confirm no） */
static bool ota_p4_start(const char *url, const char *fw, const char *code)
{
    /* 同一时刻只允许一个 P4 自升级：否则第二条指令会覆盖全局 code/fw + NVS 记录，
     * 且 start 会因 is_running 直接失败，把前一次（可能已成功待重启）的记录清掉。 */
    if (is_ota_in_progress() || s_p4_ota_success) {
        ESP_LOGW("OTA", "已有 P4 自升级在进行/待重启，拒绝新请求");
        return false;
    }

    snprintf(s_p4_ota_code, sizeof(s_p4_ota_code), "%s", (code && code[0]) ? code : "");
    snprintf(s_p4_ota_fw, sizeof(s_p4_ota_fw), "%s", (fw && fw[0]) ? fw : "");
    s_p4_ota_success = false;
    s_p4_ota_last_pct = -1;
    s_p4_ota_last_report_ms = 0;

    esp_err_t e = start_ota_update_with_url(url);
    if (e != ESP_OK) {
        ESP_LOGE("OTA", "P4 自升级启动失败: %s", esp_err_to_name(e));
        ota_p4_pending_clear();
        return false;
    }
    /* 落盘必须在**启动成功之后**：启动失败不能污染上一次的待确认记录 */
    if (s_p4_ota_code[0]) {
        ota_p4_pending_save(s_p4_ota_code, s_p4_ota_fw);
    } else {
        ESP_LOGW("OTA", "云端未带 code，升级结果无法回执");
    }
    /* watcher 传 code 副本（任务内保存），避免之后被新指令覆盖 */
    static char s_watch_code[24];
    snprintf(s_watch_code, sizeof(s_watch_code), "%s", s_p4_ota_code);
    xTaskCreate(ota_p4_watch_task, "ota_p4_watch", 3072, (void *)s_watch_code, 3, NULL);
    return true;
}

// ============ MQTT 消息路由 ============

/* 上报 config 处理结果 confirm（带原 code）。
 * 协议: {"type":"confirm","code":"<原code>","status":"ok|no"}
 * 发布到 device/{device_id}/event -> EMQX rule report -> 后端 /webhook/report
 * -> 更新操作日志 + WS 推送 App。 */
static void publish_config_confirm(cJSON *cfg, const char *status)
{
    cJSON *code = cJSON_GetObjectItem(cfg, "code");
    mcu_confirm_publish((code && code->valuestring) ? code->valuestring : "", status);
}

/**
 * 清扫中拒绝 OTA（2026-11-18，状态来源见 main/mcu_work.c）
 *
 * 为什么要设备端把关：清扫由 CH32 自己跑（定时/雷达/按键触发时云端根本不知道），
 * P4 自升级会重启主机、MCU 升级会独占串口通道，两种都会打断正在进行的清扫。
 *
 * 拒绝方式：confirm(code,"no",reason="busy") —— 云端（ForceUpgradeService::recordConfirm）
 * 识别 reason=busy 后把设备放回队列等下一轮，**不算失败、不消耗重试次数**。
 *
 * @return true = 已拒绝（调用方不要再执行 OTA 逻辑）
 */
static bool ota_blocked_by_work(const char *code)
{
    const char *reason = NULL;
    if (!mcu_work_busy(&reason)) {
        return false;
    }
    ESP_LOGW("OTA", "设备作业中，拒绝升级：%s（code=%s）", reason ? reason : "?", code && code[0] ? code : "-");
    if (code && code[0]) {
        mcu_confirm_publish_ex(code, "no", "busy");
    }
    return true;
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
        cJSON *tg = cJSON_GetObjectItem(json, "target");
        const char *target = (tg && tg->valuestring) ? tg->valuestring : NULL;
        cJSON *ci = cJSON_GetObjectItem(json, "code");
        const char *code = (ci && ci->valuestring) ? ci->valuestring : "";
        cJSON *fi = cJSON_GetObjectItem(json, "fw");
        const char *fw = (fi && fi->valuestring) ? fi->valuestring : NULL;

        cJSON *act = cJSON_GetObjectItem(json, "action");
        const char *action = (act && act->valuestring) ? act->valuestring : NULL;

        if (action && strcmp(action, "stop") == 0) {
            /* ota_stop 指令（文档 §12.1⑫）: 协作取消（不硬删任务） */
            esp_err_t se = stop_ota_update();
            ESP_LOGI("MQTT", "收到 ota_stop: %s", esp_err_to_name(se));
            if (code[0]) {
                mcu_confirm_publish(code, se == ESP_OK ? "ok" : "no");
            }
        } else if (ota_blocked_by_work(code)) {
            /* 清扫中不升级（2026-11-18，见 main/mcu_work.c）：
             * P4 自升级会重启主机、MCU 升级会独占串口通道，都会打断正在跑的清扫。
             * 回 confirm(code,"no",reason="busy") → 云端把设备放回队列，等空闲再自动重下发，
             * 不算失败、不消耗重试次数。 */
        } else if (target && strcmp(target, "mcu") == 0) {
            /* §5-C.2 方案②：给下位机 CH32 升级——P4 拉取 url → 256B/页分包 → UART 中继。
             * 前端只需发这一条命令（与 ESP32 自升级体验一致）；结果用云端 code 回 confirm。 */
            if (!url) {
                ESP_LOGE("MQTT", "CH32 OTA 缺少 url 字段");
                mcu_confirm_publish(code, "no");
            } else if (!mcu_ota_start(url, fw, code)) {
                ESP_LOGE("MQTT", "CH32 OTA 启动失败（会话进行中/内存不足）");
                mcu_confirm_publish(code, "no");
            }
        } else if (url) {
            /* 缺省/"esp32"：P4 自身升级。
             * §5-C.5：若 CH32 升级会话进行中 → 拒绝执行（P4 重启会让 CH32 会话残留）。
             * 断链修复（2026-09-13）：ota_p4_start 检查启动返回值（未 init_ota 会直接失败）；
             * 结果由状态回调/守护任务用同一 code 回 confirm（成功 ok / 失败 no）。 */
            if (mcu_ota_busy()) {
                ESP_LOGW("MQTT", "CH32 升级会话进行中，拒绝 P4 自升级（url=%s）", url);
                mcu_confirm_publish(code, "no");
            } else if (!ota_p4_start(url, fw, code)) {
                mcu_confirm_publish(code, "no");
            }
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
    else if (strcmp(tp, "temp") == 0) send_temp_to_debug();
    else if (strcmp(tp, "capture") == 0) {
        /* 拍照指令（App 按钮 / 网页 / 云端调试入口）：count 可选 1-9, **缺省 1 张**（App 单拍）；
         * 正式链路为 CH32 UART {"type":"capture"}（MCU 触发固定连拍 3 张, 见 mcu_uplink_consumer）。
         * 无人观看时抓拍 → JPEG → photo 事件 + 分片回传 + COS 直传。
         * 2026-09-13 起：云端下发带 code → **回执**（受理 ok；恰好有人观看/忙 → no），
         * 与 clean/config 同一 confirm 对账链；无 code（PC/调试）只执行不回执。 */
        cJSON *cc = cJSON_GetObjectItem(json, "count");
        int cnt = (cc && cJSON_IsNumber(cc)) ? (int) cc->valuedouble : 1;
        if (cnt < 1) cnt = 1;
        if (cnt > 9) cnt = 9;
        cJSON *ci = cJSON_GetObjectItem(json, "code");
        const char *code = (ci && ci->valuestring) ? ci->valuestring : "";
        bool accepted = camera_capture_burst(cnt, 1000);
        ESP_LOGI("MQTT", "收到拍照指令: 连拍 %d 张, 受理=%d (code=%s)", cnt, accepted ? 1 : 0, code);
        if (code[0]) {
            mcu_confirm_publish(code, accepted ? "ok" : "no");
        }
    }
    else if (strcmp(tp, "night") == 0) {
        /* 夜视开关（2026-09-25 从信令通道迁入; 对应后端 /api/device/night）:
         *   {"type":"night","enable":true|false[,"force":true],"code":"C..."}
         *   enable=true          -> 启用自动夜视（按环境光自动切 黑白+红外 / 彩色）
         *   enable=true + force  -> 强制夜视（不测光, 红外常开 + 固定黑白）
         *   enable=false         -> 关闭夜视（红外灯灭 + 立即恢复彩色）
         * 带 code 时回 confirm ok/no（与 clean/mode/config/capture 同一可靠性模型）*/
        cJSON *en = cJSON_GetObjectItem(json, "enable");
        cJSON *fo = cJSON_GetObjectItem(json, "force");
        cJSON *ci = cJSON_GetObjectItem(json, "code");
        const char *code = (ci && ci->valuestring) ? ci->valuestring : "";
        bool on = false, force_on = false;
        if (en) {
            on = cJSON_IsBool(en) ? cJSON_IsTrue(en) : (cJSON_IsNumber(en) && en->valueint != 0);
        }
        if (fo) {
            force_on = cJSON_IsBool(fo) ? cJSON_IsTrue(fo) : (cJSON_IsNumber(fo) && fo->valueint != 0);
        }
        const bool ok = (night_mode_set(on, force_on) == 0);
        ESP_LOGI("MQTT", "收到夜视指令: enable=%d force=%d 受理=%d (code=%s)",
                 on ? 1 : 0, force_on ? 1 : 0, ok ? 1 : 0, code);
        if (code[0]) {
            mcu_confirm_publish(code, ok ? "ok" : "no");
        }
    }
    else if (strcmp(tp, "tempkey") == 0) {
        /* 服务端下发的 COS 临时密钥（设备上行 {"type":"tempkey"} 的响应, device/{no}/cmd） */
        if (cos_upload_on_tempkey(json)) {
            ESP_LOGI("MQTT", "COS 临时密钥已更新");
        }
    }
    else if (strcmp(tp, "DeleteDevice") == 0) factory_reset_and_restart();
    else if (strcmp(tp, "RestartDevice") == 0) esp_restart();
    else if (strcmp(tp, "timezone") == 0) {
        cJSON *tz = cJSON_GetObjectItem(json, "data");
        if (tz && tz->valuestring) sync_time_set_timezone(tz->valuestring);
    }
    else if (strcmp(tp, "config") == 0 || strcmp(tp, "mode") == 0 || strcmp(tp, "clean") == 0 ||
             strcmp(tp, "cancel_delay") == 0) {
        /* 设备控制指令（config / mode / clean / cancel_delay=AI无猫取消延时等待）：
         * 转发给下位机 MCU (UART1)。
         * §5-A（v1）：不再“转发成功即回 ok”——改为登记待对账，等 MCU 真回执：
         *   ① MCU confirm(code) 到达（CH32 承诺 ≤3s）→ 原样上云（ok/no 皆 MCU 真实结果）；
         *   ② 3.5s 内未等到（MCU 睡眠态静默/串口异常）→ 静默超时，不代 MCU 回 ok
         *      （2026-10-25 定稿，对齐 S3 v3.30：App 侧 8s 超时如实提示，杜绝假成功）。 */
        /* ⚠️ 时序（防重复回执）：**先登记待对账、再发送**。
         * 若反过来（先发后登记），极端调度下 MCU 回执可能先到 → pending 里还没这个 code
         * → 回执被当“未配对”上云，3.5s 后超时扫描又补发一条 ok（重复，且可能覆盖真实的 no）。 */
        cJSON *code = cJSON_GetObjectItem(json, "code");
        const char *cd = (code && code->valuestring) ? code->valuestring : "";
        if (cd[0]) mcu_confirm_expect(cd);

        bool sent = false;
        char *js = cJSON_PrintUnformatted(json);
        if (js) {
            /* 下行统一走 mcu_link 通道门（唯一写者，帧原子；会话独占时被拒） */
            sent = mcu_link_send_json(js);
            ESP_LOGD("MQTT", "%s -> MCU: %s", tp, js);
            cJSON_free(js);
        }
        if (!sent) {
            if (cd[0]) mcu_confirm_cancel(cd);              /* 未发出：撤销登记，直接回 no */
            publish_config_confirm(json, "no");
        } else if (!cd[0]) {
            publish_config_confirm(json, "ok");            /* 无 code 无法对账：保持原有立即回 ok */
        }
        /* 清扫指令已送出 → 记「作业中」（老版本 CH32 不上报 run_status 时的兜底，
         * 新版本会随 run_status=1 上报纠正；见 main/mcu_work.c） */
        if (sent && strcmp(tp, "clean") == 0) {
            mcu_work_clean_sent();
        }
    }
    cJSON_Delete(json);
}
