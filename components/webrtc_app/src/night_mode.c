/**
 * @file night_mode.c
 * @brief 夜视模式 — 黑白夜视 (ISP 灰度) + 红外 LED 自动补光 + WS2812 白光补光灯 (手动)
 *
 * 硬件 (目标板; ⚠️ 本板没有 IRCUT 滤波片):
 *   IO28 = 红外 LED: 高电平点亮 (经驱动电路), 只做开关不调光.
 *          夜视 = ISP 饱和度=0 (灰度) + 红外 LED 补光, 暗环境自动开、亮环境自动关.
 *   IO29 = WS2812 x5 (单总线): 摄像头白光补光灯, {"type":"led"} 手动开关
 *          (驱动见 components/ws2812; 全白/熄灭).
 *          ⚠️ 2026-10-16 产品定稿: **补光灯亮 = 手动照明 -> 画面按"白天"显示**
 *          亮: 立即切彩色 + 红外灭 (测光暂停); 灭: 恢复自动判定 (暗 -> ~2s 回夜视).
 *   ⚠️ 2026-10-26 用户明确定义: **IO28 = 红外 LED、IO29 = WS2812**
 *      (取代 2026-10-16 的对调记录, 以本次为准).
 *
 * 默认状态 (2026-10-16 产品定稿): **上电即启用自动夜视** (s_night_on 默认 true,
 *   按环境光自动判昼夜); App 设置页「夜视模式」开关可关/开 (带 confirm), force 强制黑白.
 *
 * 命令 (MQTT device/{no}/cmd -> mqtt_signal.c):
 *   {"type":"night","enable":true}               启用夜视: 按环境光自动切 黑白+红外 / 彩色
 *   {"type":"night","enable":true,"force":true}  强制夜视: 不测光, 红外常开 + 固定黑白
 *   {"type":"night","enable":false}              关闭夜视: 红外灯灭 + 立即恢复彩色
 *   {"type":"led","enable":true|false}           WS2812 白光补光灯; 亮=画面按"白天"显示, 灭=恢复自动判定
 *
 * 测光数据源: /dev/video0 的 AE 回读值 (V4L2_CID_EXPOSURE 曝光行数占比 +
 * V4L2_CID_GAIN 增益倍数) — esp_video ISP 自动曝光每周期把结果回写到 sensor,
 * 暗环境曝光/增益双双拉满.
 * ⚠️ SC2336 驱动不支持 V4L2_CID_CAMERA_STATS (不能读 AE 原始统计).
 * ⚠️ 与 IRCUT 版 demo 的关键差异: 本板"进夜视"会开红外灯改变画面亮度 ->
 *    AE 可能判"亮"自激, 故进入夜视后有 NIGHT_MIN_DWELL_MS 最短保持期
 *    (期间忽略"亮"判定; 阈值/dwell 按串口日志实测微调).
 */
#include <string.h>
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "linux/videodev2.h"
#include "linux/v4l2-controls.h"
#include "esp_video_ioctl.h"
#include "ws2812.h"
#include "night_mode.h"
#include "mqttClient.h"
#include "bles.h"

#define TAG "NIGHT"

/* ==================== 硬件引脚 ==================== */
#define IR_LED_PIN          GPIO_NUM_28     /* 红外 LED (夜视补光; 2026-10-26 用户明确定义: IO28) */
#define IR_LED_ON_LEVEL     1               /* 已确认: 高电平点亮 (保留单点宏便于硬件改版) */

#define ISP_DEVICE          "/dev/video20"  /* ISP 设备 (亮度/对比度/饱和度) */
#define SENSOR_DEV          "/dev/video0"   /* sensor 设备 (AE 回读) */

/* ---- ISP 参数: 黑白夜视 (饱和度=0 灰度 + 亮度/对比度增强) ---- */
#define NIGHT_BRIGHTNESS    40
#define NIGHT_CONTRAST      160
#define NIGHT_SATURATION    0
/* ---- ISP 参数: 日间默认 ---- */
#define DAY_BRIGHTNESS      0
#define DAY_CONTRAST        128
#define DAY_SATURATION      128

