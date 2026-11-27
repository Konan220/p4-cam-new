/**
 * @file cos_upload.c
 * @brief COS 照片直传实现（详见 cos_upload.h）
 *
 * 流程（异步任务）:
 *   ① 有有效临时密钥（剩余 >60s）直接用; 否则 MQTT 上行 {"type":"tempkey"}
 *      并等待服务端经 device/{no}/cmd 下发的密钥（最多 10s）
 *   ② q-sign-algorithm=sha1 签名（cos_sign.c, 对齐官方 PHP SDK）
 *   ③ HTTPS PUT 直传 COS（重试 1 次）
 *   ④ MQTT 上报结果事件（uploaded / upload_failed）
 */
#include "cos_upload.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "bles.h"
#include "mqttClient.h"

#include "cos_sign.h"

#define TAG "COS"

/* 临时密钥缓存（服务端 device/{no}/cmd {"type":"tempkey",...} 下发） */
typedef struct {
    bool    valid;
    char    secret_id[160];
    char    secret_key[128];
    char    token[1600];        /* sessionToken（实测 ~1.3KB; 超出则拒绝） */
    int64_t start_time;
    int64_t expired_time;
    char    bucket[128];
    char    region[64];
    char    host[200];          /* 从 endpoint 解析（签名用, 不带 scheme/路径） */
    char    endpoint[224];      /* https://{bucket}.cos.{region}.myqcloud.com */
    char    prefix[256];        /* camera/{device_no}/ */
} cos_sts_t;

typedef struct {
    char    *name;
    uint8_t *data;
    size_t   size;
    char     scene[8];   /* cat / bin：照片场景，uploaded/upload_failed 事件透传 */
} cos_job_t;

static cos_sts_t         s_sts;
static SemaphoreHandle_t s_sts_lock;    /* 保护 s_sts */
static SemaphoreHandle_t s_sts_ready;   /* 新密钥到达通知 */

/* 上传队列（2026-09-11 连拍需求: 一次拍照命令提交 3 张, 依次上传不互相丢失） */
#define COS_QUEUE_LEN 4
static cos_job_t        *s_queue[COS_QUEUE_LEN];
static int               s_qcount = 0;
static SemaphoreHandle_t s_q_lock;      /* 保护 s_queue / s_qcount / s_task_running */
static bool              s_task_running = false;

/* ==================== 工具 ==================== */

static const char *json_str(const cJSON *root, const char *k)
{
    const cJSON *it = cJSON_GetObjectItem(root, k);
    return (it && cJSON_IsString(it) && it->valuestring) ? it->valuestring : NULL;
}

