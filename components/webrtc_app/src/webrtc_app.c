/**
 * @file webrtc_app.c
 * @brief WebRTC 摄像头启动层 (esp_webrtc + V4L2 M2M 编码 + MQTT 信令)
 *
 * B 方案: 视频用 V4L2 M2M 硬件编码 (esp32p4_rtsp_demo 方式, 可配 QP/GOP):
 *   media_sys_buildup(摄像头) -> esp_webrtc_open(v4l2_m2m_init)
 *   -> enable_peer_connection(false) [等浏览器 join] -> esp_webrtc_start
 *
 * 信令: mqtt_signal (官方 esp_peer_signaling_impl_t 接口的 MQTT 实现)
 * 视频: /dev/video0 (raw) -> /dev/video11 (H.264 M2M) -> esp_peer 发送
 * 音频: 2026-10-16 起产品决策禁用语音对讲 (宏 P4_VOICE_TALK_ENABLE=0, 见 audio_board.h)
 *       → 纯视频会话, SDP 无音频轨道; 宏=1 恢复原双向链路 (mic -> OPUS -> 浏览器;
 *       远端 OPUS -> av_render 解码 -> I2S -> ES8311 -> NS4150B -> 喇叭)
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_webrtc.h"
#include "esp_peer.h"
#include "esp_peer_default.h"
#include "lwip/sockets.h"   /* AF_INET (配对地址 family 判断) */
#include "media_lib_os.h"
#include "media_lib_adapter.h"
#include "media_sys.h"
#include "mqtt_signal.h"
#include "nvskv.h"
#include "webrtc_app.h"
#if CONFIG_RTC_PEER_USE
#include "rtc_link.h"
#endif
#include "audio_board.h"
#include "night_mode.h"
/* v4l2_m2m.h 在 esp_webrtc 组件私有目录, 这里直接 extern 声明 */
extern void v4l2_m2m_fast_start(bool on);   /* 快速出图: 连接后每帧小 IDR, 首帧发出后恢复 */

#define TAG "WEBRTC_APP"

/* ⚠️ 预热发送已回退 (实测无效且有害): send_video 在 ICE 完成前快速返回不阻塞,
 * 无法提前消耗 agent 收尾; 且与 ICE 协商并行发送干扰协商 (ICE 连接时间 3s -> 11s).
 * 首帧延迟本质 = 浏览器 ICE 完成时间 (esp_peer 库行为, 无法绕过). */

/* ==================== ICE (TURN) 环境切换（2026-11-27）====================
 * 凭据优先级: NVS(配网时随 WiFi 下发, 生产为设备号 fullNo) > 编译默认 admin/123456 */
#define TURN_DEF_PORT 3478
/* 生产环境（2026-11-27 切回） */
#define TURN_DEF_HOST "118.195.165.43"
/* 测试环境（切换时注释上一行、放开本行） */
// #define TURN_DEF_HOST "1.15.105.86"
/* 专用 STUN (与 TURN 解耦): 小米 STUN 在 CMCC 网络实测 39ms 响应,
 * 避免把 TURN 服务器同时当 STUN 用 (其 binding 响应常晚于 100ms -> 5 次重试)。 */
#define STUN_DEF_HOST "111.206.174.3"
#define STUN_DEF_PORT 3478
#define ICE_TURN_USER "admin"
#define ICE_TURN_PSW  "123456"

/* 运行时 ICE 配置 (静态 buffer, 指针被 s_ice 长期引用; webrtc_app_start 时装载)
 * 尺寸≥75: host(最多63) + 前缀(5) + ':' + port(最多5) + NUL, 防 format-truncation 告警 */
static char s_stun_url[80] = "stun:" STUN_DEF_HOST ":3478";
static char s_turn_url[80] = "turn:" TURN_DEF_HOST ":3478";
static char s_turn_user[48] = ICE_TURN_USER;
static char s_turn_psw[48]  = ICE_TURN_PSW;

/* TURN 服务器 IPv4 四段（由 load_turn_cfg 从 s_turn_url 解析，用于"是否走中继"判定）
 * ⚠️ 2026-10-26 修复：这里原先写死为**测试服** 1.15.105.86，TURN 切回生产
 *    118.195.165.43 后 relay 判定永远为 false → 中继连接仍按 WAN 2.5M 推流
 *    → 中继出口拥塞（enobufs/丢包/MQTT 心跳超时 → 灰屏）。
 *    现改为跟随 s_turn_url 自动解析，TURN 迁移/NVS 覆盖都不会再走偏。 */
static uint8_t s_turn_ip[4] = { 118, 195, 165, 43 };   /* 生产环境（与 TURN_DEF_HOST 一致） */
/* 测试环境（切换时注释上一行、放开本行） */
// static uint8_t s_turn_ip[4] = { 1, 15, 105, 86 };

static esp_webrtc_handle_t s_webrtc = NULL;
static bool s_connected = false;
/* ⚠️ 码率档位每个会话只定一次。
 * webrtc_app_on_rtc_link_up() 在一条会话里可能被调用多次(重协商/链路回调重入),
 * 而它判 relay 用的是 rtc_link debug 的 relay_path = rtc_session_is_relay()
 * = last_send_relay —— 那是**逐包**刷新的标志: 首个媒体包发出前恒为 0, 之后翻 1,
 * 走 Send Indication 回落时又会翻回 0。实测后果: 同一条 P2P 会话里档位先定成 3M,
 * 再被一次重入改成 RELAY 的 1.25M, ABR 因此重新武装、码率从 3M 掉回 1.25M 重爬一遍。
 * 首次调用时还没有媒体包, 判出来永远是 P2P —— 这正是期望的起手档, 真正的 relay
 * 会话由 ABR 的 relay 粘连逻辑把动态上限压到 2M。 */
