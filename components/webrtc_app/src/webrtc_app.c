/**
 * @file webrtc_app.c
 * @brief WebRTC 摄像头启动层 (esp_webrtc + V4L2 M2M 编码 + MQTT 信令)
 *
 * B 方案: 视频用 V4L2 M2M 硬件编码 (esp32p4_rtsp_demo 方式, 可配 QP/GOP):
 *   media_sys_buildup(摄像头) -> esp_webrtc_open(v4l2_m2m_init)
 *   -> enable_peer_connection(false) [等浏览器 join] -> esp_webrtc_start
 *
 * 信令: mqtt_signal (官方 esp_peer_signaling_impl_t 接口的 MQTT 实现)
 * 视频: /dev/video0 (raw) -> /dev/video11 (H.264 M2M) -> esp_peer 发送
 * 音频: ES8311 (16k mono) -> esp_capture OPUS 编码 -> esp_peer 发送;
 *       远端 OPUS -> av_render 解码 -> I2S -> ES8311 -> NS4150B -> 喇叭 (双向 SEND_RECV)
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_webrtc.h"
#include "esp_peer.h"
#include "esp_peer_default.h"
#include "lwip/sockets.h"   /* AF_INET (配对地址 family 判断) */
#include "media_lib_os.h"
#include "media_lib_adapter.h"
#include "media_sys.h"
#include "mqtt_signal.h"
#include "webrtc_app.h"
#include "audio_board.h"
/* v4l2_m2m.h 在 esp_webrtc 组件私有目录, 这里直接 extern 声明 */
extern void v4l2_m2m_fast_start(bool on);   /* 快速出图: 连接后每帧小 IDR, 首帧发出后恢复 */

#define TAG "WEBRTC_APP"

/* ⚠️ 预热发送已回退 (实测无效且有害): send_video 在 ICE 完成前快速返回不阻塞,
 * 无法提前消耗 agent 收尾; 且与 ICE 协商并行发送干扰协商 (ICE 连接时间 3s -> 11s).
 * 首帧延迟本质 = 浏览器 ICE 完成时间 (esp_peer 库行为, 无法绕过). */

/* ICE 服务器 (coturn) */
#define ICE_STUN_URL  "stun:1.15.105.86:3478"
#define ICE_TURN_URL  "turn:1.15.105.86:3478"
#define ICE_TURN_USER "admin"
#define ICE_TURN_PSW  "123456"

static esp_webrtc_handle_t s_webrtc = NULL;
static bool s_connected = false;
static char s_room[64] = "default";
static int  s_video_w = 1920, s_video_h = 1080, s_video_fps = 15;
    /* ⚠️ RTP 时钟铁律: vf 必须小于实际投递率 (esp_peer 预编译库 RTP 时钟驱动 bug).
     * 720p: vf15/实际30 完美; 1080p: 投递已硬限 25fps (media_send_task 40ms 节拍),
     * vf15/实际25 (6000/4000=1.5) 留余量. */
static bool s_ever_connected = false;   /* 是否曾建立过连接 (用于区分首次/重连) */
static bool s_reconnecting = false;     /* 重建进行中标志 (防浏览器多次 join 触发并发重建) */
static bool s_pending_join = false;     /* 重建期间收到的新 join: 排队等当前重建完成后处理
                                         * (不丢请求: 第二个浏览器/刷新页面也能连上) */
static SemaphoreHandle_t s_peer_mutex = NULL; /* bye(断开)/reconnect(重建) 串行化, 防 esp_peer 并发崩溃 */

/* ==================== ICE / peer 配置 ==================== */
static esp_peer_ice_server_cfg_t s_ice[2] = {
    { .stun_url = (char *)ICE_STUN_URL, .user = NULL, .psw = NULL },
    { .stun_url = (char *)ICE_TURN_URL, .user = (char *)ICE_TURN_USER, .psw = (char *)ICE_TURN_PSW },
};

