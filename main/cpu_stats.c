/**
 * @file cpu_stats.c
 * @brief 每 30s 打印任务 CPU 占比 (窗口增量, 不是开机累计)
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
 *   CPU_STATS: [30000ms] up=2410s IDLE0=95%(c0) IDLE1=75%(c1) busy0=5% busy1=25%
 *   CPU_STATS: [30000ms] pc_send=14%(c1) rtc_session=4%(c1) isp_task=2%(c0)
 *
 * 说明:
 * - 百分比 = 本窗口增量 / 窗口长度, 即"最近 30s 的占用", 反映当前负载;
 * - IDLEn/busyn 是该核自身的占比 (busy = 100 - IDLE), 两核各自独立;
 * - 任务百分比同样相对"单核", 因此两核任务相加可能超过 100%;
 * - 旧版本用 ulRunTimeCounter / 开机时长, 得到的是**开机平均**: 长时间播放后
 *   会被历史拉平, 既看不出瞬时负载也看不出峰值 —— 已改为窗口增量;
 * - 新建任务在它出现的第一个窗口内计 0 (无上一轮基线), 下一窗口起正常统计。
 */
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"

#define TAG                  "CPU_STATS"
#define CPU_STATS_PERIOD_MS  30000
#define CPU_STATS_MAX_TASKS  48
#define CPU_STATS_TOP_N      8
#define CPU_STATS_NAME_LEN   16
#define CPU_STATS_MIN_WIN_US 100000LL

typedef struct {
    char     name[CPU_STATS_NAME_LEN];
    int      core;
    uint64_t run;
} cpu_prev_t;

static cpu_prev_t s_prev[CPU_STATS_MAX_TASKS];
static int        s_prev_n;
static int64_t    s_prev_us;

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

static void cpu_stats_snapshot(const TaskStatus_t *tasks, uint32_t n, int64_t now_us)
{
    s_prev_n = 0;
    for (uint32_t i = 0; i < n && s_prev_n < CPU_STATS_MAX_TASKS; i++) {
        snprintf(s_prev[s_prev_n].name, CPU_STATS_NAME_LEN, "%s", tasks[i].pcTaskName);
        s_prev[s_prev_n].name[CPU_STATS_NAME_LEN - 1] = '\0';
        s_prev[s_prev_n].core = task_core(&tasks[i]);
        s_prev[s_prev_n].run  = (uint64_t)tasks[i].ulRunTimeCounter;
        s_prev_n++;
    }
    s_prev_us = now_us;
}

static void cpu_stats_dump(void)
{
    static TaskStatus_t tasks[CPU_STATS_MAX_TASKS];
    static bool     used[CPU_STATS_MAX_TASKS];
    static bool     prev_used[CPU_STATS_MAX_TASKS];
    static uint64_t d_run[CPU_STATS_MAX_TASKS];
    static char     line[384];

    uint32_t n = uxTaskGetSystemState(tasks, CPU_STATS_MAX_TASKS, NULL);
    if (n == 0) {
        ESP_LOGW(TAG, "uxTaskGetSystemState returned 0");
        return;
    }

    int64_t  now_us = esp_timer_get_time();
    uint64_t win_us = (s_prev_us > 0 && now_us > s_prev_us)
                          ? (uint64_t)(now_us - s_prev_us) : 0;

    /* 逐任务求增量: 按 (任务名, 绑定核) 与上一轮快照匹配 */
    memset(prev_used, 0, sizeof(prev_used));
    memset(d_run, 0, sizeof(d_run));
    uint64_t d_idle[portNUM_PROCESSORS];
    memset(d_idle, 0, sizeof(d_idle));

    for (uint32_t i = 0; i < n; i++) {
        int core = task_core(&tasks[i]);
        if (win_us > 0) {
            for (int p = 0; p < s_prev_n; p++) {
                if (prev_used[p] || s_prev[p].core != core) {
                    continue;
                }
                if (strncmp(s_prev[p].name, tasks[i].pcTaskName, CPU_STATS_NAME_LEN) != 0) {
                    continue;
                }
                prev_used[p] = true;
                uint64_t cur = (uint64_t)tasks[i].ulRunTimeCounter;
                d_run[i] = (cur >= s_prev[p].run) ? (cur - s_prev[p].run) : 0;
                break;
            }
        }
        if (task_is_idle(&tasks[i]) && core >= 0 && core < portNUM_PROCESSORS) {
            d_idle[core] += d_run[i];
        }
    }

    /* 先取增量, 再覆盖基线 */
    cpu_stats_snapshot(tasks, n, now_us);

    if (win_us < (uint64_t)CPU_STATS_MIN_WIN_US) {
        return; /* 首轮只建基线 */
    }

    unsigned win_ms = (unsigned)(win_us / 1000u);
    unsigned idle_pct[portNUM_PROCESSORS];
    for (int c = 0; c < portNUM_PROCESSORS; c++) {
        uint64_t pct = d_idle[c] * 100u / win_us;
        idle_pct[c] = (unsigned)((pct > 100u) ? 100u : pct);
    }

    if (portNUM_PROCESSORS >= 2) {
        ESP_LOGI(TAG, "[%ums] up=%us IDLE0=%u%%(c0) IDLE1=%u%%(c1) busy0=%u%% busy1=%u%%",
                 win_ms, (unsigned)(now_us / 1000000),
                 idle_pct[0], idle_pct[1], 100u - idle_pct[0], 100u - idle_pct[1]);
    } else {
        ESP_LOGI(TAG, "[%ums] up=%us IDLE0=%u%%(c0) busy0=%u%%",
                 win_ms, (unsigned)(now_us / 1000000), idle_pct[0], 100u - idle_pct[0]);
    }

    /* 本窗口占用最高的 N 个非 IDLE 任务 (百分比相对单核) */
    int off = snprintf(line, sizeof(line), "[%ums]", win_ms);
    memset(used, 0, sizeof(used));
    for (int k = 0; k < CPU_STATS_TOP_N && off > 0 && off < (int)sizeof(line) - 28; k++) {
        int      best     = -1;
        uint64_t best_run = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (used[i] || task_is_idle(&tasks[i])) {
                continue;
            }
            if (d_run[i] > best_run) {
                best_run = d_run[i];
                best = (int)i;
            }
        }
        if (best < 0 || best_run == 0) {
            break;
        }
        used[best] = true;
        unsigned pct = (unsigned)(best_run * 100u / win_us);
        off += snprintf(line + off, sizeof(line) - off, " %s=%u%%(c%d)",
                        tasks[best].pcTaskName, pct, task_core(&tasks[best]));
    }
    if (off > (int)strlen("[30000ms]")) {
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
