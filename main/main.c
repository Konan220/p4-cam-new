#include "config.h"
#include "media_lib_adapter.h"
#include "esp_system.h"

/* 复位原因: 现场只看串口时, 一条 "reset reason: ..." 就能区分
 * 上电/看门狗/panic/深睡唤醒, 省掉靠 rst:0x? 反查的时间。 */
static const char *reset_reason_str(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "POWERON";
    case ESP_RST_EXT:      return "EXT_PIN";
    case ESP_RST_SW:       return "SW(esp_restart)";
    case ESP_RST_PANIC:    return "PANIC(exception)";
    case ESP_RST_INT_WDT:  return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT:      return "RTC_WDT";
    case ESP_RST_DEEPSLEEP:return "DEEPSLEEP";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_SDIO:     return "SDIO";
    default:               return "UNKNOWN";
    }
}

// 系统初始化任务
static void main_task(void *pvParameters) {
    // 0. 初始化 media_lib_sal (esp_peer/esp_webrtc 依赖 os/mem/socket 适配器)
    if (media_lib_add_default_adapter() != ESP_OK) {
        ESP_LOGE("MAIN", "media_lib_add_default_adapter failed");
    } else {
        ESP_LOGI("MAIN", "media_lib adapter initialized");
    }

    // 1. 初始化 NVSKV
    nvskv_init();

    // 2. 初始化 MCU 通道（组件 mcu_link 独占 uart1：IO22-TX/IO23-RX，JSON 行协议）
    //    含收行回调注册 + 后台任务（time 定时下发 H1-B + confirm 对账 §5-A + confirm 超时静默清理）
    mcu_link_init();
    // 2.1 上行监听：未消费的 MCU 行镜像给 BLE（App 蓝牙调试；策略留在 app 层）
    mcu_link_set_uplink_sink(mcu_raw_uplink_handler);
    // 2.1b 上行业务消费：capture 拍照请求 → 视频帧抓拍；OTA 应答（ota_ready/OtaNum/…）
    //      转发 mcu_ota_on_reply 内部消费（均不上云、不镜像 BLE）
    mcu_link_set_uplink_consumer(mcu_uplink_consumer);
    // 2.2 CH32 OTA 中继（v3.25 mcuOta 协议）：仅初始化状态，无回调注册
    mcu_ota_init();
    // 2.2b P4 自升级（target=esp32）：注册 httpOta 状态回调（断链修复 2026-09-13；
    //       不注册则 start_ota_update_with_url 直接失败）
    ota_p4_init();
    // 2.3 拍照：抓拍组件（帧钩子 + photo 事件 + 分片回传 + COS 直传）
    //     JPEG 编码器 /dev/video10 懒初始化（首次拍照时才 open）
    camera_capture_init();
    // 2.4 COS 上传：拍照后自动请求临时密钥并 HTTPS 直传（cos_upload 组件）
    cos_upload_init();

    // 3. 先初始化 BLE —— 建立 ESP-Hosted 链接并启动蓝牙广播。
    //    ⚠️ 必须放在 init_wifi 之前：init_wifi 内部会等待 WiFi 连接结果（有限超时），
    //    若 WiFi 连不上（换 WiFi/无网环境）旧顺序会让 BLE 迟迟无法初始化，用户连不上蓝牙配网。
    //    BLE 完全自包含（esp_hosted transport 已由 esp_hosted 构造函数自动 init），不依赖 WiFi 连接结果。
    ble_init(ble_event_handler);
    ESP_LOGI("BLE", "BLE name: %s", ble_get_device_name());
    /* 启动 BLE 双向确认（ACK）重发检查任务 */
    ble_ack_task_create();

    // 4. 初始化 WiFi —— 建立 STA 连接（连接异步进行，init_wifi 最多等有限超时不阻塞后续）
    init_wifi(my_wifi_callback);

    // 5. 启动 WiFi 状态监控（未配置 ssid 时自动退出）
    wifi_reconnect_task();

    // 6. 启动 CPU 统计（每 30s 打印任务 CPU 占比，验证双核绑核）
    cpu_stats_start();
    // 6.1 启动片内温度打印（每 30s 打印 P4 core 温度）
    temp_monitor_start();

    ESP_LOGI("RAM", "Free heap: %d", esp_get_free_heap_size());
    ESP_LOGI("APP", "Firmware version: %s", FIRMWARE_VERSION);
    ESP_LOGI("NVS", "设备名称: %s", ble_get_device_name());

    vTaskDelete(NULL);
}

/* main/stun_guard.c：链接期 --wrap 的 STUN 解析守卫，确保对象被提前拉入 */
extern void stun_guard_link_anchor(void);

void app_main(void) {
    ESP_LOGI("MAIN", "System starting... (reset reason: %s)", reset_reason_str());
    stun_guard_link_anchor();
    xTaskCreate(main_task, "main_task", 16 * 1024, NULL, 5, NULL);

    while (1) {
        vTaskDelay(10000 / portTICK_PERIOD_MS);
    }
}

