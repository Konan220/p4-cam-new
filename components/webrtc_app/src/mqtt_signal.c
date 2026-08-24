/**
 * @file mqtt_signal.c
 * @brief MQTT 信令 — 官方 esp_peer_signaling_impl_t 接口实现 (复用 mqttClient 组件)
 *
 * 协议 (与 web/index.html 兼容):
 *   设备订阅  device/{room}/cmd   收: {"type":"join"} / {"type":"answer","sdp":...} / {"type":"candidate","candidate":...}
 *   设备发布  device/{room}/event  发: {"type":"offer","sdp":...} / {"type":"candidate","candidate":...} / {"type":"bye"}
 *   (2026-08-24 由 webrtc/{room}/to_dev + to_web 统一迁移到 device/{room}/cmd + event)
 *
 * 说明 (不再自建 MQTT 连接):
 *   复用 mqttClient 组件的唯一连接 (broker 由 MQTT_BROKER_URI 配置, 当前 1.15.105.86).
 *   - 连接事件由 main 的 mqtt_event_handler_cb 转发 -> mqtt_signal_on_connected()
 *   - 收包由 mqtt_event_handler_cb 按消息 type 路由 (join/answer/candidate/bye/night/led
 *     -> mqtt_signal_on_data(), 其余业务 -> analysis_mqtt_data())
 *   - 发包用 mqtt_client_publish_async (不阻塞 esp_peer 回调上下文)
 *   - start() 时若 mqttClient 已连接则立即订阅 + 上报 ICE/信令已连接
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "cJSON.h"
#include "esp_peer_signaling.h"
#include "mqtt_signal.h"
#include "mqttClient.h"
#include "night_mode.h"

#define TAG "MQTT_SIG"

/* 消息 topic 长度上限 */
#define TOPIC_LEN       128

typedef struct {
    esp_peer_signaling_cfg_t cfg;       /* 官方配置 (含回调) */
    char room_id[64];                   /* 房间号 */
    char sub_topic[TOPIC_LEN];          /* device/{room}/cmd */
    char pub_topic[TOPIC_LEN];          /* device/{room}/event */
    bool ice_notified;                  /* ICE 信息已上报 */
} mqtt_sig_t;

static mqtt_sig_t *s_sig = NULL;        /* 单实例 (本项目仅一个 WebRTC 信令) */

/* ==================== 消息转发 (esp_peer -> MQTT) ==================== */
static void mqtt_sig_pub(mqtt_sig_t *sig, const char *json)
{
    if (sig == NULL || json == NULL) {
        return;
    }
    /* 异步发布: 不阻塞 esp_peer 回调上下文 (mqttClient 内部排队, 未连接时丢弃) */
    if (!mqtt_client_publish_async(sig->pub_topic, json, 1, 0)) {
        ESP_LOGW(TAG, "MQTT publish failed/queued drop: %s", json);
    }
}

/* send_msg: 把 esp_peer 要发的信令消息转成 MQTT JSON 发出 */
static int mqtt_sig_send_msg(esp_peer_signaling_handle_t h, esp_peer_signaling_msg_t *msg)
{
    mqtt_sig_t *sig = (mqtt_sig_t *)h;
    if (sig == NULL || msg == NULL) {
        return -1;
    }
    char *json = NULL;
    switch (msg->type) {
    case ESP_PEER_SIGNALING_MSG_SDP: {
        /* 设备侧是 offer (浏览器是 answer), 原样转发 SDP */
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", "offer");
        cJSON_AddStringToObject(root, "sdp", (const char *)msg->data);
        json = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        break;
    }
    case ESP_PEER_SIGNALING_MSG_CANDIDATE: {
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", "candidate");
        cJSON_AddStringToObject(root, "candidate", (const char *)msg->data);
        json = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        break;
    }
    case ESP_PEER_SIGNALING_MSG_BYE: {
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", "bye");
        json = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        break;
    }
    default:
        break;
    }
    if (json) {
        mqtt_sig_pub(sig, json);
        free(json);
        json = NULL;
    }
    return 0;
}