static bool s_tier_applied = false;
static int64_t s_last_conn_us = 0;   /* 最近一次 CONNECTED 时刻 (决定 join 重建等待) */
static int  s_video_w = 1920, s_video_h = 1080, s_video_fps = 15;
    /* ⚠️ RTP 时钟铁律: vf 必须小于实际投递率 (esp_peer 预编译库 RTP 时钟驱动 bug).
     * 720p: vf15/实际30 完美; 1080p: 投递已硬限 25fps (media_send_task 40ms 节拍),
     * vf15/实际25 (6000/4000=1.5) 留余量. */
static bool s_reconnecting = false;     /* 重建进行中标志 (防浏览器多次 join 触发并发重建) */
static bool s_pending_join = false;     /* 重建期间收到的新 join: 排队等当前重建完成后处理
                                         * (不丢请求: 第二个浏览器/刷新页面也能连上) */
static volatile int  s_offer_retry = 0;      /* offer 缺 relay 重协商计数 (2026-10-09 S3 引入, 本次对齐) */
static volatile bool s_offer_reneg = false;  /* 重协商重建进行中标志 */
static SemaphoreHandle_t s_peer_mutex = NULL; /* bye(断开)/reconnect(重建) 串行化, 防 esp_peer 并发崩溃 */

/* ==================== ICE / peer 配置 ==================== */
static esp_peer_ice_server_cfg_t s_ice[2] = {
    { .stun_url = s_stun_url, .user = NULL, .psw = NULL },
    { .stun_url = s_turn_url, .user = s_turn_user, .psw = s_turn_psw },
};

/* 从 NVS 装载配网下发的 TURN 配置 (无值保持编译默认)。
 * ⚠️ NVS 读可能走 flash 禁用 cache 路径 —— 只在 webrtc_app_start (main 上下文,
 *    内部 RAM 线程) 调用, 不在 PSRAM 栈任务里直接调用 */
static void load_turn_cfg(void)
{
    char host[64] = TURN_DEF_HOST;
    int  port     = TURN_DEF_PORT;
    char stun_host[64] = STUN_DEF_HOST;
    int  stun_port = STUN_DEF_PORT;
    char user[48] = ICE_TURN_USER;
    char psw[48]  = ICE_TURN_PSW;

    const char *v;
    v = nvsGet("turn_host");
    if (v && v[0]) snprintf(host, sizeof(host), "%s", v);
    v = nvsGet("turn_port");
    if (v && v[0]) {
        int p = atoi(v);
        if (p > 0 && p <= 65535) port = p;
    }
    v = nvsGet("stun_host");
    if (v && v[0]) snprintf(stun_host, sizeof(stun_host), "%s", v);
    v = nvsGet("stun_port");
    if (v && v[0]) {
        int p = atoi(v);
        if (p > 0 && p <= 65535) stun_port = p;
    }
    v = nvsGet("turn_user");
    if (v && v[0]) snprintf(user, sizeof(user), "%s", v);
    v = nvsGet("turn_psw");
    if (v && v[0]) snprintf(psw, sizeof(psw), "%s", v);

    snprintf(s_stun_url, sizeof(s_stun_url), "stun:%s:%d", stun_host, stun_port);
    snprintf(s_turn_url, sizeof(s_turn_url), "turn:%s:%d", host, port);
    snprintf(s_turn_user, sizeof(s_turn_user), "%s", user);
    snprintf(s_turn_psw, sizeof(s_turn_psw), "%s", psw);
    /* 同步解析 TURN 主机为 IPv4 四段（仅支持 IP 字面量；域名则保留上一次/默认值） */
    {
        const char *p = strchr(s_turn_url, ':');   /* 跳过 "turn:" */
        unsigned a = 0, b = 0, c = 0, d = 0;
        if (p && sscanf(p + 1, "%u.%u.%u.%u", &a, &b, &c, &d) == 4 &&
                a < 256 && b < 256 && c < 256 && d < 256) {
            s_turn_ip[0] = (uint8_t)a;
            s_turn_ip[1] = (uint8_t)b;
            s_turn_ip[2] = (uint8_t)c;
            s_turn_ip[3] = (uint8_t)d;
        }
    }
    ESP_LOGI(TAG, "ICE: %s, %s user=%s (%s)", s_stun_url, s_turn_url, s_turn_user,
             nvsExists("turn_user") ? "NVS" : "编译默认");
}

/* esp_peer 默认配置 (官方 demo 对齐: 延长 ICE 超时, 加大 RTP 发送池) */
static esp_peer_default_cfg_t s_peer_default_cfg = {
    /* agent_recv_timeout: 2026-10-26 首帧延迟修复 (8000 -> 100)
     * esp_peer_send_msg(answer) 在 agent 收尾期会被同步阻塞 ≈ 本值:
     * 8000 -> 实测点连接后 2.8~8s 才回 answer; 100 -> ~70ms。
     * 原项目 docs/docs.md §12.2 已逐档实测 8000→2000→500→100:
     *   中继"点连接→出图" 13s -> 4~5s (剩余为 relay 提名 ~2.3s + DTLS ~1.1s, 库行为)。
     * 100 是库默认; 之前把 TURN 服务器同时当 STUN, 其 binding 响应常 >100ms ->
     * 5 次重试, allocate 前白等 ~560ms。现改用专用 STUN (STUN_DEF_HOST, 实测 39ms),
     * 100ms 内响应即可直接 allocate; 现场 STUN 慢时可用 NVS stun_host 覆盖。 */
    .agent_recv_timeout = 100,
    .alive_binding_retries = 10,   /* 原 20 (≈120s)；10≈60s，僵尸 peer 更快拆除 */
    /* ⚠️ 2026-10-27 实测: false(full ICE) 反而让中继 13~15s (双方都发检查 + 提名慢);
     * true(ICE lite) 中继 4~5s。P4 是 offerer/Controlling 时 esp_peer 的 lite 实现
     * 仍按受控方逻辑工作，是当前最优档，不要改成 false。 */
    .ice_use_lite_mode = true,
    .rtp_cfg = {
        .audio_recv_jitter = { .cache_size = 8 * 1024 },
        .video_recv_jitter = { .cache_size = 8 * 1024 },
        /* send_pool 3MB: 官方默认仅 400KB (esp_peer_default.h), 但 1080p 首帧 IDR
         * 实测 1.18MB (785 个 1500B 分片同时占池排队), 官方默认装不下 ->
         * pool 需 ≥ 最大帧 + 重传窗口. 3MB = 一帧 IDR + 余量 (max_resend=8).
         * ⚠️ 8MB 实测浪费 5MB PSRAM (连接后 heap 22.6MB 里 pool 独占 8MB);
         * 调小到 3MB 后需实测 P2P/relay 解码率 (pool 不足会禁用重传 -> 马赛克).
         * send_queue_num 2048 ≈ 3MB/1500B, 与 pool 匹配. */
        .send_pool_size = 3 * 1024 * 1024,
        .send_queue_num = 2048,
        /* max_resend = 1 (2026-10-20 修复文档): 浏览器 NACK 风暴时限制重传放大,
         * 过多重传会挤占发送带宽和 send_pool (重传 -> snd 增大 -> 帧率降)。
         * 剩余丢包靠下一帧 + 丢帧强制 IDR 恢复。 */
        .max_resend_count = 1,
    },
};

