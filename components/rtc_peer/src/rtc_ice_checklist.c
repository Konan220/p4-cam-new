/**
 * @file rtc_ice_checklist.c
 * @brief ICE 连通性检查状态机
 *
 * 状态流转: FROZEN -> WAITING -> IN_PROGRESS -> SUCCEEDED / FAILED
 * 节奏: 每次 tick 最多发 1 个检查; RTO 250ms 起, 指数退避至 2s; 最多 7 次。
 */
#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "rtc_peer.h"
#include "rtc_str_util.h"
#include "rtc_ice_checklist.h"

#define TAG "RTC_ICE_CL"

#define ICE_RTO_BASE_MS   250
#define ICE_MAX_TX        7
#define ICE_RTO_MAX_MS    2000
/* 失败配对复活间隔: 首次中继建连时浏览器的 TURN allocation 往往还没就绪，
 * 我们早发的 Binding Request 被服务器静默丢弃 -> 配对打满 ICE_MAX_TX 就永久 FAILED，
 * 之后即使通道已可用也不再重试，只能空等浏览器 30s ICE 超时重发 join。
 * 实测: 第一轮 iceTx=14/iceRx=0/iceFail=2 -> 40s 后才连通; 第二次会话仅 866ms。
 * 复活后只要通道就绪就能立刻探通，把首次建连也压回 1s 量级。 */
#define ICE_REVIVE_MS     1200
/* CONTROLLED 侧兜底自选等待: 给对端 USE-CANDIDATE 留 1.5s, 之后自己挑一条已验证的 pair。
 * 见 rtc_ice_checklist_tick 步骤 4 —— 双方都判自己是 CONTROLLED 时谁都不提名,
 * selected 会永远 -1, 媒体就会被发到"第一个候选"(未验证)导致大量丢包。 */
#define ICE_FALLBACK_SELECT_MS 1500
#define STUN_BIND_REQ     0x0001
#define STUN_BIND_SUCCESS 0x0101
#define STUN_BIND_ERROR   0x0111

#define ATTR_USERNAME        0x0006
#define ATTR_MI              0x0008
#define ATTR_XOR_PEER        0x0012
#define ATTR_XOR_MAPPED      0x0020
#define ATTR_PRIORITY        0x0024
#define ATTR_USE_CANDIDATE   0x0025
#define ATTR_ICE_CONTROLLING 0x8029
#define ATTR_ICE_CONTROLLED  0x802A

/* RFC 8445 type preference */
#define TYPE_PREF_HOST   126u
#define TYPE_PREF_SRFLX  100u
#define TYPE_PREF_RELAY  0u

static uint32_t cand_priority(rtc_cand_type_t t)
{
    uint32_t pref;
    switch (t) {
    case RTC_CAND_HOST:  pref = TYPE_PREF_HOST;  break;
    case RTC_CAND_SRFLX: pref = TYPE_PREF_SRFLX; break;
    default:             pref = TYPE_PREF_RELAY; break;
    }
    /* (2^24)*type_pref + (2^8)*local_pref + (256 - component_id) */
    return (pref << 24) | (1u << 8) | 255u;
}

static void sort_pairs_by_priority(rtc_ice_checklist_t *cl);
static void rebuild_pairs(rtc_ice_checklist_t *cl);

static void gen_tid(uint8_t tid[12])
{
    for (int i = 0; i < 12; i++) {
        tid[i] = (uint8_t)esp_random();
    }
}

void rtc_ice_checklist_init(rtc_ice_checklist_t *cl, const char *local_ufrag,
                            const char *local_pwd, bool controlling, uint64_t tie_breaker)
{
    if (cl == NULL) {
        return;
    }
    memset(cl, 0, sizeof(*cl));
    cl->selected = -1;
    cl->controlling = controlling;
    cl->tie_breaker = tie_breaker;
    if (local_ufrag) {
        snprintf(cl->local_ufrag, sizeof(cl->local_ufrag), "%s", local_ufrag);
    }
    if (local_pwd) {
        snprintf(cl->local_pwd, sizeof(cl->local_pwd), "%s", local_pwd);
    }
}

void rtc_ice_checklist_set_remote(rtc_ice_checklist_t *cl, const char *ufrag, const char *pwd)
{
    if (cl == NULL) {
        return;
    }
    if (ufrag) {
        snprintf(cl->remote_ufrag, sizeof(cl->remote_ufrag), "%s", ufrag);
    }
    if (pwd) {
        snprintf(cl->remote_pwd, sizeof(cl->remote_pwd), "%s", pwd);
    }
}

