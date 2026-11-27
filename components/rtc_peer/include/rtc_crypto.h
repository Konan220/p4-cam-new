/**
 * @file rtc_crypto.h
 * @brief rtc_peer 加密原语封装 (PSA Crypto)
 *
 * IDF 6.1 / mbedTLS 4.x 只对外暴露 PSA 接口，故统一走 PSA。
 */
#pragma once

#include <stdint.h>
#include "psa/crypto.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 懒初始化 PSA (幂等, 线程安全) */
int rtc_crypto_ready(void);

/** SHA-256 一次性 */
int rtc_sha256(const uint8_t *data, int len, uint8_t out[32]);

/** 运行中的 SHA-256 */
typedef struct {
    psa_hash_operation_t op;
    int started;
} rtc_sha256_ctx_t;

int rtc_sha256_start(rtc_sha256_ctx_t *c);
int rtc_sha256_update(rtc_sha256_ctx_t *c, const uint8_t *data, int len);
/** 复制上下文并取摘要 (不破坏运行中的上下文) */
int rtc_sha256_peek(const rtc_sha256_ctx_t *c, uint8_t out[32]);
void rtc_sha256_abort(rtc_sha256_ctx_t *c);

/** HMAC-SHA256 (一次性, key 任意长度) */
int rtc_hmac_sha256(const uint8_t *key, int key_len,
                    const uint8_t *data, int len, uint8_t out[32]);

/** TLS 1.2 PRF (SHA-256) */
int rtc_prf_sha256(const uint8_t *secret, int secret_len, const char *label,
                   const uint8_t *seed, int seed_len, uint8_t *out, int out_len);

/** 生成 P-256 ECDHE 密钥对, 输出未压缩公钥 (65B) */
int rtc_ecdh_p256_generate(mbedtls_svc_key_id_t *key, uint8_t pub[65]);

/** 与对端公钥做 ECDH, 输出 32B 共享密钥 */
int rtc_ecdh_p256_agree(mbedtls_svc_key_id_t key, const uint8_t peer_pub[65], uint8_t secret[32]);

/** 销毁密钥 */
void rtc_key_destroy(mbedtls_svc_key_id_t key);

/** 导入 ECDSA P-256 私钥 (32B 裸标量), 用于签名 */
int rtc_ecdsa_p256_import(const uint8_t raw[32], mbedtls_svc_key_id_t *key);

/** ECDSA-P256-SHA256 签名 (输入 32B 摘要, 输出 DER 编码签名) */
int rtc_ecdsa_p256_sign(mbedtls_svc_key_id_t key, const uint8_t hash[32],
                        uint8_t *sig, int cap, int *sig_len);

/** 导入 AES-128 密钥 (GCM 用) */
int rtc_aes128_import(const uint8_t key[16], mbedtls_svc_key_id_t *out);

/** AES-128-GCM 加密 (tag 附加在密文尾部) */
int rtc_aes128_gcm_encrypt(mbedtls_svc_key_id_t key, const uint8_t nonce[12],
                           const uint8_t *aad, int aad_len,
                           const uint8_t *pt, int pt_len,
                           uint8_t *out, int cap, int *out_len);

/** AES-128-GCM 解密 (输入密文||tag) */
int rtc_aes128_gcm_decrypt(mbedtls_svc_key_id_t key, const uint8_t nonce[12],
                           const uint8_t *aad, int aad_len,
                           const uint8_t *ct, int ct_len,
                           uint8_t *out, int cap, int *out_len);

/** 最近一次失败的 PSA 状态码 (诊断用) */
int rtc_crypto_last_status(void);
void rtc_crypto_set_last_status(int st);

#ifdef __cplusplus
}
#endif
