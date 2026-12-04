/**
 * @file rtc_ice_checklist.h
 * @brief ICE 连通性检查状态机 (RFC 8445 精简实现)
 *
 * 负责: 候选对排序 / 周期性 Binding Request / 超时重传 /
 *       角色冲突裁决 / nomination / 选中传输路径。
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RTC_ICE_MAX_CAND    8
#define RTC_ICE_MAX_PAIRS   16

typedef enum {
    RTC_CAND_HOST = 0,
    RTC_CAND_SRFLX,
    RTC_CAND_RELAY,
} rtc_cand_type_t;

typedef struct {
    char            ip[46];
    uint16_t        port;
    rtc_cand_type_t type;
    uint32_t        priority;
    char            foundation[16];
} rtc_ice_cand_t;

typedef enum {
    RTC_PAIR_FROZEN = 0,
    RTC_PAIR_WAITING,
    RTC_PAIR_IN_PROGRESS,
    RTC_PAIR_SUCCEEDED,
    RTC_PAIR_FAILED,
} rtc_pair_state_t;

typedef struct {
    int             local_idx;      /* 指向 cl->local[] */
    rtc_ice_cand_t  remote;
    uint64_t        priority;
    rtc_pair_state_t state;
    int             tx_count;
    int64_t         last_tx_ms;
    uint32_t        rtt_ms;
    bool            nominated;      /* 已完成 nomination */
    uint8_t         tid[12];        /* 最近一次检查的事务 ID */
} rtc_ice_pair_t;

typedef struct {
    rtc_ice_cand_t   local[RTC_ICE_MAX_CAND];
    int              n_local;
    rtc_ice_pair_t   pairs[RTC_ICE_MAX_PAIRS];
    int              n_pairs;

    char             local_ufrag[64];
    char             local_pwd[128];
    char             remote_ufrag[64];
    char             remote_pwd[128];

    bool             controlling;
    uint64_t         tie_breaker;
    int              selected;      /* pairs[] 索引, -1 未选中 */
    /* ⚠️ 已启动标记: 启动后**新加入**的 pair 必须直接进 WAITING, 否则永远是 FROZEN
     * -> 后补的 relay 候选（trickle / SDP 内嵌晚到）永远不会被检查,
     * 实测表现为中继模式停在 checking、浏览器一直黑屏。 */
    bool             started;
    int64_t          started_ms;    /* checklist start 时刻: CONTROLLED 兜底自选的计时基准 */

    /* 统计 */
    uint32_t         checks_sent;
    uint32_t         checks_recv;
    uint32_t         checks_failed;
    uint32_t         role_conflicts;
} rtc_ice_checklist_t;

/** 初始化 (本地凭据 + 角色) */
void rtc_ice_checklist_init(rtc_ice_checklist_t *cl, const char *local_ufrag,
                            const char *local_pwd, bool controlling, uint64_t tie_breaker);

/** 设置远端凭据 */
void rtc_ice_checklist_set_remote(rtc_ice_checklist_t *cl, const char *ufrag, const char *pwd);

/** 添加本地 candidate (自动按类型给出优先级) */
int rtc_ice_checklist_add_local(rtc_ice_checklist_t *cl, const char *ip, uint16_t port,
                                rtc_cand_type_t type);

/** 添加远端 candidate, 自动与所有本地候选配对 */
int rtc_ice_checklist_add_remote(rtc_ice_checklist_t *cl, const char *ip, uint16_t port,
                                 rtc_cand_type_t type, uint32_t priority);

/** 开始检查: 所有 pair 由 FROZEN 转 WAITING 并按优先级排序 */
int rtc_ice_checklist_start(rtc_ice_checklist_t *cl);

/**
 * @brief 推进状态机; 返回 1 表示 buf 中已写好待发报文
 * @param[out] dst_ip   目标地址
 * @param[out] dst_port 目标端口
 */
int rtc_ice_checklist_tick(rtc_ice_checklist_t *cl, int64_t now_ms,
                           uint8_t *buf, int cap, int *out_len,
                           char *dst_ip, int ip_cap, uint16_t *dst_port);

/**
 * @brief 处理收到的 STUN 报文 (响应或请求)
 * @param[out] resp     若为请求, 写入需回发的响应
 * @param[out] resp_len 响应长度; 0 表示无需回发
 * @return 0 已处理, <0 忽略
 */
int rtc_ice_checklist_on_stun(rtc_ice_checklist_t *cl, const uint8_t *buf, int len,
                              const char *from_ip, uint16_t from_port, int64_t now_ms,
                              uint8_t *resp, int resp_cap, int *resp_len);

/** 是否已选出可用路径 */
bool rtc_ice_checklist_done(const rtc_ice_checklist_t *cl);

/** 返回当前选中 pair (无则 NULL) */
const rtc_ice_pair_t *rtc_ice_checklist_selected(const rtc_ice_checklist_t *cl);

/** 全部 pair 是否已失败 */
bool rtc_ice_checklist_all_failed(const rtc_ice_checklist_t *cl);

#ifdef __cplusplus
}
#endif
