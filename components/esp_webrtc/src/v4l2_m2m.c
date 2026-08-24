/**
 * @file v4l2_m2m.c
 * @brief B 方案: V4L2 M2M H.264 硬件编码 (esp32p4_rtsp_demo 方式)
 *
 *   /dev/video0 (MIPI CSI raw) -> /dev/video11 (H.264 M2M) -> H.264 帧
 *
 * 与 esp_capture 内部编码器不同, 此模块直接用 V4L2 M2M 设备编码,
 * 通过 V4L2 控件 (VIDIOC_S_EXT_CTRLS) 配置 QP/GOP/码率.
 *
 * 使用前提: esp_video_init() 已完成 (摄像头/ISP 就绪, /dev/video0 存在),
 *           且 CONFIG_ESP_VIDEO_ENABLE_HW_H264_VIDEO_DEVICE=y (/dev/video11 存在).
 *
 * 线程模型: 同步单帧 (get_frame 阻塞 -> 发送 -> put_frame 归还).
 *           编码器硬件异步工作, QBUF 后硬件编码, DQBUF 等待结果.
 */
#include <string.h>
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
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "linux/videodev2.h"
#include "esp_video_device.h"
#include "v4l2_m2m.h"

#define TAG "M2M"

#define M2M_CAM_DEV  ESP_VIDEO_MIPI_CSI_DEVICE_NAME   /* /dev/video0 */
#define M2M_ENC_DEV  ESP_VIDEO_H264_DEVICE_NAME       /* /dev/video11 */

#define CAP_BUF_NUM  2    /* /dev/video0 MMAP buffer 数 */
#define ENC_BUF_NUM  4    /* /dev/video11 编码输出 buffer 数: 发送持1 + 队列2 + 喂帧持1 = 4,
                           * 必须 >= 4 否则驱动 "no valid buffer" (实测死锁) */

/* 帧队列: 喂帧任务(编码器) -> 发送任务, 零拷贝指针交接.
 * ⚠️ 深度必须 < ENC_BUF_NUM: 喂帧任务持 1 + 队列 N <= 3 个 enc 捕获缓冲,
 * 否则编码器无空闲输出缓冲 -> "no valid buffer" 死锁 (连接后发送变慢实测触发). */
#define M2M_FRAME_Q   2

typedef struct {
    uint8_t *data;
    int      size;
    uint32_t pts;
    int      block;     /* 发送缓冲池块号 (put_frame 释放用) */
} m2m_frame_t;

/* 发送缓冲池: 喂帧任务把 H.264 帧 memcpy 出来 (16.7KB, 可忽略) 后立即归还
 * 驱动缓冲 -> 编码器永远有空闲输出缓冲, 杜绝 "no valid buffer" 死锁. */
/* 发送池 3 块: 网络瞬态 (NACK/重传/AP 抖动) 时帧有缓冲, 不掉帧不降fps (稳定优先).
 * ⚠️ 实测 5 块/队列 4 导致未连接喂帧掉到 17fps, 回退 3 块/队列 2 (验证过 25fps). */
#define M2M_SEND_BUF  3
static uint8_t *s_send_buf[M2M_SEND_BUF];
static bool     s_send_use[M2M_SEND_BUF];   /* true = 队列中或发送任务持有 */
#define M2M_SEND_BUF_SIZE (256 * 1024)      /* 单块大小 (1080p IDR 最大 ~100KB) */

/* ==================== 临时诊断: 传感器测试图像 ====================
 * SC2336 测试图像输出 (绕过像素阵列, 传感器直接 MIPI 发彩条).
 * 用途: 判断模组 MIPI/时钟是否工作.
 *   出帧   = 模组 MIPI/时钟/CSI/ISP 全好, 像素阵列坏 -> 模组损坏.
 *   不出帧 = 模组时钟或 MIPI 输出坏 -> 模组损坏.
 * 诊断完成后改回 0. */
#define M2M_DIAG_TEST_PATTERN  0   /* MIPI 链路已通 (CLK± 接反修复), 恢复正常摄像头画面 */

/* ==================== 合成彩条模式 ====================
 * 绕过已损坏的 MIPI-CSI D-PHY (VDD_MIPI_DPHY 曾接 3.3V 击穿):
 * 不读 /dev/video0, CPU 生成 YUV420 彩条直接喂 H.264 编码器,
 * 用于验证/开发 WebRTC -> 浏览器 全链路. 摄像头修好后改回 0. */
#define M2M_SYNTH_BARS          0   /* 新 P4 芯片已换, 恢复真实摄像头 */

#ifndef V4L2_CID_TEST_PATTERN
#define V4L2_CID_TEST_PATTERN (V4L2_CID_IMAGE_PROC_CLASS_BASE + 3)
#endif

typedef struct {
    int       cap_fd;
    int       enc_fd;
    uint8_t  *cap_buf[CAP_BUF_NUM];
    uint32_t  cap_len[CAP_BUF_NUM];
    uint8_t  *enc_buf[ENC_BUF_NUM];
    uint32_t  enc_len[ENC_BUF_NUM];
    bool      started;
    int       cur_cap_idx;   /* get_frame 占用中的 cap 索引 */
    int       cur_enc_idx;   /* get_frame 取得的 enc 索引 */
} m2m_t;

static m2m_t s_m2m;