/* ---- 自动日夜判定阈值 (AE 回读值; 按串口 DEBUG 日志 "light: exp=.. gain=.." 实测微调) ----
 * 暗: 曝光 >= 85% 满曝光 且 增益 >= 8x   -> 进夜视 (开红外灯)
 * 亮: 曝光 <= 45% 满曝光 且 增益 <= 3x   -> 回白天 (关红外灯)
 * 中间地带维持现状 (迟滞防振荡) */
#define LIGHT_EXP_DARK_FRAC     0.85f
#define LIGHT_EXP_BRIGHT_FRAC   0.45f
#define LIGHT_GAIN_DARK_X       8.0f
#define LIGHT_GAIN_BRIGHT_X     3.0f
#define DARK_CNT_TO_NIGHT       2           /* 连续 N 次判定暗 -> 进夜视 */
#define BRIGHT_CNT_TO_DAY       4           /* 连续 N 次判定亮 -> 回白天 */
#define LIGHT_CHECK_MS          1000        /* 测光周期 */

/* 进入夜视后的最短保持期: 期间忽略"亮"判定.
 * 开红外灯会抬亮画面 -> AE 可能立刻判亮 -> 防 开灯/关灯 自激循环.
 * 参考仓库 legacy AutoIR demo (君正) 的 min dwell 3s; 初始取 10s, 实测定. */
#define NIGHT_MIN_DWELL_MS      10000

static volatile bool s_night_on = true;     /* 夜视功能已启用 (开关状态)
                                             * 2026-10-16 产品定稿: 默认开启 (上电即自动判昼夜);
                                             * App 设置页开关可关/开 (带 confirm), force 强制黑白 */
static volatile bool s_force = false;       /* 强制夜视: true 时跳过测光固定黑白+红外 */
static bool s_cur_night = false;            /* 当前实际状态: true=黑白夜视 (红外开) */
static bool s_monitor_started = false;      /* 测光任务已创建 (常驻) */
static SemaphoreHandle_t s_mutex = NULL;    /* 状态切换互斥 (命令与测光任务可能并发) */
static bool s_light_warned = false;         /* 测光失败告警只打一次, 避免刷屏 */
static int64_t s_night_enter_ms = 0;        /* 进入夜视的时刻 (dwell 判定用) */
static volatile bool s_fill_on = false;     /* WS2812 补光灯亮 = 手动照明 -> 画面按"白天"显示
                                             * (2026-10-16 产品定稿: 亮灯即彩色+红外灭, 测光暂停) */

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

/* 读取环境光强度 (AE 回读), 返回 0 成功.
 *   exp_frac: 当前曝光 / 最大曝光 (0~1, 越大越暗)
 *   gain_x:   当前增益倍数 (菜单值/1000); 读不到时为 -1 (只用曝光判定)
 * 每次测光临时 open/close /dev/video0 (不常驻, 避免长期占用视频设备/影响编码器重建).
 * esp_video 多 open 引用计数, 短暂打开安全. */
