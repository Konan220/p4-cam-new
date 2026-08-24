#ifndef SYNC_TIME_H
#define SYNC_TIME_H

#include "esp_log.h"
#include "esp_sntp.h"
#include <sys/time.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

bool sync_time_init(const char *timezone);
bool sync_time_deinit(void);
char *sync_time_get_current(char *buffer, size_t buffer_size);
time_t sync_time_get_timestamp(void);
int64_t sync_time_get_millis(void);
bool sync_time_is_synced(void);
bool sync_time_wait_sync(uint32_t timeout_ms);
void sync_time_set_callback(void (*callback)(struct timeval *tv));
void get_current_hour_minute(int *hour, int *minute, int *second);
void enable_dhcp(void);
const char *sync_time_get_timezone(const char *default_tz);
void sync_time_set_timezone(const char *tz);

#ifdef __cplusplus
}
#endif
#endif
