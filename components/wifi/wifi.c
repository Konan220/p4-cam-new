#include "wifi.h"
#include "cJSON.h"
#include "esp_hosted.h"
#include "esp_hosted_host_fw_ver.h"
#include <inttypes.h>
#include <stdbool.h>
#include <sys/types.h>

// 用于跟踪重连次数
static int s_retry_num = 0;
// STA 是否处于「连接尝试中」（已发起 esp_wifi_connect，尚未收到 CONNECTED/DISCONNECTED）
// 配网扫描前据此判断是否需要主动中断旧连接
static volatile bool s_sta_connecting = false;
// FreeRTOS 事件组用于在应用程序任务中传递事件
static EventGroupHandle_t s_wifi_event_group;
// 新增：全局回调函数指针声明
static wifi_callback_t s_wifi_callback = NULL;
// 网卡初始化完成标志
bool s_netif_init_done = false;
// WIFI初始化状态
bool wifi_initialized = false;
// WiFi 驱动是否已 init（esp_wifi_init 已调用；无 ssid 时 init_wifi 提前 return 也置位）
static bool s_wifi_driver_inited = false;
// 日志标签
static const char *TAG = "WIFI";
// STA 网卡句柄 (GOT_IP 时设置主机名用)
static esp_netif_t *s_sta_netif = NULL;
// 扫描结果回调（配网用）
static wifi_scan_result_callback_t s_scan_cb = NULL;
// 配网模式：停止自动重连（BLE who 触发；init_wifi 复位）
static bool s_stop_reconnect = false;
// WiFi 事件 handler 实例（deinit 时注销，避免重复配网后 handler 累积）
static esp_event_handler_instance_t s_wifi_evt_inst = NULL;
static esp_event_handler_instance_t s_ip_evt_inst = NULL;

/* 频段策略（2026-10-25 重写）：交给 C5 自动选择。
 * C5 为 2.4G + 5G 双频，驱动默认 WIFI_BAND_MODE_AUTO，无需主机侧干预。
 *
 * ⚠️ 绝不要在运行期调用 esp_wifi_set_band_mode()：
 *   ① 该 API 要求 WiFi 已 start（否则 ESP_ERR_WIFI_NOT_STARTED），且切换 band 会重启 STA；
 *   ② esp_hosted 2.12.6 rpc_wrap.c 在 STA_STOP 时置 netif_started=false，
 *      而 STA_START 的 post 又被 is_wifi_netif_started() 拦住 —— 状态机失步后
 *      StaConnected 因 `if (!netif_connected && netif_started)` 被丢弃，
 *      上层收不到 STA_CONNECTED / GOT_IP → esp_netif 不跑 DHCP → "已关联无 IP" 永久离线。
 *   2026-10-25 实测（SSID=CMCC-4WXF，只有 2.4G）：原"强制 5G + 3 次失败回退 AUTO"
 *   导致每次尝试 14.4s、3 次共 43s（超出 App 端 30s 超时），且回退瞬间 STA 停止后再无 IP。
 *
 * 因此只在 esp_wifi_start() 之前设一次国家码 CN（保证国内 2.4G 1~13 / 5G 信道可用），
 * 连接频段完全由 C5 自动决定。 */
static void wifi_apply_country_code(void)
{
    esp_err_t err = esp_wifi_set_country_code("CN", true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "设置国家码 CN 失败: %s", esp_err_to_name(err));
    }
}

/* ===== 分信道扫描（配网用）：扫一个信道 → 立即 BLE 回传该信道 AP → 自动扫下一信道 =====
 * 背景：原来全信道(channel=0)一次扫完再发，App 需等全部信道完成才看到列表（很慢）。
 *       改为逐信道扫描，每个信道 SCAN_DONE 后立即发送该信道 AP，App 实时刷新列表。 */
#define SCAN_START_CHANNEL 1
#define SCAN_END_CHANNEL   13   // 2.4G 常见信道 1~13
static int s_scan_chan = 0;        // 当前扫描信道（0=未在配网扫描）
static bool s_scan_running = false; // 配网扫描进行中

