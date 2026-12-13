/**
 * ESPRESSIF MIT License
 *
 * Copyright (c) 2025 <ESPRESSIF SYSTEMS (SHANGHAI) CO., LTD>
 *
 * Permission is hereby granted for use on all ESPRESSIF SYSTEMS products, in which case,
 * it is free of charge, to any person obtaining a copy of this software and associated
 * documentation files (the "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the Software is furnished
 * to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all copies or
 * substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
 * FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 */

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/time.h>
#include <sys/param.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "media_lib_os.h"
#include "esp_timer.h"
#include "esp_webrtc.h"
#include "esp_codec_dev.h"
#include "esp_webrtc_defaults.h"
#include "esp_capture_sink.h"
/* B 方案: V4L2 M2M 硬件编码 (esp32p4_rtsp_demo 方式), 替代 esp_capture 内部编码器 */
#include "v4l2_m2m.h"
#if CONFIG_RTC_PEER_USE
/* 自研 rtc_peer (移植自 p4cam): 信令已由 mqtt_signal 路由, 这里只用它的链路状态与
 * 媒体发送出口; esp_peer 仍会被创建但不再用于媒体 (方便失败时回退)。 */
#include "rtc_link.h"
#include "bles.h"     /* 播放门控: 停止/恢复 BLE 广播 (C5 的 BLE 与 WiFi 共用射频) */
static bool s_rtc_link_up = false;   /* 上一轮的链路状态 (用于进/出会话的边缘触发) */
#endif

/* 强制引用 udp_hook.c 的强 udp_socket_sendto 覆盖 (WEAK 版在 esp_peer 组件):
 * 归档库按需提取, 无人引用则 udp_hook.o 不进链接, WEAK 版本胜出 -> 平滑发包失效.
 * used 全局变量引用函数地址, 链接器必然提取 udp_hook.o. */
extern int udp_socket_sendto(void *udp_socket, void *addr, const unsigned char *buf, int len);
static const void *s_udp_hook_keep __attribute__((used)) = (const void *)&udp_socket_sendto;

/* media_send_task 轮询间隔 (ms): 40ms 匹配视频编码 25fps (40ms/帧), 与编码节奏对齐,
 * 减少 CPU 开销 (esp_peer_send_video 调用频率减半), 循环取空队列保证不丢帧.
 * ⚠️ 曾用 20ms 轮询 (每帧轮询 2 次), 浪费 CPU; 40ms 轮询一次最多积累 1~2 帧,
 * while 循环取空仍满 25fps. */
#define AUDIO_FRAME_INTERVAL (5)
#define VIDEO_TARGET_FPS    (25)   /* 硬限投递帧率: 每帧严格 40ms 节奏, 编码快则补 sleep,
                                       * 编码慢则让行 (1080p enc ~35-40ms, 基本刚好) */
#define VIDEO_FRAME_INTERVAL_US (1000000 / VIDEO_TARGET_FPS)
#define STR_SAME(a, b)       (strncmp(a, b, sizeof(b) - 1) == 0)
#define GOTO_LABEL_ON_NULL(label, ptr, code) if (ptr == NULL) {   \
    ret = code;                                                   \
    goto label;                                                   \
}

#define SAFE_FREE(ptr) if (ptr) {   \
    free(ptr);                      \
    ptr = NULL;                     \
}
#define PC_EXIT_BIT      (1 << 0)
#define PC_PAUSED_BIT    (1 << 1)
#define PC_RESUME_BIT    (1 << 2)
#define PC_SEND_QUIT_BIT (1 << 3)

#define SET_WAIT_BITS(bit) media_lib_event_group_set_bits(rtc->wait_event, bit)
/* 等待事件位时使用有限超时 (3s), 不能无限等:
 * 若 pc_send 阻塞在 esp_peer_send_video (send_pool 满) 或 pc_task 未能启动,
 * MEDIA_LIB_MAX_LOCK_TIME 无限等待会让 stop_stream/pc_close 永久死锁 (设备卡死无日志).
 * 超时后继续清理, 避免挂死. */
#define WAIT_BITS_TIMEOUT_MS (3000)
#define WAIT_FOR_BITS(bit)                                                          \
    media_lib_event_group_wait_bits(rtc->wait_event, bit, WAIT_BITS_TIMEOUT_MS);    \
    media_lib_event_group_clr_bits(rtc->wait_event, bit)

typedef enum {
    WEBRTC_PRE_SETTING_MASK_AUDIO_BITRATE = (1 << 0),
    WEBRTC_PRE_SETTING_MASK_VIDEO_BITRATE = (1 << 1),
    WEBRTC_PRE_SETTING_MASK_ALL           = 0xFF,
} webrtc_pre_setting_mask_t;

typedef struct {
    uint32_t audio_bitrate;
    uint32_t video_bitrate;
    uint16_t preset_mask;
} webrtc_pre_setting_t;

typedef struct {
    esp_webrtc_cfg_t             rtc_cfg;
    esp_peer_handle_t            pc;
    esp_peer_signaling_handle_t  signaling;
    esp_peer_state_t             peer_state;
    bool                         running;
    bool                         pause;
    media_lib_event_grp_handle_t wait_event;
    esp_webrtc_event_handler_t   event_handler;
    esp_peer_role_t              ice_role;
    void                        *ctx;
    // These field will change to esp_media_stream in the near feature

    esp_timer_handle_t            send_timer;
    bool                          send_going;
    esp_webrtc_media_provider_t   media_provider;
    esp_capture_sink_handle_t     capture_path;
    esp_codec_dev_handle_t        play_handle;
    esp_peer_audio_stream_info_t  recv_aud_info;
    esp_peer_video_stream_info_t  recv_vid_info;
    bool                          pending_connect;
    esp_peer_signaling_ice_info_t ice_info;
    bool                          ice_info_loaded;
    bool                          signaling_connected;
    bool                          no_auto_capture;
    webrtc_pre_setting_t          pre_setting;

    uint8_t *aud_fifo;
    uint32_t aud_fifo_size;
    // For debug only
    uint32_t vid_send_pts;
    uint32_t aud_send_pts;
    uint32_t aud_recv_pts;
    uint32_t vid_send_size;
    uint32_t vid_get_num;      /* 取帧成功数 (ok=真正 send 成功数, 两者分开统计) */
    uint32_t aud_send_size;
    uint32_t aud_recv_size;
    uint32_t vid_recv_size;
    uint8_t  aud_send_num;
    uint8_t  vid_send_num;
    uint8_t  aud_recv_num;
    uint8_t  vid_recv_num;
    uint32_t vid_send_block;   /* esp_peer_send_video 返回 WOULD_BLOCK (send_pool 满, 丢帧) 次数 */
    uint32_t vid_send_fail;    /* 其他发送错误次数 */
    uint32_t vid_skip_notconn; /* can_send=false 且链路未连 (锁竞争/未就绪) 丢帧数 */
    uint32_t skip_lock_busy;   /* 诊断: 连接判定失败的锁竞争次数 (累计值) */
    uint32_t skip_no_sess;     /* 诊断: 连接判定失败的无会话次数 (累计值) */
    uint64_t vid_send_time_us; /* esp_peer_send_video 累计耗时 (诊断: 发送是否变慢) */
    uint32_t vid_send_times;   /* 计时次数 */
} webrtc_t;

static const char *TAG = "webrtc";

bool webrtc_tracing = false;

/* 最近一次取到的视频帧是否为 IDR (Annex B NAL type 5), 供快速出图判断首帧可解码 */
static bool s_last_sent_idr = false;

/* 首帧延迟诊断 (2026-10-26): 连接成功到第一帧真正交给 esp_peer 的耗时 */
static int64_t s_conn_us = 0;
static bool    s_first_frame_logged = false;
static bool    s_first_idr_logged = false;

/* ---- 发送拥塞诊断 / 弱网自适应 (2026-10-27 建立, 2026-11-10 重启用) ----
 * esp_video 2.3.0 的 h264 设备运行时不重配编码器, 原 ABR 的 set_bitrate()
 * 实际只改 s_bitrate_cur, 硬件码率不变 -> “ABR down/probe up”是假日志, 当时已删除。
 * 2026-11-10 起视频编码可走直连 esp_h264 (CONFIG_ESP_WEBRTC_VIDEO_ENC_DIRECT),
 * 该路径下 set_bitrate 真正重配码控 -> ABR 恢复启用 (且只在直连路径下编译,
 * M2M 回滚时不会产生假日志)。udp_tx_enobufs() 与 drop_active 两个计数两种路径都保留。 */
extern int udp_tx_enobufs(void);

#if CONFIG_ESP_WEBRTC_VIDEO_ENC_DIRECT
/* ==================== 弱网自适应降码率 (ABR / AIMD) ====================
 * 移植自 p4cam (已验证实现), 按本项目的 esp_peer 路径裁剪:
 *   - 压力信号: UDP ENOBUFS 增量 + 有观看者时的编码丢弃帧增量
 *     (参考工程的 REMB/NACK 来自自研 rtc_peer, esp_peer 1.5.3 取不到, 故去掉);
 *   - 上限 = 应用层按路径下发的目标码率 (webrtc_app: LAN/WAN 2M, relay 1.75M)。
 * 典型死亡螺旋: 丢包 -> NACK 重传 -> Wi-Fi TX 队列爆 (enobufs) -> 更多丢包 ->
 *               帧率归零 -> 会话死掉且永不恢复。ABR 的思路是"出现压力就降档保命,
 *               恢复后自动爬回", 不依赖 REMB/TWCC。
 */
#define ABR_PRESSURE_ENOBUFS 5     /* 5s 窗口 UDP ENOBUFS 增量 >=5 -> 链路被挤压 */
/* ⚠️ 本工程走 rtc_peer, udp_tx_enobufs() 是 esp_peer 的弱钩子, 在 RTC 路径**恒为 0**;
 * 真正的"本地发送失败"由 rtc_link_tx_fail_count() 统计 (sendto ENOBUFS/EIO 最终失败
 * + 其他硬错误, 含重传包)。5s 窗口 20 包 ≈ 300pkt/s 的 1.3%, 低于它算抖动噪声。 */
#define ABR_PRESSURE_TXFAIL  20
#define ABR_PRESSURE_DROPS   8     /* 5s 窗口有观看者丢帧增量 >=8 才降档
                                    * (LAN 瞬时 send_pool 抖动也会丢 3~5 帧, 阈值太低会误降) */
#define ABR_CLEAN_WINS       2     /* 连续 2 个干净窗口 (10s) 就试探加回
                                    * (3 = 15s 太慢: 镜头抖动误降后画面要糊 10~25s) */
#define ABR_WARMUP_MS        6000  /* 建连后 6s 暖机: 建连瞬态本来就会撑队列 */
/* 码率变更冷却: esp_h264 重配码率要拿编码锁 (单帧 34~36ms, 40ms 预算只剩 4ms),
 * 重配期间必须挡住喂帧任务 -> 发送间隔出现 100ms 级空洞。实测 ABR 每 5s 改一次
 * 码率时 VID 30s 的 gapmax 达 98~185ms; 把变更频率压到 10s 以上一档。 */
#define ABR_CHANGE_HOLD_MS   10000
#define ABR_MIN_BITRATE      (600 * 1024)   /* 硬下限: 1080p25 再低只是糊 */
#define ABR_ARM_MAX          (3072 * 1024)  /* 建连武装值封顶 */
/* 地板绝对上限: 不论 ceiling 多大, ABR 都允许降到这里 (见 abr_floor)。
 * 1.5M = 旧 2M 档的地板, 保证抬高 ceiling 不会让弱网退化能力变差。 */
#define ABR_FLOOR_CAP        (1536 * 1024)

/* ---------------- 智能动态码率 (2026-12-01) ----------------
 * 旧的 ABR 只能「从静态档位往下掉」: REMB 只做上限、干净窗口只探回静态档位，
 * 于是链路再好也上不去(3M 档实测 REMB 报 4.8~5.0M，编码器仍钉在 3.15M)。
 * 现在改成闭环:
 *   目标上限 upper = 平滑后的 REMB × 92%，夹在 [ABR_MIN_BITRATE, 路径硬上限]
 *   → 链路好就自己往上爬，链路差就自己往下掉，静态档位只作为
 *     「还没收到 REMB 时的兜底」和「建连起手值」。
 * 路径硬上限：**P2P 与中继现在同为 1.25M**（用户 2026-12-04：「把 P2P 码率降为
 *   与中继一样的画质」）。依据见 docs.md §29.26：设备连在 2.4G ch11、PC 在 5G，
 *   P2P 那一段必然走 2.4G，周期性突发丢包会把 2M 的突发直接打成 0fps。
 *   历史上 3M 档的代价: pc_send 21~29%/busy1 38%、单帧尖峰 128KB，整机发热明显上升，
 *   连续播放 20 分钟后卡死 —— 这也是不能再往上抬的理由。
 *   (再往上必须先降 HD_MIN_QP，否则码控花不掉预算还会攒出 68~128KB 的突发帧。) */
#define ABR_PATH_MAX_P2P     (1280 * 1024)  /* 1.25M: 打洞直连（与中继同档） */
#define ABR_PATH_MAX_RELAY   (1280 * 1024)  /* 1.25M: TURN relay 出口更紧 */
#define ABR_RELAY_TIER_MAX   (1280 * 1024)  /* app 目标 < 此值视为 relay 档(拿不到快照时兜底) */
#define ABR_REMB_MIN         (800 * 1024)   /* 低于此的 REMB 直接忽略(物理上不可能) */
#define ABR_REMB_HEADROOM    92             /* 只用到 REMB 的 92%, 留余量 */
#define ABR_REMB_ALPHA       4              /* EMA: new = (old*3 + sample)/4 */

