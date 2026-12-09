/*
 * hmac_hw.c
 *
 * HMAC-SHA1 —— ESP32-P4 硬件 SHA（PSA Crypto）实现。
 *
 * 作用：替换 esp_libsrtp 自带的纯软件 hmac.c + sha1.c 数据面，
 *       接口与 hmac.c 完全一致（start/update/compute 流式语义），
 *       底层 SHA-1 走 PSA → 乐鑫 SHA 外设（CONFIG_MBEDTLS_HARDWARE_SHA=y）。
 *
 * ⚠️ 只由 tools/srtp_hw_patch/apply_srtp_hw_patch.py 注入到
 *    managed_components/espressif__esp_libsrtp/libsrtp/crypto/hash/ 下编译。
 */
#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <string.h>

#include "psa/crypto.h"

#include "alloc.h"
#include "crypto_types.h"
#include "datatypes.h"
#include "err.h"
#include "auth.h"
#include "auth_test_cases.h"
#include "cipher_types.h"

#define SHA1_DIGEST_SIZE 20

srtp_debug_module_t srtp_mod_hmac = {
    false,          /* debugging is off by default */
    "hmac sha-1 hw" /* printable module name       */
};

typedef struct {
    uint8_t ipad[64];
    uint8_t opad[64];
    psa_hash_operation_t op;
    bool op_active;
} srtp_hmac_hw_ctx_t;

static srtp_err_status_t srtp_hmac_alloc(srtp_auth_t **a,
                                         size_t key_len,
                                         size_t out_len)
{
    uint8_t *pointer;
    srtp_hmac_hw_ctx_t *state;

    if (key_len > SHA1_DIGEST_SIZE) {
        return srtp_err_status_bad_param;
    }
    if (out_len > SHA1_DIGEST_SIZE) {
        return srtp_err_status_bad_param;
    }
    if (psa_crypto_init() != PSA_SUCCESS) {
        return srtp_err_status_alloc_fail;
    }

    pointer = (uint8_t *)srtp_crypto_alloc(sizeof(srtp_auth_t) +
                                           sizeof(srtp_hmac_hw_ctx_t));
    if (pointer == NULL) {
        return srtp_err_status_alloc_fail;
    }

    *a = (srtp_auth_t *)pointer;
    (*a)->type = &srtp_hmac;
    (*a)->state = pointer + sizeof(srtp_auth_t);
    (*a)->out_len = out_len;
    (*a)->key_len = key_len;
    (*a)->prefix_len = 0;

    state = (srtp_hmac_hw_ctx_t *)(*a)->state;
    /* memset 0 与 PSA_HASH_OPERATION_INIT（{0}）等价 */
    memset(state, 0, sizeof(*state));
    state->op_active = false;

    return srtp_err_status_ok;
}

static srtp_err_status_t srtp_hmac_dealloc(srtp_auth_t *a)
{
    srtp_hmac_hw_ctx_t *state;

    if (a == NULL) {
        return srtp_err_status_bad_param;
    }
    state = (srtp_hmac_hw_ctx_t *)a->state;
    if (state != NULL && state->op_active) {
        (void)psa_hash_abort(&state->op);
        state->op_active = false;
    }

    octet_string_set_to_zero(a, sizeof(srtp_auth_t) + sizeof(srtp_hmac_hw_ctx_t));
    srtp_crypto_free(a);

    return srtp_err_status_ok;
}

static srtp_err_status_t srtp_hmac_init(void *statev,
                                        const uint8_t *key,
                                        size_t key_len)
{
    srtp_hmac_hw_ctx_t *state = (srtp_hmac_hw_ctx_t *)statev;

    if (key_len > SHA1_DIGEST_SIZE) {
        return srtp_err_status_bad_param;
    }

    for (size_t i = 0; i < key_len; i++) {
        state->ipad[i] = (uint8_t)(key[i] ^ 0x36);
        state->opad[i] = (uint8_t)(key[i] ^ 0x5c);
    }
    for (size_t i = key_len; i < sizeof(state->ipad); i++) {
        state->ipad[i] = 0x36;
        state->opad[i] = 0x5c;
    }

    if (state->op_active) {
        (void)psa_hash_abort(&state->op);
        state->op_active = false;
    }

    return srtp_err_status_ok;
}

