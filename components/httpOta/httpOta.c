#include "httpOta.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "string.h"
#include <stdlib.h>

#define TAG "SIMPLE_OTA"
#define OTA_TIMEOUT_SEC 1800  // 30分钟超时

// ============================ 内部状态 ============================

typedef enum {
    OTA_STATE_IDLE,        // 空闲状态
    OTA_STATE_CHECKING,    // 检查更新
    OTA_STATE_DOWNLOADING, // 下载中
    OTA_STATE_UPDATING,    // 更新中
    OTA_STATE_SUCCESS,     // 成功
    OTA_STATE_ERROR        // 错误
} ota_internal_state_t;

// OTA 上下文结构
static struct {
    ota_callback_t user_callback; // 用户回调函数
    ota_internal_state_t state;   // 当前状态
    int progress;                 // 进度百分比
    char status_msg[64];          // 状态消息
    char error_msg[128];          // 错误消息
    char ota_url[256];            // OTA 服务器 URL
    bool use_https;               // 是否使用 HTTPS
    const char *cert_pem;         // 证书数据
    bool skip_cert_verify;        // 是否跳过证书验证
    TaskHandle_t task_handle;     // OTA 任务句柄
    bool is_running;              // 是否正在运行
    int retry_count;              // 重试次数
    int64_t start_timestamp;      // OTA开始时间戳(us)
} ota_ctx = {.user_callback = NULL,
             .state = OTA_STATE_IDLE,
             .progress = 0,
             .status_msg = "就绪",
             .error_msg = {0},
             /* .ota_url 由 start_ota_update_with_url() 写入; 旧 OTA_SERVER_URL 默认值已清理 */
             .use_https = false, // 默认使用 HTTP
             .cert_pem = OTA_CERTIFICATE_PEM,
             .skip_cert_verify = SKIP_CERT_VERIFY,
             .task_handle = NULL,
             .is_running = false,
             .retry_count = 0,
             .start_timestamp = 0};

// ============================ 内部函数 ============================

/* 协作取消标志 (2026-10-16, 文档 §13.4): stop_ota_update() 只置标志,
 * ota_task/下载循环看到后自行 abort 退出 —— 硬 vTaskDelete 会留下
 * esp_ota_handle/http client 未释放, 且可能与写 flash 并发。 */
static volatile bool s_ota_cancel = false;

// 更新状态并调用回调
static void update_state(ota_internal_state_t new_state, const char *msg, int progress, const char *error) {
    ota_ctx.state = new_state;

    if (msg) {
        snprintf(ota_ctx.status_msg, sizeof(ota_ctx.status_msg), "%s", msg);
    }

    if (progress >= 0) {
        ota_ctx.progress = progress;
    }

    if (error) {
        snprintf(ota_ctx.error_msg, sizeof(ota_ctx.error_msg), "%s", error);
    } else {
        ota_ctx.error_msg[0] = '\0';
    }

    // 调用用户回调
    if (ota_ctx.user_callback) {
        ota_ctx.user_callback(ota_ctx.status_msg, ota_ctx.progress, ota_ctx.error_msg[0] ? ota_ctx.error_msg : NULL);
    }

    ESP_LOGI(TAG, "状态: %s, 进度: %d%%, 错误: %s", ota_ctx.status_msg, ota_ctx.progress,
             ota_ctx.error_msg[0] ? ota_ctx.error_msg : "无");
}

// 检查 URL 协议类型
static bool is_https_url(const char *url) {
    return (url && strncmp(url, "https://", 8) == 0);
}

// HTTP 下载进度累计（事件回调间共享）。
// ⚠️ 修正（对齐 S3）：原为函数内 static——镜像校验失败（invalid magic byte）时
// HTTP 流被中断、ON_FINISH 不触发，下载字节数跨轮次累计 → 重试时出现
// “下载中 (2300%)” 之类失真进度。改为文件级变量，每个 OTA 任务启动时重置。
static int s_http_total_len = 0;
static int s_http_downloaded_len = 0;

