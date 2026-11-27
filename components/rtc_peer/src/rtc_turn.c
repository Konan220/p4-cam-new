/**
 * @file rtc_turn.c
 * @brief TURN (RFC 5766) 报文编解码 + 内置 MD5/HMAC-SHA1
 *
 * 说明: 为保证与 STUN 一致且不依赖 mbedtls 版本差异，
 *       本文件自带 MD5 与 HMAC-SHA1 实现。
 */
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include "esp_log.h"
#include "esp_random.h"
#include "rtc_peer.h"
#include "rtc_turn.h"

#define TAG "RTC_TURN"

#define STUN_MAGIC 0x2112A442u

#define ATTR_MAPPED          0x0001
#define ATTR_USERNAME        0x0006
#define ATTR_MI              0x0008
#define ATTR_ERROR_CODE      0x0009
#define ATTR_CHANNEL_NUM     0x000C
#define ATTR_LIFETIME        0x000D
#define ATTR_XOR_PEER        0x0012
#define ATTR_DATA            0x0013
#define ATTR_REALM           0x0014
#define ATTR_NONCE           0x0015
#define ATTR_XOR_RELAYED     0x0016
#define ATTR_REQ_TRANSPORT   0x0019
#define ATTR_XOR_MAPPED      0x0020
#define ATTR_SOFTWARE        0x8022
#define ATTR_FINGERPRINT     0x8028

#define TURN_TRANSPORT_UDP   17

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static inline uint32_t rd32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* ============================== MD5 ============================== */

typedef struct {
    uint32_t a, b, c, d;
    uint64_t len;
    uint8_t  buf[64];
    int      idx;
} md5_ctx_t;

static inline uint32_t rl32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

static void md5_block(md5_ctx_t *ct, const uint8_t *p)
{
    static const uint32_t K[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au,
        0xa8304613u, 0xfd469501u, 0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
        0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u, 0xf61e2562u, 0xc040b340u,
        0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
        0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u,
        0x676f02d9u, 0x8d2a4c8au, 0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
        0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u, 0x289b7ec6u, 0xeaa127fau,
        0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
        0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u,
        0xffeff47du, 0x85845dd1u, 0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
        0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u,
    };
    static const int S[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
    };
    uint32_t M[16];
    for (int i = 0; i < 16; i++) {
        M[i] = (uint32_t)p[i * 4] | ((uint32_t)p[i * 4 + 1] << 8) |
               ((uint32_t)p[i * 4 + 2] << 16) | ((uint32_t)p[i * 4 + 3] << 24);
    }
    uint32_t A = ct->a, B = ct->b, C = ct->c, D = ct->d;
    for (int i = 0; i < 64; i++) {
        uint32_t F;
        int g;
        if (i < 16)      { F = (B & C) | (~B & D);        g = i; }
        else if (i < 32) { F = (D & B) | (~D & C);        g = (5 * i + 1) & 15; }
        else if (i < 48) { F = B ^ C ^ D;                 g = (3 * i + 5) & 15; }
        else             { F = C ^ (B | ~D);              g = (7 * i) & 15; }
        uint32_t tmp = D;
        D = C;
        C = B;
        B = B + rl32(A + F + K[i] + M[g], S[i]);
        A = tmp;
    }
    ct->a += A; ct->b += B; ct->c += C; ct->d += D;
}

static void md5_init(md5_ctx_t *c)
{
    c->a = 0x67452301u; c->b = 0xefcdab89u; c->c = 0x98badcfeu; c->d = 0x10325476u;
    c->len = 0;
    c->idx = 0;
}

static void md5_update(md5_ctx_t *c, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        c->buf[c->idx++] = data[i];
        c->len += 8;
        if (c->idx == 64) {
            md5_block(c, c->buf);
            c->idx = 0;
        }
    }
}

