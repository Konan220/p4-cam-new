/**
 * @file rtc_ice.c
 * @brief ICE 基础: Binding Request (USERNAME/PRIORITY/MESSAGE-INTEGRITY/FINGERPRINT)
 *        + candidate 字符串生成
 */
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include "rtc_peer.h"

#define STUN_MAGIC 0x2112A442u
#define ATTR_USERNAME   0x0006
#define ATTR_PRIORITY   0x0024
#define ATTR_MI         0x0008
#define ATTR_FINGERPRINT 0x8028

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

static uint32_t crc32(const uint8_t *data, int len)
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

static int add_attr(uint8_t *buf, int cap, int *off, uint16_t type, const void *val, uint16_t len)
{
    int padded = (len + 3) & ~3;
    if (*off + 4 + padded > cap) {
        return -1;
    }
    wr16(buf + *off, type);
    wr16(buf + *off + 2, len);
    if (len) {
        memcpy(buf + *off + 4, val, len);
    }
    if (padded > len) {
        memset(buf + *off + 4 + len, 0, padded - len);
    }
    *off += 4 + padded;
    return 0;
}

/* ---- 内置 SHA-1 + HMAC (避免依赖 mbedtls 版本差异) ---- */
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
        e = d;
        d = cc;
        cc = rol32(b, 30);
        b = a;
        a = t;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e;
}