// HTTP 事件处理程序 - 跟踪下载进度
static esp_err_t http_event_handler(esp_http_client_event_t *evt) {
    switch (evt->event_id) {
        case HTTP_EVENT_ON_HEADER:
            // 获取固件总大小
            if (strcasecmp(evt->header_key, "Content-Length") == 0) {
                s_http_total_len = atoi(evt->header_value);
                ESP_LOGI(TAG, "固件大小: %d 字节", s_http_total_len);
            }
            break;

        case HTTP_EVENT_ON_DATA:
            // 更新下载进度
            s_http_downloaded_len += evt->data_len;
            if (s_http_total_len > 0) {
                int progress = (s_http_downloaded_len * 100) / s_http_total_len;
                if (progress > ota_ctx.progress) {
                    char progress_msg[32];
                    snprintf(progress_msg, sizeof(progress_msg), "下载中 (%d%%)", progress);
                    update_state(OTA_STATE_DOWNLOADING, progress_msg, progress, NULL);
                }
            }
            break;

        case HTTP_EVENT_ON_FINISH:
            s_http_downloaded_len = 0;
            s_http_total_len = 0;
            break;

        default:
            break;
    }
    return ESP_OK;
}

// OTA 事件处理程序
static void ota_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
    if (event_base != ESP_HTTPS_OTA_EVENT) {
        return;
    }

    switch (event_id) {
        case ESP_HTTPS_OTA_START:
            update_state(OTA_STATE_CHECKING, "开始 OTA 更新", 0, NULL);
            break;

        case ESP_HTTPS_OTA_CONNECTED:
            update_state(OTA_STATE_CHECKING, "已连接到服务器", 10, NULL);
            break;

        case ESP_HTTPS_OTA_GET_IMG_DESC:
            update_state(OTA_STATE_CHECKING, "读取固件信息", 20, NULL);
            break;

        case ESP_HTTPS_OTA_VERIFY_CHIP_ID:
            update_state(OTA_STATE_CHECKING, "验证芯片兼容性", 30, NULL);
            break;

        case ESP_HTTPS_OTA_WRITE_FLASH:
            update_state(OTA_STATE_UPDATING, "写入闪存", 80, NULL);
            break;

        case ESP_HTTPS_OTA_UPDATE_BOOT_PARTITION:
            update_state(OTA_STATE_UPDATING, "更新启动配置", 90, NULL);
            break;

        case ESP_HTTPS_OTA_FINISH:
            update_state(OTA_STATE_SUCCESS, "OTA 更新完成", 100, NULL);
            break;

        case ESP_HTTPS_OTA_ABORT:
            update_state(OTA_STATE_ERROR, "OTA 更新中止", 0, "更新过程被中止");
            break;
    }
}

