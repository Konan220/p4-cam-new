#include "core/config.h"
#include "core/log.h"
#include "firmware_version.h"

#define TAG "CONFIG"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <net/if.h>
#include <unistd.h>

#define DEVICE_ID_PREFIX "Bunopili_CAM_"

static void copy_text(char *dst, size_t dst_len, const char *src)
{
    if (!dst || dst_len == 0) return;
    if (!src) src = "";
    snprintf(dst, dst_len, "%s", src);
}

/* 读取 wlan0 MAC 地址，格式化为 12 位十六进制字符串（去冒号） */
static int get_wlan_mac(char *out, size_t out_len)
{
    int fd;
    struct ifreq ifr;

    if (!out || out_len < 13) return -1;
    out[0] = '\0';

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "wlan0");
    if (ioctl(fd, SIOCGIFHWADDR, &ifr) < 0) {
        close(fd);
        return -1;
    }
    close(fd);

    snprintf(out, out_len, "%02X%02X%02X%02X%02X%02X",
             (unsigned char)ifr.ifr_hwaddr.sa_data[0],
             (unsigned char)ifr.ifr_hwaddr.sa_data[1],
             (unsigned char)ifr.ifr_hwaddr.sa_data[2],
             (unsigned char)ifr.ifr_hwaddr.sa_data[3],
             (unsigned char)ifr.ifr_hwaddr.sa_data[4],
             (unsigned char)ifr.ifr_hwaddr.sa_data[5]);
    return 0;
}

/* 生成默认设备ID: Bunopili_V + MAC（如 Bunopili_V3CDC75815738） */
static void make_default_device_id(char *out, size_t out_len)
{
    char mac[16];
    if (!out || out_len == 0) return;
    if (get_wlan_mac(mac, sizeof(mac)) == 0) {
        snprintf(out, out_len, "%s%s", DEVICE_ID_PREFIX, mac);
    } else {
        snprintf(out, out_len, "%s%s", DEVICE_ID_PREFIX, "UNKNOWN");
    }
}

static char *trim(char *s)
{
    char *end;
    while (*s && isspace((unsigned char)*s)) s++;
    end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) end--;
    *end = '\0';
    return s;
}

void app_config_set_defaults(app_config_t *cfg)
{
    char default_device_id[APP_TEXT_MEDIUM];
    memset(cfg, 0, sizeof(*cfg));
    make_default_device_id(default_device_id, sizeof(default_device_id));
    copy_text(cfg->device_id, sizeof(cfg->device_id), default_device_id);
    copy_text(cfg->device_model, sizeof(cfg->device_model), "camera-t32");
    copy_text(cfg->firmware_version, sizeof(cfg->firmware_version), CARMEN_FIRMWARE_VERSION);
    cfg->p2p_enabled = 1;
    copy_text(cfg->mqtt_host, sizeof(cfg->mqtt_host), "mqtt.bunopili.green");
    cfg->mqtt_port = 1883;
    cfg->mqtt_ws_url[0] = '\0';
    copy_text(cfg->turn_host, sizeof(cfg->turn_host), "relay.bunopili.green");
    cfg->turn_port = 3478;
    copy_text(cfg->turn_user, sizeof(cfg->turn_user), "admin");
    copy_text(cfg->turn_pass, sizeof(cfg->turn_pass), "123456");
    cfg->ice_candidate_type = 0;
    cfg->ice_transport_policy = 0;
    cfg->uart_enabled = 0;
    copy_text(cfg->uart_device, sizeof(cfg->uart_device), "/dev/ttyS2");
    cfg->uart_baudrate = 115200;
    cfg->watchdog_enabled = 1;
    cfg->watchdog_timeout_sec = 20;
    cfg->watchdog_feed_interval_sec = 5;
    cfg->ota_enabled = 1;
    copy_text(cfg->ota_update_url, sizeof(cfg->ota_update_url), "https://web.webrtc.h5code.store/ota/{device_id}");
    copy_text(cfg->ota_state_path, sizeof(cfg->ota_state_path), "/system/bin/camera_ota_state");
    cfg->voice_enabled = 1;
    copy_text(cfg->voice_audio_dir, sizeof(cfg->voice_audio_dir), "/system/bin/AudioFile");
    copy_text(cfg->wpa_config_path, sizeof(cfg->wpa_config_path), "/system/bin/wpa_supplicant.conf");
    cfg->device_registration_enabled = 0;
    cfg->device_registration_url[0] = '\0';
    copy_text(cfg->bind_api_url, sizeof(cfg->bind_api_url),
              "https://service.app.bunopili.cn/api/device/camera/bind");
    copy_text(cfg->model_code, sizeof(cfg->model_code), "camera_one");
    cfg->time_sync_enabled = 1;
    copy_text(cfg->ntp_server, sizeof(cfg->ntp_server), "ntp.tencent.com");
    copy_text(cfg->timezone, sizeof(cfg->timezone), "CST-8");
    cfg->wifi_bringup_enabled = 1;
    copy_text(cfg->wifi_interface, sizeof(cfg->wifi_interface), "wlan0");
    cfg->wifi_start_cmd[0] = '\0';
    cfg->button_enabled = 1;
    cfg->factory_reset_gpio = 19;
    cfg->factory_reset_hold_ms = 5000;

    /* media */
    cfg->media_enabled = 1;
    copy_text(cfg->sensor_name, sizeof(cfg->sensor_name), "gc2063");
    cfg->sensor_i2c_addr     = 0x37;
    cfg->video_width         = 1920;
    cfg->video_height        = 1080;
    cfg->video_fps_num       = 30;
    cfg->video_fps_den       = 1;
    cfg->video_bitrate_kbps  = 2000;
    cfg->video_fs_chn        = 0;
    cfg->video_enc_chn       = 0;
    cfg->video_use_h264      = 0;
    cfg->audio_enabled       = 1;
    cfg->audio_dev           = 1;
    cfg->audio_chn           = 0;
    cfg->audio_sample_rate   = 8000;
    cfg->osd_enabled         = 1;
    cfg->autoir_enabled      = 1;
    cfg->qr_provision_enabled  = 1;
    cfg->qr_scan_width         = 1920;
    cfg->qr_scan_height        = 1080;
    cfg->qr_scan_timeout_sec   = 120;

    /* TF card */
    cfg->tf_card_enabled = 1;
    copy_text(cfg->tf_card_mount_point, sizeof(cfg->tf_card_mount_point), "/system/sdcard");
    copy_text(cfg->tf_card_device, sizeof(cfg->tf_card_device), "/dev/mmcblk0p1");
    copy_text(cfg->tf_card_fs_type, sizeof(cfg->tf_card_fs_type), "vfat");

    /* LED: PB25 = GPIO 57 */
    cfg->led_gpio = 57;
}

