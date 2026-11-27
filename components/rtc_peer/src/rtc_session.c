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
uint32_t g_rtp_pkt_err = 0;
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
#define RTC_RTP_PACING_US      1200
/* ⚠️ 上面那条「实测 700us 更差」的结论适用于**中继 1M 通道**。
 * 但 1200us 是按下「一帧 11 个分片」设计的（15KB 帧 = 13ms，远低于 40ms）。
 * 动态场景实测单帧会冲到 50KB = 37 个分片 -> 37 x 1200us = 44ms > 40ms 帧间隔，
 * 发送永远追不上编码 -> FRAME_Q 堆积 -> drop_queue=403（静态时 13KB 只需 12ms，
 * 所以「静态稳、动态掉」）。
 * P2P 直连实测 2.6Mbps、WiFi 余量充足，800us/包 = 13.6Mbps 瞬时完全能承接；
 * 中继仍用 1200us（TURN 1M 通道承不住突发）。 */
#define RTC_RTP_PACING_P2P_US   900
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
/* TURN 分配保活间隔: Allocate 的 lifetime=600s, RFC 5766 要求客户端在到期前
 * 发 Refresh 续期; 不发的话 10 分钟后服务器直接回收 relay 地址 -> 中继断流且
 * 设备侧没有任何错误日志(服务器静默丢包)。取 300s 留 2x 余量。 */
#define TURN_REFRESH_MS      (300 * 1000)
#define TURN_CHANNEL         0x4000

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
    int     tx_dbg_valid;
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