// 使用 esp_https_ota 进行 HTTPS 升级
//
// 2026-11-26 修复「OTA 下载到 4% 就 assert failed: sdio_rx_get_buffer 重启」：
//   根因：P4 的 WiFi 由 C5 经 SDIO 提供，收包缓冲必须从 **内部 DMA RAM** 分配
//         （esp_hosted → heap_caps_aligned_alloc(MALLOC_CAP_INTERNAL|DMA)）。
//         原实现一次性调用 esp_https_ota()，其内部是「读一块 → 写 flash」紧循环：
//         写 flash 期间双核 cache 关闭、SDIO 收包线程无法消费 → 恢复瞬间积压大量
//         上行包，同时 HTTP 收包缓冲（默认 4KB）也占内部 RAM → 分配失败 → assert。
//   修复：① 改用增量 API（begin/perform/finish），每块写完 vTaskDelay(1) 让出 CPU，
//            使 SDIO 队列在两次 flash 写之间被排空，内部 DMA 峰值显著下降；
//         ② HTTP 收包缓冲 4096 → 2048，直接省一半内部 RAM；
//         ③ 下载前打印内部 DMA 余量，便于现场判断余量是否吃紧。
static void log_internal_dma(const char *when)
{
    ESP_LOGI(TAG, "%s 内部DMA: free=%u largest=%u", when,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
}

static esp_err_t perform_https_ota(const char *url) {
    ESP_LOGI(TAG, "使用 HTTPS OTA 升级");

    esp_http_client_config_t http_config = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .skip_cert_common_name_check = ota_ctx.skip_cert_verify,
        .event_handler = http_event_handler,
        /* 收包缓冲 4096→2048：与 C5 SDIO 收包共用内部 RAM，缩小以留出 DMA 余量 */
        .buffer_size = 2048,
        .timeout_ms = 30000,
        .keep_alive_enable = true,
    };

    esp_https_ota_config_t ota_config = {
        .http_config = &http_config,
    };

    log_internal_dma("OTA 开始前");

    esp_https_ota_handle_t handle = NULL;
    esp_err_t err = esp_https_ota_begin(&ota_config, &handle);
    if (err != ESP_OK || handle == NULL) {
        ESP_LOGE(TAG, "OTA 初始化失败: %s", esp_err_to_name(err));
        return (err == ESP_OK) ? ESP_FAIL : err;
    }

    /* 增量下载：每块之间主动让出 1 tick，给 C5 SDIO 收包线程排空时间 */
    while (true) {
        if (s_ota_cancel) {
            ESP_LOGW(TAG, "OTA 下载已取消");
            err = ESP_ERR_INVALID_STATE;
            break;
        }
        if ((esp_timer_get_time() - ota_ctx.start_timestamp) / 1000000 > OTA_TIMEOUT_SEC) {
            ESP_LOGE(TAG, "OTA 下载超时 (%d 秒)", OTA_TIMEOUT_SEC);
            update_state(OTA_STATE_ERROR, "下载超时", ota_ctx.progress, "OTA download timeout");
            err = ESP_ERR_TIMEOUT;
            break;
        }

        err = esp_https_ota_perform(handle);
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
            break;
        }
        /* 每 10% 打印内部 DMA 余量，便于确认峰值（OTA 期间 C5 SDIO 收包靠它） */
        {
            static int s_last_dma_pct = -1;
            int pct = ota_ctx.progress / 10;
            if (pct != s_last_dma_pct) {
                s_last_dma_pct = pct;
                log_internal_dma("下载中");
            }
        }
        vTaskDelay(1);
    }

    if (err == ESP_OK && esp_https_ota_is_complete_data_received(handle)) {
        err = esp_https_ota_finish(handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "OTA 收尾失败（写启动分区）: %s", esp_err_to_name(err));
        }
        return err;
    }

    if (err == ESP_OK) {
        ESP_LOGE(TAG, "OTA 数据不完整（未收满镜像）");
        err = ESP_FAIL;
    } else if (err != ESP_ERR_INVALID_STATE && err != ESP_ERR_TIMEOUT) {
        ESP_LOGE(TAG, "OTA 下载失败: %s", esp_err_to_name(err));
    }
    esp_https_ota_abort(handle);
    return err;
}

