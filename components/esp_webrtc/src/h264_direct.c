/**
 * @file h264_direct.c
 * @brief 直连 esp_h264 硬件编码器 (绕过 /dev/video11 V4L2 M2M 设备)
 *
 * 数据通路:
 *   /dev/video0 (CSI+ISP, V4L2_PIX_FMT_YUV420 == O_UYY_E_VYY 半打包布局)
 *     -> esp_h264_enc_process() (P4 硬件编码)
 *     -> 发送缓冲池 -> v4l2_m2m_get_frame()/put_frame()
 *
 * 来源 / 参考:
 *   p4cam (ESP_CAM_AllInOne) 的 components/av_webrtc/src/webrtc/h264_direct.c,
 *   该实现已在 ESP32-P4 rev3.2 + SC2336 1080p 上实测 (P2P 22~27fps / 丢包 0)。
 *   本次移植保留其"select 等帧 + 4 块采集缓冲 + 固定步进 PTS"等关键结论,
 *   但 PTS **单位必须改写**: 参考工程用 rtc_peer(真 90kHz), 本项目 esp_peer 会把
 *   RTP ts ×300 -> 步进应是 (1e6/fps)*3/10000 = 12@25fps (见 §6 注释与 docs.md §26);
 *   本项目编码目标帧率运行时可调 (自动阶梯 20/18/16/15, 手动最高 25), 步进由
 *   v4l2_m2m_get_fps() 推导。
 *   同时保留本项目 (p4_-cam) 原有的下列语义:
 *     - v4l2_m2m_set_frame_hook(): 抓拍组件 camera_capture 的唯一取帧入口,
 *       任何"跳帧/丢帧"路径都必须调用钩子 (见 docs/P4相册无照片 修复记录);
 *     - v4l2_m2m_has_viewer() / set_active(): 观看者门控与空闲降频;
 *     - s_drop_active 计数 (ABR 压力信号) 与 PTS 的 esp_peer 单位换算。
 *
 * 与 v4l2_m2m.c 的关系:
 *   两者实现同一套 v4l2_m2m_* API, 由 CONFIG_ESP_WEBRTC_VIDEO_ENC_DIRECT 二选一编译
 *   (见 components/esp_webrtc/CMakeLists.txt)。esp_webrtc.c / camera_capture / webrtc_app
 *   均无需改动。
 *
 * 与 V4L2 M2M 路径的差异:
 *   - 不再打开 /dev/video11, 少一层 V4L2 中间层与 4 个驱动输出缓冲;
 *   - 编码参数用 esp_h264 API 直接设置: 直连时 BITRATE 就是**真实目标码率**
 *     (M2M 旧的 800K/GOP10 是给 esp_video 2.3.0 "fps==GOP" 缺陷打的补丁, 这里不适用);
 *   - 运行时 set_bitrate 真正生效 (esp_h264 1.3.0 set_bitrate -> rc_set_bt_fps),
 *     所以 ABR 弱网自适应在这条路径上是有效的。
 *
 * ⚠️ esp_h264 1.3.0 (esp_video 2.3.0 依赖钉死的版本) **没有 esp_h264_enc_force_idr()**,
 *    本文件用 "临时把 GOP 设为 1" 的等价手段请求 IDR: enc_process 每帧都会
 *    esp_h264_enc_get_gop() 并与内部 gop 比较, 不相等即输出 IDR 并复位帧计数。
 *    恢复 GOP 时又会触发一次 IDR, 因此一次请求代价是 2 个 IDR —— 对 2.5s 限频的
 *    关键帧通道可以接受。
 */

#include <string.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/errno.h>
#include <sys/select.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"

#include "linux/videodev2.h"
#include "esp_video_device.h"
#include "esp_video_ioctl.h"

#include "esp_h264_enc_single.h"
#include "esp_h264_enc_param.h"
#include "esp_h264_enc_single_hw.h"

#include "v4l2_m2m.h"

/* ⚠️ 2026-11-28 已移除「用私有句柄改 I 帧 QP」的做法:
 * 曾经 extern 声明 esp_h264 组件私有头里的 esp_h264_enc_hw_get_rc_hd /
 * esp_h264_enc_hw_rc_set_qp, 在即将出 IDR 的那一帧把 RC 的 QP 区间收窄成单点
 * (HD_I_FRAME_QP=42), 把 IDR 从 25~78KB 压到 15~43KB。
 * 效果确实好, 但它改的是组件内部状态机, 破坏了 esp_h264 原本的码控设计, 组件
 * 一旦升级就会在链接期爆 undefined reference。产品决定: **不再碰组件内部**,
 * IDR 体积交回 esp_h264 自己的 RC 决定 (公开可调项只有 V4L2 的 MIN_QP/MAX_QP/
 * BITRATE, 已通过 esp_h264_enc_cfg_hw_t.rc 正常配置)。
 * 若日后需要压 IDR, 正路是给 esp_h264 提 PR 增加 I 帧 QP 偏移的公开接口,
 * 或用 override_path 本地 fork 该组件。 */

#define TAG "H264D"

#define CAM_DEV   ESP_VIDEO_MIPI_CSI_DEVICE_NAME   /* /dev/video0 */

/* 采集缓冲 3 块 (2026-11-28 内存预算评审: 4 块 -> 3 块, 省 2.97MiB)。
 * 1080p YUV420 每块 = 1920*1080*1.5 = 3,110,400 B ≈ 2.97MiB, 是 PSRAM 的最大单项。
 * 只有 2 块时 "喂帧持 1 + DMA 写 1", 编码期间来的第三帧无缓冲 -> 采集丢帧 -> ~20fps
 * (实测), 所以 3 块是下限: 喂帧持 1 + 编码读 1 + DMA 写 1, 刚好不丢帧。
 * 往下的 8 帧发送队列继续吸收抖动, 因此 3 块够用。 */
#define CAP_BUF_NUM     3

/* 帧队列: 1080p IDR ≈34KB -> RTP 分片 ≈29 包 -> 20~45ms 才发得完, 而采集间隔 40ms。
 * 队列少于 6 帧时一个 IDR 就能把队列灌满 -> 入队失败 -> 丢帧 -> 参考链断 -> PLI 风暴。
 * 2026-11-28: 12 -> 10 -> 8 (内存预算)。8 帧 = 320ms 缓冲, 仍远大于一次 IDR 峰值。 */
#define FRAME_Q         8
/* 发送池 = 队列 + 1 (发送任务正在持有的那一块) */
#define SEND_BUF_NUM    (FRAME_Q + 1)
/* 单块 256KB。⚠️ 2026-11-28 恢复 256KB: 移除 I 帧 QP 私有句柄后, IDR 体积重新由
 * esp_h264 自己的 RC 决定, 回到 25~78KB, 且上电头几帧曾出现过 >128KB 的 IDR
 * (128KB 时实测 big=5 丢关键帧)。192KB 余量不够, 必须 256KB。
 * 内存靠「队列 10->8」补回来 (9 块 x 256KB = 2.25MB), PSRAM 总占用仍 <= 16MB。
 * 超过时记 drop_big 并限频告警 (不会静默出错)。 */
#define SEND_BUF_SIZE   (256 * 1024)
/* 单块编码输出 (喂帧任务独享), 需 >= 最大 IDR */
#define ENC_OUT_SIZE    (256 * 1024)

/* 直连模式的编码参数: 这里 BITRATE 就是真实目标码率 (不再有 M2M 的 fps==GOP 陷阱)。
 * 1.25Mbps / 1080p25 采集、20fps 编码 (自动阶梯 20/18/16/15) / GOP 100(5s@20fps) / QP 36..48
 * ⚠️ 2026-12-04 从 2M 降到 1.25M: 与中继档统一（用户要求「P2P 与中继同画质」）。
 *   这是**建连起手值**，link up 后 app 会按路径再下发一次同样的 1280k，
 *   降下来的目的是别在 warm-up 阶段先按 2M 攒出一波突发。 */
#define HD_BITRATE      (1280 * 1024)
/* GOP 60@25fps = 2.4s。1080p 的 IDR 实测 50~73KB, 在 1.75Mbps 中继链路上要占
 * 0.25~0.35s 空口时间 (= 6~9 帧的量), 太密就必然丢包: GOP=30(1.2s) 实测 30s 内
 * 20 个 IDR、qfull=8、浏览器丢包 3.7%。首帧不依赖 GOP (fast_start/join 强制 IDR),
 * 丢包后重建参考链也走 PLI, 所以 GOP 放大只省带宽、不增加首帧等待。
 *
 * GOP=90 (3.6s@25fps): 按 V821 建议在 60/90/120 里做 A/B。IDR 开销从
 * 5.8%@2M 降到 3.9%@2M (1080p IDR 25~45KB)。丢包恢复靠 PLI(400ms) 而不是自然 GOP。 */
/* GOP 100 帧: 20fps=5.0s / 16fps=6.25s / 15fps=6.67s。原 120 在 15fps 下是 8s,
 * 丢包后恢复窗口太长; 100 在 20fps 仍是 5s, IDR 开销约 4%。 */
#define HD_GOP          100
/* 冗余 IDR 抑制窗口: esp_h264 1.3.0 没有 force_idr, request_idr() 用「GOP 设 1
 * 再恢复」实现, 而恢复动作本身会让下一帧再出一次 IDR —— 每次强制 IDR 实际连出 2 个
 * (实测 IDR=3/30s = 自然 1 + 强制 2)。相邻两个 IDR 都能独立解码, 只留第一个即可,
 * 省掉一整帧 IDR 的空口时间 (1080p 约 25~45KB = 2M 下 100~180ms)。 */
