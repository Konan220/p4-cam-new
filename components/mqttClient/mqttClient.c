#include "mqttClient.h"
#include "bles.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include <string.h>
#include <stdlib.h>

#define TAG "MQTT_CLIENT"

// 发布队列配置
#define MQTT_PUB_QUEUE_LEN 32
#define MQTT_PUB_TOPIC_MAX 64
#define MQTT_PUB_DATA_MAX  32768  // 32KB，支持 alldata 返回大量灯光记录

// 发布队列项
typedef struct {
    char topic[MQTT_PUB_TOPIC_MAX];
    int qos;
    bool retain;
    char data[];  // 柔性数组，实际长度 = len + 1
} mqtt_pub_item_t;

// MQTT客户端状态结构
typedef struct {
    esp_mqtt_client_handle_t client;
    mqtt_client_event_callback_t event_cb;
    bool is_connected;
    SemaphoreHandle_t mutex;
    QueueHandle_t pub_queue;
    TaskHandle_t pub_task;
} mqtt_client_state_t;

// 全局MQTT客户端状态
static mqtt_client_state_t mqtt_state = {
    .client = NULL, .event_cb = NULL, .is_connected = false,
    .mutex = NULL, .pub_queue = NULL, .pub_task = NULL
};

/* ⚠️ MQTT 生命周期操作锁（deinit/init/start/stop 串行化）
 * 背景：GOT_IP 事件回调（WiFi 任务）与 activate BLE 回调（BLE 任务）会并发调用
 *       mqtt_client_deinit()+init()+start()，若无锁保护，esp_mqtt_client_destroy
 *       会在 client 运行时被二次销毁 → transport 双重释放 → Instruction access fault 崩溃。
 * 注意：不能用 mqtt_state.mutex —— deinit 里会 vSemaphoreDelete 它，其他任务再用即崩溃。
 *       此锁独立存在、永不删除。 */
static SemaphoreHandle_t s_mqtt_op_lock = NULL;

static void mqtt_op_lock_take(void) {
    if (s_mqtt_op_lock == NULL) {
        s_mqtt_op_lock = xSemaphoreCreateMutex();
    }
    if (s_mqtt_op_lock) {
        xSemaphoreTake(s_mqtt_op_lock, portMAX_DELAY);
    }
}

static void mqtt_op_lock_give(void) {
    if (s_mqtt_op_lock) {
        xSemaphoreGive(s_mqtt_op_lock);
    }
}

// MQTT事件处理函数
static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data);

// 发布者任务
static void mqtt_publisher_task(void *param);

// MQTT事件处理函数
static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data) {
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    if (mqtt_state.event_cb == NULL) {
        return;
    }

    mqtt_client_event_t mqtt_event;
    memset(&mqtt_event, 0, sizeof(mqtt_client_event_t));

    switch (event_id) {
        case MQTT_EVENT_CONNECTED:
            ESP_LOGI(TAG, "MQTT_EVENT_CONNECTED");
            mqtt_event.type = MQTT_CLIENT_EVENT_CONNECTED;
            xSemaphoreTake(mqtt_state.mutex, portMAX_DELAY);
            mqtt_state.is_connected = true;
            xSemaphoreGive(mqtt_state.mutex);
            break;

        case MQTT_EVENT_DISCONNECTED:
            ESP_LOGI(TAG, "MQTT_EVENT_DISCONNECTED");
            mqtt_event.type = MQTT_CLIENT_EVENT_DISCONNECTED;
            xSemaphoreTake(mqtt_state.mutex, portMAX_DELAY);
            mqtt_state.is_connected = false;
            xSemaphoreGive(mqtt_state.mutex);
            break;

        case MQTT_EVENT_SUBSCRIBED:
            ESP_LOGI(TAG, "MQTT_EVENT_SUBSCRIBED, msg_id=%d", event->msg_id);
            mqtt_event.type = MQTT_CLIENT_EVENT_SUBSCRIBED;
            mqtt_event.subscribed.topic = event->topic;
            break;

        case MQTT_EVENT_UNSUBSCRIBED:
            ESP_LOGI(TAG, "MQTT_EVENT_UNSUBSCRIBED, msg_id=%d", event->msg_id);
            mqtt_event.type = MQTT_CLIENT_EVENT_UNSUBSCRIBED;
            mqtt_event.subscribed.topic = event->topic;
            break;

        case MQTT_EVENT_PUBLISHED:
            ESP_LOGI(TAG, "MQTT_EVENT_PUBLISHED, msg_id=%d", event->msg_id);
            mqtt_event.type = MQTT_CLIENT_EVENT_PUBLISHED;
            mqtt_event.published.msg_id = event->msg_id;
            break;

        case MQTT_EVENT_DATA:
            /* 每条消息全量打印会刷屏 (SDP/ICE/config 载荷很大), 降为 DEBUG;
             * 业务解析日志由上层 (analysis_mqtt_data / mqtt_signal) 打印 */
            ESP_LOGD(TAG, "MQTT_EVENT_DATA topic=%.*s data=%.*s",
                     event->topic_len, event->topic, event->data_len, event->data);

            mqtt_event.type = MQTT_CLIENT_EVENT_DATA_RECEIVED;
            mqtt_event.data_received.topic = event->topic;
            mqtt_event.data_received.data = (const uint8_t *)event->data;
            mqtt_event.data_received.length = event->data_len;
            break;

        case MQTT_EVENT_ERROR:
            ESP_LOGE(TAG, "MQTT_EVENT_ERROR");
            if (event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
                ESP_LOGE(TAG, "Transport error: esp_tls_last_esp_err=0x%x, sock_errno=0x%x",
                         event->error_handle->esp_tls_last_esp_err, event->error_handle->esp_tls_stack_err);
            } else if (event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
                ESP_LOGE(TAG, "Connection refused: %s", event->error_handle->connect_return_code);
            } else {
                ESP_LOGE(TAG, "Unknown error type: %d", event->error_handle->error_type);
            }

            mqtt_event.type = MQTT_CLIENT_EVENT_ERROR;
            mqtt_event.error.error_code = event->error_handle->error_type;
            mqtt_event.error.error_message = "MQTT error occurred";
            break;

        default:
            ESP_LOGI(TAG, "Other MQTT event id: %d", event_id);
            return;
    }

    // 调用用户回调函数
    mqtt_state.event_cb(&mqtt_event);
}