/* ---------------- 帧率自适应 (2026-12-12 重构: 离散阶梯 20/18/16/15) ----------------
 * 目标: 网络稳定钉在 20fps; 正常波动依次 20->18->16; 大面积劣化才到 15。
 *
 * 为什么用离散阶梯而不是 ±1fps 连续爬:
 *   esp_h264 每次 set_fps 都要拿编码锁重配码控, 在 36ms/帧的预算里会造成一次
 *   ~100ms 的发帧空洞 (实测 gapmax 98~185ms)。抖动期连续爬 = 自己造空洞 ->
 *   自己造乱序/NACK -> 自己再降一次。阶梯只有 4 档, 一次会话真正变更次数是个位数。
 *
 * 判决 (每 5s 一个窗口, 与 ABR 同源):
 *   L4 灾难 (ENOBUFS>=15 或 cum+>=20 或本地丢帧>=30) -> 直接降到 15
 *   L3 重度 (cum 在涨 且 (fraction>=8% 或 nack>=25/s); 或 ENOBUFS>=5) -> 2 窗口降一档
 *   L2 轻度 (cum 在涨 且 (fraction>=2% 或 nack>=10/s); 或本地丢帧>=8)  -> 2 窗口降一档
 *   L0 干净 -> 3 窗口升一档; 升档后有 20s 试用期, 期内受压立刻退回并退避
 * 编码器 FAULT (err 计数增长) 单独处理: **不改帧率** —— 实测 err=-3 是 frame_done
 * 1s 超时, 与目标帧率无关, 改 fps 只会多加一次编码锁重配, 让空洞更长。
 */
#define FPS_LADDER_N       4
#define FPS_SETTLE_MS      5000     /* 变更后跳过下一个窗口, 不吃自己的瞬态 */
#define FPS_CHANGE_HOLD_MS 10000    /* 两次变更最小间隔 (与码率变更冷却一致) */
#define FPS_DOWN_WINS      2        /* 连续 2 个压力窗口才降一档 */
#define FPS_UP_WINS        3        /* 连续 3 个干净窗口才升一档 */
#define FPS_PROBATION_MS   20000    /* 升档试用期 */
#define FPS_UPFAIL_MAX     3        /* 试用期失败后额外需要等待的窗口数上限 */
#define FPS_SEVERE_ENOBUFS 15
#define FPS_SEVERE_TXFAIL  60
#define FPS_SEVERE_CUM     20
#define FPS_SEVERE_DROPS   30

static uint32_t s_ab_cur;          /* 当前码率 */
static uint32_t s_ab_ceiling;      /* 应用层静态档位 (0 = 需重新武装) */
static uint32_t s_ab_upper;        /* 动态上限 = REMB 推导, 夹到路径硬上限 */
static uint32_t s_remb_avg;        /* REMB EMA 平滑值 (0 = 还没收到过) */
static bool     s_ab_relay;        /* 本会话是否走 TURN relay (决定路径硬上限) */
static int      s_ab_clean_wins;   /* 连续干净窗口计数 */
static int64_t  s_ab_armed_ms;     /* 本次武装时刻 (暖机起点) */
static int64_t  s_ab_last_change_ms; /* 上次码率变更时刻 (变更冷却用) */
static uint32_t s_ab_enobufs;      /* 上次采样的 ENOBUFS 累计值 */
static uint32_t s_ab_drops;        /* 上次采样的丢帧累计值 */
static uint32_t s_ab_nack;         /* 上次采样的视频 NACK 累计值 (算 NACK/s) */
static uint32_t s_ab_txfail;       /* 上次采样的本地发送失败累计值 */
static uint32_t s_ab_cum;          /* 上次采样的 RR 累计丢包数 (算真实丢包增量) */
static const int s_fps_ladder[FPS_LADDER_N] = { 20, 18, 16, 15 };
static int      s_fps_lvl;             /* 当前阶梯下标 (0=20fps 稳态, 3=15fps 保命) */
static int      s_fps_down_wins;       /* 连续压力窗口计数 */
static int      s_fps_up_wins;         /* 连续干净窗口计数 */
static int      s_fps_upfail;          /* 试用期失败次数 (升档退避窗口数) */
static int64_t  s_fps_last_change_ms;  /* 上次帧率变更时刻 */
static int64_t  s_fps_probation_ms;    /* 试用期到期时刻, 0 = 不在试用期 */
static uint32_t s_fps_last_enc_err;    /* 上次采样的编码器错误累计 (FAULT 判据) */
static int64_t  s_last_vid_send_ms;/* 最近一次真正发出视频帧的时刻 (判"有人在看") */
static bool     s_vid_frame_ready;  /* 上一轮取到了视频帧 -> 发送循环不必 sleep */
/* 视频帧发送间隔的最大值 (µs), 每 30s 汇总后清零。用于区分「设备侧停发」与
 * 「接收端静默丢包」: 30s 的 get/ok 汇总看不出"停 4s 再补发"(总数仍是 750)。 */
volatile int64_t g_vid_gapmax_us;
/* 单帧发送耗时最大值 (µs) 与发生时的帧大小: gapmax 是"完成到完成"的间隔,
 * 单帧发送本身变慢也会算进 gapmax。配合 h264_direct 的 pgap (入队间隔, 实测
 * 只有 48ms) 就能判定空洞出在编码侧还是发送侧。 */
static int64_t g_vid_sndmax_us;
static uint32_t g_vid_sndmax_size;

static uint32_t abr_floor(uint32_t ceiling)
{
    /* ⚠️ 下限从 ceiling/2 抬到 ceiling×3/4: 2.5M 的 ceiling 能一路掉到 1.25M,
     * 那正是马赛克最严重的区间; 抬高后即使进入保护降档也还保住基本细节。 */
    uint32_t floor = ceiling / 2;
    if (ceiling >= 1024 * 1024) {
        floor = ceiling * 3 / 4;
    }
    /* ⚠️ 但 ×3/4 会随 ceiling 一起水涨船高: 3M 档时地板变成 2.25M, 反而比旧的
     * 2M 上限还高 —— 弱网时降不下去。所以给地板上夹 1.5M: 2M 档地板仍是原来的
     * 1.5M(2M×3/4=1.5M, 不变), 3M 档受压也能回到同一个低端水平。 */
    if (ceiling > ABR_FLOOR_CAP && floor > ABR_FLOOR_CAP) {
        floor = ABR_FLOOR_CAP;
    }
    if (floor < ABR_MIN_BITRATE) {
        floor = ABR_MIN_BITRATE;
    }
    if (floor > ceiling) {
        floor = ceiling;
    }
    return floor;
}

/* ---- 帧率阶梯: 应用一档并打点 ---- */
static void fps_apply(int lvl, int64_t now_ms, const char *why, const char *detail)
{
    int old = s_fps_ladder[s_fps_lvl];
    int fps = s_fps_ladder[lvl];
    s_fps_lvl = lvl;
    s_fps_last_change_ms = now_ms;
    s_fps_down_wins = 0;
    s_fps_up_wins = 0;
    if (lvl == 0) {
        s_fps_probation_ms = 0;   /* 回到稳态档, 试用期无意义 */
    }
    v4l2_m2m_set_fps_auto(fps);
    if (fps < old) {
        ESP_LOGW(TAG, "FPSM %s %d->%d (%s)", why, old, fps, detail);
    } else {
        ESP_LOGI(TAG, "FPSM %s %d->%d (%s)", why, old, fps, detail);
    }
}

/* 帧率控制环: 每 5s 一次, 输入是 abr_step 已经算好的同一份窗口指标。
 * 与码率环分离的关键: 码率可以快降快升(改码率只动码控参数), 帧率不行 ——
 * 改帧率要重配编码器并产生一次发帧空洞, 所以必须有滞回、试用期和退避。 */
static void fps_step(int64_t now_ms, uint32_t enobufs_d, uint32_t txfail_d, uint32_t drops_d,
                     uint32_t frac_pct, uint32_t nack_per_s, uint32_t cum_d)
{
    /* 外部手动钉住帧率 (v4l2_m2m_set_fps) 时自动控制完全让位, 否则日志会出现
     * "FPSM 20->18" 而实际值没变 —— 现场会按日志误判。 */
    if (v4l2_m2m_fps_is_manual()) {
        return;
    }
    char d[128];
    snprintf(d, sizeof(d), "enobufs+%u txfail+%u drops+%u rr=%u%% nack=%u/s cum+%u lvl=%d/%d",
             (unsigned)enobufs_d, (unsigned)txfail_d, (unsigned)drops_d, (unsigned)frac_pct,
             (unsigned)nack_per_s, (unsigned)cum_d, s_fps_lvl, FPS_LADDER_N - 1);

    /* ---- FAULT 门: 编码器自身故障与网络无关, 只冻结帧率控制 ---- */
    uint32_t err_now = v4l2_m2m_get_enc_err_count();
    if (err_now != s_fps_last_enc_err) {
        s_fps_last_enc_err = err_now;
        s_fps_down_wins = 0;
        s_fps_up_wins = 0;
        ESP_LOGW(TAG, "FPSM hold (enc err total=%u, not a network signal)", (unsigned)err_now);
        return;
    }

    /* 与 ABR 一致的拥塞分级。⚠️ 不能只看 fraction: 镜头抖动时 P 帧从 10KB 涨到
     * 40~90KB, 单周期 fraction 顶到 8%+ 而 cum 不涨(包最后都到了), 那时候降帧率
     * 等于用"卡顿"换一个本来就不存在的问题。 */
    bool lossy = (cum_d >= 3);
    bool press = (enobufs_d >= ABR_PRESSURE_ENOBUFS) ||
                 (txfail_d >= ABR_PRESSURE_TXFAIL) ||
                 (lossy && ((frac_pct >= 2) || (nack_per_s >= 10))) ||
                 (drops_d >= ABR_PRESSURE_DROPS);
    bool severe = (enobufs_d >= FPS_SEVERE_ENOBUFS) || (txfail_d >= FPS_SEVERE_TXFAIL) ||
                  (cum_d >= FPS_SEVERE_CUM) || (drops_d >= FPS_SEVERE_DROPS);

    /* ---- 灾难档: 不等两个窗口, 直接到 15fps ---- */
    if (severe && s_fps_lvl != FPS_LADDER_N - 1 &&
        now_ms - s_fps_last_change_ms >= FPS_SETTLE_MS) {
        s_fps_probation_ms = 0;
        s_fps_upfail = 0;
        fps_apply(FPS_LADDER_N - 1, now_ms, "severe", d);
        return;
    }

    if (press) {
        s_fps_up_wins = 0;
        /* 试用期失守: 立刻退回上一档, 并记一次失败 (下次升档要多等几个窗口),
         * 避免在临界链路上 20<->18 每 30s 反复横跳。 */
        if (s_fps_probation_ms != 0) {
            s_fps_probation_ms = 0;
            if (s_fps_upfail < FPS_UPFAIL_MAX) {
                s_fps_upfail++;
            }
            if (s_fps_lvl < FPS_LADDER_N - 1 &&
                now_ms - s_fps_last_change_ms >= FPS_SETTLE_MS) {
                fps_apply(s_fps_lvl + 1, now_ms, "probation-fail", d);
            }
            return;
        }
        if (s_fps_lvl < FPS_LADDER_N - 1) {
            s_fps_down_wins++;
            if (s_fps_down_wins >= FPS_DOWN_WINS &&
                now_ms - s_fps_last_change_ms >= FPS_CHANGE_HOLD_MS) {
                fps_apply(s_fps_lvl + 1, now_ms, "down", d);
            }
        } else {
            s_fps_down_wins = 0;   /* 已在 15fps 保命档 */
        }
        return;
    }

    /* ---- 干净窗口 ---- */
    s_fps_down_wins = 0;
    if (s_fps_probation_ms != 0) {
        if (now_ms < s_fps_probation_ms) {
            return;                     /* 试用期内不叠加升档 */
        }
        s_fps_probation_ms = 0;         /* 试用期顺利通过 */
        if (s_fps_upfail > 0) {
            s_fps_upfail--;             /* 成功一次就衰减退避 */
        }
    }
    if (s_fps_lvl == 0) {
        s_fps_up_wins = 0;
        return;
    }
    s_fps_up_wins++;
    /* 上次升档被打回过 -> 多等 upfail 个窗口再试 */
    if (s_fps_up_wins < FPS_UP_WINS + s_fps_upfail) {
        return;
    }
    if (now_ms - s_fps_last_change_ms < FPS_CHANGE_HOLD_MS) {
        return;
    }
    fps_apply(s_fps_lvl - 1, now_ms, "up", d);
    s_fps_probation_ms = now_ms + FPS_PROBATION_MS;
}

/* 每 5s 调用一次 (与 VID 统计窗口同源)
 *
 * 智能动态码率 (2026-12-01): 闭环控制, 不再只会在静态档位下面打转。
 *   ① 平滑 REMB → 动态上限 upper (夹到路径硬上限)
 *   ② RR 丢包 / NACK 速率 / ENOBUFS → 快速降档
 *   ③ 连续干净窗口 → ×5/4 向上探, 上限是 upper 而不是静态档位
 *   ④ 所有变更仍然 ≥10s 一次 (esp_h264 重配要拿编码锁 ~36ms, 太频繁会造 gapmax)
 */
