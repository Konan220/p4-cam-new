/**
 * @file night_mode.c
 * @brief 夜视模式 — 黑白夜视 + 补光灯主动控制
 *
 * 夜视模式 (浏览器 {"type":"night","enable":bool} 开启后):
 *   1. 黑白画面: ISP 饱和度=0 (灰度) + 亮度/对比度增强
 *      (/dev/video20, V4L2_CID_BRIGHTNESS/CONTRAST/SATURATION)
 *   2. 补光灯主动控制: 设备端周期检测环境光 (读 sensor AE stats:
 *      曝光 aec_exp + 增益 agc_gain), 暗环境自动开补光灯,
 *      亮环境自动关灯. 带迟滞防振荡.
 *
 * ⚠️ SC2336 驱动不支持 V4L2_CID_CAMERA_STATS (无 stats 定时器),
 *    自动光照检测不可用 — read_sensor_stats 会失败, 自动任务静默跳过
 *    (夜视黑白 ISP 控制与手动 LED 开关不受影响).
 *
 * 补光灯: 无 (板子无补光灯; IO23 已用作 UART1 RX 与 MCU 通信)
 */
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "driver/gpio.h"
#include "linux/videodev2.h"
#include "linux/v4l2-controls.h"
#include "esp_video_ioctl.h"
#include "esp_cam_sensor_types.h"
#include "night_mode.h"

#define TAG "NIGHT"

#define NIGHT_LED_PIN   (-1)            /* 无补光灯 (IO23 已用作 UART1 RX, 与 MCU 通信) */
#define ISP_DEVICE      "/dev/video20"  /* ISP 设备 (亮度/对比度/饱和度) */
#define SENSOR_DEV      "/dev/video0"   /* sensor 设备 (AE stats) */

/* 夜视 ISP 参数 (黑白: 饱和度=0 灰度; 日间默认: brightness=0 contrast=128 saturation=128) */
#define NIGHT_BRIGHTNESS   40
#define NIGHT_CONTRAST     160
#define NIGHT_SATURATION   0            /* 0 = 灰度 (黑白夜视) */

/* 日间恢复默认 */
#define DAY_BRIGHTNESS     0
#define DAY_CONTRAST       128
#define DAY_SATURATION     128

/* ---- 补光灯自动控制 (光照检测) 阈值与迟滞 ----
 * sensor AE stats: aec_exp = 曝光值, agc_gain = 增益
 * 暗环境曝光/增益都拉满; 阈值需按实测微调 (日志会打印当前值)
 * 注: SC2336 不支持 stats 读取, 自动检测当前不可用 (见 read_sensor_stats)
 */
#define AEC_EXP_FULL        0xFFFFF     /* 20bit 满值 */
#define AEC_DARK_THRESH     (uint32_t)(AEC_EXP_FULL * 0.80f)  /* 曝光 >=80% 视为暗 */
#define AEC_BRIGHT_THRESH   (uint32_t)(AEC_EXP_FULL * 0.40f)  /* 曝光 <40% 视为亮 */
#define GAIN_DARK_THRESH    5.0f        /* 增益 >=5x 视为暗 */
#define GAIN_BRIGHT_THRESH  2.5f        /* 增益 <2.5x 视为亮 */
#define DARK_CNT_TO_ON      2           /* 连续 2 次暗 -> 开补光灯 */
#define BRIGHT_CNT_TO_OFF   3           /* 连续 3 次亮 -> 关补光灯 */
#define LIGHT_CHECK_MS      500         /* 检测周期 */

static bool s_night_on = false;
static bool s_auto_running = false;
static int  s_sensor_fd = -1;
static int  s_led_manual = -1;   /* -1=自动模式(由夜视自动任务控制), 0/1=手动关闭/开启(优先) */

/* 查询控件范围后 clamp 再设置 (保证不越界) */
static void set_isp_ctrl_clamped(int fd, uint32_t id, int32_t value)
{
    struct v4l2_queryctrl qc;
    memset(&qc, 0, sizeof(qc));
    qc.id = id;
    if (ioctl(fd, VIDIOC_QUERYCTRL, &qc) == 0) {
        if (value < qc.minimum) {
            value = qc.minimum;
        }
        if (value > qc.maximum) {
            value = qc.maximum;
        }
    }
    struct v4l2_ext_controls controls;
    struct v4l2_ext_control ctrl;
    memset(&controls, 0, sizeof(controls));
    memset(&ctrl, 0, sizeof(ctrl));
    controls.ctrl_class = V4L2_CID_USER_CLASS;
    controls.count = 1;
    controls.controls = &ctrl;
    ctrl.id = id;
    ctrl.value = value;
    if (ioctl(fd, VIDIOC_S_EXT_CTRLS, &controls) != 0) {
        ESP_LOGW(TAG, "set ctrl 0x%x=%d failed (errno=%d)", (unsigned)id, value, errno);
    }
}

