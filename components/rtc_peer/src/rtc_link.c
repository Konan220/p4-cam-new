/**
 * @file rtc_link.c
 * @brief rtc_peer 会话层与 MQTT 信令 / 编码链路的桥接实现
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "rtc_session.h"
#include "rtc_link.h"

#define TAG "RTC_LINK"

static rtc_link_publish_fn s_publish;
static rtc_session_t *s_sess;
/* ⚠️ s_sess 生命周期锁 (关键):
 * media_send_task 是常驻的 (stop_stream 会被 skip), 它在 rtc_link_send_video()
 * 里读 s_sess 并调 rtc_session_send_video() -> srtp_protect()。
 * 而切换传输模式时 rtc_link_on_join() 会 destroy_session() 释放 SRTP 上下文。
 * 旧实现是「先 rtc_session_destroy() 后置 NULL」, 中间窗口发送任务照样拿到
 * 旧指针 -> srtp_protect() 访问已释放内存 -> Core0 Load access fault (MTVAL=0xc)
 * 直接重启, 表现就是「切换要等很久」(约 8s = 崩溃+重启+重建)。
 * 现在: 销毁和发送都在锁内, 且发送用非阻塞 take (重建期间丢帧而不是阻塞)。 */
static SemaphoreHandle_t s_sess_lock;
static char s_stun[64];
static uint16_t s_stun_port;
static char s_turn[64];
static uint16_t s_turn_port;
static char s_turn_user[48];
static char s_turn_pass[48];

static uint32_t s_sent_frames;
static uint32_t s_sent_bytes;
static uint32_t s_sent_audio;
static volatile uint32_t s_try_cnt;
static int      s_last_ret;

/* ---- 建连耗时打点 (全部是相对“收到 join”的 ms 偏移, 供 debug_api 展示) ----
 * pre   = TURN 预分配(DNS+Allocate)耗时, 以前它在信令线程里同步跑, DNS 慢就挂住
 * offer = join -> offer 发布完成
 * ans   = join -> 收到浏览器 answer
 * conn  = join -> rtc_session 进入 CONNECTED (ICE+DTLS 全部完成)
 * 目标: conn <= 3000ms。 */
volatile int64_t g_cx_t0_us   = 0;
volatile int32_t g_cx_pre_ms  = -1;
volatile int32_t g_cx_offer_ms= -1;
volatile int32_t g_cx_ans_ms  = -1;
volatile int32_t g_cx_conn_ms = -1;

static inline int32_t cx_elapsed_ms(void)
{
    if (g_cx_t0_us <= 0) {
        return -1;
    }
    return (int32_t)((esp_timer_get_time() - g_cx_t0_us) / 1000);
}

/* 候选诊断: 区分 "消息没到" vs "到了但被拒" */
volatile uint32_t g_cand_ok = 0;
volatile uint32_t g_cand_rej = 0;
volatile uint32_t g_cand_dropped = 0;
volatile int      g_cand_last_err = 0;
char              g_cand_last_str[192] = {0};

void rtc_link_set_publish(rtc_link_publish_fn fn)
{
    s_publish = fn;
}

void rtc_link_set_stun(const char *server, uint16_t port)
{
    if (server) {
        snprintf(s_stun, sizeof(s_stun), "%s", server);
        s_stun_port = port;
    }
}

void rtc_link_set_turn(const char *server, uint16_t port, const char *user, const char *pass)
{
    if (server) {
        snprintf(s_turn, sizeof(s_turn), "%s", server);
        s_turn_port = port;
    }
    if (user) {
        snprintf(s_turn_user, sizeof(s_turn_user), "%s", user);
    }
    if (pass) {
        snprintf(s_turn_pass, sizeof(s_turn_pass), "%s", pass);
    }
}

static void publish_json(const char *json)
{
    if (s_publish != NULL) {
        s_publish(json);
    }
}