/* ⚠️ 已废弃的「第二个 IDR 抑制」: 曾经以为相邻两个 IDR 冗余、只留第一个可省一帧,
 * 实测这是错的 —— 编码器后续 P 帧参考的是**第二个** IDR 的重建帧, 丢掉它会让解码器
 * 参考错位, Chrome 每 GOP 判一次解码错误 (发 24.7fps 只解码 16.5fps、每 30s 冻 10s)。
 * 现在两个 IDR 都发送。 */
#define HD_DUP_IDR_MS   150
/* ⚠️⚠️ QP 下限必须比 M2M 路径(26)高: esp_h264 硬件码控 (hw/src/h264_rc.c:76-90) 是
 * 「上一帧宏块 QP 平均值 + eqp」的纯反馈结构, eqp 被 clip 到 [-5,5], 超预算时甚至
 * 只有 +1 —— 即这个码控天然带 ±5 QP 的"呼吸", 一旦掉到 qp_min 就会一次性超发数倍。
 * qp_min=26 时实测每 30s 有 24~38 帧 >40KB (最大 138KB), 而每帧预算只有
 * 2M/25 = 10.5KB。这些帧按 900us/包 pacing 单独就要发 59~128ms (1.5~3 个帧周期),
 * 是 VID 30s 里 gapmax=84~134ms 的唯一来源, 也是 NACK/重传 (每 30s 上百个包)
 * 的源头 -> 浏览器抖动缓冲被撑爆 -> 卡顿。
 *
 * 取值实测 (1080p25 / 目标 2M / 同一场景):
 *   qp_min=26: size=10.5KB/f(2.1M) maxKB=138 sndmax=128ms gapmax=134ms nack=15~429
 *   qp_min=32: size=10.0KB/f(2.1M) maxKB=43  sndmax=31ms  gapmax=62ms  nack=7~15
 *   qp_min=36: size=4.1KB/f(0.8M)  maxKB=0   sndmax=20ms  gapmax=56ms  nack=1~3   ← 采用
 *
 * ⚠️⚠️ 2026-12-04 从 32 改成 36: 用户明确要求「稳定优先」。
 *   32 在老链路(2M/900us)上 maxKB=43 还能接受, 但在 relay 档(1.25M/2900us)实测
 *   冒出 **78KB 单帧 + sndmax=168ms + gapmax=177ms** —— 一个 78KB 帧要发 52 个包
 *   ×2900us ≈ 148ms, 期间不出别的帧, 浏览器抖动缓冲直接饿死(表现为 fps 5~9)。
 *   36 是项目实测里**唯一零尖峰**的一档(maxKB=0 / sndmax=20ms / gapmax=56ms /
 *   nack=1~3), 代价是码控被 qp_min 夹住后只输出约 0.8M, 画面会明显变软。
 *   这是有意的权衡: 先稳住不卡、不丢包, 之后若要提画质应走
 *   「qp_min 降 + 大帧短 pacing」的组合做 A/B, 不要单独把 qp_min 调回去。 */
#define HD_MIN_QP       36
#define HD_MAX_QP       M2M_MAX_QP

/* 关键帧全局限频。
 * ⚠️ 原值 2500ms + GOP=60(2.4s) 的组合很致命: 一次没补回来的丢包会破坏参考链,
 *    浏览器只能等下一个 IDR —— 实测逐帧回调 (requestVideoFrameCallback) 出现
 *    1.55s / 1.74s 的完全冻结, 解码率掉到 75%, 用户看到的就是"播一会儿卡一下"。
 *    降到 400ms: 丢包后最迟 0.4s + IDR 传输(~0.1s) 就能重建, 代价是必要时多几个
 *    IDR (每个 25~45KB)。实测现网丢包只有 0.02~0.2%, PLI 风暴的前提不存在。 */
#define KEYFRAME_REQ_MIN_MS  400
/* 新会话开局补发: 现在 PLI 恢复只要 400ms, 不再需要开局额外补发 IDR ——
 * 原 700ms 窗口会多推一个 25~45KB 的 IDR, 开局那 200~500ms 的卡顿就是它造成的。 */
#define IDR_BURST_MS         0
#define IDR_BURST_PERIOD_MS  700

typedef struct {
    uint8_t *data;
    int      size;
    uint32_t pts;
    int      block;
    bool     is_idr;   /* 位流里含 NAL type 5: 入队/丢弃时做保护 */
} d_frame_t;

static struct {
    int       cap_fd;
    uint8_t  *cap_buf[CAP_BUF_NUM];
    uint32_t  cap_len[CAP_BUF_NUM];
    uint8_t  *enc_out;        /* 单块编码输出, 仅喂帧任务使用 */
    uint32_t  enc_out_cap;
    esp_h264_enc_handle_t        enc;
    esp_h264_enc_param_hw_handle_t param;
    bool      started;
    int       cur_block;
    int       width;          /* 实际生效分辨率 (以驱动 S_FMT 回读值为准) */
    int       height;
} s_ctx = { .cap_fd = -1, .cur_block = -1 };

static uint32_t s_pts_next = 0;   /* 1/300s 单位 (库内再 ×300 = 90kHz RTP ts) */
/* 驱动未填 cap.timestamp 时的固定步进余数累加器: 18/16fps 不能整除 300,
 * 用它把步进交替成 16/17、18/19, 平均严格等于目标帧率, 避免 PTS 长期漂移。
 * (20fps=15 整、15fps=20 整, 阶梯里的两档整步进, 只有 18/16 需要累加器) */
static uint32_t s_pts_step_rem = 0;

static uint8_t *s_send_buf[SEND_BUF_NUM];
static bool     s_send_use[SEND_BUF_NUM];

static d_frame_t s_frames[FRAME_Q];
static int       s_head, s_tail, s_cnt;
static SemaphoreHandle_t s_mutex;
static SemaphoreHandle_t s_enc_lock;   /* 串行化 enc_process 与参数设置 */
static TaskHandle_t      s_task;
static volatile bool     s_task_alive;

static _Atomic uint32_t s_drop_active;
static _Atomic uint32_t st_frames, st_fps, st_last_size, st_enc_us, st_bitrate, st_bytes;
static _Atomic uint32_t st_drop_pool, st_drop_queue, st_drop_big, st_idr, st_drop_dup_idr;
static _Atomic uint32_t st_drop_preempt;   /* 为给 IDR 腾位置而挤掉的最老 P 帧数 */
static _Atomic uint32_t st_enc_err;        /* 编码器错误累计 (frame_done 超时等) */
static _Atomic uint32_t st_trunc;          /* 单帧超过输出缓冲、被丢弃(不发送截断帧)的次数 */
static _Atomic uint32_t st_drop_fps;     /* 为对齐目标帧率而主动抽掉的采集帧数 */
/* 抽帧累加器: 每帧 +目标fps, 达到 M2M_SRC_FPS 就保留并减去。目标 22 时
 * 长期严格是每 25 帧留 22 帧 (丢 3 帧), 不受调度抖动影响 (不靠时间戳判断)。 */
static uint32_t s_dec_acc;
static _Atomic uint32_t st_idr_sent, st_last_idr_size;   /* 实际发出的 IDR 个数与最近体积 */
static _Atomic uint32_t st_big_frame, st_max_frame;      /* 30s 窗口内 >40KB 的帧数与最大帧 */
static _Atomic uint32_t st_idr_real;                     /* 位流里真正含 NAL type 5 的帧数 */
/* 编码器连续失败计数 (esp_h264 的 HW frame_done 超时)。连续超时时禁止每帧强制 IDR,
 * 否则会自锁; 成功编码一帧就清零。 */
static volatile uint32_t s_enc_err_streak;

static int64_t  st_fps_t0;
static uint32_t st_fps_cnt;

/* s_active: 喂帧节奏 (false = 无观看者, 采不到帧时降频轮询; 初值 true 保持管线预热)
 * s_viewer: 对外语义 (CONNECTED/DISCONNECTED), 专供业务侧"观看中让路"判断 */
static bool s_active = true;
static bool s_viewer = false;

/* 抓拍钩子 (camera_capture 复用原始帧; 必须在 raw QBUF 归还前调用) */
static v4l2_m2m_frame_hook_t s_frame_hook = NULL;

static int64_t  s_force_idr_until;     /* 日志节流窗口 */
static int64_t  s_last_idr_req;
static int64_t  s_last_idr_sent_us;    /* 上一个已入队 IDR 的时刻 (冗余 IDR 抑制) */
static int64_t  s_idr_burst_until;
static bool     s_gop_restore;         /* 已把 GOP 设为 1, 编码完一帧后恢复 */
static bool     s_second_idr;          /* 恢复 GOP 后紧跟的第二个 IDR (必须发送) */
static bool     s_idr_pending;         /* 待发 IDR (等队列疏解) */
static int64_t  s_idr_pending_since_us;/* pending 计时: 超过 300ms 即使没等到 2 次成功也发 */
static char     s_idr_reason[24] = "pending";
static int      s_ok_streak;
static int64_t  s_last_push_ok;

static int64_t  s_stats_last_us;
static uint32_t s_stats_last_enc, s_stats_last_lost;

/* ---- 30s 抖动归因 (每窗口清零) ----
 * 发送侧 gapmax (esp_webrtc 的 VID 30s) 只能说明"帧出来晚了", 分不清是采集没帧、
 * 编码偶发慢帧、还是 cache msync 卡住。这里在**本模块内部**分别记录相邻两次
 * DQBUF 返回的最大间隔 (dqgap) 与相邻两次成功入队的最大间隔 (pgap), 以及单帧
 * 编码/msync 的最大耗时: dqgap 大 = CSI 停帧; pgap 大而 dqgap 正常 = 编码或排队
 * 卡住; encmax 大 = 编码器偶发慢帧。 */