/* 读取 sensor AE 统计 (曝光/增益), 返回 0 成功.
 * 每次检测临时 open/close /dev/video0 (不常驻, 避免长期占用视频设备/影响编码器重建).
 * esp_video 多 open 引用计数, 短暂打开安全.
 * ⚠️ SC2336 驱动未实现 V4L2_CID_CAMERA_STATS -> 恒失败, 仅首次打印告警避免刷屏. */
static bool s_stats_warned = false;
static int read_sensor_stats(esp_cam_sensor_stats_t *stats)
{
    int fd = open(SENSOR_DEV, O_RDWR);
    if (fd < 0) {
        if (!s_stats_warned) {
            ESP_LOGW(TAG, "open %s failed (errno=%d), auto light detect disabled", SENSOR_DEV, errno);
            s_stats_warned = true;
        }
        return -1;
    }
    struct v4l2_ext_controls controls;
    struct v4l2_ext_control ctrl;
    memset(&controls, 0, sizeof(controls));
    memset(&ctrl, 0, sizeof(ctrl));
    memset(stats, 0, sizeof(*stats));
    controls.ctrl_class = V4L2_CID_CAMERA_CLASS;
    controls.count = 1;
    controls.controls = &ctrl;
    ctrl.id = V4L2_CID_CAMERA_STATS;
    ctrl.p_u8 = (uint8_t *)stats;
    ctrl.size = sizeof(*stats);
    int ret = -1;
    if (ioctl(fd, VIDIOC_G_EXT_CTRLS, &controls) != 0) {
        if (!s_stats_warned) {
            ESP_LOGW(TAG, "read sensor stats failed (errno=%d), auto light detect disabled", errno);
            s_stats_warned = true;
        }
    } else {
        ret = 0;
    }
    close(fd);
    return ret;
}

