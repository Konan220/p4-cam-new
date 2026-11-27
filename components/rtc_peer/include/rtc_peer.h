/**
 * @file rtc_peer.h
 * @brief 自研 WebRTC 基础模块 (第一阶段: RTP 打包 + STUN)
 *
 * 目标: 逐步替换 esp_peer (预编译 libpeer)，先实现可单测的协议层，
 *       再接入 ICE/DTLS/SRTP 与会话状态机。
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 与 esp_peer 状态对齐（后续集成时直接映射） */
typedef enum {
    RTC_PEER_STATE_CLOSED = 0,
    RTC_PEER_STATE_CONNECTING,
    RTC_PEER_STATE_CONNECTED,
    RTC_PEER_STATE_FAILED,
} rtc_peer_state_t;

/* RTP 固定头 (H.264, 无扩展) */
typedef struct {
    uint16_t seq;        /* 序列号, 每包 +1 */
    uint32_t ssrc;
    uint32_t timestamp;  /* 90kHz */
    uint8_t  pt;         /* payload type, 视频通常 96 */
} rtc_rtp_hdr_t;

/**
 * @brief H.264 打包 (单 NAL / FU-A 分片)
 *
 * @param[in]  nal       完整 NAL (含 NAL 头)
 * @param[in]  nal_len   NAL 长度
 * @param[in,out] hdr    RTP 头, 函数内自动递增 seq
 * @param[in]  mtu       单包最大字节 (含 12B RTP 头), 建议 1200
 * @param[out] out       输出缓冲
 * @param[in]  out_cap   输出缓冲容量
 * @param[out] offs      每包在 out 中的偏移 (可为 NULL)
 * @param[out] sizes     每包长度 (可为 NULL)
 * @param[in]  max_pkts  offs/sizes 容量
 *
 * @return 包数 (>0), <0 失败
 */
int rtc_rtp_pack_h264(const uint8_t *nal, int nal_len, rtc_rtp_hdr_t *hdr,
                      int mtu, uint8_t *out, int out_cap,
                      int *offs, int *sizes, int max_pkts);

/**
 * @brief 构造 STUN Binding Request (无属性)
 * @return 写出的字节数 (20), <0 失败
 */
int rtc_stun_build_binding_request(uint8_t *buf, int cap, const uint8_t tid[12]);

/**
 * @brief 解析 STUN Binding Success Response
 * @param[out] ip   映射地址 (网络序 4 字节)
 * @param[out] port 映射端口 (主机序)
 * @return 0 成功, <0 失败
 */
int rtc_stun_parse_binding_response(const uint8_t *buf, int len,
                                    uint8_t ip[4], uint16_t *port);

/**
 * @brief 协议层自检 (RTP FU-A + STUN XOR-MAPPED-ADDRESS)
 * @return 0 全部通过
 */
int rtc_peer_selftest(void);

/** 最近一次自检的失败详情 (逗号分隔 key=ret) */
const char *rtc_peer_selftest_error(void);

/* ==================== RTCP ==================== */

/** 构造 Receiver Report (1 个 report block, 32B) */
int rtc_rtcp_build_rr(uint8_t *buf, int cap, uint32_t ssrc, uint32_t media_ssrc,
                      uint8_t fraction_lost, uint32_t cum_lost, uint32_t ext_highest_seq,
                      uint32_t jitter, uint32_t lsr, uint32_t dlsr);

/** 构造 PLI (12B) */
int rtc_rtcp_build_pli(uint8_t *buf, int cap, uint32_t ssrc, uint32_t media_ssrc);

/** 构造 Generic NACK (16B) */
int rtc_rtcp_build_nack(uint8_t *buf, int cap, uint32_t ssrc, uint32_t media_ssrc,
                        uint16_t pid, uint16_t blp);

/** 解析 RTCP 包头: 输出 PT / FMT / 本包长度 */
int rtc_rtcp_parse(const uint8_t *buf, int len, uint8_t *pt, uint8_t *fmt, int *pkt_len);

/* ==================== SDP ==================== */