static void abr_step(webrtc_t *rtc, int64_t now_ms)
{
    uint32_t app = rtc->pre_setting.video_bitrate;
    if (app == 0) {
        return;
    }
    uint32_t enobufs = (uint32_t)udp_tx_enobufs();
    uint32_t drops = v4l2_m2m_get_drop_active();
    uint32_t enobufs_d = enobufs - s_ab_enobufs;
    uint32_t drops_d = drops - s_ab_drops;
    s_ab_enobufs = enobufs;
    s_ab_drops = drops;
    uint32_t txfail = rtc_link_tx_fail_count();
    uint32_t txfail_d = txfail - s_ab_txfail;
    s_ab_txfail = txfail;

    /* ---- 路径 + REMB 快照。get_debug 取不到锁时返回全 0, 用 remote_port 判定快照有效 ---- */
    static rtc_link_debug_t dbg;      /* 结构较大, 不放任务栈 */
    rtc_link_get_debug(&dbg);
    bool snap_ok = (dbg.remote_port != 0);
    bool relay_now = snap_ok ? (dbg.relay_path != 0) : (app < ABR_PATH_MAX_P2P);
    /* ⚠️ relay 判定用的是 rtc_session_is_relay() = last_send_relay, 那是**逐包**刷新的
     * 标志(还没有媒体包时恒为 0, 回落成 Send Indication 时也会翻)。拿它直接当路径会抖。
     * 处理: 见过 relay 就粘住, 直到下次重新武装。 */
    if (relay_now) {
        s_ab_relay = true;
    }
    bool relay = s_ab_relay;
    uint32_t remb = snap_ok ? dbg.remb_bps : rtc_link_remb_bps();
    /* EMA 平滑: REMB 本身抖动很大(实测 5k~5M 乱跳), 不滑直接跟会每 5s 改一次码率 */
    if (remb >= ABR_REMB_MIN) {
        s_remb_avg = s_remb_avg ? ((s_remb_avg * (ABR_REMB_ALPHA - 1) + remb) / ABR_REMB_ALPHA)
                                : remb;
    }

    /* ---- 动态上限 ---- */
    uint32_t path_max = relay ? ABR_PATH_MAX_RELAY : ABR_PATH_MAX_P2P;
    uint32_t upper;
    if (s_remb_avg >= ABR_REMB_MIN) {
        upper = (uint32_t)((uint64_t)s_remb_avg * ABR_REMB_HEADROOM / 100);
    } else {
        upper = app;    /* 还没收到有效 REMB: 退回静态档位 */
    }
    if (upper > path_max) {
        upper = path_max;
    }
    if (upper < ABR_MIN_BITRATE) {
        upper = ABR_MIN_BITRATE;
    }
    s_ab_upper = upper;
    /* 地板按**静态档位**算, 不按动态 upper: upper 会被 REMB 的瞬时下探带着走,
     * 那样一次抖动就能把码率一路压到 600k（画面直接糊）。按档位算 => 2M 档地板固定
     * 1.5M，与 2026-10 验证过的老行为一致。 */
    uint32_t floor = abr_floor(app);

    /* 应用层档位变了 (新连接/换路径) -> 重新武装。
     * ⚠️ 不重新武装的话 s_ab_cur 会残留上一条会话降档后的值, 新会话一受压就从
     * 旧低值再 ×3/4 -> 出现与当前档位完全不匹配的骤降。
     * ⚠️ 但路径(relay)不能进这个条件 —— 见上面 last_send_relay 抖动的说明, 实测
     * 一次抖动就会把已经爬到 3M 的码率打回 1.25M 重新爬。 */
    if (app != s_ab_ceiling) {
        s_ab_ceiling = app;
        s_ab_relay = relay_now;
        s_remb_avg = 0;                 /* 旧会话的 REMB 不能带进新会话 */
        s_ab_cur = (app > ABR_ARM_MAX) ? ABR_ARM_MAX : app;
        if (s_ab_cur > upper) {
            s_ab_cur = upper;
        }
        s_ab_clean_wins = 0;
        s_ab_armed_ms = now_ms;
        s_ab_last_change_ms = now_ms;
        /* 新会话从稳态档 (20fps) 起手, 上一会话降过的档不带进来 */
        s_fps_lvl = 0;
        s_fps_down_wins = 0;
        s_fps_up_wins = 0;
        s_fps_upfail = 0;
        s_fps_probation_ms = 0;
        s_fps_last_change_ms = now_ms;
        s_fps_last_enc_err = v4l2_m2m_get_enc_err_count();
        v4l2_m2m_set_fps_auto(s_fps_ladder[0]);
        /* 新会话的基线: 不重置的话第一轮会把整条历史 NACK / cum 当成「刚刚发生」 */
        rtc_link_rr_stats(NULL, &s_ab_cum, NULL, NULL);
        s_ab_nack = rtc_link_nack_count();
        s_ab_txfail = rtc_link_tx_fail_count();
        v4l2_m2m_set_bitrate((int)s_ab_cur);
        ESP_LOGI(TAG, "ABR armed: tier=%ukbps start=%ukbps upper=%ukbps floor=%ukbps path=%s",
                 (unsigned)(app / 1024), (unsigned)(s_ab_cur / 1024),
                 (unsigned)(upper / 1024), (unsigned)(floor / 1024),
                 relay_now ? "RELAY" : "P2P");
        return;
    }
    /* 暖机期不动 (建连瞬态本来就会撑队列) */
    if (now_ms - s_ab_armed_ms < ABR_WARMUP_MS) {
        return;
    }
    /* 没在真的发帧 (未连接/发送任务空转) -> 不动, 避免控制环空转产生噪声 */
    if (now_ms - s_last_vid_send_ms > 3000) {
        return;
    }

    /* ---- 主控制信号: 接收端 RR 的真实丢包率 + NACK 速率 (V821 的做法) ----
     * ⚠️ 之前 ABR 只看 ENOBUFS 和本地丢帧, 而 ENOBUFS 经 esp_hosted 被 C5 吞掉、
     *    本地队列也没丢 —— 于是链路已经在丢包了 ABR 还一无所知, 干看着画质掉。
     *    RR 是设备端唯一能拿到的空口真实丢包反馈。
     * ⚠️⚠️ NACK 速率**不能单独当拥塞证据**: 本链路实测 fl=0.00%、cum 5s 内几乎不涨,
     *    而 nack 仍稳定 10~40/s —— 那是包晚到(抖动)被对端提前点名, 原包随后就到。
     *    按 nack 降档会让 ABR 每 10~30s 重配一次编码器, 而每次重配都造成一次
     *    ~110ms 的发帧空洞(VID 30s 的 gapmax 实测 107~119ms), 空洞后的补发又制造
     *    更多乱序和 NACK —— 自持的抖动环, 这才是「fps 忽高忽低、偶发定格」的来源。
     *    所以只有在 cum 真的在涨(有包补不回来)时, 才把 nack 当压力信号。 */
    uint32_t rr_frac = 0, rr_cnt = 0, rr_cum = 0;
    rtc_link_rr_stats(&rr_frac, &rr_cum, &rr_cnt, NULL);
    uint32_t frac_pct = rr_frac * 100 / 256;         /* 0~255 -> 百分比 */
    uint32_t cum_d = (rr_cum >= s_ab_cum) ? (rr_cum - s_ab_cum) : 0;
    s_ab_cum = rr_cum;
    uint32_t nack_now = rtc_link_nack_count();
    uint32_t nack_d = (nack_now >= s_ab_nack) ? (nack_now - s_ab_nack) : 0;
    s_ab_nack = nack_now;
    uint32_t nack_per_s = nack_d / 5;                /* 5s 窗口 -> 每秒 */
    bool lossy = (cum_d >= 3);
    /* ⚠️⚠️ 2026-12-11 抗抖动: **瞬时丢包率不能单独当拥塞证据**。
     * 镜头抖动时 P 帧从 ~10KB 涨到 40~90KB, 这批大帧的突发会让 RTCP RR 的
     * fraction_lost 单周期顶到 8%+, 而 cum_d 不涨(包最后都到了, 实测页面
     * lost 恒定、rtt 14ms)。旧逻辑只看 frac_pct -> down-fast ×3/4 直接砸到
     * 0.96M 地板, 再叠加 10s 冷却 + 15s 回升 -> 抖动后 10~25s 画面都发软发噪。
     * 现在: 只有「真实累计丢包」(cum_d>=3) 才用 fraction/NACK 当降档依据;
     * 运动突发改由上方帧率自适应 (22->20, 每帧预算 +10%) 吸收。
     * ⚠️ ENOBUFS 保留独立触发: 它是本地发送队列真的溢出, 不能等对端丢包才降。 */
    bool heavy = (enobufs_d >= ABR_PRESSURE_ENOBUFS) ||
                 (txfail_d >= ABR_PRESSURE_TXFAIL) ||
                 (lossy && ((frac_pct >= 8) || (nack_per_s >= 25)));
    bool light = lossy && ((frac_pct >= 2) || (nack_per_s >= 10));

    /* ---- 帧率阶梯控制 (20/18/16/15): 与码率分开决策, 见 fps_step 顶部说明 ---- */
    fps_step(now_ms, enobufs_d, txfail_d, drops_d, frac_pct, nack_per_s, cum_d);

    uint32_t next = s_ab_cur;
    const char *why = NULL;
    if (s_ab_cur > upper) {
        /* REMB 直接下压(链路估计掉了): 不必等丢包, 立刻跟到动态上限 */
        next = upper;
        why = "remb cap";
        s_ab_clean_wins = 0;
    } else if (heavy) {
        next = s_ab_cur - s_ab_cur / 4;              /* 快降 ×3/4 */
        why = "down-fast";
        s_ab_clean_wins = 0;
    } else if (light) {
        next = s_ab_cur - s_ab_cur * 7 / 100;        /* 慢降 ×0.93 */
        why = "down-slow";
        s_ab_clean_wins = 0;
    } else if (s_ab_cur < upper) {
        /* 慢升 ×5/4 (试探): 上限是 dynamic upper, 干净链路会一路爬到 REMB 给的水平 */
        if (++s_ab_clean_wins >= ABR_CLEAN_WINS) {
            s_ab_clean_wins = 0;
            next = s_ab_cur + s_ab_cur / 4;
            if (next > upper) {
                next = upper;
            }
            why = "probe-up";
        }
    } else {
        s_ab_clean_wins = 0;
    }

    if (next == s_ab_cur) {
        return;
    }
    /* 地板只用来「挡住继续下降」, 绝不能反过来把码率往上抬: relay 档起手是 1.25M、
     * 而地板是 1.5M, 无条件夹地板会在没有任压力信号的情况下把码率顶上去, 还会打出
     * 一条无原因的 "ABR ? -> 1536kbps"。
     * ⚠️⚠️ 但 upper 必须夹在**地板之上**再收口: 原来的顺序是先夹地板、再用 upper
     *   收口, upper<floor 时后者把地板整个抹掉 —— 实测 REMB 崩到 46k 时控制环
     *   就是这样一路 ×3/4 掉到 600k 硬下限 (ABR 30s: cur=973k upper=973k
     *   floor=1536k), 画面变成幻灯片, 用户感知就是"卡死"。REMB 在这个区间不是
     *   带宽估计而是丢包估计崩了, 跟它走毫无意义。 */
    uint32_t cap = (upper < floor) ? floor : upper;
    if (next < s_ab_cur && next < floor) {
        next = floor;
    }
    if (next > cap) {
        next = cap;
    }
    if (!why || next == s_ab_cur || now_ms - s_ab_last_change_ms < ABR_CHANGE_HOLD_MS) {
        return;
    }
    s_ab_cur = next;
    s_ab_last_change_ms = now_ms;
    v4l2_m2m_set_bitrate((int)s_ab_cur);
    if (why && why[0] == 'p') {
        ESP_LOGI(TAG, "ABR %s -> %ukbps (upper=%uk remb=%uk floor=%uk)", why,
                 (unsigned)(s_ab_cur / 1024), (unsigned)(upper / 1024),
                 (unsigned)(s_remb_avg / 1024), (unsigned)(floor / 1024));
    } else {
        ESP_LOGW(TAG, "ABR %s -> %ukbps (rr=%u%% cum+%u nack=%u/s enobufs+%u txfail+%u rr_cnt=%u upper=%uk remb=%uk)",
                 why ? why : "?", (unsigned)(s_ab_cur / 1024), (unsigned)frac_pct,
                 (unsigned)cum_d, (unsigned)nack_per_s, (unsigned)enobufs_d,
                 (unsigned)txfail_d, (unsigned)rr_cnt,
                 (unsigned)(upper / 1024), (unsigned)(s_remb_avg / 1024));
    }
}
#endif /* CONFIG_ESP_WEBRTC_VIDEO_ENC_DIRECT */



/* 帧内是否含 IDR NAL (Annex B 起始码后的 NAL type 5)。
 * ⚠️ 必须扫描整帧所有 NAL, 不能只看首个: 编码器在每个关键帧前都会插 SPS(7)/PPS(8),
 * 只看首 NAL 会把 "SPS PPS IDR" 误判为非 IDR -> first_sent 永不置位 ->
 * fast_start 永久停在"每帧 IDR"(参考工程实测: 中继全流 100% 关键帧, 码率全花在
 * I 帧上, 画面糊且对丢包零容忍)。与 p4cam 的 frame_contains_idr() 完全同构。 */
static bool frame_contains_idr(const uint8_t *d, int size)
{
    for (int i = 0; i + 3 < size; i++) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            int off = i + 3;
            if (off < size && (d[off] & 0x1F) == 5) {
                return true;
            }
            i = off - 1;   /* 跳过 NAL 头, 从负载继续找下一个起始码 */
        }
    }
    return false;
}

