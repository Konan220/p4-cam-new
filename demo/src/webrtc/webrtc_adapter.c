#include "webrtc/webrtc_adapter.h"
#include "core/media.h"
#include "core/events.h"
#include "core/log.h"
#include "core/services.h"
#include "core/util.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/prctl.h>

#ifdef CAMERA_APP_HAVE_METARTC_LINKED
#include <yangrtc/YangPeerConnection.h>
#include <yangrtc/YangPeerInfo.h>
#endif

#define TAG "WEBRTC"

#ifdef CAMERA_APP_HAVE_FRESH_METARTC_SOURCE
#define WEBRTC_BACKEND "metaRTC:fresh-source"
#else
#define WEBRTC_BACKEND "none"
#endif

#ifndef CAMERA_APP_WEBRTC_DTLS_STACK
#define CAMERA_APP_WEBRTC_DTLS_STACK "mbedtls+libsrtp"
#endif

static int g_initialized;
static webrtc_audio_rx_cb_t g_audio_rx_cb;

#ifdef CAMERA_APP_HAVE_METARTC_LINKED
#define WEBRTC_LINKED true
#define WEBRTC_LINKED_TEXT "true"
#else
#define WEBRTC_LINKED false
#define WEBRTC_LINKED_TEXT "false"
#endif

#ifdef CAMERA_APP_HAVE_METARTC_LINKED
typedef struct {
    pthread_mutex_t lock;
    YangPeerConnection peer;
    YangPacer pacer;
    app_context_t *ctx;
    int active;
    int connected;      /* 1 after Yang_Conn_State_Connected */
    int pacer_active;
    int next_uid;
    int accept_callbacks; /* 0 during destroy, 1 when peer is stable */
    int peer_created;     /* 1 after yang_create_peerConnection succeeded */
    app_video_codec_t video_codec;
    unsigned long video_frames_sent;
    unsigned long video_frames_dropped;
    unsigned long audio_frames_sent;
    unsigned long audio_frames_dropped;
} webrtc_state_t;

static webrtc_state_t g_webrtc = { PTHREAD_MUTEX_INITIALIZER, {0}, {0}, NULL, 0, 0, 0, 1, APP_VIDEO_CODEC_H264, 0, 0 };

/* ---- Zombie peer cleanup (async, never blocks MQTT thread) ----
 * When a new offer arrives and an old peer still exists, we move the
 * old peer+pacer into g_zombie and spawn a short-lived thread that
 * waits 3s for metaRTC internal threads to drain, then destroys them.
 * This keeps the MQTT thread zero-latency.  Match OLD's reset grace. */
static struct {
    YangPeerConnection peer;
    YangPacer          pacer;
    int                pending;
    int                pacer_pending;
    pthread_t          thread;
    pthread_mutex_t    lock;
} g_zombie = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
};

static void *zombie_cleanup_thread(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_zombie.lock);
    if (g_zombie.pacer_pending) {
        yang_destroy_pacer(&g_zombie.pacer);
        memset(&g_zombie.pacer, 0, sizeof(g_zombie.pacer));
        g_zombie.pacer_pending = 0;
    }
    if (g_zombie.pending) {
        if (g_zombie.peer.peer.conn) {
            g_zombie.peer.close(&g_zombie.peer.peer);
            g_zombie.peer.peer.conn = NULL; /* prevent double-close in yang_destroy_peerConnection */
        }
        yang_destroy_peerConnection(&g_zombie.peer);
        memset(&g_zombie.peer, 0, sizeof(g_zombie.peer));
        g_zombie.pending = 0;
    }
    pthread_mutex_unlock(&g_zombie.lock);
    return NULL;
}

static void zombie_handoff(YangPeerConnection *peer, YangPacer *pacer, int has_pacer)
{
    pthread_mutex_lock(&g_zombie.lock);
    if (g_zombie.pending || g_zombie.pacer_pending) {
        /* Previous zombie hasn't been cleaned yet — force-join */
        pthread_mutex_unlock(&g_zombie.lock);
        pthread_join(g_zombie.thread, NULL);
        pthread_mutex_lock(&g_zombie.lock);
    }
    memcpy(&g_zombie.peer, peer, sizeof(*peer));
    /* After memcpy, the zombie's internal RtcSession still holds raw pointers
     * to peerInfo/peerCallback in the *original* g_webrtc.peer, which will be
     * reused for the next connection.  Fix them to point to the zombie's own
     * copies so callbacks from the zombie don't alias the new peer. */
    yang_peer_fix_callback_ptrs(&g_zombie.peer.peer);
    g_zombie.pending = 1;
    if (has_pacer) {
        memcpy(&g_zombie.pacer, pacer, sizeof(*pacer));
        g_zombie.pacer_pending = 1;
    }
    pthread_mutex_unlock(&g_zombie.lock);
    pthread_create(&g_zombie.thread, NULL, zombie_cleanup_thread, NULL);
    pthread_detach(g_zombie.thread);
}

/* ---- Async WebRTC event publisher queue ----
 * metaRTC fires ICE/state callbacks from its own internal threads.
 * Calling app_publish_event (which does MQTT send) directly from those
 * callbacks can block the metaRTC ICE state machine and deadlock with
 * the MQTT receive thread competing for g_mqtt.lock.
 * We push formatted JSON strings into a tiny queue and drain it from a
 * dedicated publisher thread so the ICE callbacks return immediately.
 */
#define WEBRTC_EV_DEPTH  16
#define WEBRTC_EV_MAXSTR 1024
typedef struct { char json[WEBRTC_EV_MAXSTR]; } webrtc_ev_t;
static struct {
    webrtc_ev_t     q[WEBRTC_EV_DEPTH];
    int             head, tail, count;
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    pthread_t       thread;
    int             running;
} g_ev = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .cond = PTHREAD_COND_INITIALIZER,
};