// 初始化MQTT客户端
esp_err_t mqtt_client_init(mqtt_client_event_callback_t event_cb) {
    mqtt_op_lock_take();
    esp_err_t result = ESP_OK;

    // 设备ID（BLE 生成，如 DDY_{MAC}）
    const char *device_id = ble_get_device_id();
    if (device_id != NULL) {
        ESP_LOGI(TAG, "设备ID: %s", device_id);
    } else {
        ESP_LOGI(TAG, "未找到设备ID，停止MQTT客户端初始化");
        mqtt_op_lock_give();
        return ESP_FAIL;
    }

    /* ---- 读取配网（activate）保存的 broker 地址，无则用默认值 ----
     * NVS keys: mqtt_host / mqtt_port
     * client_id / username / password 不存 NVS：每次都用 ble_get_device_id()
     * 按 MAC 直接生成（DDY_{MAC}），保证设备身份与真实硬件一致 */
    static char s_uri[96];       // 保持生命周期（esp_mqtt_client_init 使用期间有效）
    const char *mqtt_host = nvsGet("mqtt_host");
    const char *mqtt_port = nvsGet("mqtt_port");

    if (mqtt_host && strlen(mqtt_host) > 0) {
        snprintf(s_uri, sizeof(s_uri), "mqtt://%s:%s",
                 mqtt_host, (mqtt_port && strlen(mqtt_port) > 0) ? mqtt_port : "1883");
    } else {
        snprintf(s_uri, sizeof(s_uri), "%s", MQTT_BROKER_URI);
    }

    /* 设备身份统一：client_id / username / password = device_id（DDY_{MAC}），
     * 每次由 MAC 直接生成，不依赖 NVS，避免历史配置与真实 MAC 不一致 */
    const char *client_id = device_id;
    const char *username  = device_id;
    const char *password  = device_id;

    ESP_LOGI(TAG, "MQTT uri=%s client_id=%s", s_uri, client_id);

    // 检查是否已初始化
    if (mqtt_state.client != NULL) {
        ESP_LOGE(TAG, "MQTT client already initialized");
        mqtt_op_lock_give();
        return ESP_FAIL;
    }

    // 创建互斥锁
    if (mqtt_state.mutex == NULL) {
        mqtt_state.mutex = xSemaphoreCreateMutex();
        if (mqtt_state.mutex == NULL) {
            ESP_LOGE(TAG, "Failed to create mutex");
            mqtt_op_lock_give();
            return ESP_FAIL;
        }
    }

    // 设置事件回调
    mqtt_state.event_cb = event_cb;

    // 创建发布队列和发布者任务
    if (mqtt_state.pub_queue == NULL) {
        mqtt_state.pub_queue = xQueueCreate(MQTT_PUB_QUEUE_LEN, sizeof(mqtt_pub_item_t *));
        if (mqtt_state.pub_queue == NULL) {
            ESP_LOGE(TAG, "Failed to create publish queue");
        }
    }
    if (mqtt_state.pub_task == NULL && mqtt_state.pub_queue != NULL) {
        if (xTaskCreate(mqtt_publisher_task, "mqtt_pub", 4096, NULL, 3, &mqtt_state.pub_task) != pdPASS) {
            ESP_LOGE(TAG, "Failed to create publisher task");
            mqtt_state.pub_task = NULL;
        }
    }

    // 创建MQTT客户端配置
    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = s_uri,
        .credentials.client_id = client_id,
        .credentials.username = username,
        .credentials.authentication.password = password,
        .session.keepalive = MQTT_KEEPALIVE,
        .session.disable_clean_session = MQTT_DISABLE_CLEAN_SESSION,
        .session.last_will.topic = MQTT_LWT_TOPIC,
        .session.last_will.msg = MQTT_LWT_MSG,
        .session.last_will.msg_len = strlen(MQTT_LWT_MSG),
        .session.last_will.qos = MQTT_LWT_QOS,
        .session.last_will.retain = MQTT_LWT_RETAIN,
        /* 默认 1024 太小: WebRTC answer SDP (~1.5KB) 会被分片成多条 MQTT_EVENT_DATA
         * (第一条带 topic, 后续只有数据) -> mqtt_signal 解析出截断 JSON -> DTLS 失败 */
        .buffer = {
            .size = 8192,
            .out_size = 8192,
        },
    };

    // 创建MQTT客户端
    mqtt_state.client = esp_mqtt_client_init(&mqtt_cfg);
    if (mqtt_state.client == NULL) {
        ESP_LOGE(TAG, "Failed to initialize MQTT client");
        mqtt_op_lock_give();
        return ESP_FAIL;
    }

    // 注册事件处理
    esp_err_t ret = esp_mqtt_client_register_event(mqtt_state.client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register MQTT event handler: %s", esp_err_to_name(ret));
        esp_mqtt_client_destroy(mqtt_state.client);
        mqtt_state.client = NULL;
        result = ret;
        mqtt_op_lock_give();
        return result;
    }

    ESP_LOGI(TAG, "MQTT client initialized successfully");
    mqtt_op_lock_give();
    return ESP_OK;
}

