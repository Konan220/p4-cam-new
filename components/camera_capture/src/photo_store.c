/**
 * @file photo_store.c
 * @brief 抓拍结果分发（camera_capture 组件内部模块）
 *
 * 链路（JPEG 由 camera_capture 抓帧编码后回调进入）:
 *   photo_store_on_jpeg() 回调（喂帧任务）仅拷贝 + 派发 photo_save_task
 *     → photo_save_task: 生成照片名/ID + MQTT photo 事件上报（带 scene）
 *       + 分片回传 device/{no}/photo（网页重组显示, 主输出通道）
 *
 * 说明:
 *   - **不留存本地**（2026-02 按需求移除 SPIFFS 保存）: 无人订阅时照片丢失, 无补传
 *   - 分片回传走独立低优先任务, 不阻塞视频喂帧
 *   - 照片经 cos_upload 直传 COS（uploaded 事件随 scene 透传后端）
 */
#include "photo_store.h"
#include "camera_capture.h"
#include "cos_upload.h"

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "cJSON.h"
#include "mqttClient.h"
#include "bles.h"
#include "mbedtls/base64.h"

#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "PHOTO"

#define PHOTO_NAME_MAX   40

/* COS 云端直传（2026-09-11 需求）: 拍照后请求临时密钥 → HTTPS 上传（cos_upload 组件）;
 * 置 0 关闭。可与分片回传同时开启 */
#define PHOTO_UPLOAD_COS  1

/* 分片回传: 照片发到 device/{no}/photo（web/capture_test.html 抓拍测试页显示用）。
 * 置 0 关闭; 与 COS 上传互不影响。
 * ⚠️ 2026-10-26：**默认关闭**——一次拍照会发 ~51 片 QoS1（~280KB），把 MQTT 异步发布队列
 * 打满（`Async publish queue full`），导致 cos_upload 的 `{"type":"tempkey"}` 上行被丢弃/延后，
 * 照片上传超时 → 相册无照片。需要网页调试时再临时置 1。 */
#define PHOTO_STREAM_MQTT 0
#define PHOTO_CHUNK_RAW   4096  /* 每片原始字节（base64 后 ~5.5KB + JSON 壳 < 发布上限） */

/* ==================== MQTT 上报 ==================== */
static void photo_report_mqtt(const char *file, size_t size, const char *scene)
{
    const char *did = ble_get_device_id();
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return;
    }
    cJSON_AddStringToObject(root, "type", "photo");
    cJSON_AddStringToObject(root, "event", "captured");
    cJSON_AddStringToObject(root, "file", file);
    cJSON_AddNumberToObject(root, "size", (double)size);
    /* 场景标签：cat=猫咪照片（默认）/ bin=便仓照片（倾倒位抓拍） */
    cJSON_AddStringToObject(root, "scene", (scene && scene[0]) ? scene : "cat");
    char *js = cJSON_PrintUnformatted(root);
    if (js) {
        char topic[96];
        snprintf(topic, sizeof(topic), "device/%s/event", (did && did[0]) ? did : "unknown");
        mqtt_client_publish_async(topic, js, 0, false);
        ESP_LOGI(TAG, "已上报: %s", js);
        cJSON_free(js);
    }
    cJSON_Delete(root);
}

/* ==================== 调试回传: 照片分片发到 device/{no}/photo ====================
 * 协议（每片, qos1）:
 *   {"type":"photo_chunk","id":"photo_xxx.jpg","seq":0,"total":75,
 *    "size":300000,"name":"photo_xxx.jpg","data":"<base64 片>"}
 * 网页收到同 id 的全部片后按 seq 拼接成 JPEG 显示。
 */
