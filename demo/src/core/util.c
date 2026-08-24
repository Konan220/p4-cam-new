#define _GNU_SOURCE

#include "core/util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

void app_json_escape(const char *src, char *dst, size_t dst_len)
{
    size_t wi = 0;
    if (!dst || dst_len == 0) return;
    if (!src) src = "";
    for (; *src && wi + 1 < dst_len; src++) {
        unsigned char c = (unsigned char)*src;
        if ((c == '"' || c == '\\') && wi + 2 < dst_len) {
            dst[wi++] = '\\';
            dst[wi++] = (char)c;
        } else if (c == '\n' && wi + 2 < dst_len) {
            dst[wi++] = '\\';
            dst[wi++] = 'n';
        } else if (c == '\r') {
            continue;
        } else if (c >= 32) {
            dst[wi++] = (char)c;
        }
    }
    dst[wi] = '\0';
}

static const char *find_key_value(const char *json, const char *key)
{
    char needle[96];
    const char *p;
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    p = json;
    while ((p = strstr(p, needle)) != NULL) {
        const char *q = p + strlen(needle);
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q == ':') {
            q++;
            while (*q && isspace((unsigned char)*q)) q++;
            return q;
        }
        p += strlen(needle);
    }
    return NULL;
}

int app_json_get_string(const char *json, const char *key, char *out, size_t out_len)
{
    const char *p;
    size_t wi = 0;
    int escaped = 0;

    if (!json || !key || !out || out_len == 0) return -1;
    out[0] = '\0';
    p = find_key_value(json, key);
    if (!p) return 0;
    if (*p != '"') return -1;
    p++;
    while (*p) {
        if (escaped) {
            char c = *p;
            if (c == 'n') c = '\n';
            if (wi + 1 < out_len) out[wi++] = c;
            escaped = 0;
        } else if (*p == '\\') {
            escaped = 1;
        } else if (*p == '"') {
            out[wi] = '\0';
            return 1;
        } else if (wi + 1 < out_len) {
            out[wi++] = *p;
        } else {
            /* 截断：out 已满，丢弃剩余字符 */
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) p++;
                p++;
            }
            out[wi] = '\0';
            return -2;  /* 截断 */
        }
        p++;
    }
    out[wi] = '\0';
    return -1;
}

int app_json_get_int64(const char *json, const char *key, long long *out)
{
    const char *p;
    char *end = NULL;
    long long value;
    if (!json || !key || !out) return -1;
    p = find_key_value(json, key);
    if (!p) return 0;
    errno = 0;
    value = strtoll(p, &end, 10);
    if (errno != 0 || end == p) return -1;
    *out = value;
    return 1;
}

int app_json_get_int(const char *json, const char *key, int *out)
{
    long long value;
    int rc = app_json_get_int64(json, key, &value);
    if (rc <= 0) return rc;
    *out = (int)value;
    return 1;
}

int app_json_get_bool(const char *json, const char *key, int *out)
{
    const char *p;
    int value;
    int rc;
    if (!json || !key || !out) return -1;
    rc = app_json_get_int(json, key, &value);
    if (rc > 0) {
        *out = value ? 1 : 0;
        return 1;
    }
    p = find_key_value(json, key);
    if (!p) return 0;
    if (strncmp(p, "true", 4) == 0) { *out = 1; return 1; }
    if (strncmp(p, "false", 5) == 0) { *out = 0; return 1; }
    return -1;
}

int app_expand_device_id(const char *src, const char *device_id, char *out, size_t out_len)
{
    size_t wi = 0;
    if (!src || !out || out_len == 0) return -1;
    if (!device_id) device_id = "";
    while (*src && wi + 1 < out_len) {
        if (strncmp(src, "{device_id}", 11) == 0) {
            size_t id_len = strlen(device_id);
            if (wi + id_len >= out_len) return -1;
            memcpy(out + wi, device_id, id_len);
            wi += id_len;
            src += 11;
        } else {
            out[wi++] = *src++;
        }
    }
    if (*src) return -1;
    out[wi] = '\0';
    return 0;
}

int app_starts_with(const char *s, const char *prefix)
{
    if (!s || !prefix) return 0;
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

int app_is_http_url(const char *s)
{
    if (!s || !s[0]) return 0;
    return app_starts_with(s, "http://") || app_starts_with(s, "https://");
}

int app_is_safe_host(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    if (!s || !s[0]) return 0;
    for (; *p; p++) {
        if (*p <= 32 || *p == '/' || *p == '\\' || *p == ':' || *p == '@') return 0;
    }
    return 1;
}

int app_is_valid_device_id(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    size_t len;
    if (!s || !s[0]) return 0;
    len = strlen(s);
    if (len >= 64) return 0;
    for (; *p; p++) {
        if (!(isalnum(*p) || *p == '_' || *p == '-' || *p == '.' || *p == ':')) return 0;
    }
    return 1;
}

int app_write_placeholder_ppm(const char *path, int width, int height, const char *label)
{
    FILE *fp;
    int x, y;
    if (!path || width <= 0 || height <= 0) return -1;
    fp = fopen(path, "wb");
    if (!fp) return -1;
    fprintf(fp, "P6\n# %s\n%d %d\n255\n", label ? label : "camera_app snapshot", width, height);
    for (y = 0; y < height; y++) {
        for (x = 0; x < width; x++) {
            unsigned char rgb[3];
            rgb[0] = (unsigned char)((x * 255) / width);
            rgb[1] = (unsigned char)((y * 255) / height);
            rgb[2] = (unsigned char)(((x + y) * 255) / (width + height));
            fwrite(rgb, 1, sizeof(rgb), fp);
        }
    }
    return fclose(fp) == 0 ? 0 : -1;
}

int app_download_with_wget(const char *url, const char *path, int timeout_sec)
{
    pid_t pid;
    int status;
    char timeout_arg[32];

    if (!url || !url[0] || !path || !path[0]) return -1;
    if (timeout_sec <= 0) timeout_sec = 60;
    snprintf(timeout_arg, sizeof(timeout_arg), "--timeout=%d", timeout_sec);

    pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execlp("wget", "wget", "-O", path, timeout_arg, url, (char *)NULL);
        execlp("busybox", "busybox", "wget", "-O", path, timeout_arg, url, (char *)NULL);
        _exit(127);
    }
    if (waitpid(pid, &status, 0) < 0) return -1;
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

int app_sha256_file_with_tool(const char *path, char *out_hex, size_t out_len)
{
    int pipefd[2];
    pid_t pid;
    int status;
    char buf[160];
    ssize_t n;
    size_t i;

    if (!path || !path[0] || !out_hex || out_len < 65) return -1;
    out_hex[0] = '\0';
    if (pipe(pipefd) != 0) return -1;
    pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        execlp("sha256sum", "sha256sum", path, (char *)NULL);
        execlp("busybox", "busybox", "sha256sum", path, (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    n = read(pipefd[0], buf, sizeof(buf) - 1);
    close(pipefd[0]);
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0) || n < 64) return -1;
    buf[n] = '\0';
    for (i = 0; i < 64; i++) {
        if (!isxdigit((unsigned char)buf[i])) return -1;
        out_hex[i] = (char)tolower((unsigned char)buf[i]);
    }
    out_hex[64] = '\0';
    return 0;
}