static void on_state(rtc_session_state_t st, void *ctx)
{
    (void)ctx;
    ESP_LOGI(TAG, "session state %d", (int)st);
    if (st == RTC_SESSION_CONNECTED && g_cx_conn_ms < 0) {
        g_cx_conn_ms = cx_elapsed_ms();
        ESP_LOGI(TAG, "CX timeline: pre=%d offer=%d answer=%d connected=%d ms",
                 g_cx_pre_ms, g_cx_offer_ms, g_cx_ans_ms, g_cx_conn_ms);
    }
    if (st == RTC_SESSION_FAILED) {
        publish_json("{\"type\":\"bye\"}");
    }
}

/* TURN Allocate 成功后发布 relay 候选 (trickle) 给浏览器 */
static void on_local_candidate(const char *cand, void *ctx)
{
    (void)ctx;
    if (cand == NULL || cand[0] == 0) {
        return;
    }
    char json[512];
    int j = snprintf(json, sizeof(json), "{\"type\":\"candidate\",\"candidate\":\"");
    for (const char *p = cand; *p != 0 && j < (int)sizeof(json) - 8; p++) {
        if (*p == '"' || *p == '\\') {
            json[j++] = '\\';
        }
        json[j++] = *p;
    }
    snprintf(json + j, sizeof(json) - (size_t)j, "\"}");
    ESP_LOGI(TAG, "publish local relay candidate: %s", cand);
    publish_json(json);
}

static void on_audio(const uint8_t *data, int size, uint64_t pts, void *ctx)
{
    (void)data;
    (void)size;
    (void)pts;
    (void)ctx;
    /* 下行音频: 交给 cam_audio 播放由上层订阅处理 */
}

static void destroy_session(void)
{
    if (s_sess_lock != NULL && xSemaphoreTake(s_sess_lock, pdMS_TO_TICKS(500)) == pdTRUE) {
        rtc_session_t *old = s_sess;
        s_sess = NULL;                 /* 先断引用, 新调用立刻看到 NULL */
        if (old != NULL) {
            rtc_session_destroy(old);  /* 持锁销毁: 发送路径进不来 */
        }
        xSemaphoreGive(s_sess_lock);
    } else {
        /* 拿不到锁 (发送侧长时间占用): 只断引用, 本轮不释放 ——
         * 宁可短暂泄漏一次会话, 也不能 use-after-free 崩溃重启。 */
        s_sess = NULL;
        ESP_LOGW(TAG, "destroy_session: lock busy, skip free to avoid UAF");
    }
}

/* esp_webrtc 通过弱符号引用这三个函数; -ffunction-sections/--gc-sections
 * 会把仅弱引用的 section 回收 -> 运行时解析 NULL。
 * 在 init 里取地址写入 volatile 全局, 形成强引用锁定。 */
volatile const void *g_rtc_link_keep[3];

void rtc_link_init(void)
{
    /* 会话生命周期锁: 必须在任何 join/send 之前建好 */
    if (s_sess_lock == NULL) {
        s_sess_lock = xSemaphoreCreateMutex();
    }
    g_rtc_link_keep[0] = (const void *)rtc_link_connected;
    g_rtc_link_keep[1] = (const void *)rtc_link_send_video;
    g_rtc_link_keep[2] = (const void *)rtc_link_send_audio;
    ESP_LOGI(TAG, "rtc_link init (STUN=%s:%u) connected=%d",
             s_stun[0] ? s_stun : "-", s_stun_port, (int)rtc_link_connected());
}

void rtc_link_deinit(void)
{
    destroy_session();
}