static int64_t  s_prev_dq_us;        /* 上一次 DQBUF 成功返回的时刻 */
static int64_t  s_prev_push_us;      /* 上一次成功入队的时刻 */
static int64_t  st_dqgapmax_us, st_pgapmax_us;
static int64_t  st_encmax_us, st_msyncmax_us;

/* ==================== 队列 / 池 ==================== */

static SemaphoreHandle_t s_frame_sem;   /* 编码器推帧 -> 唤醒发送任务 (替代固定 sleep 轮询) */

static int frame_push(uint8_t *data, int size, uint32_t pts, int block, bool is_idr)
{
    int ret = -1;
    if (s_mutex && xSemaphoreTake(s_mutex, 50 / portTICK_PERIOD_MS) == pdTRUE) {
        if (s_cnt < FRAME_Q) {
            s_frames[s_tail] = (d_frame_t){ data, size, pts, block, is_idr };
            s_tail = (s_tail + 1) % FRAME_Q;
            s_cnt++;
            ret = 0;
        }
        xSemaphoreGive(s_mutex);
    }
    if (ret == 0 && s_frame_sem) {
        xSemaphoreGive(s_frame_sem);   /* 立即叫醒发送任务, 不让它等满一个 tick */
    }
    return ret;
}

bool v4l2_m2m_wait_frame(uint32_t timeout_ms)
{
    if (s_frame_sem == NULL) {
        return false;
    }
    /* ⚠️ CONFIG_FREERTOS_HZ=100 -> pdMS_TO_TICKS(5)==0, xSemaphoreTake(...,0) 会
     * 立刻返回, 发送循环退化成忙等自旋把 CPU 打满 (实测 MQTT 都被饿死)。
     * 至少睡 1 tick。 */
    TickType_t t = pdMS_TO_TICKS(timeout_ms);
    if (t == 0) {
        t = 1;
    }
    return xSemaphoreTake(s_frame_sem, t) == pdTRUE;
}

static bool queue_is_full(void)
{
    bool full = false;
    if (s_mutex && xSemaphoreTake(s_mutex, 50 / portTICK_PERIOD_MS) == pdTRUE) {
        full = (s_cnt >= FRAME_Q);
        xSemaphoreGive(s_mutex);
    }
    return full;
}

/* 先占位、再入队 (docs.md §13.1): 反序会让发送任务在两步之间取走该帧并 put,
 * 随后又把 use 置 true -> 块被永久占用而队列已无引用 -> 池泄漏 -> 周期性剧烈掉帧。 */
static int take_free_block(void)
{
    int idx = -1;
    if (s_mutex && xSemaphoreTake(s_mutex, 50 / portTICK_PERIOD_MS) == pdTRUE) {
        for (int i = 0; i < SEND_BUF_NUM; i++) {
            if (!s_send_use[i]) {
                s_send_use[i] = true;
                idx = i;
                break;
            }
        }
        xSemaphoreGive(s_mutex);
    }
    return idx;
}

static void release_block(int idx)
{
    if (idx >= 0 && idx < SEND_BUF_NUM && s_mutex &&
        xSemaphoreTake(s_mutex, 50 / portTICK_PERIOD_MS) == pdTRUE) {
        s_send_use[idx] = false;
        xSemaphoreGive(s_mutex);
    }
}

/* keep_idr=true: 保留队列中最新的 IDR 及其之后的帧 (PLI 清队列时不能把已排队的
 * IDR 一起清掉, 否则白白多等一次强制 IDR+编码); false: 全清 (新会话)。 */
static void reset_pool_and_queue(bool keep_idr)
{
    if (s_mutex && xSemaphoreTake(s_mutex, 50 / portTICK_PERIOD_MS) == pdTRUE) {
        int keep_from = s_cnt;   /* 默认全部丢弃 */
        if (keep_idr) {
            int idx = s_head;
            for (int k = 0; k < s_cnt; k++) {
                if (s_frames[idx].is_idr) {
                    keep_from = k;   /* 记住最后一个 IDR 的位置 */
                }
                idx = (idx + 1) % FRAME_Q;
            }
        }
        for (int k = 0; k < keep_from; k++) {
            int idx = (s_head + k) % FRAME_Q;
            if (s_frames[idx].block >= 0) {
                s_send_use[s_frames[idx].block] = false;
            }
        }
        if (keep_from < s_cnt) {
            int new_cnt = s_cnt - keep_from;
            for (int k = 0; k < new_cnt; k++) {
                s_frames[k] = s_frames[(s_head + keep_from + k) % FRAME_Q];
            }
            s_head = 0;
            s_tail = new_cnt % FRAME_Q;
            s_cnt = new_cnt;
        } else {
            s_cnt = s_head = s_tail = 0;
        }
        /* 发送任务正在持有的那一块必须保持占用: 否则喂帧任务可能立即复用它,
         * 把正在发送的帧覆盖掉 (帧内容损坏, 不崩溃但会花屏/花帧)。 */
        if (s_ctx.cur_block >= 0 && s_ctx.cur_block < SEND_BUF_NUM) {
            s_send_use[s_ctx.cur_block] = true;
        }
        xSemaphoreGive(s_mutex);
    }
    s_last_push_ok = esp_timer_get_time();
    s_ok_streak = 0;
}

/* 队列满时给 IDR 腾位置: 丢掉队首最老的 P 帧 (IDR 会重置参考链, 它之前的
 * P 帧对解码已无意义)。返回 true = 成功腾出一帧。 */
static bool evict_oldest_p(void)
{
    bool done = false;
    if (s_mutex && xSemaphoreTake(s_mutex, 50 / portTICK_PERIOD_MS) == pdTRUE) {
        if (s_cnt > 0) {
            d_frame_t *f = &s_frames[s_head];
            if (!f->is_idr) {
                if (f->block >= 0) {
                    s_send_use[f->block] = false;
                }
                s_head = (s_head + 1) % FRAME_Q;
                s_cnt--;
                done = true;
                atomic_fetch_add(&st_drop_preempt, 1);
            }
        }
        xSemaphoreGive(s_mutex);
    }
    return done;
}

/* ==================== 关键帧 ==================== */

/* force_flush: 只有「参考链已断」类的强制 IDR (PLI/join/编码错误) 才清队列里
 * 排在它之前的旧 P 帧; 周期性 GOP IDR 绝不清 —— 那些 P 帧还要用来补完上一个 GOP,
 * 清掉等于每 3.6s 白丢一批帧 (浏览器只能靠 NACK 补, 补不回就卡一下)。 */
static bool request_idr_ex(const char *reason, bool force_flush)
{
    if (s_ctx.param == NULL) {
        return false;
    }
    int64_t now = esp_timer_get_time();
    /* 强制窗口到期后必须复位, 否则重启后只能请求一次 IDR */
    if (s_force_idr_until != 0 && now >= s_force_idr_until) {
        s_force_idr_until = 0;
    }
    if (s_force_idr_until != 0) {
        return false;
    }
    if (s_last_idr_req != 0 && now - s_last_idr_req < (int64_t)KEYFRAME_REQ_MIN_MS * 1000) {
        return false;
    }
    s_last_idr_req = now;
    s_force_idr_until = now + 100 * 1000;   /* 只用于日志节流 */

    if (s_enc_lock) {
        xSemaphoreTake(s_enc_lock, portMAX_DELAY);
    }
    /* ⚠️ stop() 可能在上面判空与拿到锁之间把编码器拆掉 -> 取锁后必须复查,
     * 否则会对已 freed 的 param 取地址 (use-after-free)。 */
    if (s_ctx.param == NULL) {
        if (s_enc_lock) {
            xSemaphoreGive(s_enc_lock);
        }
        return false;
    }
    /* esp_h264 1.3.0 无 force_idr: enc_process 每帧读取当前 GOP 并与内部值比较,
     * 不一致 -> 输出 IDR 并把硬件 GOP 改成新值、帧计数清零。
     * 因此把 GOP 设为 1 等价于"下一帧强制 IDR", 编码完一帧后立刻恢复 HD_GOP。 */
    esp_h264_err_t err = esp_h264_enc_set_gop((esp_h264_enc_param_handle_t)s_ctx.param, 1);
    if (err == ESP_H264_ERR_OK) {
        s_gop_restore = true;
    }
    if (s_enc_lock) {
        xSemaphoreGive(s_enc_lock);
    }
    if (err != ESP_H264_ERR_OK) {
        ESP_LOGW(TAG, "force idr failed err=%d", (int)err);
        return false;
    }
    atomic_fetch_add(&st_idr, 1);
    /* 只有「参考链已断」的强制 IDR 才清掉队列里排在它之前的旧 P 帧 (浏览器发
     * PLI 说明这些 P 帧解出来是垃圾, 先发它们只会让 IDR 白等 6×40ms≈240ms)。
     * 周期 GOP 的 IDR 必须保留这些 P 帧, 否则每 3.6s 白丢一批。 */
    if (force_flush && s_ctx.enc_out != NULL) {
        reset_pool_and_queue(true);
    }
    ESP_LOGI(TAG, "force IDR (%s)", reason);
    return true;
}

static bool request_idr(const char *reason)
{
    return request_idr_ex(reason, true);
}

/* 标记"需要一个 IDR", 由喂帧循环在队列疏解后补发:
 * 队列/池满时立刻发大 IDR 只会把链路压得更死, 等连续成功推出 2 帧后再发。 */
static void mark_idr_pending(const char *reason)
{
    if (!s_idr_pending) {
        s_idr_pending_since_us = esp_timer_get_time();
    }
    s_idr_pending = true;
    snprintf(s_idr_reason, sizeof(s_idr_reason), "%s", reason ? reason : "pending");
}