/* media_lib 线程调度 + 绑核
 * 2026-11-28 按产品要求重排: **CPU1 = 视频核**, CPU0 = 其余 (信令/MQTT/BLE/UART/网络栈)。
 *   CPU1: h264_feed (直连编码喂帧, prio 21, 见 h264_direct.c) + pc_send (SRTP/RTP 发送)
 *         + rtc_session (自研引擎的收包/RTCP/重传任务)
 *   CPU0: pc_task (信令/ICE)、MQTT、BLE、串口日志、lwIP tcpip 等
 * 目的: 把"编码 + 发送"这条实时链放在同一个核上, 与 MQTT/BLE/UART 的突发完全隔离,
 *       避免其它任务的日志/重连抖动打断发送节奏。
 * ⚠️ 实测两核本来就都很闲 (IDLE1≈98% / IDLE0≈92%), 所以这不是"加算力", 而是"隔离干扰";
 *    若实机出现发送 fps 下降, 可把 pc_send 改回 tskNO_AFFINITY (0x7FFFFFFF)。 */
static void webrtc_thread_scheduler(const char *thread_name, media_lib_thread_cfg_t *thread_cfg)
{
    if (thread_cfg == NULL) return;
    if (thread_name && strcmp(thread_name, "pc_task") == 0) {
        thread_cfg->stack_size = 32 * 1024;
        thread_cfg->core_id = 0;   /* 信令/ICE 主循环 -> CPU0 (非实时) */
    } else if (thread_name && strcmp(thread_name, "pc_send") == 0) {
        thread_cfg->stack_size = 8 * 1024;
        thread_cfg->core_id = 1;   /* 发送/SRTP -> CPU1 (视频核) */
    } else if (thread_name && (strcmp(thread_name, "Adec") == 0 || strcmp(thread_name, "ARender") == 0)) {
        /* 音频已按产品决策停用; 保留分支只为兼容宏打开时不会把解码/渲染挤到 CPU0 */
        thread_cfg->stack_size = 16 * 1024;
        thread_cfg->core_id = 1;
    }
}

/* 码率分档
 *   历史: 2026-10-26 因 4M 撑不住压到 2M；2026-12-01 曾抬到 3M 验证智能码率，
 *   实测 3~3.3M 时 pc_send 21~29%/busy1 38%、单帧尖峰 128KB、整机发热明显上升，
 *   连续播放 20 分钟后出现卡死 -> 2026-12-04 把上限锁回 2M。
 *   2026-12-04（本轮）用户要求 **P2P 与中继同画质** -> 直连档也降到 1280k。
 *   原因见 docs.md §29.26：设备侧实测连在 2.4G ch11（RSSI -37）而 PC 在 5G，
 *   P2P 的那一段永远走 2.4G 空口，周期性 0.5~1.5s 的突发丢包（每 5s 丢 100~300 包）
 *   会把 2M 的突发直接打成 0fps；降到 1.25M 后包率 -37%、单帧尖峰更小，
 *   突发来临时浏览器抖动缓冲能扛过去。
 *   分辨率保持 1920x1080，只限码率，不动分辨率。 */
#define LAN_BITRATE    (1280 * 1024)          /* 1.25M: 局域网直连（与中继同画质） */
#define VIDEO_BITRATE  (1280 * 1024)          /* 1.25M: 公网 P2P */
#define RELAY_BITRATE  (1280 * 1024)          /* 1.25M: TURN relay 连接 */