static void set_key(app_config_t *cfg, const char *key, const char *value)
{
    if (strcmp(key, "device_id") == 0) copy_text(cfg->device_id, sizeof(cfg->device_id), value);
    else if (strcmp(key, "device_model") == 0) copy_text(cfg->device_model, sizeof(cfg->device_model), value);
    else if (strcmp(key, "firmware_version") == 0) copy_text(cfg->firmware_version, sizeof(cfg->firmware_version), value);
    else if (strcmp(key, "p2p_enabled") == 0) cfg->p2p_enabled = atoi(value);
    else if (strcmp(key, "mqtt_host") == 0) copy_text(cfg->mqtt_host, sizeof(cfg->mqtt_host), value);
    else if (strcmp(key, "mqtt_port") == 0) cfg->mqtt_port = atoi(value);
    else if (strcmp(key, "mqtt_ws_url") == 0) copy_text(cfg->mqtt_ws_url, sizeof(cfg->mqtt_ws_url), value);
    else if (strcmp(key, "turn_host") == 0 || strcmp(key, "turn_ip") == 0) copy_text(cfg->turn_host, sizeof(cfg->turn_host), value);
    else if (strcmp(key, "turn_port") == 0) cfg->turn_port = atoi(value);
    else if (strcmp(key, "turn_user") == 0) copy_text(cfg->turn_user, sizeof(cfg->turn_user), value);
    else if (strcmp(key, "turn_pass") == 0) copy_text(cfg->turn_pass, sizeof(cfg->turn_pass), value);
    else if (strcmp(key, "ice_candidate_type") == 0) cfg->ice_candidate_type = atoi(value);
    else if (strcmp(key, "ice_transport_policy") == 0) cfg->ice_transport_policy = atoi(value);
    else if (strcmp(key, "uart_enabled") == 0) cfg->uart_enabled = atoi(value);
    else if (strcmp(key, "uart_device") == 0) copy_text(cfg->uart_device, sizeof(cfg->uart_device), value);
    else if (strcmp(key, "uart_baudrate") == 0) cfg->uart_baudrate = atoi(value);
    else if (strcmp(key, "watchdog_enabled") == 0) cfg->watchdog_enabled = atoi(value);
    else if (strcmp(key, "watchdog_timeout_sec") == 0) cfg->watchdog_timeout_sec = atoi(value);
    else if (strcmp(key, "watchdog_feed_interval_sec") == 0) cfg->watchdog_feed_interval_sec = atoi(value);
    else if (strcmp(key, "ota_enabled") == 0) cfg->ota_enabled = atoi(value);
    else if (strcmp(key, "ota_update_url") == 0) copy_text(cfg->ota_update_url, sizeof(cfg->ota_update_url), value);
    else if (strcmp(key, "ota_state_path") == 0) copy_text(cfg->ota_state_path, sizeof(cfg->ota_state_path), value);
    else if (strcmp(key, "voice_enabled") == 0) cfg->voice_enabled = atoi(value);
    else if (strcmp(key, "voice_audio_dir") == 0) copy_text(cfg->voice_audio_dir, sizeof(cfg->voice_audio_dir), value);
    else if (strcmp(key, "wpa_config_path") == 0) copy_text(cfg->wpa_config_path, sizeof(cfg->wpa_config_path), value);
    else if (strcmp(key, "device_registration_enabled") == 0) cfg->device_registration_enabled = atoi(value);
    else if (strcmp(key, "device_registration_url") == 0) copy_text(cfg->device_registration_url, sizeof(cfg->device_registration_url), value);
    else if (strcmp(key, "bind_api_url") == 0) copy_text(cfg->bind_api_url, sizeof(cfg->bind_api_url), value);
    else if (strcmp(key, "model_code") == 0) copy_text(cfg->model_code, sizeof(cfg->model_code), value);
    else if (strcmp(key, "time_sync_enabled") == 0) cfg->time_sync_enabled = atoi(value);
    else if (strcmp(key, "ntp_server") == 0) copy_text(cfg->ntp_server, sizeof(cfg->ntp_server), value);
    else if (strcmp(key, "timezone") == 0) copy_text(cfg->timezone, sizeof(cfg->timezone), value);
    else if (strcmp(key, "wifi_bringup_enabled") == 0) cfg->wifi_bringup_enabled = atoi(value);
    else if (strcmp(key, "wifi_interface") == 0) copy_text(cfg->wifi_interface, sizeof(cfg->wifi_interface), value);
    else if (strcmp(key, "wifi_start_cmd") == 0) copy_text(cfg->wifi_start_cmd, sizeof(cfg->wifi_start_cmd), value);
    else if (strcmp(key, "button_enabled") == 0) cfg->button_enabled = atoi(value);
    else if (strcmp(key, "factory_reset_gpio") == 0) cfg->factory_reset_gpio = atoi(value);
    else if (strcmp(key, "factory_reset_hold_ms") == 0) cfg->factory_reset_hold_ms = atoi(value);
    /* media */
    else if (strcmp(key, "media_enabled") == 0) cfg->media_enabled = atoi(value);
    else if (strcmp(key, "sensor_name") == 0) copy_text(cfg->sensor_name, sizeof(cfg->sensor_name), value);
    else if (strcmp(key, "sensor_i2c_addr") == 0) cfg->sensor_i2c_addr = (int)strtol(value, NULL, 0);
    else if (strcmp(key, "video_width") == 0) cfg->video_width = atoi(value);
    else if (strcmp(key, "video_height") == 0) cfg->video_height = atoi(value);
    else if (strcmp(key, "video_fps_num") == 0 || strcmp(key, "fps") == 0 || strcmp(key, "fps_num") == 0) cfg->video_fps_num = atoi(value);
    else if (strcmp(key, "video_fps_den") == 0) cfg->video_fps_den = atoi(value);
    else if (strcmp(key, "video_bitrate_kbps") == 0) cfg->video_bitrate_kbps = atoi(value);
    else if (strcmp(key, "video_fs_chn") == 0) cfg->video_fs_chn = atoi(value);
    else if (strcmp(key, "video_enc_chn") == 0) cfg->video_enc_chn = atoi(value);
    else if (strcmp(key, "video_use_h264") == 0) cfg->video_use_h264 = atoi(value);
    else if (strcmp(key, "video_codec") == 0) {
        if (strcmp(value, "h264") == 0 || strcmp(value, "H264") == 0) cfg->video_use_h264 = 1;
        else if (strcmp(value, "h265") == 0 || strcmp(value, "H265") == 0) cfg->video_use_h264 = 0;
    }
    else if (strcmp(key, "audio_enabled") == 0) cfg->audio_enabled = atoi(value);
    else if (strcmp(key, "audio_dev") == 0) cfg->audio_dev = atoi(value);
    else if (strcmp(key, "audio_chn") == 0) cfg->audio_chn = atoi(value);
    else if (strcmp(key, "audio_sample_rate") == 0) cfg->audio_sample_rate = atoi(value);
    else if (strcmp(key, "osd_enabled") == 0) cfg->osd_enabled = atoi(value);
    else if (strcmp(key, "autoir_enabled") == 0) cfg->autoir_enabled = atoi(value);
    else if (strcmp(key, "qr_provision_enabled") == 0) cfg->qr_provision_enabled = atoi(value);
    else if (strcmp(key, "qr_scan_width") == 0 || strcmp(key, "qr_frame_width") == 0) cfg->qr_scan_width = atoi(value);
    else if (strcmp(key, "qr_scan_height") == 0 || strcmp(key, "qr_frame_height") == 0) cfg->qr_scan_height = atoi(value);
    else if (strcmp(key, "qr_scan_timeout_sec") == 0) cfg->qr_scan_timeout_sec = atoi(value);
    else if (strcmp(key, "tf_card_enabled") == 0) cfg->tf_card_enabled = atoi(value);
    else if (strcmp(key, "tf_card_mount_point") == 0) copy_text(cfg->tf_card_mount_point, sizeof(cfg->tf_card_mount_point), value);
    else if (strcmp(key, "tf_card_device") == 0) copy_text(cfg->tf_card_device, sizeof(cfg->tf_card_device), value);
    else if (strcmp(key, "tf_card_fs_type") == 0) copy_text(cfg->tf_card_fs_type, sizeof(cfg->tf_card_fs_type), value);
    else if (strcmp(key, "led_gpio") == 0) cfg->led_gpio = atoi(value);
}

