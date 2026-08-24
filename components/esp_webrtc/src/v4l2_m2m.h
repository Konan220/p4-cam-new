/**
 * @file v4l2_m2m.h
 * @brief B 方案: V4L2 M2M H.264 硬件编码接口 (esp32p4_rtsp_demo 方式)
 *
 *   /dev/video0 (MIPI CSI raw) -> /dev/video11 (H.264 M2M) -> H.264 帧
 *
 * 编码参数 (QP/GOP/码率) 通过 V4L2 控件 (VIDIOC_S_EXT_CTRLS) 配置,
 * 这些宏是编译期默认值, 运行时可调用 v4l2_m2m_set_bitrate() 动态调码率.
 */
#ifndef V4L2_M2M_H
#define V4L2_M2M_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============ 编码参数 (编译期默认, 可调) ============ */
#define M2M_WIDTH   1920
#define M2M_HEIGHT  1080
#define M2M_FPS     25
#define M2M_BITRATE (2 * 1024 * 1024)   /* 编码器目标码率 (QP 限制优先, 实测 1080p 会超发) */
/* 画质档 (2026-08-17 提升): QP 26-36 (之前 30-40) 量化更精细 + GOP 30 (1.2s)
 * 帧间参考链更长 -> 静止/慢速场景画质明显提升 (同码率压缩效率更高).
 * ⚠️ GOP 大 -> 丢包后需等 IDR: 由"丢帧强制 IDR"机制兜底 (丢帧后 1s 内强制关键帧),
 * 恢复窗口仍 <=1s. 代价: 帧体积 +15~25% -> 复杂场景 fps 略降 (17->15), 简单场景 25->23. */
#define M2M_I_PERIOD 30
#define M2M_MIN_QP  26
#define M2M_MAX_QP  36

/**
 * @brief 打开 /dev/video0 + /dev/video11 并设置编码器控件.
 * @note  前提: esp_video_init() 已完成 (摄像头/ISP 就绪), 且
 *        CONFIG_ESP_VIDEO_ENABLE_HW_H264_VIDEO_DEVICE=y (/dev/video11 存在).
 * @return 0 成功; -1 失败
 */
int v4l2_m2m_init(void);

/**
 * @brief 配置流格式并 STREAMON (进入编码状态).
 * @return 0 成功; -1 失败
 */
int v4l2_m2m_start(void);

/**
 * @brief STREAMOFF 并释放所有资源 (close fd, munmap). 可再 init/start.
 */
void v4l2_m2m_stop(void);

/**
 * @brief 阻塞取一帧 H.264 (Annex B). 内部: raw DQBUF -> enc OUTPUT QBUF
 *        -> enc CAPTURE DQBUF(等硬件编码) -> raw QBUF -> enc OUTPUT DQBUF.
 * @param data 输出: H.264 帧数据指针 (内部 buffer, put_frame 前有效)
 * @param size 输出: 帧字节数
 * @param pts  输出: 时间戳 (us)
 * @return 0 成功; -1 失败
 */
int v4l2_m2m_get_frame(uint8_t **data, int *size, uint32_t *pts);

/**
 * @brief 归还 get_frame 拿到的编码输出 buffer (发送完必须调用, 否则编码器停).
 */
void v4l2_m2m_put_frame(void);

/**
 * @brief 动态设置码率 (V4L2_CID_MPEG_VIDEO_BITRATE).
 * @return 0 成功; -1 失败
 */
int v4l2_m2m_set_bitrate(int bps);

/**
 * @brief 强制下一帧为 IDR (I_PERIOD=1 持续 FORCE_IDR_MS 后自动恢复 M2M_I_PERIOD).
 *        浏览器新连接后立即调用 -> 首帧即关键帧, 无需等 GOP 边界.
 */
void v4l2_m2m_force_keyframe(void);

/**
 * @brief 快速出图模式开关 (on=true: I_PERIOD=1 每帧 IDR + MAX_QP 抬高缩小首帧体积).
 *        连接后开启, 直到首帧真正发出再关闭 -> 即使被 esp_peer agent 收尾期
 *        阻塞数秒, 阻塞解除后发出的第一帧也一定是小尺寸 IDR, 弱网/TURN 下快速出图。
 */
void v4l2_m2m_fast_start(bool on);

/**
 * @brief 设置编码器活跃状态（是否有人在观看）。
 *        on=true : 满速喂帧(25fps) + 队列满触发强制 IDR/自愈;
 *        on=false: 降低喂帧频率(空闲省电) + 抑制无意义的强制 IDR/自愈循环。
 *        连接成功时置 true，断开后置 false；置 true 时会清空积压僵尸帧。
 */
void v4l2_m2m_set_active(bool on);

#ifdef __cplusplus
}
#endif

#endif /* V4L2_M2M_H */