/* 打印 heap 诊断 (internal/PSRAM 空闲) — 周期调用, 降为 DEBUG */
static void night_dump_heap(const char *where)
{
    ESP_LOGD(TAG, "heap[%s]: internal free=%u, psram free=%u, psram maxblk=%u", where,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
}

/* ==================== 补光灯自动控制任务 ====================
 * 夜视模式开启时运行: 周期检测环境光, 暗自动开灯, 亮自动关灯 (带迟滞) */
static void night_auto_task(void *arg)
{
    int dark_cnt = 0, bright_cnt = 0;
    int check_cnt = 0;
    bool led_on = false;
    while (s_night_on) {
        /* 手动 LED 控制优先: 用户手动开关后, 自动任务跳过 (不覆盖手动状态) */
        if (s_led_manual >= 0) {
            if (NIGHT_LED_PIN >= 0) {
                if (led_on != (s_led_manual != 0)) {
                    led_on = (s_led_manual != 0);
                    gpio_set_level(NIGHT_LED_PIN, led_on ? 1 : 0);
                    ESP_LOGI(TAG, "LED follow manual=%d", s_led_manual);
                }
            }
            vTaskDelay(pdMS_TO_TICKS(LIGHT_CHECK_MS));
            continue;
        }
        if (NIGHT_LED_PIN < 0) {
            /* 无补光灯: 直接退出自动任务 (无灯可控) */
            break;
        }
        esp_cam_sensor_stats_t stats;
        if (read_sensor_stats(&stats) == 0) {
            bool dark   = (stats.aec_exp >= AEC_DARK_THRESH)   && (stats.agc_gain >= GAIN_DARK_THRESH);
            bool bright = (stats.aec_exp <  AEC_BRIGHT_THRESH) && (stats.agc_gain <  GAIN_BRIGHT_THRESH);
            /* 光感周期日志 (500ms 一条) 降为 DEBUG, 避免夜视时刷屏 */
            ESP_LOGD(TAG, "light: exp=0x%06x gain=%.1f dark=%d bright=%d led=%d",
                     (unsigned)stats.aec_exp, stats.agc_gain, dark, bright, led_on);
            if (dark) {
                dark_cnt++;
                bright_cnt = 0;
                if (dark_cnt >= DARK_CNT_TO_ON && !led_on) {
                    gpio_set_level(NIGHT_LED_PIN, 1);
                    led_on = true;
                    dark_cnt = 0;
                    ESP_LOGI(TAG, "LED ON (dark env)");
                }
            } else if (bright) {
                bright_cnt++;
                dark_cnt = 0;
                if (bright_cnt >= BRIGHT_CNT_TO_OFF && led_on) {
                    gpio_set_level(NIGHT_LED_PIN, 0);
                    led_on = false;
                    bright_cnt = 0;
                    ESP_LOGI(TAG, "LED OFF (bright env)");
                }
            } else {
                dark_cnt = 0;
                bright_cnt = 0;
            }
        }
        /* 周期 heap 诊断 (每 10 秒) */
        if (++check_cnt >= 20) {
            check_cnt = 0;
            night_dump_heap("auto");
        }
        vTaskDelay(pdMS_TO_TICKS(LIGHT_CHECK_MS));
    }
    /* 退出夜视: 自动模式才关补光灯 (手动状态保留) */
    if (NIGHT_LED_PIN >= 0 && s_led_manual < 0) {
        gpio_set_level(NIGHT_LED_PIN, 0);
    }
    s_auto_running = false;
    vTaskDelete(NULL);
}

/* ==================== 公开接口 ==================== */
int night_mode_init(void)
{
    if (NIGHT_LED_PIN >= 0) {
        const gpio_config_t led_cfg = {
            .pin_bit_mask = 0,          /* NIGHT_LED_PIN<0 无灯, 此分支不会执行 */
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&led_cfg);
        gpio_set_level(NIGHT_LED_PIN, 0);   /* 默认关补光灯 */
    }
    s_sensor_fd = -1;                   /* sensor 设备改为检测时临时打开, 不常驻 */
    night_dump_heap("init");
    ESP_LOGI(TAG, "night mode init: LED GPIO%d", NIGHT_LED_PIN);
    return 0;
}

int night_mode_set(bool enable)
{
    if (enable == s_night_on) {
        return 0;
    }
    int fd = open(ISP_DEVICE, O_RDWR);
    if (fd < 0) {
        ESP_LOGE(TAG, "open %s failed (errno=%d)", ISP_DEVICE, errno);
        return -1;
    }
    if (enable) {
        /* 黑白夜视: 饱和度=0 灰度 + 亮度/对比度增强; 补光灯由自动任务按光照控制 */
        set_isp_ctrl_clamped(fd, V4L2_CID_BRIGHTNESS, NIGHT_BRIGHTNESS);
        set_isp_ctrl_clamped(fd, V4L2_CID_CONTRAST,   NIGHT_CONTRAST);
        set_isp_ctrl_clamped(fd, V4L2_CID_SATURATION, NIGHT_SATURATION);
        s_night_on = true;
        night_dump_heap("night-on");
        /* 启动补光灯自动控制任务 (检测光照, 暗开灯亮关灯; 无灯时不创建) */
        if (NIGHT_LED_PIN >= 0 && !s_auto_running) {
            s_auto_running = true;
            if (xTaskCreate(night_auto_task, "night_auto", 3072, NULL, 5, NULL) != pdPASS) {
                ESP_LOGE(TAG, "create night_auto task failed");
                s_auto_running = false;
            }
        }
    } else {
        /* 退出夜视: 恢复彩色 + 默认 ISP 参数; 自动任务退出时关补光灯 */
        s_night_on = false;
        set_isp_ctrl_clamped(fd, V4L2_CID_BRIGHTNESS, DAY_BRIGHTNESS);
        set_isp_ctrl_clamped(fd, V4L2_CID_CONTRAST,   DAY_CONTRAST);
        set_isp_ctrl_clamped(fd, V4L2_CID_SATURATION, DAY_SATURATION);
        night_dump_heap("night-off");
    }
    close(fd);
    ESP_LOGI(TAG, "night mode %s", enable ? "ON" : "OFF");
    return 0;
}

int night_mode_set_led(bool enable)
{
    /* 手动 LED 控制: 无补光灯时静默返回 (仅记录状态) */
    s_led_manual = enable ? 1 : 0;
    if (NIGHT_LED_PIN >= 0) {
        gpio_set_level(NIGHT_LED_PIN, enable ? 1 : 0);
    }
    ESP_LOGI(TAG, "LED manual %s (GPIO%d)", enable ? "ON" : "OFF", NIGHT_LED_PIN);
    return 0;
}

bool night_mode_led_is_on(void)
{
    /* 手动状态优先; 自动模式查询实际 GPIO 电平 */
    if (s_led_manual >= 0) {
        return s_led_manual != 0;
    }
    if (NIGHT_LED_PIN < 0) {
        return false;
    }
    return gpio_get_level(NIGHT_LED_PIN) != 0;
}

bool night_mode_is_on(void)
{
    return s_night_on;
}
