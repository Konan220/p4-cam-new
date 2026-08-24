/*
 * mqtt_adapter.c - MQTT 客户端封装（基于 Eclipse Paho embedded-c）
 *
 * 职责：
 *   - 维持与旧自研协议栈一致的对外接口
 *       (mqtt_adapter_start/stop/publish_event/publish_uart/is_connected)
 *   - 后台线程管理连接：连接 → 订阅 command/uart 主题 → Yield 驱动收发
 *   - 断线自动重连（Paho 内部 keepalive + 本层重连逻辑）
 *
 * 平台实现见 paho_platform.c（Timer 用 CLOCK_MONOTONIC，避免 NTP 校时
 * 导致墙上时钟跳变、MQTT 保活误判）。
 */
#define _GNU_SOURCE

#include "mqtt/mqtt_adapter.h"
#include "core/commands.h"
#include "core/log.h"
#include "core/services.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/prctl.h>

#include "MQTTClient.h"
#include "MQTTConnect.h"
#include "MQTTPublish.h"
#include "MQTTSubscribe.h"
#include "paho_platform.h"

#define TAG "MQTT"

/* 对外使用的 QoS（设备端订阅/发布均为 QoS 0，与 broker 交互最简单可靠） */
#define APP_MQTT_QOS QOS0

/* 发送/接收缓冲：事件 JSON 可能较大（含 SDP/candidate），给足空间。
 * ⚠️ 必须 >= 单条 MQTT 消息上限：Paho readPacket 在包 > readbuf 时返回
 * BUFFER_OVERFLOW，MQTTYield 会把它当断线 → 主动重连。Chrome 的 offer
 * SDP（1080p/多 codec/ICE candidates）常见 15-40KB，小缓冲会触发
 * "首次播放即断线"（net_errno=0 so_error=0）。128KB 覆盖超大 SDP。 */
#define MQTT_SENDBUF_SIZE (128 * 1024)
#define MQTT_READBUF_SIZE (128 * 1024)

/* 连接/重连参数
 * keepalive 60s: PINGREQ 每 60s 发一次, broker 1.5 倍(90s)内未收包才判死,
 * 显著降低偶发 PINGRESP 延迟导致的误断; 原 30s 偏激进。 */
#define MQTT_KEEPALIVE_SEC 60
#define MQTT_COMMAND_TIMEOUT_MS 10000
#define MQTT_RECONNECT_DELAY_SEC 3
#define MQTT_RECONNECT_DELAY_MAX 30   /* 指数退避封顶 */
#define MQTT_NET_WAIT_SEC 10          /* 无网络时的轮询间隔 */
#define MQTT_YIELD_MS 20   /* yield 周期：越短则 yield 持锁时间越短，
                            * 命令处理线程 publish 事件等锁越快（批量 candidate 场景关键） */

/* 命令处理队列：handler 只入队立即返回，由独立线程处理。
 * 此前命令在 yield 线程内同步处理（offer 处理可达数百 ms），导致
 * QoS1 的 PUBACK 延迟 → broker 重发风暴、PINGREQ 无法及时发出 → broker 判死断开。
 * 批量 candidate 涌入时需足够容量（ICE 一次可发 30+ 候选）。 */
#define MQTT_CMD_QUEUE_MAX 64

/* 发送队列：所有 publish 入队，由 yield 线程在锁内统一 flush。
 * 命令处理线程入队只拿 tx_lock（微秒级），不再被 yield 持锁(g_mqtt.lock)阻塞，
 * 消除批量 candidate 等场景下事件发布导致的命令处理积压。 */
#define TX_QUEUE_MAX 32

typedef struct {
    char *topic;
    char *payload;
    int   len;
    int   qos;
} tx_item_t;

typedef struct {
    char *data;
    int   is_uart;   /* 1=uart 下行，0=JSON 命令 */
} cmd_item_t;

/* QoS1 重发去重窗口：最近处理过的 packet_id 个数（Paho embedded-c 无内置去重，
 * 重复 offer 会重复建 WebRTC 会话 → 16002 端口冲突；重复 candidate 重复 addIceCandidate）。 */