static void _media_send(void *ctx)
{
    webrtc_t *rtc = (webrtc_t *)ctx;
    if (rtc->rtc_cfg.peer_cfg.audio_info.codec && rtc->capture_path) {
        esp_capture_stream_frame_t audio_frame = {
            .stream_type = ESP_CAPTURE_STREAM_TYPE_AUDIO,
        };
        // Get and send all audio frame without wait
        while (esp_capture_sink_acquire_frame(rtc->capture_path, &audio_frame, true) == ESP_CAPTURE_ERR_OK) {
            /* B 方案: pc_send 常驻 (未连接时 pc 未建立), 仅连接后发送 */
            if (rtc->pc && rtc->peer_state == ESP_PEER_STATE_CONNECTED) {
                esp_peer_audio_frame_t audio_send_frame = {
                    .pts = audio_frame.pts,
                    .data = audio_frame.data,
                    .size = audio_frame.size,
                };
                esp_peer_send_audio(rtc->pc, &audio_send_frame);
                rtc->aud_send_pts = audio_frame.pts;
                rtc->aud_send_num++;
                rtc->aud_send_size += audio_frame.size;
            }
            esp_capture_sink_release_frame(rtc->capture_path, &audio_frame);
            if (webrtc_tracing) {
                printf("A\n");
            }
        }
    }
    if (rtc->rtc_cfg.peer_cfg.video_info.codec) {
        /* B 方案: 从 V4L2 M2M 编码器取一帧 H.264 (阻塞等硬件编码, ~40ms@25fps).
         * 同步单帧: 取帧 -> on_video_send -> 发送 -> 归还 buffer. */
        uint8_t *m2m_data = NULL;
        int m2m_size = 0;
        uint32_t m2m_pts = 0;
        s_vid_frame_ready = false;
        if (v4l2_m2m_get_frame(&m2m_data, &m2m_size, &m2m_pts) == 0) {
            s_vid_frame_ready = true;   /* 取到了 -> 发送循环下一轮不必 sleep */
            rtc->vid_get_num++;   /* 取帧成功 (不代表已发出; ok 只统计 send 成功) */
            /* 检测 H.264 帧是否为 IDR (Annex B, 扫全帧找 NAL type 5) */
            bool frame_is_idr = (m2m_data != NULL) ? frame_contains_idr(m2m_data, m2m_size) : false;
            esp_peer_video_frame_t video_send_frame = {
                .pts = m2m_pts,
                .data = m2m_data,
                .size = m2m_size,
            };
            // Call the video send callback if provided (for SPS/PPS collection)
            bool should_send = true;
            if (rtc->rtc_cfg.peer_cfg.on_video_send) {
                int ret2 = rtc->rtc_cfg.peer_cfg.on_video_send(&video_send_frame, rtc->rtc_cfg.peer_cfg.ctx);
                if (ret2 != ESP_CAPTURE_ERR_OK) {
                    should_send = false;
                }
            }
            /* 未连接时不发送 (仅保持编码器运行; on_video_send 仍被调用用于 SPS/PPS 采集).
             * ⚠️ 连接瞬间 send_video 会阻塞 (esp_peer agent 收尾期) —— 首帧延迟
             * 由页面宽限期兜底; 不能在设备端延迟首帧 (浏览器 1.6s 无数据即判死连接). */
#if CONFIG_RTC_PEER_USE
            bool can_send = should_send && rtc_link_connected();
#else
            bool can_send = should_send && rtc->pc && rtc->peer_state == ESP_PEER_STATE_CONNECTED;
#endif
            if (can_send) {
                int64_t t0 = esp_timer_get_time();
#if CONFIG_ESP_WEBRTC_VIDEO_ENC_DIRECT
                /* ABR 门控用"发送尝试"时刻: 只记成功的话, 拥塞到连续 WOULD_BLOCK 时
                 * 门控会自锁 (恰好在最需要降档的时侯停摆)。 */
                s_last_vid_send_ms = esp_timer_get_time() / 1000;
#endif
#if CONFIG_RTC_PEER_USE
                /* rtc_link_send_video: 非阻塞, 会话重建期间直接返回非 0 (丢本帧) */
                int sret = (rtc_link_send_video((const uint8_t *)video_send_frame.data,
                                                video_send_frame.size,
                                                video_send_frame.pts) == 0)
                           ? ESP_PEER_ERR_NONE : ESP_PEER_ERR_WOULD_BLOCK;
#else
                int sret = esp_peer_send_video(rtc->pc, &video_send_frame);
#endif
                rtc->vid_send_time_us += (uint64_t)(esp_timer_get_time() - t0);
                rtc->vid_send_times++;
                {
                    int64_t sd = esp_timer_get_time() - t0;
                    if (sd > g_vid_sndmax_us) {
                        g_vid_sndmax_us = sd;
                        g_vid_sndmax_size = (uint32_t)m2m_size;
                    }
                }
                if (sret == ESP_PEER_ERR_WOULD_BLOCK) {
#if CONFIG_RTC_PEER_USE
                    /* rtc_peer: 发送出口本身已是非阻塞 (会话重建/拥塞时丢本帧),
                     * 不在这里 sleep 重试, 只记丢帧。 */
                    rtc->vid_send_block++;
                    rtc->vid_send_fail++;
#else
                    /* send_pool 满 (网络发送 < 编码速度, 积压): 官方注释要求 sleep 后重试.
                     * 仍满则丢帧计数 (此前代码忽略返回值直接丢帧!).
                     * ⚠️ 2026-10-26: 原为 5ms, 但 media_lib_thread_sleep 内部是
                     * vTaskDelay(ms/portTICK_PERIOD_MS), tick=100Hz -> 5/10=0 -> 根本不睡,
                     * 池满时退化成忙等重试风暴 (把送帧线程 CPU 打满还让 ENOBUFS 更糟).
                     * 改成 10ms (1 tick) 才是真实睡眠. */
                    rtc->vid_send_block++;   /* 按"帧"计一次, 重试失败不再重复计 block */
                    media_lib_thread_sleep(10);
                    sret = esp_peer_send_video(rtc->pc, &video_send_frame);
                    if (sret != ESP_PEER_ERR_NONE) {
                        rtc->vid_send_fail++;
                    }
#endif
                } else if (sret != ESP_PEER_ERR_NONE) {
                    rtc->vid_send_fail++;
                }
                if (sret == ESP_PEER_ERR_NONE) {
                    rtc->vid_send_num++;
                    rtc->vid_send_size += m2m_size;
                    s_last_sent_idr = frame_is_idr;
                    /* 发送间隔最大值: 唯一能区分「设备侧卡住」与「接收端静默丢包」的证据。
                     * 30s 的 get/ok 汇总看不出「停 4s 再补发」——补发后总数仍是 750。 */
                    {
                        static int64_t s_prev_send_us;
                        int64_t now_us = esp_timer_get_time();
                        if (s_prev_send_us != 0) {
                            int64_t g = now_us - s_prev_send_us;
                            if (g > g_vid_gapmax_us) {
                                g_vid_gapmax_us = g;
                            }
                        }
                        s_prev_send_us = now_us;
                    }
                    if (!s_first_frame_logged) {
                        s_first_frame_logged = true;
                        ESP_LOGI(TAG, "first frame sent after connect: %lldms size=%d idr=%d send=%lldus",
                                 (long long)((esp_timer_get_time() - s_conn_us) / 1000), m2m_size,
                                 (int)frame_is_idr, (long long)(esp_timer_get_time() - t0));
                    }
                    if (frame_is_idr && !s_first_idr_logged) {
                        s_first_idr_logged = true;
                        ESP_LOGI(TAG, "first IDR sent after connect: %lldms size=%d",
                                 (long long)((esp_timer_get_time() - s_conn_us) / 1000), m2m_size);
                    }
                }
            } else if (m2m_data != NULL) {
                /* can_send=false: 区分「链路未连」与「on_video_send 拒绝」。
                 * 这一支原先完全没有计数, VID 30s 的 get 与 ok 差额无从定位。 */
                if (!should_send) {
                    rtc->vid_send_fail++;
                } else {
                    rtc->vid_skip_notconn++;
                    rtc_link_conn_skip_stats(&rtc->skip_lock_busy, &rtc->skip_no_sess);
                }
            }
            v4l2_m2m_put_frame();
            rtc->vid_send_pts = m2m_pts;
            if (webrtc_tracing) {
                printf("V\n");
            }
        }
    }
}

