/**
 * @file rtc_session.c
 * @brief 自研 WebRTC 会话层 (UDP + ICE + DTLS + SRTP + RTP/RTCP)
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_rom_sys.h"
#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"

#include "rtc_peer.h"
#include "rtc_str_util.h"
#include "rtc_turn.h"
#include "rtc_ice_checklist.h"
#include "rtc_dtls.h"
#include "rtc_srtp.h"
#include "rtc_session.h"

#define TAG "RTC_SESSION"

/* 全局 RTP 发送计数 (单调递增, 不受 rejoin 影响; 供 __query('video') 诊断) */
uint32_t g_rtp_pkts_sent = 0;
/* ABR 观测口径: 视频 NACK 请求的重传序号总个数 (PID + BLP 置位数) */
uint32_t g_nack_seq_rx = 0;
/* sendto 的硬错误 (非 ENOBUFS/EAGAIN), 含 SRTP 之前的地址解析失败等 */
uint32_t g_rtp_tx_err = 0;
uint32_t g_rtp_pkt_err = 0;
/* 发送路径分阶段耗时累计 (send_rtp_raw, 30s 打印一次) */
static uint32_t g_prof_n, g_prof_srtp, g_prof_dbg, g_prof_retx, g_prof_snd;
static int64_t  g_prof_t0;
uint32_t g_rtp_pkt_drop = 0;
int      g_rtp_last_errno = 0;
/* TURN 入向分类: [0]=控制响应 [1]=ChannelData [2]=Data Indication [3]=服务器来的其他报文 */
uint32_t g_turn_rx[4] = {0};

#define SESSION_TASK_STACK   (12 * 1024)
#define SESSION_TASK_PRIO    5
#define RTC_PKT_MAX          1400
#define RTP_MAX_PKTS         96
/* RTP_MTU 是「单包 RTP 报文总长上限」(含 12B RTP 头), 直连路径用它。
 * 直连 (host/srflx) 的 IP 包长 = 1400 + 8(UDP) + 20(IP) = 1428B < 1500, 安全。
 * ⚠️ TURN 中继路径每包还要多一层 Send Indication 封装 (+36B), 若仍用 1400:
 *    IP = 1400+12+36+8+20 = 1476B。实测本机到 TURN 服务器的路径 MTU 只有
 *    1464B (ICMP DF 探测: payload 1436 = IP 1464 通, payload 1440 = IP 1468 起
 *    全丢), 于是中继的满长媒体包会被网络整包丢弃 —— 表现为中继丢包 30~70%、
 *    NACK/PLI 风暴、动态画面直接卡死; 而同一时刻 P2P (IP 1428B) 完全正常。
 *    中继改用 1360: IP = 1360+12+36+8+20 = 1436B, 留 28B 余量。
 * 缓冲核对: s->enc[RTC_PKT_MAX+64]=1464 >= 1400+SRTP tag(10);
 *           s->turn_txbuf[RTC_PKT_MAX+128]=1528 >= 1400+36+TURN chdr(4) */
#define RTP_MTU              1400
#define RTP_MTU_WAN          1200
#define RTP_MTU_RELAY        1360
/* ⚠️ 1200 -> 1360: 分片数直接决定 pacing 总时长 (每片 1500us)。
 * 1080p IDR ~34KB: 1200B 需 29 片 = 43ms; 1360B 需 25 片 = 38ms。
 * WiFi/以太网 MTU 1500, 留出 IP20+UDP8+RTP12 = 40B, 再加 TURN 封装 36B,
 * 1360+40+36 = 1436 < 1500, 仍是安全值 (不分片)。 */
/* 帧内发送平滑: 一帧的 N 个分片瞬间连续发出会把 WiFi TX 队列一次打满,
 * 实测空中丢包 ~11% 并引发 PLI/NACK 恶性循环。每包间隔 1.5ms -> 11 包/帧
 * 约 16.5ms (25fps 预算 40ms)。
 * ⚠️ 实测对比: 1500us -> 丢包 8/20s、解码 18.1fps；700us -> 丢包 110/20s、15.3fps。
 *    更快反而更差 (突发重新出现), 1500us 是当前最优。
 * ⚠️ CPU: 原先全忙等 11×1.5ms = 16.5ms/帧 ≈ 41% 单核。
 *    改为 sleep(1 tick) + 500us 忙等: 需 CONFIG_FREERTOS_HZ=1000 (1 tick = 1ms),
 *    忙等降到 5.5ms/帧 ≈ 14%, 总间隔仍为 1.5ms 不变。 */
#define RTC_RTP_PACING_US      2900
/* ⚠️ 2026-11-27 架构对齐: 上面这些值以前是 1200/900us —— 那等于对 1360B 的包按
 * 9~12Mbps 瞬时灌给 C5, 是目标码率的 6 倍。C5 的发射队列看不见 (esp_hosted 把
 * ENOBUFS 吞掉了), 灌满就静默丢包, 实测 1 分钟丢 28~222 个包且 P4 侧 enobufs=0。
 * V821 的做法是 pacing = 3× 当前码率 (他们 2.4G 跑 2 小时丢包不到 10 次), 对应:
 *   中继 1.25M -> 3.75M -> 1360B/2.9ms   直连 2M -> 6M -> 1400B/1.8ms
 * 单帧仍远快于 40ms 帧预算 (10KB 帧 = 7 包 × 1.8ms = 13ms)。 */
/* ⚠️ 2026-11-28: 直连回收 1800 -> 900us。原因不是"链路吃不下", 而是**帧重组超时**:
 * 逐包 1.8ms × 7 包 = 12.6ms 才把一帧发完, 帧尾包晚到就被 Chrome 的帧重组器
 * 丢弃（包后来靠 NACK 补到了, 所以 packetsLost 很低, 但 framesReceived 只有
 * 20~21fps, 设备明明发 25fps）。900us 把单帧发送时间压到 ~6ms。
 * 前提: pacing 已按 tick 粒度正确实现(忙等), 不会再退化成 10ms 突发。
 * 中继仍用原来的 2900us（TURN 通道余量小）。 */
#define RTC_RTP_PACING_P2P_US   900
/* 旧值 900us (≈12Mbps) 已废弃: P2P 直连时 C5 的 TX 队列扛不住 6× 码率的瞬时突发,
 * 且 esp_hosted 吞掉了 ENOBUFS, 上层完全看不到, 表现为"设备零丢弃但浏览器丢包"。 */
/* ⚠️ 1500 -> 1200us: RTP_MTU 已提到 1360, 单包字量增大后同样的字节率需要更少包。
 * 5Mbps = 625KB/s / 1360B = 460 包/s; 1200us 上限 833 包/s -> 占 55%, 留足余量。
 * 若仍用 1500us, 5Mbps 就要 690ms/s (69%), 一遇突发就积压。 */
#define ICE_TICK_MS          20
#define RR_INTERVAL_MS       1000

/* TURN 客户端状态 */
#define TURN_STATE_IDLE      0
#define TURN_STATE_WAIT_401  1
#define TURN_STATE_WAIT_OK   2
#define TURN_STATE_ALLOCATED 3
#define TURN_RTO_MS          600
#define TURN_MAX_TRIES       6
/* 401/438 连续重试上限。为什么必须限次: 凭据被拒时服务器永远回 401, 旧代码每次
 * 都把 turn_tries 清零后立即重发 -> ~40 次/秒的 Allocate 风暴, CPU1 直接被拖到
 * 30%+ 且串口刷屏。次数预算: ①强制无鉴权的首包必然 401 (挑战) ②带缓存 nonce 的
 * 鉴权包可能 438 (nonce 过期) ③还失败就是凭据错, 不再浪费。 */
#define TURN_AUTH_MAX_RETRY  3
/* TURN 分配保活间隔: Allocate 的 lifetime=600s, RFC 5766 要求客户端在到期前
 * 发 Refresh 续期; 不发的话 10 分钟后服务器直接回收 relay 地址 -> 中继断流且
 * 设备侧没有任何错误日志(服务器静默丢包)。取 300s 留 2x 余量。 */
#define TURN_REFRESH_MS      (300 * 1000)
#define TURN_CHANNEL         0x4000
/* CreatePermission 目标缓存容量: 浏览器通常给 2 条 relay 候选(UDP/TCP), 留 4 个槽足够,
 * 超了覆盖最旧的。见 struct 里 turn_perm_ips 的说明。 */
#define TURN_PERM_MAX        4

struct rtc_session {
    rtc_session_cfg_t cfg;
    volatile rtc_session_state_t state;

    int fd;
    char local_ip[46];
    uint16_t local_port;

    rtc_ice_checklist_t ice;
    rtc_dtls_t *dtls;

    char remote_ufrag[64];
    char remote_pwd[128];
    char remote_fp[160];
    char remote_setup[16];

    rtc_rtp_hdr_t vhdr;
    uint32_t last_vts;      /* 上一个发出的视频 RTP 时间戳 (保证严格单调) */
    rtc_rtp_hdr_t ahdr;
    uint32_t audio_ssrc;
    uint64_t t0_ms;
    uint32_t video_ssrc;

    int64_t last_rr_ms;
    int64_t last_ice_ms;
    bool    ice_started;
    bool    has_last_from;
    /* 最近一次实际发送是否经过 TURN 转发。
     * ⚠️ 不能用 last_from 地址比较判 relay: TURN 服务器与浏览器 relay 候选
     * 往往在**同一个 IP** (都是 115.159.101.48), 仅端口不同, 而 last_from 会被
     * TURN 控制响应刷成服务器控制端口 -> 比较必失败 -> 中继被误判成 P2P,
     * 按 2.5M 下发码率, 超出 TURN 出口带宽 -> 浏览器 fps 掉到 18。 */
    int     last_send_relay;
    int     path_relay_latch;   /* 一旦确认为 relay 就保持, 避免 pacing/码率档逐包抖动 */
    int     tx_dbg_valid;
    uint32_t tx_dbg_slot;   /* tx_dbg 采样时间片 (500ms) 去重用 */
    struct sockaddr_in last_from;

    TaskHandle_t task;
    volatile bool running;

    /* ---- TURN 客户端 ----
     * relay 模式下对端只能通过 TURN 服务器到达, 本端也必须 Allocate 并发布 relay 候选
     * （设备在内网, 公网 TURN 服务器无法回连 host 候选）。
     * 未绑定时用 Send Indication, 绑定成功后用 ChannelData (路径最短)。 */
    int                turn_on;
    int                turn_state;      /* 0=idle 1=等401 2=等认证结果 3=已分配 */
    struct sockaddr_in turn_srv;
    rtc_turn_ctx_t     turn;
    int64_t            turn_last_ms;
    int                turn_tries;
    int                turn_437_retry;  /* 本会话 437 连续次数 (防 401/437 死循环) */
    int                turn_auth_retry; /* 本会话 401/438 连续次数 (防凭据错误时 Allocate 风暴) */
    int                turn_inited;
    /* 新会话的第一次 Allocate **强制无鉴权** (见 turn_alloc_begin): 跨会话缓存的
     * nonce 在公网 TURN 上会被当成「旧分配复用」回 437 或被静默丢弃, 实测会变成
     * 437/401 来回重试、把建连拖到 5s+。多花 1 个 RTT 换确定性。 */
    int                turn_force_unauth;
    char               turn_peer_ip[46];
    uint16_t           turn_peer_port;
    /* 远端 relay 候选 (浏览器侧 TURN 分配): 收到 ChannelData 时用它作为源地址,
     * 因为 TURN 服务器不告诉内层数据来自哪个 peer (RFC 5766 §11.4)。 */
    char               remote_relay_ip[46];
    uint16_t           remote_relay_port;
    uint32_t           remote_relay_ip_be;   /* 预解析的二进制地址: 避免每包 snprintf+strcmp */
    int64_t            turn_perm_ms;   /* 上次 CreatePermission 时刻 (60s 刷新) */
    /* 已授权过的对端目标 (IP:port) 小缓存。
     * ⚠️ 本 TURN 服务器实际是**按 (IP,port)** 校验 permission 的(比 RFC 5766 更严)，
     *    所以端口变化必须补发；但浏览器会给多条 relay 候选(同 IP 不同端口)，
     *    ICE_REVIVE_MS=1.2s 复活失败 pair 时目标会在两条之间来回切 ——
     *    只按 (IP,port) 判变化会变成每秒重发。用这个小缓存两者兼顾：
     *    每个目标只授权一次，切换时命中缓存直接跳过。 */
    char               turn_perm_ips[TURN_PERM_MAX][46];
    uint16_t           turn_perm_ports[TURN_PERM_MAX];
    int                turn_perm_n;
    int                turn_perm_next;
    bool               turn_perm_info_done;  /* PERMISSION_OK 是否已经打过一次 INFO */
    int64_t            turn_alloc_ok_ms; /* 上次 Allocate/Refresh 成功时刻 */
    uint16_t           turn_chan;       /* >0 = 已 ChannelBind */
    uint8_t            turn_txbuf[RTC_PKT_MAX + 128];

    rtc_session_stats_t st;

    uint8_t pkt[RTC_PKT_MAX];
    uint8_t enc[RTC_PKT_MAX + 64];
    int offs[RTP_MAX_PKTS];
    int sizes[RTP_MAX_PKTS];
};

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void set_state(rtc_session_t *s, rtc_session_state_t st)
{
    if (s->state == st) {
        return;
    }
    s->state = st;
    ESP_LOGI(TAG, "state -> %d", (int)st);
    if (s->cfg.on_state) {
        s->cfg.on_state(st, s->cfg.ctx);
    }
}

/* ==================== 跨会话 TURN 预热 (relay 首帧) ====================
 * relay 首帧里的 3 个 RTT —— 无鉴权 Allocate→401、鉴权 Allocate、CreatePermission
 * —— 前两个只在"本会话还没有分配"时才需要。RFC 5766 把分配绑在 5 元组上, 所以要
 * 复用分配就必须连 socket 一起留下: bye/重建时不再发 lifetime=0, 而是把 fd + 分配
 * + relay 地址寄存到这里, 下一个会话直接收养 —— offer 立刻带 relay 候选, 也不再
 * Allocate。保活由独立任务用同一 fd 每 TURN_REFRESH_MS 发一次 Refresh。
 * 失效路径: 超过 TURN_WARM_MAX_MS 没人用、TURN 服务器/账号变了、或服务器回
 * 437/438 —— 收养方把状态置回 IDLE, 完全走原有 Allocate 流程, 行为与优化前一致。
 * 预期收益: 中继建连省 ~2 个 TURN RTT (公网 TURN 实测 RTT ~200ms)。 */
#define TURN_WARM_MAX_MS     (9 * 60 * 1000)  /* Allocate lifetime=600s, 9 分钟闲置即释放 */
#define TURN_WARM_TICK_MS    5000
/* ⚠️ 默认关闭 (2026-11-27 实机): 公网 iotturn 对「同一 5 元组换会话复用旧分配」会回
 * 437 (Allocation Mismatch), 与既有 437 重试逻辑叠加后陷入 401/437 死循环, 中继永远
 * 连不上。要重新启用, 必须先做「收养前用 Refresh 探活、失败就释放并重新 Allocate」
 * 的握手, 再把这个开关打开。 */
#define RTC_TURN_WARM_REUSE  0

typedef struct {
    int            used;       /* 1 = 有闲置分配可被收养 */
    int            fd;         /* 闲置分配的 socket (与分配同一 5 元组) */
    int64_t        parked_ms;  /* 最近一次有主/续期的时刻 */
    rtc_turn_ctx_t turn;       /* server/user/pass/realm/nonce + relayed 地址 */
} turn_warm_t;

static turn_warm_t       s_warm;
static SemaphoreHandle_t s_warm_mtx;
static bool              s_warm_keeper_on;

static void turn_warm_lock(void)
{
    if (s_warm_mtx == NULL) {
        s_warm_mtx = xSemaphoreCreateMutex();
    }
    if (s_warm_mtx != NULL) {
        xSemaphoreTake(s_warm_mtx, portMAX_DELAY);
    }
}

static void turn_warm_unlock(void)
{
    if (s_warm_mtx != NULL) {
        xSemaphoreGive(s_warm_mtx);
    }
}

/* 发一个 TURN 控制报文到服务器 (闲置分配没有 session, 直接 sendto) */
static int turn_warm_send_locked(const uint8_t *buf, int len)
{
    if (s_warm.fd < 0 || s_warm.turn.server[0] == 0) {
        return -1;
    }
    struct sockaddr_in srv;
    memset(&srv, 0, sizeof(srv));
    srv.sin_family = AF_INET;
    srv.sin_port = htons(s_warm.turn.port);
    srv.sin_addr.s_addr = inet_addr(s_warm.turn.server);
    if (srv.sin_addr.s_addr == INADDR_NONE) {
        struct hostent *he = gethostbyname(s_warm.turn.server);
        if (he == NULL || he->h_addr_list[0] == NULL) {
            return -1;
        }
        memcpy(&srv.sin_addr, he->h_addr_list[0], 4);
    }
    for (int i = 0; i < 3; i++) {
        int n = (int)sendto(s_warm.fd, buf, (size_t)len, 0,
                            (struct sockaddr *)&srv, sizeof(srv));
        if (n == len) {
            return 0;
        }
        esp_rom_delay_us(2000);
    }
    return -1;
}

/* 释放并清空闲置分配 (调用方持锁) */
static void turn_warm_drop_locked(void)
{
    if (!s_warm.used) {
        return;
    }
    uint8_t rb[512];
    int rn = 0;
    if (rtc_turn_refresh_request(&s_warm.turn, 0, rb, sizeof(rb), &rn) == 0 && rn > 0) {
        turn_warm_send_locked(rb, rn);
    }
    if (s_warm.fd >= 0) {
        close(s_warm.fd);
    }
    memset(&s_warm, 0, sizeof(s_warm));
    s_warm.fd = -1;
}

