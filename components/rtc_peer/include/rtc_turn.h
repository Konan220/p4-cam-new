/**
 * @file rtc_turn.h
 * @brief TURN (RFC 5766) 报文构造与解析
 *
 * 只负责协议编解码，socket/重传由会话层负责。
 * 采用长期凭证 (long-term credential) 认证:
 *   key = MD5(username ":" realm ":" password)
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* STUN/TURN 方法 */
#define RTC_TURN_MSG_ALLOCATE_REQ      0x0003
#define RTC_TURN_MSG_ALLOCATE_OK       0x0103
#define RTC_TURN_MSG_ALLOCATE_ERR      0x0113
#define RTC_TURN_MSG_REFRESH_REQ       0x0004
#define RTC_TURN_MSG_PERMISSION_REQ    0x0008
#define RTC_TURN_MSG_PERMISSION_OK     0x0108
#define RTC_TURN_MSG_CHBIND_REQ        0x0009
#define RTC_TURN_MSG_CHBIND_OK         0x0109
#define RTC_TURN_MSG_SEND_IND          0x0016
#define RTC_TURN_MSG_DATA_IND          0x0017

typedef struct {
    char     server[64];
    uint16_t port;
    char     username[64];
    char     password[64];
    char     realm[96];
    char     nonce[160];

    /* 解析结果 */
    char     relay_ip[46];
    uint16_t relay_port;
    char     mapped_ip[46];
    uint16_t mapped_port;
    uint32_t lifetime;
    int      error_code;
    char     error_reason[64];
} rtc_turn_ctx_t;

/** 构造 Allocate Request (首次, 无认证属性) */
int rtc_turn_allocate_request(const rtc_turn_ctx_t *c, uint8_t *buf, int cap, int *out_len);

/** 构造带认证的 Allocate Request (401 后重试) */
int rtc_turn_allocate_auth_request(const rtc_turn_ctx_t *c, uint8_t *buf, int cap, int *out_len);

/** 构造 Refresh Request (lifetime=0 释放) */
int rtc_turn_refresh_request(const rtc_turn_ctx_t *c, uint32_t lifetime,
                             uint8_t *buf, int cap, int *out_len);

/** 构造 CreatePermission Request */
int rtc_turn_create_permission_request(const rtc_turn_ctx_t *c, const char *peer_ip,
                                       uint8_t *buf, int cap, int *out_len);

/** 构造 ChannelBind Request */
int rtc_turn_channel_bind_request(const rtc_turn_ctx_t *c, const char *peer_ip, uint16_t peer_port,
                                  uint16_t channel, uint8_t *buf, int cap, int *out_len);

/** 构造 Send Indication (**不经** channel, 兼容模式) */
int rtc_turn_send_indication(const char *peer_ip, uint16_t peer_port,
                             const uint8_t *data, int len, uint8_t *buf, int cap, int *out_len);

/** 打包 ChannelData (RFC 5766 §11.4) */
int rtc_turn_channel_data(uint16_t channel, const uint8_t *data, int len,
                          uint8_t *buf, int cap, int *out_len);

/** 判断是否为 ChannelData 报文 (首字节 0x40..0x7F) */
int rtc_turn_is_channel_data(const uint8_t *buf, int len);

/** 解析 ChannelData 头: 返回载荷偏移, *channel 输出通道号 */
int rtc_turn_parse_channel_data(const uint8_t *buf, int len, uint16_t *channel, int *payload_off);

/**
 * @brief 解析 TURN/STUN 响应, 填充 relay/mapped/lifetime/realm/nonce/error
 * @return 消息类型 (>0), <0 失败
 */
int rtc_turn_parse(const uint8_t *buf, int len, rtc_turn_ctx_t *c);

/** 计算长期凭证密钥 (MD5), out 16 字节 */
int rtc_turn_long_term_key(const char *username, const char *realm, const char *password,
                           uint8_t out[16]);

/** 裸 MD5 (供自检) */
int rtc_turn_md5(const uint8_t *data, int len, uint8_t out[16]);

#ifdef __cplusplus
}
#endif
