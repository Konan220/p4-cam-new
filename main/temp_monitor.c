/**
 * @file temp_monitor.c
 * @brief P4 片内温度采集（每 5s 打印 + 供 DEBUG 查询）
 *
 * 目的: 观察整机热状态（1080p H.264 编码 + WiFi 长跑），排查过热导致的降频/掉帧。
 *
 * 说明:
 * - P4 片内 TSENS 走 ESP-IDF 内置 driver/temperature_sensor：硬件自动换量程
 *   (-40~125℃)，config 里的 [-10, 80] 只是选中精度最好的一档 (±1℃)，
 *   不限制可测范围（超出时驱动/HAL 自动切到其它档位）。
 * - C5 (ESP-Hosted 协处理器) 没有温度相关 RPC，P4 读不到 C5 片内温度；
 *   要读 C5 温度只能改 C5 从机固件（注册 custom RPC 后回传）再单独烧录 C5。
 * - 周期任务与 DEBUG 按需查询共用一把互斥锁：驱动内部带量程切换状态，
 *   并发读会算出错温。
 *
 * 输出示例:
 *   TEMP: P4 core=52.3C
 */
#include "driver/temperature_sensor.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"

#define TAG                  "TEMP"
#define TEMP_PERIOD_MS       5000  /* 2026-12-04: 30s -> 5s。一行约 26B，UART 占用 <0.1% */
#define TEMP_REPORT_DELAY_MS 10000 /* 等系统起来（编码/WiFi 跑起来后温度才有意义） */

static temperature_sensor_handle_t s_tsens = NULL;
static SemaphoreHandle_t s_lock = NULL;

/* 供 DEBUG 查询 / 诊断用的开机统计（读成功才更新） */
static bool  s_has_value = false;
static float s_last_celsius = 0.0f;
static float s_min_celsius = 0.0f;
static float s_max_celsius = 0.0f;

/* 读一次并更新统计；调用方须持有 s_lock */
static esp_err_t temp_read_locked(float *out_celsius)
{
    esp_err_t err = temperature_sensor_get_celsius(s_tsens, out_celsius);
    if (err != ESP_OK) {
        return err;
    }
    if (!s_has_value) {
        s_has_value = true;
        s_min_celsius = s_max_celsius = *out_celsius;
    } else {
        if (*out_celsius < s_min_celsius) s_min_celsius = *out_celsius;
        if (*out_celsius > s_max_celsius) s_max_celsius = *out_celsius;
    }
    s_last_celsius = *out_celsius;
    return ESP_OK;
}

bool temp_monitor_read(float *celsius, float *min_celsius, float *max_celsius)
{
    bool ok = false;
    if (s_tsens == NULL || s_lock == NULL) {
        return false;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }

    float c = 0.0f;
    if (temp_read_locked(&c) == ESP_OK) {
        ok = true;
    } else if (s_has_value) {
        c = s_last_celsius; /* 本次读失败（如超出测量范围）时给最后一次有效值 */
        ok = true;
    }
    if (ok) {
        if (celsius) *celsius = c;
        if (min_celsius) *min_celsius = s_min_celsius;
        if (max_celsius) *max_celsius = s_max_celsius;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

static void temp_monitor_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(TEMP_REPORT_DELAY_MS));
    while (1) {
        float celsius = 0.0f;
        if (temp_monitor_read(&celsius, NULL, NULL)) {
            ESP_LOGI(TAG, "P4 core=%.1fC", celsius);
        } else {
            /* 无有效读数：驱动未就绪或读数异常，下个节拍继续尝试 */
            ESP_LOGW(TAG, "P4 core read failed");
        }
        vTaskDelay(pdMS_TO_TICKS(TEMP_PERIOD_MS));
    }
}

void temp_monitor_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        ESP_LOGE(TAG, "failed to create mutex");
        return;
    }

    temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    esp_err_t err = temperature_sensor_install(&cfg, &s_tsens);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "temperature_sensor_install failed: %s", esp_err_to_name(err));
        s_tsens = NULL;
        return;
    }
    err = temperature_sensor_enable(s_tsens);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "temperature_sensor_enable failed: %s", esp_err_to_name(err));
        temperature_sensor_uninstall(s_tsens);
        s_tsens = NULL;
        return;
    }

    if (xTaskCreate(temp_monitor_task, "temp_monitor", 3072, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to create temp_monitor task");
    }
}
