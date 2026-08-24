#define _GNU_SOURCE
#include "media/autoir.h"
#include "core/log.h"
#include <imp/imp_isp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/ioctl.h>

#define TAG "AUTOIR"

/* ====== GPIO / IR-CUT 配置 ====== */
#define GPIO_PORT_B_BASE            32
#define PB_TO_GPIO(pin)             (GPIO_PORT_B_BASE + (pin))
#define IRCUTN_GPIO                 PB_TO_GPIO(30)
#define IRCUTP_GPIO                 PB_TO_GPIO(29)
#define IRCUT_OUTPUT_INVERT         0
#define IRCUT_PULSE_US              300000

#define IR_PHOTOSENSOR_GPIO         PB_TO_GPIO(25)
#define IR_PHOTOSENSOR_DARK_LEVEL   1
#define IR_PHOTOSENSOR_USE_GPIO     0

#define IR_ADC_USE_SENSOR           0
#define IR_ADC_ENABLE               0
#define IR_ADC_DISABLE              1
#define IR_ADC_SET_VREF             2
#define IR_ADC_CHANNEL              0
#define IR_ADC_VREF_MV              1800
#define IR_ADC_NIGHT_THRESHOLD_MV   600
#define IR_ADC_DAY_THRESHOLD_MV     900

/* ====== AutoIR AE/BV 阈值 ====== */
#define IMAGE_NIGHT_BV_THRESHOLD    759527U
#define IMAGE_DAY_BV_THRESHOLD      898888U
#define DAY_RGB_DIFF_THRESHOLD      48U
#define DAY_RG_DIFF_THRESHOLD       30U
#define DAY_BG_DIFF_THRESHOLD       30U
#define DAY_SAT_THRESHOLD           23U
#define IMAGE_SWITCH_COUNT          15
#define DAY_ENTRY_CONFIRM_COUNT     8
#define IMAGE_POLL_INTERVAL_US      40000
#define AUTOIR_DEBUG_LOG_INTERVAL_US 500000ULL
#define AUTOIR_STARTUP_WARMUP_US    3000000ULL
#define NIGHT_ENTRY_EV_THRESHOLD    20000ULL
#define NIGHT_ENTRY_LUMA_THRESHOLD  35U
#define NIGHT_ENTRY_SCENE_THRESHOLD 440000U
#define NIGHT_ENTRY_SCENE_RELAXED_THRESHOLD 300000U
#define NIGHT_ENTRY_STABLE_LUMA_THRESHOLD  24U
#define NIGHT_ENTRY_BV_ZERO_THRESHOLD 1U
#define AE_STABLE_TARGET_THRESHOLD  2U
#define AE_STABLE_BV_THRESHOLD      3000U
#define AUTOIR_NIGHT_MIN_DWELL_US   3000000ULL

#define DAY_ENTRY_LUMA_THRESHOLD    42U
#define DAY_ENTRY_EV_MAX            12000ULL
#define DAY_ENTRY_EV_BLOCK          18000ULL
#define DAY_ENTRY_SCENE_MAX         1600000U
#define DAY_ENTRY_TARGET_DELTA_MAX  6U

#define AUTOIR_USE_ISP_RUNNING_MODE_SWITCH 1

/* ====== 模块状态 ====== */
static int   g_ircut_initialized     = 0;
static int   g_ir_sensor_initialized = -1;
static int   g_ir_adc_fd             = -1;
static int   g_ircut_night           = -1;
static volatile int g_night_mode_active = 0;

static unsigned int g_autoir_rg  = 256;
static unsigned int g_autoir_bg  = 256;
static unsigned int g_autoir_sat = 0;

static pthread_t      g_autoir_thread_id;
static volatile int   g_autoir_running = 0;

/* ====== GPIO 辅助函数 ====== */

static int write_text(int fd, const char *text)
{
    if (!text) return -1;
    size_t len = strlen(text);
    return (write(fd, text, len) == (ssize_t)len) ? 0 : -1;
}

static int gpio_export_if_needed(int gpio)
{
    char num[16];
    int fd = open("/sys/class/gpio/export", O_WRONLY);
    if (fd < 0) return -1;
    snprintf(num, sizeof(num), "%d", gpio);
    int ret = write_text(fd, num);
    close(fd);
    if (ret < 0 && errno != EBUSY && errno != EINVAL) return -1;
    return 0;
}