// 使用传统的 esp_ota_ops 进行 HTTP 升级（优化版）
static esp_err_t perform_http_ota(const char *url) {
    ESP_LOGI(TAG, "使用 HTTP OTA 升级（高速模式）");

    esp_http_client_config_t http_config = {
        .url = url,
        .event_handler = http_event_handler,
        .timeout_ms = 30000,           // 30秒超时，避免弱网断连
        .keep_alive_enable = true,     // 启用 HTTP Keep-Alive
        .buffer_size = 4096,           // HTTP内部缓冲区4KB（需sdkconfig启用DYNAMIC_BUFFER）
    };

    esp_http_client_handle_t client = esp_http_client_init(&http_config);
    if (client == NULL) {
        ESP_LOGE(TAG, "初始化 HTTP 客户端失败");
        return ESP_FAIL;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "打开 HTTP 连接失败: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return err;
    }

    int content_length = esp_http_client_fetch_headers(client);
    if (content_length <= 0) {
        ESP_LOGE(TAG, "无效的内容长度: %d", content_length);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    // 获取下一个 OTA 分区
    const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        ESP_LOGE(TAG, "找不到 OTA 分区");
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "写入分区: %s, 大小: %d 字节", update_partition->label, content_length);

    // 开始 OTA 写入
    esp_ota_handle_t update_handle;
    err = esp_ota_begin(update_partition, content_length, &update_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA 开始失败: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return err;
    }

    // 堆分配大缓冲区，避免栈溢出并减少 flash 写入次数
    #define OTA_READ_BUF_SIZE  8192   // 8KB 缓冲区，减少 esp_ota_write 调用次数
    #define OTA_FLUSH_THRESHOLD 4096  // 累计到 4KB 才写入 Flash
    /* 2026-11-26：优先 PSRAM（malloc 8KB 会被 SPIRAM_MALLOC_ALWAYSINTERNAL=16KB
     * 强制放到内部 RAM，与 C5 SDIO 收包争抢）；PSRAM 不足时再退回 malloc。 */
    char *ota_buf = heap_caps_malloc(OTA_READ_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ota_buf == NULL) {
        ota_buf = malloc(OTA_READ_BUF_SIZE);
    }
    if (ota_buf == NULL) {
        ESP_LOGE(TAG, "分配 OTA 缓冲区失败");
        esp_ota_end(update_handle);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_ERR_NO_MEM;
    }

    int total_read = 0;      // 已下载总字节数
    int buf_pos = 0;         // 缓冲区中待写入数据的起始偏移
    int progress = 0;        // 上次上报的进度百分比

    while (1) {
        /* 协作取消检查 (文档 §13.4): 每轮读取前检查取消标志 */
        if (s_ota_cancel) {
            ESP_LOGW(TAG, "OTA 下载已取消");
            err = ESP_ERR_INVALID_STATE;
            break;
        }
        // 超时检查（30分钟）
        if ((esp_timer_get_time() - ota_ctx.start_timestamp) / 1000000 > OTA_TIMEOUT_SEC) {
            ESP_LOGE(TAG, "OTA 下载超时 (%d 秒)", OTA_TIMEOUT_SEC);
            update_state(OTA_STATE_ERROR, "下载超时", ota_ctx.progress, "OTA download timeout");
            err = ESP_ERR_TIMEOUT;
            break;
        }

        // 从 HTTP 流中读取数据到缓冲区
        int data_read = esp_http_client_read(client, ota_buf + buf_pos, OTA_READ_BUF_SIZE - buf_pos);
        if (data_read < 0) {
            ESP_LOGE(TAG, "网络读取错误");
            err = ESP_FAIL;
            break;
        } else if (data_read == 0) {
            ESP_LOGI(TAG, "HTTP 数据流结束");
            break;
        }

        buf_pos += data_read;

        // 缓冲区达到刷新阈值时，批量写入 Flash（减少 flash 擦写次数）
        if (buf_pos >= OTA_FLUSH_THRESHOLD) {
            err = esp_ota_write(update_handle, (const void *)ota_buf, buf_pos);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "OTA 写入 Flash 失败");
                break;
            }
            total_read += buf_pos;
            buf_pos = 0;

            // 每 5% 上报一次进度（减少回调/日志开销）
            int new_progress = (total_read * 100) / content_length;
            if (new_progress >= progress + 5) {
                progress = new_progress;
                char progress_msg[32];
                snprintf(progress_msg, sizeof(progress_msg), "下载中 (%d%%)", progress);
                update_state(OTA_STATE_DOWNLOADING, progress_msg, progress, NULL);
            }
        }
    }

    // 写入缓冲区剩余数据
    if (err == ESP_OK && buf_pos > 0) {
        err = esp_ota_write(update_handle, (const void *)ota_buf, buf_pos);
        if (err == ESP_OK) {
            total_read += buf_pos;
        }
    }

    heap_caps_free(ota_buf);   /* 与 heap_caps_malloc 配对（PSRAM 优先级切换后不能直接 free） */
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    ESP_LOGI(TAG, "下载完成: %d / %d 字节 (%d%%)", total_read, content_length,
             content_length > 0 ? (total_read * 100 / content_length) : 0);

    if (err != ESP_OK) {
        /* 失败/取消: 释放 OTA 句柄, 避免残留 (文档 §13.4) */
        esp_ota_abort(update_handle);
    }

    if (err == ESP_OK) {
        update_state(OTA_STATE_UPDATING, "正在完成 OTA...", 95, NULL);
        err = esp_ota_end(update_handle);
        if (err == ESP_OK) {
            err = esp_ota_set_boot_partition(update_partition);
            if (err == ESP_OK) {
                ESP_LOGI(TAG, "HTTP OTA 升级成功");
            }
        }
    }

    return err;
}