static void md5_final(md5_ctx_t *c, uint8_t out[16])
{
    uint64_t bits = c->len;
    uint8_t pad = 0x80;
    md5_update(c, &pad, 1);
    uint8_t z = 0;
    while (c->idx != 56) {
        md5_update(c, &z, 1);
    }
    uint8_t lb[8];
    for (int i = 0; i < 8; i++) {
        lb[i] = (uint8_t)(bits >> (8 * i));
    }
    c->len += 64;
    md5_update(c, lb, 8);
    uint32_t h[4] = {c->a, c->b, c->c, c->d};
    for (int i = 0; i < 4; i++) {
        out[i * 4] = (uint8_t)h[i];
        out[i * 4 + 1] = (uint8_t)(h[i] >> 8);
        out[i * 4 + 2] = (uint8_t)(h[i] >> 16);
        out[i * 4 + 3] = (uint8_t)(h[i] >> 24);
    }
}

int rtc_turn_long_term_key(const char *username, const char *realm, const char *password,
                           uint8_t out[16])
{
    if (username == NULL || realm == NULL || password == NULL || out == NULL) {
        return -1;
    }
    char tmp[256];
    int n = snprintf(tmp, sizeof(tmp), "%s:%s:%s", username, realm, password);
    if (n < 0 || n >= (int)sizeof(tmp)) {
        return -1;
    }
    md5_ctx_t c;
    md5_init(&c);
    md5_update(&c, (const uint8_t *)tmp, (size_t)n);
    md5_final(&c, out);
    return 0;
}

int rtc_turn_md5(const uint8_t *data, int len, uint8_t out[16])
{
    if (out == NULL || (data == NULL && len > 0)) {
        return -1;
    }
    md5_ctx_t c;
    md5_init(&c);
    if (len > 0) {
        md5_update(&c, data, (size_t)len);
    }
    md5_final(&c, out);
    return 0;
}

/* ============================== 属性 ============================== */

static int add_attr(uint8_t *buf, int cap, int *off, uint16_t type, const void *val, uint16_t len)
{
    int padded = (len + 3) & ~3;
    if (*off + 4 + padded > cap) {
        return -1;
    }
    wr16(buf + *off, type);
    wr16(buf + *off + 2, len);
    if (len && val) {
        memcpy(buf + *off + 4, val, len);
    }
    if (padded > len) {
        memset(buf + *off + 4 + len, 0, padded - len);
    }
    *off += 4 + padded;
    return 0;
}

static uint32_t crc32_ieee(const uint8_t *data, int len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (int i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1)));
        }
    }
    return ~crc;
}

/* 用 long-term key (作为 HMAC key) 计算 MESSAGE-INTEGRITY */
static int hmac_sha1_raw(const uint8_t *key, int key_len,
                         const uint8_t *data, int len, uint8_t out[20]);

/* 在 off 处写入 MESSAGE-INTEGRITY + FINGERPRINT 并收尾 */
static int finish_with_auth(uint8_t *buf, int cap, int *off, const uint8_t *key, int key_len)
{
    int mi_off = *off;
    wr16(buf + 2, (uint16_t)(mi_off + 24 - 20));
    uint8_t mac[20];
    if (hmac_sha1_raw(key, key_len, buf, mi_off, mac) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, off, ATTR_MI, mac, 20) != 0) {
        return -1;
    }
    int fp_off = *off;
    wr16(buf + 2, (uint16_t)(fp_off + 8 - 20));
    uint32_t fp = crc32_ieee(buf, fp_off) ^ 0x5354554Eu;
    uint8_t fpv[4];
    wr32(fpv, fp);
    if (add_attr(buf, cap, off, ATTR_FINGERPRINT, fpv, 4) != 0) {
        return -1;
    }
    wr16(buf + 2, (uint16_t)(*off - 20));
    return 0;
}

/* ---- HMAC-SHA1 (复用 rtc_ice.c 同款实现, 此处独立一份) ---- */
typedef struct {
    uint32_t h[5];
    uint64_t len;
    uint8_t  buf[64];
    int      idx;
} sha1_ctx_t;

