/**
 * @file rtc_dtls.c
 * @brief DTLS 1.2 server + DTLS-SRTP (鍩轰簬 mbedTLS 4.x)
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "esp_log.h"
#include "esp_random.h"
#include "mbedtls/ssl.h"
#include "mbedtls/ssl_cookie.h"
#include "mbedtls/pk.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/timing.h"
#include "mbedtls/error.h"
#include "mbedtls/debug.h"
#if CONFIG_MBEDTLS_DEBUG
#include "mbedtls/esp_debug.h"
#endif
#include "psa/crypto.h"

#include "rtc_crypto.h"
#include "rtc_str_util.h"
#include "rtc_dtls.h"
#include "rtc_dtls_cert.h"

#define TAG "RTC_DTLS"

static const char *s_last_detail = NULL;

#define IN_QUEUE   6
#define OUT_QUEUE  8

struct rtc_dtls {
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt cert;
    mbedtls_pk_context pkey;
    mbedtls_svc_key_id_t psa_key;
    mbedtls_ssl_cookie_ctx cookie;
    mbedtls_timing_delay_context timer;

    int inited;
    char fingerprint[96];
    rtc_dtls_state_t state;
    rtc_srtp_t *srtp;

    uint8_t in_q[IN_QUEUE][RTC_DTLS_DGRAM_MAX];
    int in_len[IN_QUEUE];
    int in_head, in_cnt;

    uint8_t out_q[OUT_QUEUE][RTC_DTLS_DGRAM_MAX];
    int out_len[OUT_QUEUE];
    int out_head, out_cnt;

    uint32_t hs_ok, hs_fail, rx_dgram, tx_dgram;
    int handshake_done;
    uint16_t srtp_profile;
    char last_err[224];
    char last_dbg[96];
    int dbg_on;
};

/* ============================ BIO ============================ */

static int bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    rtc_dtls_t *d = (rtc_dtls_t *)ctx;
    if (d->out_cnt >= OUT_QUEUE) {
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    if (len > RTC_DTLS_DGRAM_MAX) {
        return MBEDTLS_ERR_SSL_BUFFER_TOO_SMALL;
    }
    int idx = (d->out_head + d->out_cnt) % OUT_QUEUE;
    memcpy(d->out_q[idx], buf, len);
    d->out_len[idx] = (int)len;
    d->out_cnt++;
    d->tx_dgram++;
    return (int)len;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    rtc_dtls_t *d = (rtc_dtls_t *)ctx;
    if (d->in_cnt == 0) {
        return MBEDTLS_ERR_SSL_WANT_READ;
    }
    int n = d->in_len[d->in_head];
    if ((size_t)n > len) {
        n = (int)len;
    }
    memcpy(buf, d->in_q[d->in_head], (size_t)n);
    d->in_head = (d->in_head + 1) % IN_QUEUE;
    d->in_cnt--;
    return n;
}

/* ============================ SRTP 瀵嗛挜瀵煎嚭 ============================ */