void rtc_link_on_join(void)
{
    g_cx_t0_us    = esp_timer_get_time();
    g_cx_pre_ms   = -1;
    g_cx_offer_ms = -1;
    g_cx_ans_ms   = -1;
    g_cx_conn_ms  = -1;
    destroy_session();
    s_sent_frames = 0;
    s_sent_bytes = 0;
    s_sent_audio = 0;
    /* s_try_cnt 不清零: 用于诊断发送调用是否真的发生 (单调递增) */
    s_last_ret = 0;

    rtc_session_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (s_stun[0]) {
        cfg.stun_server = s_stun;
        cfg.stun_port = s_stun_port;
    }
    if (s_turn[0]) {
        cfg.turn_server = s_turn;
        cfg.turn_port = s_turn_port;
        cfg.turn_user = s_turn_user;
        cfg.turn_pass = s_turn_pass;
    }
    cfg.video_pt = 96;
    cfg.audio_pt = 111;
    cfg.on_state = on_state;
    cfg.on_audio = on_audio;
    cfg.on_local_candidate = on_local_candidate;
    cfg.ctx = NULL;

    s_sess = rtc_session_create(&cfg);
    if (s_sess == NULL) {
        ESP_LOGE(TAG, "create session failed");
        return;
    }
    /* ⚠️ 2026-11-10 改动 (公网 TURN 118.195.165.43, RTT~200ms):
     * 原实现发 offer 前**同步**做 TURN Allocate (参考工程局域网 TURN 只要 49ms),
     * 这里实测占掉 1200ms 预算且仍失败 —— 详见 rtc_session.c
     * rtc_session_turn_prealloc() 里 sin_family/sin_port/username 未初始化的两处
     * 修复。即使修好, 公网下「无鉴权->401->带鉴权」也要 2 个 RTT (~400ms) 阻塞
     * 信令线程, 且与跨会话 nonce 缓存互相打架 (437 Allocation Mismatch)。
     * 现在改成**不阻塞**: offer 立刻发, relay 候选由会话任务在 answer 之后
     * Allocate 成功时用 trickle 补发 (on_local_candidate 已实现; 实测 ICE 会把
     * 后到的 pair 补进 checklist 并连通)。
     * 代价: offer 的 SDP 里没有 relay 候选 (浏览器靠 trickle 收)。
     * 回退: 恢复下面这行 `rtc_session_turn_prealloc(s_sess, 1200);` 即可。 */
    /* rtc_session_turn_prealloc(s_sess, 1200); */
    g_cx_pre_ms = cx_elapsed_ms();
    char sdp[2048];
    int len = 0;
    if (rtc_session_build_offer(s_sess, sdp, sizeof(sdp), &len) != 0) {
        ESP_LOGE(TAG, "build offer failed");
        destroy_session();
        return;
    }
    /* JSON 转义: SDP 含 \r\n, 需转成 \r\n 字面量 */
    char *json = (char *)malloc(4096);
    if (json == NULL) {
        destroy_session();
        return;
    }
    int j = 0;
    j += snprintf(json + j, 4096 - j, "{\"type\":\"offer\",\"sdp\":\"");
    for (int i = 0; i < len && j < 4000; i++) {
        char c = sdp[i];
        if (c == '\r') {
            json[j++] = '\\';
            json[j++] = 'r';
        } else if (c == '\n') {
            json[j++] = '\\';
            json[j++] = 'n';
        } else if (c == '"' || c == '\\') {
            json[j++] = '\\';
            json[j++] = c;
        } else {
            json[j++] = c;
        }
    }
    j += snprintf(json + j, (size_t)(4096 - j), "\"}");
    ESP_LOGI(TAG, "publish offer (%d B sdp)", len);
    publish_json(json);
    g_cx_offer_ms = cx_elapsed_ms();
    free(json);
}

void rtc_link_on_answer(const char *sdp)
{
    if (g_cx_t0_us > 0 && g_cx_ans_ms < 0) {
        g_cx_ans_ms = cx_elapsed_ms();
    }
    if (s_sess == NULL || sdp == NULL) {
        return;
    }
    if (rtc_session_apply_answer(s_sess, sdp) != 0) {
        ESP_LOGE(TAG, "apply answer failed");
        return;
    }
    if (rtc_session_start(s_sess) != 0) {
        ESP_LOGE(TAG, "session start failed");
    }
}