/* ==================== MQTT 连接/收包入口 (由 main 的 mqtt_event_handler_cb 转发) ==================== */

/* MQTT 已连接: 订阅 device/{room}/cmd + 上报 ICE/信令已连接.
 * 两个触发时机: ①main 的 mqtt_event_handler_cb 转发 mqtt_signal_on_connected()
 * ②mqtt_sig_start 时 mqttClient 若已连接 (GOT_IP 先启 mqtt 后建 webrtc) 主动补触发 */
static void mqtt_signal_connected_notify(void)
{
    mqtt_sig_t *sig = s_sig;
    if (sig == NULL) {
        return;
    }
    mqtt_client_subscribe(sig->sub_topic, 1);
    if (!sig->ice_notified) {
        sig->ice_notified = true;
        /* 上报 ICE 信息 (STUN/TURN 由应用层 server_lists 提供, 这里 stun_url=NULL)
         * + 信令已连接, esp_webrtc 才能 enable_peer_connection */
        esp_peer_signaling_ice_info_t ice_info = {
            .server_info = { .stun_url = NULL, .user = NULL, .psw = NULL },
            .is_initiator = true,
        };
        if (sig->cfg.on_ice_info) sig->cfg.on_ice_info(&ice_info, sig->cfg.ctx);
        if (sig->cfg.on_connected) sig->cfg.on_connected(sig->cfg.ctx);
    }
}

void mqtt_signal_on_connected(void)
{
    mqtt_signal_connected_notify();
}

/* 收到发往 device/{room}/cmd 的信令消息 (由 main 的 mqtt_event_handler_cb 按 type 路由) */
void mqtt_signal_on_data(const char *topic, const char *data)
{
    mqtt_sig_t *sig = s_sig;
    if (sig == NULL || data == NULL) {
        return;
    }
    /* 信令消息含完整 SDP/ICE, 降为 DEBUG 避免刷屏 */
    ESP_LOGD(TAG, "[MQTT] recv %s: %s", topic ? topic : "device/{room}/cmd", data);
    cJSON *root = cJSON_Parse(data);
    if (!root) {
        ESP_LOGW(TAG, "MQTT JSON parse failed");
        return;
    }
    cJSON *type = cJSON_GetObjectItem(root, "type");
    if (type && type->valuestring) {
        if (strcmp(type->valuestring, "join") == 0) {
            /* 浏览器 join -> CUSTOMIZED("join") */
            esp_peer_signaling_msg_t m = {
                .type = ESP_PEER_SIGNALING_MSG_CUSTOMIZED,
                .data = (uint8_t *)"join",
                .size = 4,
            };
            if (sig->cfg.on_msg) sig->cfg.on_msg(&m, sig->cfg.ctx);
        } else if (strcmp(type->valuestring, "answer") == 0) {
            cJSON *sdp = cJSON_GetObjectItem(root, "sdp");
            if (sdp && sdp->valuestring) {
                esp_peer_signaling_msg_t m = {
                    .type = ESP_PEER_SIGNALING_MSG_SDP,
                    .data = (uint8_t *)sdp->valuestring,
                    .size = (int)strlen(sdp->valuestring),
                };
                if (sig->cfg.on_msg) sig->cfg.on_msg(&m, sig->cfg.ctx);
            }
        } else if (strcmp(type->valuestring, "candidate") == 0) {
            cJSON *cand = cJSON_GetObjectItem(root, "candidate");
            if (cand && cand->valuestring) {
                esp_peer_signaling_msg_t m = {
                    .type = ESP_PEER_SIGNALING_MSG_CANDIDATE,
                    .data = (uint8_t *)cand->valuestring,
                    .size = (int)strlen(cand->valuestring),
                };
                if (sig->cfg.on_msg) sig->cfg.on_msg(&m, sig->cfg.ctx);
            }
        } else if (strcmp(type->valuestring, "night") == 0) {
            /* 夜视模式: {"type":"night","enable":true|false} -> 补光灯 + ISP 增强 */
            cJSON *enable = cJSON_GetObjectItem(root, "enable");
            bool on = false;
            if (enable) {
                if (cJSON_IsBool(enable)) {
                    on = cJSON_IsTrue(enable);
                } else if (cJSON_IsNumber(enable)) {
                    on = (enable->valueint != 0);
                }
            }
            night_mode_set(on);
        } else if (strcmp(type->valuestring, "led") == 0) {
            /* 独立 LED 灯开关: {"type":"led","enable":true|false} -> 仅控制补光灯 GPIO23 */
            cJSON *enable = cJSON_GetObjectItem(root, "enable");
            bool on = false;
            if (enable) {
                if (cJSON_IsBool(enable)) {
                    on = cJSON_IsTrue(enable);
                } else if (cJSON_IsNumber(enable)) {
                    on = (enable->valueint != 0);
                }
            }
            night_mode_set_led(on);
        } else if (strcmp(type->valuestring, "bye") == 0) {
            /* 浏览器断开 (对齐 demo webrtc_adapter_handle_bye):
             * {"type":"bye"} -> CUSTOMIZED("bye"), 上层异步断开清理.
             * 浏览器 LWT (断线/刷新/关闭) 也会自动发 bye, 设备端及时清理,
             * 避免旧连接残留导致后续 join 重建复用旧 pc/SRTP 密钥 -> 绿屏. */
            esp_peer_signaling_msg_t m = {
                .type = ESP_PEER_SIGNALING_MSG_CUSTOMIZED,
                .data = (uint8_t *)"bye",
                .size = 3,
            };
            if (sig->cfg.on_msg) sig->cfg.on_msg(&m, sig->cfg.ctx);
        }
    }
    cJSON_Delete(root);
}