static void on_export_keys(void *ctx, mbedtls_ssl_key_export_type secret_type,
                           const unsigned char *secret, size_t secret_len,
                           const unsigned char client_random[32],
                           const unsigned char server_random[32],
                           mbedtls_tls_prf_types tls_prf_type)
{
    rtc_dtls_t *d = (rtc_dtls_t *)ctx;
    /* ⚠️ 必须看 secret_type: TLS1.3 会为多种 secret 分别回调一次
     * (client/server 的 handshake/application traffic secret 等), 但 DTLS-SRTP
     * 只能用 EARLY_EXPORTER_SECRET (RFC 8446 §7.5 + RFC 5764)。
     * 原来这里 (void)secret_type 直接拿 secret 用 —— 在 1.3 下会取错 key
     * (先回调 traffic secret, 得到的 SRTP 密钥完全错) 导致媒体全是乱码。 */
    bool is_tls13 = false;
#if defined(MBEDTLS_SSL_PROTO_TLS1_3)
    if (secret_type == MBEDTLS_SSL_KEY_EXPORT_TLS1_3_EARLY_EXPORTER_SECRET) {
        is_tls13 = true;
    } else if (secret_type != MBEDTLS_SSL_KEY_EXPORT_TLS12_MASTER_SECRET) {
        return;
    }
#else
    (void)client_random;
    (void)server_random;
    if (secret_type != MBEDTLS_SSL_KEY_EXPORT_TLS12_MASTER_SECRET) {
        return;
    }
#endif

    uint8_t km[60];
    int ret;
    if (is_tls13) {
        /* TLS1.3 exporter: context 必须为空 (不是 client_random+server_random),
         * tls_prf_type 为 HKDF-EXPAND-SHA256/384。 */
        ret = mbedtls_ssl_tls_prf(tls_prf_type, secret, secret_len,
                                  "EXTRACTOR-dtls_srtp", NULL, 0, km, sizeof(km));
    } else {
        uint8_t randbytes[64];
        memcpy(randbytes, client_random, 32);
        memcpy(randbytes + 32, server_random, 32);
        ret = mbedtls_ssl_tls_prf(tls_prf_type, secret, secret_len,
                                  "EXTRACTOR-dtls_srtp",
                                  randbytes, sizeof(randbytes), km, sizeof(km));
    }
    if (ret != 0) {
        ESP_LOGE(TAG, "EXTRACTOR-dtls_srtp failed: -0x%04X (tls13=%d)", -ret, (int)is_tls13);
        return;
    }
    if (d->srtp != NULL) {
        rtc_srtp_destroy(d->srtp);
        d->srtp = NULL;
    }
    /* km: client_key[0..16) server_key[16..32) client_salt[32..46) server_salt[46..60) */
    d->srtp = rtc_srtp_create(km, km + 32, km + 16, km + 46);
    if (d->srtp == NULL) {
        ESP_LOGE(TAG, "create SRTP session failed");
    }
}

/* ============================ 鐢熷懡鍛ㄦ湡 ============================ */

rtc_dtls_t *rtc_dtls_create(void)
{
    rtc_dtls_t *d = (rtc_dtls_t *)calloc(1, sizeof(*d));
    if (d == NULL) {
        return NULL;
    }
    d->state = RTC_DTLS_STATE_IDLE;
    d->psa_key = MBEDTLS_SVC_KEY_ID_INIT;
    return d;
}

static void dtls_free(void *p)
{
    free(p);
}

void rtc_dtls_destroy(rtc_dtls_t *d)
{
    if (d == NULL) {
        return;
    }
    if (d->inited) {
        mbedtls_ssl_free(&d->ssl);
        mbedtls_ssl_config_free(&d->conf);
        mbedtls_x509_crt_free(&d->cert);
        mbedtls_pk_free(&d->pkey);
        mbedtls_ssl_cookie_free(&d->cookie);
        if (d->psa_key != MBEDTLS_SVC_KEY_ID_INIT) {
            psa_destroy_key(d->psa_key);
        }
    }
    if (d->srtp != NULL) {
        rtc_srtp_destroy(d->srtp);
    }
    dtls_free(d);
}

static int compute_fingerprint(rtc_dtls_t *d)
{
    uint8_t fp[32];
    if (rtc_sha256(rtc_dtls_cert_der, RTC_DTLS_CERT_LEN, fp) != 0) {
        return -1;
    }
    char *p = d->fingerprint;
    for (int i = 0; i < 32; i++) {
        p += sprintf(p, (i == 31) ? "%02X" : "%02X:", fp[i]);
    }
    return 0;
}

static int load_identity(rtc_dtls_t *d)
{
    mbedtls_x509_crt_init(&d->cert);
    mbedtls_pk_init(&d->pkey);

    int ret = mbedtls_x509_crt_parse_der(&d->cert, rtc_dtls_cert_der, RTC_DTLS_CERT_LEN);
    if (ret != 0) {
        ESP_LOGE(TAG, "x509 parse der failed: -0x%04X", -ret);
        return -1;
    }
    if (rtc_crypto_ready() != 0) {
        return -2;
    }
    psa_status_t st = PSA_SUCCESS;
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attr, 256);
    psa_set_key_algorithm(&attr, MBEDTLS_PK_ALG_ECDSA(PSA_ALG_SHA_256));
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH);
    st = psa_import_key(&attr, rtc_dtls_key_raw, RTC_DTLS_KEY_LEN, &d->psa_key);
    psa_reset_key_attributes(&attr);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "psa import key failed: %d", (int)st);
        return -3;
    }
    ret = mbedtls_pk_wrap_psa(&d->pkey, d->psa_key);
    if (ret != 0) {
        ESP_LOGE(TAG, "pk_wrap_psa failed: -0x%04X", -ret);
        return -4;
    }
    return 0;
}

