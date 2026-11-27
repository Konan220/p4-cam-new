/**
 * @file rtc_stun.c
 * @brief STUN Binding Request/Response (RFC 5389) 最小实现
 */
#include <string.h>
#include <stdint.h>
#include "rtc_peer.h"

#define STUN_MAGIC        0x2112A442u
#define STUN_BIND_REQ     0x0001
#define STUN_BIND_SUCCESS 0x0101
#define ATTR_MAPPED       0x0001
#define ATTR_XOR_MAPPED   0x0020

static inline uint16_t rd_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static inline uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

int rtc_stun_build_binding_request(uint8_t *buf, int cap, const uint8_t tid[12])
{
    if (buf == NULL || tid == NULL || cap < 20) {
        return -1;
    }
    buf[0] = (uint8_t)(STUN_BIND_REQ >> 8);
    buf[1] = (uint8_t)STUN_BIND_REQ;
    buf[2] = 0;
    buf[3] = 0; /* length = 0 */
    buf[4] = (uint8_t)(STUN_MAGIC >> 24);
    buf[5] = (uint8_t)(STUN_MAGIC >> 16);
    buf[6] = (uint8_t)(STUN_MAGIC >> 8);
    buf[7] = (uint8_t)STUN_MAGIC;
    memcpy(buf + 8, tid, 12);
    return 20;
}

int rtc_stun_parse_binding_response(const uint8_t *buf, int len,
                                    uint8_t ip[4], uint16_t *port)
{
    if (buf == NULL || len < 20 || ip == NULL || port == NULL) {
        return -1;
    }
    if (rd_be16(buf) != STUN_BIND_SUCCESS) {
        return -2;
    }
    if (rd_be32(buf + 4) != STUN_MAGIC) {
        return -3;
    }
    int msg_len = rd_be16(buf + 2);
    if (msg_len + 20 > len) {
        return -4;
    }
    int off = 20;
    while (off + 4 <= 20 + msg_len) {
        uint16_t type = rd_be16(buf + off);
        uint16_t alen = rd_be16(buf + off + 2);
        int vlen = (alen + 3) & ~3; /* 4 字节对齐 */
        if (off + 4 + vlen > 20 + msg_len) {
            break;
        }
        const uint8_t *v = buf + off + 4;
        if ((type == ATTR_XOR_MAPPED || type == ATTR_MAPPED) && alen >= 8 && v[1] == 0x01) {
            uint16_t p = rd_be16(v + 2);
            uint32_t a = rd_be32(v + 4);
            if (type == ATTR_XOR_MAPPED) {
                p ^= (uint16_t)(STUN_MAGIC >> 16);
                a ^= STUN_MAGIC;
            }
            ip[0] = (uint8_t)(a >> 24);
            ip[1] = (uint8_t)(a >> 16);
            ip[2] = (uint8_t)(a >> 8);
            ip[3] = (uint8_t)a;
            *port = p;
            return 0;
        }
        off += 4 + vlen;
    }
    return -5;
}

int rtc_stun_is_stun(const uint8_t *buf, int len)
{
    if (buf == NULL || len < 20) {
        return 0;
    }
    if ((buf[0] & 0xC0) != 0x00) {
        return 0;   /* 前两 bit 非 00: 不是 STUN (可能是 DTLS/RTP) */
    }
    return rd_be32(buf + 4) == STUN_MAGIC ? 1 : 0;
}

int rtc_stun_msg_type(const uint8_t *buf, int len, uint16_t *msg_type, const uint8_t **tid)
{
    if (!rtc_stun_is_stun(buf, len)) {
        return -1;
    }
    if (msg_type) {
        *msg_type = rd_be16(buf);
    }
    if (tid) {
        *tid = buf + 8;
    }
    return 0;
}

int rtc_stun_find_attr(const uint8_t *buf, int len, uint16_t type,
                       const uint8_t **val, uint16_t *vlen)
{
    if (!rtc_stun_is_stun(buf, len)) {
        return -1;
    }
    int msg_len = rd_be16(buf + 2);
    if (msg_len + 20 > len) {
        return -2;
    }
    int off = 20;
    int end = 20 + msg_len;
    while (off + 4 <= end) {
        uint16_t t = rd_be16(buf + off);
        uint16_t alen = rd_be16(buf + off + 2);
        int padded = (alen + 3) & ~3;
        if (off + 4 + padded > end) {
            return -3;
        }
        if (t == type) {
            if (val) {
                *val = buf + off + 4;
            }
            if (vlen) {
                *vlen = alen;
            }
            return 0;
        }
        off += 4 + padded;
    }
    return -4;
}

int rtc_stun_parse_xor_addr(const uint8_t *v, uint16_t vlen, uint8_t ip[4], uint16_t *port)
{
    if (v == NULL || vlen < 8 || ip == NULL || port == NULL || v[1] != 0x01) {
        return -1;
    }
    uint16_t p = rd_be16(v + 2) ^ (uint16_t)(STUN_MAGIC >> 16);
    uint32_t a = rd_be32(v + 4) ^ STUN_MAGIC;
    ip[0] = (uint8_t)(a >> 24);
    ip[1] = (uint8_t)(a >> 16);
    ip[2] = (uint8_t)(a >> 8);
    ip[3] = (uint8_t)a;
    *port = p;
    return 0;
}
