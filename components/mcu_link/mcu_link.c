/**
 * @file mcu_link.c
 * @brief P4 ↔ MCU(CH32) 通道层实现（协议/时序见 docs/ESP32对接CH32改造方案.md）
 *
 * 数据流（唯一门，JSON 只解析一次）：
 *   RX: uart1 收行 → on_line(): cJSON 解析 → ① 内部钩子(会话回执拦截，当前无注册者)
 *                                       → ② §5-A 对账(命中则原样上云)
 *                                       → ③ 启动期缓存 → MQTT 发布
 *                                       → ④ BLE 调试镜像(未被消费的行)
 *   TX: mcu_link_send_json[_ex]() → TX 互斥 + 会话独占检查 → uart1_send_str()
 *
 * 章节：1 通道收发 / 2 上行缓存 / 3 time 下发 / 4 confirm 对账 / 5 后台任务
 */
#include "mcu_link.h"

#include "bles.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mqttClient.h"
#include "syncTime.h"
#include "uart1.h"

#include <stdio.h>
#include <string.h>

#define TAG "MCULINK"

/* 上行单行长度：uart1 的 LINE_BUF_SIZE=128（含 '\n'）→ 127B 内容，192 足够 */
#define MCU_LINK_RX_MAX 192

/* 前置声明（定义见后续章节） */
static bool mcu_uplink_publish(const char *json_line);   /* 第 2 节 */
static bool mcu_confirm_take(const char *code);          /* 第 4 节 */
static void mcu_link_task_create(void);                  /* 第 5 节 */

/* 上层注册的回调（对接状态并发保护：UART 任务 / MQTT 回调 / 后台任务） */
static portMUX_TYPE              s_mcu_mux = portMUX_INITIALIZER_UNLOCKED;
static mcu_internal_confirm_cb_t s_internal_cb = NULL;  /* §5-C 会话内部 confirm（机制保留，v3.25 起无注册者） */
static mcu_uplink_sink_t         s_uplink_sink = NULL;  /* 上行监听（app 侧调试镜像） */
static mcu_uplink_consumer_t     s_uplink_consumer = NULL; /* 上行业务消费（如 capture） */


void mcu_link_set_internal_confirm_cb(mcu_internal_confirm_cb_t cb)
{
    s_internal_cb = cb;
}

void mcu_link_set_uplink_sink(mcu_uplink_sink_t sink)
{
    s_uplink_sink = sink;
}

void mcu_link_set_uplink_consumer(mcu_uplink_consumer_t cb)
{
    s_uplink_consumer = cb;
}

/* ==================== 1. 通道收发（唯一门） ==================== */

static SemaphoreHandle_t s_tx_mutex = NULL;   /* 保证单帧原子（uart1_send_str 阻塞至发完） */
static const void       *s_chan_owner = NULL; /* 非 NULL=会话独占中（如 OTA） */

bool mcu_link_send_json_ex(const char *json, const void *owner)
{
    if (!json || !json[0]) return false;
    if (s_chan_owner && s_chan_owner != owner) {
        ESP_LOGW(TAG, "通道被会话独占，拒绝下行: %.64s", json);
        return false;
    }
    if (!s_tx_mutex) {          /* 未初始化（理论不会走到） */
        ESP_LOGE(TAG, "TX 未初始化，丢弃下行: %.64s", json);
        return false;
    }

    static char tx[MCU_LINK_TX_MAX];   /* 唯一写者 + TX 互斥保护，可安全复用 */
    bool ok = false;
    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    int n = snprintf(tx, sizeof(tx), "%s\n", json);
    if (n > 0 && n < (int)sizeof(tx)) {
        ok = (uart1_send_str(tx) >= 0);
        if (!ok) ESP_LOGE(TAG, "串口发送失败: %.64s", json);
    } else {
        ESP_LOGE(TAG, "下行帧过长(%d)，丢弃: %.64s", n, json);
    }
    xSemaphoreGive(s_tx_mutex);
    if (ok) ESP_LOGD(TAG, "-> MCU: %s", json);
    return ok;
}

bool mcu_link_send_json(const char *json)
{
    return mcu_link_send_json_ex(json, NULL);
}

bool mcu_link_lock_acquire(const void *owner)
{
    if (!owner) return false;
    if (s_chan_owner) {
        ESP_LOGW(TAG, "通道已被其它会话独占，独占请求被拒");
        return false;
    }
    s_chan_owner = owner;
    ESP_LOGI(TAG, "通道被会话独占（其它下行将拒绝）");
    return true;
}