/* ==================== 帧队列 (喂帧任务 -> 发送任务) ==================== */
static m2m_frame_t      s_frames[M2M_FRAME_Q];
static int              s_frame_head = 0, s_frame_tail = 0, s_frame_cnt = 0;
static SemaphoreHandle_t s_m2m_mutex = NULL;
static TaskHandle_t     s_feeder_task = NULL;
#define FORCE_IDR_MS  (60)    /* I_PERIOD=1 持续 60ms: 覆盖 1-2 帧, 足够出 1 个 IDR 即恢复 */
static int64_t          s_force_idr_until = 0;   /* 强制 IDR 到期时刻 (esp_timer us) */
static int64_t          s_force_cooldown = 0;    /* 丢帧触发 IDR 的冷却期 (esp_timer us) */
static int64_t          s_last_push_ok = 0;      /* 最近一次帧入队成功时刻 (esp_timer us), 池自愈用 */

/* ==================== 快速出图模式 ==================== */
/* 连接后到首帧真正发出前: I_PERIOD=1(每帧IDR) + MAX_QP 抬高(首帧体积小).
 * 解决: esp_peer 首次 send 被 agent 收尾期阻塞 2.8~5s, 期间强制 IDR(60ms 窗口)早已
 * 过期且生成的 IDR 被丢, 阻塞解除后发的是 P 帧 -> 浏览器等下一个 GOP 边界(最多 1.2s)
 * + 大 IDR 弱网传输 -> 出图慢. 开启后无论阻塞多久, 发出的第一帧必是小 IDR。
 * (函数实现在 set_enc_control 之后) */
#define FAST_START_MAX_QP  42   /* 首帧 IDR 用较高 QP(低质量) 缩小体积, 出图后立即恢复 */
static bool s_fast_start = false;

/* 是否有观看者 (peer 已连接): 空闲时降低喂帧频率省电 + 抑制无意义强制 IDR/自愈循环 */
static bool s_active = true;

/* 编码器活跃状态开关 (见头文件注释) */
void v4l2_m2m_set_active(bool on)
{
    s_active = on;
    if (on && s_m2m.started) {
        /* 新连接: 清空可能积压的僵尸帧, 让发送任务立即取到新帧 */
        if (s_m2m_mutex && xSemaphoreTake(s_m2m_mutex, 50 / portTICK_PERIOD_MS) == pdTRUE) {
            for (int i = 0; i < M2M_SEND_BUF; i++) {
                s_send_use[i] = false;
            }
            s_frame_cnt = 0;
            s_frame_head = 0;
            s_frame_tail = 0;
            xSemaphoreGive(s_m2m_mutex);
        }
        s_last_push_ok = esp_timer_get_time();
        ESP_LOGI(TAG, "encoder active (full rate)");
    } else if (!on) {
        ESP_LOGI(TAG, "encoder idle (low rate)");
    }
}

static int m2m_frame_push(uint8_t *data, int size, uint32_t pts, int block)
{
    int ret = -1;
    if (s_m2m_mutex && xSemaphoreTake(s_m2m_mutex, 50 / portTICK_PERIOD_MS) == pdTRUE) {
        if (s_frame_cnt < M2M_FRAME_Q) {
            s_frames[s_frame_tail] = (m2m_frame_t){ data, size, pts, block };
            s_frame_tail = (s_frame_tail + 1) % M2M_FRAME_Q;
            s_frame_cnt++;
            ret = 0;
        }
        xSemaphoreGive(s_m2m_mutex);
    }
    return ret;
}

#if !M2M_SYNTH_BARS
static void m2m_feeder_task(void *arg);   /* 喂帧任务 (定义在取帧函数之后) */
#endif

/* ==================== 编码器控件 ==================== */
static void set_enc_control(int fd, uint32_t id, int value)
{
    struct v4l2_ext_controls ctrls = {0};
    struct v4l2_ext_control ctrl[1] = {0};
    ctrls.ctrl_class = V4L2_CTRL_CLASS_MPEG;
    ctrls.count = 1;
    ctrls.controls = ctrl;
    ctrl[0].id = id;
    ctrl[0].value = value;
    if (ioctl(fd, VIDIOC_S_EXT_CTRLS, &ctrls) != 0) {
        ESP_LOGW(TAG, "set ctrl 0x%x=%d failed errno=%d", id, value, errno);
    } else {
        /* 控件设置成功是高频动作(fast_start/force IDR 切换), 降为 DEBUG */
        ESP_LOGD(TAG, "set ctrl 0x%x=%d ok", id, value);
    }
}

/* 快速出图模式开关 (见上方定义区注释) */
void v4l2_m2m_fast_start(bool on)
{
    if (s_m2m.enc_fd < 0) {
        return;
    }
    if (on && !s_fast_start) {
        s_fast_start = true;
        set_enc_control(s_m2m.enc_fd, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, 1);
        set_enc_control(s_m2m.enc_fd, V4L2_CID_MPEG_VIDEO_H264_MAX_QP, FAST_START_MAX_QP);
        ESP_LOGI(TAG, "fast_start ON (IDR/frame, MAX_QP=%d)", FAST_START_MAX_QP);
    } else if (!on && s_fast_start) {
        s_fast_start = false;
        set_enc_control(s_m2m.enc_fd, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, M2M_I_PERIOD);
        set_enc_control(s_m2m.enc_fd, V4L2_CID_MPEG_VIDEO_H264_MAX_QP, M2M_MAX_QP);
        ESP_LOGI(TAG, "fast_start OFF (I_PERIOD=%d, MAX_QP=%d)", M2M_I_PERIOD, M2M_MAX_QP);
    }
}

/* ==================== 合成彩条生成器 ==================== */
#if M2M_SYNTH_BARS
/* ⚠️ esp_h264 编码器把 V4L2_PIX_FMT_YUV420 映射为 ESP_H264_RAW_FMT_O_UYY_E_VYY
 * (OUEV 半打包: 每 2 像素 3 字节 [C,Y,Y], 偶数行 C=U, 奇数行 C=V).
 * 喂平面 I420 会乱码! 必须按 OUEV 布局生成.
 * 1080p 红/绿/蓝三色竖条 + 4px 移动白线; 静态底图 memcpy, 每帧开销极小. */