// 发送单个 AP（wifi_item）
static void send_ap_item(const wifi_ap_record_t *ap) {
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "type", "wifi_item");
    cJSON_AddStringToObject(item, "ssid", (const char *)ap->ssid);
    cJSON_AddNumberToObject(item, "rssi", ap->rssi);
    char bssid[18];
    snprintf(bssid, sizeof(bssid), "%02X:%02X:%02X:%02X:%02X:%02X",
             ap->bssid[0], ap->bssid[1], ap->bssid[2],
             ap->bssid[3], ap->bssid[4], ap->bssid[5]);
    cJSON_AddStringToObject(item, "bssid", bssid);
    cJSON_AddNumberToObject(item, "auth", ap->authmode);
    char *json = cJSON_PrintUnformatted(item);
    if (s_scan_cb) s_scan_cb(json ? json : "");
    if (json) cJSON_free(json);
    cJSON_Delete(item);
}

// 发送扫描结束标记 + 清理
static void send_scan_done(void) {
    cJSON *done = cJSON_CreateObject();
    cJSON_AddStringToObject(done, "type", "wifi_list_done");
    char *djson = cJSON_PrintUnformatted(done);
    if (s_scan_cb) s_scan_cb(djson ? djson : "");
    if (djson) cJSON_free(djson);
    cJSON_Delete(done);
    esp_wifi_scan_stop();
    esp_wifi_clear_ap_list();
    s_scan_cb = NULL;
    s_scan_running = false;
    s_scan_chan = 0;
}

// 启动当前信道的主动扫描（不结束扫描流程，供失败重试）
static esp_err_t scan_start_current_channel(void) {
    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = s_scan_chan,
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time = { .active = { .min = 80, .max = 200 } }, // 每信道更快
    };
    return esp_wifi_scan_start(&scan_cfg, false);
}

// 启动下一个信道扫描（SCAN_DONE 回调路径：失败即结束本次扫描）
static void scan_next_channel(void) {
    esp_err_t ret = scan_start_current_channel();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "信道 %d 扫描启动失败: %s", s_scan_chan, esp_err_to_name(ret));
        send_scan_done(); // 失败也结束本次扫描
    }
}