static void turn_warm_keeper(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(TURN_WARM_TICK_MS));
        turn_warm_lock();
        if (s_warm.used) {
            int64_t now = now_ms();
            if (now - s_warm.parked_ms > TURN_WARM_MAX_MS) {
                ESP_LOGI(TAG, "TURN warm expired, release");
                turn_warm_drop_locked();
            } else if (now - s_warm.parked_ms >= TURN_REFRESH_MS) {
                uint8_t rb[512];
                int rn = 0;
                if (rtc_turn_refresh_request(&s_warm.turn, 600, rb, sizeof(rb), &rn) == 0 && rn > 0 &&
                    turn_warm_send_locked(rb, rn) == 0) {
                    s_warm.parked_ms = now;
                    ESP_LOGI(TAG, "TURN warm Refresh ok (relay %s:%u)",
                             s_warm.turn.relay_ip, s_warm.turn.relay_port);
                } else {
                    ESP_LOGW(TAG, "TURN warm Refresh failed, drop");
                    turn_warm_drop_locked();
                }
            }
        }
        turn_warm_unlock();
    }
}

/* ============================ 地址工具 ============================ */

static void ip4_str(uint32_t host_order, char *out, int cap)
{
    snprintf(out, (size_t)cap, "%u.%u.%u.%u",
             (unsigned)(host_order >> 24) & 0xFF, (unsigned)(host_order >> 16) & 0xFF,
             (unsigned)(host_order >> 8) & 0xFF, (unsigned)host_order & 0xFF);
}

/* ---- TURN: 控制报文统一发往服务器 ---- */
static void turn_send_ctl(rtc_session_t *s, const uint8_t *buf, int len)
{
    /* ⚠️ 必须检查返回值并重试 —— 实测 errno=105 (ENOBUFS) 真的会发生:
     * C5 WiFi/SDIO 的发送队列被同时进行的视频流占满时, 控制报文根本没出去,
     * 而旧代码直接忽略返回值, 日志照样打 "Allocate tx" -> 服务器收不到 -> 不回包
     * -> prealloc 白等 800ms -> 用户看到「点了半天才中继上」。
     * 这解释了「偶发、且过一两秒同样的包就成功」的全部现象。
     * 控制报文很小且不频繁, 这里最多重试 5 次 x 10ms (50ms), 远小于原来白等的 800ms。 */
    int last_e = 0;
    for (int i = 0; i < 50; i++) {
        int r = sendto(s->fd, buf, (size_t)len, 0,
                       (const struct sockaddr *)&s->turn_srv, sizeof(s->turn_srv));
        if (r >= 0) {
            return;
        }
        int e = errno;
        last_e = e;
        if (e != ENOBUFS && e != EAGAIN && e != EWOULDBLOCK && e != EIO) {
            ESP_LOGW(TAG, "TURN sendto failed errno=%d len=%d", e, len);
            return;
        }
        /* ⚠️ EIO 也要重试: 实测会话刚建好那 ~800ms 内 sendto 会连续返回 errno=5
         * (EIO, 新 socket 尚未就绪/路由未建立), 之后同一个 socket 就正常了。
         * 这正是「Allocate 发了 3 次服务器一次都不回」的第二种表现。
         * ⚠️ 2026-11-10: 原重试只有 5x10ms=50ms, 远短于实际不可用窗口
         * (实测 relay prealloc 每次都 `gave up`, 白等 800~1200ms 后由会话任务
         *  的下一轮重传才发出去) -> 改成 50x10ms=500ms, 覆盖实测窗口。 */
        vTaskDelay(pdMS_TO_TICKS(10));   /* 让出并等底层就绪 */
    }
    ESP_LOGE(TAG, "TURN sendto gave up (errno=%d x50) len=%d", last_e, len);
}

/* TURN 长期凭据缓存 (进程级, 跨会话复用)。
 * ⚠️ 原来 realm/nonce 只存在 rtc_session 里, 而 rtc_link_on_join() 每次都
 * destroy_session()+create -> calloc 清零后缓存丢失 -> 每次建连都先发一个
 * 无鉴权 Allocate 吃 401, 再带鉴权重发, 白费一个 RTT。
 * 实测中继建连 856ms vs P2P 606ms, 差的那 250ms 里就包含这段。
 * 同一 TURN 服务器的 realm/nonce 可跨会话复用; nonce 过期时服务器回
 * 438 Stale Nonce, 已有处理逻辑会自动换新并回写本缓存。 */
static char s_turn_realm_cache[96];
static char s_turn_nonce_cache[160];

static void turn_alloc_begin(rtc_session_t *s)
{
    uint8_t b[512];
    int n = 0;
    /* 本会话还没有凭据时, 用上次会话缓存下来的 realm/nonce 直接鉴权发送
     * ⚠️ 但新会话的第一包不使用任何缓存 (turn_force_unauth): 缓存 nonce 属于上一个
     * 5 元组/旧分配, 公网 TURN 会回 437 (Allocation Mismatch) 或干脆不回包,
     * 实测会反复 401/437 重试把建连拖到 5s+。无鉴权首包 1 RTT 换回一个属于本
     * 会话的 nonce, 总代价 ~200ms 且结果确定。 */
    if (s->turn_force_unauth) {
        s->turn_force_unauth = 0;
        s->turn.realm[0] = 0;
        s->turn.nonce[0] = 0;
    } else if (s->turn.realm[0] == 0 && s_turn_realm_cache[0] != 0 && s_turn_nonce_cache[0] != 0) {
        snprintf(s->turn.realm, sizeof(s->turn.realm), "%s", s_turn_realm_cache);
        snprintf(s->turn.nonce, sizeof(s->turn.nonce), "%s", s_turn_nonce_cache);
    }
    int auth = (s->turn.realm[0] != 0 && s->turn.nonce[0] != 0);
    int r = auth ? rtc_turn_allocate_auth_request(&s->turn, b, sizeof(b), &n)
                 : rtc_turn_allocate_request(&s->turn, b, sizeof(b), &n);
    if (r != 0 || n <= 0) {
        ESP_LOGW(TAG, "TURN Allocate build failed r=%d", r);
        s->turn_state = TURN_STATE_IDLE;
        return;
    }
    turn_send_ctl(s, b, n);
    s->turn_last_ms = now_ms();
    s->turn_tries++;
    s->turn_state = auth ? TURN_STATE_WAIT_OK : TURN_STATE_WAIT_401;
    ESP_LOGI(TAG, "TURN Allocate tx (auth=%d %dB try=%d)", auth, n, s->turn_tries);
}

/* Allocate 成功后注册 relay 本地候选, 并重建配对表。
 * ⚠️ 必须做: 经 TURN 转发的包源地址是 relay 地址, 而设备原来只有 host 本地候选,
 * 于是 ICE 检查的源地址与声明的候选不一致 -> 浏览器校验不过全部丢弃
 * (实机: ice_tx=7 但 ice_rx=0)。 */
static void ice_add_relay_local(rtc_session_t *s, const char *ip, uint16_t port)
{
    rtc_ice_cand_t remotes[RTC_ICE_MAX_CAND];
    int nr = 0;
    for (int i = 0; i < s->ice.n_pairs && nr < RTC_ICE_MAX_CAND; i++) {
        int dup = 0;
        for (int j = 0; j < nr; j++) {
            if (strcmp(remotes[j].ip, s->ice.pairs[i].remote.ip) == 0 &&
                remotes[j].port == s->ice.pairs[i].remote.port) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            remotes[nr++] = s->ice.pairs[i].remote;
        }
    }
    rtc_ice_checklist_add_local(&s->ice, ip, port, RTC_CAND_RELAY);
    /* 清空后用全部 local × remote 重建 */
    s->ice.n_pairs = 0;
    for (int i = 0; i < nr; i++) {
        rtc_ice_checklist_add_remote(&s->ice, remotes[i].ip, remotes[i].port,
                                     remotes[i].type, remotes[i].priority);
    }
    ESP_LOGI(TAG, "relay local %s:%u added, local=%d remote=%d pairs=%d",
             ip, port, (int)s->ice.n_local, nr, s->ice.n_pairs);
}

/* 尝试收养闲置的 TURN 分配 (fd + 分配 + relay 地址)。成功时:
 *   s->fd / s->local_port / s->turn / s->turn_state 已就绪, 调用方跳过 socket 创建;
 * relay 候选由调用方在 checklist 初始化后补入 (见 rtc_session_create)。
 * 返回 1 = 收养成功 (后续无需 Allocate)。 */
static int turn_warm_take(rtc_session_t *s)
{
    if (!RTC_TURN_WARM_REUSE) {
        return 0;
    }
    if (!s->turn_on || s->cfg.turn_server == NULL || s->cfg.turn_server[0] == 0) {
        return 0;
    }
    int ok = 0;
    turn_warm_lock();
    if (s_warm.used && s_warm.fd >= 0 &&
        strcmp(s_warm.turn.server, s->cfg.turn_server) == 0 &&
        s_warm.turn.port == (uint16_t)s->cfg.turn_port) {
        struct sockaddr_in a;
        socklen_t al = sizeof(a);
        memset(&a, 0, sizeof(a));
        if (getsockname(s_warm.fd, (struct sockaddr *)&a, &al) == 0) {
            s->fd = s_warm.fd;
            s->local_port = ntohs(a.sin_port);
            s->turn = s_warm.turn;
            s->turn_state = TURN_STATE_ALLOCATED;
            s->turn_force_unauth = 0;   /* 分配已存在, 不需要 401 往返 */
            s->turn_alloc_ok_ms = now_ms();
            s->turn_perm_ms = 0;        /* 新 peer 必须重发 CreatePermission */
            s->turn_peer_ip[0] = 0;
            s->turn_chan = 0;
            s->turn_tries = 0;
            memset(&s_warm, 0, sizeof(s_warm));   /* 所有权转移给会话 */
            s_warm.fd = -1;
            ok = 1;
        } else {
            ESP_LOGW(TAG, "TURN warm fd unusable, drop");
            turn_warm_drop_locked();
        }
    }
    turn_warm_unlock();
    if (ok) {
        ESP_LOGI(TAG, "TURN warm adopted relay=%s:%u port=%u (skip Allocate)",
                 s->turn.relay_ip, s->turn.relay_port, (unsigned)s->local_port);
    }
    return ok;
}

/* 把本会话的 TURN 分配寄存为闲置预热项 (不释放 allocation、不关 fd)。
 * 返回 1 = 已寄存 (调用方不得再 close 该 fd); 0 = 未寄存, 走原有释放流程。 */
static int turn_warm_park(rtc_session_t *s)
{
    if (!RTC_TURN_WARM_REUSE) {
        return 0;
    }
    if (!s->turn_on || s->fd < 0 || s->turn.relay_ip[0] == 0) {
        return 0;
    }
    turn_warm_lock();
    if (s_warm.used) {
        turn_warm_unlock();
        return 0;   /* 已有闲置分配: 本会话照旧释放, 避免堆两条分配 */
    }
    memset(&s_warm, 0, sizeof(s_warm));
    s_warm.fd = s->fd;
    s_warm.used = 1;
    s_warm.parked_ms = now_ms();
    s_warm.turn = s->turn;
    s_warm.turn.port = (uint16_t)s->cfg.turn_port;
    snprintf(s_warm.turn.server, sizeof(s_warm.turn.server), "%s", s->cfg.turn_server);
    if (!s_warm_keeper_on) {
        s_warm_keeper_on = (xTaskCreatePinnedToCore(turn_warm_keeper, "turn_warm", 4096,
                                                    NULL, 3, NULL, 0) == pdPASS);
    }
    ESP_LOGI(TAG, "TURN warm parked relay=%s:%u fd=%d (下次建连省 2 RTT)",
             s_warm.turn.relay_ip, s_warm.turn.relay_port, s_warm.fd);
    turn_warm_unlock();
    return 1;
}

/* 对 peer 建立 permission (幂等: 同一目标只授权一次)
 *
 * ⚠️⚠️ 判据 = **(IP, port)**, 并且用一个 4 槽小缓存记住已授权过的目标。
 *   1) 本 TURN 服务器实际是**按 (IP, port)** 校验 permission 的(比 RFC 5766 更严)。
 *      只按 IP 判变化会导致 ICE 换到另一条 relay 候选(同 IP 不同 port)时不再补授权,
 *      媒体被服务器静默丢弃 —— 实测表现为「连上几秒后就定格」。
 *   2) 但浏览器常给**多条** relay 候选(UDP + TCP 两次分配, 同 IP 不同 port),
 *      而 ICE_REVIVE_MS=1.2s 会不停复活那条走不通的 pair, 目标在两条 port 之间来回切。
 *      若无缓存, 每次都判"变了" -> 每秒 1~2 次 CreatePermission 贯穿整个会话
 *      (串口上就是「TURN permission ok 一直在打印」)。
 *   缓存让每个目标各自只授权一次, 来回切换时命中缓存直接 return —— 两个问题一起解决。
 */
static bool turn_perm_known(const rtc_session_t *s, const char *ip, uint16_t port)
{
    for (int i = 0; i < s->turn_perm_n; i++) {
        if (s->turn_perm_ports[i] == port && strcmp(s->turn_perm_ips[i], ip) == 0) {
            return true;
        }
    }
    return false;
}

static void turn_perm_remember(rtc_session_t *s, const char *ip, uint16_t port)
{
    int slot;
    if (s->turn_perm_n < TURN_PERM_MAX) {
        slot = s->turn_perm_n++;
    } else {
        slot = s->turn_perm_next;
        s->turn_perm_next = (s->turn_perm_next + 1) % TURN_PERM_MAX;
    }
    snprintf(s->turn_perm_ips[slot], sizeof(s->turn_perm_ips[slot]), "%s", ip);
    s->turn_perm_ports[slot] = port;
}

static void turn_peer_prepare(rtc_session_t *s, const char *peer_ip, uint16_t peer_port)
{
    if (s->turn_state != TURN_STATE_ALLOCATED) {
        return;
    }
    if (s->turn_perm_ms != 0 && turn_perm_known(s, peer_ip, peer_port)) {
        /* 该目标已授权: 端口/地址来回切也不重发 */
        s->turn_peer_port = peer_port;
        return;
    }
    bool ip_changed = (strcmp(peer_ip, s->turn_peer_ip) != 0);
    bool port_changed = (s->turn_peer_port != peer_port);
    if (ip_changed || port_changed) {
        /* 地址变了: ChannelBind 绑的是**此刻**的 peer 地址, 而 RFC 5766 里 channel
         * 一旦绑定无法改绑 (只能解绑)。若继续用旧 channel, TURN 服务器会把包转发到
         * 已经失效的旧地址 —— 表现为「连上了但没画面」。这里把 turn_chan 清零,
         * send_raw_to 会自动回落到 Send Indication (每包都带 XOR-PEER-ADDRESS,
         * 目标永远最新)。 */
        s->turn_chan = 0;
    }
    snprintf(s->turn_peer_ip, sizeof(s->turn_peer_ip), "%s", peer_ip);
    s->turn_peer_port = peer_port;
    uint8_t b[512];
    int n = 0;
    if (rtc_turn_create_permission_request(&s->turn, peer_ip, b, sizeof(b), &n) == 0 && n > 0) {
        turn_send_ctl(s, b, n);
        s->turn_perm_ms = now_ms();
        turn_perm_remember(s, peer_ip, peer_port);
        ESP_LOGD(TAG, "TURN CreatePermission -> %s:%u", peer_ip, (unsigned)peer_port);
    }
    /* ChannelBind: 理论上绑定后媒体包走 ChannelData (4 字节头) 而非 Send Indication
     * (36 字节头), 每包省 32 字节 ≈ 2.6% 带宽。
     * ⚠️ **实测不可用, 已放弃**: 加上之后 ChannelBind 确实成功(收到 CHBIND_OK),
     *   但紧接着 ICE 就卡死 —— 第一个 STUN Binding Request 用 ChannelData 发出后
     *   再也没有 pair OK, 也没收到服务器的任何响应, 整个建连停在 connecting。
     *   疑点: 本 TURN 服务器(turn.makeiot.cn) 对 ChannelData 转发的处理,
     *   或设备侧 channel 语义与该实现不一致。排查成本高、收益仅 20kbps, 不改。
     *   保留 Send Indication: 每包带 XOR-PEER-ADDRESS, 目标永远最新, 也天然
     *   免了"peer 变了但 channel 无法改绑"的问题。 */
    if (rtc_turn_channel_bind_request(&s->turn, peer_ip, peer_port, TURN_CHANNEL,
                                      b, sizeof(b), &n) == 0 && n > 0) {
        (void)n;
    }
}

/* 目标是否就是远端的 relay 候选 (只有这种目标才必须经 TURN 转发)。
 * ⚠️ 每包都会调用 (275 次/秒), 必须只用整数比较 —— 早期版本用
 *    ip4_str()+snprintf+strcmp, 属纯浪费。 */
static int to_is_remote_relay(const rtc_session_t *s, const struct sockaddr_in *to){
    if (s->remote_relay_ip_be == 0 || s->remote_relay_port == 0) {
        return 0;
    }
    if (to->sin_addr.s_addr == s->remote_relay_ip_be &&
        ntohs(to->sin_port) == s->remote_relay_port) {
        return 1;
    }
    /* ⚠️ 2026-11-10: 浏览器同时给了**多条** relay 候选 (UDP + TCP 两个
     * `turn:...?transport=tcp` 分配), remote_relay_port 只记了其中一条。
     * 实际选中的若是另一条, 这里就判成「直连」→ 不发 TURN 封装(还能通, 因为
     * TURN 5 元组本来就是这个 socket)、但 `path=` 报 WAN 导致码率按 2M 走而不是
     * 中继档 1.75M。放宽判定: 目标 IP 是 TURN 服务器且不是 TURN 控制端口 => relay。 */
    if (to->sin_addr.s_addr == s->turn_srv.sin_addr.s_addr &&
        ntohs(to->sin_port) != s->cfg.turn_port) {
        return 1;
    }
    return 0;
}

/* 当前是否真的走 TURN 中继。
 *
 * ⚠️⚠️ 判据必须是「**选中 pair** 的候选类型」, 不能用 last_send_relay(逐包刷新的
 *    "最近一次发送路径")。它只在 send_raw_to 里按目标地址翻牌, 而 ICE 检查包、回包、
 *    重传都可能把目标切到别的候选 —— 实测后果: relay 会话被误判成 P2P, 于是码率按 2M
 *    走(而不是 1.25M)、pacing 用 900us/包(而不是 2900us), 等于把 2Mbps 硬灌进 TURN
 *    出口 -> 疯狂丢包、NACK 风暴。
 * ⚠️ 另外 selected 可能长期为 -1(见 rtc_ice_checklist.c 步骤 4 的说明)。此时不能再回
 *    到逐包标志, 否则 pacing/码率档会**逐包抖动**(同一会话里 900/2900us 交替),
 *    比稳定地选错更糟。用 path_relay_latch 把它"粘住": 一旦确认为 relay 就保持。 */