#define DUP_HISTORY_MAX 32

typedef struct {
    app_context_t *ctx;
    pthread_t thread;
    pthread_mutex_t lock;
    int running;

    /* Paho 客户端与网络层 */
    Network network;
    MQTTClient client;
    unsigned char sendbuf[MQTT_SENDBUF_SIZE];
    unsigned char readbuf[MQTT_READBUF_SIZE];

    int connected;

    char command_topic[160];
    char event_topic[160];
    char uart_down_topic[160];
    char uart_up_topic[160];

    long long last_cmd_ms;   /* 最近一条命令的单调时钟时间戳（诊断断开用） */

    /* 命令处理队列 + 独立线程 */
    pthread_t cmd_thread;
    int cmd_thread_running;
    void *cmd_queue[MQTT_CMD_QUEUE_MAX];   /* cmd_item_t* */
    int cmd_q_head, cmd_q_tail, cmd_q_count;
    pthread_mutex_t cmd_lock;
    pthread_cond_t cmd_cond;

    /* 发送队列：publish 入队，yield 线程持锁 flush */
    void *tx_queue[TX_QUEUE_MAX];          /* tx_item_t* */
    int tx_q_head, tx_q_tail, tx_q_count;
    pthread_mutex_t tx_lock;

    /* QoS1 重发去重（packet_id 窗口，重连后清零） */
    unsigned short dup_history[DUP_HISTORY_MAX];
    int dup_count;
} mqtt_state_t;

static mqtt_state_t g_mqtt;

/* 单调时钟毫秒（诊断断开原因：命令处理耗时/keepalive 超时等） */
static long long now_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void refresh_topics_locked(void)
{
    const char *device_id = g_mqtt.ctx && g_mqtt.ctx->config.device_id[0]
        ? g_mqtt.ctx->config.device_id : "camera_app";
    snprintf(g_mqtt.command_topic, sizeof(g_mqtt.command_topic), "device/%s/command", device_id);
    snprintf(g_mqtt.event_topic,    sizeof(g_mqtt.event_topic),    "device/%s/event",    device_id);
    snprintf(g_mqtt.uart_down_topic, sizeof(g_mqtt.uart_down_topic), "device/%s/uart/down", device_id);
    snprintf(g_mqtt.uart_up_topic,   sizeof(g_mqtt.uart_up_topic),   "device/%s/uart/up",   device_id);
}

static int topics_match_current_device_locked(void)
{
    char expected[160];
    const char *device_id = g_mqtt.ctx && g_mqtt.ctx->config.device_id[0]
        ? g_mqtt.ctx->config.device_id : "camera_app";
    snprintf(expected, sizeof(expected), "device/%s/command", device_id);
    return strcmp(expected, g_mqtt.command_topic) == 0;
}

/* ---------- 命令处理队列（独立线程，避免阻塞 MQTT yield） ---------- */
static int cmd_queue_push(const char *data, int len, int is_uart);

/* QoS1 重发去重：检查并记录 packet_id。
 * 返回 1=已处理过（应过滤），0=新消息（记录并放行）。 */
static int dup_check(unsigned short id)
{
    int i;
    if (id == 0) return 0;
    for (i = 0; i < g_mqtt.dup_count; i++) {
        if (g_mqtt.dup_history[i] == id) return 1;
    }
    if (g_mqtt.dup_count < DUP_HISTORY_MAX) {
        g_mqtt.dup_history[g_mqtt.dup_count++] = id;
    } else {
        memmove(&g_mqtt.dup_history[0], &g_mqtt.dup_history[1],
                (DUP_HISTORY_MAX - 1) * sizeof(unsigned short));
        g_mqtt.dup_history[DUP_HISTORY_MAX - 1] = id;
    }
    return 0;
}

/* ---------- Paho 消息回调（broker 下发） ---------- */