int rtc_ice_checklist_add_local(rtc_ice_checklist_t *cl, const char *ip, uint16_t port,
                                rtc_cand_type_t type)
{
    if (cl == NULL || ip == NULL || cl->n_local >= RTC_ICE_MAX_CAND) {
        return -1;
    }
    rtc_ice_cand_t *c = &cl->local[cl->n_local];
    memset(c, 0, sizeof(*c));
    rtc_copy_str(c->ip, sizeof(c->ip), ip);
    c->port = port;
    c->type = type;
    c->priority = cand_priority(type);
    snprintf(c->foundation, sizeof(c->foundation), "%u", (unsigned)(cl->n_local + 1));
    return cl->n_local++;
}

static void rebuild_pairs(rtc_ice_checklist_t *cl)
{
    /* 按 pair 优先级重排（高优先级先试） */
    sort_pairs_by_priority(cl);
}

int rtc_ice_checklist_add_remote(rtc_ice_checklist_t *cl, const char *ip, uint16_t port,
                                 rtc_cand_type_t type, uint32_t priority)
{
    if (cl == NULL || ip == NULL || cl->n_local == 0) {
        return -1;
    }
    for (int i = 0; i < cl->n_pairs; i++) {
        if (strcmp(cl->pairs[i].remote.ip, ip) == 0 && cl->pairs[i].remote.port == port) {
            return 0;   /* 已存在 */
        }
    }
    int added = 0;
    for (int i = 0; i < cl->n_local && cl->n_pairs < RTC_ICE_MAX_PAIRS; i++) {
        /* 同一网段/同地址族才配对: 简化处理, 一律配对 (relay 也允许) */
        rtc_ice_pair_t *p = &cl->pairs[cl->n_pairs];
        memset(p, 0, sizeof(*p));
        p->local_idx = i;
        rtc_copy_str(p->remote.ip, sizeof(p->remote.ip), ip);
        p->remote.port = port;
        p->remote.type = type;
        p->remote.priority = priority ? priority : cand_priority(type);
        snprintf(p->remote.foundation, sizeof(p->remote.foundation), "%u", (unsigned)(cl->n_pairs + 1));
        uint32_t g = cl->controlling ? cl->local[i].priority : p->remote.priority;
        uint32_t d = cl->controlling ? p->remote.priority : cl->local[i].priority;
        p->priority = rtc_ice_pair_priority(g, d);
        /* 启动后新增的 pair 直接可检（见结构体 started 字段注释） */
        p->state = cl->started ? RTC_PAIR_WAITING : RTC_PAIR_FROZEN;
        cl->n_pairs++;
        added++;
    }
    rebuild_pairs(cl);
    return added;
}

static void sort_pairs_by_priority(rtc_ice_checklist_t *cl)
{
    for (int i = 1; i < cl->n_pairs; i++) {
        rtc_ice_pair_t v = cl->pairs[i];
        int j = i - 1;
        while (j >= 0 && cl->pairs[j].priority < v.priority) {
            cl->pairs[j + 1] = cl->pairs[j];
            j--;
        }
        cl->pairs[j + 1] = v;
    }
}

int rtc_ice_checklist_start(rtc_ice_checklist_t *cl)
{
    if (cl == NULL || cl->n_pairs == 0) {
        return -1;
    }
    for (int i = 0; i < cl->n_pairs; i++) {
        if (cl->pairs[i].state == RTC_PAIR_FROZEN) {
            cl->pairs[i].state = RTC_PAIR_WAITING;
        }
    }
    sort_pairs_by_priority(cl);
    cl->selected = -1;
    cl->started = true;
    cl->started_ms = esp_timer_get_time() / 1000;
    /* 打印本端/对端 ufrag: 对端校验用的是 local_ufrag, 一旦它和浏览器 answer 里的
     * ufrag 不一致(比如复用了上一条会话的 ICE 上下文), 浏览器的检查会被我们拒、
     * 我们的检查也会被浏览器拒 -> 双方都「发了但一个响应都没有」。 */
    ESP_LOGI(TAG, "checklist start (%d pairs, %s) lu=%s ru=%s",
             cl->n_pairs, cl->controlling ? "CONTROLLING" : "CONTROLLED",
             cl->local_ufrag, cl->remote_ufrag);
    return 0;
}