static inline uint32_t rol32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

static void sha1_block(sha1_ctx_t *c, const uint8_t *p)
{
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | p[i * 4 + 3];
    }
    for (int i = 16; i < 80; i++) {
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b & cc) | (~b & d);            k = 0x5A827999u; }
        else if (i < 40) { f = b ^ cc ^ d;                     k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & cc) | (b & d) | (cc & d);  k = 0x8F1BBCDCu; }
        else             { f = b ^ cc ^ d;                     k = 0xCA62C1D6u; }
        uint32_t t = rol32(a, 5) + f + e + k + w[i];
        e = d; d = cc; cc = rol32(b, 30); b = a; a = t;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e;
}

static void sha1_init(sha1_ctx_t *c)
{
    c->h[0] = 0x67452301u; c->h[1] = 0xEFCDAB89u; c->h[2] = 0x98BADCFEu;
    c->h[3] = 0x10325476u; c->h[4] = 0xC3D2E1F0u;
    c->len = 0; c->idx = 0;
}

static void sha1_update(sha1_ctx_t *c, const uint8_t *data, int len)
{
    for (int i = 0; i < len; i++) {
        c->buf[c->idx++] = data[i];
        c->len += 8;
        if (c->idx == 64) {
            sha1_block(c, c->buf);
            c->idx = 0;
        }
    }
}

static void sha1_final(sha1_ctx_t *c, uint8_t out[20])
{
    uint64_t bits = c->len;
    uint8_t pad = 0x80;
    sha1_update(c, &pad, 1);
    uint8_t z = 0;
    while (c->idx != 56) {
        sha1_update(c, &z, 1);
    }
    uint8_t lb[8];
    for (int i = 0; i < 8; i++) {
        lb[i] = (uint8_t)(bits >> (56 - i * 8));
    }
    c->len += 64;
    sha1_update(c, lb, 8);
    for (int i = 0; i < 5; i++) {
        out[i * 4] = (uint8_t)(c->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)c->h[i];
    }
}

static int hmac_sha1_raw(const uint8_t *key, int key_len,
                         const uint8_t *data, int len, uint8_t out[20])
{
    uint8_t k[64] = {0};
    if (key_len > 64) {
        sha1_ctx_t hc;
        sha1_init(&hc);
        sha1_update(&hc, key, key_len);
        sha1_final(&hc, k);
    } else {
        memcpy(k, key, (size_t)key_len);
    }
    uint8_t ipad[64], opad[64], inner[20];
    for (int i = 0; i < 64; i++) {
        ipad[i] = (uint8_t)(k[i] ^ 0x36);
        opad[i] = (uint8_t)(k[i] ^ 0x5C);
    }
    sha1_ctx_t c;
    sha1_init(&c);
    sha1_update(&c, ipad, 64);
    sha1_update(&c, data, len);
    sha1_final(&c, inner);
    sha1_init(&c);
    sha1_update(&c, opad, 64);
    sha1_update(&c, inner, 20);
    sha1_final(&c, out);
    return 0;
}

/* ---- 报文头 ---- */

static void msg_header(uint8_t *buf, uint16_t type, const uint8_t tid[12])
{
    memset(buf, 0, 20);
    wr16(buf, type);
    wr32(buf + 4, STUN_MAGIC);
    memcpy(buf + 8, tid, 12);
}

static void gen_tid(uint8_t tid[12])
{
    for (int i = 0; i < 12; i++) {
        tid[i] = (uint8_t)esp_random();
    }
}

