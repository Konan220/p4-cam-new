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
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============ 编码参数 (编译期默认, 可调) ============ */
#define M2M_WIDTH   1920
#define M2M_HEIGHT  1080
/* 编码帧率: **运行时可变**, 限定 [M2M_FPS_MIN, M2M_FPS_MAX], 默认 20。
 * 采集侧固定 M2M_SRC_FPS(25), 编码目标低于采集时由抽帧累加器按比例丢帧
 * (抽掉的不做 cache 同步也不编码, 直接 QBUF), 长期比例精确。
 * 2026-12-12: 自动控制改成离散阶梯 {20, 18, 16, 15} (见 esp_webrtc.c fps_step):
 * 稳定链路固定 20, 正常波动 20->18->16, 大面积劣化才到 15。
 * 外部也可随时调 v4l2_m2m_set_fps() 手动改档 (可到 25), 超出范围会被夹回。 */
#define M2M_FPS_MIN     15
#define M2M_FPS_MAX     25
#define M2M_FPS_DEFAULT 20
/* 自动控制上限: ABR 只在 [MIN, AUTO_MAX] 内调节, 稳定时固定 20;
 * 22/25 只允许外部手动设置 (v4l2_m2m_set_fps)。 */
#define M2M_FPS_AUTO_MAX 20
/* 采集侧实际帧率 (SC2336 + ISP 输出)。抽帧比例的分母。 */
#define M2M_SRC_FPS 25
/* ⚠️ esp_video 2.3.0 的 h264 设备用 `.fps = h264_video->gop`
 * (esp_video_h264_device.c:204)，码控每帧预算 = BITRATE / GOP。
 * M2M_I_PERIOD=10 时若填 2M -> 每帧预算 26KB -> 25fps 实际可到 ~5M
 * （实测 26.3KB/帧、enobufs 偏高）。这里填 800k -> 800k/10 = 10KB/帧，
 * 25fps 实际 ≈2M，符合链路 2M 目标；分辨率/实际码率均不降低。 */
#define M2M_BITRATE (800 * 1024)
/* 画质档 (2026-08-17 提升, 2026-10-16 二次调整, 2026-10-26 三次调整): QP 26-48 + GOP 10 (400ms)
 * - M2M_MAX_QP 36→48: 上限即码控的调节余量, 1080p 压进低码率预算时 36 无余量
 *   -> 超发数倍 -> M2M 队列塞满整帧丢 + Wi-Fi TX 流控风暴;
 * - M2M_I_PERIOD 50→10 (2026-10-26 首帧延迟修复):
 *   ① esp_video 2.3.0 的 h264 设备把 `.fps = h264_video->gop`
 *      (esp_video_h264_device.c:204), 且 VIDIOC_S_PARM 未实现 -> 码控每帧预算
 *      = BITRATE/GOP。GOP=50 时按 50fps 预算, 实际只有 25fps -> 实测仅用掉
 *      一半码率 (5193B/帧 ≈ 1.04Mbps @2M 目标); GOP=10 后预算足够用满 2M。
 *   ② 预热的编码器与观看者连接时刻无关: GOP 越大, 连接后等下一个 IDR 越久
 *      (GOP=2s -> 最多 2s 黑屏)。GOP=10 -> 最多 400ms, 满足 P2P 首帧 ≤2s。
 *   ③ 丢包/重连恢复窗口从 2s 缩到 400ms。
 *   码率/分辨率均不降低 (目标码率仍 2M, 1080p 不变); IDR 频率上升的带宽开销
 *   由码控在 2M 预算内吸收。
 * ⚠️ 运行时改 I_PERIOD/BITRATE 在本驱动版本不生效 (只存值), 必须在 STREAMON 前设置。 */
#define M2M_I_PERIOD 10
#define M2M_MIN_QP  26
#define M2M_MAX_QP  48

/**
 * @brief 每帧原始帧钩子（如抓拍组件 camera_capture 复用视频帧）
 *
 * 在喂帧循环内、raw 缓冲归还前调用（帧指针仅回调期间有效, 回调内勿耗时/写 flash）;
 * 在 v4l2_m2m_start 之前注册。
 */
typedef void (*v4l2_m2m_frame_hook_t)(const uint8_t *yuv, size_t len);
void v4l2_m2m_set_frame_hook(v4l2_m2m_frame_hook_t hook);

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
 * @brief 等一帧编码输出就绪 (编码器推帧时立即唤醒)。
 * @param timeout_ms 超时毫秒数
 * @return true = 有新帧可取, false = 超时
 * @note ⚠️ 发送任务不能用固定 sleep 轮询: CONFIG_FREERTOS_HZ=100 时最小睡眠 10ms,
 *       等于给每帧额外叠加最多 10ms 的延迟抖动, Chrome 的 jitter buffer 会因此
 *       从 ~20ms 涨到 70ms+ 并频繁判冻结。要靠这个信号量做到「编码完立刻发」。
 */
bool v4l2_m2m_wait_frame(uint32_t timeout_ms);