int rtc_session_is_relay(const rtc_session_t *s)
{
    if (s == NULL) {
        return 0;
    }
    rtc_session_t *m = (rtc_session_t *)s;   /* 只写内部的 latch 缓存 */
    const rtc_ice_pair_t *p = rtc_ice_checklist_selected(&s->ice);
    if (p != NULL) {
        int relay = (p->remote.type == RTC_CAND_RELAY);
        if (!relay && p->local_idx >= 0 && p->local_idx < s->ice.n_local &&
            s->ice.local[p->local_idx].type == RTC_CAND_RELAY) {
            relay = 1;
        }
        if (relay) {
            m->path_relay_latch = 1;
        }
        return relay;
    }
    return m->path_relay_latch;
}

/* 统一发送: 仅当目标是远端 relay 候选且本端已 Allocate 时经 TURN 转发。
 * ⚠️ 不能对所有目标都走 TURN: 否则 P2P 也会被劫持 (实测 turn 分配后
 *    普通 host 目标也被封装 -> Permission 错误 -> P2P 直接断链)。 */
/* ⚠️ s->turn_txbuf 被两个任务共用: media_send_task (音视频 RTP) 与 session_task
 * (收到 NACK 时的重传)。两者并发调用本函数会互相覆盖同一个封装缓冲 ->
 * 发出的 TURN 报文被破坏, TURN 服务器/浏览器直接丢弃, 表现为「越重传越丢」。
 * 必须把「封装 + sendto」串行化 (临界区只有几微秒)。 */
static SemaphoreHandle_t s_txbuf_mtx = NULL;

static void send_raw_to(rtc_session_t *s, const uint8_t *buf, int len,
                        const struct sockaddr_in *to)
{
    s->last_send_relay = 0;   /* 每包刷新: 保持"最近一次发送路径"语义准确 */
    if (s->turn_state == TURN_STATE_ALLOCATED && to_is_remote_relay(s, to)) {
        s->last_send_relay = 1;
        bool locked = (s_txbuf_mtx != NULL) &&
                      (xSemaphoreTake(s_txbuf_mtx, portMAX_DELAY) == pdTRUE);
        char ip[32];
        uint16_t port = ntohs(to->sin_port);
        ip4_str(ntohl(to->sin_addr.s_addr), ip, sizeof(ip));
        turn_peer_prepare(s, ip, port);
        int n = 0;
        if (s->turn_chan != 0 && TURN_CHANNEL == s->turn_chan) {
            if (rtc_turn_channel_data(s->turn_chan, buf, len, s->turn_txbuf,
                                      sizeof(s->turn_txbuf), &n) == 0 && n > 0) {
                turn_send_ctl(s, s->turn_txbuf, n);
                if (locked) {
                    xSemaphoreGive(s_txbuf_mtx);
                }
                return;
            }
        }
        /* 未绑定通道: 用 Send Indication */
        if (rtc_turn_send_indication(ip, port, buf, len, s->turn_txbuf,
                                     sizeof(s->turn_txbuf), &n) == 0 && n > 0) {
            turn_send_ctl(s, s->turn_txbuf, n);
            if (locked) {
                xSemaphoreGive(s_txbuf_mtx);
            }
            return;
        }
        if (locked) {
            xSemaphoreGive(s_txbuf_mtx);
        }
    }
    {
        /* ⚠️ 这里既发媒体 RTP 也发 ICE 的 STUN 检查报文, 两种都不能静默丢失:
         * 实测会话初期 sendto 会返回 EIO(errno=5)/ENOBUFS(errno=105),
         * 旧实现只计数 -> STUN 请求被丢掉 -> 该 pair 永远拿不到响应 ->
         * 「checklist 启动了却没有 pair OK」-> 浏览器 ICE 停在 checking。
         *
         * ⚠️⚠️ 2026-11-28 必须用 MSG_DONTWAIT 发送:
         *   阻塞式 sendto 在 lwIP/esp_hosted 的发送队列满时会**一直等**到有空位。
         *   实测发送任务因此每 30s 出现一次 98~141ms 的停顿 (VID 30s 的 gapmax),
         *   停顿期间编码器还在出帧 -> 队列积压 -> 恢复后 3~4 帧连着灌进空口 ->
         *   后到的帧超过 Chrome 的抖动缓冲截止时间被整帧丢弃。症状极具误导性:
         *   设备侧 750 帧/30s 满帧、0 丢弃, 浏览器只有 21fps 且 packetsLost≈0。
         *   改成非阻塞 + 最多 4ms 忙等重试: 队列空就立刻发, 满就在 4ms 内重试,
         *   仍失败就丢这一包 (计入 g_rtp_pkt_drop, 由 NACK/IDR 恢复)。
         *   宁丢一包, 不要停 140ms —— 后者一次就要废掉 3~4 帧。 */
        int r = -1;
#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0x40
#endif
        for (int attempt = 0; attempt < 5; attempt++) {
            r = sendto(s->fd, buf, (size_t)len,
                       MSG_DONTWAIT, (const struct sockaddr *)to, sizeof(*to));
            if (r >= 0) {
                break;
            }
            int e = errno;
            if (e == EAGAIN || e == EWOULDBLOCK || e == ENOBUFS || e == EIO) {
                if (attempt < 4) {
                    /* HZ=100 时 vTaskDelay(1 tick)=10ms 太粗, 这里用忙等 */
                    esp_rom_delay_us(1000);
                    continue;
                }
            } else {
                break;
            }
        }
        if (r < 0) {
            int e = errno;
            g_rtp_last_errno = e;
            if (e == EAGAIN || e == EWOULDBLOCK || e == ENOBUFS || e == EIO) {
                g_rtp_pkt_drop++;
                s->st.drop++;
                esp_rom_delay_us(500);
            } else {
                s->st.tx_err++;
                g_rtp_tx_err++;
            }
        }
    }
}

/* 同网段判定 (只比前 3 个 octet): 家用/办公 LAN 基本都是 /24。
 * 用于在 ICE 没选路时判断「对端的 host 候选是不是真的在我这条链路上」。 */
static bool same_subnet24(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    int dots = 0;
    for (int i = 0;; i++) {
        if (a[i] == '\0' || b[i] == '\0' || a[i] != b[i]) {
            return false;
        }
        if (a[i] == '.' && ++dots == 3) {
            return true;
        }
    }
}

static int peer_addr(rtc_session_t *s, struct sockaddr_in *out)
{
    const rtc_ice_pair_t *p = rtc_ice_checklist_selected(&s->ice);
    if (p != NULL) {
        memset(out, 0, sizeof(*out));
        out->sin_family = AF_INET;
        out->sin_port = htons(p->remote.port);
        out->sin_addr.s_addr = inet_addr(p->remote.ip);
        return 0;
    }
    /* ICE 未完成前, 用最近一次收到对端报文的源地址 (对端已选定路径)。
     * ⚠️⚠️ 但 last_from 可能是**公网/中继**地址 (浏览器的 srflx 候选、或 TURN 的转发
     * 源): 同局域网下把媒体灌到自己的公网映射上要走 NAT 回环, 实测丢包暴涨、
     * RTT 冲到 500ms、30s 内 REMB 崩到 46k —— 用户感知就是"卡死"。
     * 因此只要对端有一条 **host 候选落在我们自己的网段**上, 就直接用它:
     * 那正是浏览器同一个 UDP socket 的局域网地址, 不存在回环问题。
     * 对端真的在公网时它的 host 候选是它自己的内网地址, 网段对不上 -> 仍走 last_from。 */
    if (s->has_last_from) {
        char lf[46];
        ip4_str(ntohl(s->last_from.sin_addr.s_addr), lf, sizeof(lf));
        if (same_subnet24(lf, s->local_ip)) {
            *out = s->last_from;
            return 0;
        }
        for (int i = 0; i < s->ice.n_pairs; i++) {
            const rtc_ice_pair_t *q = &s->ice.pairs[i];
            if (q->remote.type == RTC_CAND_HOST && same_subnet24(q->remote.ip, s->local_ip)) {
                memset(out, 0, sizeof(*out));
                out->sin_family = AF_INET;
                out->sin_port = htons(q->remote.port);
                out->sin_addr.s_addr = inet_addr(q->remote.ip);
                return 0;
            }
        }
        *out = s->last_from;
        return 0;
    }
    return -1;
}

/* 当前路径的单包 RTP 上限. 三条路径的封装/实测 MTU 都不同:
 *   私网直连 (host): RTP 1400 -> IP 1438, 局域网 MTU 1500, 安全
 *   公网直连 (srflx): RTP 1400 -> IP 1438 在 4G/5G/CGNAT/VPN 上可能超 MTU
 *                     (这些路径常见 1400 甚至 1280) -> 取 WebRTC 惯例 1200
 *   TURN 中继:      额外 36B Send Indication, 实测到服务器路径 MTU 仅 1464 ->
 *                     取 1360 (IP 1436), 详见 RTP_MTU_RELAY 注释 */
static bool ipv4_is_private(uint32_t s_addr)
{
    const uint8_t *o = (const uint8_t *)&s_addr;   /* 网络字节序, o[0..1] 即前两个 octet */
    /* ⚠️ 100.64.0.0/10 (CGNAT) 不算 private: 那是运营商 NAT 后的地址, 对端实际在
     * WAN 上, MTU 必须按 RTP_MTU_WAN(1200) 走, 否则会撞运营商链路 MTU 分片。 */
    return o[0] == 10 ||
           (o[0] == 192 && o[1] == 168) ||
           (o[0] == 172 && o[1] >= 16 && o[1] <= 31);
}

static int rtp_mtu_for(rtc_session_t *s)
{
    struct sockaddr_in to;
    if (peer_addr(s, &to) == 0) {
        if (to_is_remote_relay(s, &to)) {
            return RTP_MTU_RELAY;
        }
        return ipv4_is_private(to.sin_addr.s_addr) ? RTP_MTU : RTP_MTU_WAN;
    }
    return RTP_MTU;
}

static void retx_reset(void);

static void send_to_peer(rtc_session_t *s, const uint8_t *buf, int len)
{
    struct sockaddr_in to;
    if (peer_addr(s, &to) != 0) {
        s->st.drop++;
        return;
    }
    /* TURN 已分配时, 发往对端的报文自动封装并投递到 TURN 服务器 */
    send_raw_to(s, buf, len, &to);
}

/* ============================ 生命周期 ============================ */

static void session_task(void *arg);
static int drain_dtls_out(rtc_session_t *s);
static void turn_resolve_cached(rtc_session_t *s);

rtc_session_t *rtc_session_create(const rtc_session_cfg_t *cfg)
{
    if (cfg == NULL) {
        return NULL;
    }
    rtc_session_t *s = (rtc_session_t *)calloc(1, sizeof(*s));
    if (s == NULL) {
        return NULL;
    }
    s->cfg = *cfg;
    /* ⚠️ TURN 开关必须在**创建时**就置位, 否则 rtc_session_turn_prealloc() 会
     * 在开头 `if (!s->turn_on) return 0;` 直接返回 —— relay 候选只能等收到
     * answer 后由会话任务补出来。实测后果(串口):
     *   失败: answer -> Allocate -> checklist start (1 pairs) -> relay 候选才到
     *         -> 新 pair 不会再被检查 -> 没有 pair OK -> 浏览器 ICE 停在 checking
     *         -> PC failed -> 页面 watchdog rejoin -> 用户看到「转好久才中继上」
     *   成功: 候选齐了再 checklist start (2 pairs) -> pair OK rtt=92ms -> 783ms 连上
     * 早置位后 prealloc 会在发 offer 前完成 Allocate, offer 直接带 relay 候选。 */
    if (s->cfg.turn_server != NULL && s->cfg.turn_server[0] != 0) {
        s->turn_on = 1;
        /* 本会话第一包 Allocate 走无鉴权 (拿属于本 5 元组的新 nonce) */
        s->turn_force_unauth = 1;
    }
    if (s->cfg.video_pt <= 0) {
        s->cfg.video_pt = 96;
    }
    if (s->cfg.audio_pt <= 0) {
        s->cfg.audio_pt = 111;
    }
    s->state = RTC_SESSION_CLOSED;
    s->t0_ms = (uint64_t)now_ms();
    /* 新会话清空重传缓存: 否则旧会话的包可能命中新会话的 NACK (seq 区间重叠)
     * -> 把上一条会话的加密包重发给新对端, 对方直接丢弃，白白占用带宽。 */
    retx_reset();
    /* TURN 封装缓冲的跨任务互斥 (见 send_raw_to 注释) */
    if (s_txbuf_mtx == NULL) {
        s_txbuf_mtx = xSemaphoreCreateMutex();
    }
    s->video_ssrc = esp_random();
    s->audio_ssrc = esp_random();
    s->vhdr.ssrc = s->video_ssrc;
    s->vhdr.pt = (uint8_t)s->cfg.video_pt;
    s->ahdr.ssrc = s->audio_ssrc;
    s->ahdr.pt = (uint8_t)s->cfg.audio_pt;
    s->vhdr.seq = (uint16_t)esp_random();
    s->ahdr.seq = (uint16_t)esp_random();

    /* 跨会话 TURN 预热: 上一个会话留下的 socket + allocation 直接收养,
     * 省掉本会话的 Allocate (公网 TURN 约 2 个 RTT), 并让 offer 立刻能带 relay 候选。 */
    int warm_ok = turn_warm_take(s);
    if (!warm_ok) {
        /* UDP socket */
        s->fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s->fd < 0) {
            ESP_LOGE(TAG, "socket failed");
            free(s);
            return NULL;
        }
        int rcv = 256 * 1024;
        setsockopt(s->fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
        /* ⚠️ 发送缓冲必须小: 128KB 在 2Mbps 下等于 0.5s 的隐形排队, 队列满时
         * 阻塞式 sendto 会把发送任务按住上百毫秒 (实测 gapmax 98~141ms), 之后
         * 集中爆发发货 —— 这是浏览器「收帧率只有 21fps 但丢包率≈0」的真正原因。
         * 32KB ≈ 23 包 ≈ 130ms@2Mbps, 配合 MSG_DONTWAIT 让背压立刻可见。 */
        int snd = 32 * 1024;
        setsockopt(s->fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd));
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        a.sin_port = 0;
        if (bind(s->fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
            ESP_LOGE(TAG, "bind failed errno=%d", errno);
            close(s->fd);
            free(s);
            return NULL;
        }
        socklen_t al = sizeof(a);
        getsockname(s->fd, (struct sockaddr *)&a, &al);
        s->local_port = ntohs(a.sin_port);
    }
    /* ⚠️ 必须非阻塞: 同步 sendto 在 WiFi 拥塞时阻塞会卡死调用方 (_media_send 线程),
     * 进而导致 V4L2 M2M 编码器输出 buffer 耗尽 -> get_frame() 永久阻塞 -> 媒体线程死锁.
     * 收养来的 fd 创建时已设过, 这里再设一次是幂等的。 */
    {
        int flags = fcntl(s->fd, F_GETFL, 0);
        if (flags >= 0) {
            fcntl(s->fd, F_SETFL, flags | O_NONBLOCK);
        }
    }
    if (warm_ok) {
        /* 补齐 TURN 服务器地址与凭据 (上一会话已解析过, 这里是缓存命中, 不走 DNS)。
         * 否则首 tick 前 turn_srv 为 0, TURN 服务器的控制/数据包会被当成对端包丢弃。 */
        turn_resolve_cached(s);
    }

    /* 本地 IP */
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    if (netif != NULL && esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr != 0) {
        snprintf(s->local_ip, sizeof(s->local_ip), IPSTR, IP2STR(&ip.ip));
    } else {
        snprintf(s->local_ip, sizeof(s->local_ip), "0.0.0.0");
    }

    /* 本地 ICE 凭据 */
    char ufrag[32], pwd[80];
    for (int i = 0; i < 8; i++) {
        ufrag[i] = "abcdefghijklmnopqrstuvwxyz0123456789"[esp_random() % 36];
    }
    ufrag[8] = 0;
    for (int i = 0; i < 24; i++) {
        pwd[i] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"[esp_random() % 62];
    }
    pwd[24] = 0;

    rtc_ice_checklist_init(&s->ice, ufrag, pwd, true,
                           ((uint64_t)esp_random() << 32) | esp_random());
    rtc_ice_checklist_add_local(&s->ice, s->local_ip, s->local_port, RTC_CAND_HOST);
    if (warm_ok && s->turn.relay_ip[0] != 0) {
        /* 收养的分配: relay 候选直接进 offer (不再依赖 trickle, 也不会有
         * "offer 缺 relay → 重协商" 那 600ms)。候选消息由 offer 的 SDP 承载。 */
        ice_add_relay_local(s, s->turn.relay_ip, s->turn.relay_port);
    }

    s->dtls = rtc_dtls_create();
    if (s->dtls == NULL || rtc_dtls_init(s->dtls) != 0) {
        ESP_LOGE(TAG, "dtls init failed");
        rtc_dtls_destroy(s->dtls);
        close(s->fd);
        free(s);
        return NULL;
    }
    ESP_LOGI(TAG, "created on %s:%u (ufrag %s)", s->local_ip, s->local_port, ufrag);
    return s;
}