/* esp_peer 默认配置 (官方 demo 对齐: 延长 ICE 超时, 加大 RTP 发送池) */
static esp_peer_default_cfg_t s_peer_default_cfg = {
    /* recv_timeout 8000: 连接首帧被 agent 收尾期阻塞 (实测 2.8~8s, 网络差更长)
     * 期间无媒体互动, 超时太短会误判断开 -> 页面重连循环 -> 不出图 */
    .agent_recv_timeout = 8000,
    .alive_binding_retries = 20,
    .ice_use_lite_mode = true,
    .rtp_cfg = {
        .audio_recv_jitter = { .cache_size = 8 * 1024 },
        .video_recv_jitter = { .cache_size = 8 * 1024 },
        /* send_pool 3MB: 官方默认仅 400KB (esp_peer_default.h), 但 1080p 首帧 IDR
         * 实测 1.18MB (785 个 1500B 分片同时占池排队), 官方默认装不下 ->
         * pool 需 ≥ 最大帧 + 重传窗口. 3MB = 一帧 IDR + 余量 (max_resend=8).
         * ⚠️ 8MB 实测浪费 5MB PSRAM (连接后 heap 22.6MB 里 pool 独占 8MB);
         * 调小到 3MB 后需实测 P2P/relay 解码率 (pool 不足会禁用重传 -> 马赛克).
         * send_queue_num 2048 ≈ 3MB/1500B, 与 pool 匹配. */
        .send_pool_size = 3 * 1024 * 1024,
        .send_queue_num = 2048,
        /* max_resend = 3: 重传 3 次足够 (WebRTC 标准窗口), 过多重传挤占发送带宽
         * 和 send_pool (重传风暴 -> snd 增大 -> 帧率降). 剩余丢包靠下帧 + IDR 恢复. */
        .max_resend_count = 3,
    },
};

/* media_lib 线程调度 (pc_task 大栈, 防溢出; 不固定核, 由 SMP 自动负载均衡) */
static void webrtc_thread_scheduler(const char *thread_name, media_lib_thread_cfg_t *thread_cfg)
{
    if (thread_cfg == NULL) return;
    if (thread_name && strcmp(thread_name, "pc_task") == 0) {
        thread_cfg->stack_size = 32 * 1024;
    } else if (thread_name && strcmp(thread_name, "pc_send") == 0) {
        thread_cfg->stack_size = 8 * 1024;
    } else if (thread_name && (strcmp(thread_name, "Adec") == 0 || strcmp(thread_name, "ARender") == 0)) {
        /* OPUS 解码 (av_render "Adec" 线程) 48k SILK 栈需求大:
         * 默认 4KB 栈实测 silk_decode_core Stack protection fault 崩溃 */
        thread_cfg->stack_size = 16 * 1024;
    }
}

/* 视频码率 (bps): 3M — 1080p 高质量且公网重传少 (5M 在公网 srflx 丢包重传风暴 NACK 1000+ -> fps 19)
 * 1080p H.264 @3Mbps 画质仍高保真, 每帧 RTP 包数少 -> 丢包率低 -> fps 接近 25.
 * ⚠️ 曾调低到 2M 导致动态场景帧超预算 (2M/25fps=80KB/帧) -> 编码慢/降帧 -> 卡顿 +
 * 画质差马赛克; 3M 是验证过的公网稳定值 (用户无马赛克状态). */
#define VIDEO_BITRATE  (2 * 1024 * 1024)   /* 2M: 1080p24 目标码率 (配合 QP30-40 + GOP15) */
/* 4G 经 TURN 中转码率: VPS 出口带宽有限, 2M 会拥塞/重传风暴 -> 卡顿+白屏.
 * 1M 在 4G 弱网下仍可流畅播放, 代价是清晰度略降 (动态场景可接受). */
#define RELAY_BITRATE  (1 * 1024 * 1024)   /* 1M: TURN relay 连接 (4G) */

