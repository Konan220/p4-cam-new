/**
 * @file media_sys.h
 * @brief 媒体系统接口 (官方 esp_capture 视频管道)
 */
#pragma once

#include "esp_webrtc.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 构建媒体系统 (摄像头 + esp_capture 视频管道)
 */
int media_sys_buildup(void);

/**
 * @brief 获取媒体 provider (capture handle)
 */
int media_sys_get_provider(esp_webrtc_media_provider_t *provider);

/**
 * @brief 销毁媒体系统
 */
void media_sys_deinit(void);

#ifdef __cplusplus
}
#endif
