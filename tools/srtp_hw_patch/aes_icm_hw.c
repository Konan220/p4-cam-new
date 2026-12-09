/*
 * aes_icm_hw.c
 *
 * AES Integer Counter Mode —— ESP32-P4 硬件 AES 实现（esp_aes + DMA）。
 *
 * 作用：替换 esp_libsrtp 自带的纯软件 aes_icm.c（Cisco 逐字节/逐块查表实现），
 *       接口、语义、计数器推进方式与软件版完全一致，只是把 AES 块运算交给
 *       P4 的 AES 外设（长度 >512B 走 DMA，≤512B 走寄存器模式）。
 *
 * ⚠️ 只由 tools/srtp_hw_patch/apply_srtp_hw_patch.py 注入到
 *    managed_components/espressif__esp_libsrtp/libsrtp/crypto/cipher/ 下编译，
 *    不要手工改 managed_components（会被依赖重解覆盖）。
 */
#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <string.h>

#include "aes/esp_aes.h"

#include "alloc.h"
#include "crypto_types.h"
#include "datatypes.h"
#include "err.h"
#include "cipher.h"
#include "cipher_test_cases.h"
#include "cipher_types.h"

srtp_debug_module_t srtp_mod_aes_icm = {
    false,         /* debugging is off by default */
    "aes icm hw"   /* printable module name       */
};

typedef struct {
    v128_t counter;       /* 当前计数器块（本方演化）              */
    v128_t offset;        /* key 尾部 salt，作为初始偏移           */
    v128_t stream_block;  /* 当前 16B keystream 块                 */
    size_t nc_off;        /* stream_block 内已消费字节数           */
    size_t key_size;      /* AES key + 14B salt                    */
    esp_aes_context aes;  /* 硬件 AES 上下文                       */
} srtp_aes_icm_hw_ctx_t;

static srtp_err_status_t srtp_aes_icm_alloc(srtp_cipher_t **c,
                                            size_t key_len,
                                            size_t tlen)
{
    srtp_aes_icm_hw_ctx_t *icm;

    (void)tlen;

    if (key_len != SRTP_AES_ICM_128_KEY_LEN_WSALT &&
        key_len != SRTP_AES_ICM_256_KEY_LEN_WSALT) {
        return srtp_err_status_bad_param;
    }

    *c = (srtp_cipher_t *)srtp_crypto_alloc(sizeof(srtp_cipher_t));
    if (*c == NULL) {
        return srtp_err_status_alloc_fail;
    }

    icm = (srtp_aes_icm_hw_ctx_t *)srtp_crypto_alloc(
        sizeof(srtp_aes_icm_hw_ctx_t));
    if (icm == NULL) {
        srtp_crypto_free(*c);
        *c = NULL;
        return srtp_err_status_alloc_fail;
    }

    memset(icm, 0, sizeof(*icm));
    esp_aes_init(&icm->aes);

    (*c)->state = icm;
    if (key_len == SRTP_AES_ICM_256_KEY_LEN_WSALT) {
        (*c)->algorithm = SRTP_AES_ICM_256;
        (*c)->type = &srtp_aes_icm_256;
    } else {
        (*c)->algorithm = SRTP_AES_ICM_128;
        (*c)->type = &srtp_aes_icm_128;
    }

    icm->key_size = key_len;
    (*c)->key_len = key_len;

    return srtp_err_status_ok;
}

static srtp_err_status_t srtp_aes_icm_dealloc(srtp_cipher_t *c)
{
    srtp_aes_icm_hw_ctx_t *ctx;

    if (c == NULL) {
        return srtp_err_status_bad_param;
    }

    ctx = (srtp_aes_icm_hw_ctx_t *)c->state;
    if (ctx != NULL) {
        esp_aes_free(&ctx->aes);
        octet_string_set_to_zero(ctx, sizeof(srtp_aes_icm_hw_ctx_t));
        srtp_crypto_free(ctx);
    }
    srtp_crypto_free(c);

    return srtp_err_status_ok;
}