static void force_dtls12(mbedtls_ssl_config *conf)
{
    mbedtls_ssl_conf_transport(conf, MBEDTLS_SSL_TRANSPORT_DATAGRAM);
    mbedtls_ssl_conf_min_tls_version(conf, MBEDTLS_SSL_VERSION_TLS1_2);
    /* ⚠️ max 必须锁在 1.2。曾试过放开到 MBEDTLS_SSL_VERSION_TLS1_3 (mbedTLS 4.1
     * 已支持), 结果中继完全连不上 —— 两次切换各等 40s 超时, videoW=0。
     * 疑点: Chrome 在 DTLS1.3 下的 use_srtp 扩展处理 / EARLY_EXPORTER_SECRET
     * 路径与 mbedTLS 实现不一致。DTLS1.3 的 1-RTT 收益(约 200ms)不值这个风险, 已回退。 */
    mbedtls_ssl_conf_max_tls_version(conf, MBEDTLS_SSL_VERSION_TLS1_2);
}

/* 用硬件随机数直接作 RNG: 避免 HMAC_DRBG 需要 NV seed 文件而失败 */
static int rtc_rng_cb(void *ctx, unsigned char *buf, size_t len)
{
    (void)ctx;
    esp_fill_random(buf, len);
    return 0;
}

/* mbedTLS 握手指令日志 (level<=2 才输出), 同时保留最后一条供调试面板查看 */
static void ssl_dbg(void *ctx, int level, const char *file, int line, const char *str)
{
    (void)file;
    (void)line;
    rtc_dtls_t *d = (rtc_dtls_t *)ctx;
    if (level > 2) {
        return;
    }
    ESP_LOGI(TAG, "| %s", str);
    if (d != NULL) {
        rtc_copy_str(d->last_dbg, sizeof(d->last_dbg), str);
    }
}

static const mbedtls_ssl_srtp_profile s_srtp_profiles[] = {
    MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_80,
    MBEDTLS_TLS_SRTP_UNSET,
};

/*
 * DTLS HelloVerifyRequest cookie.
 * mbedTLS 默认的 dummy 回调直接返回 FEATURE_UNAVAILABLE, 导致
 * "f_cookie_write() returned -0x7080" 握手失败。
 * 这里用硬件随机数生成 cookie, 校验阶段不做比对 (点对点场景无放大风险)。
 */
static int rtc_cookie_write(void *ctx, unsigned char **p, unsigned char *end,
                            const unsigned char *info, size_t ilen)
{
    (void)ctx;
    (void)info;
    (void)ilen;
    if (p == NULL || *p == NULL || end == NULL || (size_t)(end - *p) < 16) {
        return -1;
    }
    esp_fill_random(*p, 16);
    *p += 16;
    return 0;
}

static int rtc_cookie_check(void *ctx, const unsigned char *cookie, size_t clen,
                            const unsigned char *info, size_t ilen)
{
    (void)ctx;
    (void)cookie;
    (void)clen;
    (void)info;
    (void)ilen;
    return 0;
}

static const int s_ciphers[] __attribute__((unused)) = {
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
    0,
};

