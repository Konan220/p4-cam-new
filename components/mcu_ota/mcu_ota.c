/**
 * @file mcu_ota.c
 * @brief CH32(MCU) OTA 中继组件实现（v3.25：协议整体对齐 V30 mcuOta；替换 base64/CRC16 方案）
 *
 * 会话时序（与 CH32 `User/function/mcuOta/mcuOta.c`、PC 工具 `V30/mcu_ota_test.html` 严格一致）：
 *   ota_start（等 ota_ready；ota_skip=已最新；ota_err=拒绝）
 *   → update×N（每包等 OtaNum==n 才算确认；2.5s 超时或陈旧 OtaNum → 立即重发，至多 3 次）
 *   → ota_end（等 ota_success）
 *   CH32 应答由 main 的 mcu_uplink_consumer 转 mcu_ota_on_reply() 内部消费（不上云）。
 * 结果用云端 code 回 confirm(code, ok|no)；失败不补发（mcuOta 无 abort 帧，CH32 3s 超时自清）。
 */
#include "mcu_ota.h"
#include "mcu_ota_algo.h"   /* hex / CRC32：与 CH32 mcuOta.c 严格同构，改动需两侧同步 */

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"   /* v3.31: xTaskCreateWithCaps / vTaskDeleteWithCaps */
#include "freertos/task.h"
#include "mcu_link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "MCUOTA"

#define MCU_OTA_TASK_STACK 8192
#define MCU_OTA_FRAME_MAX  640               /* update 帧最长 ~560B（512 hex + 壳）；mcu_link TX 上限 640 */
#define MCU_OTA_CODE_BUF   24                /* 云端 code 缓冲 */
#define MCU_OTA_URL_MAX    512

typedef enum {
    MCU_OTA_IDLE = 0,        /* 无会话 */
    MCU_OTA_RUNNING,         /* 任务进行中（拉取/下发） */
} mcu_ota_state_t;

static volatile mcu_ota_state_t s_state = MCU_OTA_IDLE;
static const int s_lock_tag = 0;   /* 通道独占 owner 标识（非 volatile，供 mcu_link 比较） */
static char s_url[MCU_OTA_URL_MAX];
static char s_fw[16];
static char s_cloud_code[MCU_OTA_CODE_BUF];

/* ---- 帧应答等待（由 mcu_ota_on_reply 喂入；UART 任务 vs OTA 任务并发保护） ---- */
typedef enum {
    OTA_WAIT_NONE = 0,
    OTA_WAIT_START,     /* 等 ota_ready / ota_skip / ota_err */
    OTA_WAIT_UPDATE,    /* 等 OtaNum(==seq) / ota_err */
    OTA_WAIT_END,       /* 等 ota_success / ota_err */
} ota_wait_t;

typedef enum {
    R_NONE = 0, R_READY, R_SKIP, R_NUM, R_SUCCESS, R_ERR,
} reply_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile ota_wait_t s_wait_kind = OTA_WAIT_NONE;
static volatile bool s_reply_done = false;
static volatile reply_t s_reply = R_NONE;
static volatile int s_reply_num = -1;

/* CH32 OTA 应答消费（main 的 mcu_uplink_consumer → 本函数）：
 * 匹配 ota_ready/ota_skip/OtaNum/ota_success/ota_err → 记录并唤醒等待方；
 * 返回 true = 属于 OTA 应答并已消费（不上云、不镜像 BLE）。 */
