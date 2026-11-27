/**
 * @file mcu_ota.h
 * @brief CH32(MCU) OTA 中继组件 —— v3.25 协议切换：整体对齐 V30 mcuOta
 *        （ota_start/update/ota_end + hex + CRC32；替换原 base64/CRC16/begin-data-end 方案）
 *
 * 云端只发一条命令（对外契约不变）：
 *   {"type":"ota","target":"mcu","url":"http://.../ch32_app.bin","fw":"1.0.2","code":"C123"}
 * 本组件负责：HTTP 拉取 bin（≤44KB）→ 按 256B/页组帧（hex + 整包 CRC32）
 *            → 经 UART 逐帧中继（协议与 CH32 mcuOta / V30 mcu_ota_test.html 严格一致）：
 *              ota_start（等 ota_ready；版本相同回 ota_skip 视为“已最新”跳过）
 *              → update×N（每包等 OtaNum==n 才算确认；超时/陈旧 ACK 立即重发，至多 3 次）
 *              → ota_end（等 ota_success）
 *            → 结果用**云端 code** 回一条 confirm(code, ok|no)。
 * CH32 应答（ota_ready/ota_skip/OtaNum/ota_success/ota_err）由 main 的
 * mcu_uplink_consumer 转发到 mcu_ota_on_reply() 内部消费（不上云、不镜像 BLE）。
 *
 * 依赖方向：mcu_ota → mcu_link（帧发送/通道独占/confirm 上报），
 *           mcu_link 不依赖本组件（避免循环）。
 *
 * 手工验证：可用 PC 串口直连 CH32 UART1（用 V30/mcu_ota_test.html），无需经过 P4。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============ 常量（与 CH32 mcuOta 严格一致） ============ */
#define MCU_OTA_PAGE_SIZE      256     /* 一帧恰好一页（CH32 一页 256B） */
#define MCU_OTA_MAX_PAGES      176     /* 44KB / 256B（CH32 暂存区上限） */
#define MCU_OTA_WAIT_START_MS  4000    /* ota_start 等 ota_ready 的超时（单次不重发） */
#define MCU_OTA_WAIT_UPDATE_MS 2500    /* 每包 update 等 OtaNum 的超时 */
#define MCU_OTA_WAIT_END_MS    4000    /* ota_end 等 ota_success 的超时（单次不重发） */
#define MCU_OTA_UPDATE_TRIES   3       /* 每包最大发送次数（超时重发；CH32 幂等） */

/**
 * @brief 初始化（main.c 调用一次）：复位会话状态；应答由 main 的 mcu_uplink_consumer 转发
 */
void mcu_ota_init(void);

/**
 * @brief 启动一次 CH32 升级会话（异步：创建独立任务，立即返回）
 * @param url  固件 URL（云端下发；P4 自己拉取，不依赖前端分包）
 * @param fw   固件版本字符串（作为 ota_start.ver 透传，可 NULL）
 * @param code 云端命令 code（会话结束后用它回 confirm(code, ok|no)）
 * @return true=会话已启动；false=参数非法 / 已有会话进行中 / 任务创建失败
 */
bool mcu_ota_start(const char *url, const char *fw, const char *code);

/** @return true=CH32 升级会话进行中（BLE uart_debug 需避让） */
bool mcu_ota_busy(void);

/**
 * @brief CH32 OTA 应答消费（由 main 的 mcu_uplink_consumer 转发）
 * @param type      上行 JSON 的 type（ota_ready / ota_skip / OtaNum / ota_success / ota_err）
 * @param json_line 原始行（取 data 字段用；仅在回调期间有效）
 * @return true=属于 OTA 应答并已消费（不上云、不镜像 BLE）；false=非 OTA 应答
 */
bool mcu_ota_on_reply(const char *type, const char *json_line);

#ifdef __cplusplus
}
#endif
