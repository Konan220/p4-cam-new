#ifndef MQTT_CLIENT_H
#define MQTT_CLIENT_H

#include "esp_err.h"
#include "esp_log.h"
#include "mqtt_client.h"
#include "nvskv.h"

#ifdef __cplusplus
extern "C"
{
#endif

    // 自定义MQTT事件类型（避免与ESP-IDF的枚举冲突）
    typedef enum
    {
        MQTT_CLIENT_EVENT_CONNECTED,     // 连接成功
        MQTT_CLIENT_EVENT_DISCONNECTED,  // 断开连接
        MQTT_CLIENT_EVENT_SUBSCRIBED,    // 订阅成功
        MQTT_CLIENT_EVENT_UNSUBSCRIBED,  // 取消订阅成功
        MQTT_CLIENT_EVENT_PUBLISHED,     // 消息发布成功
        MQTT_CLIENT_EVENT_DATA_RECEIVED, // 收到数据
        MQTT_CLIENT_EVENT_ERROR          // 发生错误
    } mqtt_client_event_type_t;

    // MQTT事件数据结构
    typedef struct
    {
        mqtt_client_event_type_t type;
        union
        {
            struct
            {
                const char *topic;
                const uint8_t *data;
                size_t length;
            } data_received;
            struct
            {
                int msg_id;
            } published;
            struct
            {
                const char *topic;
            } subscribed;
            struct
            {
                int error_code;
                const char *error_message;
            } error;
        };
    } mqtt_client_event_t;

    // MQTT事件回调函数类型
    typedef void (*mqtt_client_event_callback_t)(const mqtt_client_event_t *event);

/* ==================== MQTT Broker 环境切换（2026-11-27）====================
 * 该宏只是「无 NVS 时的默认值」：配网时后端 preBind 下发的 mqtt_host 会存 NVS 并优先使用。
 * 切换环境三步：① 改这里 → ② 让对应环境 .env 的 MQTT_HOST 保持一致
 *              → ③ **重新配网或擦 NVS**（否则旧 mqtt_host 仍生效）
 */
/* 生产环境（2026-11-27 切回） */
#define MQTT_BROKER_URI "mqtt://mqtt.service.dingdingyu.cn:1883"
/* 测试环境（切换时注释上一行、放开本行）
 * #define MQTT_BROKER_URI "mqtt://1.15.105.86"
 * ⚠️ 必须用 mqtt. 子域：service.dingdingyu.cn 主域经 EdgeOne 加速，1883 不可达 */
#define MQTT_LWT_TOPIC "esp32/status"        // 遗嘱主题
#define MQTT_LWT_MSG "offline"               // 遗嘱消息
#define MQTT_LWT_QOS 0                       // 遗嘱QoS级别
#define MQTT_LWT_RETAIN false                // 遗嘱保留标志
#define MQTT_KEEPALIVE 20                    // 保持连接时间（秒）
// ⚠️ 对齐 p4cam OPTIMIZATION.md §4.23: 原 120s 意味着半开 TCP (NAT 表超时/WiFi 漫游/
// 路由器回收会话) 最坏要 180s 才能被发现, 期间网页发的 join 全部石沉大海 ->
// 用户看到「空闲很久后点播放要等好几分钟」。20s 后最坏发现时间降到 ~30s,
// 配合 mqttClient 的 10s 健康检查 (mqtt_health_tick) 还会主动重连。
#define MQTT_DISABLE_CLEAN_SESSION false     // 清理会话（不保留持久会话）
// ⚠️ 必须 true=清理会话：若持久会话 + QoS1 DeleteDevice 未 PUBACK，EMQX 会在设备重连时
// 补发 DeleteDevice → 设备再次恢复出厂 → 死循环无法配网。clean_session=true 重连不恢复旧会话，
// DeleteDevice 不补发。设备在线状态由 EMQX 连接状态（clients API）判断，与此无关。

    /**
     * @brief 初始化MQTT客户端
     *
     * @param event_cb MQTT事件回调函数
     * @return esp_err_t 操作结果
     */
    esp_err_t mqtt_client_init(mqtt_client_event_callback_t event_cb);

    /**
     * @brief 启动MQTT客户端连接
     *
     * @return esp_err_t 操作结果
     */
    esp_err_t mqtt_client_start(void);

    /**
     * @brief 停止MQTT客户端连接
     *
     * @return esp_err_t 操作结果
     */
    esp_err_t mqtt_client_stop(void);

    /**
     * @brief 发布消息（同步，直接发送）
     *
     * @param topic 主题
     * @param data 数据
     * @param len 数据长度
     * @param qos QoS级别 (0,1,2)
     * @param retain 是否保留消息
     * @return int 消息ID (用于跟踪发布状态)，失败返回-1
     */
    int mqtt_client_publish(const char *topic, const void *data, size_t len, int qos, bool retain);

    /**
     * @brief 发布消息（异步，通过队列排队发送）
     *
     * 将消息拷贝到队列，由 publisher task 在 MQTT 连接就绪时发送。
     * 适合在回调、定时器等上下文中调用，不会阻塞。
     *
     * @param topic 主题
     * @param data 数据（NULL 结尾的字符串）
     * @param qos QoS级别
     * @param retain 是否保留
     * @return true 已入队，false 队列满
     */
    bool mqtt_client_publish_async(const char *topic, const char *data, int qos, bool retain);

    /**
     * @brief 订阅主题
     *
     * @param topic 主题
     * @param qos QoS级别 (0,1,2)
     * @return int 消息ID (用于跟踪订阅状态)，失败返回-1
     */
    int mqtt_client_subscribe(const char *topic, int qos);

    /**
     * @brief 取消订阅
     *
     * @param topic 主题
     * @return int 消息ID (用于跟踪取消订阅状态)，失败返回-1
     */
    int mqtt_client_unsubscribe(const char *topic);

    /**
     * @brief 查询 MQTT 是否已连接
     * @return true 已连接, false 未连接
     */
    bool mqtt_client_is_connected(void);

    /**
     * @brief 解除初始化MQTT客户端
     */
    void mqtt_client_deinit(void);

#ifdef __cplusplus
}
#endif

#endif // MQTT_CLIENT_H