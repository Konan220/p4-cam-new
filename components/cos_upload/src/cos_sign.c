/**
 * @file cos_sign.c
 * @brief COS q-sign-algorithm=sha1 签名实现（见 cos_sign.h）
 */
#include "cos_sign.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sha1.h"

static const char HEXC[] = "0123456789ABCDEF";

/** RFC3986 rawurlencode（保留 A-Za-z0-9-_.~; 其余 %XX 大写）——等价 PHP rawurlencode */
static void raw_url_encode(const char *src, char *dst, size_t cap)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            if (o + 1 >= cap) {
                break;
            }
            dst[o++] = (char)c;
        } else {
            if (o + 3 >= cap) {
                break;
            }
            dst[o++] = '%';
            dst[o++] = HEXC[c >> 4];
            dst[o++] = HEXC[c & 0x0F];
        }
    }
    dst[o] = '\0';
}

bool cos_sign_build_authorization(const char *secret_id, const char *secret_key,
                                  const char *token,
                                  const char *method, const char *path,
                                  const char *content_type, const char *host,
                                  const char *sign_time,
                                  char *auth_out, size_t auth_cap)
{
    if (!secret_id || !secret_key || !method || !path || !content_type ||
        !host || !sign_time || !auth_out || auth_cap == 0) {
        return false;
    }
    if (!token) {
        token = "";
    }

    size_t n_ct = strlen(content_type);
    size_t n_ho = strlen(host);
    size_t n_tk = strlen(token);

    /* 各段独立分配（放同一大缓区会被 GCC -Wrestrict 误判为 snprintf 源/目标重叠） */
    size_t cap_ct   = n_ct * 3 + 8;
    size_t cap_ho   = n_ho * 3 + 8;
    size_t cap_tk   = n_tk * 3 + 8;
    size_t cap_hdr  = cap_ct + cap_ho + cap_tk + 128;
    size_t cap_http = cap_hdr + strlen(method) + strlen(path) + 64;

    char *ct  = malloc(cap_ct);
    char *ho  = malloc(cap_ho);
    char *tk  = malloc(cap_tk);
    char *hdr = malloc(cap_hdr);
    char *http = malloc(cap_http);
    if (!ct || !ho || !tk || !hdr || !http) {
        free(ct); free(ho); free(tk); free(hdr); free(http);
        return false;
    }
#define COS_FREE_ALL() do { free(ct); free(ho); free(tk); free(hdr); free(http); } while (0)

    raw_url_encode(content_type, ct, cap_ct);
    raw_url_encode(host, ho, cap_ho);

    int hn;
    if (n_tk > 0) {
        raw_url_encode(token, tk, cap_tk);
        hn = snprintf(hdr, cap_hdr, "content-type=%s&host=%s&x-cos-security-token=%s",
                      ct, ho, tk);
    } else {
        hn = snprintf(hdr, cap_hdr, "content-type=%s&host=%s", ct, ho);
    }
    if (hn <= 0 || (size_t)hn >= cap_hdr) {
        COS_FREE_ALL();
        return false;
    }

    int sn1 = snprintf(http, cap_http, "%s\n%s\n\n%s\n", method, path, hdr);
    if (sn1 <= 0 || (size_t)sn1 >= cap_http) {
        COS_FREE_ALL();
        return false;
    }

    char sha_http[41];
    sha1_hex((const uint8_t *)http, strlen(http), sha_http);

    char string_to_sign[128];
    int sn2 = snprintf(string_to_sign, sizeof(string_to_sign), "sha1\n%s\n%s\n",
                       sign_time, sha_http);
    if (sn2 <= 0 || (size_t)sn2 >= sizeof(string_to_sign)) {
        COS_FREE_ALL();
        return false;
    }

    /* signKey = hex(HMAC(secretKey, signTime)); signature = hex(HMAC(signKey_hex, stringToSign)) */
    char sign_key[41];
    char signature[41];
    hmac_sha1_hex((const uint8_t *)secret_key, strlen(secret_key),
                  (const uint8_t *)sign_time, strlen(sign_time), sign_key);
    hmac_sha1_hex((const uint8_t *)sign_key, 40,
                  (const uint8_t *)string_to_sign, strlen(string_to_sign), signature);

    COS_FREE_ALL();
#undef COS_FREE_ALL

    const char *header_list = (n_tk > 0) ? "content-type;host;x-cos-security-token"
                                         : "content-type;host";
    int an = snprintf(auth_out, auth_cap,
                      "q-sign-algorithm=sha1&q-ak=%s&q-sign-time=%s&q-key-time=%s"
                      "&q-header-list=%s&q-url-param-list=&q-signature=%s",
                      secret_id, sign_time, sign_time, header_list, signature);
    return an > 0 && (size_t)an < auth_cap;
}