#if PHOTO_STREAM_MQTT
static void photo_stream_mqtt(const uint8_t *jpeg, size_t size, const char *name)
{
    const char *did = ble_get_device_id();
    char topic[96];
    snprintf(topic, sizeof(topic), "device/%s/photo", (did && did[0]) ? did : "unknown");

    int total = (int)((size + PHOTO_CHUNK_RAW - 1) / PHOTO_CHUNK_RAW);
    size_t b64_max = 4 * ((PHOTO_CHUNK_RAW + 2) / 3) + 4;
    unsigned char *b64 = malloc(b64_max + 1);
    char *json = malloc(b64_max + 192);
    if (!b64 || !json) {
        ESP_LOGE(TAG, "回传缓冲不足");
        free(b64);
        free(json);
        return;
    }

    ESP_LOGI(TAG, "调试回传: %s (%u B, %d 片)", name, (unsigned)size, total);
    for (int seq = 0; seq < total; seq++) {
        size_t off = (size_t)seq * PHOTO_CHUNK_RAW;
        size_t n = size - off;
        if (n > PHOTO_CHUNK_RAW) {
            n = PHOTO_CHUNK_RAW;
        }
        size_t b64_len = 0;
        if (mbedtls_base64_encode(b64, b64_max, &b64_len, jpeg + off, n) != 0) {
            ESP_LOGE(TAG, "base64 编码失败 seq=%d", seq);
            break;
        }
        b64[b64_len] = '\0';
        snprintf(json, b64_max + 192,
                 "{\"type\":\"photo_chunk\",\"id\":\"%s\",\"seq\":%d,\"total\":%d,"
                 "\"size\":%u,\"name\":\"%s\",\"data\":\"%s\"}",
                 name, seq, total, (unsigned)size, name, (char *)b64);
        /* 发布队列（32 深度）满则等待重试, 避免丢片 */
        int retry = 0;
        while (!mqtt_client_publish_async(topic, json, 1, false)) {
            if (++retry > 200) {   /* 10s 上限 */
                ESP_LOGE(TAG, "回传中断（发布队列拥塞）seq=%d", seq);
                goto out;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        vTaskDelay(pdMS_TO_TICKS(5));   /* 节流: 给发布任务消化的时间 */
    }
out:
    free(b64);
    free(json);
}
#endif /* PHOTO_STREAM_MQTT */

/* ==================== 保存任务（独立低优先, 避免阻塞喂帧） ==================== */
typedef struct {
    uint8_t *data;
    size_t   size;
    char     scene[8];   /* cat / bin：抓拍时快照，避免异步任务读到已变的值 */
} photo_job_t;

static void photo_save_task(void *arg)
{
    photo_job_t *job = (photo_job_t *)arg;
    if (!job) {
        vTaskDelete(NULL);
        return;
    }

    /* 照片名/ID: 时间已同步用时间戳, 否则用运行秒数（仅作标识, 不落盘） */
    char name[PHOTO_NAME_MAX];
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    if (tm_now.tm_year + 1900 >= 2024) {
        /* 手工拼接固定长度时间戳（避免 -Wformat-truncation 误报） */
        char ts[16];
        unsigned v;
        v = (unsigned)(tm_now.tm_year + 1900);
        ts[0] = (char)('0' + (v / 1000) % 10); ts[1] = (char)('0' + (v / 100) % 10);
        ts[2] = (char)('0' + (v / 10) % 10);   ts[3] = (char)('0' + v % 10);
        v = (unsigned)(tm_now.tm_mon + 1);
        ts[4] = (char)('0' + (v / 10) % 10);   ts[5] = (char)('0' + v % 10);
        v = (unsigned)tm_now.tm_mday;
        ts[6] = (char)('0' + (v / 10) % 10);   ts[7] = (char)('0' + v % 10);
        ts[8] = '_';
        v = (unsigned)tm_now.tm_hour;
        ts[9] = (char)('0' + (v / 10) % 10);   ts[10] = (char)('0' + v % 10);
        v = (unsigned)tm_now.tm_min;
        ts[11] = (char)('0' + (v / 10) % 10);  ts[12] = (char)('0' + v % 10);
        v = (unsigned)tm_now.tm_sec;
        ts[13] = (char)('0' + (v / 10) % 10);  ts[14] = (char)('0' + v % 10);
        ts[15] = '\0';
        snprintf(name, sizeof(name), "photo_%s.jpg", ts);
    } else {
        snprintf(name, sizeof(name), "photo_up%lu.jpg", (unsigned long)(esp_timer_get_time() / 1000000));
    }

    ESP_LOGI(TAG, "抓拍完成: %s (%u B, scene=%s)", name, (unsigned)job->size,
             job->scene[0] ? job->scene : "cat");
    photo_report_mqtt(name, job->size, job->scene);
#if PHOTO_STREAM_MQTT
    /* 直传网页: 分片发到 device/{no}/photo（web/capture_test.html 抓拍测试页重组显示） */
    photo_stream_mqtt(job->data, job->size, name);
#endif
#if PHOTO_UPLOAD_COS
    /* 云端直传: 放在分片回传之后 —— MQTT 队列排空再启 TLS, 降低内部内存峰值
     * （TLS 握手吃内部 RAM, 与 MQTT 发布缓冲/SDIO 收包并存曾导致崩溃） */
    if (!cos_upload_submit(name, job->data, job->size, job->scene)) {
        ESP_LOGW(TAG, "COS 上传提交失败（忙/内存不足）");
    }
#endif

    heap_caps_free(job->data);
    free(job);
    vTaskDelete(NULL);
}

/* ==================== 抓拍回调（喂帧任务上下文: 仅拷贝+派发） ==================== */
static void photo_store_on_jpeg(const uint8_t *jpeg_in, size_t size)
{
    const uint8_t *jpeg = jpeg_in;

    if (!jpeg || size < 4) {
        ESP_LOGW(TAG, "空数据 (size=%u), 丢弃", (unsigned)size);
        return;
    }

    /* 头部校验失败: 诊断 + 尝试修正, 覆盖两种疑似根因:
     *   1) 16-bit 字序交换 (0xFFD8 在内存中表现为 D8 FF)
     *   2) 数据前有填充/头, JPEG SOI 出现在偏移处 */
    if (jpeg[0] != 0xFF || jpeg[1] != 0xD8) {
        ESP_LOGW(TAG, "非 JPEG 数据 (size=%u), head:", (unsigned)size);
        ESP_LOG_BUFFER_HEXDUMP(TAG, jpeg, size < 32 ? (uint32_t)size : 32, ESP_LOG_WARN);
        ESP_LOGW(TAG, "tail: %02X %02X %02X %02X",
                 jpeg[size - 4], jpeg[size - 3], jpeg[size - 2], jpeg[size - 1]);

        bool fixed = false;

        /* 尝试 1: 16-bit 字节交换 */
        if (jpeg[0] == 0xD8 && jpeg[1] == 0xFF) {
            uint8_t *w = (uint8_t *)jpeg;
            for (size_t i = 0; i + 1 < size; i += 2) {
                uint8_t t = w[i];
                w[i] = w[i + 1];
                w[i + 1] = t;
            }
            if (jpeg[0] == 0xFF && jpeg[1] == 0xD8) {
                ESP_LOGW(TAG, "16-bit 交换修正成功, 继续保存");
                fixed = true;
            }
        }

        /* 尝试 2: 前 128 字节内查找 JPEG SOI (FF D8 FF), 按偏移取用 */
        if (!fixed) {
            for (size_t off = 2; off + 3 <= 128 && off + 3 < size; off++) {
                if (jpeg[off] == 0xFF && jpeg[off + 1] == 0xD8 && jpeg[off + 2] == 0xFF) {
                    ESP_LOGW(TAG, "偏移 %u 处发现 JPEG SOI, 按该偏移取用", (unsigned)off);
                    jpeg += off;
                    size -= off;
                    fixed = true;
                    break;
                }
            }
        }

        if (!fixed) {
            return; /* 无法识别 (已 dump 头尾), 丢弃 */
        }
    }
    photo_job_t *job = heap_caps_malloc(sizeof(photo_job_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *copy = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!job || !copy) {
        ESP_LOGE(TAG, "内存不足, 丢弃照片 (%u B)", (unsigned)size);
        heap_caps_free(job);
        heap_caps_free(copy);
        return;
    }
    memcpy(copy, jpeg, size);
    job->data = copy;
    job->size = size;
    /* 场景标签必须在抓拍回调（同步）此时快照：保存任务是异步的，
     * 届时 camera_capture_current_scene() 可能已被下一个作业改写 */
    {
        const char *sc = camera_capture_current_scene();
        snprintf(job->scene, sizeof(job->scene), "%s", (sc && sc[0]) ? sc : "cat");
    }
    if (xTaskCreate(photo_save_task, "photo_save", 6144, job, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "创建保存任务失败");
        heap_caps_free(copy);
        free(job);
    }
}

/* ==================== 公开接口 ==================== */
void photo_store_init(void)
{
    camera_capture_set_callback(photo_store_on_jpeg);
}
