/**
 * @file rtc_peer_idle.c
 * @brief CONFIG_RTC_PEER_ENABLE=n 时的占位编译单元 (组件保持"有源文件"状态)。
 *        此时 rtc_link_* 符号不存在, 上层用弱符号引用, 行为等同于旧 esp_peer 路径。
 */
#include "esp_log.h"

static const char *TAG = "RTC_PEER";

void rtc_peer_idle_anchor(void)
{
    /* 只用于让编译器保留本 TU; 不会被调用。 */
    ESP_LOGD(TAG, "rtc_peer disabled");
}
