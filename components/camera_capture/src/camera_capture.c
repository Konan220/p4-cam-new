/**
 * @file camera_capture.c
 * @brief 抓拍: 视频帧 → 硬件 JPEG 编码 (/dev/video10) → 回调（实现见头文件注释）
 *
 * 数据流（在 v4l2_m2m 喂帧任务内, 与 H.264 编码并行）:
 *   /dev/video0 raw 帧 (OUEV YUV420)
 *     → 经 esp_webrtc 帧钩子进入本模块
 *     → USERPTR 喂 /dev/video10 (HW JPEG ENC M2M)
 *     → DQBUF 得到 JPEG → 回调（保存/上报） → 归还两侧 buffer
 *
 * 说明:
 *   - 懒初始化: 首次抓拍时 open/S_FMT/REQBUFS/STREAMON (~几十 ms, 一次性)
 *   - 失败冷却: 初始化失败后 5s 内不再重试（避免每帧刷屏/反复占用）
 *   - 输入输出均按 cache 行同步 (esp_cache_msync), 与 v4l2_m2m 同款处理
 */
#include <string.h>
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_cache.h"
#include "linux/videodev2.h"
#include "esp_video_device.h"
#include "v4l2_m2m.h"
#include "camera_capture.h"
#include "photo_store.h"

#define TAG "CAPTURE"

#define CAP_DEV           ESP_VIDEO_JPEG_DEVICE_NAME   /* /dev/video10 */
#define CAP_BUF_NUM       2                            /* capture(JPEG) MMAP 缓冲数 */
#define CAP_QUALITY       80                           /* JPEG 压缩质量 (1-100) */
#define CAP_MAX_PENDING   2                            /* 最多排队的抓拍请求数 */
#define CAP_RETRY_MAX     200                          /* DQBUF 重试: 200 x 5ms = 1s 上限 */
#define CAP_RETRY_MS      5
#define CAP_FAIL_COOLDOWN_US (5 * 1000 * 1000)         /* 初始化失败冷却 5s */

/* 输入 YUV420 (OUEV) 期望大小: 1920x1080x1.5 = 3110400 */
#define CAP_YUV_SIZE      ((size_t)M2M_WIDTH * M2M_HEIGHT * 3 / 2)

typedef enum {
    CAP_STATE_IDLE = 0,     /* 未初始化（首次抓拍时初始化） */
    CAP_STATE_READY,        /* 设备就绪 */
    CAP_STATE_FAIL,         /* 初始化失败（冷却后允许重试） */
} cap_state_t;

static cap_state_t s_state = CAP_STATE_IDLE;
static int64_t     s_fail_ts = 0;          /* 失败时刻 (us) */
static int         s_fd = -1;
static uint8_t    *s_cap_buf[CAP_BUF_NUM];
static uint32_t    s_cap_len[CAP_BUF_NUM];
static camera_capture_cb_t s_cb = NULL;

/* 抓拍请求计数（UART 任务 → 喂帧任务, 临界区保护） */
static portMUX_TYPE s_pending_lock = portMUX_INITIALIZER_UNLOCKED;
static int          s_pending = 0;

/* 场景标签（2026-11-26）: cat=猫咪照片（默认）/ bin=便仓照片。
 * 每个入队作业带一份, 出队时快照到 s_cur_scene；抓拍回调（photo_store）
 * 在同一任务上下文同步读取，不会受后续请求影响。 */
#define CAP_SCENE_LEN   8
static char s_scene_q[CAP_MAX_PENDING][CAP_SCENE_LEN];
static int  s_scene_head = 0;
static int  s_scene_count = 0;
static char s_burst_scene[CAP_SCENE_LEN] = "cat";
static char s_cur_scene[CAP_SCENE_LEN] = "cat";

const char *camera_capture_current_scene(void)
{
    return s_cur_scene;
}