static int read_light(float *exp_frac, float *gain_x)
{
    int fd = open(SENSOR_DEV, O_RDWR);
    if (fd < 0) {
        if (!s_light_warned) {
            ESP_LOGW(TAG, "open %s failed (errno=%d), auto day/night detect disabled", SENSOR_DEV, errno);
            s_light_warned = true;
        }
        return -1;
    }

    /* 最大曝光行数 (VTS-6, 随帧率/格式变化, 每次重新查询) */
    struct v4l2_query_ext_ctrl qc;
    memset(&qc, 0, sizeof(qc));
    qc.id = V4L2_CID_EXPOSURE;
    if (ioctl(fd, VIDIOC_QUERY_EXT_CTRL, &qc) != 0 || qc.maximum <= 0) {
        if (!s_light_warned) {
            ESP_LOGW(TAG, "query exposure range failed (errno=%d), auto day/night detect disabled", errno);
            s_light_warned = true;
        }
        close(fd);
        return -1;
    }

    struct v4l2_ext_controls controls;
    struct v4l2_ext_control ctrl;
    memset(&controls, 0, sizeof(controls));
    memset(&ctrl, 0, sizeof(ctrl));
    controls.ctrl_class = V4L2_CID_CAMERA_CLASS;
    controls.count = 1;
    controls.controls = &ctrl;

    /* 当前曝光行数 (ISP 自动曝光每周期回写) */
    ctrl.id = V4L2_CID_EXPOSURE;
    ctrl.value = 0;
    if (ioctl(fd, VIDIOC_G_EXT_CTRLS, &controls) != 0) {
        if (!s_light_warned) {
            ESP_LOGW(TAG, "read exposure failed (errno=%d), auto day/night detect disabled", errno);
            s_light_warned = true;
        }
        close(fd);
        return -1;
    }
    *exp_frac = (float)ctrl.value / (float)qc.maximum;

    /* 当前增益: 先读枚举索引, 再查菜单得实际倍数 (值单位 x1000) */
    *gain_x = -1.0f;
    ctrl.id = V4L2_CID_GAIN;
    ctrl.value = 0;
    if (ioctl(fd, VIDIOC_G_EXT_CTRLS, &controls) == 0) {
        struct v4l2_querymenu qm;
        memset(&qm, 0, sizeof(qm));
        qm.id = V4L2_CID_GAIN;
        qm.index = (uint32_t)ctrl.value;
        if (ioctl(fd, VIDIOC_QUERYMENU, &qm) == 0) {
            *gain_x = (float)qm.value / 1000.0f;
        }
    }

    close(fd);
    return 0;
}

/* 打印 heap 诊断 (internal/PSRAM 空闲) — 周期调用, 降为 DEBUG */
static void night_dump_heap(const char *where)
{
    ESP_LOGD(TAG, "heap[%s]: internal free=%u, psram free=%u, psram maxblk=%u", where,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
}

/* ==================== 实时画面状态上报 (night_view) ====================
 * {"type":"event","event":"night_view","value":0|1}  1=夜间黑白(红外开), 0=白天彩色
 * → device/{no}/event → EMQX 规则 → 后端 WebHook → WS device_event → App 角标刷新.
 * 上报时机: 状态变化 / 开机初始化 / night 与 led 命令受理 / 观看者加入流(join).
 * ⚠️ 与 S3 的 night_state(设置态, 后端同步 device_settings.night)是不同事件, 勿混用. */
static void report_view_state(bool night)
{
    const char *did = ble_get_device_id();
    char topic[96];
    snprintf(topic, sizeof(topic), "device/%s/event", (did && did[0]) ? did : "unknown");
    char payload[80];
    snprintf(payload, sizeof(payload),
             "{\"type\":\"event\",\"event\":\"night_view\",\"value\":%d}", night ? 1 : 0);
    if (!mqtt_client_publish_async(topic, payload, 1, 0)) {
        ESP_LOGD(TAG, "report night_view skipped (mqtt busy/offline)");
    }
}

/* ==================== 红外 LED / ISP 控制 ==================== */
/* 红外 LED 开/关 (高电平点亮; 驱动电路极性改版时只改 IR_LED_ON_LEVEL) */
static void ir_led_set(bool on)
{
    gpio_set_level(IR_LED_PIN, on ? IR_LED_ON_LEVEL : !IR_LED_ON_LEVEL);
}

/* 按夜/昼设置 ISP (夜: 灰度+增强; 昼: 默认彩色) */
static void apply_isp(bool night)
{
    int fd = open(ISP_DEVICE, O_RDWR);
    if (fd < 0) {
        ESP_LOGE(TAG, "open %s failed (errno=%d)", ISP_DEVICE, errno);
        return;
    }
    if (night) {
        set_isp_ctrl_clamped(fd, V4L2_CID_BRIGHTNESS, NIGHT_BRIGHTNESS);
        set_isp_ctrl_clamped(fd, V4L2_CID_CONTRAST,   NIGHT_CONTRAST);
        set_isp_ctrl_clamped(fd, V4L2_CID_SATURATION, NIGHT_SATURATION);
    } else {
        set_isp_ctrl_clamped(fd, V4L2_CID_BRIGHTNESS, DAY_BRIGHTNESS);
        set_isp_ctrl_clamped(fd, V4L2_CID_CONTRAST,   DAY_CONTRAST);
        set_isp_ctrl_clamped(fd, V4L2_CID_SATURATION, DAY_SATURATION);
    }
    close(fd);
}

/* 状态切换: 红外 LED 开/关 + ISP 黑白/彩色. 仅在状态变化时动作 */
static void apply_night_state(bool night)
{
    if (s_mutex) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
    }
    if (night != s_cur_night) {
        ir_led_set(night);
        apply_isp(night);
        s_cur_night = night;
        if (night) {
            s_night_enter_ms = esp_timer_get_time() / 1000;     /* dwell 起点 */
        }
        ESP_LOGI(TAG, "state -> %s (IR LED %s)",
                 night ? "NIGHT/B&W" : "DAY/color", night ? "on" : "off");
        night_dump_heap(night ? "night" : "day");
        report_view_state(night);   /* 上报实时画面状态 (App 角标日夜刷新) */
    }
    if (s_mutex) {
        xSemaphoreGive(s_mutex);
    }
}