static void synth_bars_fill(uint8_t *buf, int w, int h, uint32_t frame_no)
{
    (void)frame_no;
    static uint8_t *s_base = NULL;
    static int s_line_x = -1;
    const int row_bytes = w * 3 / 2;

    if (s_base == NULL) {
        s_base = heap_caps_malloc((size_t)w * h * 3 / 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_base == NULL) {
            return;
        }
        /* R/G/B YUV 值: 红(76,84,255) 绿(150,44,21) 蓝(29,255,107), 各 1/3 宽 */
        static const uint8_t cY[3] = { 76, 150, 29 };
        static const uint8_t cU[3] = { 84, 44, 255 };
        static const uint8_t cV[3] = { 255, 21, 107 };
        const int third = w / 3;
        for (int y = 0; y < h; y++) {
            uint8_t *row = s_base + y * row_bytes;
            const int is_u_row = ((y & 1) == 0);
            for (int x2 = 0; x2 < w / 2; x2++) {
                int b = (x2 * 2) / third;
                if (b > 2) {
                    b = 2;
                }
                row[x2 * 3 + 0] = is_u_row ? cU[b] : cV[b];
                row[x2 * 3 + 1] = cY[b];
                row[x2 * 3 + 2] = cY[b];
            }
        }
        ESP_LOGI(TAG, "synth bars base built: %dx%d OUEV RGB", w, h);
    }

    if (s_line_x < 0) {
        /* 首帧: 整帧拷贝底图 (仅一次) */
        memcpy(buf, s_base, (size_t)w * h * 3 / 2);
        s_line_x = 0;
    } else {
        /* 原地更新: 只恢复上一帧白线 4 列的底图内容 (不整帧 memcpy, 省 ~50ms) */
        for (int y = 0; y < h; y++) {
            uint8_t *row = buf + y * row_bytes;
            const uint8_t *brow = s_base + y * row_bytes;
            for (int d = 0; d < 4; d++) {
                int x = s_line_x + d;
                if (x >= w) {
                    break;
                }
                int idx = (x / 2) * 3 + 1 + (x & 1);
                row[idx] = brow[idx];
            }
        }
        s_line_x += 12;
        if (s_line_x >= w) {
            s_line_x = 0;
        }
    }

    /* 画新 4px 白线 (每帧右移 12px, 证明实时) */
    for (int y = 0; y < h; y++) {
        uint8_t *row = buf + y * row_bytes;
        for (int d = 0; d < 4; d++) {
            int x = s_line_x + d;
            if (x >= w) {
                break;
            }
            row[(x / 2) * 3 + 1 + (x & 1)] = 255;
        }
    }
}
#endif /* M2M_SYNTH_BARS */

/* ==================== 初始化 ==================== */
int v4l2_m2m_init(void)
{
    struct v4l2_capability cap;

    memset(&s_m2m, 0, sizeof(s_m2m));
    s_m2m.cap_fd = -1;
    s_m2m.enc_fd = -1;

#if !M2M_SYNTH_BARS
    /* 1. 打开摄像头捕获设备 (非阻塞: DQBUF 无帧时返回 EAGAIN 可诊断, 不卡死发送任务) */
    s_m2m.cap_fd = open(M2M_CAM_DEV, O_RDONLY | O_NONBLOCK);
    if (s_m2m.cap_fd < 0) {
        ESP_LOGE(TAG, "open %s failed errno=%d", M2M_CAM_DEV, errno);
        return -1;
    }
    if (ioctl(s_m2m.cap_fd, VIDIOC_QUERYCAP, &cap) != 0) {
        ESP_LOGE(TAG, "QUERYCAP %s failed errno=%d", M2M_CAM_DEV, errno);
        goto fail;
    }
    ESP_LOGI(TAG, "cam: driver=%s card=%s caps=0x%x", cap.driver, cap.card, cap.capabilities);
#else
    ESP_LOGI(TAG, "cam: SKIPPED (M2M_SYNTH_BARS=1, camera bypassed)");
#endif

#if M2M_DIAG_TEST_PATTERN
    /* 临时诊断: 开传感器测试图像 (V4L2_CID_TEST_PATTERN -> sc2336_set_test_pattern).
     * 必须走 VIDIOC_S_EXT_CTRLS (esp_video 不支持 legacy VIDIOC_S_CTRL, 返回 EINVAL) */
    {
        struct v4l2_ext_controls controls = {0};
        struct v4l2_ext_control ctrl = {0};
        controls.ctrl_class = V4L2_CID_USER_CLASS;
        controls.count = 1;
        controls.controls = &ctrl;
        ctrl.id = V4L2_CID_TEST_PATTERN;
        ctrl.value = 1;
        if (ioctl(s_m2m.cap_fd, VIDIOC_S_EXT_CTRLS, &controls) == 0) {
            ESP_LOGW(TAG, "DIAG: sensor TEST PATTERN enabled (M2M_DIAG_TEST_PATTERN=1)");
        } else {
            ESP_LOGE(TAG, "DIAG: TEST PATTERN enable failed errno=%d", errno);
        }
    }
#endif

    /* 2. 打开 H.264 编码设备 */
    s_m2m.enc_fd = open(M2M_ENC_DEV, O_RDONLY);
    if (s_m2m.enc_fd < 0) {
        ESP_LOGE(TAG, "open %s failed errno=%d (need CONFIG_ESP_VIDEO_ENABLE_HW_H264_VIDEO_DEVICE=y)",
                 M2M_ENC_DEV, errno);
        goto fail;
    }
    if (ioctl(s_m2m.enc_fd, VIDIOC_QUERYCAP, &cap) != 0) {
        ESP_LOGE(TAG, "QUERYCAP %s failed errno=%d", M2M_ENC_DEV, errno);
        goto fail;
    }
    ESP_LOGI(TAG, "enc: driver=%s card=%s caps=0x%x", cap.driver, cap.card, cap.capabilities);

    /* 3. 设置编码器控件 (QP/GOP/码率) */
    set_enc_control(s_m2m.enc_fd, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, M2M_I_PERIOD);
    set_enc_control(s_m2m.enc_fd, V4L2_CID_MPEG_VIDEO_BITRATE, M2M_BITRATE);
    set_enc_control(s_m2m.enc_fd, V4L2_CID_MPEG_VIDEO_H264_MIN_QP, M2M_MIN_QP);
    set_enc_control(s_m2m.enc_fd, V4L2_CID_MPEG_VIDEO_H264_MAX_QP, M2M_MAX_QP);

    ESP_LOGI(TAG, "init ok: %s -> %s, %dx%d@%d, bitrate=%d i_period=%d qp=%d..%d",
             M2M_CAM_DEV, M2M_ENC_DEV, M2M_WIDTH, M2M_HEIGHT, M2M_FPS,
             M2M_BITRATE, M2M_I_PERIOD, M2M_MIN_QP, M2M_MAX_QP);
    return 0;

fail:
    if (s_m2m.cap_fd >= 0) { close(s_m2m.cap_fd); s_m2m.cap_fd = -1; }
    if (s_m2m.enc_fd >= 0) { close(s_m2m.enc_fd); s_m2m.enc_fd = -1; }
    return -1;
}