bool mcu_ota_on_reply(const char *type, const char *json_line)
{
    reply_t r;
    if (!type) return false;
    if (strcmp(type, "ota_ready") == 0)        r = R_READY;
    else if (strcmp(type, "ota_skip") == 0)    r = R_SKIP;
    else if (strcmp(type, "OtaNum") == 0)      r = R_NUM;
    else if (strcmp(type, "ota_success") == 0) r = R_SUCCESS;
    else if (strcmp(type, "ota_err") == 0)     r = R_ERR;
    else return false;   /* 非 OTA 应答：不拦 */

    int num = -1;
    if (r == R_NUM || r == R_ERR) {
        /* 提取 "data":<十进制>（简单扫描足够，无需完整 JSON 解析） */
        const char *p = json_line ? strstr(json_line, "\"data\"") : NULL;
        if (p) {
            p += 6;
            while (*p == ' ' || *p == ':') p++;
            num = atoi(p);
        }
    }

    portENTER_CRITICAL(&s_mux);
    if (s_wait_kind != OTA_WAIT_NONE) {
        s_reply      = r;
        s_reply_num  = num;
        s_reply_done = true;
    }
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "CH32 应答: %s%s", type, (num >= 0) ? " (带 data)" : "");
    return true;
}

void mcu_ota_init(void)
{
    /* v3.25：应答走 mcu_link 上行业务消费者（main → mcu_ota_on_reply），
     * 不再注册 internal_confirm_cb（MCUOTA* code 机制随协议切换废止）。 */
    s_state = MCU_OTA_IDLE;
    s_wait_kind = OTA_WAIT_NONE;
    ESP_LOGI(TAG, "CH32 OTA 中继已就绪（mcuOta 协议: ota_start/update/ota_end + hex + CRC32）");
}

/* ---- 进度上报（2026-11-26）----
 * 3s 节流发 {"type":"ota_progress","target":"mcu",...}，App 每 3s 轮询
 * /device/upgrade-status 显示进度条。只上报"变化且距上次 >=3s"的点。 */
#define MCU_OTA_PROGRESS_INTERVAL_MS 3000
static int64_t s_pg_last_ms;
static int     s_pg_last_pct = -1;

static void mcu_ota_report_progress(int pct)
{
    if (!s_cloud_code[0]) return;                  /* 无 code 云端无法对账 */
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    if (pct == s_pg_last_pct && pct != 100) return;
    int64_t now = esp_timer_get_time() / 1000;
    if (pct < 100 && now - s_pg_last_ms < MCU_OTA_PROGRESS_INTERVAL_MS) return;
    s_pg_last_ms = now;
    s_pg_last_pct = pct;

    char js[176];
    snprintf(js, sizeof(js),
             "{\"type\":\"ota_progress\",\"target\":\"mcu\",\"code\":\"%s\","
             "\"version\":\"%s\",\"progress\":%d,\"stage\":\"%s\"}",
             s_cloud_code, s_fw, pct, (pct >= 100) ? "installing" : "downloading");
    mcu_event_publish(js);
    ESP_LOGI(TAG, "进度上报 %d%%", pct);
}

/* 发一帧并等 CH32 应答（收到任意应答即返回；R_NONE=发送失败/超时）。
 * 先 arm 等待再发送（防应答早到）。
 * 语义照 V30/mcu_ota_test.html：本函数只取“下一条应答”，是否为当前包的
 * 确认由调用方判定（OtaNum!=当前包 = 未确认 → 重发），窗口内不做陈旧过滤。 */
static reply_t ota_send_wait(const char *frame, ota_wait_t kind,
                             int *out_num, int timeout_ms)
{
    portENTER_CRITICAL(&s_mux);
    s_wait_kind  = kind;
    s_reply      = R_NONE;
    s_reply_num  = -1;
    s_reply_done = false;
    portEXIT_CRITICAL(&s_mux);

    /* 下行统一走 mcu_link 通道门：以本会话为 owner 越过独占检查（帧原子发送） */
    if (!mcu_link_send_json_ex(frame, &s_lock_tag)) {
        ESP_LOGE(TAG, "下行发送被拒（通道被其它会话独占/超长）");
        portENTER_CRITICAL(&s_mux);
        s_wait_kind = OTA_WAIT_NONE;
        portEXIT_CRITICAL(&s_mux);
        if (out_num) *out_num = -1;
        return R_NONE;
    }

    reply_t r = R_NONE;
    int num = -1;
    int64_t deadline = esp_timer_get_time() / 1000 + timeout_ms;
    while ((esp_timer_get_time() / 1000) < deadline) {
        portENTER_CRITICAL(&s_mux);
        if (s_reply_done) {
            r   = s_reply;
            num = s_reply_num;
        }
        portEXIT_CRITICAL(&s_mux);
        if (r != R_NONE) break;
        vTaskDelay(20 / portTICK_PERIOD_MS);
    }

    portENTER_CRITICAL(&s_mux);
    s_wait_kind = OTA_WAIT_NONE;
    portEXIT_CRITICAL(&s_mux);
    if (r == R_NONE) ESP_LOGW(TAG, "等应答超时(%dms)", timeout_ms);
    if (out_num) *out_num = num;
    return r;
}