void mcu_link_lock_release(const void *owner)
{
    if (s_chan_owner && s_chan_owner == owner) {
        s_chan_owner = NULL;
        ESP_LOGI(TAG, "通道独占已释放");
    }
}

/* ---------------- 上行：收行回调（唯一注册者） ---------------- */

/* uart1 收行回调：line 已按 '\n' 分帧（不含换行） */
static void mcu_link_on_line(const uint8_t *data, size_t len)
{
    if (!data || len == 0) return;

    char line[MCU_LINK_RX_MAX];
    size_t n = (len < sizeof(line) - 1) ? len : sizeof(line) - 1;
    memcpy(line, data, n);
    line[n] = '\0';

    /* JSON 只解析一次（旧实现：校验 + 路由 + 对账共 3 次 cJSON_Parse） */
    cJSON *root = cJSON_Parse(line);
    if (!root) {
        ESP_LOGW(TAG, "非 JSON 上行（旧文本/脏数据），丢弃: %s", line);
        return;
    }
    cJSON *t = cJSON_GetObjectItem(root, "type");
    if (!t || !t->valuestring) {
        ESP_LOGI(TAG, "无 type 上行，忽略: %s", line);
        cJSON_Delete(root);
        return;
    }

    bool consumed = false;   /* 已被内部会话消费（不上云、不镜像 BLE） */
    if (strcmp(t->valuestring, "confirm") == 0) {
        const char *code = NULL, *status = NULL;
        cJSON *c = cJSON_GetObjectItem(root, "code");
        if (c && c->valuestring) code = c->valuestring;
        cJSON *s = cJSON_GetObjectItem(root, "status");
        if (s && s->valuestring) status = s->valuestring;

        /* ① 内部会话钩子（例：mcu_ota 的 MCUOTA*） */
        if (code && s_internal_cb && s_internal_cb(code, status)) {
            consumed = true;
        }
        /* ② §5-A 对账：命中待对账项 → 原样上云（ok/no 都是 MCU 真实结果） */
        else if (mcu_confirm_take(code)) {
            ESP_LOGI(TAG, "MCU 真回执: %s", line);
            consumed = true;
            /* 走统一上行出口（启动窗口内会进缓存；但命令需云端下发，实际不会命中此分支） */
            if (!mcu_uplink_publish(line)) ESP_LOGW(TAG, "回执上云失败: %s", line);
        }
    }

    /* ③ 上行业务消费（app 侧注册，如 capture 拍照请求 → 内部消费不上云） */
    if (!consumed && s_uplink_consumer && s_uplink_consumer(t->valuestring, line)) {
        consumed = true;
    }
    cJSON_Delete(root);

    if (!consumed) {
        mcu_uplink_publish(line);    /* 启动期缓存 / MQTT 发布 */
        if (s_uplink_sink) s_uplink_sink(line);  /* app 侧监听（BLE 调试镜像等） */
    }
}

void mcu_link_init(void)
{
    if (!s_tx_mutex) s_tx_mutex = xSemaphoreCreateMutex();

    /* 独占注册 uart1 收行回调：整条 MCU 通道只有这一个入口 */
    if (init_uart1(mcu_link_on_line) != 0) {
        ESP_LOGE(TAG, "UART1 初始化失败（MCU 通道不可用）");
    } else {
        ESP_LOGI(TAG, "MCU 通道就绪（IO22-TX/IO23-RX, 115200 8N1）");
    }
    mcu_link_task_create();
}

/* ==================== 2. 上行：启动期缓存 + MQTT 发布（§5-H.4 / H3） ==================== */

/*
 * 问题：P4 上电后 MCU 毫秒级就发出 info / sys_init_ok / wdg_enabled / boot_rst_* /
 *       app_ready，而 MQTT 要等 WiFi + GOT_IP + mqtt_client_init 之后才可用
 *       （mqtt_client_publish_async 在 pub_queue==NULL 时静默 return false）
 *       → 整段启动序列全部蒸发，管理端查不到复位原因。
 * 方案：MQTT 首次连上之前，MCU 上行先存启动期缓存；首次 CONNECTED 时按序补发。
 *       首次连上之后不再缓存（断线期间直接丢弃并告警）——避免重连时
 *       "陈旧事件倒灌"打乱管理端时序（§5-G2 已知限制）。
 */
#define MCU_UPLINK_CACHE_SLOTS 16    /* 启动期缓存槽数（覆盖上电启动序列） */
#define MCU_UPLINK_CACHE_LINE  192   /* 单条缓存行长度（MCU 上行 ≤120B） */