/* ==================== 启动 ==================== */
int v4l2_m2m_start(void)
{
    struct v4l2_format fmt;
    struct v4l2_requestbuffers req;
    struct v4l2_buffer buf;
    int type;
    int i;

    if (s_m2m.started) {
        return 0;
    }

#if !M2M_SYNTH_BARS
    /* --- 1. 摄像头捕获流: YUV420, MMAP --- */
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = M2M_WIDTH;
    fmt.fmt.pix.height = M2M_HEIGHT;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
    if (ioctl(s_m2m.cap_fd, VIDIOC_S_FMT, &fmt) != 0) {
        ESP_LOGE(TAG, "cap S_FMT failed errno=%d", errno);
        return -1;
    }
    ESP_LOGI(TAG, "cap fmt: %ux%u fourcc=%c%c%c%c size=%u",
             fmt.fmt.pix.width, fmt.fmt.pix.height,
             (char)(fmt.fmt.pix.pixelformat & 0xff), (char)((fmt.fmt.pix.pixelformat >> 8) & 0xff),
             (char)((fmt.fmt.pix.pixelformat >> 16) & 0xff), (char)((fmt.fmt.pix.pixelformat >> 24) & 0xff),
             fmt.fmt.pix.sizeimage);

    memset(&req, 0, sizeof(req));
    req.count = CAP_BUF_NUM;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(s_m2m.cap_fd, VIDIOC_REQBUFS, &req) != 0) {
        ESP_LOGE(TAG, "cap REQBUFS failed errno=%d", errno);
        return -1;
    }
    for (i = 0; i < CAP_BUF_NUM; i++) {
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(s_m2m.cap_fd, VIDIOC_QUERYBUF, &buf) != 0) {
            ESP_LOGE(TAG, "cap QUERYBUF[%d] failed errno=%d", i, errno);
            return -1;
        }
        s_m2m.cap_buf[i] = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                s_m2m.cap_fd, buf.m.offset);
        if (s_m2m.cap_buf[i] == MAP_FAILED) {
            ESP_LOGE(TAG, "cap mmap[%d] failed errno=%d", i, errno);
            return -1;
        }
        s_m2m.cap_len[i] = buf.length;
        if (ioctl(s_m2m.cap_fd, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG, "cap QBUF[%d] failed errno=%d", i, errno);
            return -1;
        }
    }
    ESP_LOGI(TAG, "cap mmap ok: %d bufs len=%u (expect %u)",
             CAP_BUF_NUM, s_m2m.cap_len[0], M2M_WIDTH * M2M_HEIGHT * 3 / 2);