// OTA 更新任务
static void ota_task(void *pvParameter) {
    const char *url = (const char *)pvParameter;
    bool is_https = is_https_url(url);

    /* 重置下载累计（上一轮若在校验失败中断，ON_FINISH 未触发，避免跨轮累计失真） */
    s_http_total_len = 0;
    s_http_downloaded_len = 0;

    ESP_LOGI(TAG, "开始 OTA 更新任务，URL: %s, 协议: %s", url, is_https ? "HTTPS" : "HTTP");

    esp_err_t ret;

    if (is_https) {
        // 使用 HTTPS OTA
        ret = perform_https_ota(url);
    } else {
        // 使用 HTTP OTA
        ret = perform_http_ota(url);
    }

    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "OTA 更新成功，准备重启");
        update_state(OTA_STATE_SUCCESS, "更新成功，即将重启", 100, NULL);
        // 给用户一点时间看到成功消息
        vTaskDelay(3000 / portTICK_PERIOD_MS);

        // 重启设备
        esp_restart();
    } else {
        ESP_LOGE(TAG, "OTA 更新失败: %s", esp_err_to_name(ret));

        // 超时不重试
        /* 协作取消 (文档 §13.4): 取消不重试, 上报「更新已取消」 */
        if (s_ota_cancel) {
            ESP_LOGW(TAG, "OTA 已取消，不再重试");
            update_state(OTA_STATE_IDLE, "更新已取消", ota_ctx.progress, "用户手动停止");
        } else if (ret == ESP_ERR_TIMEOUT) {
            update_state(OTA_STATE_ERROR, "OTA超时", ota_ctx.progress, "OTA download timeout (30min)");
        } else if (ota_ctx.retry_count < MAX_OTA_RETRY) {
            ota_ctx.retry_count++;
            ESP_LOGW(TAG, "准备重试 (%d/%d)", ota_ctx.retry_count, MAX_OTA_RETRY);

            char error_msg[128];
            snprintf(error_msg, sizeof(error_msg), "更新失败: %s，%d 秒后重试", esp_err_to_name(ret),
                     ota_ctx.retry_count * 5);

            update_state(OTA_STATE_ERROR, "更新失败", 0, error_msg);

            // 等待一段时间后重试
            vTaskDelay((ota_ctx.retry_count * 5000) / portTICK_PERIOD_MS);

            /* ⚠️ 修正（对齐 S3，P4 同款缺陷，2026-09-15 实测）：不可再经 start_ota_update_with_url() 重启。
             * 该函数内部会将 retry_count 重置为 0 → 每次失败都回到“准备重试 (1/3)”，
             * 永远到不了 MAX_OTA_RETRY 上限、无限循环重试（实测 150s 内连发 ~30 轮），
             * 失败回执 confirm no 只能等 40 分钟守护兜底才发出。
             * 改为就地重启任务：只刷新 is_running/start_timestamp，保留 retry_count。 */
            ota_ctx.is_running = true;
            ota_ctx.start_timestamp = esp_timer_get_time();
            BaseType_t restarted = xTaskCreate(ota_task, "ota_update_task", 8192,
                                               (void *)ota_ctx.ota_url, 5, &ota_ctx.task_handle);
            if (restarted != pdPASS) {
                update_state(OTA_STATE_ERROR, "重试启动失败", 0, "无法重新启动OTA任务");
                ota_ctx.is_running = false;
            }
            vTaskDelete(NULL);
        } else {
            char error_msg[128];
            snprintf(error_msg, sizeof(error_msg), "OTA 更新失败: %s (重试 %d 次)", esp_err_to_name(ret),
                     MAX_OTA_RETRY);
            update_state(OTA_STATE_ERROR, "更新失败", 0, error_msg);
        }
    }

    ota_ctx.is_running = false;
    ota_ctx.task_handle = NULL;
    vTaskDelete(NULL);
}

// ============================ 公开接口 ============================

esp_err_t init_ota(ota_callback_t callback) {
    if (callback == NULL) {
        ESP_LOGE(TAG, "回调函数不能为 NULL");
        return ESP_ERR_INVALID_ARG;
    }

    ota_ctx.user_callback = callback;
    ota_ctx.state = OTA_STATE_IDLE;
    ota_ctx.progress = 0;
    ota_ctx.retry_count = 0;
    ota_ctx.is_running = false;

    // 自动检测协议类型
    ota_ctx.use_https = is_https_url(ota_ctx.ota_url);

    strcpy(ota_ctx.status_msg, "就绪");
    ota_ctx.error_msg[0] = '\0';

    // 注册 OTA 事件处理器
    if (ota_ctx.use_https) {
        esp_event_handler_register(ESP_HTTPS_OTA_EVENT, ESP_EVENT_ANY_ID, ota_event_handler, NULL);
    }

    ESP_LOGI(TAG, "OTA 组件初始化完成");
    ESP_LOGI(TAG, "服务器 URL: %s", ota_ctx.ota_url);
    ESP_LOGI(TAG, "协议类型: %s", ota_ctx.use_https ? "HTTPS" : "HTTP");
    if (ota_ctx.use_https) {
        ESP_LOGI(TAG, "证书验证: %s", ota_ctx.skip_cert_verify ? "跳过" : "启用");
    }

    return ESP_OK;
}

