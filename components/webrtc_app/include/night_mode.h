/**
 * @file night_mode.h
 * @brief 夜视模式 — 低光增强控制接口
 *
 * 夜视 = 板载补光灯 (GPIO23 白光 LED) + ISP 亮度/对比度/饱和度调整.
 * 由浏览器 MQTT 命令 {"type":"night","enable":bool} 触发.
 * 独立 LED 灯: {"type":"led","enable":bool} 仅控制补光灯, 不进入夜视/不改 ISP.
 */
#ifndef NIGHT_MODE_H
#define NIGHT_MODE_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化夜视 (配置补光灯 GPIO, 默认关闭)
 * @return 0 成功
 */
int night_mode_init(void);

/**
 * @brief 开关夜视模式
 * @param enable true=夜视 (补光灯开 + 亮度/对比度增强), false=日间 (恢复默认)
 * @return 0 成功
 */
int night_mode_set(bool enable);

/**
 * @brief 查询当前夜视状态
 */
bool night_mode_is_on(void);

/**
 * @brief 手动开关补光灯 (LED 灯, 仅 GPIO23, 不影响 ISP/夜视)
 * @param enable true=开灯, false=关灯
 * @return 0 成功
 * @note 手动控制后, 夜视自动补光任务 (night_auto_task) 在手动状态恢复前跳过
 *       (手动优先). 若夜视开启, 手动关灯保持; 手动状态在重启后复位为自动.
 */
int night_mode_set_led(bool enable);

/**
 * @brief 查询补光灯 (LED) 当前是否点亮
 */
bool night_mode_led_is_on(void);

#ifdef __cplusplus
}
#endif

#endif /* NIGHT_MODE_H */