void media_send_task(void *arg)
{
    webrtc_t *rtc = (webrtc_t *)arg;
    ESP_LOGI(TAG, "media_send_task enter send_going=%d", rtc->send_going);
    uint32_t win_num = 0, win_size = 0, win_block = 0, win_fail = 0, win_get = 0, win_skip = 0;
    uint64_t win_send_time = 0;
    uint32_t win_send_times = 0;
    uint32_t win_start = esp_log_timestamp();
    /* 30s 统计 (2026-10-20 修复文档): 汇总 6 个 5s 窗口 + ENOBUFS 增量 */
    uint32_t win30_start = win_start;
    uint32_t win30_num = 0, win30_block = 0, win30_fail = 0, win30_enobufs = 0, win30_get = 0, win30_skip = 0;
    uint32_t win30_size = 0;
    uint64_t win30_send_time = 0;
    uint32_t win30_send_times = 0;
    uint32_t win30_last_enobufs = (uint32_t)udp_tx_enobufs();
    uint32_t loop_cnt = 0;
    bool first_sent = false;
    bool frames_seen = false;   /* 已有帧完成取帧+发送尝试 (首帧阻塞期结束后置位) */
    uint32_t task_start_ms = win_start;
    while (rtc->send_going) {
        loop_cnt++;
        if (loop_cnt <= 5 || (loop_cnt % 200) == 0) {
            /* 心跳计数 (约2s一条), 降为 DEBUG 避免刷屏 */
            ESP_LOGD(TAG, "send loop #%u", (unsigned)loop_cnt);
        }
#if CONFIG_RTC_PEER_USE
        /* 自研 rtc_peer: esp_peer 不会进入 CONNECTED, 观看者门控/首帧 IDR 由
         * rtc_link 的链路状态边缘触发 —— 与 esp_peer 路径的 set_active/fast_start
         * 语义保持一致 (清积压帧 + 请求新会话 IDR)。 */
        {
            bool up = rtc_link_connected();
            if (up != s_rtc_link_up) {
                s_rtc_link_up = up;
                s_conn_us = esp_timer_get_time();
                s_first_frame_logged = false;
                s_first_idr_logged = false;
                if (up) {
                    ESP_LOGI(TAG, "[RTC] link up: active + fast_start (IDR)");
                    v4l2_m2m_set_active(true);
                    v4l2_m2m_fast_start(true);
                    /* C5 的 BLE 与 WiFi 共用 2.4G 射频: 播放期间停广播, 让空口给视频
                     * (已连接的 BLE 不断开; 停播后由下面的 link-down 分支恢复) */
                    ble_adv_suppress(true);
                    /* 按实际路径下发码率档位 (弱符号: 由 webrtc_app 实现) */
                    extern void webrtc_app_on_rtc_link_up(void) __attribute__((weak));
                    if (webrtc_app_on_rtc_link_up != NULL) {
                        webrtc_app_on_rtc_link_up();
                    }
                } else {
                    ESP_LOGI(TAG, "[RTC] link down: encoder idle");
                    v4l2_m2m_set_active(false);
                    ble_adv_suppress(false);
                }
            }
        }
#endif
        _media_send(arg);
        /* 首个 IDR 成功发送后恢复编码器常规 GOP/QP (首帧可解码才关快速出图) */
        if (!first_sent && rtc->vid_send_num > 0 && rtc->vid_send_fail == 0 && s_last_sent_idr) {
            first_sent = true;
            v4l2_m2m_fast_start(false);
        }
        if (rtc->vid_send_num > 0) {
            if (!frames_seen) {
                /* 计时基准从"本会话首帧"起算: pc_send 任务常驻, 任务启动时刻可能是开机,
                 * 用它会退化成"开机 10s 后立即判决", 把 fast_start 窗口吃掉。 */
                frames_seen = true;
                task_start_ms = esp_log_timestamp();
            }
        }
        /* 兜底 (移植自 p4cam): IDR 判定再出意外时, 帧开始流动后最迟 10s 强退 fast_start,
         * 避免长时间停留在"每帧 IDR"(码率全花在 I 帧上, 画面糊且对丢包零容忍)。
         * 要求已取过帧: 首帧 send 阻塞窗口内不抢关, 保住"首帧必 IDR"。 */
        if (!first_sent && frames_seen && esp_log_timestamp() - task_start_ms > 10000) {
            first_sent = true;
            v4l2_m2m_fast_start(false);
            ESP_LOGW(TAG, "fast_start timeout (no confirmed IDR), force normal GOP");
        }
        /* 帧由 v4l2_m2m 内部喂帧任务按摄像头节奏提供, 发送端只负责取帧+发送.
         * ⚠️ 固定 10ms 节拍: "立即发送"实测连接瞬间 send 阻塞 2.8s (agent 收尾期
         * send_pool 积压) -> 首几秒无帧 -> 页面降级重连循环. 10ms 节拍连接全程稳定.
         * ⚠️ tick 100Hz: vTaskDelay(ms/tick) 整数除法, sleep(2)=0 tick=忙循环, 必须 >=10ms!
         * ⚠️ send_pool 满丢帧 (参考链断) -> 立即强制 IDR, 撕裂/果冻窗口 0.6s -> 40ms.
         *    君正思路: 宁可降质量不断链; 我们无 Pskip 控件, 用快速 IDR 等效恢复. */
        {
            static uint32_t s_last_block = 0;
            static uint32_t s_last_force = 0;
            if (rtc->vid_send_block > s_last_block) {
                uint32_t now_t = esp_log_timestamp();
                if (now_t - s_last_force > 1000) {   /* 限频 1s */
                    s_last_force = now_t;
                    extern void v4l2_m2m_force_keyframe(void);
                    v4l2_m2m_force_keyframe();
                    ESP_LOGI(TAG, "send_pool block detected (block=%u), force IDR", rtc->vid_send_block);
                }
            }
            s_last_block = rtc->vid_send_block;
        }
        /* PLI 轮询 -> 立刻编码一个 IDR。
         * ⚠️ 之前 PLI 只计数不响应: 丢一个 IDR/I 帧, 浏览器解码链断, 只能等下一个
         * GOP (100 帧 ≈ 5s) 才恢复, 用户看到的就是"画面定格然后跳一下"。
         * 200ms 轮询一次足够: PLI 本身就带 1s 级冗余 (浏览器会重发), 而每次轮询
         * 都要拿一次会话锁, 放太勤纯属浪费发送任务的余量。 */
        {
            static uint32_t s_last_pli_seen = 0;
            static uint32_t s_last_pli_poll = 0;
            uint32_t now_t = esp_log_timestamp();
            if (now_t - s_last_pli_poll >= 200) {
                s_last_pli_poll = now_t;
                uint32_t p = rtc_link_pli_count();
                if (p != s_last_pli_seen) {
                    s_last_pli_seen = p;
                    extern void v4l2_m2m_force_keyframe(void);
                    v4l2_m2m_force_keyframe();
                    ESP_LOGW(TAG, "PLI (total=%u) -> force IDR", (unsigned)p);
                }
            }
        }
        /* ⚠️ 这里曾经无条件 sleep 10ms(1 tick)。HZ=100 时那是真实的 10ms 死时间,
         * 叠加每帧发送的 13ms pacing, 单帧占用 24ms, 一旦遇到 IDR(15 包=27ms) 就
         * 追不上 40ms 的帧周期 -> 帧队列满 -> qfull 持续增长(实测 30s 丢 14 帧)。
         * 有帧待发时立刻继续发; 队列真空时等编码器推帧的信号量 (不是固定 sleep),
         * 否则每帧都会额外叠最多 10ms 的延迟抖动 -> Chrome jitter buffer 涨到 70ms+。 */
        if (!s_vid_frame_ready) {
            v4l2_m2m_wait_frame(10);
        }
        /* 5s 窗口统计: 实测编码/发送 fps, 帧大小, send_pool 满丢帧数 */
        win_num += rtc->vid_send_num;
        win_get += rtc->vid_get_num;
        win_size += rtc->vid_send_size;
        win_block += rtc->vid_send_block;
        win_fail += rtc->vid_send_fail;
        win_skip += rtc->vid_skip_notconn;
        win_send_time += rtc->vid_send_time_us;
        win_send_times += rtc->vid_send_times;
        rtc->vid_send_num = 0;
        rtc->vid_get_num = 0;
        rtc->vid_send_size = 0;
        rtc->vid_send_block = 0;
        rtc->vid_send_fail = 0;
        rtc->vid_skip_notconn = 0;
        rtc->vid_send_time_us = 0;
        rtc->vid_send_times = 0;
        uint32_t now = esp_log_timestamp();
        if (now - win_start >= 5000) {
            uint32_t dt = now - win_start;
            /* 弱网自适应降码率 (AIMD): 与统计窗口同源, 每 5s 判决一次
             * ⚠️ 时钟用 esp_timer_get_time()/1000 (64bit), 不用 esp_log_timestamp()
             *    (32bit, 49.7 天回绕 -> 暖机/门控对比会恒真或恒假) */
#if CONFIG_ESP_WEBRTC_VIDEO_ENC_DIRECT
            abr_step(rtc, esp_timer_get_time() / 1000);
            ESP_LOGD(TAG, "ABR cur=%uk upper=%uk wins=%d", (unsigned)(s_ab_cur / 1024),
                     (unsigned)(s_ab_upper / 1024), s_ab_clean_wins);
#endif
            /* 30s 汇总: ENOBUFS 增量 + 帧数/丢帧 (供 ABR/现场定位) */
            {
                uint32_t en_now = (uint32_t)udp_tx_enobufs();
                win30_enobufs += en_now - win30_last_enobufs;
                win30_last_enobufs = en_now;
                win30_num += win_num;
                win30_get += win_get;
                win30_block += win_block;
                win30_skip += win_skip;
                win30_fail += win_fail;
                win30_size += win_size;
                win30_send_time += win_send_time;
                win30_send_times += win_send_times;
                if (now - win30_start >= 30000) {
                    uint32_t dt30 = now - win30_start;
                    /* snd 只在真有 send_video 调用时才有意义: 该窗口 peer 非 CONNECTED
                     * 时 win30_send_times==0, 若按三元兜底打 0.0 会被误读成"发送极快",
                     * 实际是"一帧都没发". 这里明确打 n/a. */
                    char snd_buf[24];
                    if (win30_send_times) {
                        snprintf(snd_buf, sizeof(snd_buf), "%.0fus/f",
                                 (double)win30_send_time / (double)win30_send_times);
                    } else {
                        snprintf(snd_buf, sizeof(snd_buf), "n/a");
                    }
                    ESP_LOGI(TAG, "VID 30s: get=%u ok=%u (%.1ffps) block=%u fail=%u skip=%u (lb=%u ns=%u) enobufs=%u "
                                  "snd=%s size=%uB/f rc_budget=%dk gapmax=%lldus sndmax=%lldus/%uB",
                             (unsigned)win30_get,
                             (unsigned)win30_num,
                             (float)win30_num * 1000.0f / (float)dt30,
                             (unsigned)win30_block, (unsigned)win30_fail, (unsigned)win30_skip,
                             (unsigned)rtc->skip_lock_busy, (unsigned)rtc->skip_no_sess,
                             (unsigned)win30_enobufs, snd_buf,
                             win30_num ? win30_size / win30_num : 0,
                             v4l2_m2m_get_bitrate() / 1024,
                             (long long)g_vid_gapmax_us,
                             (long long)g_vid_sndmax_us, (unsigned)g_vid_sndmax_size);
                    g_vid_gapmax_us = 0;
                    g_vid_sndmax_us = 0;
                    g_vid_sndmax_size = 0;
#if CONFIG_ESP_WEBRTC_VIDEO_ENC_DIRECT
                    /* ABR 状态必须是 LOGI: release 固件 CONFIG_LOG_MAXIMUM_LEVEL=3,
                     * LOGD 会被编译期裁掉, 现场就无法判断控制环到底在不在跑。 */
                    ESP_LOGI(TAG, "ABR 30s: cur=%uk upper=%uk tier=%uk remb=%uk floor=%uk wins=%d gated=%d path=%s "
                                  "fps=%d(lvl%d) dw=%d uw=%d upfail=%d prob=%d",
                             (unsigned)(s_ab_cur / 1024), (unsigned)(s_ab_upper / 1024),
                             (unsigned)(s_ab_ceiling / 1024), (unsigned)(s_remb_avg / 1024),
                             (unsigned)(abr_floor(s_ab_ceiling) / 1024), s_ab_clean_wins,
                             (esp_timer_get_time() / 1000 - s_last_vid_send_ms) > 3000,
                             s_ab_relay ? "RELAY" : "P2P",
                             s_fps_ladder[s_fps_lvl], s_fps_lvl, s_fps_down_wins,
                             s_fps_up_wins, s_fps_upfail,
                             (s_fps_probation_ms != 0));
                    /* 接收侧真值 (浏览器 RR + NACK + 重传): 这是唯一不受本机日志影响的
                     * 空口质量证据 —— packetsLost 低但 NACK/重传高 = 包到了但到得太晚,
                     * 浏览器帧重组超时丢帧 (表现为 framesReceived 低于 25fps)。 */
                    {
                        static uint32_t s_last_nack = 0, s_last_retx_ok = 0, s_last_retx_miss = 0;
                        static uint32_t s_last_pli = 0, s_last_txf = 0, s_last_txp = 0;
                        static uint32_t s_last_sdrop = 0, s_last_txerr = 0;
                        static uint32_t s_last_nseq = 0, s_last_txfail = 0;
                        uint32_t fl = 0, cl = 0, rn = 0, jit = 0, rtx_ok = 0, rtx_miss = 0;
                        uint32_t rtx_future = 0, rtx_old = 0, txf = 0, txp = 0;
                        rtc_link_rr_stats(&fl, &cl, &rn, &jit);
                        rtc_link_retx_stats(&rtx_ok, &rtx_miss, &rtx_future, &rtx_old);
                        rtc_link_tx_counters(&txf, &txp);
                        uint32_t nk = rtc_link_nack_count();
                        uint32_t pl = rtc_link_pli_count();
                        uint32_t nseq = rtc_link_nack_seq_count();
                        uint32_t txfail = rtc_link_tx_fail_count();
                        uint32_t rl_lim = 0, rl_nf = 0, rl_back = 0, rl_dup = 0;
                        rtc_link_retx_stats_alt(&rl_lim, &rl_nf, &rl_back, &rl_dup);
                        static uint32_t s_last_lim = 0, s_last_nf = 0, s_last_dup = 0;
                        /* sd = 本机 sendto() 最终失败(ENOBUFS/EAGAIN/EIO, esp_hosted 会
                         * 吞掉上游错误, 只能靠这里看); te = 其他 errno。
                         * tx=+Nf/+Mp 是「交出去的包」, 浏览器 inbound 只看到其中一部分时,
                         * sd 涨 = 丢在自家发送路径, 而不是空口。 */
                        rtc_link_debug_t dbg2;
                        rtc_link_get_debug(&dbg2);
                        ESP_LOGI(TAG, "RX 30s: rr=%u fl=%.2f%% cum=%u jit=%ums nack=+%u nseq=+%u "
                                      "retx=+%u/+%u (miss%u f%u o%u lim+%u nf+%u dup+%u back%u) pli=+%u remb=%uk "
                                      "tx=+%uf/+%up sd=+%u te=+%u txfail=+%u",
                                 (unsigned)rn, (double)fl * 100.0 / 256.0, (unsigned)cl,
                                 (unsigned)(jit / 90), (unsigned)(nk - s_last_nack),
                                 (unsigned)(nseq - s_last_nseq),
                                 (unsigned)(rtx_ok - s_last_retx_ok),
                                 (unsigned)(rtx_miss - s_last_retx_miss), (unsigned)rtx_miss,
                                 (unsigned)rtx_future, (unsigned)rtx_old,
                                 (unsigned)(rl_lim - s_last_lim), (unsigned)(rl_nf - s_last_nf),
                                 (unsigned)(rl_dup - s_last_dup), (unsigned)rl_back,
                                 (unsigned)(pl - s_last_pli),
                                 (unsigned)(rtc_link_remb_bps() / 1024),
                                 (unsigned)(txf - s_last_txf), (unsigned)(txp - s_last_txp),
                                 (unsigned)(dbg2.sdrop - s_last_sdrop),
                                 (unsigned)(dbg2.tx_err - s_last_txerr),
                                 (unsigned)(txfail - s_last_txfail));
                        s_last_nack = nk;
                        s_last_nseq = nseq;
                        s_last_txfail = txfail;
                        s_last_retx_ok = rtx_ok;
                        s_last_retx_miss = rtx_miss;
                        s_last_lim = rl_lim;
                        s_last_nf = rl_nf;
                        s_last_dup = rl_dup;
                        s_last_pli = pl;
                        s_last_txf = txf;
                        s_last_txp = txp;
                        s_last_sdrop = dbg2.sdrop;
                        s_last_txerr = dbg2.tx_err;
                        /* 内存台账 (产品约束: 视频应用 PSRAM 占用 <= 16MB)。
                         * psram_used = 32MB - free, 含 V4L2 采集缓冲/发送池/编码输出/
                         * 重传缓存/lwIP/esp_hosted/BLE 等全部 PSRAM 消费者。 */
                        size_t pf = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
                        size_t pm = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
                        size_t pt = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
                        size_t inf = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
                        ESP_LOGI(TAG, "MEM 30s: psram_total=%uKB free=%uKB maxblk=%uKB "
                                      "used=%uKB int_free=%uKB",
                                 (unsigned)(pt / 1024), (unsigned)(pf / 1024),
                                 (unsigned)(pm / 1024), (unsigned)((pt - pf) / 1024),
                                 (unsigned)(inf / 1024));
                        /* ICE 台账 (2026-12-04): 「checklist 起来了却一个 pair OK 都没有」
                         * 时, 必须能区分是「一个检查都没发出去」还是「发了但一个响应都没回」。
                         * sent=0 -> 发送侧/候选问题; sent>0 而 recv=0 -> 对端丢弃(鉴权/用户名)
                         * 或路径不通。 */
                        {
                            ESP_LOGI(TAG, "ICE 30s: sent=%u recv=%u fail=%u pairs=%u sel=%d rtt=%ums",
                                     (unsigned)dbg2.ice_sent, (unsigned)dbg2.ice_recv,
                                     (unsigned)dbg2.ice_fail, (unsigned)dbg2.ice_pairs,
                                     dbg2.ice_selected, (unsigned)dbg2.rtt_ms);
                        }
                    }
#endif
                    win30_start = now;
                    win30_num = win30_block = win30_fail = win30_enobufs = win30_get = win30_skip = 0;
                    win30_size = 0;
                    win30_send_time = 0;
                    win30_send_times = 0;
                }
            }
            /* 5s 统计降为 DEBUG (正常观看无需刷屏) */
            ESP_LOGD(TAG, "VID fps=%.1f get=%u sent=%u size=%uB avg=%uB block=%u fail=%u snd=%.0fus/n rc_budget=%d",
                     (float)win_num * 1000.0f / (float)dt, win_get, win_num, win_size,
                     win_num ? win_size / win_num : 0, win_block, win_fail,
                     win_send_times ? (double)win_send_time / (double)win_send_times : 0.0,
                     v4l2_m2m_get_bitrate());
            win_start = now;
            win_num = win_get = win_size = win_block = win_fail = win_skip = 0;
            win_send_time = 0;
            win_send_times = 0;
        }
    }
    /* 任务退出: 关闭快速出图 (恢复常规 GOP/QP, 避免常驻每帧 IDR) */
    v4l2_m2m_fast_start(false);
    SET_WAIT_BITS(PC_SEND_QUIT_BIT);
    media_lib_thread_destroy(NULL);
}

static int start_stream(webrtc_t *rtc)
{
    /* 已在 esp_webrtc_start 预热启动 -> 防重复创建 pc_send 任务 */
    if (rtc->send_going) {
        return ESP_PEER_ERR_NONE;
    }
    /* B 方案: 编码器由 v4l2_m2m 常驻管理 (webrtc_app 在 esp_webrtc_start 前启动),
     * 连接时只需启动发送任务 (编码器不随连接启停, 避免参考链断裂绿屏).
     * ⚠️ esp_capture_start 移到了 pc_start (sink setup 之后): 本函数会被
     * esp_webrtc_start 预热调用, 若在此 start -> capture->started=true ->
     * 后续 esp_capture_sink_setup 返回 INVALID_STATE (-7) -> 麦克风无声 (实测). */
    media_lib_thread_handle_t handle = NULL;
    rtc->send_going = true;
    /* 快速出图: 创建发送任务前同步开启每帧小 IDR (覆盖 esp_peer 首次 send 被
     * agent 收尾期阻塞的窗口), 保证阻塞解除后发出的第一帧即可解码出图 */
    v4l2_m2m_fast_start(true);
    int ret = media_lib_thread_create_from_scheduler(&handle, "pc_send", media_send_task, rtc);
    if (ret != 0) {
        rtc->send_going = false;
        ESP_LOGE(TAG, "Fail to create pc_send ret:%d", ret);
    }
    ESP_LOGI(TAG, "start_stream: pc_send create ret=%d handle=%p", ret, handle);
    return ret;
}