static int gpio_config_output(int gpio)
{
    char path[128];
    int fd, retry;
    if (gpio_export_if_needed(gpio) < 0) return -1;
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/direction", gpio);
    for (fd = -1, retry = 0; fd < 0 && retry < 5; retry++) {
        fd = open(path, O_WRONLY);
        if (fd < 0) usleep(10000);
    }
    if (fd < 0) return -1;
    if (write_text(fd, "out") < 0) { close(fd); return -1; }
    close(fd);
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/active_low", gpio);
    fd = open(path, O_WRONLY);
    if (fd >= 0) { write_text(fd, "0"); close(fd); }
    return 0;
}

static int gpio_config_input(int gpio)
{
    char path[128];
    int fd, retry;
    if (gpio_export_if_needed(gpio) < 0) return -1;
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/direction", gpio);
    for (fd = -1, retry = 0; fd < 0 && retry < 5; retry++) {
        fd = open(path, O_WRONLY);
        if (fd < 0) usleep(10000);
    }
    if (fd < 0) return -1;
    if (write_text(fd, "in") < 0) { close(fd); return -1; }
    close(fd);
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/active_low", gpio);
    fd = open(path, O_WRONLY);
    if (fd >= 0) { write_text(fd, "0"); close(fd); }
    return 0;
}

static int gpio_write_value(int gpio, int value)
{
    char path[128];
    int fd;
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value", gpio);
    fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    int ret = write_text(fd, value ? "1" : "0");
    close(fd);
    return ret;
}

static int gpio_read_value(int gpio)
{
    char path[128];
    char buf[8];
    int fd;
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value", gpio);
    fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    return (buf[0] == '1') ? 1 : 0;
}

/* ====== IR-CUT 控制 ====== */

static int ensure_ircut_gpio_ready(void)
{
    if (g_ircut_initialized) return 0;
    if (gpio_config_output(IRCUTN_GPIO) < 0) return -1;
    if (gpio_config_output(IRCUTP_GPIO) < 0) return -1;
    g_ircut_initialized = 1;
    return 0;
}

static int ensure_ir_sensor_gpio_ready(void)
{
    if (g_ir_sensor_initialized == 1) return 0;
    if (g_ir_sensor_initialized == 0) return -1;
    if (!IR_PHOTOSENSOR_USE_GPIO) { g_ir_sensor_initialized = 0; return -1; }
    if (gpio_config_input(IR_PHOTOSENSOR_GPIO) < 0) {
        g_ir_sensor_initialized = 0;
        return -1;
    }
    g_ir_sensor_initialized = 1;
    return 0;
}

static int read_ir_sensor_level(void)
{
    if (ensure_ir_sensor_gpio_ready() < 0) return -1;
    return gpio_read_value(IR_PHOTOSENSOR_GPIO);
}

static int ensure_ir_adc_ready(void)
{
    char path[64];
    int vref_mv = IR_ADC_VREF_MV;
    if (!IR_ADC_USE_SENSOR) return -1;
    if (g_ir_adc_fd >= 0) return 0;
    snprintf(path, sizeof(path), "/dev/ingenic_adc_aux_%d", IR_ADC_CHANNEL);
    g_ir_adc_fd = open(path, O_RDONLY);
    if (g_ir_adc_fd < 0) return -1;
    if (ioctl(g_ir_adc_fd, IR_ADC_SET_VREF, &vref_mv) < 0) {
        close(g_ir_adc_fd);
        g_ir_adc_fd = -1;
        return -1;
    }
    return 0;
}

static int read_ir_sensor_state(int *mv_out)
{
    long raw_value = 0;
    if (mv_out) *mv_out = -1;

    if (!IR_ADC_USE_SENSOR && !IR_PHOTOSENSOR_USE_GPIO)
        return -1;

    if (ensure_ir_adc_ready() == 0) {
        if (ioctl(g_ir_adc_fd, IR_ADC_ENABLE) == 0) {
            ssize_t n = read(g_ir_adc_fd, &raw_value, sizeof(int));
            ioctl(g_ir_adc_fd, IR_ADC_DISABLE);
            if (n > 0) {
                int mv = (int)(raw_value / 10);
                if (mv_out) *mv_out = mv;
                if (mv <= IR_ADC_NIGHT_THRESHOLD_MV) return 1;
                if (mv >= IR_ADC_DAY_THRESHOLD_MV)  return 0;
                return -1;
            }
        }
    }
    int gpio_level = read_ir_sensor_level();
    if (gpio_level == 0 || gpio_level == 1)
        return (gpio_level == IR_PHOTOSENSOR_DARK_LEVEL) ? 1 : 0;
    return -1;
}