/* HTTP 拉取固件到 PSRAM；返回 0 成功 */
static int ota_fetch(const char *url, uint8_t **out, size_t *out_len)
{
    const size_t cap = (size_t)MCU_OTA_MAX_PAGES * MCU_OTA_PAGE_SIZE;
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 20000,
        .keep_alive_enable = false,
        /* v3.31 关键修复：HTTPS 必须挂 CA 证书束。缺此项时 esp_http_client_open()
         * 会立即失败（实测 0.24s 返回 -2），前端表现为下位机升级 0.3s 回 no。
         * 与 httpOta（ESP32 自升级，同一 COS 域名可正常下载）保持一致。 */
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) { ESP_LOGE(TAG, "HTTP 客户端初始化失败"); return -1; }

    int err_code = 0;
    uint8_t *buf = NULL;
    do {
        esp_err_t err = esp_http_client_open(cli, 0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "HTTP open 失败: %s", esp_err_to_name(err));
            err_code = -2;
            break;
        }
        int cl = esp_http_client_fetch_headers(cli);
        if (cl <= 0) { ESP_LOGE(TAG, "无有效 Content-Length: %d", cl); err_code = -3; break; }
        if ((size_t)cl > cap) {
            ESP_LOGE(TAG, "固件过大: %d > %u", cl, (unsigned)cap);
            err_code = -4;
            break;
        }
        buf = heap_caps_malloc((size_t)cl, MALLOC_CAP_SPIRAM);
        if (!buf) buf = malloc((size_t)cl);          /* 回退到内部 RAM */
        if (!buf) { ESP_LOGE(TAG, "分配 %d 字节失败", cl); err_code = -5; break; }

        size_t got = 0;
        while (got < (size_t)cl) {
            int r = esp_http_client_read(cli, (char *)buf + got, cl - (int)got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        int status = esp_http_client_get_status_code(cli);
        if (status != 200 || got != (size_t)cl) {
            ESP_LOGE(TAG, "下载不完整: http=%d got=%u/%d", status, (unsigned)got, cl);
            err_code = -6;
            break;
        }
        *out = buf;
        *out_len = got;
        buf = NULL;
    } while (0);

    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    if (buf) free(buf);
    return err_code;
}

