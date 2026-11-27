/*
 * STUN 解析入口守卫（链接期 --wrap）
 *
 * 背景（2026-10-27 P4 Load access fault）：
 *   esp_peer 1.5.3 的 agent_recv_while_parse() 从 UDP 收到任意报文后，
 *   不校验 STUN magic cookie、也不使用 recvfrom 的实际长度，直接调用
 *   stun_parse_msg_buf()。解析器按 header.length(ntohs)+20 作为属性区末尾，
 *   一旦收到 DTLS 记录（16 FE FD ...），字节 2..3 被当成 STUN length=0xFEFD，
 *   解析指针会跳到 1400B 缓冲区之外约 64KB 处，触发 Load access fault
 *   （PC 0x4006d038 / MTVAL 0x30110ae2）。
 *
 * 处理：
 *   在链接期把库内对 stun_parse_msg_buf 的调用重定向到本文件，
 *   先按 STUN/TURN(RFC 5389) 规则做边界与 cookie 校验，非法报文直接丢弃，
 *   合法报文再交给原始解析器。这样无需修改预编译库即可阻断越界。
 *
 * 注意：
 *   - stun_msg_t 的原始报文位于结构体 +92 偏移（由反汇编确认：
 *     agent_recv_while_parse 把 recvfrom 目标设为 msg+92；
 *     stun_parse_msg_buf 读取 length@msg+94、属性@msg+92+offset）。
 *   - 只接受带 magic cookie 的 RFC5389 报文；ICE/TURN 均满足。
 *   - 长度上限取接收缓冲区 1400 - 20，超长报文本来就会被 recvfrom 截断，
 *     继续解析必然越界，直接丢弃更安全。
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "esp_log.h"

#define TAG "STUN_GUARD"

#define STUN_MSG_BUF_OFFSET 92
#define STUN_RECV_BUF_SIZE 1400
#define STUN_HEADER_SIZE 20
#define STUN_MAGIC_COOKIE 0x2112A442u

/* 原始解析器（--wrap 由链接器提供） */
int __real_stun_parse_msg_buf(void *msg);

static bool stun_header_and_attrs_valid(const uint8_t *raw)
{
    uint16_t type = ((uint16_t)raw[0] << 8) | raw[1];
    uint16_t length = ((uint16_t)raw[2] << 8) | raw[3];
    uint32_t cookie = ((uint32_t)raw[4] << 24) | ((uint32_t)raw[5] << 16) |
                      ((uint32_t)raw[6] << 8) | raw[7];

    /* STUN 类型高 2 位必须为 00（RFC5389 §6） */
    if ((type & 0xC000) != 0) {
        return false;
    }
    /* ICE/TURN 使用 RFC5389，必须带 magic cookie */
    if (cookie != STUN_MAGIC_COOKIE) {
        return false;
    }
    /* 属性区长度必须是 4 的倍数，且不能超过实际接收缓冲区 */
    if ((length & 0x3) != 0) {
        return false;
    }
    if (length > (STUN_RECV_BUF_SIZE - STUN_HEADER_SIZE)) {
        return false;
    }

    /* 逐个属性校验长度，防止属性头/属性值越界 */
    uint32_t total = STUN_HEADER_SIZE + length;
    uint32_t off = STUN_HEADER_SIZE;
    while (off + 4 <= total) {
        uint16_t attr_len = ((uint16_t)raw[off + 2] << 8) | raw[off + 3];
        uint32_t adv = 4u + ((attr_len + 3u) & ~3u);
        if (off + adv > total) {
            return false;
        }
        off += adv;
    }
    return off == total;
}

/* 链接锚点：libmain.a 在 libpeer_default.a 之前被扫描，若 main 不引用本对象，
 * 链接器会在处理 libpeer 时才发现 __wrap_stun_parse_msg_buf 未定义。
 * app_main 调用本函数可确保 stun_guard.c.obj 提前从 libmain.a 中被拉出。 */
void stun_guard_link_anchor(void)
{
}

int __wrap_stun_parse_msg_buf(void *msg)
{
    if (msg == NULL) {
        return -1;
    }

    const uint8_t *raw = (const uint8_t *)msg + STUN_MSG_BUF_OFFSET;

    if (!stun_header_and_attrs_valid(raw)) {
        /*
         * 关键：调用方（agent_recv_while_parse / agent_tcp_recv_while_parse）
         * 不检查返回值，若只 return -1，msg->type 可能保留上一次解析的合法值，
         * 后续仍会按旧 type 分发。这里主动把 type/size 置为非法。
         */
        *(uint16_t *)msg = 0;                                    /* type @ +0 */
        *(uint16_t *)((uint8_t *)msg + 1492) = 0;                /* size @ +1492 */

        /* 前 10 次逐条打印，之后每 100 条一次，避免弱网下日志刷屏 */
        static uint32_t s_drop_count;
        if (s_drop_count < 10 || (s_drop_count % 100) == 0) {
            /* 打印前 12 字节，便于确认是 DTLS(16 FE FD) 还是被截断的 STUN/TURN */
            ESP_LOGW(TAG,
                     "drop invalid STUN(#%u): %02x %02x %02x %02x %02x %02x "
                     "%02x %02x %02x %02x %02x %02x (first=%u)",
                     (unsigned)s_drop_count, raw[0], raw[1], raw[2], raw[3],
                     raw[4], raw[5], raw[6], raw[7], raw[8], raw[9], raw[10],
                     raw[11], raw[0]);
        }
        s_drop_count++;
        return -1;
    }

    return __real_stun_parse_msg_buf(msg);
}
