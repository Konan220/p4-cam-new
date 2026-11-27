/**
 * @file rtc_srtp.h
 * @brief SRTP/SRTCP (SRTP_AES128_CM_HMAC_SHA1_80) 封装
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct rtc_srtp rtc_srtp_t;

/**
 * @brief 创建 SRTP 双方向会话
 * @param client_key   浏览器 → 设备 的 16B 主密钥
 * @param client_salt  浏览器 → 设备 的 14B 盐
 * @param server_key   设备 → 浏览器 的 16B 主密钥
 * @param server_salt  设备 → 浏览器 的 14B 盐
 */
rtc_srtp_t *rtc_srtp_create(const uint8_t client_key[16], const uint8_t client_salt[14],
                            const uint8_t server_key[16], const uint8_t server_salt[14]);
void rtc_srtp_destroy(rtc_srtp_t *s);

int rtc_srtp_protect(rtc_srtp_t *s, const uint8_t *rtp, int len,
                     uint8_t *out, int cap, int *out_len);
int rtc_srtp_unprotect(rtc_srtp_t *s, const uint8_t *in, int len,
                       uint8_t *out, int cap, int *out_len);
int rtc_srtp_protect_rtcp(rtc_srtp_t *s, const uint8_t *rtcp, int len,
                          uint8_t *out, int cap, int *out_len);
int rtc_srtp_unprotect_rtcp(rtc_srtp_t *s, const uint8_t *in, int len,
                            uint8_t *out, int cap, int *out_len);

#ifdef __cplusplus
}
#endif