static void webrtc_ev_push(const char *json)
{
    pthread_mutex_lock(&g_ev.lock);
    if (g_ev.count < WEBRTC_EV_DEPTH) {
        memcpy(g_ev.q[g_ev.tail].json, json, WEBRTC_EV_MAXSTR - 1);
        g_ev.q[g_ev.tail].json[WEBRTC_EV_MAXSTR - 1] = '\0';
        g_ev.tail = (g_ev.tail + 1) % WEBRTC_EV_DEPTH;
        g_ev.count++;
        pthread_cond_signal(&g_ev.cond);
    } else {
        LOG_WARN(TAG, "WebRTC event queue full, event dropped");
    }
    pthread_mutex_unlock(&g_ev.lock);
}

static void *webrtc_ev_thread(void *arg)
{
    char json[WEBRTC_EV_MAXSTR];
    (void)arg;
    prctl(PR_SET_NAME, "webrtc-ev");
    for (;;) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_sec += 1;
        pthread_mutex_lock(&g_ev.lock);
        while (g_ev.count == 0) {
            if (!g_ev.running) {
                pthread_mutex_unlock(&g_ev.lock);
                return NULL;
            }
            pthread_cond_timedwait(&g_ev.cond, &g_ev.lock, &ts);
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_sec += 1;
        }
        memcpy(json, g_ev.q[g_ev.head].json, WEBRTC_EV_MAXSTR);
        g_ev.head = (g_ev.head + 1) % WEBRTC_EV_DEPTH;
        g_ev.count--;
        pthread_mutex_unlock(&g_ev.lock);
        if (g_webrtc.ctx) app_publish_event(g_webrtc.ctx, json);
    }
}

static void webrtc_ev_start(void)
{
    pthread_condattr_t ca;
    if (g_ev.running) return;
    g_ev.head = g_ev.tail = g_ev.count = 0;
    /* 条件变量改用 CLOCK_MONOTONIC：避免 NTP 校时（CLOCK_REALTIME 跳变）
     * 导致 timedwait 立即超时或长期挂起（与 paho_platform Timer 同理） */
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_destroy(&g_ev.cond);
    pthread_cond_init(&g_ev.cond, &ca);
    pthread_condattr_destroy(&ca);
    g_ev.running = 1;
    if (pthread_create(&g_ev.thread, NULL, webrtc_ev_thread, NULL) != 0) {
        g_ev.running = 0;
        LOG_WARN(TAG, "failed to start WebRTC event publisher thread");
    }
}

static void webrtc_ev_stop(void)
{
    if (!g_ev.running) return;
    pthread_mutex_lock(&g_ev.lock);
    g_ev.running = 0;
    pthread_cond_broadcast(&g_ev.cond);
    pthread_mutex_unlock(&g_ev.lock);
    pthread_join(g_ev.thread, NULL);
}

static const char *connection_state_name(YangRtcConnectionState state)
{
    switch (state) {
        case Yang_Conn_State_New: return "new";
        case Yang_Conn_State_Connecting: return "connecting";
        case Yang_Conn_State_Connected: return "connected";
        case Yang_Conn_State_Disconnected: return "disconnected";
        case Yang_Conn_State_Failed: return "failed";
        case Yang_Conn_State_Closed: return "closed";
        default: return "unknown";
    }
}

static void publish_large_string_event(app_context_t *ctx,
                                       const char *type,
                                       const char *field,
                                       const char *value)
{
    char *escaped;
    char *payload;
    size_t value_len;
    size_t escaped_len;
    size_t payload_len;

    if (!ctx || !type || !field || !value) return;
    value_len = strlen(value);
    escaped_len = value_len * 2 + 1;
    payload_len = escaped_len + 256;
    escaped = (char *)malloc(escaped_len);
    payload = (char *)malloc(payload_len);
    if (!escaped || !payload) {
        free(escaped);
        free(payload);
        app_publish_eventf(ctx,
            "{\"type\":\"webrtc_status\",\"ok\":false,\"stage\":\"publish\",\"backend\":\"%s\",\"linked\":true,\"error\":\"out of memory\"}",
            WEBRTC_BACKEND);
        return;
    }
    app_json_escape(value, escaped, escaped_len);
    snprintf(payload, payload_len,
        "{\"type\":\"%s\",\"%s\":\"%s\"}",
        type, field, escaped);
    app_publish_event(ctx, payload);
    free(payload);
    free(escaped);
}

static int normalize_local_candidate(const char *candidate, char *out, size_t out_len)
{
    char raw[768];
    const char *src;
    size_t len;

    if (!candidate || !out || out_len == 0) return -1;
    out[0] = '\0';
    if (candidate[0] == '{') {
        if (app_json_get_string(candidate, "candidate", raw, sizeof(raw)) <= 0)
            return -1;
        src = raw;
    } else {
        src = candidate;
    }
    while (*src == ' ' || *src == '\t') src++;
    if (src[0] == 'a' && src[1] == '=') src += 2;
    len = strlen(src);
    while (len > 0 && (src[len - 1] == '\r' || src[len - 1] == '\n' || src[len - 1] == ' '))
        len--;
    if (len == 0 || len >= out_len) return -1;
    memcpy(out, src, len);
    out[len] = '\0';
    return 0;
}

