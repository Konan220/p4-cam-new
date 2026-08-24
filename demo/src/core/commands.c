#include "core/commands.h"
#include "core/events.h"
#include "core/log.h"
#include "core/services.h"
#include "core/util.h"
#include "webrtc/webrtc_adapter.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TAG "COMMAND"

int app_command_publish_device_info(app_context_t *ctx)
{
    char model[128];
    char fw[128];
    char did[128];

    app_json_escape(ctx->config.device_model, model, sizeof(model));
    app_json_escape(ctx->config.firmware_version, fw, sizeof(fw));
    app_json_escape(ctx->config.device_id, did, sizeof(did));

    return app_publish_eventf(ctx,
        "{\"type\":\"device_info\",\"device_id\":\"%s\","
        "\"model\":\"%s\",\"firmware_version\":\"%s\","
        "\"p2p_enabled\":%d,\"ice_transport_policy\":%d,"
        "\"webrtc_backend\":\"%s\","
        "\"uart_enabled\":%s,\"time_sync_enabled\":%s,"
        "\"media_enabled\":%d,"
        "\"width\":%d,\"height\":%d,\"fps\":%d,"
        "\"video_codec\":\"dual\",\"video_codecs\":[\"h264\",\"h265\"],"
        "\"video_bitrate_kbps\":%d,"
        "\"audio_enabled\":%d,\"osd_enabled\":%d,"
        "\"autoir_enabled\":%d,\"qr_provision_enabled\":%d,"
        "\"tf_card_enabled\":%d}",
        did, model, fw,
        ctx->config.p2p_enabled, ctx->config.ice_transport_policy,
        webrtc_adapter_backend(),
        ctx->config.uart_enabled ? "true" : "false",
        ctx->config.time_sync_enabled ? "true" : "false",
        ctx->config.media_enabled,
        ctx->config.video_width, ctx->config.video_height,
        ctx->config.video_fps_den ? (ctx->config.video_fps_num / ctx->config.video_fps_den) : ctx->config.video_fps_num,
        ctx->config.video_bitrate_kbps,
        ctx->config.audio_enabled, ctx->config.osd_enabled,
        ctx->config.autoir_enabled, ctx->config.qr_provision_enabled,
        ctx->config.tf_card_enabled);
}

static void publish_bad_command(app_context_t *ctx, const char *type, const char *reason)
{
    char esc_type[96];
    char esc_reason[192];
    app_json_escape(type ? type : "", esc_type, sizeof(esc_type));
    app_json_escape(reason ? reason : "bad command", esc_reason, sizeof(esc_reason));
    app_publish_eventf(ctx,
        "{\"type\":\"command_result\",\"ok\":false,\"command\":\"%s\",\"error\":\"%s\"}",
        esc_type, esc_reason);
}

static int set_error(char *error, size_t error_len, const char *message)
{
    if (error && error_len > 0) snprintf(error, error_len, "%s", message ? message : "invalid config");
    return -1;
}

static int copy_checked(char *dst, size_t dst_len, const char *src, char *error, size_t error_len, const char *field)
{
    if (!dst || dst_len == 0 || !src) return set_error(error, error_len, "invalid config value");
    if (strlen(src) >= dst_len) {
        char message[APP_TEXT_MEDIUM];
        snprintf(message, sizeof(message), "%s too long", field ? field : "value");
        return set_error(error, error_len, message);
    }
    memcpy(dst, src, strlen(src) + 1);
    return 0;
}

static int valid_sha256_hex(const char *value)
{
    size_t index;
    if (!value || strlen(value) != 64) return 0;
    for (index = 0; index < 64; index++) {
        if (!isxdigit((unsigned char)value[index])) return 0;
    }
    return 1;
}

