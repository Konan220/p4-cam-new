/**
 * @file rtc_crypto.c
 * @brief PSA Crypto 封装: SHA-256 / HMAC / PRF / ECDH / ECDSA / AES-GCM
 */
#include <string.h>
#include "esp_log.h"
#include "mbedtls/pk.h"
#include "rtc_crypto.h"

#define TAG "RTC_CRYPTO"

static int s_ready = 0;
static int s_last_status = 0;

int rtc_crypto_last_status(void)
{
    return s_last_status;
}

void rtc_crypto_set_last_status(int st)
{
    s_last_status = st;
}

int rtc_crypto_ready(void)
{
    if (s_ready) {
        return 0;
    }
    psa_status_t st = psa_crypto_init();
    /* 其他组件 (如 esp_peer) 可能已初始化过 PSA */
    if (st != PSA_SUCCESS && st != PSA_ERROR_BAD_STATE) {
        ESP_LOGE(TAG, "psa_crypto_init failed: %d", (int)st);
        return -1;
    }
    s_ready = 1;
    return 0;
}

int rtc_sha256(const uint8_t *data, int len, uint8_t out[32])
{
    if (rtc_crypto_ready() != 0 || out == NULL || (data == NULL && len > 0)) {
        return -1;
    }
    size_t olen = 0;
    psa_status_t st = psa_hash_compute(PSA_ALG_SHA_256, data, (size_t)len, out, 32, &olen);
    return (st == PSA_SUCCESS && olen == 32) ? 0 : -2;
}

int rtc_sha256_start(rtc_sha256_ctx_t *c)
{
    if (rtc_crypto_ready() != 0 || c == NULL) {
        return -1;
    }
    c->op = psa_hash_operation_init();
    psa_status_t st = psa_hash_setup(&c->op, PSA_ALG_SHA_256);
    if (st != PSA_SUCCESS) {
        return -2;
    }
    c->started = 1;
    return 0;
}

int rtc_sha256_update(rtc_sha256_ctx_t *c, const uint8_t *data, int len)
{
    if (c == NULL || !c->started) {
        return -1;
    }
    psa_status_t st = psa_hash_update(&c->op, data, (size_t)len);
    return st == PSA_SUCCESS ? 0 : -2;
}

int rtc_sha256_peek(const rtc_sha256_ctx_t *c, uint8_t out[32])
{
    if (c == NULL || !c->started || out == NULL) {
        return -1;
    }
    psa_hash_operation_t tmp = psa_hash_operation_init();
    psa_status_t st = psa_hash_clone(&c->op, &tmp);
    if (st != PSA_SUCCESS) {
        return -2;
    }
    size_t olen = 0;
    st = psa_hash_finish(&tmp, out, 32, &olen);
    if (st != PSA_SUCCESS) {
        psa_hash_abort(&tmp);
        return -3;
    }
    return olen == 32 ? 0 : -4;
}

void rtc_sha256_abort(rtc_sha256_ctx_t *c)
{
    if (c != NULL && c->started) {
        psa_hash_abort(&c->op);
        c->started = 0;
    }
}

int rtc_hmac_sha256(const uint8_t *key, int key_len,
                    const uint8_t *data, int len, uint8_t out[32])
{
    if (rtc_crypto_ready() != 0 || key == NULL || key_len <= 0 || out == NULL) {
        return -1;
    }
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_set_key_bits(&attr, (size_t)key_len * 8);
    mbedtls_svc_key_id_t k = MBEDTLS_SVC_KEY_ID_INIT;
    psa_status_t st = psa_import_key(&attr, key, (size_t)key_len, &k);
    psa_reset_key_attributes(&attr);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "hmac import key failed: %d (len=%d)", (int)st, key_len);
        return -2;
    }
    size_t olen = 0;
    st = psa_mac_compute(k, PSA_ALG_HMAC(PSA_ALG_SHA_256), data, (size_t)len,
                         out, 32, &olen);
    rtc_key_destroy(k);
    return (st == PSA_SUCCESS && olen == 32) ? 0 : -3;
}

/* PRF 内部 HMAC 复用同一个 key, 避免反复导入 */
typedef struct {
    mbedtls_svc_key_id_t key;
    int ok;
} prf_hmac_t;

static int prf_hmac_open(prf_hmac_t *h, const uint8_t *secret, int slen)
{
    h->ok = 0;
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_set_key_bits(&attr, (size_t)slen * 8);
    h->key = MBEDTLS_SVC_KEY_ID_INIT;
    psa_status_t st = psa_import_key(&attr, secret, (size_t)slen, &h->key);
    psa_reset_key_attributes(&attr);
    if (st != PSA_SUCCESS) {
        return -1;
    }
    h->ok = 1;
    return 0;
}

