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
 *   RTP ts ×300 -> 步进应是 (1e6/fps)*3/10000 = 12@25fps (见 §6 注释与 docs.md §26)。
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

#define TAG "H264D"

#define CAM_DEV   ESP_VIDEO_MIPI_CSI_DEVICE_NAME   /* /dev/video0 */

/* 采集缓冲 4 块 (原 M2M 路径 2 块; 2026-11-26 曾试改回 2 块, 因 PSRAM 仍有 21.7MiB 余量、
 * 2 块会把帧率压到 ~20fps, 已恢复 4 块):
 * 硬件编码 1080p 单帧约 30ms, 采集 25fps 每 40ms 出帧。只有 2 块时
 * "喂帧持 1 + DMA 写 1", 编码期间来的第三帧无缓冲 -> 采集侧丢帧 -> 帧率约 20fps
 * (参考工程实测 P2P 21 / 中继 14.6fps)。4 块 = 喂帧持1 + 编码读1 + DMA 写1 + 余量1,
 * 代价约 +6.2MB PSRAM (1080p YUV420 每块 = 1920*1080*1.5 = 3,110,400 B ≈ 2.97MiB)。 */
#define CAP_BUF_NUM     4

/* 帧队列 6: 1080p IDR ≈34KB -> RTP 分片 ≈29 包 -> 20~45ms 才发得完, 而采集间隔 40ms。
 * 队列少于 6 帧时一个 IDR 就能把队列灌满 -> 入队失败 -> 丢帧 -> 参考链断 -> PLI 风暴。
 * 6 帧 = 240ms 缓冲, 足够吸收一次完整 IDR 发送峰值。 */
#define FRAME_Q         6
/* 发送池 = 队列 + 1 (发送任务正在持有的那一块) */
#define SEND_BUF_NUM    (FRAME_Q + 1)
/* 单块 256KB (原参考工程 128KB): 实机验证 (2026-11-10, ESP32-P4 rev3.2 + SC2336)
 * 上电后前几帧 IDR 会超过 128KB (1080p QP26 且码控刚建立), 128KB 时
 * `[stats 30s] ... big=5` —— 即 5 个关键帧被丢弃, 直接影响首帧与参考链。
 * 256KB = 与旧 M2M 池同大小; 7 块共 1.75MB, 而开机后 PSRAM 空闲 33MB, 无压力。
 * 仍超出时记 drop_big 并限频告警 (不会静默出错)。 */
#define SEND_BUF_SIZE   (256 * 1024)
/* 单块编码输出 (喂帧任务独享), 需 >= 最大 IDR */
#define ENC_OUT_SIZE    (256 * 1024)

/* 直连模式的编码参数: 这里 BITRATE 就是真实目标码率 (不再有 M2M 的 fps==GOP 陷阱)。
 * 2Mbps / 1080p25 / GOP 50(2s) / QP 26..48 —— 参考工程实机验证的组合:
 *   P2P 22~27fps、丢包 0、解码率 99.8~100%; IDR 开销约 2.3%。 */
#define HD_BITRATE      (2048 * 1024)
#define HD_GOP          50
#define HD_MIN_QP       M2M_MIN_QP
#define HD_MAX_QP       M2M_MAX_QP

/* 关键帧全局限频: 浏览器 PLI 在解码链不顺时会以 4~6 次/秒的频率狂发,
 * 频率过高会把大 IDR 塞满链路 -> 更多丢帧 -> 更多 PLI (自激)。
 * 2.5s 间隔仍能在画面出错后快速恢复, 带宽/抖动代价降为 1/2.5。 */
#define KEYFRAME_REQ_MIN_MS  2500
/* 新会话开局补发窗口: 首个 IDR 往往赶在浏览器 DTLS 就绪之前被丢弃,
 * 窗口内每 400ms 补一个 (共 ~4 个), 浏览器无需等自己发 PLI 才出首帧。 */
#define IDR_BURST_MS         1500
#define IDR_BURST_PERIOD_MS  400