static int apply_config_fields(app_context_t *ctx, const char *json, char *error, size_t error_len)
{
    char value[APP_PATH_MAX];
    int int_value;
    int changed = 0;

    if (app_json_get_string(json, "device_id", value, sizeof(value)) > 0) {
        if (!app_is_valid_device_id(value)) return set_error(error, error_len, "invalid device_id");
        if (copy_checked(ctx->config.device_id, sizeof(ctx->config.device_id), value, error, error_len, "device_id") != 0) return -1;
        changed = 1;
    }
    if (app_json_get_string(json, "mqtt_host", value, sizeof(value)) > 0) {
        if (!app_is_safe_host(value)) return set_error(error, error_len, "invalid mqtt_host");
        if (copy_checked(ctx->config.mqtt_host, sizeof(ctx->config.mqtt_host), value, error, error_len, "mqtt_host") != 0) return -1;
        changed = 1;
    }
    if (app_json_get_int(json, "mqtt_port", &int_value) > 0) {
        if (int_value < 1 || int_value > 65535) return set_error(error, error_len, "mqtt_port out of range");
        ctx->config.mqtt_port = int_value;
        changed = 1;
    }
    if (app_json_get_string(json, "mqtt_ws_url", value, sizeof(value)) > 0) {
        if (!app_is_http_url(value) && !app_starts_with(value, "ws://") && !app_starts_with(value, "wss://")) {
            return set_error(error, error_len, "invalid mqtt_ws_url");
        }
        snprintf(ctx->config.mqtt_ws_url, sizeof(ctx->config.mqtt_ws_url), "%s", value);
        changed = 1;
    }
    if (app_json_get_string(json, "turn_ip", value, sizeof(value)) > 0 ||
        app_json_get_string(json, "turn_host", value, sizeof(value)) > 0) {
        if (!app_is_safe_host(value)) return set_error(error, error_len, "invalid turn host");
        if (copy_checked(ctx->config.turn_host, sizeof(ctx->config.turn_host), value, error, error_len, "turn_host") != 0) return -1;
        changed = 1;
    }
    if (app_json_get_int(json, "turn_port", &int_value) > 0) {
        if (int_value < 1 || int_value > 65535) return set_error(error, error_len, "turn_port out of range");
        ctx->config.turn_port = int_value;
        changed = 1;
    }
    if (app_json_get_int(json, "ice_candidate_type", &int_value) > 0) {
        if (int_value < 0 || int_value > 2) return set_error(error, error_len, "ice_candidate_type out of range");
        ctx->config.ice_candidate_type = int_value;
        changed = 1;
    }
    if (app_json_get_int(json, "ice_transport_policy", &int_value) > 0) {
        if (int_value < 0 || int_value > 7) return set_error(error, error_len, "ice_transport_policy out of range (0-7)");
        ctx->config.ice_transport_policy = int_value;
        changed = 1;
    }
    if (app_json_get_bool(json, "uart_enabled", &int_value) > 0) {
        ctx->config.uart_enabled = int_value;
        changed = 1;
    }
    if (app_json_get_string(json, "uart_device", value, sizeof(value)) > 0) {
        snprintf(ctx->config.uart_device, sizeof(ctx->config.uart_device), "%s", value);
        changed = 1;
    }
    if (app_json_get_int(json, "uart_baudrate", &int_value) > 0) {
        if (int_value < 1200 || int_value > 460800) return set_error(error, error_len, "uart_baudrate out of range");
        ctx->config.uart_baudrate = int_value;
        changed = 1;
    }
    if (app_json_get_string(json, "ota_update_url", value, sizeof(value)) > 0) {
        if (value[0] && !app_is_http_url(value)) return set_error(error, error_len, "ota_update_url must be http or https");
        snprintf(ctx->config.ota_update_url, sizeof(ctx->config.ota_update_url), "%s", value);
        changed = 1;
    }
    if (app_json_get_string(json, "ota_state_path", value, sizeof(value)) > 0) {
        snprintf(ctx->config.ota_state_path, sizeof(ctx->config.ota_state_path), "%s", value);
        changed = 1;
    }
    if (app_json_get_bool(json, "device_registration_enabled", &int_value) > 0) {
        ctx->config.device_registration_enabled = int_value;
        changed = 1;
    }
    if (app_json_get_string(json, "device_registration_url", value, sizeof(value)) > 0) {
        if (value[0] && !app_is_http_url(value)) return set_error(error, error_len, "device_registration_url must be http or https");
        snprintf(ctx->config.device_registration_url, sizeof(ctx->config.device_registration_url), "%s", value);
        changed = 1;
    }
    if (app_json_get_bool(json, "time_sync_enabled", &int_value) > 0) {
        ctx->config.time_sync_enabled = int_value;
        changed = 1;
    }
    if (app_json_get_string(json, "ntp_server", value, sizeof(value)) > 0) {
        if (!app_is_safe_host(value)) return set_error(error, error_len, "invalid ntp_server");
        if (copy_checked(ctx->config.ntp_server, sizeof(ctx->config.ntp_server), value, error, error_len, "ntp_server") != 0) return -1;
        changed = 1;
    }
    if (app_json_get_string(json, "timezone", value, sizeof(value)) > 0) {
        if (copy_checked(ctx->config.timezone, sizeof(ctx->config.timezone), value, error, error_len, "timezone") != 0) return -1;
        changed = 1;
    }
    if (app_json_get_bool(json, "wifi_bringup_enabled", &int_value) > 0) {
        ctx->config.wifi_bringup_enabled = int_value;
        changed = 1;
    }
    if (app_json_get_string(json, "wifi_interface", value, sizeof(value)) > 0) {
        if (copy_checked(ctx->config.wifi_interface, sizeof(ctx->config.wifi_interface), value, error, error_len, "wifi_interface") != 0) return -1;
        changed = 1;
    }
    if (app_json_get_string(json, "wifi_start_cmd", value, sizeof(value)) > 0) {
        snprintf(ctx->config.wifi_start_cmd, sizeof(ctx->config.wifi_start_cmd), "%s", value);
        changed = 1;
    }
    if (app_json_get_bool(json, "button_enabled", &int_value) > 0) {
        ctx->config.button_enabled = int_value;
        changed = 1;
    }
    /* media runtime fields (sensor/resolution require restart; these take effect on next stream) */
    if (app_json_get_bool(json, "media_enabled", &int_value) > 0) {
        ctx->config.media_enabled = int_value;
        changed = 1;
    }
    if (app_json_get_bool(json, "audio_enabled", &int_value) > 0) {
        ctx->config.audio_enabled = int_value;
        changed = 1;
    }
    if (app_json_get_bool(json, "osd_enabled", &int_value) > 0) {
        ctx->config.osd_enabled = int_value;
        changed = 1;
    }
    if (app_json_get_bool(json, "autoir_enabled", &int_value) > 0) {
        ctx->config.autoir_enabled = int_value;
        changed = 1;
    }
    if (app_json_get_bool(json, "qr_provision_enabled", &int_value) > 0) {
        ctx->config.qr_provision_enabled = int_value;
        changed = 1;
    }
    if (app_json_get_int(json, "video_bitrate_kbps", &int_value) > 0) {
        if (int_value < 100 || int_value > 20000)
            return set_error(error, error_len, "video_bitrate_kbps out of range (100-20000)");
        ctx->config.video_bitrate_kbps = int_value;
        changed = 1;
    }
    if (app_json_get_bool(json, "video_use_h264", &int_value) > 0) {
        ctx->config.video_use_h264 = int_value;
        changed = 1;
    }
    if (app_json_get_bool(json, "tf_card_enabled", &int_value) > 0) {
        ctx->config.tf_card_enabled = int_value;
        changed = 1;
    }
    if (app_json_get_int(json, "led_gpio", &int_value) > 0) {
        ctx->config.led_gpio = int_value;
        changed = 1;
    }
    return changed;
}