static char     s_boot_cache[MCU_UPLINK_CACHE_SLOTS][MCU_UPLINK_CACHE_LINE];
static uint8_t  s_boot_cnt = 0;         /* 已缓存条数 */
static bool     s_uplink_ready = false; /* 首次 MQTT CONNECTED 后置 true：缓存窗口关闭 */
static uint32_t s_uplink_drop = 0;      /* 启动期缓存满 / 断线期丢弃计数 */

/* device/{device_id}/event 主题组装 */
static void mcu_event_topic(char *out, size_t n)
{
    const char *did = ble_get_device_id();
    snprintf(out, n, "device/%s/event", (did && did[0]) ? did : "unknown");
}

/* 上行发布：返回 true=已投递（含缓存） */
static bool mcu_uplink_publish(const char *json_line)
{
    if (!json_line || !json_line[0]) return false;

    /* ① 启动窗口（MQTT 首次连上之前）：缓存，保住启动序列 */
    if (!s_uplink_ready) {
        if (s_boot_cnt < MCU_UPLINK_CACHE_SLOTS) {
            snprintf(s_boot_cache[s_boot_cnt], MCU_UPLINK_CACHE_LINE, "%s", json_line);
            s_boot_cnt++;
            ESP_LOGI(TAG, "启动期缓存[%u/%d]: %s",
                     (unsigned)s_boot_cnt, MCU_UPLINK_CACHE_SLOTS, json_line);
        } else {
            /* 缓存满：丢最新、保最早（boot_rst_* 正是最早的那几条） */
            s_uplink_drop++;
            ESP_LOGW(TAG, "启动期缓存满(%d)，丢弃: %s", MCU_UPLINK_CACHE_SLOTS, json_line);
        }
        return true;
    }

    /* ③ 已就绪但当前断线：不缓存（避免重连后陈旧事件倒灌，§5-G2） */
    if (!mqtt_client_is_connected()) {
        s_uplink_drop++;
        ESP_LOGW(TAG, "MQTT 未连接，丢弃上行: %s", json_line);
        return false;
    }

    /* ② 正常路径 */
    char topic[96];
    mcu_event_topic(topic, sizeof(topic));
    bool ok = mqtt_client_publish_async(topic, json_line, 1, false);
    ESP_LOGD(TAG, "-> %s: %s", topic, json_line);
    return ok;
}

void mcu_uplink_on_connected(void)
{
    s_uplink_ready = true;              /* 先关窗口：补发期间新到的帧走正常路径 */
    if (s_boot_cnt == 0) return;

    char topic[96];
    mcu_event_topic(topic, sizeof(topic));
    ESP_LOGI(TAG, "补发启动期上行 %u 条 (累计丢弃 %u)",
             (unsigned)s_boot_cnt, (unsigned)s_uplink_drop);
    for (uint8_t i = 0; i < s_boot_cnt; i++) {
        mqtt_client_publish_async(topic, s_boot_cache[i], 1, false);
    }
    s_boot_cnt = 0;
}

int mcu_uplink_cache_count(void)
{
    return (int)s_boot_cnt;
}

uint32_t mcu_uplink_drop_count(void)
{
    return s_uplink_drop;
}

/* ==================== 3. time 定时下发（§5-H.2 方案B / H1-B） ==================== */

/*
 * 必要性：CH32 无本地时基，`current_hour/min` 只有 `type=time` 一个来源；
 *         而睡眠的判断（进入/退出）全靠它 → 不下发则时间冻结（H1）。
 * 规则（避免刷屏与错误时间）：
 *   ① 仅 SNTP 已同步后才发（未同步不发，避免下发错误时间）；
 *   ② 分钟变化时发一次（最省流量）；
 *   ③ 每 10 分钟兜底重发一次（防丢帧 / 防 MCU 复位后长时间等不到时间）；
 *   ④ SNTP 同步完成回调里立即发一次（event_handler.c 调用 mcu_time_send_now()）；
 *   ⑤ 与云端 {"type":"time"} 不冲突（那是 P4 自己的 debug 查询）。
 * 注：CH32 睡眠态也受理 time（只更新时分、不回执）；但 OTA 会话独占期间会被拒（正常，会话优先）。
 */
#define MCU_TIME_TICK_MS    1000                /* 检测节拍 1s */
#define MCU_TIME_PERIOD_MS  (10 * 60 * 1000)    /* 兜底重发周期 10min */