void rtc_session_destroy(rtc_session_t *s)
{
    if (s == NULL) {
        return;
    }
    rtc_session_stop(s);
    /* ⚠️ 必须显式释放 TURN 分配 (Refresh + LIFETIME=0)。
     * RFC 5766 没有独立的 Release 方法, 释放分配就是把 lifetime 刷成 0。
     * 不释放的话服务器会把这条分配保留到 lifetime 结束 (Allocate 回的 600s),
     * 而我们**在会话存活期间每 300s 刷新一次** -> P2P 跑 30 分钟, 这条老分配就
     * 一直挂着。用户来回切 P2P/中继时, 服务端会累积多条分配 (老会话的 + 新会话的
     * + 浏览器的), 一旦撞上 iotturn 的配额, 新 Allocate 被拒 -> 表现为
     * 「P2P 播放很久后切中继连不上」。发两次因为 UDP 可能丢。 */
    int keep_fd = 0;
    if (s->turn_state == TURN_STATE_ALLOCATED && s->fd >= 0) {
        /* 优先把 fd + 分配寄存成跨会话预热项: 下个会话直接收养, 省掉 Allocate 的
         * 2 个 RTT, offer 也能立刻带 relay 候选。只有"已有闲置分配"时才走原来的
         * lifetime=0 释放路径 —— 同一时刻最多寄存器一条分配, 免得撞 iotturn 配额。 */
        if (turn_warm_park(s)) {
            keep_fd = 1;
        } else {
            uint8_t rb[512];
            int rn = 0;
            if (rtc_turn_refresh_request(&s->turn, 0, rb, sizeof(rb), &rn) == 0 && rn > 0) {
                turn_send_ctl(s, rb, rn);
                turn_send_ctl(s, rb, rn);
                ESP_LOGI(TAG, "TURN release (lifetime=0) sent");
            }
        }
        s->turn_state = TURN_STATE_IDLE;
    }
    rtc_dtls_destroy(s->dtls);
    if (s->fd >= 0 && !keep_fd) {
        close(s->fd);
    }
    free(s);
}

/* ============================ SDP ============================ */

int rtc_session_build_offer(rtc_session_t *s, char *buf, int cap, int *out_len)
{
    if (s == NULL || buf == NULL || cap <= 0) {
        return -1;
    }
    char cand[160];
    /* 把所有本地候选 (host + TURN relay) 都写进 SDP。
     * relay 候选必须在 offer 里, 不能只靠 trickle: 浏览器 connecting 超时后会重发
     * join, 设备重建会话时 relay 端口漂移, 旧候选失效 -> ICE 永远 checking。 */
    char cands[512] = {0};
    int cn = 0;
    for (int i = 0; i < s->ice.n_local && cn < (int)sizeof(cands) - 170; i++) {
        char c[160];
        rtc_ice_build_candidate(c, sizeof(c), s->ice.local[i].foundation,
                                s->ice.local[i].ip, s->ice.local[i].port,
                                s->ice.local[i].priority,
                                s->ice.local[i].type == RTC_CAND_RELAY ? "relay" :
                                (s->ice.local[i].type == RTC_CAND_SRFLX ? "srflx" : "host"));
        cn += snprintf(cands + cn, sizeof(cands) - (size_t)cn, "a=%s\r\n", c);
    }
    if (cn == 0) {
        rtc_ice_build_candidate(cand, sizeof(cand), "1", s->local_ip, s->local_port,
                                s->ice.local[0].priority, "host");
        snprintf(cands, sizeof(cands), "a=%s\r\n", cand);
    }
    (void)cand;
    const char *fp = rtc_dtls_local_fingerprint(s->dtls);

    int n = snprintf(buf, (size_t)cap,
        "v=0\r\n"
        "o=- %u 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        /* ⚠️ 纯视频会话 (产品决策: 不做双向对讲, 2026-11-28 在此彻底移除音频)。
         * 原实现无条件塞了一条 opus 音频 m-line + audio SSRC, 与
         * webrtc_app 里 audio_dir=NONE 的配置互相矛盾: SDP 里承诺了音频却从不发,
         * 浏览器白建一路接收器/一个 BUNDLE 子流, 还多占一份抖动缓冲与统计。
         * 现在 BUNDLE 只有一路, mid 用 0。 */
        "a=group:BUNDLE 0\r\n"
        "a=msid-semantic: WMS\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF %d\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=rtcp:9 IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:%s\r\n"
        "a=ice-pwd:%s\r\n"
        "a=ice-options:trickle\r\n"
        "a=fingerprint:sha-256 %s\r\n"
        "a=setup:actpass\r\n"
        "a=mid:0\r\n"
        /* 设备只发不收 (video_dir=SEND_ONLY): sendrecv 会让浏览器以为设备在听,
         * 也可能让某些实现回送媒体。标准写法是 sendonly。 */
        "a=sendonly\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:%d H264/90000\r\n"
        "a=rtcp-fb:%d nack\r\n"
        "a=rtcp-fb:%d nack pli\r\n"
        /* goog-remb: 浏览器只有在 offer 里看到它才会发 REMB 带宽估计。
         * 少了这一行, 接收端反馈通道等于不存在 (ABR 只能瞎猜)。 */
        "a=rtcp-fb:%d goog-remb\r\n"
        /* profile-level-id 必须 4.0 (42e028): 1080p25 = 8160 MBs / 204000 MB/s 已超
         * Level 3.1 (3600 MBs / 108000 MB/s)。Safari/iOS 会按 level 校验。 */
        "a=fmtp:%d level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e028\r\n"
        "a=msid:cam video\r\n"
        "a=ssrc:%u cname:rtc-peer\r\n"
        "a=ssrc:%u msid:cam video\r\n"
        "%s",
        (unsigned)esp_random(),
        s->cfg.video_pt,
        s->ice.local_ufrag, s->ice.local_pwd, fp,
        s->cfg.video_pt, s->cfg.video_pt, s->cfg.video_pt, s->cfg.video_pt, s->cfg.video_pt,
        (unsigned)s->video_ssrc, (unsigned)s->video_ssrc, cands);
    if (n < 0 || n >= cap) {
        return -2;
    }
    if (out_len) {
        *out_len = n;
    }
    return 0;
}

int rtc_session_add_remote_candidate(rtc_session_t *s, const char *cand)
{
    if (s == NULL || cand == NULL) {
        return -1;
    }
    /* 格式: candidate:<foundation> <comp> <proto> <prio> <ip> <port> typ <type> */
    const char *p = strstr(cand, "candidate:");
    if (p == NULL) {
        p = cand;
    } else {
        p += 10;
    }
    char foundation[16] = {0};
    unsigned comp = 0, prio = 0, port = 0;
    char proto[8] = {0}, ip[64] = {0}, typ[16] = {0};
    if (sscanf(p, "%15s %u %7s %u %63s %u typ %15s",
               foundation, &comp, proto, &prio, ip, &port, typ) != 7) {
        return -2;
    }
    if (strcasecmp(proto, "udp") != 0) {
        return -3;   /* 仅支持 UDP */
    }
    /* ⚠️ 顺序很关键: IPv4 校验必须排在 relay 分支之前。
     * 浏览器会同时发布 IPv4 与 IPv6 的 relay 候选 (实测 1×v4 + 3×v6)。
     * 原代码先写 remote_relay_ip / remote_relay_ip_be 再校验 IPv4:
     * IPv6 候选会把 ip_be 清成 0 后返回 -5, 但 remote_relay_ip/port 已经被污染。
     * 只要 IPv6 relay 候选最后到达, to_is_remote_relay() 就永远为假 ->
     * 所有出向包都直发公网地址 (设备在内网, 必然不可达) ->
     * 实测: iceTx=10 / iceRx=0 / 浏览器 candidate-pair resp=0, 双向全断,
     * 只能空等浏览器 30s ICE 超时重发 join 才恢复 (中继首次建连 40s 的真凶)。 */
    {
        struct in_addr tmp;
        if (inet_aton(ip, &tmp) == 0) {
            return -5;   /* 仅 IPv4: 直接丢弃, 且绝不能污染 remote_relay_* */
        }
    }
    if (strcmp(typ, "relay") == 0) {
        /* relay 候选 (TURN 服务器分配): 直接用 UDP 向其 relay 地址发送即可,
         * 服务器要求本端已 CreatePermission (由 send_raw_to 自动完成)。 */
        ESP_LOGI(TAG, "remote candidate %s:%u is RELAY", ip, port);
        rtc_copy_str(s->remote_relay_ip, sizeof(s->remote_relay_ip), ip);
        s->remote_relay_port = (uint16_t)port;
        {
            struct in_addr ra;
            s->remote_relay_ip_be = (inet_aton(ip, &ra) != 0) ? ra.s_addr : 0;
        }
    }
    rtc_cand_type_t t = RTC_CAND_HOST;
    if (strcmp(typ, "srflx") == 0) {
        t = RTC_CAND_SRFLX;
    } else if (strcmp(typ, "relay") == 0) {
        t = RTC_CAND_RELAY;
    }
    int n = rtc_ice_checklist_add_remote(&s->ice, ip, (uint16_t)port, t, prio);
    ESP_LOGI(TAG, "remote candidate %s:%u typ=%s -> pairs=%d", ip, port, typ, s->ice.n_pairs);
    return n;
}

int rtc_session_apply_answer(rtc_session_t *s, const char *sdp)
{
    if (s == NULL || sdp == NULL) {
        return -1;
    }
    rtc_sdp_answer_t a;
    memset(&a, 0, sizeof(a));
    if (rtc_sdp_parse_answer(sdp, &a) != 0) {
        ESP_LOGE(TAG, "parse answer failed");
        return -2;
    }
    snprintf(s->remote_ufrag, sizeof(s->remote_ufrag), "%s", a.ice_ufrag);
    snprintf(s->remote_pwd, sizeof(s->remote_pwd), "%s", a.ice_pwd);
    snprintf(s->remote_fp, sizeof(s->remote_fp), "%s", a.fingerprint);
    snprintf(s->remote_setup, sizeof(s->remote_setup), "%s", a.setup);
    rtc_ice_checklist_set_remote(&s->ice, s->remote_ufrag, s->remote_pwd);

    /* 提取候选 */
    const char *p = sdp;
    int added = 0;
    while ((p = strstr(p, "a=candidate:")) != NULL) {
        char line[256];
        const char *e = strstr(p, "\r\n");
        int n = e ? (int)(e - (p + 2)) : (int)strlen(p + 2);
        if (n > 0 && n < (int)sizeof(line)) {
            memcpy(line, p + 2, (size_t)n);
            line[n] = 0;
            if (rtc_session_add_remote_candidate(s, line) > 0) {
                added++;
            }
        }
        p += 11;
    }
    ESP_LOGI(TAG, "answer applied (ufrag=%s setup=%s cands=%d fp=%.16s...)",
             s->remote_ufrag, s->remote_setup, added, s->remote_fp);
    return 0;
}

/* ============================ 发送 ============================ */

/* ---- RTP 重传缓存 (NACK) ----
 * ⚠️ 原来收到 RTCP NACK 只做 nack_rx++ 计数、不重传。1080p 动态画面帧大、
 * 分片多 (IDR ~100KB = 84 包), 丢 1 个分片就整帧不可解 -> 参考链断 -> 后续帧
 * 连续被浏览器丢弃。实测症状: 设备侧 cycle 稳定 39.9ms (满 25fps)、qdrp=0,
 * 但浏览器 fps 抣刐16、lost 持续累积 —— 即设发得好, 浏览器却接不上。
 * 做法: 缓存加密后的包, 收到 NACK 时原样重发 (seq 不变, 无需重新加密)。
 * 128 槽 ≈ 最近 11 帧左右的包, 足够覆盖一个 RTT 内的丢失。 */
/* ⚠️ 384 -> 1536: 缓存历史深度 = SLOTS / 包速。
 * 384 槽实测严重不足: 视频 2621440bps / 371B ≈ 890 包/s (再加音频 ~50),
 * 384 槽只有 0.43 秒 —— 而浏览器 jitter buffer 发 NACK 的延迟常在 0.3~1s,
 * 实测 rtxOk=96 / rtxMiss=191 (命中率仅 33%), 补不回的包让参考帧链断裂,
 * 浏览器只能干等下一个自然 GOP (I_PERIOD=100 ≈ 4s), 表现为「每 9s 卡 2~3s、
 * fps 序列 25,25,3,0,0,42」。1536 槽 → 1.73 秒历史。
 * 代价 1536 x (1600+28) ≈ 2.48MB PSRAM (总量 32MB, CAP_BUF 占 12.4MB, 充足)。 */
#define RTC_RETX_SLOTS  640
/* ⚠️ 192 -> 384: 缓存历史深度 = SLOTS / 包速。视频 250 包/s + 音频 50 包/s ≈ 300 包/s,
 * 192 槽只有 0.64s; 中继模式 RTT 78ms、浏览器 NACK 可能经 TURN 再绕一圈,
 * 实测 rtxOk=715 / rtxMiss=990 (命中率仅 42%)。384 槽 → 1.28s 历史,
 * 代价 384 x (1600+28) ≈ 625KB PSRAM (实测 free 14.2MB, 充足)。 */
#define RTC_RETX_PKTMAX 1600
/* ⚠️ 必须大于「RTP_MTU + SRTP 尾(10) + auth tag(10)」。
 * 曾把 RTP_MTU 提到 1360 但漏改这里 (仍是 1300): 加密后 1380 > 1300
 * -> retx_store() 直接 return -> 缓存永远为空 -> NACK 全部 rtxMiss
 * -> 丢包补不回来 -> 整帧报废 -> 浏览器 PLI 高达 4.75 次/秒且 fps 跌到个位数。
 * 192 槽 x (1600+28) ≈ 312KB PSRAM, 可接受。 */

typedef struct {
    uint16_t seq;
    uint16_t len;
    uint32_t ssrc;                  /* 必须按 SSRC 区分: 视频 266 包/s 与音频 50 包/s
                                     * 的 seq 是不同域, 只比 seq 会把音频 NACK 误当视频。 */
    volatile uint8_t valid;     /* 0=当前槽无效(正在覆盖) */
    int64_t  retx_ms;           /* 最近一次重传本槽的时刻 (0 = 从未重传), 用于去重 */
    uint8_t  data[RTC_RETX_PKTMAX];
} rtc_retx_slot_t;

static rtc_retx_slot_t *s_retx = NULL;   /* PSRAM, 首次发送时懒分配 */
static int s_retx_head = 0;
/* ⚠️ 必须加锁: 视频发送(webrtc_app 主循环)与音频发送(cam_audio 任务)跑在
 * 不同任务里, 两者并发调用 retx_store()。无锁时两个任务可能读到同一个
 * s_retx_head, 各自 memcpy 进同一个槽 -> 后写的把先写的整包覆盖。
 * 表面症状: 仅当写指针停在某槽的瞬间才会丢, 但实测命中率仅 18~33%,
 * 且 miss 时「seq-1 在、seq 不在、seq+1 也在」—— 顺序覆盖的环形缓冲
 * 不可能出现这种空洞, 只能是并发覆盖。 */
static SemaphoreHandle_t s_retx_mtx = NULL;
/* 重传令牌桶: 每秒最多补 RETX_MAX_PER_SEC 个包, 防止重传与主码流抢带宽。
 * 中继 1M 通道下如果把 100+ 包/s 的重传全发出去, 直接把通路打崩。
 * ⚠️ 但这是「中继专用」的保守值: P2P 直连实测主码流 2.66Mbps、WiFi 余量充足,
 * 50 包/s(≈680kbps) 反而让突发丢包补不上 -> 参考帧链断裂 -> 浏览器只能
 * 持续发 PLI(实测每 2.5s 一次、每次 31KB IDR，白耗 13% 带宽)。
 * 故按 rtc_session_is_relay() 分档: 中继 50, 直连 150。 */
#define RETX_MAX_PER_SEC      50
#define RETX_MAX_PER_SEC_P2P  400
/* 同一 seq 的重传去重窗口 (ms)。Chrome 会在一个 RTT 内重复点名同一个包,
 * 实测正常态 cum 只涨 3/s 而重传 43/s —— 多出来的都是「已经在飞」的重复补齐。 */
#define RTC_RETX_DUP_MS       30
static int64_t s_retx_win_ms = 0;
static int     s_retx_win_cnt = 0;
uint32_t g_retx_ok = 0;                  /* 成功重传包数 */
uint32_t g_retx_miss = 0;                /* 未命中(超出缓存窗口) */
uint32_t g_retx_stored = 0;              /* 已存入缓存的视频包数 */
uint32_t g_retx_last = 0;                /* 最后存入的 seq */
/* miss 归因: limited = 被令牌桶挡掉; nofind = 缓存里确实找不到。
 * backmax = 找不到时"落后最后入队 seq 多少个包"的累计最大值 —— 只有它远小于
 * RTC_RETX_SLOTS 才能证明缓存深度不是瓶颈。 */
uint32_t g_retx_limited = 0;
uint32_t g_retx_nofind = 0;
uint32_t g_retx_backmax = 0;
/* NACK 诊断: 请求的 seq 比最后发出的还新 (future) 或已滑出缓存 (old)。
 * future>0 直接说明我们发出去的 seq 有断档 (浏览器在要一个从未存在的包);
 * old 为主则说明缓存太浅 / 浏览器 NACK 太晚。 */
uint32_t g_retx_future = 0;
uint32_t g_retx_old = 0;
/* 去重命中数: 同一 seq 在一个 RTT 内被反复 NACK, 只补发第一次。 */
uint32_t g_retx_dup = 0;
uint32_t g_retx_req = 0;                 /* 最后一次 NACK 请求的 seq */
uint32_t g_retx_ssrc = 0;                /* 最后一次 NACK 的 media SSRC */

static void retx_reset(void)
{
    if (s_retx_mtx == NULL) {
        s_retx_mtx = xSemaphoreCreateMutex();
    }
    if (s_retx_mtx != NULL) {
        xSemaphoreTake(s_retx_mtx, portMAX_DELAY);
    }
    if (s_retx) {
        for (int i = 0; i < RTC_RETX_SLOTS; i++) {
            s_retx[i].valid = 0;
        }
    }
    s_retx_head = 0;
    g_retx_ok = 0;
    g_retx_miss = 0;
    g_retx_dup = 0;
    if (s_retx_mtx != NULL) {
        xSemaphoreGive(s_retx_mtx);
    }
}