void mqtt_client_deinit(void) {
    mqtt_op_lock_take();
    // 停止发布者任务
    if (mqtt_state.pub_task != NULL) {
        vTaskDelete(mqtt_state.pub_task);
        mqtt_state.pub_task = NULL;
    }
    // 清空发布队列
    if (mqtt_state.pub_queue != NULL) {
        mqtt_pub_item_t *item;
        while (xQueueReceive(mqtt_state.pub_queue, &item, 0) == pdTRUE) {
            free(item);
        }
        vQueueDelete(mqtt_state.pub_queue);
        mqtt_state.pub_queue = NULL;
    }
    if (mqtt_state.client != NULL) {
        esp_mqtt_client_destroy(mqtt_state.client);
        mqtt_state.client = NULL;
    }
    if (mqtt_state.mutex != NULL) {
        vSemaphoreDelete(mqtt_state.mutex);
        mqtt_state.mutex = NULL;
    }
    mqtt_state.event_cb = NULL;
    mqtt_state.is_connected = false;
    ESP_LOGI(TAG, "MQTT客户端已解除初始化");
    mqtt_op_lock_give();
}

// 启动MQTT客户端连接
esp_err_t mqtt_client_start(void) {
    mqtt_op_lock_take();
    if (mqtt_state.client == NULL) {
        ESP_LOGE(TAG, "MQTT client not initialized");
        mqtt_op_lock_give();
        return ESP_FAIL;
    }

    esp_err_t ret = esp_mqtt_client_start(mqtt_state.client);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start MQTT client: %s", esp_err_to_name(ret));
        mqtt_op_lock_give();
        return ret;
    }

    ESP_LOGI(TAG, "MQTT client started");
    mqtt_op_lock_give();
    return ESP_OK;
}

// 停止MQTT客户端连接
esp_err_t mqtt_client_stop(void) {
    mqtt_op_lock_take();
    if (mqtt_state.client == NULL) {
        ESP_LOGE(TAG, "MQTT client not initialized");
        mqtt_op_lock_give();
        return ESP_FAIL;
    }

    esp_err_t ret = esp_mqtt_client_stop(mqtt_state.client);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to stop MQTT client: %s", esp_err_to_name(ret));
        mqtt_op_lock_give();
        return ret;
    }

    ESP_LOGI(TAG, "MQTT client stopped");
    mqtt_op_lock_give();
    return ESP_OK;
}