esp_err_t start_ota_update_with_url(const char *url) {
    if (url == NULL || strlen(url) == 0) {
        ESP_LOGE(TAG, "URL 不能为空");
        return ESP_ERR_INVALID_ARG;
    }

    if (ota_ctx.is_running) {
        ESP_LOGW(TAG, "OTA 更新正在进行中");
        return ESP_ERR_INVALID_STATE;
    }

    if (ota_ctx.user_callback == NULL) {
        ESP_LOGE(TAG, "请先调用 init_ota() 初始化");
        return ESP_ERR_INVALID_STATE;
    }

    // 拷贝到静态缓冲区，防止 cJSON 释放后指针失效
    snprintf(ota_ctx.ota_url, sizeof(ota_ctx.ota_url), "%s", url);
    ota_ctx.ota_url[sizeof(ota_ctx.ota_url) - 1] = '\0';
    ota_ctx.use_https = is_https_url(ota_ctx.ota_url);

    // 重置状态
    ota_ctx.retry_count = 0;
    s_ota_cancel = false;   /* 新一次升级: 清除取消标志 (文档 §13.4) */
    ota_ctx.is_running = true;
    ota_ctx.start_timestamp = esp_timer_get_time();

    // 创建 OTA 任务
    BaseType_t result = xTaskCreate(ota_task, "ota_update_task", 8192, (void *)ota_ctx.ota_url, 5, &ota_ctx.task_handle);

    if (result != pdPASS) {
        ESP_LOGE(TAG, "创建 OTA 任务失败");
        ota_ctx.is_running = false;
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "OTA 更新任务已启动");
    return ESP_OK;
}

esp_err_t stop_ota_update(void) {
    if (!ota_ctx.is_running) {
        ESP_LOGW(TAG, "没有正在进行的 OTA 更新");
        return ESP_ERR_INVALID_STATE;
    }

    /* 协作取消 (2026-10-16, 文档 §13.4): 只置标志, 不杀任务、不阻塞。
     * 任务在下一个读循环/重试判定看到标志 -> esp_ota_abort + 上报「更新已取消」,
     * 自行退出并清 is_running (守护任务据此回 confirm no)。 */
    s_ota_cancel = true;
    ESP_LOGI(TAG, "OTA 取消请求已发出 (等待任务协作退出)");
    update_state(OTA_STATE_IDLE, "更新已取消", ota_ctx.progress, "用户手动停止");
    return ESP_OK;
}

static char s_firmware_version[32] = "1.0.0";

const char *get_firmware_version(void) {
    return s_firmware_version;
}

void set_ota_firmware_version(const char *version) {
    if (version && strlen(version) > 0) {
        snprintf(s_firmware_version, sizeof(s_firmware_version), "%s", version);
        s_firmware_version[sizeof(s_firmware_version) - 1] = '\0';
    }
}

void set_ota_certificate(const char *cert_pem) {
    ota_ctx.cert_pem = cert_pem;
    ESP_LOGI(TAG, "证书已设置");
}

void set_skip_cert_verify(bool skip) {
    ota_ctx.skip_cert_verify = skip;
    ESP_LOGI(TAG, "证书验证: %s", skip ? "跳过" : "启用");
}

void set_ota_url(const char *url) {
    if (url && strlen(url) > 0) {
        snprintf(ota_ctx.ota_url, sizeof(ota_ctx.ota_url), "%s", url);
        ota_ctx.use_https = is_https_url(url);
        ESP_LOGI(TAG, "OTA URL 已更新: %s", url);
        ESP_LOGI(TAG, "协议类型: %s", ota_ctx.use_https ? "HTTPS" : "HTTP");
    }
}

const char *get_ota_status_string(void) {
    return ota_ctx.status_msg;
}

int get_ota_progress(void) {
    return ota_ctx.progress;
}

bool is_ota_in_progress(void) {
    return ota_ctx.is_running;
}

bool is_using_https(void) {
    return ota_ctx.use_https;
}