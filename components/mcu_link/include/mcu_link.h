/**
 * @file mcu_link.h
 * @brief P4 ↔ MCU(CH32) **唯一通道门 + 云端桥**（对接方案 docs/ESP32对接CH32改造方案.md）
 *
 * 本组件是 MCU 通道的唯一 owner：
 *   - 收：独占注册 uart1 收行回调（行 → JSON 只解析一次）→ 内部钩子 → 对账 → 启动期缓存 → MQTT 发布
 *   - 发：mcu_link_send_json[_ex]() 是唯一出口（TX 互斥保证帧原子；支持会话独占锁）
 *   - 附带：time 定时下发（H1-B）、confirm 对账（§5-A）、启动期上行缓存（H3）
 *   - 调试：BLE 已连接时把未被消费的 MCU 行镜像给 App（{"type":"uart_rx",...}）
 *
 * 分层（依赖单向，无环）：
 *   main / mcu_ota  →  mcu_link  →  uart1  →  CH32
 * 会话型业务（如 mcu_ota）用 mcu_link_lock_*() 独占通道，并以 owner 身份发自己的帧。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============ 契约常量（§5-H.8 超时/时间常量对照） ============ */
#define MCU_CONFIRM_WINDOW_MS 3500  /* 普通命令等 MCU 真回执的窗口；超时静默（P4 不代回 ok） */
#define MCU_LINK_TX_MAX       640   /* 单帧最大长度（含 '\n'）：OTA data 帧约 400B、BLE 调试透传 ≤512B */

/* ============ 0. 初始化（main.c 调用一次，替代原先的 init_uart1） ============ */
/* 内部完成：独占注册 uart1 收行回调 + 创建后台任务（200ms 节拍） */
void mcu_link_init(void);

/* ============ 1. 下行唯一门（单写者：帧原子 + 会话独占） ============ */
/* 追加 '\n' 后发送；返回 false = 参数非法/超长/被会话独占/串口失败 */
bool mcu_link_send_json(const char *json);
/* 同上，但以 owner 身份发送（持有 mcu_link_lock 的会话才能越过独占检查） */
bool mcu_link_send_json_ex(const char *json, const void *owner);

/* 通道独占（会话型业务用，如 CH32 OTA；持锁期间其它下行走 mcu_link_send_json 会被拒） */
bool mcu_link_lock_acquire(const void *owner);
void mcu_link_lock_release(const void *owner);

/* ============ 2. 内部 confirm 钩子 + 上行监听（上层注册，无循环依赖） ============ */
/* 内部 confirm 钩子（会话型回执拦截，如旧 MCUOTA*）：返回 true = 已消费（不上云、不通知 sink）
 * 注：v3.25 起 mcu_ota 改走 uplink_consumer（OTA 应答为独立 type），当前无注册者，机制保留。 */
typedef bool (*mcu_internal_confirm_cb_t)(const char *code, const char *status);
void mcu_link_set_internal_confirm_cb(mcu_internal_confirm_cb_t cb);

/* 上行监听（调试/镜像用，如 main 把未消费的 MCU 原始行镜像给 BLE）：
 * 接收的是**未被内部会话消费**的原始行；不注册则不做任何额外动作。 */
typedef void (*mcu_uplink_sink_t)(const char *json_line);
void mcu_link_set_uplink_sink(mcu_uplink_sink_t sink);

/* 上行业务消费者（如 capture 拍照请求）：返回 true = 已消费（不上云、不镜像 BLE）
 * 在 confirm 内部钩子之后、云端发布之前调用；type 指针仅在回调期间有效。 */
typedef bool (*mcu_uplink_consumer_t)(const char *type, const char *json_line);
void mcu_link_set_uplink_consumer(mcu_uplink_consumer_t cb);

/* ============ 3. 上行：MCU → 云端（启动期缓存，§5-H.4 / H3） ============ */
/* 由 event_handler.c 在 MQTT 首次 CONNECTED 时调用：按序补发启动期缓存 */
void mcu_uplink_on_connected(void);
int  mcu_uplink_cache_count(void);    /* 诊断：当前缓存条数 */
uint32_t mcu_uplink_drop_count(void); /* 诊断：累计丢弃条数 */

/* ============ 4. time 定时下发（§5-H.2 方案B / H1-B） ============ */
/* CH32 无本地时基，current_hour/min 只有 type=time 一个来源（睡眠判断依赖它）。
 * 规则：SNTP 同步完成后立即发一次；此后分钟变化发一次 + 10min 兜底重发。 */
void mcu_time_send_now(void);         /* 立即下发一次 HH:MM（未同步则跳过） */

/* ============ 5. confirm 对账（§5-A） ============ */
void mcu_confirm_expect(const char *code);  /* 下发带 code 的命令后登记待对账 */
void mcu_confirm_cancel(const char *code);  /* 下发失败时撤销登记（避免 3.5s 后误报 ok） */
void mcu_confirm_publish(const char *code, const char *status); /* 上报一条 confirm 给云端 */

/**
 * 带原因的 confirm（2026-11-18）
 * reason 非空时输出 {"type":"confirm","code":…,"status":"no","reason":"<reason>"}，
 * 云端据此区分「设备忙、稍后重试」与「真的失败」（强制升级队列用 reason="busy"）。
 * reason 传 NULL/"" 等同 mcu_confirm_publish()。
 */
void mcu_confirm_publish_ex(const char *code, const char *status, const char *reason);

/**
 * @brief 发布一条任意的 event 事件到 device/{id}/event（走 mcu_link 的上行通道：
 *        启动窗口缓存 / 断线丢弃策略与其它上行一致）。
 *
 * 用途：OTA 进度上报（{"type":"ota_progress",...}）等设备侧主动事件。
 * @param json 完整 JSON 单行（不含 '\n'）
 */
void mcu_event_publish(const char *json);

#ifdef __cplusplus
}
#endif