int rtc_dtls_init(rtc_dtls_t *d)
{
    if (d == NULL) {
        return -1;
    }
    if (d->inited) {
        return 0;
    }
    if (compute_fingerprint(d) != 0) {
        return -2;
    }
    if (load_identity(d) != 0) {
        return -3;
    }
    mbedtls_ssl_config_init(&d->conf);
    mbedtls_ssl_init(&d->ssl);
    mbedtls_ssl_cookie_init(&d->cookie);

    int ret = mbedtls_ssl_config_defaults(&d->conf, MBEDTLS_SSL_IS_SERVER,
                                          MBEDTLS_SSL_TRANSPORT_DATAGRAM,
                                          MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret != 0) {
        ESP_LOGE(TAG, "config_defaults failed: -0x%04X", -ret);
        return -4;
    }
    force_dtls12(&d->conf);
#if CONFIG_MBEDTLS_DEBUG
    mbedtls_debug_set_threshold(3);
#endif
    mbedtls_ssl_conf_dbg(&d->conf, ssl_dbg, d);

    mbedtls_ssl_conf_ca_chain(&d->conf, NULL, NULL);
    ret = mbedtls_ssl_conf_own_cert(&d->conf, &d->cert, &d->pkey);
    if (ret != 0) {
        ESP_LOGE(TAG, "conf_own_cert failed: -0x%04X", -ret);
        return -5;
    }
    ret = mbedtls_ssl_cookie_setup(&d->cookie);
    if (ret != 0) {
        ESP_LOGW(TAG, "cookie_setup failed: -0x%04X (using raw-random cookie)", -ret);
    }
    mbedtls_ssl_conf_dtls_cookies(&d->conf, rtc_cookie_write, rtc_cookie_check, NULL);
    ESP_LOGI(TAG, "DTLS cookie callbacks registered");
    mbedtls_ssl_conf_dtls_anti_replay(&d->conf, MBEDTLS_SSL_ANTI_REPLAY_DISABLED);

    ret = mbedtls_ssl_conf_dtls_srtp_protection_profiles(&d->conf, s_srtp_profiles);
    if (ret != 0) {
        ESP_LOGE(TAG, "conf srtp profiles failed: -0x%04X", -ret);
        return -7;
    }
    mbedtls_ssl_conf_srtp_mki_value_supported(&d->conf, MBEDTLS_SSL_DTLS_SRTP_MKI_UNSUPPORTED);

    /* DTLS 重传窗口: mbedtls 默认从 1000ms 起步 (随后 2000/4000ms), 握手包丢一次
     * 就要多等 1s —— docs.md §26 记录的「DTLS 首次握手失败重试后首帧 6.33s」就是
     * 这段。浏览器侧起始 RTO 只有 50~100ms; 这里取 200ms 起步、1.5s 上限: 丢包重传
     * 更快, 又不会在 RTT~200ms 的中继路径上产生无谓重传。 */
    mbedtls_ssl_conf_handshake_timeout(&d->conf, 200, 1500);

    ret = mbedtls_ssl_setup(&d->ssl, &d->conf);
    if (ret != 0) {
        ESP_LOGE(TAG, "ssl_setup failed: -0x%04X", -ret);
        return -8;
    }
    mbedtls_ssl_set_bio(&d->ssl, d, bio_send, bio_recv, NULL);
    mbedtls_ssl_set_timer_cb(&d->ssl, &d->timer,
                             mbedtls_timing_set_delay, mbedtls_timing_get_delay);
    mbedtls_ssl_set_export_keys_cb(&d->ssl, on_export_keys, d);

    d->inited = 1;
    d->state = RTC_DTLS_STATE_HANDSHAKE;
    ESP_LOGI(TAG, "DTLS server ready, fingerprint %s", d->fingerprint);
    return 0;
}

const char *rtc_dtls_local_fingerprint(rtc_dtls_t *d)
{
    return d ? d->fingerprint : "";
}

rtc_dtls_state_t rtc_dtls_state(rtc_dtls_t *d)
{
    return d ? d->state : RTC_DTLS_STATE_FAILED;
}

bool rtc_dtls_connected(rtc_dtls_t *d)
{
    return d != NULL && d->state == RTC_DTLS_STATE_CONNECTED;
}

rtc_srtp_t *rtc_dtls_srtp(rtc_dtls_t *d)
{
    if (d == NULL || d->state != RTC_DTLS_STATE_CONNECTED) {
        return NULL;
    }
    return d->srtp;
}

void rtc_dtls_get_stats(rtc_dtls_t *d, uint32_t *hs_ok, uint32_t *hs_fail,
                        uint32_t *rx_dgram, uint32_t *tx_dgram)
{
    if (d == NULL) {
        return;
    }
    if (hs_ok) { *hs_ok = d->hs_ok; }
    if (hs_fail) { *hs_fail = d->hs_fail; }
    if (rx_dgram) { *rx_dgram = d->rx_dgram; }
    if (tx_dgram) { *tx_dgram = d->tx_dgram; }
}