static void ota_task(void *arg)
{
    bool ok = false;
    bool locked = false;
    uint8_t *bin = NULL;
    size_t len = 0;
    reply_t r = R_NONE;
    char *frame = heap_caps_malloc(MCU_OTA_FRAME_MAX, MALLOC_CAP_SPIRAM);
    if (!frame) frame = malloc(MCU_OTA_FRAME_MAX);
    if (!frame) {
        ESP_LOGE(TAG, "帧缓冲分配失败");
        goto finish;
    }

    /* 独占 MCU 通道：整个会话期间其它下行一律被拒（§5-F4） */
    locked = mcu_link_lock_acquire(&s_lock_tag);
    if (!locked) {
        ESP_LOGE(TAG, "通道独占获取失败，放弃本次升级");
        goto finish;
    }

    ESP_LOGI(TAG, "开始 CH32 升级: url=%s fw=%s code=%s", s_url, s_fw, s_cloud_code);
    if (ota_fetch(s_url, &bin, &len) != 0) goto finish;

    int pages = (int)((len + MCU_OTA_PAGE_SIZE - 1) / MCU_OTA_PAGE_SIZE);
    if (pages < 1 || pages > MCU_OTA_MAX_PAGES) {
        ESP_LOGE(TAG, "页数非法: %d", pages);
        goto finish;
    }
    uint32_t crc = mcu_crc32_update(0xFFFFFFFFu, bin, len) ^ 0xFFFFFFFFu;
    ESP_LOGI(TAG, "拉取成功 %u 字节 → %d 页, CRC32=0x%08X", (unsigned)len, pages, (unsigned)crc);

    /* 1) ota_start（版本相同 → ota_skip = 已最新，不算失败） */
    snprintf(frame, MCU_OTA_FRAME_MAX,
             "{\"type\":\"ota_start\",\"size\":%u,\"total\":%d,\"ver\":\"%s\",\"crc\":%u}",
             (unsigned)len, pages, s_fw, (unsigned)crc);
    r = ota_send_wait(frame, OTA_WAIT_START, NULL, MCU_OTA_WAIT_START_MS);
    if (r == R_SKIP) {
        ESP_LOGW(TAG, "CH32 已是最新版本(%s)，跳过升级", s_fw);
        ok = true;                       /* 已最新 → 回云端 ok */
        goto finish;
    }
    if (r != R_READY) {
        ESP_LOGE(TAG, "ota_start 未成功（应答=%d）", (int)r);
        goto finish;
    }

    /* 2) update × pages（2.5s 等 OtaNum；超时重发至多 3 次；重发幂等由 CH32 保证） */
    for (int seq = 0; seq < pages; seq++) {
        size_t off = (size_t)seq * MCU_OTA_PAGE_SIZE;
        size_t n = (len > off) ? (len - off) : 0;
        if (n > MCU_OTA_PAGE_SIZE) n = MCU_OTA_PAGE_SIZE;

        char hex[MCU_OTA_PAGE_SIZE * 2 + 1];
        mcu_hex_encode(bin + off, n, hex);
        snprintf(frame, MCU_OTA_FRAME_MAX,
                 "{\"type\":\"update\",\"n\":%d,\"total\":%d,\"data\":\"%s\"}",
                 seq, pages, hex);

        bool acked = false;
        for (int attempt = 0; attempt < MCU_OTA_UPDATE_TRIES && !acked; attempt++) {
            int rn = -1;
            r = ota_send_wait(frame, OTA_WAIT_UPDATE, &rn, MCU_OTA_WAIT_UPDATE_MS);
            if (r == R_NUM && rn == seq) {
                acked = true;                    /* 本包确认（OtaNum==n） */
            } else if (r == R_ERR) {
                ESP_LOGE(TAG, "包 %d 被 CH32 拒绝（err=%d）", seq, rn);
                break;
            } else {
                /* 超时（R_NONE）或陈旧 OtaNum（!=当前包）→ 重发（照 mcu_ota_test.html） */
                ESP_LOGW(TAG, "包 %d 未确认（%s）, 重发(%d/%d)", seq,
                         (r == R_NUM) ? "陈旧 OtaNum" : "超时", attempt + 1, MCU_OTA_UPDATE_TRIES);
            }
        }
        if (!acked) {
            ESP_LOGE(TAG, "包 %d 传输失败", seq);
            goto finish;
        }
        if ((seq & 0x1F) == 0x1F || seq == pages - 1) {
            ESP_LOGI(TAG, "进度 %d/%d 页", seq + 1, pages);
        }
        /* 3s 节流上报（App 进度条）。分页阶段封顶 99%：
         * 最后一页 ACK 只代表"暂存区写满"，还要过 ota_end 的 CRC/首向量校验，
         * 提前报 100% 会让前端先显示完成再变失败。 */
        int pct = (seq + 1) * 100 / pages;
        if (pct > 99) pct = 99;
        mcu_ota_report_progress(pct);
    }

    /* 3) ota_end（CH32 校验分片+CRC+首向量 → 置 UPDATE_FLAG → 复位，boot 搬运新固件） */
    snprintf(frame, MCU_OTA_FRAME_MAX, "{\"type\":\"ota_end\"}");
    r = ota_send_wait(frame, OTA_WAIT_END, NULL, MCU_OTA_WAIT_END_MS);
    ok = (r == R_SUCCESS);
    if (!ok) ESP_LOGE(TAG, "ota_end 未成功（应答=%d）", (int)r);
    if (ok) mcu_ota_report_progress(100);   /* 校验通过、已置升级标志 → 才报 100% */

finish:
    /* 失败不补发 abort（mcuOta 无 abort 帧；CH32 会话 3s 超时自清） */
    if (locked) mcu_link_lock_release(&s_lock_tag);
    if (bin)   free(bin);
    if (frame) free(frame);

    /* 结果上报：用云端 code 回一条 confirm（App/管理端据此提示升级成败） */
    mcu_confirm_publish(s_cloud_code, ok ? "ok" : "no");
    ESP_LOGI(TAG, "CH32 升级%s（code=%s）%s", ok ? "成功" : "失败", s_cloud_code,
             ok ? "，CH32 将自复位由 boot 搬运" : "");

    s_state = MCU_OTA_IDLE;
    vTaskDeleteWithCaps(NULL);   /* v3.31：栈来自 PSRAM，必须用配套 API 释放 */
}