static void put_xor_addr(uint8_t out[8], const char *ip, uint16_t port)
{
    unsigned a = 0, b = 0, c = 0, d = 0;
    sscanf(ip, "%u.%u.%u.%u", &a, &b, &c, &d);
    out[0] = 0x00;
    out[1] = 0x01;
    wr16(out + 2, (uint16_t)(port ^ (uint16_t)(STUN_MAGIC >> 16)));
    uint32_t xa = (((uint32_t)(uint8_t)a << 24) | ((uint32_t)(uint8_t)b << 16) |
                   ((uint32_t)(uint8_t)c << 8) | (uint8_t)d) ^ STUN_MAGIC;
    wr32(out + 4, xa);
}

/* ============================== 报文构造 ============================== */

int rtc_turn_allocate_request(const rtc_turn_ctx_t *c, uint8_t *buf, int cap, int *out_len)
{
    if (c == NULL || buf == NULL || cap < 64) {
        return -1;
    }
    uint8_t tid[12];
    gen_tid(tid);
    msg_header(buf, RTC_TURN_MSG_ALLOCATE_REQ, tid);
    int off = 20;
    uint8_t rt[4] = {TURN_TRANSPORT_UDP, 0, 0, 0};
    if (add_attr(buf, cap, &off, ATTR_REQ_TRANSPORT, rt, 4) != 0) {
        return -1;
    }
    wr16(buf + 2, (uint16_t)(off - 20));
    if (out_len) {
        *out_len = off;
    }
    return 0;
}

int rtc_turn_allocate_auth_request(const rtc_turn_ctx_t *c, uint8_t *buf, int cap, int *out_len)
{
    if (c == NULL || buf == NULL || cap < 256 || c->realm[0] == 0 || c->nonce[0] == 0) {
        return -1;
    }
    uint8_t tid[12];
    gen_tid(tid);
    msg_header(buf, RTC_TURN_MSG_ALLOCATE_REQ, tid);
    int off = 20;
    uint8_t rt[4] = {TURN_TRANSPORT_UDP, 0, 0, 0};
    if (add_attr(buf, cap, &off, ATTR_REQ_TRANSPORT, rt, 4) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, &off, ATTR_USERNAME, c->username,
                 (uint16_t)strlen(c->username)) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, &off, ATTR_REALM, c->realm, (uint16_t)strlen(c->realm)) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, &off, ATTR_NONCE, c->nonce, (uint16_t)strlen(c->nonce)) != 0) {
        return -1;
    }
    uint8_t key[16];
    if (rtc_turn_long_term_key(c->username, c->realm, c->password, key) != 0) {
        return -1;
    }
    if (finish_with_auth(buf, cap, &off, key, sizeof(key)) != 0) {
        return -1;
    }
    if (out_len) {
        *out_len = off;
    }
    return 0;
}

int rtc_turn_refresh_request(const rtc_turn_ctx_t *c, uint32_t lifetime,
                             uint8_t *buf, int cap, int *out_len)
{
    if (c == NULL || buf == NULL || cap < 192 || c->realm[0] == 0 || c->nonce[0] == 0) {
        return -1;
    }
    uint8_t tid[12];
    gen_tid(tid);
    msg_header(buf, RTC_TURN_MSG_REFRESH_REQ, tid);
    int off = 20;
    uint8_t lt[4];
    wr32(lt, lifetime);
    if (add_attr(buf, cap, &off, ATTR_LIFETIME, lt, 4) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, &off, ATTR_USERNAME, c->username,
                 (uint16_t)strlen(c->username)) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, &off, ATTR_REALM, c->realm, (uint16_t)strlen(c->realm)) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, &off, ATTR_NONCE, c->nonce, (uint16_t)strlen(c->nonce)) != 0) {
        return -1;
    }
    uint8_t key[16];
    if (rtc_turn_long_term_key(c->username, c->realm, c->password, key) != 0) {
        return -1;
    }
    if (finish_with_auth(buf, cap, &off, key, sizeof(key)) != 0) {
        return -1;
    }
    if (out_len) {
        *out_len = off;
    }
    return 0;
}

