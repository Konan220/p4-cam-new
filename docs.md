# ESP_P4_CAT — WebRTC 智能摄像头固件文档

> 基于 **ESP-IDF v6.0.2** + **官方 esp_webrtc / esp_capture** 的实时视频流方案。
> SC2336 摄像头 → V4L2 M2M 硬件编码 → WebRTC → 手机 App / 浏览器低延迟播放。
> 文档更新：2026-09-10

---

## 1. 系统概述

本固件运行在 **WT9932P4-TINY** 开发板上：**ESP32-P4 作为 Host**（视频/音频/WebRTC），
**ESP32-C5 作为协处理器**（WiFi6/BT，经 SDIO 与 P4 通信，ESP-Hosted 方案）。

数据链路：
```
SC2336 摄像头 (MIPI CSI) → ISP → V4L2 M2M H.264 硬件编码 → esp_peer (WebRTC)
  → P2P 直连 或 TURN 中继 → App/浏览器播放
```

业务链路：
```
设备 ↔ MQTT (device/{no}/cmd + device/{no}/event) ↔ 后端 ↔ App
```

---

## 2. 系统架构

```mermaid
flowchart LR
    subgraph 设备端 WT9932P4-TINY (Host P4)
        CAM[SC2336 MIPI CSI<br/>SCCB SDA=7 SCL=8<br/>RST=1] --> V4L2[/dev/video0<br/>esp_video CSI+ISP<br/>RAW10 1920x1080@25/]
        V4L2 --> M2M[v4l2_m2m 直通 OUEV<br/>/dev/video11 H.264 硬件编码]
        M2M --> WR[esp_webrtc + esp_peer<br/>RTP/DTLS/ICE/TURN]
        WR <--> MS[webrtc_app<br/>MQTT 信令]
        MS <--> U1[UART1 IO22/23<br/>与 MCU 交换 JSON]
    end
    C5[ESP32-C5 slave<br/>WiFi6/BT] <-->|SDIO 4-bit<br/>CMD19 CLK18 D0-3:14-17 RST54| WR
    C5 <-->|WiFi| BROKER[(MQTT broker<br/>1.15.105.86:1883)]
    MS <-->|MQTT| BROKER
    WR <-->|RTP/SRTP<br/>TURN relay| TURN[TURN server<br/>1.15.105.86:3478<br/>admin/123456]
    BROKER <-->|WebSocket :8083/mqtt| WEB[web/index.html<br/>浏览器]
    TURN <-->|relay 模式| WEB
    WR <-->|P2P 直连<br/>srflx/host| WEB
```

**核心链路**: SC2336 RAW10 → ISP → OUEV → /dev/video11 M2M H.264 →
 esp_peer (DTLS/SRTP/ICE) → P2P 直连 或 TURN relay → 客户端解码。

---

## 3. 硬件平台

| 项目 | 配置 |
|------|------|
| Host 芯片 | ESP32-P4 (rev v3.2, WT9932P4-TINY 自绘板), 400MHz 双核 |
| Slave 芯片 | ESP32-C5 (WT9932P4-TINY 板载), SDIO 4-bit 连接 |
| SDIO 引脚 | CMD=19 CLK=18 D0=14 D1=15 D2=16 D3=17 RST=54 |
| 摄像头 | SC2336 MIPI CSI 2lane RAW10 1920x1080@25fps, 模组自带 24MHz 晶振 |
| 摄像头引脚 | SCCB SDA=7 SCL=8 (50kHz)。⚠️ FPC 4/5 脚与官方板接反: 用户板 FPC4=IO1(LDO使能) FPC5=IO0(RST) (官方板 FPC4=IO0 FPC5=IO1), PWDN 未接 |
| 音频 ES8311 | I2C 复用 7/8 (0x18), I2S MCLK=13 BCLK=12 WS=10 DIN=9 DOUT=11, 16kHz |
| 功放 NS4150B | CTRL=IO53 (pa_pin 高电平使能) |
| 串口 console | IO24/25 (烧录+日志, UART0) |
| 串口 UART1 | TX=22 RX=23 115200, 与下位机 MCU 交换 JSON |
| 夜视补光 | IO28 红外 LED（高电平点亮，仅开关不调光；夜视时按环境光自动开/关）⚠️ 2026-10-26 用户明确定义：**IO28=红外、IO29=WS2812**（取代 10-16 对调记录，固件已改） |
| 补光灯 | IO29 WS2812 ×5（单总线，全白；`led` 命令手动开关）⚠️ 2026-10-16 产品定稿：补光灯**亮=画面按白天显示**（立即彩色+红外灭，测光暂停）；灭=恢复自动判定 |
| Flash / PSRAM | 16MB Flash / 32MB PSRAM (200MHz) |

### 3.1 C5 协处理器（从机）固件烧录

> ⚠️ **两个芯片各刷各的固件**：P4 烧录的是本仓库 host 程序（§8）；C5 需要**单独烧录 ESP-Hosted slave 固件**（网络适配器），两者不通用。

C5 从机固件来自 ESP-Hosted 组件自带 slave 工程，**直接在本仓库目录下**编译烧录：

```bash
# 设置目标为 esp32c5（不是 C6！本项目板载 C5）
idf.py -C managed_components/espressif__esp_hosted/slave/ -B build_slave set-target esp32c5

# 编译
idf.py -C managed_components/espressif__esp_hosted/slave/ -B build_slave build

# 烧录（COM 口为 C5 从机的串口，与 P4 host 的 COM19 不同，按实际接线）
idf.py -C managed_components/espressif__esp_hosted/slave/ -B build_slave -p COM1 flash
```

- 产物：`build_slave/network_adapter.bin`
- 官方默认示例是 C6，target 换成 `esp32c5` 即可（ESP32-C5 支持 SDIO，见
  `managed_components/espressif__esp_hosted/slave/README.md`）
- ⚠️ **SDIO 引脚**：P4 主机侧使用 slot1 默认引脚
  （CMD=19 CLK=18 D0=14 D1=15 D2=16 D3=17 RST=54，见上表）。
  C5 从机侧 SDIO 引脚由芯片固定（CMD=10 CLK=9 D0=8 D1=7 D2=14 D3=13），Kconfig range 锁死，
  **不要也不能按主机引脚修改**；从机侧唯一可按板配置的是 `CONFIG_ESP_SDIO_GPIO_RESET=54`
  （见 `c5_slave_sdkconfig.defaults`）。
- 检查从机是否就绪：P4 串口日志应出现 `transport: Slave chip Id[12]` /
  `Coprocessor Boot-up`，WiFi 才由 C5 提供。

---

## 4. 分区与 OTA

`partitions.csv`（16MB Flash，**双 OTA 槽**）：

```
nvs(0x11000,32K) + phy_init(0x1F000,4K) + otadata(0x20000,8K)
  + ota_0(0x30000,5MB) + ota_1(0x530000,5MB) + spiffs(0xA30000,~5.8MB)
```

- **烧录写 ota_0**（标准 `idf.py flash` 写 app@0x30000）
- **otadata 全 0xFF（无效）时，bootloader 启动 ota_0**（ESP-IDF `find_default_boot_partition`：无 factory 分区时取第一个 OTA 槽）
- OTA 升级经 MQTT `ota` 指令 → HTTP 下载 → 写入空闲槽 → 切换 otadata → 重启

⚠️ **排查经验**：设备"烧了最新固件但行为没变"，多半是**从旧 OTA 槽启动**。先读
otadata（`esptool read_flash 0x20000 0x2000`）确认；必要时把 app 同时烧到两个槽
（0x30000 和 0x530000）或 erase-flash 彻底重烧。

---

## 5. 组件结构

```
ESP_P4_CAT/
├── main/                      # 业务主程序
│   ├── main.c                 # app_main 入口
│   ├── config.h               # 全局配置（固件版本/设备类型）
│   ├── event_handler.c        # ★ WiFi/MQTT/BLE 事件 + MQTT 消息按 type 路由
│   ├── msg_handler.c          # 业务消息解析（analysis_mqtt_data）+ BLE/UART
│   ├── debug_api.c            # MQTT DEBUG 查询（响应发到 DEBUG/{device_id}）
│   ├── cpu_stats.c            # 每 30s 打印任务 CPU 占比（双核绑核验证）
│   └── temp_monitor.c         # 每 5s 打印 P4 片内温度（C5 无温度 RPC，见 §23）
├── components/
│   ├── camera_capture/        # ★ 抓拍组件（帧钩子 → JPEG → MQTT 回传/上报; 观看中丢弃请求）
│   ├── webrtc_app/            # ★ WebRTC 业务层
│   │   ├── webrtc_app.c       # esp_webrtc 启动层（启动即编码/码率控制/重连任务）
│   │   ├── mqtt_signal.c      # esp_peer MQTT 信令实现（join/answer/candidate/night/led/bye）
│   │   ├── media_sys.c        # esp_capture 视频管道
│   │   └── night_mode.c       # 夜视（黑白+红外 LED 自动）/ 补光灯控制
│   ├── esp_webrtc/            # 官方组件（本地克隆，已裁剪官方信令，只用 MQTT 信令）
│   ├── av_render/             # 音频渲染（I2S → ES8311）
│   ├── mqttClient/            # 主 MQTT 客户端（唯一连接，业务+信令共用）
│   ├── bles/                  # BLE 设备名/广播/配网
│   ├── wifi/                  # WiFi STA（NVS 存 SSID/密码）
│   ├── nvskv/                 # NVS 键值存储
│   ├── syncTime/              # SNTP 时间同步
│   ├── uart1/                 # UART1 与 MCU JSON 通信
│   ├── httpOta/               # HTTP OTA
│   ├── ws2812/                # WS2812 白光补光灯驱动（RMT, IO29 ×5）
│   └── camera_config/         # SC2336 传感器配置（曝光/增益/PWL）
├── managed_components/        # registry 组件（esp_capture/esp_video/esp_h264/esp_peer 等）
├── web/index.html             # 浏览器调试页（MQTT WebSocket + WebRTC）
├── web/capture_test.html      # ★ 抓拍测试页（模拟 MCU 发拍照指令 + 分片接收显示照片）
├── build_slave/               # C5 协处理器固件构建目录
└── build/ESP_P4_CAT.bin       # 编译产物
```

### 关键依赖（managed_components）

| 组件 | 用途 |
|------|------|
| espressif/esp_capture | 采集管道（v4l2 src + 编码 sink） |
| espressif/esp_video | CSI/ISP 视频设备 |
| espressif/esp_h264 | H.264 硬件编码器 |
| espressif/esp_peer | WebRTC peer（ICE/DTLS/SRTP/RTP） |
| espressif/esp_cam_sensor | 摄像头传感器驱动 |
| espressif/media_lib_sal | media_lib 系统抽象（必须 `media_lib_add_default_adapter()`） |
| espressif/esp_hosted / esp_wifi_remote | C5 协处理器 WiFi 通信 |

---

## 6. MQTT 协议

设备复用**唯一 MQTT 连接**（broker `1.15.105.86:1883`，client_id = `device_no`），
主题统一为：

| 方向 | 主题 | 说明 |
|------|------|------|
| 下行（订阅） | `device/{device_no}/cmd` | 收业务指令 + WebRTC 信令 |
| 上行（发布） | `device/{device_no}/event` | 发 info/confirm/offer/candidate/bye 等 |
| 调试（发布） | `DEBUG/{device_id}` | 调试查询响应（time/uptime/heap 等） |

> 2026-08-24 已从 `webrtc/{room}/to_dev + to_web` 统一迁移到 `device/{no}/cmd + event`。

### 6.1 下行消息（device/{no}/cmd）

**信令类型**（`event_handler` 按 `type` 路由到 `mqtt_signal_on_data`）：

| type | 载荷 | 用途 |
|------|------|------|
| `join` | `{type, room, name}` | 浏览器/App 加入，设备回 offer |
| `answer` | `{type, sdp}` | 客户端 answer SDP |
| `candidate` | `{type, candidate}` | 客户端 ICE 候选 |
| `night` | `{type, enable, force?}` | 夜视：`enable=true` 启用（按环境光自动切 黑白+红外/彩色）；`force:true` 强制夜视（不测光，红外常开）；`enable=false` 关闭（红外灯灭+恢复彩色） |
| `led` | `{type, enable}` | WS2812 白光补光灯 ×5 开关（全白/熄灭；亮=画面按白天显示[彩色+红外灭]，灭=恢复自动判定） |
| `bye` | `{type}` | 客户端断开 |

**业务类型**（路由到 `analysis_mqtt_data`）：

| type | 载荷 | 说明 |
|------|------|------|
| `ota` | `{url, target?, fw?, code}` | HTTP OTA 升级。`target=mcu` 走 CH32 中继，缺省/`esp32` 为 P4 自升级；`action=stop` 可协作取消。**清扫中直接回 `confirm(no, reason=busy)` 拒绝**（见 §6.3） |
| `time` | - | 返回当前时间（发到 DEBUG） |
| `wifi` / `heap` / `uptime` / `sysinfo` / `tasks` | - | 调试查询（发到 DEBUG） |
| `reset` | - | 调试重置 |
| `DeleteDevice` | - | 恢复出厂 |
| `RestartDevice` | - | 重启 |
| `timezone` | `{data}` | 设置时区 |
| `config` / `mode` / `clean` | `{...code}` | 设备控制指令 → 转发 MCU(UART1)，回 `confirm` |
| `cancel_delay` | `{code?}` | AI 判定全无猫 → 取消 MCU 延时等待（转发 MCU(UART1)，见 §13；后端当前不带 code） |
| `capture` | - | 拍照指令（网页模拟 MCU 的调试入口；无人观看时抓拍，见 §13） |
| `tempkey` | `{tmpSecretId,tmpSecretKey,sessionToken,startTime,expiredTime,bucket,region,endpoint,prefix}` | COS 临时密钥下发（响应设备上行 `{"type":"tempkey"}`，见 §13） |

### 6.2 上行消息（device/{no}/event）

| type | 说明 |
|------|------|
| `info` | 连上 broker 后立即发布（版本/型号/名称/deviceid/时区） |
| `confirm` | 指令确认回执 `{type, code, status: ok\|no, reason?}`；`reason=busy` 表示设备正在清扫（OTA 被拒，见 §6.3） |
| `status` | CH32 运行状态 `{"type":"status","run_status":0\|1}`（0 空闲 / 1 清扫中，只在变化时上报）→ 原样上云；P4 同时用它判断「能否 OTA」（见 §6.3） |
| `photo` | 抓拍完成 `{"type":"photo","event":"captured","file":"photo_….jpg","size","scene"}`与 COS 上传结果 `event: uploaded\|upload_failed`（CH32 capture 触发，见 §13；`scene` ∈ cat/bin） |
| `tempkey` | `{"type":"tempkey"}` 请求 COS 临时密钥（服务端回 `device/{no}/cmd`，见 §13） |
| `offer` | WebRTC offer SDP（收到 join 后回） |
| `candidate` | WebRTC ICE 候选 |
| `bye` | 断开通知 |
| `event`(night_view) | 实时画面状态 `{"type":"event","event":"night_view","value":1\|0}`（1=夜间黑白+红外 / 0=白天彩色）；状态变化 / 开机 / night与led命令受理 / 观看者加入时上报 → 后端转发 App 刷新「日间/夜间」角标（见 §14.1-7） |

---

### 6.3 清扫中拒绝 OTA（2026-11-18，v3.32 / 固件 1.0.3）

**为什么**：清扫由 CH32 自己跑（定时 / 雷达自动 / 本机按键触发时云端完全不知道）。
P4 自升级会重启主机、MCU 升级会独占串口通道，两者都会打断正在进行的清扫。

**怎么判断「清扫中」**（`main/mcu_work.c`）：

| 来源 | 说明 | 优先级 |
| --- | --- | --- |
| CH32 `status` 上报 | `{"type":"status","run_status":1}` 开始清扫 / `run_status:0` 结束（`clean_state.c` 的 CLEAN_START / 清扫结束事件触发，见 V30_ONE_State_P4） | 高（收到即以它为准，兜底窗口作废） |
| P4 兜底窗口 | P4 成功把 `clean` 转发给 MCU 后开 `MCU_WORK_FALLBACK_WINDOW_S`（180s）；老版本 CH32 不上报 run_status 时靠它兜底 | 低（仅 `run_status` 未知时生效） |

**怎么拒绝**：`analysis_mqtt_data()` 的 `ota` 分支最先检查，命中就回

```json
{"type":"confirm","code":"U…","status":"no","reason":"busy"}
```

并且**不启动任何 OTA 动作**（不下载、不占用串口通道）。

**云端怎么处理**：后端 `Webhook::handleConfirm` 把 `reason` 透传给
`ForceUpgradeService::recordConfirm()`：
- `reason=busy` → 设备置 `deferred`（排队等空闲），**撤销本次 attempts 计数**，60s 后自动重下发；
- 其它 `no` → 正常按失败重试（5 次用尽置 `fail`）。

因此「强制升级」任务遇到正在清扫的设备会一直排队，清扫结束后自动升级，
管理端看到的是「等设备空闲」而不是「失败」。

> 注：普通（手动）升级批次命中 busy 时仍记 `fail`，但 error 文案改为「设备正在清扫，请空闲后重试」。

---

## 7. WebRTC 信令流程

```
App/浏览器                     设备
   │  join → MQTT cmd           │
   │───────────────────────────▶│ mqtt_signal_on_data → on_custom_data("join")
   │                            │ reconnect_task: enable(false)+200ms+enable(true)
   │                            │ esp_peer 生成 offer
   │  ◀── offer ── event ───────│
   │  answer → MQTT cmd         │
   │───────────────────────────▶│ setRemoteDescription
   │  candidate ↔ MQTT cmd/event│ ICE 候选交换（Trickle）
   │  ... 建连 + SRTP ...        │
   │  ◀── RTP/SRTP 视频流 ──────│ P2P 或 TURN 中继
```

- 设备是 **ICE-lite**（Controlling 方），`ice_trans_policy = ALL`
- STUN/TURN：`stun/turn:1.15.105.86:3478`（coturn，user `admin` / psw `123456`）
- 收到 `bye` → 异步断开清理（防旧连接残留导致绿屏）
- 收到重复 `join` → 先断开旧连接再重建（`reconnect_task`，最多 3 轮防死循环）

### P2P / 中继策略

| 场景 | 路径 | 说明 |
|------|------|------|
| 设备 WiFi + 客户端 WiFi | **P2P 局域网直连** | 最优 |
| 设备 WiFi + 客户端公网/WiFi | P2P（host/srflx 打洞） | 依赖双方 NAT |
| 设备 WiFi + 客户端 **4G/5G** | **TURN 中继** | 运营商对称 NAT/CGNAT，打洞必失败 |

- 固件对 TURN 中继连接自动降码率到 **1Mbps**（VPS 出口带宽有限）
- App 端检测蜂窝/对称 NAT 会强制 `iceTransportPolicy=relay`（跳过打洞加速）
- 中继连接日志：`conn paired=... RELAY(TURN) bitrate=1048576`

---

## 8. 构建与烧录

环境变量（Windows PowerShell）：

```powershell
$env:IDF_PATH = "O:\Env\ESPIDF\v6.0.2\v6.0.2\esp-idf"
$env:IDF_TOOLS_PATH = "C:\Espressif"
$env:IDF_PYTHON_ENV_PATH = "C:\Espressif\tools\python\v6.0.2\venv"
$env:PATH = "C:\Espressif\tools\riscv32-esp-elf\...\bin;C:\Espressif\tools\cmake\3.30.2\bin;C:\Espressif\tools\ninja\1.12.1;C:\Espressif\tools\python\v6.0.2\venv\Scripts;$env:PATH"
```

构建 + 完整烧录：

```powershell
Set-Location O:\Soft\ESPIDF_Project\ESP_P4_CAT
python $env:IDF_PATH\tools\idf.py build
python -m esptool --chip esp32p4 -b 460800 --before default-reset --after hard-reset `
  write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m `
  0x2000 build\bootloader\bootloader.bin `
  0x10000 build\partition_table\partition-table.bin `
  0x20000 build\ota_data_initial.bin `
  0x30000 build\ESP_P4_CAT.bin
```

> 产物 `build\ESP_P4_CAT.bin`（约 3.15MB）。调试用 `idf.py -p COM19 monitor`。

---

## 9. 已知问题与经验（踩坑记录）

1. **ES8311 与 SC2336 不能共存于同一 I2C 总线**（除非 ES8311 供电正常）：ES8311 供电异常会
   把 IO7/8 拉死 → SC2336 初始化间歇失败。ES8311 装回前必须确认供电。
2. **esp_video_init 假成功检测必须用 `open()`**：`stat()` 会误判。
3. **MQTT buffer 必须 >2KB**：默认 1024 会把 answer SDP 分片 → JSON 截断 → DTLS 失败。
   `mqttClient.c` 已设 buffer.size/out_size=8192。
4. **riscv 工具链无 `<poll.h>`**：用 `<sys/select.h>`。
5. **Use-After-Free 大坑（2026-08-24 已修复）**：`event_handler.c` 里曾
   `type = t->valuestring; cJSON_Delete(root);` 后还用 `type` → 双核下另一核 malloc
   复用内存 → `strcmp` 读到垃圾 → join 被误判为业务消息 → 永远无 offer。
   **修复**：在 `cJSON_Delete(root)` 之前完成 type 判断。
6. **C5 协处理器**：`CONFIG_ESP_HOSTED_CP_TARGET_ESP32C5=y`（不是 C6）；
   `CONFIG_ESP32P4_EYE_C6_BOARD` 是 C6 专属死配置，勿开。
7. **排查 join 无 offer**：
   - 日志 `MQTT: type=join` → join 走了业务路由（路由判断失败，见第 5 条）
   - 日志 `Browser join received` → 信令已到，看后续 ICE/DTLS
   - 设备上行业务调试响应在 **`DEBUG/{device_id}`** 主题，不是 `device/{no}/event`
8. **bin 新旧判断**：app_desc 编译时间可能是缓存的（多轮增量编译不变），判断新旧
   要删除对应 `.o` 强制重编译，或搜索 bin 内的字符串特征（如 `webrtc/`、`device/%s/cmd`）。

---

## 10. 调试命令速查

| 命令 | 说明 |
|------|------|
| `RestartDevice` | 重启设备 |
| `DeleteDevice` | 恢复出厂（清 NVS） |
| `time` / `uptime` / `heap` / `sysinfo` / `tasks` | 调试查询（回 DEBUG/{id}） |
| `mode: 0/1/2` | 自动/手动/定时 |
| `clean` | 下发清洁指令（回 confirm） |
| `night: true/false` | 夜视（true=按环境光自动切黑白+红外；`{"enable":true,"force":true}` 强制） |
| `led: true/false` | WS2812 白光补光灯（×5，全白/熄灭；亮=按白天显示，灭=恢复自动） |

---

## 11. 交接清单

- [ ] 能编译：`idf.py build`（环境变量见 §8）
- [ ] 能烧录：esptool 完整四件套（§8）
- [ ] 设备能上线：EMQX 看到 `DDY_{MAC}` 在线，订阅 `device/{no}/cmd`
- [ ] join → 设备回 offer（日志 `Browser join received` + 消息 `{"type":"offer",...}`）
- [ ] WiFi↔WiFi P2P、4G 走 TURN 中继
- [ ] 业务：mode/clean/config 下发 → `confirm` 回执 → 后端/App 收到

---

## 12. COS 临时密钥上传测试页（tempkey 联调）

> `web/cos_upload_test.html` — 验证「设备领临时密钥 → 直传图片到 COS」链路的浏览器测试页，
> 无外部依赖（内置 COS 请求签名，算法与官方 PHP SDK 一致，已实测通过真实桶上传）。

**使用步骤**：

1. 浏览器直接打开 `web/cos_upload_test.html`（file:// 即可，WebCrypto 可用）
2. 将设备收到的 tempkey 下发报文（`device/{no}/cmd` 的 JSON）粘贴到「①」→ 点「解析密钥」
3. 「②」选择图片 → 自动生成对象 Key（`{prefix}{时间戳}_{文件名}`，可修改）→ 点「上传到 COS」
4. 成功后显示 HTTP/ETag；可「新窗口打开」签名预览（GET 预签名，有效期同密钥）；日志区有完整过程

**注意**：

- 浏览器直传要求桶配置 CORS（`AllowedOrigin *`、`AllowedMethod PUT,GET,HEAD`、`AllowedHeader *`、`ExposeHeader ETag`），否则报网络错误
- 上传路径必须在 `camera/{device_no}/` 前缀内（临时密钥授权范围），否则 403 AccessDenied
- 临时密钥仅 10 分钟有效期，过期后重新触发设备请求（或后端 `/api/cos/sts-token`）
- 设备固件已实现相同算法的直传（`components/cos_upload`, 2026-09, 见 §13）；本页可作为前端联调工具

---

## 13. 抓拍（CH32 拍照请求 → 视频帧 → 硬件 JPEG）

> 场景: 猫砂机 CH32 在清洁延时等时机通知 P4 抓拍现场照片（AI 联动）。
> 组件: `components/camera_capture`（抓帧+JPEG；`photo_store.c` 负责保存/上报）

### 触发协议（CH32 → P4, UART1 115200 JSON 行）

```json
{"type":"capture"}                            // 兼容旧帧：scene=cat，连拍 3 张
{"type":"capture","scene":"cat","count":3}    // 猫咪照片（延时判猫 / 砂量标注）
{"type":"capture","scene":"bin","count":1}    // 便仓照片（倾倒位排砂后 1 张）
```

（`code` 字段预留；该消息为**内部消费**，不上云、不镜像 BLE。V30 CH32：
`app_state.c` APP_DELAY 入口发 `{"type":"capture","scene":"cat","count":3}`；`clean_state.c`
`CLEAN_WAIT_DUMP` 排砂约 10s 后发 `{"type":"capture","scene":"bin","count":1}`。
对接文档见 V30 项目 `docs/CH32串口对接P4改造方案.md` §15.2#10。）

字段约定：

| 字段 | 类型 | 缺省 | 说明 |
|---|---|---|---|
| `scene` | string | `"cat"` | **白名单只认 `"bin"`**，其他值（拼错、数字、对象）一律按 `cat` 处理 |
| `count` | number | `3` | 钳位到 1..9；`scene=="bin"` 时强制为 1 |

> **2026-11-26 起 P4 支持 `scene` / `count`**（对齐 camera-app S3 实现）：
> `camera_capture_burst_scene()` 把 scene 随作业入队快照，`photo_store` 在抓拍
> 回调内取出并写入两条上云消息的 `scene` 字段：
> ```json
> {"type":"photo","event":"captured","file":"photo_....jpg","size":62000,"scene":"bin"}
> {"type":"photo","event":"uploaded","key":"camera/.../photo_....jpg","url":"https://...","size":62000,"scene":"bin"}
> ```
> 后端按 `scene=bin` 分流到标注台「便仓照片」队列（恒 `visible=0`，不进 App 相册）；
> `scene=cat` 走判猫 + 砂量标注。观看中/冷却/队列满时整次抓拍仍直接丢弃。

### AI 取消延时转发（cancel_delay, v3.23）

```
后端 AI 连拍判定（3 张均无猫）→ device/{no}/cmd {"type":"cancel_delay"}
  → msg_handler.c analysis_mqtt_data（转发集合: config/mode/clean/cancel_delay）
  → mcu_link_send_json 原样转发 UART1（有 code 时登记回执对账）
  → CH32: 仅 APP_DELAY 态 app_cancel_delay()（取消延时→回空闲）+ 上报 event delay_cancel_ai
