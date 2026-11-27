/**
 * @file camera_capture.h
 * @brief 抓拍组件: 从视频流取一帧 → 硬件 JPEG 编码 (/dev/video10) → MQTT 回传/上报
 *
 * 用途: CH32 拍照请求（如清洁延时前抓拍）→ P4 把当前视频帧编码为 JPEG。
 * 行为: 请求到达时若有人在观看视频（WebRTC 已连接）→ **直接丢弃请求**（不抓拍）:
 *       抓拍帧编码 ~50ms 会占用视频链路; 无人观看时才抓拍。
 * 产出: MQTT 事件上报（{"type":"photo","event":"captured",...,"scene":"cat|bin"}）
 *       + 分片回传 device/{no}/photo（网页重组显示）——
 *       不留存本地; 图片经 cos_upload 上传 COS（随 uploaded 事件透传 scene）。
 * 数据源复用 v4l2_m2m 喂帧循环的原始帧（零拷贝 USERPTR, 经 esp_webrtc 的帧钩子）,
 * 与 H.264 编码并行, 不另开采集路径、不影响 WebRTC 推流（仅抓拍帧 ~50ms 内丢 1-2 帧）。
 *
 * 前提: CONFIG_ESP_VIDEO_ENABLE_HW_JPEG_ENC_VIDEO_DEVICE=y → /dev/video10 存在。
 *       (esp_video_init 默认 ALL flags 会创建该设备; 设备懒初始化: 首次抓拍时 open)
 *
 * 用法:
 *   camera_capture_init();              // main 调用一次（帧钩子 + 默认回传/上报消费端）
 *   camera_capture_request();           // 请求抓拍一张（任意任务可调）
 *   camera_capture_set_callback(cb);    // 可选: 覆盖默认消费端（自定义处理 JPEG）
 */
#ifndef CAMERA_CAPTURE_H
#define CAMERA_CAPTURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 抓拍完成回调（在 m2m 喂帧任务上下文执行, 勿做耗时操作/写 flash）
 *
 * @param jpeg JPEG 数据（仅回调期间有效! 回调内需立即拷贝或转交）
 * @param size JPEG 字节数
 */
typedef void (*camera_capture_cb_t)(const uint8_t *jpeg, size_t size);

/**
 * @brief 初始化（main 调用一次）: 向 esp_webrtc 注册视频帧钩子
 */
void camera_capture_init(void);

/**
 * @brief 注册抓拍结果回调（使用前注册一次即可）
 */
void camera_capture_set_callback(camera_capture_cb_t cb);

/**
 * @brief 请求抓拍一张（下一帧视频帧编码为 JPEG）
 *
 * 线程安全（任意任务可调用）。观看中（WebRTC 已连接）直接丢弃, 不抓拍。
 * @return true=已受理排队; false=观看中/排队已满（最多 2 张）或设备不可用
 */
bool camera_capture_request(void);

/**
 * @brief 连拍：无人观看时抓 count 张, 间隔 interval_ms（每张取当时最新帧）
 *
 * 首张立即（下一帧）, 之后每 interval_ms 抓一张（对齐帧边界, 略有抖动 ±40ms）。
 * 中途出现观看者 / 设备异常 → 中止剩余张数。结果逐张经回调产出。
 * 场景标签固定 "cat"；便仓等场景用 camera_capture_burst_scene()。
 * @return true=已受理; false=观看中/参数非法
 */
bool camera_capture_burst(int count, uint32_t interval_ms);

/**
 * @brief 连拍（带场景标签）
 *
 * @param scene 场景标签："cat"=猫咪照片（默认）/ "bin"=便仓照片（倾倒位抓拍）
 *              会随 photo/uploaded 上报的 scene 字段透传给后端, 供标注台分流。
 * @note 标签按作业入队时拷贝, 抓拍过程中通过 camera_capture_current_scene()
 *       读取；连拍途中插入其它场景请求不会污染已入队作业。
 * @return true=已受理; false=观看中/参数非法
 */
bool camera_capture_burst_scene(int count, uint32_t interval_ms, const char *scene);

/**
 * @brief 取当前正在抓拍的场景标签（抓拍回调上下文调用，默认 "cat"）
 *
 * 供 photo_store 等回调实现组装上报 JSON。
 */
const char *camera_capture_current_scene(void);

/**
 * @brief 帧钩子实现 — 由 v4l2_m2m 喂帧任务经钩子调用, 外部勿直接调用
 *
 * @param yuv 当前原始帧指针（OUEV YUV420, 来自 /dev/video0）
 * @param len 原始帧长度
 */
void camera_capture_on_frame(const uint8_t *yuv, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* CAMERA_CAPTURE_H */