static int set_ircut_mode(int night_mode)
{
    if (g_ircut_night >= 0 && g_ircut_night == (night_mode ? 1 : 0)) return 0;
    int invert        = IRCUT_OUTPUT_INVERT;
    int hw_night_mode = invert ? !night_mode : night_mode;
    int ircutn_value  = hw_night_mode ? 1 : 0;
    int ircutp_value  = hw_night_mode ? 0 : 1;

    if (access("/tmp/setir", F_OK) == 0 || access("/system/init/setir", F_OK) == 0) {
        const char *setir = (access("/tmp/setir", F_OK) == 0)
                            ? "/tmp/setir" : "/system/init/setir";
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "sh %s %d %d", setir, ircutn_value, ircutp_value);
        if (system(cmd) == 0) {
            g_ircut_night = night_mode ? 1 : 0;
            LOG_INFO(TAG, "IRCUT via setir: night=%d n=%d p=%d", night_mode, ircutn_value, ircutp_value);
            return 0;
        }
    }

    if (ensure_ircut_gpio_ready() < 0) {
        g_ircut_initialized = 0;
        if (ensure_ircut_gpio_ready() < 0) {
            LOG_WARN(TAG, "IRCUT gpio init failed");
            return -1;
        }
    }
    gpio_write_value(IRCUTN_GPIO, 0);
    usleep(10000);
    if (gpio_write_value(IRCUTN_GPIO, ircutn_value) < 0) return -1;
    if (gpio_write_value(IRCUTP_GPIO, ircutp_value) < 0) return -1;
    usleep(IRCUT_PULSE_US);
    if (!hw_night_mode) {
        usleep(10000);
        gpio_write_value(IRCUTN_GPIO, ircutp_value);
    }
    g_ircut_night = night_mode ? 1 : 0;
    LOG_INFO(TAG, "IRCUT gpio: night=%d hw=%d n=%d p=%d (readback n=%d p=%d)",
             night_mode, hw_night_mode, ircutn_value, ircutp_value,
             gpio_read_value(IRCUTN_GPIO), gpio_read_value(IRCUTP_GPIO));
    return 0;
}

/* ====== AWB / AE 统计 ====== */

static unsigned int u32_max3(unsigned int a, unsigned int b, unsigned int c)
{
    unsigned int m = a;
    if (b > m) m = b;
    if (c > m) m = c;
    return m;
}

static unsigned int u32_min3(unsigned int a, unsigned int b, unsigned int c)
{
    unsigned int m = a;
    if (b < m) m = b;
    if (c < m) m = c;
    return m;
}

static int autoir_get_awb_statistics(void)
{
    IMPISPAWBStatisInfo awb_zone;
    unsigned int sum_r = 0, sum_g = 0, sum_b = 0;
    unsigned int drop_count = 0;
    int i, j;

    if (IMP_ISP_Tuning_GetAwbStatistics(IMPVI_MAIN, &awb_zone) != 0)
        return -1;

    for (i = 0; i < 15; i++) {
        for (j = 0; j < 15; j++) {
            unsigned char r = awb_zone.awb_r.zone[i][j];
            unsigned char g = awb_zone.awb_g.zone[i][j];
            unsigned char b = awb_zone.awb_b.zone[i][j];
            if (r == 255 || g == 255 || b == 255 || r == 0 || g == 0 || b == 0) {
                drop_count++;
            } else {
                sum_r += r;
                sum_g += g;
                sum_b += b;
            }
        }
    }

    if (drop_count >= 225 || sum_g == 0) {
        g_autoir_rg  = 256;
        g_autoir_bg  = 256;
        g_autoir_sat = 0;
        return 0;
    }

    unsigned int valid = 225 - drop_count;
    unsigned int avg_r = (sum_r * 4) / valid;
    unsigned int avg_g = (sum_g * 4) / valid;
    unsigned int avg_b = (sum_b * 4) / valid;

    if ((avg_r > avg_g) && (avg_b > avg_g))
        g_autoir_sat = 0;
    else
        g_autoir_sat = u32_max3(avg_r, avg_g, avg_b) - u32_min3(avg_r, avg_g, avg_b);

    g_autoir_rg = (sum_r * 256) / sum_g;
    g_autoir_bg = (sum_b * 256) / sum_g;
    return 0;
}

static int autoir_get_ae_stable_stage(void)
{
    IMPISPAeOnlyReadAttr ae0, ae1;
    unsigned int bv_diff;

    if (IMP_ISP_Tuning_GetAeOnlyReadAttr(IMPVI_MAIN, &ae0) != 0) return 0;
    usleep(100000);
    if (IMP_ISP_Tuning_GetAeOnlyReadAttr(IMPVI_MAIN, &ae1) != 0) return 0;

    bv_diff = (ae0.bv > ae1.bv) ? (ae0.bv - ae1.bv) : (ae1.bv - ae0.bv);

    if (ae1.stable == 1) return 3;
    if (AE_STABLE_TARGET_THRESHOLD > (unsigned int)abs((int)ae1.ae_mean - (int)ae1.target)) return 2;
    if (AE_STABLE_BV_THRESHOLD > bv_diff) return 1;
    return 0;
}