static void on_connection_state(void *context, int32_t uid, YangRtcConnectionState state)
{
    char payload[256];
    int request_keyframe = 0;
    (void)context;
    LOG_DEBUG(TAG, "ICE 连接状态 uid=%d state=%s", uid, connection_state_name(state));
    /* Push to async queue — do NOT call app_publish_eventf here (would block ICE thread) */
    snprintf(payload, sizeof(payload),
        "{\"type\":\"webrtc_status\",\"ok\":true,\"stage\":\"connection_state\",\"backend\":\"%s\",\"linked\":true,\"uid\":%d,\"state\":\"%s\"}",
        WEBRTC_BACKEND, uid, connection_state_name(state));
    webrtc_ev_push(payload);
    /* State change and keyframe request stay synchronous, but only if
     * accept_callbacks is still on (avoid actions during destroy). */
    if (!g_webrtc.accept_callbacks) return;
    pthread_mutex_lock(&g_webrtc.lock);
    /* Ignore callbacks from zombie (old) connections — their uid no longer
     * matches the current active peer.  Without this guard, the zombie
     * cleanup thread firing uid=N-1 / disconnected 3 s later would set
     * g_webrtc.connected=0 and kill video streaming for the new peer. */
    if (g_webrtc.peer_created && uid != g_webrtc.peer.peer.peerInfo.uid) {
        pthread_mutex_unlock(&g_webrtc.lock);
        return;
    }
    if (state == Yang_Conn_State_Connected) {
        g_webrtc.connected = 1;
        request_keyframe = 1;
        pthread_mutex_unlock(&g_webrtc.lock);
    } else if (state == Yang_Conn_State_Disconnected ||
               state == Yang_Conn_State_Failed ||
               state == Yang_Conn_State_Closed) {
        g_webrtc.connected = 0;
        pthread_mutex_unlock(&g_webrtc.lock);
    } else {
        pthread_mutex_unlock(&g_webrtc.lock);
    }
    if (request_keyframe) {
        media_service_request_video_keyframe();
        LOG_INFO(TAG, "ICE connected: requested video IDR");
    }
}

static void on_ice_candidate(void *context, int32_t uid, char *candidate)
{
    char clean[768];
    char esc[900];
    char payload[WEBRTC_EV_MAXSTR];
    (void)context;
    (void)uid;
    if (!candidate || !candidate[0]) return;
    LOG_DEBUG(TAG, "ICE 本地候选: %.120s", candidate);
    if (normalize_local_candidate(candidate, clean, sizeof(clean)) != 0) {
        LOG_WARN(TAG, "忽略无效本地 ICE 候选");
        return;
    }
    app_json_escape(clean, esc, sizeof(esc));
    snprintf(payload, sizeof(payload),
        "{\"type\":\"candidate\",\"candidate\":\"%s\"}", esc);
    webrtc_ev_push(payload);
}

static void on_ice_gathering_state(void *context, int32_t uid, YangIceGatheringState state)
{
    char payload[256];
    (void)context;
    LOG_INFO(TAG, "ICE 收集状态 uid=%d state=%d", uid, (int)state);
    snprintf(payload, sizeof(payload),
        "{\"type\":\"webrtc_status\",\"ok\":true,\"stage\":\"ice_gathering\",\"backend\":\"%s\",\"linked\":true,\"uid\":%d,\"state\":%d}",
        WEBRTC_BACKEND, uid, (int)state);
    webrtc_ev_push(payload);
}

static void on_receive_audio(void *context, YangFrame *audio_frame)
{
    (void)context;
    if (!g_webrtc.accept_callbacks) return;
    if (!audio_frame || !audio_frame->payload || audio_frame->nb <= 0) return;
    if (g_audio_rx_cb) g_audio_rx_cb(audio_frame->payload, audio_frame->nb);
}

/* ---------- Annex-B helpers (shared with old p2p_session) ----------
 * metaRTC yang_find_pre_start_code only recognises 4-byte 00 00 00 01.
 * IMP encoder may emit 3-byte 00 00 01 for some NALUs.
 */
static uint8_t *normalize_annex_b_sc(const uint8_t *data, int len, int *out_len)
{
    /* Count 3-byte-only start codes */
    int i, n3 = 0;
    for (i = 0; i < len - 2; i++) {
        if (data[i] == 0 && data[i+1] == 0 && data[i+2] == 1 &&
            (i == 0 || data[i-1] != 0)) {
            n3++;
        }
    }
    if (n3 == 0) { *out_len = 0; return NULL; } /* nothing to fix */
    uint8_t *buf = (uint8_t *)malloc(len + n3);
    if (!buf) { *out_len = 0; return NULL; }
    int wi = 0;
    for (i = 0; i < len; ) {
        if (i < len - 2 && data[i] == 0 && data[i+1] == 0 && data[i+2] == 1 &&
            (i == 0 || data[i-1] != 0)) {
            buf[wi++] = 0; buf[wi++] = 0; buf[wi++] = 0; buf[wi++] = 1;
            i += 3;
        } else {
            buf[wi++] = data[i++];
        }
    }
    *out_len = wi;
    return buf;
}

static int ab_sc_len(const uint8_t *p, int remain)
{
    if (remain >= 4 && p[0]==0 && p[1]==0 && p[2]==0 && p[3]==1) return 4;
    if (remain >= 3 && p[0]==0 && p[1]==0 && p[2]==1) return 3;
    return 0;
}

static int ab_find_next_sc(const uint8_t *data, int from, int total)
{
    int i;
    for (i = from; i < total - 1; i++) {
        if (data[i] == 0 && data[i+1] == 0) {
            if (i+2 < total && data[i+2] == 1) return i;
            if (i+3 < total && data[i+2] == 0 && data[i+3] == 1) return i;
        }
    }
    return -1;
}

