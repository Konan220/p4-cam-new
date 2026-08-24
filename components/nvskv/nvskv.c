#include "nvskv.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "stdlib.h"
#include "string.h"

#define TAG            "NVSKV"
#define NVS_NAMESPACE  "kv_store"
#define MAX_VALUE_SIZE 512
#define BUFFER_COUNT   8 // 使用8个缓冲区轮换，避免多线程冲突

static nvs_handle_t my_nvs_handle = 0;
static int buffer_index = 0;

void nvskv_init(void) {
    esp_err_t ret;

    // 初始化 NVS 闪存
    ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // NVS 分区被截断需要擦除
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // 打开命名空间
    ret = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &my_nvs_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "打开 NVS 命名空间失败: %s", esp_err_to_name(ret));
        return;
    }

    ESP_LOGI(TAG, "NVSKV 初始化成功（线程安全版本）");
}

void nvskv_deinit(void) {
    if (my_nvs_handle) {
        nvs_close(my_nvs_handle);
        my_nvs_handle = 0;
        ESP_LOGI(TAG, "NVSKV 已关闭");
    }
}

void nvsSet(const char *key, const char *value) {
    if (!my_nvs_handle) {
        ESP_LOGE(TAG, "NVSKV 未初始化");
        return;
    }

    if (key == NULL || value == NULL) {
        ESP_LOGE(TAG, "键或值不能为 NULL");
        return;
    }

    size_t key_len = strlen(key);
    if (key_len == 0 || key_len > 15) {
        ESP_LOGE(TAG, "键名无效: 长度必须为1-15字符");
        return;
    }

    esp_err_t ret = nvs_set_str(my_nvs_handle, key, value);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "设置键值失败 [%s]: %s", key, esp_err_to_name(ret));
        return;
    }

    // 提交更改
    ret = nvs_commit(my_nvs_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "提交更改失败: %s", esp_err_to_name(ret));
        return;
    }

    ESP_LOGD(TAG, "设置键值成功 [%s] = \"%s\"", key, value);
}

const char *nvsGet(const char *key) {
    // 使用多个静态缓冲区轮换，避免多线程冲突
    static char value_buffers[BUFFER_COUNT][MAX_VALUE_SIZE];

    // 原子操作获取当前缓冲区索引
    int current_index = __sync_fetch_and_add(&buffer_index, 1) % BUFFER_COUNT;
    char *current_buffer = value_buffers[current_index];
    current_buffer[0] = '\0'; // 清空缓冲区

    if (!my_nvs_handle) {
        ESP_LOGE(TAG, "NVSKV 未初始化");
        return current_buffer;
    }

    if (key == NULL) {
        ESP_LOGE(TAG, "键不能为 NULL");
        return current_buffer;
    }

    size_t key_len = strlen(key);
    if (key_len == 0 || key_len > 15) {
        ESP_LOGE(TAG, "键名无效: 长度必须为1-15字符");
        return current_buffer;
    }

    // 获取字符串长度
    size_t required_size = 0;
    esp_err_t ret = nvs_get_str(my_nvs_handle, key, NULL, &required_size);
    if (ret != ESP_OK) {
        if (ret == ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGD(TAG, "键不存在 [%s]", key);
        } else {
            ESP_LOGE(TAG, "获取键值失败 [%s]: %s", key, esp_err_to_name(ret));
        }
        return current_buffer;
    }

    if (required_size == 0) {
        ESP_LOGW(TAG, "键值为空 [%s]", key);
        return current_buffer;
    }

    if (required_size > MAX_VALUE_SIZE) {
        ESP_LOGW(TAG, "字符串太长 [%s]: 需要 %d, 最大 %d", key, required_size, MAX_VALUE_SIZE);
        return current_buffer;
    }

    // 获取实际数据
    size_t len = MAX_VALUE_SIZE;
    ret = nvs_get_str(my_nvs_handle, key, current_buffer, &len);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "获取字符串失败 [%s]: %s", key, esp_err_to_name(ret));
        current_buffer[0] = '\0';
        return current_buffer;
    }

    ESP_LOGD(TAG, "获取键值成功 [%s] = \"%s\" (缓冲区索引: %d)", key, current_buffer, current_index);
    return current_buffer;
}

void nvsDel(const char *key) {
    if (!my_nvs_handle) {
        ESP_LOGE(TAG, "NVSKV 未初始化");
        return;
    }

    if (key == NULL) {
        ESP_LOGE(TAG, "键不能为 NULL");
        return;
    }

    size_t key_len = strlen(key);
    if (key_len == 0 || key_len > 15) {
        ESP_LOGE(TAG, "键名无效: 长度必须为1-15字符");
        return;
    }

    esp_err_t ret = nvs_erase_key(my_nvs_handle, key);
    if (ret != ESP_OK) {
        if (ret == ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "键不存在 [%s]", key);
        } else {
            ESP_LOGE(TAG, "删除键值失败 [%s]: %s", key, esp_err_to_name(ret));
        }
        return;
    }

    // 提交更改
    ret = nvs_commit(my_nvs_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "提交更改失败: %s", esp_err_to_name(ret));
        return;
    }

    ESP_LOGD(TAG, "删除键值成功 [%s]", key);
}

void nvsClearAll(void) {
    if (!my_nvs_handle) {
        ESP_LOGE(TAG, "NVSKV 未初始化");
        return;
    }

    esp_err_t ret = nvs_erase_all(my_nvs_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "清除所有键值失败: %s", esp_err_to_name(ret));
        return;
    }

    // 提交更改
    ret = nvs_commit(my_nvs_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "提交更改失败: %s", esp_err_to_name(ret));
        return;
    }

    ESP_LOGI(TAG, "所有键值已清除");
}

bool nvsExists(const char *key) {
    if (!my_nvs_handle || key == NULL) {
        return false;
    }

    size_t key_len = strlen(key);
    if (key_len == 0 || key_len > 15) {
        return false;
    }

    size_t size = 0;
    esp_err_t ret = nvs_get_str(my_nvs_handle, key, NULL, &size);
    return (ret == ESP_OK);
}