// 生成 "前缀_MAC地址" 格式的主机名
static void set_hostname_with_mac(esp_netif_t *netif, const char *prefix) {
    uint8_t mac[6];
    char hostname[32]; // 主机名缓冲区
    // P4 无原生 WiFi MAC (WiFi 由 C5 从机提供), 必须用 esp_hosted 从 C5 获取 WiFi STA MAC.
    // ⚠️ 不要用 esp_read_mac(ESP_MAC_WIFI_STA): P4 上会报 "mac type is incorrect (not found)".
    if (esp_hosted_iface_mac_addr_get(mac, 6, ESP_MAC_WIFI_STA) != ESP_OK) {
        ESP_LOGW("HOSTNAME", "获取 WiFi MAC 失败, 主机名用默认前缀");
        snprintf(hostname, sizeof(hostname), "%s", prefix);
        esp_netif_set_hostname(netif, hostname);
        return;
    }
    ESP_LOGI("HOSTNAME", "设备MAC地址: %02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    // 格式化主机名：前缀 + MAC 地址后6位（不含冒号）
    snprintf(hostname, sizeof(hostname), "%s_%02X%02X%02X%02X%02X%02X", prefix, mac[0], mac[1], mac[2], mac[3], mac[4],
             mac[5]);
    // 设置主机名
    esp_netif_set_hostname(netif, hostname);
    ESP_LOGI("HOSTNAME", "设备主机名已设置为: %s", hostname);
}

// Wi-Fi 事件处理函数
static void event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        /* 配网/扫描模式：不自动连接旧 WiFi（避免扫描被打断、连上旧网触发 MQTT） */
        if (s_stop_reconnect || s_scan_running) {
            ESP_LOGI(TAG, "配网模式：不自动连接");
        } else {
            /* 频段交给 C5 自动选择（默认 AUTO 双频）：
             * 此处不切 band mode（切换会重启 STA 并让 esp_hosted 事件状态机失步）。 */
            esp_wifi_connect();
            s_sta_connecting = true;
            // 通知连接开始
            if (s_wifi_callback) {
                s_wifi_callback(WIFI_EVENT_CONNECTING, NULL);
            }
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)event_data;
        if (disc) {
            /* reason 便于定位：15=4WAY_HANDSHAKE_TIMEOUT(密码错) / 201=NO_AP_FOUND /
             * 2=AUTH_EXPIRE / 8=ASSOC_LEAVE / 205=CONNECTION_FAIL */
            ESP_LOGW(TAG, "断开原因: reason=%d", disc->reason);
        }
        /* 配网扫描可能正在等「旧连接已断开」这个事件 */
        s_sta_connecting = false;
        if (s_wifi_event_group) {
            xEventGroupSetBits(s_wifi_event_group, WIFI_DISCONNECTED_BIT);
        }
        /* 配网模式（BLE who 触发）：不再自动重连旧 WiFi，避免干扰配网 */
        if (s_stop_reconnect) {
            ESP_LOGI(TAG, "配网模式：已停止自动重连");
        } else if (s_retry_num < EXAMPLE_ESP_MAXIMUM_RETRY) {
            s_retry_num++;
            esp_wifi_connect();
            s_sta_connecting = true;
            ESP_LOGI(TAG, "重连尝试 %d/%d", s_retry_num, EXAMPLE_ESP_MAXIMUM_RETRY);
            if (s_wifi_callback) {
                s_wifi_callback(WIFI_EVENT_CONNECTING, NULL);
            }
        } else {
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
            ESP_LOGE(TAG, "连接失败，超过最大重试次数");
            // 通知连接失败
            if (s_wifi_callback) {
                s_wifi_callback(WIFI_EVENT_FAILED, NULL);
            }
        }
        // 通知断开连接
        if (s_wifi_callback) {
            s_wifi_callback(WIFI_EVENT_DISCONNECTED, NULL);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "获得IP地址:" IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_num = 0;
        s_sta_connecting = false;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);

        /* 打印实际连接信道/RSSI（判断是否真的落在 5G） */
        {
            wifi_ap_record_t ap_info;
            if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
                ESP_LOGI(TAG, "已连接 AP: ch=%d RSSI=%d (%s)",
                         ap_info.primary, ap_info.rssi,
                         ap_info.primary >= 36 ? "5G" : "2.4G");
            }
        }
        /* ⚠️ 省电模式必须在**关联之后**再确认一次: esp_wifi_set_ps(WIFI_PS_NONE)
         * 在 start() 后、关联前下发, 经 esp_hosted RPC 到 C5 后可能在关联/
         * 重连时被重置回默认 MIN_MODEM -> 出现「0% 丢包但 RTT 在 2ms↔70ms
         * 之间摆动」的典型 modem-sleep 特征 (电台只在 beacon 醒来时才收包)。 */
        {
            esp_err_t ps_err = esp_wifi_set_ps(WIFI_PS_NONE);
            wifi_ps_type_t ps = WIFI_PS_MIN_MODEM;
            esp_err_t ps_get = esp_wifi_get_ps(&ps);
            ESP_LOGI(TAG, "PS: set=%d get=%d mode=%d (%s)", (int)ps_err, (int)ps_get,
                     (int)ps, ps == WIFI_PS_NONE ? "NONE ok" : "仍开着省电!");
        }
        /* 空口尾延迟治理 (1080p25 卡顿的根因):
         * 实测 ICMP 1400B 在 -35dBm 下 p50=6ms 但 p99=50ms/max=277ms, 与 Chrome
         * 抖动缓冲(≈50ms)同量级 —— 个别包被推迟到帧重组截止之后, 那一帧就废了
         * (所以 packetsLost 极低, framesReceived 却只有 20~21fps)。
         * 2.4G 的 11b/g 低速档是尾延迟的主要放大器: 一个 1400B 包用 11Mbps 只需 1ms,
         * 掉到 1Mbps 要 11ms, 再重传两次就是 30~50ms。这里关掉 11b 只留 11g/11n,
         * 并把发射速率钉在 MCS7/SGI —— 信号 -35dBm 时速率不是瓶颈, 时延才是。
         * ⚠️ 实测 esp_hosted 2.12.6 从机固件对这三个 RPC 返回 0x106
         *    (ESP_ERR_NOT_SUPPORTED), 即当前 C5 slave 版本下不生效; 升级到
         *    3.x (含 "cp/wifi retries TX when pool full" 修复) 后本段会自动激活。
         * 全部走 esp_hosted RPC, 失败只记日志, 不影响已建立的连接。 */
        {
            esp_err_t e_proto = esp_wifi_set_protocol(WIFI_IF_STA,
                                                      WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
            esp_err_t e_rate = esp_wifi_config_80211_tx_rate(WIFI_IF_STA,
                                                             WIFI_PHY_RATE_MCS7_SGI);
            wifi_phy_mode_t phymode = WIFI_PHY_MODE_11G;
            (void)esp_wifi_sta_get_negotiated_phymode(&phymode);
            ESP_LOGI(TAG, "PHY: proto=%d rate=%d mode=%d (%s)", (int)e_proto, (int)e_rate,
                     (int)phymode,
                     (e_proto == ESP_ERR_NOT_SUPPORTED || e_rate == ESP_ERR_NOT_SUPPORTED)
                         ? "从机固件不支持(需 C5 slave 3.x)" : "已应用");
        }

        // GOT_IP 时设置主机名 (esp_hosted/C6 已就绪, 可安全获取 WiFi MAC)
        if (s_sta_netif) {
            set_hostname_with_mac(s_sta_netif, WIFI_NAME);
        }

        // 通知连接成功并获取IP
        if (s_wifi_callback) {
            s_wifi_callback(WIFI_EVENT_CONNECTED, NULL);
            s_wifi_callback(WIFI_EVENT_GOT_IP, event);
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_SCAN_DONE) {
        if (!s_scan_running) {
            /* 非配网扫描（系统其他扫描）→ 直接清理返回 */
            esp_wifi_scan_stop();
            esp_wifi_clear_ap_list();
            return;
        }
        /* 配网分信道扫描：取当前信道结果 → 逐个 BLE 发送 → 自动扫下一信道 */
        ESP_LOGI(TAG, "WiFi 扫描信道 %d 完成", s_scan_chan);
        uint16_t count = 0;
        esp_wifi_scan_get_ap_num(&count);
        if (count > 100) count = 100;

        if (count > 0) {
            wifi_ap_record_t *records = malloc(sizeof(wifi_ap_record_t) * count);
            if (records && esp_wifi_scan_get_ap_records(&count, records) == ESP_OK) {
                for (int i = 0; i < count; i++) {
                    send_ap_item(&records[i]); // 逐个发送（实时）
                }
            }
            if (records) free(records);
        }
        esp_wifi_clear_ap_list();

        /* 继续下一信道；扫完发结束标记 */
        if (s_scan_chan < SCAN_END_CHANNEL) {
            s_scan_chan++;
            scan_next_channel();
        } else {
            send_scan_done();
        }
    }
}