/**
 * @brief 动态设置码率 (V4L2_CID_MPEG_VIDEO_BITRATE).
 * @note  esp_video 2.3.0 的运行时控件只存值不重配编码器, 单独调用不会生效;
 *        需要在会话开始时调用 v4l2_m2m_restart_session() 才会应用。
 * @return 0 成功; -1 失败
 */
int v4l2_m2m_set_bitrate(int bps);

/**
 * @brief 重启编码会话 (STREAMOFF -> 重新 init/start), 应用新码率并强制新会话首帧为 IDR。
 *
 * 观看者连接时调用: 预热的编码器 GOP 与连接时刻无关, 若刚好在 GOP 中间,
 * 浏览器要等下一个 IDR 才能解码 (GOP=2s -> 最多 2s 黑屏)。重启会话后
 * 编码器 frame_num=0, 第一帧必定是 IDR(带 SPS/PPS), 首帧延迟与 GOP 无关。
 *
 * @param bps 目标码率 (0 = 保持当前值)
 * @return 0 成功; -1 失败
 * @note  阻塞约 100~300ms, 必须在独立任务中调用, 不要放在 esp_peer 回调上下文。
 */
int v4l2_m2m_restart_session(int bps);

/** @brief 有观看者时因队列/池满丢帧的累计计数 (ABR 采样用, 文档 §12.1⑦) */
uint32_t v4l2_m2m_get_drop_active(void);

/** @brief 当前编码码率 bps (ABR 读取/回升判据) */
int v4l2_m2m_get_bitrate(void);

/**
 * @brief 运行时设置编码目标帧率 (抽帧比例随之改变).
 *
 * 帧率不再是编译期常量: 目标值夹在 [M2M_FPS_MIN(15), M2M_FPS_MAX(25)] 内,
 * 默认 M2M_FPS_DEFAULT(20)。实际采集仍固定 25fps, 编码侧按比例抽帧。
 * 直连 esp_h264 路径会同步更新编码器 fps (码控每帧预算 = bitrate/fps),
 * 所以降帧率换来的是每帧更多比特, 而不是总码率同比缩水。
 *
 * @param fps 目标帧率 (越界自动夹紧)
 * @return 实际生效的帧率
 * @note 改档要拿编码锁 (~36ms 单帧编码时间), 建议变更间隔 >= 10s。
 */
int v4l2_m2m_set_fps(int fps);

/** @brief 当前编码目标帧率 (15~25, 默认 20)。 */
int v4l2_m2m_get_fps(void);

/**
 * @brief 自动控制改档 (ABR 专用): 限定 [M2M_FPS_MIN, M2M_FPS_AUTO_MAX]。
 *        手动模式下调用无效 (返回当前值), 保证外部设置优先。
 */
int v4l2_m2m_set_fps_auto(int fps);

/** @brief 当前是否处于手动帧率模式 (外部调用过 v4l2_m2m_set_fps)。 */
bool v4l2_m2m_fps_is_manual(void);

/** @brief 清除手动模式 (恢复自动控制; 新会话/外部显式请求时用)。 */
void v4l2_m2m_fps_clear_manual(void);

/** @brief 帧率变更通知 (内部钩子: 直连路径覆盖它同步 esp_h264 的 fps)。 */
void v4l2_m2m_fps_changed(int fps);

/** @brief 编码器错误累计 (frame_done 超时/其他), ABR 用于 FAULT 门控。 */
uint32_t v4l2_m2m_get_enc_err_count(void);

/** @brief 主动抽帧累计 (fps 对齐), 不属于压力信号。 */
uint32_t v4l2_m2m_get_drop_fps(void);

/** @brief 发送池耗尽丢帧累计 (背压信号)。 */
uint32_t v4l2_m2m_get_drop_pool(void);

/** @brief 发送队列满丢帧累计 (背压信号)。 */
uint32_t v4l2_m2m_get_drop_queue(void);

/** @brief 单帧超过缓冲区被丢弃/截断累计 (编码超发信号)。 */
uint32_t v4l2_m2m_get_drop_big(void);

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
 *        on=true : 满速喂帧(采集 25fps) + 队列满触发强制 IDR/自愈;
 *        on=false: 降低喂帧频率(空闲省电) + 抑制无意义的强制 IDR/自愈循环。
 *        连接成功时置 true，断开后置 false；置 true 时会清空积压僵尸帧。
 */
void v4l2_m2m_set_active(bool on);

/**
 * @brief 当前是否有观看者（WebRTC peer 已连接）。
 *
 * 以 CONNECTED/DISCONNECTED 状态为准：连接成功置 true, 断开置 false,
 * 开机未连接过为 false（与内部喂帧频率开关 s_active 的初值不同, 专供
 * 业务侧"观看中让路"判断, 如抓拍丢弃）。
 */
bool v4l2_m2m_has_viewer(void);

#ifdef __cplusplus
}
#endif

#endif /* V4L2_M2M_H */
