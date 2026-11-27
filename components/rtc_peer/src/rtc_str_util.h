/**
 * @file rtc_str_util.h
 * @brief 有界字符串拷贝助手。
 *
 * 移植自 p4cam 的 rtc_*.c 里有若干 `snprintf(dst, sizeof(dst), "%s", src)`，
 * 源串来自更大的栈缓冲（如候选解析的 ip[64]），GCC 无法静态证明不截断，
 * 在本项目 `-Werror=format-truncation` 下直接编译失败。用显式截断的助手替代，
 * 语义一致（写满即截断并保证 NUL 结尾）。
 */
#pragma once

#include <stddef.h>
#include <string.h>

static inline void rtc_copy_str(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0) {
        return;
    }
    size_t n = (src != NULL) ? strlen(src) : 0;
    if (n >= cap) {
        n = cap - 1;
    }
    if (n != 0) {
        memcpy(dst, src, n);
    }
    dst[n] = '\0';
}
