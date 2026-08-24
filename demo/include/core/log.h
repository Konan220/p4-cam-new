#ifndef CAMERA_APP_LOG_H
#define CAMERA_APP_LOG_H

void app_log_init(void);
void app_log_write(const char *level, const char *tag, const char *fmt, ...);

#define LOG_INFO(tag, fmt, ...) app_log_write("INFO", tag, fmt, ##__VA_ARGS__)
#define LOG_WARN(tag, fmt, ...) app_log_write("WARN", tag, fmt, ##__VA_ARGS__)
#define LOG_ERROR(tag, fmt, ...) app_log_write("ERROR", tag, fmt, ##__VA_ARGS__)
#define LOG_DEBUG(tag, fmt, ...) app_log_write("DEBUG", tag, fmt, ##__VA_ARGS__)

#endif