/* 入队/出队场景标签（调用方需持 s_pending_lock） */
static void scene_push_locked(const char *scene)
{
    if (s_scene_count >= CAP_MAX_PENDING) {
        return;
    }
    int tail = (s_scene_head + s_scene_count) % CAP_MAX_PENDING;
    snprintf(s_scene_q[tail], CAP_SCENE_LEN, "%s", (scene && scene[0]) ? scene : "cat");
    s_scene_count++;
}

static void scene_pop_locked(void)
{
    if (s_scene_count <= 0) {
        return;
    }
    snprintf(s_cur_scene, CAP_SCENE_LEN, "%s", s_scene_q[s_scene_head]);
    s_scene_head = (s_scene_head + 1) % CAP_MAX_PENDING;
    s_scene_count--;
}

static void scene_reset_locked(void)
{
    s_scene_head = 0;
    s_scene_count = 0;
}

/* 连拍（burst, 2026-09 需求）: 一次拍照命令抓 N 张（间隔 interval, 每张取当时最新帧）
 * 首张立即; 后续在喂帧回调里按时间点入队（与手动请求共用 s_pending 队列）;
 * 观看者出现/设备异常 → 中止剩余张数 */
static int      s_burst_left = 0;          /* 剩余张数（0=无连拍） */
static int64_t  s_burst_next_us = 0;       /* 下一张允许入队的时间 */
static uint32_t s_burst_interval_us = 0;   /* 张间隔 */

void camera_capture_init(void)
{
    /* 帧来源: 复用 v4l2_m2m 的原始帧（在 raw 缓冲归还前回调） */
    v4l2_m2m_set_frame_hook(camera_capture_on_frame);
    /* 默认抓拍消费端: SPIFFS 保存 + MQTT 事件上报（可用 set_callback 覆盖） */
    photo_store_init();
    ESP_LOGI(TAG, "camera_capture ready (frame hook + photo store registered)");
}

void camera_capture_set_callback(camera_capture_cb_t cb)
{
    s_cb = cb;
}

bool camera_capture_request(void)
{
    /* 有观看者（正在看视频）→ 丢弃请求: 抓拍帧编码 ~50ms 会占用视频链路, 观看时不抓拍 */
    if (v4l2_m2m_has_viewer()) {
        ESP_LOGI(TAG, "观看视频中, 丢弃抓拍请求");
        return false;
    }

    bool ok = false;
    portENTER_CRITICAL(&s_pending_lock);
    if (s_pending < CAP_MAX_PENDING) {
        s_pending++;
        scene_push_locked("cat");
        ok = true;
    }
    portEXIT_CRITICAL(&s_pending_lock);
    return ok;
}

bool camera_capture_burst(int count, uint32_t interval_ms)
{
    return camera_capture_burst_scene(count, interval_ms, "cat");
}

bool camera_capture_burst_scene(int count, uint32_t interval_ms, const char *scene)
{
    if (count <= 0) {
        return false;
    }
    if (v4l2_m2m_has_viewer()) {
        ESP_LOGI(TAG, "观看视频中, 丢弃连拍请求 ×%d", count);
        return false;
    }
    portENTER_CRITICAL(&s_pending_lock);
    s_burst_left = count;
    s_burst_interval_us = interval_ms * 1000;
    s_burst_next_us = esp_timer_get_time();   /* 首张立即（下一帧） */
    snprintf(s_burst_scene, sizeof(s_burst_scene), "%s",
             (scene && scene[0]) ? scene : "cat");
    char scene_log[CAP_SCENE_LEN];
    snprintf(scene_log, sizeof(scene_log), "%s", s_burst_scene);
    portEXIT_CRITICAL(&s_pending_lock);
    ESP_LOGI(TAG, "连拍受理: %d 张, 间隔 %u ms, scene=%s (每张取最新帧)",
             count, (unsigned)interval_ms, scene_log);
    return true;
}

/* ==================== 设备初始化（懒, 一次性） ==================== */