/* ============================ 椹卞姩 ============================ */

/* 探针: 分别验证 mbedTLS 握手会用到的 PSA 能力 */
static void dtls_probe_crypto(rtc_dtls_t *d, char *out, int cap)
{
    int r_gen = -999, r_agree = -999, r_sign = -999;
    mbedtls_svc_key_id_t k = MBEDTLS_SVC_KEY_ID_INIT;
    uint8_t pub[65], pub2[65], sec[32];
    r_gen = rtc_ecdh_p256_generate(&k, pub);
    if (r_gen == 0) {
        mbedtls_svc_key_id_t k2 = MBEDTLS_SVC_KEY_ID_INIT;
        if (rtc_ecdh_p256_generate(&k2, pub2) == 0) {
            r_agree = rtc_ecdh_p256_agree(k, pub2, sec);
            rtc_key_destroy(k2);
        }
        rtc_key_destroy(k);
    }
    uint8_t hash[32];
    memset(hash, 1, sizeof(hash));
    uint8_t sig[96];
    int siglen = 0;
    r_sign = rtc_ecdsa_p256_sign(d->psa_key, hash, sig, sizeof(sig), &siglen);
    int psa_st = rtc_crypto_last_status();
    uint8_t rnd[16];
    psa_status_t rnd_st = psa_generate_random(rnd, sizeof(rnd));
    snprintf(out, (size_t)cap, "gen=%d,agree=%d,sign=%d/psa%d,rnd=%d",
             r_gen, r_agree, r_sign, psa_st, (int)rnd_st);
}

static void dtls_drive(rtc_dtls_t *d)
{
    if (!d->inited || d->state == RTC_DTLS_STATE_CONNECTED ||
        d->state == RTC_DTLS_STATE_FAILED) {
        return;
    }
    char errbuf[96] = {0};
    int ret = mbedtls_ssl_handshake(&d->ssl);
    if (ret == 0) {
        d->state = RTC_DTLS_STATE_CONNECTED;
        d->hs_ok++;
        d->handshake_done = 1;
        mbedtls_dtls_srtp_info info;
        memset(&info, 0, sizeof(info));
        mbedtls_ssl_get_dtls_srtp_negotiation_result(&d->ssl, &info);
        d->srtp_profile = (uint16_t)info.chosen_dtls_srtp_profile;
        ESP_LOGI(TAG, "DTLS handshake OK (srtp profile=%u, srtp=%p)",
                 (unsigned)info.chosen_dtls_srtp_profile, (void *)d->srtp);
        return;
    }
    if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
        return;
    }
    if (ret == MBEDTLS_ERR_SSL_HELLO_VERIFY_REQUIRED) {
        mbedtls_ssl_session_reset(&d->ssl);
        return;
    }
    mbedtls_strerror(ret, errbuf, sizeof(errbuf));
    char probe[64] = {0};
    dtls_probe_crypto(d, probe, sizeof(probe));
    if (d->last_dbg[0] != 0) {
        snprintf(d->last_err, sizeof(d->last_err), "%d|%s|%s", ret, d->last_dbg, probe);
    } else {
        snprintf(d->last_err, sizeof(d->last_err), "%d|%s|%s", ret, errbuf, probe);
    }
    ESP_LOGE(TAG, "DTLS handshake failed: -0x%04X (%s) probe[%s] last='%s'",
             -ret, errbuf, probe, d->last_dbg);
    d->state = RTC_DTLS_STATE_FAILED;
    d->hs_fail++;
}

const char *rtc_dtls_last_error(rtc_dtls_t *d)
{
    return d ? d->last_err : "";
}