static int close_peer_locked(void)
{
    int closed = 0;
    g_webrtc.accept_callbacks = 0;
    __sync_synchronize();
    /* OLD-compatible teardown: soft-close first to signal internal threads,
     * then destroy pacer/peer so threads have time to see the close. */
    if (g_webrtc.peer_created && g_webrtc.peer.peer.conn) {
        g_webrtc.peer.close(&g_webrtc.peer.peer);
        g_webrtc.peer.peer.conn = NULL;
    }
    if (g_webrtc.pacer_active) {
        yang_destroy_pacer(&g_webrtc.pacer);
        memset(&g_webrtc.pacer, 0, sizeof(g_webrtc.pacer));
        g_webrtc.pacer_active = 0;
    }
    if (g_webrtc.peer_created) {
        yang_destroy_peerConnection(&g_webrtc.peer);
        memset(&g_webrtc.peer, 0, sizeof(g_webrtc.peer));
        g_webrtc.peer_created = 0;
    }
    g_webrtc.active = 0;
    g_webrtc.connected = 0;
    closed = 1;
    return closed;
}

static YangVideoCodec yang_codec_from_app(app_video_codec_t codec)
{
    return codec == APP_VIDEO_CODEC_H265 ? Yang_VED_H265 : Yang_VED_H264;
}

static app_video_codec_t choose_video_codec(app_context_t *ctx, const char *json, const char *sdp)
{
    char text[APP_TEXT_SMALL];
    app_video_codec_t codec;
    (void)ctx;

    if (app_json_get_string(json, "video_codec", text, sizeof(text)) > 0 ||
        app_json_get_string(json, "codec", text, sizeof(text)) > 0) {
        codec = app_video_codec_from_string(text);
        if (codec != APP_VIDEO_CODEC_UNKNOWN) return codec;
        /* "auto" or unknown: fall through to SDP */
    }
    codec = app_video_codec_from_string(sdp);
    return codec;
}

static void configure_peer(app_context_t *ctx, app_video_codec_t codec)
{
    YangPeerInfo *info = &g_webrtc.peer.peer.peerInfo;
    const char *turn_host = ctx->config.turn_host[0] ? ctx->config.turn_host : "127.0.0.1";
    char resolved_ip[64];
    struct addrinfo hints, *res;

    yang_init_peerInfo(info);
    info->uid = g_webrtc.next_uid++;
    info->direction = YangSendrecv;
    info->pushAudio.sample = 8000;
    info->pushAudio.channel = 1;
    info->pushAudio.audioEncoderType = Yang_AED_PCMU;
    info->pushVideo.width = ctx->config.video_width  ? ctx->config.video_width  : 1920;
    info->pushVideo.height = ctx->config.video_height ? ctx->config.video_height : 1080;
    info->pushVideo.fps = ctx->config.video_fps_num   ? ctx->config.video_fps_num : 25;
    info->pushVideo.videoEncoderType = yang_codec_from_app(codec);
    info->rtc.rtcLocalPort = 16000 + (info->uid % 1000) * 2;
    info->rtc.iceServerPort = ctx->config.turn_port > 0 ? ctx->config.turn_port : 3478;

    /* metaRTC only accepts dotted-decimal IPs — resolve DNS here */
    snprintf(resolved_ip, sizeof(resolved_ip), "%s", turn_host);
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(turn_host, NULL, &hints, &res) == 0 && res) {
        struct sockaddr_in *sa = (struct sockaddr_in *)res->ai_addr;
        if (inet_ntop(AF_INET, &sa->sin_addr, resolved_ip, sizeof(resolved_ip))) {
            LOG_INFO(TAG, "TURN DNS 解析: %s -> %s", turn_host, resolved_ip);
        }
        freeaddrinfo(res);
    }
    snprintf(info->rtc.iceServerIP, sizeof(info->rtc.iceServerIP), "%s", resolved_ip);

    /* TURN credentials */
    snprintf(info->rtc.iceUserName, sizeof(info->rtc.iceUserName), "%s",
             ctx->config.turn_user);
    snprintf(info->rtc.icePassword, sizeof(info->rtc.icePassword), "%s",
             ctx->config.turn_pass);

    /* ICE candidate / transport policy
     * ice_transport_policy 位掩码: bit0=host(内网), bit1=srflx(公网), bit2=relay(中转)
     *   0=全部(默认)  1=内网  2=公网  3=内网+公网  4=中转  5=内网+中转  6=公网+中转  7=全部
     * 候选优先级: host > srflx > relay (标准 ICE, 自动选路)
     *
     * metaRTC 限制: 只有4种原生模式:
     *   TransportAll+Host(0)  → 仅host
     *   TransportAll+srflx(1) → host+srflx
     *   TransportAll+relay(2) → host+srflx+relay
     *   TransportRelay+relay  → 仅relay
     * 无法单独排除 host，所以 2/6 实际会包含 host 候选，5 会包含 srflx 候选。
     */
    {
        int policy = ctx->config.ice_transport_policy;
        int has_host  = (policy == 0) || (policy & 1);
        int has_srflx = (policy == 0) || (policy & 2);
        int has_relay = (policy == 0) || (policy & 4);
        if (has_relay) {
            info->rtc.iceCandidateType  = YangIceRelayed;  /* 含 relay → 触发 TURN 收集 */
            info->rtc.iceTransportPolicy = (has_host || has_srflx)
                                           ? YangTransportAll   /* relay + 直连路径 */
                                           : YangTransportRelay; /* 纯 relay */
        } else if (has_srflx) {
            info->rtc.iceCandidateType   = YangIceServerReflexive; /* host + srflx */
            info->rtc.iceTransportPolicy = YangTransportAll;
        } else {
            info->rtc.iceCandidateType   = YangIceHost;    /* 仅 host */
            info->rtc.iceTransportPolicy = YangTransportAll;
        }
    }

    /* Timing parameters — must be non-zero or TURN allocation will crash */
    info->rtc.sessionTimeout  = 30000; /* 30 s */
    info->rtc.turnReqInterval = 50;    /* 50 ms */
    info->rtc.maxTurnWaitTime = 2000;  /* 2 s */

    g_webrtc.peer.peer.peerCallback.iceCallback.context = NULL;
    g_webrtc.peer.peer.peerCallback.iceCallback.onIceStateChange = NULL;
    g_webrtc.peer.peer.peerCallback.iceCallback.onConnectionStateChange = on_connection_state;
    g_webrtc.peer.peer.peerCallback.iceCallback.onIceCandidate = on_ice_candidate;
    g_webrtc.peer.peer.peerCallback.iceCallback.onIceGatheringState = on_ice_gathering_state;
    g_webrtc.peer.peer.peerCallback.recvCallback.context = NULL;
    g_webrtc.peer.peer.peerCallback.recvCallback.receiveAudio = on_receive_audio;
    g_webrtc.peer.peer.peerCallback.recvCallback.receiveVideo = NULL;
    g_webrtc.peer.peer.peerCallback.recvCallback.receiveMsg   = NULL;
}
#endif