typedef struct {
    uint8_t *data;
    int      size;
    uint32_t pts;
    int      block;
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

static uint32_t s_pts_next = 0;   /* 90kHz 固定步进时间戳 */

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
static _Atomic uint32_t st_drop_pool, st_drop_queue, st_drop_big, st_idr;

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
static int64_t  s_idr_burst_until;
static bool     s_gop_restore;         /* 已把 GOP 设为 1, 编码完一帧后恢复 */
static bool     s_idr_pending;         /* 待发 IDR (等队列疏解) */
static char     s_idr_reason[24] = "pending";
static int      s_ok_streak;
static int64_t  s_last_push_ok;

static int64_t  s_stats_last_us;
static uint32_t s_stats_last_enc, s_stats_last_lost;

/* ==================== 队列 / 池 ==================== */

static int frame_push(uint8_t *data, int size, uint32_t pts, int block)
{
    int ret = -1;
    if (s_mutex && xSemaphoreTake(s_mutex, 50 / portTICK_PERIOD_MS) == pdTRUE) {
        if (s_cnt < FRAME_Q) {
            s_frames[s_tail] = (d_frame_t){ data, size, pts, block };
            s_tail = (s_tail + 1) % FRAME_Q;
            s_cnt++;
            ret = 0;
        }
        xSemaphoreGive(s_mutex);
    }
    return ret;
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

static void reset_pool_and_queue(void)
{
    if (s_mutex && xSemaphoreTake(s_mutex, 50 / portTICK_PERIOD_MS) == pdTRUE) {
        for (int i = 0; i < SEND_BUF_NUM; i++) {
            s_send_use[i] = false;
        }
        s_cnt = s_head = s_tail = 0;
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

/* ==================== 关键帧 ==================== */

static bool request_idr(const char *reason)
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
    ESP_LOGI(TAG, "force IDR (%s)", reason);
    return true;
}

/* 标记"需要一个 IDR", 由喂帧循环在队列疏解后补发:
 * 队列/池满时立刻发大 IDR 只会把链路压得更死, 等连续成功推出 2 帧后再发。 */
static void mark_idr_pending(const char *reason)
{
    s_idr_pending = true;
    snprintf(s_idr_reason, sizeof(s_idr_reason), "%s", reason ? reason : "pending");
}

static void maybe_fire_pending_idr(void)
{
    if (!s_idr_pending || s_ok_streak < 2) {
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
        reset_pool_and_queue();
    }
    /* 新会话首帧 IDR 必须绕开 KEYFRAME_REQ_MIN_MS 限频:
     * 切换传输模式时 (P2P<->中继) 上一条会话的 PLI 可能刚触发过 IDR,
     * 不清零就会让浏览器干等到自己发 PLI (实测 +1.5s 才出首帧)。
     * ⚠️ 但如果 set_active(true) 刚刚请求过 (同一次 CONNECTED 里两者都会跑),
     * 就不能再请求一次 —— 一次请求已经是 2 个 IDR, 重复会额外多出 2 个。 */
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
        reset_pool_and_queue();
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
        .fps      = M2M_FPS,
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

    atomic_store(&st_bitrate, HD_BITRATE);
    ESP_LOGI(TAG, "init ok: %dx%d@%d bitrate=%d gop=%d qp=%d..%d pic=OUEV (direct, no /dev/video11)",
             s_ctx.width, s_ctx.height, M2M_FPS, HD_BITRATE, HD_GOP, HD_MIN_QP, HD_MAX_QP);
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
static bool feed_once(void)
{
    /* 计时起点放在最前: 任何前置调用 (maybe_fire_pending_idr) 的耗时都要可见 */
    int64_t feed_t0 = esp_timer_get_time();
    maybe_fire_pending_idr();

    struct v4l2_buffer cap = {0};
    cap.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    cap.memory = V4L2_MEMORY_MMAP;

    /* 1. 等采集帧 */
    if (ioctl(s_ctx.cap_fd, VIDIOC_DQBUF, &cap) != 0) {
        if (errno != EAGAIN) {
            ESP_LOGE(TAG, "cap DQBUF failed errno=%d", errno);
            return false;
        }
        /* 非阻塞模式下查不到帧: select 阻塞到下一帧 (25fps = 40ms 一拍)。
         * 超时取 30ms (< 帧间隔), 伪就绪/迟帧时能快速重试, 不至于一次超时就把整轮拉长。
         * ⚠️ ESP-IDF 的 VFS 不一定支持对新设备 fd 做 select (返回 -1/EINVAL),
         * 此时退化为 1ms 后重试, 仍远快于 10ms tick。 */
        fd_set rfs;
        FD_ZERO(&rfs);
        FD_SET(s_ctx.cap_fd, &rfs);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 30 * 1000 };
        if (select(s_ctx.cap_fd + 1, &rfs, NULL, NULL, &tv) <= 0) {
            esp_rom_delay_us(1000);
            return false;
        }
        if (ioctl(s_ctx.cap_fd, VIDIOC_DQBUF, &cap) != 0) {
            return false;
        }
    }

    int idx = cap.index;
    if (!s_ctx.started || idx < 0 || idx >= CAP_BUF_NUM || s_ctx.cap_buf[idx] == NULL) {
        ioctl(s_ctx.cap_fd, VIDIOC_QBUF, &cap);
        return true;
    }

    /* 2. DMA 写完 -> CPU/编码器读取前 invalidate cache (1080p 3.1MB, 本循环第二大开销) */
    int64_t ms0 = esp_timer_get_time();
    esp_cache_msync(s_ctx.cap_buf[idx], s_ctx.cap_len[idx], ESP_CACHE_MSYNC_FLAG_DIR_M2C);

    /* 3. 编码前跳帧 (preskip): 发送队列已满 -> 本帧不编码, 直接归还。
     * 编码后再丢帧会破坏参考链 (已编码帧不发送 -> 对端缺参考帧);
     * 编码前跳帧不产生新参考帧, 对解码链影响最小。
     * ⚠️ 此路径必须调用抓拍钩子: 无观看者时发送任务不消费, 队列长期为满,
     *    漏调钩子会导致"看过一次直播后 App 拍照永不出图"(docs/P4相册无照片 修复)。 */
    if (queue_is_full()) {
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
    /* 固定步进时间戳。
     * ⚠️⚠️ 单位必须与**本项目 esp_peer 预编译库**的约定一致: 该库把 RTP ts 乘 300
     *   (库内 300MHz 时钟 bug, 见 docs.md §26 与 v4l2_m2m.c 的 PTS 修正注释)。
     *   M2M 路径因此传的是"90kHz ÷ 300"单位的 pts: esp_timer_get_time()*3/10000,
     *   25fps 对应每帧步进 (1e6/25)*3/10000 = **12**, 而不是 90kHz 的 3600。
     *   2026-11-10 上板实测: 传 3600 会被库再乘 300 -> 每帧 12s,
     *   浏览器 fps=0.0 / 解码率 3% / 解码帧几乎不涨(设备侧却是 25fps 正常发送)。
     * ⚠️ 用固定步进而非真实时刻: 真实时刻会让帧间隔 39~43ms 抖动 -> 浏览器判
     *   "帧率不稳" 丢帧; 偏差超过 2 帧再重对齐, 避免长期漂移。 */
    {
        const uint32_t step = (uint32_t)((1000000u / (uint32_t)(M2M_FPS > 0 ? M2M_FPS : 25)) * 3u / 10000u);
        uint32_t now_pts = (uint32_t)(esp_timer_get_time() * 3 / 10000);
        if (s_pts_next == 0 ||
            (int32_t)(now_pts - s_pts_next) > (int32_t)(step * 2) ||
            (int32_t)(s_pts_next - now_pts) > (int32_t)(step * 2)) {
            s_pts_next = now_pts;
        }
        in.pts = s_pts_next;
        s_pts_next += step;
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
        /* IDR 请求: 编码完这一帧后把 GOP 恢复成正常值
         * (恢复动作本身会让下一帧再出一次 IDR, 见文件头说明) */
        s_gop_restore = false;
        esp_h264_enc_set_gop((esp_h264_enc_param_handle_t)s_ctx.param, HD_GOP);
    }
    if (s_enc_lock) {
        xSemaphoreGive(s_enc_lock);
    }
    int64_t enc_us = esp_timer_get_time() - t0;

    /* 4. 抓拍钩子: 编码已完成, 原始帧仍有效 (必须在 QBUF 归还前) */
    if (s_frame_hook) {
        s_frame_hook(s_ctx.cap_buf[idx], (size_t)s_ctx.cap_len[idx]);
    }

    /* 5. 立即归还采集缓冲 */
    ioctl(s_ctx.cap_fd, VIDIOC_QBUF, &cap);

    if (err != ESP_H264_ERR_OK) {
        static int64_t s_last_log;
        int64_t now = esp_timer_get_time();
        if (now - s_last_log > 1000000) {
            s_last_log = now;
            ESP_LOGW(TAG, "enc process err=%d (in=%u out_cap=%u)", (int)err,
                     (unsigned)in.raw_data.len, (unsigned)out.raw_data.len);
        }
        request_idr("enc error");
        s_ok_streak = 0;
        return true;
    }

    /* 6. 编码输出由 DMA 写入, CPU 读取前同步 */
    size_t out_len = out.length;
    if (out_len > s_ctx.enc_out_cap) {
        out_len = s_ctx.enc_out_cap;
    }
    /* 编码器偶发"本次无输出"(仍在内部缓冲): 不能把 0 长度帧塞进 RTP 链路 */
    if (out_len == 0) {
        s_ok_streak = 0;
        return true;
    }
    esp_cache_msync(s_ctx.enc_out, (out_len + 63) & ~(size_t)63, ESP_CACHE_MSYNC_FLAG_DIR_M2C);

    /* 7. 拷进发送池后入队 (编码输出缓冲单块复用, 必须先拷走) */
    if (out_len > SEND_BUF_SIZE) {
        static int64_t s_last_big_log;
        int64_t now = esp_timer_get_time();
        if (now - s_last_big_log > 2000000) {
            s_last_big_log = now;
            ESP_LOGW(TAG, "frame %u B > send block %u B, dropped (drop_big=%u)",
                     (unsigned)out_len, (unsigned)SEND_BUF_SIZE, (unsigned)atomic_load(&st_drop_big));
        }
        atomic_fetch_add(&st_drop_big, 1);
        if (s_active) {
            atomic_fetch_add(&s_drop_active, 1);
        }
        s_ok_streak = 0;
        return true;
    }
    int block = take_free_block();   /* 先占位再入队 */
    if (block < 0) {
        atomic_fetch_add(&st_drop_pool, 1);
        if (s_active) {
            atomic_fetch_add(&s_drop_active, 1);
        }
        s_ok_streak = 0;
        return true;
    }
    memcpy(s_send_buf[block], s_ctx.enc_out, out_len);
    if (frame_push(s_send_buf[block], (int)out_len, in.pts, block) != 0) {
        release_block(block);
        atomic_fetch_add(&st_drop_queue, 1);
        if (s_active) {
            atomic_fetch_add(&s_drop_active, 1);
        }
        s_ok_streak = 0;
        return true;
    }

    s_last_push_ok = esp_timer_get_time();
    if (s_ok_streak < 3) {
        s_ok_streak++;
    }
    maybe_fire_pending_idr();
    maybe_burst_idr();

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
                ESP_LOGI(TAG, "[stats 30s] fps=%.1f enc=%u (+%u) LAST=%u (+%u) "
                              "enc_ms=%.1f size=%u bitrate=%u IDR=%u "
                              "(qfull=%u poolfull=%u big=%u) msync=%lldus feed=%lldus",
                         fps, (unsigned)enc, (unsigned)enc_d, (unsigned)lost, (unsigned)lost_d,
                         (float)atomic_load(&st_enc_us) / 1000.0f,
                         (unsigned)atomic_load(&st_last_size),
                         (unsigned)atomic_load(&st_bitrate), (unsigned)atomic_load(&st_idr),
                         (unsigned)atomic_load(&st_drop_queue),
                         (unsigned)atomic_load(&st_drop_pool),
                         (unsigned)atomic_load(&st_drop_big),
                         (long long)(esp_timer_get_time() - ms0),
                         (long long)(esp_timer_get_time() - feed_t0));
            }
            s_stats_last_us = now;
            s_stats_last_enc = enc;
            s_stats_last_lost = lost;
        }
    }

    static uint32_t s_n;
    if (++s_n <= 5 || (s_n % 250) == 0) {
        ESP_LOGI(TAG, "frame #%u: %u B, %lld us, type=%d",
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
        bool progressed = feed_once();
        if (!s_ctx.started) {
            break;
        }
        /* 采集 DQBUF 是非阻塞的:
         * - 取到帧: 立即进入下一轮 (不加 sleep, 否则 25fps 的 40ms 节拍会被拉长到 20fps);
         * - 暂无帧: 无观看者时 100ms 降频省电, 有观看者时 10ms 重试。 */
        if (progressed) {
            taskYIELD();
        } else {
            vTaskDelay(pdMS_TO_TICKS(s_active ? 10 : 100));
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

    ESP_LOGI(TAG, "streaming started (%dx%d@%d, direct esp_h264)", s_ctx.width, s_ctx.height, M2M_FPS);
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

uint32_t v4l2_m2m_get_drop_active(void)
{
    return atomic_load(&s_drop_active);
}

int v4l2_m2m_get_bitrate(void)
{
    return (int)atomic_load(&st_bitrate);
}