static int webrtc_event_handler(esp_webrtc_event_t *event, void *ctx)
{
    switch (event->type) {
    case ESP_WEBRTC_EVENT_CONNECTED:
        s_connected = true;
        s_ever_connected = true;
        ESP_LOGI(TAG, "[EVT] WebRTC connected");
        /* 首帧加速由 media_send_task 的 fast_start 处理 (start_stream 时已同步开启
         * 每帧小 IDR, 首帧发出后恢复), 不再单独 force_keyframe 以免 60ms 恢复窗口
         * 打断 fast_start 的 I_PERIOD=1。 */
        /* B 方案: 连接后设置视频码率 (esp_webrtc_set_video_bitrate 直写 V4L2 M2M 编码器)
         * 4G 优化: 按配对地址识别连接类型选码率
         *   - relay: 配对地址 = TURN 服务器(1.15.105.86) → App 在 4G, 媒体经 TURN 中转,
         *     VPS 带宽有限, 2M 会拥塞/重传风暴 → 降到 RELAY_BITRATE(1M) 保流畅
         *   - LAN(私网): 直连 → 保持 2M 高清
         *   - 公网 srflx P2P: 保持 2M (注释实测公网稳定) */
        if (s_webrtc) {
            int target = VIDEO_BITRATE;
            esp_peer_handle_t ph = NULL;
            if (esp_webrtc_get_peer_connection(s_webrtc, &ph) == 0 && ph) {
                esp_peer_addr_t paired;
                if (esp_peer_get_paired_addr(ph, &paired) == ESP_PEER_ERR_NONE
                        && paired.family == AF_INET) {
                    bool is_turn = paired.ipv4[0] == 1 && paired.ipv4[1] == 15 &&
                                   paired.ipv4[2] == 105 && paired.ipv4[3] == 86;
                    bool is_lan  = (paired.ipv4[0] == 10) ||
                                   (paired.ipv4[0] == 192 && paired.ipv4[1] == 168) ||
                                   (paired.ipv4[0] == 172 && paired.ipv4[1] >= 16 && paired.ipv4[1] <= 31) ||
                                   (paired.ipv4[0] == 100 && paired.ipv4[1] >= 64 && paired.ipv4[1] <= 127);
                    if (is_turn) target = RELAY_BITRATE;
                    ESP_LOGI(TAG, "conn paired=%d.%d.%d.%d %s bitrate=%d",
                             paired.ipv4[0], paired.ipv4[1], paired.ipv4[2], paired.ipv4[3],
                             is_turn ? "RELAY(TURN)" : (is_lan ? "LAN" : "WAN"), target);
                }
            }
            int br = esp_webrtc_set_video_bitrate(s_webrtc, target);
            ESP_LOGI(TAG, "set_video_bitrate=%d ret=%d", target, br);
        }
        /* 编码器 QP/GOP 由 v4l2_m2m.c 配置 (I_PERIOD=30, MIN_QP=25, MAX_QP=26),
         * 通过 V4L2 控件在 v4l2_m2m_init 时设置. */
        break;
    case ESP_WEBRTC_EVENT_DISCONNECTED:
        s_connected = false;
        ESP_LOGI(TAG, "[EVT] WebRTC disconnected");
        break;
    case ESP_WEBRTC_EVENT_CONNECT_FAILED:
        ESP_LOGW(TAG, "[EVT] WebRTC connect failed");
        break;
    default:
        break;
    }
    return 0;
}

/* 浏览器 {"type":"join"} -> CUSTOMIZED("join") -> 建连.
 * 若已连接则异步断开重建 (不能在信令回调上下文直接 pc_close -> esp_peer 任务等回调死锁) */