static void command_message_handler(MessageData *md)
{
    char topic[192];
    int topic_len = (int)md->topicName->lenstring.len;
    if (topic_len >= (int)sizeof(topic)) topic_len = (int)sizeof(topic) - 1;
    memcpy(topic, md->topicName->lenstring.data, (size_t)topic_len);
    topic[topic_len] = '\0';

    if (!md->message || !md->message->payload) {
        LOG_WARN(TAG, "收到空消息 主题=%s", topic);
        return;
    }

    LOG_INFO(TAG, "收到 broker 消息 主题=%s 长度=%u",
             topic, (unsigned)md->message->payloadlen);

    g_mqtt.last_cmd_ms = now_mono_ms();   /* 记录最后命令时间，便于诊断断开 */

    /* QoS1 重发过滤：同一 packet_id 只入队一次（Paho 无内置去重） */
    if (md->message->qos == QOS1 && md->message->id > 0 && dup_check(md->message->id)) {
        LOG_DEBUG(TAG, "过滤 QoS1 重发 packet_id=%u dup=%d 长度=%u",
                  md->message->id, md->message->dup, md->message->payloadlen);
        return;
    }

    /* 命令入队，由独立线程处理（不阻塞 MQTT yield，避免 PUBACK/PINGREQ 延迟） */
    if (g_mqtt.ctx && strcmp(topic, g_mqtt.uart_down_topic) == 0)
        cmd_queue_push((const char *)md->message->payload, md->message->payloadlen, 1);
    else
        cmd_queue_push((const char *)md->message->payload, md->message->payloadlen, 0);
}

/* ---------- 命令处理队列（独立线程，避免阻塞 MQTT yield） ---------- */

static void cmd_queue_destroy_all(void)
{
    pthread_mutex_lock(&g_mqtt.cmd_lock);
    while (g_mqtt.cmd_q_count > 0) {
        cmd_item_t *it = (cmd_item_t *)g_mqtt.cmd_queue[g_mqtt.cmd_q_head];
        g_mqtt.cmd_q_head = (g_mqtt.cmd_q_head + 1) % MQTT_CMD_QUEUE_MAX;
        g_mqtt.cmd_q_count--;
        if (it) { free(it->data); free(it); }
    }
    pthread_mutex_unlock(&g_mqtt.cmd_lock);
}

static int cmd_queue_push(const char *data, int len, int is_uart)
{
    cmd_item_t *it;
    int ok = 0;

    if (!data || len < 0) return -1;
    it = (cmd_item_t *)malloc(sizeof(*it));
    if (!it) return -1;
    it->data = (char *)malloc((size_t)len + 1);
    if (!it->data) { free(it); return -1; }
    memcpy(it->data, data, (size_t)len);
    it->data[len] = '\0';
    it->is_uart = is_uart;

    pthread_mutex_lock(&g_mqtt.cmd_lock);
    if (g_mqtt.cmd_q_count < MQTT_CMD_QUEUE_MAX) {
        g_mqtt.cmd_queue[g_mqtt.cmd_q_tail] = it;
        g_mqtt.cmd_q_tail = (g_mqtt.cmd_q_tail + 1) % MQTT_CMD_QUEUE_MAX;
        g_mqtt.cmd_q_count++;
        ok = 1;
    }
    pthread_mutex_unlock(&g_mqtt.cmd_lock);

    if (ok) {
        pthread_cond_signal(&g_mqtt.cmd_cond);
        return 0;
    }
    LOG_WARN(TAG, "命令队列满(%d)，丢弃一条命令", MQTT_CMD_QUEUE_MAX);
    free(it->data);
    free(it);
    return -1;
}