static int stop_stream(webrtc_t *rtc)
{
    if (rtc->send_going) {
        rtc->send_going = false;
        WAIT_FOR_BITS(PC_SEND_QUIT_BIT);
    }
#if CONFIG_RTC_PEER_USE
    /* ⚠️⚠️ 必须在这里也解除 BLE 广播门控: 链路状态边缘是由 media_send_task 观察的,
     * 若"停播"发生在任务退出之后 (信令 bye / 对端断开都会先走 stop_stream),
     * 那条 link-down 边缘永远没人处理 -> s_adv_suppressed 永久为 true ->
     * **BLE 再也不会广播, 只能重启设备**。这里是任务的收尾点, 必须兜住。 */
    if (s_rtc_link_up) {
        s_rtc_link_up = false;
    }
    ble_adv_suppress(false);
#endif
    /* B 方案: 视频编码器常驻 (v4l2_m2m), 断开不重启, 避免反复 stop/start 累积状态;
     * 音频 sink 停止采集 (重连 pc_start 时重新 setup + enable). */
    if (rtc->capture_path) {
        esp_capture_sink_enable(rtc->capture_path, ESP_CAPTURE_RUN_MODE_DISABLE);
    }
    av_render_reset(rtc->play_handle);
    return 0;
}

static void pc_notify_app(webrtc_t *rtc, esp_webrtc_event_type_t event_type)
{
    esp_webrtc_event_t event = {
        .type = event_type,
    };
    if (rtc->event_handler) {
        rtc->event_handler(&event, rtc->ctx);
    }
}

static int pc_on_state(esp_peer_state_t state, void *ctx)
{
    webrtc_t *rtc = (webrtc_t *)ctx;
    ESP_LOGI(TAG, "PeerConnectionState: %d", state);
    /* 只把 0~8（连接生命周期）写进 peer_state（2026-10-16 修复, 文档 §12.1⑥）:
     * 9~16 是媒体/动作事件, 写入会覆盖 CONNECTED(7) -> 发帧闸门永久关闭;
        s_first_idr_logged = false;
     * VIDEO_PLI_RECEIVED(17) 更甚（浏览器每 200ms 请求一次关键帧）-> 状态被钉死 -> 死锁。 */
    if (state == ESP_PEER_STATE_CONNECTED) {
        /* 先记录时刻再放开 peer_state, 避免 pc_send 抢在赋值前发送首帧 */
        s_conn_us = esp_timer_get_time();
        s_first_frame_logged = false;
    }
    if ((int)state >= 0 && (int)state <= 8) {
        rtc->peer_state = state;
    }
    if (state == ESP_PEER_STATE_CANDIDATE_GATHERING) {
        pc_notify_app(rtc, ESP_WEBRTC_EVENT_CONNECTING);
    } else if (state == ESP_PEER_STATE_CONNECTED) {
        /* 有观看者: 编码器满速 + 清空积压帧 (空闲降频期间队列可能积压僵尸帧) */
        v4l2_m2m_set_active(true);
        start_stream(rtc);
        /* 注意: 不要在此处调用 esp_gmf_video_enc_set_force_idr —— 编码器运行中强制 IDR
         * 会破坏编码器状态, 导致帧损坏 -> 浏览器绿屏/旧帧/马赛克 (实测解码率 52%->99.6%). */
        pc_notify_app(rtc, ESP_WEBRTC_EVENT_CONNECTED);
    } else if (state == ESP_PEER_STATE_PAIRED) {
        pc_notify_app(rtc, ESP_WEBRTC_EVENT_PAIRED);
    } else if (state == ESP_PEER_STATE_DISCONNECTED) {
        /* 断开: 无观看者 -> 编码器降频省电, 通知上层 */
        v4l2_m2m_set_active(false);
        pc_notify_app(rtc, ESP_WEBRTC_EVENT_DISCONNECTED);
    } else if (state == ESP_PEER_STATE_CONNECT_FAILED) {
        // Run in mainloop task
        pc_notify_app(rtc, ESP_WEBRTC_EVENT_CONNECT_FAILED);
    } else if (state == ESP_PEER_STATE_DATA_CHANNEL_CONNECTED) {
        pc_notify_app(rtc, ESP_WEBRTC_EVENT_DATA_CHANNEL_CONNECTED);
    } else if (state == ESP_PEER_STATE_DATA_CHANNEL_DISCONNECTED) {
        pc_notify_app(rtc, ESP_WEBRTC_EVENT_DATA_CHANNEL_DISCONNECTED);
    } else if (state == ESP_PEER_STATE_DATA_CHANNEL_OPENED) {
        pc_notify_app(rtc, ESP_WEBRTC_EVENT_DATA_CHANNEL_OPENED);
    } else if (state == ESP_PEER_STATE_DATA_CHANNEL_CLOSED) {
        pc_notify_app(rtc, ESP_WEBRTC_EVENT_DATA_CHANNEL_CLOSED);
    }
    return 0;
}

static int pc_on_msg(esp_peer_msg_t *info, void *ctx)
{
    webrtc_t *rtc = (webrtc_t *)ctx;
    /* SDP 很长且仅建连时打印一次, 降为 DEBUG */
    ESP_LOGD(TAG, "Send client sdp: %s\n", info->data);
    return esp_peer_signaling_send_msg(rtc->signaling, (esp_peer_signaling_msg_t *)info);
}

static void pc_task(void *arg)
{
    webrtc_t *rtc = (webrtc_t *)arg;
    ESP_LOGI(TAG, "peer_connection_task started");
    while (rtc->running) {
        if (rtc->pause) {
            SET_WAIT_BITS(PC_PAUSED_BIT);
            WAIT_FOR_BITS(PC_RESUME_BIT);
            continue;
        }
        esp_peer_main_loop(rtc->pc);
        media_lib_thread_sleep(10);
    }
    SET_WAIT_BITS(PC_EXIT_BIT);
    media_lib_thread_destroy(NULL);
}

static av_render_video_codec_t get_video_dec_codec(esp_peer_video_codec_t codec)
{
    switch (codec) {
        case ESP_PEER_VIDEO_CODEC_H264:
            return AV_RENDER_VIDEO_CODEC_H264;
        case ESP_PEER_VIDEO_CODEC_MJPEG:
            return AV_RENDER_VIDEO_CODEC_MJPEG;
        default:
            return AV_RENDER_VIDEO_CODEC_NONE;
    }
}
static void convert_dec_vid_info(esp_peer_video_stream_info_t *info, av_render_video_info_t *dec_info)
{
    dec_info->codec = get_video_dec_codec(info->codec);
    dec_info->width = info->width;
    dec_info->height = info->height;
    dec_info->fps = info->fps;
}

static int pc_on_video_info(esp_peer_video_stream_info_t *info, void *ctx)
{
    webrtc_t *rtc = (webrtc_t *)ctx;
    av_render_video_info_t video_info = {};
    convert_dec_vid_info(info, &video_info);
    av_render_add_video_stream(rtc->play_handle, &video_info);
    rtc->recv_vid_info.codec = info->codec;
    return 0;
}

static av_render_audio_codec_t get_dec_codec(esp_peer_audio_codec_t codec)
{
    switch (codec) {
        case ESP_PEER_AUDIO_CODEC_G711A:
            return AV_RENDER_AUDIO_CODEC_G711A;
        case ESP_PEER_AUDIO_CODEC_G711U:
            return AV_RENDER_AUDIO_CODEC_G711U;
        case ESP_PEER_AUDIO_CODEC_OPUS:
            return AV_RENDER_AUDIO_CODEC_OPUS;
        default:
            return AV_RENDER_AUDIO_CODEC_NONE;
    }
}
static void convert_dec_aud_info(esp_peer_audio_stream_info_t *info, av_render_audio_info_t *dec_info)
{
    dec_info->codec = get_dec_codec(info->codec);
    if (info->codec == ESP_PEER_AUDIO_CODEC_G711A || info->codec == ESP_PEER_AUDIO_CODEC_G711U) {
        dec_info->sample_rate = 8000;
        dec_info->channel = 1;
    } else {
        dec_info->sample_rate = info->sample_rate;
        dec_info->channel = info->channel;
    }
    dec_info->bits_per_sample = 16;
}

static int pc_on_audio_info(esp_peer_audio_stream_info_t *info, void *ctx)
{
    webrtc_t *rtc = (webrtc_t *)ctx;
    rtc->recv_aud_info = *info;
    av_render_audio_info_t audio_info = {};
    convert_dec_aud_info(info, &audio_info);
    printf("Add audio codec %d sample_rate %d\n", audio_info.codec, (int)audio_info.sample_rate);
    av_render_add_audio_stream(rtc->play_handle, &audio_info);
    rtc->recv_aud_info.codec = info->codec;
    return 0;
}

static int pc_on_audio_data(esp_peer_audio_frame_t *info, void *ctx)
{
    webrtc_t *rtc = (webrtc_t *)ctx;
    if (rtc->running == false || rtc->recv_aud_info.codec == ESP_PEER_AUDIO_CODEC_NONE) {
        return 0;
    }
    rtc->aud_recv_pts = info->pts;
    rtc->aud_recv_num++;
    rtc->aud_recv_size += info->size;
    av_render_audio_data_t audio_data = {
        .pts = info->pts,
        .data = info->data,
        .size = info->size,
    };
    av_render_add_audio_data(rtc->play_handle, &audio_data);
    return 0;
}

static int pc_on_video_data(esp_peer_video_frame_t *info, void *ctx)
{
    webrtc_t *rtc = (webrtc_t *)ctx;
    if (rtc->running == false) {
        return 0;
    }
    rtc->vid_recv_num++;
    rtc->vid_recv_size += info->size;
    av_render_video_data_t video_data = {
        .pts = info->pts,
        .data = info->data,
        .size = info->size,
    };
    av_render_add_video_data(rtc->play_handle, &video_data);
    return 0;
}

static int pc_on_data(esp_peer_data_frame_t *frame, void *ctx)
{
    webrtc_t *rtc = (webrtc_t *)ctx;
    // Notify custom data over data channel
    if (rtc->rtc_cfg.peer_cfg.video_over_data_channel == false) {
        if (rtc->rtc_cfg.peer_cfg.on_data) {
            rtc->rtc_cfg.peer_cfg.on_data(frame, rtc->rtc_cfg.peer_cfg.ctx);
        }
        if (rtc->rtc_cfg.peer_cfg.on_custom_data) {
            rtc->rtc_cfg.peer_cfg.on_custom_data(ESP_WEBRTC_CUSTOM_DATA_VIA_DATA_CHANNEL,
                                                 frame->data, frame->size, rtc->rtc_cfg.peer_cfg.ctx);
        }
        return 0;
    }
    rtc->vid_recv_num++;
    rtc->vid_recv_size += frame->size;
    // Treat received data as video data
    if (rtc->recv_vid_info.codec == ESP_PEER_VIDEO_CODEC_NONE) {
        rtc->recv_vid_info.codec = rtc->rtc_cfg.peer_cfg.video_info.codec;
        av_render_video_info_t video_info = {};
        convert_dec_vid_info(&rtc->recv_vid_info, &video_info);
        av_render_add_video_stream(rtc->play_handle, &video_info);
    }
    av_render_video_data_t video_data = {
        .data = frame->data,
        .size = frame->size,
    };
    av_render_add_video_data(rtc->play_handle, &video_data);
    return 0;
}

static void free_server_cfg(webrtc_t *rtc)
{
    if (rtc->rtc_cfg.peer_cfg.server_lists == NULL) {
        return;
    }
    esp_peer_ice_server_cfg_t *server_cfg = rtc->rtc_cfg.peer_cfg.server_lists;
    for (int i = 0; i < rtc->rtc_cfg.peer_cfg.server_num; i++) {
        SAFE_FREE(server_cfg[i].stun_url);
        SAFE_FREE(server_cfg[i].user);
        SAFE_FREE(server_cfg[i].psw);
    }
    SAFE_FREE(rtc->rtc_cfg.peer_cfg.server_lists);
    rtc->rtc_cfg.peer_cfg.server_num = 0;
}

static int malloc_server_cfg(webrtc_t *rtc, esp_peer_ice_server_cfg_t *cfg, int server_num)
{
    if (server_num == 0) {
        return ESP_PEER_ERR_NONE;
    }
    if (rtc->rtc_cfg.peer_cfg.server_num) {
        ESP_LOGE(TAG, "Already have server config");
        return ESP_PEER_ERR_WRONG_STATE;
    }
    rtc->rtc_cfg.peer_cfg.server_lists = calloc(1, server_num * sizeof(esp_peer_ice_server_cfg_t));
    if (rtc->rtc_cfg.peer_cfg.server_lists == NULL) {
        return ESP_PEER_ERR_NO_MEM;
    }
    rtc->rtc_cfg.peer_cfg.server_num = server_num;
    esp_peer_ice_server_cfg_t *dst = rtc->rtc_cfg.peer_cfg.server_lists;
    int ret = ESP_PEER_ERR_NONE;
    for (int i = 0; i < server_num; i++) {
        GOTO_LABEL_ON_NULL(_exit, cfg[i].stun_url, ESP_PEER_ERR_INVALID_ARG);
        dst[i].stun_url = strdup(cfg[i].stun_url);
        GOTO_LABEL_ON_NULL(_exit, dst[i].stun_url, ESP_PEER_ERR_NO_MEM);
        if (cfg[i].user) {
            dst[i].user = strdup(cfg[i].user);
            GOTO_LABEL_ON_NULL(_exit, dst[i].user, ESP_PEER_ERR_NO_MEM);
        }
        if (cfg[i].psw) {
            dst[i].psw = strdup(cfg[i].psw);
            GOTO_LABEL_ON_NULL(_exit, dst[i].psw, ESP_PEER_ERR_NO_MEM);
        }
    }
    return ret;
_exit:
    free_server_cfg(rtc);
    return ESP_PEER_ERR_INVALID_ARG;
}

/* B 方案: 视频码率直写 V4L2 M2M 编码器 (见 pc_apply_capture_pre_setting), 无 esp_capture 码率映射 */

