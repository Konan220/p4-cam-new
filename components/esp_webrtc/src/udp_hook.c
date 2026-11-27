/**
 * @file udp_hook.c
 * @brief 强符号覆盖 esp_peer 组件的 WEAK udp_socket_sendto (官方设计的可覆盖传输层)
 *
 * ⚠️ managed_components 是托管目录 (随时被 idf.py 重下删除), 禁止修改;
 * esp_peer 把 udp_socket_sendto 声明为 __attribute__((weak)) 就是为了让
 * 用户组件强符号覆盖. 本文件实现:
 *
 *  1) RTP 平滑发包 (治 C5->AP 队列溢出丢包):
 *     同一帧 (相同 RTP ts) 的包间隔 >= RTP_PACE_US (默认 1ms).
 *     原实现 12 个包在 ~10ms 内连发 (瞬时 ~13Mbps 突发, 然后 40ms 空闲),
 *     C5 的 esp_hosted/WiFi TX 队列在突发时溢出 -> 丢包 (NACK 重传也挤在
 *     同一突发里 -> 重传也丢). 平摊后瞬时速率减半, 丢包显著降低.
 *     重传包 (不同 ts) 不限制 -> 快速恢复.
 *     忙等 (esp_rom_delay_us) 是因为 FreeRTOS tick 100Hz (10ms), vTaskDelay
 *     粒度不够; 忙等占用发送任务所在核 ~27%/帧, 喂帧任务在另一核或低优先级,
 *     吞吐不受影响 (仅延迟 +N ms).
 *
 *  2) 诊断: 前 40 个视频 RTP 包头 (seq/ts/marker) + 前 120 次 sendto 耗时.
 *     (2026-08-17 实测: RTP ts 增量 = pts x 300, 300MHz 时钟; 浏览器按到达
 *     时间排期, 该时钟不影响播放, 仅记录备查.)
 */
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <stdatomic.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "esp_peer_types.h"

#define TAG "UDPH"

/* 同帧 RTP 包最小间隔 (2026-10-20 修复文档):
 * 1080p 4Mbps 平均帧 ~20KB = 15 个 RTP 包; 2ms 间隔 -> 单帧发送窗口 ~30ms,
 * 与 25fps (40ms/帧) 匹配, 瞬时峰值被摊平到帧间隔内, C5 SDIO/WiFi TX 队列不再
 * 被整帧突发打满 (原 0.2ms 时 15 包 3ms 内发完, 峰值 >10Mbps)。
 * 实测日志参考: size≈15672B/f 时 snd≈21013us/f (≈2ms/包)。
 * 重传包 (不同 RTP ts) 不限制 -> 快速恢复。
 * 忙等 (esp_rom_delay_us) 是因为 FreeRTOS tick 100Hz (10ms), vTaskDelay 粒度不够;
 * 喂帧任务在另一核/更高优先级, 吞吐不受影响。 */
#define RTP_PACE_US  (2000)

/* 与 esp_peer transport/udp.h 布局一致 (v1.5.3, 由 idf_component.lock 锁定) */
typedef struct {
    int             fd;
    int             ipv6_fd;
    uint32_t        sin6_scope_id;
    esp_peer_addr_t bind_addr;
    long long int   timeout_sec;
    long int        timeout_usec;
    atomic_int      user_count;
} udp_socket_t;

/* ENOBUFS 重试累计 (ABR 采样用, 文档 §12.1⑦) */
static atomic_int s_tx_enobufs = 0;

/* 全局拥塞暂停截止时刻 (esp_timer us): sendto 返回 ENOBUFS 说明 C5 TX 队列已满,
 * 后续所有包先暂停 5ms 再发, 避免“重试->再溢出”的正反馈 (2026-10-20 修复文档)。 */
static atomic_llong s_congest_until = 0;

int udp_tx_enobufs(void)
{
    return atomic_load(&s_tx_enobufs);
}

/* 拥塞时全局暂停 (最多 5ms; 忙等保证 1ms 级精度) */
static inline void udp_congest_wait(void)
{
    int64_t until = atomic_load(&s_congest_until);
    int64_t now = esp_timer_get_time();
    if (until <= now) {
        return;
    }
    int64_t wait = until - now;
    if (wait > 5000) {
        wait = 5000;
    }
    if (wait > 0) {
        esp_rom_delay_us((uint32_t)wait);
    }
}

/* used+retain: 本组件无人直接调用此函数, 默认会被 --gc-sections 丢弃
 * (esp_peer 库内部通过弱符号调用); retain 让链接器保留强版本并覆盖弱版本. */