void webrtc_adapter_set_audio_rx_callback(webrtc_audio_rx_cb_t cb)
{
    g_audio_rx_cb = cb;
    __sync_synchronize();
}

int webrtc_adapter_is_available(void)
{
#ifdef CAMERA_APP_HAVE_METARTC_LINKED
    return 1;
#elif defined(CAMERA_APP_HAVE_FRESH_METARTC_SOURCE)
    return 1;
#else
    return 0;
#endif
}

const char *webrtc_adapter_backend(void)
{
    return WEBRTC_BACKEND;
}

int webrtc_adapter_init(app_context_t *ctx)
{
    g_initialized = 1;
#ifdef CAMERA_APP_HAVE_METARTC_LINKED
    g_webrtc.ctx = ctx;
    webrtc_ev_start();
    /* 提前初始化 libsrtp（srtp_init 注册 crypto_kernel auth/cipher 函数表）。
     * 原实现 srtp_init 在首次 DTLS 会话（yang_create_certificate）才调用且无锁，
     * 多线程并发或未初始化即用会破坏函数表 → srtp_sha1_final 空指针崩溃
     * （SIGSEGV epc=00000000 ra=srtp_sha1_final）。 */
    {
        extern void g_yang_create_srtp(void);
        g_yang_create_srtp();
    }
#endif
    LOG_INFO(TAG, "后端=%s", WEBRTC_BACKEND);
#ifdef CAMERA_APP_HAVE_FRESH_METARTC_SOURCE
    app_publish_eventf(ctx,
    "{\"type\":\"webrtc_adapter\",\"backend\":\"%s\",\"source_ready\":true,\"deps_ready\":%s,\"dtls_stack\":\"%s\",\"linked\":%s}",
    WEBRTC_BACKEND,
#ifdef CAMERA_APP_HAVE_METARTC_MBEDTLS_SRTP
    "true",
#else
    "false",
#endif
    CAMERA_APP_WEBRTC_DTLS_STACK, WEBRTC_LINKED_TEXT);
#else
    app_publish_eventf(ctx,
    "{\"type\":\"webrtc_adapter\",\"backend\":\"%s\",\"source_ready\":false,\"deps_ready\":false,\"dtls_stack\":\"%s\",\"linked\":false}",
    WEBRTC_BACKEND, CAMERA_APP_WEBRTC_DTLS_STACK);
#endif
    return 0;
}

void webrtc_adapter_deinit(void)
{
#ifdef CAMERA_APP_HAVE_METARTC_LINKED
    webrtc_ev_stop();
    pthread_mutex_lock(&g_webrtc.lock);
    close_peer_locked();
    pthread_mutex_unlock(&g_webrtc.lock);
#endif
    g_initialized = 0;
}