static int webrtc_event_handler(esp_webrtc_event_t *event, void *ctx)
{
    switch (event->type) {
    case ESP_WEBRTC_EVENT_CONNECTED:
        s_last_conn_us = esp_timer_get_time();
        s_connected = true;
        ESP_LOGI(TAG, "[EVT] WebRTC connected");
        /* 首帧加速 (2026-10-26 / 2026-11-10):
         *   - M2M 路径 (/dev/video11): esp_video 2.3.0 的运行时 set_ctrl 只存值不重配
         *     编码器 -> fast_start/force_keyframe 曾是空操作; 现在由 h264_direct 接管,
         *     新会话首帧由"强制 IDR"保证 (不再依赖 GOP 大小)。
         *   - 直连路径 (CONFIG_ESP_WEBRTC_VIDEO_ENC_DIRECT): 关键帧与码率都可在线生效。 */
        /* B 方案: 连接后设置视频码率 (重启会话时应用到新建编码器)
         * 4G 优化: 按配对地址识别连接类型选码率
         *   - relay: 配对地址 = TURN 服务器（当前 118.195.165.43，自动跟随 s_turn_url）
         *     → App 在 4G，媒体经 TURN 中转，VPS 带宽有限 → 降到 RELAY_BITRATE 保流畅
         *   - LAN(私网): 直连 → LAN_BITRATE（画质优先）
         *   - 公网 srflx P2P: 保持 VIDEO_BITRATE
         * ⚠️ relay 判定 IP 由 s_turn_ip 提供（load_turn_cfg 从 s_turn_url 解析），
         *    不要再写死 IP —— 曾因写死测试服地址导致中继永远判不出。 */
        if (s_webrtc) {
            int target = VIDEO_BITRATE;
            esp_peer_handle_t ph = NULL;
            if (esp_webrtc_get_peer_connection(s_webrtc, &ph) == 0 && ph) {
                esp_peer_addr_t paired;
                if (esp_peer_get_paired_addr(ph, &paired) == ESP_PEER_ERR_NONE
                        && paired.family == AF_INET) {
                    bool is_turn = paired.ipv4[0] == s_turn_ip[0] &&
                                   paired.ipv4[1] == s_turn_ip[1] &&
                                   paired.ipv4[2] == s_turn_ip[2] &&
                                   paired.ipv4[3] == s_turn_ip[3];
                    bool is_lan  = (paired.ipv4[0] == 10) ||
                                   (paired.ipv4[0] == 192 && paired.ipv4[1] == 168) ||
                                   (paired.ipv4[0] == 172 && paired.ipv4[1] >= 16 && paired.ipv4[1] <= 31) ||
                                   (paired.ipv4[0] == 100 && paired.ipv4[1] >= 64 && paired.ipv4[1] <= 127);
                    if (is_turn) target = RELAY_BITRATE;
                    else if (is_lan) target = LAN_BITRATE;
                    ESP_LOGI(TAG, "conn paired=%d.%d.%d.%d path=%s link_target=%d",
                             paired.ipv4[0], paired.ipv4[1], paired.ipv4[2], paired.ipv4[3],
                             is_turn ? "RELAY(TURN)" : (is_lan ? "LAN" : "WAN"), target);
                }
            }
            /* esp_video 2.3.0 的运行时 set_ctrl 只存值不重配编码器 -> M2M 路径下
             * 本次会话仍用启动时的 800k@GOP10 预算 (25fps 实际≈2M)。
             * 直连 esp_h264 路径下 set_bitrate 是**真生效**的 (rc_set_bt_fps),
             * 所以这里把分档结果真正下发, relay 的 1.75M 才会落地。 */
#if CONFIG_ESP_WEBRTC_VIDEO_ENC_DIRECT
            int berr = esp_webrtc_set_video_bitrate(s_webrtc, (uint32_t)target);
            ESP_LOGI(TAG, "encoder direct(esp_h264) link_target=%d apply=%d", target, berr);
#else
            ESP_LOGI(TAG, "encoder budget=800k@GOP10 (actual ~2M); runtime bitrate switch is no-op");
#endif
        }
        /* M2M 路径: 编码器 QP/GOP 由 v4l2_m2m.c 在 v4l2_m2m_init 时通过 V4L2 控件写入;
         * 直连路径: 参数在 h264_direct.c 创建编码器时写入, 运行时码率走 set_bitrate。 */
        break;
    case ESP_WEBRTC_EVENT_DISCONNECTED:
        s_connected = false;
        s_tier_applied = false;   /* 会话结束: 下次 link up 重新定档 */
        ESP_LOGI(TAG, "[EVT] WebRTC disconnected");
        break;
    case ESP_WEBRTC_EVENT_CONNECT_FAILED:
        s_tier_applied = false;
        ESP_LOGW(TAG, "[EVT] WebRTC connect failed");
        break;
    default:
        break;
    }
    return 0;
}

/* relay 模式仍需设备侧 TURN: 实测"设备仅 STUN(srflx) + 浏览器 TURN"在 esp_peer
 * agent 上直接 CONNECT_FAILED (relay 远端候选无法在无 TURN 分配时配对)。
 * 专用 STUN 已把 gather 从 ~1.0s 降到 ~0.33s; TURN 保持双保险。 */
static void apply_ice_mode(void)
{
    if (s_webrtc == NULL) {
        return;
    }
    bool relay = mqtt_signal_relay_only();
    int ret = esp_webrtc_set_ice_servers(s_webrtc, s_ice, 2);
    ESP_LOGI(TAG, "ICE mode=%s servers=2 ret=%d (stun=%s turn=%s)",
             relay ? "RELAY" : "P2P", ret,
             s_ice[0].stun_url, s_ice[1].stun_url);
}

/* 浏览器 {"type":"join"} -> CUSTOMIZED("join") -> 建连.
 * 若已连接则异步断开重建 (不能在信令回调上下文直接 pc_close -> esp_peer 任务等回调死锁) */
