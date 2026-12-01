#include "bles.h"
#include "esp_hosted.h"
#include "esp_hosted_bluedroid.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <stdlib.h>
#include <string.h>

#define TAG "BLE_COMPONENT"

// 16位UUID定义
#define SERVICE_UUID        0xFFF0
#define CHAR_SEND_UUID      0xFFF1 // 发送数据特征
#define CHAR_RECEIVE_UUID   0xFFF2 // 接收数据特征
#define CCC_DESCRIPTOR_UUID 0x2902 // CCC描述符UUID

// 服务句柄数量
#define NUM_HANDLES 6 // 增加1个用于CCC描述符

/* 广播参数
 * 历史: 最初 0x20~0x40 (20~40ms) + 三信道, 每 20~40ms 抢三次空口 -> 实测空闲 ping
 *       平均 24~30ms、峰值 70ms 阶梯抖动 (0% 丢包但 RTT 2ms↔70ms), 视频一会一卡。
 *       于是被过度校正成 640~1280ms + 只 37 信道, 结果**可发现性被砍没了**:
 *       实测 PC 端 5 秒短扫描 5 次有 3 次完全扫不到 (App 就是这种感觉)。
 *
 * 现在: 保护 WiFi 的职责已经完全交给「播放中停广播」那道门 (ble_adv_suppress),
 *       播放时一个包都不发; 不播放时 WiFi 上没有媒体流, 只有 MQTT 心跳, 这点
 *       广播空口完全承受得起。所以回到三信道 + 100~150ms, 保证 App 秒级发现:
 *       每个广播事件 3 包 × ~0.3ms ≈ 1ms, 每 100ms 一次 -> 约占空口 1%
 *       (20~40ms 那版约 5~10%, 且是播放中也在发)。 */
static esp_ble_adv_params_t adv_params = {
    .adv_int_min = 0x00A0,    /* 100ms: 保证 App 一次短扫描就能发现 */
    .adv_int_max = 0x00F0,    /* 150ms */
    .adv_type = ADV_TYPE_IND,
    .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
    /* 三信道广播: 主机可能在 37/38/39 任一信道发起扫描, 只听 37 会让大部分
     * 扫描窗口直接落空 (实测就是这么漏的)。 */
    .channel_map = ADV_CHNL_ALL,
    .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};

/* ---- 广播门控 (与 V821 相同的策略) ----
 * C5 的 BLE 与 WiFi 共用一个 2.4G 射频, 任何广播事件都会在 WiFi 侧制造发送空窗。
 * 所以: 视频播放期间停止广播, 停播后自动恢复; **已建立的 BLE 连接不受影响**
 * (stop_advertising 只影响"能否被新主机发现", 不会断开已有连接)。
 * 所有重启广播的路径 (GAP 初始化完成 / 连接断开 / 主动 start) 都必须走
 * ble_adv_maybe_start(), 否则播放中会被这些回调重新打开。 */
static volatile bool s_adv_suppressed;   /* true = 视频播放中, 不允许广播 */
static volatile bool s_adv_running;      /* 驱动层当前是否在广播 */

static void ble_adv_maybe_start(void)
{
    if (s_adv_suppressed || s_adv_running) {
        return;
    }
    esp_err_t r = esp_ble_gap_start_advertising(&adv_params);
    if (r == ESP_OK) {
        s_adv_running = true;
    } else {
        ESP_LOGW(TAG, "start advertising failed: %s", esp_err_to_name(r));
    }
}

void ble_adv_suppress(bool suppress)
{
    if (suppress == s_adv_suppressed) {
        return;   /* 幂等: 每条链路状态边沿都会被调一次 */
    }
    s_adv_suppressed = suppress;
    if (suppress) {
        esp_err_t r = esp_ble_gap_stop_advertising();
        s_adv_running = false;
        ESP_LOGI(TAG, "视频播放中 -> 停止 BLE 广播 (%s), 已连接的 BLE 保持不断",
                 r == ESP_OK ? "ok" : esp_err_to_name(r));
    } else {
        ESP_LOGI(TAG, "播放结束 -> 恢复 BLE 广播");
        ble_adv_maybe_start();
    }
}