// 发布消息
int mqtt_client_publish(const char *topic, const void *data, size_t len, int qos, bool retain) {
    if (mqtt_state.client == NULL) {
        ESP_LOGE(TAG, "MQTT client not initialized");
        return -1;
    }

    xSemaphoreTake(mqtt_state.mutex, portMAX_DELAY);
    bool connected = mqtt_state.is_connected;
    xSemaphoreGive(mqtt_state.mutex);

    if (!connected) {
        ESP_LOGW(TAG, "Cannot publish: not connected");
        return -1;
    }

    int msg_id = esp_mqtt_client_publish(mqtt_state.client, topic, data, len, qos, retain);

    if (msg_id < 0) {
        ESP_LOGE(TAG, "Failed to publish message");
    } else {
        /* 发布确认统一由 MQTT_EVENT_PUBLISHED 事件打印, 这里不重复 (降为 DEBUG) */
        ESP_LOGD(TAG, "Message published, msg_id=%d", msg_id);
    }

    return msg_id;
}

// 订阅主题
int mqtt_client_subscribe(const char *topic, int qos) {
    if (mqtt_state.client == NULL) {
        ESP_LOGE(TAG, "MQTT client not initialized");
        return -1;
    }

    xSemaphoreTake(mqtt_state.mutex, portMAX_DELAY);
    bool connected = mqtt_state.is_connected;
    xSemaphoreGive(mqtt_state.mutex);

    if (!connected) {
        ESP_LOGW(TAG, "Cannot subscribe: not connected");
        return -1;
    }

    int msg_id = esp_mqtt_client_subscribe(mqtt_state.client, topic, qos);

    if (msg_id < 0) {
        ESP_LOGE(TAG, "Failed to subscribe to topic: %s", topic);
    } else {
        ESP_LOGI(TAG, "Subscribed to topic: %s, msg_id=%d", topic, msg_id);
    }

    return msg_id;
}

// 取消订阅
int mqtt_client_unsubscribe(const char *topic) {
    if (mqtt_state.client == NULL) {
        ESP_LOGE(TAG, "MQTT client not initialized");
        return -1;
    }

    xSemaphoreTake(mqtt_state.mutex, portMAX_DELAY);
    bool connected = mqtt_state.is_connected;
    xSemaphoreGive(mqtt_state.mutex);

    if (!connected) {
        ESP_LOGW(TAG, "Cannot unsubscribe: not connected");
        return -1;
    }

    int msg_id = esp_mqtt_client_unsubscribe(mqtt_state.client, topic);

    if (msg_id < 0) {
        ESP_LOGE(TAG, "Failed to unsubscribe from topic: %s", topic);
    } else {
        ESP_LOGI(TAG, "Unsubscribed from topic: %s, msg_id=%d", topic, msg_id);
    }

    return msg_id;
}

/* 查询 MQTT 连接状态 (供 WebRTC 信令等复用方判断是否已连接) */
bool mqtt_client_is_connected(void) {
    bool c = false;
    if (mqtt_state.mutex) {
        xSemaphoreTake(mqtt_state.mutex, portMAX_DELAY);
        c = mqtt_state.is_connected;
        xSemaphoreGive(mqtt_state.mutex);
    }
    return c;
}

/* ==================== 异步发布队列 ==================== */

static void mqtt_publisher_task(void *param) {
    ESP_LOGI(TAG, "MQTT publisher task started");
    while (1) {
        mqtt_pub_item_t *item = NULL;
        if (xQueueReceive(mqtt_state.pub_queue, &item, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (item == NULL) continue;

        xSemaphoreTake(mqtt_state.mutex, portMAX_DELAY);
        bool connected = mqtt_state.is_connected && mqtt_state.client != NULL;
        xSemaphoreGive(mqtt_state.mutex);

        if (connected) {
            int msg_id = esp_mqtt_client_publish(mqtt_state.client, item->topic,
                                                  item->data, strlen(item->data),
                                                  item->qos, item->retain);
            if (msg_id < 0) {
                ESP_LOGW(TAG, "Async publish failed: topic=%s", item->topic);
            }
        } else {
            ESP_LOGW(TAG, "Async publish dropped (not connected): topic=%s", item->topic);
        }
        free(item);
    }
    vTaskDelete(NULL);
}

bool mqtt_client_publish_async(const char *topic, const char *data, int qos, bool retain) {
    if (!mqtt_state.pub_queue || !topic || !data) return false;

    size_t data_len = strlen(data);
    if (data_len >= MQTT_PUB_DATA_MAX) {
        ESP_LOGE(TAG, "Async publish data too long: %d bytes", data_len);
        return false;
    }

    mqtt_pub_item_t *item = malloc(sizeof(mqtt_pub_item_t) + data_len + 1);
    if (!item) {
        ESP_LOGE(TAG, "Async publish OOM");
        return false;
    }
    strncpy(item->topic, topic, MQTT_PUB_TOPIC_MAX - 1);
    item->topic[MQTT_PUB_TOPIC_MAX - 1] = '\0';
    memcpy(item->data, data, data_len + 1);
    item->qos = qos;
    item->retain = retain;

    if (xQueueSend(mqtt_state.pub_queue, &item, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Async publish queue full, dropping: topic=%s", topic);
        free(item);
        return false;
    }
    return true;
}