static void retx_store(const rtc_session_t *s, const uint8_t *pkt, int len)
{
    (void)s;
    if (len < 12 || len > RTC_RETX_PKTMAX) {
        return;
    }
    if (s_retx_mtx == NULL) {
        return;
    }
    xSemaphoreTake(s_retx_mtx, portMAX_DELAY);
    if (s_retx == NULL) {
        s_retx = heap_caps_malloc(sizeof(rtc_retx_slot_t) * RTC_RETX_SLOTS,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_retx == NULL) {
            ESP_LOGW(TAG, "retx cache alloc failed (%u KB) -> every NACK will miss",
                     (unsigned)(sizeof(rtc_retx_slot_t) * RTC_RETX_SLOTS / 1024));
            xSemaphoreGive(s_retx_mtx);
            return;
        }
        for (int i = 0; i < RTC_RETX_SLOTS; i++) {
            s_retx[i].valid = 0;
        }
        ESP_LOGI(TAG, "retx cache: %d slots x %u B = %u KB PSRAM (history ~%.2fs @890pkt/s)",
                 RTC_RETX_SLOTS, (unsigned)sizeof(rtc_retx_slot_t),
                 (unsigned)(sizeof(rtc_retx_slot_t) * RTC_RETX_SLOTS / 1024),
                 (double)RTC_RETX_SLOTS / 890.0);
    }
    int i = s_retx_head;
    s_retx[i].valid = 0;              /* 先失效: 避免读到半写状态的包 */
    memcpy(s_retx[i].data, pkt, (size_t)len);
    s_retx[i].len = (uint16_t)len;
    s_retx[i].seq = (uint16_t)(((uint16_t)pkt[2] << 8) | pkt[3]);
    s_retx[i].ssrc = ((uint32_t)pkt[8] << 24) | ((uint32_t)pkt[9] << 16) |
                     ((uint32_t)pkt[10] << 8) | (uint32_t)pkt[11];
    s_retx[i].retx_ms = 0;
    s_retx[i].valid = 1;
    g_retx_last = s_retx[i].seq;
    g_retx_stored++;
    s_retx_head = (i + 1) % RTC_RETX_SLOTS;
    xSemaphoreGive(s_retx_mtx);
}

static void retx_send(rtc_session_t *s, uint32_t ssrc, uint16_t seq)
{
    if (s_retx == NULL || s_retx_mtx == NULL) {
        return;
    }
    /* ⚠️ 重传限速（令牌桶）: 缓存加深后命中率从 42% 升到 74%, 但重传量也跟着放大到
     * 118 包/s ≈ 1.28Mbps —— 中继通道只有 1M, 重传直接把带宽撑爆 ⇒
     * 丢包 7.7/s、解码率跌到 85.7%、PLI 11.9 次/s 的恶性循环。
     * 限到 50 包/s(≈680kbps) 后, 重传只做“有效修补”而不与主码流抢带宽。
     * ⚠️ 但 150 对 P2P 还是偏紧: NACK 是突发来的 (一次 RTCP 可点 16 个 seq, 抖动尖峰
     * 里一秒能来十几条), 撞上限的请求被直接丢掉 -> 浏览器收不到 -> 反手发 PLI ->
     * 我们出一个 40KB IDR (在 2M 链路上占 176ms 空口) -> 抖动更大 -> NACK 更多。
     * P2P 直连 REMB 实测 3.3~4.3M、主码流只用 2M, 提到 400 有充分余量;
     * 真正的限流由"缓存命中"和"链路本身"兜住, 不需要令牌桶这么保守。 */
    int64_t now = now_ms();
    if (now - s_retx_win_ms >= 1000) {
        s_retx_win_ms = now;
        s_retx_win_cnt = 0;
    }
    int limit = rtc_session_is_relay(s) ? RETX_MAX_PER_SEC : RETX_MAX_PER_SEC_P2P;
    if (s_retx_win_cnt >= limit) {
        g_retx_miss++;
        g_retx_limited++;   /* 与"缓存里没有"分开计数: 两者的修法完全不同 */
        return;
    }
    /* ⚠️ 从 head 反向扫描: 环形缓冲里越靠近 head-1 的槽越新, 同一 seq 若被存过
     * 多次(重传后再发送), 反序保证命中最新副本。槽数提到 1536 后正序扫描平均要走
     * 一半(768 次比较), 反序通常前几十个就命中。
     * ⚠️⚠️ sendto 必须在**释放锁之后**做: send_raw_to 有 MSG_DONTWAIT + 最多 4ms
     *   忙等重试, 持锁发送会把媒体任务的 retx_store 一起堵住 (一次 NACK 最多 16 包
     *   = 最长 64ms), 媒体帧因此在帧中途卡顿 -> VID 30s 的 gapmax 涨到 80~90ms。
     *   这里先把命中的包拷到本地再放锁发送, 拷贝 1.4KB 的代价远小于持锁等待。 */
    uint8_t pkt_copy[RTC_PKT_MAX];
    int copy_len = -1;
    xSemaphoreTake(s_retx_mtx, portMAX_DELAY);
    int head = s_retx_head;
    for (int i = 0; i < RTC_RETX_SLOTS; i++) {
        int idx = head - 1 - i;
        if (idx < 0) {
            idx += RTC_RETX_SLOTS;
        }
        if (s_retx[idx].valid && s_retx[idx].seq == seq && s_retx[idx].ssrc == ssrc) {
            /* ⚠️ 去重: 同一个 seq 在 RTC_RETX_DUP_MS 内只补发一次。
             * Chrome 的 NACK 是按「抖动缓冲里还缺这个包」发的, 一个包在路上的
             * 一个 RTT 内会被反复点名。实测 P2P 正常态 cum 只涨 3/s 而 retx
             * 高达 43/s —— 多出来的 40/s 是「已经在飞」的重复补齐, 它们和主码流
             * 抢空口又制造新的抖动, 于是 NACK 更多, 形成自持的放大环。
             * 窗口取 30ms: 短于一个局域网 RTT, 又足以吃掉同一次 NACK 里的
             * 重复 seq 和紧邻的第二条 NACK。 */
            if (s_retx[idx].retx_ms != 0 && (now - s_retx[idx].retx_ms) < RTC_RETX_DUP_MS) {
                s_retx_win_cnt++;
                g_retx_dup++;
                xSemaphoreGive(s_retx_mtx);
                return;
            }
            s_retx[idx].retx_ms = now;
            s_retx_win_cnt++;
            copy_len = s_retx[idx].len;
            if (copy_len > (int)sizeof(pkt_copy)) {
                copy_len = (int)sizeof(pkt_copy);
            }
            memcpy(pkt_copy, s_retx[idx].data, (size_t)copy_len);
            break;
        }
    }
    xSemaphoreGive(s_retx_mtx);
    if (copy_len > 0) {
        send_to_peer(s, pkt_copy, copy_len);
        g_retx_ok++;
        return;
    }
    g_retx_miss++;
    g_retx_nofind++;
    /* "落后多少个包": 缓存深度够不够只有这个数能回答 (槽数 / 包速 = 时间深度)。
     * 只要这个值长期远小于 RTC_RETX_SLOTS, 就说明 miss 不是缓存太浅, 而是这些 seq
     * 从来没被存过 (或 ssrc 对不上)。 */
    uint16_t back = (uint16_t)((uint16_t)g_retx_last - seq);
    if (back > g_retx_backmax) {
        g_retx_backmax = back;
    }
    if ((int16_t)(seq - (uint16_t)g_retx_last) > 0) {
        g_retx_future++;   /* 要的包比最后发出的还新: 我们的 seq 有断档 */
    } else {
        g_retx_old++;      /* 已滑出重传窗口: 浏览器 NACK 太晚 */
    }
}

static int send_rtp_raw(rtc_session_t *s, const uint8_t *rtp, int len)
{
    rtc_srtp_t *srtp = rtc_dtls_srtp(s->dtls);
    if (srtp == NULL) {
        g_rtp_pkt_err++;
        return -1;
    }
    int enclen = 0;
    int64_t t0 = esp_timer_get_time();
    if (rtc_srtp_protect(srtp, rtp, len, s->enc, sizeof(s->enc), &enclen) != 0) {
        g_rtp_pkt_err++;
        return -2;
    }
    int64_t t1 = esp_timer_get_time();
    if (len >= 12 && enclen >= 12 && (uint32_t)(t1 / 500000) != s->tx_dbg_slot) {
        /* ⚠️ 这段只给调试面板看, 每包都 snprintf (26 个 %02X 转换) 纯属浪费:
         * 实测 44us/包 x 200 包/s ≈ 0.9% 单核。改成每 500ms 采样一次。 */
        s->tx_dbg_slot = (uint32_t)(t1 / 500000);
        snprintf(s->st.tx_dbg, sizeof(s->st.tx_dbg),
                 "len%d/%d P=%02X%02X%02X%02X %02X%02X %02X%02X%02X%02X C=%02X%02X%02X%02X %02X%02X %02X%02X%02X%02X",
                 len, enclen,
                 rtp[0], rtp[1], rtp[2], rtp[3], rtp[8], rtp[9],
                 rtp[10], rtp[11], rtp[12], rtp[13],
                 s->enc[0], s->enc[1], s->enc[2], s->enc[3], s->enc[8], s->enc[9],
                 s->enc[10], s->enc[11], s->enc[12], s->enc[13]);
    }
    int64_t t2 = esp_timer_get_time();
    retx_store(s, s->enc, enclen);   /* 先入缓存再发: 浏览器可能收到后立即 NACK */
    int64_t t3 = esp_timer_get_time();
    send_to_peer(s, s->enc, enclen);
    int64_t t4 = esp_timer_get_time();

    /* 发送路径分阶段剖析 (30s 一行): 实测 1080p25/2M 下每包 ≈857us,
     * 其中 ~604us 是 SRTP (esp_libsrtp 用的是 Cisco 内部纯软件 AES-ICM +
     * HMAC-SHA1, 没用 P4 的硬件 AES/SHA), 这就是 pc_send 16~17% 单核的来源。 */
    g_prof_n++;
    g_prof_srtp += (uint32_t)(t1 - t0);
    g_prof_dbg  += (uint32_t)(t2 - t1);
    g_prof_retx += (uint32_t)(t3 - t2);
    g_prof_snd  += (uint32_t)(t4 - t3);
    if (g_prof_t0 == 0) {
        g_prof_t0 = t4;
    } else if (t4 - g_prof_t0 >= 30000000) {
        uint32_t n = g_prof_n ? g_prof_n : 1;
        ESP_LOGI(TAG, "TX 30s: %u pkt (%.0f/s) per-pkt us: srtp=%u dbg=%u retx=%u sendto=%u",
                 g_prof_n, g_prof_n * 1000.0f / ((t4 - g_prof_t0) / 1000.0f),
                 (unsigned)(g_prof_srtp / n), (unsigned)(g_prof_dbg / n),
                 (unsigned)(g_prof_retx / n), (unsigned)(g_prof_snd / n));
        g_prof_n = 0; g_prof_srtp = 0; g_prof_dbg = 0; g_prof_retx = 0; g_prof_snd = 0;
        g_prof_t0 = t4;
    }
    g_rtp_pkts_sent++;
    s->st.bytes_sent += (uint32_t)enclen;
    return 0;
}

/* ---- Annex-B 拆分 + 流式 RTP 打包 ---- */

#define NAL_MAX 16
#define RTP_HDR_LEN 12
#define FU_A_TYPE 28

/* 帧内发送平滑「截止时刻式」pacing。
 * 目标间隔 900us(P2P)/1200us(中继)，每帧按分片数自适应(见 send_video)。
 * 用 esp_timer 记录「下一包应该发出去的时刻」，每包发完推进一个 s_pace_us：
 *   - 剩余等待 >1.2ms 才 vTaskDelay 让出 CPU，最后 600us 忙等补足精度；
 *   - 睡超时由后续包自动追回（以计划时刻为基准推进，抖动不累积）。
 * ⚠️ 历史坑: 早期按「每睡 1 tick 就记 1000us」的累加器实现，实际 vTaskDelay(1)
 *    常睡 1.5~3ms，导致每包间隔被放大 1.5~3 倍；21KB 的大帧(16 包)实测要 57ms
 *    才发完（预算 40ms）-> 帧队列永远追不上 -> 中继升码率必丢帧。
 * ⚠️ 历史: CONFIG_FREERTOS_HZ=100 时 tick=10ms，只能全忙等。 */
static int s_pace_us = RTC_RTP_PACING_US;   /* 当前每包间隔 (按帧大小自适应, 见 send_video) */
static int64_t s_pace_due_us;               /* 下一包的目标发送时刻 (esp_timer) */
/* ⚠️⚠️ 重传必须用**独立的** pacing 状态: s_pace_due_us/s_pace_us 是文件级静态变量,
 * 媒体帧在 media_send_task 里发 (rtc_link_send_video), NACK 重传在 session_task 里发
 * (handle_rtcp)。两者共用一份截止时刻时, session_task 每重传一个包就把 s_pace_due_us
 * 往前推一个间隔, 媒体任务正在发的这一帧就被迫等这些"借来的"时隙 —— 实测 24KB 的
 * 普通帧本该 16ms 发完, 实际 49ms, 于是 VID 30s 的 gapmax 又涨到 86ms。
 * 现在两份状态各自推进, 重传只按自己的节奏发, 不再拖住媒体帧。 */
static int s_retx_pace_us = RTC_RTP_PACING_US;
static int64_t s_retx_due_us;

static inline void rtc_pace_wait(int *pace_us, int64_t *due_us)
{
    int64_t now = esp_timer_get_time();
    int64_t wait = *due_us - now;
    /* ⚠️⚠️ 这里必须按 tick 粒度分两条路, 否则 pacing 形同虚设:
     *   本项目 CONFIG_FREERTOS_HZ=100 -> 1 tick = 10ms。原实现统一用
     *   vTaskDelay((wait-600)/1000), 对 1.8ms 的等待算出 1 个 tick = 睡 10ms;
     *   接着后面的包因为「已过期」立刻连发 —— 实际波形是「每 10ms 一个 5 包突发」,
     *   直接砸进 C5 的 16 个 static TX buffer, 被 MAC 静默丢弃 (esp_hosted 不上报
     *   ENOBUFS, 上层看到的只有浏览器侧的丢包/NACK)。实测 1 分钟丢 25~222 包。
     * HZ>=1000 时 tick=1ms, 仍用 vTaskDelay 睡大头 + 忙等补尾, 省 CPU;
     * HZ=100 时只能全程忙等 —— 代价是每帧 ~9ms 忙等 (25fps 占 22% 单核,
     * 实测 pc_send 仅 3~4%、IDLE0 97%, 余量充足)。 */
#if CONFIG_FREERTOS_HZ >= 1000
    /* 只有真的还差 >1 tick 才睡。注意: 实测 900us 的 hop 几乎总是被「上一包的
     * 实际发送耗时」吃掉 (每包 send 本身就要 ~0.8ms), 所以这条分支很少进 ——
     * pc_send 的 16% 单核主要来自 SRTP+sendto 本身, 不是这里的忙等。 */
    if (wait > 1200) {
        vTaskDelay((TickType_t)((wait - 600) / 1000));
        now = esp_timer_get_time();
        wait = *due_us - now;
    }
#endif
    if (wait > 0) {
        esp_rom_delay_us((uint32_t)wait);
    }
    /* 以「上一包的计划时刻」为基准推进(而非 now): 睡超时会被后续包自动追回,
     * 帧内平均间隔严格等于 pace_us, 抖动不累积。 */
    *due_us += *pace_us;
    /* 落后太多(比如被更高优先级任务抢占)时重新对齐, 避免一次性突发补发 */
    now = esp_timer_get_time();
    if (*due_us < now - (int64_t)(*pace_us) * 4) {
        *due_us = now;
    }
}

static inline void rtc_rtp_pacing_wait(int relay)
{
    (void)relay;
    rtc_pace_wait(&s_pace_us, &s_pace_due_us);
}

static inline void rtc_retx_pacing_wait(void)
{
    rtc_pace_wait(&s_retx_pace_us, &s_retx_due_us);
}

static int is_start_code(const uint8_t *p, int remain, int *sc_len)
{
    if (remain >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1) {
        *sc_len = 4;
        return 1;
    }
    if (remain >= 3 && p[0] == 0 && p[1] == 0 && p[2] == 1) {
        *sc_len = 3;
        return 1;
    }
    return 0;
}

static void fill_rtp_hdr(uint8_t *p, const rtc_rtp_hdr_t *h, int marker)
{
    p[0] = 0x80;
    p[1] = (uint8_t)((marker ? 0x80 : 0) | (h->pt & 0x7F));
    p[2] = (uint8_t)(h->seq >> 8);
    p[3] = (uint8_t)(h->seq);
    p[4] = (uint8_t)(h->timestamp >> 24);
    p[5] = (uint8_t)(h->timestamp >> 16);
    p[6] = (uint8_t)(h->timestamp >> 8);
    p[7] = (uint8_t)(h->timestamp);
    p[8] = (uint8_t)(h->ssrc >> 24);
    p[9] = (uint8_t)(h->ssrc >> 16);
    p[10] = (uint8_t)(h->ssrc >> 8);
    p[11] = (uint8_t)(h->ssrc);
}

/* 单个 NAL: 小于 MTU 单包, 否则 FU-A 分片; marker 只在整帧最后一片置位 */
static int send_one_nal(rtc_session_t *s, const uint8_t *nal, int len, bool last)
{
    uint8_t pkt[1500];
    const int payload_max = rtp_mtu_for(s) - RTP_HDR_LEN;
    if (len <= 0 || len > 512 * 1024) {
        return -1;
    }
    if (len <= payload_max) {
        if (RTP_HDR_LEN + len > (int)sizeof(pkt)) {
            return -1;
        }
        fill_rtp_hdr(pkt, &s->vhdr, last ? 1 : 0);
        memcpy(pkt + RTP_HDR_LEN, nal, (size_t)len);
        s->vhdr.seq++;
        if (send_rtp_raw(s, pkt, RTP_HDR_LEN + len) != 0) {
            return -1;
        }
        rtc_rtp_pacing_wait(rtc_session_is_relay(s));
        return 1;
    }

    const int frag_max = payload_max - 2;
    const uint8_t nri = (uint8_t)(nal[0] & 0x60);
    const uint8_t ntype = (uint8_t)(nal[0] & 0x1F);
    int remain = len - 1;
    const uint8_t *src = nal + 1;
    int sent = 0;
    bool first = true;
    while (remain > 0) {
        int chunk = remain > frag_max ? frag_max : remain;
        bool end = (chunk == remain);
        fill_rtp_hdr(pkt, &s->vhdr, (end && last) ? 1 : 0);
        pkt[RTP_HDR_LEN] = (uint8_t)(nri | FU_A_TYPE);
        pkt[RTP_HDR_LEN + 1] = (uint8_t)((first ? 0x80 : 0x00) | (end ? 0x40 : 0x00) | ntype);
        memcpy(pkt + RTP_HDR_LEN + 2, src, (size_t)chunk);
        s->vhdr.seq++;
        if (send_rtp_raw(s, pkt, RTP_HDR_LEN + 2 + chunk) != 0) {
            return sent > 0 ? sent : -1;
        }
        rtc_rtp_pacing_wait(rtc_session_is_relay(s));
        src += chunk;
        remain -= chunk;
        first = false;
        sent++;
    }
    return sent;
}

