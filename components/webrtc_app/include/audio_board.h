/**
 * @file audio_board.h
 * @brief WT9932P4-TINY 板级音频 (ES8311 + NS4150B PA + analog mic B4013AM422-42)
 *
 * 硬件连接:
 *   - I2C 控制: 复用摄像头 SCCB 总线 (port 0, SDA=7 SCL=8), 地址 0x30
 *   - I2S 全双工 (STD): MCLK=13, SCLK(BCLK)=12, LRCK(WS)=10,
 *     DOUT=9 (P4->ES8311 DSDIN/DAC), DIN=11 (ES8311 ASDOUT/ADC->P4) [微雪 ESP32-P4-WIFI6 引脚]
 *   - 功放: NS4150B (如受控请补 pa_pin)
 *
 * 采样率 16kHz / 单声道 / 16bit (与 WebRTC OPUS 匹配)
 */
#pragma once

#include "esp_codec_dev.h"

/**
 * 语音对讲总开关 (P4)
 *
 * 2026-10-16 产品决策: P4 不再使用语音对讲 (对讲/听音功能下线) → 置 0.
 *
 *   0 = 禁用: 不初始化 ES8311/I2S, 不建音频采集/播放管道 (media_sys),
 *       WebRTC audio_dir=NONE + 无音频编码器 → SDP 无音频轨道, 纯视频会话
 *       (App 端同步移除 对讲/静音 按钮, 见 v50_pro_profile.dart)
 *   1 = 启用: 双向对讲 SEND_RECV — mic -> OPUS -> 浏览器;
 *       浏览器 -> OPUS -> av_render 解码 -> I2S -> ES8311 -> NS4150B -> 喇叭
 *
 * 使用点: media_sys.c (audio_init/audio_deinit 及调用), webrtc_app.c (peer_cfg)
 */
#define P4_VOICE_TALK_ENABLE    0

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化 ES8311 编解码器 (I2C 复用已有 SCCB 总线 + 全双工 I2S)
 * @return 0 成功, 非 0 失败
 */
int audio_board_init(void);

/**
 * @brief 获取播放 (DAC -> NS4150B -> 喇叭) 设备
 */
esp_codec_dev_handle_t audio_board_get_playback(void);

/**
 * @brief 获取录音 (麦克风 -> ES8311 ADC) 设备
 */
esp_codec_dev_handle_t audio_board_get_record(void);

/**
 * @brief 反初始化音频板级 (释放 codec 设备与 I2S 通道)
 */
void audio_board_deinit(void);

/**
 * @brief 诊断: 直接读 ES8311 寄存器 (绕过 codec 驱动缓存)
 * @param reg 寄存器地址 (0x00-0xFF)
 * @param val 读出值
 * @return 0 成功
 */
int audio_board_reg_read(uint8_t reg, uint8_t *val);

/**
 * @brief 诊断: 直接写 ES8311 寄存器
 */
int audio_board_reg_write(uint8_t reg, uint8_t val);

#ifdef __cplusplus
}
#endif