/* 广播看门狗 (5s): 事件已经把 s_adv_running 与驱动同步了, 这里是最后一道保险 ——
 * 万一对端断开/HCI 异常导致驱动单方面停了广播却没上报 STOP_COMPLETE,
 * s_adv_running 会停在 true, 之后任何 ble_adv_maybe_start() 都直接 return,
 * 设备就永久不可发现 (用户实测「用手机配过网之后蓝牙再也搜不到」)。
 * 只在「非门控 + 未在广播」时才重试, 所以正常状态下的开销就是每 5s 读两个 volatile。 */
#define BLE_ADV_WD_PERIOD_MS 5000
static void ble_adv_watchdog(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(BLE_ADV_WD_PERIOD_MS));
        if (!s_adv_suppressed && !s_adv_running) {
            ESP_LOGW(TAG, "广播未运行且非门控 -> 重新启动广播");
            ble_adv_maybe_start();
        }
    }
}

bool ble_adv_is_suppressed(void)
{
    return s_adv_suppressed;
}

// 获取 BLE 设备名称（每次生成，不存 NVS）
const char *ble_get_device_name(void) {
    static char name[32] = {0};
    if (name[0] == '\0') {
        snprintf(name, sizeof(name), "%s_%s", BLE_NAME, BLE_NAME_SUFFIX);
    }
    return name;
}

// 获取设备 ID（每次开机从 MAC 自动生成，不存 NVS）
const char *ble_get_device_id(void) {
    static char id[32] = {0};
    if (id[0] == '\0') {
        uint8_t mac[6];
        if (esp_hosted_iface_mac_addr_get(mac, 6, ESP_MAC_BT) == ESP_OK) {
            snprintf(id, sizeof(id), "%s_%02X%02X%02X%02X%02X%02X",
                     BLE_NAME, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        }
    }
    return id;
}

// BLE设备状态
static struct {
    uint16_t conn_id;
    uint16_t service_handle;
    uint16_t char_receive_handle;  // 接收特征句柄
    uint16_t char_send_handle;     // 发送特征句柄
    uint16_t char_send_ccc_handle; // CCC描述符句柄
    bool notify_enabled;           // 通知启用状态
    ble_event_callback_t event_cb;
    esp_gatt_if_t gatts_if;
} ble_dev;

// GAP事件处理
static void gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param) {
    switch (event) {
        case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
            if (param->adv_start_cmpl.status != ESP_BT_STATUS_SUCCESS) {
                /* 启动失败: 必须把影子状态打回 false, 否则之后的 ble_adv_maybe_start()
                 * 会因为 s_adv_running 恒为 true 而永远不再尝试 -> 设备彻底不可发现。 */
                s_adv_running = false;
                ESP_LOGE(TAG, "Advertising start failed: 0x%02x", param->adv_start_cmpl.status);
            } else {
                s_adv_running = true;
                ESP_LOGI(TAG, "Advertising started");
            }
            break;
        case ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT:
            /* ⚠️⚠️ 驱动在「主机连接建立」时也会自动停止广播, 同样会走到这里。
             * 旧实现只在 ble_adv_suppress()/ble_adv_maybe_start() 里改影子状态,
             * 于是第一次「手机连上再断开」之后 s_adv_running 永远是 true ->
             * 断开回调里的 ble_adv_maybe_start() 直接 return -> **BLE 再也不会广播**。
             * 现在把状态交回真实事件, 并在非门控状态下立刻重启广播。 */
            s_adv_running = false;
            ESP_LOGI(TAG, "Advertising stopped -> maybe restart (suppressed=%d)",
                     (int)s_adv_suppressed);
            ble_adv_maybe_start();
            break;
        default:
            break;
    }
}