void rtc_link_on_candidate(const char *cand)
{
    if (s_sess == NULL || cand == NULL) {
        g_cand_dropped++;
        return;
    }
    int r = rtc_session_add_remote_candidate(s_sess, cand);
    snprintf(g_cand_last_str, sizeof(g_cand_last_str), "%s", cand);
    /* ⚠️ 返回值是"新增 pair 数", >=0 即成功 (早期误把 >0 当失败) */
    if (r >= 0) {
        g_cand_ok++;
    } else {
        g_cand_rej++;
        g_cand_last_err = r;
    }
}

void rtc_link_on_bye(void)
{
    destroy_session();
}

bool rtc_link_connected(void)
{
    /* 非阻塞取锁: 重建中返回 false (此时本就不该认为已连接) */
    if (s_sess_lock == NULL || xSemaphoreTake(s_sess_lock, 0) != pdTRUE) {
        return false;
    }
    bool ok = (s_sess != NULL) && rtc_session_connected(s_sess);
    xSemaphoreGive(s_sess_lock);
    return ok;
}

bool rtc_link_session_active(void)
{
    if (s_sess_lock == NULL || xSemaphoreTake(s_sess_lock, 0) != pdTRUE) {
        return true;   /* 拿不到锁 = 正在重建, 保守认为还有会话 */
    }
    bool ok = (s_sess != NULL);
    xSemaphoreGive(s_sess_lock);
    return ok;
}

int rtc_link_send_video(const uint8_t *data, int size)
{
    s_try_cnt++;
    /* 非阻塞取锁: 重建会话期间 (destroy/create) 直接丢掉这一帧,
     * 绝不能让发送任务在这里阻塞或使用已释放的会话。 */
    if (s_sess_lock == NULL || xSemaphoreTake(s_sess_lock, 0) != pdTRUE) {
        s_last_ret = -1;
        return -1;
    }
    int r = -1;
    if (s_sess != NULL) {
        r = rtc_session_send_video(s_sess, data, size, 0);
        s_last_ret = r;
        if (r == 0) {
            s_sent_frames++;
            s_sent_bytes += (uint32_t)size;
        }
    } else {
        s_last_ret = -1;
    }
    xSemaphoreGive(s_sess_lock);
    return r;
}

int rtc_link_send_audio(const uint8_t *data, int size)
{
    if (s_sess_lock == NULL || xSemaphoreTake(s_sess_lock, 0) != pdTRUE) {
        return -1;
    }
    int r = -1;
    if (s_sess != NULL) {
        r = rtc_session_send_audio(s_sess, data, size, 0);
        if (r == 0) {
            s_sent_audio++;
        }
    }
    xSemaphoreGive(s_sess_lock);
    return r;
}

uint32_t rtc_link_pli_count(void)
{
    if (s_sess_lock == NULL || xSemaphoreTake(s_sess_lock, 0) != pdTRUE) {
        return 0;
    }
    uint32_t v = 0;
    if (s_sess != NULL) {
        rtc_session_stats_t st;
        rtc_session_get_stats(s_sess, &st);
        v = st.pli_rx;
    }
    xSemaphoreGive(s_sess_lock);
    return v;
}

uint32_t rtc_link_remb_bps(void)
{
    if (s_sess_lock == NULL || xSemaphoreTake(s_sess_lock, 0) != pdTRUE) {
        return 0;
    }
    uint32_t v = 0;
    if (s_sess != NULL) {
        rtc_session_stats_t st;
        rtc_session_get_stats(s_sess, &st);
        v = st.remb_bps;
    }
    xSemaphoreGive(s_sess_lock);
    return v;
}

uint32_t rtc_link_nack_count(void)
{
    if (s_sess_lock == NULL || xSemaphoreTake(s_sess_lock, 0) != pdTRUE) {
        return 0;
    }
    uint32_t v = 0;
    if (s_sess != NULL) {
        rtc_session_stats_t st;
        rtc_session_get_stats(s_sess, &st);
        v = st.nack_rx;
    }
    xSemaphoreGive(s_sess_lock);
    return v;
}

