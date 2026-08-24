#ifndef SIMPLE_OTA_H
#define SIMPLE_OTA_H

#include "nvs_flash.h"
#include "esp_err.h"
#include <stdbool.h>
#ifdef __cplusplus
extern "C"
{
#endif

// ============================ Config area ============================

// Product name suffix for OTA URL
#define OTA_PRODUCT_SUFFIX "ESP_P4_CAT"

// OTA server URL (required)
#define OTA_SERVER_URL "http://service.app.bunopili.cn/api/ota/upgrade?name=" OTA_PRODUCT_SUFFIX

// 证书配置（HTTPS 使用）
#define OTA_CERTIFICATE_PEM NULL // 对于 HTTP，设置为 NULL

// 是否跳过证书验证（仅 HTTPS 测试环境使用）
#define SKIP_CERT_VERIFY true

// 重试次数
#define MAX_OTA_RETRY 3

    // ============================ 接口区域 ============================

    /**
     * @brief OTA 状态回调函数类型
     * @param state 状态描述
     * @param progress 进度百分比 (0-100)
     * @param error 错误信息（成功时为 NULL）
     */
    typedef void (*ota_callback_t)(const char *state, int progress, const char *error);

    /**
     * @brief 初始化 OTA 组件
     * @param callback 状态回调函数
     * @return esp_err_t 错误码
     */
    esp_err_t init_ota(ota_callback_t callback);

    /**
     * @brief 开始 OTA 更新（使用配置中的默认 URL）
     * @return esp_err_t 错误码
     */
    esp_err_t start_ota_update(void);

    /**
     * @brief 开始 OTA 更新（使用自定义 URL）
     * @param url 固件下载 URL
     * @return esp_err_t 错误码
     */
    esp_err_t start_ota_update_with_url(const char *url);

    /**
     * @brief 停止 OTA 更新
     * @return esp_err_t 错误码
     */
    esp_err_t stop_ota_update(void);

    /**
     * @brief 检查是否有可用更新
     * @param update_available 输出参数，true 表示有更新
     * @return esp_err_t 错误码
     */
    esp_err_t check_ota_update(bool *update_available);

    /**
     * @brief 获取当前固件版本
     * @return 版本字符串
     */
    const char *get_firmware_version(void);

    /**
     * @brief 设置 OTA 服务器证书
     * @param cert_pem 证书 PEM 数据
     */
    void set_ota_certificate(const char *cert_pem);

    /**
     * @brief 设置是否跳过证书验证
     * @param skip true 表示跳过验证
     */
    void set_skip_cert_verify(bool skip);

    /**
     * @brief 设置 OTA 服务器 URL
     * @param url 服务器 URL
     */
    void set_ota_url(const char *url);

/**
 * @brief 设置固件版本号（供 get_firmware_version 返回）
 * @param version 版本字符串
 */
void set_ota_firmware_version(const char *version);

    /**
     * @brief 获取 OTA 状态描述
     * @return 状态描述字符串
     */
    const char *get_ota_status_string(void);

    /**
     * @brief 获取 OTA 进度百分比
     * @return 进度 (0-100)
     */
    int get_ota_progress(void);

    /**
     * @brief 检查 OTA 是否正在进行中
     * @return true 表示正在进行
     */
    bool is_ota_in_progress(void);

    /**
     * @brief 检查是否使用 HTTPS
     * @return true 表示使用 HTTPS
     */
    bool is_using_https(void);

#ifdef __cplusplus
}
#endif

#endif // SIMPLE_OTA_H