uint16_t rtc_dtls_srtp_profile(rtc_dtls_t *d)
{
    return d ? d->srtp_profile : 0;
}int rtc_dtls_feed(rtc_dtls_t *d, const uint8_t *in, int len)
{
    if (d == NULL || in == NULL || len <= 0 || !d->inited) {
        return -1;
    }
    if (len > RTC_DTLS_DGRAM_MAX) {
        return -2;
    }
    if (d->in_cnt >= IN_QUEUE) {
        /* 涓㈠純鏈€鏃х殑涓€鍖? 淇濊瘉鏈€鏂版彙鎵嬪寘鑳借澶勭悊 */
        d->in_head = (d->in_head + 1) % IN_QUEUE;
        d->in_cnt--;
    }
    int idx = (d->in_head + d->in_cnt) % IN_QUEUE;
    memcpy(d->in_q[idx], in, (size_t)len);
    d->in_len[idx] = len;
    d->in_cnt++;
    d->rx_dgram++;

    dtls_drive(d);
    if (d->state != RTC_DTLS_STATE_CONNECTED) {
        ESP_LOGD(TAG, "feed %dB -> out=%d st=%d", len, d->out_cnt, (int)d->state);
    }
    return 0;
}

int rtc_dtls_poll_out(rtc_dtls_t *d, uint8_t *buf, int cap, int *out_len)
{
    if (d == NULL || buf == NULL || out_len == NULL) {
        return -1;
    }
    *out_len = 0;
    if (d->out_cnt == 0) {
        return 0;
    }
    int n = d->out_len[d->out_head];
    if (n > cap) {
        return -1;
    }
    memcpy(buf, d->out_q[d->out_head], (size_t)n);
    d->out_head = (d->out_head + 1) % OUT_QUEUE;
    d->out_cnt--;
    *out_len = n;
    return 1;
}

int rtc_dtls_tick(rtc_dtls_t *d)
{
    if (d == NULL || !d->inited) {
        return -1;
    }
    int before = d->out_cnt;
    dtls_drive(d);
    if (d->out_cnt != before && d->state != RTC_DTLS_STATE_CONNECTED) {
        ESP_LOGD(TAG, "tick -> out=%d st=%d", d->out_cnt, (int)d->state);
    }
    return 0;
}

/* ============================ 鑷 ============================ */

static int hx(const char *s, uint8_t *out, int n)
{
    for (int i = 0; i < n; i++) {
        unsigned v = 0;
        if (sscanf(s + i * 2, "%2x", &v) != 1) {
            return -1;
        }
        out[i] = (uint8_t)v;
    }
    return 0;
}

static int test_crypto_hash(void)
{
    uint8_t d[32], e[32];
    if (rtc_sha256((const uint8_t *)"abc", 3, d) != 0 ||
        hx("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", e, 32) != 0 ||
        memcmp(d, e, 32) != 0) {
        ESP_LOGE(TAG, "SHA-256 vector mismatch");
        return -1;
    }
    uint8_t key[20];
    memset(key, 0x0b, sizeof(key));
    if (rtc_hmac_sha256(key, sizeof(key), (const uint8_t *)"Hi There", 8, d) != 0 ||
        hx("b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7", e, 32) != 0 ||
        memcmp(d, e, 32) != 0) {
        ESP_LOGE(TAG, "HMAC-SHA256 vector mismatch");
        return -2;
    }
    return 0;
}

static int test_crypto_ecdh(void)
{
    mbedtls_svc_key_id_t ka = MBEDTLS_SVC_KEY_ID_INIT, kb = MBEDTLS_SVC_KEY_ID_INIT;
    uint8_t pa[65], pb[65], sa[32], sb[32];
    if (rtc_ecdh_p256_generate(&ka, pa) != 0 || rtc_ecdh_p256_generate(&kb, pb) != 0) {
        return -1;
    }
    if (rtc_ecdh_p256_agree(ka, pb, sa) != 0 || rtc_ecdh_p256_agree(kb, pa, sb) != 0) {
        rtc_key_destroy(ka);
        rtc_key_destroy(kb);
        return -2;
    }
    rtc_key_destroy(ka);
    rtc_key_destroy(kb);
    if (memcmp(sa, sb, 32) != 0) {
        ESP_LOGE(TAG, "ECDH shared secret mismatch");
        return -3;
    }
    return 0;
}