static int32_t autoir_get_signed_bv(const IMPISPAeOnlyReadAttr *aeinfo)
{
    if (!aeinfo) return 0;
    return (int32_t)aeinfo->bv;
}

typedef enum {
    AUTOIR_STATE_DAY = 0,
    AUTOIR_STATE_DAY_TO_NIGHT_PENDING,
    AUTOIR_STATE_NIGHT,
    AUTOIR_STATE_NIGHT_TO_DAY_PENDING,
} autoir_state_t;

typedef struct {
    autoir_state_t state;
    unsigned int rg_threshold;
    unsigned int bg_threshold;
    int pending_count;
    uint64_t startup_deadline;
    uint64_t night_hold_deadline;
} autoir_runtime_t;

typedef struct {
    IMPISPAeOnlyReadAttr aeinfo;
    int32_t bv;
    int ir_sensor_state;
    int ir_sensor_mv;
    unsigned int diff_rg;
    unsigned int diff_bg;
    int want_night;
    int want_day;
} autoir_sample_t;

static const char *autoir_state_name(autoir_state_t state)
{
    switch (state) {
    case AUTOIR_STATE_DAY:                  return "DAY";
    case AUTOIR_STATE_DAY_TO_NIGHT_PENDING: return "DAY_TO_NIGHT_PENDING";
    case AUTOIR_STATE_NIGHT:                return "NIGHT";
    case AUTOIR_STATE_NIGHT_TO_DAY_PENDING: return "NIGHT_TO_DAY_PENDING";
    default:                                return "UNKNOWN";
    }
}

static IMPISPRunningMode autoir_state_pipeline_mode(autoir_state_t state)
{
    if (state == AUTOIR_STATE_NIGHT || state == AUTOIR_STATE_NIGHT_TO_DAY_PENDING)
        return IMPISP_RUNNING_MODE_NIGHT;
    return IMPISP_RUNNING_MODE_DAY;
}

static int switch_running_mode(IMPISPRunningMode mode)
{
    /* 切换顺序对齐官方 sample-AutoIR.c:
     *  - day→night: 先切ISP夜视模式，再移开IR-CUT（红外进入）
     *  - night→day: 先合上IR-CUT（挡住红外），再切ISP白天模式
     */
    if (mode == IMPISP_RUNNING_MODE_DAY) {
        if (set_ircut_mode(0) < 0)
            LOG_WARN(TAG, "set_ircut_mode(day) failed");
        g_night_mode_active = 0;
        if (AUTOIR_USE_ISP_RUNNING_MODE_SWITCH &&
            IMP_ISP_Tuning_SetISPRunningMode(IMPVI_MAIN, &mode) != 0) {
            LOG_WARN(TAG, "SetISPRunningMode(DAY) failed");
            return -1;
        }
    } else {
        g_night_mode_active = 1;
        if (AUTOIR_USE_ISP_RUNNING_MODE_SWITCH &&
            IMP_ISP_Tuning_SetISPRunningMode(IMPVI_MAIN, &mode) != 0) {
            g_night_mode_active = 0;
            LOG_WARN(TAG, "SetISPRunningMode(NIGHT) failed");
            return -1;
        }
        if (set_ircut_mode(1) < 0)
            LOG_WARN(TAG, "set_ircut_mode(night) failed");
    }
    return 0;
}