/* ==================== WiFi 扫描（配网用） ==================== */
/* 配网扫描前置：中断仍在进行的旧连接尝试。
 * 只停自动重连（s_stop_reconnect）不会打断已发起的 4-way 握手：密码错时它会持续
 * 十余秒，期间 esp_wifi_scan_start() 被驱动以 ESP_ERR_WIFI_STATE 拒绝
 * （日志表现为「信道 N 扫描启动失败: ESP_ERR_WIFI_STATE」）。
 * 这里主动 disconnect 并等 STA_DISCONNECTED，保证扫描立即就绪。 */
static void wifi_abort_sta_connection(void) {
    if (!s_wifi_driver_inited || !wifi_initialized || s_wifi_event_group == NULL) {
        return;
    }
    wifi_ap_record_t ap = {0};
    bool associated = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK);
    if (!associated && !s_sta_connecting) {
        return; // 空闲状态，无需中断
    }

    xEventGroupClearBits(s_wifi_event_group, WIFI_DISCONNECTED_BIT);
    esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "中断旧 WiFi 连接失败: %s", esp_err_to_name(err));
        return;
    }
    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group, WIFI_DISCONNECTED_BIT,
                                           pdTRUE, pdFALSE, pdMS_TO_TICKS(1000));
    if (bits & WIFI_DISCONNECTED_BIT) {
        ESP_LOGI(TAG, "配网模式：旧 WiFi 连接已中断");
    } else {
        ESP_LOGW(TAG, "配网模式：等待 WiFi 断开超时，继续尝试扫描");
    }
}