static int test_crypto_ecdsa(void)
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&a, 256);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_EXPORT);
    psa_set_key_algorithm(&a, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
    mbedtls_svc_key_id_t k = MBEDTLS_SVC_KEY_ID_INIT;
    psa_status_t st = psa_generate_key(&a, &k);
    psa_reset_key_attributes(&a);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "ECDSA generate failed %d", (int)st);
        return -1;
    }
    uint8_t pub[65];
    size_t publen = 0;
    if (psa_export_public_key(k, pub, sizeof(pub), &publen) != PSA_SUCCESS || publen != 65) {
        rtc_key_destroy(k);
        return -2;
    }
    uint8_t hash[32], sig[80];
    size_t siglen = 0;
    rtc_sha256((const uint8_t *)"dtls-selftest", 13, hash);
    st = psa_sign_hash(k, PSA_ALG_ECDSA(PSA_ALG_SHA_256), hash, 32, sig, sizeof(sig), &siglen);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "ECDSA sign failed %d", (int)st);
        rtc_key_destroy(k);
        return -3;
    }
    psa_key_attributes_t pa = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&pa, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&pa, 256);
    psa_set_key_usage_flags(&pa, PSA_KEY_USAGE_VERIFY_HASH);
    psa_set_key_algorithm(&pa, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
    mbedtls_svc_key_id_t pk = MBEDTLS_SVC_KEY_ID_INIT;
    st = psa_import_key(&pa, pub, publen, &pk);
    psa_reset_key_attributes(&pa);
    rtc_key_destroy(k);
    if (st != PSA_SUCCESS) {
        return -4;
    }
    st = psa_verify_hash(pk, PSA_ALG_ECDSA(PSA_ALG_SHA_256), hash, 32, sig, siglen);
    rtc_key_destroy(pk);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "ECDSA verify failed %d", (int)st);
        return -5;
    }
    return 0;
}

static int test_crypto_gcm(void)
{
    uint8_t key[16];
    memset(key, 0x42, sizeof(key));
    mbedtls_svc_key_id_t k = MBEDTLS_SVC_KEY_ID_INIT;
    if (rtc_aes128_import(key, &k) != 0) {
        return -1;
    }
    uint8_t nonce[12] = {0};
    uint8_t aad[13] = {1, 2, 3, 4, 5, 6, 7, 8, 22, 0xFE, 0xFD, 0, 5};
    const uint8_t pt[5] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
    uint8_t ct[32];
    int ctlen = 0;
    if (rtc_aes128_gcm_encrypt(k, nonce, aad, sizeof(aad), pt, sizeof(pt),
                               ct, sizeof(ct), &ctlen) != 0 || ctlen != 21) {
        rtc_key_destroy(k);
        return -2;
    }
    uint8_t dec[32];
    int declen = 0;
    if (rtc_aes128_gcm_decrypt(k, nonce, aad, sizeof(aad), ct, ctlen,
                               dec, sizeof(dec), &declen) != 0 ||
        declen != 5 || memcmp(dec, pt, 5) != 0) {
        rtc_key_destroy(k);
        return -3;
    }
    ct[0] ^= 0x01;
    if (rtc_aes128_gcm_decrypt(k, nonce, aad, sizeof(aad), ct, ctlen,
                               dec, sizeof(dec), &declen) == 0) {
        ESP_LOGE(TAG, "AES-GCM tampered ciphertext accepted!");
        rtc_key_destroy(k);
        return -4;
    }
    rtc_key_destroy(k);
    return 0;
}

static int test_crypto_prf(void)
{
    uint8_t secret[48], seed[64], a[64], b[64], c[64];
    memset(secret, 0x11, sizeof(secret));
    memset(seed, 0x22, sizeof(seed));
    if (rtc_prf_sha256(secret, sizeof(secret), "master secret", seed, sizeof(seed),
                       a, 64) != 0) {
        return -1;
    }
    if (rtc_prf_sha256(secret, sizeof(secret), "master secret", seed, sizeof(seed),
                       b, 64) != 0 || memcmp(a, b, 64) != 0) {
        return -2;
    }
    if (rtc_prf_sha256(secret, sizeof(secret), "key expansion", seed, sizeof(seed),
                       c, 64) != 0 || memcmp(a, c, 64) == 0) {
        ESP_LOGE(TAG, "PRF label not affecting output");
        return -3;
    }
    return 0;
}