```

- 与 config/mode/clean 同转发路径；**无 code 时也转发**（当前后端不带 code，CH32 不回 confirm、仅上报事件）
- 后端判定链路见 pet_-service `docs/COS对象存储.md`「AI 判定联动」；CH32 侧对接见 V30 文档 §15.2#13

### P4 处理链路

```
CH32 → mcu_link 上行业务消费（msg_handler.c: type=capture）→ 默认连拍 **3 张**（scene=cat；带 scene=bin 时 1 张）
App/网页/云端 → analysis_mqtt_data（type=capture + 可选 count, **缺省 1 张**）→ 连拍 count 张（scene=cat）
  → camera_capture_burst_scene()（间隔 1s, 每张取当时最新帧; 观看中整体丢弃; scene 随作业快照）
  → 复用 WebRTC 视频流当前帧（v4l2_m2m 帧钩子, 零拷贝 USERPTR）
  → /dev/video10 硬件 JPEG 编码（OUEV YUV420 → JPEG q80, ~25ms/张）
  → camera_capture/photo_store.c: 生成照片名/ID → 分片回传 device/{no}/photo（网页重组显示）
  → 每张 MQTT 上报 device/{no}/event {"type":"photo","event":"captured","file","size","scene"}
  → cos_upload: 无有效密钥时先请求（device/{no}/event {"type":"tempkey"}）
    → 队列依次 HTTPS PUT 直传 COS（深度 4, 连拍不丢张）
    → 上报 {"type":"photo","event":"uploaded","key","url","size","scene"}
```

### 实现要点

- **观看中丢弃（行为约定）**: 收到 capture 请求时若有人在观看视频（WebRTC peer 已连接）→
  **直接丢弃、不抓拍**（抓拍帧编码 ~50ms 会占用视频链路）。判定：`v4l2_m2m_has_viewer()`
  （连接成功 true / 断开 false / 开机未连接过 false）；两层保障：request 即时拒绝 + 喂帧兜底清队
- **连拍（2026-09-11）**: `camera_capture_burst(count, interval_ms)` —— **MCU（CH32）触发连拍 3 张**；
  **App/网页/云端触发由命令 `count` 字段控制（缺省 1 张, 1-9）**（每张取当时最新帧, 实测时间戳逐张 +1s）；
  **场景（2026-11-26）**: `camera_capture_burst_scene(count, interval_ms, scene)`，scene ∈ cat/bin；
  中途出现观看者/设备异常 → 中止剩余张数；各张均入 COS 上传队列依次上传
- **帧来源**: `v4l2_m2m_set_frame_hook()` 在 raw buffer 归还前回调, 复用视频原始帧做 JPEG 编码;
  零拷贝、不另开采集路径（抓拍仅发生在无观看者时, 不影响直播）
- **JPEG 设备**: `/dev/video10` 需 `CONFIG_ESP_VIDEO_ENABLE_HW_JPEG_ENC_VIDEO_DEVICE=y`
  （sdkconfig.defaults 已开启）；由 `camera_init()` 单独初始化（见下节"VFS 槽位与 JPEG 解耦"）；
  抓拍侧懒 open（首次抓拍时打开, 不拍不占资源）
- **排队/保护**: 请求排队上限 2（连续请求逐帧编码）；初始化失败冷却 5s；
  DQBUF 1s 超时保护；JPEG 编码失败不阻塞视频流
- **不留存本地（2026-02 按需求移除）**: 不再挂载/写入 SPIFFS（`spiffs` 分区保留未用）；
  抓拍完成仅事件上报 + 分片回传（唯一输出通道）; 拍照时无人订阅 MQTT 则照片丢失、无补传
- **上报**: `photo` 事件经 EMQX 规则进后端 device_data_logs（管理端设备日志可见）
- **云端直传**: 拍照后直传 COS 对象存储（`components/cos_upload`, 见下节）; **不留存本地**
- **链路联动**: 有人观看视频 → 抓拍请求被丢弃（上文）→ 自然也不会触发上传

### COS 云端直传（cos_upload 组件, 2026-09）

> 需求: 拍照后若无有效密钥先向服务器请求 → 收到后 HTTPS PUT 直传 COS。

**流程**（`components/cos_upload/`: `cos_upload.c` + `cos_sign.c` + `sha1.c`）:

1. 每张抓拍完成 → `cos_upload_submit()` 拷贝 JPEG 到 PSRAM **入队**（队列深度 4, 上传任务
   PSRAM 栈 16KB, 队列空自动退出）→ 返回（不阻塞抓拍）; 连拍 3 张依次上传不互相丢失
2. 密钥检查: 已有且剩余 >60s 直接用; 否则上行 `device/{no}/event {"type":"tempkey"}`
   并等 `device/{no}/cmd` 下发（最多 10s）
3. 签名: `q-sign-algorithm=sha1`（逐字节对齐官方 PHP SDK; sign_time 取密钥自身
   `startTime;expiredTime` 窗口——请求时刻必在窗内且**不依赖设备时钟**）
4. HTTPS PUT `{endpoint}/{prefix}{name}`（重试 1 次; 30s 超时; 证书用 IDF cert bundle）
5. 上报: `uploaded`（成功）/ `upload_failed`（含 HTTP `status`; -1=连接/签名失败）

**实测（2026-09-11）**: 单张 192977B JPEG → PUT 200, COS 对象大小/ETag/头尾 SOI·EOI 全部校验一致;
连拍 3 张（290KB 级）全部 `uploaded`（HTTP 200）; 观看中连拍被丢弃（见观看端对照测试）。

**踩坑记录（三连）**:

1. **证书: GlobalSign 交叉签名链** — COS 返回 `leaf ← Atlas R3 ← cross-signed R3（由 R1 签发）`,
   而 IDF 证书包只有**自签版 R3**; mbedTLS 走到 cross-signed R3 后按 issuer 名
   (`GlobalSign Root CA`) 找不到信任根 → `No matching trusted root certificate found`。
   **修复**: `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_CROSS_SIGNED_VERIFY=y`（IDF 交叉签名验证开关, 默认关）。
2. **内存: TLS 握手挤爆 SDIO** — mbedTLS 默认从内部 RAM 分配, TLS 握手 + 证书链校验峰值吃光
   内部 DMA 内存 → WiFi(C5) SDIO 收包缓冲分配失败 → `assert failed: sdio_rx_get_buffer` 重启。
   **修复**: `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y`（缓冲走 PSRAM）; 上传排到分片回传**之后**错峰。
3. **HTTP: `buffer_size_tx` 默认仅 512B** — esp_http_client 的**发送**缓冲独立于接收 `buffer_size`;
   x-cos-security-token 头 ~1.2KB 放不进 512 → `http_header_generate_string()` 返回 0 →
   **整批请求头（含 Host/Authorization）被静默丢弃**, 只发出 `PUT /path HTTP/1.1`
   → COS 接入层 nginx 返回 `400 Bad Request`（HTML 页, 非 COS 的 XML 错误, 曾误判为签名问题）。
   **修复**: `cfg.buffer_size_tx = 4096`（头超缓冲会分批发, 但**单个头必须放得下**）。

**定位方法（可复用）**: ① 官方 `cos-python-sdk-v5` + 设备日志中同一密钥上传 → 200 ⇒ 密钥/桶/权限 OK;
② 本地按固件算法手写签名 PUT → 200 ⇒ 算法 OK ⇒ 差异在设备 HTTP 栈;
③ `esp_log_level_set("HTTP_CLIENT", ESP_LOG_VERBOSE)` 打印设备实际请求头。

### 网页抓拍测试（web/capture_test.html）

> 无需 CH32/真实串口, 网页直接验证拍照链路（指令 → 抓拍 → 回传显示）。

1. 浏览器打开 `web/capture_test.html`（mqtt.js 已本地化 `web/mqtt.min.js`, 无需联网; CDN 仅作兜底）
2. 填设备号（如 `DDY_3CDC7593AB5E`）→「连接 MQTT」（`ws://1.15.105.86:8083/mqtt`）
3. 点「📷 拍照」→ 网页发布 `device/{no}/cmd` `{"type":"capture"}`（模拟 MCU 发指令）
4. 设备抓拍后把 JPEG **分片回传** `device/{no}/photo`, 网页自动重组并显示（可下载）

**分片回传协议**（调试通道, `photo_store.c` 的 `PHOTO_STREAM_MQTT` 宏控制, 置 0 可关闭）:

```json
{"type":"photo_chunk","id":"photo_xxx.jpg","seq":0,"total":75,
 "size":300000,"name":"photo_xxx.jpg","data":"<base64 片(原始 4096B/片)>"}
```

- 每片 `data` 为**独立 base64**（各自带 '=' 填充）; 网页重组必须**逐片解码再拼字节**——
  不能拼接字符串后整体 `atob`（中间的 `==` 会报 "not correctly encoded", 2026-02 修复）

- 仅在**无人观看**时抓拍（观看中指令被丢弃）→ 测试前先关闭视频观看页
- MQTT 下行 `capture` 入口（`analysis_mqtt_data`）为调试模拟通道; 正式链路仍是 CH32 UART `{"type":"capture"}`

### 观看端对照测试（web/viewer_test.html, 2026-09-11）

> 验证“观看中丢弃 / 断开后连拍”门控的 **真实 WebRTC 观看端**页面（MQTT 信令 + 网页播放）。

1. 打开页面 → 连接 MQTT → 「开始观看」（join/answer/candidate/bye 走 `device/{no}/cmd`）
   → 等到 `PC: connected`（设备日志 `PeerConnectionState: …`）
2. 点「触发拍照」→ 设备日志应出现 `CAPTURE: 观看视频中, 丢弃连拍请求 ×3`（抓拍被丢弃）
3. 「断开观看」→ 设备日志 `Browser bye received` + `PeerConnectionState: 1` + `encoder idle`
   → 再点「触发拍照」→ `连拍受理: 3 张` → 3 张依次上传 COS（`uploaded` ×3）

**结论（实测）**: 门控依据是 **PeerConnection 连接状态**（有真实观看端 join 并建立媒体通道），
与“视频管线一直在跑/有数据交换”**无关**（设备媒体管线开机即常跑，但无观看端时
`s_viewer=false`，抓拍正常）。断开后立即恢复可抓拍。

### VFS 槽位与 JPEG 解耦（2026-02 相机启动失败修复）

> 现象: 启用 JPEG 设备后出固件偶发 `Failed to register video VFS dev name=video10`
> → `esp_video_init` 整体失败 → 相机全挂（含 WebRTC 直播）；且重试连环挂在
> `name=video20`（ISP）。

- **根因 1（VFS 槽位满，静默失败）**: IDF `CONFIG_VFS_MAX_COUNT` 默认 8。本项目
  启动期已占: `/dev/null`（nullfs 自动）+ `/dev/uart` + `/dev/console` + `/dev/secondary`
  （console）+ esp_video `video0/video11/video20`, 再加 JPEG `video10` 与拍照时
  挂载的 `/spiffs`（2026-02 起本地存储已移除, 不再挂载）即超限。**IDF v6 满槽时 `esp_vfs_register_fs` 直接
  `return ESP_ERR_NO_MEM`、不打任何日志** → 只有 esp_video 自己打印注册失败。
  两次启动结果不同 = 与其它 VFS 注册者（异步初始化）的时序竞态。
  **修复**: `CONFIG_VFS_MAX_COUNT=16`（sdkconfig + sdkconfig.defaults）。
- **根因 2（fail1 回滚不彻底）**: esp_video `esp_video_init_with_flags` 失败时
  `fail1: esp_video_deinit_with_flags(inited)` 的注销顺序为 H264→CSI→…→ISP,
  中途任何一步失败即中断, 残留设备（实测 video20 的 VFS 未注销）→ 重试必挂。
  **修复**: `camera_init()` 重试前先 `esp_video_deinit()` 尽力清理。
- **JPEG 解耦**: 基础链路 `ESP_VIDEO_INIT_FLAGS_ALL & ~ESP_VIDEO_INIT_FLAGS_JPEG_ENC`
  （video0/11/20）与 JPEG 设备 `ESP_VIDEO_INIT_FLAGS_JPEG_ENC`（video10）分两次
  `esp_video_init_with_flags()` 创建; **JPEG 失败仅告警**（拍照不可用、直播不受影响）。
- 排查备忘: `sdkconfig` 里 `CONFIG_ESP_VIDEO_ENABLE_HW_JPEG_VIDEO_DEVICE=y` 是旧符号
  残留（sdkconfig.rename 重命名为 `..._JPEG_ENC_VIDEO_DEVICE`）, 无害。

### JPEG 头部 "非 JPEG 数据" 修复（2026-02 抓拍数据头排查）

> 现象: 抓拍数据头不是 `FF D8`（高熵垃圾）, 但尾部 `FF D9` 标准, photo_store 判
> "非 JPEG 数据"丢弃（size/编码耗时均正常）。

- **数据布局（IDF 驱动行为）**: P4 硬件 JPEG 输出 = **[CPU 写的头部**（SOI/APP0/DQT/
  SOF0/SOS, 由 `jpeg_emit_marker.c` 逐字节写入, 并补齐到 cache 行对齐）**] +
  [DMA 写的熵数据]**（`jpeg_encode.c`: DMA 从 `bit_stream + header_len` 开始写,
  `*out_size = header_len + compressed_size`; 驱动只对熵数据部分做 M2C 同步）。
- **根因**: camera_capture DQ 后原只做 `M2C`(invalidate) 同步 → **把"CPU 写但尚未
  写回 PSRAM 的头部脏行直接作废**（invalidate 丢 dirty 数据）→ CPU 重读拿到 PSRAM
  旧残留（垃圾头）, 而 DMA 写的尾部完好（FF D9）。H.264 路径无此问题（输出全部由
  DMA 写, 无 CPU 写部分, invalidate 即正确）。
- **修复**: DQ 后同步改为 `ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE`
  ——**先 writeback 脏行（头部落 PSRAM）再 invalidate（重取 DMA 新数据）**, 一次调用
  兼顾（IDF 语义: *"setting this flag will start an invalidation after the cache
  writeback operation"*, 见 `esp_cache.h`）。注意 `C2M|M2C` 双方向会被 API 拒绝
  （`ESP_ERR_INVALID_ARG`）。对齐改用 `esp_cache_get_line_size_by_addr()` 实测值。
- `photo_store.c` 保留头部诊断（head/tail hex dump + 16-bit swap/偏移 SOI 兜底,
  正常时不触发, 便于将来回归定位）。

---

## 14. P4 对齐 S3 功能差异（2026-10-16，测试期保持测试服务器）

> 背景: S3（V30_Pro = 生产）先行走完 10-05~10-09 的修复/迁移; 本次把其中与平台无关
> 的功能性改动对齐到 P4（V50_Pro）; **P4 处于测试期, 服务器地址一律保持测试服务器
> `1.15.105.86` 不迁移**（S3/Flutter 生产已迁 118.195.165.43）。

### 14.1 已适配（P4 代码）

| # | 功能 | 改动要点 |
|---|------|----------|
| 1 | **TURN 动态凭据** | `wifi_config` 新增可选 `turn:{user,pass,host,port}` 解析存 NVS（`turn_user/turn_psw/turn_host/turn_port`）; `webrtc_app.c` 增 `load_turn_cfg()`（`webrtc_app_start` 时装载, NVS 优先）; 默认值保持测试服务器 `1.15.105.86:3478` + `admin/123456`; `CMakeLists` 加 `nvskv` |
| 2 | **offer relay 兜底** | offer SDP 缺 `typ relay` 候选（esp_peer gather 时序竞态）→ 吞掉并异步重建再 gather（≤2 次, 耗尽强发保底）; `webrtc_app.h` 暴露 2 个 API; `mqtt_signal.c` 发送前检查; join 时重置计数 |
| 3 | **uart1 分块读修复** | 原 `uart_read_bytes(..., event.size, ...)` 可能超 `data[64]` 栈溢出（CH32 开机连发 ≈180B 多帧）→ 改按 `sizeof(data)` 分块读满 `event.size`（对齐 S3 10-05 修复） |
| 4 | **httpOta 缺陷修复 + 遗留清理** | ① 重试改"就地重启任务"保留 `retry_count`（原经 `start_ota_update_with_url()` 会清零 → 无限重试）; ② 下载进度改文件级变量 + 每轮重置（原函数内 static 跨轮累计 → "下载中 2300%"）; ③ 旧遗留接口（`start_ota_update()`/`check_ota_update()`/`OTA_SERVER_URL`/`OTA_PRODUCT_SUFFIX` 直连旧站 bunopili）全部删除（对齐 S3） |
| 5 | **语音对讲下线（2026-10-16 产品决策）** | 新增宏 `P4_VOICE_TALK_ENABLE=0`（`audio_board.h`）: 不初始化 ES8311/I2S、不建音频采集/播放管道（`media_sys.c` 条件编译）、WebRTC `audio_dir=NONE` 且无音频编码器（`webrtc_app.c`）→ SDP 无音频轨道, 纯视频；App 端同步 `twoWayAudio=false`（移除 对讲/静音 按钮）。置 1 即恢复双向对讲 |
| 6 | **夜视默认开启（2026-10-16 产品定稿）** | `night_mode.c` `s_night_on` 默认改为 `true`：设备**上电即启用自动夜视**（按环境光自动判昼夜），不再需要 App 先开开关；设置页「夜视模式」开关仍可关/开（带 confirm），`force` 强制黑白不变。展示口径：设备上电默认开启 + 设置页默认显示开（后端 `device_settings.night` 表默认 1）+ 摄头页角标默认「夜间」 |
| 7 | **夜视实时状态上报 night_view（2026-10-16）** | 设备在 状态变化 / 开机 / night与led命令受理 / 观看者加入(join) 时发布 `{"type":"event","event":"night_view","value":1|0}`（1=夜间黑白+红外, 0=白天彩色）；后端走通用 device_event 推送（零改动）→ App「日间/夜间」角标实时刷新（camera_tab 监听 device_event，按 device_no 匹配）。与 S3 的 `night_state`（设置态, 同步 device_settings.night）为不同事件，勿混用 |

配套：`webrtc_app.c` relay 判定 IP 保持测试服务器 `1.15.105.86`；wifi_config 解析同时
兼容旧流程（无 `turn` 字段则跳过, NVS 无值即用编译默认）。

### 14.2 刻意不迁移 / 不动

- **MQTT broker / 信令 / TURN 地址**: 保持 `1.15.105.86`（测试服务器）;
  S3 与 Flutter 生产已迁 `mqtt.service.dingdingyu.cn` / `118.195.165.43`（iotturn）。
  ⚠️ P4 配网时若 App/后端下发了新 TURN 凭据, 设备端会按"NVS 优先"采用下发值——
  测试期若需强制走测试服务器, 需配网侧不下发或下发测试服务器凭据。
- **夜视测光方式**: S3=帧亮度采样（其平台无 ISP, 见 S3-WebRTC 文档）, P4=ISP AE 回读
  （`/dev/video0`）, 属平台差异, 不移植。
- **v3.30 超时静默 / 无 code 不回执**: S3 已改（超时不再兜底回 ok）; **P4 已对齐（2026-10-25，见 §18）**——
  `mcu_confirm_poll()` 超时只清槽不上云，App 侧 8s 超时如实提示；无 code 仍按“发送成功即回 ok”。
（注：httpOta 遗留接口已于 2026-10-16 清理，不再列作待定项。）

### 14.3 构建依赖修复（本次一并处理）

- 现象: 首次 reconfigure 报 `Missing required kconfig option after retry.`（死循环）。
- 根因: `main/idf_component.yml` 的 `esp_video: "^2.3"` 会让组件管理器解析最新
  esp_video 2.5.0——其清单含 `$CONFIG{ESP_VIDEO_USE_CUSTOMIZED_ESP_H264_VERSION}`
  条件（需 esp_h264 1.4.x）, 本地 Kconfig 无此变量 → 组件管理器反复 exit(10)。
- 修复: ① `esp_video` 收敛为 `"~2.3.0"`（实测版, 与 esp_h264 1.3.0 链匹配）;
  ② 全量重解依赖时 `esp_hosted/esp-sr/usb/gmf_* 等 14 个组件会被自动升大版本
  （esp_hosted 升级影响 C5 从机配对、esp-sr 2.6 改 Kconfig）→ 已在
  `main/idf_component.yml` 以 exact 版本**冻结回 9 月底实测集**; 测试验收后再评估升级。
- 产物: `ESP_P4_CAT.bin` 0x337ff0（ota_0 余 36%）；2026-10-16 语音对讲下线后 **0x20cc00**（音频栈被链接器回收 ~1.2MB，余 59%）。

### 14.4 排障记录: NVS mqtt_host 被生产配网覆盖致“设备消失” (2026-10-16)

- 现象: 烧录重启后设备在测试环境消失；串口可见 `MQTT uri=mqtt://mqtt.service.dingdingyu.cn`（编译默认 1.15 被 NVS 覆盖）
- 根因: NVS `mqtt_host` 被此前（生产版 App）配网写为生产域名 → 设备连去生产 broker（118）
- 修复: BLE 重新配网（`wifi_config` 会 `nvsDel(mqtt_host/mqtt_port)` → 回落编译默认；同包可带 `turn{}` 写测试 TURN）+ `activate{mqtt:{host:1.15.105.86}}`；工具复用 `camera-app/tools/ble_provision.py` 协议（名称匹配改 `DDY_V50`）
- ⚠️ 提示: 给 P4 配网务必用测试环境 App；生产版 App 会把设备写去 118
- 附录: 现场 WiFi CMCC-4WXF 当日间歇性连不上（设备重试 5 次后静默，硬复位可再试），与固件无关；P4 串口日志可读（二级 console=USB-Serial-JTAG，需边复位边循环重开 `/dev/tty.usbmodem1101`）

---

## 15. 移植历史修复（参照 docs/docs.md §12–§15，2026-10-19）

> 背景：`docs/docs.md` 记录的是老工程（ESP_CAM_AllInOne）2026-10-16 的修复批次。
> 核对发现当前 p4_-cam 仍是**修复前版本**（如 `M2M_MAX_QP=36`、无 ABR、PLI 未过滤），
> 已按文档逐项移植并实机验证。

### 15.1 已移植（代码 + 实机日志证据）