#endif /* !M2M_SYNTH_BARS */

    /* --- 2. 编码器 OUTPUT 流: YUV420, USERPTR (摄像头模式指 raw buffer; 合成模式指彩条 buffer) --- */
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    fmt.fmt.pix.width = M2M_WIDTH;
    fmt.fmt.pix.height = M2M_HEIGHT;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
    if (ioctl(s_m2m.enc_fd, VIDIOC_S_FMT, &fmt) != 0) {
        ESP_LOGE(TAG, "enc OUTPUT S_FMT failed errno=%d", errno);
        return -1;
    }
    memset(&req, 0, sizeof(req));
    req.count = 1;
    req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    req.memory = V4L2_MEMORY_USERPTR;
    if (ioctl(s_m2m.enc_fd, VIDIOC_REQBUFS, &req) != 0) {
        ESP_LOGE(TAG, "enc OUTPUT REQBUFS failed errno=%d", errno);
        return -1;
    }

    /* --- 3. 编码器 CAPTURE 流: H.264, MMAP --- */
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = M2M_WIDTH;
    fmt.fmt.pix.height = M2M_HEIGHT;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_H264;
    if (ioctl(s_m2m.enc_fd, VIDIOC_S_FMT, &fmt) != 0) {
        ESP_LOGE(TAG, "enc CAPTURE S_FMT failed errno=%d", errno);
        return -1;
    }
    ESP_LOGI(TAG, "enc cap fmt: %ux%u size=%u", fmt.fmt.pix.width, fmt.fmt.pix.height, fmt.fmt.pix.sizeimage);

    memset(&req, 0, sizeof(req));
    req.count = ENC_BUF_NUM;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(s_m2m.enc_fd, VIDIOC_REQBUFS, &req) != 0) {
        ESP_LOGE(TAG, "enc CAPTURE REQBUFS failed errno=%d", errno);
        return -1;
    }
    for (i = 0; i < ENC_BUF_NUM; i++) {
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(s_m2m.enc_fd, VIDIOC_QUERYBUF, &buf) != 0) {
            ESP_LOGE(TAG, "enc QUERYBUF[%d] failed errno=%d", i, errno);
            return -1;
        }
        s_m2m.enc_buf[i] = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                s_m2m.enc_fd, buf.m.offset);
        if (s_m2m.enc_buf[i] == MAP_FAILED) {
            ESP_LOGE(TAG, "enc mmap[%d] failed errno=%d", i, errno);
            return -1;
        }
        s_m2m.enc_len[i] = buf.length;
        if (ioctl(s_m2m.enc_fd, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG, "enc QBUF[%d] failed errno=%d", i, errno);
            return -1;
        }
    }
    ESP_LOGI(TAG, "enc mmap ok: %d bufs len=%u", ENC_BUF_NUM, s_m2m.enc_len[0]);

    /* --- 4. STREAMON --- */
    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(s_m2m.enc_fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "enc CAPTURE STREAMON failed errno=%d", errno);
        return -1;
    }
    type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    if (ioctl(s_m2m.enc_fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "enc OUTPUT STREAMON failed errno=%d", errno);
        return -1;
    }
#if !M2M_SYNTH_BARS
    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(s_m2m.cap_fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "cap STREAMON failed errno=%d", errno);
        return -1;
    }
#endif /* !M2M_SYNTH_BARS */

    s_m2m.started = true;
    ESP_LOGI(TAG, "M2M streaming started (%dx%d@%d)", M2M_WIDTH, M2M_HEIGHT, M2M_FPS);
