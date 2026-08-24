#pragma once
#include <stdint.h>
#include <stddef.h>
#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"

// UART1 (与 MCU 通信, 交换 JSON 数据) - WT9932P4-TINY 板
#define UART1_TX_PIN    22
#define UART1_RX_PIN    23
#define UART1_BAUD_RATE 115200
#define UART1_RX_BUF_SIZE 256
#define UART1_TX_BUF_SIZE 0

// Line buffer configuration
#define LINE_BUF_SIZE 128
#define LINE_END_CHAR '\n'

#ifdef __cplusplus
extern "C"
{
#endif

    // UART1 receive callback function type
    typedef void (*uart1_rx_callback_t)(const uint8_t *data, size_t length);

    /**
     * @brief Initialize UART1 and set receive callback
     * @param callback Receive callback function
     * @return int 0 success, -1 failure
     */
    int init_uart1(uart1_rx_callback_t callback);

    /**
     * @brief Send data via UART1
     * @param data Data to send
     * @param length Data length
     * @return int Bytes sent, -1 failure
     */
    int uart1_send(const uint8_t *data, size_t length);

    /**
     * @brief Send string via UART1
     * @param str String to send
     * @return int Bytes sent, -1 failure
     */
    int uart1_send_str(const char *str);

#ifdef __cplusplus
}
#endif