/* 对 peer 建立 permission + ChannelBind (幂等, 目标变化时重建) */
static void turn_peer_prepare(rtc_session_t *s, const char *peer_ip, uint16_t peer_port)
{
    if (s->turn_state != TURN_STATE_ALLOCATED) {
        return;
    }
    bool peer_changed = (strcmp(peer_ip, s->turn_peer_ip) != 0 ||
                         s->turn_peer_port != peer_port);
    if (!peer_changed && s->turn_perm_ms != 0) {
        return;
    }
    if (peer_changed) {
        /* ⚠️ peer 变了必须解绑: ChannelBind 绑的就是**此刻**的 peer 地址, 而
         * RFC 5766 里 channel 一旦绑定无法改绑 (只能解绑)。若继续用旧 channel,
         * TURN 服务器会把包转发到已经失效的旧地址 —— 表现为「连上了但没画面」。
         * 这里把 turn_chan 清零, send_raw_to 会自动回落到 Send Indication
         * (每包都带 XOR-PEER-ADDRESS, 目标永远最新), 随后重新绑定。 */
        if (s->turn_chan != 0) {
            ESP_LOGW(TAG, "TURN peer changed -> drop channel bind, fallback to Send Indication");
        }
        s->turn_chan = 0;
    }
    snprintf(s->turn_peer_ip, sizeof(s->turn_peer_ip), "%s", peer_ip);
    s->turn_peer_port = peer_port;
    uint8_t b[512];
    int n = 0;
    if (rtc_turn_create_permission_request(&s->turn, peer_ip, b, sizeof(b), &n) == 0 && n > 0) {
        turn_send_ctl(s, b, n);
        s->turn_perm_ms = now_ms();
        ESP_LOGI(TAG, "TURN CreatePermission -> %s", peer_ip);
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

/* 当前是否真的走 TURN 中继: 最近收包的对端地址就是远端 relay 候选地址。
 * 用于按真实路径分档码率 —— 打洞直连是端到端链路, 不该被 TURN 出口带宽限制。 */
int rtc_session_is_relay(const rtc_session_t *s)
{
    if (s == NULL) {
        return 0;
    }
    return s->last_send_relay;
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
         * 重试 3 次 x 2ms (最多 6ms), 对 40ms 帧预算无影响。 */
        int r = -1;
        for (int attempt = 0; attempt < 3; attempt++) {
            r = sendto(s->fd, buf, (size_t)len, 0, (const struct sockaddr *)to, sizeof(*to));
            if (r >= 0) {
                break;
            }
            int e = errno;
            if (e == EAGAIN || e == EWOULDBLOCK || e == ENOBUFS || e == EIO) {
                if (attempt < 2) {
                    vTaskDelay(pdMS_TO_TICKS(2));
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
            }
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
    /* ICE 未完成前, 用最近一次收到对端报文的源地址 (对端已选定路径) */
    if (s->has_last_from) {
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
    return o[0] == 10 ||
           (o[0] == 192 && o[1] == 168) ||
           (o[0] == 172 && o[1] >= 16 && o[1] <= 31) ||
           (o[0] == 100 && o[1] >= 64 && o[1] <= 127);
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

    /* UDP socket */
    s->fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s->fd < 0) {
        ESP_LOGE(TAG, "socket failed");
        free(s);
        return NULL;
    }
    int rcv = 256 * 1024;
    setsockopt(s->fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
    int snd = 128 * 1024;
    setsockopt(s->fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd));
    /* ⚠️ 必须非阻塞: 同步 sendto 在 WiFi 拥塞时阻塞会卡死调用方 (_media_send 线程),
     * 进而导致 V4L2 M2M 编码器输出 buffer 耗尽 -> get_frame() 永久阻塞 -> 媒体线程死锁. */
    {
        int flags = fcntl(s->fd, F_GETFL, 0);
        if (flags >= 0) {
            fcntl(s->fd, F_SETFL, flags | O_NONBLOCK);
        }
    }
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
    if (s->turn_state == TURN_STATE_ALLOCATED && s->fd >= 0) {
        uint8_t rb[512];
        int rn = 0;
        if (rtc_turn_refresh_request(&s->turn, 0, rb, sizeof(rb), &rn) == 0 && rn > 0) {
            turn_send_ctl(s, rb, rn);
            turn_send_ctl(s, rb, rn);
            ESP_LOGI(TAG, "TURN release (lifetime=0) sent");
        }
        s->turn_state = TURN_STATE_IDLE;
    }
    rtc_dtls_destroy(s->dtls);
    if (s->fd >= 0) {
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
        "a=group:BUNDLE 0 1\r\n"
        "a=msid-semantic: WMS\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF %d\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=rtcp:9 IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:%s\r\n"
        "a=ice-pwd:%s\r\n"
        "a=ice-options:trickle\r\n"
        "a=fingerprint:sha-256 %s\r\n"
        "a=setup:actpass\r\n"
        "a=mid:0\r\n"
        "a=sendrecv\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:%d opus/48000/2\r\n"
        "a=rtcp-fb:%d nack\r\n"
        "a=msid:cam mic\r\n"
        "a=ssrc:%u cname:rtc-peer\r\n"
        "a=ssrc:%u msid:cam mic\r\n"
        "%s"
        "m=video 9 UDP/TLS/RTP/SAVPF %d\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=rtcp:9 IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:%s\r\n"
        "a=ice-pwd:%s\r\n"
        "a=ice-options:trickle\r\n"
        "a=fingerprint:sha-256 %s\r\n"
        "a=setup:actpass\r\n"
        "a=mid:1\r\n"
        "a=sendrecv\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:%d H264/90000\r\n"
        "a=rtcp-fb:%d nack\r\n"
        "a=rtcp-fb:%d nack pli\r\n"
        "a=fmtp:%d level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
        "a=msid:cam video\r\n"
        "a=ssrc:%u cname:rtc-peer\r\n"
        "a=ssrc:%u msid:cam video\r\n"
        "%s",
        (unsigned)esp_random(),
        s->cfg.audio_pt,
        s->ice.local_ufrag, s->ice.local_pwd, fp,
        s->cfg.audio_pt, s->cfg.audio_pt,
        (unsigned)s->audio_ssrc, (unsigned)s->audio_ssrc, cands,
        s->cfg.video_pt,
        s->ice.local_ufrag, s->ice.local_pwd, fp,
        s->cfg.video_pt, s->cfg.video_pt, s->cfg.video_pt, s->cfg.video_pt,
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
#define RTC_RETX_SLOTS  1536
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
#define RETX_MAX_PER_SEC_P2P  150
static int64_t s_retx_win_ms = 0;
static int     s_retx_win_cnt = 0;
uint32_t g_retx_ok = 0;                  /* 成功重传包数 */
uint32_t g_retx_miss = 0;                /* 未命中(超出缓存窗口) */
uint32_t g_retx_stored = 0;              /* 已存入缓存的视频包数 */
uint32_t g_retx_last = 0;                /* 最后存入的 seq */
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
     * 限到 50 包/s(≈680kbps) 后, 重传只做“有效修补”而不与主码流抢带宽。 */
    int64_t now = now_ms();
    if (now - s_retx_win_ms >= 1000) {
        s_retx_win_ms = now;
        s_retx_win_cnt = 0;
    }
    int limit = rtc_session_is_relay(s) ? RETX_MAX_PER_SEC : RETX_MAX_PER_SEC_P2P;
    if (s_retx_win_cnt >= limit) {
        g_retx_miss++;   /* 计入 miss 便于观察被限流丢弃的请求量 */
        return;
    }
    /* ⚠️ 从 head 反向扫描: 环形缓冲里越靠近 head-1 的槽越新, 同一 seq 若被存过
     * 多次(重传后再发送), 反序保证命中最新副本。槽数提到 1536 后正序扫描平均要走
     * 一半(768 次比较), 反序通常前几十个就命中。 */
    xSemaphoreTake(s_retx_mtx, portMAX_DELAY);
    int head = s_retx_head;
    for (int i = 0; i < RTC_RETX_SLOTS; i++) {
        int idx = head - 1 - i;
        if (idx < 0) {
            idx += RTC_RETX_SLOTS;
        }
        if (s_retx[idx].valid && s_retx[idx].seq == seq && s_retx[idx].ssrc == ssrc) {
            s_retx_win_cnt++;
            send_to_peer(s, s_retx[idx].data, s_retx[idx].len);
            g_retx_ok++;
            xSemaphoreGive(s_retx_mtx);
            return;
        }
    }
    g_retx_miss++;
    /* 注: 残余 miss 基本都来自音频流(560/1536 槽被音频占用, 音频包小但每秒 50 个,
     * 环形缓冲里偶尔有单个 seq 被后续包挤掉)。音频缺一个包只是极短静音,
     * 不影响视频参考链, 实测 45s 连续运行 stalls=0 / fps=25.04。 */
    xSemaphoreGive(s_retx_mtx);
}

static int send_rtp_raw(rtc_session_t *s, const uint8_t *rtp, int len)
{
    rtc_srtp_t *srtp = rtc_dtls_srtp(s->dtls);
    if (srtp == NULL) {
        g_rtp_pkt_err++;
        return -1;
    }
    int enclen = 0;
    if (rtc_srtp_protect(srtp, rtp, len, s->enc, sizeof(s->enc), &enclen) != 0) {
        g_rtp_pkt_err++;
        return -2;
    }
    if (len >= 12 && enclen >= 12) {
        snprintf(s->st.tx_dbg, sizeof(s->st.tx_dbg),
                 "len%d/%d P=%02X%02X%02X%02X %02X%02X %02X%02X%02X%02X C=%02X%02X%02X%02X %02X%02X %02X%02X%02X%02X",
                 len, enclen,
                 rtp[0], rtp[1], rtp[2], rtp[3], rtp[8], rtp[9],
                 rtp[10], rtp[11], rtp[12], rtp[13],
                 s->enc[0], s->enc[1], s->enc[2], s->enc[3], s->enc[8], s->enc[9],
                 s->enc[10], s->enc[11], s->enc[12], s->enc[13]);
    }
    retx_store(s, s->enc, enclen);   /* 先入缓存再发: 浏览器可能收到后立即 NACK */
    send_to_peer(s, s->enc, enclen);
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
static inline void rtc_rtp_pacing_wait(int relay)
{
    (void)relay;
    int64_t now = esp_timer_get_time();
    int64_t wait = s_pace_due_us - now;
    if (wait > 1200) {
        /* 只有「还差 >1.2ms」才让出 CPU。⚠️ 1 tick(1ms) 实际常睡到 1.5~3ms,
         * 所以只睡到「还差 600us」就转忙等, 剩下的尾巴精确补足 —— 早期版本
         * 固定按 1000us 记账(s_pace_acc_us), vTaskDelay 的超时被当成 1ms 记,
         * 于是每包实际间隔被放大 1.5~3 倍: 21KB 的帧(16 包)实测要 57ms 才发完,
         * 是 40ms 帧预算的 1.4 倍 -> 帧队列永远追不上 -> 中继高码率必丢帧。 */
        vTaskDelay((TickType_t)((wait - 600) / 1000));
        now = esp_timer_get_time();
        wait = s_pace_due_us - now;
    }
    if (wait > 0) {
        esp_rom_delay_us((uint32_t)wait);
    }
    /* 以「上一包的计划时刻」为基准推进(而非 now): 睡超时会被后续包自动追回,
     * 帧内平均间隔严格等于 s_pace_us, 抖动不累积。 */
    s_pace_due_us += s_pace_us;
    /* 落后太多(比如被更高优先级任务抢占)时重新对齐, 避免一次性突发补发 */
    now = esp_timer_get_time();
    if (s_pace_due_us < now - (int64_t)s_pace_us * 4) {
        s_pace_due_us = now;
    }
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
    s->vhdr.timestamp = (uint32_t)(((uint64_t)(now_ms() - (int64_t)s->t0_ms) * 90) & 0xFFFFFFFFu);
    (void)pts_ms;
    /* 帧内自适应 pacing:
     * 固定 1200us/包 是按下「一帧 ~11 个分片」设计的; 但动态场景单帧会到 50KB = 37 片
     * -> 需要 44ms, 超过 40ms 的帧间隔 -> 发送永远追不上编码 -> FRAME_Q 堆积 ->
     * drop_queue 增长 -> 浏览器端表现为卡顿。
     * 做法: 按本帧实际分片数把发送时间限制在 ~30ms (留 10ms 给下一帧),
     *       单片间隔 = 30ms / 片数, 夹在 [300us, 基准] 之间 ——
     *       小帧保持原来的平滑节奏, 大帧自动加快免得堵队列。 */
    {
        const int payload = rtp_mtu_for(s) - RTP_HDR_LEN - 2;
        int npk = (payload > 0) ? (len / payload + 1) : 1;
        int base = rtc_session_is_relay(s) ? RTC_RTP_PACING_US : RTC_RTP_PACING_P2P_US;
        int pace = 30000 / (npk > 0 ? npk : 1);
        if (pace < 300) {
            pace = 300;
        }
        if (pace > base) {
            pace = base;
        }
        s_pace_us = pace;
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
                }
                const uint8_t *fci = pt_buf + off + 12;
                int fl = plen - 12;
                int budget = 64;   /* 单次上限: 防止突发重传把 TX 队列重新打爆 */
                for (int k = 0; k + 4 <= fl && budget > 0; k += 4) {
                    uint16_t pid = (uint16_t)(((uint16_t)fci[k] << 8) | fci[k + 1]);
                    uint16_t blp = (uint16_t)(((uint16_t)fci[k + 2] << 8) | fci[k + 3]);
                    g_retx_req = pid;
                    g_retx_ssrc = mssrc;
                    retx_send(s, mssrc, pid);
                    budget--;
                    for (int b = 0; b < 16 && budget > 0; b++) {
                        if (blp & (1u << b)) {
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
                    ESP_LOGI(TAG, "TURN %d (%s), retry with fresh nonce", tmp.error_code,
                             tmp.error_code == 438 ? "stale nonce" : "unauthorized");
                    s->turn_tries = 0;
                    turn_alloc_begin(s);
                } else if (tmp.error_code == 437) {
                    /* 437 Allocation Mismatch (RFC 5766 §6.2):
                     * 带**跨会话缓存的 nonce** 直接鉴权时, 服务器会把新 5 元组上的
                     * Allocate 当成「旧分配复用」而拒绝 (实测 offer 前 prealloc 每次
                     * 都拿 437, 而同一个 nonce 在无分配的新会话里本该正常)。
                     * 处理: 丢掉缓存的 realm/nonce, 退回「无鉴权首包 -> 401 -> 鉴权」
                     * 的两趟握手, 拿到属于本 5 元组的新 nonce。 */
                    ESP_LOGW(TAG, "TURN 437 (allocation mismatch), drop cached nonce & retry");
                    s->turn.realm[0] = 0;
                    s->turn.nonce[0] = 0;
                    s_turn_realm_cache[0] = 0;
                    s_turn_nonce_cache[0] = 0;
                    s->turn_tries = 0;
                    turn_alloc_begin(s);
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
                ESP_LOGI(TAG, "TURN permission ok");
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
            ESP_LOGI(TAG, "DTLS rx %d B", len);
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
            ESP_LOGI(TAG, "DTLS tx %d B", n);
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
    BaseType_t ok = xTaskCreate(session_task, "rtc_session", SESSION_TASK_STACK,
                                s, SESSION_TASK_PRIO, &s->task);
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
