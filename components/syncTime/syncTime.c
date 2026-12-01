#include "syncTime.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include "nvskv.h"
#include <string.h>
#include <sys/time.h>

static const char *TAG = "SYNC_TIME";

// 全局变量
static bool s_time_synced = false;
static bool s_sntp_running = false;
static void (*s_time_sync_callback)(struct timeval *tv) = NULL;

// SNTP 时间同步回调
static void time_sync_notification_cb(struct timeval *tv) {
    ESP_LOGI(TAG, "时间同步完成");
    s_time_synced = true;

    if (s_time_sync_callback) {
        s_time_sync_callback(tv);
    }
}

// ========== 时区字符串标准化为 POSIX 格式 ==========
// POSIX 格式 (如 CST-8, JST-9) 直接透传；UTC开头或纯数字 → 转为 POSIX
static void normalize_timezone(const char *tz, char *out, size_t out_size) {
    // 以 "UTC" 开头的是人读格式 (UTC+8, UTC-04:00)，必须转换
    bool is_utc = ((tz[0] == 'U' || tz[0] == 'u') &&
                   (tz[1] == 'T' || tz[1] == 't') &&
                   (tz[2] == 'C' || tz[2] == 'c'));

    if (!is_utc) {
        // 检测是否已是 POSIX 格式: 非UTC缩写 + '-' + 数字 (如 CST-8, JST-9)
        const char *p = tz;
        bool has_abbr = false;
        while (*p && ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')))
            { has_abbr = true; p++; }
        if (has_abbr && *p == '-' && *(p+1) >= '0' && *(p+1) <= '9') {
            snprintf(out, out_size, "%s", tz);
            out[out_size - 1] = '\0';
            return;
        }
    }

    // 解析 UTC±N 人读格式 (如 UTC+8→UTC+8, UTC-5→UTC-5)
    float utc_off = 0;
    bool parsed = false;

    if ((tz[0] == 'U' || tz[0] == 'u') &&
        (tz[1] == 'T' || tz[1] == 't') &&
        (tz[2] == 'C' || tz[2] == 'c')) {
        utc_off = atof(tz + 3);          // "UTC+8"→8.0
        parsed = true;
    } else {
        // 纯数字按 CST 偏移解析
        bool all_digit = true;
        for (const char *q = tz; *q; q++) {
            if (*q != '+' && *q != '-' && *q != '.' && !(*q >= '0' && *q <= '9'))
                { all_digit = false; break; }
        }
        if (all_digit) {
            utc_off = atof(tz) + 8.0f;    // CST 偏移 → UTC 偏移
            parsed = true;
        }
    }

    if (parsed) {
        // 转为 POSIX: 缩写 CST, offset = -utc_off
        if (utc_off == 0.0f) {
            snprintf(out, out_size, "CST0");
        } else {
            float posix = -utc_off;
            int h = (int)posix;
            int m = (int)((posix - h) * 60);
            if (m == 0) snprintf(out, out_size, "CST%d", h);
            else        snprintf(out, out_size, "CST%d:%02d", h, abs(m));
        }
    } else {
        snprintf(out, out_size, "%s", tz);
        out[out_size - 1] = '\0';
    }
}

// 初始化时间同步
bool sync_time_init(const char *timezone) {
    // 标准化时区字符串
    char norm_tz[32];
    if (timezone && strlen(timezone) > 0) {
        normalize_timezone(timezone, norm_tz, sizeof(norm_tz));
        setenv("TZ", norm_tz, 1);
        tzset();
        ESP_LOGI(TAG, "时区设置为: %s", norm_tz);
    } 
    enable_dhcp(); // 启用DHCP服务器模式

    // 配置 SNTP
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL); // 设置为轮询模式

    // 全球 NTP 服务器（pool.ntp.org 自动就近路由，Google/Cloudflare 全球加速）
    esp_sntp_setservername(0, "pool.ntp.org");        // 全球 NTP 池，自动就近
    esp_sntp_setservername(1, "time.google.com");     // Google 全球 NTP
    esp_sntp_setservername(2, "time.cloudflare.com"); // Cloudflare 全球 NTP
    esp_sntp_setservername(3, "cn.pool.ntp.org");     // 中国区域 NTP 池
    esp_sntp_setservername(4, "ntp.aliyun.com");      // 阿里云（亚洲优质）
    // 每 30 分钟重新同步一次，保持时间精度
    esp_sntp_set_sync_interval(30 * 60 * 1000);
    // 设置时间同步回调
    esp_sntp_set_time_sync_notification_cb(time_sync_notification_cb); // 使用新的函数

    // 启动 SNTP 服务
    esp_sntp_init();
    s_sntp_running = true;
    ESP_LOGI(TAG, "时间同步服务已启动");
    return true;
}