static void *cmd_thread(void *arg)
{
    (void)arg;
    prctl(PR_SET_NAME, "mqtt-cmd");
    while (g_mqtt.cmd_thread_running) {
        cmd_item_t *it = NULL;

        pthread_mutex_lock(&g_mqtt.cmd_lock);
        while (g_mqtt.cmd_q_count == 0 && g_mqtt.cmd_thread_running)
            pthread_cond_wait(&g_mqtt.cmd_cond, &g_mqtt.cmd_lock);
        if (!g_mqtt.cmd_thread_running) {
            pthread_mutex_unlock(&g_mqtt.cmd_lock);
            break;
        }
        it = (cmd_item_t *)g_mqtt.cmd_queue[g_mqtt.cmd_q_head];
        g_mqtt.cmd_q_head = (g_mqtt.cmd_q_head + 1) % MQTT_CMD_QUEUE_MAX;
        g_mqtt.cmd_q_count--;
        pthread_mutex_unlock(&g_mqtt.cmd_lock);

        if (it) {
            if (it->is_uart)
                platform_service_handle_uart_down(g_mqtt.ctx,
                    (const unsigned char *)it->data, strlen(it->data));
            else
                app_command_handle_json(g_mqtt.ctx, it->data);
            free(it->data);
            free(it);
        }
    }
    return NULL;
}

static void uart_message_handler(MessageData *md)
{
    command_message_handler(md);
}

/* ---------- 对外发布（双队列：入队 → yield 持锁统一 flush） ---------- */

static void tx_queue_destroy_all(void)
{
    pthread_mutex_lock(&g_mqtt.tx_lock);
    while (g_mqtt.tx_q_count > 0) {
        tx_item_t *it = (tx_item_t *)g_mqtt.tx_queue[g_mqtt.tx_q_head];
        g_mqtt.tx_q_head = (g_mqtt.tx_q_head + 1) % TX_QUEUE_MAX;
        g_mqtt.tx_q_count--;
        if (it) { free(it->topic); free(it->payload); free(it); }
    }
    pthread_mutex_unlock(&g_mqtt.tx_lock);
}

/* yield 线程持 g_mqtt.lock 时统一发送待发事件（Paho 非线程安全 → 只在锁内 MQTTPublish）。
 * 限制每轮发送条数：offer/candidate 处理期间大量事件时，避免一次 flush 持锁过久
 * 导致下一轮 readPacket/PUBACK 延迟，被 EMQX 判死断开（实机首次播放即断，net_errno=0）。
 * 剩余事件下一轮 yield 继续发。 */
#define TX_FLUSH_MAX_PER_YIELD 16

static void flush_tx_queue(void)
{
    int budget = TX_FLUSH_MAX_PER_YIELD;
    while (budget-- > 0) {
        tx_item_t *it = NULL;
        MQTTMessage msg;
        int rc;

        pthread_mutex_lock(&g_mqtt.tx_lock);
        if (g_mqtt.tx_q_count > 0) {
            it = (tx_item_t *)g_mqtt.tx_queue[g_mqtt.tx_q_head];
            g_mqtt.tx_q_head = (g_mqtt.tx_q_head + 1) % TX_QUEUE_MAX;
            g_mqtt.tx_q_count--;
        }
        pthread_mutex_unlock(&g_mqtt.tx_lock);
        if (!it) break;

        if (!g_mqtt.connected) {
            free(it->topic); free(it->payload); free(it);
            continue;
        }
        memset(&msg, 0, sizeof(msg));
        msg.qos = it->qos;
        msg.payload = (void *)it->payload;
        msg.payloadlen = (size_t)it->len;
        rc = MQTTPublish(&g_mqtt.client, it->topic, &msg);
        if (rc != SUCCESS) {
            LOG_WARN(TAG, "flush 发送失败 rc=%d 主题=%s，丢弃该条（其余保留）", rc, it->topic);
            free(it->topic); free(it->payload); free(it);
            /* 只丢当前条：BUFFER_OVERFLOW 仅影响超大消息，小事件仍可继续发；
             * 真正的断线由下一轮 MQTTYield 发现并重连。清空整个队列会让一个
             * answer 失败连带丢弃所有 candidate，放大故障。 */
            continue;
        }
        free(it->topic);
        free(it->payload);
        free(it);
    }
}