static int64_t json_i64(const cJSON *root, const char *k, int64_t dflt)
{
    const cJSON *it = cJSON_GetObjectItem(root, k);
    return (it && cJSON_IsNumber(it)) ? (int64_t)it->valuedouble : dflt;
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* ==================== 临时密钥 ==================== */

bool cos_upload_on_tempkey(const cJSON *root)
{
    if (!root) {
        return false;
    }
    const char *id = json_str(root, "tmpSecretId");
    const char *sk = json_str(root, "tmpSecretKey");
    const char *tk = json_str(root, "sessionToken");
    if (!id || !sk || !tk || !id[0] || !sk[0] || !tk[0]) {
        ESP_LOGW(TAG, "tempkey 报文缺少密钥字段");
        return false;
    }
    if (strlen(tk) >= sizeof(s_sts.token) || strlen(id) >= sizeof(s_sts.secret_id) ||
        strlen(sk) >= sizeof(s_sts.secret_key)) {
        ESP_LOGW(TAG, "tempkey 字段超长 (token=%u)", (unsigned)strlen(tk));
        return false;
    }

    xSemaphoreTake(s_sts_lock, portMAX_DELAY);
    copy_str(s_sts.secret_id, sizeof(s_sts.secret_id), id);
    copy_str(s_sts.secret_key, sizeof(s_sts.secret_key), sk);
    copy_str(s_sts.token, sizeof(s_sts.token), tk);
    s_sts.start_time   = json_i64(root, "startTime", 0);
    s_sts.expired_time = json_i64(root, "expiredTime", 0);
    copy_str(s_sts.bucket, sizeof(s_sts.bucket), json_str(root, "bucket"));
    copy_str(s_sts.region, sizeof(s_sts.region), json_str(root, "region"));
    copy_str(s_sts.prefix, sizeof(s_sts.prefix), json_str(root, "prefix"));

    const char *ep = json_str(root, "endpoint");
    if (ep && ep[0]) {
        copy_str(s_sts.endpoint, sizeof(s_sts.endpoint), ep);
    } else {
        char buf[224];
        snprintf(buf, sizeof(buf), "https://%s.cos.%s.myqcloud.com",
                 s_sts.bucket, s_sts.region);
        copy_str(s_sts.endpoint, sizeof(s_sts.endpoint), buf);
    }
    /* host = endpoint 去掉 scheme 与路径 */
    {
        const char *h = s_sts.endpoint;
        if (strncmp(h, "https://", 8) == 0) {
            h += 8;
        } else if (strncmp(h, "http://", 7) == 0) {
            h += 7;
        }
        size_t n = strcspn(h, "/:");
        if (n >= sizeof(s_sts.host)) {
            n = sizeof(s_sts.host) - 1;
        }
        memcpy(s_sts.host, h, n);
        s_sts.host[n] = '\0';
    }
    s_sts.valid = true;
    int64_t left = s_sts.expired_time - (int64_t)time(NULL);
    xSemaphoreGive(s_sts_lock);

    xSemaphoreGive(s_sts_ready);
    ESP_LOGI(TAG, "临时密钥已保存 (bucket=%s prefix=%s 剩余=%llds)",
             s_sts.bucket, s_sts.prefix, (long long)left);
    return true;
}

/**
 * @brief 确保有一份有效密钥（快过期/没有则 MQTT 请求并等待下发）
 * @return true=可用
 */
static bool ensure_sts(void)
{
    time_t now = time(NULL);

    /* 已有且剩余 >60s（或无过期时间字段）→ 直接用 */
    xSemaphoreTake(s_sts_lock, portMAX_DELAY);
    bool ok = s_sts.valid &&
              (s_sts.expired_time == 0 || s_sts.expired_time > (int64_t)now + 60);
    xSemaphoreGive(s_sts_lock);
    if (ok) {
        return true;
    }

    /* 清掉可能滞留的旧通知, 再上行请求 */
    xSemaphoreTake(s_sts_ready, 0);

    const char *did = ble_get_device_id();
    if (!did || !did[0]) {
        ESP_LOGW(TAG, "无设备号, 无法请求临时密钥");
        return false;
    }
    char topic[96];
    snprintf(topic, sizeof(topic), "device/%s/event", did);
    ESP_LOGI(TAG, "请求 COS 临时密钥 ...");
    int retry = 0;
    while (!mqtt_client_publish_async(topic, "{\"type\":\"tempkey\"}", 1, false)) {
        if (++retry > 60) {     /* 6s 上限 */
            ESP_LOGE(TAG, "tempkey 请求发布失败（发布队列拥塞）");
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    /* 等待服务端下发（最多 60s）
     * 2026-10-26：原为 10s；实测后端 tempkey 回包曾延迟 ~41s（11:55:17 请求 → 11:55:58 下发），
     * 设备先超时 → upload_failed → 相册无照片。放宽到 60s 覆盖后端/EMQX 拥塞。 */
    for (int i = 0; i < 120; i++) {
        if (xSemaphoreTake(s_sts_ready, pdMS_TO_TICKS(500)) == pdTRUE) {
            xSemaphoreTake(s_sts_lock, portMAX_DELAY);
            ok = s_sts.valid &&
                 (s_sts.expired_time == 0 || s_sts.expired_time > (int64_t)time(NULL) + 30);
            xSemaphoreGive(s_sts_lock);
            if (ok) {
                return true;
            }
        }
    }
    ESP_LOGW(TAG, "等待临时密钥超时");
    return false;
}

/* ==================== 上传 ==================== */

static int cos_put(const cos_sts_t *st, const char *name, const uint8_t *data, size_t size)
{
    /* 签名时间窗: 用密钥自身有效期（startTime;expiredTime）——请求时刻必在窗口内,
     * 且不依赖设备时钟是否已 SNTP 同步 */
    char sign_time[48];
    if (st->start_time > 0 && st->expired_time > st->start_time) {
        snprintf(sign_time, sizeof(sign_time), "%lld;%lld",
                 (long long)st->start_time, (long long)st->expired_time);
    } else {
        time_t now = time(NULL);
        snprintf(sign_time, sizeof(sign_time), "%lld;%lld",
                 (long long)(now - 60), (long long)(now + 600));
    }

    char path[640];
    snprintf(path, sizeof(path), "/%s%s", st->prefix, name);

    char auth[640];
    if (!cos_sign_build_authorization(st->secret_id, st->secret_key, st->token,
                                      "put", path, "image/jpeg", st->host,
                                      sign_time, auth, sizeof(auth))) {
        ESP_LOGE(TAG, "签名构建失败");
        return -1;
    }

    char url[768];
    snprintf(url, sizeof(url), "%s/%s%s", st->endpoint, st->prefix, name);

    esp_http_client_config_t cfg = {
        .url               = url,
        .method            = HTTP_METHOD_PUT,
        .timeout_ms        = 30000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size       = 2048,   /* RX: 响应头解析 + 响应体读取缓存 */
        .buffer_size_tx    = 4096,   /* TX: 必须容纳单个最长请求头;
                                        x-cos-security-token ~1.2KB, 默认 512 → 超长头
                                        被 http_header_generate_string 整体丢弃(无 Host)
                                        → nginx 400 (2026-09-11 定位) */
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) {
        ESP_LOGE(TAG, "HTTP 客户端初始化失败");
        return -1;
    }

    esp_http_client_set_header(cli, "Content-Type", "image/jpeg");
    esp_http_client_set_header(cli, "Authorization", auth);
    if (st->token[0]) {
        esp_http_client_set_header(cli, "x-cos-security-token", st->token);
    }

    int status = -1;
    if (esp_http_client_open(cli, (int)size) == ESP_OK) {
        size_t off = 0;
        while (off < size) {
            int w = esp_http_client_write(cli, (const char *)data + off, (int)(size - off));
            if (w <= 0) {
                ESP_LOGE(TAG, "上传写入失败 off=%u", (unsigned)off);
                break;
            }
            off += (size_t)w;
        }
        if (off == size) {
            int cl = esp_http_client_fetch_headers(cli);
            if (cl >= 0) {
                status = esp_http_client_get_status_code(cli);
                if (status != 200) {
                    /* 失败时读取响应体（COS 返回 XML 错误码/原因, 便于定位） */
                    char rb[768];
                    int rn = esp_http_client_read_response(cli, rb, sizeof(rb) - 1);
                    if (rn > 0) {
                        rb[rn] = '\0';
                        ESP_LOGE(TAG, "COS 响应体: %s", rb);
                    }
                }
            } else {
                ESP_LOGE(TAG, "读取响应失败");
            }
        }
    } else {
        ESP_LOGE(TAG, "HTTP open 失败（TLS/连接）");
    }
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    return status;
}

/** 上报结果事件（device/{no}/event；经 EMQX 规则入后端设备日志） */
static void report_event(const char *event, const char *key, const char *url,
                         size_t size, int status, const char *scene)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return;
    }
    cJSON_AddStringToObject(root, "type", "photo");
    cJSON_AddStringToObject(root, "event", event);
    /* 场景标签：cat=猫咪照片（默认）/ bin=便仓照片 */
    cJSON_AddStringToObject(root, "scene", (scene && scene[0]) ? scene : "cat");
    if (key && key[0]) {
        cJSON_AddStringToObject(root, "key", key);
    }
    if (url && url[0]) {
        cJSON_AddStringToObject(root, "url", url);
    }
    if (size > 0) {
        cJSON_AddNumberToObject(root, "size", (double)size);
    }
    if (status != 0) {
        cJSON_AddNumberToObject(root, "status", status);
    }
    char *js = cJSON_PrintUnformatted(root);
    if (js) {
        const char *did = ble_get_device_id();
        char topic[96];
        snprintf(topic, sizeof(topic), "device/%s/event", (did && did[0]) ? did : "unknown");
        mqtt_client_publish_async(topic, js, 1, false);
        ESP_LOGI(TAG, "上报: %s", js);
        cJSON_free(js);
    }
    cJSON_Delete(root);
}

/** 单张上传（含结果上报） */
static void cos_process(const cos_job_t *job)
{
    char key[448] = {0};
    char url[768] = {0};
    int  status = -1;

    if (ensure_sts()) {
        cos_sts_t *st = heap_caps_malloc(sizeof(cos_sts_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (st) {
            xSemaphoreTake(s_sts_lock, portMAX_DELAY);
            *st = s_sts;
            xSemaphoreGive(s_sts_lock);

            snprintf(key, sizeof(key), "%s%s", st->prefix, job->name);
            snprintf(url, sizeof(url), "%s/%s", st->endpoint, key);

            for (int attempt = 1; attempt <= 2; attempt++) {
                status = cos_put(st, job->name, job->data, job->size);
                ESP_LOGI(TAG, "上传尝试 %d/2: HTTP %d (%u B)", attempt, status,
                         (unsigned)job->size);
                if (status == 200) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(1500));
            }
            heap_caps_free(st);
        } else {
            ESP_LOGE(TAG, "内存不足（密钥快照）");
        }
    }

    if (status == 200) {
        report_event("uploaded", key, url, job->size, 0, job->scene);
    } else {
        report_event("upload_failed", key[0] ? key : NULL, NULL, job->size, status,
                     job->scene);
    }
}

/** 上传任务（PSRAM 栈）: 循环消费提交队列, 队列空则退出（下次 submit 再启动） */
static void cos_task(void *arg)
{
    (void)arg;
    for (;;) {
        cos_job_t *job = NULL;
        xSemaphoreTake(s_q_lock, portMAX_DELAY);
        if (s_qcount > 0) {
            job = s_queue[0];
            for (int i = 1; i < s_qcount; i++) {
                s_queue[i - 1] = s_queue[i];
            }
            s_qcount--;
        } else {
            s_task_running = false;
        }
        xSemaphoreGive(s_q_lock);
        if (!job) {
            break;
        }
        cos_process(job);
        heap_caps_free(job->data);
        free(job->name);
        free(job);
    }
    vTaskDeleteWithCaps(NULL);
}

bool cos_upload_submit(const char *name, const uint8_t *jpeg, size_t size,
                       const char *scene)
{
    if (!name || !name[0] || !jpeg || size == 0 || size > (8u * 1024 * 1024)) {
        ESP_LOGW(TAG, "提交被拒 (size=%u)", (unsigned)size);
        return false;
    }

    cos_job_t *job = calloc(1, sizeof(cos_job_t));
    uint8_t *copy = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *nm = strdup(name);
    if (!job || !copy || !nm) {
        ESP_LOGE(TAG, "内存不足, 放弃 COS 上传");
        free(job);
        free(nm);
        heap_caps_free(copy);
        return false;
    }
    memcpy(copy, jpeg, size);
    job->name = nm;
    job->data = copy;
    job->size = size;
    snprintf(job->scene, sizeof(job->scene), "%s",
             (scene && scene[0]) ? scene : "cat");

    bool need_start = false;
    xSemaphoreTake(s_q_lock, portMAX_DELAY);
    if (s_qcount >= COS_QUEUE_LEN) {
        xSemaphoreGive(s_q_lock);
        ESP_LOGW(TAG, "上传队列满(%d), 丢弃: %s", COS_QUEUE_LEN, name);
        heap_caps_free(copy);
        free(nm);
        free(job);
        return false;
    }
    s_queue[s_qcount++] = job;
    if (!s_task_running) {
        s_task_running = true;
        need_start = true;
    }
    xSemaphoreGive(s_q_lock);

    if (need_start &&
        xTaskCreateWithCaps(cos_task, "cos_upload", 16 * 1024, NULL, 4, NULL,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        xSemaphoreTake(s_q_lock, portMAX_DELAY);
        s_task_running = false;
        if (s_qcount > 0 && s_queue[s_qcount - 1] == job) {
            s_qcount--;   /* 回滚刚入队的 job */
        }
        xSemaphoreGive(s_q_lock);
        ESP_LOGE(TAG, "上传任务创建失败");
        heap_caps_free(copy);
        free(nm);
        free(job);
        return false;
    }
    ESP_LOGI(TAG, "已入队(%d): %s (%u B)", s_qcount, name, (unsigned)size);
    return true;
}

void cos_upload_init(void)
{
    s_sts_lock = xSemaphoreCreateMutex();
    s_sts_ready = xSemaphoreCreateBinary();
    s_q_lock = xSemaphoreCreateMutex();
    memset(&s_sts, 0, sizeof(s_sts));
    ESP_LOGI(TAG, "COS 上传组件就绪（队列深度 %d）", COS_QUEUE_LEN);
}