static void maybe_fire_pending_idr(void)
{
    if (!s_idr_pending) {
        return;
    }
    /* 300ms 兜底: 大帧持续冲击时 s_ok_streak 可能永远到不了 2, IDR 会被饿死 */
    int64_t waited_us = esp_timer_get_time() - s_idr_pending_since_us;
    if (s_ok_streak < 2 && waited_us < 300 * 1000) {
        return;
    }
    if (request_idr(s_idr_reason)) {
        s_idr_pending = false;
        s_ok_streak = 0;
    }
}

static void maybe_burst_idr(void)
{
    if (s_idr_burst_until == 0) {
        return;
    }
    int64_t now = esp_timer_get_time();
    if (now >= s_idr_burst_until) {
        s_idr_burst_until = 0;
        return;
    }
    if (s_last_idr_req != 0 && now - s_last_idr_req < (int64_t)IDR_BURST_PERIOD_MS * 1000) {
        return;
    }
    s_last_idr_req = 0;   /* 豁免限频: 新会话首帧是刚性需求 */
    request_idr("startup burst");
}

void v4l2_m2m_force_keyframe(void)
{
    mark_idr_pending("PLI");
}

void v4l2_m2m_fast_start(bool on)
{
    if (!on) {
        return;
    }
    if (s_ctx.param == NULL) {
        return;
    }
    /* 清掉上一条会话残留在发送队列里的包: 它们带着旧会话的 SRTP 上下文/序号,
     * 继续发只会让新会话前几帧乱序, 放大 NACK 与 PLI。 */
    if (s_ctx.started) {
        reset_pool_and_queue(false);
    }
    /* 新会话首帧 IDR 必须绕开 KEYFRAME_REQ_MIN_MS 限频:
     * 切换传输模式时 (P2P<->中继) 上一条会话的 PLI 可能刚触发过 IDR,
     * 不清零就会让浏览器干等到自己发 PLI (实测 +1.5s 才出首帧)。
     * ⚠️ 但如果 set_active(true) 刚刚请求过 (同一次 CONNECTED 里两者都会跑),
     *    就不能再请求一次 —— 一次请求会连出 2 个 IDR (第二个已由
     *    HD_DUP_IDR_MS 抑制), 重复请求仍会额外多出 2 个。 */
    if (s_last_idr_req != 0 &&
        esp_timer_get_time() - s_last_idr_req < 500 * 1000) {
        ESP_LOGI(TAG, "fast_start ON (IDR already requested %lldms ago)",
                 (long long)((esp_timer_get_time() - s_last_idr_req) / 1000));
        return;
    }
    s_last_idr_req = 0;
    s_force_idr_until = 0;
    s_idr_pending = false;
    request_idr("fast_start");
    s_idr_burst_until = esp_timer_get_time() + IDR_BURST_MS * 1000;
    ESP_LOGI(TAG, "fast_start ON (single-shot IDR, gop stays %d)", HD_GOP);
}

/* ==================== 钩子 / 观看者 ==================== */

void v4l2_m2m_set_frame_hook(v4l2_m2m_frame_hook_t hook)
{
    s_frame_hook = hook;
}

bool v4l2_m2m_has_viewer(void)
{
    return s_viewer;
}

void v4l2_m2m_set_active(bool on)
{
    s_active = on;
    s_viewer = on;
    if (on && s_ctx.started) {
        /* 新连接: 清掉可能积压的僵尸帧, 让发送任务立即取到新帧 */
        reset_pool_and_queue(false);
        /* ⚠️ 新观看者必须立即有可解码的帧。esp_peer 1.5.3 没有 PLI 回调
         * (esp_peer_state_t 最大 16), 而 pc_send 任务常驻 (start_stream 在
         * send_going=true 时直接返回), 所以 fast_start(true) 在"无 BYE 的掉线重连"
         * 路径上不会被执行 -> 不在此处请求 IDR 的话, 首帧最坏要等一个 GOP (2s)。
         * 新会话的首帧 IDR 是刚性需求 -> 豁免限频。 */
        s_last_idr_req = 0;
        s_force_idr_until = 0;
        s_idr_pending = false;
        request_idr("viewer join");
        s_idr_burst_until = esp_timer_get_time() + IDR_BURST_MS * 1000;
        ESP_LOGI(TAG, "encoder active (full rate, new viewer -> request IDR)");
    } else if (!on) {
        ESP_LOGI(TAG, "encoder idle (low rate)");
    }
}

/* ==================== 初始化 / 启动 ==================== */

static void capture_teardown(void)
{
    if (s_ctx.cap_fd >= 0) {
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(s_ctx.cap_fd, VIDIOC_STREAMOFF, &type);
    }
    for (int i = 0; i < CAP_BUF_NUM; i++) {
        if (s_ctx.cap_buf[i]) {
            munmap(s_ctx.cap_buf[i], s_ctx.cap_len[i]);
            s_ctx.cap_buf[i] = NULL;
        }
        s_ctx.cap_len[i] = 0;
    }
    if (s_ctx.cap_fd >= 0) {
        close(s_ctx.cap_fd);
        s_ctx.cap_fd = -1;
    }
}

int v4l2_m2m_init(void)
{
    struct v4l2_capability cap;

    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.cap_fd = -1;
    s_ctx.cur_block = -1;

    /* 1. 采集设备 */
    s_ctx.cap_fd = open(CAM_DEV, O_RDONLY | O_NONBLOCK);
    if (s_ctx.cap_fd < 0) {
        ESP_LOGE(TAG, "open %s failed errno=%d", CAM_DEV, errno);
        return -1;
    }
    if (ioctl(s_ctx.cap_fd, VIDIOC_QUERYCAP, &cap) != 0) {
        ESP_LOGE(TAG, "QUERYCAP %s failed errno=%d", CAM_DEV, errno);
        close(s_ctx.cap_fd);
        s_ctx.cap_fd = -1;
        return -1;
    }
    ESP_LOGI(TAG, "cam: driver=%s card=%s", cap.driver, cap.card);

    /* 2. 先 S_FMT 确定真实分辨率, 再用它创建编码器 (顺序不能颠倒)。
     * 驱动若不接受请求尺寸会回读实际值, 盲用目标值会让编码器尺寸与帧不符 (花屏)。 */
    {
        struct v4l2_format sf = {0};
        sf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        sf.fmt.pix.width  = M2M_WIDTH;
        sf.fmt.pix.height = M2M_HEIGHT;
        sf.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
        if (ioctl(s_ctx.cap_fd, VIDIOC_S_FMT, &sf) != 0) {
            ESP_LOGE(TAG, "S_FMT %dx%d failed errno=%d", M2M_WIDTH, M2M_HEIGHT, errno);
            close(s_ctx.cap_fd);
            s_ctx.cap_fd = -1;
            return -1;
        }
        if ((int)sf.fmt.pix.width != M2M_WIDTH || (int)sf.fmt.pix.height != M2M_HEIGHT) {
            ESP_LOGW(TAG, "requested %dx%d, driver gives %ux%u", M2M_WIDTH, M2M_HEIGHT,
                     sf.fmt.pix.width, sf.fmt.pix.height);
        }
        s_ctx.width  = (int)sf.fmt.pix.width;
        s_ctx.height = (int)sf.fmt.pix.height;
        ESP_LOGI(TAG, "cap fmt %dx%d size=%u", s_ctx.width, s_ctx.height, sf.fmt.pix.sizeimage);
    }

    /* 3. 创建并打开硬件编码器 */
    bool opened = false;
    esp_h264_enc_cfg_hw_t cfg = {
        .pic_type = ESP_H264_RAW_FMT_O_UYY_E_VYY,
        .gop      = HD_GOP,
        .fps      = (uint8_t)v4l2_m2m_get_fps(),
        .res      = { .width = (uint16_t)s_ctx.width, .height = (uint16_t)s_ctx.height },
        .rc       = { .bitrate = HD_BITRATE, .qp_min = HD_MIN_QP, .qp_max = HD_MAX_QP },
    };
    esp_h264_err_t err = esp_h264_enc_hw_new(&cfg, &s_ctx.enc);
    if (err != ESP_H264_ERR_OK) {
        ESP_LOGE(TAG, "esp_h264_enc_hw_new failed err=%d", (int)err);
        goto fail;
    }
    err = esp_h264_enc_open(s_ctx.enc);
    if (err != ESP_H264_ERR_OK) {
        ESP_LOGE(TAG, "esp_h264_enc_open failed err=%d", (int)err);
        goto fail;
    }
    opened = true;
    err = esp_h264_enc_hw_get_param_hd(s_ctx.enc, &s_ctx.param);
    if (err != ESP_H264_ERR_OK) {
        ESP_LOGE(TAG, "get param handle failed err=%d", (int)err);
        goto fail;
    }

    /* 4. 编码输出缓冲 + 发送池 (PSRAM, 64B 对齐; 编码器 DMA 直写) */
    s_ctx.enc_out_cap = ENC_OUT_SIZE;
    s_ctx.enc_out = heap_caps_aligned_alloc(64, s_ctx.enc_out_cap,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
    if (s_ctx.enc_out == NULL) {
        ESP_LOGE(TAG, "alloc enc out failed");
        goto fail;
    }
    for (int i = 0; i < SEND_BUF_NUM; i++) {
        s_send_buf[i] = heap_caps_aligned_alloc(64, SEND_BUF_SIZE,
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
        if (s_send_buf[i] == NULL) {
            ESP_LOGE(TAG, "alloc send buf[%d] failed", i);
            goto fail;
        }
        s_send_use[i] = false;
    }

    s_mutex = xSemaphoreCreateMutex();
    if (s_mutex == NULL) {
        goto fail;
    }
    s_enc_lock = xSemaphoreCreateMutex();
    if (s_enc_lock == NULL) {
        goto fail;
    }
    if (s_frame_sem == NULL) {
        s_frame_sem = xSemaphoreCreateBinary();
        if (s_frame_sem == NULL) {
            goto fail;
        }
    }

    atomic_store(&st_bitrate, HD_BITRATE);
    ESP_LOGI(TAG, "init ok: %dx%d@%d bitrate=%d gop=%d qp=%d..%d pic=OUEV (direct, no /dev/video11)",
             s_ctx.width, s_ctx.height, v4l2_m2m_get_fps(), HD_BITRATE, HD_GOP, HD_MIN_QP, HD_MAX_QP);
    return 0;

fail:
    if (s_ctx.enc) {
        /* 只有 open 成功过才能 close (get_param_hd 失败时 param 仍为 NULL) */
        if (opened) {
            esp_h264_enc_close(s_ctx.enc);
        }
        esp_h264_enc_del(s_ctx.enc);
        s_ctx.enc = NULL;
        s_ctx.param = NULL;
    }
    if (s_ctx.enc_out) {
        heap_caps_free(s_ctx.enc_out);
        s_ctx.enc_out = NULL;
    }
    for (int i = 0; i < SEND_BUF_NUM; i++) {
        if (s_send_buf[i]) {
            heap_caps_free(s_send_buf[i]);
            s_send_buf[i] = NULL;
        }
    }
    if (s_mutex) {
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
    }
    if (s_enc_lock) {
        vSemaphoreDelete(s_enc_lock);
        s_enc_lock = NULL;
    }
    if (s_ctx.cap_fd >= 0) {
        close(s_ctx.cap_fd);
        s_ctx.cap_fd = -1;
    }
    return -1;
}

/* ==================== 喂帧 ==================== */

/* @return true = 本轮拿到并处理了一帧; false = 暂时没有帧 (调用方应降低轮询频率) */
/* 扫描 Annex-B 起始码后的 NAL 头, 判断本帧是否真的含 IDR 片 (NAL type 5)。
 * 编码器回填的 out.frame_type 只反映它**自己的 GOP 记账** (hw_hd->frame_num % gop),
 * 与我们用 set_gop(1)+set_gop(HD_GOP) 强制 IDR 时的内部状态可能不同步。 */
static bool nal_has_idr(const uint8_t *d, size_t n)
{
    for (size_t i = 0; i + 3 < n; i++) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            size_t off = i + 3;
            if (off < n && (d[off] & 0x1F) == 5) {
                return true;
            }
            i = off - 1;
        }
    }
    return false;
}

