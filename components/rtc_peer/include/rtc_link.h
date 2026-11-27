/**
 * @file rtc_link.h
 * @brief 自研 rtc_peer 传输层与现有信令/编码链路的桥接
 *
 * 仅在 CONFIG_RTC_PEER_USE=y 时参与编译与运行:
 *   - 信令 (MQTT) 的 join/answer/candidate/bye 转给本模块
 *   - 编码后的 H.264 / Opus 帧由本模块通过 rtc_session 发送
 *   - esp_peer 的 offer/candidate 不再发布 (避免双栈竞争)
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*rtc_link_publish_fn)(const char *json);

/** 注入 MQTT 发布函数 (mqtt_signal 提供) */
void rtc_link_set_publish(rtc_link_publish_fn fn);

/** 配置 STUN/TURN (可选) */
void rtc_link_set_stun(const char *server, uint16_t port);
void rtc_link_set_turn(const char *server, uint16_t port,
                       const char *user, const char *pass);

void rtc_link_init(void);
void rtc_link_deinit(void);

/* ---- 信令入口 ---- */
void rtc_link_on_join(void);
void rtc_link_on_answer(const char *sdp);
void rtc_link_on_candidate(const char *cand);
void rtc_link_on_bye(void);

/* ---- 媒体出口 ---- */
bool rtc_link_connected(void);
/**
 * @brief 是否还有会话存在 (不一定已连上: join 之后、DTLS 完成之前也算)。
 *        空闲关编码器用它做判据 —— 只有会话真的销毁了(收到 bye / 显式关闭)才允许
 *        释放编码器, 避免 ICE 短暂抖动时把编码器停掉导致浏览器解码器失步。
 */
bool rtc_link_session_active(void);
int rtc_link_send_video(const uint8_t *data, int size);
int rtc_link_send_audio(const uint8_t *data, int size);

/** 对端请求关键帧 (PLI) 的累计次数; 上层据此强制 IDR */
uint32_t rtc_link_pli_count(void);

/**
 * @brief 浏览器最近一次 REMB 带宽估计 (bps), 0 = 未收到。
 *        Chrome 约每 1~2s 发一次, 是「链路实际能给多少带宽」的第一手信号。
 *        ABR 用它作为有效上限, 比事后靠丢包/PLI 反推早得多。
 */
uint32_t rtc_link_remb_bps(void);

/**
 * @brief 对端发来的 NACK 累计次数 (请求重传的包数)。
 *        NACK 增长快 = 链路在丢包, 是比 PLI/丢帧更早、更灵敏的拥塞信号。
 *        ABR 用它做降档判据。
 */
uint32_t rtc_link_nack_count(void);

/** 诊断 */
void rtc_link_get_stats(uint32_t *frames, uint32_t *bytes, uint32_t *audio,
                        uint32_t *rtcp_tx, uint32_t *rtcp_rx,
                        uint32_t *pli, uint32_t *nack, int *link, uint32_t *rtt);

/** 详细诊断 (供 MQTT 调试面板) */
typedef struct {
    int      state;
    int      dtls_state;
    uint32_t dtls_ok;
    uint32_t dtls_fail;
    uint32_t dtls_rx;
    uint32_t dtls_tx;
    uint32_t ice_pairs;
    uint32_t ice_sent;
    uint32_t ice_recv;
    uint32_t ice_fail;
    int      ice_selected;
    uint32_t rtt_ms;
    int      link;
    uint32_t frames;
    uint32_t bytes;
    uint32_t audio;
    uint32_t rtcp_tx;
    uint32_t rtcp_rx;
    uint32_t pli;
    uint32_t nack;
    uint32_t remb_bps;   /* 浏览器 REMB 带宽估计 (bps), 0=未收到 */
    uint32_t tx_err;
    uint16_t srtp_profile;
    char     tx_dbg[128];
    uint32_t sframes;
    uint32_t sbytes;
    uint32_t try_cnt;
    int      last_ret;
    uint32_t sdrop;
    char     remote_ip[46];
    uint16_t remote_port;
    char     dtls_err[224];
    /* TURN */
    int      turn_state;
    int      turn_tries;
    int      turn_chan;
    char     turn_relay_ip[46];
    uint16_t turn_relay_port;
    int      relay_path;      /* 1 = 实际走 TURN 中继, 0 = 打洞直连 (用于码率分档) */
} rtc_link_debug_t;

void rtc_link_get_debug(rtc_link_debug_t *out);

#ifdef __cplusplus
}
#endif
