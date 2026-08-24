#ifndef NVSKV_H
#define NVSKV_H

#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize NVSKV component
 */
void nvskv_init(void);

/**
 * @brief Set string key-value pair
 * @param key Key name (max 15 chars)
 * @param value String value
 */
void nvsSet(const char *key, const char *value);

/**
 * @brief Get string value
 * @param key Key name
 * @return Pointer to string value, empty string on failure
 * @note Uses rotating buffers for thread safety
 */
const char *nvsGet(const char *key);

/**
 * @brief Delete key-value pair
 * @param key Key name
 */
void nvsDel(const char *key);

/**
 * @brief Clear all key-value pairs
 */
void nvsClearAll(void);

/**
 * @brief Check if key exists
 * @param key Key name
 * @return true exists, false not found
 */
bool nvsExists(const char *key);

/**
 * @brief Deinitialize NVSKV component
 */
void nvskv_deinit(void);

#ifdef __cplusplus
}
#endif

#endif // NVSKV_H