static void reconnect_task(void *arg)
{
    esp_webrtc_handle_t handle = (esp_webrtc_handle_t)arg;
    ESP_LOGI(TAG, "Reconnect: disable old connection then re-enable");
    if (handle == NULL || s_webrtc != handle) {
        s_reconnecting = false;
        vTaskDelete(NULL);
        return;
    }
    /* 互斥: 与 bye_task 串行, 避免 bye(断开) 与 join(重建) 并发操作 esp_peer
     * -> agent disconnect 重复触发 -> spinlock 断言崩溃 (实测第4次切换). */
    if (s_peer_mutex) xSemaphoreTake(s_peer_mutex, portMAX_DELAY);
    /* ⚠️ 轮数上限 3: 页面 join 超时重发会持续喂 pending_join -> 无限重建 ->
     * agent 永远协商不完 -> send_video 永久阻塞 -> 池满 -> IDR 风暴 -> 不出图 (实测!) */
    for (int rounds = 0; rounds < 3; rounds++) {
        /* 新播放请求优先: 无条件先关旧连接 (含协商中/残留 pc) 再重新 enable */
        esp_webrtc_enable_peer_connection(handle, false);
        /* 旧连接关闭到重开的最小间隔: 原 500ms, 实测 200ms 足够等 agent 释放资源。
         * 2026-10-26 首帧延迟: 首次连接(开机后从未 CONNECTED)没有旧 agent 需要释放,
         * 只等 20ms -> 中继首帧再省 ~180ms; 3s 内刚断开的会话仍等 200ms 保稳。 */
        int delay_ms = (s_last_conn_us == 0 ||
                        esp_timer_get_time() - s_last_conn_us > 3000000) ? 20 : 200;
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
        apply_ice_mode();   /* P2P: STUN+TURN; relay: 仅 STUN (浏览器 TURN 中继) */
        if (s_webrtc == handle) {
            esp_webrtc_enable_peer_connection(handle, true);
        }
        s_reconnecting = false;   /* 清除重建标志, 允许后续 join 触发新重建 */
        if (!s_pending_join) {
            break;                /* 无排队请求, 结束 */
        }
        /* 重建期间又来了新 join: 排队处理 (最多 2 轮), 轮间 1s 让 agent 稳定 */
        s_pending_join = false;
        s_reconnecting = true;
        ESP_LOGI(TAG, "Pending join: reconnect again for newest playback request");
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    s_pending_join = false;   /* 超出轮数上限: 丢弃多余 join, 防止死循环 */
    s_reconnecting = false;
    if (s_peer_mutex) xSemaphoreGive(s_peer_mutex);
    vTaskDelete(NULL);
}

/* ==================== offer relay 兜底 (2026-10-09 S3 引入, 本次对齐) ==================== */
/* 背景: esp_peer ICE gather 时序竞态 —— TURN 分配成功("Get candidate success")与
 * SDP 组包偶发不同步, 导致 offer 偶尔缺 "typ relay" 候选。无 relay 时: 跨网(蜂窝)
 * 对端无设备中继可用, 打洞必失败; 局域网直连不受影响。
 * 策略: mqtt_signal 发现缺 relay 的 offer → webrtc_app_offer_wants_renegotiate():
 *   - 允许重试(≤2 次且无并发重建): 吞掉该 offer, 异步 disable/enable 重建 → 新 gather
 *   - 不允许: 返回 false → mqtt_signal 强发保底 (最坏退化为原行为, 不会卡死) */

/* 重协商重建任务 (与 reconnect_task 同款两段式, 复用 s_peer_mutex 串行化) */
static void offer_reneg_task(void *arg)
{
    ESP_LOGW(TAG, "Offer relay 兜底: 重建 peer connection 再 gather (第 %d 次)", s_offer_retry);
    if (s_peer_mutex) xSemaphoreTake(s_peer_mutex, portMAX_DELAY);
    esp_webrtc_handle_t handle = s_webrtc;
    if (handle) {
        esp_webrtc_enable_peer_connection(handle, false);
        vTaskDelay(pdMS_TO_TICKS(200));   /* 等 agent 释放资源 (同 reconnect_task) */
        if (s_webrtc == handle) {
            esp_webrtc_enable_peer_connection(handle, true);
        }
    }
    s_offer_reneg = false;
    if (s_peer_mutex) xSemaphoreGive(s_peer_mutex);
    vTaskDelete(NULL);
}

/* 供 mqtt_signal 在"offer 缺 relay"时询问: true=吞掉本次 offer(已调度重建),
 * false=直接发送(重试耗尽/无法重建时强发保底) */
bool webrtc_app_offer_wants_renegotiate(void)
{
    if (s_webrtc == NULL || s_offer_reneg || s_reconnecting) {
        return false;   /* 未运行/重协商已在进行/join 重建中 → 不强吞 */
    }
    if (s_offer_retry >= 2) {
        return false;   /* 重试耗尽 → 强发保底 (避免对端永远收不到 offer) */
    }
    s_offer_retry++;
    s_offer_reneg = true;
    if (xTaskCreatePinnedToCore(offer_reneg_task, "offer_reneg", 4096, NULL, 5, NULL, 0) != pdPASS) {
        s_offer_reneg = false;
        return false;   /* 任务创建失败 → 强发 */
    }
    return true;
}

/* offer 已带 relay 候选发出 → 清零重试计数 */
void webrtc_app_offer_relay_ok(void)
{
    s_offer_retry = 0;
}

/* 浏览器 {"type":"bye"} -> CUSTOMIZED("bye") -> 异步断开清理.
 * 不能在信令回调上下文直接 pc_close (esp_peer 任务等回调死锁), 用独立任务.
 * 互斥: 与 reconnect_task 串行, 防 bye/join 并发导致 esp_peer spinlock 崩溃. */
static void bye_task(void *arg)
{
    ESP_LOGI(TAG, "Bye: disconnect peer connection");
    if (s_peer_mutex) xSemaphoreTake(s_peer_mutex, portMAX_DELAY);
    if (s_webrtc) {
        esp_webrtc_enable_peer_connection(s_webrtc, false);
    }
    if (s_peer_mutex) xSemaphoreGive(s_peer_mutex);
    vTaskDelete(NULL);
}

static int on_custom_data(esp_webrtc_custom_data_via_t via, uint8_t *data, int size, void *ctx)
{
    if (via == ESP_WEBRTC_CUSTOM_DATA_VIA_SIGNALING && data) {
        if (size == 4 && memcmp(data, "join", 4) == 0) {
            ESP_LOGI(TAG, "Browser join received, enable peer connection");
            if (s_connected) {
                /* 单 peer 模型: 第二个观看端 join 会触发重建并踢掉原观看端。
                 * 现场必须只保留一个页面 (2026-10-20 修复文档 §6)。 */
                ESP_LOGW(TAG, "新的观看端 join: 单 peer 模型将踢掉原观看端 (一台设备只支持一个观看者)");
            }
            s_offer_retry = 0;   /* 新播放请求: 重置 offer relay 兜底计数 (对齐 S3) */
            night_mode_report_view();   /* 观看者加入: 同步实时画面状态 (App 角标日夜刷新) */
            if (s_webrtc) {
                if (s_reconnecting) {
                    /* 新播放请求: 排队 (当前重建完成后自动再重建一次连到最新请求) */
                    s_pending_join = true;
                    ESP_LOGI(TAG, "Join during reconnect, queued for next round");
                } else {
                    /* 统一走异步重建: enable(false) 彻底清理残留 pc (协商中/配对中/失败态)
                     * -> enable(true) 全新 pc. 首次连接同样适用 (多 ~500ms, 换来状态干净).
                     * ⚠️ 不能在信令回调上下文直接 pc_close -> esp_peer 任务等回调死锁卡死;
                     * 且直接 enable(true) 会被 esp_webrtc 内部 "协商中防重" 忽略 -> 旧 pc
                     * 残留永远连不上 (实测切换传输模式后死锁). */
                    s_reconnecting = true;
                    if (xTaskCreatePinnedToCore(reconnect_task, "reconnect", 4096, s_webrtc, 5, NULL, 0) != pdPASS) {
                        s_reconnecting = false;
                        ESP_LOGE(TAG, "Failed to create reconnect_task");
                    }
                }
            }
        } else if (size == 3 && memcmp(data, "bye", 3) == 0) {
            /* 浏览器 bye (手动断开/切换模式) -> 异步断开清理.
             * ⚠️ 无条件清理: 不能加 s_connected 条件 —— 未成功连接的残留 pc
             * (协商中/配对中) 不清理会导致后续 join 全部被防重忽略 (死锁). */
            ESP_LOGI(TAG, "Browser bye received, schedule disconnect");
            if (s_webrtc) {
                if (xTaskCreatePinnedToCore(bye_task, "bye", 4096, NULL, 5, NULL, 0) != pdPASS) {
                    ESP_LOGE(TAG, "Failed to create bye_task");
                }
            }
        }
    }
    return 0;
}

/* ==================== 启动 (独立大栈任务) ==================== */
typedef struct {
    char room[64];
} start_arg_t;

static void webrtc_app_task(void *arg)
{
    start_arg_t *sa = (start_arg_t *)arg;

    /* 0. 屏蔽 esp_peer 内部高频日志 (PEER_DEF 每 ~10ms 一条, UART busy-wait 占满 CPU
     *    -> IDLE0 饿死触发 task_wdt, 也会把其它日志刷掉) */
    esp_log_level_set("PEER_DEF", ESP_LOG_WARN);
    /* UDPH (libpeer UDP 发送): 每个 RTP 包一条 "sendto us len=N", 播放时 25fps×多包
     * 疯狂刷屏且拖慢发送 (串口 busy-wait), 必须屏蔽到 WARN */
    esp_log_level_set("UDPH", ESP_LOG_WARN);
    /* 3A (esp_ipa AWB) 模型失配警告降噪: 不同光源色温下 rg/bg 在参考半径外是正常现象,
     * 算法仍会近似收敛, WARN 刷屏无意义; AE/AGC 不受影响 (INFO 级别以下不输出).
     * ⚠️ 2026-11-28: ERROR -> WARN。原来压到 ERROR 等于把"画面时不时闪烁/偶发单帧
     * 亮度跳变"的唯一现场证据关掉了 (实测 20s 内出现 1 次单帧 luma +21 又回落,
     * 而设备侧 get=750 ok=750 qfull=0 big=0, 不是丢帧, 只能从 AE 步进里找原因)。
     * AWB/AE/AGC 三条 3A 通道统一留 WARN, 便于现场定位光照突变时的过冲。 */
    esp_log_level_set("esp_ipa_awb", ESP_LOG_WARN);
    esp_log_level_set("esp_ipa_agc", ESP_LOG_WARN);
    esp_log_level_set("esp_ipa_ian", ESP_LOG_WARN);

    /* 1. 初始化 media_lib_sal (esp_peer/esp_webrtc 依赖 os/socket/tls 适配器) */
    if (media_lib_add_default_adapter() != ESP_OK) {
        ESP_LOGE(TAG, "media_lib_add_default_adapter failed");
    }
    /* 互斥量: 保护 peer 连接启停 (bye/reconnect 串行化, 防并发崩溃) */
    s_peer_mutex = xSemaphoreCreateMutex();

    /* 2. 预生成 DTLS 证书 (首次较慢) */
    esp_peer_pre_generate_cert();

    /* 3. 构建媒体系统 (esp_capture 视频管道) */
    if (media_sys_buildup() != 0) {
        ESP_LOGE(TAG, "Media system buildup failed");
        free(sa);
        vTaskDelete(NULL);
        return;
    }
    esp_webrtc_media_provider_t provider = {};
    media_sys_get_provider(&provider);

    /* 4. MQTT 信令配置 */
    mqtt_signal_cfg_t sig_cfg = {0};
    snprintf(sig_cfg.room_id, sizeof(sig_cfg.room_id), "%s", sa->room);

    /* 5. esp_webrtc 配置 (官方 API) */
    esp_webrtc_cfg_t cfg = {
        .signaling_impl = mqtt_signaling_get_impl(),
        .signaling_cfg = {
            /* 信令 broker：实际复用 mqttClient 的唯一连接（见 mqtt_signal.c），
             * 此处仅作占位，务必与 mqttClient.h 的 MQTT_BROKER_URI 保持一致 */
            /* 生产环境（2026-11-27 切回） */
            .signal_url = (char *)"mqtt://mqtt.service.dingdingyu.cn:1883",
            /* 测试环境（切换时注释上一行、放开本行） */
            // .signal_url = (char *)"mqtt://1.15.105.86",
            .extra_cfg = &sig_cfg,
            .extra_size = sizeof(sig_cfg),
        },
        .peer_impl = esp_peer_get_default_impl(),
        .peer_cfg = {
            .server_lists = s_ice,
            .server_num = 2,
            .ice_trans_policy = ESP_PEER_ICE_TRANS_POLICY_ALL,
            .video_info = {
                .codec = ESP_PEER_VIDEO_CODEC_H264,
                .width = s_video_w,
                .height = s_video_h,
                .fps = s_video_fps,
            },
#if P4_VOICE_TALK_ENABLE
            /* 音频: ES8311 双向对讲 SEND_RECV (mic -> OPUS -> 浏览器;
             * 浏览器 -> OPUS -> 解码 -> I2S -> ES8311 -> 喇叭) */
            .audio_info = {
                .codec = ESP_PEER_AUDIO_CODEC_OPUS,
                /* ⚠️ 48000: RTP 音频时间戳按 sample_rate 节奏 (实测 ts 增量 960 = 20ms@48k).
                 * ES8311 硬件 16k, esp_capture 管道用 esp_asrc 重采样到 48k 编码 (SDP
                 * opus/48000/2 标准); 若用 16000 -> 浏览器按 48k 时钟播 16k 内容 -> 3 倍速. */
                .sample_rate = 48000,
            },
#endif
            .video_dir = ESP_PEER_MEDIA_DIR_SEND_ONLY,
#if P4_VOICE_TALK_ENABLE
            .audio_dir = ESP_PEER_MEDIA_DIR_SEND_RECV,
#else
            /* 2026-10-16 产品决策: P4 取消语音对讲 (宏见 audio_board.h) ——
             * audio_info.codec=0 + audio_dir=NONE: SDP 无音频 m-line,
             * esp_webrtc pc_start 不建音频 sink, _media_send 跳过音频. */
            .audio_dir = ESP_PEER_MEDIA_DIR_NONE,
#endif
            .enable_data_channel = false,
            .no_auto_reconnect = true,   /* 等浏览器 join 再协商 */
            .on_custom_data = on_custom_data,
            .extra_cfg = &s_peer_default_cfg,
            .extra_size = sizeof(s_peer_default_cfg),
        },
    };

    /* 6. 打开 + 设置 provider + 事件 + 关闭自动协商 + 线程调度 + 启动 */
    if (esp_webrtc_open(&cfg, &s_webrtc) != 0) {
        ESP_LOGE(TAG, "esp_webrtc_open failed");
        free(sa);
        vTaskDelete(NULL);
        return;
    }
    esp_webrtc_set_media_provider(s_webrtc, &provider);
    esp_webrtc_set_event_handler(s_webrtc, webrtc_event_handler, NULL);
    /* B 方案: 视频编码由 V4L2 M2M (/dev/video11) 提供, 编码器常驻
     * (esp_webrtc_start 启动, 不随连接启停 -> 对齐 esp32p4_rtsp_demo "encoders keep
     * running", 避免反复 stop/start 累积状态 -> 参考链断裂 -> 绿屏).
     * 未连接时仍持续取帧编码, 连接后直接发送. */
    /* 等浏览器 join 再建连 */
    esp_webrtc_enable_peer_connection(s_webrtc, false);
    media_lib_thread_set_schedule_cb(webrtc_thread_scheduler);

    if (esp_webrtc_start(s_webrtc) != 0) {
        ESP_LOGE(TAG, "esp_webrtc_start failed");
        esp_webrtc_close(s_webrtc);
        s_webrtc = NULL;
        free(sa);
        vTaskDelete(NULL);
        return;
    }
    /* 编码器预算在 v4l2_m2m_init/start 之前已写入:
     *   - M2M 路径: M2M_BITRATE=800k@GOP10 (800k/10 = 10KB/帧, 25fps 实际 ≈2M)
     *   - 直连路径: h264_direct.c 的 2M@GOP50 (码率即真实目标, 连接后按分档改写) */
#if CONFIG_ESP_WEBRTC_VIDEO_ENC_DIRECT
    ESP_LOGI(TAG, "WebRTC camera started, room=%s (waiting join, encoder=direct esp_h264 2M@GOP90)",
             sa->room);
#else
    ESP_LOGI(TAG, "WebRTC camera started, room=%s (waiting join, encoder budget=800k@GOP10≈2M)",
             sa->room);
#endif

    free(sa);
    vTaskDelete(NULL);
}

#if CONFIG_RTC_PEER_USE
/* 从 "stun:host:port" / "turn:host:port?transport=tcp" 解析 host/port。
 * 与 esp_peer 路径复用同一份 s_stun_url / s_turn_url（含 NVS 覆盖后的值）。 */
static bool ice_url_host_port(const char *url, char *host, size_t host_cap, uint16_t *port)
{
    if (url == NULL || host == NULL || port == NULL) {
        return false;
    }
    const char *p = strchr(url, ':');
    if (p == NULL) {
        return false;
    }
    p++;
    const char *end = p;
    while (*end != 0 && *end != ':' && *end != '?' && *end != '/') {
        end++;
    }
    size_t n = (size_t)(end - p);
    if (n == 0 || n >= host_cap) {
        return false;
    }
    memcpy(host, p, n);
    host[n] = '\0';
    *port = 3478;
    if (*end == ':') {
        int v = 0;
        for (const char *q = end + 1; *q >= '0' && *q <= '9'; q++) {
            v = v * 10 + (*q - '0');
        }
        if (v > 0 && v <= 65535) {
            *port = (uint16_t)v;
        }
    }
    return true;
}

/* rtc_peer 初始化: 注入 STUN/TURN 并建会话锁 (发布回调由 mqtt_signal 注入) */
static void rtc_link_apply_ice(void)
{
    char host[64];
    uint16_t port = 3478;
    if (ice_url_host_port(s_stun_url, host, sizeof(host), &port)) {
        rtc_link_set_stun(host, port);
    }
    port = 3478;
    if (ice_url_host_port(s_turn_url, host, sizeof(host), &port)) {
        rtc_link_set_turn(host, port, s_turn_user, s_turn_psw);
    }
    rtc_link_init();
}
#endif

#if CONFIG_RTC_PEER_USE
/* rtc_peer 链路建立回调 (移植自 p4cam): esp_peer 的 CONNECTED 回调在 rtc 路径下不会
 * 触发, 所以按实际路径 (relay / 私网 P2P / 公网 P2P) 下发码率档位的工作挪到这里。
 * 由 esp_webrtc.c 以弱符号调用。 */
/* 首帧码率突发: 1080p IDR ~34KB, 按 2M 串行化要 136ms —— 这是 "connected→首帧"
 * 里最大的一段。连接建立后先用 2x 目标码率(上限 4M)把首帧发出去, 600ms 后回落:
 * IDR 传输缩到 ~70ms。只用短窗口, 因为实测 2.4G 上行**持续** 4M 会 enobufs。 */
static volatile bool s_burst_running;
static uint32_t      s_burst_restore_bps;

static void ff_burst_restore_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(400));
    /* ⚠️ 这里**不能**判断 s_connected: 它只在 esp_peer 的 CONNECTED 事件里置位,
     * 而 rtc_peer 路径下该事件不触发 (串口里从来没有 "[EVT] WebRTC connected"),
     * s_connected 恒为 false -> 回落永远不执行 -> 编码器整场跑在 2x 码率
     * (中继 3.6M / LAN 4M), 持续丢包把 ABR 一路压到 floor, 中继直接卡成幻灯片。
     * 只要 s_webrtc 还在就回落。 */
    if (s_webrtc != NULL) {
        esp_webrtc_set_video_bitrate(s_webrtc, s_burst_restore_bps);
        ESP_LOGI(TAG, "[RTC] first-frame burst end -> %u bps", (unsigned)s_burst_restore_bps);
    }
    s_burst_running = false;
    vTaskDelete(NULL);
}