esp_err_t wifi_scan_aps(wifi_scan_result_callback_t cb) {
    if (cb == NULL) return ESP_ERR_INVALID_ARG;
    s_scan_cb = cb;

    /* ⚠️ 必须在 esp_wifi_start() 之前置位：STA_START 事件在 start 返回前就可能
     * 回调，若此时 s_scan_running=false 会发起旧 WiFi 连接、打断配网扫描。 */
    s_scan_running = true;
    s_scan_chan = SCAN_START_CHANNEL;

    /* 确保 WiFi 驱动已 init 且已 start（STA 模式）：
     * 新设备 init_wifi 无 ssid 时会提前 return（驱动已 init 但未 start） */
    if (!s_wifi_driver_inited) {
        esp_netif_init();
        esp_event_loop_create_default();
        if (!s_netif_init_done) {
            esp_netif_t *sta = esp_netif_create_default_wifi_sta();
            if (!sta) { s_scan_cb = NULL; s_scan_running = false; return ESP_FAIL; }
            s_sta_netif = sta;
            s_netif_init_done = true;
        }
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        if (esp_wifi_init(&cfg) != ESP_OK) { s_scan_cb = NULL; s_scan_running = false; return ESP_FAIL; }
        s_wifi_driver_inited = true;
        if (s_wifi_event_group == NULL) s_wifi_event_group = xEventGroupCreate();
        esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, &s_wifi_evt_inst);
        esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL, &s_ip_evt_inst);
        esp_wifi_set_mode(WIFI_MODE_STA);
        wifi_apply_country_code();  /* 国家码须在 start 前设置（与 init_wifi 保持一致） */
        esp_wifi_start();
        wifi_initialized = true;
    } else if (!wifi_initialized) {
        /* 驱动已 init 但未 start */
        esp_wifi_set_mode(WIFI_MODE_STA);
        wifi_apply_country_code();
        esp_wifi_start();
        wifi_initialized = true;
    }

    /* 频段保持驱动默认 AUTO（2.4G+5G），不做任何切换：
     * 运行期调用 esp_wifi_set_band_mode() 会重启 STA，导致 esp_hosted 事件状态机失步。 */

    /* 进入配网扫描：停自动重连 + 中断仍在进行的旧连接，
     * 否则驱动在旧连接过渡期会以 ESP_ERR_WIFI_STATE 拒绝扫描。 */
    s_stop_reconnect = true;
    wifi_abort_sta_connection();

    /* 发起分信道主动扫描（从信道 1 开始；每个信道 SCAN_DONE 后立即回传并自动下一信道）。
     * 过渡态下 scan_start 仍可能返回 ESP_ERR_WIFI_STATE，短重试几次再放弃。 */
    esp_err_t ret = ESP_FAIL;
    for (int attempt = 1; attempt <= 3; attempt++) {
        ret = scan_start_current_channel();
        if (ret != ESP_ERR_WIFI_STATE) break;
        if (attempt < 3) {
            ESP_LOGW(TAG, "信道 %d 扫描暂不可用(ESP_ERR_WIFI_STATE)，150ms 后重试", s_scan_chan);
            vTaskDelay(pdMS_TO_TICKS(150));
        }
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "信道 %d 扫描启动失败: %s", s_scan_chan, esp_err_to_name(ret));
        send_scan_done(); // 失败也结束本次扫描（App 收到 wifi_list_done）
        return ESP_OK;
    }
    ESP_LOGI(TAG, "WiFi 分信道扫描已启动 (1~%d)", SCAN_END_CHANNEL);
    return ESP_OK;
}

void wifi_stop_auto_reconnect(void) {
    s_stop_reconnect = true;
    ESP_LOGI(TAG, "配网模式：停止 WiFi 自动重连");
    /* 收到 BLE who 就要立刻打断旧连接尝试：只置标志不会中止 4-way 握手，
     * 旧密码连接会再持续十余秒，把随后的配网扫描顶成 ESP_ERR_WIFI_STATE。 */
    if (s_wifi_driver_inited && wifi_initialized) {
        wifi_ap_record_t ap = {0};
        bool busy = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) || s_sta_connecting;
        if (busy) {
            esp_err_t err = esp_wifi_disconnect();
            if (err == ESP_OK) {
                ESP_LOGI(TAG, "配网模式：已中断进行中的 WiFi 连接");
            } else if (err != ESP_ERR_WIFI_NOT_CONNECT) {
                ESP_LOGW(TAG, "配网模式：中断 WiFi 连接失败: %s", esp_err_to_name(err));
            }
        }
    }
}

