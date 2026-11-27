/**
 * @file cpu_stats.c
 * @brief 每 30s 打印任务 CPU 占比 (2026-10-20 修复文档)
 *
 * 目的: 验证双核任务划分是否生效 (网络任务 CPU0 / 媒体任务 CPU1)。
 * 依赖 sdkconfig:
 *   CONFIG_FREERTOS_USE_TRACE_FACILITY=y
 *   CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=y
 *   CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER=y
 *   CONFIG_FREERTOS_RUN_TIME_COUNTER_TYPE_U64=y   (避免 32 位计数器 71min 溢出)
 *   CONFIG_FREERTOS_VTASKLIST_INCLUDE_COREID=y
 *
 * 输出示例:
 *   CPU_STATS: total=96486084us IDLE1=96%(c1) IDLE0=82%(c0)
 *   CPU_STATS: pc_task=7%(c0) pc_send=5%(c0) isp_task=1%(c1) m2m_feed=1%(c1)
 *
 * 说明:
 * - total = 所有任务运行时间之和 (双核 -> 约等于开机时长 x2);
 * - 任务百分比 = 该任务运行时间 / total (占整机 CPU 的比例);
 * - IDLE0/IDLE1 百分比 = 该核空闲时间 / 开机时长 (单核占比)。
 */
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"

#define TAG                  "CPU_STATS"
#define CPU_STATS_PERIOD_MS  30000
#define CPU_STATS_MAX_TASKS  48
#define CPU_STATS_TOP_N      8

static bool task_is_idle(const TaskStatus_t *t)
{
    /* IDF 双核空闲任务名: IDLE0 / IDLE1 (兼容单核 "IDLE") */
    return (strncmp(t->pcTaskName, "IDLE", 4) == 0);
}

static int task_core(const TaskStatus_t *t)
{
#if (configTASKLIST_INCLUDE_COREID == 1)
    if (t->xCoreID == tskNO_AFFINITY) {
        return -1;
    }
    return (int)t->xCoreID;
#else
    (void)t;
    return -1;
#endif
}

static void cpu_stats_dump(void)
{
    static TaskStatus_t tasks[CPU_STATS_MAX_TASKS];
    static bool used[CPU_STATS_MAX_TASKS];

    uint32_t n = uxTaskGetSystemState(tasks, CPU_STATS_MAX_TASKS, NULL);
    if (n == 0) {
        ESP_LOGW(TAG, "uxTaskGetSystemState returned 0");
        return;
    }

    uint64_t total_run = 0;
    uint64_t idle_run[portNUM_PROCESSORS];
    memset(idle_run, 0, sizeof(idle_run));

    for (uint32_t i = 0; i < n; i++) {
        uint64_t run = (uint64_t)tasks[i].ulRunTimeCounter;
        total_run += run;
        int core = task_core(&tasks[i]);
        if (task_is_idle(&tasks[i]) && core >= 0 && core < portNUM_PROCESSORS) {
            idle_run[core] += run;
        }
    }

    uint64_t elapsed_us = (uint64_t)esp_timer_get_time();
    if (total_run == 0 || elapsed_us == 0) {
        return;
    }

    /* IDLE 百分比按"单核总时间"算 (每个核各占 elapsed_us) */
    unsigned idle_pct[portNUM_PROCESSORS];
    for (int c = 0; c < portNUM_PROCESSORS; c++) {
        uint64_t pct = idle_run[c] * 100 / elapsed_us;
        idle_pct[c] = (pct > 100) ? 100 : (unsigned)pct;
    }

    if (portNUM_PROCESSORS >= 2) {
        ESP_LOGI(TAG, "total=%lluus IDLE1=%u%%(c1) IDLE0=%u%%(c0)",
                 (unsigned long long)total_run, idle_pct[1], idle_pct[0]);
    } else {
        ESP_LOGI(TAG, "total=%lluus IDLE0=%u%%(c0)",
                 (unsigned long long)total_run, idle_pct[0]);
    }

    /* 取运行时间最长的 N 个非 IDLE 任务 */
    char line[320];
    int off = snprintf(line, sizeof(line), "CPU_STATS:");
    memset(used, 0, sizeof(used));
    for (int k = 0; k < CPU_STATS_TOP_N && off < (int)sizeof(line) - 1; k++) {
        int best = -1;
        uint64_t best_run = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (used[i] || task_is_idle(&tasks[i])) {
                continue;
            }
            uint64_t run = (uint64_t)tasks[i].ulRunTimeCounter;
            if (run > best_run) {
                best_run = run;
                best = (int)i;
            }
        }
        if (best < 0 || best_run == 0) {
            break;
        }
        used[best] = true;
        unsigned pct = (unsigned)(best_run * 100 / total_run);
        int core = task_core(&tasks[best]);
        off += snprintf(line + off, sizeof(line) - off, " %s=%u%%(c%d)",
                        tasks[best].pcTaskName, pct, core);
    }
    if (off > (int)strlen("CPU_STATS:")) {
        ESP_LOGI(TAG, "%s", line);
    }
}

static void cpu_stats_task(void *arg)
{
    (void)arg;
    /* 等系统初始化完成 (WiFi/媒体链路起来了才有意义) */
    vTaskDelay(pdMS_TO_TICKS(10000));
    while (1) {
        cpu_stats_dump();
        vTaskDelay(pdMS_TO_TICKS(CPU_STATS_PERIOD_MS));
    }
}

void cpu_stats_start(void)
{
    if (xTaskCreatePinnedToCore(cpu_stats_task, "cpu_stats", 4096, NULL, 2, NULL, 0) != pdPASS) {
        ESP_LOGE(TAG, "failed to create cpu_stats task");
    }
}