void webrtc_app_on_rtc_link_up(void)
{
    if (s_webrtc == NULL) {
        return;
    }
    if (s_tier_applied) {
        /* 同一会话只定一次档, 见 s_tier_applied 处的说明 */
        return;
    }
    s_tier_applied = true;
    rtc_link_debug_t dbg;
    memset(&dbg, 0, sizeof(dbg));
    rtc_link_get_debug(&dbg);
    bool is_turn = (dbg.relay_path != 0);
    bool is_lan = false;
    if (!is_turn && dbg.remote_ip[0] != 0) {
        unsigned o1 = 0, o2 = 0;
        if (sscanf(dbg.remote_ip, "%u.%u", &o1, &o2) == 2) {
            is_lan = (o1 == 10) ||
                     (o1 == 192 && o2 == 168) ||
                     (o1 == 172 && o2 >= 16 && o2 <= 31) ||
                     (o1 == 100 && o2 >= 64 && o2 <= 127);
        }
    }
    int target = VIDEO_BITRATE;
    if (is_turn) {
        target = RELAY_BITRATE;
    } else if (is_lan) {
        target = LAN_BITRATE;
    }
    esp_err_t berr = esp_webrtc_set_video_bitrate(s_webrtc, (uint32_t)target);
    ESP_LOGI(TAG, "[RTC] link up remote=%s:%u path=%s link_target=%d apply=%d",
             dbg.remote_ip[0] ? dbg.remote_ip : "?", dbg.remote_port,
             is_turn ? "RELAY(TURN)" : (is_lan ? "LAN" : "WAN"), target, (int)berr);
    /* ⚠️ 突发倍数 2x -> 1.25x: 链路是瓶颈时"调高码率"并不能让 IDR 更快到达,
     * 只会让编码器把 IDR 编得更大(实测 2x 时单个 IDR 73KB), 把驱动队列压爆。
     * 现在只是给首帧留一点额度, 不再制造 250KB 级的开局突刺。 */
    uint32_t burst = (uint32_t)target + (uint32_t)target / 4u;
    if (burst > 4u * 1024u * 1024u) {
        burst = 4u * 1024u * 1024u;
    }
    if (burst > (uint32_t)target && !s_burst_running) {
        s_burst_restore_bps = (uint32_t)target;
        s_burst_running = true;
        esp_webrtc_set_video_bitrate(s_webrtc, burst);
        if (xTaskCreatePinnedToCore(ff_burst_restore_task, "ff_burst", 3072, NULL, 4, NULL, 0) != pdPASS) {
            s_burst_running = false;
            esp_webrtc_set_video_bitrate(s_webrtc, (uint32_t)target);
            ESP_LOGW(TAG, "[RTC] first-frame burst task failed, keep %d bps", target);
        } else {
            ESP_LOGI(TAG, "[RTC] first-frame burst %u bps for 400ms, then %d",
                     (unsigned)burst, target);
        }
    }
}
#endif /* CONFIG_RTC_PEER_USE */

