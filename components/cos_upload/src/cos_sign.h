/**
 * @file cos_sign.h
 * @brief COS q-sign-algorithm=sha1 请求签名（严格对齐官方 PHP SDK Signature.php）
 *
 * 算法（qcloud/cos-sdk-v5 createAuthorization()）:
 *   - 参与签名的头: 字典序小写; content-type/host + 全部 x-cos-*（含 x-cos-security-token）;
 *     值 rawurlencode（RFC3986, 与 PHP rawurlencode 一致）
 *   - httpString = "{method}\n{path}\n\n{headers}\n"   （path 为未编码原始路径）
 *   - signKey   = hex(HMAC-SHA1(secretKey, signTime))
 *   - signature = hex(HMAC-SHA1(signKey(hex字符串作key), "sha1\n{signTime}\n{sha1(httpString)}\n"))
 *   - Authorization = q-sign-algorithm=sha1&q-ak=..&q-sign-time=..&q-key-time=..
 *                     &q-header-list=..&q-url-param-list=&q-signature=..
 *
 * host 侧与 hashlib 对拍验证（见 test/scripts）。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 生成 Authorization 头
 *
 * @param secret_id   SecretId（临时密钥的 tmpSecretId）
 * @param secret_key   SecretKey（临时密钥的 tmpSecretKey）
 * @param token        sessionToken; 传 "" 或 NULL 表示无临时密钥（x-cos-security-token 不参与签名）
 * @param method       HTTP 方法, 小写（"put"）
 * @param path         以 '/' 开头的对象路径（未编码）
 * @param content_type 内容类型（如 "image/jpeg"）
 * @param host         域名（不带 scheme, 如 "bucket.cos.region.myqcloud.com"）
 * @param sign_time    签名时间窗 "start;end"（unix 秒字符串）
 * @param auth_out     输出缓冲
 * @return true=成功
 */
bool cos_sign_build_authorization(const char *secret_id, const char *secret_key,
                                  const char *token,
                                  const char *method, const char *path,
                                  const char *content_type, const char *host,
                                  const char *sign_time,
                                  char *auth_out, size_t auth_cap);

#ifdef __cplusplus
}
#endif