int rtc_turn_create_permission_request(const rtc_turn_ctx_t *c, const char *peer_ip,
                                       uint8_t *buf, int cap, int *out_len)
{
    if (c == NULL || peer_ip == NULL || buf == NULL || cap < 192 || c->realm[0] == 0) {
        return -1;
    }
    uint8_t tid[12];
    gen_tid(tid);
    msg_header(buf, RTC_TURN_MSG_PERMISSION_REQ, tid);
    int off = 20;
    uint8_t xa[8];
    put_xor_addr(xa, peer_ip, 0);
    if (add_attr(buf, cap, &off, ATTR_XOR_PEER, xa, 8) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, &off, ATTR_USERNAME, c->username,
                 (uint16_t)strlen(c->username)) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, &off, ATTR_REALM, c->realm, (uint16_t)strlen(c->realm)) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, &off, ATTR_NONCE, c->nonce, (uint16_t)strlen(c->nonce)) != 0) {
        return -1;
    }
    uint8_t key[16];
    if (rtc_turn_long_term_key(c->username, c->realm, c->password, key) != 0) {
        return -1;
    }
    if (finish_with_auth(buf, cap, &off, key, sizeof(key)) != 0) {
        return -1;
    }
    if (out_len) {
        *out_len = off;
    }
    return 0;
}

int rtc_turn_channel_bind_request(const rtc_turn_ctx_t *c, const char *peer_ip, uint16_t peer_port,
                                  uint16_t channel, uint8_t *buf, int cap, int *out_len)
{
    if (c == NULL || peer_ip == NULL || buf == NULL || cap < 192 || c->realm[0] == 0) {
        return -1;
    }
    uint8_t tid[12];
    gen_tid(tid);
    msg_header(buf, RTC_TURN_MSG_CHBIND_REQ, tid);
    int off = 20;
    uint8_t cn[4];
    wr16(cn, channel);
    wr16(cn + 2, 0);
    if (add_attr(buf, cap, &off, ATTR_CHANNEL_NUM, cn, 4) != 0) {
        return -1;
    }
    uint8_t xa[8];
    put_xor_addr(xa, peer_ip, peer_port);
    if (add_attr(buf, cap, &off, ATTR_XOR_PEER, xa, 8) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, &off, ATTR_USERNAME, c->username,
                 (uint16_t)strlen(c->username)) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, &off, ATTR_REALM, c->realm, (uint16_t)strlen(c->realm)) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, &off, ATTR_NONCE, c->nonce, (uint16_t)strlen(c->nonce)) != 0) {
        return -1;
    }
    uint8_t key[16];
    if (rtc_turn_long_term_key(c->username, c->realm, c->password, key) != 0) {
        return -1;
    }
    if (finish_with_auth(buf, cap, &off, key, sizeof(key)) != 0) {
        return -1;
    }
    if (out_len) {
        *out_len = off;
    }
    return 0;
}

int rtc_turn_send_indication(const char *peer_ip, uint16_t peer_port,
                             const uint8_t *data, int len, uint8_t *buf, int cap, int *out_len)
{
    if (peer_ip == NULL || data == NULL || buf == NULL || len <= 0) {
        return -1;
    }
    if (cap < 20 + 12 + (int)((len + 3) & ~3)) {
        return -1;
    }
    uint8_t tid[12];
    gen_tid(tid);
    msg_header(buf, RTC_TURN_MSG_SEND_IND, tid);
    int off = 20;
    uint8_t xa[8];
    put_xor_addr(xa, peer_ip, peer_port);
    if (add_attr(buf, cap, &off, ATTR_XOR_PEER, xa, 8) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, &off, ATTR_DATA, data, (uint16_t)len) != 0) {
        return -1;
    }
    wr16(buf + 2, (uint16_t)(off - 20));
    if (out_len) {
        *out_len = off;
    }
    return 0;
}

