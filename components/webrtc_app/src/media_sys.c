/**
 * @file media_sys.c
 * @brief 媒体系统 (摄像头初始化; B 方案: H.264 编码由 esp_webrtc 内部 V4L2 M2M 完成)
 *
 * SC2336 (MIPI CSI) -> esp_video_init -> /dev/video0 (raw)
 *   -> esp_webrtc 内部 V4L2 M2M (/dev/video11) H.264 编码 -> 推流
 *
 * WT9932P4-TINY 引脚 (启明云端 SC2336 模组文档):
 *   摄像头 SCCB: SDA=7 SCL=8; IO0 未使用, IO1 = 复位引脚;
 *   SC2336 模组自带 24MHz 晶振 (无需 P4 输出 XCLK)
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_video_init.h"
#include "esp_video_device.h"
#include "nvs_flash.h"
#include "esp_video_enc_default.h"
#include "esp_audio_enc_default.h"
#include "esp_audio_dec_default.h"
#include "esp_capture_defaults.h"
#include "esp_capture_sink.h"
#include "av_render.h"
#include "av_render_default.h"
#include "audio_board.h"
#include "media_sys.h"
#include "night_mode.h"
#include "esp_ldo_regulator.h"

#define TAG "MEDIA_SYS"

/* ==================== 硬件配置 (自画板 + SC2336) ==================== */
#define CAM_I2C_PORT    0
#define CAM_I2C_SDA     7
#define CAM_I2C_SCL     8
#define CAM_PWR_PIN     1           /* ⚠️ 用户自绘板 FPC 4/5 脚与官方板接反:
                                     *   官方: FPC4=IO0(LDO使能) FPC5=IO1(RST)
                                     *   用户: FPC4=IO1(LDO使能) FPC5=IO0(RST)
                                     * 所以 LDO/电源使能 = IO1 (拉高 = 模组 LDO 使能) */
#define CAM_RESET_PIN   0           /* 用户板: 模组 RST 接 IO0 (官方板是 IO1, 接反了!).
                                     * 之前复位脉冲打在电源脚上 -> 模组只被断电10ms再上电,
                                     * 真正的 RST 从未拉低 -> "I2C 可响应但 MIPI 不出流". */
#define CAM_PWDN_PIN    -1          /* 掉电由 IO0 统一控制 (官方 BOARD_CSI_PWDN_PIN=-1) */
#define CAM_VIDEO_DEV   "/dev/video0"
/* 基础视频链路 flags: 全部 - JPEG 抓拍设备.
 * JPEG 设备 (/dev/video10) 由 camera_init() 单独创建:
 * esp_video 的 fail1 回滚不彻底, 任何设备注册失败都会让整个 esp_video_init
 * 失败且残留状态 -> 把 JPEG 留在主链路里会让一次偶发 VFS/资源问题毁掉摄像头. */
#define CAM_BASE_INIT_FLAGS  (ESP_VIDEO_INIT_FLAGS_ALL & ~ESP_VIDEO_INIT_FLAGS_JPEG_ENC)

/* ==================== 合成彩条模式 ====================
 * 绕过已损坏的 MIPI-CSI D-PHY (VDD_MIPI_DPHY 曾接 3.3V 击穿):
 * 完全不初始化摄像头 (不 probe 传感器/不建 CSI), 只用 esp_video_init_with_flags
 * 创建 H.264 编码器设备; 视频源由 v4l2_m2m.c 的 M2M_SYNTH_BARS 合成彩条提供.
 * 摄像头修好/换板后改回 0. */
#define MEDIA_SYS_SYNTH_BARS  0   /* 新 P4 芯片已换, 恢复真实摄像头 */

#define CAM_WIDTH   1920
#define CAM_HEIGHT  1080
#define CAM_FPS     25

/* ==================== 状态 ==================== */
static i2c_master_bus_handle_t s_i2c_handle = NULL;
static bool s_built = false;

/* ==================== 音频状态 (ES8311 + esp_capture 音频管道) ==================== */
/* 2026-10-16: P4_VOICE_TALK_ENABLE=0 时仅这两个恒 NULL 并传给 esp_webrtc
 * (pc_start 跳过音频 sink); s_aud_src/s_audio_render 只在启用宏的音频函数里用 */
static esp_capture_handle_t s_audio_capture = NULL;
static av_render_handle_t s_player = NULL;
#if P4_VOICE_TALK_ENABLE
static esp_capture_audio_src_if_t *s_aud_src = NULL;
static audio_render_handle_t s_audio_render = NULL;
#endif

