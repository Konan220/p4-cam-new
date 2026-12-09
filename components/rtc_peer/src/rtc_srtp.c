/**
 * @file rtc_srtp.c
 * @brief 基于 esp_libsrtp 的 SRTP 双向会话
 *
 * 注意: libsrtp 不允许同一 session 内同时存在 any_inbound 与 any_outbound
 *       通配策略，因此发送/接收各建一个 session。
 */
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "srtp.h"
#include "err.h"
#include "auth.h"
#include "cipher_types.h"
#include "rtc_srtp.h"

#define TAG "RTC_SRTP"

#define MASTER_LEN 30   /* 16B key + 14B salt */

struct rtc_srtp {
    srtp_t out;     /* 设备 -> 浏览器 */
    srtp_t in;      /* 浏览器 -> 设备 */
    int    ready;
    /* ⚠️ libsrtp 的 session 不支持多线程并发 protect/unprotect。
     * RTP 由媒体任务发送、RTCP 由 session 任务发送, 两者并发会在 libsrtp 内部死锁
     * -> 媒体任务卡住 -> V4L2 M2M 输出 buffer 耗尽 -> get_frame() 永久阻塞 (实机复现)。 */
    SemaphoreHandle_t lock;
    /* libsrtp 不保证深拷贝 master key, 必须持久保存 */
    uint8_t master_out[MASTER_LEN];
    uint8_t master_in[MASTER_LEN];
};

static int s_srtp_inited = 0;

static int srtp_global_init(void)
{
    if (s_srtp_inited) {
        return 0;
    }
    srtp_err_status_t st = srtp_init();
    if (st != srtp_err_status_ok) {
        ESP_LOGE(TAG, "srtp_init failed: %d", (int)st);
        return -1;
    }

    /* 一次性算法自检：esp_libsrtp 的 AES-ICM / HMAC-SHA1 是否真的按规范工作。
     * 2026-12-09 起默认后端已换成 P4 硬件 AES/SHA（见 tools/srtp_hw_patch），
     * 自检用 libsrtp 内置测试向量，避免"能连上但画面花屏"这类静默错误。 */
    srtp_err_status_t ct = srtp_cipher_type_self_test(&srtp_aes_icm_128);
    srtp_err_status_t at = srtp_auth_type_self_test(&srtp_hmac);
    if (ct != srtp_err_status_ok || at != srtp_err_status_ok) {
        ESP_LOGE(TAG, "SRTP 算法自检失败: aes_icm_128=%d hmac=%d", (int)ct, (int)at);
        return -1;
    }
    ESP_LOGI(TAG, "SRTP 算法自检通过 (aes_icm_128=%d hmac=%d)", (int)ct, (int)at);

    s_srtp_inited = 1;
    return 0;
}

static srtp_t make_session(uint8_t *master, const uint8_t key[16], const uint8_t salt[14],
                           srtp_ssrc_type_t dir, int *err)
{
    memcpy(master, key, 16);
    memcpy(master + 16, salt, 14);

    srtp_policy_t pol;
    memset(&pol, 0, sizeof(pol));
    srtp_crypto_policy_set_rtp_default(&pol.rtp);
    srtp_crypto_policy_set_rtcp_default(&pol.rtcp);
    pol.ssrc.type = dir;
    pol.ssrc.value = 0;
    pol.key = master;
    pol.window_size = 128;
    pol.allow_repeat_tx = (dir == ssrc_any_outbound) ? 1 : 0;   /* NACK 重传 */
    pol.next = NULL;

    srtp_t session = NULL;
    srtp_err_status_t st = srtp_create(&session, &pol);
    if (st != srtp_err_status_ok) {
        ESP_LOGE(TAG, "srtp_create(%s) failed: %d",
                 dir == ssrc_any_outbound ? "out" : "in", (int)st);
        *err = (int)st;
        return NULL;
    }
    *err = 0;
    return session;
}