static int publish_topic_qos(const char *topic, const unsigned char *payload, size_t len, int qos)
{
    tx_item_t *it;
    int ok = 0;

    if (!topic || !payload || len == 0) return -1;
    if (!g_mqtt.connected) return -1;

    it = (tx_item_t *)malloc(sizeof(*it));
    if (!it) return -1;
    it->topic = (char *)malloc(strlen(topic) + 1);
    it->payload = (char *)malloc(len + 1);
    if (!it->topic || !it->payload) {
        free(it->topic); free(it->payload); free(it);
        return -1;
    }
    strcpy(it->topic, topic);
    memcpy(it->payload, payload, len);
    it->payload[len] = '\0';
    it->len = (int)len;
    it->qos = qos;

    pthread_mutex_lock(&g_mqtt.tx_lock);
    if (g_mqtt.tx_q_count < TX_QUEUE_MAX) {
        g_mqtt.tx_queue[g_mqtt.tx_q_tail] = it;
        g_mqtt.tx_q_tail = (g_mqtt.tx_q_tail + 1) % TX_QUEUE_MAX;
        g_mqtt.tx_q_count++;
        ok = 1;
    }
    pthread_mutex_unlock(&g_mqtt.tx_lock);

    if (ok) return 0;
    LOG_WARN(TAG, "发送队列满(%d)，丢弃事件", TX_QUEUE_MAX);
    free(it->topic); free(it->payload); free(it);
    return -1;
}

static int publish_topic(const char *topic, const unsigned char *payload, size_t len)
{
    return publish_topic_qos(topic, payload, len, APP_MQTT_QOS);
}

int mqtt_adapter_publish_event(const char *json)
{
    if (!json || !json[0]) return -1;
    return publish_topic(g_mqtt.event_topic, (const unsigned char *)json, strlen(json));
}

int mqtt_adapter_publish_event_qos(const char *json, int qos)
{
    if (!json || !json[0]) return -1;
    return publish_topic_qos(g_mqtt.event_topic, (const unsigned char *)json, strlen(json), qos);
}

int mqtt_adapter_publish_uart(const unsigned char *data, size_t len)
{
    if (!data || len == 0) return -1;
    return publish_topic(g_mqtt.uart_up_topic, data, len);
}

int mqtt_adapter_is_connected(void)
{
    int connected;
    pthread_mutex_lock(&g_mqtt.lock);
    connected = g_mqtt.connected;
    pthread_mutex_unlock(&g_mqtt.lock);
    return connected;
}

/* ---------- 网络可用性检测 ----------
 * 通过 /proc/net/route 判断是否存在默认路由（0.0.0.0）。
 * WiFi 掉线/断网时 MQTT 连不上，若不加检测会每 3s 疯狂重试刷屏。
 * 返回 1 = 有默认路由（网络可用），0 = 无（离线）。 */
static int network_available(void)
{
    FILE *fp = fopen("/proc/net/route", "r");
    char line[256];
    int has_route = 0;
    if (!fp) return 1;   /* 读取失败则乐观放行 */
    while (fgets(line, sizeof(line), fp)) {
        char iface[32] = {0};
        unsigned long dest = 0, gw = 0, mask = 0;
        /* 格式: Iface Destination Gateway Flags RefCnt Use Metric Mask ... */
        if (sscanf(line, "%31s %lx %lx %*s %*s %*s %*s %lx",
                   iface, &dest, &gw, &mask) == 4) {
            /* 默认路由: Destination=0.0.0.0（且 mask=0 或 gw 非 0） */
            if (dest == 0) { has_route = 1; break; }
        }
    }
    fclose(fp);
    return has_route;
}

/* ---------- 连接/订阅 ---------- */