static void sha1_init(sha1_ctx_t *c)
{
    c->h[0] = 0x67452301u; c->h[1] = 0xEFCDAB89u; c->h[2] = 0x98BADCFEu;
    c->h[3] = 0x10325476u; c->h[4] = 0xC3D2E1F0u;
    c->len = 0;
    c->idx = 0;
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
    uint8_t zero = 0;
    while (c->idx != 56) {
        sha1_update(c, &zero, 1);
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

static int hmac_sha1(const char *key, const uint8_t *data, int len, uint8_t out[20])
{
    uint8_t k[64] = {0};
    size_t kl = strlen(key);
    if (kl > 64) {
        sha1_ctx_t hc;
        sha1_init(&hc);
        sha1_update(&hc, (const uint8_t *)key, (int)kl);
        sha1_final(&hc, k);
    } else {
        memcpy(k, key, kl);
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

int rtc_ice_build_binding_request(uint8_t *buf, int cap, const char *username, const char *pwd,
                                  uint32_t priority, const uint8_t tid[12], int *out_len)
{
    if (buf == NULL || username == NULL || pwd == NULL || tid == NULL || cap < 128) {
        return -1;
    }
    memset(buf, 0, (size_t)cap);
    buf[0] = 0x00;
    buf[1] = 0x01;                 /* Binding Request */
    wr32(buf + 4, STUN_MAGIC);
    memcpy(buf + 8, tid, 12);
    int off = 20;

    if (add_attr(buf, cap, &off, ATTR_USERNAME, username, (uint16_t)strlen(username)) != 0) {
        return -1;
    }
    uint8_t pr[4];
    wr32(pr, priority);
    if (add_attr(buf, cap, &off, ATTR_PRIORITY, pr, 4) != 0) {
        return -1;
    }

    /* MESSAGE-INTEGRITY: 长度字段临时设为 "到 MI 末尾", HMAC 覆盖 MI 之前的全部内容 */
    int mi_off = off;
    wr16(buf + 2, (uint16_t)(mi_off + 24 - 20));
    uint8_t mac[20];
    if (hmac_sha1(pwd, buf, mi_off, mac) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, &off, ATTR_MI, mac, 20) != 0) {
        return -1;
    }

    /* FINGERPRINT: CRC32 ^ 0x5354554E, 长度包含 FINGERPRINT 属性 */
    int fp_off = off;
    wr16(buf + 2, (uint16_t)(fp_off + 8 - 20));
    uint32_t fp = crc32(buf, fp_off) ^ 0x5354554Eu;
    uint8_t fpv[4];
    wr32(fpv, fp);
    if (add_attr(buf, cap, &off, ATTR_FINGERPRINT, fpv, 4) != 0) {
        return -1;
    }
    wr16(buf + 2, (uint16_t)(off - 20));
    if (out_len) {
        *out_len = off;
    }
    return 0;
}

int rtc_ice_verify_integrity(const uint8_t *buf, int len, const char *pwd)
{
    if (buf == NULL || pwd == NULL || len < 20 || rd32(buf + 4) != STUN_MAGIC) {
        return -1;
    }
    int off = 20;
    int end = 20 + (int)rd16(buf + 2);
    if (end > len) {
        return -1;
    }
    while (off + 4 <= end) {
        uint16_t type = rd16(buf + off);
        uint16_t alen = rd16(buf + off + 2);
        int padded = (alen + 3) & ~3;
        if (off + 4 + padded > end) {
            break;
        }
        if (type == ATTR_MI && alen == 20) {
            uint8_t tmp[512];
            if (off > (int)sizeof(tmp)) {
                return -1;
            }
            memcpy(tmp, buf, (size_t)off);
            wr16(tmp + 2, (uint16_t)(off + 24 - 20));
            uint8_t mac[20];
            if (hmac_sha1(pwd, tmp, off, mac) != 0) {
                return -1;
            }
            return memcmp(mac, buf + off + 4, 20) == 0 ? 0 : -2;
        }
        off += 4 + padded;
    }
    return -3;
}

int rtc_ice_build_candidate(char *buf, int cap, const char *foundation, const char *ip,
                            uint16_t port, uint32_t priority, const char *type)
{
    if (buf == NULL || ip == NULL || type == NULL || foundation == NULL) {
        return -1;
    }
    int n = snprintf(buf, (size_t)cap, "candidate:%s 1 udp %lu %s %u typ %s",
                     foundation, (unsigned long)priority, ip, port, type);
    if (n < 0 || n >= cap) {
        return -1;
    }
    return n;
}

uint64_t rtc_ice_pair_priority(uint32_t controlling, uint32_t controlled)
{
    uint32_t mn = controlling < controlled ? controlling : controlled;
    uint32_t mx = controlling > controlled ? controlling : controlled;
    return ((uint64_t)mn << 32) + ((uint64_t)mx << 1) + (controlling > controlled ? 1u : 0u);
}

void rtc_ice_sort_pairs(uint64_t *prios, int n)
{
    if (prios == NULL) {
        return;
    }
    for (int i = 1; i < n; i++) {
        uint64_t v = prios[i];
        int j = i - 1;
        while (j >= 0 && prios[j] < v) {
            prios[j + 1] = prios[j];
            j--;
        }
        prios[j + 1] = v;
    }
}

/* ==================== 完整 ICE check / response ==================== */

#define ATTR_XOR_MAPPED     0x0020
#define ATTR_USE_CANDIDATE  0x0025
#define ATTR_ICE_CONTROLLING 0x8029
#define ATTR_ICE_CONTROLLED  0x802A

int rtc_ice_build_check(uint8_t *buf, int cap, const rtc_ice_check_params_t *p, int *out_len)
{
    if (buf == NULL || p == NULL || p->username == NULL || p->pwd == NULL ||
        p->tid == NULL || cap < 192) {
        return -1;
    }
    memset(buf, 0, (size_t)cap);
    buf[0] = 0x00;
    buf[1] = 0x01;                     /* Binding Request */
    wr32(buf + 4, STUN_MAGIC);
    memcpy(buf + 8, p->tid, 12);
    int off = 20;

    if (add_attr(buf, cap, &off, ATTR_USERNAME, p->username,
                 (uint16_t)strlen(p->username)) != 0) {
        return -1;
    }
    uint8_t pr[4];
    wr32(pr, p->priority);
    if (add_attr(buf, cap, &off, ATTR_PRIORITY, pr, 4) != 0) {
        return -1;
    }
    uint8_t tb[8];
    wr32(tb, (uint32_t)(p->tie_breaker >> 32));
    wr32(tb + 4, (uint32_t)p->tie_breaker);
    if (add_attr(buf, cap, &off,
                 p->controlling ? ATTR_ICE_CONTROLLING : ATTR_ICE_CONTROLLED,
                 tb, 8) != 0) {
        return -1;
    }
    if (p->use_candidate) {
        if (add_attr(buf, cap, &off, ATTR_USE_CANDIDATE, NULL, 0) != 0) {
            return -1;
        }
    }

    int mi_off = off;
    wr16(buf + 2, (uint16_t)(mi_off + 24 - 20));
    uint8_t mac[20];
    if (hmac_sha1(p->pwd, buf, mi_off, mac) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, &off, ATTR_MI, mac, 20) != 0) {
        return -1;
    }

    int fp_off = off;
    wr16(buf + 2, (uint16_t)(fp_off + 8 - 20));
    uint32_t fp = crc32(buf, fp_off) ^ 0x5354554Eu;
    uint8_t fpv[4];
    wr32(fpv, fp);
    if (add_attr(buf, cap, &off, ATTR_FINGERPRINT, fpv, 4) != 0) {
        return -1;
    }
    wr16(buf + 2, (uint16_t)(off - 20));
    if (out_len) {
        *out_len = off;
    }
    return 0;
}

int rtc_ice_build_response(uint8_t *buf, int cap, const uint8_t tid[12],
                           const uint8_t ip[4], uint16_t port,
                           const char *pwd, int *out_len)
{
    if (buf == NULL || tid == NULL || ip == NULL || pwd == NULL || cap < 96) {
        return -1;
    }
    memset(buf, 0, (size_t)cap);
    buf[0] = 0x01;
    buf[1] = 0x01;                     /* Binding Success Response */
    wr32(buf + 4, STUN_MAGIC);
    memcpy(buf + 8, tid, 12);
    int off = 20;

    uint8_t xm[8];
    xm[0] = 0x00;
    xm[1] = 0x01;                      /* IPv4 */
    uint16_t xp = (uint16_t)(port ^ (uint16_t)(STUN_MAGIC >> 16));
    wr16(xm + 2, xp);
    uint32_t xa = (((uint32_t)ip[0] << 24) | ((uint32_t)ip[1] << 16) |
                   ((uint32_t)ip[2] << 8) | ip[3]) ^ STUN_MAGIC;
    wr32(xm + 4, xa);
    if (add_attr(buf, cap, &off, ATTR_XOR_MAPPED, xm, 8) != 0) {
        return -1;
    }

    int mi_off = off;
    wr16(buf + 2, (uint16_t)(mi_off + 24 - 20));
    uint8_t mac[20];
    if (hmac_sha1(pwd, buf, mi_off, mac) != 0) {
        return -1;
    }
    if (add_attr(buf, cap, &off, ATTR_MI, mac, 20) != 0) {
        return -1;
    }

    int fp_off = off;
    wr16(buf + 2, (uint16_t)(fp_off + 8 - 20));
    uint32_t fp = crc32(buf, fp_off) ^ 0x5354554Eu;
    uint8_t fpv[4];
    wr32(fpv, fp);
    if (add_attr(buf, cap, &off, ATTR_FINGERPRINT, fpv, 4) != 0) {
        return -1;
    }
    wr16(buf + 2, (uint16_t)(off - 20));
    if (out_len) {
        *out_len = off;
    }
    return 0;
}
