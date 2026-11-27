/**
 * @file sha1.c
 * @brief SHA-1 / HMAC-SHA1 小型实现（COS 签名用; 见 sha1.h 说明）
 */
#include "sha1.h"

#include <string.h>

#define ROL32(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

typedef struct {
    uint32_t h[5];
    uint64_t total;         /* 已输入字节数 */
    uint8_t  buf[64];
    size_t   buflen;
} sha1_ctx_t;

static void sha1_init(sha1_ctx_t *c)
{
    c->h[0] = 0x67452301u;
    c->h[1] = 0xEFCDAB89u;
    c->h[2] = 0x98BADCFEu;
    c->h[3] = 0x10325476u;
    c->h[4] = 0xC3D2E1F0u;
    c->total = 0;
    c->buflen = 0;
}

static void sha1_block(sha1_ctx_t *c, const uint8_t *p)
{
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    }
    for (int i = 16; i < 80; i++) {
        w[i] = ROL32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }

    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b & cc) | (~b & d);            k = 0x5A827999u; }
        else if (i < 40) { f = b ^ cc ^ d;                     k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & cc) | (b & d) | (cc & d);  k = 0x8F1BBCDCu; }
        else             { f = b ^ cc ^ d;                     k = 0xCA62C1D6u; }
        uint32_t tmp = ROL32(a, 5) + f + e + k + w[i];
        e = d;
        d = cc;
        cc = ROL32(b, 30);
        b = a;
        a = tmp;
    }
    c->h[0] += a;
    c->h[1] += b;
    c->h[2] += cc;
    c->h[3] += d;
    c->h[4] += e;
}

static void sha1_update(sha1_ctx_t *c, const uint8_t *data, size_t len)
{
    c->total += len;
    while (len > 0) {
        size_t take = 64 - c->buflen;
        if (take > len) {
            take = len;
        }
        memcpy(c->buf + c->buflen, data, take);
        c->buflen += take;
        data += take;
        len -= take;
        if (c->buflen == 64) {
            sha1_block(c, c->buf);
            c->buflen = 0;
        }
    }
}

static void sha1_final(sha1_ctx_t *c, uint8_t out[20])
{
    uint64_t bits = c->total * 8;
    const uint8_t pad = 0x80;
    const uint8_t zero = 0x00;

    sha1_update(c, &pad, 1);
    while (c->buflen != 56) {
        sha1_update(c, &zero, 1);
    }
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++) {
        lenb[i] = (uint8_t)(bits >> (56 - i * 8));
    }
    sha1_update(c, lenb, 8);

    for (int i = 0; i < 5; i++) {
        out[i * 4]     = (uint8_t)(c->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(c->h[i]);
    }
}

void sha1_digest(const uint8_t *data, size_t len, uint8_t out[20])
{
    sha1_ctx_t c;
    sha1_init(&c);
    sha1_update(&c, data, len);
    sha1_final(&c, out);
}

void hmac_sha1_digest(const uint8_t *key, size_t key_len,
                      const uint8_t *data, size_t data_len, uint8_t out[20])
{
    uint8_t k[64];
    uint8_t ipad[64];
    uint8_t opad[64];
    uint8_t inner[20];
    sha1_ctx_t c;

    memset(k, 0, sizeof(k));
    if (key_len > 64) {
        sha1_digest(key, key_len, k);           /* 长密钥先哈希再右侧补零 */
    } else {
        memcpy(k, key, key_len);
    }
    for (int i = 0; i < 64; i++) {
        ipad[i] = k[i] ^ 0x36;
        opad[i] = k[i] ^ 0x5C;
    }

    sha1_init(&c);
    sha1_update(&c, ipad, 64);
    sha1_update(&c, data, data_len);
    sha1_final(&c, inner);

    sha1_init(&c);
    sha1_update(&c, opad, 64);
    sha1_update(&c, inner, 20);
    sha1_final(&c, out);
}

static void to_hex_lower(const uint8_t *in, size_t n, char *out)
{
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2]     = hx[in[i] >> 4];
        out[i * 2 + 1] = hx[in[i] & 0x0F];
    }
    out[n * 2] = '\0';
}

void sha1_hex(const uint8_t *data, size_t len, char out[41])
{
    uint8_t d[20];
    sha1_digest(data, len, d);
    to_hex_lower(d, 20, out);
}

void hmac_sha1_hex(const uint8_t *key, size_t key_len,
                   const uint8_t *data, size_t data_len, char out[41])
{
    uint8_t d[20];
    hmac_sha1_digest(key, key_len, data, data_len, d);
    to_hex_lower(d, 20, out);
}
