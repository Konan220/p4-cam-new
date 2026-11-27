/**
 * @file ws2812.h
 * @brief WS2812 单总线灯带驱动 (RMT) — 摄像头白光补光灯 (IO29 x5 颗)
 *
 * 硬件: IO29, 5 颗 WS2812 串联; 全白常亮 (固定亮度) / 熄灭 两种状态.
 * (2026-10-26 用户明确定义: WS2812 = IO29, 红外 LED = IO28)
 *       上电默认灭 (初始化主动清空一次, 保证任意复位路径后状态一致).
 * 用法: ws2812_init() -> ws2812_set_power(true/false).
 */
#ifndef WS2812_H
#define WS2812_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化 WS2812 驱动 (RMT TX 通道绑定 IO29; 清空=熄灭; 幂等)
 * @return 0 成功, 其他 = esp_err_t
 * @note 需在摄像头链路启动前/后均可调用; 失败仅表示补光灯不可用
 */
int ws2812_init(void);

/**
 * @brief 补光灯开/关
 * @param on true = 5 颗全白常亮 (亮度 WS2812_WHITE_LEVEL), false = 全灭
 * @return 0 成功, 其他 = esp_err_t
 */
int ws2812_set_power(bool on);

/**
 * @brief 查询补光灯当前开关状态
 */
bool ws2812_is_on(void);

#ifdef __cplusplus
}
#endif

#endif /* WS2812_H */
