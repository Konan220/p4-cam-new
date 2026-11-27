/**
 * @file cos_upload.h
 * @brief COS 照片直传（拍照 → 请求临时密钥 → HTTPS 上传）
 *
 * 链路（2026-09-11）:
 *   拍照完成（无人观看 -> camera_capture 已保证）-> cos_upload_submit()
 *     → 无有效临时密钥/将过期: MQTT 上行 device/{no}/event {"type":"tempkey"}
 *     → 服务端(webhook)下发 device/{no}/cmd
 *        {tmpSecretId,tmpSecretKey,sessionToken,startTime,expiredTime,
 *         bucket,region,endpoint,prefix}
 *       → msg_handler.c 收到 type=tempkey 时调 cos_upload_on_tempkey()
 *     → q-sign-algorithm=sha1 签名（对齐官方 PHP SDK）-> HTTPS PUT 直传 COS
 *     → MQTT 上报 device/{no}/event {"type":"photo","event":"uploaded","key","url","size","scene"}
 *        （失败: {"type":"photo","event":"upload_failed","status":N,"scene"}）
 *
 * 说明:
 *   - 上传为异步任务（PSRAM 栈）+ 内部队列（深度 4）: 支持连拍多张依次上传
 *   - 数据内部拷贝到 PSRAM, 调用方可立即释放自己的缓冲
 *   - 签名时间窗用密钥自身有效期（startTime;expiredTime），不依赖设备时钟
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 初始化（main 调用一次）: 创建互斥锁/信号量 */
void cos_upload_init(void);

/**
 * @brief 处理服务端下发的临时密钥（msg_handler: type=tempkey 时调用）
 *
 * 校验 tmpSecretId/tmpSecretKey/sessionToken 必须存在; 内部保存并可唤醒等待中的上传任务。
 * @return true=已保存有效密钥
 */
bool cos_upload_on_tempkey(const cJSON *root);

/**
 * @brief 提交一张照片上传（异步入队, 内部拷贝数据; 与连拍配合, 依次上传）
 *
 * @param name 照片文件名（作为对象名, 如 photo_20260911_100515.jpg）
 * @param scene 场景标签："cat"=猫咪照片（默认）/ "bin"=便仓照片；随
 *              uploaded/upload_failed 事件透传给后端（供标注台/相册分流）
 * @return true=已入队; false=队列满/参数非法/内存不足
 */
bool cos_upload_submit(const char *name, const uint8_t *jpeg, size_t size,
                       const char *scene);

#ifdef __cplusplus
}
#endif
