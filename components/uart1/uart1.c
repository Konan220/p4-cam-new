#include "uart1.h"

static const char *TAG = "UART1";

static uart1_rx_callback_t rx_callback = NULL;
static uint8_t line_buf[LINE_BUF_SIZE];
static size_t line_index = 0;
static QueueHandle_t uart_queue = NULL;

static void uart1_task(void *arg)
{
    uart_event_t event;
    uint8_t data[64];
    while (1) {
        if (xQueueReceive(uart_queue, &event, portMAX_DELAY)) {
            switch (event.type) {
            case UART_DATA: {
                /* ⚠️ 修复 2026-10-05（对齐 S3 同款修复）：原实现 uart_read_bytes(..., event.size, ...)
                 * 可能把超过 sizeof(data)=64B 的数据写进 data[64] → 突发多帧（CH32 开机连发
                 * sys_init_ok/wdg_enabled/boot_rst/info/app_ready ≈180B）时栈溢出，
                 * 帧被截断/混帧（如 info 丢失 → 下位机版本无法上报）。
                 * 改为按 sizeof(data) 分块读满整个 event.size。 */
                int remaining = (int)event.size;
                while (remaining > 0) {
                    int chunk = remaining > (int)sizeof(data) ? (int)sizeof(data) : remaining;
                    int len = uart_read_bytes(UART_NUM_1, data, chunk, portMAX_DELAY);
                    if (len <= 0) break;
                    for (int i = 0; i < len; i++) {
                        if (line_index < LINE_BUF_SIZE - 1) line_buf[line_index++] = data[i];
                        if (data[i] == LINE_END_CHAR) {
                            line_buf[line_index] = '\0';
                            if (rx_callback) rx_callback(line_buf, line_index);
                            line_index = 0;
                        }
                    }
                    remaining -= len;
                }
                break;
            }
            case UART_FIFO_OVF:
            case UART_BUFFER_FULL:
                uart_flush_input(UART_NUM_1);
                line_index = 0;
                break;
            default: break;
            }
        }
    }
    vTaskDelete(NULL);
}

int init_uart1(uart1_rx_callback_t callback)
{
    rx_callback = callback;
    uart_config_t uart_config = {
        .baud_rate = UART1_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t err = uart_driver_install(UART_NUM_1, UART1_RX_BUF_SIZE, UART1_TX_BUF_SIZE, 20, &uart_queue, 0);
    if (err != ESP_OK) { ESP_LOGE(TAG, "Failed to install UART driver"); return -1; }
    err = uart_param_config(UART_NUM_1, &uart_config);
    if (err != ESP_OK) { ESP_LOGE(TAG, "Failed to configure UART"); uart_driver_delete(UART_NUM_1); return -1; }
    err = uart_set_pin(UART_NUM_1, UART1_TX_PIN, UART1_RX_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) { ESP_LOGE(TAG, "Failed to set UART pins"); uart_driver_delete(UART_NUM_1); return -1; }
    xTaskCreate(uart1_task, "uart1_task", 10240, NULL, 10, NULL);
    ESP_LOGI(TAG, "UART1 initialized: TX=%d, RX=%d, Baud=%d", UART1_TX_PIN, UART1_RX_PIN, UART1_BAUD_RATE);
    return 0;
}

int uart1_send(const uint8_t *data, size_t length)
{
    int sent = uart_write_bytes(UART_NUM_1, (const char *)data, length);
    if (sent < 0) { ESP_LOGE(TAG, "UART1 send error"); return -1; }
    uart_wait_tx_done(UART_NUM_1, portMAX_DELAY);
    return sent;
}

int uart1_send_str(const char *str)
{
    return uart1_send((const uint8_t *)str, strlen(str));
}