/* 把一帧 (可能是 Annex-B 多 NAL) 拆分为 NAL 序列逐个发送, 返回发送包数 */
static int send_annexb_streaming(rtc_session_t *s, const uint8_t *data, int len)
{
    int starts[NAL_MAX];
    int lens[NAL_MAX];
    int n = 0;
    int i = 0;
    int sc = 0;

    while (i < len) {
        if (is_start_code(data + i, len - i, &sc)) {
            i += sc;
            break;
        }
        i++;
    }
    if (i >= len) {
        /* 无起始码: 裸 NAL */
        return send_one_nal(s, data, len, true);
    }

    while (i < len && n < NAL_MAX) {
        int start = i;
        int j = i;
        int sc2 = 0;
        while (j < len && !is_start_code(data + j, len - j, &sc2)) {
            j++;
        }
        int nlen = j - start;
        if (nlen > 0) {
            starts[n] = start;
            lens[n] = nlen;
            n++;
        }
        if (j >= len) {
            break;
        }
        i = j + sc2;
    }
    if (n == 0) {
        return -1;
    }
    int sent = 0;
    for (int k = 0; k < n; k++) {
        int r = send_one_nal(s, data + starts[k], lens[k], k == n - 1);
        if (r < 0) {
            s->st.drop++;
            return sent > 0 ? sent : -1;
        }
        sent += r;
    }
    return sent;
}

int rtc_session_send_video(rtc_session_t *s, const uint8_t *nal, int len, uint64_t pts_ms)
{
    if (s == NULL || nal == NULL || len <= 0) {
        return -1;
    }
    if (!rtc_dtls_connected(s->dtls)) {
        s->st.drop++;
        return -2;
    }
    /* ⚠️⚠️ RTP 时间戳必须来自**采集时间轴**, 不能用发送时刻的墙钟:
     *   原实现 (void)pts_ms 并用 now_ms()*90, 于是帧被 pacing/队列延后时时间戳
     *   跟着后移, 帧间隔在 11~40ms 之间乱跳。Chrome 的帧重组器按时间戳分组,
     *   实测只重组出 19fps (设备发 24.7fps)、freeze 18% —— 包没丢, 是时间轴乱了。
     *   现在优先用上层传下来的采集 PTS (固定 40ms 步进, 单位 90kHz/300, 需 ×300),
     *   pts_ms==0 时退回墙钟 (音频/兼容路径)。 */
    if (pts_ms != 0) {
        /* ⚠️ 必须强制单调: 上层 PTS 是"固定步进 + 偏差超 2 帧重对齐"生成的,
         * 重对齐会让时间戳往回跳 —— 非单调的 RTP 时间戳会被 Chrome 当作过期帧
         * 丢弃, 实测直接让解码率掉到 3.6%。这里只保证严格递增, 不改变节奏。 */
        uint32_t ts = (uint32_t)((pts_ms * 300u) & 0xFFFFFFFFu);
        if ((int32_t)(ts - s->last_vts) <= 0) {
            ts = s->last_vts + 1;
        }
        s->last_vts = ts;
        s->vhdr.timestamp = ts;
    } else {
        s->vhdr.timestamp = (uint32_t)(((uint64_t)(now_ms() - (int64_t)s->t0_ms) * 90) & 0xFFFFFFFFu);
    }
    /* 帧内 pacing。
     * ⚠️⚠️ 2026-11-28 A/B 实测结论: **大帧也必须快发, 不能按链路速率铺开**。
     *   试过"len>24KB 的帧按 3Mbps 整形"(IDR 45KB -> 34 包 × 3.5ms ≈ 120ms):
     *     sndmax 33ms→125ms, gapmax 66ms→158ms, cum 3→22, miss 0→91。
     *   原因: 即使铺到 120ms 也仍快于链路真实能承载的 ~180ms, 该丢的还是丢;
     *   而每 4.8s 一次 120ms 的强制停发把后续帧全推后, 反而制造了肉眼可见的
     *   "每 5 秒卡一下"。现在的做法是**尽快全部塞出去**, 丢的包靠 NACK 重传
     *   (重传有独立 pacing, 见 rtc_retx_pacing_wait) 在 1~2 个 RTT 内补齐 ——
     *   实测 miss=0、gapmax=66ms、cum 只涨 3。
     * ⚠️ 历史坑(保留): 逐包 1.8ms × 7 包 = 12.6ms 时帧尾包晚到会被 Chrome 的
     *   帧重组器判超时整帧丢弃 (包其实都到了), 所以 base 只能 900us(P2P)/2900us(中继)。 */
    {
        int base = rtc_session_is_relay(s) ? RTC_RTP_PACING_US : RTC_RTP_PACING_P2P_US;
        s_pace_us = base;
        /* 每帧重新对齐截止时刻: 上一帧的欠账不带入下一帧 */
        s_pace_due_us = esp_timer_get_time();
    }
    int np = send_annexb_streaming(s, nal, len);
    if (np <= 0) {
        s->st.drop++;
        return -3;
    }
    s->st.frames_sent++;
    return 0;
}

int rtc_session_send_audio(rtc_session_t *s, const uint8_t *opus, int len, uint64_t pts_ms)
{
    if (s == NULL || opus == NULL || len <= 0) {
        return -1;
    }
    if (!rtc_dtls_connected(s->dtls)) {
        return -2;
    }
    if (len + 12 > (int)sizeof(s->pkt)) {
        return -3;
    }
    s->ahdr.timestamp = (uint32_t)(((uint64_t)(now_ms() - (int64_t)s->t0_ms) * 48) & 0xFFFFFFFFu);
    (void)pts_ms;
    uint8_t *p = s->pkt;
    p[0] = 0x80;
    p[1] = s->ahdr.pt;
    p[2] = (uint8_t)(s->ahdr.seq >> 8);
    p[3] = (uint8_t)(s->ahdr.seq);
    p[4] = (uint8_t)(s->ahdr.timestamp >> 24);
    p[5] = (uint8_t)(s->ahdr.timestamp >> 16);
    p[6] = (uint8_t)(s->ahdr.timestamp >> 8);
    p[7] = (uint8_t)(s->ahdr.timestamp);
    p[8] = (uint8_t)(s->ahdr.ssrc >> 24);
    p[9] = (uint8_t)(s->ahdr.ssrc >> 16);
    p[10] = (uint8_t)(s->ahdr.ssrc >> 8);
    p[11] = (uint8_t)(s->ahdr.ssrc);
    memcpy(p + 12, opus, (size_t)len);
    s->ahdr.seq++;
    if (send_rtp_raw(s, p, len + 12) != 0) {
        return -4;
    }
    s->st.audio_sent++;
    return 0;
}

static int send_rtcp(rtc_session_t *s, const uint8_t *rtcp, int len)
{
    rtc_srtp_t *srtp = rtc_dtls_srtp(s->dtls);
    if (srtp == NULL) {
        return -1;
    }
    int enclen = 0;
    if (rtc_srtp_protect_rtcp(srtp, rtcp, len, s->enc, sizeof(s->enc), &enclen) != 0) {
        return -2;
    }
    send_to_peer(s, s->enc, enclen);
    s->st.rtcp_tx++;
    return 0;
}

int rtc_session_request_keyframe(rtc_session_t *s)
{
    if (s == NULL) {
        return -1;
    }
    uint8_t buf[32];
    int n = rtc_rtcp_build_pli(buf, sizeof(buf), s->audio_ssrc ^ 0xA5A5A5A5u,
                               s->video_ssrc);
    if (n <= 0) {
        return -2;
    }
    return send_rtcp(s, buf, n);
}

/* ============================ 接收 ============================ */

static void handle_rtcp(rtc_session_t *s, const uint8_t *buf, int len)
{
    rtc_srtp_t *srtp = rtc_dtls_srtp(s->dtls);
    if (srtp == NULL) {
        return;
    }
    uint8_t pt_buf[RTC_PKT_MAX];
    int ptlen = 0;
    if (rtc_srtp_unprotect_rtcp(srtp, buf, len, pt_buf, sizeof(pt_buf), &ptlen) != 0) {
        return;
    }
    s->st.rtcp_rx++;
    int off = 0;
    while (off + 4 <= ptlen) {
        uint8_t pt = 0, fmt = 0;
        int plen = 0;
        if (rtc_rtcp_parse(pt_buf + off, ptlen - off, &pt, &fmt, &plen) != 0 || plen <= 0) {
            break;
        }
        if (pt == 206) {
            /* RFC 4585 PSFB 子类型: fmt=1 PLI, fmt=4 FIR, fmt=15 REMB(带宽估计)。
             * ⚠️ 曾经把整个 206 都算成 PLI。Chrome 每秒发 ~6 个 REMB,
             * esp_webrtc 用「pli 计数变化」判据强制 IDR (esp_webrtc.c:310),
             * 于是 REMB 每来一个就产生一次关键帧请求, 被 KEYFRAME_REQ_MIN_MS(2500ms)
             * 限流后稳定成「每 2.5s 一个 31KB IDR」—— 中继 768kbps 下白耗 13% 带宽,
             * 还制造突发大帧 -> 队列堆积 -> 丢包。实测: 5s 内 29 个 206 中
             * fmt1=0 fmt4=0 fmt15=29, 真正的 PLI 一个都没有。
             * 同理 ABR 的 ABR_PRESSURE_PLI 阈值也被虚高的计数误触发过。 */
            if (fmt == 1 || fmt == 4) {
                s->st.pli_rx++;
            } else if (fmt == 15 && plen >= 20 &&
                       pt_buf[off + 12] == 'R' && pt_buf[off + 13] == 'E' &&
                       pt_buf[off + 14] == 'M' && pt_buf[off + 15] == 'B') {
                /* REMB (draft-alvestrand-rmcat-remb) 精确布局 (共 20 字节):
                 *   [16]      Num SSRC (8 bit)
                 *   [17]      BR Exp   (高 6 位) | Mantissa 高 2 位
                 *   [18]      Mantissa (8 bit)
                 *   [19]      Mantissa (8 bit)
                 *   => Mantissa 共 18 位 = [17]&0x03 << 16 | [18] << 8 | [19]
                 *   带宽 = mantissa << exp   (bps)
                 * ⚠️ 曾误读成 [17]&0x3F 为 exp、[18..20] 为 mantissa, 结果算出
                 * 438Mbps / 4.29Gbps 这种荒谬值 —— exp 取整个字节会把 mantissa
                 * 的高 2 位当成指数, 移位后直接溢出。
                 * 这是浏览器实测可收带宽的第一手信号, 比靠丢包/PLI 反推早得多。 */
                uint32_t exp6 = (uint32_t)(pt_buf[off + 17] >> 2) & 0x3Fu;
                uint32_t mant = ((uint32_t)(pt_buf[off + 17] & 0x03u) << 16) |
                                ((uint32_t)pt_buf[off + 18] << 8) |
                                 (uint32_t)pt_buf[off + 19];
                if (exp6 <= 31 && mant != 0) {
                    uint64_t bps = ((uint64_t)mant) << exp6;
                    s->st.remb_bps = bps > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)bps;
                }
            }
        } else if (pt == 201) {
            /* RFC 3550 Receiver Report: header(4) + sender_ssrc(4) + report blocks。
             * 每个 report block 24 字节:
             *   [0..3]   SSRC_n (被报告的源, 即我们的 video/audio SSRC)
             *   [4]      fraction lost (0~255, 即 丢包率×256)
             *   [5..7]   cumulative number of packets lost (24 bit, 有符号)
             *   [8..11]  extended highest sequence number received
             *   [12..15] interarrival jitter
             *   [16..19] LSR   [20..23] DLSR
             * ⚠️ 设备端唯一能看到的「空口真实丢包」就在这里 —— esp_hosted 把 C5 的
             * ENOBUFS 吞掉了, 本地队列也没丢, 之前 ABR 完全是瞎的。 */
            if (plen >= 8) {
                int blocks = fmt & 0x1F;              /* RC = 报告块数 */
                int avail = (plen - 8) / 24;
                if (blocks > avail) {
                    blocks = avail;
                }
                s->st.rr_count++;
                for (int bi = 0; bi < blocks; bi++) {
                    const uint8_t *b = pt_buf + off + 8 + bi * 24;
                    uint32_t ssrc = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
                                    ((uint32_t)b[2] << 8) | (uint32_t)b[3];
                    if (ssrc != s->video_ssrc) {
                        continue;   /* 只取视频流的报告, 音频丢包不该影响视频码率 */
                    }
                    s->st.rr_frac_lost = b[4];
                    /* RTCP cum_lost 是**有符号 24bit** (RFC 3550): NACK 重传补齐后浏览器
                     * 会把数改小。按无符号解析时 reduction 会让 cum_d 变成巨大的正数,
                     * ABR 会误判成"突然狂丢包"而砸码率, 所以必须符号扩展。 */
                    {
                        uint32_t raw = ((uint32_t)b[5] << 16) | ((uint32_t)b[6] << 8) | (uint32_t)b[7];
                        s->st.rr_cum_lost = (uint32_t)((int32_t)(raw << 8) >> 8);
                    }
                    s->st.rr_jitter_us = ((uint32_t)b[12] << 24) | ((uint32_t)b[13] << 16) |
                                         ((uint32_t)b[14] << 8) | (uint32_t)b[15];
                }
            }
        } else if (pt == 205) {
            /* RFC 4585 Generic NACK: header(4) + sender_ssrc(4) + media_ssrc(4) + FCI(4*N)
             * FCI = PID(16bit) + BLP(16bit), BLP 位图表示 PID+1 .. PID+16 是否也丢。 */
            if (fmt == 1 && plen >= 16) {
                uint32_t mssrc = ((uint32_t)pt_buf[off + 8] << 24) | ((uint32_t)pt_buf[off + 9] << 16) |
                                 ((uint32_t)pt_buf[off + 10] << 8) | (uint32_t)pt_buf[off + 11];
                /* ⚠️ 只统计视频 NACK 供 ABR 使用: 音频是独立 SSRC/独立丢包,
                 * 把它算进 nack_rx 会让 ABR 误判视频链路拥塞而白白降码率。 */
                if (mssrc == s->video_ssrc) {
                    s->st.nack_rx++;
                    /* 真正关心的是「被请求重传的包数」而不是 RTCP 包数: 一次 NACK 可以
                     * 带 16 个 FCI 项 x 17 个序号。丢包率/拥塞等级都用这个口径。 */
                    const uint8_t *f = pt_buf + off + 12;
                    int fll = plen - 12;
                    uint32_t seqs = 0;
                    for (int k = 0; k + 4 <= fll; k += 4) {
                        uint16_t blp = (uint16_t)(((uint16_t)f[k + 2] << 8) | f[k + 3]);
                        seqs += 1u + (uint32_t)__builtin_popcount((unsigned)blp);
                    }
                    s->st.nack_seq_rx += seqs;
                    g_nack_seq_rx += seqs;
                }
                const uint8_t *fci = pt_buf + off + 12;
                int fl = plen - 12;
                /* ⚠️ 单次上限 64 -> 16: 64 包 = 87KB, 在 1.75Mbps 中继链路上是
                 * 0.4s 的空口时间, 却在一个循环里瞬间灌进驱动队列 -> 队列溢出,
                 * 把本来只丢的几个包放大成整段丢包 (丢包 52 / nack 72 的实测就是
                 * 这个回路)。改小后靠 Chrome 的重复 NACK 补齐, 每包之间按当前
                 * 节奏 pacing, 让重传与主码流共享同一条链路。
                 * ⚠️ pacing 用**重传专用**状态 (见 rtc_retx_pacing_wait): 共用媒体的
                 * s_pace_due_us 会把媒体帧的发送截止时刻一路往后推。 */
                int budget = 16;
                s_retx_pace_us = rtc_session_is_relay(s) ? RTC_RTP_PACING_US : RTC_RTP_PACING_P2P_US;
                s_retx_due_us = esp_timer_get_time();
                for (int k = 0; k + 4 <= fl && budget > 0; k += 4) {
                    uint16_t pid = (uint16_t)(((uint16_t)fci[k] << 8) | fci[k + 1]);
                    uint16_t blp = (uint16_t)(((uint16_t)fci[k + 2] << 8) | fci[k + 3]);
                    g_retx_req = pid;
                    g_retx_ssrc = mssrc;
                    rtc_retx_pacing_wait();
                    retx_send(s, mssrc, pid);
                    budget--;
                    for (int b = 0; b < 16 && budget > 0; b++) {
                        if (blp & (1u << b)) {
                            rtc_retx_pacing_wait();
                            retx_send(s, mssrc, (uint16_t)(pid + 1 + b));
                            budget--;
                        }
                    }
                }
            }
        }
        off += plen;
    }
}

static void handle_rtp(rtc_session_t *s, const uint8_t *buf, int len)
{
    rtc_srtp_t *srtp = rtc_dtls_srtp(s->dtls);
    if (srtp == NULL) {
        return;
    }
    uint8_t pt_buf[RTC_PKT_MAX];
    int ptlen = 0;
    if (rtc_srtp_unprotect(srtp, buf, len, pt_buf, sizeof(pt_buf), &ptlen) != 0) {
        return;
    }
    if (ptlen < 12) {
        return;
    }
    int payload_type = pt_buf[1] & 0x7F;
    if (payload_type == s->cfg.audio_pt && s->cfg.on_audio != NULL) {
        const uint8_t *payload = pt_buf + 12;
        int plen = ptlen - 12;
        uint32_t ts = ((uint32_t)pt_buf[4] << 24) | ((uint32_t)pt_buf[5] << 16) |
                      ((uint32_t)pt_buf[6] << 8) | pt_buf[7];
        uint64_t pts = ((uint64_t)ts * 1000) / 48;
        s->cfg.on_audio(payload, plen, pts, s->cfg.ctx);
    }
}