bool mcu_ota_start(const char *url, const char *fw, const char *code)
{
    if (!url || !url[0]) return false;
    if (!code || !code[0]) ESP_LOGW(TAG, "云端未带 code，结果无法回执");
    /* v3.25: code 仅 P4 自用（回 confirm 给云端），不再经 CH32；长度无硬限 */
    if (s_state != MCU_OTA_IDLE) {
        ESP_LOGW(TAG, "已有会话进行中，拒绝新请求");
        return false;
    }
    s_state = MCU_OTA_RUNNING;
    snprintf(s_url, sizeof(s_url), "%s", url);
    snprintf(s_fw, sizeof(s_fw), "%s", (fw && fw[0]) ? fw : "1.0");
    snprintf(s_cloud_code, sizeof(s_cloud_code), "%s", code ? code : "");
    s_pg_last_pct = -1;
    s_pg_last_ms = 0;

    /* 独立任务：uart1_send 在此调用，避开 MQTT 回调阻塞（§5-F15）。
     * v3.31（2026-09-13 实测定位）：栈必须从 **PSRAM** 分配。
     * 原 xTaskCreate 只从内部 RAM 分配 8KB —— 摄像头/WebRTC/BLE 起来后内部
     * RAM 已无 8KB 连续块，任务创建直接失败，前端表现为下发后 0.2s 即
     * "设备/中继回执 no"（download/串口交互完全没发生）。 */
    BaseType_t tc = xTaskCreateWithCaps(ota_task, "mcu_ota", MCU_OTA_TASK_STACK, NULL, 5,
                                        NULL, MALLOC_CAP_SPIRAM);
    if (tc != pdPASS) {
        ESP_LOGE(TAG, "任务创建失败(PSRAM 栈): ret=%d 内部RAM余量=%u 总堆=%u", (int)tc,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)esp_get_free_heap_size());
        s_state = MCU_OTA_IDLE;
        return false;
    }
    ESP_LOGI(TAG, "任务已创建（栈 %d B @PSRAM）, 内部RAM余量=%u", MCU_OTA_TASK_STACK,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return true;
}

bool mcu_ota_busy(void)
{
    return s_state != MCU_OTA_IDLE;
}