int app_config_load(app_config_t *cfg, const char *path)
{
    FILE *fp = fopen(path, "r");
    char line[1024];
    if (!fp) return -1;
    app_config_set_defaults(cfg);
    while (fgets(line, sizeof(line), fp)) {
        char *work = trim(line);
        char *eq;
        if (!work[0] || work[0] == '#') continue;
        eq = strchr(work, '=');
        if (!eq) continue;
        *eq = '\0';
        set_key(cfg, trim(work), trim(eq + 1));
    }
    fclose(fp);

    /* 若 app.conf 未配置 device_id（或为空），自动按 wlan MAC 生成 Bunopili_CAM_XXXXXXXX */
    if (cfg->device_id[0] == '\0') {
        char default_device_id[APP_TEXT_MEDIUM];
        make_default_device_id(default_device_id, sizeof(default_device_id));
        copy_text(cfg->device_id, sizeof(cfg->device_id), default_device_id);
    }
    return 0;
}

int app_config_save(const app_config_t *cfg, const char *path)
{
    FILE *fp = fopen(path, "w");
    if (!fp) return -1;
    fprintf(fp, "device_id=%s\n", cfg->device_id);
    fprintf(fp, "device_model=%s\n", cfg->device_model);
    fprintf(fp, "firmware_version=%s\n", cfg->firmware_version);
    fprintf(fp, "p2p_enabled=%d\nmqtt_host=%s\nmqtt_port=%d\nturn_host=%s\nturn_port=%d\nturn_user=%s\nturn_pass=%s\nice_transport_policy=%d\n",
        cfg->p2p_enabled, cfg->mqtt_host, cfg->mqtt_port,
        cfg->turn_host, cfg->turn_port, cfg->turn_user, cfg->turn_pass,
        cfg->ice_transport_policy);
    fprintf(fp, "uart_enabled=%d\nuart_device=%s\nuart_baudrate=%d\n",
        cfg->uart_enabled, cfg->uart_device, cfg->uart_baudrate);
    fprintf(fp, "watchdog_enabled=%d\nwatchdog_timeout_sec=%d\nwatchdog_feed_interval_sec=%d\n",
        cfg->watchdog_enabled, cfg->watchdog_timeout_sec, cfg->watchdog_feed_interval_sec);
    fprintf(fp, "ota_enabled=%d\nota_update_url=%s\nota_state_path=%s\n",
        cfg->ota_enabled, cfg->ota_update_url, cfg->ota_state_path);
    fprintf(fp, "voice_enabled=%d\nvoice_audio_dir=%s\n", cfg->voice_enabled, cfg->voice_audio_dir);
    fprintf(fp, "wpa_config_path=%s\n", cfg->wpa_config_path);
    fprintf(fp, "device_registration_enabled=%d\ndevice_registration_url=%s\n",
        cfg->device_registration_enabled, cfg->device_registration_url);
    fprintf(fp, "bind_api_url=%s\nmodel_code=%s\n",
        cfg->bind_api_url, cfg->model_code);
    fprintf(fp, "time_sync_enabled=%d\nntp_server=%s\ntimezone=%s\n",
        cfg->time_sync_enabled, cfg->ntp_server, cfg->timezone);
    fprintf(fp, "wifi_bringup_enabled=%d\nwifi_interface=%s\nwifi_start_cmd=%s\n",
        cfg->wifi_bringup_enabled, cfg->wifi_interface, cfg->wifi_start_cmd);
    fprintf(fp, "button_enabled=%d\nfactory_reset_gpio=%d\nfactory_reset_hold_ms=%d\n",
        cfg->button_enabled, cfg->factory_reset_gpio, cfg->factory_reset_hold_ms);
    fprintf(fp, "media_enabled=%d\nsensor_name=%s\nsensor_i2c_addr=0x%x\n",
        cfg->media_enabled, cfg->sensor_name, (unsigned int)cfg->sensor_i2c_addr);
    fprintf(fp, "video_width=%d\nvideo_height=%d\nvideo_fps_num=%d\nvideo_fps_den=%d\nvideo_bitrate_kbps=%d\n",
        cfg->video_width, cfg->video_height, cfg->video_fps_num, cfg->video_fps_den, cfg->video_bitrate_kbps);
    fprintf(fp, "video_fs_chn=%d\nvideo_enc_chn=%d\n",
        cfg->video_fs_chn, cfg->video_enc_chn);
    fprintf(fp, "audio_enabled=%d\naudio_dev=%d\naudio_chn=%d\naudio_sample_rate=%d\n",
        cfg->audio_enabled, cfg->audio_dev, cfg->audio_chn, cfg->audio_sample_rate);
    fprintf(fp, "osd_enabled=%d\nautoir_enabled=%d\n",
        cfg->osd_enabled, cfg->autoir_enabled);
    fprintf(fp, "qr_provision_enabled=%d\nqr_scan_width=%d\nqr_scan_height=%d\nqr_scan_timeout_sec=%d\n",
        cfg->qr_provision_enabled, cfg->qr_scan_width, cfg->qr_scan_height, cfg->qr_scan_timeout_sec);
    fprintf(fp, "tf_card_enabled=%d\ntf_card_mount_point=%s\ntf_card_device=%s\ntf_card_fs_type=%s\n",
        cfg->tf_card_enabled, cfg->tf_card_mount_point, cfg->tf_card_device, cfg->tf_card_fs_type);
    fprintf(fp, "led_gpio=%d\n", cfg->led_gpio);
    /* B6.1 唯一配置源: 这三项能解析也必须能写回, 否则运行期改动重启即丢。 */
    fprintf(fp, "mqtt_ws_url=%s\nice_candidate_type=%d\nvideo_use_h264=%d\n",
        cfg->mqtt_ws_url, cfg->ice_candidate_type, cfg->video_use_h264);
    fclose(fp);
    return 0;
}