#if !M2M_SYNTH_BARS
    /* 启动喂帧任务 (摄像头->编码器->帧队列 流水线) */
    s_m2m_mutex = xSemaphoreCreateMutex();
    s_frame_cnt = 0; s_frame_head = 0; s_frame_tail = 0;
    for (int i = 0; i < M2M_SEND_BUF; i++) {
        if (s_send_buf[i] == NULL) {
            s_send_buf[i] = heap_caps_malloc(M2M_SEND_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
        s_send_use[i] = false;
    }
    /* ⚠️ 优先级 10: 必须高于 media_lib 各线程 (pc_send 连接后 SRTP 加密 + 平滑发包
     * ~14ms/帧, 同核抢占会饿死喂帧任务 -> 编码停摆 -> 无帧 -> 浏览器重连风暴).
     * ❌ 不要固定核: 实测喂帧固定核1 + pc_send固定核0 导致核0过载 -> send 阻塞 2.46s,
     * 让 FreeRTOS SMP 自动负载均衡 (无固定 = 17fps 稳定 120s+). */
    if (xTaskCreate(m2m_feeder_task, "m2m_feed", 4096, NULL, 18, &s_feeder_task) != pdPASS) {
        ESP_LOGE(TAG, "failed to create feeder task");
        s_m2m.started = false;
        return -1;
    }
#endif /* !M2M_SYNTH_BARS */
    return 0;
}

/* ==================== 取帧 ==================== */
int v4l2_m2m_get_frame(uint8_t **data, int *size, uint32_t *pts)
{
#if M2M_SYNTH_BARS
    struct v4l2_buffer cap = {0};
    struct v4l2_buffer enc_out = {0};
    struct v4l2_buffer enc_cap = {0};
#else
    (void)data; (void)size; (void)pts;
#endif

    if (!s_m2m.started) {
        return -1;
    }
    {
        static uint32_t s_ge = 0;
        if (++s_ge <= 5 || (s_ge % 200) == 0) {
            /* 帧组计数 (约2s一条), 降为 DEBUG */
            ESP_LOGD(TAG, "gf enter #%u started=%d cap=%d enc=%d", (unsigned)s_ge, s_m2m.started, s_m2m.cap_fd, s_m2m.enc_fd);
        }
    }

#if M2M_SYNTH_BARS
    /* 合成彩条路径 (D-PHY 损坏期遗留, 现 M2M_SYNTH_BARS=0 不编译) */
    {
        static uint8_t *s_bars = NULL;
        static uint32_t s_frame_no = 0;
        const uint32_t frame_size = (uint32_t)M2M_WIDTH * M2M_HEIGHT * 3 / 2;
        if (s_bars == NULL) {
            /* 编码器要求 USERPTR 输入 64B 对齐 (H264_MEM_CAPS 含 CACHE_ALIGNED),
             * 必须用 CACHE_ALIGNED 分配, 否则 QBUF 返回 EINVAL */
            s_bars = heap_caps_malloc(frame_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_CACHE_ALIGNED);
            if (s_bars == NULL) {
                ESP_LOGE(TAG, "synth bars alloc %uB failed", (unsigned)frame_size);
                return -1;
            }
            ESP_LOGI(TAG, "synth bars buffer: %uB @ %p (mod64=%u)",
                     (unsigned)frame_size, s_bars, (unsigned)((uintptr_t)s_bars % 64));
        }
        int64_t t0 = esp_timer_get_time();
        synth_bars_fill(s_bars, M2M_WIDTH, M2M_HEIGHT, s_frame_no++);
        int64_t t1 = esp_timer_get_time();
        esp_cache_msync(s_bars, frame_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        int64_t t2 = esp_timer_get_time();

        struct v4l2_buffer bars_out = {0};
        bars_out.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        bars_out.memory = V4L2_MEMORY_USERPTR;
        bars_out.index = 0;
        bars_out.m.userptr = (unsigned long)s_bars;
        bars_out.length = frame_size;
        if (ioctl(s_m2m.enc_fd, VIDIOC_QBUF, &bars_out) != 0) {
            ESP_LOGE(TAG, "synth enc OUTPUT QBUF failed errno=%d", errno);
            return -1;
        }
        int64_t t3 = esp_timer_get_time();

        struct v4l2_buffer bars_cap = {0};
        bars_cap.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        bars_cap.memory = V4L2_MEMORY_MMAP;
        if (ioctl(s_m2m.enc_fd, VIDIOC_DQBUF, &bars_cap) != 0) {
            ESP_LOGE(TAG, "synth enc CAPTURE DQBUF failed errno=%d", errno);
            ioctl(s_m2m.enc_fd, VIDIOC_DQBUF, &bars_out);
            return -1;
        }
        int64_t t4 = esp_timer_get_time();
        ioctl(s_m2m.enc_fd, VIDIOC_DQBUF, &bars_out);

        int bars_idx = bars_cap.index;
        {
            uintptr_t base = (uintptr_t)s_m2m.enc_buf[bars_idx];
            uintptr_t aligned = base & ~(uintptr_t)0x3F;
            size_t len = (size_t)bars_cap.bytesused + (size_t)(base - aligned);
            len = (len + 0x3F) & ~(size_t)0x3F;
            if (len > s_m2m.enc_len[bars_idx]) {
                len = s_m2m.enc_len[bars_idx];
            }
            esp_cache_msync((void *)aligned, len, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        }

        {
            static uint32_t s_tm = 0;
            if (++s_tm <= 3 || (s_tm % 50) == 0) {
                ESP_LOGI(TAG, "synth timings #%u: fill=%lldms msync=%lldms qbuf=%lldus enc=%lldms",
                         (unsigned)s_tm, (long long)((t1 - t0) / 1000), (long long)((t2 - t1) / 1000),
                         (long long)(t3 - t2), (long long)((t4 - t3) / 1000));
            }
        }

        s_m2m.cur_enc_idx = bars_idx;
        if (data) *data = s_m2m.enc_buf[bars_idx];
        if (size) *size = (int)bars_cap.bytesused;
        if (pts) *pts = (uint32_t)esp_timer_get_time();
        return 0;
    }
#else
    /* 非阻塞取帧: 帧由内部喂帧任务 (摄像头->编码器流水线) 按摄像头节奏提供.
     * 发送任务与编码流水线解耦 -> 发送耗时 (含 RTP 平滑发包) 不再拖低编码帧率. */
    int ret = -1;
    if (s_m2m_mutex && xSemaphoreTake(s_m2m_mutex, 50 / portTICK_PERIOD_MS) == pdTRUE) {
        if (s_frame_cnt > 0) {
            m2m_frame_t *f = &s_frames[s_frame_head];
            s_frame_head = (s_frame_head + 1) % M2M_FRAME_Q;
            s_frame_cnt--;
            if (data) *data = f->data;
            if (size) *size = f->size;
            if (pts)  *pts = f->pts;
            s_m2m.cur_enc_idx = f->block;
            ret = 0;
        }
        xSemaphoreGive(s_m2m_mutex);
    }
    return ret;
#endif /* M2M_SYNTH_BARS */
}

#if !M2M_SYNTH_BARS
/* ==================== 喂帧任务 (摄像头 -> 编码器 -> 帧队列) ====================
 * 独立任务持续拉取摄像头帧喂编码器, 编码结果入帧队列;
 * 发送任务非阻塞取帧, 两者通过队列解耦 (发送耗时不再拖低编码帧率). */
static void m2m_feed_one(void)
{
    struct v4l2_buffer cap = {0};
    struct v4l2_buffer enc_out = {0};
    struct v4l2_buffer enc_cap = {0};

    /* 1. raw DQBUF (非阻塞) */
    cap.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    cap.memory = V4L2_MEMORY_MMAP;
    if (ioctl(s_m2m.cap_fd, VIDIOC_DQBUF, &cap) != 0) {
        if (errno != EAGAIN) {
            ESP_LOGE(TAG, "cap DQBUF failed errno=%d", errno);
        }
        return;
    }
    int cap_idx = cap.index;

    /* 直通: /dev/video0 的 OUEV 直接 USERPTR 喂编码器 (零拷贝) */
    esp_cache_msync(s_m2m.cap_buf[cap_idx], s_m2m.cap_len[cap_idx], ESP_CACHE_MSYNC_FLAG_DIR_M2C);

    enc_out.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    enc_out.memory = V4L2_MEMORY_USERPTR;
    enc_out.index = 0;
    enc_out.m.userptr = (unsigned long)s_m2m.cap_buf[cap_idx];
    enc_out.length = s_m2m.cap_len[cap_idx];
    if (ioctl(s_m2m.enc_fd, VIDIOC_QBUF, &enc_out) != 0) {
        ESP_LOGE(TAG, "enc OUTPUT QBUF failed errno=%d", errno);
        ioctl(s_m2m.cap_fd, VIDIOC_QBUF, &cap);
        return;
    }

    /* 3. enc CAPTURE DQBUF (等硬件编码完成, 阻塞 ~40ms) */
    int64_t dq_t0 = esp_timer_get_time();
    enc_cap.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    enc_cap.memory = V4L2_MEMORY_MMAP;
    if (ioctl(s_m2m.enc_fd, VIDIOC_DQBUF, &enc_cap) != 0) {
        ESP_LOGE(TAG, "enc CAPTURE DQBUF failed errno=%d", errno);
        ioctl(s_m2m.enc_fd, VIDIOC_DQBUF, &enc_out);
        ioctl(s_m2m.cap_fd, VIDIOC_QBUF, &cap);
        return;
    }
    int enc_idx = enc_cap.index;
    {
        static uint32_t s_dq = 0;
        if (++s_dq <= 3 || (s_dq % 50) == 0) {
            /* 编码等待耗时 (~1s一条), 降为 DEBUG */
            ESP_LOGD(TAG, "enc DQBUF wait=%lldms", (long long)((esp_timer_get_time() - dq_t0) / 1000));
        }
    }

    /* 4. raw QBUF 归还 */
    ioctl(s_m2m.cap_fd, VIDIOC_QBUF, &cap);
    /* 5. enc OUTPUT DQBUF 归还 (output 槽可再次使用) */
    ioctl(s_m2m.enc_fd, VIDIOC_DQBUF, &enc_out);

    /* 6. DMA 写内存 -> 同步到 cache (CPU 读编码结果) */
    {
        uintptr_t base = (uintptr_t)s_m2m.enc_buf[enc_idx];
        uintptr_t aligned = base & ~(uintptr_t)0x3F;
        size_t len = (size_t)enc_cap.bytesused + (size_t)(base - aligned);
        len = (len + 0x3F) & ~(size_t)0x3F;
        if (len > s_m2m.enc_len[enc_idx]) {
            len = s_m2m.enc_len[enc_idx];
        }
        esp_cache_msync((void *)aligned, len, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    }

    /* 7. 拷贝到发送缓冲池 (16.7KB memcpy ~50us 可忽略) 后立即归还驱动缓冲:
     * 编码器始终有空闲输出缓冲 -> 杜绝 "no valid buffer". 无空闲发送块则丢帧. */
    /* ⚠️ RTP ts 修正: esp_peer 预编译库 RTP ts = pts x 300 (300MHz 时钟 bug, 实测
     * ts delta/pts delta = 300.0000), Chrome 按 90kHz 折算看到 ~133s/帧 -> 解码 34 帧后
     * 冻结. 把 pts 缩小 300 倍 (x3/10000) -> ts 变回标准 90kHz 时钟 (3600/帧@40ms). */
    uint32_t now = (uint32_t)(esp_timer_get_time() * 3 / 10000);
    int free_block = -1;
    if (s_m2m_mutex && xSemaphoreTake(s_m2m_mutex, 50 / portTICK_PERIOD_MS) == pdTRUE) {
        for (int i = 0; i < M2M_SEND_BUF; i++) {
            if (!s_send_use[i]) {
                free_block = i;
                break;
            }
        }
        xSemaphoreGive(s_m2m_mutex);
    }
    if (free_block >= 0 && s_send_buf[free_block] && (int)enc_cap.bytesused <= M2M_SEND_BUF_SIZE) {
        memcpy(s_send_buf[free_block], s_m2m.enc_buf[enc_idx], enc_cap.bytesused);
        if (m2m_frame_push(s_send_buf[free_block], (int)enc_cap.bytesused, now, free_block) == 0) {
            if (s_m2m_mutex && xSemaphoreTake(s_m2m_mutex, 50 / portTICK_PERIOD_MS) == pdTRUE) {
                s_send_use[free_block] = true;
                xSemaphoreGive(s_m2m_mutex);
            }
            s_last_push_ok = esp_timer_get_time();
        } else {
            /* 队列满丢帧: 参考链将断, 强制 IDR 缩短撕裂窗口 (冷却 1s 限频) */
            int64_t tnow = esp_timer_get_time();
            /* 空闲(无观看者)时丢帧无意义, 抑制强制 IDR 循环 */
            if (s_active && s_force_idr_until == 0 && tnow > s_force_cooldown) {
                s_force_idr_until = tnow + FORCE_IDR_MS * 1000;
                s_force_cooldown = tnow + 1000 * 1000;
                set_enc_control(s_m2m.enc_fd, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, 1);
                /* 空闲无消费者丢帧属预期, 降为 DEBUG */
                ESP_LOGD(TAG, "queue full dropped, force IDR");
            }
        }
    } else if (free_block < 0) {
        /* 发送池耗尽丢帧: 同上 (冷却 1s 限频, 防 IDR 风暴) */
        int64_t tnow = esp_timer_get_time();
        /* 空闲(无观看者)时丢帧无意义, 抑制强制 IDR 循环 */
        if (s_active && s_force_idr_until == 0 && tnow > s_force_cooldown) {
            s_force_idr_until = tnow + FORCE_IDR_MS * 1000;
            s_force_cooldown = tnow + 1000 * 1000;
            set_enc_control(s_m2m.enc_fd, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, 1);
            /* 空闲无消费者丢帧属预期, 降为 DEBUG */
            ESP_LOGD(TAG, "send pool full dropped, force IDR");
        }
    }
    /* ⚠️ 自愈 (队列满/池满共用): 连续 5s 无帧入队成功 -> 发送任务停止消费 (断开后
     * send_going=false 或卡死), 队列+池被僵尸帧占满 -> 无限丢帧循环. 重置后新连接
     * 的发送任务可正常取帧. 僵尸帧数据可能被覆盖, 但此状态下帧已无意义, 重置安全. */
    if (s_active && esp_timer_get_time() - s_last_push_ok > 5000000) {
        if (s_m2m_mutex && xSemaphoreTake(s_m2m_mutex, 50 / portTICK_PERIOD_MS) == pdTRUE) {
            for (int i = 0; i < M2M_SEND_BUF; i++) {
                s_send_use[i] = false;
            }
            s_frame_cnt = 0;
            s_frame_head = 0;
            s_frame_tail = 0;
            xSemaphoreGive(s_m2m_mutex);
        }
        s_last_push_ok = esp_timer_get_time();
        /* 空闲(无观看者)时定期自愈属预期, 降为 DEBUG */
        ESP_LOGD(TAG, "send pool stalled >5s, pool+queue reset (self-heal)");
    }
    /* 立即归还驱动缓冲 (无论入队成功与否) */
    enc_cap.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    enc_cap.memory = V4L2_MEMORY_MMAP;
    enc_cap.index = enc_idx;
    ioctl(s_m2m.enc_fd, VIDIOC_QBUF, &enc_cap);

    /* 强制 IDR 到期后恢复 I_PERIOD (fast_start 开启时保持每帧 IDR, 不恢复) */
    if (s_force_idr_until && esp_timer_get_time() >= s_force_idr_until) {
        s_force_idr_until = 0;
        if (!s_fast_start) {
            set_enc_control(s_m2m.enc_fd, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, M2M_I_PERIOD);
            /* 周期恢复动作为预期, 降为 DEBUG */
            ESP_LOGD(TAG, "IDR force done, I_PERIOD back to %d", M2M_I_PERIOD);
        }
    }
    {
        static int64_t s_last_pts = 0;
        static uint32_t s_pc = 0;
        if (++s_pc <= 12) {
            /* 启动期 PTS 诊断 (仅前12帧), 降为 DEBUG */
            int64_t d = s_last_pts ? (int64_t)now - s_last_pts : 0;
            ESP_LOGD(TAG, "pts[%u]: %lld us (delta %lld)", (unsigned)s_pc, (long long)now, (long long)d);
            s_last_pts = now;
        }
    }
}

static void m2m_feeder_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "feeder task enter");
    while (s_m2m.started) {
        m2m_feed_one();
        /* 有观看者: 满速 10ms≈25fps; 空闲: 降频到 100ms≈10fps 省电 (保持管线热) */
        vTaskDelay(pdMS_TO_TICKS(s_active ? 10 : 100));
    }
    ESP_LOGI(TAG, "feeder task exit");
    vTaskDelete(NULL);
}
#endif /* !M2M_SYNTH_BARS */

void v4l2_m2m_put_frame(void)
{
    if (!s_m2m.started) {
        return;
    }
    /* 释放发送缓冲池块 (驱动缓冲已由喂帧任务立即归还, 这里只释放池) */
    int b = s_m2m.cur_enc_idx;
    if (b >= 0 && b < M2M_SEND_BUF) {
        if (s_m2m_mutex && xSemaphoreTake(s_m2m_mutex, 50 / portTICK_PERIOD_MS) == pdTRUE) {
            s_send_use[b] = false;
            xSemaphoreGive(s_m2m_mutex);
        }
    }
}

/* ==================== 码率/停止 ==================== */

int v4l2_m2m_set_bitrate(int bps)
{
    if (s_m2m.enc_fd < 0) {
        return -1;
    }
    set_enc_control(s_m2m.enc_fd, V4L2_CID_MPEG_VIDEO_BITRATE, bps);
    return 0;
}

/* 强制 IDR: 驱动无 FORCE_KEY_FRAME 控件, 用 I_PERIOD=1 (每帧 IDR) 持续一小段时间
 * 再恢复 (feed_one 自动恢复); 浏览器新连接/丢帧后调用 -> 快速恢复参考链. */
void v4l2_m2m_force_keyframe(void)
{
    if (s_m2m.enc_fd < 0) {
        return;
    }
    /* ⚠️ 防重入: 强制窗口内忽略重复请求 (否则 I_PERIOD 一直=1 -> 每帧 IDR ->
     * 帧更大 -> 发送更慢 -> 更多丢帧 -> 无限循环, 实测刷屏卡死) */
    if (s_force_idr_until != 0) {
        return;
    }
    s_force_idr_until = esp_timer_get_time() + FORCE_IDR_MS * 1000;
    set_enc_control(s_m2m.enc_fd, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, 1);
    ESP_LOGI(TAG, "force IDR: I_PERIOD=1 for %dms", FORCE_IDR_MS);
}

void v4l2_m2m_stop(void)
{
    int type;
    int i;

    if (!s_m2m.started) {
        if (s_m2m.cap_fd >= 0) { close(s_m2m.cap_fd); s_m2m.cap_fd = -1; }
        if (s_m2m.enc_fd >= 0) { close(s_m2m.enc_fd); s_m2m.enc_fd = -1; }
        return;
    }
    s_m2m.started = false;

    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    ioctl(s_m2m.cap_fd, VIDIOC_STREAMOFF, &type);
    type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    ioctl(s_m2m.enc_fd, VIDIOC_STREAMOFF, &type);
    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    ioctl(s_m2m.enc_fd, VIDIOC_STREAMOFF, &type);

    for (i = 0; i < CAP_BUF_NUM; i++) {
        if (s_m2m.cap_buf[i]) {
            munmap(s_m2m.cap_buf[i], s_m2m.cap_len[i]);
            s_m2m.cap_buf[i] = NULL;
        }
    }
    for (i = 0; i < ENC_BUF_NUM; i++) {
        if (s_m2m.enc_buf[i]) {
            munmap(s_m2m.enc_buf[i], s_m2m.enc_len[i]);
            s_m2m.enc_buf[i] = NULL;
        }
    }
    if (s_m2m.cap_fd >= 0) { close(s_m2m.cap_fd); s_m2m.cap_fd = -1; }
    if (s_m2m.enc_fd >= 0) { close(s_m2m.enc_fd); s_m2m.enc_fd = -1; }
    ESP_LOGI(TAG, "M2M stopped");
}