static bool feed_once(void)
{
    /* 计时起点放在最前: 任何前置调用 (maybe_fire_pending_idr) 的耗时都要可见 */
    int64_t feed_t0 = esp_timer_get_time();
    maybe_fire_pending_idr();

    struct v4l2_buffer cap = {0};
    cap.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    cap.memory = V4L2_MEMORY_MMAP;

    /* 1. 等采集帧 —— 纯事件驱动: 驱动在 CSI 帧就绪时唤醒本任务, 帧一到就往下走,
     *    这里没有任何"睡固定毫秒再轮询"的动作。S_DQBUF_TIMEOUT(100ms) 只用于
     *    "采集停摆/无帧"时返回 EAGAIN, 让循环能回到阻塞状态并响应 stop()。 */
    if (ioctl(s_ctx.cap_fd, VIDIOC_DQBUF, &cap) != 0) {
        if (errno != EAGAIN) {
            static int64_t s_last_dq_err;
            int64_t n = esp_timer_get_time();
            if (n - s_last_dq_err > 1000000) {
                s_last_dq_err = n;
                ESP_LOGW(TAG, "cap DQBUF failed errno=%d", errno);
            }
        }
        return false;
    }

    int idx = cap.index;
    if (!s_ctx.started || idx < 0 || idx >= CAP_BUF_NUM || s_ctx.cap_buf[idx] == NULL) {
        ioctl(s_ctx.cap_fd, VIDIOC_QBUF, &cap);
        return true;
    }

    {
        int64_t dq = esp_timer_get_time();
        if (s_prev_dq_us != 0 && dq - s_prev_dq_us > st_dqgapmax_us) {
            st_dqgapmax_us = dq - s_prev_dq_us;
        }
        s_prev_dq_us = dq;
    }

    /* 2. 抽帧 (运行时目标帧率 < 采集帧率时生效; 目标 15~25, 自动阶梯稳态 20)。
     * 采集 25fps、编码只要更低帧率时按累加器比例丢弃, 保证长期比例精确。
     * ⚠️ 必须放在 cache msync 之前且整帧跳过: 抽掉这一帧就不再花 5ms 做
     * 3.1MB 的 invalidate, 也不再花 34~37ms 编码, 这才是真正的省负载。
     * 抓拍钩子不在被抽掉的帧上调用 —— 下一帧(≤50ms 后)会正常触发, 相册不受影响。 */
    {
        const int fps = v4l2_m2m_get_fps();
        if (M2M_SRC_FPS > fps) {
            s_dec_acc += (uint32_t)fps;
            if (s_dec_acc < (uint32_t)M2M_SRC_FPS) {
                ioctl(s_ctx.cap_fd, VIDIOC_QBUF, &cap);
                atomic_fetch_add(&st_drop_fps, 1);
                return true;
            }
            s_dec_acc -= (uint32_t)M2M_SRC_FPS;
        } else {
            s_dec_acc = 0;   /* 目标 = 采集帧率: 清空欠账, 避免下次切档连丢 */
        }
    }

    /* 3. DMA 写完 -> CPU/编码器读取前 invalidate cache (1080p 3.1MB, 本循环第二大开销) */
    int64_t ms0 = esp_timer_get_time();
    esp_cache_msync(s_ctx.cap_buf[idx], s_ctx.cap_len[idx], ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    {
        int64_t d = esp_timer_get_time() - ms0;
        if (d > st_msyncmax_us) {
            st_msyncmax_us = d;
        }
    }

    /* 4. 编码前跳帧 (preskip): 发送队列已满 -> 本帧不编码, 直接归还。
     * 编码后再丢帧会破坏参考链 (已编码帧不发送 -> 对端缺参考帧);
     * 编码前跳帧不产生新参考帧, 对解码链影响最小。
     * ⚠️ 有待发 IDR 时不能 preskip: 否则 IDR 永远等不到编码机会, 会饿死。
     * ⚠️ 此路径必须调用抓拍钩子: 无观看者时发送任务不消费, 队列长期为满,
     *    漏调钩子会导致"看过一次直播后 App 拍照永不出图"(docs/P4相册无照片 修复)。 */
    if (queue_is_full() && !s_idr_pending && s_force_idr_until == 0) {
        if (s_frame_hook) {
            s_frame_hook(s_ctx.cap_buf[idx], (size_t)s_ctx.cap_len[idx]);
        }
        ioctl(s_ctx.cap_fd, VIDIOC_QBUF, &cap);
        atomic_fetch_add(&st_drop_queue, 1);
        if (s_active) {
            atomic_fetch_add(&s_drop_active, 1);
        }
        return true;
    }

    esp_h264_enc_in_frame_t in = {
        .raw_data = { .buffer = s_ctx.cap_buf[idx], .len = s_ctx.cap_len[idx] },
        .pts = 0,
    };
    /* RTP 时间戳基准 = **采集时刻** (V4L2 cap.timestamp, 驱动在 CSI 帧完成时打点)。
     * ⚠️⚠️ 单位必须与**本项目 esp_peer 预编译库**的约定一致: 该库把 RTP ts 乘 300
     *   (库内 300MHz 时钟 bug, 见 docs.md §26 与 v4l2_m2m.c 的 PTS 修正注释)。
     *   M2M 路径因此传的是"90kHz ÷ 300"单位的 pts: esp_timer_get_time()*3/10000,
     *   25fps 对应每帧步进 (1e6/25)*3/10000 = **12**, 而不是 90kHz 的 3600。
     *   2026-11-10 上板实测: 传 3600 会被库再乘 300 -> 每帧 12s,
     *   浏览器 fps=0.0 / 解码率 3% / 解码帧几乎不涨(设备侧却是 25fps 正常发送)。
     *
     * ⚠️⚠️ 2026-11-28 改用 cap.timestamp, 不再用"固定 25fps 步进 + 落后 2 帧重对齐":
     *   固定步进假设传感器严格 25.000fps, 实际时序有几百 ppm 偏差, 十几秒就攒够
     *   80ms 触发一次**向前对齐**; 每次对齐都让 RTP 时间戳跳过 2 帧以上, Chrome 收到
     *   跳变就冻结/丢帧。实测 240s 冻 14 次(共 30s)、rVFC 时间戳步进里出现 15 次
     *   "恰好 2 帧"的跳变, 频率与对齐周期完全吻合 —— 而设备侧是满 25.0fps、0 丢帧。
     *   也不能用 esp_timer_get_time() 墙钟: 那是"本任务 DQBUF 到的时刻", 会把编码器
     *   抖动(36~45ms)和调度延迟传成帧间隔抖动(实测解码率 23.3→21.2fps)。
     *   cap.timestamp 由驱动在帧完成中断里打点, 与调度延迟无关, 天然均匀且不漂移。 */
    {
        int64_t cap_us = (int64_t)cap.timestamp.tv_sec * 1000000 + (int64_t)cap.timestamp.tv_usec;
        if (cap_us <= 0) {
            /* 驱动没填时间戳时退回固定步进 (至少能出图)。步进单位是 1/300s,
             * 目标帧率不能整除 300 -> 用余数累加器交替 N/N+1, 平均严格等于目标。 */
            const uint32_t fps = (uint32_t)v4l2_m2m_get_fps();
            uint32_t step = 300u / fps;
            s_pts_step_rem += 300u % fps;
            if (s_pts_step_rem >= fps) {
                s_pts_step_rem -= fps;
                step++;
            }
            uint32_t now_pts = (uint32_t)(esp_timer_get_time() * 3 / 10000);
            if (s_pts_next == 0) {
                s_pts_next = now_pts;
            } else if ((int32_t)(now_pts - s_pts_next) > (int32_t)(step * 2)) {
                s_pts_next = now_pts;
            }
            in.pts = s_pts_next;
            s_pts_next += step;
        } else {
            /* 只允许单调向外: 非单调 RTP 时间戳会被 Chrome 当过期帧直接丢弃
             * (实测夹成 last+1 会让帧间隔变成微秒级, 解码率掉到 3.6%)。 */
            uint32_t pts = (uint32_t)(cap_us * 3 / 10000);
            if ((int32_t)(pts - s_pts_next) <= 0) {
                pts = s_pts_next + 1;
            }
            s_pts_next = pts + 1;
            in.pts = pts;
        }
    }

    esp_h264_enc_out_frame_t out = {
        .raw_data = { .buffer = s_ctx.enc_out, .len = s_ctx.enc_out_cap },
    };

    int64_t t0 = esp_timer_get_time();
    if (s_enc_lock) {
        xSemaphoreTake(s_enc_lock, portMAX_DELAY);
    }
    esp_h264_err_t err = esp_h264_enc_process(s_ctx.enc, &in, &out);
    if (s_gop_restore) {
        /* IDR 请求: 编码完这一帧后把 GOP 恢复成正常值。
         * 恢复动作会让下一帧再出一次 IDR —— 这两帧必须**都发**:
         * 编码器后续 P 帧的参考是**第二个** IDR 的重建帧, 只发第一个会让解码器
         * 的参考与编码器错位, Chrome 每 3.6s 就判一次解码错误并等下一个关键帧,
         * 表现为「发 24.7fps 但只解码 16.5fps、30s 冻 10s」。 */
        s_gop_restore = false;
        s_second_idr = true;
        esp_h264_enc_set_gop((esp_h264_enc_param_handle_t)s_ctx.param, HD_GOP);
    } else if (s_second_idr) {
        s_second_idr = false;   /* 第二个 IDR 已经编完, 参考链从这里重新对齐 */
    }
    if (s_enc_lock) {
        xSemaphoreGive(s_enc_lock);
    }
    int64_t enc_us = esp_timer_get_time() - t0;
    if (enc_us > st_encmax_us) {
        st_encmax_us = enc_us;
    }

    /* 4. 抓拍钩子: 编码已完成, 原始帧仍有效 (必须在 QBUF 归还前) */
    if (s_frame_hook) {
        s_frame_hook(s_ctx.cap_buf[idx], (size_t)s_ctx.cap_len[idx]);
    }

    /* 5. 立即归还采集缓冲 */
    ioctl(s_ctx.cap_fd, VIDIOC_QBUF, &cap);

    if (err != ESP_H264_ERR_OK) {
        static int64_t s_last_log;
        int64_t now = esp_timer_get_time();
        s_enc_err_streak++;
        atomic_fetch_add(&st_enc_err, 1);
        if (now - s_last_log > 1000000) {
            s_last_log = now;
            /* ⚠️ esp_h264 的 -3 (ESP_H264_ERR_MEM) 报 "The out buffer is too small"
             * 是**误报**: 它先等 frame_done 信号量 1000ms 超时 (H264_TIME_OUT),
             * 再用一句 ((bs_intraw && 0x3) == 1) —— 运算符优先级错写成
             * (bs_intraw && 3) == 1, 只要 bs_intraw 非 0 就进这一支 —— 打出
             * "out buffer is too small" 并返回 ERR_MEM。真实原因是**硬件编码器
             * 1 秒内没编完**(实测只在开机 40~60s 出现, 之后 25fps/enc 36ms 正常,
             * 疑为开机阶段 BLE/WiFi 的 NVS 写入冻结 cache、PSRAM 读取被拖住)。
             * 所以这里不要按"缓冲区不够"去调 SEND_BUF/ENC_OUT。 */
            ESP_LOGW(TAG, "enc %lldus err=%d (%s) streak=%u (in=%u out_cap=%u)",
                     (long long)enc_us, (int)err,
                     err == ESP_H264_ERR_MEM ? "HW frame_done timeout, 非缓冲区不足"
                     : (err == ESP_H264_ERR_TIMEOUT ? "HW timeout" : "other"),
                     (unsigned)s_enc_err_streak,
                     (unsigned)in.raw_data.len, (unsigned)out.raw_data.len);
        }
        /* ⚠️ 连续超时时**不能**每帧都强制 IDR: IDR 是体积最大的帧, 恰恰最容易再超时,
         * 会形成「超时 -> 强制 IDR -> 更大的帧 -> 再超时」的自锁。
         * 前几次仍然重建参考链 (失败帧破坏了编码器内部参考), 之后只丢帧等自然恢复。 */
        if (s_enc_err_streak <= 3) {
            request_idr("enc error");
        }
        s_ok_streak = 0;
        return true;
    }
    s_enc_err_streak = 0;

    /* 6. 编码输出由 DMA 写入, CPU 读取前同步 */
    size_t out_len = out.length;
    if (out_len > s_ctx.enc_out_cap) {
        /* ⚠️ 超过 256KB 输出缓冲: 绝不能截断后发送 (截断的 IDR/P 会让解码器
         * 花屏并触发 PLI 循环), 直接丢弃并请求 IDR 重建参考链。 */
        static int64_t s_last_trunc_log;
        int64_t now = esp_timer_get_time();
        if (now - s_last_trunc_log > 2000000) {
            s_last_trunc_log = now;
            ESP_LOGW(TAG, "frame %u B > enc_out_cap %u B, dropped (trunc=%u)",
                     (unsigned)out_len, (unsigned)s_ctx.enc_out_cap,
                     (unsigned)atomic_load(&st_trunc));
        }
        atomic_fetch_add(&st_trunc, 1);
        if (s_active) {
            atomic_fetch_add(&s_drop_active, 1);
        }
        mark_idr_pending("trunc");
        s_ok_streak = 0;
        return true;
    }
    /* 编码器偶发"本次无输出"(仍在内部缓冲): 不能把 0 长度帧塞进 RTP 链路 */
    if (out_len == 0) {
        s_ok_streak = 0;
        return true;
    }
    /* 连续两个 IDR 必须**都发送**: 编码器后续 P 帧参考的是第二个 IDR 的重建帧,
     * 丢掉第二个会让解码器参考错位 -> Chrome 每 GOP 一次解码错误 -> 冻结到下一个
     * 关键帧 (实测发 24.7fps 只解码 16.5fps、30s 冻 10s)。
     * 这里只做统计, 不再丢帧。 */
    if (out.frame_type == ESP_H264_FRAME_TYPE_IDR) {
        s_last_idr_sent_us = esp_timer_get_time();
        atomic_fetch_add(&st_idr_sent, 1);
        atomic_store(&st_last_idr_size, (uint32_t)out_len);
    }
    /* ⚠️ cache 必须在**扫 NAL 之前**同步: 编码器是 DMA 写这块输出缓冲, CPU 侧
     * 的 cache 里还是上一次的旧内容; 先 invalidate 再读才能拿到本帧的真实字节,
     * 否则 idrReal 会统计错 (把非 IDR 帧算成 IDR, 或反之)。 */
    esp_cache_msync(s_ctx.enc_out, (out_len + 63) & ~(size_t)63, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    /* 大帧取证: 目标码率 2Mbps 下 P 帧平均 ~10KB, 但 30s 里会撞到 79~91KB 的帧,
     * 单帧按 pacing 就要发 59~68ms (= 1.7 个帧周期), 是发送侧 gapmax 的唯一来源。
     * 这里把大帧的类型/大小打出来, 才能判断是 IDR 太大还是 RC 让 P 帧失控。 */
    bool has_idr = false;
    {
        has_idr = nal_has_idr(s_ctx.enc_out, out_len);
        if (has_idr) {
            atomic_fetch_add(&st_idr_real, 1);
        }
        if (out_len > 40000) {
            static uint32_t s_big_logs;
            atomic_fetch_add(&st_big_frame, 1);
            if (out_len > atomic_load(&st_max_frame)) {
                atomic_store(&st_max_frame, (uint32_t)out_len);
            }
            if (++s_big_logs <= 40) {
                ESP_LOGD(TAG, "big frame %u B type=%d nal5=%d pts=%u",
                         (unsigned)out_len, (int)out.frame_type, (int)has_idr, (unsigned)in.pts);
            }
        }
    }

    /* 7. 拷进发送池后入队 (编码输出缓冲单块复用, 必须先拷走)。
     * IDR 保护: 池/队列满时优先挤掉队首最老的 P 帧, 而不是丢掉 IDR;
     * 非 IDR 被丢也会断参考链, 统一 mark_idr_pending, 等队列疏解后补 IDR。 */
    int block = take_free_block();
    if (block < 0 && has_idr && evict_oldest_p()) {
        block = take_free_block();
    }
    if (block < 0) {
        atomic_fetch_add(&st_drop_pool, 1);
        if (s_active) {
            atomic_fetch_add(&s_drop_active, 1);
        }
        mark_idr_pending(has_idr ? "drop idr pool" : "drop p pool");
        s_ok_streak = 0;
        return true;
    }
    memcpy(s_send_buf[block], s_ctx.enc_out, out_len);
    bool pushed = (frame_push(s_send_buf[block], (int)out_len, in.pts, block, has_idr) == 0);
    if (!pushed && has_idr && evict_oldest_p()) {
        pushed = (frame_push(s_send_buf[block], (int)out_len, in.pts, block, has_idr) == 0);
    }
    if (!pushed) {
        release_block(block);
        atomic_fetch_add(&st_drop_queue, 1);
        if (s_active) {
            atomic_fetch_add(&s_drop_active, 1);
        }
        mark_idr_pending(has_idr ? "drop idr queue" : "drop p queue");
        s_ok_streak = 0;
        return true;
    }

    s_last_push_ok = esp_timer_get_time();
    {
        int64_t p = s_last_push_ok;
        if (s_prev_push_us != 0 && p - s_prev_push_us > st_pgapmax_us) {
            st_pgapmax_us = p - s_prev_push_us;
        }
        s_prev_push_us = p;
    }
    if (s_ok_streak < 3) {
        s_ok_streak++;
    }
    maybe_fire_pending_idr();
    maybe_burst_idr();

    /* ⚠️ 周期 IDR 交给编码器的自然 GOP, 不再自己 request_idr 驱动。
     * 原因: request_idr 的机制(GOP 设 1 再恢复)必然让编码器连编**两个** IDR,
     * 2×36ms=72ms 却只有 40ms 帧预算 -> 每 3.6s 编码器欠债 32ms, 帧交付出现
     * 周期性抖动尖峰, Chrome 的 jitter buffer 只能一直加厚直到欠载冻结
     * (实测 45 分钟只解码 20.4fps / 发的是 25fps)。
     * 自然 GOP 的 IDR 是单帧、编码耗时与普通帧相当, 没有这个停摆。 */

    atomic_fetch_add(&st_frames, 1);
    atomic_fetch_add(&st_bytes, out_len);
    atomic_store(&st_last_size, (uint32_t)out_len);
    atomic_store(&st_enc_us, (uint32_t)enc_us);
    {
        int64_t now_us = esp_timer_get_time();
        if (st_fps_t0 == 0) {
            st_fps_t0 = now_us;
        }
        st_fps_cnt++;
        int64_t dt = now_us - st_fps_t0;
        if (dt >= 1000000) {
            atomic_store(&st_fps, (uint32_t)((uint64_t)st_fps_cnt * 1000000 / dt));
            st_fps_cnt = 0;
            st_fps_t0 = now_us;
        }
    }

    /* 30s 统计: 仅在有观看者时打印, 空载不刷屏 */
    {
        int64_t now = esp_timer_get_time();
        if (s_stats_last_us == 0) {
            s_stats_last_us = now;
        } else if (now - s_stats_last_us >= 30 * 1000 * 1000) {
            uint32_t enc = atomic_load(&st_frames);
            uint32_t lost = atomic_load(&s_drop_active);
            if (s_active) {
                uint32_t enc_d = enc - s_stats_last_enc;
                uint32_t lost_d = lost - s_stats_last_lost;
                float fps = (float)enc_d * 1000000.0f / (float)(now - s_stats_last_us);
                ESP_LOGI(TAG, "[stats 30s] fps=%.1f fpsT=%d enc=%u (+%u) LAST=%u (+%u) "
                              "enc_ms=%.1f size=%u bitrate=%u IDR=%u "
                              "(qfull=%u poolfull=%u big=%u dupidr=%u idrKB=%u dec=%u) msync=%lldus feed=%lldus "
                              "pgap=%lldus dqgap=%lldus encmax=%lldus msyncmax=%lldus big40=%u maxKB=%u idrReal=%u "
                              "err=%u trunc=%u preempt=%u",
                         fps, v4l2_m2m_get_fps(), (unsigned)enc, (unsigned)enc_d,
                         (unsigned)lost, (unsigned)lost_d,
                         (float)atomic_load(&st_enc_us) / 1000.0f,
                         (unsigned)atomic_load(&st_last_size),
                         (unsigned)atomic_load(&st_bitrate), (unsigned)atomic_load(&st_idr),
                         (unsigned)atomic_load(&st_drop_queue),
                         (unsigned)atomic_load(&st_drop_pool),
                         (unsigned)atomic_load(&st_drop_big),
                         (unsigned)atomic_load(&st_drop_dup_idr),
                         (unsigned)(atomic_load(&st_last_idr_size) / 1024),
                         (unsigned)atomic_load(&st_drop_fps),
                         (long long)(esp_timer_get_time() - ms0),
                         (long long)(esp_timer_get_time() - feed_t0),
                         (long long)st_pgapmax_us, (long long)st_dqgapmax_us,
                         (long long)st_encmax_us, (long long)st_msyncmax_us,
                         (unsigned)atomic_load(&st_big_frame),
                         (unsigned)(atomic_load(&st_max_frame) / 1024),
                         (unsigned)atomic_load(&st_idr_real),
                         (unsigned)atomic_load(&st_enc_err),
                         (unsigned)atomic_load(&st_trunc),
                         (unsigned)atomic_load(&st_drop_preempt));
                st_pgapmax_us = 0;
                st_dqgapmax_us = 0;
                st_encmax_us = 0;
                st_msyncmax_us = 0;
                atomic_store(&st_big_frame, 0);
                atomic_store(&st_max_frame, 0);
                atomic_store(&st_idr_real, 0);
            }
            s_stats_last_us = now;
            s_stats_last_enc = enc;
            s_stats_last_lost = lost;
        }
    }

    static uint32_t s_n;
    if (++s_n <= 5 || (s_n % 250) == 0) {
        ESP_LOGD(TAG, "frame #%u: %u B, %lld us, type=%d",
                 (unsigned)s_n, (unsigned)out_len, (long long)enc_us, (int)out.frame_type);
    }
    return true;
}

static void feeder_task(void *arg)
{
    (void)arg;
    s_task_alive = true;
    ESP_LOGI(TAG, "feeder enter");
    while (s_ctx.started) {
        /* feed_once 内部阻塞在 DQBUF 上等 CSI 帧, 帧一到就立刻走完
         * msync -> 编码 -> 抓拍钩子 -> 归还缓冲 -> 入发送队列 的流水线,
         * 然后马上回到 DQBUF 等下一帧。整条链没有任何固定毫秒的节拍或轮询:
         * 编码/发送比采集快时任务自然睡在 DQBUF 里, 慢时也不会因为"多睡了一会儿"
         * 而错过帧 (踩踏)。无帧超时 (100ms) 时直接重新 DQBUF, 不睡固定间隔。 */
        if (!feed_once() && !s_ctx.started) {
            break;
        }
    }
    ESP_LOGI(TAG, "feeder exit");
    s_task_alive = false;
    s_task = NULL;
    vTaskDelete(NULL);
}

/* ==================== 启动 / 停止 ==================== */

static int capture_setup(void)
{
    struct v4l2_format fmt = {0};
    struct v4l2_requestbuffers req = {0};
    struct v4l2_buffer buf = {0};
    int type;

    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width  = (uint32_t)s_ctx.width;
    fmt.fmt.pix.height = (uint32_t)s_ctx.height;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
    if (ioctl(s_ctx.cap_fd, VIDIOC_S_FMT, &fmt) != 0) {
        ESP_LOGE(TAG, "S_FMT failed errno=%d", errno);
        return -1;
    }
    ESP_LOGI(TAG, "cap fmt %ux%u fourcc=%c%c%c%c size=%u",
             fmt.fmt.pix.width, fmt.fmt.pix.height,
             (char)(fmt.fmt.pix.pixelformat & 0xff),
             (char)((fmt.fmt.pix.pixelformat >> 8) & 0xff),
             (char)((fmt.fmt.pix.pixelformat >> 16) & 0xff),
             (char)((fmt.fmt.pix.pixelformat >> 24) & 0xff),
             fmt.fmt.pix.sizeimage);

    req.count = CAP_BUF_NUM;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(s_ctx.cap_fd, VIDIOC_REQBUFS, &req) != 0) {
        ESP_LOGE(TAG, "REQBUFS failed errno=%d", errno);
        return -1;
    }

    for (int i = 0; i < CAP_BUF_NUM; i++) {
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(s_ctx.cap_fd, VIDIOC_QUERYBUF, &buf) != 0) {
            ESP_LOGE(TAG, "QUERYBUF[%d] failed errno=%d", i, errno);
            return -1;
        }
        s_ctx.cap_buf[i] = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                s_ctx.cap_fd, buf.m.offset);
        if (s_ctx.cap_buf[i] == MAP_FAILED) {
            s_ctx.cap_buf[i] = NULL;
            ESP_LOGE(TAG, "mmap[%d] failed errno=%d", i, errno);
            return -1;
        }
        s_ctx.cap_len[i] = buf.length;
        if (ioctl(s_ctx.cap_fd, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG, "QBUF[%d] failed errno=%d", i, errno);
            return -1;
        }
    }

    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(s_ctx.cap_fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "STREAMON failed errno=%d", errno);
        return -1;
    }
    /* DQBUF 完全由 CSI 帧到达驱动, 这里只限定"没有帧时最多等多久"。
     * ⚠️ esp_video 的 dqbuf_timeout_ticks 默认是 portMAX_DELAY, 且它**不看**
     *    O_NONBLOCK —— 也就是说 DQBUF 会一直阻塞到有帧为止: 采集停摆时喂帧任务
     *    永远醒不过来, stop() 只能靠 3s 超时硬等 (踩踏/挂死的来源)。
     *    给一个有界超时, 无帧时按时返回, 任务立刻回到阻塞 DQBUF, 不引入任何
     *    固定节拍。 */
    {
        struct timeval tv = { .tv_sec = 0, .tv_usec = 100 * 1000 };
        if (ioctl(s_ctx.cap_fd, VIDIOC_S_DQBUF_TIMEOUT, &tv) != 0) {
            ESP_LOGW(TAG, "set cap DQBUF timeout failed errno=%d", errno);
        } else {
            ESP_LOGI(TAG, "cap DQBUF timeout = 100ms (事件驱动, 无帧时用于唤醒)");
        }
    }
    return 0;
}