int app_config_load_or_create(app_config_t *cfg, const char *path)
{
    if (app_config_load(cfg, path) == 0) return 0;
    app_config_set_defaults(cfg);
    app_config_save(cfg, path);
    return 0;
}

/*
 * 网络就绪后确保 device_id 为有效值：
 * - 若 device_id 为空或为 "...UNKNOWN"（此前 wlan0 未就绪时的兜底值），
 *   重新按 wlan0 MAC 生成并写回 app.conf 固化。
 * - MQTT 连接（clientId/username/password）、事件上报、OTA、绑定均使用该
 *   稳定唯一的 ID，二维码中不再携带/覆盖 device_id。
 * 返回 1=已重新生成并固化, 0=无需变更, -1=MAC 仍不可读（保持原值）。
 */
int app_config_ensure_device_id(app_config_t *cfg, const char *path)
{
    char generated[APP_TEXT_MEDIUM];
    if (!cfg) return -1;

    /* 已有有效值（非空且非 UNKNOWN 兜底）则无需变更 */
    if (cfg->device_id[0] && strstr(cfg->device_id, "UNKNOWN") == NULL)
        return 0;

    make_default_device_id(generated, sizeof(generated));
    if (strstr(generated, "UNKNOWN") != NULL) {
        LOG_WARN(TAG, "device_id: wlan0 MAC 仍不可读，保持当前值 \"%s\"",
                 cfg->device_id[0] ? cfg->device_id : "(空)");
        return -1;
    }

    LOG_INFO(TAG, "device_id 重新生成: \"%s\" -> \"%s\"",
             cfg->device_id[0] ? cfg->device_id : "(空)", generated);
    copy_text(cfg->device_id, sizeof(cfg->device_id), generated);
    if (app_config_save(cfg, path) != 0)
        LOG_WARN(TAG, "device_id 写回 %s 失败", path);
    else
        LOG_INFO(TAG, "device_id 已固化到 %s", path);
    return 1;
}