static int prf_hmac_calc(prf_hmac_t *h, const uint8_t *data, int len, uint8_t out[32])
{
    if (!h->ok) {
        return -1;
    }
    size_t olen = 0;
    psa_status_t st = psa_mac_compute(h->key, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                                      data, (size_t)len, out, 32, &olen);
    return (st == PSA_SUCCESS && olen == 32) ? 0 : -2;
}

static void prf_hmac_close(prf_hmac_t *h)
{
    if (h->ok) {
        rtc_key_destroy(h->key);
        h->ok = 0;
    }
}

int rtc_prf_sha256(const uint8_t *secret, int secret_len, const char *label,
                   const uint8_t *seed, int seed_len, uint8_t *out, int out_len)
{
    if (rtc_crypto_ready() != 0 || secret == NULL || secret_len <= 0 ||
        label == NULL || out == NULL || out_len <= 0) {
        return -1;
    }
    size_t ll = strlen(label);
    if (ll + (size_t)seed_len > 160) {
        return -2;
    }
    uint8_t label_seed[192];
    memcpy(label_seed, label, ll);
    if (seed_len > 0 && seed != NULL) {
        memcpy(label_seed + ll, seed, (size_t)seed_len);
    }
    int ls_len = (int)ll + seed_len;

    prf_hmac_t h;
    if (prf_hmac_open(&h, secret, secret_len) != 0) {
        return -3;
    }

    uint8_t a[32];
    int ret = 0;
    if (prf_hmac_calc(&h, label_seed, ls_len, a) != 0) {   /* A(1) */
        ret = -4;
        goto done;
    }
    int written = 0;
    while (written < out_len) {
        /* HMAC(secret, A(i) || label_seed) */
        uint8_t buf[32 + 192];
        memcpy(buf, a, 32);
        memcpy(buf + 32, label_seed, (size_t)ls_len);
        uint8_t blk[32];
        if (prf_hmac_calc(&h, buf, 32 + ls_len, blk) != 0) {
            ret = -5;
            goto done;
        }
        int n = out_len - written;
        if (n > 32) {
            n = 32;
        }
        memcpy(out + written, blk, (size_t)n);
        written += n;
        if (written >= out_len) {
            break;
        }
        /* A(i+1) = HMAC(secret, A(i)) */
        uint8_t next[32];
        if (prf_hmac_calc(&h, a, 32, next) != 0) {
            ret = -6;
            goto done;
        }
        memcpy(a, next, 32);
    }
done:
    prf_hmac_close(&h);
    return ret;
}

int rtc_ecdh_p256_generate(mbedtls_svc_key_id_t *key, uint8_t pub[65])
{
    if (rtc_crypto_ready() != 0 || key == NULL || pub == NULL) {
        return -1;
    }
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DERIVE | PSA_KEY_USAGE_EXPORT);
    psa_set_key_algorithm(&attr, PSA_ALG_ECDH);
    *key = MBEDTLS_SVC_KEY_ID_INIT;
    psa_status_t st = psa_generate_key(&attr, key);
    psa_reset_key_attributes(&attr);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "ecdh generate failed: %d", (int)st);
        return -2;
    }
    size_t olen = 0;
    st = psa_export_public_key(*key, pub, 65, &olen);
    if (st != PSA_SUCCESS || olen != 65) {
        ESP_LOGE(TAG, "ecdh export pub failed: %d olen=%u", (int)st, (unsigned)olen);
        rtc_key_destroy(*key);
        return -3;
    }
    return 0;
}

int rtc_ecdh_p256_agree(mbedtls_svc_key_id_t key, const uint8_t peer_pub[65], uint8_t secret[32])
{
    if (rtc_crypto_ready() != 0 || peer_pub == NULL || secret == NULL) {
        return -1;
    }
    size_t olen = 0;
    psa_status_t st = psa_raw_key_agreement(PSA_ALG_ECDH, key, peer_pub, 65,
                                            secret, 32, &olen);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "ecdh agree failed: %d", (int)st);
        return -2;
    }
    if (olen < 32) {
        /* 前导零被裁剪: 左移补齐 */
        uint8_t tmp[32] = {0};
        memcpy(tmp + (32 - olen), secret, olen);
        memcpy(secret, tmp, 32);
    }
    return 0;
}