static int pc_close(webrtc_t *rtc)
{
    if (rtc->pc) {
        esp_peer_disconnect(rtc->pc);
        bool still_running = rtc->running;
        // Wait for PC task quit
        if (rtc->pause) {
            rtc->pause = false;
            SET_WAIT_BITS(PC_RESUME_BIT);
        }
        rtc->running = false;
        if (still_running) {
            WAIT_FOR_BITS(PC_EXIT_BIT);
        }
        esp_peer_close(rtc->pc);
        rtc->pc = NULL;
    }
    if (rtc->wait_event) {
        media_lib_event_group_destroy(rtc->wait_event);
        rtc->wait_event = NULL;
    }
    return ESP_PEER_ERR_NONE;
}

static int pc_on_channel_open(esp_peer_data_channel_info_t *ch, void *ctx)
{
    webrtc_t *rtc = (webrtc_t *)ctx;
    if (rtc->rtc_cfg.peer_cfg.on_channel_open) {
        return rtc->rtc_cfg.peer_cfg.on_channel_open(ch, rtc->ctx);
    }
    return 0;
}

static int pc_on_channel_close(esp_peer_data_channel_info_t *ch, void *ctx)
{
    webrtc_t *rtc = (webrtc_t *)ctx;
    if (rtc->rtc_cfg.peer_cfg.on_channel_close) {
        return rtc->rtc_cfg.peer_cfg.on_channel_close(ch, rtc->ctx);
    }
    return 0;
}

static int pc_apply_capture_pre_setting(webrtc_t *rtc, uint16_t set_mask)
{
    int ret = ESP_PEER_ERR_NONE;
    /* B 方案: 视频码率直接设置到 V4L2 M2M 编码器 (VIDIOC_S_EXT_CTRLS) */
    if (rtc->pre_setting.preset_mask & (set_mask & WEBRTC_PRE_SETTING_MASK_VIDEO_BITRATE)) {
        if (v4l2_m2m_set_bitrate((int)rtc->pre_setting.video_bitrate) != 0) {
            ret |= ESP_PEER_ERR_FAIL;
        }
    }
    return ret;
}

/* 音频 codec -> esp_capture sink 格式 (B 方案音频仍走 esp_capture 管道) */
static esp_capture_format_id_t get_capture_audio_codec(esp_peer_audio_codec_t aud_codec)
{
    switch (aud_codec) {
        default:
            return ESP_CAPTURE_FMT_ID_NONE;
        case ESP_PEER_AUDIO_CODEC_G711A:
            return ESP_CAPTURE_FMT_ID_G711A;
        case ESP_PEER_AUDIO_CODEC_G711U:
            return ESP_CAPTURE_FMT_ID_G711U;
        case ESP_PEER_AUDIO_CODEC_OPUS:
            return ESP_CAPTURE_FMT_ID_OPUS;
    }
}

/* B 方案: 编码器常驻. esp_webrtc_start 时启动 V4L2 M2M 编码流 (摄像头已由
 * webrtc_app 的 media_sys 初始化), 并启动常驻 pc_send 任务 (取帧 + SPS/PPS 采集,
 * 未连接不发送). 连接/断开不重启编码器 (避免参考链断裂绿屏). */
static int pre_start_capture(webrtc_t *rtc)
{
    if (v4l2_m2m_start() != 0) {
        ESP_LOGE(TAG, "Fail to start v4l2_m2m encoder");
        return ESP_PEER_ERR_FAIL;
    }
    return start_stream(rtc);
}

static int pc_start(webrtc_t *rtc, esp_peer_ice_server_cfg_t *server_info, int server_num)
{
    if (rtc->pc) {
        return esp_peer_update_ice_info(rtc->pc, rtc->ice_role, server_info, server_num);
    }
    esp_peer_cfg_t peer_cfg = {
        .server_lists = server_info,
        .server_num = server_num,
        .ice_trans_policy = rtc->rtc_cfg.peer_cfg.ice_trans_policy,
        .audio_dir = rtc->rtc_cfg.peer_cfg.audio_dir,
        .video_dir = rtc->rtc_cfg.peer_cfg.video_dir,
        .enable_data_channel = rtc->rtc_cfg.peer_cfg.enable_data_channel,
        .manual_ch_create = rtc->rtc_cfg.peer_cfg.manual_ch_create,
        .no_auto_reconnect = rtc->rtc_cfg.peer_cfg.no_auto_reconnect,
        .extra_cfg = rtc->rtc_cfg.peer_cfg.extra_cfg,
        .extra_size = rtc->rtc_cfg.peer_cfg.extra_size,
        .on_state = pc_on_state,
        .on_msg = pc_on_msg,
        .on_video_info = pc_on_video_info,
        .on_audio_info = pc_on_audio_info,
        .on_video_data = pc_on_video_data,
        .on_audio_data = pc_on_audio_data,
        .on_channel_open = pc_on_channel_open,
        .on_channel_close = pc_on_channel_close,
        .on_data = pc_on_data,
        .role = rtc->ice_role,
        .ctx = rtc,
    };
    memcpy(&peer_cfg.audio_info, &rtc->rtc_cfg.peer_cfg.audio_info, sizeof(esp_peer_audio_stream_info_t));
    if (rtc->rtc_cfg.peer_cfg.enable_data_channel == false || rtc->rtc_cfg.peer_cfg.video_over_data_channel == false) {
        memcpy(&peer_cfg.video_info, &rtc->rtc_cfg.peer_cfg.video_info, sizeof(esp_peer_video_stream_info_t));
    }
    int ret = esp_peer_open(&peer_cfg, esp_peer_get_default_impl(), &rtc->pc);
    if (ret != ESP_PEER_ERR_NONE) {
        ESP_LOGE(TAG, "Fail to open peer ret %d", ret);
        return ret;
    }
    media_lib_event_group_create(&rtc->wait_event);
    if (rtc->wait_event == NULL) {
        /* 清理已创建的 peer, 避免泄漏 */
        esp_peer_close(rtc->pc);
        rtc->pc = NULL;
        return ESP_PEER_ERR_NO_MEM;
    }
    // Set running flag
    rtc->running = true;
    media_lib_thread_handle_t thread;
    /* pc_task 必须创建成功: 否则 pc_close 等 PC_EXIT_BIT 会死锁 (running=true 但无人置位) */
    if (media_lib_thread_create_from_scheduler(&thread, "pc_task", pc_task, rtc) != 0) {
        ESP_LOGE(TAG, "Fail to create pc_task");
        rtc->running = false;
        esp_peer_close(rtc->pc);
        rtc->pc = NULL;
        media_lib_event_group_destroy(rtc->wait_event);
        rtc->wait_event = NULL;
        return ESP_PEER_ERR_NO_MEM;
    }
    rtc->play_handle = rtc->media_provider.player;
    if (peer_cfg.audio_dir == ESP_PEER_MEDIA_DIR_RECV_ONLY) {
        /* 接收音频: 无播放 */
    } else if (peer_cfg.audio_dir == ESP_PEER_MEDIA_DIR_SEND_ONLY) {
        rtc->play_handle = NULL;
    }
    /* B 方案: 视频编码由 v4l2_m2m 提供, 不创建 esp_capture 视频 sink;
     * 音频仍走 esp_capture 管道 (capture 系统仅含音频源, 上层提供时创建音频 sink). */
    ESP_LOGI(TAG, "pc_start: provider.capture=%p audio_codec=%d audio_dir=%d",
             (void *)rtc->media_provider.capture, (int)peer_cfg.audio_info.codec,
             (int)peer_cfg.audio_dir);
    if (rtc->media_provider.capture && peer_cfg.audio_info.codec) {
        esp_capture_sink_cfg_t sink_cfg = {
            .audio_info = {
                .format_id = get_capture_audio_codec(peer_cfg.audio_info.codec),
                .sample_rate = peer_cfg.audio_info.sample_rate ? peer_cfg.audio_info.sample_rate : 8000,
                .channel = peer_cfg.audio_info.channel ? peer_cfg.audio_info.channel : 1,
                .bits_per_sample = 16,
            },
            .video_info = { .format_id = ESP_CAPTURE_FMT_ID_NONE },
        };
        if (peer_cfg.audio_dir == ESP_PEER_MEDIA_DIR_RECV_ONLY) {
            sink_cfg.audio_info.format_id = ESP_CAPTURE_FMT_ID_NONE;
        }
        esp_capture_err_t setup_ret = esp_capture_sink_setup(rtc->media_provider.capture, 0, &sink_cfg, &rtc->capture_path);
        ESP_LOGI(TAG, "sink setup ret=%d path=%p fmt=%d", (int)setup_ret, (void *)rtc->capture_path,
                 (int)sink_cfg.audio_info.format_id);
        if (rtc->capture_path) {
            esp_capture_err_t en_ret = esp_capture_sink_enable(rtc->capture_path, ESP_CAPTURE_RUN_MODE_ALWAYS);
            ESP_LOGI(TAG, "Audio capture sink enabled (codec=%d %dHz ch=%d, enable ret=%d)",
                     (int)sink_cfg.audio_info.format_id,
                     (int)sink_cfg.audio_info.sample_rate,
                     (int)sink_cfg.audio_info.channel, (int)en_ret);
        }
        /* ⚠️ esp_capture_start 必须在 sink setup 之后 (setup 时 started 必须为 false,
         * 否则 INVALID_STATE -7). 放这里只随连接执行 (esp_webrtc_start 预热路径
         * 不经过 pc_start). 重复调用返回 Already started 无害. */
        esp_capture_start(rtc->media_provider.capture);
    }
    return ret;
}

static int start_peer_connection(webrtc_t *rtc, esp_peer_signaling_ice_info_t *info)
{
    rtc->ice_role = info->is_initiator ? ESP_PEER_ROLE_CONTROLLING : ESP_PEER_ROLE_CONTROLLED;
    int ret;
    if (info->server_info.stun_url) {
        ret = pc_start(rtc, &info->server_info, 1);
    } else {
        ret = pc_start(rtc, rtc->rtc_cfg.peer_cfg.server_lists, rtc->rtc_cfg.peer_cfg.server_num);
    }
    return ret;
}

static int signal_ice_received(esp_peer_signaling_ice_info_t *info, void *ctx)
{
    webrtc_t *rtc = (webrtc_t *)ctx;
    rtc->ice_info_loaded = true;
    rtc->ice_info = *info;
    if (rtc->pending_connect) {
        ESP_LOGI(TAG, "Pending connection until user enable");
        return ESP_PEER_ERR_NONE;
    }
    return start_peer_connection(rtc, info);
}

static int signal_connected(void *ctx)
{
    webrtc_t *rtc = (webrtc_t *)ctx;
    rtc->signaling_connected = true;
    if (rtc->rtc_cfg.peer_cfg.no_auto_reconnect && rtc->pending_connect) {
        ESP_LOGI(TAG, "Signaling connected, pending for use not enable\n");
        return 0;
    }
    if (rtc->pc) {
        // Create offer so that fetch ice candidate
        esp_peer_new_connection(rtc->pc);
    }
    return 0;
}

static int signal_new_msg(esp_peer_signaling_msg_t *msg, void *ctx)
{
    webrtc_t *rtc = (webrtc_t *)ctx;
    if (msg->type == ESP_PEER_SIGNALING_MSG_BYE) {
        ESP_LOGI(TAG, "Received BYE");
        int ret = ESP_PEER_ERR_NONE;
        /* 判空保护 (文档 §13.5): bye_task/reconnect_task 可能已把 pc/wait_event 置空。 */
        if (rtc->running && rtc->pc && rtc->wait_event) {
            // Wait for main loop paused
            if (rtc->pause == false) {
                rtc->pause = true;
                WAIT_FOR_BITS(PC_PAUSED_BIT);
            }
            esp_peer_disconnect(rtc->pc);
            rtc->recv_vid_info.codec = ESP_PEER_VIDEO_CODEC_NONE;
            stop_stream(rtc);
            if (rtc->rtc_cfg.peer_cfg.no_auto_reconnect == false) {
                // Reconnect
                ret = esp_peer_new_connection(rtc->pc);
            }
            /* 恢复主循环必须无条件执行（2026-10-16 修复, 文档 §12.1⑮）: 本工程
             * no_auto_reconnect=true, 原实现只在 !no_auto_reconnect 分支里恢复 ->
             * BYE 后 pc_task 永久卡在 WAIT_FOR_BITS(PC_RESUME_BIT) 会话彻底停摆
             * （浏览器关闭/刷新经 MQTT LWT 发 bye, 随时踩到）。 */
            if (rtc->pause) {
                rtc->pause = false;
                SET_WAIT_BITS(PC_RESUME_BIT);
            }
        }
        return ret;
    } else {
        if (msg->type == ESP_PEER_SIGNALING_MSG_CUSTOMIZED) {
            ESP_LOGI(TAG, "Received customized data");
            if (rtc->rtc_cfg.peer_cfg.on_custom_data) {
                return rtc->rtc_cfg.peer_cfg.on_custom_data(
                    ESP_WEBRTC_CUSTOM_DATA_VIA_SIGNALING,
                    msg->data,
                    msg->size,
                    rtc->rtc_cfg.peer_cfg.ctx);
            }
            return 0;
        }
        char *sdp = (char *)msg->data;
        esp_peer_msg_t peer_msg = {
            .type = msg->type,
            .data = msg->data,
            .size = msg->size,
        };
        if (STR_SAME(sdp, "candidate:")) {
            peer_msg.type = ESP_PEER_MSG_TYPE_CANDIDATE;
        }
        return esp_peer_send_msg(rtc->pc, &peer_msg);
    }
}

static int signal_closed(void *ctx)
{
    webrtc_t *rtc = (webrtc_t *)ctx;
    rtc->signaling_connected = false;
    // TODO disconnect if peer closed
    esp_peer_disconnect(rtc->pc);
    return 0;
}