/* ==================== 自动日夜测光任务 (常驻) ====================
 * 夜视 "自动" 模式 (enable=true 且 force=false) 下按周期测光判日夜:
 * 暗 -> 黑白+红外, 亮 -> 彩色; 带迟滞 + 进入夜视后的最短保持期 (防开灯自激).
 * 任务常驻 (夜视关闭时仅休眠等待), 避免"关/开切换时任务退出重建"的竞态. */
static void night_monitor_task(void *arg)
{
    int dark_cnt = 0, bright_cnt = 0, dump_cnt = 0;
    for (;;) {
        if (s_night_on && !s_force) {
            float exp_frac = 0.0f, gain_x = -1.0f;
            if (read_light(&exp_frac, &gain_x) == 0) {
                bool gain_ok = (gain_x >= 0.0f);    /* 增益读不到时只用曝光判定 */
                bool dark   = (exp_frac >= LIGHT_EXP_DARK_FRAC) &&
                              (!gain_ok || gain_x >= LIGHT_GAIN_DARK_X);
                bool bright = (exp_frac <= LIGHT_EXP_BRIGHT_FRAC) &&
                              (!gain_ok || gain_x <= LIGHT_GAIN_BRIGHT_X);
                if (gain_ok) {
                    ESP_LOGD(TAG, "light: exp=%d%% gain=%.1fx dark=%d bright=%d night=%d",
                             (int)(exp_frac * 100.0f), gain_x, (int)dark, (int)bright, (int)s_cur_night);
                } else {
                    ESP_LOGD(TAG, "light: exp=%d%% gain=n/a dark=%d bright=%d night=%d",
                             (int)(exp_frac * 100.0f), (int)dark, (int)bright, (int)s_cur_night);
                }
                if (dark && !s_cur_night && !s_fill_on) {
                    bright_cnt = 0;
                    if (++dark_cnt >= DARK_CNT_TO_NIGHT) {
                        dark_cnt = 0;
                        ESP_LOGI(TAG, "dark detected -> night vision on (IR LED + B&W)");
                        apply_night_state(true);
                    }
                } else if (bright && s_cur_night) {
                    dark_cnt = 0;
                    /* 最短保持期内忽略"亮"判定 (防开红外灯抬亮画面导致自激) */
                    if ((esp_timer_get_time() / 1000 - s_night_enter_ms) < NIGHT_MIN_DWELL_MS) {
                        bright_cnt = 0;
                    } else if (++bright_cnt >= BRIGHT_CNT_TO_DAY) {
                        bright_cnt = 0;
                        ESP_LOGI(TAG, "bright detected -> back to day (IR LED off)");
                        apply_night_state(false);
                    }
                } else {
                    dark_cnt = 0;
                    bright_cnt = 0;
                }
            }
        } else {
            dark_cnt = 0;
            bright_cnt = 0;
        }
        /* 周期 heap 诊断 (每 30 秒) */
        if (++dump_cnt >= 30) {
            dump_cnt = 0;
            night_dump_heap("monitor");
        }
        vTaskDelay(pdMS_TO_TICKS(LIGHT_CHECK_MS));
    }
}

