/**
 * @file mcu_ota_algo.h
 * @brief CH32 OTA 纯算法（无任何 IDF 依赖）—— v3.25 协议切换：hex + CRC32
 *
 * 与 CH32 侧（`User/function/mcuOta/mcuOta.c` 的 `mo_hex_decode()` / `mo_crc32_update()`）
 * 严格同构，两边任何一侧改动都必须同步另一侧（也与 PC 工具 `V30/mcu_ota_test.html` 一致）：
 *   hex ：大写两字符/字节（256B → 512 字符）；CH32 解码接受大小写
 *   CRC32：标准 IEEE 802.3/PNG（poly 0xEDB88320 / init 0xFFFFFFFF / 结果再异或 0xFFFFFFFF），
 *          本函数为增量式；CRC 按“实际字节”累计（末页只算真实长度，不含页内 0xFF 填充）
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

/** hex 编码（大写、无分隔）；返回写入字符数（不含结尾 '\0'），输出缓冲需 ≥ 2*len+1 字节 */
static inline size_t mcu_hex_encode(const uint8_t *in, size_t len, char *out)
{
    static const char H[] = "0123456789ABCDEF";
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        out[o++] = H[in[i] >> 4];
        out[o++] = H[in[i] & 0x0F];
    }
    out[o] = '\0';
    return o;
}

/** CRC32 增量更新（等价于 CH32 的逐字节 `mo_crc32_update`；初值/收尾由调用方处理） */
static inline uint32_t mcu_crc32_update(uint32_t crc, const uint8_t *d, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        crc ^= d[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 1) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
        }
    }
    return crc;
}