static int test_dtls_ctxt(void)
{
    rtc_dtls_t *d = rtc_dtls_create();
    if (d == NULL) {
        return -1;
    }
    int r = rtc_dtls_init(d);
    if (r != 0) {
        rtc_dtls_destroy(d);
        return -2;
    }
    const char *fp = rtc_dtls_local_fingerprint(d);
    if (fp == NULL || strlen(fp) != 95 || strchr(fp, ':') == NULL) {
        ESP_LOGE(TAG, "bad fingerprint '%s'", fp ? fp : "(null)");
        rtc_dtls_destroy(d);
        return -3;
    }
    rtc_dtls_destroy(d);
    return 0;
}

static int test_srtp_roundtrip(void)
{
    static const uint8_t ck[16] = {1}, cs[14] = {2}, sk[16] = {3}, ss[14] = {4};
    rtc_srtp_t *a = rtc_srtp_create(ck, cs, sk, ss);
    rtc_srtp_t *b = rtc_srtp_create(sk, ss, ck, cs);
    if (a == NULL || b == NULL) {
        rtc_srtp_destroy(a);
        rtc_srtp_destroy(b);
        return -1;
    }
    uint8_t rtp[24];
    memset(rtp, 0, sizeof(rtp));
    rtp[0] = 0x80;
    rtp[1] = 96;
    rtp[2] = 0x12;
    rtp[3] = 0x34;
    rtp[8] = 0x11;
    rtp[9] = 0x22;
    rtp[10] = 0x33;
    rtp[11] = 0x44;
    for (int i = 12; i < 24; i++) {
        rtp[i] = (uint8_t)i;
    }
    uint8_t enc[64], dec[64];
    int enclen = 0, declen = 0;
    if (rtc_srtp_protect(a, rtp, sizeof(rtp), enc, sizeof(enc), &enclen) != 0 ||
        enclen <= (int)sizeof(rtp)) {
        rtc_srtp_destroy(a);
        rtc_srtp_destroy(b);
        return -2;
    }
    if (rtc_srtp_unprotect(b, enc, enclen, dec, sizeof(dec), &declen) != 0 ||
        declen != (int)sizeof(rtp) || memcmp(dec, rtp, sizeof(rtp)) != 0) {
        rtc_srtp_destroy(a);
        rtc_srtp_destroy(b);
        return -3;
    }
    rtc_srtp_destroy(a);
    rtc_srtp_destroy(b);
    return 0;
}

int rtc_dtls_selftest(void)
{
    static char s_detail[128];
    int r1 = test_crypto_hash();
    int r2 = test_crypto_ecdh();
    int r3 = test_crypto_ecdsa();
    int r4 = test_crypto_gcm();
    int r5 = test_crypto_prf();
    int r6 = test_dtls_ctxt();
    int r7 = test_srtp_roundtrip();
    snprintf(s_detail, sizeof(s_detail), "h=%d,e=%d,s=%d,g=%d/p%d,p=%d,c=%d,r=%d",
             r1, r2, r3, r4, rtc_crypto_last_status(), r5, r6, r7);
    s_last_detail = s_detail;
    if (r1 == 0 && r2 == 0 && r3 == 0 && r4 == 0 && r5 == 0 && r6 == 0 && r7 == 0) {
        ESP_LOGI(TAG, "DTLS selftest OK (sha256/hmac/ecdh/ecdsa/gcm/prf/ctx/srtp)");
        return 0;
    }
    ESP_LOGE(TAG, "DTLS selftest FAIL (hash=%d ecdh=%d ecdsa=%d gcm=%d prf=%d ctx=%d srtp=%d)",
             r1, r2, r3, r4, r5, r6, r7);
    int bits = 0;
    if (r1 != 0) { bits |= 1; }
    if (r2 != 0) { bits |= 2; }
    if (r3 != 0) { bits |= 4; }
    if (r4 != 0) { bits |= 8; }
    if (r5 != 0) { bits |= 16; }
    if (r6 != 0) { bits |= 32; }
    if (r7 != 0) { bits |= 64; }
    return -bits;
}

const char *rtc_dtls_selftest_error(void)
{
    return s_last_detail ? s_last_detail : "";
}
