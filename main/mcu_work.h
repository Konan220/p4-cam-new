/**
 * @file mcu_work.h
 * @brief MCU 作业状态跟踪 —— 清扫中拒绝 OTA
 *
 * 背景（2026-11-18）：
 *   云端「强制升级」队列会把命令直接下发到 device/{no}/cmd。如果设备正在清扫，
 *   P4 自升级会重启主机（中断清扫、丢运行状态）、MCU 升级会独占串口通道
 *   （清扫一旦开始就在跑，中途收不到帧）。所以设备端必须自己把关：
 *   清扫中收到 ota → 立刻回 confirm(code, "no", reason="busy")，
 *   云端据此把设备放回队列等下一轮，而不是记成失败。
 *
 * 状态来源（两路，MCU 上报优先）：
 *   ① CH32 在 run_status 变化时上报 `{"type":"status","run_status":0|1}`
 *      （0 空闲 / 1 清扫中；见 V30_ONE_State_P4 CH32V203C8T/fms/clean_state.c）
 *   ② 老版本 CH32 不上报时：P4 成功把 clean 转发给 MCU 后开一个兜底窗口
 *      （MCU_WORK_FALLBACK_WINDOW_S），窗口内也按「清扫中」处理。
 *      收到任意 run_status 上报后就不再依赖兜底窗口。
 */
#ifndef MCU_WORK_H
#define MCU_WORK_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * MCU 上行钩子：喂原始 JSON 行，内部只挑 `{"type":"status","run_status":N}` 处理。
 * 不消费消息（调用方仍需照常上云）。
 */
void mcu_work_on_uplink(const char *type, const char *json_line);

/** P4 已成功把 clean 指令转发给 MCU → 开兜底窗口（MCU 不回 run_status 时的补偿） */
void mcu_work_clean_sent(void);

/**
 * 当前 MCU 是否在作业中（清扫中）
 * @param reason 非空时写入简短原因（静态字符串，不需要释放）
 * @return true = 作业中，OTA 应拒绝
 */
bool mcu_work_busy(const char **reason);

/** 清除作业状态（调试/测试用） */
void mcu_work_clear(void);

/** 当前缓存的 run_status：-1 未知 / 0 空闲 / 1 作业中 */
int mcu_work_run_status(void);

#ifdef __cplusplus
}
#endif

#endif /* MCU_WORK_H */