// GATT事件处理
static void gatts_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param) {
    // 声明 perm 和 prop 变量
    esp_gatt_perm_t perm;
    esp_gatt_char_prop_t prop;

    switch (event) {
        case ESP_GATTS_REG_EVT:
            if (param->reg.status == ESP_GATT_OK) {
                // 保存GATT接口
                ble_dev.gatts_if = gatts_if;
                ESP_LOGI(TAG, "GATT server registered, gatts_if: %d", gatts_if);

                // 创建服务
                esp_gatt_srvc_id_t service_id = {.is_primary = true,
                                                 .id = {.inst_id = 0,
                                                        .uuid = {
                                                            .len = ESP_UUID_LEN_16,
                                                            .uuid = {.uuid16 = SERVICE_UUID},
                                                        }}};

                ESP_LOGI(TAG, "Creating service with UUID: %04X", SERVICE_UUID);
                esp_err_t create_ret = esp_ble_gatts_create_service(ble_dev.gatts_if, &service_id, NUM_HANDLES);

                if (create_ret != ESP_OK) {
                    ESP_LOGE(TAG, "Create service failed: %s", esp_err_to_name(create_ret));
                } else {
                    ESP_LOGI(TAG, "Service creation initiated");
                }
            } else {
                ESP_LOGE(TAG, "GATT server registration failed: %d", param->reg.status);
            }
            break;

        case ESP_GATTS_CREATE_EVT:
            ESP_LOGI(TAG, "Create service event: status=%d, service_handle=%d", param->create.status,
                     param->create.service_handle);

            if (param->create.status != ESP_GATT_OK) {
                ESP_LOGE(TAG, "Create service failed: %d", param->create.status);
            } else {
                ble_dev.service_handle = param->create.service_handle;

                // 确保服务句柄有效
                if (ble_dev.service_handle == 0) {
                    ESP_LOGE(TAG, "Invalid service handle: 0");
                    break;
                }

                ESP_LOGI(TAG, "Service created, handle: %d", ble_dev.service_handle);

                // 添加接收特征（可写）
                esp_bt_uuid_t char_receive_uuid = {
                    .len = ESP_UUID_LEN_16,
                    .uuid = {.uuid16 = CHAR_RECEIVE_UUID},
                };
                perm = ESP_GATT_PERM_WRITE;          // 只写权限
                prop = ESP_GATT_CHAR_PROP_BIT_WRITE; // 只写属性

                ESP_LOGI(TAG, "Adding Receive characteristic with UUID: %04X", CHAR_RECEIVE_UUID);
                esp_err_t add_char_ret =
                    esp_ble_gatts_add_char(ble_dev.service_handle, &char_receive_uuid, perm, prop, NULL, NULL);

                if (add_char_ret != ESP_OK) {
                    ESP_LOGE(TAG, "Add Receive characteristic failed: %s (0x%x)", esp_err_to_name(add_char_ret),
                             add_char_ret);
                } else {
                    ESP_LOGI(TAG, "Receive characteristic add initiated");
                }
            }
            break;

        case ESP_GATTS_ADD_CHAR_EVT:
            ESP_LOGI(TAG, "Add char event: status=%d, attr_handle=%d", param->add_char.status,
                     param->add_char.attr_handle);

            if (param->add_char.status != ESP_GATT_OK) {
                ESP_LOGE(TAG, "Add characteristic failed: %d", param->add_char.status);
            } else {
                // 通过UUID判断是哪个特征
                if (param->add_char.char_uuid.uuid.uuid16 == CHAR_RECEIVE_UUID) {
                    ble_dev.char_receive_handle = param->add_char.attr_handle;
                    ESP_LOGI(TAG, "Receive characteristic added, handle: %d", ble_dev.char_receive_handle);

                    // 添加发送特征（通知）
                    esp_bt_uuid_t char_send_uuid = {
                        .len = ESP_UUID_LEN_16,
                        .uuid = {.uuid16 = CHAR_SEND_UUID},
                    };
                    perm = ESP_GATT_PERM_READ;            // 只读权限
                    prop = ESP_GATT_CHAR_PROP_BIT_NOTIFY; // 通知属性

                    ESP_LOGI(TAG, "Adding Send characteristic with UUID: %04X", CHAR_SEND_UUID);
                    esp_err_t add_send_ret =
                        esp_ble_gatts_add_char(ble_dev.service_handle, &char_send_uuid, perm, prop, NULL, NULL);

                    if (add_send_ret != ESP_OK) {
                        ESP_LOGE(TAG, "Add Send characteristic failed: %s (0x%x)", esp_err_to_name(add_send_ret),
                                 add_send_ret);
                    } else {
                        ESP_LOGI(TAG, "Send characteristic add initiated");
                    }
                } else if (param->add_char.char_uuid.uuid.uuid16 == CHAR_SEND_UUID) {
                    ble_dev.char_send_handle = param->add_char.attr_handle;
                    ESP_LOGI(TAG, "Send characteristic added, handle: %d", ble_dev.char_send_handle);

                    // 添加CCC描述符
                    esp_bt_uuid_t ccc_uuid = {
                        .len = ESP_UUID_LEN_16,
                        .uuid = {.uuid16 = CCC_DESCRIPTOR_UUID},
                    };
                    perm = ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE;

                    uint8_t ccc_init_val[2] = {0x00, 0x01};
                    esp_attr_value_t descr_val = {.attr_max_len = 2, .attr_len = 2, .attr_value = ccc_init_val};

                    esp_attr_control_t ccc_control = {
                        .auto_rsp = ESP_GATT_AUTO_RSP // 关键修改：设置为自动响应
                    };

                    ESP_LOGI(TAG, "Adding CCC descriptor with UUID: %04X", CCC_DESCRIPTOR_UUID);
                    esp_err_t add_descr_ret =
                        esp_ble_gatts_add_char_descr(ble_dev.service_handle, &ccc_uuid, perm, &descr_val, &ccc_control);

                    if (add_descr_ret != ESP_OK) {
                        ESP_LOGE(TAG, "Add CCC descriptor failed: %s (0x%x)", esp_err_to_name(add_descr_ret),
                                 add_descr_ret);
                    } else {
                        ESP_LOGI(TAG, "CCC descriptor add initiated");
                    }
                }
            }
            break;

        case ESP_GATTS_ADD_CHAR_DESCR_EVT:
            if (param->add_char_descr.status != ESP_GATT_OK) {
                ESP_LOGE(TAG, "Add char descr failed");
            } else {
                // 保存CCC描述符句柄
                ble_dev.char_send_ccc_handle = param->add_char_descr.attr_handle;
                ESP_LOGI(TAG, "CCC descriptor added, handle: %d", ble_dev.char_send_ccc_handle);

                // 启动服务
                esp_ble_gatts_start_service(ble_dev.service_handle);

                // 设置广播数据 - 使用原始的128位UUID配置
                static uint8_t adv_service_uuid128[16] = {
                    0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                    0x00, 0x10, 0x00, 0x00, 0xF0, 0xFF, 0x00, 0x00, // 你的SERVICE_UUID是0xFFF0
                };

                // 构建厂商数据：Espressif CID(0x02E5) + BLE MAC(6字节)，供APP/iOS解析设备真实MAC
                static uint8_t mfr_data[8] = {0xE5, 0x02, 0, 0, 0, 0, 0, 0};
                uint8_t mac[6];
                esp_hosted_iface_mac_addr_get(mac, 6, ESP_MAC_BT); // 用蓝牙MAC，与广播地址一致
                mfr_data[2] = mac[0];
                mfr_data[3] = mac[1];
                mfr_data[4] = mac[2];
                mfr_data[5] = mac[3];
                mfr_data[6] = mac[4];
                mfr_data[7] = mac[5];
                ESP_LOGI(TAG, "Mfr data: MAC=%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

                // 创建广播数据结构
                esp_ble_adv_data_t adv_data = {
                    .set_scan_rsp = false,                                                // 非扫描响应
                    .include_name = false,                                                // 名称在扫描响应里
                    .include_txpower = true,                                              // 包含发射功率
                    /* ⚠️ 这两个不是广播间隔, 而是 AD 里宣告的「首选从机连接间隔」
                     * (Slave Connection Interval Range, 单位 1.25ms)。原来是 0x0006/0x000C
                     * = 7.5~15ms, 手机会按这个极短间隔建连, 连接事件密集抢 2.4G 空口。
                     * 改成 0x0050/0x00A0 = 100~200ms, 配网时延可接受, 空口让给视频。 */
                    .min_interval = 0x0050,                                               // 首选连接间隔下限 100ms
                    .max_interval = 0x00A0,                                               // 首选连接间隔上限 200ms
                    .appearance = 0x00,                                                   // 默认外观
                    .manufacturer_len = 8,                                                // 厂商数据长度(CID+MAC)
                    .p_manufacturer_data = mfr_data,                                      // 厂商数据
                    .service_data_len = 0,                                                // 无服务数据
                    .p_service_data = NULL,                                               // 无服务数据
                    .service_uuid_len = sizeof(adv_service_uuid128),                      // 服务UUID长度
                    .p_service_uuid = adv_service_uuid128,                                // 服务UUID数据
                    .flag = (ESP_BLE_ADV_FLAG_GEN_DISC | ESP_BLE_ADV_FLAG_BREDR_NOT_SPT), // 广播标志
                };

                // 配置广播数据
                esp_err_t config_ret = esp_ble_gap_config_adv_data(&adv_data);
                if (config_ret != ESP_OK) {
                    ESP_LOGE(TAG, "Config adv data failed: %s", esp_err_to_name(config_ret));
                } else {
                    ESP_LOGI(TAG, "Advertising data configured successfully");
                }

                // 使用结构体方式配置扫描响应数据（更简单可靠）
                esp_ble_adv_data_t scan_rsp_data = {
                    .set_scan_rsp = true,     // 这是扫描响应数据
                    .include_name = true,     // 关键：在扫描响应中包含完整设备名称
                    .include_txpower = false, // 通常扫描响应中不需要重复发射功率
                    .appearance = 0x00,
                    .manufacturer_len = 0,
                    .p_manufacturer_data = NULL,
                    .service_data_len = 0,
                    .p_service_data = NULL,
                    .service_uuid_len = 0, // 扫描响应中通常不重复服务UUID
                    .p_service_uuid = NULL,
                    // 扫描响应数据不需要设置flag、min_interval、max_interval
                };

                config_ret = esp_ble_gap_config_adv_data(&scan_rsp_data);
                if (config_ret != ESP_OK) {
                    ESP_LOGE(TAG, "配置扫描响应数据失败: %s", esp_err_to_name(config_ret));
                    break;
                }
                ESP_LOGI(TAG, "扫描响应数据配置成功");
                // 开始广播 (受视频播放门控)
                ble_adv_maybe_start();
            }
            break;

        case ESP_GATTS_WRITE_EVT:
            if (param->write.handle == ble_dev.char_receive_handle) {
                // 通知应用层 - 数据接收事件
                if (ble_dev.event_cb) {
                    ble_event_t event = {.type = BLE_EVENT_DATA_RECEIVED,
                                         .data_received = {.data = param->write.value, .length = param->write.len}};
                    ble_dev.event_cb(&event);
                }

                // 官方示例中通常需要发送响应
                if (param->write.need_rsp) {
                    esp_ble_gatts_send_response(ble_dev.gatts_if, param->write.conn_id, param->write.trans_id,
                                                ESP_GATT_OK, NULL);
                }
            } else if (param->write.handle == ble_dev.char_send_ccc_handle) {
                // 处理通知配置 - 添加长度检查
                if (param->write.len == 2) {
                    uint16_t ccc_value = *(uint16_t *)param->write.value;
                    ble_dev.notify_enabled = (ccc_value == 0x0001); // 启用通知
                    ESP_LOGI(TAG, "Notify %s", ble_dev.notify_enabled ? "enabled" : "disabled");

                    // 官方示例中通常需要发送响应
                    if (param->write.need_rsp) {
                        esp_ble_gatts_send_response(ble_dev.gatts_if, param->write.conn_id, param->write.trans_id,
                                                    ESP_GATT_OK, NULL);
                    }
                    // 通知应用层 - 通知启用事件
                    if (ble_dev.event_cb) {
                        ble_event_t event = {.type = BLE_EVENT_NOTIFY_ENABLED};
                        ble_dev.event_cb(&event);
                    }
                } else {
                    ESP_LOGE(TAG, "Invalid CCC value length: %d", param->write.len);

                    // 发送错误响应
                    if (param->write.need_rsp) {
                        esp_ble_gatts_send_response(ble_dev.gatts_if, param->write.conn_id, param->write.trans_id,
                                                    ESP_GATT_INVALID_ATTR_LEN, NULL);
                    }
                }
            }
            break;

        case ESP_GATTS_CONNECT_EVT:
            ble_dev.conn_id = param->connect.conn_id;
            /* 主机连上后驱动会自动停广播, 影子状态必须同步;
             * 否则断开时 ble_adv_maybe_start() 会误判"还在广播"而不重启。 */
            s_adv_running = false;
            // 打印ID
            ESP_LOGI(TAG, "Device connected, conn_id: %d", ble_dev.conn_id);
            // 设置MTU大小（协商 256：ATT 有效载荷 253，覆盖绝大多数场景）
            esp_ble_gatt_set_local_mtu(256);
            ESP_LOGI(TAG, "Set MTU to 256");

            // 通知应用层 - 连接事件
            if (ble_dev.event_cb) {
                ble_event_t event = {.type = BLE_EVENT_CONNECTED};
                ble_dev.event_cb(&event);
            }
            ESP_LOGI(TAG, "Device connected");
            break;

        case ESP_GATTS_DISCONNECT_EVT:
            ble_dev.conn_id = 0;
            ble_dev.notify_enabled = false; // 重置通知状态
            // 通知应用层 - 断开事件
            if (ble_dev.event_cb) {
                ble_event_t event = {.type = BLE_EVENT_DISCONNECTED};
                ble_dev.event_cb(&event);
            }
            ble_adv_maybe_start();   /* 受视频播放门控: 播放中不重开广播 */
            ESP_LOGI(TAG, "Device disconnected");
            break;

        case ESP_GATTS_MTU_EVT:
            // 官方示例中通常会处理MTU事件
            ESP_LOGI(TAG, "MTU updated: %d", param->mtu.mtu);
            break;

        default:
            break;
    }
}

// 初始化BLE
void ble_init(ble_event_callback_t callback) {
    esp_err_t ret;

    // 初始化所有状态
    memset(&ble_dev, 0, sizeof(ble_dev));

    // 初始化NVS
    ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // 1. Connect to co-processor (ESP32-C5) if not already up
    ESP_ERROR_CHECK(esp_hosted_connect_to_slave());

    // 2. Initialize remote BT controller on co-processor (ESP32-C5 via SDIO)
    ESP_ERROR_CHECK(esp_hosted_bt_controller_init());
    ESP_ERROR_CHECK(esp_hosted_bt_controller_enable());

    // 3. Open HCI channel to co-processor
    hosted_hci_bluedroid_open();

    // 4. Attach hosted HCI driver to Bluedroid (replaces internal VHCI on P4)
    esp_bluedroid_hci_driver_operations_t operations = {
        .send = hosted_hci_bluedroid_send,
        .check_send_available = hosted_hci_bluedroid_check_send_available,
        .register_host_callback = hosted_hci_bluedroid_register_host_callback,
    };
    esp_bluedroid_attach_hci_driver(&operations);

    // 5. 初始化Bluedroid
    ESP_ERROR_CHECK(esp_bluedroid_init());
    ESP_ERROR_CHECK(esp_bluedroid_enable());

    // 注册回调
    ESP_ERROR_CHECK(esp_ble_gatts_register_callback(gatts_event_handler));
    ESP_ERROR_CHECK(esp_ble_gap_register_callback(gap_event_handler));

    // 设置设备名称 - 在注册GATT应用前设置
    uint8_t mac[6];
    char ble_dev_name[32] = {0};
    // Get BT MAC from co-processor (C6)
    ESP_ERROR_CHECK(esp_hosted_iface_mac_addr_get(mac, 6, ESP_MAC_BT));

    // deviceid: 每次开机从 MAC 自动生成，不存 NVS
    ESP_LOGI(TAG, "deviceid: %s", ble_get_device_id());

    // ble_name: 每次开机自动生成，不存 NVS
    snprintf(ble_dev_name, sizeof(ble_dev_name), "%s_%s", BLE_NAME, BLE_NAME_SUFFIX);
    ESP_LOGI(TAG, "ble_name: %s", ble_dev_name);

    // 设置 BLE 广播名称
    ESP_ERROR_CHECK(esp_ble_gap_set_device_name(ble_dev_name));
    // 注册GATT应用
    esp_ble_gatts_app_register(0);

    // 设置事件回调
    ble_dev.event_cb = callback;

    /* 广播看门狗: 只能在这里创建 (它要用 s_adv_suppressed/s_adv_running,
     * 而这两个变量只可能被视频链路状态或 GAP 事件改写) */
    static bool s_wd_started;
    if (!s_wd_started) {
        s_wd_started = true;
        if (xTaskCreate(ble_adv_watchdog, "ble_adv_wd", 3072, NULL, 3, NULL) != pdPASS) {
            ESP_LOGW(TAG, "create ble_adv_watchdog failed");
        }
    }

    ESP_LOGI(TAG, "BLE initialization complete");
}

// 开始广播
void ble_start_advertising(void) {
    ble_adv_maybe_start();
}

// 停止广播
void ble_stop_advertising(void) {
    esp_ble_gap_stop_advertising();
}

/* 分包发送参数（MTU 协商 256 → ATT 有效载荷 253，分段大小保守取 240） */
#define BLE_SEGMENT_SIZE 240
#define BLE_EOM_MARK     0x00 // 消息结束标记（JSON 文本不含该字节，App 据此判断一条完整消息）
#define BLE_TX_QUEUE_LEN 16   // 发送队列深度

typedef struct {
    uint8_t *data;
    uint16_t length;
} ble_tx_item_t;

static QueueHandle_t s_tx_queue = NULL;
static TaskHandle_t  s_tx_task  = NULL;

/* 发送任务：从队列取消息 → 分包发送（段间短延时，避免 tx buffer 溢出） */
static void ble_tx_task(void *arg) {
    while (1) {
        ble_tx_item_t item;
        if (xQueueReceive(s_tx_queue, &item, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        uint16_t offset = 0;
        while (offset < item.length) {
            uint16_t chunk = item.length - offset;
            bool last = (chunk <= BLE_SEGMENT_SIZE);
            if (!last) chunk = BLE_SEGMENT_SIZE;

            uint8_t buf[BLE_SEGMENT_SIZE + 1];
            memcpy(buf, item.data + offset, chunk);
            uint16_t send_len = chunk;
            if (last) {
                buf[chunk] = BLE_EOM_MARK;
                send_len = chunk + 1;
            }

            esp_err_t ret = esp_ble_gatts_send_indicate(ble_dev.gatts_if, ble_dev.conn_id,
                                                        ble_dev.char_send_handle, send_len, buf, false);
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "Send failed: %s (off=%d)", esp_err_to_name(ret), offset);
                break;
            }
            offset += chunk;
            vTaskDelay(pdMS_TO_TICKS(15)); // 防 tx buffer 溢出
        }
        free(item.data);
    }
}

// 发送数据（通过通知特征；异步队列，长消息自动分包，末段末尾追加 0x00）
void ble_send_data(const uint8_t *data, uint16_t length) {
    if (ble_dev.notify_enabled == false) {
        ESP_LOGW(TAG, "Cannot send data: notify not enabled");
        return;
    }
    if (data == NULL || length == 0) {
        return;
    }

    // 惰性初始化发送队列 + 任务
    if (s_tx_queue == NULL) {
        s_tx_queue = xQueueCreate(BLE_TX_QUEUE_LEN, sizeof(ble_tx_item_t));
        if (s_tx_queue == NULL) {
            ESP_LOGE(TAG, "tx queue create failed");
            return;
        }
        if (xTaskCreate(ble_tx_task, "ble_tx", 4096, NULL, 5, &s_tx_task) != pdPASS) {
            ESP_LOGE(TAG, "tx task create failed");
        }
    }

    ble_tx_item_t item = {.data = malloc(length), .length = length};
    if (item.data == NULL) {
        ESP_LOGE(TAG, "tx malloc failed: %d", length);
        return;
    }
    memcpy(item.data, data, length);

    if (xQueueSend(s_tx_queue, &item, pdMS_TO_TICKS(100)) != pdTRUE) {
        free(item.data);
        ESP_LOGW(TAG, "BLE tx queue full, drop %d bytes", length);
    }
}

// 反初始化BLE
void ble_deinit(void) {
    // 停止广播
    esp_ble_gap_stop_advertising();

    // 反初始化蓝牙
    esp_bluedroid_disable();
    esp_bluedroid_deinit();
    hosted_hci_bluedroid_close();
    esp_hosted_bt_controller_disable();
    esp_hosted_bt_controller_deinit(true);

    ESP_LOGI(TAG, "BLE 去初始化完成");
}