static int mqtt_connect_and_subscribe(void)
{
    MQTTPacket_connectData opts = MQTTPacket_connectData_initializer;
    const char *device_id;
    int rc;

    NetworkDisconnect(&g_mqtt.network);
    if (NetworkConnect(&g_mqtt.network, g_mqtt.ctx->config.mqtt_host,
                       g_mqtt.ctx->config.mqtt_port) != 0) {
        if (g_mqtt.network.last_dns_timeout)
            LOG_WARN(TAG, "MQTT DNS 解析超时(>5s): %s", g_mqtt.ctx->config.mqtt_host);
        else if (g_mqtt.network.last_dns_gai)
            LOG_WARN(TAG, "MQTT DNS 解析失败 %s: %s",
                     g_mqtt.ctx->config.mqtt_host,
                     gai_strerror(g_mqtt.network.last_dns_gai));
        else if (g_mqtt.network.last_errno)
            LOG_WARN(TAG, "MQTT TCP 连接失败 %s:%d errno=%d (%s)",
                     g_mqtt.ctx->config.mqtt_host, g_mqtt.ctx->config.mqtt_port,
                     g_mqtt.network.last_errno,
                     strerror(g_mqtt.network.last_errno));
        LOG_WARN(TAG, "TCP 连接失败 %s:%d", g_mqtt.ctx->config.mqtt_host,
                 g_mqtt.ctx->config.mqtt_port);
        return -1;
    }

    MQTTClientInit(&g_mqtt.client, &g_mqtt.network, MQTT_COMMAND_TIMEOUT_MS,
                   g_mqtt.sendbuf, sizeof(g_mqtt.sendbuf),
                   g_mqtt.readbuf, sizeof(g_mqtt.readbuf));

    device_id = g_mqtt.ctx->config.device_id[0] ? g_mqtt.ctx->config.device_id : "camera_app";

    opts.keepAliveInterval = MQTT_KEEPALIVE_SEC;
    opts.cleansession = 1;
    opts.clientID.cstring = (char *)device_id;
    opts.username.cstring = (char *)device_id;   /* MQTT 认证: 用户名=device_id */
    opts.password.cstring = (char *)device_id;   /* 密码=device_id */
    opts.willFlag = 0;

    rc = MQTTConnect(&g_mqtt.client, &opts);
    if (rc != SUCCESS) {
        LOG_WARN(TAG, "MQTT 连接失败 rc=%d", rc);
        return -1;
    }

    /* 注册命令主题回调 */
    MQTTSetMessageHandler(&g_mqtt.client, g_mqtt.command_topic, command_message_handler);
    if (g_mqtt.ctx->config.uart_enabled)
        MQTTSetMessageHandler(&g_mqtt.client, g_mqtt.uart_down_topic, uart_message_handler);

    rc = MQTTSubscribe(&g_mqtt.client, g_mqtt.command_topic, QOS1, command_message_handler);
    if (rc != SUCCESS) {
        LOG_WARN(TAG, "订阅失败 %s rc=%d", g_mqtt.command_topic, rc);
        return -1;
    }
    if (g_mqtt.ctx->config.uart_enabled) {
        rc = MQTTSubscribe(&g_mqtt.client, g_mqtt.uart_down_topic, APP_MQTT_QOS, uart_message_handler);
        if (rc != SUCCESS) {
            LOG_WARN(TAG, "订阅失败 %s rc=%d", g_mqtt.uart_down_topic, rc);
            return -1;
        }
    }

    g_mqtt.connected = 1;
    g_mqtt.dup_count = 0;   /* 新连接：清空 QoS1 重发去重窗口（packet_id 每连接独立） */
    LOG_INFO(TAG, "已连接 %s:%d 主题=%s", g_mqtt.ctx->config.mqtt_host,
             g_mqtt.ctx->config.mqtt_port, g_mqtt.command_topic);

    /* 上报 info（固件版本），供后端更新 firmware_version */
    {
        char info_json[192];
        snprintf(info_json, sizeof(info_json),
                 "{\"type\":\"info\",\"version\":\"%s\"}",
                 g_mqtt.ctx->config.firmware_version);
        LOG_INFO(TAG, "MQTT 连接成功: 上报 info 事件 -> %s", info_json);
        publish_topic(g_mqtt.event_topic,
                      (const unsigned char *)info_json, strlen(info_json));
    }
    /* 上电初始化后上报灯光状态（对接文档 4.3：上电/update_config/物理按键时上报） */
    {
        char ls_json[96];
        snprintf(ls_json, sizeof(ls_json),
                 "{\"type\":\"light_status\",\"enabled\":%s}",
                 g_mqtt.ctx->config.autoir_enabled ? "true" : "false");
        LOG_INFO(TAG, "MQTT 连接成功: 上报 light_status -> %s", ls_json);
        publish_topic(g_mqtt.event_topic,
                      (const unsigned char *)ls_json, strlen(ls_json));
    }
    /* 触发扫码绑定：若 provision_extra.txt 有待绑定 prebind_code 则调绑定接口 */
    LOG_INFO(TAG, "MQTT 连接成功: 触发扫码绑定流程");
    platform_service_request_bind(g_mqtt.ctx, "mqtt_connected");

    return 0;
}

