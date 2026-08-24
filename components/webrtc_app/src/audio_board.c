/**
 * @file audio_board.c
 * @brief WT9932P4-TINY 板级音频初始化 (ES8311 全双工)
 *
 * I2C 控制复用摄像头 SCCB 总线 (media_sys 已建 port 0 bus, 经 i2c_master_get_bus_handle 获取)
 * I2S STD 全双工: MCLK=13 BCLK=12 WS=10 DOUT=9 (P4->ES8311 DSDIN/DAC) DIN=11 (ES8311 ASDOUT/ADC->P4)
 *   (引脚对齐微雪 ESP32-P4-WIFI6 BSP; 曾接反导致 DAC 无声+ADC 无数据)
 *
 * 参考官方 esp-webrtc-solution doorbell_demo 的 codec_init.c (ES8311 分支)
 */
#include <string.h>
#include "esp_log.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "audio_board.h"

#define TAG "AUDIO_BOARD"

/* ==================== 硬件配置 (WT9932P4-TINY) ==================== */
#define AUDIO_I2C_PORT      0               /* 与摄像头 SCCB 共享总线 (SDA=7 SCL=8) */
#define AUDIO_I2S_PORT      I2S_NUM_0
#define AUDIO_MCLK_PIN      13
#define AUDIO_BCLK_PIN      12              /* I2S_SCLK */
#define AUDIO_WS_PIN        10              /* I2S_LRCK */
/* ⚠️ 引脚对照微雪 ESP32-P4-WIFI6 (waveshare esp32-p4-platform 12_I2SCodec):
 *   I2S_DO_IO=9 (P4 输出 -> ES8311 DSDIN/DAC), I2S_DI_IO=11 (ES8311 ASDOUT/ADC -> P4).
 *   曾误写为 DOUT=11/DIN=9 (接反) -> DAC 无声 + RX 无数据 (2026-08-17 修复) */
#define AUDIO_DOUT_PIN      9               /* P4 -> ES8311 DSDIN (DAC 数据输入) */
#define AUDIO_DIN_PIN       11              /* ES8311 ASDOUT (ADC 数据输出) -> P4 */
#define AUDIO_SAMPLE_RATE   16000
#define AUDIO_BITS          I2S_DATA_BIT_WIDTH_16BIT

/* ==================== 状态 ==================== */
static esp_codec_dev_handle_t s_play_dev = NULL;
static esp_codec_dev_handle_t s_record_dev = NULL;
static i2s_chan_handle_t s_tx_handle = NULL;
static i2s_chan_handle_t s_rx_handle = NULL;
static const audio_codec_ctrl_if_t *s_ctrl_if = NULL;   /* ES8311 I2C 控制接口 (诊断用) */

/* ==================== 诊断 ==================== */
/* 诊断: 探测关键 I2C 器件, 缺失时才打 E (正常工作时保持静默) */
static void i2c_scan(i2c_master_bus_handle_t bus, const char *when)
{
    /* 关键器件: ES8311=0x18 (音频 codec), SC2336=0x30 (摄像头) */
    static const uint8_t required_addr[] = {0x18, 0x30};
    for (size_t i = 0; i < sizeof(required_addr); i++) {
        esp_err_t ret = i2c_master_probe(bus, required_addr[i], 20);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "I2C diag [%s]: device NOT found at 0x%02X (7bit)!", when, required_addr[i]);
        }
    }
}