/* select_pair 定义在文件后面 (tick 的兜底自选也要用), 这里前置声明 */
static void select_pair(rtc_ice_checklist_t *cl, rtc_ice_pair_t *p, const char *why);

static uint32_t rto_for(int tx_count)
{
    uint32_t rto = ICE_RTO_BASE_MS;
    for (int i = 0; i < tx_count && rto < ICE_RTO_MAX_MS; i++) {
        rto *= 2;
    }
    return rto > ICE_RTO_MAX_MS ? ICE_RTO_MAX_MS : rto;
}

static int build_check_for(rtc_ice_checklist_t *cl, rtc_ice_pair_t *p, bool use_candidate,
                           uint8_t *buf, int cap, int *out_len)
{
    char username[140];
    snprintf(username, sizeof(username), "%s:%s", cl->remote_ufrag, cl->local_ufrag);
    gen_tid(p->tid);
    rtc_ice_check_params_t cp = {
        .username = username,
        .pwd = cl->remote_pwd,
        .priority = cl->local[p->local_idx].priority,
        .tie_breaker = cl->tie_breaker,
        .controlling = cl->controlling ? 1 : 0,
        .use_candidate = use_candidate ? 1 : 0,
        .tid = p->tid,
    };
    return rtc_ice_build_check(buf, cap, &cp, out_len);
}

static int pair_direct_cost(const rtc_ice_checklist_t *cl, const rtc_ice_pair_t *p)
{
    /* 0 = 两端都是 host (同网段直连), 1 = 有一端是 srflx (公网/NAT 打洞),
     * 2 = 任一端是 relay (数据要绕 TURN 服务器)。 */
    rtc_cand_type_t rt = p->remote.type;
    rtc_cand_type_t lt = (p->local_idx >= 0 && p->local_idx < cl->n_local)
                         ? cl->local[p->local_idx].type : RTC_CAND_RELAY;
    if (rt == RTC_CAND_RELAY || lt == RTC_CAND_RELAY) {
        return 2;
    }
    if (rt == RTC_CAND_HOST && lt == RTC_CAND_HOST) {
        return 0;
    }
    return 1;
}

