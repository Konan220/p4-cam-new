/**
 * @file night_mode.h
 * @brief 夜视模式 — 黑白夜视 (ISP 灰度) + 红外 LED 自动补光 + WS2812 白光补光灯 (手动)
 *
 * 硬件 (目标板; ⚠️ 无 IRCUT 滤波片):
 *   IO28 = 红外 LED (高电平点亮, 仅开关): 夜视时按环境光自动开/关;
 *   IO29 = WS2812 x5 (单总线): 白光补光灯, 手动开关 (驱动见 components/ws2812).
 *          ⚠️ 2026-10-16 产品定稿: 补光灯亮 = 画面按"白天"显示 (彩色+红外灭); 灭=恢复自动判定.
 *   ⚠️ 2026-10-26 用户明确定义: IO28 = 红外 LED、IO29 = WS2812 (取代 10-16 记录);
 *
 * 默认状态 (2026-10-16 产品定稿): **上电即启用自动夜视** (s_night_on 默认 true);
 *   App 设置页「夜视模式」开关可关/开 (带 confirm)。
 *
 * 命令 (MQTT device/{no}/cmd -> mqtt_signal.c):
 *   {"type":"night","enable":true}               启用夜视: 按摄像头测光自动切 黑白+红外 / 彩色
 *   {"type":"night","enable":true,"force":true}  强制夜视: 不测光, 红外常开 + 固定黑白 (force 隐含 enable)
 *   {"type":"night","enable":false}              关闭夜视: 红外灯灭 + 立即恢复彩色
 *   {"type":"led","enable":true|false}           WS2812 白光补光灯 (x5, 全白/熄灭); 亮=画面按"白天"显示
 */
#ifndef NIGHT_MODE_H
#define NIGHT_MODE_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化夜视 (配置红外 LED GPIO + 初始化 WS2812, 上电同步为白天; 幂等)
 * @return 0 成功
 */
int night_mode_init(void);

/**
 * @brief 开关夜视模式
 * @param enable true=启用夜视, false=关闭并立即恢复白天 (红外灯灭 + 彩色)
 * @param force  enable=true 时有效: true=强制夜视 (不测光, 红外常开 + 固定黑白),
 *               false=自动模式 (按摄像头 AE 测光切 黑白+红外/彩色); force 隐含 enable
 * @return 0 成功
 */
int night_mode_set(bool enable, bool force);

/**
 * @brief 查询夜视功能是否已启用 (开关状态, 非当前画面状态)
 */
bool night_mode_is_on(void);

/**
 * @brief 查询当前实际状态: true=黑白夜视 (红外灯开), false=白天彩色
 * @note 自动模式下会随环境光变化, 与 night_mode_is_on() 含义不同
 */
bool night_mode_is_night(void);

/**
 * @brief 手动开关 WS2812 白光补光灯 (IO29 x5, 全白/熄灭)
 *        亮起时画面立即按"白天"显示 (彩色 + 红外灭, 测光暂停); 熄灭后恢复自动判定
 * @param enable true=全白常亮 (白天显示), false=熄灭 (恢复自动)
 * @return 0 成功, 其他=失败
 */
int night_mode_set_led(bool enable);

/**
 * @brief 上报实时画面状态 (night_view 事件; 供"观看者加入流"等时机主动同步)
 *        {"type":"event","event":"night_view","value":1|0}  1=夜间黑白(红外开), 0=白天彩色
 *        → 后端 WebHook → App「日间/夜间」角标刷新 (与 S3 night_state 设置态事件不同)
 */
void night_mode_report_view(void);

/**
 * @brief 查询 WS2812 白光补光灯当前是否点亮
 */
bool night_mode_led_is_on(void);

#ifdef __cplusplus
}
#endif

#endif /* NIGHT_MODE_H */