static void mqtt_disconnect_locked(void)
{
    if (g_mqtt.connected) {
        MQTTDisconnect(&g_mqtt.client);
        g_mqtt.connected = 0;
    }
    NetworkDisconnect(&g_mqtt.network);
}

/* ---------- 后台线程 ---------- */

static void *mqtt_thread(void *arg)
{
    (void)arg;
    prctl(PR_SET_NAME, "mqtt-yield");
    int fail_count = 0;       /* 连续连接失败次数（用于指数退避） */
    int net_wait_logged = 0;  /* 断网提示只打一次 */
    int yield_rc;
    long long connect_ms = 0; /* 当前连接建立时刻（诊断断开用） */

    while (g_mqtt.running && !g_mqtt.ctx->stop_requested) {
        if (!g_mqtt.connected) {
            /* 1) 网络不可用（WiFi 掉线/断网）：不做 TCP 尝试，等网络恢复，避免疯狂刷日志 */
            if (!network_available()) {
                if (!net_wait_logged) {
                    LOG_WARN(TAG, "网络不可用（无默认路由），等待网络恢复...");
                    net_wait_logged = 1;
                }
                sleep(MQTT_NET_WAIT_SEC);
                continue;
            }
            net_wait_logged = 0;

            /* 2) 网络可用但连接失败：指数退避（3→6→12→24→30 封顶） */
            if (mqtt_connect_and_subscribe() != 0) {
                fail_count++;
                int delay = MQTT_RECONNECT_DELAY_SEC;
                if (fail_count > 1) {
                    int d = MQTT_RECONNECT_DELAY_SEC, i;
                    for (i = 1; i < fail_count && i < 4; i++) d *= 2;
                    delay = d > MQTT_RECONNECT_DELAY_MAX ? MQTT_RECONNECT_DELAY_MAX : d;
                }
                /* 日志节流：前 3 次每次打，之后每 10 次打一次 */
                if (fail_count <= 3 || (fail_count % 10) == 0) {
                    LOG_WARN(TAG, "connect failed, retrying in %ds (try %d)", delay, fail_count);
                }
                sleep(delay);
                continue;
            }
            fail_count = 0;
            connect_ms = now_mono_ms();
            g_mqtt.last_cmd_ms = 0;
        }

        pthread_mutex_lock(&g_mqtt.lock);
        if (g_mqtt.connected && !topics_match_current_device_locked()) {
            mqtt_disconnect_locked();
            refresh_topics_locked();
        }
        pthread_mutex_unlock(&g_mqtt.lock);

        /* Paho 驱动：收发 + keepalive；返回 FAILURE 表示连接已断。
         * ⚠️ Paho MQTTClient 非线程安全：yield 与发布统一在锁内串行执行。
         * 双队列架构：命令处理线程发布只入队（不碰此锁），yield 持锁 flush 发送。 */
        pthread_mutex_lock(&g_mqtt.lock);
        yield_rc = MQTTYield(&g_mqtt.client, MQTT_YIELD_MS);
        if (yield_rc == SUCCESS && g_mqtt.connected)
            flush_tx_queue();          /* 持锁统一发送待发事件 */
        pthread_mutex_unlock(&g_mqtt.lock);

        if (yield_rc != SUCCESS) {
            long long now = now_mono_ms();
            int so_err = 0;
            socklen_t so_err_len = sizeof(so_err);
            if (g_mqtt.network.my_socket >= 0)
                getsockopt(g_mqtt.network.my_socket, SOL_SOCKET, SO_ERROR, &so_err, &so_err_len);
            LOG_WARN(TAG, "broker disconnected, reconnecting... "
                     "(uptime=%llds last_cmd=%lldms ago net_errno=%d so_error=%d "
                     "cmd_q=%d tx_q=%d connected=%d)",
                     connect_ms ? (now - connect_ms) / 1000 : 0,
                     g_mqtt.last_cmd_ms ? (now - g_mqtt.last_cmd_ms) : -1,
                     g_mqtt.network.last_errno, so_err,
                     g_mqtt.cmd_q_count, g_mqtt.tx_q_count, g_mqtt.connected);
            pthread_mutex_lock(&g_mqtt.lock);
            mqtt_disconnect_locked();
            pthread_mutex_unlock(&g_mqtt.lock);
            continue;
        }

        /* 双保险：Paho 内部状态异常也主动重连 */
        if (g_mqtt.connected && !MQTTIsConnected(&g_mqtt.client)) {
            LOG_WARN(TAG, "Paho client not connected, reconnecting...");
            pthread_mutex_lock(&g_mqtt.lock);
            mqtt_disconnect_locked();
            pthread_mutex_unlock(&g_mqtt.lock);
        }
    }

    pthread_mutex_lock(&g_mqtt.lock);
    mqtt_disconnect_locked();
    pthread_mutex_unlock(&g_mqtt.lock);
    return NULL;
}