// Wi-Fi 初始化函数
void init_wifi(wifi_callback_t callback) {
    // 保存回调函数
    s_wifi_callback = callback;
    // 重新配网：允许自动重连新 WiFi
    s_stop_reconnect = false;
    // 步骤 1: 初始化底层TCP/IP栈和事件循环
    esp_netif_init();                // 初始化LwIP协议栈
    esp_event_loop_create_default(); // 创建默认事件循环
        // 步骤 2: 创建默认的Station网络接口
        if (!s_netif_init_done) {
        esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta(); // 为Station模式挂载「虚拟网卡」
        assert(sta_netif);                                            // 确保创建成功
        s_sta_netif = sta_netif;                                      // 保存句柄 (GOT_IP 时设置主机名)
        s_netif_init_done = true;                                     // 标志网卡初始化完成
        /* 不在 esp_wifi_init 前调 set_hostname_with_mac: esp_hosted (C6) 未就绪,
         * esp_hosted_iface_mac_addr_get 会失败/阻塞. 改在 GOT_IP 事件设置. */
    }

    // 步骤 3: 初始化Wi-Fi驱动基础配置
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg); // 启动WiFi驱动
    s_wifi_driver_inited = true;
    /* 打印 host 驱动与 C5 从机固件版本: esp_hosted 只在 debug 级别打这两项,
     * 排查「要不要重烧 C5 固件」时必须先知道实际在跑哪个版本 (slave 固件是
     * 独立编译烧录的, 与 P4 的 P4 固件版本可以脱节)。 */
    {
        esp_hosted_coprocessor_fwver_t fw = {0};
        if (esp_hosted_get_coprocessor_fwversion(&fw) == ESP_OK) {
            ESP_LOGI(TAG, "ESP-Hosted host(驱动)=%d.%d.%d slave(C5)=%" PRIu32 ".%" PRIu32 ".%" PRIu32,
                     ESP_HOSTED_VERSION_MAJOR_1, ESP_HOSTED_VERSION_MINOR_1,
                     ESP_HOSTED_VERSION_PATCH_1, fw.major1, fw.minor1, fw.patch1);
        } else {
            ESP_LOGW(TAG, "ESP-Hosted host(驱动)=%d.%d.%d, 读取 slave 版本失败",
                     ESP_HOSTED_VERSION_MAJOR_1, ESP_HOSTED_VERSION_MINOR_1,
                     ESP_HOSTED_VERSION_PATCH_1);
        }
    }

    // 步骤 4: 创建事件组用于任务同步
    s_wifi_event_group = xEventGroupCreate();

    // 步骤 5: 注册事件处理程序（保存实例句柄，deinit 时注销，避免重复配网后 handler 累积）
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, &s_wifi_evt_inst);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL, &s_ip_evt_inst);

    // 从nvs获取Wi-Fi配置
    const char *ssid = nvsGet("ssid");
    const char *password = nvsGet("password");
    if (strlen(ssid) == 0) {
        ESP_LOGE(TAG, "Wi-Fi SSID未配置，请通过BLE配置后重试");
        return;
    } else {
        ESP_LOGI(TAG, "从NVS获取到的Wi-Fi配置: SSID=%s, PASSWORD=%s", ssid, password);
    }

    // 步骤 6: 配置Wi-Fi为Station模式
    wifi_config_t wifi_config = {
        .sta =
            {
                .ssid = "", .password = "",
                /* 可选设置 (ESP32-C5特有):
                 * .scan_method = WIFI_FAST_SCAN, // 或 WIFI_ALL_CHANNEL_SCAN
                 * .bssid_set = false,           // 是否指定AP的MAC地址
                 * .threshold.authmode = WIFI_AUTH_WPA2_PSK, // 最低可接受的安全模式
                 * .listen_interval = 3,         // STA监听Beacon的间隔
                 * .pmf_cfg = { .capable = true, .required = false }, // WPA3相关
                 * .rm_enabled = true,            // 启用Radio Measurement (802.11k)
                 * .btm_enabled = true,           // 启用BSS Transition Management (802.11v)
                 * .mbo_enabled = true,           // 启用Multi-band Operation (MBO)
                 * .ft_enabled = false,           // 启用802.11r快速漫游
                 */
            },
    };
    /* 中文 SSID 是 UTF-8 多字节；确保 null 结尾，避免占满缓冲区无 \0 导致连接失败 */
    strncpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid) - 1);
    wifi_config.sta.ssid[sizeof(wifi_config.sta.ssid) - 1] = '\0';
    strncpy((char *)wifi_config.sta.password, password, sizeof(wifi_config.sta.password) - 1);
    wifi_config.sta.password[sizeof(wifi_config.sta.password) - 1] = '\0';
    // 步骤 7: 设置Wi-Fi配置
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wifi_config);

    // 步骤 8: 启动Wi-Fi
    /* 国家码必须在 start 之前设置（运行期改会重启 PHY/STA）；
     * 频段保持驱动默认 AUTO，由 C5 自动选择 2.4G / 5G（见文件头频段策略说明）。 */
    wifi_apply_country_code();
    esp_wifi_start();
    // 注意：set_inactive_time 必须在 WiFi 启动后调用，否则从机会返回 ESP_ERR_INVALID_STATE
    esp_wifi_set_inactive_time(WIFI_IF_STA, 15000); // 设置STA非活动超时时间为15秒
    esp_wifi_set_ps(WIFI_PS_NONE);  // 禁用省电模式，避免 MQTT keep-alive 超时
    wifi_initialized = true;
    ESP_LOGI(TAG, "Wi-Fi初始化完成，开始连接AP...");

    // 步骤 9: 等待连接结果（⚠️ 有限超时，不能无限阻塞——否则 WiFi 连不上时会卡住
    // 后续初始化（如 BLE 配网）；连接结果仍由 event_handler 异步回调驱动）
    EventBits_t bits =
        xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT, pdFALSE, pdFALSE, pdMS_TO_TICKS(20000));

    // 步骤 10: 根据事件位判断连接结果
    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "成功连接到AP SSID:%s", ssid);
        // 注意：时间同步相关操作可以移到回调函数中处理
    } else if (bits & WIFI_FAIL_BIT) {
        ESP_LOGI(TAG, "未能连接到AP SSID:%s", ssid);
    } else {
        ESP_LOGI(TAG, "等待连接结果超时（WiFi 连接在后台继续）");
    }
    // 删除事件组（如果需要可以保留给后续使用）
    // vEventGroupDelete(s_wifi_event_group);
}