void rtc_key_destroy(mbedtls_svc_key_id_t key)
{
    psa_destroy_key(key);
}

int rtc_ecdsa_p256_import(const uint8_t raw[32], mbedtls_svc_key_id_t *key)
{
    if (rtc_crypto_ready() != 0 || raw == NULL || key == NULL) {
        return -1;
    }
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH);
    psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
    *key = MBEDTLS_SVC_KEY_ID_INIT;
    psa_status_t st = psa_import_key(&attr, raw, 32, key);
    psa_reset_key_attributes(&attr);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "ecdsa import failed: %d", (int)st);
        return -2;
    }
    return 0;
}

int rtc_ecdsa_p256_sign(mbedtls_svc_key_id_t key, const uint8_t hash[32],
                        uint8_t *sig, int cap, int *sig_len)
{
    if (rtc_crypto_ready() != 0 || hash == NULL || sig == NULL || sig_len == NULL) {
        return -1;
    }
    size_t olen = 0;
    /* 先试精确 SHA-256 (与证书私钥 policy 一致), 失败再试 deterministic */
    psa_status_t st = psa_sign_hash(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256),
                                    hash, 32, sig, (size_t)cap, &olen);
    if (st != PSA_SUCCESS) {
        st = psa_sign_hash(key, MBEDTLS_PK_ALG_ECDSA(PSA_ALG_SHA_256),
                           hash, 32, sig, (size_t)cap, &olen);
    }
    if (st != PSA_SUCCESS) {
        st = psa_sign_hash(key, MBEDTLS_PK_ALG_ECDSA(PSA_ALG_ANY_HASH),
                           hash, 32, sig, (size_t)cap, &olen);
    }
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "ecdsa sign failed: %d", (int)st);
        s_last_status = (int)st;
        return -2;
    }
    *sig_len = (int)olen;
    return 0;
}

int rtc_aes128_import(const uint8_t key[16], mbedtls_svc_key_id_t *out)
{
    if (rtc_crypto_ready() != 0 || key == NULL || out == NULL) {
        return -1;
    }
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, 128);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_GCM);
    *out = MBEDTLS_SVC_KEY_ID_INIT;
    psa_status_t st = psa_import_key(&attr, key, 16, out);
    psa_reset_key_attributes(&attr);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "aes import failed: %d", (int)st);
        s_last_status = (int)st;
        return -2;
    }
    return 0;
}

int rtc_aes128_gcm_encrypt(mbedtls_svc_key_id_t key, const uint8_t nonce[12],
                           const uint8_t *aad, int aad_len,
                           const uint8_t *pt, int pt_len,
                           uint8_t *out, int cap, int *out_len)
{
    if (rtc_crypto_ready() != 0 || nonce == NULL || out == NULL || out_len == NULL ||
        pt_len < 0 || cap < pt_len + 16) {
        ESP_LOGE(TAG, "gcm enc precheck failed (cap=%d pt=%d)", cap, pt_len);
        return -1;
    }
    size_t olen = 0;
    psa_status_t st = psa_aead_encrypt(key, PSA_ALG_GCM, nonce, 12,
                                       aad, (size_t)aad_len,
                                       pt, (size_t)pt_len,
                                       out, (size_t)cap, &olen);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "gcm encrypt failed: %d", (int)st);
        s_last_status = (int)st;
        return -2;
    }
    if (olen != (size_t)(pt_len + 16)) {
        ESP_LOGW(TAG, "gcm enc out_len=%u (expect %d)", (unsigned)olen, pt_len + 16);
        s_last_status = (int)olen;
    }
    *out_len = (int)olen;
    return 0;
}

int rtc_aes128_gcm_decrypt(mbedtls_svc_key_id_t key, const uint8_t nonce[12],
                           const uint8_t *aad, int aad_len,
                           const uint8_t *ct, int ct_len,
                           uint8_t *out, int cap, int *out_len)
{
    if (rtc_crypto_ready() != 0 || nonce == NULL || ct == NULL || out == NULL ||
        out_len == NULL || ct_len < 16) {
        return -1;
    }
    size_t olen = 0;
    psa_status_t st = psa_aead_decrypt(key, PSA_ALG_GCM, nonce, 12,
                                       aad, (size_t)aad_len,
                                       ct, (size_t)ct_len,
                                       out, (size_t)cap, &olen);
    if (st != PSA_SUCCESS) {
        s_last_status = (int)st;
        return -2;
    }
    *out_len = (int)olen;
    return 0;
}