int v4l2_m2m_start(void)
{
    if (s_ctx.started) {
        return 0;
    }
    if (s_ctx.cap_fd < 0 || s_ctx.enc == NULL) {
        return -1;
    }
    if (capture_setup() != 0) {
        capture_teardown();
        return -1;
    }

    s_head = s_tail = s_cnt = 0;
    for (int i = 0; i < SEND_BUF_NUM; i++) {
        s_send_use[i] = false;
    }
    s_last_push_ok = esp_timer_get_time();
    s_prev_dq_us = 0;
    s_prev_push_us = 0;
    st_dqgapmax_us = 0;
    st_pgapmax_us = 0;
    st_encmax_us = 0;
    st_msyncmax_us = 0;
    s_ctx.started = true;
    st_fps_t0 = 0;
    st_fps_cnt = 0;
    s_ok_streak = 0;
    s_idr_pending = false;
    s_gop_restore = false;
    s_pts_next = 0;   /* 重流时重置时间戳基准 */

    /* 绑核 core 1 + 优先级 21:
     * 编码单帧约 30ms, 采集节拍 40ms, 余量只有 10ms; WiFi/lwIP/sendto 任务默认在
     * core 0 且优先级 23, 不绑核时会被调度器放到 core 0 与网络任务抢 CPU
     * (实测每轮多出 ~7ms, 帧率被锁在 21.6fps)。 */
    if (xTaskCreatePinnedToCore(feeder_task, "h264_feed", 4096, NULL, 21, &s_task, 1) != pdPASS) {
        ESP_LOGE(TAG, "create feeder failed");
        s_ctx.started = false;
        capture_teardown();
        return -1;
    }

    ESP_LOGI(TAG, "streaming started (%dx%d@%d, direct esp_h264)", s_ctx.width, s_ctx.height, v4l2_m2m_get_fps());
    return 0;
}