int audio_board_init(void)
{
    if (s_play_dev && s_record_dev) {
        ESP_LOGW(TAG, "Audio board already initialized");
        return 0;
    }

    /* 1. 复用摄像头 SCCB 已有的 I2C 总线 (同一物理总线 SDA=7 SCL=8) */
    i2c_master_bus_handle_t i2c_bus = NULL;
    if (i2c_master_get_bus_handle(AUDIO_I2C_PORT, &i2c_bus) != ESP_OK || i2c_bus == NULL) {
        ESP_LOGE(TAG, "I2C bus port %d not found (camera SCCB must init first)", AUDIO_I2C_PORT);
        return -1;
    }

    /* 诊断: ES8311 通信前扫描总线 (期望看到 0x18=ES8311, 0x30=SC2336) */
    i2c_scan(i2c_bus, "before-i2s");

    /* 2. I2S 全双工通道 (STD 模式, 主时钟) */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(AUDIO_I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;   /* 对齐微雪 BSP: 自动清 DMA 残留 (RX 静音时无杂音) */
    if (i2s_new_channel(&chan_cfg, &s_tx_handle, &s_rx_handle) != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel failed");
        return -1;
    }
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(AUDIO_BITS, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = AUDIO_MCLK_PIN,
            .bclk = AUDIO_BCLK_PIN,
            .ws = AUDIO_WS_PIN,
            .dout = AUDIO_DOUT_PIN,
            .din = AUDIO_DIN_PIN,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    if (i2s_channel_init_std_mode(s_tx_handle, &std_cfg) != ESP_OK ||
        i2s_channel_init_std_mode(s_rx_handle, &std_cfg) != ESP_OK) {
        ESP_LOGE(TAG, "i2s init std mode failed");
        goto fail;
    }
    /* 先使能 I2S 时钟 (ES8311 寄存器配置可能依赖外部时钟) */
    i2s_channel_enable(s_tx_handle);
    i2s_channel_enable(s_rx_handle);
    ESP_LOGI(TAG, "I2S full-duplex: mclk=%d bclk=%d ws=%d din=%d dout=%d @%dHz",
             AUDIO_MCLK_PIN, AUDIO_BCLK_PIN, AUDIO_WS_PIN, AUDIO_DIN_PIN, AUDIO_DOUT_PIN,
             AUDIO_SAMPLE_RATE);

    /* 诊断: I2S 使能后再扫一次 (MCLK 是否影响 ES8311 I2C) */
    i2c_scan(i2c_bus, "after-i2s");

    /* 3. ES8311 codec (I2C 控制接口 + 全双工 codec) */
    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = AUDIO_I2C_PORT,
        .bus_handle = i2c_bus,
        .addr = ES8311_CODEC_DEFAULT_ADDR,      /* 0x30 (8bit) */
    };
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (ctrl_if == NULL) {
        ESP_LOGE(TAG, "audio_codec_new_i2c_ctrl failed");
        goto fail;
    }
    s_ctrl_if = ctrl_if;
    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = ctrl_if,
        .gpio_if = audio_codec_new_gpio(),  /* PA 控制需要 gpio_if */
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .pa_pin = 53,                       /* NS4150B CTRL (IO53, 高电平使能) */
        .pa_reverted = false,
        .use_mclk = true,                   /* 硬件接了 MCLK IO13 */
        .hw_gain = {                        /* 对齐微雪 BSP: 响度一致性 */
            .pa_voltage = 5.0,
            .codec_dac_voltage = 3.3,
        },
    };
    const audio_codec_if_t *codec_if = es8311_codec_new(&es8311_cfg);
    if (codec_if == NULL) {
        ESP_LOGE(TAG, "es8311_codec_new failed");
        goto fail;
    }

    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = AUDIO_I2S_PORT,
        .tx_handle = s_tx_handle,
        .rx_handle = s_rx_handle,
    };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);
    if (data_if == NULL) {
        ESP_LOGE(TAG, "audio_codec_new_i2s_data failed");
        goto fail;
    }

    /* 播放/录音分离 (官方建议: 同时播放+录音时 reuse_dev=false, 便于独立设采样率) */
    esp_codec_dev_cfg_t dev_cfg = {
        .codec_if = codec_if,
        .data_if = data_if,
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
    };
    s_play_dev = esp_codec_dev_new(&dev_cfg);
    if (s_play_dev == NULL) {
        ESP_LOGE(TAG, "create playback codec dev failed");
        goto fail;
    }
    dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_IN;
    s_record_dev = esp_codec_dev_new(&dev_cfg);
    if (s_record_dev == NULL) {
        ESP_LOGE(TAG, "create record codec dev failed");
        goto fail;
    }
    /* 默认音量/增益 (播放偏大; 麦克风增益 42dB = ES8311 最大, 之前 24dB 偏小) */
    esp_codec_dev_set_out_vol(s_play_dev, 90.0);
    esp_codec_dev_set_in_gain(s_record_dev, 42.0);

    ESP_LOGI(TAG, "ES8311 audio board ready (playback + record, 16kHz mono)");
    return 0;

fail:
    audio_board_deinit();
    return -1;
}

esp_codec_dev_handle_t audio_board_get_playback(void)
{
    return s_play_dev;
}

esp_codec_dev_handle_t audio_board_get_record(void)
{
    return s_record_dev;
}

int audio_board_reg_read(uint8_t reg, uint8_t *val)
{
    if (s_ctrl_if == NULL || s_ctrl_if->read_reg == NULL || val == NULL) {
        return -1;
    }
    return s_ctrl_if->read_reg(s_ctrl_if, reg, 1, val, 1);
}

int audio_board_reg_write(uint8_t reg, uint8_t val)
{
    if (s_ctrl_if == NULL || s_ctrl_if->write_reg == NULL) {
        return -1;
    }
    return s_ctrl_if->write_reg(s_ctrl_if, reg, 1, &val, 1);
}

void audio_board_deinit(void)
{
    if (s_play_dev) {
        esp_codec_dev_delete(s_play_dev);
        s_play_dev = NULL;
    }
    if (s_record_dev) {
        esp_codec_dev_delete(s_record_dev);
        s_record_dev = NULL;
    }
    if (s_tx_handle) {
        i2s_channel_disable(s_tx_handle);
        i2s_del_channel(s_tx_handle);
        s_tx_handle = NULL;
    }
    if (s_rx_handle) {
        i2s_channel_disable(s_rx_handle);
        i2s_del_channel(s_rx_handle);
        s_rx_handle = NULL;
    }
}
