#ifndef CAMERA_APP_UTIL_H
#define CAMERA_APP_UTIL_H

#include <stddef.h>

void app_json_escape(const char *src, char *dst, size_t dst_len);
int app_json_get_string(const char *json, const char *key, char *out, size_t out_len);
int app_json_get_int64(const char *json, const char *key, long long *out);
int app_json_get_int(const char *json, const char *key, int *out);
int app_json_get_bool(const char *json, const char *key, int *out);
int app_expand_device_id(const char *src, const char *device_id, char *out, size_t out_len);
int app_starts_with(const char *s, const char *prefix);
int app_is_http_url(const char *s);
int app_is_safe_host(const char *s);
int app_is_valid_device_id(const char *s);
int app_write_placeholder_ppm(const char *path, int width, int height, const char *label);
int app_download_with_wget(const char *url, const char *path, int timeout_sec);
int app_sha256_file_with_tool(const char *path, char *out_hex, size_t out_len);

#endif