/* ==================== 公开接口 ==================== */
int night_mode_init(void)
{
    static bool s_inited = false;
    if (s_inited) {
        return 0;
    }

    const gpio_config_t ir_cfg = {
        .pin_bit_mask = (1ULL << IR_LED_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&ir_cfg);
    gpio_set_level(IR_LED_PIN, !IR_LED_ON_LEVEL);   /* 默认关红外灯 */

    /* WS2812 白光补光灯 (IO29 x5): 初始化并清空熄灭 (上电灭) */
    if (ws2812_init() != 0) {
        ESP_LOGW(TAG, "ws2812 init failed (fill light unavailable)");
    }

    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
    }
    if (!s_monitor_started) {
        /* 媒体核 CPU1 (2026-10-20 修复文档): 测光/I2C 读写不与网络任务抢占 CPU0 */
        s_monitor_started = (xTaskCreatePinnedToCore(night_monitor_task, "night_mon", 3584, NULL, 5, NULL, 1) == pdPASS);
        if (!s_monitor_started) {
            ESP_LOGE(TAG, "create night monitor task failed");
        }
    }

    /* 上电同步为"白天": 红外灯关 + ISP 默认 (保证软硬件状态一致) */
    s_cur_night = true;
    apply_night_state(false);

    night_dump_heap("init");
    ESP_LOGI(TAG, "night mode init: IR LED IO%d (active %s), fill light WS2812 x5 IO29, dwell=%ds, default=%s",
             IR_LED_PIN, IR_LED_ON_LEVEL ? "high" : "low", NIGHT_MIN_DWELL_MS / 1000,
             s_night_on ? "ON (auto day/night)" : "OFF");
    report_view_state(s_cur_night);     /* 开机上报初始状态 (MQTT 未连时后续 join/命令会补报) */
    s_inited = true;
    return 0;
}

int night_mode_set(bool enable, bool force)
{
    if (force) {
        enable = true;                  /* force 隐含 enable */
    }
    if (enable && force) {
        /* 强制夜视: 不测光, 固定 红外常开 + 黑白 */
        s_night_on = true;
        s_force = true;
        apply_night_state(true);
        ESP_LOGI(TAG, "night mode ON (force, no auto detect)");
    } else if (enable) {
        /* 自动夜视: 测光任务按环境光切换 (任务常驻, 下一轮立即测光) */
        s_night_on = true;
        s_force = false;
        ESP_LOGI(TAG, "night mode ON (auto day/night by camera AE, dwell=%ds)", NIGHT_MIN_DWELL_MS / 1000);
    } else {
        /* 关闭夜视: 立即恢复白天 (红外灯灭 + 彩色) */
        s_night_on = false;
        s_force = false;
        apply_night_state(false);
        ESP_LOGI(TAG, "night mode OFF (day color)");
    }
    report_view_state(s_cur_night);     /* 命令受理后上报当前实时状态 (即使状态未变) */
    return 0;
}

int night_mode_set_led(bool enable)
{
    /* WS2812 x5 白光补光灯开关 (全白/熄灭)
     * 2026-10-16 产品定稿: 补光灯亮 = 手动照明 -> 画面立即按"白天"显示
     *   (彩色 + 红外灭); 测光任务在补光期间跳过暗判定; 熄灭后恢复自动判定. */
    int ret = ws2812_set_power(enable);
    if (ret != 0) {
        ESP_LOGW(TAG, "fill light %s failed (err=%d)", enable ? "ON" : "OFF", ret);
        return ret;
    }
    s_fill_on = enable;
    ESP_LOGI(TAG, "fill light (WS2812 x5) %s", enable ? "ON" : "OFF");
    if (enable && s_cur_night) {
        ESP_LOGI(TAG, "fill light on -> force DAY/color display (manual illumination)");
        apply_night_state(false);
    }
    report_view_state(s_cur_night);     /* 补光开关后上报当前实时状态 */
    return 0;
}

void night_mode_report_view(void)
{
    report_view_state(s_cur_night);
}

bool night_mode_led_is_on(void)
{
    return ws2812_is_on();
}

bool night_mode_is_on(void)
{
    return s_night_on;
}

bool night_mode_is_night(void)
{
    return s_cur_night;
}