static uint64_t monotonic_us(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static int autoir_should_enter_night(const IMPISPAeOnlyReadAttr *aeinfo,
                                     int ir_sensor_state)
{
    int32_t bv;
    if (!aeinfo) return 0;

    bv = autoir_get_signed_bv(aeinfo);

    if (ir_sensor_state == 1) return 1;
    if (ir_sensor_state == 0) return 0;

    if ((aeinfo->ExposureValue >= NIGHT_ENTRY_EV_THRESHOLD) &&
        (aeinfo->luma <= NIGHT_ENTRY_LUMA_THRESHOLD) &&
        (aeinfo->luma_scence >= NIGHT_ENTRY_SCENE_THRESHOLD))
        return 1;

    if ((bv <= (int32_t)NIGHT_ENTRY_BV_ZERO_THRESHOLD) &&
        (aeinfo->luma <= NIGHT_ENTRY_LUMA_THRESHOLD) &&
        (aeinfo->luma_scence >= NIGHT_ENTRY_SCENE_THRESHOLD))
        return 1;

    if ((aeinfo->stable == 1) &&
        (aeinfo->ExposureValue >= NIGHT_ENTRY_EV_THRESHOLD) &&
        (bv <= (int32_t)NIGHT_ENTRY_BV_ZERO_THRESHOLD) &&
        (aeinfo->luma <= NIGHT_ENTRY_STABLE_LUMA_THRESHOLD) &&
        (aeinfo->luma_scence >= NIGHT_ENTRY_SCENE_RELAXED_THRESHOLD))
        return 1;

    if ((aeinfo->stable == 1) &&
        (bv <= (int32_t)NIGHT_ENTRY_BV_ZERO_THRESHOLD) &&
        (aeinfo->luma <= 10U))
        return 1;

    return 0;
}

static int autoir_should_enter_day(const IMPISPAeOnlyReadAttr *aeinfo,
                                    int ir_sensor_state,
                                    unsigned int diff_rg,
                                    unsigned int diff_bg)
{
    int32_t bv;
    unsigned int target_delta;
    int visibly_lit;
    int clearly_dark;
    if (!aeinfo) return 0;
    bv = autoir_get_signed_bv(aeinfo);
    target_delta = (unsigned int)abs((int)aeinfo->ae_mean - (int)aeinfo->target);
    visibly_lit = (aeinfo->luma >= DAY_ENTRY_LUMA_THRESHOLD) ||
                  (aeinfo->luma_scence <= DAY_ENTRY_SCENE_MAX);
    clearly_dark = (aeinfo->ExposureValue >= DAY_ENTRY_EV_BLOCK) && !visibly_lit;

    if (ir_sensor_state == 0) return 1;
    if (clearly_dark) return 0;

    if ((bv >= 0) &&
        visibly_lit &&
        (bv > IMAGE_DAY_BV_THRESHOLD) &&
        (g_autoir_sat > DAY_SAT_THRESHOLD) &&
        ((diff_rg + diff_bg > DAY_RGB_DIFF_THRESHOLD) ||
         (diff_bg > DAY_BG_DIFF_THRESHOLD)            ||
         (diff_rg > DAY_RG_DIFF_THRESHOLD)))
        return 1;

    if ((bv >= 0) &&
        visibly_lit &&
        (g_autoir_sat > (DAY_SAT_THRESHOLD + 14U)) &&
        (bv > (IMAGE_DAY_BV_THRESHOLD + 102400U)))
        return 1;

    if (visibly_lit &&
        (g_autoir_sat > DAY_SAT_THRESHOLD * 4U) &&
        ((diff_rg + diff_bg > DAY_RGB_DIFF_THRESHOLD) ||
         (diff_bg > DAY_BG_DIFF_THRESHOLD)            ||
         (diff_rg > DAY_RG_DIFF_THRESHOLD)))
        return 1;

    if ((aeinfo->ExposureValue <= DAY_ENTRY_EV_MAX) &&
        visibly_lit &&
        ((aeinfo->stable == 1) || (target_delta <= DAY_ENTRY_TARGET_DELTA_MAX)))
        return 1;

    return 0;
}

static int autoir_enter_night_mode(autoir_runtime_t *runtime,
                                   const autoir_sample_t *sample)
{
    if (!runtime || !sample) return -1;

    LOG_INFO(TAG, "AutoIR → NIGHT: bv=%d ev=%llu luma=%u scene=%u sensor=%d mv=%d",
             sample->bv, (unsigned long long)sample->aeinfo.ExposureValue,
             sample->aeinfo.luma, sample->aeinfo.luma_scence,
             sample->ir_sensor_state, sample->ir_sensor_mv);

    if (switch_running_mode(IMPISP_RUNNING_MODE_NIGHT) != 0) return -1;
    runtime->state = AUTOIR_STATE_NIGHT;
    runtime->pending_count = 0;

    usleep(1000000);
    {
        int stage = 0;
        uint64_t wait_deadline = monotonic_us() + 3000000ULL;
        do {
            usleep(100000);
            stage = autoir_get_ae_stable_stage();
        } while (stage < 2 && g_autoir_running && monotonic_us() < wait_deadline);
        LOG_INFO(TAG, "AE stage %d after NIGHT stabilisation", stage);
    }

    if (autoir_get_awb_statistics() == 0) {
        runtime->rg_threshold = g_autoir_rg;
        runtime->bg_threshold = g_autoir_bg;
        LOG_INFO(TAG, "Night baseline: rg=%u bg=%u sat=%u",
                 runtime->rg_threshold, runtime->bg_threshold, g_autoir_sat);
    } else {
        runtime->rg_threshold = 0;
        runtime->bg_threshold = 0;
    }

    usleep(1000000);
    runtime->night_hold_deadline = monotonic_us() + AUTOIR_NIGHT_MIN_DWELL_US;
    return 0;
}

static int autoir_enter_day_mode(autoir_runtime_t *runtime,
                                 const autoir_sample_t *sample)
{
    if (!runtime || !sample) return -1;

    LOG_INFO(TAG, "AutoIR → DAY: bv=%d ev=%llu luma=%u scene=%u sat=%u diff_rg=%u diff_bg=%u sensor=%d mv=%d",
             sample->bv, (unsigned long long)sample->aeinfo.ExposureValue,
             sample->aeinfo.luma, sample->aeinfo.luma_scence,
             g_autoir_sat, sample->diff_rg, sample->diff_bg,
             sample->ir_sensor_state, sample->ir_sensor_mv);

    if (switch_running_mode(IMPISP_RUNNING_MODE_DAY) != 0) return -1;
    runtime->state = AUTOIR_STATE_DAY;
    runtime->pending_count = 0;
    runtime->rg_threshold = 0;
    runtime->bg_threshold = 0;
    runtime->night_hold_deadline = 0;
    return 0;
}

static void autoir_log_realtime_state(autoir_state_t state,
                                      int pending_count,
                                      const IMPISPAeOnlyReadAttr *aeinfo,
                                      int ir_sensor_state,
                                      int ir_sensor_mv,
                                      int enter_night,
                                      int enter_day,
                                      unsigned int diff_rg,
                                      unsigned int diff_bg,
                                      uint64_t startup_deadline,
                                      uint64_t night_hold_deadline)
{
    static uint64_t last_log_ts = 0;
    uint64_t now;
    uint64_t warmup_left_ms = 0;
    uint64_t night_hold_left_ms = 0;
    int32_t bv;
    IMPISPRunningMode mode;
    int night_count;
    int day_count;

    if (!aeinfo) return;

    bv = autoir_get_signed_bv(aeinfo);
    mode = autoir_state_pipeline_mode(state);
    night_count = (state == AUTOIR_STATE_DAY_TO_NIGHT_PENDING) ? pending_count : 0;
    day_count   = (state == AUTOIR_STATE_NIGHT_TO_DAY_PENDING) ? pending_count : 0;

    now = monotonic_us();
    if (now == 0) return;
    if (last_log_ts != 0 && (now - last_log_ts) < AUTOIR_DEBUG_LOG_INTERVAL_US)
        return;
    last_log_ts = now;

    if (now < startup_deadline)
        warmup_left_ms = (startup_deadline - now) / 1000ULL;
    if (now < night_hold_deadline)
        night_hold_left_ms = (night_hold_deadline - now) / 1000ULL;

    LOG_DEBUG(TAG,
             "DEBUG state=%s mode=%s bv=%d ev=%llu luma=%u scene=%u stable=%d "
             "awb_rg=%u awb_bg=%u sat=%u diff_rg=%u diff_bg=%u ir_state=%d ir_mv=%d "
             "to_night=%d to_day=%d night_cnt=%d day_cnt=%d warmup_ms=%llu night_hold_ms=%llu",
             autoir_state_name(state),
             (mode == IMPISP_RUNNING_MODE_DAY) ? "DAY" : "NIGHT",
             bv,
             (unsigned long long)aeinfo->ExposureValue,
             aeinfo->luma, aeinfo->luma_scence, aeinfo->stable,
             g_autoir_rg, g_autoir_bg, g_autoir_sat,
             diff_rg, diff_bg,
             ir_sensor_state, ir_sensor_mv,
             enter_night, enter_day, night_count, day_count,
             (unsigned long long)warmup_left_ms,
             (unsigned long long)night_hold_left_ms);
}

/* ====== AutoIR 线程 ====== */

static void *autoir_thread_func(void *arg)
{
    autoir_runtime_t runtime;
    (void)arg;

    memset(&runtime, 0, sizeof(runtime));
    runtime.state = AUTOIR_STATE_DAY;
    runtime.startup_deadline = monotonic_us() + AUTOIR_STARTUP_WARMUP_US;
    set_ircut_mode(0);

    int ae_fail_count = 0;

    while (g_autoir_running) {
        autoir_sample_t sample;
        uint64_t now_us = monotonic_us();

        memset(&sample, 0, sizeof(sample));
        sample.ir_sensor_mv    = -1;
        sample.ir_sensor_state = -1;

        if (IMP_ISP_Tuning_GetAeOnlyReadAttr(IMPVI_MAIN, &sample.aeinfo) != 0) {
            ae_fail_count++;
            if (ae_fail_count == 1)
                LOG_WARN(TAG, "GetAeOnlyReadAttr failed, will retry...");
            else if (ae_fail_count == 10)
                LOG_WARN(TAG, "GetAeOnlyReadAttr failed %d times, reducing poll rate", ae_fail_count);
            usleep(ae_fail_count >= 10 ? 2000000 : IMAGE_POLL_INTERVAL_US);
            continue;
        }
        ae_fail_count = 0;
        sample.bv = autoir_get_signed_bv(&sample.aeinfo);
        sample.ir_sensor_state = read_ir_sensor_state(&sample.ir_sensor_mv);

        if (autoir_get_awb_statistics() != 0) {
            g_autoir_rg = g_autoir_bg = g_autoir_sat = 0;
        }

        if (autoir_state_pipeline_mode(runtime.state) == IMPISP_RUNNING_MODE_NIGHT) {
            sample.diff_rg = (g_autoir_rg > runtime.rg_threshold)
                           ? (g_autoir_rg - runtime.rg_threshold)
                           : (runtime.rg_threshold - g_autoir_rg);
            sample.diff_bg = (g_autoir_bg > runtime.bg_threshold)
                           ? (g_autoir_bg - runtime.bg_threshold)
                           : (runtime.bg_threshold - g_autoir_bg);
        }

        if (autoir_state_pipeline_mode(runtime.state) == IMPISP_RUNNING_MODE_DAY &&
            now_us >= runtime.startup_deadline) {
            sample.want_night = autoir_should_enter_night(&sample.aeinfo,
                                                          sample.ir_sensor_state);
        }

        if (autoir_state_pipeline_mode(runtime.state) == IMPISP_RUNNING_MODE_NIGHT &&
            now_us >= runtime.night_hold_deadline) {
            sample.want_day = autoir_should_enter_day(&sample.aeinfo,
                                                      sample.ir_sensor_state,
                                                      sample.diff_rg,
                                                      sample.diff_bg);
        }

        switch (runtime.state) {
        case AUTOIR_STATE_DAY:
            runtime.pending_count = 0;
            if (now_us >= runtime.startup_deadline && sample.want_night) {
                runtime.state = AUTOIR_STATE_DAY_TO_NIGHT_PENDING;
                runtime.pending_count = 1;
                LOG_INFO(TAG, "AutoIR 候选进夜视: bv=%d ev=%llu luma=%u scene=%u sensor=%d mv=%d",
                         sample.bv, (unsigned long long)sample.aeinfo.ExposureValue,
                         sample.aeinfo.luma, sample.aeinfo.luma_scence,
                         sample.ir_sensor_state, sample.ir_sensor_mv);
            }
            break;

        case AUTOIR_STATE_DAY_TO_NIGHT_PENDING:
            if (now_us < runtime.startup_deadline) {
                runtime.state = AUTOIR_STATE_DAY;
                runtime.pending_count = 0;
                break;
            }
            if (!sample.want_night) {
                LOG_INFO(TAG, "AutoIR 取消进夜视候选: bv=%d ev=%llu luma=%u scene=%u",
                         sample.bv, (unsigned long long)sample.aeinfo.ExposureValue,
                         sample.aeinfo.luma, sample.aeinfo.luma_scence);
                runtime.state = AUTOIR_STATE_DAY;
                runtime.pending_count = 0;
                break;
            }
            if (++runtime.pending_count > IMAGE_SWITCH_COUNT) {
                if (autoir_enter_night_mode(&runtime, &sample) != 0) {
                    runtime.state = AUTOIR_STATE_DAY;
                    runtime.pending_count = 0;
                }
            }
            break;

        case AUTOIR_STATE_NIGHT:
            runtime.pending_count = 0;
            if (now_us >= runtime.night_hold_deadline && sample.want_day) {
                runtime.state = AUTOIR_STATE_NIGHT_TO_DAY_PENDING;
                runtime.pending_count = 1;
                LOG_INFO(TAG, "AutoIR 候选回白天: bv=%d ev=%llu luma=%u scene=%u sat=%u diff_rg=%u diff_bg=%u sensor=%d mv=%d",
                         sample.bv, (unsigned long long)sample.aeinfo.ExposureValue,
                         sample.aeinfo.luma, sample.aeinfo.luma_scence,
                         g_autoir_sat, sample.diff_rg, sample.diff_bg,
                         sample.ir_sensor_state, sample.ir_sensor_mv);
            }
            break;

        case AUTOIR_STATE_NIGHT_TO_DAY_PENDING:
            if (now_us < runtime.night_hold_deadline) {
                runtime.state = AUTOIR_STATE_NIGHT;
                runtime.pending_count = 0;
                break;
            }
            if (!sample.want_day) {
                LOG_INFO(TAG, "AutoIR 取消回白天候选: bv=%d ev=%llu luma=%u scene=%u sat=%u diff_rg=%u diff_bg=%u",
                         sample.bv, (unsigned long long)sample.aeinfo.ExposureValue,
                         sample.aeinfo.luma, sample.aeinfo.luma_scence,
                         g_autoir_sat, sample.diff_rg, sample.diff_bg);
                runtime.state = AUTOIR_STATE_NIGHT;
                runtime.pending_count = 0;
                break;
            }
            if (++runtime.pending_count > DAY_ENTRY_CONFIRM_COUNT) {
                if (autoir_enter_day_mode(&runtime, &sample) != 0) {
                    runtime.state = AUTOIR_STATE_NIGHT;
                    runtime.pending_count = 0;
                }
            }
            break;
        }

        autoir_log_realtime_state(runtime.state, runtime.pending_count,
                                  &sample.aeinfo,
                                  sample.ir_sensor_state, sample.ir_sensor_mv,
                                  sample.want_night, sample.want_day,
                                  sample.diff_rg, sample.diff_bg,
                                  runtime.startup_deadline,
                                  runtime.night_hold_deadline);

        usleep(IMAGE_POLL_INTERVAL_US);
    }
    return NULL;
}

/* ====== 对外接口 ====== */

int autoir_start(void)
{
    g_autoir_running = 1;
    if (pthread_create(&g_autoir_thread_id, NULL, autoir_thread_func, NULL) != 0) {
        g_autoir_running = 0;
        return -1;
    }
    LOG_INFO(TAG, "AutoIR thread started");
    return 0;
}

void autoir_stop(void)
{
    if (g_autoir_running) {
        g_autoir_running = 0;
        pthread_join(g_autoir_thread_id, NULL);
        LOG_INFO(TAG, "AutoIR thread stopped");
    }
    if (g_ir_adc_fd >= 0) {
        close(g_ir_adc_fd);
        g_ir_adc_fd = -1;
    }
    g_ircut_night           = -1;
    g_ircut_initialized     = 0;
    g_ir_sensor_initialized = -1;
}

/* ======================================================================
 * 客户端 AWB —— 被动旁路（规避 tisp_awb_ct_detect_simd_3 BNEL 崩溃）
 * ====================================================================== */

static int g_cawb_open = 0;

static int client_awb_open(void *priv, IMPISPAwbInitAttr *attr)
{
    (void)priv; (void)attr;
    g_cawb_open = 1;
    LOG_INFO(TAG, "Client AWB opened");
    return 0;
}

static void client_awb_close(void *priv)
{
    (void)priv;
    g_cawb_open = 0;
    LOG_INFO(TAG, "Client AWB closed");
}

static void client_awb_handle(void *priv, IMPISPAwbInfo *info, IMPISPAwbAttr *attr)
{
    (void)priv;
    {
        static int log_countdown = 0;
        if (log_countdown <= 0) {
            LOG_DEBUG(TAG, "AWB cb: night=%d open=%d cur_r=%u cur_b=%u statis_r=%u statis_b=%u",
                     g_night_mode_active, g_cawb_open,
                     info ? info->cur_r_gain : 0,
                     info ? info->cur_b_gain : 0,
                     info ? info->r_gain_statis : 0,
                     info ? info->b_gain_statis : 0);
            log_countdown = 60;
        }
        log_countdown--;
    }

    if (!g_cawb_open) {
        attr->change = 0;
        return;
    }

    /* 被动模式：只注册回调阻断崩溃路径，不下发自定义增益 */
    attr->change = 0;
}

static IMPISPAwbAlgoFunc g_client_awb_func = {
    .priv_data = NULL,
    .open      = client_awb_open,
    .close     = client_awb_close,
    .handle    = client_awb_handle,
    .notify    = NULL,
};

IMPISPAwbAlgoFunc *autoir_get_client_awb_func(void)
{
    return &g_client_awb_func;
}

void autoir_stop_client_awb(void)
{
    g_cawb_open = 0;
    LOG_INFO(TAG, "Client AWB silenced (teardown guard)");
}