int webrtc_adapter_handle_offer(app_context_t *ctx, const char *json)
{
    char sdp[32768];
    char esc_backend[64];
    int has_sdp;
#ifdef CAMERA_APP_HAVE_METARTC_LINKED
    char *answer;
    app_video_codec_t selected_codec;
    int rc;
#endif

    if (!g_initialized) webrtc_adapter_init(ctx);
    has_sdp = app_json_get_string(json, "sdp", sdp, sizeof(sdp));
    app_json_escape(WEBRTC_BACKEND, esc_backend, sizeof(esc_backend));

    if (has_sdp <= 0) {
        return app_publish_eventf(ctx,
            "{\"type\":\"webrtc_status\",\"ok\":false,\"stage\":\"offer\",\"backend\":\"%s\",\"error\":\"missing sdp\"}",
            esc_backend);
    }

#ifndef CAMERA_APP_HAVE_METARTC_LINKED
    return app_publish_eventf(ctx,
        "{\"type\":\"webrtc_status\",\"ok\":false,\"stage\":\"offer\",\"backend\":\"%s\",\"source_ready\":%s,\"deps_ready\":%s,\"dtls_stack\":\"%s\",\"linked\":false,\"error\":\"metaRTC peer connection is not wired yet\"}",
        esc_backend,
        webrtc_adapter_is_available() ? "true" : "false",
    #ifdef CAMERA_APP_HAVE_METARTC_MBEDTLS_SRTP
        "true",
    #else
        "false",
    #endif
        CAMERA_APP_WEBRTC_DTLS_STACK);
#else
    answer = (char *)calloc(1, 65536);
    if (!answer) {
        return app_publish_eventf(ctx,
            "{\"type\":\"webrtc_status\",\"ok\":false,\"stage\":\"offer\",\"backend\":\"%s\",\"linked\":true,\"error\":\"out of memory\"}",
            esc_backend);
    }

    selected_codec = choose_video_codec(ctx, json, sdp);
    if (selected_codec == APP_VIDEO_CODEC_UNKNOWN) {
        free(answer);
        return app_publish_eventf(ctx,
            "{\"type\":\"webrtc_status\",\"ok\":false,\"stage\":\"offer\",\"backend\":\"%s\",\"linked\":true,\"error\":\"missing or unsupported video codec\"}",
            esc_backend);
    }

    /* If an old peer still exists (from a previous session), hand it off
     * to the async zombie thread for safe deferred destruction.  This
     * keeps the MQTT thread zero-latency — no usleep, no blocking destroy. */
    pthread_mutex_lock(&g_webrtc.lock);
    if (g_webrtc.peer_created) {
        int had_pacer = g_webrtc.pacer_active;
        g_webrtc.accept_callbacks = 0;
        __sync_synchronize();
        zombie_handoff(&g_webrtc.peer, &g_webrtc.pacer, had_pacer);
        memset(&g_webrtc.peer, 0, sizeof(g_webrtc.peer));
        memset(&g_webrtc.pacer, 0, sizeof(g_webrtc.pacer));
        g_webrtc.peer_created = 0;
        g_webrtc.pacer_active = 0;
        g_webrtc.active = 0;
        g_webrtc.connected = 0;
    }
    pthread_mutex_unlock(&g_webrtc.lock);

    media_service_stop_video();

    pthread_mutex_lock(&g_webrtc.lock);
    g_webrtc.video_codec = selected_codec;
    configure_peer(ctx, selected_codec);
    pthread_mutex_unlock(&g_webrtc.lock);

    yang_create_peerConnection(&g_webrtc.peer);
    /* yang_create_peerConnection does not return an error code — check conn */
    if (!g_webrtc.peer.peer.conn) {
        LOG_ERROR(TAG, "yang_create_peerConnection failed (conn is NULL) — mbedTLS/DTLS init error?");
        pthread_mutex_lock(&g_webrtc.lock);
        close_peer_locked();
        pthread_mutex_unlock(&g_webrtc.lock);
        free(answer);
        return app_publish_eventf(ctx,
            "{\"type\":\"webrtc_status\",\"ok\":false,\"stage\":\"offer\",\"backend\":\"%s\",\"linked\":true,\"error\":\"peer connection init failed\"}",
            esc_backend);
    }
    g_webrtc.peer_created = 1;
    rc = g_webrtc.peer.addAudioTrack(&g_webrtc.peer.peer, Yang_AED_PCMU);
    if (rc == 0) rc = g_webrtc.peer.addVideoTrack(&g_webrtc.peer.peer, yang_codec_from_app(selected_codec));
    if (rc == 0) rc = g_webrtc.peer.addTransceiver(&g_webrtc.peer.peer, YangMediaAudio, YangSendrecv);
    if (rc == 0) rc = g_webrtc.peer.addTransceiver(&g_webrtc.peer.peer, YangMediaVideo, YangSendonly);
    if (rc == 0) rc = yang_create_pacer(&g_webrtc.pacer);
    if (rc == 0) rc = g_webrtc.pacer.initVideo(g_webrtc.pacer.session, yang_codec_from_app(selected_codec), 1024);
    if (rc == 0) rc = g_webrtc.pacer.initAudio(g_webrtc.pacer.session, Yang_AED_PCMU, 8000, 1);
    if (rc == 0) {
        pthread_mutex_lock(&g_webrtc.lock);
        g_webrtc.pacer_active = 1;
        pthread_mutex_unlock(&g_webrtc.lock);
    }
    if (rc == 0) rc = g_webrtc.peer.setRemoteDescription(&g_webrtc.peer.peer, sdp);
    if (rc == 0) rc = g_webrtc.peer.createAnswer(&g_webrtc.peer.peer, answer);
    if (rc == 0) rc = g_webrtc.peer.setLocalDescription(&g_webrtc.peer.peer, answer);
    if (rc == 0) {
        rc = media_service_start_video(selected_codec == APP_VIDEO_CODEC_H264);
        if (rc != 0) LOG_ERROR(TAG, "start video encoder failed for codec=%s",
                               app_video_codec_name(selected_codec));
    }
    if (rc == 0) {
        pthread_mutex_lock(&g_webrtc.lock);
        g_webrtc.active = 1;
        g_webrtc.accept_callbacks = 1;
        __sync_synchronize();
        pthread_mutex_unlock(&g_webrtc.lock);
        LOG_INFO(TAG, "offer 成功: codec=%s active=1 ICE 收集已启动",
                 app_video_codec_name(selected_codec));
    } else {
        LOG_ERROR(TAG, "offer FAILED at metaRTC step rc=%d", rc);
        pthread_mutex_lock(&g_webrtc.lock);
        close_peer_locked();
        pthread_mutex_unlock(&g_webrtc.lock);
    }

    if (rc != 0) {
        free(answer);
        return app_publish_eventf(ctx,
            "{\"type\":\"webrtc_status\",\"ok\":false,\"stage\":\"offer\",\"backend\":\"%s\",\"linked\":true,\"error\":\"metaRTC offer failed\",\"code\":%d}",
            esc_backend, rc);
    }

    publish_large_string_event(ctx, "answer", "sdp", answer);
    free(answer);
    return app_publish_eventf(ctx,
        "{\"type\":\"webrtc_status\",\"ok\":true,\"stage\":\"offer\",\"backend\":\"%s\",\"source_ready\":true,\"deps_ready\":true,\"dtls_stack\":\"%s\",\"linked\":true,\"video_codec\":\"%s\"}",
        esc_backend, CAMERA_APP_WEBRTC_DTLS_STACK, app_video_codec_name(selected_codec));
#endif
}