void rtc_link_get_debug(rtc_link_debug_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    /* 非阻塞取锁: 重建期间返回全 0 (debug 查询每秒一次, 不阻塞调用方) */
    if (s_sess_lock == NULL || xSemaphoreTake(s_sess_lock, 0) != pdTRUE) {
        return;
    }
    if (s_sess == NULL) {
        xSemaphoreGive(s_sess_lock);
        return;
    }
    rtc_session_stats_t st;
    memset(&st, 0, sizeof(st));
    rtc_session_get_stats(s_sess, &st);
    out->state = (int)st.state;
    out->dtls_state = (int)st.dtls_state;
    out->dtls_ok = st.dtls_ok;
    out->dtls_fail = st.dtls_fail;
    out->dtls_rx = st.dtls_rx;
    out->dtls_tx = st.dtls_tx;
    out->ice_pairs = st.ice_pairs;
    out->ice_sent = st.ice_sent;
    out->ice_recv = st.ice_recv;
    out->ice_fail = st.ice_fail;
    out->ice_selected = st.ice_selected;
    out->rtt_ms = st.rtt_ms;
    out->link = st.link;
    out->frames = s_sent_frames;
    out->bytes = s_sent_bytes;
    out->audio = s_sent_audio;
    out->sframes = st.frames_sent;
    out->sbytes = st.bytes_sent;
    out->try_cnt = s_try_cnt;
    out->last_ret = s_last_ret;
    out->sdrop = st.drop;
    out->rtcp_tx = st.rtcp_tx;
    out->rtcp_rx = st.rtcp_rx;
    out->pli = st.pli_rx;
    out->nack = st.nack_rx;
    out->remb_bps = st.remb_bps;
    out->tx_err = st.tx_err;
    out->srtp_profile = st.srtp_profile;
    memcpy(out->tx_dbg, st.tx_dbg, sizeof(out->tx_dbg));
    memcpy(out->remote_ip, st.remote_ip, sizeof(out->remote_ip));
    out->remote_port = st.remote_port;
    out->turn_state = st.turn_state;
    out->turn_tries = st.turn_tries;
    out->turn_chan = st.turn_chan;
    memcpy(out->turn_relay_ip, st.turn_relay_ip, sizeof(out->turn_relay_ip));
    out->turn_relay_port = st.turn_relay_port;
    out->relay_path = (s_sess != NULL) ? rtc_session_is_relay(s_sess) : 0;
    memcpy(out->dtls_err, st.dtls_err, sizeof(out->dtls_err));
    xSemaphoreGive(s_sess_lock);
}

void rtc_link_get_stats(uint32_t *frames, uint32_t *bytes, uint32_t *audio,
                        uint32_t *rtcp_tx, uint32_t *rtcp_rx,
                        uint32_t *pli, uint32_t *nack, int *link, uint32_t *rtt)
{
    rtc_session_stats_t st;
    memset(&st, 0, sizeof(st));
    if (s_sess_lock != NULL && xSemaphoreTake(s_sess_lock, 0) == pdTRUE) {
        if (s_sess != NULL) {
            rtc_session_get_stats(s_sess, &st);
        }
        xSemaphoreGive(s_sess_lock);
    }
    if (frames) { *frames = s_sent_frames; }
    if (bytes) { *bytes = s_sent_bytes; }
    if (audio) { *audio = s_sent_audio; }
    if (rtcp_tx) { *rtcp_tx = st.rtcp_tx; }
    if (rtcp_rx) { *rtcp_rx = st.rtcp_rx; }
    if (pli) { *pli = st.pli_rx; }
    if (nack) { *nack = st.nack_rx; }
    if (link) { *link = st.link; }
    if (rtt) { *rtt = st.rtt_ms; }
}
