# ESP_P4_CAT — WebRTC 智能摄像头固件文档

> 基于 **ESP-IDF v6.0.2** + **官方 esp_webrtc / esp_capture** 的实时视频流方案。
> SC2336 摄像头 → V4L2 M2M 硬件编码 → WebRTC → 手机 App / 浏览器低延迟播放。
> 文档更新：2026-08-24（交接版）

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
| 补光灯 | 无独立补光灯 (night_mode LED=-1; night/led 命令走 GPIO23/ISP 增强逻辑) |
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
- ⚠️ **SDIO 引脚**：官方 C6 示例默认引脚（CLK=19 CMD=18 D0=20 D1=21 D2=22 D3=23）与本
  自绘板**不同**（本板 CMD=19 CLK=18 D0=14 D1=15 D2=16 D3=17 RST=54，见上表）。
  若重新编译从机固件，需在 slave 工程 sdkconfig 中把 SDIO GPIO 改成上表值。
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
│   └── debug_api.c            # MQTT DEBUG 查询（响应发到 DEBUG/{device_id}）
├── components/
│   ├── webrtc_app/            # ★ WebRTC 业务层
│   │   ├── webrtc_app.c       # esp_webrtc 启动层（启动即编码/码率控制/重连任务）
│   │   ├── mqtt_signal.c      # esp_peer MQTT 信令实现（join/answer/candidate/night/led/bye）
│   │   ├── media_sys.c        # esp_capture 视频管道
│   │   └── night_mode.c       # 夜视/补光控制
│   ├── esp_webrtc/            # 官方组件（本地克隆，已裁剪官方信令，只用 MQTT 信令）
│   ├── av_render/             # 音频渲染（I2S → ES8311）
│   ├── mqttClient/            # 主 MQTT 客户端（唯一连接，业务+信令共用）
│   ├── bles/                  # BLE 设备名/广播/配网
│   ├── wifi/                  # WiFi STA（NVS 存 SSID/密码）
│   ├── nvskv/                 # NVS 键值存储
│   ├── syncTime/              # SNTP 时间同步
│   ├── uart1/                 # UART1 与 MCU JSON 通信
│   ├── httpOta/               # HTTP OTA
│   └── camera_config/         # SC2336 传感器配置（曝光/增益/PWL）
├── managed_components/        # registry 组件（esp_capture/esp_video/esp_h264/esp_peer 等）
├── web/index.html             # 浏览器调试页（MQTT WebSocket + WebRTC）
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
| `night` | `{type, enable}` | 夜视模式开关 |
| `led` | `{type, enable}` | 补光灯开关 |
| `bye` | `{type}` | 客户端断开 |

**业务类型**（路由到 `analysis_mqtt_data`）：

| type | 载荷 | 说明 |
|------|------|------|
| `ota` | `{url}` | HTTP OTA 升级 |
| `time` | - | 返回当前时间（发到 DEBUG） |
| `wifi` / `heap` / `uptime` / `sysinfo` / `tasks` | - | 调试查询（发到 DEBUG） |
| `reset` | - | 调试重置 |
| `DeleteDevice` | - | 恢复出厂 |
| `RestartDevice` | - | 重启 |
| `timezone` | `{data}` | 设置时区 |
| `config` / `mode` / `clean` | `{...code}` | 设备控制指令 → 转发 MCU(UART1)，回 `confirm` |

### 6.2 上行消息（device/{no}/event）

| type | 说明 |
|------|------|
| `info` | 连上 broker 后立即发布（版本/型号/名称/deviceid/时区） |
| `confirm` | 指令确认回执 `{type, code, status: ok\|no}` |
| `offer` | WebRTC offer SDP（收到 join 后回） |
| `candidate` | WebRTC ICE 候选 |
| `bye` | 断开通知 |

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
| `night: true/false` | 夜视 |
| `led: true/false` | 补光灯 |

---

## 11. 交接清单

- [ ] 能编译：`idf.py build`（环境变量见 §8）
- [ ] 能烧录：esptool 完整四件套（§8）
- [ ] 设备能上线：EMQX 看到 `DDY_{MAC}` 在线，订阅 `device/{no}/cmd`
- [ ] join → 设备回 offer（日志 `Browser join received` + 消息 `{"type":"offer",...}`）
- [ ] WiFi↔WiFi P2P、4G 走 TURN 中继
- [ ] 业务：mode/clean/config 下发 → `confirm` 回执 → 后端/App 收到
