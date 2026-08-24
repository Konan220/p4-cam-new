/*
 * provision.h - QR code WiFi provisioning API
 *
 * WiFi credentials are stored in wpa_supplicant.conf.
 * The app.conf device_id can also be set via QR code.
 */
#ifndef CAMERA_APP_PROVISION_H
#define CAMERA_APP_PROVISION_H

#include "media/capture.h"

/* File paths (must match wpa_supplicant and app startup) */
#define PROVISION_WPA_CONF_PATH   "/system/bin/wpa_supplicant.conf"
#define PROVISION_APP_CONF_PATH   "/system/bin/app.conf"
#define PROVISION_EXTRA_PATH      "/system/bin/provision_extra.txt"

/* WiFi credentials decoded from a QR code JSON payload */
typedef struct {
    char ssid[128];
    char pass[64];
    char device_id[64];  /* optional: set/override device_id in app.conf */
    char code[64];       /* optional: 预绑定码 prebind_code，用于扫码绑定 */
    char other[256];     /* optional: appended to provision_extra.txt */
} provision_wifi_t;

/* Return 1 if wpa_supplicant.conf contains a non-empty ssid, else 0 */
int provision_wifi_configured(void);

/* Write wpa_supplicant.conf with the given SSID/password */
int provision_apply_wifi(const provision_wifi_t *w);

/* Blank the SSID in wpa_supplicant.conf (triggers re-provisioning on next boot) */
int provision_reset_wifi(void);

/* Remove wpa_supplicant.conf and app.conf (full factory reset) */
int provision_factory_reset(void);

/* Update (or append) device_id= in app.conf */
int provision_apply_device_id(const char *device_id);

/*
 * Initialise raw NV12 capture, scan for a QR code containing a WiFi JSON
 * payload, decode it, and store the result in *out.
 *
 * cfg         - capture config used to init camera in raw-NV12 snap mode
 * scan_w/h    - resolution for QR scan (e.g. 640x360 for speed)
 * timeout_sec - max wall-clock seconds to scan (0 = indefinite)
 * out         - filled on success
 *
 * Returns 0 on success, -1 on timeout/interrupt, -3 on init failure.
 * The camera is de-initialised before returning.
 */
int provision_scan_qr_wifi(const capture_config_t *cfg,
                            int scan_w, int scan_h,
                            int timeout_sec,
                            provision_wifi_t *out);

#endif /* CAMERA_APP_PROVISION_H */
