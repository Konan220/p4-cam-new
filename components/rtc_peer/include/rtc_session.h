/**
 * @file rtc_session.h
 * @brief 自研 WebRTC 会话层: UDP + ICE + DTLS + SRTP + RTP/RTCP
 *
 * 使用流程:
 *   1. rtc_session_create()
 *   2. rtc_session_build_offer()  → 发给浏览器 (a=setup:actpass)
 *   3. rtc_session_apply_answer() → 应用浏览器 answer
 *   4. rtc_session_start()        → 启动内部收发任务
 *   5. rtc_session_send_video() / send_audio()
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RTC_SESSION_CLOSED = 0,
    RTC_SESSION_CONNECTING,
    RTC_SESSION_CONNECTED,
    RTC_SESSION_FAILED,
} rtc_session_state_t;

typedef struct {
    /* STUN/TURN (可全为 NULL → 仅 host 候选) */
    const char *stun_server;
    uint16_t    stun_port;
    const char *turn_server;
    uint16_t    turn_port;
    const char *turn_user;
    const char *turn_pass;

    /* 负载类型 */
    int video_pt;       /* 默认 96 */
    int audio_pt;       /* 默认 111 */

    /* 回调 */
    void (*on_state)(rtc_session_state_t st, void *ctx);
    void (*on_audio)(const uint8_t *data, int size, uint64_t pts_ms, void *ctx);
    /* 本地候选 (trickle): TURN Allocate 成功后发布 relay 候选给对端 */
    void (*on_local_candidate)(const char *cand, void *ctx);

    void *ctx;
} rtc_session_cfg_t;

typedef struct {
    uint32_t frames_sent;
    uint32_t bytes_sent;
    uint32_t audio_sent;
    uint32_t rtcp_tx;
    uint32_t rtcp_rx;
    uint32_t pli_rx;
    uint32_t nack_rx;
    uint32_t nack_seq_rx;    /* 视频 NACK 请求的重传序号个数 (PID + BLP popcount) */
    /* 浏览器最近一次 REMB 带宽估计 (bps), 0 = 未收到。
     * Chrome 约每 1~2 秒发一次, 是判断「链路能给多少带宽」的第一手信号。 */
    uint32_t remb_bps;
    /* 浏览器 RR (RTCP PT=201) 里的接收质量。
     * ⚠️ 这是设备端唯一能看到的「空口真实丢包」信号 —— ENOBUFS 经 esp_hosted 被吞掉,
     * 编码器/发送队列丢帧也只反映本地拥塞。ABR 必须靠它 (V821 同样用 RR fraction)。 */
    uint32_t rr_frac_lost;   /* 最近一个 RR 报告的丢包率 (0~255, 即 fraction × 256) */
    uint32_t rr_cum_lost;    /* RR 报告里的累计丢包数 */
    uint32_t rr_count;       /* 收到的 RR 数量 (0 表示对端没发 RR) */
    uint32_t rr_jitter_us;   /* RR 报告的到达间隔抖动 */
    uint32_t drop;
    uint32_t tx_err;
    uint32_t ice_pairs;
    uint32_t rtt_ms;
    int      link;      /* 0=none 1=host 2=srflx 3=relay */

    /* 诊断 */
    int      state;
    int      dtls_state;
    uint32_t dtls_ok;
    uint32_t dtls_fail;
    uint32_t dtls_rx;
    uint32_t dtls_tx;
    uint32_t ice_sent;
    uint32_t ice_recv;
    uint32_t ice_fail;
    int      ice_selected;
    char     remote_ip[46];
    uint16_t remote_port;
    char     dtls_err[224];
    char     tx_dbg[128];
    uint16_t srtp_profile;
    /* TURN 状态: 0=idle 1=等401 2=等认证 3=已分配 */
    int      turn_state;
    int      turn_tries;
    int      turn_chan;
    char     turn_relay_ip[46];
    uint16_t turn_relay_port;
} rtc_session_stats_t;

typedef struct rtc_session rtc_session_t;

rtc_session_t *rtc_session_create(const rtc_session_cfg_t *cfg);

/**
 * @brief 同步完成 TURN Allocate (应在发 offer 之前调用)
 *
 * relay 模式的候选必须写进 offer: 若只靠 trickle 补发, 浏览器 connecting 超时后会
 * 重发 join, 设备重建会话时 relay 端口漂移, 旧候选立刻失效 -> ICE 永远 checking。
 * @param timeout_ms 最长等待 (建议 2000)
 * @return 0=已分配 / -1=未分配 (调用方继续, 只是 offer 不含 relay)
 */
int rtc_session_turn_prealloc(rtc_session_t *s, int timeout_ms);

/**
 * @brief 当前会话是否真的在走 TURN 中继路径。
 *        判据: 最近收包的对端地址 == 远端 relay 候选地址。
 *        用于按真实路径分档码率 (打洞直连不该被 TURN 出口带宽限制)。
 * @return 1 = relay 中继, 0 = 直连/未确定
 */
int rtc_session_is_relay(const rtc_session_t *s);
void rtc_session_destroy(rtc_session_t *s);

/** 生成本地 offer (含 candidate / fingerprint / ICE 凭据) */
int rtc_session_build_offer(rtc_session_t *s, char *buf, int cap, int *out_len);

/** 应用远端 answer; 返回 0 成功 */
int rtc_session_apply_answer(rtc_session_t *s, const char *sdp);

/** 添加远端候选 (trickle 用); cand 形如 "candidate:..." */
int rtc_session_add_remote_candidate(rtc_session_t *s, const char *cand);

/** 启动内部任务 (握手 + 收发) */
int rtc_session_start(rtc_session_t *s);

/** 停止 */
void rtc_session_stop(rtc_session_t *s);

rtc_session_state_t rtc_session_state(rtc_session_t *s);
bool rtc_session_connected(rtc_session_t *s);

/** 发送 H.264 NAL (自动 FU-A 分片 + SRTP) */
int rtc_session_send_video(rtc_session_t *s, const uint8_t *nal, int len, uint64_t pts_ms);

/** 发送 Opus 帧 */
int rtc_session_send_audio(rtc_session_t *s, const uint8_t *opus, int len, uint64_t pts_ms);

/** 请求关键帧 (发 PLI) */
int rtc_session_request_keyframe(rtc_session_t *s);

void rtc_session_get_stats(rtc_session_t *s, rtc_session_stats_t *out);

/** 会话层自检 (不联网部分) */
int rtc_session_selftest(void);

#ifdef __cplusplus
}
#endif