static void handle_datagram(rtc_session_t *s, const uint8_t *buf, int len,
                            const struct sockaddr_in *from)
{
    /* ---- TURN 服务器报文: ChannelData / 控制响应 ---- */
    if (s->turn_on && from->sin_addr.s_addr == s->turn_srv.sin_addr.s_addr &&
        from->sin_port == s->turn_srv.sin_port) {
        if (rtc_turn_is_channel_data(buf, len)) {
            g_turn_rx[1]++;
            uint16_t ch = 0;
            int off = 0;
            if (rtc_turn_parse_channel_data(buf, len, &ch, &off) == 0 && off < len) {
                /* 内层数据源: 远端 relay 候选 → 已发送目标 → 回退 last_from */
                struct sockaddr_in peer;
                memset(&peer, 0, sizeof(peer));
                peer.sin_family = AF_INET;
                if (s->remote_relay_ip[0] != 0) {
                    peer.sin_addr.s_addr = inet_addr(s->remote_relay_ip);
                    peer.sin_port = htons(s->remote_relay_port);
                } else if (s->turn_peer_ip[0] != 0) {
                    peer.sin_addr.s_addr = inet_addr(s->turn_peer_ip);
                    peer.sin_port = htons(s->turn_peer_port);
                } else {
                    peer = s->last_from;
                }
                handle_datagram(s, buf + off, len - off, &peer);
            }
            return;
        }
        if (rtc_stun_is_stun(buf, len)) {
            g_turn_rx[0]++;
            rtc_turn_ctx_t tmp = s->turn;   /* 保留 server/user/pass */
            int mt = rtc_turn_parse(buf, len, &tmp);
            if (mt == RTC_TURN_MSG_ALLOCATE_OK) {
                s->turn = tmp;
                s->turn_state = TURN_STATE_ALLOCATED;
                s->turn_tries = 0;
                s->turn_437_retry = 0;
                s->turn_auth_retry = 0;
                s->turn_alloc_ok_ms = now_ms();
                ESP_LOGI(TAG, "TURN allocated: relay %s:%u lifetime=%u mapped %s:%u",
                         tmp.relay_ip, tmp.relay_port, (unsigned)tmp.lifetime,
                         tmp.mapped_ip, tmp.mapped_port);
                /* 关键: 把 relay 作为本地候选加入 checklist, 否则检查包源地址与候选不符 */
                if (tmp.relay_ip[0] != 0) {
                    ice_add_relay_local(s, tmp.relay_ip, tmp.relay_port);
                }
                if (s->cfg.on_local_candidate != NULL && tmp.relay_ip[0] != 0) {
                    char cand[160];
                    rtc_ice_build_candidate(cand, sizeof(cand), "2", tmp.relay_ip,
                                            tmp.relay_port, 1100, "relay");
                    s->cfg.on_local_candidate(cand, s->cfg.ctx);
                }
            } else if (mt == RTC_TURN_MSG_ALLOCATE_ERR) {
                s->turn = tmp;   /* 带回 realm / nonce / error_code */
                if (tmp.realm[0]) {
                    snprintf(s_turn_realm_cache, sizeof(s_turn_realm_cache), "%s", tmp.realm);
                }
                if (tmp.nonce[0]) {
                    snprintf(s_turn_nonce_cache, sizeof(s_turn_nonce_cache), "%s", tmp.nonce);
                }
                /* 401 Unauthorized : 首次无凭据 / 凭据被拒 -> 用带 long-term
                 *                    credential 的请求重试。
                 * 438 Stale Nonce  : nonce 过期 (RFC 5389 §10.2.2)。
                 * ⚠️ 必须和 401 一样重试! s_turn_realm_cache / s_turn_nonce_cache 是
                 *    跨会话保留的静态全局, 设备待机一整 night 后 nonce 早已失效 ——
                 *    服务器回 438, 旧代码只认 401 会直接落到 else 分支把 turn_state
                 *    置 IDLE, 于是「点中继一直连不上」(只有重启设备才能恢复, 因为
                 *    重启会清掉静态缓存)。上面已经把新 nonce 写回缓存, 所以这里
                 *    重试就能带上有效 nonce。 */
                if (tmp.error_code == 401 || tmp.error_code == 438) {
                    /* ⚠️ 必须限次: 凭据被拒时服务器会**永远**回 401。旧代码在这里无条件
                     * `turn_tries = 0` 后立即 turn_alloc_begin(), 于是变成 ~40 次/秒的
                     * Allocate 风暴 —— 实测 CPU1 busy 从 5% 掉到 30%+ (busy1=31%,
                     * pc_send=17%), 串口被 "TURN 401" 刷满, 还挤占 media 发送。
                     * 首个 401 (无鉴权挑战) 和 438 (nonce 过期) 需要重试, 其余情况
                     * 说明 realm/user/pass 不对, 再重试也没有意义。 */
                    if (s->turn_auth_retry >= TURN_AUTH_MAX_RETRY) {
                        ESP_LOGE(TAG, "TURN %d x%d, 放弃本会话 relay (user=%s) —— 检查 TURN 账号/密码",
                                 tmp.error_code, s->turn_auth_retry, s->turn.username);
                        s->turn_on = 0;
                        s->turn_state = TURN_STATE_IDLE;
                        s->turn_tries = TURN_MAX_TRIES;   /* 让 IDLE 兜底重试也停手 */
                    } else {
                        s->turn_auth_retry++;
                        ESP_LOGI(TAG, "TURN %d (%s), retry with fresh nonce (%d/%d)",
                                 tmp.error_code,
                                 tmp.error_code == 438 ? "stale nonce" : "unauthorized",
                                 s->turn_auth_retry, TURN_AUTH_MAX_RETRY);
                        s->turn_tries = 0;
                        /* 不在这里 vTaskDelay: handle_datagram 跑在会话任务里, 阻塞会
                         * 直接推迟 media pacing。重试次数上限已足够防风暴
                         * (最多 3 次、每次一个 RTT)。 */
                        turn_alloc_begin(s);
                    }
                } else if (tmp.error_code == 437) {
                    /* 437 Allocation Mismatch (RFC 5766 §6.2): 这个 5 元组上**已经有
                     * 分配**, 服务器拒绝再分配一条。根因不是 nonce —— 每轮都已经
                     * 「无鉴权首包 -> 401 -> 拿本会话新 nonce -> 鉴权 Allocate」,
                     * 照样 437。真正的原因是外部端口被复用: 上一个会话的分配还没
                     * 过期 (释放包丢了 / 释放尚未被服务器处理), 而家用 NAT 常把新
                     * 会话的本地端口映射成同一个外部端口, 服务器看到的就是同一条
                     * 5 元组。实测表现: 切一次模式后中继必挂, 要等十几秒才有一次
                     * 能分配成功。
                     * 正解: 先 Refresh(lifetime=0) 把这个残留分配删掉, 再重新
                     * Allocate。只丢 nonce 重试是死循环 (437 -> 401 -> 437)。 */
                    bool purged = false;
                    if (s->turn_437_retry == 0) {
                        uint8_t rb[512];
                        int rn = 0;
                        if (rtc_turn_refresh_request(&s->turn, 0, rb, sizeof(rb), &rn) == 0 &&
                            rn > 0) {
                            ESP_LOGW(TAG, "TURN 437: purge stale allocation (Refresh lifetime=0)");
                            turn_send_ctl(s, rb, rn);
                            turn_send_ctl(s, rb, rn);   /* UDP 可能丢, 连发两次 */
                            s->turn_437_retry++;
                            s->turn_tries = 0;
                            s->turn_last_ms = now_ms();
                            vTaskDelay(pdMS_TO_TICKS(150));   /* 等服务器删完再要新的 */
                            turn_alloc_begin(s);
                            purged = true;
                        }
                    }
                    if (!purged) {
                    ESP_LOGW(TAG, "TURN 437 (allocation mismatch), drop cached nonce & retry");
                    s->turn.realm[0] = 0;
                    s->turn.nonce[0] = 0;
                    s_turn_realm_cache[0] = 0;
                    s_turn_nonce_cache[0] = 0;
                    s->turn_tries = 0;
                    /* ⚠️ 必须限次: 服务器持续回 437 时旧实现会 437->401->437 立即重试,
                    * 形成死循环 (实测刷屏并占满 CPU), 且永远连不上中继。
                    * 3 次后退避放弃本会话的 TURN, 让 ICE 走其它候选/快速失败。 */
                    if (++s->turn_437_retry > 3) {
                       ESP_LOGE(TAG, "TURN 437 x%d, give up TURN for this session",
                                s->turn_437_retry);
                       s->turn_on = 0;
                       s->turn_state = TURN_STATE_IDLE;
                    } else {
                       vTaskDelay(pdMS_TO_TICKS(100));
                       turn_alloc_begin(s);
                    }
                    }
                } else {
                    ESP_LOGW(TAG, "TURN Allocate failed %d %s", tmp.error_code, tmp.error_reason);
                    /* 诊断: 把错误码/原因塞进 relay_ip 供 rp_rip 观察 */
                    snprintf(s->turn.relay_ip, sizeof(s->turn.relay_ip), "E%d:%.20s",
                             tmp.error_code, tmp.error_reason);
                    s->turn_state = TURN_STATE_IDLE;
                }
            } else if (mt == RTC_TURN_MSG_CHBIND_OK) {
                s->turn_chan = TURN_CHANNEL;
                ESP_LOGI(TAG, "TURN channel bound 0x%04X", TURN_CHANNEL);
            } else if (mt == RTC_TURN_MSG_PERMISSION_OK) {
                /* 整条会话只打一次 INFO（permission 已是既成事实），其余转 LOGD：
                 * 目标在两条 relay 候选间来回切时每次补授权都会回一帧 PERMISSION_OK，
                 * INFO 会刷屏。 */
                if (!s->turn_perm_info_done) {
                    s->turn_perm_info_done = true;
                    ESP_LOGI(TAG, "TURN permission ok (%s:%u)",
                             s->turn_peer_ip, (unsigned)s->turn_peer_port);
                } else {
                    ESP_LOGD(TAG, "TURN permission refreshed");
                }
            } else if (mt == RTC_TURN_MSG_DATA_IND) {
                g_turn_rx[2]++;
                /* Data Indication (默认回程): XOR-PEER-ADDRESS + DATA */
                const uint8_t *v = NULL;
                uint16_t vl = 0;
                uint8_t pip[4] = {0};
                uint16_t pport = 0;
                if (rtc_stun_find_attr(buf, len, 0x0012, &v, &vl) == 0 &&
                    rtc_stun_parse_xor_addr(v, vl, pip, &pport) == 0) {
                    struct sockaddr_in peer;
                    memset(&peer, 0, sizeof(peer));
                    peer.sin_family = AF_INET;
                    memcpy(&peer.sin_addr.s_addr, pip, 4);
                    peer.sin_port = htons(pport);
                    if (rtc_stun_find_attr(buf, len, 0x0013, &v, &vl) == 0 && vl > 0) {
                        handle_datagram(s, v, (int)vl, &peer);
                    }
                }
            } else {
                ESP_LOGD(TAG, "TURN msg 0x%04X ignored", (unsigned)mt);
                /* 尝试解析 ERROR-CODE (0x0009): 2B 保留 + class + number */
                const uint8_t *ev = NULL;
                uint16_t evl = 0;
                int ecode = 0;
                if (rtc_stun_find_attr(buf, len, 0x0009, &ev, &evl) == 0 && evl >= 4) {
                    ecode = (int)(ev[2] & 0x07) * 100 + (int)ev[3];
                }
                snprintf(s->turn.relay_ip, sizeof(s->turn.relay_ip), "M%04X:e%d",
                         (unsigned)(mt & 0xFFFF), ecode);
                /* 438 Stale Nonce: 用响应里的新 nonce 重试一次 */
                if (ecode == 438) {
                    const uint8_t *nv = NULL;
                    uint16_t nvl = 0;
                    if (rtc_stun_find_attr(buf, len, 0x0015, &nv, &nvl) == 0 && nvl > 0 &&
                        nvl < sizeof(s->turn.nonce)) {
                        memcpy(s->turn.nonce, nv, nvl);
                        s->turn.nonce[nvl] = 0;
                        snprintf(s_turn_nonce_cache, sizeof(s_turn_nonce_cache), "%s", s->turn.nonce);
                        ESP_LOGW(TAG, "TURN stale nonce, retrying with new nonce");
                        s->turn_perm_ms = 0;   /* 触发重新建 permission/channel */
                        s->turn_perm_n = 0;    /* 旧 nonce 下的授权记录作废 */
                        s->turn_perm_next = 0;
                    }
                }
            }
            return;
        }
        return;   /* 服务器来的其他报文忽略 */
    }    if (rtc_stun_is_stun(buf, len)) {
        char ip[32];
        snprintf(ip, sizeof(ip), "%u.%u.%u.%u",
                 (unsigned)(ntohl(from->sin_addr.s_addr) >> 24) & 0xFF,
                 (unsigned)(ntohl(from->sin_addr.s_addr) >> 16) & 0xFF,
                 (unsigned)(ntohl(from->sin_addr.s_addr) >> 8) & 0xFF,
                 (unsigned)(ntohl(from->sin_addr.s_addr)) & 0xFF);
        uint8_t resp[256];
        int rl = 0;
        rtc_ice_checklist_on_stun(&s->ice, buf, len, ip, ntohs(from->sin_port),
                                  now_ms(), resp, sizeof(resp), &rl);
        if (rl > 0) {
            send_raw_to(s, resp, rl, from);
        }
        return;
    }
    if (buf[0] >= 20 && buf[0] <= 63) {
        s->last_from = *from;
        s->has_last_from = true;
        if (!rtc_dtls_connected(s->dtls)) {
            ESP_LOGD(TAG, "DTLS rx %d B", len);
        }
        rtc_dtls_feed(s->dtls, buf, len);
        /* 握手期间收到的每一段都立刻把响应发出去, 不要等下一个 10ms tick ——
         * 每个往返都省下一次 tick 等待 (握手 4~6 个往返 ≈ 省 40~60ms)。 */
        if (!rtc_dtls_connected(s->dtls)) {
            drain_dtls_out(s);
        }
        return;
    }
    if (buf[0] >= 128 && buf[0] <= 191) {
        s->last_from = *from;
        s->has_last_from = true;
        if (buf[1] >= 192 && buf[1] <= 223) {
            handle_rtcp(s, buf, len);
        } else {
            handle_rtp(s, buf, len);
        }
        return;
    }
}

/* ============================ 任务 ============================ */

static int drain_dtls_out(rtc_session_t *s)
{
    uint8_t out[RTC_DTLS_DGRAM_MAX];
    int n = 0;
    int count = 0;
    bool hs = !rtc_dtls_connected(s->dtls);
    while (rtc_dtls_poll_out(s->dtls, out, sizeof(out), &n) == 1) {
        send_to_peer(s, out, n);
        if (hs) {
            ESP_LOGD(TAG, "DTLS tx %d B", n);
        }
        count++;
    }
    return count;
}

static void ice_tick(rtc_session_t *s)
{
    uint8_t buf[256];
    int n = 0;
    char ip[46];
    uint16_t port = 0;
    int r = rtc_ice_checklist_tick(&s->ice, now_ms(), buf, sizeof(buf), &n,
                                   ip, sizeof(ip), &port);
    if (r == 1 && n > 0) {
        struct sockaddr_in to;
        memset(&to, 0, sizeof(to));
        to.sin_family = AF_INET;
        to.sin_port = htons(port);
        to.sin_addr.s_addr = inet_addr(ip);
        send_raw_to(s, buf, n, &to);
    }
    if (rtc_ice_checklist_done(&s->ice)) {
        const rtc_ice_pair_t *p = rtc_ice_checklist_selected(&s->ice);
        if (p != NULL) {
            s->st.ice_pairs = (uint32_t)s->ice.n_pairs;
            s->st.rtt_ms = p->rtt_ms;
            s->st.link = (p->remote.type == RTC_CAND_RELAY) ? 3 :
                         (p->remote.type == RTC_CAND_SRFLX) ? 2 : 1;
        }
    }
}

static void send_rr(rtc_session_t *s)
{
    uint8_t buf[64];
    int n = rtc_rtcp_build_rr(buf, sizeof(buf), s->audio_ssrc ^ 0xA5A5A5A5u,
                              s->video_ssrc, 0, 0, 0, 0, 0, 0);
    if (n > 0) {
        send_rtcp(s, buf, n);
    }
}