int webrtc_adapter_handle_candidate(app_context_t *ctx, const char *json)
{
    char candidate[1024];
    int has_candidate;
#ifdef CAMERA_APP_HAVE_METARTC_LINKED
    int rc;
    const char *tok;
    int field;
    char ipbuf[64];
    int iplen;
    const char *q;
    const char *ufrag_key;
    const char *ufrag_val;
    char ufrag[64];
    int ui;
    char *cand_json;
    size_t in_len;
    int wi;
    int is_dotted;
    int ci;
#endif

    if (!g_initialized) webrtc_adapter_init(ctx);
    has_candidate = app_json_get_string(json, "candidate", candidate, sizeof(candidate));
    if (has_candidate <= 0) {
        const char *outer = strstr(json, "\"candidate\"");
        if (outer) {
            const char *object_start = strchr(outer, '{');
            const char *nested = object_start ? strstr(object_start + 1, "\"candidate\"") : NULL;
            if (nested) has_candidate = app_json_get_string(nested, "candidate", candidate, sizeof(candidate));
        }
    }
    if (has_candidate <= 0) {
        return app_publish_eventf(ctx,
            "{\"type\":\"webrtc_status\",\"ok\":false,\"stage\":\"candidate\",\"error\":\"missing candidate\"}");
    }
#ifndef CAMERA_APP_HAVE_METARTC_LINKED
    return app_publish_eventf(ctx,
        "{\"type\":\"webrtc_status\",\"ok\":true,\"stage\":\"candidate\",\"queued\":false,\"backend\":\"%s\"}",
        WEBRTC_BACKEND);
#else
    pthread_mutex_lock(&g_webrtc.lock);
    if (!g_webrtc.active) {
        pthread_mutex_unlock(&g_webrtc.lock);
        return app_publish_eventf(ctx,
            "{\"type\":\"webrtc_status\",\"ok\":false,\"stage\":\"candidate\",\"backend\":\"%s\",\"linked\":true,\"error\":\"peer is not active\"}",
            WEBRTC_BACKEND);
    }
    pthread_mutex_unlock(&g_webrtc.lock);

    /* Extract IP field (5th token) to filter IPv6 and mDNS candidates */
    tok = candidate;
    field = 0;
    while (*tok && field < 4) {
        if (*tok == ' ') field++;
        tok++;
    }
    iplen = 0;
    q = tok;
    while (*q && *q != ' ' && iplen < (int)sizeof(ipbuf) - 1)
        ipbuf[iplen++] = *q++;
    ipbuf[iplen] = '\0';

    /* Skip IPv6 candidates — metaRTC only supports IPv4 */
    if (strchr(ipbuf, ':') != NULL) {
        return 0;
    }
    /* Skip mDNS/hostname candidates (Chrome hides local IPs as uuid.local) */
    is_dotted = (ipbuf[0] != '\0');
    for (ci = 0; ipbuf[ci]; ci++) {
        char c = ipbuf[ci];
        if ((c < '0' || c > '9') && c != '.') { is_dotted = 0; break; }
    }
    if (!is_dotted) {
        return 0;
    }

    /* metaRTC addIceCandidate expects JSON {"candidate":"...","sdpMid":"0","sdpMLineIndex":0} */
    in_len = strlen(candidate);
    if (candidate[0] == '{') {
        /* already JSON */
        cand_json = candidate;
        rc = g_webrtc.peer.addIceCandidate(&g_webrtc.peer.peer, cand_json);
    } else {
        /* Extract ufrag if present: "... ufrag <val> ..." */
        ufrag[0] = '\0';
        ui = 0;
        ufrag_key = strstr(candidate, " ufrag ");
        if (ufrag_key) {
            ufrag_val = ufrag_key + 7;
            while (*ufrag_val && *ufrag_val != ' ' && ui < (int)sizeof(ufrag) - 1)
                ufrag[ui++] = *ufrag_val++;
            ufrag[ui] = '\0';
        }
        cand_json = (char *)malloc(in_len * 2 + 256);
        if (!cand_json) {
            return 0;
        }
        wi = 0;
        wi += sprintf(cand_json + wi, "{\"candidate\":\"");
        for (size_t i = 0; i < in_len; i++) {
            char c = candidate[i];
            if (c == '\\') { cand_json[wi++] = '\\'; cand_json[wi++] = '\\'; }
            else if (c == '"') { cand_json[wi++] = '\\'; cand_json[wi++] = '"'; }
            else { cand_json[wi++] = c; }
        }
        wi += sprintf(cand_json + wi, "\",\"sdpMid\":\"0\",\"sdpMLineIndex\":0");
        if (ufrag[0])
            wi += sprintf(cand_json + wi, ",\"usernameFragment\":\"%s\"", ufrag);
        wi += sprintf(cand_json + wi, "}");
        cand_json[wi] = '\0';

        rc = g_webrtc.peer.addIceCandidate(&g_webrtc.peer.peer, cand_json);
        free(cand_json);
    }

    /* 成功不再逐条回执（批量 candidate 时避免大量 publish 等锁造成命令队列积压）；
     * 失败保留回执便于排查，ICE 连接成功由 on_connection_state 上报 connected */
    if (rc != 0) {
        return app_publish_eventf(ctx,
            "{\"type\":\"webrtc_status\",\"ok\":false,\"stage\":\"candidate\",\"backend\":\"%s\",\"linked\":true,\"code\":%d}",
            WEBRTC_BACKEND, rc);
    }
    return 0;
#endif
}

int webrtc_adapter_handle_bye(app_context_t *ctx)
{
    if (!g_initialized) return 0;
#ifdef CAMERA_APP_HAVE_METARTC_LINKED
    /* 只停止向当前 WebRTC peer 推送；不停止 IMP 编码/FS，避免触发 CH0 Streamoff。 */
    pthread_mutex_lock(&g_webrtc.lock);
    g_webrtc.accept_callbacks = 0;
    g_webrtc.active = 0;
    g_webrtc.connected = 0;
    pthread_mutex_unlock(&g_webrtc.lock);
    media_service_stop_video();
#endif
    return app_publish_eventf(ctx,
        "{\"type\":\"webrtc_status\",\"ok\":true,\"stage\":\"closed\",\"backend\":\"%s\",\"linked\":%s}",
        WEBRTC_BACKEND, WEBRTC_LINKED_TEXT);
}