| 项 | 修改 | 位置 |
|---|---|---|
| §12.1① | `M2M_MAX_QP` 36 → **48**（码控调节余量） | `components/esp_webrtc/include/v4l2_m2m.h` |
| §12.1③ | `M2M_I_PERIOD` 30 → **50**（GOP 2s） | 同上 |
| §12.1② | STREAMON 前 `VIDIOC_S_PARM` 声明 25fps（⚠️ 当前 esp_video 2.3.x 不支持，返回 errno=3；升级 ≥2.5.0 后自动生效，缺口由 ABR 补偿） | `v4l2_m2m.c` |
| §12.1⑤ | `fast_start` 不再切 MAX_QP（编码器启动后拒绝改，空操作） | `v4l2_m2m.c` |
| §12.1⑥ | `pc_on_state()` 只把 **0~8** 写 `peer_state`（PLI=17 等不再钉死状态/不发帧闸门永久关闭） | `esp_webrtc.c` |
| §12.1⑦ | **ABR/AIMD**：每 5s 采样 `udp_tx_enobufs()` + `v4l2_m2m_get_drop_active()`，增量≥5→×3/4，6 个干净窗口→×5/4，区间[目标/2, 目标] 硬底 600k，连接后 10s 暖机；日志 `ABR armed/down/probe up` — **⚠️ 2026-11-10 起参数已变：3 个干净窗口 / `ceiling×3/4` 下限 / 暖机 6s，且仅直连路径启用，以 §27 为准** | `esp_webrtc.c`、`udp_hook.c`、`v4l2_m2m.c/h` |
| §12.1⑧ | `udp_hook` 发包平滑统计改 `_Atomic` + 等待上限 20ms 兜底 | `udp_hook.c` |
| §12.1⑨ | m2m 拆除：先 STREAMOFF → 等喂帧任务（≤500ms）→ munmap/close；fd/缓冲判空；清池+队列 | `v4l2_m2m.c` |
| §12.1⑩ | 码率分档 **LAN 4M / P2P 2.5M / RELAY 1.75M**（`is_lan` 真正生效） | `webrtc_app.c` |
| §12.1⑪ | `activate` 兜底判据 `!mqtt_client_is_connected()` → `!app_services_started` | `msg_handler.c` |
| §12.1⑫ | `ota_stop` 指令分支（协作取消 + confirm 回执） | `msg_handler.c` |
| §12.1⑮ | BYE 后**无条件**恢复主循环（原仅在 `!no_auto_reconnect` 分支内 → 本工程必踩死锁） | `esp_webrtc.c` |
| §13.1 | 发送池**先占位再入队**（原顺序造成池永久占用→周期性剧烈掉帧） | `v4l2_m2m.c` |
| §13.2 | 新连接/断开时 `s_abr.armed=false` 重新武装 | `esp_webrtc.c` |
| §13.3 | OTA 重试计数保留（历史已修，本轮确认在位） | `httpOta.c` |
| §13.4 | OTA **协作取消**：`s_ota_cancel` + 下载循环检查 + `esp_ota_abort`，`stop_ota_update` 不再硬删任务 | `httpOta.c` |
| §13.5 | BYE 分支 `running && pc && wait_event` 判空 | `esp_webrtc.c` |
| §14.1① | MQTT **订阅幂等化**（同连接重复订阅跳过；CONNECTED/DISCONNECTED/unsubscribe 维护缓存） | `mqttClient.c` |
| §14.1② | BLE ACK **4 槽**（各槽独立 2s/3 次重发，槽满淘汰最旧） | `msg_handler.c` |
| §14.1③ | 删除只写不读的 `s_room` / `s_ever_connected` | `webrtc_app.c` |
| §15.2 | MQTT 大载荷**分片整条丢弃 + 告警**（不再把截断 JSON 交上层） | `mqttClient.c` |
| §15.1 | UART1 分块读（此前已修，本轮复核在位） | `uart1.c` |
| §15.3 | 夜视任务常驻（当前实现已满足，无需改） | `night_mode.c` |

### 15.2 有意未做

- **§12.1④ IDR 统一入口**：现实现两处丢帧触发均已带 1s 冷却，限频语义等价；合并属重构，收益低。
- **§12.1⑬/⑯ 页面健壮性**：`web/` 为调试页（`index.html` 已本地 `mqtt.min.js` 优先）；正式观看端是 Flutter App，本次未改。
- **§14.1④ 扫描越界**：当前实现为单信道循环（`s_scan_chan ≤ SCAN_END_CHANNEL`），无数组索引，原缺陷不存在。
- **硬件相关（IRCUT IO20/21）**：本板无 IRCUT，保持 IO28=红外 LED / IO29=WS2812 现状。

### 15.3 实机验证（2026-10-19）

- 启动: `M2M: init ok ... i_period=50 qp=26..48` / `night mode init ... default=ON` / 无 panic
- MQTT: `Subscribed to topic: device/XXX/cmd` 仅一次，第二次打印 `Skip duplicate subscribe (same session)` ✅
- 连接: `PeerConnectionState 4→5→6→7` → `conn paired=192.168.10.x LAN bitrate=4194304` ✅（LAN 4M 分档生效）
- ABR: `ABR armed (cap=4194304 floor=2097152)` → 10s 暖机后 `ABR down -> 3145728 bps (enobufs=18 drops=1)` → 随后 `ABR probe up -> 3932160 bps` ✅
- 真实 App（Flutter Web）端到端: 摄像头页 `LIVE` + 日间 + AI「检测到猫咪」，1080p 彩色画面正常 ✅
- ⚠️ 注意: `VIDIOC_S_PARM failed errno=3` 属 esp_video 2.3.x 不支持（每次启动一条 warning），不影响出流

### 15.4 回归测试记录（2026-10-19，测试服务器 115 + P4 在线）

| 用例 | 结论 | 设备/服务端证据 |
|---|---|---|
| 停止→重播（BYE 自愈） | ✅ | `Browser bye received` → `Bye: disconnect peer connection` → `WebRTC disconnected` → 再次 `Browser join received` → `PeerConnectionState: 7` → `start_stream: pc_send create ret=0` |
| MQTT 分片载荷 | ✅ | 发布 10027B → `MQTT 载荷被分片(8158/10027, topic=device/XXX/cmd) -> 整条丢弃`，未再触发异常 |
| RestartDevice 软重启 | ✅ | `rst:0xc (SW_CPU_RESET)`，约 18s 重新上线，重播 LIVE 正常 |
| OTA 错误 URL 重试上限 | ✅ | `准备重试 (1/3)(2/3)(3/3)` → `OTA 更新失败: ESP_FAIL (重试 3 次)` → `P4 自升级未成功，已回 confirm no`，无无限重试 |
| OTA 下载中协作取消 | ✅ | 30MB 慢速下载中下发 `{"type":"ota","action":"stop"}` → `OTA 取消请求已发出 (等待任务协作退出)` → `OTA 已取消，不再重试`，设备不重启、保持在线 |
| 取消后可再次启动 | ✅ | 取消后重新下发 OTA → 新一轮 `开始 OTA 更新任务` 正常（取消标志已清） |
| 连续播放/停止 10 轮 | ✅ | 日志累计 20 次 join / 18 次 bye / 19 次 `PeerConnectionState: 7`，无 `QBUF`/`ENOMEM`/`msync`/崩溃重启 |
| 家庭成员观看 + 控制 | ✅ | 成员（uid11）App 进入 LIVE 1080p；拍照 → `MCU 收到拍照请求` + COS `HTTP 200` + `uploaded` 事件；相册可见（5 张）；模式切换 `type=mode` + `MCU 真回执 ok` |
| 成员权限边界 | ✅ | 成员触发升级 → `设备不存在`（findOwn 拒绝）；删除/升级入口仅 owner；清洁/重命名/设置/相册等家庭内可用 |
| 设备移出家庭（撤销共享） | ✅ | owner `family/remove-device` → 成员 `device/list` 为空且 `device/settings` 返回「设备不存在」 |
| 设备重新分享 | ✅ | owner `family/assign-device` → 成员 `device/list` 恢复 `DDY_V50_Pro`，无需成员重新登录 |

### 15.5 稳定性与遗留问题（2026-10-19 14:20–14:37）

- **运行时长**：设备自 13:59:54 启动，至 14:37 连续运行约 38 分钟，`rst:0x` 计数始终为 1（唯一一次是 RestartDevice 用例），期间完成 10 轮重连与多会话推流，无 panic/QBUF/ENOMEM。
- **干净会话采样（14:32–14:37）**：`PeerConnectionState 5→6→7` → `start_stream ret=0` → `conn paired=1.15.105.86 RELAY(TURN) bitrate=1835008`；5 分钟内无 `Browser bye`、无状态回落、无重启，页面保持 LIVE。
- **说明**：本机 Flutter Web 与设备同处 192.168.10.0/24，但 WebRTC 仍选中 TURN 中继（浏览器 mDNS/候选策略），本次回归实际覆盖的是 RELAY 1.75M 档；LAN 4M 档此前已单独验证（§15.3）。
- **发现 1（多端单 peer）**：另一个浏览器标签页在 14:22 释放时下发 `Browser bye`，设备随即断开唯一 peer；说明当前固件为单观看者模型，后加入/退出会影响已在看的端。
- **发现 2（前端状态不同步）**：上述远端 BYE 后，观看页仍显示「停止/LIVE」且整页点击无响应（需刷新）。App 侧建议监听 `WebRTC disconnected`/`device_event` 后复位播放状态。
- **前后端构建校验**：`flutter analyze` 仅 info 级提示；`flutter test` 43 项全过；`flutter build apk --debug` 成功；`flutter build macos` 失败于本机 CocoaPods/Ruby 环境（与本次改动无关）。

## 16. 2026-10-20 修复批次（1080p / 5G / 双核 / 信令 / ABR）

完整文档：`docs/P4摄像头问题修复_2026-10-20.md`；后续修复文档统一按
`docs/修复文档模板.md` 的格式编写。

### 16.1 已落地

- **1080p 默认配置对齐**：`sdkconfig.defaults` 由 RAW8 1280x720@30 改为
  RAW10 1920x1080@25 2-lane（与 `v4l2_m2m.h` / 现有 `sdkconfig` 一致）；
  `v4l2_m2m.c` 在 `S_FMT` 后 `G_FMT` 回读，分辨率不一致时打印明确错误。
- **WiFi 5G 优先**：`wifi.c` 在 `STA_START` -> `esp_wifi_connect()` 前设置
  国家码 CN + `WIFI_BAND_MODE_5G_ONLY`；连续 3 次失败回退 `AUTO`；配网扫描前
  切回 `AUTO` 并提前置 `s_scan_running`；GOT_IP 打印 `ch=`/`RSSI`/5G 标识。
- **发送链路**：`udp_hook.c` RTP 同帧间隔 2ms、ENOBUFS 1ms×3、全局拥塞暂停 5ms、
  EBADF 静默；ABR 降档阈值改为 ENOBUFS≥30/5s 或编码丢帧≥5/5s；
  `max_resend_count=1`。
  > ⚠️ 2026-11-10 起阈值/窗口/下限均以 §27 为准（ENOBUFS≥5、丢帧≥8、×3/4、3 窗口），
  > 且 ABR 只在 `CONFIG_ESP_WEBRTC_VIDEO_ENC_DIRECT=y` 时编译。
- **编码前跳帧**：`v4l2_m2m.c` 发送队列满时不再“编码后丢帧”，直接归还 raw 帧
  （preskip），避免破坏参考链；新增 30s M2M/VID 统计（preskip/qfull/poolfull/enobufs）。
- **双核绑核**：`pc_task`/`pc_send`/`sig_proc`/重连/bye -> CPU0；
  `m2m_feed`/`night_mon`/`Adec`/`ARender` -> CPU1；新增 `main/cpu_stats.c`
  每 30s 打印任务 CPU 占比。
- **信令队列**：`mqtt_signal.c` 新增 32 槽队列（满丢最旧）+ `sig_proc` 任务，
  MQTT 回调不再直接处理 SDP/候选。
- **网页 LAN 不降级**：`web/index.html` 增加 `isLan` 判定；局域网直连解码率低
  只提示，不再自动切 TURN。

### 16.2 编译

```text
ESP_P4_CAT.bin binary size 0x20fe10 bytes.
Smallest app partition is 0x500000 bytes. 0x2f01f0 bytes (59%) free.
Project build complete.
```

### 16.3 待实机验证

- `WIFI: 已连接 AP: ch=... (5G)`；
- `M2M: cam G_FMT: 1920x1080 ... (expect 1920x1080)`；
- `M2M: [stats 30s] ... LOST=0 (+0) ... preskip=...`；
- `CPU_STATS: ... pc_task=...%(c0) m2m_feed=...%(c1)`；
- `VID 30s: ... enobufs=0 ... abr=4096k/4096k`；
- 页面 `isLan=true` 且 LAN 低解码率不再切 TURN。

### 16.4 风险

- `m2m_feed` 绑 CPU1 与旧版注释中的 17fps 观测冲突，需 4Mbps 实测；异常时回退
  `tskNO_AFFINITY`。
- 2ms RTP 平滑在复杂场景（40+ 包/帧）可能超出 40ms 帧间隔；异常时调小
  `RTP_PACE_US`。

---

## 17. 2026-10-25 WiFi 频段改由 C5 自动选择（撤销强制 5G）

> 详细修复文档：`docs/P4_WiFi频段自动选择_修复_2026-10-25.md`

### 17.1 问题

- **App 配网显示「WiFi连接超时」**：AP `CMCC-4WXF` 只有 2.4G，而 `WIFI_EVENT_STA_START`
  无条件设 `WIFI_BAND_MODE_5G_ONLY`；每次尝试 14.4s，3 次共 **43s**，超出 App 端
  `_request('wifi_status', timeout: 30s)`。
- **回退双频后「已关联无 IP」永久离线**：`esp_wifi_set_band_mode(AUTO)` 会重启 STA；
  esp_hosted `rpc_wrap.c` 在 `WIFI_EVENT_STA_STOP` 置 `netif_started=false`，而
  `WIFI_EVENT_STA_START` 又因 `is_wifi_netif_started()` 为 true 不再上报 →
  后续 `StaConnected` 被 `if (!netif_connected && netif_started)` 丢弃 →
  上层收不到 `STA_CONNECTED`/`GOT_IP` → DHCP 不启动。
- 附带：`deinit_wifi()` 未注销事件 handler（重复配网后 handler 累积）；
  `wifi_status_query_task` 只查 `esp_wifi_sta_get_ap_info()`，无法发现「关联但无 IP」。

### 17.2 修复

- `components/wifi/wifi.c`
  - 删除 `wifi_apply_band_5g()` / `wifi_maybe_fallback_band_auto()` / `s_force_5g` / `s_fail_5g`；
  - **运行期不再调用 `esp_wifi_set_band_mode()`**，频段交给 C5（默认 AUTO 双频）；
  - 国家码 `CN` 移到 `esp_wifi_start()` 之前设置一次；
  - `wifi_scan_aps()` 删除扫描前的 band 切换；
  - handler 实例句柄化，`deinit_wifi()` 中注销；
  - `WIFI_EVENT_STA_DISCONNECTED` 打印 `reason`；
  - 新增 `bool wifi_has_ip(void)`。
- `components/wifi/include/wifi.h`：导出 `wifi_has_ip()`。
- `main/globals.c`：`wifi_status_query_task()` 改为 `associated && has_ip` 双判据，
  连续 3 次（45s）异常则 disconnect → 200ms → connect。

### 17.3 实测结果（ESP32-P4 rev3.2 + C5 双频，AP=CMCC-4WXF 2.4G）

```text
I (9737) WIFI: Wi-Fi初始化完成，开始连接AP...
W (10877) WIFI: 断开原因: reason=2
I (10907) WIFI: 重连尝试 1/5
I (30317) RPC_WRAP: ESP Event: Station mode: Connected
I (31417) WIFI: 获得IP地址:192.168.10.220
I (31417) WIFI: 已连接 AP: ch=6 RSSI=-59 (2.4G)
I (31647) MQTT_CLIENT: MQTT_EVENT_CONNECTED
I (31647) MQTT_CLIENT: Subscribed to topic: device/DDY_3CDC75939DBE/cmd
```

- 从 `esp_wifi_remote_connect` 到 `GOT_IP` 约 **21.7s**，App 端 30s 超时内完成；
- 构建：`ESP_P4_CAT.bin` 0x20fd00（59% free）。

### 17.4 注意事项与风险

- **禁止运行期 `esp_wifi_set_band_mode()`**：该 API 要求 WiFi 已 start，且切换会重启
  STA，在 esp_hosted 下必然触发事件状态机失步。
- 若后续 2.4G + BLE 共存丢帧严重，只能走「连接前扫描 + `bssid_set` 优选 5G」，
  不能再用 band mode 强制。
- 本次实测摄像头 `sc2336: Get sensor ID failed`（SCCB 无响应）与 WiFi 无关，
  需检查模组排线/供电。
- 建议 App 端 `wifi_status` 超时由 30s 放宽到 45~60s，覆盖弱网重试。

## 18. 2026-10-25 P4 confirm 超时改为静默（移除兜底回 ok）

> 详细修复文档：`docs/P4回执超时静默_修复_2026-10-25.md`

### 18.1 问题

- `config / mode / clean / cancel_delay`（带 `code`）转发给 CH32 后，若 CH32 在 3.5s 内
  没有回执（链路断 / 睡眠静默 / 串口异常），`mcu_confirm_poll()` 会由 **P4 自己** 发布
  `{"type":"confirm","code":...,"status":"ok"}` → App 显示“操作成功”，但机器没动作（假成功）。
- 该行为与 2026-10-03 定稿（“只有 CH32 的 ok 才算成功”）相反；S3 侧早已改为静默。

### 18.2 修复

- `components/mcu_link/mcu_link.c`：`mcu_confirm_poll()` 超时**只清槽 + warning**，
  删除 `mcu_confirm_publish(code,"ok")`；§4 段注释/槽满复用注释/后台任务注释同步。
- `components/mcu_link/include/mcu_link.h`：`MCU_CONFIRM_WINDOW_MS` 注释更新。
- `main/msg_handler.c`、`main/main.c`：相关注释同步。
- 无 `code` 的旧指令保持“发送成功即回 ok”；`night`/`capture`/`ota` 等 P4 本地指令不受影响。

### 18.3 验证锚点（✅ 2026-10-25 14:09 实测）

```text
[14:09:20] cmd cancel_delay(code=VERIFY140915) → 8s 内无 confirm（旧固件 3.5s 会回 ok）
[14:09:44] cmd config{light:1}(code=VERIFY140942) → 8s 内无 confirm
```

链路正常时仍为 `MCULINK: MCU 真回执: {...}` → 原样上云。

### 18.4 现场诊断（同一批次，2026-10-25）

- 设备 `DDY_3CDC75939DBE` 连的是**生产 broker** `mqtt.service.dingdingyu.cn`（118）。
- **上行通**：串口 `MCULINK: 启动期缓存[1/16]: {"type":"info","fw":"2.0.0"}`；
  MQTT `info` / `night_view` / `sysinfo` 正常。
- **下行不通**：`cancel_delay` / `config{sleep_enable:0}` / `config{light:1}` 全部无 MCU 回执；
  `sleep_enable=0` 是 CH32 任何状态都必回 ok 的钥匙，可排除“睡眠/忙” → 定位
  **P4 IO22(TX) → CH32 PA10(RX)** 接线或共地（CH32 PA9=TX / PA10=RX，115200 8N1）。
- 抓串口注意：打开 `/dev/cu.usbmodem1101` 会让 P4 复位（`rst:0x17 CHIP_USB_UART_RESET`），
  每次抓日志后需等 ~30s 让 WiFi/MQTT 重连。

## 19. 2026-10-26 拍照后相册无照片（MQTT 队列拥塞致 tempkey 超时）

> 详细修复文档：`docs/P4相册无照片_修复_2026-10-26.md`

### 19.1 问题

- App 点「拍照」提示已发送，但相册看不到照片。
- 抓拍本身成功：`snapshot jpeg: 206632 bytes, 24 ms`、`PHOTO: captured`。
- **调试分片回传**（`PHOTO_STREAM_MQTT`，51 片 QoS1 ≈280KB）打满 MQTT 异步发布队列
  （`Async publish queue full`）→ `{"type":"tempkey"}` 上行被丢/延后；
  后端实际 **41s** 后才回 tempkey，设备只等 **10s** → `等待临时密钥超时` →
  `upload_failed`（该事件也被队列丢弃）→ 无 `uploaded` → 后端不写 `device_photo` → 相册空。
- 第二次拍照能出现 1 张，仅因第一次的 tempkey 已被缓存（600s）。

### 19.2 修复

- `components/camera_capture/src/photo_store.c`：`PHOTO_STREAM_MQTT 1 → 0`（关闭调试分片回传）。
- `components/cos_upload/src/cos_upload.c`：tempkey 等待 **10s → 60s**。

### 19.3 验证（✅ 2026-10-26 12:00 实测）

```text
[12:00:55] MQTT: type=capture
[12:00:55] CAPTURE: snapshot jpeg: 178014 bytes, 25 ms
[12:00:55] COS: 请求 COS 临时密钥 ...
[12:00:55] COS: 临时密钥已保存 (剩余=600s)     ← 同秒返回
[12:01:00] COS: 上传尝试 1/2: HTTP 200 (178014 B)
[12:01:00] COS: 上报: {"type":"photo","event":"uploaded",...}
App 相册：共 2 张
```

### 19.4 注意事项

- 网页调试页 `web/capture_test.html` 将收不到 `photo_chunk`；调试时临时把 `PHOTO_STREAM_MQTT` 置 1。
- 修复前丢失的照片无法补回。
- 固件版本仍为 1.0.2（未升版本号）。
- 若必须同时开调试流 + COS，建议给 tempkey 上行做独立队列/高优先级，或分片降 QoS/限速。

---

## 20. 2026-10-26 灯光引脚定稿（IO28 = 红外 LED / IO29 = WS2812 ×5）

### 20.1 结论

| 硬件 | 引脚 | 驱动方式 | 说明 |
|---|---|---|---|
| 红外 LED（夜视补光） | **IO28** | 普通 GPIO，**高电平点亮**（`IR_LED_ON_LEVEL=1`） | 只做开关不调光；夜视时按环境光自动开关 |
| 摄像头白光补光灯 | **IO29** | WS2812 ×5 单总线（RMT） | 全白（`WS2812_WHITE_LEVEL=255`）/熄灭；`led` 命令手动开关 |
| IO27 | — | 空闲 | 未使用 |

> **取代 2026-10-16 的勘误记录**（当时记录为 IO28=WS2812、IO29=红外）。以本条为准，不要再改回。

### 20.2 代码改动（仅改单点宏 + 注释）

- `components/ws2812/ws2812.c`：`WS2812_GPIO` → `GPIO_NUM_29`
- `components/webrtc_app/src/night_mode.c`：`IR_LED_PIN` → `GPIO_NUM_28`；开机日志改为 `fill light WS2812 x5 IO29`
- 头文件与 `mqtt_signal.c` 注释同步（`night_mode.h` / `ws2812.h` / `mqtt_signal.c`）

### 20.3 验证锚点

```text
NIGHT: night mode init: IR LED IO28 (active high), fill light WS2812 x5 IO29, dwell=10s, default=ON (auto day/night)
```

- `{"type":"led","enable":true}` → 5 颗白光亮；`false` → 全灭；
- `{"type":"night","enable":true,"force":true}` → 红外常亮（手机摄像头可见）；`enable:false` → 熄灭。

状态：**已编译 + 已烧录**（`ESP_P4_CAT.bin` 0x20f9f0 / 2161136 B，Hash verified，复位后 MQTT `connected=True`），点灯待现场确认。

详细记录：`docs/P4灯光引脚定稿_2026-10-26.md`。

---

## 21. 2026-10-26 直播结束后拍照不出图（preskip 跳过帧钩子）

### 21.1 现象

App / 网页：播放实时视频 → 点「停止」→ 点「拍照」→ MQTT 收到 `capture` 且设备回 `confirm ok`，但**没有任何 `photo` 事件**，相册不增张；**重启设备后第一次拍照正常**，再直播又失效。

### 21.2 根因

`v4l2_m2m.c` `m2m_feed_one()`：

- 断开（`ESP_PEER_STATE_DISCONNECTED`）→ `v4l2_m2m_set_active(false)` → 发送任务不再消费；
- 发送队列 `M2M_FRAME_Q=2` 很快被填满并**长期为满**；自愈 `if (s_active && …>5s)` 被 `s_active` 门控，空闲时不执行；
- 每帧命中 **preskip 分支**（`q_full`）→ 该分支只 `QBUF` 归还帧就返回，**不调用 `s_frame_hook`**；
- 抓拍唯一取帧入口就是该钩子 → `camera_capture_on_frame()` 永不执行 → 连拍计数一直挂着；
- `msg_handler.c` 只判断 `camera_capture_burst()` 是否**受理**（true）→ 仍回 `confirm ok` → 假成功。

### 21.3 修复

preskip 分支内补调帧钩子（抓拍与编码解耦）：

```c
if (q_full) {
    s_preskip_cnt++;
    if (s_frame_hook) {   /* 2026-10-26: 空闲队列恒满时抓拍仍要能取帧 */
        s_frame_hook(s_m2m.cap_buf[cap_idx], (size_t)s_m2m.cap_len[cap_idx]);
    }
    ioctl(s_m2m.cap_fd, VIDIOC_QBUF, &cap);
    s_feeder_busy = false;
    return;
}
```

### 21.4 验证锚点

「播放 → 停止 → 拍照」后串口应出现 `CAPTURE: snapshot jpeg` → `PHOTO: 已上报 captured` → `COS: HTTP 200` → `uploaded`；App 相册 +1；多次重复均正常。

状态：**已编译（0x20fa10）→ 已烧录 → 已实机验证**（2026-10-26 15:01~15:09：直播后抓拍 198304B/25ms、空闲抓拍 177044B → COS HTTP 200 → `uploaded`；相册不显示是后端 `source=mcu → visible=0` 的设计，非 bug）。详细记录：`docs/P4直播后拍照失效_修复_2026-10-26.md`。