static int handle_config(app_context_t *ctx, const char *json)
{
    char error[APP_TEXT_MEDIUM];
    char esc_error[APP_TEXT_MEDIUM * 2];
    char esc_mqtt[APP_TEXT_MEDIUM * 2];
    char esc_turn[APP_TEXT_MEDIUM * 2];
    int changed = apply_config_fields(ctx, json, error, sizeof(error));
    if (changed < 0) {
        app_json_escape(error, esc_error, sizeof(esc_error));
        return app_publish_eventf(ctx,
            "{\"type\":\"config_result\",\"ok\":false,\"error\":\"%s\"}",
            esc_error);
    }
    if (changed && app_config_save(&ctx->config, ctx->config_path) != 0) {
        return app_publish_eventf(ctx,
            "{\"type\":\"config_result\",\"ok\":false,\"error\":\"save app.conf failed\"}");
    }
    app_json_escape(ctx->config.mqtt_host, esc_mqtt, sizeof(esc_mqtt));
    app_json_escape(ctx->config.turn_host, esc_turn, sizeof(esc_turn));
    return app_publish_eventf(ctx,
        "{\"type\":\"config_result\",\"ok\":true,\"changed\":%s,\"mqtt_host\":\"%s\",\"turn_host\":\"%s\",\"uart_enabled\":%s}",
        changed ? "true" : "false", esc_mqtt, esc_turn,
        ctx->config.uart_enabled ? "true" : "false");
}