int webrtc_adapter_push_audio_pcmu(const unsigned char *pcmu, int len)
{
#ifdef CAMERA_APP_HAVE_METARTC_LINKED
    YangFrame frame;
    YangPushData *push_data;
    int rc = 0;

    if (!pcmu || len <= 0) return -1;
    pthread_mutex_lock(&g_webrtc.lock);
    if (!g_webrtc.active || !g_webrtc.connected ||
        !g_webrtc.pacer_active || !g_webrtc.peer.on_audio || !g_webrtc.pacer.getAudioData) {
        g_webrtc.audio_frames_dropped++;
        pthread_mutex_unlock(&g_webrtc.lock);
        return 0;
    }
    memset(&frame, 0, sizeof(frame));
    frame.mediaType = YangFrameTypeAudio;
    frame.frametype = YANG_Frametype_Audio;
    frame.nb = len;
    frame.payload = (uint8_t *)pcmu;
    push_data = g_webrtc.pacer.getAudioData(g_webrtc.pacer.session, &frame);
    if (push_data) rc = g_webrtc.peer.on_audio(&g_webrtc.peer.peer, push_data);
    else rc = -1;
    if (rc == 0) g_webrtc.audio_frames_sent++;
    else g_webrtc.audio_frames_dropped++;
    pthread_mutex_unlock(&g_webrtc.lock);
    return rc;
#else
    (void)pcmu;
    (void)len;
    return 0;
#endif
}

int webrtc_adapter_push_video(const unsigned char *data, int len,
                              int is_keyframe, uint64_t timestamp_us)
{
#ifdef CAMERA_APP_HAVE_METARTC_LINKED
    YangFrame frame;
    YangPushData *push_data;
    uint8_t *norm = NULL;
    int norm_len = 0;
    int rc = 0;

    if (!data || len <= 0) return -1;
    pthread_mutex_lock(&g_webrtc.lock);
    if (!g_webrtc.active || !g_webrtc.connected ||
        !g_webrtc.pacer_active || !g_webrtc.peer.on_video || !g_webrtc.pacer.getVideoData) {
        g_webrtc.video_frames_dropped++;
        pthread_mutex_unlock(&g_webrtc.lock);
        return 0;
    }
    /* metaRTC requires 4-byte start codes; normalise any 3-byte ones */
    norm = normalize_annex_b_sc(data, len, &norm_len);

    if (is_keyframe) {
        /*
         * I 帧：含 SPS/PPS/VPS+IDR 整块传给 pacer（需要 4 字节 start codes）。
         * metaRTC 内部用 yang_nalu_getH264KeyframePos 定位 IDR，
         * 用 yang_meta_createH264/H265 提取参数集，以 STAP-A 发送 SPS+PPS。
         */
        memset(&frame, 0, sizeof(frame));
        frame.mediaType = YangFrameTypeVideo;
        frame.frametype = YANG_Frametype_I;
        frame.nb      = norm ? norm_len : len;
        frame.payload = (uint8_t *)(norm ? norm : data);
        frame.pts     = (int64_t)timestamp_us;
        frame.dts     = (int64_t)timestamp_us;

        push_data = g_webrtc.pacer.getVideoData(g_webrtc.pacer.session, &frame);
        if (push_data) rc = g_webrtc.peer.on_video(&g_webrtc.peer.peer, push_data);
        else rc = -1;
        if (rc == 0) g_webrtc.video_frames_sent++;
        else         g_webrtc.video_frames_dropped++;
    } else {
        /*
         * P 帧：逐个 NALU 解析 Annex-B，去掉 start code 后分别推送。
         * metaRTC 对 P 帧做 single_nalu 或 FU-A，需要裸 NALU（无 start code）。
         */
        const uint8_t *src     = norm ? norm : (const uint8_t *)data;
        int            src_len = norm ? norm_len : len;
        int            offset  = 0;
        int            p_sent  = 0;

        while (offset < src_len) {
            int sc = ab_sc_len(src + offset, src_len - offset);
            if (sc == 0) { offset++; continue; }
            offset += sc;                               /* skip start code */
            int nxt      = ab_find_next_sc(src, offset, src_len);
            int nalu_len = (nxt < 0) ? (src_len - offset) : (nxt - offset);
            if (nalu_len <= 0) break;

            memset(&frame, 0, sizeof(frame));
            frame.mediaType = YangFrameTypeVideo;
            frame.frametype = YANG_Frametype_P;
            frame.nb        = nalu_len;
            frame.payload   = (uint8_t *)(src + offset); /* bare NALU, no SC */
            frame.pts       = (int64_t)timestamp_us;
            frame.dts       = (int64_t)timestamp_us;

            push_data = g_webrtc.pacer.getVideoData(g_webrtc.pacer.session, &frame);
            if (push_data) {
                g_webrtc.peer.on_video(&g_webrtc.peer.peer, push_data);
                p_sent++;
            }
            offset += nalu_len;
        }
        if (p_sent > 0) g_webrtc.video_frames_sent++;
        else            g_webrtc.video_frames_dropped++;
    }
    pthread_mutex_unlock(&g_webrtc.lock);
    free(norm);
    return rc;
#else
    (void)data; (void)len; (void)is_keyframe; (void)timestamp_us;
    return 0;
#endif
}

void webrtc_adapter_request_keyframe(void)
{
    /* Signal is consumed by media_service's stream callback on next IDR */
    /* The actual IDR request goes to the active IMP encoder */
#ifdef CAMERA_APP_HAVE_IMP_MEDIA
    extern void capture_request_idr(void);
    capture_request_idr();
#endif
}
