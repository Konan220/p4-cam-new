#ifndef CAMERA_APP_SERVICES_H
#define CAMERA_APP_SERVICES_H

#include "core/runtime.h"

int platform_service_start(app_context_t *ctx);
void platform_service_stop(app_context_t *ctx);
int platform_service_handle_command(app_context_t *ctx, const char *type, const char *json);
int platform_service_handle_uart_down(app_context_t *ctx, const unsigned char *data, size_t len);
int platform_service_request_registration(app_context_t *ctx, const char *source);
int platform_service_request_bind(app_context_t *ctx, const char *source);
int platform_service_request_time_sync(app_context_t *ctx, const char *source);
int platform_service_request_wifi_bringup(app_context_t *ctx, const char *source);
/* 命令行 -reset 模式：无需运行时上下文，直接重置配置和 WiFi 凭据 */
int platform_service_cli_factory_reset(const char *config_path);

int signaling_service_start(app_context_t *ctx);
void signaling_service_stop(app_context_t *ctx);

int ota_service_start(app_context_t *ctx);
void ota_service_stop(app_context_t *ctx);
int ota_service_request(app_context_t *ctx, const char *url, long long expected_size, const char *sha256);
/* 通用 HTTP/HTTPS POST（复用 mbedTLS TLS 层；busybox wget 不支持 https）。
 * 返回 0=HTTP 2xx；-1=失败。resp 尽力填充响应体。 */
int ota_http_post(const char *url, const char *body, const char *content_type,
                  char *resp, size_t resp_len);
int ota_service_startup_check(app_context_t *ctx);

int voice_service_start(app_context_t *ctx);
void voice_service_stop(app_context_t *ctx);
int voice_service_request(app_context_t *ctx, const char *event, const char *file);

int watchdog_service_start(app_context_t *ctx);
void watchdog_service_stop(app_context_t *ctx);

int media_service_start(app_context_t *ctx);
void media_service_stop(app_context_t *ctx);
int media_service_start_video(int use_h264);
void media_service_stop_video(void);
void media_service_request_video_keyframe(void);

int tf_card_service_start(app_context_t *ctx);
void tf_card_service_stop(app_context_t *ctx);

#endif