int rtc_ice_checklist_tick(rtc_ice_checklist_t *cl, int64_t now_ms,
                           uint8_t *buf, int cap, int *out_len,
                           char *dst_ip, int ip_cap, uint16_t *dst_port)
{
    if (cl == NULL || buf == NULL || out_len == NULL) {
        return 0;
    }
    *out_len = 0;

    /* 0. 复活已失败配对: 允许在本会话内反复重试 (对端 relay 通道可能晚到)。
     *    必须在“发起新检查”之前做, 否则白等一个 tick。 */
    for (int i = 0; i < cl->n_pairs; i++) {
        rtc_ice_pair_t *p = &cl->pairs[i];
        if (p->state == RTC_PAIR_FAILED &&
            (now_ms - p->last_tx_ms) >= (int64_t)ICE_REVIVE_MS) {
            p->state = RTC_PAIR_WAITING;
            p->tx_count = 0;
        }
    }

    /* 1. 优先发起新的检查 (并行探测所有候选对, 否则串行重传会拖慢整体收敛) */
    for (int i = 0; i < cl->n_pairs; i++) {
        rtc_ice_pair_t *p = &cl->pairs[i];
        if (p->state != RTC_PAIR_WAITING) {
            continue;
        }
        if (build_check_for(cl, p, false, buf, cap, out_len) != 0) {
            continue;
        }
        p->state = RTC_PAIR_IN_PROGRESS;
        p->tx_count = 1;
        p->last_tx_ms = now_ms;
        cl->checks_sent++;
        if (dst_ip) {
            snprintf(dst_ip, (size_t)ip_cap, "%s", p->remote.ip);
        }
        if (dst_port) {
            *dst_port = p->remote.port;
        }
        return 1;
    }

    /* 2. 处理超时 / 重传 */
    for (int i = 0; i < cl->n_pairs; i++) {
        rtc_ice_pair_t *p = &cl->pairs[i];
        if (p->state != RTC_PAIR_IN_PROGRESS) {
            continue;
        }
        if (now_ms - p->last_tx_ms < (int64_t)rto_for(p->tx_count)) {
            continue;
        }
        if (p->tx_count >= ICE_MAX_TX) {
            p->state = RTC_PAIR_FAILED;
            cl->checks_failed++;
            continue;
        }
        if (build_check_for(cl, p, false, buf, cap, out_len) != 0) {
            continue;
        }
        p->tx_count++;
        p->last_tx_ms = now_ms;
        cl->checks_sent++;
        if (dst_ip) {
            snprintf(dst_ip, (size_t)ip_cap, "%s", p->remote.ip);
        }
        if (dst_port) {
            *dst_port = p->remote.port;
        }
        return 1;
    }

    /* 3. 已选路径时, controlling 端补发 nomination */
    if (cl->selected >= 0 && cl->controlling) {
        rtc_ice_pair_t *p = &cl->pairs[cl->selected];
        if (p->state == RTC_PAIR_SUCCEEDED && !p->nominated &&
            now_ms - p->last_tx_ms >= ICE_RTO_BASE_MS) {
            if (build_check_for(cl, p, true, buf, cap, out_len) == 0) {
                p->tx_count++;
                p->last_tx_ms = now_ms;
                cl->checks_sent++;
                if (dst_ip) {
                    snprintf(dst_ip, (size_t)ip_cap, "%s", p->remote.ip);
                }
                if (dst_port) {
                    *dst_port = p->remote.port;
                }
                return 1;
            }
        }
    }

    /* 4. 兜底自选 (2026-12-04)
     * ⚠️ 只对「真的收到过对端响应」的 pair 生效。
     *   绝不能按「候选类型」去猜一个目标: 实测这样做会挑中浏览器的 srflx 公网地址,
     *   同局域网下打 NAT 回环根本走不通, 页面直接 -x- 无画面 —— 比不选更糟。
     *   没有成功 pair 时保持 selected=-1, 让 peer_addr() 维持原有行为。
     * ⚠️⚠️ 排序必须「先直连、再 rtt」, 不能只比 rtt: 双方同局域网时 relay pair 的
     *   rtt 是绕公网 TURN 服务器的往返(实测被选中后 jit=151ms/rtt=502ms, 整条流
     *   30s 内崩到 remb=46k), 而直连 pair 只要成功过一次就始终更优。relay 只在
     *   没有任何直连成功 pair 时才用。 */
    if (cl->selected < 0 && cl->started && cl->started_ms != 0 &&
        now_ms - cl->started_ms >= ICE_FALLBACK_SELECT_MS) {
        rtc_ice_pair_t *best = NULL;
        int best_cost = 0;
        for (int i = 0; i < cl->n_pairs; i++) {
            rtc_ice_pair_t *p = &cl->pairs[i];
            if (p->state != RTC_PAIR_SUCCEEDED) {
                continue;
            }
            int cost = pair_direct_cost(cl, p);
            if (best == NULL || cost < best_cost ||
                (cost == best_cost && p->rtt_ms < best->rtt_ms)) {
                best = p;
                best_cost = cost;
            }
        }
        if (best != NULL) {
            static const char *why_by_cost[3] = {
                "fallback(self, direct)", "fallback(self, srflx)", "fallback(self, relay)"
            };
            select_pair(cl, best, why_by_cost[best_cost > 2 ? 2 : best_cost]);
        }
    }
    return 0;
}

static rtc_ice_pair_t *find_pair_by_addr(rtc_ice_checklist_t *cl,
                                         const char *ip, uint16_t port)
{
    for (int i = 0; i < cl->n_pairs; i++) {        if (cl->pairs[i].remote.port == port && strcmp(cl->pairs[i].remote.ip, ip) == 0) {
            return &cl->pairs[i];
        }
    }
    return NULL;
}

static rtc_ice_pair_t *find_pair_by_tid(rtc_ice_checklist_t *cl, const uint8_t *tid)
{
    for (int i = 0; i < cl->n_pairs; i++) {
        if (cl->pairs[i].state == RTC_PAIR_IN_PROGRESS &&
            memcmp(cl->pairs[i].tid, tid, 12) == 0) {
            return &cl->pairs[i];
        }
    }
    /* nomination 重发时状态已是 SUCCEEDED, 也需匹配 */
    for (int i = 0; i < cl->n_pairs; i++) {
        if (memcmp(cl->pairs[i].tid, tid, 12) == 0) {
            return &cl->pairs[i];
        }
    }
    return NULL;
}

