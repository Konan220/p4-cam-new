#include "core/log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef enum {
    APP_LOG_DEBUG = 0,
    APP_LOG_INFO = 1,
    APP_LOG_WARN = 2,
    APP_LOG_ERROR = 3,
    APP_LOG_NONE = 4
} app_log_level_t;

static app_log_level_t g_log_level = APP_LOG_INFO;

static app_log_level_t parse_level(const char *level)
{
    if (!level || !level[0]) return APP_LOG_INFO;
    if (strcmp(level, "DEBUG") == 0 || strcmp(level, "debug") == 0) return APP_LOG_DEBUG;
    if (strcmp(level, "INFO") == 0 || strcmp(level, "info") == 0) return APP_LOG_INFO;
    if (strcmp(level, "WARN") == 0 || strcmp(level, "warn") == 0 || strcmp(level, "WARNING") == 0 || strcmp(level, "warning") == 0) return APP_LOG_WARN;
    if (strcmp(level, "ERROR") == 0 || strcmp(level, "error") == 0) return APP_LOG_ERROR;
    if (strcmp(level, "NONE") == 0 || strcmp(level, "none") == 0) return APP_LOG_NONE;
    return APP_LOG_INFO;
}

static app_log_level_t level_value(const char *level)
{
    if (!level) return APP_LOG_INFO;
    if (strcmp(level, "DEBUG") == 0) return APP_LOG_DEBUG;
    if (strcmp(level, "WARN") == 0) return APP_LOG_WARN;
    if (strcmp(level, "ERROR") == 0) return APP_LOG_ERROR;
    return APP_LOG_INFO;
}

void app_log_init(void)
{
    const char *tz = getenv("TZ");
    const char *level = getenv("CAMERA_APP_LOG_LEVEL");
    if (!tz || !tz[0]) {
        setenv("TZ", "CST-8", 1);
    }
    tzset();
    if (!level || !level[0]) level = getenv("APP_LOG_LEVEL");
    if (!level || !level[0]) level = getenv("TINY_P2P_LOG_LEVEL");
    g_log_level = parse_level(level);
    setvbuf(stderr, NULL, _IOLBF, 0);
}

void app_log_write(const char *level, const char *tag, const char *fmt, ...)
{
    char ts[32];
    time_t now = time(NULL);
    struct tm tmv;
    va_list ap;

    if (g_log_level == APP_LOG_NONE || level_value(level) < g_log_level) return;

    localtime_r(&now, &tmv);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmv);

    fprintf(stderr, "%s [%s] %s ", ts, level ? level : "INFO", tag ? tag : "APP");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