static srtp_err_status_t srtp_hmac_start(void *statev)
{
    srtp_hmac_hw_ctx_t *state = (srtp_hmac_hw_ctx_t *)statev;
    psa_status_t st;

    if (state->op_active) {
        (void)psa_hash_abort(&state->op);
        state->op_active = false;
    }

    st = psa_hash_setup(&state->op, PSA_ALG_SHA_1);
    if (st != PSA_SUCCESS) {
        return srtp_err_status_auth_fail;
    }
    st = psa_hash_update(&state->op, state->ipad, sizeof(state->ipad));
    if (st != PSA_SUCCESS) {
        (void)psa_hash_abort(&state->op);
        return srtp_err_status_auth_fail;
    }

    state->op_active = true;
    return srtp_err_status_ok;
}

static srtp_err_status_t srtp_hmac_update(void *statev,
                                          const uint8_t *message,
                                          size_t msg_octets)
{
    srtp_hmac_hw_ctx_t *state = (srtp_hmac_hw_ctx_t *)statev;
    psa_status_t st;

    if (!state->op_active) {
        srtp_err_status_t r = srtp_hmac_start(statev);
        if (r != srtp_err_status_ok) {
            return r;
        }
    }
    if (msg_octets == 0) {
        return srtp_err_status_ok;
    }

    st = psa_hash_update(&state->op, message, msg_octets);
    if (st != PSA_SUCCESS) {
        (void)psa_hash_abort(&state->op);
        state->op_active = false;
        return srtp_err_status_auth_fail;
    }

    return srtp_err_status_ok;
}

static srtp_err_status_t srtp_hmac_compute(void *statev,
                                           const uint8_t *message,
                                           size_t msg_octets,
                                           size_t tag_len,
                                           uint8_t *result)
{
    srtp_hmac_hw_ctx_t *state = (srtp_hmac_hw_ctx_t *)statev;
    uint8_t inner[SHA1_DIGEST_SIZE];
    uint8_t digest[SHA1_DIGEST_SIZE];
    size_t inner_len = 0;
    size_t digest_len = 0;
    psa_status_t st;

    if (tag_len > SHA1_DIGEST_SIZE) {
        return srtp_err_status_bad_param;
    }

    /* 内层：H(ipad || message) */
    if (!state->op_active) {
        srtp_err_status_t r = srtp_hmac_start(statev);
        if (r != srtp_err_status_ok) {
            return r;
        }
    }
    if (msg_octets != 0) {
        st = psa_hash_update(&state->op, message, msg_octets);
        if (st != PSA_SUCCESS) {
            (void)psa_hash_abort(&state->op);
            state->op_active = false;
            return srtp_err_status_auth_fail;
        }
    }
    st = psa_hash_finish(&state->op, inner, sizeof(inner), &inner_len);
    state->op_active = false;
    if (st != PSA_SUCCESS) {
        return srtp_err_status_auth_fail;
    }

    /* 外层：H(opad || inner) */
    st = psa_hash_setup(&state->op, PSA_ALG_SHA_1);
    if (st != PSA_SUCCESS) {
        return srtp_err_status_auth_fail;
    }
    st = psa_hash_update(&state->op, state->opad, sizeof(state->opad));
    if (st == PSA_SUCCESS) {
        st = psa_hash_update(&state->op, inner, inner_len);
    }
    if (st == PSA_SUCCESS) {
        st = psa_hash_finish(&state->op, digest, sizeof(digest), &digest_len);
    } else {
        (void)psa_hash_abort(&state->op);
    }
    if (st != PSA_SUCCESS) {
        return srtp_err_status_auth_fail;
    }

    memcpy(result, digest, tag_len);

    return srtp_err_status_ok;
}

static const char srtp_hmac_description[] =
    "hmac sha-1 authentication function (P4 HW)";

const srtp_auth_type_t srtp_hmac = {
    srtp_hmac_alloc,         /* */
    srtp_hmac_dealloc,       /* */
    srtp_hmac_init,          /* */
    srtp_hmac_compute,       /* */
    srtp_hmac_update,        /* */
    srtp_hmac_start,         /* */
    srtp_hmac_description,   /* */
    &srtp_hmac_test_case_0,  /* */
    SRTP_HMAC_SHA1           /* */
};