rtc_srtp_t *rtc_srtp_create(const uint8_t client_key[16], const uint8_t client_salt[14],
                            const uint8_t server_key[16], const uint8_t server_salt[14])
{
    if (client_key == NULL || client_salt == NULL || server_key == NULL || server_salt == NULL) {
        return NULL;
    }
    if (srtp_global_init() != 0) {
        return NULL;
    }
    rtc_srtp_t *s = (rtc_srtp_t *)calloc(1, sizeof(*s));
    if (s == NULL) {
        return NULL;
    }
    int err = 0;
    /* ⚠️ 诊断开关 SRTP_SWAP_DIR: 出向改用 client 侧密钥。
     * 判据: 若切换后浏览器出现 inbound-rtp, 说明出向密钥方向错 (DTLS 角色判定与 SDP 不一致)。 */
#ifndef SRTP_SWAP_DIR
#define SRTP_SWAP_DIR 0   /* 实测切换无变化, 方向本就正确; 保留开关便于以后排查 */
#endif
#if SRTP_SWAP_DIR
    s->out = make_session(s->master_out, client_key, client_salt, ssrc_any_outbound, &err);
#else
    s->out = make_session(s->master_out, server_key, server_salt, ssrc_any_outbound, &err);
#endif
    if (s->out == NULL) {
        free(s);
        return NULL;
    }
    s->in = make_session(s->master_in, client_key, client_salt, ssrc_any_inbound, &err);
    if (s->in == NULL) {
        srtp_dealloc(s->out);
        free(s);
        return NULL;
    }
    s->lock = xSemaphoreCreateMutex();
    if (s->lock == NULL) {
        srtp_dealloc(s->in);
        srtp_dealloc(s->out);
        free(s);
        return NULL;
    }
    s->ready = 1;
    ESP_LOGI(TAG, "SRTP session ready (AES128_CM_HMAC_SHA1_80)");
    return s;
}

void rtc_srtp_destroy(rtc_srtp_t *s)
{
    if (s == NULL) {
        return;
    }
    if (s->out) {
        srtp_dealloc(s->out);
    }
    if (s->in) {
        srtp_dealloc(s->in);
    }
    if (s->lock) {
        vSemaphoreDelete(s->lock);
    }
    free(s);
}

int rtc_srtp_protect(rtc_srtp_t *s, const uint8_t *rtp, int len,
                     uint8_t *out, int cap, int *out_len)
{
    if (s == NULL || !s->ready || rtp == NULL || out == NULL || out_len == NULL) {
        return -1;
    }
    size_t olen = (size_t)cap;
    if (xSemaphoreTake(s->lock, portMAX_DELAY) != pdTRUE) {
        return -1;
    }
    srtp_err_status_t st = srtp_protect(s->out, rtp, (size_t)len, out, &olen, 0);
    xSemaphoreGive(s->lock);
    if (st != srtp_err_status_ok) {
        return -2;
    }
    *out_len = (int)olen;
    return 0;
}

int rtc_srtp_unprotect(rtc_srtp_t *s, const uint8_t *in, int len,
                       uint8_t *out, int cap, int *out_len)
{
    if (s == NULL || !s->ready || in == NULL || out == NULL || out_len == NULL) {
        return -1;
    }
    size_t olen = (size_t)cap;
    if (xSemaphoreTake(s->lock, portMAX_DELAY) != pdTRUE) {
        return -1;
    }
    srtp_err_status_t st = srtp_unprotect(s->in, in, (size_t)len, out, &olen);
    xSemaphoreGive(s->lock);
    if (st != srtp_err_status_ok) {
        return -2;
    }
    *out_len = (int)olen;
    return 0;
}

int rtc_srtp_protect_rtcp(rtc_srtp_t *s, const uint8_t *rtcp, int len,
                          uint8_t *out, int cap, int *out_len)
{
    if (s == NULL || !s->ready || rtcp == NULL || out == NULL || out_len == NULL) {
        return -1;
    }
    size_t olen = (size_t)cap;
    if (xSemaphoreTake(s->lock, portMAX_DELAY) != pdTRUE) {
        return -1;
    }
    srtp_err_status_t st = srtp_protect_rtcp(s->out, rtcp, (size_t)len, out, &olen, 0);
    xSemaphoreGive(s->lock);
    if (st != srtp_err_status_ok) {
        return -2;
    }
    *out_len = (int)olen;
    return 0;
}

int rtc_srtp_unprotect_rtcp(rtc_srtp_t *s, const uint8_t *in, int len,
                            uint8_t *out, int cap, int *out_len)
{
    if (s == NULL || !s->ready || in == NULL || out == NULL || out_len == NULL) {
        return -1;
    }
    size_t olen = (size_t)cap;
    if (xSemaphoreTake(s->lock, portMAX_DELAY) != pdTRUE) {
        return -1;
    }
    srtp_err_status_t st = srtp_unprotect_rtcp(s->in, in, (size_t)len, out, &olen);
    xSemaphoreGive(s->lock);
    if (st != srtp_err_status_ok) {
        return -2;
    }
    *out_len = (int)olen;
    return 0;
}