void mcu_time_send_now(void)
{
    if (!sync_time_is_synced()) {           /* 未同步不发（避免下发错误时间） */
        ESP_LOGD(TAG, "时间未同步，跳过下发");
        return;
    }
    int hh = 0, mm = 0, ss = 0;
    get_current_hour_minute(&hh, &mm, &ss);
    char frame[48];
    snprintf(frame, sizeof(frame), "{\"type\":\"time\",\"time\":\"%02d:%02d\"}", hh, mm);
    if (!mcu_link_send_json(frame)) {
        ESP_LOGW(TAG, "time 下发被拒（通道忙/未就绪）");
    } else {
        ESP_LOGI(TAG, "-> MCU: %02d:%02d", hh, mm);
    }
}

/* ==================== 4. confirm 对账（§5-A） ==================== */

/*
 * 问题：原实现是"UART 输出成功即回 ok"，不关心 MCU 实际是否执行
 *       → App 先显示"操作成功"而设备不动（尤其 MCU 睡眠态静默，§15.2#17）。
 * 方案：clean/mode/config 下发后登记待对账（带 code），两条出口：
 *  ① MCU confirm 到达（≤3s，CH32 承诺）→ 原样上云（ok/no 都是 MCU 真实结果）；
 *  ② MCU_CONFIRM_WINDOW_MS(3.5s) 内未等到 → **静默超时，不代 MCU 回 ok**
 *     （2026-10-25 恢复定稿语义：只有 CH32 的 ok 才算成功；链路断/睡眠静默时
 *      由 App 侧 8s 超时如实提示"设备暂时无法操作"，杜绝假成功）。
 * 注：仅对带 code 的下行做对账（无 code 无法配对 → 立即回）。
 */
#define MCU_CONFIRM_SLOTS     8   /* 并发待对账槽位 */
#define MCU_CONFIRM_CODE_MAX  24  /* CH32 char code[24] → ≤23 字符有效 */

typedef struct {
    bool    active;
    char    code[MCU_CONFIRM_CODE_MAX];
    int64_t expire_ms;               /* 到期时刻（esp_timer_get_time()/1000） */
} mcu_cfm_slot_t;

static mcu_cfm_slot_t s_cfm[MCU_CONFIRM_SLOTS];

