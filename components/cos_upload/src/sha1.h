/**
 * @file sha1.h
 * @brief 自包含 SHA-1 / HMAC-SHA1（COS q-sign-algorithm=sha1 签名专用）
 *
 * 说明: IDF v6 的 mbedTLS 4.x 已移除旧 MD 层接口（mbedtls_md/sha1），
 *       PSA 面向该场景过于重; 这里用一份小型实现, 已在 host 侧与
 *       hashlib/openssl 对拍验证（RFC3174 / RFC2202 测试向量全过）。
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** SHA-1 摘要（out 20 字节） */
void sha1_digest(const uint8_t *data, size_t len, uint8_t out[20]);

/** HMAC-SHA1（RFC2104, out 20 字节） */
void hmac_sha1_digest(const uint8_t *key, size_t key_len,
                      const uint8_t *data, size_t data_len, uint8_t out[20]);

/** SHA-1 摘要（小写 hex, out 需 41 字节含 '\0'） */
void sha1_hex(const uint8_t *data, size_t len, char out[41]);

/** HMAC-SHA1（小写 hex, out 需 41 字节含 '\0'）——等价 PHP hash_hmac('sha1',...) */
void hmac_sha1_hex(const uint8_t *key, size_t key_len,
                   const uint8_t *data, size_t data_len, char out[41]);

#ifdef __cplusplus
}
#endif