/* ==================== 信令接口实现 ==================== */
static int mqtt_sig_start(esp_peer_signaling_cfg_t *cfg, esp_peer_signaling_handle_t *h)
{
    if (cfg == NULL || h == NULL) {
        return -1;
    }
    /* 防御: 重复 start 时释放旧实例 (esp_webrtc_start 已防重, 正常不会走到) */
    if (s_sig != NULL) {
        ESP_LOGW(TAG, "Signal already started, replacing old instance");
        free(s_sig);
        s_sig = NULL;
    }
    mqtt_sig_t *sig = calloc(1, sizeof(mqtt_sig_t));
    if (sig == NULL) {
        return -1;
    }
    sig->cfg = *cfg;
    /* 从 extra_cfg 读 room_id */
    if (cfg->extra_cfg && cfg->extra_size >= sizeof(mqtt_signal_cfg_t)) {
        mqtt_signal_cfg_t *sc = (mqtt_signal_cfg_t *)cfg->extra_cfg;
        strncpy(sig->room_id, sc->room_id, sizeof(sig->room_id) - 1);
    } else {
        strncpy(sig->room_id, "default", sizeof(sig->room_id) - 1);
    }
    snprintf(sig->sub_topic, sizeof(sig->sub_topic), "device/%s/cmd", sig->room_id);
    snprintf(sig->pub_topic, sizeof(sig->pub_topic), "device/%s/event", sig->room_id);
    s_sig = sig;
    /* mqttClient 可能已连接 (GOT_IP 先启动 mqtt, 后建 webrtc): 主动补触发 */
    if (mqtt_client_is_connected()) {
        mqtt_signal_connected_notify();
    }
    *h = sig;
    return 0;
}

static int mqtt_sig_stop(esp_peer_signaling_handle_t h)
{
    mqtt_sig_t *sig = (mqtt_sig_t *)h;
    if (sig == NULL) {
        return -1;
    }
    if (s_sig == sig) {
        s_sig = NULL;
    }
    free(sig);
    return 0;
}

static const esp_peer_signaling_impl_t s_mqtt_impl = {
    .start = mqtt_sig_start,
    .send_msg = mqtt_sig_send_msg,
    .stop = mqtt_sig_stop,
};

const esp_peer_signaling_impl_t *mqtt_signaling_get_impl(void)
{
    return &s_mqtt_impl;
}