/* ==================== 摄像头初始化 ==================== */
/* 清理已分配的硬件资源 (I2C), 供失败路径调用 */
static void camera_cleanup(void)
{
    if (s_i2c_handle) {
        i2c_del_master_bus(s_i2c_handle);
        s_i2c_handle = NULL;
    }
}

static int camera_init(void)
{
    ESP_LOGI(TAG, "Init I2C bus (SCCB) port=%d sda=%d scl=%d", CAM_I2C_PORT, CAM_I2C_SDA, CAM_I2C_SCL);
    i2c_master_bus_config_t i2c_bus_cfg = {
        .i2c_port = CAM_I2C_PORT,
        .sda_io_num = CAM_I2C_SDA,
        .scl_io_num = CAM_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    if (i2c_new_master_bus(&i2c_bus_cfg, &s_i2c_handle) != ESP_OK) {
        ESP_LOGE(TAG, "I2C bus init failed");
        return -1;
    }

    /* 1. 摄像头供电/复位 (官方 WT 板做法): IO0 连接摄像头 PWDN/LDO/RESET 控制路径,
     *    拉高 = 模组 LDO 使能 + 解除复位. 必须先于 I2C 检测和 esp_video_init.
     *    (不拉高时模组 LDO 不使能 -> 传感器 I2C 可响应但无帧输出) */
    const gpio_config_t cam_pwr_cfg = {
        .pin_bit_mask = (1ULL << CAM_PWR_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cam_pwr_cfg);
    gpio_set_level(CAM_PWR_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(100));
    ESP_LOGI(TAG, "Camera power: IO%d=1 (PWDN/LDO/RESET released)", CAM_PWR_PIN);

    /* 2. SC2336 模组自带 24MHz 晶振, 无需 P4 输出 XCLK
     *    (WT 官方示例与 esp-cam-sensor 驱动均不配置 XCLK) */

    /* 3. esp_video_init (官方 esp-webrtc-solution 做法) */
    esp_video_init_csi_config_t csi_config = {
        .sccb_config = {
            .init_sccb = false,
            .i2c_handle = s_i2c_handle,
            .freq = 50000,          /* 50kHz: 降速提升总线稳定性 */
        },
        .reset_pin = CAM_RESET_PIN,
        .pwdn_pin = CAM_PWDN_PIN,
        .dont_init_ldo = false,
    };
    esp_video_init_config_t cam_config = {
        .csi = &csi_config,
    };
    ESP_LOGI(TAG, "Init SC2336 MIPI CSI + ISP (esp_video_init)...");
    esp_err_t ret = ESP_FAIL;
    for (int attempt = 1; attempt <= 5; attempt++) {
        if (attempt > 1) {
            /* 清理上次失败的残留: esp_video 的 fail1 回滚不彻底 (例如失败后
             * ISP 的 /dev/video20 仍留在 VFS 里), 不清理就重试会连环挂在
             * "Failed to register video VFS dev name=video20" */
            esp_video_deinit();
            /* sensor 挂死后重新上电复位: IO0 拉低再拉高 (模组 LDO 掉电再上电) */
            gpio_set_level(CAM_PWR_PIN, 0);
            vTaskDelay(pdMS_TO_TICKS(50));
            gpio_set_level(CAM_PWR_PIN, 1);
            vTaskDelay(pdMS_TO_TICKS(100));
            ESP_LOGI(TAG, "Camera power cycle before retry %d/5 (IO%d)", attempt, CAM_PWR_PIN);
        }
        ret = esp_video_init_with_flags(&cam_config, CAM_BASE_INIT_FLAGS);
        if (ret == ESP_OK) {
            /* esp_video_init 在 sensor detect 失败时也会返回 ESP_OK (esp_video 组件行为),
             * 必须验证 /dev/video0 真的创建了, 否则是假成功.
             * 用 open 检测 (VFS 设备节点不支持 stat, 会误判!) */
            int fd = open(CAM_VIDEO_DEV, O_RDWR);
            if (fd >= 0) {
                close(fd);
                break;
            }
            ESP_LOGW(TAG, "open %s failed after esp_video_init (fake success), retry", CAM_VIDEO_DEV);
            ret = ESP_FAIL;
        } else {
            ESP_LOGW(TAG, "esp_video_init attempt %d/5 failed: 0x%x", attempt, ret);
        }
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_video_init failed: 0x%x", ret);
        camera_cleanup();
        return -1;
    }
    ESP_LOGI(TAG, "Camera initialized: %s", CAM_VIDEO_DEV);

    /* 4. JPEG 抓拍设备 (/dev/video10) 单独创建 (camera_capture 拍照用, M2M YUV420->JPEG).
     *    失败仅告警: 拍照不可用, 但视频链路 (video0/11/20) 不受影响 */
    esp_video_init_config_t jpeg_only_cfg = {0};
    esp_err_t jret = esp_video_init_with_flags(&jpeg_only_cfg, ESP_VIDEO_INIT_FLAGS_JPEG_ENC);
    if (jret != ESP_OK) {
        ESP_LOGW(TAG, "JPEG snapshot device (/dev/video10) init failed: 0x%x (snapshot unavailable, video OK)", jret);
    } else {
        ESP_LOGI(TAG, "JPEG snapshot device ready (/dev/video10)");
    }

    return 0;
}

#if P4_VOICE_TALK_ENABLE
/* esp_capture 线程调度: OPUS SILK 编码/解码栈需求大, 默认 4KB 会 Stack protection
 * fault 崩溃 (silk_encode_frame_FIX / silk_decode_core 实测). 全部 capture 线程
 * 给 32KB (线程栈在 PSRAM stack_in_ext=1, 内存充足, 一次到位避免漏配) */
static void webrtc_capture_scheduler(const char *name, esp_capture_thread_schedule_cfg_t *cfg)
{
    (void)name;
    if (cfg == NULL) {
        return;
    }
    cfg->stack_size = 32 * 1024;
}

/* ==================== 音频初始化 (ES8311 全双工 + esp_capture 音频管道) ==================== */
static int audio_init(void)
{
    /* 注册默认音频编解码器 (OPUS) */
    esp_audio_enc_register_default();
    esp_audio_dec_register_default();

    /* ⚠️ 必须在 esp_capture_open 前注册 (线程创建时调用 scheduler) */
    esp_capture_set_thread_scheduler(webrtc_capture_scheduler);

    /* ES8311 板级初始化 (I2C 复用 SCCB 总线 + I2S 全双工) */
    if (audio_board_init() != 0) {
        ESP_LOGE(TAG, "ES8311 audio board init failed");
        return -1;
    }

    /* 音频捕获源 (esp_codec_dev 录音设备, 内部编码 OPUS) */
    esp_capture_audio_dev_src_cfg_t codec_cfg = {
        .record_handle = audio_board_get_record(),
    };
    s_aud_src = esp_capture_new_audio_dev_src(&codec_cfg);
    if (s_aud_src == NULL) {
        ESP_LOGE(TAG, "esp_capture_new_audio_dev_src failed");
        return -1;
    }

    /* 音频捕获系统 (无视频源, B 方案视频走 V4L2 M2M) */
    esp_capture_cfg_t cap_cfg = {
        /* ⚠️ SYNC_MODE_AUDIO 对齐官方 doorbell demo: NONE 实测 esp_capture_sink_setup
         * 失败 (capture_path NULL) -> 音频源不采集 -> 麦克风无声 */
        .sync_mode = ESP_CAPTURE_SYNC_MODE_AUDIO,
        .audio_src = s_aud_src,
        .video_src = NULL,
    };
    if (esp_capture_open(&cap_cfg, &s_audio_capture) != 0 || s_audio_capture == NULL) {
        ESP_LOGE(TAG, "esp_capture_open (audio) failed");
        return -1;
    }
    /* ⚠️ 不能在这里 esp_capture_start: esp_capture_sink_setup 在 started=true 时返回
     * INVALID_STATE (-7) (实测). start 必须由 esp_webrtc 的 start_stream 在 sink setup
     * 之后调用 (官方 demo 顺序). */

    /* 播放渲染 (av_render -> I2S -> ES8311 DAC -> NS4150B -> 喇叭) */
    i2s_render_cfg_t i2s_cfg = {
        .fixed_clock = true,
        .play_handle = audio_board_get_playback(),
    };
    s_audio_render = av_render_alloc_i2s_render(&i2s_cfg);
    if (s_audio_render == NULL) {
        ESP_LOGE(TAG, "av_render_alloc_i2s_render failed");
        return -1;
    }
    av_render_cfg_t render_cfg = {
        .audio_render = s_audio_render,
        .video_render = NULL,
        .audio_raw_fifo_size = 4096,
        .audio_render_fifo_size = 6 * 1024,
        .video_raw_fifo_size = 0,
        .allow_drop_data = false,
    };
    s_player = av_render_open(&render_cfg);
    if (s_player == NULL) {
        ESP_LOGE(TAG, "av_render_open failed");
        return -1;
    }

    ESP_LOGI(TAG, "Audio capture + player ready (ES8311)");
    return 0;
}

static void audio_deinit(void)
{
    if (s_player) {
        av_render_close(s_player);
        s_player = NULL;
    }
    if (s_audio_render) {
        audio_render_free_handle(s_audio_render);
        s_audio_render = NULL;
    }
    if (s_audio_capture) {
        esp_capture_stop(s_audio_capture);
        s_audio_capture = NULL;
    }
    s_aud_src = NULL;
    audio_board_deinit();
}
#endif /* P4_VOICE_TALK_ENABLE */

/* ==================== 公开接口 ==================== */
int media_sys_buildup(void)
{
    if (s_built) {
        ESP_LOGW(TAG, "Media already built");
        return 0;
    }
#if MEDIA_SYS_SYNTH_BARS
    /* 摄像头 D-PHY 已损坏: 跳过摄像头初始化, 只创建 H.264 编码器设备 */
    esp_video_init_config_t enc_only_cfg = {0};
    esp_err_t enc_ret = esp_video_init_with_flags(&enc_only_cfg, ESP_VIDEO_INIT_FLAGS_H264);
    if (enc_ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_video_init_with_flags(H264) failed: 0x%x", enc_ret);
        return -1;
    }
    ESP_LOGI(TAG, "Camera init SKIPPED (MEDIA_SYS_SYNTH_BARS=1), H.264 encoder device ready");
#else
    if (camera_init() != 0) {
        ESP_LOGE(TAG, "Camera init failed");
        camera_cleanup();
        return -1;
    }
#endif /* MEDIA_SYS_SYNTH_BARS */
#if P4_VOICE_TALK_ENABLE
    /* 音频: ES8311 已焊回 (2026-08-17), 启用双向对讲.
     * ⚠️ ES8311 与 SC2336 共用 I2C (SDA=7 SCL=8): 若 ES8311 供电异常会把总线拉死
     * 导致 SC2336 启动失败 (sccb transmit error) -> 无视频; 若出现该现象检查 ES8311
     * 供电/焊接 (audio_board_init 会先扫描总线打印 0x18 是否在线). */
    if (audio_init() != 0) {
        ESP_LOGW(TAG, "Audio init failed, continue video only");
    }
#else
    /* 2026-10-16 产品决策: P4 取消语音对讲 (宏见 audio_board.h) —— 不初始化
     * ES8311/I2S, 不建音频管道; WebRTC 纯视频会话 (SDP 无音频轨道) */
    ESP_LOGI(TAG, "Voice talk DISABLED (P4_VOICE_TALK_ENABLE=0): video-only");
#endif
    /* B 方案: 摄像头 esp_video_init -> /dev/video0;
     * H.264 编码由 esp_webrtc 内部 V4L2 M2M (v4l2_m2m) 完成;
     * 音频由 esp_capture 管道完成 (OPUS 编码/解码). */
    /* 夜视: 配置补光灯 GPIO (默认关闭) */
    night_mode_init();
    s_built = true;
    ESP_LOGI(TAG, "Media system built (camera only, V4L2 M2M encoder)");
    return 0;
}

/* ==================== H264 编码器参数 ====================
 * B 方案: 编码由 V4L2 M2M (/dev/video11) 完成, 参数 (QP/GOP/码率) 通过
 * V4L2 控件在 v4l2_m2m.c 中配置 (v4l2_m2m_init), 运行时可调码率
 * (esp_webrtc_set_video_bitrate -> v4l2_m2m_set_bitrate). */

int media_sys_get_provider(esp_webrtc_media_provider_t *provider)
{
    if (provider == NULL) {
        return -1;
    }
    /* B 方案: 视频编码由 v4l2_m2m 提供 (esp_webrtc 不建视频 sink);
     * 音频使用 esp_capture 管道 (capture 供 esp_webrtc 建音频 sink,
     * player 供远端音频解码播放).
     * ⚠️ P4_VOICE_TALK_ENABLE=0 时两字段恒为 NULL → esp_webrtc 跳过音频
     * sink/capture (pc_start 双重判断: provider.capture && audio_info.codec). */
    provider->capture = s_audio_capture;
    provider->player = s_player;
    return 0;
}

void media_sys_deinit(void)
{
#if P4_VOICE_TALK_ENABLE
    audio_deinit();
#endif
    if (s_i2c_handle) {
        i2c_del_master_bus(s_i2c_handle);
        s_i2c_handle = NULL;
    }
    s_built = false;
}