static void cap_set_quality(int fd, int quality)
{
    struct v4l2_ext_controls ctrls = {0};
    struct v4l2_ext_control ctrl[1] = {0};
    ctrls.ctrl_class = V4L2_CID_JPEG_CLASS;
    ctrls.count = 1;
    ctrls.controls = ctrl;
    ctrl[0].id = V4L2_CID_JPEG_COMPRESSION_QUALITY;
    ctrl[0].value = quality;
    if (ioctl(fd, VIDIOC_S_EXT_CTRLS, &ctrls) != 0) {
        ESP_LOGW(TAG, "set JPEG quality=%d failed errno=%d", quality, errno);
    }
}

static int cap_dev_init(void)
{
    struct v4l2_capability cap;
    struct v4l2_format fmt;
    struct v4l2_requestbuffers req;
    struct v4l2_buffer buf;
    int type;

    s_fd = open(CAP_DEV, O_RDWR);
    if (s_fd < 0) {
        ESP_LOGE(TAG, "open %s failed errno=%d (need CONFIG_ESP_VIDEO_ENABLE_HW_JPEG_ENC_VIDEO_DEVICE=y)",
                 CAP_DEV, errno);
        return -1;
    }
    if (ioctl(s_fd, VIDIOC_QUERYCAP, &cap) != 0) {
        ESP_LOGE(TAG, "QUERYCAP %s failed errno=%d", CAP_DEV, errno);
        goto fail;
    }
    ESP_LOGI(TAG, "jpeg: driver=%s card=%s caps=0x%x", cap.driver, cap.card, cap.capabilities);

    /* --- 1. OUTPUT 流（输入 raw）: YUV420(OUEV, 与摄像头帧同布局), USERPTR ---
     * S_FMT 时驱动自动把子采样选为 YUV420（jpeg_get_input_format_from_v4l2） */
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    fmt.fmt.pix.width = M2M_WIDTH;
    fmt.fmt.pix.height = M2M_HEIGHT;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
    if (ioctl(s_fd, VIDIOC_S_FMT, &fmt) != 0) {
        ESP_LOGE(TAG, "JPEG OUTPUT S_FMT failed errno=%d", errno);
        goto fail;
    }

    memset(&req, 0, sizeof(req));
    req.count = 1;
    req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    req.memory = V4L2_MEMORY_USERPTR;
    if (ioctl(s_fd, VIDIOC_REQBUFS, &req) != 0) {
        ESP_LOGE(TAG, "JPEG OUTPUT REQBUFS failed errno=%d", errno);
        goto fail;
    }

    /* --- 2. CAPTURE 流（输出 JPEG）: MMAP --- */
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = M2M_WIDTH;
    fmt.fmt.pix.height = M2M_HEIGHT;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_JPEG;
    /* 压缩输出上限 0.75 x W x H = 1.5MB（JPEG q80 实际约 200-500KB, 足够） */
    fmt.fmt.pix.sizeimage = M2M_WIDTH * M2M_HEIGHT * 3 / 4;
    if (ioctl(s_fd, VIDIOC_S_FMT, &fmt) != 0) {
        ESP_LOGE(TAG, "JPEG CAPTURE S_FMT failed errno=%d", errno);
        goto fail;
    }
    ESP_LOGI(TAG, "jpeg cap fmt: %ux%u sizeimage=%u", fmt.fmt.pix.width, fmt.fmt.pix.height, fmt.fmt.pix.sizeimage);

    memset(&req, 0, sizeof(req));
    req.count = CAP_BUF_NUM;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(s_fd, VIDIOC_REQBUFS, &req) != 0) {
        ESP_LOGE(TAG, "JPEG CAPTURE REQBUFS failed errno=%d", errno);
        goto fail;
    }
    for (int i = 0; i < CAP_BUF_NUM; i++) {
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(s_fd, VIDIOC_QUERYBUF, &buf) != 0) {
            ESP_LOGE(TAG, "JPEG QUERYBUF[%d] failed errno=%d", i, errno);
            goto fail;
        }
        s_cap_buf[i] = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, s_fd, buf.m.offset);
        if (s_cap_buf[i] == MAP_FAILED) {
            ESP_LOGE(TAG, "JPEG mmap[%d] failed errno=%d", i, errno);
            goto fail;
        }
        s_cap_len[i] = buf.length;
        if (ioctl(s_fd, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG, "JPEG QBUF[%d] failed errno=%d", i, errno);
            goto fail;
        }
    }

    /* --- 3. 质量 + STREAMON --- */
    cap_set_quality(s_fd, CAP_QUALITY);

    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(s_fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "JPEG CAPTURE STREAMON failed errno=%d", errno);
        goto fail;
    }
    type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    if (ioctl(s_fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "JPEG OUTPUT STREAMON failed errno=%d", errno);
        goto fail;
    }

    ESP_LOGI(TAG, "snapshot ready: %s %dx%d q=%d", CAP_DEV, M2M_WIDTH, M2M_HEIGHT, CAP_QUALITY);
    return 0;