static srtp_err_status_t srtp_aes_icm_context_init(void *cv,
                                                   const uint8_t *key)
{
    srtp_aes_icm_hw_ctx_t *c = (srtp_aes_icm_hw_ctx_t *)cv;
    size_t base_key_len;
    size_t copy_len;

    if (c->key_size != SRTP_AES_ICM_128_KEY_LEN_WSALT &&
        c->key_size != SRTP_AES_ICM_256_KEY_LEN_WSALT) {
        return srtp_err_status_bad_param;
    }
    base_key_len = c->key_size - SRTP_SALT_LEN;

    v128_set_to_zero(&c->counter);
    v128_set_to_zero(&c->offset);

    copy_len = c->key_size - base_key_len;
    if (copy_len > SRTP_SALT_LEN) {
        copy_len = SRTP_SALT_LEN;
    }
    memcpy(&c->counter, key + base_key_len, copy_len);
    memcpy(&c->offset, key + base_key_len, copy_len);

    /* salt 已单独保存，硬件上下文只吃真正的 AES key */
    if (esp_aes_setkey(&c->aes, key, (unsigned int)(base_key_len * 8)) != 0) {
        v128_set_to_zero(&c->counter);
        v128_set_to_zero(&c->offset);
        return srtp_err_status_cipher_fail;
    }

    c->nc_off = 0;

    return srtp_err_status_ok;
}

static srtp_err_status_t srtp_aes_icm_set_iv(void *cv,
                                             uint8_t *iv,
                                             srtp_cipher_direction_t direction)
{
    srtp_aes_icm_hw_ctx_t *c = (srtp_aes_icm_hw_ctx_t *)cv;
    v128_t nonce;

    (void)direction;

    v128_copy_octet_string(&nonce, iv);
    v128_xor(&c->counter, &c->offset, &nonce);

    /* 每个包从新的计数器开始，丢弃上一包残留的 keystream */
    c->nc_off = 0;

    return srtp_err_status_ok;
}

static srtp_err_status_t srtp_aes_icm_encrypt(void *cv,
                                              const uint8_t *src,
                                              size_t src_len,
                                              uint8_t *dst,
                                              size_t *dst_len)
{
    srtp_aes_icm_hw_ctx_t *c = (srtp_aes_icm_hw_ctx_t *)cv;

    if (*dst_len < src_len) {
        return srtp_err_status_buffer_small;
    }
    *dst_len = src_len;

    /* SRTCP 无加密分支会传 src=NULL/len=0；esp_aes 不接受空指针 */
    if (src_len == 0) {
        return srtp_err_status_ok;
    }

    /* libsrtp 的 KDF 会 in-place 调用（src == dst，生成会话密钥），
     * DMA 同址读写不可靠 → 用小分段（≤64B 走寄存器模式）+ 栈缓冲中转。
     * SRTP 数据面本身是 src != dst，不受影响。 */
    if (src == dst) {
        uint8_t tmp[64];
        size_t off = 0;

        while (off < src_len) {
            size_t n = src_len - off;
            if (n > sizeof(tmp)) {
                n = sizeof(tmp);
            }
            if (esp_aes_crypt_ctr(&c->aes, n, &c->nc_off,
                                  c->counter.v8, c->stream_block.v8,
                                  src + off, tmp) != 0) {
                return srtp_err_status_cipher_fail;
            }
            memcpy(dst + off, tmp, n);
            off += n;
        }
        return srtp_err_status_ok;
    }

    /* 语义与 mbedtls_aes_crypt_ctr 一致：nc_off / stream_block 跨调用保持，
     * 长包（>512B）走 AES-DMA，短包走寄存器模式。 */
    if (esp_aes_crypt_ctr(&c->aes, src_len, &c->nc_off,
                          c->counter.v8, c->stream_block.v8,
                          src, dst) != 0) {
        return srtp_err_status_cipher_fail;
    }

    return srtp_err_status_ok;
}

static const char srtp_aes_icm_128_description[] =
    "AES-128 integer counter mode (P4 HW)";
static const char srtp_aes_icm_256_description[] =
    "AES-256 integer counter mode (P4 HW)";

const srtp_cipher_type_t srtp_aes_icm_128 = {
    srtp_aes_icm_alloc,            /* */
    srtp_aes_icm_dealloc,          /* */
    srtp_aes_icm_context_init,     /* */
    0,                             /* set_aad */
    srtp_aes_icm_encrypt,          /* */
    srtp_aes_icm_encrypt,          /* */
    srtp_aes_icm_set_iv,           /* */
    srtp_aes_icm_128_description,  /* */
    &srtp_aes_icm_128_test_case_0, /* */
    SRTP_AES_ICM_128               /* */
};

const srtp_cipher_type_t srtp_aes_icm_256 = {
    srtp_aes_icm_alloc,            /* */
    srtp_aes_icm_dealloc,          /* */
    srtp_aes_icm_context_init,     /* */
    0,                             /* set_aad */
    srtp_aes_icm_encrypt,          /* */
    srtp_aes_icm_encrypt,          /* */
    srtp_aes_icm_set_iv,           /* */
    srtp_aes_icm_256_description,  /* */
    &srtp_aes_icm_256_test_case_0, /* */
    SRTP_AES_ICM_256               /* */
};