/* 启动入口 */
int webrtc_app_start(const char *room_id)
{
    if (s_webrtc != NULL) {
        ESP_LOGW(TAG, "Already started");
        return 0;
    }
    /* 装载配网下发的 TURN 配置 (此处在内部 RAM 线程; PSRAM 栈任务禁读 NVS) */
    load_turn_cfg();
#if CONFIG_RTC_PEER_USE
    /* 自研 rtc_peer: 复用上面解析出的 STUN/TURN (与 esp_peer 路径同源) */
    rtc_link_apply_ice();
#endif
    start_arg_t *sa = calloc(1, sizeof(start_arg_t));
    if (sa == NULL) {
        return -1;
    }
    if (room_id) {
        snprintf(sa->room, sizeof(sa->room), "%s", room_id);
    } else {
        snprintf(sa->room, sizeof(sa->room), "%s", "default");
    }
    /* 大栈任务: esp_webrtc_open 内部有证书生成等重计算 */
    if (xTaskCreatePinnedToCore(webrtc_app_task, "webrtc_app", 32 * 1024, sa, 5, NULL, 0) != pdPASS) {
        free(sa);
        return -1;
    }
    return 0;
}

void webrtc_app_stop(void)
{
    if (s_webrtc) {
        esp_webrtc_close(s_webrtc);
        s_webrtc = NULL;
    }
    media_sys_deinit();
    s_connected = false;
    s_tier_applied = false;
}

bool webrtc_app_is_connected(void)
{
    return s_connected;
}

esp_webrtc_handle_t webrtc_app_get_handle(void)
{
    return s_webrtc;
}