---

## 22. 2026-10-26 中继连接码率判定失效（relay 判定 IP 仍是测试服）

### 22.1 现象

走 TURN 中继时客户端灰屏：`framesDecoded: 0`、`cum_loss: 781`、`MediaBitrateReceivedInKbps 28`；
设备侧 `enobufs=99 snd=25634us/f abr=2048k/4096k`，并伴随 `mqtt_client: No PING_RESP, disconnected` 反复掉线。

### 22.2 根因

`webrtc_app.c` 的 relay 判定写死为**测试服** `1.15.105.86`：

```c
bool is_turn = paired.ipv4[0] == 1 && paired.ipv4[1] == 15 &&
               paired.ipv4[2] == 105 && paired.ipv4[3] == 86;
```

2026-10-19 TURN 已切回生产 `118.195.165.43` → `is_turn` 恒 false → 中继连接落到 WAN 分支按 **2.5M** 推流
→ 中继出口拥塞 → 丢包/心跳超时/灰屏。

### 22.3 修复

新增 `s_turn_ip[4]`，在 `load_turn_cfg()` 里从 `s_turn_url` 解析主机，事件回调改用该变量比对
（TURN 迁移或 NVS 下发自定义地址都不会再脱节）。

### 22.4 验证锚点

```text
WEBRTC_APP: ICE: turn:118.195.165.43:3478 user=DDY_3CDC75939DBE (NVS)
WEBRTC_APP: conn paired=192.168.10.236 LAN bitrate=4194304
webrtc: ABR armed (cap=4194304 floor=2097152)
```

实测：手机与设备同网段 → P2P 直连，4M 推流，画面正常 `LIVE`。

状态：**已编译（0x20faa0）→ 已烧录 → 已验证**。详细记录：`docs/P4中继码率判定修复_2026-10-26.md`。

### 22.5 追加：1080p 码率上限压到 2M（2026-10-26）

按用户要求，码率分档改为 **LAN 2M / WAN 2M / relay 1.75M**（原 4M / 2.5M / 1.75M），分辨率仍 **1920×1080**。
实测（固件 `0x20fa90`）：`M2M: init ok ... 1920x1080@25, bitrate=2097152`、`ABR armed (cap=2097152 floor=1048576)`、`abr=2048k/2048k`。

---

## 23. 2026-10-26 核心温度采集（P4 可行 / C5 不可行）

### 23.1 结论

| 目标 | 可行性 | 依据 |
|------|--------|------|
| **C5 片内温度** | ❌ 当前固件读不到 | ESP-Hosted 协议里**没有任何温度 RPC**（只有 WiFi/BT/OTA/heartbeat/内存监控/GPIO 等）；自定义 RPC 需要 C5 从机固件注册 handler |
| **P4 片内温度** | ✅ 已实现并打印 | `SOC_TEMP_SENSOR_SUPPORTED=1`，走内置 `esp_driver_tsens`（`driver/temperature_sensor.h`） |

C5 侧细节（本轮核对）：
- 从机固件已编入自定义 RPC 通道（`build_slave/config/sdkconfig.h`:
  `CONFIG_ESP_HOSTED_ENABLE_PEER_DATA_TRANSFER=1`，`MAX_CUSTOM_MSG_HANDLERS=3`），
  但**没有注册任何 handler**——`slave/main/example_peer_data_transfer.c` 整文件被
  `#ifdef CONFIG_EXAMPLE_PEER_DATA_TRANSFER` 包住，而该宏在 C5 构建里未定义。
- 因此 P4 侧调用 `esp_hosted_send_custom_data()` 只会拿到 `ESP_ERR_NOT_FOUND`
  （`slave_control.c: handle_custom_rpc_request()` 无匹配 msg_id → 打印 "No custom handler registered"）。
- 若确实要 C5 温度：改 C5 从机固件（约 20 行）——在 `slave/main/` 新增一个 handler，
  `esp_hosted_register_custom_callback(MSG_ID_TEMP, ...)` 里读 C5 自己的
  `driver/temperature_sensor` 并 `esp_hosted_send_custom_data(MSG_ID_TEMP_RSP, ...)` 回传；
  P4 侧 `esp_hosted_register_custom_callback()` 接收。**必须重新编译并烧录 C5**（P4 固件单独升级没用）。
  ⚠️ 该改动落在 `managed_components/espressif__esp_hosted/`（registry 组件），
  `idf.py reconfigure`/依赖升级会被覆盖，需要另存补丁或改用本地克隆组件。

### 23.2 P4 侧实现

新增 `main/temp_monitor.c`：

- `temp_monitor_start()` 由 `main.c` 在 `cpu_stats_start()` 之后调用；
- `temperature_sensor_install(TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80))` + `enable`：
  `[-10, 80]` 只决定**精度档**（±1℃），可测范围由硬件自动换档覆盖 -40~125℃，
  故过温时不会读失败；
- 独立任务 `temp_monitor`（3072B 栈，优先级 2）：启动 10s 后开始，每 5s 一行日志（2026-12-04 从 30s 调到 5s，一行约 26B，UART 占用 <0.1%）。

### 23.3 验证锚点

```text
TEMP: P4 core=52.3C
```

正常工况（1080p H.264 + WiFi 长跑 + 室温 25℃）预期 45~65℃；持续 >85℃ 需关注散热
（P4 结温上限决定降频行为）。

### 23.4 DEBUG 查询 + 网页显示（2026-10-26 追加）

串口之外，温度也可按需查询（给网页/App 用）：

```text
下发: device/{id}/cmd   {"type":"temp"}
回包: DEBUG/{id}        {"type":"temp","core":"p4","ok":true,"celsius":39.3,"min":38.1,"max":41.2}
```

- 固件：[debug_api.c](main/debug_api.c) 新增 `send_temp_to_debug()`（[msg_handler.c](main/msg_handler.c)
  路由 `type=temp`）；[temp_monitor.c](main/temp_monitor.c) 暴露 `temp_monitor_read(&c, &min, &max)`，
  与 30s 打印任务共用互斥锁（驱动内部带量程切换状态，并发读会算错温）。
- 网页：[web/index.html](web/index.html) 卡片底部新增「芯片温度 (P4 core)」行 + 刷新按钮；
  MQTT 连上后订阅 `DEBUG/{id}`、立即查一次并每 10s 刷新；>70℃ 黄色、>85℃ 红色；
  2s 无回包显示「无响应」。

---

## 24. 2026-10-26 帧率只有 16.7fps（喂帧节拍）修复

### 24.1 现象

有观看者时日志稳定为：

```text
webrtc: VID 30s: get=500 ok=500 (16.7fps) block=0 fail=0 enobufs=0 snd=0us/f
M2M: [stats 30s] enc=2529 queued=2529 LOST=0 (+0) (qfull=0 poolfull=0 preskip=0)
```

`preskip=0`、`qfull/poolfull=0`、`enobufs=0` → **不是网络背压**；30s 内编码帧从 2028 增到 2529
（+501 → 16.7fps）→ 瓶颈在**取帧/编码这一环**，而不在发送。

### 24.2 根因

`m2m_feed` 循环结构（修复前）：

```c
while (started) {
    m2m_feed_one();                       /* cap DQBUF(非阻塞) → QBUF 编码 → DQBUF 编码(阻塞≈36ms) */
    vTaskDelay(pdMS_TO_TICKS(s_active ? 10 : 100));   /* ← 每一帧后无条件再睡 10ms */
}
```

- `/dev/video0` 以 `O_NONBLOCK` 打开，DQBUF 只是"查一下有没有帧"，本身不占用帧间隔；
- 编码器输入槽只有 1 个（`req.count = 1`），必须等 DQBUF 才能喂下一帧 → 单帧固定 ≈36ms；
- 再叠加 10ms 固定 sleep → 周期 46~60ms **恒大于 25fps 的 40ms 帧间隔** →
  每次循环都错过刚到的帧（raw 只有 2 块缓冲，错过即被覆盖，且传感器侧丢帧无计数器）
  → 稳定 16.7fps。

### 24.3 修复

`components/esp_webrtc/src/v4l2_m2m.c`：

1. `m2m_feed_one()` 改为返回 `bool`（true = 本次处理了一帧，false = 暂无帧/出错）；
2. 喂帧任务：**取到帧就立刻进入下一轮**（`taskYIELD()`），只有 DQBUF 返回 `EAGAIN`
   时才 `vTaskDelay(10ms)` 轮询；空闲（无观看者）仍 100ms 省电；
3. 顺带修掉两处错误返回路径没有清 `s_feeder_busy` 的问题（`stop()` 会永久等该标志）；
4. `[stats 30s]` 增加 `fps=`（30s 增量）、`enc_wait=`（编码等待均值）、`eagain=`
   （摄像头暂无帧次数），便于下次直接判读瓶颈。

### 24.4 实测（2026-10-26，同一块板）

```text
修复前: VID 30s get=500 ok=500 (16.7fps) | M2M enc +501 / 30s
修复后: VID 30s get=748 ok=748 (24.9fps) | M2M fps=25.0 enc=751 (+751) enc_wait=35.8ms eagain=0
        (qfull=0 poolfull=0 preskip=0) forceIDR=0
```

`enc_wait=35.8ms` 说明编码器单帧耗时已接近 40ms 预算，**25fps 已是当前编码参数的物理上限**；
再想提高需要降分辨率/码率或改流水化（多输入槽并行编码，风险高，未做）。

### 24.5 全链路文档

摄像头处理流程（设备/缓冲/任务/统计判读/可调参数）已整理到
`docs/P4摄像头处理流程_2026-10-26.md`。

---

## 25. 2026-10-26 帧率上限定性（多视角交叉评审 + 分段实测）

### 25.1 结论先行

| 分辨率 | 传感器模式 | 编码单帧 | 帧周期 | 实测 fps | 判定 |
|--------|-----------|---------|--------|---------|------|
| 1920×1080 | **25fps（当前）** | 35.8ms(P) / 34.6ms(I) | 40.0ms | **25.0** | ✅ 最佳工作点，余量 4.2ms |
| 1920×1080 | 30fps | 36.3ms | 33.3ms | **15.0** ❌ | 编码超预算 3ms → 管线追不上 → 掉一半 |
| 1280×720 | 30fps | 14.6ms | 33.3ms | **30.0** | ✅ 精确达标 |

**1080p 做不到 30fps**（编码 36ms > 33.3ms），25fps 就是该分辨率的物理上限；
**要 30fps 必须降到 720p**。编码耗时随像素近似线性（720p→1080p：像素 2.25×，耗时 2.48×），
属**像素吞吐瓶颈**，与码率/帧类型/内容无关。

### 25.2 完整耗时账（1080p25，实测可对齐）

```text
iter = 40.1ms  =  capdq(4.2ms)  +  enc(35.8ms)  +  ~0.1ms
                 ↑ 等下一帧      ↑ 硬件编码      ↑ msync+memcpy+ioctl+锁
40.1ms ≈ 25fps 的 40ms 帧周期 → 传感器是节拍源，编码吃掉 89% 预算
```

1080p30 时帧周期缩到 33.3ms，编码 36.3ms 已超预算：
`capdq` 从 4.2ms 涨到 **30.3ms**（ISP 无空缓冲可填）→ `iter=66.7ms` → **15fps**（正好掉一半）。

### 25.3 分段测量是怎么做的（诊断锚点，已固化在代码里）

`M2M: [stats 30s]` 现在输出：

```text
fps=25.0 enc=752 (+752) queued=752 LOST=0 (+0) enc_wait P=35.8ms(736) I=34.6ms(16)
eagain=0 iter=40.1ms capdq=4.2ms msync=0.0ms (qfull=0 poolfull=0 preskip=0) forceIDR=0
```

| 字段 | 含义 | 判读 |
|------|------|------|
| `enc_wait P/I` | QBUF→DQBUF 阻塞（按 NAL 类型分离） | **编码器能力上限 = 1000/P 帧耗时** |
| `capdq` | raw DQBUF 阻塞（等摄像头出帧） | 变大 = 编码追不上，ISP 无空缓冲 |
| `iter` | 单次取帧+编码总耗时 | `iter ≈ capdq + enc` ⇒ 完全串行 |
| `msync` | 3.1MB raw cache 同步 | 实测 ≈0ms，**不是瓶颈**（可排除） |

判读顺序：**`enc_wait` → 决定分辨率上限；`capdq` → 决定是否被编码拖住**。

### 25.4 交叉评审推翻的三个错误假设

| 曾经的假设 | 实测/代码结论 |
|-----------|--------------|
| "IDR 比 P 帧慢，GOP 拖累均值" | **否**：I=34.6ms ≈ P=35.8ms。编码耗时与帧类型无关 |
| "每帧 3.1MB cache msync 是隐藏开销" | **否**：实测 `msync=0.0ms`。另注：编码器内部还会做一次全帧 writeback（`esp_h264_enc_single_hw.c:215`），同样不在关键路径 |
| "改 vidio S_PARM 声明帧率能对齐码控" | **否**：`esp_video` 2.3.x 的 H264 设备**没有实现 set_parm** → 必然 `errno=3`（ESRCH）。日志 `VIDIOC_S_PARM failed errno=3` 是常态，不是异常 |

### 25.5 顺带查出的真实 bug（已修）

| # | 位置 | 问题 | 影响 | 修复 |
|---|------|------|------|------|
| 1 | `esp_webrtc.c:301` | `media_lib_thread_sleep(5)` → 内部 `vTaskDelay(5/10)` = **`vTaskDelay(0)`**，根本不睡 | send_pool 满时退化成忙等重试风暴 | 改 10ms（1 tick） |
| 2 | `esp_webrtc.c:410` | `snd=0us/f` 是"该窗口一次 send 都没发生"的兜底值，被误读成"发送极快" | 误判发送性能 | 无发送时打印 `snd=n/a` |
| 3 | `esp_webrtc.c:1280` | `esp_webrtc_query()` 清 `vid_send_num/size` 却不清 `vid_send_time_us/times` | 单帧发送耗时分子分母不同源 | 一并清零 |
| 4 | `v4l2_m2m.c` | 两处错误返回路径漏清 `s_feeder_busy` | `v4l2_m2m_stop()` 可能永久等待标志 | 补上 |

### 25.6 已确认**不可优化**的部分（不要浪费时间去动）

- **编码参数**：`esp_video_h264_device.c` 只实现 4 个控件（I_PERIOD / BITRATE / MIN_QP / MAX_QP），
  **没有**熵编码模式(CABAC/CAVLC)、deblock、profile 等可降耗时的档位 → 无法通过参数提速。
- **帧队列/发送池加大**：`M2M_FRAME_Q` / `M2M_SEND_BUF` 调大只改善抖动吸收，
  历史上实测调到 5/4 反而掉到 17fps（见 §16）。
- **`O_NONBLOCK` 去掉**：`esp_video` 的 `open` 忽略 flags、`dqbuf_timeout_ticks=portMAX_DELAY`，
  **DQBUF 本来就是永久阻塞**，`eagain` 分支是死代码，改它没有意义。
- **发送侧**：CPU 占用 2%、`snd` 8.7ms/40ms，不是瓶颈。

### 25.7 一个待决的画质偏差（未改，供决策）

`esp_video_h264_device.c:204` 是 `.fps = h264_video->gop` —— **编码器用的帧率等于 GOP**。
本项目 `M2M_I_PERIOD=50` → 编码器认为 **50fps** → 码控每帧预算 `bitrate/fps = 2M/50 = 40kbit`
→ 实测 30s 窗口平均 **5193 B/帧 ≈ 1.04 Mbps**，只有目标 2Mbps 的一半。

即：**把 GOP 设成 25（=实际 25fps）可让码率预算翻倍、画质提升**，代价是 IDR 从每 2s 一次变每 1s 一次
（峰值带宽略升，ABR 有 1M floor 兜底）。风险中等，需实测 `enobufs/block` 是否恶化，故本轮**未改**。

### 25.8 若要 30fps 的取舍

```text
1280×720 @30fps  →  fps=30.0，enc=14.6ms，余量 18.7ms（画质下降，带宽更低）
1920×1080 @25fps →  fps=25.0，enc=35.8ms，余量 4.2ms （当前方案）
```
实测 720p30 的各项计数全 0（`qfull/poolfull/preskip/block/enobufs`），是非常稳的工作点。

---

## 26. 2026-10-26 首帧延迟优化（P2P ≤2s / 中继 ≤5s，分辨率与码率不降）

> 完整修复文档：`docs/P4首帧延迟优化_修复_2026-10-26.md`

### 26.1 结论

| 指标 | 修复前 | 修复后（实机） |
|---|---|---|
| P2P 点击→首帧 | 2~4s（受 answer 阻塞影响） | **1.11~2.01s**（典型 1.1~1.6s，局域网） |
| TURN 中继 点击→首帧 | 最长 13s | **3.99~4.96s**（典型 4.0~5.0s；少数 DTLS 重传 5.2~5.9s） |
| 分辨率 / 实际码率 | 1920×1080 / ~2M | **不变（1920×1080 @24~25fps，实测 ~2.0Mbps）** |

### 26.2 三个根因

1. **`agent_recv_timeout=8000`**（`webrtc_app.c`）：`esp_peer_send_msg(answer)` 被
   agent 收尾期同步阻塞 ≈ 本值。按 `docs/docs.md` §12.2 的历史实测改为 **100ms**
   （answer 阻塞 7848ms → 70ms），中继 13s → 4~5s。
2. **GOP=50 且运行时控件不生效**：`esp_video_h264_device.c:204` `.fps = gop`；
   运行时 `set_ext_ctrl` 只存值（`:362-365`），`fast_start/force_keyframe/ABR` 都是
   空操作。连接时刻与 GOP 边界无关 -> 最多等 2s 才出 IDR。
   改 `M2M_I_PERIOD=10`（GOP 400ms）：首帧最多等 400ms，同时码控预算足够用满 2M
   （旧 GOP=50 实际只有 ~1.04Mbps）。分辨率/码率不降。
3. **join 重建固定 200ms**：首次连接没有旧 agent 要释放。改为
   `首次/距上次连接>3s -> 20ms；3s 内 -> 200ms`。
4. **P2P 也被迫等 TURN relay 候选**：`mqtt_signal.c` 对所有 offer 要求 `typ relay`，
   缺了就吞掉重建（每次 ~0.7s，连吞 2 次）。join 增加 `relay` 提示：
   P2P 发 `relay:false` 直接发 offer；中继 `relay:true` 保留兜底；旧客户端默认 true。
5. **网页旧 pc 事件覆盖新会话**：`setupPeer()` 用 `myPc` 捕获并在回调里校验
   `pc !== myPc` 直接返回，避免“状态 connected 但 videoWidth=0/画面不显示”。

### 26.3 诊断口径修复

- 每个 IDR 前带 SPS(7)/PPS(8)，旧代码只看首个 NAL 是否为 5 -> IDR 永远识别不到；
  改为扫描前 64B 内的首个 start code（NAL 5/7）。
- `ok` 改为只统计 `esp_peer_send_video()` 真正成功；新增 `get` 统计取帧数。
  无观看者时日志应为 `get=748 ok=0 ... snd=n/a`（旧版会误报 `ok=748`）。
- 新增首帧时序锚点：
  ```text
  webrtc: first frame sent after connect: 85ms size=13254 idr=0 send=11943us
  webrtc: first IDR sent after connect: 357ms size=36634
  ```

### 26.4 未采用/遗留

- 连接时 `v4l2_m2m_stop/init/start` 重启编码会话强制 IDR：实测
  `No memory for reference frame` / `enc CAPTURE STREAMON failed errno=12`
  （喂帧任务阻塞在 raw DQBUF，旧编码器内部 RAM 未完全释放）-> **已回退**。
  后续要做需先给 raw DQBUF 加 `VIDIOC_S_DQBUF_TIMEOUT`。
- 中继首帧对 DTLS 首次握手失败重试敏感（实测一次 `DTLS: Server handshake return
  -0x7880` 后重试，首帧 6.33s）；属 esp_peer/TURN 库行为。
- 运行时码率切换仍不生效（relay 1.75M 未真正应用），会话沿用启动值 2M，未降低码率。
- 网页测试页：mqtt.js 本地优先、TURN 改生产 118.195.165.43（凭据=设备 fullNo）、
  **MQTT `username/password` 也使用设备 fullNo**（`IOT_USER/IOT_PASS`）、
  增加 `window.__ff` 首帧计时；`setupPeer()` 用 `myPc` 捕获并校验旧 pc 事件
  （防“状态 connected 但 videoWidth=0”）；MQTT 重连时清理 closed/failed pc，
  否则新 offer 会被旧 `remoteDescription` 忽略。
- **环境注意**：23:45 后本机 WiFi 切换到 172.20.10.x（手机热点），设备侧
  `CMCC-4WXF` 报 `reason=201`（NO_AP_FOUND）无法上线；该现象属网络环境，不是固件。
  另：旧中继 peer 消失后 agent 可能延迟拆除（keepalive fail），期间 MQTT join 被
  推迟，表现为页面停在“请求设备 offer”；复位设备即恢复。后续可考虑提升 MQTT
  任务优先级（当前 prio 3 < pc_send 10）避免发送拥塞饿死信令。

### 26.5 2026-10-27 稳定性收尾（最终配置）

| 项 | 最终值 | 说明 |
|---|---|---|
| `M2M_BITRATE` | **800×1024** | RC 预算（非链路码率）：800k/GOP10 = 10KB/帧；25fps 实际 ≈2.0Mbps（实测 10117B/f） |
| `M2M_I_PERIOD` | 10 | GOP 400ms；同时决定驱动 `.fps`（码控预算分母） |
| raw DQBUF | `VIDIOC_S_DQBUF_TIMEOUT=200ms` | feeder 可被 stop 唤醒；EAGAIN 按良性超时处理 |
| `v4l2_m2m_stop` | 先等 feeder 退出（≤1s）再 STREAMOFF | 避免与已释放缓冲并发 |
| STUN | `stun:111.206.174.3:3478` | 专用 STUN（39ms）；不再把 TURN 当 STUN，gather 1.0s→0.33s |
| `agent_recv_timeout` | 100ms | 库默认；answer 同步等待短 |
| `alive_binding_retries` | 10 | 僵尸 peer ≈60s 拆除（原 20≈120s） |
| ABR / 预置码率 | 已删除（**2026-11-10 起仅直连编码路径重新启用，见 §27**） | 当时运行时 `set_ctrl` 空操作，避免假日志；直连 esp_h264 后 `set_bitrate` 真生效 |
| 网页 relay | TURN **TCP** + `rejoin()` 复用 MQTT | DTLS 成功时 0.37~0.88s；模式切换省 ~0.5~0.7s |
| `ice_use_lite_mode` | **true** | 实测 false(full ICE) 中继 13~15s；true 4~5s。不要按 RFC controlling 规则改 false |

实测（LAN 192.168.10.x，2026-10-27）：P2P **1.11~2.01s**，中继 **3.99~4.96s**（典型），
1920×1080 @24~25fps，实际 ~2.0Mbps，解码率 98~100%，截图正常。
最终 3 轮复测（修复 rejoin 回调丢失 + 150ms + TURN/TCP）：P2P 1.31/1.61/1.62s，
中继 4.36/4.73/4.93s，全部 ≤5s。
残余：DTLS 首次握手约 50% 概率在 1.2s 处重启一次，早期版本导致少数中继 5.2~5.9s
（esp_peer 预编译库行为；TCP TURN + rejoin 修复后最终 3 轮未复现，但仍保留概率）。

> 全部摄像头修复（直播主链 + 抓拍支路 + 网页显示）汇总：
> `docs/P4摄像头修复汇总_修复_2026-10-27.md`

---

## 27. 2026-11-10 视频编码直连 esp_h264（参考 p4cam，绕过 /dev/video11）

**动机**：对照 `p4cam`（ESP_CAM_AllInOne）的实测结果（同芯片 rev3.2 + SC2336 1080p：
P2P **22~27fps**、丢包 0、解码率 99.8~100%），本项目 M2M 路径长期受
`esp_video 2.3.0` 的 `.fps = gop` 缺陷、运行时控件空转、M2M 整帧丢弃的限制。

**改动**（开关 `CONFIG_ESP_WEBRTC_VIDEO_ENC_DIRECT`，默认 n，**本项目 sdkconfig 已置 y**）：

```text
/dev/video0 (CSI+ISP, YUV420 == OUEV) -> esp_h264_enc_process() -> 发送池 -> WebRTC
```