void v4l2_m2m_stop(void)
{
    /* ⚠️ 不能只看 started: start 中途失败时 started 可能仍为 false, 但 fd/编码器/
     * 缓冲已经建立 —— 直接 return 会泄漏。 */
    if (!s_ctx.started && s_ctx.cap_fd < 0 && s_ctx.enc == NULL) {
        return;
    }
    s_ctx.started = false;

    /* 等喂帧任务退出, 防止 munmap 后仍访问缓冲 (正常 <100ms) */
    for (int i = 0; i < 300 && s_task_alive; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_task_alive) {
        ESP_LOGE(TAG, "feeder still alive, abort teardown to avoid UAF");
        return;
    }
    if (s_enc_lock) {
        xSemaphoreTake(s_enc_lock, portMAX_DELAY);
    }
    capture_teardown();
    if (s_ctx.enc) {
        esp_h264_enc_close(s_ctx.enc);
        esp_h264_enc_del(s_ctx.enc);
        s_ctx.enc = NULL;
        s_ctx.param = NULL;
    }
    for (int i = 0; i < SEND_BUF_NUM; i++) {
        if (s_send_buf[i]) {
            heap_caps_free(s_send_buf[i]);
            s_send_buf[i] = NULL;
        }
        s_send_use[i] = false;
    }
    if (s_ctx.enc_out) {
        heap_caps_free(s_ctx.enc_out);
        s_ctx.enc_out = NULL;
    }
    if (s_mutex) {
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
    }
    if (s_enc_lock) {
        xSemaphoreGive(s_enc_lock);
        vSemaphoreDelete(s_enc_lock);
        s_enc_lock = NULL;
    }
    s_cnt = s_head = s_tail = 0;
    s_ctx.cur_block = -1;
    ESP_LOGI(TAG, "stopped");
}

