#include "core/runtime.h"
#include "core/commands.h"
#include "core/config.h"
#include "core/events.h"
#include "core/log.h"
#include "core/service.h"
#include "core/services.h"
#include "storage/tf_card.h"
#include "provision/provision.h"
#include "media/capture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TAG "RUNTIME"

static const app_service_t k_base_services[] = {
    { "watchdog", watchdog_service_start, watchdog_service_stop },
    { "voice", voice_service_start, voice_service_stop },
    { "platform", platform_service_start, platform_service_stop },
    /* media (camera) starts early so AE/AWB can converge before QR scan
     * and before signaling needs the stream. Aligns with old-version behavior. */
    { "media", media_service_start, media_service_stop },
    /* TF card monitor: early start so storage is available when business services need it */
    { "tf_card", tf_card_service_start, tf_card_service_stop },
};

static const app_service_t k_business_services[] = {
    { "ota", ota_service_start, ota_service_stop },
    { "signaling", signaling_service_start, signaling_service_stop },
};

static int start_services(app_context_t *ctx, const app_service_t *services, size_t count)
{
    size_t i;
    for (i = 0; i < count; i++) {
        LOG_INFO(TAG, "正在启动 %s", services[i].name);
        if (services[i].start(ctx) != 0) {
            LOG_ERROR(TAG, "service %s failed to start", services[i].name);
            return -1;
        }
    }
    return 0;
}

static void stop_services(app_context_t *ctx, const app_service_t *services, size_t count)
{
    int i;
    for (i = (int)count - 1; i >= 0; i--) {
        LOG_INFO(TAG, "正在停止 %s", services[i].name);
        services[i].stop(ctx);
    }
}

static int wait_for_network_ready(app_context_t *ctx)
{
    if (ctx->stop_requested) return -1;

    if (!ctx->config.wifi_bringup_enabled) {
        ctx->network_ready = 1;
        app_publish_eventf(ctx,
            "{\"type\":\"wifi_status\",\"ok\":true,\"action\":\"bypass\",\"enabled\":false}");
        return 0;
    }

    /* --- QR 扫码配网：仅当 wpa_supplicant.conf 无有效 ssid 时进入 --- */
    int provision_just_applied = 0;
    if (ctx->config.qr_provision_enabled && !provision_wifi_configured()) {
        LOG_WARN(TAG, "Wi-Fi 未配置，进入 QR 扫码配网模式");
        voice_service_request(ctx, "provision_enter", NULL);

        capture_config_t cap_cfg;
        memset(&cap_cfg, 0, sizeof(cap_cfg));
        snprintf(cap_cfg.sensor_name, sizeof(cap_cfg.sensor_name),
                 "%s", ctx->config.sensor_name);
        cap_cfg.sensor_i2c_addr = ctx->config.sensor_i2c_addr;
        cap_cfg.width           = ctx->config.qr_scan_width;
        cap_cfg.height          = ctx->config.qr_scan_height;
        cap_cfg.fps_num         = ctx->config.video_fps_num;
        cap_cfg.fps_den         = ctx->config.video_fps_den;
        cap_cfg.bitrate_kbps    = ctx->config.video_bitrate_kbps;
        cap_cfg.use_h264        = ctx->config.video_use_h264;

        provision_wifi_t wifi_info;
        int rc = provision_scan_qr_wifi(
                     &cap_cfg,
                     ctx->config.qr_scan_width,
                     ctx->config.qr_scan_height,
                     0,   /* no timeout: scan until QR found or stop_requested */
                     &wifi_info);
        if (rc == 0) {
            LOG_INFO(TAG, "QR 配网成功: ssid=%s", wifi_info.ssid);
            if (provision_apply_wifi(&wifi_info) == 0) {
                provision_just_applied = 1;
                /* device_id 固定使用按 wlan0 MAC 自动生成的值（Bunopili_CAM_XXXXXXXX），
                 * 不采用二维码中可能携带的 device_id，保证 MQTT 连接/上报身份稳定唯一 */
                voice_service_request(ctx, "wifi_connecting", NULL);
            } else {
                LOG_ERROR(TAG, "provision_apply_wifi 失败，继续使用现有配置");
            }
        } else {
            LOG_WARN(TAG, "QR 扫码失败/超时 (rc=%d)，继续使用现有 Wi-Fi 配置", rc);
        }
    }

    if (platform_service_request_wifi_bringup(ctx, "startup") == 0) {
        ctx->network_ready = 1;
        if (provision_just_applied)
            voice_service_request(ctx, "wifi_connected", NULL);
        return 0;
    }

    /* WiFi 连接失败 */
    voice_service_request(ctx, "wifi_failed", NULL);
    if (provision_just_applied) {
        /* 刚写入的配置无法连接：擦除 wpa conf，并重启以重新进入扫码模式 */
        LOG_WARN(TAG, "刚写入的 Wi-Fi 配置无法连接，擦除 wpa 配置并重启设备");
        provision_reset_wifi();
        sync();
        sleep(1);
        system("reboot");
        ctx->stop_requested = 1;
        return -1;
    }

    LOG_WARN(TAG, "wifi startup failed, continuing with legacy offline startup path");
    ctx->network_ready = 0;
    return 0;
}

void app_context_init(app_context_t *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    pthread_mutex_init(&ctx->lock, NULL);
    pthread_mutex_init(&ctx->event_lock, NULL);
}

void app_context_request_stop(app_context_t *ctx)
{
    ctx->stop_requested = 1;
}

int app_runtime_start(app_context_t *ctx)
{
    if (start_services(ctx, k_base_services, sizeof(k_base_services) / sizeof(k_base_services[0])) != 0) {
        app_runtime_stop(ctx);
        return -1;
    }

    if (wait_for_network_ready(ctx) != 0) {
        app_runtime_stop(ctx);
        return -1;
    }

    /* wlan0 已就绪：确保 device_id 为按 wlan0 MAC 派生的有效值并写回 app.conf 固化。
     * MQTT 连接（clientId/username/password）、事件上报、OTA、绑定均使用该稳定唯一 ID。 */
    app_config_ensure_device_id(&ctx->config, ctx->config_path);

    if (ota_service_startup_check(ctx) > 0) {
        /* startup_check 触发了安装+重启，不继续初始化 */
        app_runtime_stop(ctx);
        return 0;
    }

    platform_service_request_time_sync(ctx, "startup");
    platform_service_request_registration(ctx, "startup");

    if (start_services(ctx, k_business_services, sizeof(k_business_services) / sizeof(k_business_services[0])) != 0) {
        app_runtime_stop(ctx);
        return -1;
    }
    ctx->business_ready = 1;
    LOG_INFO(TAG, "业务服务已启动");
    app_command_publish_device_info(ctx);
    voice_service_request(ctx, "device_ready", NULL);
    return 0;
}

void app_runtime_stop(app_context_t *ctx)
{
    stop_services(ctx, k_business_services, sizeof(k_business_services) / sizeof(k_business_services[0]));
    stop_services(ctx, k_base_services, sizeof(k_base_services) / sizeof(k_base_services[0]));
    LOG_INFO(TAG, "所有服务已停止");
}

void app_runtime_loop(app_context_t *ctx)
{
    while (!ctx->stop_requested) {
        sleep(1);
    }
}
