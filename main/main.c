#include "config.h"
#include "media_lib_adapter.h"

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

    // 2. 初始化 UART1 (IO22-TX/IO23-RX, 与 MCU 交换 JSON) 并设置接收回调
    if (init_uart1(uart1_rx_callback) != 0) {
        ESP_LOGE("UART1", "Failed to initialize UART1");
    } else {
        uart1_send_str("UART1 Ready!\n");
    }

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

    ESP_LOGI("RAM", "Free heap: %d", esp_get_free_heap_size());
    ESP_LOGI("APP", "Firmware version: %s", FIRMWARE_VERSION);
    ESP_LOGI("NVS", "设备名称: %s", ble_get_device_name());

    vTaskDelete(NULL);
}

void app_main(void) {
    ESP_LOGI("MAIN", "System starting...");
    xTaskCreate(main_task, "main_task", 16 * 1024, NULL, 5, NULL);

    while (1) {
        vTaskDelay(10000 / portTICK_PERIOD_MS);
    }
}