int rtc_turn_channel_data(uint16_t channel, const uint8_t *data, int len,
                          uint8_t *buf, int cap, int *out_len)
{
    if (data == NULL || buf == NULL || len <= 0 || cap < 4 + len) {
        return -1;
    }
    wr16(buf, channel);
    wr16(buf + 2, (uint16_t)len);
    memcpy(buf + 4, data, (size_t)len);
    if (out_len) {
        *out_len = 4 + len;
    }
    return 0;
}

int rtc_turn_is_channel_data(const uint8_t *buf, int len)
{
    return buf != NULL && len >= 4 && buf[0] >= 0x40 && buf[0] <= 0x7F;
}

int rtc_turn_parse_channel_data(const uint8_t *buf, int len, uint16_t *channel, int *payload_off)
{
    if (!rtc_turn_is_channel_data(buf, len)) {
        return -1;
    }
    uint16_t ch = rd16(buf);
    uint16_t pl = rd16(buf + 2);
    if (4 + pl > len) {
        return -2;
    }
    if (channel) {
        *channel = ch;
    }
    if (payload_off) {
        *payload_off = 4;
    }
    return pl;
}

/* ============================== 解析 ============================== */

static void copy_attr_str(const uint8_t *v, uint16_t vlen, char *dst, int cap)
{
    if (dst == NULL || cap <= 0) {
        return;
    }
    int n = vlen < (uint16_t)(cap - 1) ? vlen : (cap - 1);
    memcpy(dst, v, (size_t)n);
    dst[n] = 0;
}

int rtc_turn_parse(const uint8_t *buf, int len, rtc_turn_ctx_t *c)
{
    if (buf == NULL || c == NULL || !rtc_stun_is_stun(buf, len)) {
        return -1;
    }
    uint16_t mtype = rd16(buf);
    int msg_len = rd16(buf + 2);
    if (msg_len + 20 > len) {
        return -2;
    }
    int off = 20;
    int end = 20 + msg_len;
    while (off + 4 <= end) {
        uint16_t type = rd16(buf + off);
        uint16_t alen = rd16(buf + off + 2);
        int padded = (alen + 3) & ~3;
        if (off + 4 + padded > end) {
            break;
        }
        const uint8_t *v = buf + off + 4;
        uint8_t ip[4];
        uint16_t port = 0;
        switch (type) {
        case ATTR_XOR_RELAYED:
            if (rtc_stun_parse_xor_addr(v, alen, ip, &port) == 0) {
                snprintf(c->relay_ip, sizeof(c->relay_ip), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
                c->relay_port = port;
            }
            break;
        case ATTR_XOR_MAPPED:
        case ATTR_MAPPED:
            if (alen >= 8 && v[1] == 0x01) {
                if (type == ATTR_XOR_MAPPED) {
                    if (rtc_stun_parse_xor_addr(v, alen, ip, &port) != 0) {
                        break;
                    }
                } else {
                    port = rd16(v + 2);
                    uint32_t a = rd32(v + 4);
                    ip[0] = (uint8_t)(a >> 24);
                    ip[1] = (uint8_t)(a >> 16);
                    ip[2] = (uint8_t)(a >> 8);
                    ip[3] = (uint8_t)a;
                }
                snprintf(c->mapped_ip, sizeof(c->mapped_ip), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
                c->mapped_port = port;
            }
            break;
        case ATTR_LIFETIME:
            if (alen >= 4) {
                c->lifetime = rd32(v);
            }
            break;
        case ATTR_REALM:
            copy_attr_str(v, alen, c->realm, sizeof(c->realm));
            break;
        case ATTR_NONCE:
            copy_attr_str(v, alen, c->nonce, sizeof(c->nonce));
            break;
        case ATTR_ERROR_CODE:
            if (alen >= 4) {
                c->error_code = ((int)(v[2] & 0x07) * 100) + v[3];
                copy_attr_str(v + 4, (uint16_t)(alen - 4), c->error_reason, sizeof(c->error_reason));
            }
            break;
        default:
            break;
        }
        off += 4 + padded;
    }
    return mtype;
}