| 项 | 取值 | 说明 |
|---|---|---|
| 新文件 | `components/esp_webrtc/src/h264_direct.c` | 与 `v4l2_m2m.c` **同一套 `v4l2_m2m_*` API**，CMake 按开关二选一 |
| 编码参数 | 1080p25 / **2Mbps** / GOP 120 / QP **32**..48 | 直连时 BITRATE 即真实目标；旧的 800K+GOP10 是 M2M 缺陷的补丁，不适用。QP 下限 32 的理由见 §29 |
| 采集缓冲 | `CAP_BUF_NUM 3`（旧 2） | 2 块时帧率锁 20fps；3 块 = 喂1+编码1+DMA写1（下限） |
| 帧队列 / 发送池 | `FRAME_Q 8` / `9 × 256KB` | 吸收一次完整 IDR 发送峰值；池 = 队列 + 1 |
| PTS | 取 V4L2 `cap.timestamp`（驱动在帧完成中断里打点），rtc_session 侧用 `pts×300` 还原 90kHz | ⚠️ 上板踩过的坑见 §26/§29；不要用 `esp_timer_get_time()` 墙钟（会把编码/调度抖动传成帧间隔抖动） |
| 线程 | `h264_feed` 绑 core1 / prio 21；`pc_send`、`rtc_session` 也绑 core1 | CPU1 是视频专用核，信令/MQTT/BLE/lwIP 留 core0（§29） |
| 强制关键帧 | **GOP 置 1 → 编码一帧 → 恢复 GOP** | esp_h264 **1.3.0 无 `esp_h264_enc_force_idr()`**（1.4+ 才有；升级会破坏 esp_video 2.3.0 依赖解析）；一次请求 = 2 个 IDR，2.5s 限频覆盖 |
| ABR | `esp_h264_enc_set_bitrate()` 真正重配码控 | M2M 路径下该调用是空操作，直连后 LAN/WAN/RELAY 分档与 AIMD **才真正生效**（`webrtc_app.c` 连接分支已改为真正下发 `link_target`） |
| ABR/AIMD 参数（移植自 p4cam） | 压力=ENOBUFS≥5 或 drop_active≥8（5s 窗口）；×3/4 快降、×5/4 慢升（需 3 个干净窗口 15s）；下限 `ceiling×3/4`（≥1M 时）且 ≥600k；暖机 6s | 只用 esp_peer 能取到的计数（REMB/NACK 属 rtc_peer，取不到）；**仅直连路径编译**，回滚 M2M 不会出现假日志 |
| 首帧兜底 | 帧已流动但 10s 无确认 IDR → 强退 `fast_start`（计时从本会话首帧起算） | 防“永久每帧 IDR”（码率全花在 I 帧、画面糊、对丢包零容忍）；直连下 `fast_start(false)` 是 no-op，兜底只产生告警 |
| 页面信令自愈（p4cam §4.23 对齐） | join 每 **1.5s** 重发；**6s** 无 offer → `hardResetSignaling()` 重建 MQTT；连接守卫要求 `pc.connected`；失败路径走 `startJoinRetry()` | 旧实现 8s×5=40s 干等；切中继从“连接失败”变为成功，切回 P2P 首帧 **1.15s** |
| MQTT 半开检测（p4cam §4.23 对齐） | `MQTT_KEEPALIVE 120→20`；`mqtt_publisher_task` 1s 超时跑 `mqtt_health_tick()`，连续 10s 未连→主动 `esp_mqtt_client_reconnect()`（15s 限频） | 久置后点播放“要等好几分钟”的根因；最坏发现从 180s 降到 ~30s |
| 中继首帧为何仍 4.3s | 参考工程的 981~1122ms 是 **`CONFIG_RTC_PEER_USE=y`（自研 rtc_peer）** 下测得；esp_peer 1.5.3 的中继 ICE 提名固定 ~2.4s + DTLS ~0.9s | 属库行为；要 1s 需搬 rtc_peer 全栈（独立改造） |
| 新观看者 IDR | `v4l2_m2m_set_active(true)` 内请求 IDR（豁免限频 + 1.5s 补发） | esp_peer 1.5.3 无 PLI 回调；pc_send 常驻时 `fast_start(true)` 不会重跑（`send_going` 已真）→ 不主动请求则首帧最坏等一个 GOP（2s） |

**必须保留的本项目语义**（与 p4cam 不同，漏掉即回归）：
① `v4l2_m2m_set_frame_hook()` 在**正常编码 + preskip 跳帧**两条路径都调用（§21 拍照不出图）；
② `has_viewer()`/`set_active()` 观看中让路与空闲降频；③ `s_drop_active`（ABR 压力信号）；
④ preskip（编码前跳帧，不破坏参考链）；⑤ 先占位再入队（§13.1 池泄漏）。

**回滚**：`sdkconfig` **与** `sdkconfig.defaults` 两处的 `CONFIG_ESP_WEBRTC_VIDEO_ENC_DIRECT=y`
都改成 `# ... is not set` 后重新编译，即回到 M2M（`/dev/video11` 保持使能，代码零改动）。
⚠️ 只改 `sdkconfig` 时，删掉 sdkconfig 全新构建会因默认值再次回到直连路径。

**验证状态**：**已实机验证（2026-11-10，P4 rev3.2 / SC2336 / relay）**：浏览器 `fps 25.0`、
`1920x1080`、`丢包 0`、`解码率 99.7%`、`rtt 65ms`，首帧 4.51s；设备 `get=749 ok=749 (25.0fps)`、
`enc_ms≈35`、`ABR armed: ceiling=1792kbps floor=1344kbps`；空闲抓拍 564KB → COS 200；
观看中抓拍正确丢弃；`big=0`（发送块 128→256KB）。两路径编译通过（含 `fullclean`），
产物 `ESP_P4_CAT.bin` 0x211C70（ota_0 余 59%）；
**帧率/画质/PSRAM 需上板确认**（净增约 +5MB PSRAM）。
详见 `docs/P4视频编码直连esp_h264_修复_2026-11-10.md`。



## 28. 2026-11-10 移植自研 rtc_peer（中继首帧 4.3s → 1.3s，已实机验证）

**动机**：§27 已证明编码/发送段只剩 ~0.1s，中继慢在 `esp_peer 1.5.3` 的 ICE 提名（~2.4s）+ DTLS（0.9s）。
参考工程 `p4cam` 的 1s 级首帧是在它自研 `CONFIG_RTC_PEER_USE=y` 栈上测的，所以把整套搬过来。

**结果（P4 rev3.2 / SC2336 / 1080p25 / 2Mbps）**

| 路径 | 移植前 esp_peer | 移植后 rtc_peer |
|---|---|---|
| 中继 TURN 首帧 | 4.33 / 4.51 s | **1.27 / 1.33 s** |
| 局域网 P2P 首帧 | 1.03 / 1.15 / 1.32 s | **0.85 s** |
| 设备 CX timeline | ICE 2.3~3.1s + DTLS 0.93s | `pre=26 offer=30 answer=200 connected=907 ms` |
| 浏览器（中继） | fps 25.0 / 解码率 99.7% / rtt 65ms | fps 25.0 / 解码率 100% / rtt 92~110ms |

**结构**：新增 `components/rtc_peer/`（STUN/TURN/ICE/checklist/DTLS/SRTP/RTP/RTCP/SDP/session/link，
未启用时只编 `rtc_peer_idle.c`）；开关 `CONFIG_RTC_PEER_ENABLE` + `CONFIG_RTC_PEER_USE`。
接线三处（全在 `#if CONFIG_RTC_PEER_USE` 内）：`mqtt_signal.c`（join/answer/candidate/bye → `rtc_link_on_*` +
`rtc_link_set_publish`）、`webrtc_app.c`（`rtc_link_set_stun/set_turn/init` + `webrtc_app_on_rtc_link_up()` 按路径下发码率）、
`esp_webrtc.c`（`rtc_link_connected()` 边沿 → `set_active(true)`+`fast_start(true)` 触发 IDR；发送走 `rtc_link_send_video`）。
`esp_webrtc`/`webrtc_app` 的 REQUIRES 加 `rtc_peer`。

**移植后踩到的两个 rtc_peer bug（已修，重要）**

1. `rtc_session_turn_prealloc()` 在发 offer 前必失败：`sin_family/sin_port/username/password`
   只在 `rtc_session_start()`（收到 answer 后）赋值 → `sendto()` 目标端口 0 → lwIP 返回
   `errno=5 (EIO/ERR_IF)`，5×10ms 重试全灭；凭据缺失又让带鉴权 Allocate 少了 USERNAME（124B vs 140B）→ 401 死循环。
   修复：`turn_resolve_cached()` 补齐这些字段；`turn_send_ctl()` 重试改 50×10ms 并打印真实 errno。
2. 公网 TURN（RTT ~200ms）下「发 offer 前同步 Allocate」不划算且与跨会话 nonce 缓存冲突（437 Allocation Mismatch）。
   最终方案：**join 不再阻塞 prealloc**，offer 立刻发，relay 候选由会话任务 Allocate 成功后 trickle 补发。
   `pre=877~1610ms → 26~29ms`、`connected=2352~2861ms → 599~907ms`。

**后续两项加固（同日，针对「偶发 5s+」）**

1. `turn_force_unauth`：每个新会话的第一个 TURN Allocate 强制无鉴权（1 RTT 拿 401 → 1 RTT 完成分配），
   避免复用跨会话 nonce 被公网 TURN 判 `437 Allocation Mismatch` 后 437/401 来回重试（实测可拖到 5.8s）。
2. 页面 `hardResetSignaling()` 由「只重建一次」改为计数上限 3 次：原实现设备重启后页面会永久卡在
   「MQTT 已连接，请求设备 offer...」（布尔守卫把后续重建全部 return 掉且 joinTimer 未清）。
   复测：中继 **1263/1331/1347/1350ms**、P2P **778/797/811/880ms**，无尾延迟。

**App 场景又暴露两处（同日修复）**

3. **ICE checklist 抢跑**：App 把候选内嵌进 answer → 设备收到 answer 时已有 remote pairs →
   `rtc_session_start()` 抢先启动 checklist（只有 host pair），之后 TURN 分配完成补进来的 relay pair
   状态是 `FROZEN` 且再没人转成 `WAITING` → **中继模式永久连不上**（浏览器停 checking）。
   修复：① `rtc_session_start()` 在 TURN 已使能但未分配时不启动，交给 `session_task` 的 `wait_turn` 守卫；
   ② checklist 增加 `started` 标记，启动后新增的 pair 直接进 `WAITING`。
4. **中继路径误判 WAN**：`to_is_remote_relay()` 只认一条 remote relay 候选，浏览器同时给 UDP/TCP 两个
   TURN 分配时选中的可能是另一条 → `path=WAN` 按 2M 发。修复：目标 IP 是 TURN 服务器且非控制端口即判 relay。

**注意**：rtc_peer 的 RTP 时间戳**现在用上层传下来的采集 PTS**（`rtc_session_send_video` 的
`pts_ms`，按 `×300` 还原 90kHz；只在 `pts_ms==0` 时退回墙钟）。早期版本用墙钟自算会让帧间隔
跟着 pacing/排队抖动，已修正。

**回退**：`CONFIG_RTC_PEER_USE=n` → 完整回到硬件验证过的 esp_peer 路径（中继 4.3s）；
`CONFIG_RTC_PEER_ENABLE=n` → 源码也不编译。详见 `docs/P4视频编码直连esp_h264_修复_2026-11-10.md §11`。

## 29. 2026-11-28 卡顿根因：esp_h264 码控 QP 下限 + pacing/重传跨任务污染

### 29.1 结论先行

长期「发 25.0fps / 丢包 0 / 解码率 99% 但时不时卡一下」的真因**不在网络、也不在 CPU**，
而是 **编码器偶发超发数倍的巨型帧**，加上 **发送侧两处跨任务共享状态**：

| 指标（30s 窗口） | 修复前 | 修复后 |
|---|---|---|
| >40KB 的帧数 | 24~38 帧 | 0~5（只剩 IDR） |
| 单帧最大体积 | 68~138KB | 40~43KB |
| 单帧发送耗时最大值 `sndmax` | 59~128ms | 21~32ms |
| 发送间隔最大值 `gapmax` | 84~134ms | 56~66ms |
| NACK / 重传（每 30s） | 15~429 / 13~441 | 0~16 / 0~32 |
| 平均帧体积（2M 目标下） | 10.5KB | 9.2~10.5KB（画质不变） |

### 29.2 归因方法（诊断锚点，已固化）

发送侧 `gapmax` 只说明「帧出来晚了」，必须两侧分开看：

- `h264_direct.c` 的 `[stats 30s]`：`pgap`（相邻两次成功入队的最大间隔）、`dqgap`
  （相邻两次 DQBUF 的最大间隔）、`encmax`、`msyncmax`、`big40`/`maxKB`、`idrReal`（扫位流 NAL type 5）
- `esp_webrtc.c` 的 `VID 30s`：`gapmax` + **`sndmax`（单帧发送耗时/该帧大小）**

实测修复前：`pgap/dqgap ≈ 48ms`、`encmax ≈ 36.7ms`、`msyncmax ≈ 40us` —— **编码侧完全健康**，
而 `sndmax = 59~128ms`。结论：空洞出在「单帧太大、发得慢」，不是编码或采集。

### 29.3 根因一：`qp_min=26` 让码控周期性超发

`esp_h264/hw/src/h264_rc.c:76-90` 的码控是**纯反馈**结构：

```c
prc->qpm = prc->qp_average_frame + prc->eqp;   /* qp_average_frame = 上一帧宏块 QP 均值 */
*qp = CLIP3(qp_min, qp_max, qpm);
prc->eqp = CLIP3((int)prc->err_sum, -5, 5);    /* 超预算时还会被强制成 +1 */
```

也就是它只有 ±5 QP 的纠正权限，一旦掉到 `qp_min` 就会一次性超发数倍，之后要几十帧才收回来。
`qp_min=26` 时每帧预算 2M/25 = 10.5KB，但实测每 30s 有 24~38 帧 40~138KB（8~13 倍）。

顺带纠正一个旧结论：这些巨型帧**不是 IDR**（`idrReal=6~9` ≈ 自然 GOP 6.25 个），
而是 P 帧 —— `out.frame_type` 只反映编码器自己的 GOP 记账，必须扫位流里的 NAL type 5 才算准。

**修复**：`HD_MIN_QP 26 → 32`（`M2M_MIN_QP` 保持 26，不影响 M2M 路径）。实测对比：

| qp_min | 平均帧 | 最大帧 | sndmax | gapmax | NACK/30s |
|---|---|---|---|---|---|
| 26 | 10.5KB（2.1M） | 138KB | 128ms | 134ms | 15~429 |
| **32** | **10.0KB（2.1M）** | **43KB** | **31ms** | **62ms** | **7~15** |
| 36 | 4.1KB（0.8M）✗ 画面变糊 | 0 | 20ms | 56ms | 1~3 |

32 是唯一同时保住满码率（画质不变）又削掉超发尖峰的取值；36 虽然更平滑，但码控被夹住后
只能输出 0.8M。

### 29.4 根因二：重传 pacing 与媒体 pacing 共用一份截止时刻

`rtc_session.c` 的 `s_pace_us/s_pace_due_us` 是文件级静态变量，媒体帧在 `media_send_task`
里发（`rtc_link_send_video`），NACK 重传在 `session_task` 里发（`handle_rtcp`）。
`session_task` 每重传一个包就把 `s_pace_due_us` 往前推一个间隔，媒体任务正在发的这一帧
就被迫等这些「借来的」时隙 —— 实测 **24KB 的普通帧本该 16ms 发完，实际 49ms**。

修复：拆成 `s_pace_*`（媒体）与 `s_retx_pace_*`（重传）两套，各自推进。

### 29.5 根因三：`retx_send` 持锁调 `sendto`

`send_raw_to` 有 `MSG_DONTWAIT` + 最多 4ms 忙等重试。`retx_send` 原来在持有 `s_retx_mtx`
时直接 `sendto`，而媒体任务的 `retx_store` 也要这把锁 → 一次 NACK（最多 16 包）能把媒体帧
堵住最长 64ms。修复：命中后先把包拷到本地，**放锁再发**。

### 29.5b 重传限速 150 → 400 包/s，并给 miss 加归因

`RX 30s` 里 `miss` 是「NACK 补不回来」的总数，但它混了两种完全不同的成因，修法相反：

| 计数 | 含义 | 该动什么 |
|---|---|---|
| `lim+` | 被重传令牌桶挡掉 | 提高 `RETX_MAX_PER_SEC_P2P` |
| `nf+` / `back` | 缓存里确实找不到 / 落后最后入队多少个包 | `back` 接近 640 才是缓存太浅 |

实测把 P2P 限速 150 → 400 后，稳态 `lim+0 nf+0`、`miss` 完全不涨。而连接初期那一次
`back=1016`（≈5 秒）是**跨会话残留**：重连时 `retx_reset()` 清了缓存，浏览器还在重发上个
会话的 NACK，全部 miss —— 属重连瞬态，不用管。

### 29.5c 大帧 pacing 整形：实测更差，已回退

曾尝试「len>24KB 的帧按 3Mbps 整形」（45KB IDR → 34 包 × 3.5ms ≈ 120ms），想减少 C5
那 16 个 static TX buffer 的溢出。A/B 结果：

| 方案 | sndmax | gapmax | cum | miss |
|---|---|---|---|---|
| IDR 整形到 ~120ms | 125ms | **158ms** | 22 | 91 |
| **IDR 也快发（900us/包）** | **26ms** | **66ms** | **3** | **0** |

原因：即使铺到 120ms 仍快于链路真实能承载的 ~180ms，该丢的还是丢；而每 4.8s 一次
120ms 的强制停发把后续帧全推后，反而制造"每 5 秒卡一下"。**结论：尽快全部塞出去 +
靠 NACK 重传（有独立 pacing）在 1~2 个 RTT 内补齐，是最优解。**

### 29.6 CPU1 专用视频核

两核本来就 IDLE1≈80~98% / IDLE0≈92~96%，所以这不是「加算力」而是**隔离干扰**：
`h264_feed`(prio21) + `pc_send`(prio10) + `rtc_session` 全部 `xTaskCreatePinnedToCore(..., 1)`，
`pc_task`/MQTT/BLE/lwIP/UART 留 core0。实测 `pc_send=2~6%(c1)`、`h264_feed=0%(c1)`、
`rtc_session=0%(c1)`，25.0fps / `qfull=0` 不变。

### 29.7 看懂页面上的「丢包 / nack」

- `丢包` = `inbound-rtp.packetsLost`，是 Chrome **结算后**的净丢包，NACK 补回来会**回退**。
- `nack` = `nackCount`，是**只增不减**的累计补包请求数 —— 它涨只说明"曾经丢过并被补回"，
  单独看它大不代表现在有问题（曾经 3 分钟 0 丢包但 nack 一直在涨就是这种健康态）。
- 已给页面加 `(+N/s)` 秒增量：`丢包 (+0/s) | nack (+0/s)` 才是"现在到底在不在丢"。
- 设备侧对应的真值是 `RX 30s` 的 `fl=`（接收端 RR 报的本窗口丢包率，`0.00%` = 这 30s 真没丢）。
  判读顺序：`fl` → `lim/nf/back`（补包能力）→ `jit`（抖动）→ `pli`（是否在靠 IDR 救场）。

### 29.8 2026-12-01 修复：BLE 配过网之后再也不广播

**现象**：用手机 BLE 配过一次网，之后设备再也搜不到（必须重启）。

**根因（两个，都在广播门控里）**：

1. `bles.c` 的 `s_adv_running` 是个**影子状态**，只在 `ble_adv_maybe_start()` 里置 true、
   只在 `ble_adv_suppress()` 里置 false。可驱动在**主机连上时自己会停广播**，却没有任何
   地方把影子状态打回去 —— 于是第一次「连上 → 断开」之后 `s_adv_running` 恒为 true，
   断开回调里的 `ble_adv_maybe_start()` 一律 early-return。
   修复：把状态交回真实事件 —— 处理 `ESP_GAP_BLE_ADV_START_COMPLETE_EVT`（按 status 同步）
   与 `ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT`（置 false 并在非门控时立刻重启）；`ESP_GATTS_CONNECT_EVT`
   里也置 false。另加 5s 看门狗任务，只要「非门控 + 未在广播」就重试一次。

2. `s_adv_suppressed` 只由 `media_send_task` 观察链路状态边缘来清除。但断开时信令路径会先走
   `stop_stream()`，任务退出后那条 link-down 边缘**永远没人处理** → 门控永久为 true。
   修复：`stop_stream()` 收尾时也调 `ble_adv_suppress(false)`。

**实测（TURN 中继，一次完整连接/断开）**：
```
[RTC] link up: active + fast_start (IDR)
BLE_COMPONENT: 视频播放中 -> 停止 BLE 广播 (ok), 已连接的 BLE 保持不断
BLE_COMPONENT: Advertising stopped -> maybe restart (suppressed=1)   ← 门控中，正确地不重启
[RTC] link down: encoder idle
BLE_COMPONENT: 播放结束 -> 恢复 BLE 广播
BLE_COMPONENT: Advertising started
```

### 29.9 2026-12-01 澄清：`H264_ENC.HW: The out buffer is too small` 是误报

开机 40~60s 会偶发几条：
```
E H264_ENC.HW: The out buffer is too small.
W H264D: enc process err=-3 (in=3110400 out_cap=262144)
```
**不要按"缓冲区不够"去调 `SEND_BUF_SIZE`/`ENC_OUT_SIZE`。** 看 `esp_h264_enc_single_hw.c:147`：
```
if (esp_h264_mutex_lock(hw_hd->frame_done, H264_TIME_OUT) != pdTRUE) {   /* 1000ms 超时 */
    ...
    if ((bs_intraw && 0x3) == 1) {   /* 运算符优先级写错: 实际是 (bs_intraw && 3) == 1 */
        ESP_H264_LOGE(TAG, "The out buffer is too small. \n");
        return ESP_H264_ERR_MEM;     /* -3 */
    }
```
真实原因是**硬件编码器 1 秒内没编完**（`frame_done` 信号量超时），只是被那句错写的判断
报成了"缓冲区不足"。实测只在开机 40~60s 出现 3 次，之后 25fps / `enc_ms=36` / `encmax=36.3ms`
完全正常（疑为开机阶段 BLE/WiFi 的 NVS 写入冻结 cache、PSRAM 读取被拖住）。

顺带把它引发的**自锁**也修了：原实现每次编码失败都 `request_idr("enc error")`，而 IDR 正是
体积最大的帧、最容易再超时 → 「超时 → 强制 IDR → 更大的帧 → 再超时」。现在连续失败超过 3 次
就不再强制 IDR，只丢帧等自然恢复。

### 29.10 剩余的暗光放大问题

暗光/夜视场景下 `big40`（>40KB 的帧数）可达 20~37/30s、`maxKB` 到 91KB —— 即使 `qp_min=32`
也会撞到。这是**场景噪声**导致的（灰阶 + 红外下高频噪声极难压），不是码控 bug；
`enc_ms` 仍是 36ms、`pgap/dqgap` 仍 ≈49ms，编码侧无异常。真要压只能把 `qp_min` 再抬高
（§29.3 的取值表：36 会把整场码率压到 0.8M、画面变糊），不划算。

### 29.11 剩余抖动（已确认不可再优化）

稳态 `gapmax=56~66ms`，其中 `pgap=dqgap≈49ms` 是 **CSI 帧到达抖动**（标称 40ms，最大 49ms，
传感器/驱动侧），剩余部分是一次 40KB IDR 的 31ms 发送时间。要再降只能砍 IDR 体积
（会动到画质）或改传感器时序（不在本项目可控范围）。`cum` 稳态增长 ≈0.4%/30s，
`fl` 长期 `0.00%`，`miss` 稳态 0。

### 29.12 2026-12-01 `transport_base: tcp_read error errno=113` + 设备永久离线

**现象**：MQTT 报
```
E transport_base: tcp_read error, errno=Software caused connection abort
E mqtt_client: esp_mqtt_handle_transport_read_error: transport_read() error: errno=113
E MQTT_CLIENT: MQTT_EVENT_ERROR
```
之后页面一直「设备无响应」，只能重启。

**根因**：`main/msg_handler.c` 收到 BLE `who` 就调 `wifi_stop_auto_reconnect()`，而那个函数
在 `associated || s_sta_connecting` 时**直接 `esp_wifi_disconnect()`**。
`who` 只是 App 连上 BLE 查设备信息，一查就把 WiFi 断开：

1. 已建立的 TCP 全部被 abort → 就是上面那条 `errno=113 (ECONNABORTED)`；
2. `s_stop_reconnect` 只由 `init_wifi()`（重新配网）复位 → **设备彻底离线，不会自己回来**。

**修复**（`components/wifi/wifi.c`）：

- `wifi_stop_auto_reconnect()` 只在「**正在连、还没连上**」时打断（`s_sta_connecting && !associated`）；
  已连上就保持不动（日志：`配网模式：保持当前 WiFi 连接(不影响 MQTT)，扫描时再断开`）。
  真正需要断开的时机在 `wifi_scan_aps()`，它自己会调 `wifi_abort_sta_connection()`。
- 新增 `wifi_prov_watchdog` 任务：进入配网模式（`who` 或扫描）后若 **120s** 仍未完成，
  自动清 `s_stop_reconnect` 并 `esp_wifi_connect()`，保证设备一定回到在线状态。

### 29.13 2026-12-01 CPU 占用：把 FreeRTOS tick 从 100Hz 提到 1000Hz

`rtc_pace_wait()` 每包要等 0.9ms(P2P)/2.9ms(中继)，而 `CONFIG_FREERTOS_HZ=100` 时
`vTaskDelay` 最小 10ms，副毫秒等待只能 `esp_rom_delay_us` **全程忙等**。
中继下发一个 70KB 大帧 = 53 个包 × 2.9ms = **154ms 纯忙等**，25fps 下几乎吃满一个核
（实测 `pc_send` 的 `snd` 达到 11.5~12.2ms/帧）。