static void reconnect_task(void *arg)
{
    esp_webrtc_handle_t handle = (esp_webrtc_handle_t)arg;
    ESP_LOGI(TAG, "Reconnect: disable old connection then re-enable");
    if (handle == NULL || s_webrtc != handle) {
        s_reconnecting = false;
        vTaskDelete(NULL);
        return;
    }
    /* 互斥: 与 bye_task 串行, 避免 bye(断开) 与 join(重建) 并发操作 esp_peer
     * -> agent disconnect 重复触发 -> spinlock 断言崩溃 (实测第4次切换). */
    if (s_peer_mutex) xSemaphoreTake(s_peer_mutex, portMAX_DELAY);
    /* ⚠️ 轮数上限 3: 页面 join 超时重发会持续喂 pending_join -> 无限重建 ->
     * agent 永远协商不完 -> send_video 永久阻塞 -> 池满 -> IDR 风暴 -> 不出图 (实测!) */
    for (int rounds = 0; rounds < 3; rounds++) {
        /* 新播放请求优先: 无条件先关旧连接 (含协商中/残留 pc) 再重新 enable */
        esp_webrtc_enable_peer_connection(handle, false);
        /* 旧连接关闭到重开的最小间隔: 原 500ms, 实测 200ms 足够等 agent 释放资源,
         * 缩短后每次建连(P2P/中继)都快约 300ms */
        vTaskDelay(pdMS_TO_TICKS(200));
        if (s_webrtc == handle) {
            esp_webrtc_enable_peer_connection(handle, true);
        }
        s_reconnecting = false;   /* 清除重建标志, 允许后续 join 触发新重建 */
        if (!s_pending_join) {
            break;                /* 无排队请求, 结束 */
        }
        /* 重建期间又来了新 join: 排队处理 (最多 2 轮), 轮间 1s 让 agent 稳定 */
        s_pending_join = false;
        s_reconnecting = true;
        ESP_LOGI(TAG, "Pending join: reconnect again for newest playback request");
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    s_pending_join = false;   /* 超出轮数上限: 丢弃多余 join, 防止死循环 */
    s_reconnecting = false;
    if (s_peer_mutex) xSemaphoreGive(s_peer_mutex);
    vTaskDelete(NULL);
}

/* 浏览器 {"type":"bye"} -> CUSTOMIZED("bye") -> 异步断开清理.
 * 不能在信令回调上下文直接 pc_close (esp_peer 任务等回调死锁), 用独立任务.
 * 互斥: 与 reconnect_task 串行, 防 bye/join 并发导致 esp_peer spinlock 崩溃. */
static void bye_task(void *arg)
{
    ESP_LOGI(TAG, "Bye: disconnect peer connection");
    if (s_peer_mutex) xSemaphoreTake(s_peer_mutex, portMAX_DELAY);
    if (s_webrtc) {
        esp_webrtc_enable_peer_connection(s_webrtc, false);
    }
    if (s_peer_mutex) xSemaphoreGive(s_peer_mutex);
    vTaskDelete(NULL);
}

static int on_custom_data(esp_webrtc_custom_data_via_t via, uint8_t *data, int size, void *ctx)
{
    if (via == ESP_WEBRTC_CUSTOM_DATA_VIA_SIGNALING && data) {
        if (size == 4 && memcmp(data, "join", 4) == 0) {
            ESP_LOGI(TAG, "Browser join received, enable peer connection");
            if (s_webrtc) {
                if (s_reconnecting) {
                    /* 新播放请求: 排队 (当前重建完成后自动再重建一次连到最新请求) */
                    s_pending_join = true;
                    ESP_LOGI(TAG, "Join during reconnect, queued for next round");
                } else {
                    /* 统一走异步重建: enable(false) 彻底清理残留 pc (协商中/配对中/失败态)
                     * -> enable(true) 全新 pc. 首次连接同样适用 (多 ~500ms, 换来状态干净).
                     * ⚠️ 不能在信令回调上下文直接 pc_close -> esp_peer 任务等回调死锁卡死;
                     * 且直接 enable(true) 会被 esp_webrtc 内部 "协商中防重" 忽略 -> 旧 pc
                     * 残留永远连不上 (实测切换传输模式后死锁). */
                    s_reconnecting = true;
                    if (xTaskCreate(reconnect_task, "reconnect", 4096, s_webrtc, 5, NULL) != pdPASS) {
                        s_reconnecting = false;
                        ESP_LOGE(TAG, "Failed to create reconnect_task");
                    }
                }
            }
        } else if (size == 3 && memcmp(data, "bye", 3) == 0) {
            /* 浏览器 bye (手动断开/切换模式) -> 异步断开清理.
             * ⚠️ 无条件清理: 不能加 s_connected 条件 —— 未成功连接的残留 pc
             * (协商中/配对中) 不清理会导致后续 join 全部被防重忽略 (死锁). */
            ESP_LOGI(TAG, "Browser bye received, schedule disconnect");
            if (s_webrtc) {
                if (xTaskCreate(bye_task, "bye", 4096, NULL, 5, NULL) != pdPASS) {
                    ESP_LOGE(TAG, "Failed to create bye_task");
                }
            }
        }
    }
    return 0;
}

/* ==================== 启动 (独立大栈任务) ==================== */
typedef struct {
    char room[64];
} start_arg_t;

static void webrtc_app_task(void *arg)
{
    start_arg_t *sa = (start_arg_t *)arg;

    /* 0. 屏蔽 esp_peer 内部高频日志 (PEER_DEF 每 ~10ms 一条, UART busy-wait 占满 CPU
     *    -> IDLE0 饿死触发 task_wdt, 也会把其它日志刷掉) */
    esp_log_level_set("PEER_DEF", ESP_LOG_WARN);
    /* UDPH (libpeer UDP 发送): 每个 RTP 包一条 "sendto us len=N", 播放时 25fps×多包
     * 疯狂刷屏且拖慢发送 (串口 busy-wait), 必须屏蔽到 WARN */
    esp_log_level_set("UDPH", ESP_LOG_WARN);
    /* 3A (esp_ipa AWB) 模型失配警告降噪: 不同光源色温下 rg/bg 在参考半径外是正常现象,
     * 算法仍会近似收敛, WARN 刷屏无意义; AE/AGC 不受影响 (INFO 级别以下不输出). */
    esp_log_level_set("esp_ipa_awb", ESP_LOG_ERROR);

    /* 1. 初始化 media_lib_sal (esp_peer/esp_webrtc 依赖 os/socket/tls 适配器) */
    if (media_lib_add_default_adapter() != ESP_OK) {
        ESP_LOGE(TAG, "media_lib_add_default_adapter failed");
    }
    /* 互斥量: 保护 peer 连接启停 (bye/reconnect 串行化, 防并发崩溃) */
    s_peer_mutex = xSemaphoreCreateMutex();

    /* 2. 预生成 DTLS 证书 (首次较慢) */
    esp_peer_pre_generate_cert();

    /* 3. 构建媒体系统 (esp_capture 视频管道) */
    if (media_sys_buildup() != 0) {
        ESP_LOGE(TAG, "Media system buildup failed");
        free(sa);
        vTaskDelete(NULL);
        return;
    }
    esp_webrtc_media_provider_t provider = {};
    media_sys_get_provider(&provider);

    /* 4. MQTT 信令配置 */
    mqtt_signal_cfg_t sig_cfg = {0};
    strncpy(sig_cfg.room_id, sa->room, sizeof(sig_cfg.room_id) - 1);

    /* 5. esp_webrtc 配置 (官方 API) */
    esp_webrtc_cfg_t cfg = {
        .signaling_impl = mqtt_signaling_get_impl(),
        .signaling_cfg = {
            .signal_url = (char *)"mqtt://1.15.105.86:1883",
            .extra_cfg = &sig_cfg,
            .extra_size = sizeof(sig_cfg),
        },
        .peer_impl = esp_peer_get_default_impl(),
        .peer_cfg = {
            .server_lists = s_ice,
            .server_num = 2,
            .ice_trans_policy = ESP_PEER_ICE_TRANS_POLICY_ALL,
            .video_info = {
                .codec = ESP_PEER_VIDEO_CODEC_H264,
                .width = s_video_w,
                .height = s_video_h,
                .fps = s_video_fps,
            },
            .audio_info = {
                .codec = ESP_PEER_AUDIO_CODEC_OPUS,
                /* ⚠️ 48000: RTP 音频时间戳按 sample_rate 节奏 (实测 ts 增量 960 = 20ms@48k).
                 * ES8311 硬件 16k, esp_capture 管道用 esp_asrc 重采样到 48k 编码 (SDP
                 * opus/48000/2 标准); 若用 16000 -> 浏览器按 48k 时钟播 16k 内容 -> 3 倍速. */
                .sample_rate = 48000,
            },
            .video_dir = ESP_PEER_MEDIA_DIR_SEND_ONLY,
            /* 音频: ES8311 已焊回 (2026-08-17), 双向对讲 SEND_RECV
             * (mic -> OPUS -> 浏览器; 浏览器 -> OPUS -> 解码 -> I2S -> ES8311 -> 喇叭) */
            .audio_dir = ESP_PEER_MEDIA_DIR_SEND_RECV,
            .enable_data_channel = false,
            .no_auto_reconnect = true,   /* 等浏览器 join 再协商 */
            .on_custom_data = on_custom_data,
            .extra_cfg = &s_peer_default_cfg,
            .extra_size = sizeof(s_peer_default_cfg),
        },
    };

    /* 6. 打开 + 设置 provider + 事件 + 关闭自动协商 + 线程调度 + 启动 */
    if (esp_webrtc_open(&cfg, &s_webrtc) != 0) {
        ESP_LOGE(TAG, "esp_webrtc_open failed");
        free(sa);
        vTaskDelete(NULL);
        return;
    }
    esp_webrtc_set_media_provider(s_webrtc, &provider);
    esp_webrtc_set_event_handler(s_webrtc, webrtc_event_handler, NULL);
    /* B 方案: 视频编码由 V4L2 M2M (/dev/video11) 提供, 编码器常驻
     * (esp_webrtc_start 启动, 不随连接启停 -> 对齐 esp32p4_rtsp_demo "encoders keep
     * running", 避免反复 stop/start 累积状态 -> 参考链断裂 -> 绿屏).
     * 未连接时仍持续取帧编码, 连接后直接发送. */
    /* 等浏览器 join 再建连 */
    esp_webrtc_enable_peer_connection(s_webrtc, false);
    media_lib_thread_set_schedule_cb(webrtc_thread_scheduler);

    if (esp_webrtc_start(s_webrtc) != 0) {
        ESP_LOGE(TAG, "esp_webrtc_start failed");
        esp_webrtc_close(s_webrtc);
        s_webrtc = NULL;
        free(sa);
        vTaskDelete(NULL);
        return;
    }
    /* 启动即编码: 立即设置视频码率 (直写 V4L2 M2M 编码器) */
    int br = esp_webrtc_set_video_bitrate(s_webrtc, VIDEO_BITRATE);
    ESP_LOGI(TAG, "pre-set video_bitrate=%d ret=%d", VIDEO_BITRATE, br);
    ESP_LOGI(TAG, "WebRTC camera started, room=%s (waiting join)", sa->room);

    free(sa);
    vTaskDelete(NULL);
}

int webrtc_app_start(const char *room_id)
{
    if (s_webrtc != NULL) {
        ESP_LOGW(TAG, "Already started");
        return 0;
    }
    start_arg_t *sa = calloc(1, sizeof(start_arg_t));
    if (sa == NULL) {
        return -1;
    }
    if (room_id) {
        strncpy(sa->room, room_id, sizeof(sa->room) - 1);
        strncpy(s_room, room_id, sizeof(s_room) - 1);
    } else {
        strncpy(sa->room, "default", sizeof(sa->room) - 1);
    }
    /* 大栈任务: esp_webrtc_open 内部有证书生成等重计算 */
    if (xTaskCreate(webrtc_app_task, "webrtc_app", 32 * 1024, sa, 5, NULL) != pdPASS) {
        free(sa);
        return -1;
    }
    return 0;
}

void webrtc_app_stop(void)
{
    if (s_webrtc) {
        esp_webrtc_close(s_webrtc);
        s_webrtc = NULL;
    }
    media_sys_deinit();
    s_connected = false;
}

bool webrtc_app_is_connected(void)
{
    return s_connected;
}

esp_webrtc_handle_t webrtc_app_get_handle(void)
{
    return s_webrtc;
}