bool sync_time_deinit() {
    if (!s_sntp_running) { ESP_LOGW(TAG, "SNTP 未启动"); return false; }
    esp_sntp_stop();
    s_sntp_running = false;
    ESP_LOGI(TAG, "时间同步服务已停止");
    return true;
}

// 获取当前时间（格式化字符串）
char *sync_time_get_current(char *buffer, size_t buffer_size) {
    if (!buffer || buffer_size < 20) {
        return NULL;
    }

    struct timeval tv;
    gettimeofday(&tv, NULL);

    struct tm timeinfo;
    localtime_r(&tv.tv_sec, &timeinfo);

    strftime(buffer, buffer_size, "%Y-%m-%d %H:%M:%S", &timeinfo);

    // 添加毫秒
    char ms_buf[10]; // 增加缓冲区大小
    snprintf(ms_buf, sizeof(ms_buf), ".%03d", (int)(tv.tv_usec / 1000));
    strncat(buffer, ms_buf, buffer_size - strlen(buffer) - 1);

    return buffer;
}

// 获取当前时间戳（秒）
time_t sync_time_get_timestamp() {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec;
}

// 获取当前时间戳（毫秒）
int64_t sync_time_get_millis() {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

// 检查时间是否已同步
bool sync_time_is_synced() {
    return s_time_synced;
}

// 等待时间同步完成
bool sync_time_wait_sync(uint32_t timeout_ms) {
    if (s_time_synced) {
        return true;
    }

    uint32_t start = esp_log_timestamp();

    while (!s_time_synced) {
        vTaskDelay(pdMS_TO_TICKS(100));

        if (esp_log_timestamp() - start > timeout_ms) {
            ESP_LOGW(TAG, "等待时间同步超时");
            return false;
        }
    }

    return true;
}

// 设置时间同步回调
void sync_time_set_callback(void (*callback)(struct timeval *tv)) {
    s_time_sync_callback = callback;
}

// 获取当前时间的小时，分钟，秒
void get_current_hour_minute(int *hour, int *minute, int *second) {
    struct timeval tv;       // 获取当前时间
    gettimeofday(&tv, NULL); // 获取当前时间

    struct tm timeinfo;                 // 转换为本地时间
    localtime_r(&tv.tv_sec, &timeinfo); // 转换为本地时间

    if (hour) {
        *hour = timeinfo.tm_hour;
    }
    if (minute) {
        *minute = timeinfo.tm_min;
    }
    if (second) {
        *second = timeinfo.tm_sec;
    }
}

// 启用DHCP服务器模式
void enable_dhcp(void) {
    esp_sntp_servermode_dhcp(1);
    ESP_LOGI(TAG, "已启用DHCP服务器同时间模式");
}

// 从 NVS 读取时区配置
const char *sync_time_get_timezone(const char *default_tz) {
    static char tz_buf[64];
    const char *saved = nvsGet("timezone");
    if (saved != NULL && strlen(saved) > 0) {
        snprintf(tz_buf, sizeof(tz_buf), "%s", saved);
        tz_buf[sizeof(tz_buf) - 1] = '\0';
        ESP_LOGI(TAG, "从 NVS 读取时区: %s", tz_buf);
        return tz_buf;
    }
    // 未配置时区，使用默认值
    const char *def = (default_tz && strlen(default_tz) > 0) ? default_tz : "CST-8";
    snprintf(tz_buf, sizeof(tz_buf), "%s", def);
    tz_buf[sizeof(tz_buf) - 1] = '\0';
    ESP_LOGI(TAG, "未配置时区，使用默认: %s", tz_buf);
    return tz_buf;
}

// 保存时区到 NVS（支持两种格式）：
//   简单偏移: "0"=中国 "1"=日本 "-13"=美东 "-8"=英国
//   POSIX TZ: "CST-8" "EST5EDT,M3.2.0,M11.1.0" 直接使用
void sync_time_set_timezone(const char *tz) {
    if (!tz || strlen(tz) == 0) return;

    char posix_tz[32];
    normalize_timezone(tz, posix_tz, sizeof(posix_tz));
    ESP_LOGI(TAG, "%s → %s", tz, posix_tz);

    nvsSet("timezone", posix_tz);
    setenv("TZ", posix_tz, 1);
    tzset();
    ESP_LOGI(TAG, "时区已更新为: %s", posix_tz);

    // 时区变更后重启SNTP以获取正确时间
    if (s_sntp_running) {
        sync_time_deinit();
        sync_time_init(posix_tz);
    }
}