`rtc_session.c` 里本来就写了 `#if CONFIG_FREERTOS_HZ >= 1000` 的分支（睡大头 + 忙等补尾），
只是项目一直是 HZ=100 走不到。改成 1000 后：

| 指标 | HZ=100 | HZ=1000 |
|---|---|---|
| `snd`（每帧发送耗时，含 pacing） | 11.5~12.2ms | **7.4~7.6ms** |
| `pc_send` CPU | 4~6%(c1)（**开机平均值，不可信，见 §29.14**） | **15%(c1)**（30s 窗口真值） |
| `IDLE1` | 88~92%（**同上，开机平均**） | **75~76%**（30s 窗口真值） |

帧率、`gapmax`、`enc_ms` 均无变化（`enc_ms` 仍 36ms、25fps 满帧）。
所有 `xxx / portTICK_PERIOD_MS` 与 `pdMS_TO_TICKS()` 的用法都随宏自动缩放，无需改代码；
唯一需要注意 `pdMS_TO_TICKS(<10)==0` 的地方（`v4l2_m2m_wait_frame`）本来就有 `t==0 -> t=1` 兜底。

> ⚠️ 上表 HZ=100 那一列的 CPU 数字是**用旧的累计式 `CPU_STATS` 测的**，等于开机平均，
> 长时间播放会把峰值拉平，偏低 5~10 倍。**真实值看 §29.14 的 30s 窗口数据。**

> 注意：`sdkconfig` 是自动生成的，**不要用带 BOM 的写入方式改它**。用 PowerShell
> `Set-Content -Encoding UTF8` 会在首行插入 `\ufeff`，Kconfig 解析器会报
> `warning: ignoring malformed line '\ufeff#'` 并丢掉首行；要用
> `[IO.File]::WriteAllText($p, $text, (New-Object Text.UTF8Encoding($false)))`。

### 29.14 2026-12-01 CPU 到底占多少：`CPU_STATS` 改成窗口增量 + TURN 401 风暴

#### (1) 旧 `CPU_STATS` 的百分比是"开机平均"，不是"现在"

`main/cpu_stats.c` 原来算的是 `task.ulRunTimeCounter * 100 / esp_timer_get_time()`，
分母是**开机时长**。设备跑了 40 分钟后，30 秒的高负载只是 1/80，全部被历史平均掉。

实测同一条流、同一块板：开机 40min 时打印 `IDLE1=75%`，而把计数器重启后测同一个
播放场景是 `busy1=24%`——**旧口径把峰值藏掉了**。

改成按 30s 窗口求增量（`uxTaskGetSystemState` 快照 diff，按「任务名 + 绑定核」匹配）：

```
CPU_STATS: [30000ms] up=158s IDLE0=94%(c0) IDLE1=76%(c1) busy0=6% busy1=24%
CPU_STATS: [30000ms] pc_send=15%(c1) isp_task=2%(c0) sdio_write=2%(c-1) h264_feed=1%(c1)
```

读法变了，注意三点：
- `busyN = 100 - IDLEN`，**每核独立**；
- 任务百分比也是"相对单核"，所以两核任务相加可能超过 100%；
- 新建任务在它出现的第一个窗口内计 0（没有上一轮基线）。

**结论：1080p25 / 2Mbps 局域网播放时，CPU0 忙 5~6%，CPU1 忙 24%。**

#### (2) `pc_send` 15~17% 花在哪：SRTP 软件加密

在 `send_rtp_raw()` 里按阶段打点（`RTC_SESSION: TX 30s: ... per-pkt us`）：

```
TX 30s: 5814 pkt (194/s) per-pkt us: srtp=600 dbg=2 retx=35 sendto=168
```

每包 805µs × 194 包/s ≈ **156ms/s ≈ 15% 单核**，和 `pc_send` 完全对得上。分解：

| 阶段 | 每包 | 占 `pc_send` | 说明 |
|---|---|---|---|
| `srtp_protect` | **600µs** | **≈75%** | esp_libsrtp 用的是 Cisco 内部纯软件 AES-ICM + HMAC-SHA1 |
| `sendto` | 168µs | ≈21% | lwIP → esp_hosted → SDIO |
| `retx_store` | 35µs | ≈4% | 1.4KB memcpy 进 640 槽重传环 |
| `tx_dbg` snprintf | 44µs → **2µs** | 已修 | 26 个 `%02X` 每包都拼，改成 500ms 采样一次 |

为什么 SRTP 这么慢：`managed_components/espressif__esp_libsrtp/CMakeLists.txt` 只编译
`crypto/cipher/aes.c`+`aes_icm.c`+`crypto/hash/sha1.c`+`hmac.c`（**Cisco 内部实现**），
`esp-port/config.h` 里是 `#define CPU_CISC 1` / `/* #undef CPU_RISC */`。
`CONFIG_MBEDTLS_HARDWARE_AES=y` / `MBEDTLS_HARDWARE_SHA=y` **对这条路径完全无效**，
P4 的硬件 AES/SHA 加速器一次都没被用到。约 2.3MB/s 的加密吞吐就是这么来的。

> 可选的后续优化（未做，风险/收益要单独评估）：把 `config.h` 改成 `CPU_RISC` 走 32bit
> 字操作路径；或把 esp_libsrtp 拉成本地组件、把 `aes_icm.c`/`sha1.c` 换成 mbedTLS
> 硬件后端。注意前者要验证 SRTP 位流正确性（加密错了画面直接黑），后者要长期维护分叉。
> 现阶段 CPU1 还有 76% 余量，不构成瓶颈。

#### (3) TURN 401 无限重试风暴（真实 bug，吃掉 5~10% 单核 + 刷屏）

凭据被 TURN 服务器拒绝时服务器**永远**回 401，而旧代码在 401 分支里
`s->turn_tries = 0; turn_alloc_begin(s);` 立刻重发，`turn_tries` 每次被清零所以
`TURN_MAX_TRIES` 永远触发不了 —— 变成 ~40 次/秒的 Allocate 风暴：

```
I RTC_SESSION: TURN Allocate tx (auth=1 140B try=1)
I RTC_SESSION: TURN 401 (unauthorized), retry with fresh nonce
I RTC_SESSION: TURN Allocate tx (auth=1 140B try=1)
I RTC_SESSION: TURN 401 (unauthorized), retry with fresh nonce
... (每 20~40ms 一对, 永不停止)
```

修复：新增 `turn_auth_retry`（每次 Allocate 成功才清零，最多 `TURN_AUTH_MAX_RETRY=3`
次），超限就 `turn_on=0` + `TURN_STATE_IDLE` 放弃本会话 relay，并打出
`TURN 401 x3, 放弃本会话 relay (user=xxx) —— 检查 TURN 账号/密码`。
另外**不要**在这条路径上 `vTaskDelay`——`handle_datagram` 跑在会话任务里，阻塞会推迟 media pacing。

> 这次的板子换过（MAC `…67:92` → deviceid `DDY_7C0C5F1C1A4E`），TURN 账号在服务器侧
> 没开通，所以每会话必然 401。局域网播放走 host 候选，不受影响。

修完实测：`TURN 401` 从"持续刷屏"降到每会话 3 条，`Advertising started/stopped` 的
抖动日志也一起消失。

#### (4) 未解决的遗留（本次只定位，未修）

浏览器侧每个会话大约 **5~6 秒后 `video.currentTime` 冻住**（`framesDecoded` 停在
~198 不再增长，`decodeRate` 仍 100%），再等 5 秒 ICE consent 超时 → `pcState=disconnected`
→ 页面 `hardResetSignaling` 重建 → 设备侧 `MQTT_SIG: join` → `state -> 0` → 新会话。
形成 ~9s 的重连循环（串口里 `publish offer` 每 9s 一条，`tx` 计数每窗口被清零）。
设备侧此时**仍在满速发送**（`VID 30s ok=713 / 23.7fps`，`fl=0.00%`），
所以不是"设备停发"，更像浏览器侧收流/解码会话自己断了。这个循环会让 `gapmax`/`nack`
统计失去意义，下一步要先把它单独查清楚。

### 29.15 2026-12-01 BLE 配网扫描 `scan_wifi` 会断开当前 WiFi（已修）+ MQTT 生命周期定稿

#### (1) 原来的完整流程（有问题）

```
App 点「扫描 WiFi」
  ↓ BLE FFF1 写入 {"type":"scan_wifi"}
analysis_ble_data()                        main/msg_handler.c:297
  ↓
wifi_scan_aps(cb)                          components/wifi/wifi.c
  ├─ s_scan_running = true; s_scan_chan = 1
  ├─ s_stop_reconnect = true          ← ① 停自动重连（只有 init_wifi / 120s 看门狗会复位）
  ├─ s_prov_stop_ms = now             ← ② 120s 看门狗计时起点
  ├─ wifi_abort_sta_connection()      ← ③ ★已连上也会 esp_wifi_disconnect()
  │     └─ 所有已建立 TCP 被 abort → esp_mqtt 立刻报 tcp_read error errno=113
  └─ 逐信道 1..13 主动扫描（每信道 SCAN_DONE → BLE 回传 wifi_item → 下一信道）
       └─ 13 信道扫完 → send_scan_done()
            ├─ s_scan_running = false; s_scan_chan = 0
            └─ ★s_stop_reconnect 仍是 true  ← ④ 扫完不恢复
  ↓
设备「断网 + 不再重连」，要等 120 秒看门狗才 esp_wifi_connect()
```

所以：**点一次「扫描 WiFi」，设备就离线约 2 分钟**，同时刷 `errno=113`。

#### (2) 两个根因与修复

**根因 A：`wifi_abort_sta_connection()` 过度杀伤**

```c
/* 修前 */
if (!associated && !s_sta_connecting) return;   /* 已关联也照样往下走 → disconnect */
/* 修后 */
if (!s_sta_connecting) return;                  /* 只中断「握手进行中」 */
```

`esp_wifi_scan_start()` 在**已关联**状态下是完全支持的（扫描期间短暂离开业务信道，
驱动自己处理 dwell time）。真正会被驱动以 `ESP_ERR_WIFI_STATE` 拒绝的只有
「4-way 握手正在进行」的过渡态 —— 函数自己的注释写的就是这个场景，但判定条件写错了。

**根因 B：`send_scan_done()` 不恢复自动重连**

```c
s_prov_stop_ms   = 0;
s_stop_reconnect = false;
if (!s_sta_connecting && s_wifi_driver_inited && wifi_initialized) {
    wifi_ap_record_t ap = {0};
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK && esp_wifi_connect() == ESP_OK) {
        s_retry_num = 0;
        s_sta_connecting = true;
    }
}
```

已关联时只清标志、不动连接；真被断开了也能在扫描结束那一刻立刻重连，而不是等 120s。

#### (3) MQTT 什么时候该启动、什么时候该停止

| 事件 | MQTT 动作 | 位置 |
|---|---|---|
| **GOT_IP**（唯一的启动点） | `deinit → init → start`（刻意重建，清掉旧会话/订阅残留），并 `webrtc_app_start()` | `event_handler.c` `my_wifi_callback` |
| `WIFI_EVENT_DISCONNECTED`（短暂抖动） | **不动** —— 让 esp_mqtt 自己按 10s 退避重连更平滑；重连成功会重新 GOT_IP 并重建 | 同上 |
| `WIFI_EVENT_FAILED`（重试耗尽） | `mqtt_client_deinit()` 停掉，避免对着死链路空转 | 同上 |
| **配网改凭据** `wifi_config` | `app_services_started=false → sync_time_deinit → mqtt_client_deinit → deinit_wifi → init_wifi` | `msg_handler.c` |
| **恢复出厂** `factory_reset` | 同上 + 清 NVS + 重启 | `event_handler.c` |
| `who` / `scan_wifi`（只是查询） | **不停 MQTT，也不断 WiFi** | `msg_handler.c` / `wifi.c` |

判据一句话：**只有「凭据要变」或「WiFi 明确连不回来」才停 MQTT；“查一下”永远不该停。**

> ⚠️ 真正的坑不是“断开时没停 MQTT”，而是**不该断的时候把 WiFi 断了**：
> `esp_wifi_disconnect()` 会 abort 全部已建立 TCP，`errno=113 (ECONNABORTED)`
> 是它的直接后果；如果之后没人把 WiFi 拉回来（`s_stop_reconnect` 没复位），
> 就会变成持续刷错 + 永久离线。凡是在配网流程里主动断开，**后面必须有恢复路径**。

#### (4) 实测验证（PC 用 bleak 直接模拟 App）

扫描最长 30s 找到设备（37 单信道 + 640~1280ms 间隔，**短于 15s 的扫描会漏**），
连上后写 `{"type":"scan_wifi"}`，20s 内收到 9 个 AP + `wifi_list_done`：

```
I (134682) BLE: 收到 20 字节: [{"type":"scan_wifi"}]
I (134682) BLE: 收到扫描WiFi请求
I (134691) WIFI: 配网扫描：保持当前 WiFi 连接（已关联时扫描无需断开）   ← 新的分支
I (134719) WIFI: WiFi 分信道扫描已启动 (1~13)
I (135122) WIFI: WiFi 扫描信道 1 完成
I (135593) WIFI: WiFi 扫描信道 2 完成
...
```

- 没有 `配网模式：旧 WiFi 连接已中断`（修前必有）
- 没有 `tcp_read error errno=113` / `MQTT_EVENT_ERROR`
- 扫描后 `MQTT_CLIENT: MQTT_EVENT_PUBLISHED` 照常 → **MQTT 全程在线**
- 13 个信道约 1.3s 扫完，AP 列表逐个 BLE 实时回传

> 注意：`wifi.c` 是 **GBK 编码**（且历史上混入过 UTF-8 片段），整体转码会破坏原有注释，
> 改动必须用**字节级替换**（Latin-1 做 1:1 映射，新中文注释单独按 GBK 编码），
> 且新增中文里**不要用 emoji**（GBK 编码不了会变成 `?`）。

### 29.16 2026-12-01 蓝牙搜不到：广播参数被过度校正（已修）

#### 现象

断开播放后，手机 App / PC 扫描仍然找不到 `DDY_V50_Pro`。

#### 先确认"到底有没有在广播"

串口是干净的（没有 `Advertising start failed`，也没有每 5s 的
`广播未运行且非门控 -> 重新启动广播`），说明影子状态正常；PC 侧 30 秒长扫描
**能**扫到 `7C:0C:5F:1C:1A:4E / DDY_V50_Pro / rssi −40`。

所以不是"没广播"，而是**广播太少、短扫描会漏**。用 5 秒扫描连测 5 次：

```
try1: HIT  (rssi -39)
try2: MISS   ← App 的短扫描就是这种感觉
try3: MISS
try4: HIT  (name=None)   ← 只收到 adv、没收到 scan response，连名字都没有
try5: MISS
```

#### 根因

[components/bles/bles.c](components/bles/bles.c) 的 `adv_params` 被压到了：

```c
.adv_int_min = 0x400,      /* 640ms  */
.adv_int_max = 0x800,      /* 1280ms */
.channel_map = ADV_CHNL_37,   /* 只广播 37 信道 */
```

这是当年为压 WiFi 空口做的，但**过度校正**了：主机可能在 37/38/39 任一信道发起扫描，
只听 37 → 大部分扫描窗口直接落空；再加上 1.28s 的间隔，5 秒的扫描可能一包都碰不上。
注释里那句「将来要做快速配网，可在配网窗口内临时调回短间隔」一直没做。

#### 为什么现在可以改回来

保护 WiFi 的职责**已经完全由「播放中整段停广播」承担**（`ble_adv_suppress`，
`stop_stream` 收尾还会兜底复位）。播放时一个广播包都不发；不播放时 WiFi 上没有
媒体流，只有 MQTT 心跳，这点空口完全承受得起。所以不需要靠"把广播压到几乎不可见"
来省空口。

新参数：

```c
.adv_int_min = 0x00A0,        /* 100ms */
.adv_int_max = 0x00F0,        /* 150ms */
.channel_map = ADV_CHNL_ALL,  /* 三信道 */
```

空口占用估算：每个广播事件 3 包 × ~0.3ms ≈ 1ms，每 100ms 一次 → 约 **1%**
（20~40ms 那版约 5~10%，而且播放中也在发）。

#### 实测

| 项目 | 结果 |
|---|---|
| 3 秒扫描命中率 | **6/6**，随后再测 **3/3**，且名字都能解析（修前 5s 扫描 2/5） |
| 播放画质 | `VID 30s ok=750 (25.0fps) skip=0`，`RX fl=0.00% nack=+0~1`，`gapmax 70~91ms` |
| CPU | `busy0=4% busy1=21~22% pc_send=15%`（与改前一致） |
| 门控仍生效 | link up → `视频播放中 -> 停止 BLE 广播 (suppressed=1)`；link down → `播放结束 -> 恢复 BLE 广播` + `Advertising started` |

> 结论：**可发现性优先，WiFi 保护交给播放门控**。如果以后实测播放中确实还需要
> 广播（例如边看边用 App 配网），再考虑"配网窗口临时快播 + 平时慢播"的方案，
> 而不是把平时的广播压到不可见。

### 29.17 2026-12-01 配网扫描只能扫到 2.4G（已修，C5 双频现在都能扫）

#### 根因一：代码写死了 2.4G 信道范围

```c
#define SCAN_START_CHANNEL 1
#define SCAN_END_CHANNEL   13   // 2.4G 常见信道 1~13
...
if (s_scan_chan < SCAN_END_CHANNEL) { s_scan_chan++; scan_next_channel(); }
else                                { send_scan_done(); }
```

逐信道扫到 13 就直接结束，5G 信道（36~165）**一个都没扫过** —— 跟 C5 是不是双频
没关系，是主机侧根本没去扫。

#### 根因二：`channel = 0`（全信道）在 esp_hosted RPC 上走不通

先试了最省事的做法：`channel = 0` 一次扫全部频段。实测**41ms 就回 SCAN_DONE、0 个 AP**：
```
I (92218) rpc_req: Scan start Req
I (92259) RPC_WRAP: ESP Event: StaScanDone      <- 41ms
I (92259) WIFI: WiFi 扫描信道 0 完成
```
原因是 IDF 6.0 的 `wifi_scan_config_t` 多了 `channel_bitmap`：
`ghz_2_channels` / `ghz_5_channels` 的 **bit0 是「旁路位」**，0 = "按 bitmap 扫"，
结构体零初始化 → bitmap 全 0 → **一个信道都不扫**。把两个 bit0 都置 1（= 扫该频段全部）
在本地仍然拿不到结果，说明 `esp_hosted` 的 RPC 序列化这条路上 `channel_bitmap`
不可靠。**这条路放弃。**

#### 修复：和 2.4G 一样逐信道扫 5G

```c
/* 阶段 0: 1~13 逐信道 (2.4G) —— App 先看到 2.4G，不用等全扫完 */
/* 阶段 1: 5G 常用信道逐信道      —— CN 13 个，跳过 100~144 雷达段 */
static const uint8_t s_scan_ch_5g[] = {36, 40, 44, 48, 52, 56, 60, 64,
                                       149, 153, 157, 161, 165};
```
走的是已经完全验证过的那条 per-channel 路径。配套改动：

- `report_ap()`：阶段 1 会重复扫到阶段 0 已发过的 2.4G AP，按 **BSSID 去重**后再发
  （`s_scan_seen[96][6]`），App 列表不会出现重复项。
- `wifi_item` 增加 **`"ch"`** 字段（`ap->primary`）—— 让 App 能区分 2.4G / 5G。
  这是纯新增字段，老客户端忽略即可。
- 扫描日志改成打印真实信道（原来 5G 阶段还在打"信道 13"）。

#### 实测（PC 用 bleak 模拟 App 写 `{"type":"scan_wifi"}`）

```
total=16  2.4G=8  5G=8  list_done=True
  5G ch=36   rssi=-41  Xiaomi_5G
  5G ch=161  rssi=-46  CMCC-4WXF_5G
  5G ch=153  rssi=-79  HIKVISION_11111
  5G ch=44   rssi=-85  ST-5G
  5G ch=157  rssi=-88  TP-LINK_LJ
  5G ch=149  rssi=-89  CMCC-u3yn-5G
```

（PC 侧 `netsh wlan show networks` 只能看到 `Xiaomi_5G` ch36 —— 设备扫到的 5G AP
比 PC 还多，说明确实是主机侧之前没扫。）

#### 耗时

13 个 2.4G + 13 个 5G 逐信道，全程约 **14s**（每信道 ~430ms）。要保持 App 的实时列表
体验就得多花这点时间；想更快可以把 `s_scan_ch_5g` 裁成只留 36/44/149/157/161。

> ⚠️ 若发起扫描时设备正处于「握手进行中」（还没拿到 IP），`wifi_abort_sta_connection`
> 仍会中断这次连接尝试（那是必要的，否则驱动以 `ESP_ERR_WIFI_STATE` 拒绝扫描）；
> 扫描结束 `send_scan_done()` 会立刻恢复自动重连（见 §29.15）。已连上的情况不会断。

### 29.18 2026-12-01 中继账号生效验证 + 合并固件的 NVS 陷阱

#### (1) TURN 账号开通后，中继链路实测通过

账号 `DDY_7C0C5F1C1A4E / DDY_7C0C5F1C1A4E` 在 coturn（realm=`iotturn`）上开通后，
先用 PC 直连验证拿到 relay 地址，再从页面选中继模式跑通：

```
I (108990) MQTT_SIG: join relay_only=1
I (109183) TURN Allocate tx (auth=0 28B try=1)
I (109207) TURN 401 (unauthorized), retry with fresh nonce (1/3)   <- 无鉴权首包的正常挑战
I (109209) TURN Allocate tx (auth=1 140B try=1)
I (109267) remote candidate 118.195.165.43:39818 is RELAY
I (109289) TURN allocated: relay 118.195.165.43:39088 lifetime=600 mapped 39.184.22.3:14652
I (109312) TURN CreatePermission -> 118.195.165.43
I (109411) TURN permission ok
I (109886) CX timeline: pre=26 offer=30 answer=173 connected=895 ms
I (109931) pair OK 118.195.165.43:39818 rtt=49ms
I (109954) [RTC] link up remote=118.195.165.43:39818 path=RELAY(TURN) link_target=1310720
```

页面侧：**首帧 1.30s、25.0fps、rtt 48ms、丢包 0、nack 0**。

中继下的设备侧指标（对比 P2P）：

| 指标 | P2P | 中继 (TURN) |
|---|---|---|
| `link_target` | 2097152 (2M) | **1310720 (1.25M)** |
| `snd`（每帧发送耗时） | ~7.4ms | **12.7ms** |
| `pc_send` CPU | 15% | **27%** |
| `RX fl` / `nack` | 0.00% / +0 | **0.00% / +1** |

`pc_send` 翻倍是因为中继的 `RTC_RTP_PACING_US = 2900us/包`（P2P 是 900us）：
1280k 下 ~5 包/帧 × 2.9ms ≈ 14.5ms/帧。CPU1 仍有余量（busy1=32%）。

#### (2) ★ 合并固件刷 0x0 会清掉 NVS（实测踩坑）

用 `esptool merge-bin` 生成的 `P4Cam_Pet_factory_merged.bin` 覆盖 `0x0 ~ 0x253d90`，
而分区表里 **NVS 在 `0x11000`（0x8000，32KB）**，正好落在这个区间内：

```
nvs,data,nvs,0x11000,0x8000,,      <- 被合并镜像的 0xFF 填充覆盖
phy_init,data,phy,0x1F000,0x1000,
otadata,data,ota,0x20000,0x2000,
ota_0,app,ota_0,0x30000,0x500000,
```

实测把合并镜像写到 0x0 之后，设备立刻变回未配网状态：
```
E (9764) WIFI: Wi-Fi SSID未配置，请通过BLE配置后重试
I (9766) BLE_COMPONENT: Advertising started      <- 只剩 BLE 广播
```

**结论/用法：**

| 场景 | 该怎么做 |
|---|---|
| 产线 / 空白芯片首次烧录 | ✅ `esptool write-flash 0x0 P4Cam_Pet_factory_merged.bin`（会写空 NVS，正常） |
| 已配网设备升级 | ❌ **别用合并镜像**，用 `idf.py flash` 或分段烧 4 个镜像（`0x2000/0x10000/0x20000/0x30000`），NVS 不受影响 |
| 已经误刷了 | 重新走 BLE 配网：`{"type":"wifi_config","ssid","pwd","turn":{"user","pass","host","port"}}` 即可，同时会把 TURN 凭据一起写回 |


---

### 29.19 2026-12-01 日志瘦身 + `-O2`：实测收益（含 `strncpy` / `LOGD` 两个坑）

#### 背景
播放中 UART 实测 **1717 B/s**（115200 波特率上限 11520 B/s ≈ 15% 占用），最贵的是每包路径上的日志：
- `RTC_SESSION: TURN CreatePermission ...` **15.8 次/秒**（在 `send_raw_to()` 里，每包都调）
- `RTC_ICE_CL: username mismatch` **5.95 次/秒**

一个 ~60 字符的 INFO 行在 115200 下占 UART 约 5ms；15.8/s ≈ **8% 单核纯阻塞**。

#### 改动
把逐包 / 逐帧的日志降为 `ESP_LOGD`（9 处）：

