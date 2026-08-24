#ifndef CAMERA_APP_CONFIG_H
#define CAMERA_APP_CONFIG_H

#include <stddef.h>

#define APP_TEXT_SMALL 64
#define APP_TEXT_MEDIUM 128
#define APP_TEXT_LARGE 512
#define APP_PATH_MAX 512

typedef struct {
    char device_id[APP_TEXT_SMALL];
    char device_model[APP_TEXT_SMALL];
    char firmware_version[APP_TEXT_SMALL];

    int p2p_enabled;
    char mqtt_host[APP_TEXT_MEDIUM];
    int mqtt_port;
    char mqtt_ws_url[APP_TEXT_LARGE];
    char turn_host[APP_TEXT_MEDIUM];
    int turn_port;
    char turn_user[APP_TEXT_SMALL];
    char turn_pass[APP_TEXT_SMALL];
    int ice_candidate_type;
    int ice_transport_policy;

    int uart_enabled;
    char uart_device[APP_PATH_MAX];
    int uart_baudrate;

    int watchdog_enabled;
    int watchdog_timeout_sec;
    int watchdog_feed_interval_sec;

    int ota_enabled;
    char ota_update_url[APP_TEXT_LARGE];
    char ota_state_path[APP_PATH_MAX];

    int voice_enabled;
    char voice_audio_dir[APP_PATH_MAX];

    char wpa_config_path[APP_PATH_MAX];

    int device_registration_enabled;
    char device_registration_url[APP_TEXT_LARGE];
    char bind_api_url[APP_TEXT_LARGE];       /* 扫码绑定 HTTP 接口（prebind） */
    char model_code[APP_TEXT_SMALL];         /* 型号代码，默认 camera_one */
    int time_sync_enabled;
    char ntp_server[APP_TEXT_MEDIUM];
    char timezone[APP_TEXT_SMALL];
    int wifi_bringup_enabled;
    char wifi_interface[APP_TEXT_SMALL];
    char wifi_start_cmd[APP_TEXT_LARGE];
    int button_enabled;
    int factory_reset_gpio;
    int factory_reset_hold_ms;

    /* ---- media (IMP video/audio/OSD/AutoIR/QR provision) ---- */
    int  media_enabled;
    char sensor_name[APP_TEXT_SMALL]; /* e.g. "gc2053" */
    int  sensor_i2c_addr;             /* e.g. 0x37 */
    int  video_width;
    int  video_height;
    int  video_fps_num;
    int  video_fps_den;
    int  video_bitrate_kbps;
    int  video_fs_chn;                /* IMP FrameSource channel */
    int  video_enc_chn;               /* IMP Encoder channel */
    int  video_use_h264;              /* 0 = H.265 (default), 1 = H.264 */
    int  audio_enabled;
    int  audio_dev;                   /* IMP AI device index (default 1) */
    int  audio_chn;                   /* IMP AI channel index (default 0) */
    int  audio_sample_rate;           /* default 8000 */
    int  osd_enabled;
    int  autoir_enabled;
    int  qr_provision_enabled;
    int  qr_scan_width;               /* QR scan resolution width  (e.g. 640) */
    int  qr_scan_height;              /* QR scan resolution height (e.g. 360) */
    int  qr_scan_timeout_sec;         /* 0 = scan indefinitely */

    /* ---- TF card / storage ---- */
    int  tf_card_enabled;                   /* 1 = enable TF card monitoring */
    char tf_card_mount_point[APP_PATH_MAX]; /* e.g. "/mnt/tfcard" */
    char tf_card_device[APP_TEXT_MEDIUM];   /* e.g. "/dev/mmcblk0p1" */
    char tf_card_fs_type[APP_TEXT_SMALL];   /* "vfat" or "ext4" */

    /* ---- LED (PB25 default) ---- */
    int  led_gpio;           /* GPIO number, -1 = disabled */
} app_config_t;

void app_config_set_defaults(app_config_t *cfg);
int app_config_load(app_config_t *cfg, const char *path);
int app_config_save(const app_config_t *cfg, const char *path);
int app_config_load_or_create(app_config_t *cfg, const char *path);
int app_config_ensure_device_id(app_config_t *cfg, const char *path);

#endif