void mcu_confirm_expect(const char *code)
{
    if (!code || !code[0]) return;
    if (strlen(code) > MCU_CONFIRM_CODE_MAX - 1) {
        /* CH32 侧 char code[24] 会截断 → 回执 code 无法配对，必然超时（静默） */
        ESP_LOGW(TAG, "code 过长(%u)超出 CH32 24B 限制，将无法对账: %s",
                 (unsigned)strlen(code), code);
    }
    int64_t exp = esp_timer_get_time() / 1000 + MCU_CONFIRM_WINDOW_MS;
    portENTER_CRITICAL(&s_mcu_mux);
    int slot = -1;
    for (int i = 0; i < MCU_CONFIRM_SLOTS; i++) {
        if (!s_cfm[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        /* 无空槽：复用最早到期的一个（该槽静默超时，不影响正确性） */
        int64_t oldest = s_cfm[0].expire_ms;
        slot = 0;
        for (int i = 1; i < MCU_CONFIRM_SLOTS; i++) {
            if (s_cfm[i].expire_ms < oldest) { oldest = s_cfm[i].expire_ms; slot = i; }
        }
        ESP_LOGW(TAG, "待对账槽满，复用最旧槽 code=%s", s_cfm[slot].code);
    }
    s_cfm[slot].active = true;
    snprintf(s_cfm[slot].code, sizeof(s_cfm[slot].code), "%s", code);
    s_cfm[slot].expire_ms = exp;
    portEXIT_CRITICAL(&s_mcu_mux);
    ESP_LOGI(TAG, "登记待对账 code=%s（窗口 %dms）", code, MCU_CONFIRM_WINDOW_MS);
}

/* 撤销登记（下发失败时用，避免窗口到期后误报 ok） */
void mcu_confirm_cancel(const char *code)
{
    if (!code || !code[0]) return;
    portENTER_CRITICAL(&s_mcu_mux);
    for (int i = 0; i < MCU_CONFIRM_SLOTS; i++) {
        if (s_cfm[i].active && strcmp(s_cfm[i].code, code) == 0) {
            s_cfm[i].active = false;
            break;
        }
    }
    portEXIT_CRITICAL(&s_mcu_mux);
}

/* MCU confirm 到达：配对成功则消费掉并返回 true */
static bool mcu_confirm_take(const char *code)
{
    if (!code || !code[0]) return false;
    bool hit = false;
    portENTER_CRITICAL(&s_mcu_mux);
    for (int i = 0; i < MCU_CONFIRM_SLOTS; i++) {
        if (s_cfm[i].active && strcmp(s_cfm[i].code, code) == 0) {
            s_cfm[i].active = false;
            hit = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_mcu_mux);
    return hit;
}

/* 发布一条 confirm 到 device/{id}/event（带 code + status） */
/* 任意事件发布（2026-11-26）：OTA 进度等设备侧主动事件走同一条上行通道 */
void mcu_event_publish(const char *json)
{
    if (!json || !json[0]) return;
    if (!mcu_uplink_publish(json)) {
        ESP_LOGW(TAG, "事件发布失败（MQTT 未连接）: %s", json);
    }
}

void mcu_confirm_publish(const char *code, const char *status)
{
    mcu_confirm_publish_ex(code, status, NULL);
}

void mcu_confirm_publish_ex(const char *code, const char *status, const char *reason)
{
    char js[160];
    if (reason && reason[0]) {
        snprintf(js, sizeof(js),
                 "{\"type\":\"confirm\",\"code\":\"%s\",\"status\":\"%s\",\"reason\":\"%s\"}",
                 (code && code[0]) ? code : "", (status && status[0]) ? status : "ok", reason);
    } else {
        snprintf(js, sizeof(js), "{\"type\":\"confirm\",\"code\":\"%s\",\"status\":\"%s\"}",
                 (code && code[0]) ? code : "", (status && status[0]) ? status : "ok");
    }
    char topic[96];
    mcu_event_topic(topic, sizeof(topic));
    mqtt_client_publish_async(topic, js, 1, false);
    ESP_LOGI(TAG, "-> %s: %s", topic, js);
}

/* 超时扫查（由后台任务低频调用）：到点仍未等到 MCU 回执 → 静默清理，不上云。
 * 2026-10-25 定稿（对齐 S3 v3.30）：P4 不代 MCU 回 ok——链路断/MCU 睡眠静默时
 * 由 App 侧 8s 超时如实提示，避免"操作成功但机器不动"的假成功。 */
static void mcu_confirm_poll(void)
{
    int64_t now = esp_timer_get_time() / 1000;
    for (int i = 0; i < MCU_CONFIRM_SLOTS; i++) {
        char code[MCU_CONFIRM_CODE_MAX] = {0};
        bool expired = false;
        portENTER_CRITICAL(&s_mcu_mux);
        if (s_cfm[i].active && now >= s_cfm[i].expire_ms) {
            s_cfm[i].active = false;
            snprintf(code, sizeof(code), "%s", s_cfm[i].code);
            expired = true;
        }
        portEXIT_CRITICAL(&s_mcu_mux);
        if (expired) {
            ESP_LOGW(TAG, "code=%s 未等得 MCU 回执(%dms)，静默超时（不代回 ok）",
                     code, MCU_CONFIRM_WINDOW_MS);
        }
    }
}

/* ==================== 5. 后台任务 ==================== */

/* 单一后台任务（200ms 节拍）：
 *   - confirm 超时清理扫查（§5-A，3.5s 窗口需 200ms 精度；静默不代回）
 *   - time 分钟变化检测 / 10min 兜底重发（内部节流到 1s） */
static void mcu_link_task(void *param)
{
    int     last_min     = -1;
    int64_t last_send_ms = 0;
    int64_t last_time_ms = 0;
    while (1) {
        vTaskDelay(200 / portTICK_PERIOD_MS);
        mcu_confirm_poll();                              /* §5-A */

        int64_t now_ms = esp_timer_get_time() / 1000;
        if (now_ms - last_time_ms < MCU_TIME_TICK_MS) continue;
        last_time_ms = now_ms;
        if (!sync_time_is_synced()) continue;            /* 未同步：不发（也不重置计时） */

        int hh = 0, mm = 0, ss = 0;
        get_current_hour_minute(&hh, &mm, &ss);
        bool min_changed = (mm != last_min);
        bool keepalive   = (now_ms - last_send_ms) >= MCU_TIME_PERIOD_MS;
        if (min_changed || keepalive) {
            last_min = mm;
            last_send_ms = now_ms;
            mcu_time_send_now();
        }
    }
}

static void mcu_link_task_create(void)
{
    static bool created = false;
    if (!created) {
        created = true;
        xTaskCreate(mcu_link_task, "mcu_link", 3072, NULL, 4, NULL);
    }
}