| 文件 | 内容 |
|---|---|
| `rtc_session.c` | `TURN CreatePermission`、`DTLS rx`、`DTLS tx` |
| `rtc_ice_checklist.c` | `username mismatch`、pair 探测等 4 处 |
| `rtc_dtls.c` | `feed %dB`、`tick` |
| `h264_direct.c` | `big frame`、`frame #%u` |

#### 坑一：不能顺手把 `CONFIG_LOG_MAXIMUM_LEVEL` 提到 DEBUG
第一次这样做之后 UART 直接打满 **11601 B/s**（上限 11520），全是 `D (xxx) ISP:`。
`esp_video` / `esp_ipa` 里用的是 `ESP_LOG_LEVEL_LOCAL` 一类宏，**绕过运行时 `esp_log_level_set` 过滤**，
只要编译进去就一定会打印。
结论：**`CONFIG_LOG_MAXIMUM_LEVEL=3`（INFO）保持不变**，降级后的 `ESP_LOGD` 被整体编译掉，零 RAM / 零 flash / 零 CPU。

#### 坑二：`-O2` 会打开 `-Werror=stringop-truncation`
`-Og` 下 GCC 的 stringop pass 不跑，所以项目里 19 处 `strncpy(dst, src, sizeof(dst) - 1)` 一直没报。切 `-O2` 后立刻编译失败：

```
mqtt_signal.c:391:9: error: 'strncpy' output may be truncated copying 63 bytes ...
webrtc_app.c:506:5: error: 'strncpy' output may be truncated copying 63 bytes ...
```

这个惯用法只有「目标已清零」才安全，`malloc` 出来的 `sig->room_id` 并不保证。
全部 19 处统一换成 `snprintf(dst, sizeof(dst), "%s", src)`（保证结尾 NUL，零告警）：
`mqtt_signal.c` / `webrtc_app.c` / `wifi.c` / `cpu_stats.c` / `syncTime.c` / `httpOta.c` / `mqttClient.c`。

#### 实测 A/B（1080p25、中继 RELAY、同一浏览器页面）

| 指标 | `-Og` + 日志降级前 | `-O2` + 日志降级后 | 变化 |
|---|---|---|---|
| UART 日志速率 | 1717 B/s（15%） | **36 B/s（0.3%）** | **-98%** |
| SRTP 每包 | 600 µs | **438 µs** | **-27%** |
| `pc_send` 单核 | 27% | **26%** | -1pp |
| `TX 30s` 包率 | 194/s（P2P） | 117/s（中继，REM B 615~925k） | — |
| `VID 30s` | 25.0 fps | **25.0 fps / skip=0 / fl=0.00%** | 持平 |
| 首帧 | 1.30 s | **1.36 s** | 持平 |
| rtt | 48 ms | **49 ms** | 持平 |
| app.bin | 2,243,984 B | **2,208,560 B** | -35 KB |

- SRTP 只快 27% 而不是预期的 2 倍：`esp_libsrtp` 是 Cisco 纯软件 AES-ICM + HMAC-SHA1（查表实现），`-O2` 帮不到算法本身。要再往下压必须换实现（P4 硬件 AES/SHA 或 `mbedtls_aes_*`）—— 属架构级改动，未做。
- `pc_send` 没怎么降是正常的：它本来就不全是算术，里面还有 TURN 发送、mutex、pacing。
- app.bin 反而变小，因为 `ESP_LOGD` 全部被编译掉了。

#### `TX 30s` 里 `sendto=980µs` 是什么
relay 下 `send_raw_to()` 整段都在 `s_txbuf_mtx` 里（`xSemaphoreTake(..., portMAX_DELAY)`），
所有发送串行化在一个 `turn_txbuf` 上，所以这个 **980µs 是墙钟、含等锁**，不是 CPU 占用。
P2P 下同一指标只有 168µs（不经过 TURN 封装分支）。

#### 结论
- 日志：**UART 占用 15% → 0.3%**，省下来的时间直接给编码 / 发送。
- `-O2`（`CONFIG_COMPILER_OPTIMIZATION_PERF=y`）：CPU-bound 部分稳定快 20~30%，代价是源码级调试体验变差；本项目代码尺寸反而变小。**建议保留。**
- 断言保持 `CONFIG_COMPILER_OPTIMIZATION_ASSERTIONS_ENABLE=y`，栈检查 `CONFIG_COMPILER_STACK_CHECK_MODE_NONE=y` 不动。

#### 交付固件
`build/P4Cam_Pet_factory_merged.bin` — 2,405,168 B
`sha256 732A4733EF0DA61E1667EA97CDFB7EFE8C21EC22574E04F4A03834AF21DD883F`
（⚠️ 仅用于产线 / 空白芯片，刷 0x0 会擦 NVS，见 §29.18）
---

### 29.20 2026-12-01 画质提升：1080p 码率档位 2M → 3M（+51% 实际码率，零回归）

#### 症状
用户反馈「视频性能感觉还差点意思」。排查发现链路完全不是瓶颈：
`fl=0.00%`、`enobufs=0`、`nack +0~2/30s`、`rtt 8~20ms`、`sdio_write=1%`、`pc_send=14%`，
而浏览器 REMB 报 **2.0~3.7 Mbps**。瓶颈是 `webrtc_app.c` 里写死的档位：
`LAN/WAN = 2M`、`RELAY = 1.25M`，编码器输出正好压着预算走（10.4 KB/帧 × 25 = 2.08 Mbps）。
ABR 的 REMB 分支只做「上限」，**永远抬不上去**。

> 历史包袱：2026-10-26 曾因 2.4G 上行撑不住 **4M**（enobufs 堆积 / 丢包 / MQTT 心跳超时）
> 把所有档位统一压到 2M。当时的问题在 4M，不在 3M。

#### 改动
- `webrtc_app.c`：`LAN_BITRATE` / `VIDEO_BITRATE` **2M → 3M**（RELAY 保持 1.25M 不动）
- `esp_webrtc.c`：新增 `ABR_FLOOR_CAP = 1.5M`，`abr_floor()` 给地板加上夹。
  ⚠️ 这个夹子是必须的：`floor = ceiling × 3/4` 会随 ceiling 水涨船高，
  3M 档时地板变成 2.25M —— 比旧的 2M **上限**还高，弱网时反而降不下去。
  上夹 1.5M 后：2M 档地板仍是 1.5M（行为不变），3M 档受压能回到同一个低端。

#### 实测 A/B（1080p25、P2P、同一场景、各 2 段 30s 窗口）

| 指标 | 2M 档 | **3M 档** | 变化 |
|---|---|---|---|
| 每帧大小 | 10,428 B | **15,729 B** | **+51%** |
| 实际码率 | 2.08 Mbps | **3.15 Mbps** | **+51%** |
| 浏览器 `bytesReceived` 实测 | 2.07 Mbps | **3.09 Mbps** | +49% |
| 浏览器 REMB 估计 | 3,667k | **4,842 / 4,993k** | 自己涨了 |
| `VID 30s` fps | 25.0 | **25.0**（750/750） | 持平 |
| `skip` | 0 | **0** | 持平 |
| `RR` 丢包 `fl` | 0.00% | **0.00%** | 持平 |
| `enobufs` | 0 | **0** | 持平 |
| `gapmax` | 85.7 ms | 82.8~92.5 ms | 持平 |
| `sndmax` / 帧大小 | 46.4 ms / 22.8 KB | 49~52 ms / 24~25 KB | 略增 |
| `pc_send` 单核 | 14% | **18~21%** | +5~7pp |
| `busy1` | 20~21% | **26~29%** | +6~8pp |
| `srtp` / 包 | 471 µs | 480 µs | 基本持平（包更大） |
| 包率 | 203/s | **297/s** | +46% |
| 浏览器 `framesDropped` | 0 | **0**（15s 内 0 增） | 持平 |
| 浏览器 `pliCount` | — | **0**（15s 内 0 增） | — |
| `video.currentTime` | — | **精确前进 15.00s/15.00s** | 无冻结 |

成本只有 `pc_send` +5~7pp（14%→21%）、`busy1` 20%→29%，**仍有 71% IDLE1 余量**。

#### 为什么 3M 而不是 4M
- REMB 在 3M 流下自己涨到 4.8~5.0M，说明 3M 还把链路当「轻负载」；
- 但 2026-10-26 的 4M 事故是真的（2.4G 上行 enobufs + MQTT 心跳超时），
  没重新验证前不要直接回到 4M。想再往上走，按 3.5M → 4M 逐步试，
  每档都盯 `enobufs` / `nack` / `gapmax` / MQTT 心跳。

#### 顺带确认（不是回归）
- 长时间采样（110s，12 次 10s 采样）显示会话稳定：25.0 fps、0 丢帧、2.6 Mbps、
  rtt 8~41ms、累计 PLI 7 次、`currentTime` 连续。
- 期间偶发一次页面 `MQTT 已断开` + `ok=0 skip=750`，重连后立刻恢复满帧 ——
  属既有的「浏览器侧信令重连/看门狗」遗留问题（见 §29.13 附近的待办），与本档位无关。
- `TURN permission ok` 重复出现是**每个新会话各发一次**的正常行为；
  页面每 ~10s 重建一次会话时就会连着出现多次，是重连循环的症状、不是新 bug。

#### 交付固件
`build/P4Cam_Pet_factory_merged.bin` — 2,405,232 B
`sha256 74437C3026B1724B96B98A0BFA42DB1FBF077852EA448F6030168A147BF6F8FD`
---

### 29.21 2026-12-01 智能动态码率（ABR 闭环重做）+ 一个 RTC_WDT 深坑

#### 需求
「能不能搞成智能动态码率」。旧 ABR 的问题不是不够智能，而是**只能往下降**：
- `ceiling = rtc->pre_setting.video_bitrate`（应用层静态档位，3M）
- REMB 分支只做 `if (cap < cur) cur = cap` —— 只能压，永远抬不上去
- 干净窗口只 `probe up` 到 `ceiling`，也就是回到 3M

结果：链路明明能跑 4.8~5.7M，编码器永远钉在 3M。

#### 新的控制环（`esp_webrtc.c` / `abr_step`）

```
每 5s：
  ① 采样 REMB → EMA 平滑（α=1/4；REMB 实测 5k~5.7M 乱跳，不平滑会每 5s 改一次码率）
  ② upper = 平滑 REMB × 92%，夹到 [ABR_MIN_BITRATE, 路径硬上限]
       硬上限 P2P = 3M，RELAY = 2M
  ③ floor = ceiling×3/4，但上夹 1.5M（见 §29.20）
  ④ 决策：
       cur > upper        -> 跟到 upper（remb cap，不必等丢包）
       rr≥8% / nack≥25/s / enobufs≥5  -> cur ×3/4（快降）
       rr≥2% / nack≥10/s              -> cur ×0.93（慢降）
       否则连续 3 个干净窗口        -> cur ×5/4（向 upper 探）
  ⑤ 任何变更仍 ≥10s 一次（esp_h264 重配要拿编码锁 ~36ms）
```

静态档位退居二线：只作为「还没收到有效 REMB 时的兜底」和「建连起手值」。

#### 实测（1080p25 / P2P / 单次连接连续 250s）

| 时刻 | ABR 目标 | 浏览器 REMB | 每帧 | 实际码率 |
|---|---|---|---|---|
| 62s | 1280k（起手） | 1491k | 6,826 B | 1.37 Mbps |
| 77s | **↑1583k** | 1720k | — | — |
| 92s | **↑1978k** | 2285k | 7,334 B | 1.47 Mbps |
| 107s | **↑2473k** | 2906k | — | — |
| 122s | **↑3072k（封顶）** | 3591k | 11,381 B | 2.28 Mbps |
| 152s | 3072k | 4734k | 14,688 B | 2.94 Mbps |
| 242s | 3072k | 5725k | 16,688 B | **3.34 Mbps** |

- 每个 30s 窗口：**25.0 fps / skip=0 / enobufs=0 / RR 丢包 0.00%**
- 浏览器侧 20s 采样：**3.16 Mbps、25.0 fps、0 丢帧、0 PLI、0 NACK、`currentTime` 精确前进 20.01s**
- 代价：`pc_send` 5% → 29%、`busy1` 9% → 38%（仍有 62% IDLE1 余量）
- 250s 内 **0 次重启**

#### 修掉的两个控制环 bug（都是实测抓到的）

**① relay 判定抖动会毁掉已爬升的码率。**
`rtc_session_is_relay()` 返回的是 `last_send_relay`，那是**逐包**刷新的标志：
首个媒体包发出前恒为 0，之后翻 1，回落到 Send Indication 时又会翻回 0。
旧代码把它当路径参与「重新武装」，实测一次抖动就让 ABR 连着重武装两次，
把已经爬到 3M 的 `s_ab_cur` 打回 1.25M 从头再爬一遍。
修法：路径只记录（且「见过 relay 就粘住」），**不参与武装判定**。

**② 地板会把码率往上顶。**
`if (next < floor) next = floor;` 是无条件夹的，而 relay 档起手只有 1.25M、
地板却是 1.5M —— 于是在没有任何压力信号的情况下码率被「抬」到地板，
日志里还会打出无原因的 `ABR ? -> 1536kbps`。
修法：地板只在**降档方向**生效：`if (next < s_ab_cur && next < floor) next = floor;`

**③（webrtc_app）档位每会话只定一次。**
`webrtc_app_on_rtc_link_up()` 在一会话里可能被调多次（重协商/回调重入），
而它用同一个会抖的 `relay_path` 判档 —— 同一会话里先定 3M、再被改成 RELAY 的 1.25M。
加 `s_tier_applied` 闸门（DISCONNECTED / CONNECT_FAILED / stop 时复位）。
首次调用时还没有媒体包，判出来永远是 P2P —— 这正是期望的起手档，
真正的 relay 会话由 ABR 的 relay 粘连把上限压到 2M。

#### 上限为什么是 3M 而不是 4.5M
实测把 `ABR_PATH_MAX_P2P` 设成 4.6M 时：
- 输出反而掉到 **13.8 KB/帧（2.76 Mbps）**，比 3M 目标的 15.7 KB/帧还低；
- 出现 **68 KB 单帧尖峰**（4.4 倍预算）。
原因是 `HD_MIN_QP=32`：码控想靠降 QP 花掉预算，被 qp_min 夹住，
预算花不出去还攒成突发。设 3.3M 时更糟 —— 出现 **136 ms 的单帧发送**，
某个 30s 窗口 `get=750 ok=368`（一半丢帧）。
**要再往上，必须先降 `HD_MIN_QP`，不能只抬上限。**

#### ⚠️ 深坑：`CONFIG_BOOTLOADER_WDT_DISABLE_IN_USER_CODE=y` 会把设备变成 11s 重启循环
高码率跑约 160s 后出现过一次 `rst:0x7 (HP_SYS_HP_WDT_RESET)`。
当时误判为「开机那个 RTC 看门狗在用户态没关」，于是把它设成 `=y` ——
**结果设备立刻进入每 ~11 秒一次的 `reset reason: RTC_WDT` 重启循环**。
真相：RTC(HP_SYS) 看门狗在用户态**是由 IDLE 任务喂的**，
`bootloader_wdt_disable()` 反而切断了喂狗通路。
已回滚，`sdkconfig.defaults` 里写了「必须保持不设置」的说明。
真要消除那次复位，得查「谁让 IDLE 停了 9 秒」，而不是关狗。

顺带在 `app_main` 加了 `reset reason: %s` 日志（`main.c`），
下次再出复位，串口第一行就能看出是 POWERON / PANIC / INT_WDT / RTC_WDT / BROWNOUT。

#### 交付固件
`build/P4Cam_Pet_factory_merged.bin` — 2,406,112 B
`sha256 1EF63E30A746685358CB4529552D709CCD9A3703CDD1D1A55791687816DB549E`
---

### 29.22 2026-12-04 码率封顶退回 2M（3M 的代价：发热 + 长跑卡死）

#### 现象
3M 档（ABR 会爬到 3.0~3.4M）连续播放后：整机温度明显上升，**连续播放约 20 分钟后卡死**。

#### 3M 的实际代价（§29.21 的实测数据）
| 指标 | 2M 档 | 3M 档 |
|---|---|---|
| `pc_send` 单核 | 14% | **21~29%** |
| `busy1` | 20~21% | **38%** |
| 包率 | 203/s | **297/s** |
| 单帧尖峰 | 25 KB | **68~128 KB** |
| SRTP 每包 | 471 µs | 471 µs（不变，但包数 +46%） |

发热来源是这三条叠加：
1. **SRTP 是纯软件 AES-ICM + HMAC-SHA1**（esp_libsrtp，没用 P4 硬件 AES/SHA）。
   每多 1 Mbps ≈ 每包 471 µs × 频增包数，**光加密就多烧 2~3% 一个核**。
2. **WiFi/SDIO 占空比**：码率 +50% → 2.4G 空口发送时间 +50%，射频和 C5 侧都更热。
3. **编码器码控超发**：`HD_MIN_QP=32` 时码控花不掉 3M 的预算，攒成 68~128KB 的突发帧，
   突发期间 DDR 带宽和发送队列同时冲高。

#### 改动（`webrtc_app.c` + `esp_webrtc.c`）
- `LAN_BITRATE` / `VIDEO_BITRATE`：3M → **2M**
- `RELAY_BITRATE`：保持 1.25M
- `ABR_PATH_MAX_P2P`：3072k → **2048k（封顶）**
- `ABR_PATH_MAX_RELAY`：2048k → **1280k**
- `abr_floor()` 的地板改成按**静态档位**算（原来按动态 upper 算）：
  upper 会被 REMB 瞬时下探带着走，一次抖动就能把码率压到 600k（画面直接糊）；
  按档位算则 2M 档地板固定 1.5M，与 2026-10 验证过的老行为一致。

智能动态码率**保留**：链路好时爬到 2M 封顶，链路差时自动降到 1.5M 地板之间。

#### 验证
烧写后实测 `VID 30s: ... rc_budget=2048k` —— 编码器预算已锁 2M；
`TEMP: P4 core=39.5C` 稳定（5s 节拍），`int_free=85KB`。

#### 若 20 分钟卡死仍复现，按这个顺序看日志
1. `MEM 30s: int_free=` —— 内部 RAM 只剩 60~90KB，缓慢下滑=泄漏，会先炸 socket/队列
2. `H264D: [stats] qfull/poolfull` —— 编码侧排队溢出
3. `RX 30s: fl=?% nack=+?` —— 空口开始丢包
4. `TEMP:` 是否持续单向上升（>70°C 才需要担心降频）
5. `reset reason:`（`main.c` 开机第一行）—— 区分是重启还是纯卡流
---

### 29.23 2026-12-04 「播放就卡死」根因：ICE 双方都没提名，媒体发往未验证地址

#### 现象
连接后能出首帧（0.8~4s），随后画面定格、丢包/NACK 持续上涨，页面自己的 6s 看门狗反复 rejoin。

#### 诊断盲点（先修这个才有后面）
之前 §29.19 把逐包日志降成 `ESP_LOGD`，但 `CONFIG_LOG_MAXIMUM_LEVEL=3` 会**把 LOGD 整体编译掉**
——包括 ICE 的**拒绝原因**：
- `username mismatch`
- `drop response: MESSAGE-INTEGRITY mismatch`
- `unmatched response`

结果「checklist 起来了却一个 pair OK 都没有」在现场完全无法定位。已把它们恢复成
**限流 WARN**（前 3 次 + 之后每 50 次），并新增 30s 台账：

```
ICE 30s: sent=%u recv=%u fail=%u pairs=%u sel=%d rtt=%ums
```

#### 实测证据（修复前）
```
checklist start (4 pairs, CONTROLLING) lu=pwhg5rq3 ru=XFrQ
ICE 30s: sent=16  recv=0  fail=0  pairs=4 sel=-1 rtt=0ms
ICE 30s: sent=87  recv=0  fail=11 pairs=4 sel=-1 rtt=0ms
ICE 30s: sent=160 recv=0  fail=20 pairs=4 sel=-1 rtt=0ms
```
以及另一台机器上（双向都能收到响应，但同样 `sel=-1`）：
```
checklist start (6 pairs, CONTROLLED) lu=5hubhae3 ru=PcG6
pair OK 192.168.31.239:61257 rtt=50ms
pair OK 118.195.165.43:39136 rtt=109ms
ICE 30s: sent=42 recv=4 fail=4 pairs=6 sel=-1 rtt=0ms
```

#### 根因
`rtc_session` 按 answer 里有没有 `ICE-CONTROLLING` 决定角色；实测出现**双方都判定自己是
CONTROLLED**（我们不会提名，浏览器也不发 USE-CANDIDATE）。后果：

- `selected` 永远 `-1` → `rtc_ice_checklist_done()` 恒 false
- 媒体仍照常发送，`peer_addr()` 退化成「第一个候选」——**一个从未验证过的地址**
- 包发到那个地址 → 大量丢包/NACK → 浏览器抖动缓冲爆掉 → 定格
- 而设备侧 `VID 30s` 仍是 `ok=750 (25.0fps) skip=0`，看起来「一切正常」，极具误导

对照组：`CONTROLLED` 且浏览器正常提名的会话有 `pair OK` + `selected pair`，播放稳定 ——
说明链路本身没问题，缺的只是「谁点头」。

#### 修复（`rtc_ice_checklist.c`）
新增 **CONTROLLED 侧兜底自选**：`checklist_start` 记录 `started_ms`，`tick` 里若
`!controlling && selected < 0 && now - started_ms >= ICE_FALLBACK_SELECT_MS(1500ms)`，
就在所有 `RTC_PAIR_SUCCEEDED`（真的收到过对端响应）的 pair 里选 **rtt 最小**的一条。

- 只是把「发往未验证地址」换成「发往已验证地址」，语义上只会更好
- 对端后续真发 `USE-CANDIDATE` 时，原逻辑仍会 `select_pair()` 覆盖这次选择
- 顺带把 `select_pair` 的前置声明补上（tick 在它定义之前）

#### 修复后实测
```
checklist start (6 pairs, CONTROLLED) lu=tltfjuzr ru=4eqP
pair OK 192.168.31.239:50311 rtt=11ms
selected pair 1: ... via 192.168.31.239:50311 (rtt 11ms, fallback(self, peer never nominated))
ICE 30s: sent=9 recv=4 fail=0 pairs=6 sel=1 rtt=11ms
VID 30s: get=750 ok=750 (25.0fps) block=0 fail=0 skip=0
ABR 30s: cur=2013k upper=2048k tier=2048k remb=2447k floor=1536k
CPU_STATS: busy1=27% pc_send=13%
TEMP: P4 core=42.5~43.5C
```
浏览器侧 `video.currentTime` 20.01s 墙钟内前进 **19.64s**（98%），播放连续。

#### 同时顺带确认的两件事
1. `path=LAN link_target=2097152` —— 选中 LAN 直连 pair 后档位判定也正确了
   （之前 `selected=-1` 时错误报 `path=RELAY`）。
2. `RX 30s` 里残留的 `nack=+492 / retx miss=1015 (nf=1015)` 是选择切换瞬间丢掉的历史包，
   超出重传缓存窗口（nf = not found），靠 IDR 恢复；稳定后 `fl=0.00%`。
---

### 29.24 2026-12-04 「疯狂丢包」根因：中继会话被误判为 P2P，按 2M/900µs 猛灌

#### 现象
浏览器侧 `fps 9 / 丢包 1267 / nack 1677 / rtt 62ms`（rtt 62ms 说明走的是 TURN 中继）。

#### 设备侧日志（修复前，P2P 场景）
```
RX 30s: rr=604 fl=0.00% cum=287 jit=8ms nack=+492
        retx=+3035/+1015 (miss1015 ... nf+1015)
```
- 30s 内**重传 3035 个包**（约 101/s），媒体本身才 ~180/s —— 重传把空口占用抬了 50%+
- 其中 **1015 个重传请求在缓存里找不到**（`nf`），这些包永远补不回来 → 浏览器整帧丢

#### 根因
`rtc_session_is_relay()` 返回的是 `last_send_relay` —— 一个**逐包刷新**的
「最近一次发送路径」标志（`send_raw_to()` 里按目标地址翻牌）。ICE 检查包/回包/重传
都会让目标地址变化，于是**真正的 relay 会话也会被误判成 P2P**：

| 判定 | 码率档 | pacing |
|---|---|---|
| 误判 P2P（实际 relay） | 2 Mbps | 900 µs/包 |
| 正确 relay | 1.25 Mbps | 2900 µs/包 |

等于把 2 Mbps 硬灌进 TURN 出口 → 排队 → 丢包 → NACK 风暴 → 重传再加剧拥塞。

#### 修复（`rtc_session.c`）
判据改成「**选中 pair 的候选类型**」—— pair 的 `remote.type` / `local.type` 在建连时
就确定，选中后不会变，是唯一稳定的真值：

```c
const rtc_ice_pair_t *p = rtc_ice_checklist_selected(&s->ice);
if (p) {
    if (p->remote.type == RTC_CAND_RELAY) return 1;
    if (p->local[p->local_idx].type == RTC_CAND_RELAY) return 1;
    return 0;
}
return s->last_send_relay;   /* 还没选出路径时才退回逐包标志 */
```