__attribute__((used, retain))
int udp_socket_sendto(udp_socket_t *udp_socket, esp_peer_addr_t *addr, const uint8_t *buf, int len)
{
    int ret = -1;
    int fd = -1;
    struct sockaddr_storage addr_storage;
    socklen_t addr_len = 0;

    if (addr->family == AF_INET) {
        fd = udp_socket->fd;
        struct sockaddr_in *sin = (struct sockaddr_in *)&addr_storage;
        memset(&addr_storage, 0, sizeof(addr_storage));
        sin->sin_family = AF_INET;
        memcpy(&sin->sin_addr.s_addr, addr->ipv4, 4);
        sin->sin_port = htons(addr->port);
        addr_len = sizeof(struct sockaddr_in);
    } else if (addr->family == AF_INET6) {
        fd = udp_socket->ipv6_fd;
        struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&addr_storage;
        memset(&addr_storage, 0, sizeof(addr_storage));
        sin6->sin6_family = AF_INET6;
        memcpy(&sin6->sin6_addr, addr->ipv6, 16);
        sin6->sin6_port = htons(addr->port);
        sin6->sin6_scope_id = udp_socket->sin6_scope_id;
        addr_len = sizeof(struct sockaddr_in6);
    }

    if (fd < 0) {
        return -1;
    }
    atomic_fetch_add(&udp_socket->user_count, 1);

    /* ---- RTP 平滑发包 (仅视频 RTP: pt 96-127; STUN/DTLS/RTCP 不限制) ---- */
    if (len >= 12 && (buf[1] & 0x7f) >= 96 && (buf[1] & 0x7f) <= 127) {
        uint32_t ts = ((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) |
                      ((uint32_t)buf[6] << 8) | buf[7];
        /* 跨线程统计必须原子 (文档 §12.1⑧): 32 位内核上 64 位读会被撕裂,
         * wait 变成天文数字 -> esp_rom_delay_us 忙等数万秒 -> 线程卡死。 */
        static atomic_uint  s_last_ts = 0;
        static atomic_llong s_last_send = 0;
        int64_t now = esp_timer_get_time();
        if (ts == (uint32_t)atomic_load(&s_last_ts)) {
            int64_t wait = (int64_t)atomic_load(&s_last_send) + RTP_PACE_US - now;
            /* 等待上限兜底: 设计值 0.2ms, 超过 20ms 必为异常读数 -> 直接发包 */
            if (wait > 20000) {
                wait = 20000;
            }
            if (wait > 0) {
                esp_rom_delay_us((uint32_t)wait);
            }
        }
        atomic_store(&s_last_ts, (unsigned)ts);
        atomic_store(&s_last_send, esp_timer_get_time());
    }

    uint32_t retry_count = 0;
RETRY:
    {
        /* 诊断: 前 120 次 sendto 耗时 + 前 40 个视频 RTP 包头 */
        static int s_t_n = 0, s_rtp_n = 0;
        static uint32_t s_diag_last_ts = 0;
        udp_congest_wait();   /* 全局拥塞暂停 (ENOBUFS 后 5ms) */
        int64_t t0 = esp_timer_get_time();
        ret = sendto(fd, buf, len, 0, (struct sockaddr *)&addr_storage, addr_len);
        int64_t dt = esp_timer_get_time() - t0;
        if (s_t_n < 120) {
            s_t_n++;
            ESP_LOGI(TAG, "sendto %dus len=%d", (int)dt, len);
        }
        if (len >= 12 && s_rtp_n < 40 && (buf[1] & 0x7f) >= 96 && (buf[1] & 0x7f) <= 127) {
            uint16_t seq = ((uint16_t)buf[2] << 8) | buf[3];
            uint32_t ts = ((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) |
                          ((uint32_t)buf[6] << 8) | buf[7];
            uint8_t mb = (buf[1] & 0x80) ? 1 : 0;
            s_rtp_n++;
            ESP_LOGI(TAG, "rtp#%d seq=%u ts=%u dts=%d mb=%d pt=%d len=%d",
                     s_rtp_n, seq, ts, (int)(ts - s_diag_last_ts), mb, buf[1] & 0x7f, len);
            s_diag_last_ts = ts;
        }
    }
    if (ret < 0) {
        if (errno == ENOBUFS || errno == 12) {
            atomic_fetch_add(&s_tx_enobufs, 1);   /* ABR 采样: 发送拥塞信号 */
            /* 全局拥塞暂停 5ms: 同一时刻其它发送也先等, 避免风暴式重试 */
            atomic_store(&s_congest_until, esp_timer_get_time() + 5000);
            if (retry_count < 3) {
                retry_count++;
                esp_rom_delay_us(1000);   /* 1ms 级重试 (usleep 会被 100Hz tick 放大到 10ms) */
                goto RETRY;
            }
            atomic_fetch_sub(&udp_socket->user_count, 1);
            return -200;
        }
        if (errno == EBADF) {
            /* peer 重建期间旧 socket 已被关闭: 发送任务可能还在跑 -> 非错误, 静默返回 */
            atomic_fetch_sub(&udp_socket->user_count, 1);
            return -1;
        }
        ESP_LOGE(TAG, "Failed to sendto: %d %s", errno, strerror(errno));
        ret = -1;
    }
    atomic_fetch_sub(&udp_socket->user_count, 1);
    return ret;
}