int mqtt_adapter_start(app_context_t *ctx)
{
    pthread_mutexattr_t attr;

    memset(&g_mqtt, 0, sizeof(g_mqtt));
    /* 递归锁：yield 全程持锁 + handler 内 publish 可重入（Paho 非线程安全） */
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_mqtt.lock, &attr);
    pthread_mutexattr_destroy(&attr);
    pthread_mutex_init(&g_mqtt.cmd_lock, NULL);
    pthread_cond_init(&g_mqtt.cmd_cond, NULL);
    pthread_mutex_init(&g_mqtt.tx_lock, NULL);
    g_mqtt.ctx = ctx;
    g_mqtt.running = 1;
    g_mqtt.connected = 0;
    NetworkInit(&g_mqtt.network);
    refresh_topics_locked();

    if (pthread_create(&g_mqtt.thread, NULL, mqtt_thread, NULL) != 0) {
        g_mqtt.running = 0;
        return -1;
    }
    /* 命令处理线程：独立于 MQTT yield，避免命令处理阻塞收发 */
    g_mqtt.cmd_thread_running = 1;
    if (pthread_create(&g_mqtt.cmd_thread, NULL, cmd_thread, NULL) != 0) {
        g_mqtt.cmd_thread_running = 0;
        LOG_WARN(TAG, "创建命令处理线程失败");
    }
    return 0;
}

void mqtt_adapter_stop(void)
{
    if (!g_mqtt.running) return;
    g_mqtt.running = 0;
    pthread_mutex_lock(&g_mqtt.lock);
    mqtt_disconnect_locked();
    pthread_mutex_unlock(&g_mqtt.lock);
    pthread_join(g_mqtt.thread, NULL);

    /* 停止命令处理线程并清空队列 */
    if (g_mqtt.cmd_thread_running) {
        g_mqtt.cmd_thread_running = 0;
        pthread_cond_broadcast(&g_mqtt.cmd_cond);
        pthread_join(g_mqtt.cmd_thread, NULL);
    }
    cmd_queue_destroy_all();
    tx_queue_destroy_all();
    pthread_mutex_destroy(&g_mqtt.cmd_lock);
    pthread_cond_destroy(&g_mqtt.cmd_cond);
    pthread_mutex_destroy(&g_mqtt.tx_lock);
    pthread_mutex_destroy(&g_mqtt.lock);
}
