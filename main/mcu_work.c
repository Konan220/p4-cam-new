/**
 * @file mcu_work.c
 * @brief MCU 作业状态跟踪 —— 清扫中拒绝 OTA（协议见 mcu_work.h）
 */
#include "mcu_work.h"
#include "config.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"

#include <stdlib.h>
#include <string.h>

static const char *TAG = "MCU_WORK";

/* run_status 未知 / 空闲 / 作业中 */
#define RUN_UNKNOWN (-1)

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static int          s_run_status = RUN_UNKNOWN; /* CH32 上报的运行状态 */
static int64_t      s_fallback_until_us = 0;    /* 兜底窗口截止（0=无） */

/** 从 `{"type":"status","run_status":1}` 里取 run_status（不整体解析 JSON，省内存） */
static bool parse_run_status(const char *line, int *out)
{
    if (!line) {
        return false;
    }
    const char *k = strstr(line, "\"run_status\"");
    if (!k) {
        return false;
    }
    const char *p = strchr(k, ':');
    if (!p) {
        return false;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p < '0' || *p > '9') {
        /* 兼容 true/false 写法（当前 CH32 发数字，防御性处理） */
        if (strncmp(p, "true", 4) == 0) {
            *out = 1;
            return true;
        }
        if (strncmp(p, "false", 5) == 0) {
            *out = 0;
            return true;
        }
        return false;
    }
    *out = atoi(p);
    return true;
}

void mcu_work_on_uplink(const char *type, const char *json_line)
{
    if (!type || strcmp(type, "status") != 0 || !json_line) {
        return;
    }
    int run = 0;
    if (!parse_run_status(json_line, &run)) {
        return;
    }
    bool busy = (run != 0);

    portENTER_CRITICAL(&s_mux);
    bool changed = (s_run_status != (busy ? 1 : 0));
    s_run_status = busy ? 1 : 0;
    /* MCU 明确报了状态：兜底窗口使命结束，避免窗口未到期却继续挡 OTA */
    s_fallback_until_us = 0;
    portEXIT_CRITICAL(&s_mux);

    if (changed) {
        ESP_LOGI(TAG, "MCU run_status=%d（%s）", busy ? 1 : 0, busy ? "作业中，暂停 OTA" : "空闲，可升级");
    }
}

void mcu_work_clean_sent(void)
{
    int64_t until = esp_timer_get_time() + (int64_t) MCU_WORK_FALLBACK_WINDOW_S * 1000000LL;
    portENTER_CRITICAL(&s_mux);
    /* 已有 run_status 上报则不再依赖兜底窗口 */
    if (s_run_status == RUN_UNKNOWN) {
        s_fallback_until_us = until;
    }
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "已下发清扫，兜底窗口 %ds（等 MCU run_status 上报）", MCU_WORK_FALLBACK_WINDOW_S);
}

bool mcu_work_busy(const char **reason)
{
    int run;
    int64_t until;
    portENTER_CRITICAL(&s_mux);
    run = s_run_status;
    until = s_fallback_until_us;
    portEXIT_CRITICAL(&s_mux);

    if (run == 1) {
        if (reason) {
            *reason = "MCU 清扫中(run_status=1)";
        }
        return true;
    }
    if (run == RUN_UNKNOWN && until > 0 && esp_timer_get_time() < until) {
        if (reason) {
            *reason = "刚下发清扫(兜底窗口)";
        }
        return true;
    }
    if (reason) {
        *reason = NULL;
    }
    return false;
}

void mcu_work_clear(void)
{
    portENTER_CRITICAL(&s_mux);
    s_run_status = RUN_UNKNOWN;
    s_fallback_until_us = 0;
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "作业状态已清除");
}

int mcu_work_run_status(void)
{
    int run;
    portENTER_CRITICAL(&s_mux);
    run = s_run_status;
    portEXIT_CRITICAL(&s_mux);
    return run;
}