/* ==================== 取帧 / 归还 ==================== */

int v4l2_m2m_get_frame(uint8_t **data, int *size, uint32_t *pts)
{
    int ret = -1;
    if (!s_ctx.started) {
        /* 调用方是常驻的 media_send_task 死循环, 这里若立即返回会让它空转烧 CPU,
         * 阻塞 20ms 再返回失败 (与 M2M 路径一致的空闲行为)。 */
        vTaskDelay(pdMS_TO_TICKS(20));
        return -1;
    }
    if (s_mutex && xSemaphoreTake(s_mutex, 50 / portTICK_PERIOD_MS) == pdTRUE) {
        if (s_cnt > 0) {
            d_frame_t *f = &s_frames[s_head];
            s_head = (s_head + 1) % FRAME_Q;
            s_cnt--;
            if (data) *data = f->data;
            if (size) *size = f->size;
            if (pts)  *pts = f->pts;
            s_ctx.cur_block = f->block;
            ret = 0;
        }
        xSemaphoreGive(s_mutex);
    }
    return ret;
}

void v4l2_m2m_put_frame(void)
{
    int b = s_ctx.cur_block;
    s_ctx.cur_block = -1;
    release_block(b);
}

/* ==================== 控制 / 统计 ==================== */

int v4l2_m2m_set_bitrate(int bps)
{
    if (s_ctx.param == NULL || bps <= 0) {
        return -1;
    }
    esp_h264_err_t err = ESP_H264_ERR_FAIL;
    if (s_enc_lock) {
        xSemaphoreTake(s_enc_lock, portMAX_DELAY);
    }
    /* 同 request_idr: 取锁后复查, 防 stop() 并发释放 */
    if (s_ctx.param == NULL) {
        if (s_enc_lock) {
            xSemaphoreGive(s_enc_lock);
        }
        return -1;
    }
    /* 直连路径下这是真生效的: esp_h264 1.3.0 set_bitrate -> rc_set_bt_fps
     * (M2M 路径在 esp_video 2.3.0 上只存值, 所以 ABR 之前是空转)。 */
    err = esp_h264_enc_set_bitrate((esp_h264_enc_param_handle_t)s_ctx.param, (uint32_t)bps);
    if (s_enc_lock) {
        xSemaphoreGive(s_enc_lock);
    }
    if (err != ESP_H264_ERR_OK) {
        ESP_LOGW(TAG, "set_bitrate(%d) failed err=%d", bps, (int)err);
        return -1;
    }
    atomic_store(&st_bitrate, (uint32_t)bps);
    return 0;
}

int v4l2_m2m_restart_session(int bps)
{
    /* 直连路径不需要"重启会话": 码率可在线改, 首帧由 fast_start 的强制 IDR 保证。
     * 保留该 API 只是为了让上游 (esp_webrtc) 的调用语义不变。 */
    if (bps > 0 && v4l2_m2m_set_bitrate(bps) != 0) {
        return -1;
    }
    v4l2_m2m_fast_start(true);
    return 0;
}

/* 帧率变更钩子 (覆盖 video_fps.c 的弱符号)。
 * 直连路径必须把新 fps 写进编码器: 码控每帧预算 = bitrate/fps,
 * 只改抽帧比例而不同步 fps 的话, 总码率会同比缩水, 单帧比特并没变多。
 * set_fps 内部会重配码控 (rc_set_bt_fps), 需要编码锁。
 * ⚠️ 它**不刷新 SPS timing_info**: 本工程的 SPS 没有 VUI, 帧率只影响 level_idc
 * (1080p 在 15~29fps 同为 41), 所以改帧率既不需要也不应该强制 IDR ——
 * 解码端靠 RTP 时间戳做节奏恢复。
 * ⚠️ 这里用 portMAX_DELAY 等锁与 v4l2_m2m_set_bitrate 一致: 一次重配最多等一帧
 * (36ms), 换来的是不会和 enc_process 抢参数句柄。所以控制环必须保持
 * "≥10s 才改一次"的频率, 否则每次重配都会留下 100ms 级发帧空洞。 */
void v4l2_m2m_fps_changed(int fps)
{
    if (s_ctx.param == NULL) {
        return;
    }
    if (s_enc_lock) {
        xSemaphoreTake(s_enc_lock, portMAX_DELAY);
    }
    if (s_ctx.param != NULL) {
        esp_h264_err_t err = esp_h264_enc_set_fps(
            (esp_h264_enc_param_handle_t)s_ctx.param, (uint8_t)fps);
        if (err != ESP_H264_ERR_OK) {
            ESP_LOGW(TAG, "set_fps(%d) failed err=%d", fps, (int)err);
        }
    }
    if (s_enc_lock) {
        xSemaphoreGive(s_enc_lock);
    }
}

uint32_t v4l2_m2m_get_drop_active(void)
{
    return atomic_load(&s_drop_active);
}

int v4l2_m2m_get_bitrate(void)
{
    return (int)atomic_load(&st_bitrate);
}

uint32_t v4l2_m2m_get_enc_err_count(void)
{
    return atomic_load(&st_enc_err);
}

uint32_t v4l2_m2m_get_drop_fps(void)
{
    return atomic_load(&st_drop_fps);
}

uint32_t v4l2_m2m_get_drop_pool(void)
{
    return atomic_load(&st_drop_pool);
}

uint32_t v4l2_m2m_get_drop_queue(void)
{
    return atomic_load(&st_drop_queue);
}

uint32_t v4l2_m2m_get_drop_big(void)
{
    return atomic_load(&st_trunc) + atomic_load(&st_drop_big);
}