int esp_webrtc_open(esp_webrtc_cfg_t *cfg, esp_webrtc_handle_t *handle)
{
    if (cfg == NULL || cfg->signaling_impl == NULL || cfg->peer_impl == NULL) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    webrtc_t *rtc = (webrtc_t *)calloc(1, sizeof(webrtc_t));
    if (rtc == NULL) {
        return ESP_PEER_ERR_NO_MEM;
    }
    // TODO deep copy of other settings
    rtc->rtc_cfg = *cfg;
    rtc->rtc_cfg.peer_cfg.server_num = 0;
    rtc->rtc_cfg.peer_cfg.server_lists = NULL;
    malloc_server_cfg(rtc, cfg->peer_cfg.server_lists, cfg->peer_cfg.server_num);
    if (cfg->peer_cfg.extra_cfg) {
        void *peer_exta_cfg = calloc(1, cfg->peer_cfg.extra_size);
        if (peer_exta_cfg) {
            memcpy(peer_exta_cfg, cfg->peer_cfg.extra_cfg, cfg->peer_cfg.extra_size);
        }
        rtc->rtc_cfg.peer_cfg.extra_cfg = peer_exta_cfg;
    }
    if (cfg->signaling_cfg.extra_cfg) {
        void *signaling_cfg = calloc(1, cfg->signaling_cfg.extra_size);
        if (signaling_cfg) {
            memcpy(signaling_cfg, cfg->signaling_cfg.extra_cfg, cfg->signaling_cfg.extra_size);
        }
        rtc->rtc_cfg.signaling_cfg.extra_cfg = signaling_cfg;
    }
    /* B 方案: 初始化 V4L2 M2M 编码器 (open /dev/video0 + /dev/video11 + 设 QP/GOP/码率).
     * 摄像头须已由上层 esp_video_init (media_sys_buildup) 初始化, /dev/video0 已存在. */
    if (v4l2_m2m_init() != 0) {
        ESP_LOGE(TAG, "Fail to init v4l2_m2m encoder");
        free_server_cfg(rtc);
        SAFE_FREE(rtc->rtc_cfg.peer_cfg.extra_cfg);
        SAFE_FREE(rtc->rtc_cfg.signaling_cfg.extra_cfg);
        free(rtc);
        return ESP_PEER_ERR_FAIL;
    }
    *handle = rtc;
    return ESP_PEER_ERR_NONE;
}

int esp_webrtc_enable_peer_connection(esp_webrtc_handle_t handle, bool enable)
{
    if (handle == NULL) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    webrtc_t *rtc = (webrtc_t *)handle;
    rtc->pending_connect = !enable;
    int ret = ESP_PEER_ERR_NONE;
    if (rtc->pending_connect == false) {
        if (rtc->pc == NULL) {
            // Create peer connection firstly
            if (rtc->ice_info_loaded == false) {
                // Wait for ice info loaded
                ESP_LOGE(TAG, "ICE info not fetched yet");
                return 0;
            } else {
                ret = start_peer_connection(rtc, &rtc->ice_info);
                if (ret != ESP_PEER_ERR_NONE) {
                    return ret;
                }
            }
        } else {
            /* 防重复 join (浏览器自动重连会连发 join):
             * 已连接/配对成功/协商中 -> 忽略 (避免协商叠加冲突).
             * 注意: 失败/断开状态不在此处 pc_close 重建 —— esp_peer 任务等待回调,
             * 直接在信令回调上下文 pc_close 会死锁 (卡死无日志). 交给下方
             * esp_peer_new_connection 走 esp_peer 自身的重连路径. */
            if (rtc->peer_state == ESP_PEER_STATE_CONNECTED ||
                rtc->peer_state == ESP_PEER_STATE_PAIRED ||
                (rtc->peer_state >= ESP_PEER_STATE_NEW_CONNECTION &&
                 rtc->peer_state <= ESP_PEER_STATE_CONNECTING)) {
                ESP_LOGI(TAG, "Already connected/negotiating, ignore duplicate enable");
                return ESP_PEER_ERR_NONE;
            }
        }
        // Signaling already connected
        if (rtc->signaling_connected) {
            /* ⚠️ 不要在此处提前 start_stream: 协商前启动编码器 -> 编码器在无 peer 时
             * 产帧被丢弃 (media_send_task 不发送), CONNECTED 后发送的是 P 帧 (参考链已断,
             * 首帧非 IDR) -> 浏览器解码失败绿屏 (实测设备重启后首次连接 greenPct 59%)。
             * 编码器应在 CONNECTED (start_stream) 时启动, 保证首帧是 IDR。 */
            ret = esp_peer_new_connection(rtc->pc);
            // Let mainloop resume
            if (rtc->pause) {
                rtc->pause = false;
                SET_WAIT_BITS(PC_RESUME_BIT);
            }
        }
    } else {
        // Close connection better than reconnect?
        rtc->recv_vid_info.codec = ESP_PEER_VIDEO_CODEC_NONE;
        stop_stream(rtc);
        pc_close(rtc);
    }
    return ret;
}

int esp_webrtc_set_event_handler(esp_webrtc_handle_t handle, esp_webrtc_event_handler_t handler, void *ctx)
{
    if (handle == NULL || handler == NULL) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    webrtc_t *rtc = (webrtc_t *)handle;
    rtc->event_handler = handler;
    rtc->ctx = ctx;
    return ESP_PEER_ERR_NONE;
}

int esp_webrtc_set_media_provider(esp_webrtc_handle_t handle, esp_webrtc_media_provider_t *provider)
{
    if (handle == NULL || provider == NULL) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    webrtc_t *rtc = (webrtc_t *)handle;
    rtc->media_provider = *provider;
    /* B 方案: 允许 capture==NULL (视频由 v4l2_m2m 提供, 无 esp_capture 管道) */
    rtc->play_handle = provider->player;
    return ESP_PEER_ERR_NONE;
}

int esp_webrtc_set_no_auto_capture(esp_webrtc_handle_t handle, bool no_auto_capture)
{
    if (handle == NULL) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    webrtc_t *rtc = (webrtc_t *)handle;
    rtc->no_auto_capture = no_auto_capture;
    return ESP_PEER_ERR_NONE;
}

int esp_webrtc_set_audio_bitrate(esp_webrtc_handle_t rtc_handle, uint32_t bitrate)
{
    if (rtc_handle == NULL) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    webrtc_t *rtc = (webrtc_t *)rtc_handle;
    rtc->pre_setting.audio_bitrate = bitrate;
    rtc->pre_setting.preset_mask |= WEBRTC_PRE_SETTING_MASK_AUDIO_BITRATE;
    return pc_apply_capture_pre_setting(rtc, WEBRTC_PRE_SETTING_MASK_AUDIO_BITRATE);
}

int esp_webrtc_set_ice_servers(esp_webrtc_handle_t rtc_handle,
                               esp_peer_ice_server_cfg_t *servers, int num)
{
    if (rtc_handle == NULL || servers == NULL || num <= 0) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    webrtc_t *rtc = (webrtc_t *)rtc_handle;
    if (rtc->pc != NULL) {
        /* PC 存活时换 server_lists 会与 agent gather 并发 -> 必须先在信令层 disable */
        return ESP_PEER_ERR_WRONG_STATE;
    }
    free_server_cfg(rtc);
    return malloc_server_cfg(rtc, servers, num);
}

/* 注意 (2026-10-27): esp_video 2.3.0 的 h264 设备在 STREAMON 后不会重配编码器,
 * VIDIOC_S_CTRL(M2M_BITRATE) 只更新驱动内 s_bitrate_cur, 硬件码率不变。
 * 因此本接口运行期实际是 no-op; 码率必须在 v4l2_m2m_init (STREAMON 前) 写入。
 * 保留 API 仅为兼容, 应用层不应依赖其生效。 */
int esp_webrtc_set_video_bitrate(esp_webrtc_handle_t rtc_handle, uint32_t bitrate)
{
    if (rtc_handle == NULL) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    webrtc_t *rtc = (webrtc_t *)rtc_handle;
    rtc->pre_setting.video_bitrate = bitrate;
    rtc->pre_setting.preset_mask |= WEBRTC_PRE_SETTING_MASK_VIDEO_BITRATE;
#if CONFIG_ESP_WEBRTC_VIDEO_ENC_DIRECT
    /* 新会话/新路径档位下发 -> 让 ABR 在下一个 5s 窗口重新武装 (清零上限即可),
     * 否则会残留上一条会话降档后的低码率。 */
    s_ab_ceiling = 0;
#endif
    return pc_apply_capture_pre_setting(rtc, WEBRTC_PRE_SETTING_MASK_VIDEO_BITRATE);
}

int esp_webrtc_start(esp_webrtc_handle_t handle)
{
    if (handle == NULL) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    webrtc_t *rtc = (webrtc_t *)handle;
    if (rtc->signaling) {
        ESP_LOGW(TAG, "Already started");
        return ESP_PEER_ERR_WRONG_STATE;
    }

    // Start signaling firstly
    esp_peer_signaling_cfg_t sig_cfg = {
        .signal_url = rtc->rtc_cfg.signaling_cfg.signal_url,
        .extra_cfg = rtc->rtc_cfg.signaling_cfg.extra_cfg,
        .extra_size = rtc->rtc_cfg.signaling_cfg.extra_size,
        .on_ice_info = signal_ice_received,
        .on_connected = signal_connected,
        .on_msg = signal_new_msg,
        .on_close = signal_closed,
        .ctx = rtc
    };
    int ret = esp_peer_signaling_start(&sig_cfg, rtc->rtc_cfg.signaling_impl, &rtc->signaling);
    if (ret != ESP_PEER_ERR_NONE) {
        ESP_LOGE(TAG, "Fail to start signaling");
        return ret;
    }
    /* 启动即编码 (常驻): capture sink + 编码器立即运行, 浏览器 join 播放时直接推送 */
    ret = pre_start_capture(rtc);
    return ret;
}

int esp_webrtc_send_custom_data(esp_webrtc_handle_t handle, esp_webrtc_custom_data_via_t via, uint8_t *data, int size)
{
    if (handle == NULL) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    webrtc_t *rtc = (webrtc_t *)handle;
    if (via == ESP_WEBRTC_CUSTOM_DATA_VIA_SIGNALING) {
        esp_peer_signaling_msg_t msg = {
            .type = ESP_PEER_SIGNALING_MSG_CUSTOMIZED,
            .data = data,
            .size = size,
        };
        return esp_peer_signaling_send_msg(rtc->signaling, &msg);
    }
    if (via == ESP_WEBRTC_CUSTOM_DATA_VIA_DATA_CHANNEL) {
        esp_peer_data_frame_t data_frame = {
            .type = ESP_PEER_DATA_CHANNEL_STRING,
            .data = data,
            .size = size,
        };
        return esp_peer_send_data(rtc->pc, &data_frame);
    }
    return ESP_PEER_ERR_INVALID_ARG;
}

int esp_webrtc_get_peer_connection(esp_webrtc_handle_t handle, esp_peer_handle_t *peer_handle)
{
    if (handle == NULL) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    webrtc_t *rtc = (webrtc_t *)handle;
    if (rtc->pc == NULL) {
        return ESP_PEER_ERR_WRONG_STATE;
    }
    *peer_handle = rtc->pc;
    return ESP_PEER_ERR_NONE;
}

int esp_webrtc_restart(esp_webrtc_handle_t handle)
{
    if (handle == NULL) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    // TODO add restart code, send bye to signaling server
    return ESP_PEER_ERR_NONE;
}

int esp_webrtc_query(esp_webrtc_handle_t handle)
{
    if (handle == NULL) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    webrtc_t *rtc = (webrtc_t *)handle;
    if (rtc->peer_state != ESP_PEER_STATE_CONNECTED) {
        return ESP_PEER_ERR_WRONG_STATE;
    }
    if (rtc->vid_send_num == 0) {
        // Audio only case
        ESP_LOGI(TAG, "Send A:%d [%d:%d] Recv A:%d [%d:%d]",
                (int)rtc->aud_send_pts, (int)rtc->aud_send_num, (int)rtc->aud_send_size,
                (int)rtc->aud_recv_pts, (int)rtc->aud_recv_num, (int)rtc->aud_recv_size);
    } else {
        ESP_LOGI(TAG, "Send A:%d [%d:%d] V:%d [%d:%d] Recv A:%d [%d:%d] Recv V:[%d:%d]",
                (int)rtc->aud_send_pts, (int)rtc->aud_send_num, (int)rtc->aud_send_size,
                (int)rtc->vid_send_pts, (int)rtc->vid_send_num, (int)rtc->vid_send_size,
                (int)rtc->aud_recv_pts, (int)rtc->aud_recv_num, (int)rtc->aud_recv_size,
                (int)rtc->vid_recv_num, (int)rtc->vid_recv_size);
    }
    esp_peer_query(rtc->pc);
    printf("\n");
    // Clear send and receive info
    rtc->vid_send_num = 0;
    rtc->aud_send_num = 0;
    rtc->aud_send_size = 0;
    rtc->vid_send_size = 0;
    /* 2026-10-26: 耗时计数器必须与 num 一起清零, 否则 query 之后
     * "snd=总耗时/窗口帧数" 的分母与分子不同源, 打印出的单帧发送耗时失真 */
    rtc->vid_send_time_us = 0;
    rtc->vid_send_times = 0;
    rtc->aud_recv_num = 0;
    rtc->aud_recv_size = 0;
    rtc->vid_recv_num = 0;
    rtc->vid_recv_size = 0;
    return ESP_PEER_ERR_NONE;
}

int esp_webrtc_stop(esp_webrtc_handle_t handle)
{
    if (handle == NULL) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    webrtc_t *rtc = (webrtc_t *)handle;
    int ret = 0;
    stop_stream(rtc);
    // TODO stop agent
    pc_close(rtc);
    if (rtc->signaling) {
        esp_peer_signaling_stop(rtc->signaling);
        rtc->signaling = NULL;
    }
    /* B 方案: 停止 V4L2 M2M 编码器 */
    v4l2_m2m_stop();
    return ret;
}

int esp_webrtc_close(esp_webrtc_handle_t handle)
{
    if (handle == NULL) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    webrtc_t *rtc = (webrtc_t *)handle;
    esp_webrtc_stop(handle);
    free_server_cfg(rtc);
    SAFE_FREE(rtc->rtc_cfg.peer_cfg.extra_cfg);
    SAFE_FREE(rtc->rtc_cfg.signaling_cfg.extra_cfg);
    SAFE_FREE(rtc->aud_fifo);
    free(rtc);
    return ESP_PEER_ERR_NONE;
}