static void select_pair(rtc_ice_checklist_t *cl, rtc_ice_pair_t *p, const char *why)
{
    int idx = (int)(p - cl->pairs);
    if (cl->selected != idx) {
        cl->selected = idx;
        p->nominated = true;
        ESP_LOGI(TAG, "selected pair %d: %s:%u via %s:%u (rtt %ums, %s)",
                 idx, cl->local[p->local_idx].ip, cl->local[p->local_idx].port,
                 p->remote.ip, p->remote.port, p->rtt_ms, why);
    }
}

int rtc_ice_checklist_on_stun(rtc_ice_checklist_t *cl, const uint8_t *buf, int len,
                              const char *from_ip, uint16_t from_port, int64_t now_ms,
                              uint8_t *resp, int resp_cap, int *resp_len)
{
    if (cl == NULL || buf == NULL || resp_len == NULL) {
        return -1;
    }
    *resp_len = 0;
    uint16_t mtype = 0;
    const uint8_t *tid = NULL;
    if (rtc_stun_msg_type(buf, len, &mtype, &tid) != 0) {
        return -1;
    }

    if (mtype == STUN_BIND_SUCCESS) {
        const uint8_t *mi = NULL;
        uint16_t milen = 0;
        if (rtc_stun_find_attr(buf, len, ATTR_MI, &mi, &milen) == 0) {
            if (rtc_ice_verify_integrity(buf, len, cl->remote_pwd) != 0) {
                /* ⚠️ 限流 WARN(不能是 LOGD, 会被 LOG_MAXIMUM_LEVEL=3 编译掉):
                 * 响应收到但完整性校验失败 = remote_pwd 与浏览器用的不一致,
                 * 表现为「sent 一直涨, recv=0, sel=-1」但媒体还能单向流动。 */
                static uint32_t s_r;
                if (s_r < 3 || (s_r % 50) == 0) {
                    ESP_LOGW(TAG, "drop response: MESSAGE-INTEGRITY mismatch (x%u) from %s:%u pwd=%s",
                             (unsigned)(s_r + 1), from_ip, from_port, cl->remote_pwd);
                }
                s_r++;
                return -2;
            }
        }
        rtc_ice_pair_t *p = find_pair_by_tid(cl, tid);
        if (p == NULL) {
            p = find_pair_by_addr(cl, from_ip, from_port);
        }
        if (p == NULL) {
            static uint32_t s_u;
            if (s_u < 3 || (s_u % 50) == 0) {
                ESP_LOGW(TAG, "unmatched response (x%u) from %s:%u", (unsigned)(s_u + 1),
                         from_ip, from_port);
            }
            s_u++;
            return -3;
        }
        cl->checks_recv++;
        if (p->state == RTC_PAIR_IN_PROGRESS) {
            p->rtt_ms = (uint32_t)(now_ms - p->last_tx_ms);
            p->state = RTC_PAIR_SUCCEEDED;
            ESP_LOGI(TAG, "pair OK %s:%u rtt=%ums", p->remote.ip, p->remote.port, p->rtt_ms);
        }
        /* controlling 端: 完成 nomination; controlled 端: 等待对端 USE-CANDIDATE */
        if (cl->controlling && cl->selected < 0) {
            /* 首条成功即提名 (切换策略由上层按 rtt/优先级决定) */
            select_pair(cl, p, "nominate");
        }
        return 0;
    }

    if (mtype == STUN_BIND_REQ) {
        const uint8_t *un = NULL;
        uint16_t unlen = 0;
        char user[140] = {0};
        if (rtc_stun_find_attr(buf, len, ATTR_USERNAME, &un, &unlen) == 0 && unlen < sizeof(user)) {
            memcpy(user, un, unlen);
        }
        char expect[140];
        snprintf(expect, sizeof(expect), "%s:%s", cl->local_ufrag, cl->remote_ufrag);
        if (user[0] && strcmp(user, expect) != 0) {
            /* ⚠️ 限流 WARN, 不能降成 LOGD: LOG_MAXIMUM_LEVEL=3 会把 LOGD 整体编译掉,
             * 这条一旦不可见, 「checklist 起来了但一个 pair OK 都没有」就完全没法定位
             * (2026-12-04 实测踩过)。前 3 次 + 之后每 50 次打一条。 */
            static uint32_t s_n;
            if (s_n < 3 || (s_n % 50) == 0) {
                ESP_LOGW(TAG, "username mismatch (x%u): got '%s' expect '%s'",
                         (unsigned)(s_n + 1), user, expect);
            }
            s_n++;
            return -4;
        }
        if (rtc_ice_verify_integrity(buf, len, cl->local_pwd) != 0) {
            static uint32_t s_m;
            if (s_m < 3 || (s_m % 50) == 0) {
                ESP_LOGW(TAG, "bad MESSAGE-INTEGRITY (x%u) from %s:%u",
                         (unsigned)(s_m + 1), from_ip, from_port);
            }
            s_m++;
            return -5;
        }

        /* 角色冲突 (RFC 8445 §7.3.1.1) */
        const uint8_t *cv = NULL;
        uint16_t cvlen = 0;
        bool peer_controlling = true;
        if (rtc_stun_find_attr(buf, len, ATTR_ICE_CONTROLLING, &cv, &cvlen) == 0 && cvlen == 8) {
            peer_controlling = true;
        } else if (rtc_stun_find_attr(buf, len, ATTR_ICE_CONTROLLED, &cv, &cvlen) == 0 && cvlen == 8) {
            peer_controlling = false;
        }
        if (peer_controlling == cl->controlling) {
            cl->role_conflicts++;
            uint64_t peer_tb = 0;
            if (cv && cvlen == 8) {
                peer_tb = ((uint64_t)cv[0] << 56) | ((uint64_t)cv[1] << 48) |
                          ((uint64_t)cv[2] << 40) | ((uint64_t)cv[3] << 32) |
                          ((uint64_t)cv[4] << 24) | ((uint64_t)cv[5] << 16) |
                          ((uint64_t)cv[6] << 8) | (uint64_t)cv[7];
            }
            /* 本端 tie-breaker 更大则保持 controlling */
            if (cl->controlling && peer_controlling) {
                if (peer_tb > cl->tie_breaker) {
                    cl->controlling = false;   /* 让位 */
                    ESP_LOGW(TAG, "role conflict -> become CONTROLLED");
                }
            } else {
                cl->controlling = true;
                ESP_LOGW(TAG, "role conflict -> become CONTROLLING");
            }
        }

        /* 加触发检查 (triggered check): 将对应 pair 提前置 WAITING */
        const uint8_t *uc = NULL;
        uint16_t uclen = 0;
        bool want_nominate = (rtc_stun_find_attr(buf, len, ATTR_USE_CANDIDATE, &uc, &uclen) == 0);
        rtc_ice_pair_t *p = find_pair_by_addr(cl, from_ip, from_port);
        if (p == NULL) {
            rtc_ice_checklist_add_remote(cl, from_ip, from_port, RTC_CAND_SRFLX, 0);
            p = find_pair_by_addr(cl, from_ip, from_port);
        }
        if (p != NULL) {
            if (p->state == RTC_PAIR_FROZEN || p->state == RTC_PAIR_FAILED) {
                p->state = RTC_PAIR_WAITING;
                p->tx_count = 0;
            }
            if (want_nominate) {
                p->state = RTC_PAIR_SUCCEEDED;
                select_pair(cl, p, "USE-CANDIDATE from peer");
            }
        }

        /* 回 Binding Success Response */
        uint8_t rip[4] = {0};
        unsigned a = 0, b = 0, c = 0, d = 0;
        if (sscanf(from_ip, "%u.%u.%u.%u", &a, &b, &c, &d) == 4) {
            rip[0] = (uint8_t)a;
            rip[1] = (uint8_t)b;
            rip[2] = (uint8_t)c;
            rip[3] = (uint8_t)d;
        }
        int rl = 0;
        if (rtc_ice_build_response(resp, resp_cap, tid, rip, from_port,
                                   cl->local_pwd, &rl) == 0) {
            *resp_len = rl;
        }
        return 0;
    }

    return -6;   /* 其他类型 (TURN 等) 由上层处理 */
}

bool rtc_ice_checklist_done(const rtc_ice_checklist_t *cl)
{
    return cl != NULL && cl->selected >= 0;
}

const rtc_ice_pair_t *rtc_ice_checklist_selected(const rtc_ice_checklist_t *cl)
{
    if (cl == NULL || cl->selected < 0 || cl->selected >= cl->n_pairs) {
        return NULL;
    }
    return &cl->pairs[cl->selected];
}

bool rtc_ice_checklist_all_failed(const rtc_ice_checklist_t *cl)
{
    if (cl == NULL || cl->n_pairs == 0) {
        return false;
    }
    for (int i = 0; i < cl->n_pairs; i++) {
        if (cl->pairs[i].state != RTC_PAIR_FAILED) {
            return false;
        }
    }
    return true;
}