typedef struct {
    char ice_ufrag[64];
    char ice_pwd[128];
    char fingerprint[160];
    char setup[16];
    int  video_port;
    int  audio_port;
} rtc_sdp_answer_t;

/** 构造最小可用 offer (H.264 + Opus, BUNDLE, rtcp-mux) */
int rtc_sdp_build_offer(char *buf, int cap, const char *ufrag, const char *pwd,
                        const char *fingerprint, uint32_t session_id);

/** 解析 answer 的 ICE 参数/指纹/端口 */
int rtc_sdp_parse_answer(const char *sdp, rtc_sdp_answer_t *out);

/* ==================== ICE ==================== */

/** 构造带 USERNAME/PRIORITY/MESSAGE-INTEGRITY/FINGERPRINT 的 Binding Request */
int rtc_ice_build_binding_request(uint8_t *buf, int cap, const char *username, const char *pwd,
                                  uint32_t priority, const uint8_t tid[12], int *out_len);

/** 校验 MESSAGE-INTEGRITY (HMAC-SHA1) */
int rtc_ice_verify_integrity(const uint8_t *buf, int len, const char *pwd);

/** 生成 candidate 字符串 (不带 a= 前缀) */
int rtc_ice_build_candidate(char *buf, int cap, const char *foundation, const char *ip,
                            uint16_t port, uint32_t priority, const char *type);

/** RFC 5245 候选对优先级: 2^32*min + 2*max + (G>D) */
uint64_t rtc_ice_pair_priority(uint32_t controlling, uint32_t controlled);

/** 降序排序候选对优先级 (原地) */
void rtc_ice_sort_pairs(uint64_t *prios, int n);

/** 收集 host 候选 (WiFi STA IP + 本地 UDP 端口); 无 IP 返回 -16 */
int rtc_ice_gather_host(uint16_t bind_port, char *ip_out, int cap, uint16_t *port_out);

/** 向 STUN 服务器发 Binding Request 并解析映射地址 */
int rtc_ice_stun_query(const char *server, uint16_t port, int timeout_ms,
                       char *mapped_ip, int cap, uint16_t *mapped_port);

/* ---------- ICE connectivity check (Binding Request with role attrs) ---------- */

typedef struct {
    const char *username;      /* "remote_ufrag:local_ufrag" */
    const char *pwd;           /* remote password (用于 MESSAGE-INTEGRITY) */
    uint32_t    priority;      /* 本地候选优先级 */
    uint64_t    tie_breaker;   /* 角色冲突裁决 */
    int         controlling;   /* 1 = ICE-CONTROLLING, 0 = ICE-CONTROLLED */
    int         use_candidate; /* 1 = 附加 USE-CANDIDATE (nomination) */
    const uint8_t *tid;        /* 12 字节事务 ID */
} rtc_ice_check_params_t;

/** 构造完整 ICE connectivity check */
int rtc_ice_build_check(uint8_t *buf, int cap, const rtc_ice_check_params_t *p, int *out_len);

/** 构造 Binding Success Response (XOR-MAPPED-ADDRESS + MI + FINGERPRINT) */
int rtc_ice_build_response(uint8_t *buf, int cap, const uint8_t tid[12],
                           const uint8_t ip[4], uint16_t port,
                           const char *pwd, int *out_len);

/* ---------- STUN 通用工具 ---------- */

/** 判断是否为 STUN 报文 (前两 bit 为 00 且 magic 正确) */
int rtc_stun_is_stun(const uint8_t *buf, int len);

/** 读取 STUN 消息类型与事务 ID */
int rtc_stun_msg_type(const uint8_t *buf, int len, uint16_t *msg_type, const uint8_t **tid);

/** 查找属性 (返回 0 找到) */
int rtc_stun_find_attr(const uint8_t *buf, int len, uint16_t type,
                       const uint8_t **val, uint16_t *vlen);

/** 解析 XOR-PEER-ADDRESS / XOR-RELAYED-ADDRESS 等地址属性 */
int rtc_stun_parse_xor_addr(const uint8_t *val, uint16_t vlen,
                            uint8_t ip[4], uint16_t *port);

#ifdef __cplusplus
}
#endif