这一处同时修好了三处调用方的判定：码率分档、帧内 pacing（900 vs 2900µs）、
重传限速（400/s vs 50/s）。

#### 修复后实测（中继模式）
```
[RTC] link up remote=118.195.165.43:39789 path=RELAY(TURN) link_target=1310720   ← 档位正确
VID 30s: get=749 ok=749 (25.0fps) skip=0  size=6546B/f  rc_budget=1280k
ABR 30s: cur=1280k upper=1280k tier=1280k path=RELAY                            ← 路径正确
RX 30s: rr=346 fl=0.00% cum=1 jit=26ms nack=+71 retx=+271/+33 (nf+0)            ← 丢包几乎归零
CPU_STATS: pc_send=30% busy1=36%                                                ← pacing 2900µs 生效
```
对比修复前：`cum=287 → 1`、`nack +492 → +71`、`retx miss 1015 → 33`、`nf 1015 → 0`。

#### 中继模式仍存在的两个问题（下一步）
1. **ICE 在中继下 `sel=-1`**（`ICE 30s: sent=73 recv=0 fail=10 pairs=2`）：我们的
   Binding Request 经 TURN 转发后拿不到响应。媒体实际是走 `peer_addr()` 的
   第一个候选（碰巧是对的），所以能播但没走"已验证路径"。需要单独查 TURN 侧的
   STUN 转发/回程（`Data Indication` 里内层包的处理）。
2. **中继下单帧发送 168ms**：`sndmax=168273us/78686B` —— 一个 78KB 的大帧在
   2900µs/包的 pacing 下要发 51 个包 ≈ 148ms，期间不出别的帧 → 浏览器抖动缓冲饿死
   （表现为 `fps 5`、`rtt 341ms`）。杠杆有两个：
   - relay 档把 `HD_MIN_QP` 从 32 提高（压平突发帧，代价是细节变少）
   - 大帧在 relay 上改用更短的 pacing（风险是更易丢，需要 A/B）
   两条都需要单独实测，不能凭感觉改。
---

### 29.25 2026-12-04 P2P 稳定化三连修：兜底选路只挑 relay / ABR 地板被 upper 抹掉 / last_from 走公网回环

用户要求「求稳定，一定要稳定」，并明确「P2P 丢包严重、中继基本没问题」。
先把「丢包」这件事量到可判定的程度，再动手。

#### 第一步：用浏览器 `getStats()` 拿真值（不要只看设备侧日志）

页面里 `window.pc` 已暴露（`web/index.html`），按秒取 delta 才看得清：

| 指标 | 修复前（P2P） | 说明 |
| --- | --- | --- |
| `packetsReceived` / `packetsLost` | 108/s、1.3~4.1% | 空口确实在丢，但不至于毁流 |
| `framesReceived` | **13~14 fps**（设备编码 25fps） | 真正的问题：帧到不齐 |
| `totalFreezesDuration` | **43.7s / 52.8s（83%）** | 用户感知就是「卡死」 |
| `candidate-pair.nominated` | **false** | Chrome 也没提名 → 双方 ICE 都停在 checking |
| `availableIncomingBitrate` | 1.16M | REMB 被压在 1M 附近 |

设备侧同时加了两个盲区计数器（`RX 30s` 的 `sd=` / `te=`）：
`sd` = `sendto()` 最终失败（ENOBUFS/EAGAIN/EIO，esp_hosted 会吞掉上游错误），
`te` = 其它 errno。修复前实测 `sd=+0 te=+0` —— **本机发送路径是干净的**，
排除了「我们自己丢包」这条分支，才有后面三个结论。

#### 根因 1：兜底自选只按 rtt 排序，会挑中 relay pair

`rtc_ice_checklist_tick()` 步骤 4 的兜底自选原来只比 `rtt_ms`。
双方同局域网时 relay pair 的 rtt 是**绕公网 TURN 服务器**的往返（实测被选中后
`jit=151ms rtt=502ms`），但只要它恰好比直连 pair 的 rtt 小就会被选中，
整条流 30s 内崩到 `remb=46k`。

修复：给每个成功 pair 算一个「直连代价」，`0 = host↔host`、`1 = 有一端 srflx`、
`2 = 任一端 relay`，先比代价再比 rtt：

```c
int cost = pair_direct_cost(cl, p);   /* 0 直连 / 1 srflx / 2 relay */
if (best == NULL || cost < best_cost ||
    (cost == best_cost && p->rtt_ms < best->rtt_ms)) { best = p; best_cost = cost; }
```

仍然**只对真的收到过响应的 pair 生效**（`RTC_PAIR_SUCCEEDED`）——
29.23 那次「按候选类型猜目标」挑中浏览器 srflx 公网地址、页面 `-x-` 的教训不能再犯。

#### 根因 2：ABR 地板被 `upper` 反手抹掉，REMB 崩了就一路掉到 600k

`abr_step()` 原来的收口顺序是「先夹地板、再用 upper 收口」：

```c
if (next < s_ab_cur && next < floor) next = floor;
if (next > upper)                     next = upper;   /* ← upper<floor 时把地板整个抹掉 */
```

实测证据：`ABR 30s: cur=973k upper=973k tier=2048k floor=1536k` —— 地板明明写着
1536k，`cur` 却是 973k；REMB 崩到 46k 时控制环继续每 10s ×3/4，最后撞到
`ABR_MIN_BITRATE` 600k。REMB 在这个区间不是带宽估计，而是丢包估计崩了，
跟它走毫无意义。

修复：给 upper 一个地板下限再收口。

```c
uint32_t cap = (upper < floor) ? floor : upper;
if (next < s_ab_cur && next < floor) next = floor;
if (next > cap) next = cap;
```

地板仍然**只挡下降、不主动抬升**（relay 档起手 1.25M 不会被顶到 1.5M）。

#### 根因 3：ICE 没选路时 `peer_addr()` 用 `last_from`，可能是公网地址

`sel=-1` 时媒体目标退化成「最近一次收到对端报文的源地址」。如果对端是从它的
srflx 候选发来的，我们就把 1080p/2M 灌到自己的公网映射上走 NAT 回环 ——
同局域网下这条路径实测丢包暴涨、RTT 500ms。

修复：`last_from` 不在本网段、而对端存在一条**落在本网段的 host 候选**时，直接用
那条 host 候选（那就是浏览器同一个 UDP socket 的局域网地址，不存在回环）。
对端真的在公网时它的 host 候选是自己内网地址、网段对不上，行为完全不变。

```c
if (same_subnet24(lf, s->local_ip)) { *out = s->last_from; return 0; }
for (...) if (q->remote.type == RTC_CAND_HOST && same_subnet24(q->remote.ip, s->local_ip)) { ... }
*out = s->last_from;
```

#### 修复后实测（P2P，连续跑 265s）

浏览器侧（`getStats()` 逐秒采样 60s）：

| 指标 | 修复前 | 修复后 |
| --- | --- | --- |
| `framesReceived` | 13~14 fps | **25 fps，逐秒 25/25/25/24/26…** |
| `packetsLost` delta | 22~67 / 15s | **0 / s**（偶发单次 3~5 包） |
| `nackCount` delta | 71~117 / 15s | **0 / s** |
| `pliCount` delta | 1~2 / 15s | 0 / s |
| `video.currentTime` | 2 个 15s 窗口只前进 14.8s | 与墙钟 1:1（265s → 265.0s） |
| `丢包` 页面累计 | 1371~1620 且持续增长 | **721 后归零，不再增长** |

设备侧（同一次会话）：

```
ICE 30s: sent=8 recv=4 fail=0 pairs=6 sel=1 rtt=55ms        ← sel 稳定为 1，不再是 -1
ABR 30s: cur=2048k upper=2048k remb=2926k floor=1536k wins=0
RX 30s: rr=300 fl=0.00% cum=4 jit=5ms nack=+36 retx=+28/+8 (nf+8)
...
ABR 30s: cur=1536k upper=1056k remb=1148k floor=1536k       ← 地板真的挡住了（upper<floor）
RX 30s: rr=1711 fl=0.00% cum=721 jit=5ms nack=+0 retx=+0/+0  ← 后面 90s 完全干净
MEM/温度: 42.5~43.5C 稳定
```

`cur=1536k > upper=1056k` 这一行正是根因 2 的验证：修复前同样的 REMB 会把码率
压到 1M 以下，修复后停在地板上，画面不再糊成幻灯片。

#### 仍未解决（下一轮，不要混进来）
1. **`sndmax=41063us/60480B`**：单帧峰值仍有 60KB（GOP 90 的 IDR），
   按 900µs/包要 43 包 ≈ 41ms > 40ms 帧预算，会挤掉一帧。
   可选项：加大 GOP / 大帧用更短 pacing / 让编码器压 I 帧 —— 都要 A/B。
2. **一次 ~600 包的突发丢包**（`cum 40 → 719`，`back2215`、`miss2614`）：
   约 13s 之后浏览器还在 NACK 早已滑出缓存窗口的 seq。已确认能自愈
   （下一个窗口 `nack=+12` → `+2` → `+0`），但重传这些无望的旧 seq 纯属浪费。
3. **ICE 稳态只有 `sent=8 recv=4`**：checklist 起来后基本不再探，靠兜底自选 +
   `last_from` 维持。路径 failover 能力仍然缺失。
#### 补充（同日实测）：`gapmax ≈ 100ms / 30s` 是设备自己制造的

修复后 `VID 30s` 每一条都出现 `gapmax=92~111ms`，而 `ok=750 (25.0fps)`、`sndmax=12~18ms`
都正常 —— 说明不是丢帧、也不是单帧发得慢，而是**每 30s 有一段约 100ms 完全不出帧**，
随后连着补发。空洞后的补发顺序打乱，浏览器侧就表现为「某几秒 0fps」。

最可疑的是 30s 统计本身：`VID/ABR/RX/ICE/MEM` 五行约 660B，115200 8N1 下是 **~57ms 的
阻塞写**，而这条打印路径就跑在媒体发送任务里（`mem` 行还要查四次 heap）。

试过把 `CONFIG_ESP_CONSOLE_UART_BAUDRATE` 改 921600：`idf.py` 重新 configure 时把它
**改回 115200**（该符号在本 IDF 下不是普通可赋值项）。这条先不硬来，留给下一轮
（可选方案：把 30s 统计挪到独立任务打印，或把 MEM 台账降到 120s 一次）。

#### ⚠️ 操作陷阱：不要绕过 `idf.py` 直接跑 `ninja`

本轮为了快，直接 `ninja -C build` 并只设 `IDF_PATH` + 工具链 PATH。后果：
CMake 的 Kconfig 阶段缺少 `ESP_IDF_VERSION` / `IDF_PYTHON_ENV_PATH` / `ESP_ROM_ELF_DIR`，
`esp_hosted` / `esp_wifi_remote` 的注入式 Kconfig 没被求值，**`sdkconfig` 被重写成
ESP32-H2 + SPI 的默认值**（`CONFIG_ESP_HOSTED_CP_TARGET_ESP32H2=y`、
`CONFIG_ESP_SPI_HOST_INTERFACE=y`，同时丢掉全部 `CONFIG_WIFI_RMT_*` 与
`CONFIG_ESP_WIFI_*`），随后 `wifi.c` 编译报 `CONFIG_WIFI_RMT_STATIC_RX_BUFFER_NUM undeclared`。
`build/config/sdkconfig.h` 还是旧的，所以能继续编过——**这种半污染状态最危险**。

恢复办法：`git checkout -- sdkconfig sdkconfig.defaults`，然后**用 VS Code 的 ESP-IDF
扩展（`espIdfCommands`）或 `idf.py` 构建**，不要手搭环境跑 ninja。
---

### 29.26 2026-12-04 P2P 码率降到与中继同档（1.25M）：原因是设备那一段永远走 2.4G

用户问「是不是升温导致的」，用 240s 全程不碰串口的对照采样回答：**不是**。

| 时刻 | 温度 | 每 5s 丢包 | 实测 fps |
| --- | --- | --- | --- |
| 40s | 42.5~43.5 | 10 | 20.2 |
| **160s** | **43.5** | **268** | **0.0** |
| **170s** | **44.5** | **300** | **2.4** |
| **180s** | **44.5** | **264** | **0.0** |
| 195~200s | 44.5 | 0 | **25.0~25.2** |
| 230~240s | 43.5~44.5 | 0 | **25.0** |

- 温度上限：P4 结温 ~105°C，45°C 不做任何降频；4 分钟只爬了 2°C。
- **零相关，甚至反向**：最差的一段发生在 44.5°C，同一温度下又是满 25fps。
- 算力也不是瓶颈：`CPU_STATS: busy0=1% busy1=3%`、`IDLE0=99% IDLE1=97%`，
  设备侧 `VID 30s: ok=750 (25.0fps)` 全程满帧、`sd=+0`。

真正的开关是**突发丢包**：`丢包=0` 的 5s 窗口全是 25fps；一旦 5s 内丢 100~300 包，
帧率立刻塌到 0~6，然后自愈。

#### 突发丢包的来源（串口启动日志）

```
I WIFI: 已连接 AP: ch=11 RSSI=-37 (2.4G)
I WIFI: PS: set=0 get=0 mode=0 (NONE ok)                       ← 省电已关，不是这个
I WIFI: PHY: proto=262 rate=262 mode=4 (从机固件不支持(需 C5 slave 3.x))
```

PC 在 5G、设备在 **2.4G ch11** —— 所谓「P2P 局域网直连」里设备那一段永远走 2.4G，
而 ch11 是国内住宅最拥塞的信道，周期性 0.5~1.5s 的空口中断（100~300 包）属于常态。
这也解释了「中继不卡、P2P 卡」的观感：中继档只有 1.25M 且有服务器侧缓冲抹平突发。

#### 改动

按用户要求把 P2P 降到与中继同画质（1280k），分辨率仍 1920x1080：

| 位置 | 原值 | 新值 |
| --- | --- | --- |
| `webrtc_app.c` `LAN_BITRATE` / `VIDEO_BITRATE` | 2M | **1280k** |
| `esp_webrtc.c` `ABR_PATH_MAX_P2P` | 2048k | **1280k** |
| `esp_webrtc.c` `ABR_RELAY_TIER_MAX` | 1536k | 1280k |
| `h264_direct.c` `HD_BITRATE`（建连起手值） | 2048k | **1280k** |

`relay_now` 的兜底判据同时从 `app <= ABR_RELAY_TIER_MAX` 改成
`app < ABR_PATH_MAX_P2P`：两档码率相同后，前者会让 P2P 会话在拿不到快照时
被误标成 `path=RELAY`（日志误导）；后者只在「app 主动要得比 P2P 上限更低」
时才认为是中继档。

同理 ABR 地板也随之从 1.5M（2M×3/4）变成 **960k**（1.25M×3/4），
不再需要把码率钉在 1.5M 上。

#### 仍然建议（比继续改固件有效）

1. **把设备切到 5G 频段**：C5 是双频的（§29.17 已修好双频扫描），用 BLE 配网重连到
   路由器的 5G SSID；若 `Xiaomi` 是 2.4/5G 同名 SSID，请在路由器上开 band steering。
2. 处理 `从机固件不支持(需 C5 slave 3.x)` —— 当前 slave 2.12.6 让 host 无法指定
   PHY/速率，升级到 3.x 后还能进一步压 2.4G 空口占用。

### 29.27 2026-12-09 SRTP 数据面改走 P4 硬件 AES/SHA（降 pc_send 发热，待实测）

#### 背景

`TX 30s ... srtp=471µs/包`（§29.20/§29.22）：`esp_libsrtp` 编译的是 Cisco 纯软件
AES-ICM + HMAC-SHA1，每个 RTP/RTCP 包都在 core0 上算，码率越高 `pc_send` 越贵
（2M→14%，3M→21~29%），是长跑发热与 3M 卡死的成本之一。

P4 的硬件 AES/SHA 一直开着（`CONFIG_MBEDTLS_HARDWARE_AES/SHA=y`），但 libsrtp 没用；
上游自带的 `aes_icm_mbedtls.c` / `hmac_mbedtls.c` 依赖 `mbedtls/aes.h`、`mbedtls/md.h`，
而 IDF v6.0.2（mbedTLS 4.1）已移除这些 legacy 头，不能直接启用。

#### 改动

- 新增 `tools/srtp_hw_patch/aes_icm_hw.c`：AES-ICM 改用 `esp_aes_crypt_ctr`
  （≤512B 寄存器模式，>512B AES-DMA），counter/stream_block 语义与软件版一致；
- 新增 `tools/srtp_hw_patch/hmac_hw.c`：HMAC-SHA1 改用 PSA
  （`psa_hash_*` + `PSA_ALG_SHA_1`，命中乐鑫 SHA 外设）；
- `tools/srtp_hw_patch/apply_srtp_hw_patch.py`：幂等注入 / `--revert` 回滚；
- `components/rtc_peer/src/rtc_srtp.c`：启动时用 libsrtp 官方测试向量做一次性自检，
  失败则拒绝建立 SRTP（fail-fast，避免静默花屏）。

协议不变：仍是 DTLS-SRTP `AES_CM_128_HMAC_SHA1_80`，App / 后端 / iotturn 零改动。

#### 状态

- 已编译：`ESP_P4_CAT.bin 0x218600`（IDF v6.0.2）。
- **已实机验证（2026-12-09，DDY_7C0C5F1C1A8E，单观看者 / 1.25M）**：
  `TX 30s: 4272 pkt (142/s) srtp=245µs`（基线 471µs，-48%）、`pc_send=6%`（基线 14%）、
  `TEMP 21.8→35.8°C`、浏览器 25fps / 丢包 0 / nack 0 / 解码率 98.5% / 首帧 0.77s。
- 详细文档：`docs/SRTP硬件加速_修复_2026-12-09.md`。

### 29.28 2026-12-09 重传逐包整形：NACK 不再一次性灌满 C5 发射队列

#### 现象（2026-12-09 13:00，DDY_7C0C5F1C1A8E）

单观看者 P2P 1.25M 播放中突发卡死，页面 `fps 0.0 / 丢包 +50/s / rtt 16→135ms`，
随后触发 `hardResetSignaling` 自动重连。设备侧（串口 `--no-reset` 采集）同一窗口：

```
RX 30s: cum=1050(+412) nack=+788 retx=+6119/+2496 (miss4164 lim+1282 nf+1214) pli=+6 remb=121k
RX 30s: cum=1670(+620) ... 同一窗口 sd=+38
TX 30s: 2433 pkt (81/s) srtp=252µs
```

- 设备**没有重启**（`rst:0x` 计数 0）、Wi-Fi 没断线，是接收端真实丢包
  （页面「丢包」计数与设备 RR 的 `cum` 完全一致，最后都停在 1670）。
- 30s 内正常媒体包 2433，重传却补了 **6119** 个（2.5 倍），令牌桶 400/s
  挡掉 1282，缓存 640 槽仍有 1214 个找不到 → 浏览器补不齐帧 → fps 0 → PLI
  要 IDR → 40KB 突发 → 更堵，正反馈。
- `sd=+38` = `sendto()` 返回 ENOBUFS/EAGAIN，即 **C5 发射队列被打满**；
  esp_hosted 吞掉上游错误，P4 侧看起来零丢弃，浏览器侧成片丢包。

#### 根因

NACK 是一次点十几个 seq 的突发。旧逻辑只做「每秒 400 包」的令牌桶，
同一毫秒内连发 16×1.4KB≈22KB，直接灌满 C5 队列；丢掉的包又被浏览器重复点名，
重传量继续放大。**限流维度是「包/秒」，不是「空口节奏」**。

#### 改动（`components/rtc_peer/src/rtc_session.c`）

1. 新增动态预算：`预算 = 媒体包速 × 2`（入缓存包速代表当前发送速率），
   夹在 `[30, 400]`（中继夹 `[30, 50]`）——媒体 + 重传 ≈ 3× 码率上限，
   与 V821 的 3× pacing 对齐；链路一紧先牺牲补包而不是主码流。
2. 新增逐包整形门：任意两个重传包至少间隔 `max(1e6/预算, 900µs)`（中继 2900µs，
   与媒体 pacing 同一套节奏）；早于整形时刻的 NACK **直接丢弃不排队**，
   Chrome 会按 jitter buffer 再点名，避免在 RX 任务里阻塞。
3. 新计数 `g_retx_paced` → `RX 30s` 日志新增 `pace+%u`，与 `lim+`（令牌桶）、
   `nf+`（缓存里没有）分开归因。
4. `rtc_link_retx_stats_alt()` 增加第 5 个出参，`rtc_link.h/.c` 同步。

#### 状态

- 已编译烧录：`ESP_P4_CAT.bin 0x218770`（IDF v6.0.2）。
- **实机稳态验证（13:12~13:15，单观看者 1.25M P2P）**：
  `RX 30s: cum=0 nack=+5 retx=+4/+0 (lim+0 pace+1 nf+0) sd=+0`、
  页面 25fps / 丢包 0 / 解码率 100% / 首帧 0.93s、
  `TX 30s: srtp=238µs`、`pc_send=1% / rtc_session=0%`。
- 整形门已生效（`pace+1`）且不影响补包（4 个命中全部补发成功，`miss=0`）。
- **尚未等到自然突发复现**：下一次 2.4G 突发时的 `cum` 增量、`pace+/lim+/nf+`
  与页面是否还卡到 0fps，需要在真实拥塞时段复核。

#### 29.28 补充（2026-12-09 13:40）A/B 结论：丢包与 SRTP 无关，是编码器大帧超发

同一台设备、同一网络、同一时段做了 A/B：

| 固件 | 结果 |
|---|---|
| 硬件 SRTP | `cum` 每 30s 涨 300~600，nack 风暴，REMB 掉到 166~359k |
| **纯软件 SRTP** | **同样丢**：`cum=90 / nack+159 / retx miss 571`、页面 `丢包 +6/s / nack +29/s`、fps 一度 0 |

两种 SRTP 都会丢 ⇒ **排除 SRTP 数据面**。真正的触发条件是编码器输出：

```
VID 30s: size=12945B/f  sndmax=156200us/231240B  gapmax=501191us  rc_budget=1280k   ← 丢包窗口
H264D: [stats] size=10534 bitrate=1310720 big40=48 maxKB=225 encmax=1000190us       ← 同一窗口
VID 30s: size=5102B/f   sndmax=... maxKB=0      big40=0                            ← 之前, cum=0
```

- 平均 **12.9KB/帧 ≈ 2.6Mbps**（目标 1.28M），单帧最大 **225KB**，30s 内 48 帧 >40KB；
- 225KB 帧按 900µs/包要连发 ~170 个包 ≈150ms，`gapmax` 到 501ms；C5/AP 队列被打满后
  成片丢包 → NACK 风暴 → REMB 崩塌 → 页面 `hardResetSignaling` 重连；
- 小帧窗口（5.1KB/帧、maxKB=0）`cum` 恒为 0。

即：**1.25M 的码率上限对编码器没有约束力**。复杂/噪声画面下 QP 顶到 48 仍输出 2.6M，
超发部分在 2.4G 上变成突发丢包。后续要彻底解决必须约束编码器（QP 上限 51 / 720p /
降帧率 / 大帧自适应 pacing 四选一，均已评估，待用户决策）。

另外修了 `web/index.html` 的统计 bug：`__getStats()` 原来把所有 succeeded 的
candidate-pair 依次覆盖，日志里 `path` 常显示成 relay↔relay，实际媒体走的是
host↔host 局域网直连（`isLan:true, rtt 18ms`）。现在只取 `transport.selectedCandidatePairId`
对应的那条 pair。

#### 29.28 回退（2026-12-09 13:38）：重传整形在中继模式下把补包全丢光

按 §29.28 加的「逐包整形门」实测在中继模式下是**负优化**，已整体回退
（`rtc_session.c` / `rtc_link.c` / `rtc_link.h` / `esp_webrtc.c` 全部还原，
`ESP_P4_CAT.bin` 回到 `0x218600`）。

中继档预算只有 50 包/s → 整形间隔 20ms，而 Chrome 的 NACK 是一次点十几个 seq 的突发：

```
中继会话（带整形门）
RX 30s: cum=895  nack=+214  retx=+339/+1  (miss1184)  pli=+59  remb=3368k→327k
页面: fps 0.0  丢包 895(+6/s)  nack +28/s  解码率 57.5%
ICE 30s: rtt=167ms
```

- 1586 个 NACK 请求/30s 被整形门直接丢弃 → 补包补不上 → 每 30s **59 个 PLI**
  → 每个 PLI 逼一个 IDR，IDR 也要走同一条中继 → 越补越堵，解码率掉到 57%；
- 回退后同一模式、同一网络：

```
RX 30s: cum=0  nack=+7  retx=+25/+0 (miss0) pli=+0 remb=3561k
RX 30s: cum=0  nack=+0  retx=+0        pli=+0 remb=3791k
页面: fps 25.0  丢包 0(+0/s)  解码率 100%  rtt 63ms
path: relay 118.195.165.43:39010 <- relay 118.195.165.43:39004
```

结论：**P2P/中继两种模式都不该用「丢弃式」整形**。真要限制重传突发，只能用
排队+按预算发送（本仓 NACK 处理里已有 `rtc_retx_pacing_wait()` 做逐包 900/2900µs
节奏 + 50/400 包每秒令牌桶），不能在入口直接丢包。§29.28 的改动仅保留为结论记录。