void deinit_wifi(void) {
    if (!wifi_initialized && !s_wifi_driver_inited) {
        ESP_LOGW(TAG, "Wi-Fi未初始化，无需反初始化");
        return;
    }
    if (s_wifi_event_group) {
        vEventGroupDelete(s_wifi_event_group); // 删除事件组
        s_wifi_event_group = NULL;
    }
    /* 注销事件 handler：否则每次配网 deinit→init 都会再注册一份，
     * DISCONNECTED 被多份 handler 重复处理 → 并发 esp_wifi_connect() + 重试计数翻倍 */
    if (s_wifi_evt_inst) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, s_wifi_evt_inst);
        s_wifi_evt_inst = NULL;
    }
    if (s_ip_evt_inst) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, s_ip_evt_inst);
        s_ip_evt_inst = NULL;
    }
    esp_wifi_stop();                       // 停止Wi-Fi
    esp_wifi_deinit();                     // 反初始化Wi-Fi驱动
    s_wifi_driver_inited = false;
    wifi_initialized = false;
    ESP_LOGI(TAG, "Wi-Fi已反初始化");      // 日志输出
}

/* 是否已获得 IPv4 地址（STA netif）
 * ⚠️ esp_wifi_sta_get_ap_info() 只反映"已关联"，关联成功但 DHCP 失败时仍返回 ESP_OK，
 * 因此监控任务必须额外用本函数判断，否则会卡在"已关联无 IP"且永不重连。 */
bool wifi_has_ip(void)
{
    if (s_sta_netif == NULL) {
        return false;
    }
    esp_netif_ip_info_t ip_info = {0};
    if (esp_netif_get_ip_info(s_sta_netif, &ip_info) != ESP_OK) {
        return false;
    }
    return ip_info.ip.addr != 0;
}

bool wifi_get_sta_mac(uint8_t mac[6])
{
    if (mac == NULL) {
        return false;
    }
    /* P4 自身没有射频: STA MAC 由 C5 侧持有, esp_wifi_get_mac 会经 ESP-Hosted 取回。 */
    return esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK;
}