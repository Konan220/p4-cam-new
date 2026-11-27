/**
 * @file rtc_dtls.h
 * @brief DTLS 1.2 server + DTLS-SRTP (RFC 5764) —— 基于 mbedTLS 内置 DTLS-SRTP
 *
 * mbedTLS 负责记录层/握手/重传/证书; 本模块负责:
 *   - 自签名证书装载与指纹计算
 *   - 非阻塞 BIO (输入/输出数据报队列)
 *   - 通过 export-keys 回调派生 SRTP 主密钥并创建双向 SRTP 会话
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "rtc_srtp.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RTC_DTLS_MTU        1200
#define RTC_DTLS_DGRAM_MAX  1400

typedef enum {
    RTC_DTLS_STATE_IDLE = 0,
    RTC_DTLS_STATE_HANDSHAKE,
    RTC_DTLS_STATE_CONNECTED,
    RTC_DTLS_STATE_FAILED,
} rtc_dtls_state_t;

typedef struct rtc_dtls rtc_dtls_t;

rtc_dtls_t *rtc_dtls_create(void);
void rtc_dtls_destroy(rtc_dtls_t *d);

/** 装载证书/私钥, 建立 mbedTLS DTLS server 上下文 */
int rtc_dtls_init(rtc_dtls_t *d);

/** 本地证书 sha-256 指纹 (AA:BB:...), 用于 SDP a=fingerprint */
const char *rtc_dtls_local_fingerprint(rtc_dtls_t *d);

rtc_dtls_state_t rtc_dtls_state(rtc_dtls_t *d);
bool rtc_dtls_connected(rtc_dtls_t *d);

/** 喂入收到的数据报, 推进握手 (不阻塞) */
int rtc_dtls_feed(rtc_dtls_t *d, const uint8_t *in, int len);

/** 取一个待发数据报; 返回 1 有数据, 0 无 */
int rtc_dtls_poll_out(rtc_dtls_t *d, uint8_t *buf, int cap, int *out_len);

/** 周期性驱动 (超时重传); 应每 50~200ms 调用一次 */
int rtc_dtls_tick(rtc_dtls_t *d);

/** 握手完成后的 SRTP 双向会话 (未完成返回 NULL) */
rtc_srtp_t *rtc_dtls_srtp(rtc_dtls_t *d);

/** 自检: SHA-256/HMAC/ECDH/ECDSA/AES-GCM/PRF/证书 */
int rtc_dtls_selftest(void);

/** 自检失败时的分项返回值 */
const char *rtc_dtls_selftest_error(void);

/** 诊断 */
void rtc_dtls_get_stats(rtc_dtls_t *d, uint32_t *hs_ok, uint32_t *hs_fail,
                        uint32_t *rx_dgram, uint32_t *tx_dgram);

/** 最近一次握手失败原因 */
const char *rtc_dtls_last_error(rtc_dtls_t *d);

/** 协商后的 SRTP protection profile (0 = 未协商) */
uint16_t rtc_dtls_srtp_profile(rtc_dtls_t *d);

#ifdef __cplusplus
}
#endif