static int handle_update_config(app_context_t *ctx, const char *json)
{
    char error[APP_TEXT_MEDIUM];
    char esc_error[APP_TEXT_MEDIUM * 2];
    int changed = apply_config_fields(ctx, json, error, sizeof(error));
    if (changed < 0) {
        app_json_escape(error, esc_error, sizeof(esc_error));
        return app_publish_eventf(ctx,
            "{\"type\":\"update_config_result\",\"ok\":false,\"error\":\"%s\"}",
            esc_error);
    }
    if (changed && app_config_save(&ctx->config, ctx->config_path) != 0) {
        return app_publish_eventf(ctx,
            "{\"type\":\"update_config_result\",\"ok\":false,\"error\":\"save app.conf failed\"}");
    }
    /* 灯光(AutoIR)状态变化时上报 light_status（对接协议） */
    if (strstr(json, "autoir_enabled") != NULL) {
        app_publish_eventf(ctx, "{\"type\":\"light_status\",\"enabled\":%s}",
            ctx->config.autoir_enabled ? "true" : "false");
    }
    return app_publish_eventf(ctx,
        "{\"type\":\"update_config_result\",\"ok\":true,\"changed\":%s,\"message\":\"config saved; some changes require restart\"}",
        changed ? "true" : "false");
}

int app_command_handle_json(app_context_t *ctx, const char *json)
{
    char type[64];
    char url[APP_TEXT_LARGE];
    char text_a[APP_TEXT_MEDIUM];
    char text_b[APP_TEXT_MEDIUM];
    char sha256[APP_TEXT_MEDIUM];
    long long expected_size = 0;

    if (!ctx || !json || !json[0]) return -1;
    if (app_json_get_string(json, "type", type, sizeof(type)) <= 0)
        if (app_json_get_string(json, "command", type, sizeof(type)) <= 0) {
            publish_bad_command(ctx, "", "missing type");
            return -1;
        }

    LOG_DEBUG(TAG, "收到命令 type=%s", type);

    if (strcmp(type, "device_info") == 0 || strcmp(type, "status") == 0) {
        return app_command_publish_device_info(ctx);
    }
    if (strcmp(type, "ota") == 0) {
        if (!ctx->config.ota_enabled) {
            publish_bad_command(ctx, type, "ota disabled");
            return -1;
        }
        if (app_json_get_string(json, "url", url, sizeof(url)) <= 0) {
            snprintf(url, sizeof(url), "%s", ctx->config.ota_update_url);
        }
        if (app_json_get_int64(json, "expected_size", &expected_size) <= 0) {
            app_json_get_int64(json, "size", &expected_size);
        }
        if (app_json_get_string(json, "sha256", sha256, sizeof(sha256)) <= 0) {
            sha256[0] = '\0';
        } else if (!valid_sha256_hex(sha256)) {
            publish_bad_command(ctx, type, "invalid sha256");
            return -1;
        }
        return ota_service_request(ctx, url, expected_size, sha256);
    }
    if (strcmp(type, "voice") == 0 || strcmp(type, "voice_prompt") == 0) {
        if (app_json_get_string(json, "event", text_a, sizeof(text_a)) <= 0) {
            snprintf(text_a, sizeof(text_a), "%s", "prompt");
        }
        if (app_json_get_string(json, "file", text_b, sizeof(text_b)) <= 0) {
            text_b[0] = '\0';
        }
        return voice_service_request(ctx, text_a, text_b);
    }
    if (strcmp(type, "stop") == 0 || strcmp(type, "reboot") == 0 ||
        strcmp(type, "RestartDevice") == 0) {
        app_publish_eventf(ctx, "{\"type\":\"command_result\",\"ok\":true,\"command\":\"%s\"}", type);
        app_context_request_stop(ctx);
        if (strcmp(type, "reboot") == 0 || strcmp(type, "RestartDevice") == 0) {
            /* 停止所有服务后执行系统重启 */
            sync();
            sleep(1);
            system("reboot");
        }
        return 0;
    }
    if (strcmp(type, "offer") == 0) {
        return webrtc_adapter_handle_offer(ctx, json);
    }
    if (strcmp(type, "candidate") == 0) {
        return webrtc_adapter_handle_candidate(ctx, json);
    }
    if (strcmp(type, "bye") == 0) {
        return webrtc_adapter_handle_bye(ctx);
    }
    if (strcmp(type, "config") == 0) {
        return handle_config(ctx, json);
    }
    if (strcmp(type, "update_config") == 0) {
        return handle_update_config(ctx, json);
    }
    if (strcmp(type, "time_sync") == 0 || strcmp(type, "register_device") == 0 ||
        strcmp(type, "device_register") == 0 || strcmp(type, "uart") == 0 ||
        strcmp(type, "factory_reset") == 0 || strcmp(type, "wifi") == 0 ||
        strcmp(type, "wifi_bringup") == 0 || strcmp(type, "led") == 0) {
        return platform_service_handle_command(ctx, type, json);
    }

    publish_bad_command(ctx, type, "unknown command");
    return -1;
}