static void session_task(void *arg)
{
    rtc_session_t *s = (rtc_session_t *)arg;
    uint8_t buf[1600];
    int64_t last_tick = 0;

    while (s->running) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(s->fd, buf, sizeof(buf), MSG_DONTWAIT,
                         (struct sockaddr *)&from, &fl);
        if (n > 0) {
            handle_datagram(s, buf, n, &from);
        }

        drain_dtls_out(s);

        int64_t t = now_ms();
        /* TURN: 首次进入时解析服务器地址并 Allocate (DNS 可能阻塞, 放任务里) */
        if (s->turn_on && !s->turn_inited) {
            s->turn_inited = 1;
            turn_resolve_cached(s);
            if (s->turn_srv.sin_addr.s_addr != 0) {
                char tip[32];
                ip4_str(ntohl(s->turn_srv.sin_addr.s_addr), tip, sizeof(tip));
                ESP_LOGI(TAG, "TURN server %s -> %s:%u", s->cfg.turn_server, tip, s->cfg.turn_port);
                turn_alloc_begin(s);
            } else {
                ESP_LOGE(TAG, "TURN resolve failed: %s", s->cfg.turn_server);
                s->turn_on = 0;
            }
        }
        /* TURN Allocate 重传 / 超时 */
        if (s->turn_on && s->turn_state != TURN_STATE_ALLOCATED &&
            s->turn_state != TURN_STATE_IDLE) {
            if (t - s->turn_last_ms >= TURN_RTO_MS) {
                if (s->turn_tries >= TURN_MAX_TRIES) {
                    ESP_LOGW(TAG, "TURN Allocate timeout (%d tries)", s->turn_tries);
                    s->turn_state = TURN_STATE_IDLE;
                } else {
                    turn_alloc_begin(s);
                }
            }
        }
        /* ⚠️ prealloc 超时后状态会停在 IDLE, 上面的分支不覆盖 IDLE ->
         * 这条会话就永远没有 relay 候选, 中继模式下浏览器连不上, 只能重发 join
         * (用户感受 = "点了半天才中继上")。这里兜底重试。 */
        if (s->turn_on && s->turn_state == TURN_STATE_IDLE &&
            s->turn_tries < TURN_MAX_TRIES && (t - s->turn_last_ms) >= TURN_RTO_MS) {
            turn_alloc_begin(s);
        }
        /* TURN: 已分配但 channel 未建好 -> 定期重建 permission + ChannelBind。
         * 第一包时可能因 nonce 刚轮换而失败, 服务器对无 permission 的 Send Indication 是
         * 静默丢弃的, 不重试就永远发不出去。 */
        if (s->turn_state == TURN_STATE_ALLOCATED && s->turn_perm_ms != 0 &&
            s->turn_peer_ip[0] != 0 && (t - s->turn_perm_ms) >= 60000) {
            /* ⚠️ 60000 而非 5000: RFC 5766 的 permission 有效期是 300s,
             * 原来为了「通道未绑定时可能被 nonce 轮换搞失效」而每 5s 重建一次,
             * 实测串口日志里 CreatePermission 每 5 秒出现一次、贯穿整个会话。
             * 60s 刷新既远小于 300s 有效期, 又把控制报文量降到 1/12。 */
            char pip[46];
            snprintf(pip, sizeof(pip), "%s", s->turn_peer_ip);
            uint16_t pport = s->turn_peer_port;
            s->turn_perm_ms = 0;
            s->turn_perm_n = 0;      /* 清缓存 -> 强制真的重发一次(否则命中缓存直接 return) */
            s->turn_perm_next = 0;
            s->turn_perm_info_done = true;  /* 刷新不再打 INFO */
            turn_peer_prepare(s, pip, pport);
        }
        /* TURN 分配保活 (Refresh): 见 TURN_REFRESH_MS 注释 */
        if (s->turn_state == TURN_STATE_ALLOCATED && s->turn_alloc_ok_ms != 0 &&
            (t - s->turn_alloc_ok_ms) >= TURN_REFRESH_MS) {
            uint8_t rb[512];
            int rn = 0;
            if (rtc_turn_refresh_request(&s->turn, 600, rb, sizeof(rb), &rn) == 0 && rn > 0) {
                turn_send_ctl(s, rb, rn);
                s->turn_alloc_ok_ms = t;
                ESP_LOGI(TAG, "TURN refresh tx (lifetime=600)");
            } else {
                ESP_LOGW(TAG, "TURN refresh build failed");
            }
        }
        if (!s->ice_started && s->ice.n_pairs > 0) {
            /* ⚠️ relay 会话必须等 TURN 分配完成后再启动 checklist: 否则 checklist
             * 会以「只有 host pair」的快照启动, 之后补出来的 relay pair 永远不会被
             * 检查 -> 没有 pair OK -> 浏览器 ICE 停在 checking (实测复现)。
             * 分配失败/超时也不能卡死, 1 秒后照常启动。 */
            bool wait_turn = s->turn_on && s->turn_state != TURN_STATE_ALLOCATED &&
                             (t - s->t0_ms) < 2500;
            if (!wait_turn) {
                rtc_ice_checklist_start(&s->ice);
                s->ice_started = true;
            }
        }
        if (s->ice_started && !rtc_ice_checklist_done(&s->ice) &&
            t - s->last_ice_ms >= ICE_TICK_MS) {
            ice_tick(s);
            s->last_ice_ms = t;
        }
        /* ⚠️ DTLS 状态机推进周期 100ms -> 10ms。
         * 接收侧是即时的 (handle_datagram -> rtc_dtls_feed), 但**发送与状态机推进**
         * 只在这个 tick 里跑 —— 原来 100ms 一次, 意味着每次收到对端 DTLS 消息后
         * 平均要等 50ms 才把下一段握手数据发出去。DTLS 完整握手要 3~5 个往返,
         * 于是凭空多出 150~250ms。实测 CX timeline: answer 应用后到 connected
         * 还要 358~511ms, 而中继 RTT 才 100ms —— 多出来的就是这段等待。
         * 主循环本来就是 vTaskDelay(10ms), 直接把周期对齐即可, 无额外开销
         * (rtc_dtls_tick 无待办时立即返回)。 */
        if (t - last_tick >= 10) {
            rtc_dtls_tick(s->dtls);
            drain_dtls_out(s);
            last_tick = t;
            if (rtc_dtls_connected(s->dtls)) {
                set_state(s, RTC_SESSION_CONNECTED);
            } else if (rtc_dtls_state(s->dtls) == RTC_DTLS_STATE_FAILED) {
                set_state(s, RTC_SESSION_FAILED);
            }
        }
        if (rtc_dtls_connected(s->dtls) && t - s->last_rr_ms >= RR_INTERVAL_MS) {
            send_rr(s);
            s->last_rr_ms = t;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    s->task = NULL;
    vTaskDelete(NULL);
}

/* TURN 服务器地址解析缓存 (进程级静态)。
 * ⚠️ 原来 rtc_session_turn_prealloc() 与 session_task() 各自调 gethostbyname，
 * 而 rtc_link_on_join() 每次都会 destroy_session()+重建 -> 每次建连都重新解析
 * turn.makeiot.cn，且 prealloc 这一路是在 MQTT 信令线程里**同步阻塞**。
 * 公网 DNS 稍有抖动单次就要 1~3s，直接把建连拖到几十秒。
 * 解析结果只取决于域名、与会话无关，做全局缓存即可。 */
static struct in_addr s_turn_addr_cache;
static char           s_turn_name_cache[64];

static void turn_resolve_cached(rtc_session_t *s)
{
    if (s->cfg.turn_server == NULL || s->cfg.turn_server[0] == 0) {
        return;
    }
    /* ⚠️ 2026-11-10 实机定位到的致命 bug (移植引入/参考工程隐藏):
     * sin_family/sin_port 原来只在 rtc_session_start() 里赋值, 而
     * rtc_session_turn_prealloc() 在**收到 answer 之前**(rtc_link_on_join)就发
     * Allocate —— 此时 sin_family=0、sin_port=0, lwIP 的 ip_route() 直接失败,
     * sendto 返回 errno=5 (EIO = ERR_IF), 于是:
     *   `TURN sendto gave up (errno=5 x50)` -> prealloc 永远失败
     *   -> offer 里没有 relay 候选 -> 白等 1600ms 后由会话任务补发
     *   -> relay 首帧被拖长 1.2s+。
     * 服务器是 IP 直连时 sin_addr 在下面就有, 所以这个问题只在"offer 前 prealloc"
     * 这条路径上暴露。参考工程用的是域名, sin_addr 解析后走的同一份结构, 同样会
     * 中招, 只是他们的 TURN 在局域网、又有额外重传兜底, 没被注意到。
     * 同样的坑还有 long-term credential: `s->turn.username/password/server/port`
     * 原来也只在 rtc_session_start() 里填 -> prealloc 的
     * 带鉴权 Allocate 少了 USERNAME (实测 124B vs 正常 140B) -> 服务器回 401
     * -> 死循环重试到预算用完。 */
    s->turn_srv.sin_family = AF_INET;
    s->turn_srv.sin_port = htons(s->cfg.turn_port);
    snprintf(s->turn.server, sizeof(s->turn.server), "%s", s->cfg.turn_server);
    s->turn.port = s->cfg.turn_port;
    snprintf(s->turn.username, sizeof(s->turn.username), "%s",
             s->cfg.turn_user ? s->cfg.turn_user : "");
    snprintf(s->turn.password, sizeof(s->turn.password), "%s",
             s->cfg.turn_pass ? s->cfg.turn_pass : "");
    if (s->turn_srv.sin_addr.s_addr != 0) {
        return;
    }
    struct in_addr ia;
    if (inet_aton(s->cfg.turn_server, &ia) != 0) {
        s->turn_srv.sin_addr = ia;
        return;
    }
    if (s_turn_name_cache[0] != 0 && s_turn_addr_cache.s_addr != 0 &&
        strcmp(s_turn_name_cache, s->cfg.turn_server) == 0) {
        s->turn_srv.sin_addr = s_turn_addr_cache;
        ESP_LOGD(TAG, "TURN resolve cache hit: %s", s->cfg.turn_server);
        return;
    }
    struct hostent *he = gethostbyname(s->cfg.turn_server);
    if (he != NULL && he->h_addr_list[0] != NULL) {
        memcpy(&s->turn_srv.sin_addr, he->h_addr_list[0], 4);
        s_turn_addr_cache = s->turn_srv.sin_addr;
        snprintf(s_turn_name_cache, sizeof(s_turn_name_cache), "%s", s->cfg.turn_server);
    }
}

int rtc_session_turn_prealloc(rtc_session_t *s, int timeout_ms)
{
    if (s == NULL || !s->turn_on) {
        return 0;
    }
    if (s->turn_state == TURN_STATE_ALLOCATED) {
        return 0;
    }
    turn_resolve_cached(s);
    if (s->turn_srv.sin_addr.s_addr == 0) {
        ESP_LOGE(TAG, "TURN resolve failed: %s", s->cfg.turn_server);
        s->turn_on = 0;
        return -1;
    }
    s->turn_inited = 1;
    char tip[32];
    ip4_str(ntohl(s->turn_srv.sin_addr.s_addr), tip, sizeof(tip));
    ESP_LOGI(TAG, "TURN prealloc: server %s:%u", tip, s->cfg.turn_port);
    turn_alloc_begin(s);
    int64_t t0 = now_ms();
    uint8_t buf[600];
    /* ⚠️ 本函数在 **MQTT 信令线程**里同步跑: 它一阻塞, 紧随其后的 answer/candidate
     * 全部被推迟 -> 浏览器侧就是"转好久才连上"。
     * 正常情况 (局域网 TURN) 25~100ms 一次就成功;
     * 公网 TURN 需要 401 + 鉴权两次往返 ≈ 400ms, 所以预算 1200ms,
     * 重传 600/1000ms 各一次 (留足 2 个 RTT)。真故障也不会把信令线程锁死。
     * ⚠️ 跨会话 realm/nonce 缓存**保留** (不在此清): 缓存有效时首个 Allocate 就
     * 带鉴权, 1 个 RTT 完成; nonce 过期时服务器回 401/438, 处理函数会换新重试。 */
    const int kRetxMs[] = {600, 1000};
    int retx_idx = 0;
    int retx_count = 0;
    const int budget_ms = (timeout_ms > 0 && timeout_ms < 1200) ? timeout_ms : 1200;
    while ((now_ms() - t0) < budget_ms) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(s->fd, buf, sizeof(buf), MSG_DONTWAIT,
                         (struct sockaddr *)&from, &fl);
        if (n > 0) {
            handle_datagram(s, buf, n, &from);
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (s->turn_state == TURN_STATE_ALLOCATED || s->turn_state == TURN_STATE_IDLE) {
            break;
        }
        if (retx_idx < 2 && (now_ms() - t0) >= kRetxMs[retx_idx]) {
            retx_idx++;
            retx_count++;
            if (retx_count == 1) {
                /* ⚠️ 首次重传改成「无鉴权 Allocate」: 上一会话缓存的 realm/nonce
                 * 失效后, 服务器对带旧 nonce 的请求**直接不回包**(实测 try=1/2/3
                 * 用 same nonce 全部无响应, 802ms 白等), 只有无鉴权请求才会拿到
                 * 401 + 新 nonce, 下一轮才能成功。
                 * ⚠️ 必须连**全局缓存**一起清: turn_alloc_begin() 在本地 realm 为空时
                 * 会从 s_turn_realm_cache/s_turn_nonce_cache 重新装载, 只清本地等于没清
                 * (实测重传仍是 auth=1 124B)。 */
                s->turn.realm[0] = 0;
                s->turn.nonce[0] = 0;
                s_turn_realm_cache[0] = 0;
                s_turn_nonce_cache[0] = 0;
            }
            turn_alloc_begin(s);   /* Allocate 重传 (STUN 事务 ID 不变, 服务器会去重) */
        }
    }
    ESP_LOGI(TAG, "TURN prealloc done: state=%d relay=%s:%u (%dms, retx=%d)",
             s->turn_state, s->turn.relay_ip, s->turn.relay_port,
             (int)(now_ms() - t0), retx_count);
    return (s->turn_state == TURN_STATE_ALLOCATED) ? 0 : -1;
}

int rtc_session_start(rtc_session_t *s)
{
    if (s == NULL || s->running) {
        return -1;
    }
    if (s->remote_ufrag[0] == 0) {
        ESP_LOGE(TAG, "start before answer applied");
        return -2;
    }
    /* TURN: 配置上就启用 (DNS 解析/Allocate 放到 session_task 里做, 不能阻塞信令线程) */
    if (s->cfg.turn_server != NULL && s->cfg.turn_server[0] != 0) {
        s->turn_on = 1;
        if (s->turn_state != TURN_STATE_ALLOCATED) {
            s->turn_state = TURN_STATE_IDLE;
        }
        s->turn_srv.sin_family = AF_INET;
        s->turn_srv.sin_port = htons(s->cfg.turn_port);
        snprintf(s->turn.server, sizeof(s->turn.server), "%s", s->cfg.turn_server);
        s->turn.port = s->cfg.turn_port;
        snprintf(s->turn.username, sizeof(s->turn.username), "%s",
                 s->cfg.turn_user ? s->cfg.turn_user : "");
        snprintf(s->turn.password, sizeof(s->turn.password), "%s",
                 s->cfg.turn_pass ? s->cfg.turn_pass : "");
        ESP_LOGI(TAG, "TURN enabled: %s:%u user=%s", s->cfg.turn_server,
                 s->cfg.turn_port, s->turn.username);
    }
    /* trickle: 候选可能晚到, 先启动任务, 有候选后再开始 ICE。
     * ⚠️ 但 TURN 已使能而分配未完成时**不能**在这里启动 checklist:
     * 否则 checklist 只包含 host pair, 之后补出来的 relay pair 永远不被检查
     * （实测: App 把候选内嵌进 answer, 设备一收到 answer 就有 n_pairs>0,
     *   于是抢先启动 -> 中继模式永久卡在 checking / 浏览器黑屏)。
     * 交给 session_task 的 wait_turn 守卫启动（TURN 分配完成或 2.5s 超时）。 */
    bool wait_turn_start = s->turn_on && s->turn_state != TURN_STATE_ALLOCATED;
    if (s->ice.n_pairs > 0 && !wait_turn_start) {
        rtc_ice_checklist_start(&s->ice);
        s->ice_started = true;
    }
    set_state(s, RTC_SESSION_CONNECTING);
    s->running = true;
    /* 2026-11-28 绑核: rtc_session 承担 RTP 发送 / RTCP / NACK 重传 / SRTP, 与
     * h264_feed(prio21)、pc_send 一起放在 **CPU1 (视频核)**, 与 CPU0 上的信令/
     * MQTT/BLE/串口日志隔离。之前不绑核 (tskNO_AFFINITY) 会被调度器随机分配,
     * MQTT 重连或 UART 日志突发时可能打断收包/重传节奏。 */
    BaseType_t ok = xTaskCreatePinnedToCore(session_task, "rtc_session", SESSION_TASK_STACK,
                                            s, SESSION_TASK_PRIO, &s->task, 1);
    if (ok != pdPASS) {
        s->running = false;
        return -4;
    }
    return 0;
}

void rtc_session_stop(rtc_session_t *s)
{
    if (s == NULL || !s->running) {
        return;
    }
    s->running = false;
    /* 等任务自己退出 */
    for (int i = 0; i < 50 && s->task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    set_state(s, RTC_SESSION_CLOSED);
}

rtc_session_state_t rtc_session_state(rtc_session_t *s)
{
    return s ? s->state : RTC_SESSION_CLOSED;
}

bool rtc_session_connected(rtc_session_t *s)
{
    return s != NULL && s->state == RTC_SESSION_CONNECTED;
}

void rtc_session_get_stats(rtc_session_t *s, rtc_session_stats_t *out)
{
    if (s == NULL || out == NULL) {
        return;
    }
    *out = s->st;
    out->state = (int)s->state;
    out->dtls_state = (int)rtc_dtls_state(s->dtls);
    rtc_dtls_get_stats(s->dtls, &out->dtls_ok, &out->dtls_fail, &out->dtls_rx, &out->dtls_tx);
    snprintf(out->dtls_err, sizeof(out->dtls_err), "%s", rtc_dtls_last_error(s->dtls));
    out->srtp_profile = rtc_dtls_srtp_profile(s->dtls);
    out->tx_dbg[sizeof(out->tx_dbg) - 1] = 0;
    out->srtp_profile = rtc_dtls_srtp_profile(s->dtls);
    out->turn_state = s->turn_state;
    out->turn_tries = s->turn_tries;
    out->turn_chan = s->turn_chan;
    snprintf(out->turn_relay_ip, sizeof(out->turn_relay_ip), "%s", s->turn.relay_ip);
    out->turn_relay_port = s->turn.relay_port;
    out->ice_sent = s->ice.checks_sent;
    out->ice_recv = s->ice.checks_recv;
    out->ice_fail = s->ice.checks_failed;
    out->ice_selected = s->ice.selected;
    out->ice_pairs = (uint32_t)s->ice.n_pairs;
    const rtc_ice_pair_t *p = rtc_ice_checklist_selected(&s->ice);
    if (p != NULL) {
        snprintf(out->remote_ip, sizeof(out->remote_ip), "%s", p->remote.ip);
        out->remote_port = p->remote.port;
        out->rtt_ms = p->rtt_ms;
        out->link = (p->remote.type == RTC_CAND_RELAY) ? 3 :
                    (p->remote.type == RTC_CAND_SRFLX) ? 2 : 1;
    } else if (s->has_last_from) {
        uint32_t a = ntohl(s->last_from.sin_addr.s_addr);
        snprintf(out->remote_ip, sizeof(out->remote_ip), "%u.%u.%u.%u",
                 (unsigned)(a >> 24) & 0xFF, (unsigned)(a >> 16) & 0xFF,
                 (unsigned)(a >> 8) & 0xFF, (unsigned)a & 0xFF);
        out->remote_port = ntohs(s->last_from.sin_port);
    }
}

int rtc_session_selftest(void)
{
    /* 会话层当前无纯离线可验证逻辑, 由上层实机验证 */
    return 0;
}