fail:
    close(s_fd);
    s_fd = -1;
    return -1;
}

/* ==================== 抓拍一帧（喂帧任务上下文） ==================== */

static void cap_encode_one(const uint8_t *yuv, size_t len)
{
    struct v4l2_buffer out = {0};
    struct v4l2_buffer cap = {0};
    struct v4l2_buffer dq = {0};
    int64_t t0 = esp_timer_get_time();
    int retry;

    /* 输入同步（摄像头/CPU 写 → JPEG 硬件 DMA 读） */
    esp_cache_msync((void *)yuv, len, ESP_CACHE_MSYNC_FLAG_DIR_M2C);

    /* 喂帧 (USERPTR 指向当前 raw 帧, 编码完成前不归还 raw buffer) */
    out.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    out.memory = V4L2_MEMORY_USERPTR;
    out.index = 0;
    out.m.userptr = (unsigned long)yuv;
    out.length = (uint32_t)len;
    if (ioctl(s_fd, VIDIOC_QBUF, &out) != 0) {
        ESP_LOGE(TAG, "JPEG OUTPUT QBUF failed errno=%d", errno);
        return;
    }

    /* 等硬件编码完成（~50ms; EAGAIN 则轮询, 1s 超时保护） */
    cap.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    cap.memory = V4L2_MEMORY_MMAP;
    for (retry = 0; ioctl(s_fd, VIDIOC_DQBUF, &cap) != 0; retry++) {
        if (errno != EAGAIN || retry > CAP_RETRY_MAX) {
            ESP_LOGE(TAG, "JPEG CAPTURE DQBUF failed errno=%d", errno);
            /* 归还 output 槽后放弃 */
            dq.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
            dq.memory = V4L2_MEMORY_USERPTR;
            dq.index = 0;
            ioctl(s_fd, VIDIOC_DQBUF, &dq);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(CAP_RETRY_MS));
    }

    /* 结果同步: JPEG 输出 = [CPU 写的头部(SOI/APP0/DQT/SOF0/SOS, 由 IDF 驱动写入
     * 并补齐到 cache 行对齐)] + [DMA 写的熵数据].
     * ⚠️ 只做 M2C(invalidate) 会把"CPU 写但尚未写回 PSRAM 的头部脏行"直接作废,
     * 读出来是 PSRAM 旧残留 -> 头不是 FF D8 而尾部 DMA 数据正常 (2026-02 实测).
     * C2M|INVALIDATE = 先 writeback 脏行(头部落 PSRAM) 再 invalidate(重取 DMA 新数据),
     * 一次调用两者兼顾. 对齐按实际 cache line size (P4 上为 64B). */
    {
        size_t cl = esp_cache_get_line_size_by_addr((void *)s_cap_buf[cap.index]);
        if (cl == 0) {
            cl = 64;
        }
        uintptr_t base = (uintptr_t)s_cap_buf[cap.index];
        uintptr_t aligned = base & ~(uintptr_t)(cl - 1);
        size_t sync_len = (size_t)cap.bytesused + (size_t)(base - aligned);
        sync_len = (sync_len + (cl - 1)) & ~(size_t)(cl - 1);
        if (sync_len > s_cap_len[cap.index]) {
            sync_len = s_cap_len[cap.index];
        }
        esp_err_t sret = esp_cache_msync((void *)aligned, sync_len,
                                         ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
        if (sret != ESP_OK) {
            ESP_LOGW(TAG, "snapshot msync failed: 0x%x", sret);
        }
    }

    if (s_cb && cap.bytesused > 0) {
        s_cb(s_cap_buf[cap.index], (size_t)cap.bytesused);
    }
    ESP_LOGI(TAG, "snapshot jpeg: %u bytes, %lld ms, scene=%s", (unsigned)cap.bytesused,
             (long long)((esp_timer_get_time() - t0) / 1000), s_cur_scene);

    /* 归还 capture buffer（回调已返回, 数据不再被引用） */
    {
        struct v4l2_buffer q = {0};
        q.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        q.memory = V4L2_MEMORY_MMAP;
        q.index = cap.index;
        ioctl(s_fd, VIDIOC_QBUF, &q);
    }

    /* 归还 output 槽 */
    dq.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    dq.memory = V4L2_MEMORY_USERPTR;
    dq.index = 0;
    ioctl(s_fd, VIDIOC_DQBUF, &dq);
}

void camera_capture_on_frame(const uint8_t *yuv, size_t len)
{
    int pending;

    /* 连拍调度: 到点把下一张加入排队（与手动请求共用队列; 首张立即） */
    portENTER_CRITICAL(&s_pending_lock);
    if (s_burst_left > 0 && esp_timer_get_time() >= s_burst_next_us &&
        s_pending < CAP_MAX_PENDING) {
        s_pending++;
        scene_push_locked(s_burst_scene);
        s_burst_left--;
        s_burst_next_us = esp_timer_get_time() + s_burst_interval_us;
    }
    pending = s_pending;
    portEXIT_CRITICAL(&s_pending_lock);
    if (pending <= 0) {
        return;
    }

    /* 有观看者 → 丢弃排队请求（覆盖"请求后恰好开始观看"的窗口） */
    if (v4l2_m2m_has_viewer()) {
        portENTER_CRITICAL(&s_pending_lock);
        s_pending = 0;
        s_burst_left = 0;                     /* 连拍中止（观看中不打扰视频链路） */
        scene_reset_locked();
        portEXIT_CRITICAL(&s_pending_lock);
        ESP_LOGI(TAG, "观看视频中, 丢弃排队抓拍 ×%d", pending);
        return;
    }

    /* 懒初始化（失败冷却 5s, 冷却期内丢弃请求） */
    if (s_state != CAP_STATE_READY) {
        if (s_state == CAP_STATE_FAIL && (esp_timer_get_time() - s_fail_ts) < CAP_FAIL_COOLDOWN_US) {
            return;
        }
        if (cap_dev_init() != 0) {
            s_state = CAP_STATE_FAIL;
            s_fail_ts = esp_timer_get_time();
            /* 丢弃排队请求（设备不可用）; 连拍一并中止 */
            portENTER_CRITICAL(&s_pending_lock);
            s_pending = 0;
            s_burst_left = 0;
            scene_reset_locked();
            portEXIT_CRITICAL(&s_pending_lock);
            return;
        }
        s_state = CAP_STATE_READY;
    }

    /* 输入帧合法性（YUV420 OUEV 期望大小） */
    if (yuv == NULL || len < CAP_YUV_SIZE) {
        ESP_LOGW(TAG, "frame too small (%u < %u), skip", (unsigned)len, (unsigned)CAP_YUV_SIZE);
        portENTER_CRITICAL(&s_pending_lock);
        s_pending = 0;
        scene_reset_locked();
        portEXIT_CRITICAL(&s_pending_lock);
        return;
    }

    /* 消费一个请求并抓拍（len 传精确 YUV 大小, 驱动按 W*H*1.5 读取） */
    portENTER_CRITICAL(&s_pending_lock);
    s_pending--;
    scene_pop_locked();                       /* 本张场景 → s_cur_scene（回调同步读取） */
    portEXIT_CRITICAL(&s_pending_lock);

    cap_encode_one(yuv, CAP_YUV_SIZE);
}
