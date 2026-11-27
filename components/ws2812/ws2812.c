/**
 * @file ws2812.c
 * @brief WS2812 单总线灯带驱动 (RMT TX, 5 颗, IO29) — 摄像头白光补光灯
 *
 * 时序 (10MHz 分辨率, 1 tick = 0.1us; 取 WS2812B 规格中心值):
 *   位 0: 高 0.4us + 低 0.8us     位 1: 高 0.8us + 低 0.4us (每位 1.2us)
 *   数据顺序: GRB, MSB first; 5 颗 = 120 个 symbol; 帧间 >50us 低电平复位.
 *
 * 实现: rmt copy encoder + 预构建 symbol 数组单次 rmt_transmit.
 *   copy encoder 支持"内存块满则分块续传"(rmt_encoder_copy.c), 120 个 symbol
 *   超过 1 个 RMT 内存块也能无间断连续发完, 无需自定义编码器/大内存.
 */
#include <string.h>
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "driver/rmt_tx.h"
#include "driver/rmt_encoder.h"
#include "ws2812.h"

#define TAG "WS2812"

/* ==================== 硬件配置 ==================== */
#define WS2812_NUM_LEDS       5             /* 灯珠数 (IO29 串联 x5) */
/* 2026-10-26 用户明确定义: WS2812 接 IO29, 红外 LED 接 IO28 (与 10-16 记录相反, 以本次为准) */
#define WS2812_GPIO           GPIO_NUM_29
#define WS2812_WHITE_LEVEL    255           /* 全白亮度 (0-255); 需要降亮度/电流改这里 */

/* ==================== 时序参数 ==================== */
#define WS2812_RESOLUTION_HZ  (10 * 1000 * 1000)    /* 10MHz, 1 tick = 0.1us */
#define WS2812_T0H_TICKS      4     /* 0.4us */
#define WS2812_T0L_TICKS      8     /* 0.8us */
#define WS2812_T1H_TICKS      8     /* 0.8us */
#define WS2812_T1L_TICKS      4     /* 0.4us */
#define WS2812_RESET_US       60    /* 帧间复位低电平 (>50us) */

#define WS2812_SYMBOLS_PER_LED 24
#define WS2812_TOTAL_SYMBOLS   (WS2812_NUM_LEDS * WS2812_SYMBOLS_PER_LED)

static rmt_channel_handle_t s_tx_chan = NULL;
static rmt_encoder_handle_t s_copy_encoder = NULL;
static bool s_inited = false;
static bool s_on = false;

/* 构建一个 LED 的 24 个 symbol (GRB 顺序, MSB first) */
static void build_led_symbols(rmt_symbol_word_t *out, uint8_t g, uint8_t r, uint8_t b)
{
    const uint8_t grb[3] = { g, r, b };
    size_t idx = 0;
    for (int c = 0; c < 3; c++) {
        for (int bit = 7; bit >= 0; bit--) {
            bool one = ((grb[c] >> bit) & 0x01) != 0;
            out[idx].level0 = 1;
            out[idx].duration0 = one ? WS2812_T1H_TICKS : WS2812_T0H_TICKS;
            out[idx].level1 = 0;
            out[idx].duration1 = one ? WS2812_T1L_TICKS : WS2812_T0L_TICKS;
            idx++;
        }
    }
}

/* 发送一帧 (num_leds 组 GRB 数据, 不足 5 组时未指定的灯珠发黑) */
static int ws2812_send_grb(const uint8_t *grb, size_t num_leds)
{
    if (!s_inited) {
        return -1;
    }
    if (num_leds > WS2812_NUM_LEDS) {
        num_leds = WS2812_NUM_LEDS;
    }

    rmt_symbol_word_t syms[WS2812_TOTAL_SYMBOLS];
    memset(syms, 0, sizeof(syms));
    for (size_t i = 0; i < num_leds; i++) {
        build_led_symbols(&syms[i * WS2812_SYMBOLS_PER_LED],
                          grb[i * 3], grb[i * 3 + 1], grb[i * 3 + 2]);
    }

    const rmt_transmit_config_t tx_cfg = {
        .loop_count = 0,
        .flags.eot_level = 0,   /* 发送结束后输出低电平 (WS2812 空闲态) */
    };
    esp_err_t ret = rmt_transmit(s_tx_chan, s_copy_encoder, syms, sizeof(syms), &tx_cfg);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "rmt_transmit failed: %s", esp_err_to_name(ret));
        return (int)ret;
    }
    ret = rmt_tx_wait_all_done(s_tx_chan, 100);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "wait tx done failed: %s", esp_err_to_name(ret));
        return (int)ret;
    }
    /* 帧间复位低电平 (>50us), 保证连续两次发送能正确锁存/复位 */
    esp_rom_delay_us(WS2812_RESET_US);
    return 0;
}

int ws2812_init(void)
{
    if (s_inited) {
        return 0;
    }

    const rmt_tx_channel_config_t tx_chan_cfg = {
        .gpio_num = WS2812_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = WS2812_RESOLUTION_HZ,
        .mem_block_symbols = 48,    /* 1 个 RMT 内存块 (P4: 48 words/块); copy encoder 自动分块续传 */
        .trans_queue_depth = 4,
    };
    esp_err_t ret = rmt_new_tx_channel(&tx_chan_cfg, &s_tx_chan);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "rmt_new_tx_channel failed: %s", esp_err_to_name(ret));
        return (int)ret;
    }

    const rmt_copy_encoder_config_t copy_cfg = {};
    ret = rmt_new_copy_encoder(&copy_cfg, &s_copy_encoder);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "rmt_new_copy_encoder failed: %s", esp_err_to_name(ret));
        return (int)ret;
    }

    ret = rmt_enable(s_tx_chan);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "rmt_enable failed: %s", esp_err_to_name(ret));
        return (int)ret;
    }
    s_inited = true;

    /* 上电清空 (全灭): 保证任意复位路径后灯带状态一致 */
    uint8_t off[WS2812_NUM_LEDS * 3];
    memset(off, 0, sizeof(off));
    int sret = ws2812_send_grb(off, WS2812_NUM_LEDS);
    if (sret != 0) {
        ESP_LOGW(TAG, "clear frame failed (err=%d)", sret);
    }
    s_on = false;

    ESP_LOGI(TAG, "init: GPIO%d x%d WS2812 (off), white level=%d",
             WS2812_GPIO, WS2812_NUM_LEDS, WS2812_WHITE_LEVEL);
    return 0;
}

int ws2812_set_power(bool on)
{
    if (!s_inited) {
        int ret = ws2812_init();
        if (ret != 0) {
            return ret;
        }
    }

    uint8_t grb[WS2812_NUM_LEDS * 3];
    memset(grb, on ? WS2812_WHITE_LEVEL : 0, sizeof(grb));   /* 全白 / 全黑 (GRB 同值) */
    int ret = ws2812_send_grb(grb, WS2812_NUM_LEDS);
    if (ret == 0) {
        s_on = on;
    }
    return ret;
}

bool ws2812_is_on(void)
{
    return s_on;
}
