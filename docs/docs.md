# ESP_CAM_AllInOne — WebRTC 智能摄像头固件文档

> 基于 **ESP-IDF v6.0.2** + **官方 esp_webrtc / esp_capture** 的实时视频流方案。
> SC2336 摄像头 → V4L2 M2M 硬件编码 → WebRTC → 手机 App / 浏览器低延迟播放。
> 文档更新：2026-10-16（依赖升级 esp_peer 1.5.7 / esp_video 2.5.0 / esp_h264 1.4.1 + 修复回移，见 §12）
>
> ⚠️ **产品板灯光引脚定稿（2026-10-26）**：**IO28 = 红外 LED（高电平点亮，夜视自动开关）**、
> **IO29 = WS2812 ×5（白光补光，`led` 命令手动开关）**。
> 本文 §3 / §6 / §10 中出现的「补光灯 IO28（高=亮）」是 **2026-09-21 开发板的普通 GPIO 补光灯**记录，
> **产品板不得照拄**；详见根 `docs.md` §20 与 `docs/P4灯光引脚定稿_2026-10-26.md`。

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
    WR <-->|RTP/SRTP<br/>TURN relay| TURN[TURN server<br/>turn.makeiot.cn:3478<br/>device-002/device-002]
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
| 摄像头引脚 | SCCB SDA=7 SCL=8 (50kHz)。模组 CE(供电使能)=IO0 (高=使能), 无独立 RST/PWDN — 传感器挂死靠 CE 掉电重上电复位 (2026-09-21 新板; 原 IO1=RST 已弃用) |
| 音频 ES8311 | I2C 复用 7/8 (0x18), I2S MCLK=13 BCLK=12 WS=10 DIN=9 DOUT=11, 16kHz |
| 功放 NS4150B | CTRL=IO53 (pa_pin 高电平使能) |
| 串口 console | IO24/25 (烧录+日志, UART0) |
| 串口 UART1 | TX=22 RX=23 115200, 与下位机 MCU 交换 JSON |
| 补光灯 | 产品板定稿（2026-10-26）：**IO29 = WS2812 ×5**（`led` 命令开关）；**IO28 = 红外 LED**（高电平点亮，夜视自动）。早期开发板记录为「IO28 高=亮」的普通 GPIO 补光灯，产品板不适用 |
| IR-CUT | 双线脉冲驱动 (IO21=昼位/滤光片移入, IO20=夜位/滤光片移出), 120ms 脉冲后双线拉低 (线圈不能常通电) |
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
ESP_CAM_AllInOne/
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
└── build/ESP_CAM_AllInOne.bin       # 编译产物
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
| `night` | `{type, enable}` | 夜视模式开关 (补光灯 + IR-CUT 夜位 + ISP 增强) |
| `led` | `{type, enable}` | WS2812 白光补光灯开关 (**IO29** ×5；红外灯为 IO28，由 `night` 控制) |
| `ircut` | `{type, enable}` | IR-CUT 位置调试 (true=夜位) |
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
- ICE：仅 `turn:turn.makeiot.cn:3478`（makeiot 云中继，user/psw `device-002`；已移除旧 STUN —— 公网媒体一律走中继，LAN 内 host 直连不受影响）
- 收到 `bye` → 异步断开清理（防旧连接残留导致绿屏）
- 收到重复 `join` → 先断开旧连接再重建（`reconnect_task`，最多 3 轮防死循环）

### P2P / 中继策略

| 场景 | 路径 | 说明 |
|------|------|------|
| 设备 WiFi + 客户端 WiFi | **P2P 局域网直连** | 最优 |
| 设备 WiFi + 客户端公网/WiFi | P2P（host/srflx 打洞） | 依赖双方 NAT |
| 设备 WiFi + 客户端 **4G/5G** | **TURN 中继** | 运营商对称 NAT/CGNAT，打洞必失败 |

- 固件按连接路径分档码率：**局域网直连 4M / 公网 srflx 直连 2.5M / TURN 中继 1.75M**
  - 中继上限 = **TURN 服务器带宽 ÷ 2**（媒体进出各过一遍服务器网卡）：5M 出口实测
    2.10M 媒体码率即打死链路，1.75M 稳定（服务器承载 ~3.5M/5M）
  - 连接后由**弱网自适应（ABR/AIMD）**在本档位的 [目标/2, 目标] 区间内自动微调（见 §12.1 ⑦）
  - 依赖 esp_video ≥2.5.0 才会真正重配运行中的编码器（旧 2.3.0 只写字段不生效）
- App 端检测蜂窝/对称 NAT 会强制 `iceTransportPolicy=relay`（跳过打洞加速）
- 中继连接日志：`conn paired=... RELAY(TURN) bitrate=1835008`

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
Set-Location O:\Soft\ESPIDF_Project\ESP_CAM_AllInOne
python $env:IDF_PATH\tools\idf.py build
python -m esptool --chip esp32p4 -b 460800 --before default-reset --after hard-reset `
  write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m `
  0x2000 build\bootloader\bootloader.bin `
  0x10000 build\partition_table\partition-table.bin `
  0x20000 build\ota_data_initial.bin `
  0x30000 build\ESP_CAM_AllInOne.bin
```

> 产物 `build\ESP_CAM_AllInOne.bin`（约 3.15MB）。调试用 `idf.py -p COM19 monitor`。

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
9. **新 PCB 引脚变更记录（2026-09-21）**：摄像头模组供电改由 **IO0 (CE)** 控制（高=使能），
   IO1 弃用、无独立 RST —— 传感器挂死只能靠 CE 掉电重上电复位；~~补光灯 **IO28**（高=亮）~~
   → 产品板定稿（2026-10-26）：**IO28 = 红外 LED（高电平点亮）、IO29 = WS2812 ×5（`led`）**；
   IR-CUT 双线 **IO21=昼位 / IO20=夜位**（120ms 脉冲驱动，动作后两线拉低，线圈不能常通电）。
   - IR-CUT 方向反了（白天变黑白/夜里偏红）→ 交换 `night_mode.c` 的 `IRCUT_DAY_PIN`/`IRCUT_NIGHT_PIN`
   - CE 低有效的话 → 改 `media_sys.c` 的 `CAM_PWR_ON_LEVEL`
10. **全新 build/ 目录配置失败 `Missing required kconfig option after retry.`**：
   组件仓库里较新的 esp_video 元数据带依赖规则 `if: ESP_VIDEO_USE_CUSTOMIZED_ESP_H264_VERSION`，
   而本项目锁定的 esp_video 2.3.0 的 Kconfig 并未定义该符号 → 组件管理器每次解析都记入
   missed_keys → 退出码 10 → CMake 重试后仍缺失 → 配置直接失败（与业务代码无关）。
   **修复**：`main/Kconfig.projbuild` 定义同名 bool 占位（默认 n），配置即可通过。
   ⚠️ 升级 esp_video 到 2.5+（自带该符号）后必须删掉该占位，否则符号重复定义会报错。
   ✅ **2026-10-16 已升级到 esp_video 2.5.0 并删除该占位文件**（见 §12.0）。

---

## 10. 调试命令速查

| 命令 | 说明 |
|------|------|
| `RestartDevice` | 重启设备 |
| `DeleteDevice` | 恢复出厂（清 NVS） |
| `time` / `uptime` / `heap` / `sysinfo` / `tasks` | 调试查询（回 DEBUG/{id}） |
| `mode: 0/1/2` | 自动/手动/定时 |
| `clean` | 下发清洁指令（回 confirm） |
| `night: true/false` | 夜视 (补光灯 + IR-CUT + ISP) |
| `led: true/false` | WS2812 白光补光灯 (IO29 ×5) |
| `ircut: true/false` | IR-CUT 位置 (true=夜位) |

---

## 11. 交接清单

- [ ] 能编译：`idf.py build`（环境变量见 §8）
- [ ] 能烧录：esptool 完整四件套（§8）
- [ ] 设备能上线：EMQX 看到 `DDY_{MAC}` 在线，订阅 `device/{no}/cmd`
- [ ] join → 设备回 offer（日志 `Browser join received` + 消息 `{"type":"offer",...}`）
- [ ] WiFi↔WiFi P2P、4G 走 TURN 中继
- [ ] 业务：mode/clean/config 下发 → `confirm` 回执 → 后端/App 收到

---

## 12. 优化回移（2026-10-16，参考同族工程 ESP4C5_CAM 的修复记录）

同族工程 `ESP4C5_CAM` 是从本工程（原 `ESP_P4_CAT`）分叉出去的，之后在它上面做了一轮
「中继起播慢 / 播放一会儿就断 / 画面全黑 / 噪点多 / 码率一直少 17%」的完整修复。
本轮把该记录的修复**全部回移**到本工程，并**先把依赖升到与它同档**（否则一半修复是空操作）。

### 12.0 依赖升级（先决条件）

`idf.py update-dependencies` 全量升级（lock 备份：`dependencies.lock.bak-153`）：

| 组件 | 旧 → 新 |
|---|---|
| esp_peer | 1.5.3 → **1.5.7**（1.5.4+ 才有 `ESP_PEER_STATE_VIDEO_PLI_RECEIVED`） |
| esp_video | 2.3.0 → **2.5.0**（2.4.0 起才支持"运行中改编码参数"与"设置/读取 H.264 帧率"） |
| esp_h264 | 1.3.0 → **1.4.1** |
| esp_cam_sensor | 2.3.0 → **2.6.0**；esp_ipa 2.2.0 → **2.4.0**；esp-sr 2.4.7 → **2.6.0**；esp_video_codec 0.5.5 → **0.5.7**；esp_wifi_remote 1.6.3 → **1.6.5**；dl_fft 0.6.0 → **0.8.0**；esp-dl **3.3.13** |

两个**必须**的配套动作：

1. **`main/idf_component.yml` 里把 `esp_hosted` 钉死为 `==2.12.6`**（升级前后同一个版本）。两个原因：
   - 全量升级会把它带到 **3.0.9**，而 3.0 改了 Hosted BT 的 Kconfig ——
     `host/CMakeLists.txt` 直接报 `Hosted BT Kconfig changed in 3.0` 并中断配置。
     本工程用 BLE 配网，不能跟到 3.x（`esp_wifi_remote` 只要求 `>=2.11`，所以必须在项目清单里显式钉住）。
   - 板载 C5 的从机固件（`build_slave/network_adapter.bin`）**只能用 USB 单独烧录、不经过 OTA**，
     2.12.6 就是该从机固件对应的版本。主机库若先跑到 2.12.13，可能与已烧录的从机协议不匹配
     → WiFi 直接起不来（而现场无法立刻重烧）。**要升级此组件，请先重编+重烧从机**：
     `idf.py -C managed_components/espressif__esp_hosted/slave/ -B build_slave set-target esp32c5 build flash`。
2. **删除 `main/Kconfig.projbuild`**（§9 第 10 条）：那是为 esp_video 2.3.0 缺符号准备的占位，
   esp_video 2.5.0 的 Kconfig 已自带 `ESP_VIDEO_USE_CUSTOMIZED_ESP_H264_VERSION`，留着会符号重复。

同时把 `esp_peer`/`esp_video`/`esp_cam_sensor`/`esp_wifi_remote` 的清单下限提到实际使用版本
（代码用到了新枚举/新命令，必须显式声明下限，否则换台机器会解析回旧版本）。

### 12.1 已回移的修复

| # | 改动 | 位置 |
|---|------|------|
| ① | `M2M_MAX_QP` **36 → 48**：上限即码控的调节余量。36 太低时 1080p 物理上压不进 1Mbps 预算 → 码控无从下手 → 超发数倍 → M2M 队列塞满整帧丢（参考链断）+ Wi-Fi TX 流控风暴（实测超发 7 倍、中继只剩 8fps） | `components/esp_webrtc/src/v4l2_m2m.h` |
| ② | **编码器帧率用 `VIDIOC_S_PARM` 独立声明为 25fps**（必须在 STREAMON 前，编码器一启动设备就拒绝改帧率）。硬件码控的每帧预算 = `BITRATE / fps`，不声明就按设备默认 30fps 分预算，而实际只投递 25fps → **只花掉 83% 的比特预算**（实测帧体积 ≈ `BITRATE/30/8`，这就是记录里的「码率一直少 17%」） | `components/esp_webrtc/src/v4l2_m2m.c` |
| ③ | `M2M_I_PERIOD` **30 → 50（GOP 2s）**：帧率能独立声明后，GOP 就可以拉长换压缩效率（I 帧开销 3.6% → ~2.3%）；丢包恢复不依赖 GOP（靠按需强制 IDR） | `components/esp_webrtc/src/v4l2_m2m.h` |
| ④ | 关键帧请求统一入口 `m2m_request_idr()`：防重入 + **全局限频 1s**（`KEYFRAME_REQ_MIN_MS`）；`FORCE_IDR_MS` **60 → 100ms**（覆盖 2~3 帧，弱网丢 1 个 IDR 仍能出图）；删除分散的 `s_force_cooldown` 与 esp_webrtc 侧的 1s 静态计时器（避免两套计时器互相打架） | `components/esp_webrtc/src/v4l2_m2m.c`、`esp_webrtc.c` |
| ⑤ | `fast_start` 不再切 `MAX_QP`（esp_video ≥2.5.0 编码器启动后**拒绝**改 QP，只打警告；该动作本就是空操作） | `components/esp_webrtc/src/v4l2_m2m.c` |
| ⑥ | `pc_on_state()` 只把 **0~8（连接生命周期）** 写进 `peer_state`，并单独拦下 `ESP_PEER_STATE_VIDEO_PLI_RECEIVED(17)`（PLI = "对端要关键帧"的请求动作，不是连接状态）。原来 9~16 都会被写成 `peer_state` → 覆盖掉 `CONNECTED(7)` → **发帧闸门永久关闭**（打 3 帧就静默）；PLI 更狠：浏览器每 200ms 喊一次 → 状态被永久钉在 17 → 死锁 | `components/esp_webrtc/src/esp_webrtc.c` |
| ⑦ | **弱网自适应降码率（ABR/AIMD）**：不做 REMB/TWCC，只用客观计数 —— `udp_tx_enobufs()`（新增，在 `udp_hook.c` 统计 ENOBUFS 重试）与 `v4l2_m2m_get_stats().drop_active`（有观看者时因队列/池满丢的帧）。任一增量 ≥5/5s → **×3/4 快降**；连续 6 个干净窗口（30s）→ **×5/4 慢升**；区间 = [应用层目标/2, 目标]，硬底 600kbps；连接后 10s 暖机内不动。日志 `ABR armed / ABR down / ABR probe up`（`VID` 统计行追加 `abr=当前/上限`） | `components/esp_webrtc/src/esp_webrtc.c`、`udp_hook.c`、`udp_hook.h`、`v4l2_m2m.c/.h` |
| ⑧ | `udp_hook.c` RTP 平滑的跨线程 static 改 `_Atomic` + 等待上限兜底：32 位内核上 64 位读会被撕裂，`wait` 变成几十亿 us → `esp_rom_delay_us` 忙等 ~4295 秒 → 线程卡死 | `components/esp_webrtc/src/udp_hook.c` |
| ⑨ | m2m 拆除竞态加固：喂帧任务存活标志 + `stop()` 先 STREAMOFF 再等喂帧任务退出（≤500ms）后才 munmap/close；`cap_buf`/`enc_buf` NULL 保护（否则 `msync null pointer` + `QBUF ENOMEM/EINVAL` 刷屏） | `components/esp_webrtc/src/v4l2_m2m.c` |
| ⑩ | 码率分档（现在**真正生效**，esp_video ≥2.5.0 的 `esp_h264_enc_set_bitrate` 会重配运行中的编码器）：`LAN_BITRATE` **4M** / `VIDEO_BITRATE` **2.5M** / `RELAY_BITRATE` **1.75M**；`M2M_BITRATE` 恢复为 2M（仅启动预置值） | `components/webrtc_app/src/webrtc_app.c`、`components/esp_webrtc/src/v4l2_m2m.h` |
| ⑪ | **配网双启动竞态**：`activate` 的兜底判据 `!mqtt_client_is_connected()` → `!app_services_started`（activate 常在 GOT_IP 刚触发时到达，此时 MQTT 还在连接中 → 被误判 → 二次启动 → 编码管线损坏）；`webrtc_app_start` 增加 `s_app_busy` 启动中标志（`s_webrtc` 要等任务内 `esp_webrtc_open` 才置位，期间并发调用会被放行） | `main/msg_handler.c`、`components/webrtc_app/src/webrtc_app.c` |
| ⑫ | **OTA 接线**：`init_ota()` 全项目从未调用 → `start_ota_update_with_url()` 因 `user_callback == NULL` 直接返回 `INVALID_STATE`，**OTA 指令 100% 启动失败**。新增 `start_ota_process()`（幂等 init + 启动 + 检查返回值）、`ota_status_cb`（DEBUG/{id} 上报进度）、`ota_stop` 指令分支 | `main/event_handler.c`、`main/msg_handler.c`、`main/config.h` |
| ⑬ | 页面健壮性：MQTT 库**本地优先**（`web/vendor/mqtt.min.js`，缺失才回退 unpkg —— 否则无外网时整页不可用）；`disconnected` 给 **8s 宽限**（Chrome 的 disconnected 是可自愈临时态，立刻重连会把抖动放大成每 5s 一次的重连循环）、`failed` 仍 3s；MQTT 掉线时状态栏明确提示"MQTT 已断开"（区分「MQTT 断了」与「WebRTC 抖动」） | `web/index.html` |
| ⑭ | 本地页面服务改为 VS Code 任务「起网页 (8000)」（`isBackground`，cwd=`web`，绑 `0.0.0.0` 才能手机/局域网访问） | `.vscode/tasks.json` |
| ⑮ | **BYE 分支不自愈（真实缺陷）**：收到 BYE 时置 `pause` 停掉 `esp_peer_main_loop`，而恢复动作原本写在 `no_auto_reconnect == false` 分支内 —— 本工程是 `true`，于是 BYE 之后 `pc_task` 永久卡在 `WAIT_FOR_BITS(PC_RESUME_BIT)`、会话彻底停摆。已把恢复改为**无条件**执行（浏览器关闭/刷新会经 MQTT LWT 发 `bye`，这条随时会咬人） | `components/esp_webrtc/src/esp_webrtc.c` |
| ⑯ | 页面 MQTT 重连后清理陈旧 `pc`（否则新 offer 到达时复用已 `closed/failed` 的 pc → 永远连不上；现象是"画面突然黑、状态停在连接抖动、设备侧却完全正常"） | `web/index.html` |

### 12.2 有意保持不动（与记录不同）

| 项 | 记录做法 | 本工程的处理 |
|---|---|---|
| `agent_recv_timeout` | 300 → 100 | **2026-10-16 逐档实测 8000 → 2000 → 500 → 100**（新增 [RX]/[FWD] 打点）：`esp_peer_send_msg(answer)` 被 agent 收尾期同步阻塞 ≈ 本值（7848ms → 1929ms → 350ms → 70ms），“点连接→出图”中继 **13s → 4~5s**（剩余 = relay 提名 ~2.3s + DTLS ~1.1s，库行为）；100 即库默认档，多轮实测稳定。若出现误判断开/重连循环回调 500 |
| `ice_use_lite_mode` | 保持 true | **保持 true**（记录实测改成 false 会让中继 45s 完全连不上） |
| MQTT 默认地址 / TURN 地址 / OTA 产品名 | 改成域名 / `turn.makeiot.cn` / `SmartCamera` | **TURN 已切换 `turn.makeiot.cn`（user/psw `device-002`；relay 判定改为运行时解析域名比对）**；MQTT 地址与 OTA 产品名保持本工程现状（属部署配置；OTA 产品名还须与服务器注册名一致，需要时改 `mqttClient.h` / `httpOta.h` 各一处常量即可） |

### 12.3 验收要点（升级后需回归）

- [ ] `M2M: enc fps declared = 25/1 fps` —— 看不到说明 `VIDIOC_S_PARM` 没生效（码率会少 17%）
- [ ] `M2M: fast_start OFF (I_PERIOD=50)` —— GOP 2s 已下发
- [ ] `VID` 统计行 `size/帧 ≈ BITRATE/25/8`：中继 1.75M → **~8.9KB/帧**；局域网 4M → ~20.5KB/帧。
      ⚠️ 若量到 `≈ BITRATE/30/8`（中继 ~7.3KB/帧）说明帧率没声明成功，码率只有目标的 83%
- [ ] `PeerConnectionState: 17` 可以出现但**不刷屏**；不应出现 `fast_start timeout`
- [ ] ABR 在动：`ABR armed: ceiling=... floor=...` 应随连接出现；被挤压时出现 `ABR down ->`，
      之后 `ABR probe up` 爬回。**`enobufs`/丢帧很大而 `abr` 不动 ⇒ 控制环没跑**
- [ ] `WiFi TX 流控` / `enobufs` 稳定期应为 0
- [ ] 测试时**只开一个页面**（多页面抢同一房间号会互相踢掉，表现成"播放一会儿就断"，不是固件问题）
- [ ] 配网（App 添加设备）后应只有**一份** `Media system built` / `feeder task enter`，
      且出现 `activate: 服务已由 GOT_IP 启动, 跳过重复启动`，无 msync/QBUF 报错刷屏
- [ ] OTA：`{"type":"ota","url":"..."}` 能真正开始下载（旧版本 100% 失败）；
      `{"type":"ota_stop"}` 可中止；进度上报到 `DEBUG/{device_id}`
- [ ] **刷新/关闭再打开页面后能重新出图**（BYE 自愈，§12.1 ⑮）：设备日志应见 `Received BYE` 后
      再次 `Browser join received` → `start_stream`；不应出现"页面一直 connecting、设备毫无反应"
- [ ] 局域网/中继各连续 ≥60s：25fps、丢包 0%、解码率 ≥99%

### 12.4 其余记录条目的落地情况（逐条对齐，无遗漏）

| 记录条目 | 本工程处理 |
|---|---|
| **§9.2 BYE 分支不自愈（真实缺陷）** | ✅ **本轮已修**：`signal_new_msg()` 收到 BYE 时把 `pause` 置起停掉 `esp_peer_main_loop`，而恢复（`pause=false` + `SET_WAIT_BITS(PC_RESUME_BIT)`）原本写在 `if (no_auto_reconnect == false)` **分支内** —— 本工程是 `no_auto_reconnect = true`，一旦收到 BYE `pc_task` 就永久卡在 `WAIT_FOR_BITS(PC_RESUME_BIT)`，会话彻底停摆。已把恢复动作**无条件**执行（重连仍只在 `no_auto_reconnect == false` 时才做）。⚠️ 浏览器关闭/刷新会经 MQTT LWT 发 `bye`，所以这条随时会被触发 |
| **§9.5 页面 MQTT 掉线后不恢复 + 状态栏藏真因** | ✅ **本轮已修**：① `close` 时状态栏明确提示「MQTT 已断开, 自动重连中...」（区分「MQTT 断了」与「WebRTC 抖动」）；② 主动断开用 `userDisconnect` 标记，避免被 `close` 覆盖状态；③ MQTT 重连成功（`connect`）后，若 `pc` 已是 `closed/failed` 则先拆掉再重新 join（否则新 offer 到达时会复用旧 pc，永远连不上）。重连本身由 mqtt.js 的 `reconnectPeriod: 3000` 退避承担 |
| **§9.1 多观看者的处理不友好** | ⚠️ **有意未做**：设备侧无法区分「同一用户刷新页面」与「第二个观看者」——两者都只是 `join`，贸然拒绝会破坏正常的刷新/重连流程。当前行为是**后到者胜**（旧连接被拆），配合 §12.3「测试时只开一个页面」的约定。若将来要做，需要 App 侧带唯一 viewer id 才能安全区分 |
| **§9.3 中继建连仍 ~4s** | ⚠️ 已知限制，**无应用层旋钮**：瓶颈在闭源 `libpeer_default.a` 对 relay 型远端候选的提名调度（同 agent 下 srflx 远端 190ms vs relay 远端 2439ms；已用纯 TURN 报文证明服务器侧 CreatePermission/ChannelBind 只需 13~15ms） |
| **§9.4 REMB / TWCC 未启用** | 📋 待办：esp_peer ≥1.5.5 已支持（`esp_peer_default_twcc_cfg_t.enable` + `on_remb` 回调）。当前 ABR（§12.1 ⑦）已能覆盖「被挤压就降档保命」；**若启用自适应，必须让它有权主动降码率**，否则中继链路（余量只有 ~1.75~2.0Mbps）会更糟 |
| **§4.2 `?transport=tcp` 兜底注释是错的** | ✅ **本工程不存在该误导注释**（全仓 grep `transport=tcp` 无命中），页面只有 `p2p` / `relay` 两种模式。**结论留档**：实测改 `?transport=tcp` 后中继完全连不上（一直 `connecting -> failed`、0 帧解码），**请勿再试** |
| **§7 / §14.5 暗光噪点（收益最高的画质手段）** | 📋 待办，**需现场量化后再动**：噪点在时间上随机，P 帧预测不掉 → 每个 P 帧都要花大量比特去"描"噪点，这才是吃掉动态画面预算的真凶（实测 I:P 帧体积比只有 ~1.2×，行业常态是 4~8×）。可调旋钮已定位在 `components/camera_config/sc2336_custom.json`：`sharpen[i].param.m_coeff`（gain 1 / 8 / 12 = **1.525 / 1.425 / 1.325**，越高增益档越该调低）与 `luma_adjust.target`（=**90**，调低可换更干净的暗部）。⚠️ 开补光灯（`led: true`）的收益远大于调参 |
| **§6 多页面抢同一房间号＝假故障** | ✅ 已写入 §12.3 验收；另注：密集重连后设备可能「卡在应答旧会话」（新页面一直 `connecting`，而设备每 ~2.7s 应答一个陈旧对端）→ **先复位/断电重启再判断，别当新 bug 查** |
| **§15.6 环境是时变变量** | ⚠️ 同一天同一档位，一小时前 `enobufs=0`/流控 0，一小时后 `enobufs=250`/流控 238 次。⇒ 任何「某档位稳不稳」的结论**必须标注测量时刻与当时环境**，不要跨时段直接比较 |
| **§17.1 `createAndRunTask` 会挂起 30 分钟** | ⚠️ 工具坑：本工程已有 `.vscode/tasks.json`，该工具在「往已有文件加任务」时会等一个无人应答的 UI 确认 → 挂死 1800s，且事后核对是**空操作**。**正确做法：直接编辑 `.vscode/tasks.json`，再用 `runTask` 启动**；工具超时后要先核对实际效果，不要假设它成功 |
| **§11 复现/验收清单** | ✅ 已整理进 §12.3（并补上本工程的 `M2M: enc fps declared` 判据） |

### 12.5 排查时**别再重复试**的假设（记录中已被实测证伪）

| 假设 | 实验 | 结果 |
|---|---|---|
| 编码器锁死 / 硬件坏了 | 断电重启、看 `zombieReset` | ❌ 全新启动一样，`zombieReset=0`（真因是 PLI 状态污染，见 §12.1 ⑥） |
| TURN 服务器有问题 | 浏览器↔浏览器强制 `relay` 走同一台 TURN | ❌ 连续 72s 完全稳定（服务器无辜） |
| 换 TURN over TCP 能救 | 改 `?transport=tcp` | ❌ 完全连不上 |
| 换一台 TURN 服务器能救 | 自建规范 TURN（401/Long-Term Credential/Allocate/Refresh/CreatePermission/ChannelBind/…），先自检 Chrome 走它 36s 稳定 | ❌ 设备仍会停（周期 6s → 15s）⇒ 与服务器无关 |
| 是页面残留状态 | 完整重载（全新 JS 上下文） | ❌ 一样 |
| 噪点把码率顶爆 | 1:1 裁切测像素级噪点 + 实测帧体积 | ❌ `noiseHf 0.41` 不极端；帧体积稳定在预算内 |
| `ice_use_lite_mode=false` 更好 | 按 esp_peer v1.5.6 "no need to set" 改成 false | ❌ 中继 **45s 完全连不上**，比 true 差得多 → **保持 true** |
| `agent_recv_timeout=100` 能治断流 | 改 100 实测 | ❌ 断流照旧（真因是多页面互踢，见 §12.4）→ 本工程仍取 8000（后于 2026-10-16 为建连提速改为 2000，见 §12.2 对应行） |
| 「设备所在网络的上行」是中继天花板 | `curl` 测办公网上行 | ❌ 实测 **27.9 Mbps**，远高于 1.75 Mbps；真因是 **TURN 服务器带宽 ÷ 2**（媒体进出各过一次网卡） |

---

## 13. 第二轮代码审查（2026-10-16 下半场）：自主发现并修复的缺陷

§12 是「照着记录逐条对齐」，本节是**自己通读代码找出来的问题**（记录里没有的）。
每条都给出了触发条件、后果与修法。

### 13.1 【真缺陷】发送池"先入队后占位"→ 池块永久泄漏（帧率崩 + 误触 ABR）

**位置**：`components/esp_webrtc/src/v4l2_m2m.c` 喂帧任务 `m2m_feed_one()`

**原逻辑**：记忆 `s_send_use[free_block]` 的意图是「这块被队列或发送任务持有」，但代码是
**先 `m2m_frame_push()`（帧对发送任务可见）再置 `use=true`**：

```c
memcpy(...);                                   // 填数据
if (m2m_frame_push(...) == 0) {                // ← 帧此刻已可被发送任务取走
    s_send_use[free_block] = true;             // ← 才标记占用
```

**竞态**：发送任务可以在 push 与置位之间取走该帧、发送、`put_frame()`（把 `use` 置 false），
随后喂帧任务又把它置 `true` → **该块被永久标为"占用"，而队列里已无任何帧引用它**。

**后果**：`M2M_SEND_BUF` 只有 **3** 块。泄漏 3 块后每帧都走 `free_block < 0`
→ 全部丢帧 → 帧率崩；且丢帧计数会让本轮新增的 ABR 把"自己的池泄漏"当成链路压力
→ **持续降码率**。5s 自愈会重置池，于是表现为周期性剧烈掉帧（很难查：看起来像网络问题）。

**修法**：改成**先占位、再入队**，入队失败（队列满）立即归还：

```c
bool claimed = false;
if (mutex take) { s_send_use[free_block] = true; give; claimed = true; }   // 先占用
if (claimed && m2m_frame_push(...) == 0) { s_last_push_ok = now; }         // 再入队
else {
    if (claimed) { restore s_send_use[free_block] = false; }               // 归还
    drop count + m2m_request_idr(claimed ? "queue full dropped" : "send pool claim timeout");
}
```

### 13.2 【真缺陷】ABR 跨会话残留 → 升档后一次受压就"骤降"

**位置**：`components/esp_webrtc/src/esp_webrtc.c`（本轮自己新写的 ABR）

**问题**：`s_ab_cur` / `s_ab_ceiling` 只在「上限变化」时才重置。断开再连到**同一档位**
（很常见：浏览器刷新、格网抖动重连）时上限不变 → 不重置 → `s_ab_cur` 仍是上个会话末
被降档后的低值；而上层 `esp_webrtc_set_video_bitrate()` 已按路径把编码器改回高档。
此时一旦出现压力，代码从**旧低值**再 ×3/4 → 与当前档位完全不匹配的骤降
（例：上会话末 1.3M、本会话目标 4M → 一受压直接掉到 ~0.97M，画面突然糊）。

**修法**：`pc_on_state(CONNECTED)` 时调 `abr_note_new_session()`（置 `s_ab_ceiling = 0`），
强制下一个 5s 窗口**重新武装**：重新应用目标码率 + 清零窗口计数 + 重算 10s 暖机。

### 13.3 【真缺陷】OTA 重试计数被清零 → **无限重试**

**位置**：`components/httpOta/httpOta.c` `ota_task()` 的失败重试分支

**问题**：失败后它调用公开的 `start_ota_update_with_url()` 重启任务，而该函数的职责之一是
`ota_ctx.retry_count = 0` → **重试计数每次都被清零** → `retry_count < MAX_OTA_RETRY`
永远成立 → **无限重试**（每 5/10/15s 一次），`MAX_OTA_RETRY` 形同虚设；
错误 URL / 弱网下设备会永远在"下载-失败-重试"里打转，永远不会走到"重试满 N 次放弃"。

**修法**：把启动逻辑抽成内部 `ota_spawn(url, reset_retry)`，公开 API =
`ota_spawn(url, true)`，重试路径 = `ota_spawn(url, false)`（保留计数，重试 3 次后放弃）。
顺带修掉自拷贝：重试时传的就是 `ota_ctx.ota_url` 自身，原 `strncpy(dst, src)` 是
**重叠拷贝（未定义行为）**，现在同指针时跳过。

> ⚠️ 这条属于「§12.1 ⑫ 把 OTA 接线接通后才真正可达」的潜伏缺陷 —— 在接线之前
> OTA 100% 启动失败，所以谁也没机会踩到它。

### 13.4 【真缺陷】`ota_stop` 强杀任务 → 内存泄漏 + 分区句柄半开

**位置**：`components/httpOta/httpOta.c` `stop_ota_update()`

**问题**：原实现 `vTaskDelete(ota_ctx.task_handle)` 直接强杀 OTA 任务。而该任务此刻可能正卡在
`esp_http_client_read` / `esp_ota_write` 里，并持有：HTTP 客户端、8KB 下载缓冲、
**OTA 写入句柄**（`esp_ota_begin` 返回）。强杀 = 这些资源全部泄漏，且分区处于"写入中"
状态未收尾（下次 OTA 可能冲突）。

**修法**：改为**协作式取消**（本轮新增）：
- 新增 `static volatile bool s_ota_cancel`；`stop_ota_update()` 只置标志（不杀任务，不阻塞）。
- `http_event_handler` 的 `HTTP_EVENT_ON_DATA` 里发现取消就 `return ESP_FAIL` ——
  这一个点同时覆盖 **HTTP 与 HTTPS 两条路径**（都会中止本次传输）。
- `perform_http_ota()` 下载循环每次迭代也检查一次，退出后 `esp_ota_abort()` 释放写入句柄
  （已写入内容会被下次 `esp_ota_begin` 擦除），直接返回错误，不写剩余缓冲、不切分区。
- `ota_task()` 失败分支增加 `|| s_ota_cancel`：**取消不重试**，上报「更新已取消」。
- `ota_spawn()` 每次启动清零标志。

> ⚠️ 取消若发生在一次 HTTP 读阻塞中，最长需等客户端 `timeout_ms`（30s）才生效 —— 已在代码注释与
> MQTT 侧说明；设备侧 `ota_in_progress` 仍会立即复位，可重新下发 ota。

### 13.5 【次要】BYE 回调与 pc_close 无锁竞争 → 可能踩空指针（本轮自己加宽了窗口）

**位置**：`components/esp_webrtc/src/esp_webrtc.c` `signal_new_msg()` BYE 分支

**背景**：§12.1 ⑮ 我把"恢复主循环"改为**无条件**执行（修掉 `no_auto_reconnect=true` 下
BYE 后彻底停摆的真缺陷）。但该回调运行在 **MQTT 任务**，而 `bye_task`/`reconnect_task`
里的 `pc_close()` 会把 `rtc->pc` 关闭并置 NULL、`running=false`、`wait_event` 置 NULL。
原先的恢复动作只在 `no_auto_reconnect == false` 分支里，我改成无条件后就**扩大了**
"用 NULL/已释放资源"的窗口（`esp_peer_disconnect(NULL)`、`SET_WAIT_BITS` 用
NULL event group 都会崩）。

**修法**（本轮）：整体判据收紧为 `if (rtc->running && rtc->pc && rtc->wait_event)`，
并在注释里明确标注**仍存在极窄的无锁窗口**属已知限制（要彻底消除需在此处加锁，
但那会让 MQTT 任务在重连期间被阻塞数秒，代价更大）。

### 13.6 【次要】其他

| 改动 | 说明 |
|---|---|
| 视频发送补 `rtc->pc` 判空 | 音频路径本就有 `rtc->pc &&` 保护，视频路径只判了 `peer_state`（而 `pc_close()` 不会顺手复位 `peer_state`）→ 补齐，消除不对称 |
| `update_state()` 的 `strncpy` 补 NUL | `status_msg[64]` / `error_msg[128]` 截断时可能不带 `\0`（当前所有消息都很短，属潜在问题）→ 显式补终止符 |
| `mqtt_signal.c` `free(json)` → `cJSON_free(json)` | `cJSON_PrintUnformatted` 的配对释放函数是 `cJSON_free`（与全局 hook 一致）；用裸 `free` 在默认配置下等价、但换 hook 就会错配 |
| 页面删除 `if (false) { joinTimer = setInterval(...) }` | 明显是调试遗留的死代码，会误导后续维护者以为有第二套 join 重发 |

### 13.7 审查过、**确认无需改**的（留痕避免后人重复怀疑）

| 疑点 | 结论 |
|---|---|
| `webrtc_app_stop()` → `esp_webrtc_close()` → 信令 stop 与 MQTT 回调释放 `s_sig` 的竞态 | `webrtc_app_stop()` **全工程无一处调用**（grep 确认）→ 竞态不可达；`media_sys_deinit()` 同理 |
| `wifi.c` / `syncTime.c` 的 `strncpy(x, src, sizeof(x)-1)` | 每处**紧跟着显式 `[sizeof-1] = '\0'`**，且目标结构体为 `{0}`/字面量初始化 → 安全 |
| `httpOta.c` `content_length` 除零 | 已有 `if (content_length <= 0) return ESP_FAIL` 前置校验；结尾那处也用了三元保护 → 安全 |
| `httpOta.c` `strcpy(status_msg, "就绪")` | 源为 6 字节字面量、目标 64 字节 → 安全（不动，避免无意义改动） |
| `debug_api.c` / `mqttClient.c` 的 NULL 处理 | `mqtt_client_publish_async` 显式 `!topic \|\| !data` 返回 false；`cJSON_free(NULL)` 合法 → 安全 |
| `esp_peer` `udp_socket_t` 布局（`udp_hook.c` 手抄结构体） | 与 1.5.7 源码逐字段比对一致、weak 属性与 `-200` 语义未变 → 强符号覆盖仍安全 |
| BLE ACK 只有**单槽** `s_pending`（后一条可确认消息会覆盖前一条的重试登记） | 实际影响很小：两条可确认消息（`wifi_status` → `provision_result`）是**因果相邻**的，收到后者即证明前者已送达 → 保持现状（改成队列属协议层改动，收益低） |
| `s_ever_connected` / `s_room` 等只写不读的变量 | 编译无警告（非 static 局部），保留不影响正确性；属可清理项，未动 |

### 13.8 本轮验收要点（在 §12.3 基础上增补）

- [ ] 长时间播放（≥10 分钟）**不出现周期性剧烈掉帧**（§13.1 池泄漏的症状；`VID` 统计里
      若长时间反复出现 `send pool full dropped` 即为泄漏复发）
- [ ] `ABR armed: ceiling=...` 应在**每次连接建立时**出现（§13.2 重新武装）；不应出现
      "高档位目标下 `ABR down` 到远低于下限"的骤降
- [ ] OTA 用**错误 URL** 触发：应重试 **3 次后放弃**（日志 `准备重试 (3/3)` 之后是
      `OTA 更新失败: ... (重试 3 次)`），**不再无限重试**（§13.3）
- [ ] OTA 进行中发 `{"type":"ota_stop"}`：日志 `请求停止 OTA 更新 (协作式取消)` →
      `OTA 取消中, 中止数据传输` → `OTA 取消: esp_ota_abort` → `更新已取消`（§13.4），
      之后可再次下发 `ota` 正常启动
- [ ] 反复刷新页面 / 拔插网络后仍能出图（BYE 自愈 + §13.5 判空保护）

---

## 14. 第三轮：把"留档未修"的清掉（2026-10-16 收尾）

§12.4 / §13.7 里标为「有意未做 / 待办 / 无需改」的条目，本轮逐条重新判定：**能安全落地的都做了**，
剩下的是**确实不该动**的（附数据/理由，避免后人再来回折腾）。

### 14.1 本轮修掉的

| # | 项目 | 问题与修法 |
|---|---|---|
| ① | **重复订阅同一主题** | `main/event_handler.c`（`device/{device_id}/cmd`）与 `components/webrtc_app/mqtt_signal.c`（`device/{room}/cmd`，两者内容相同）**各订阅了一次**。MQTT 3.1.1 下这是"重叠订阅"，是否重复投递由 broker 决定（EMQX 依版本/配置而异）；**一旦重复投递，`join`/`answer`/`candidate` 会被处理两次** → 多触发一轮 reconnect、重复协商，与多客户端互踢叠加时极难定位。修法：在 [mqttClient.c](o:/Soft/ESPIDF_Project/ESP_CAM_AllInOne/components/mqttClient/mqttClient.c) 增加**订阅幂等化**（记录本次连接已订阅的主题，重复订阅直接跳过；`CONNECTED`/`DISCONNECTED`/`unsubscribe` 时同步维护） |
| ② | **BLE ACK 只有单槽**（§13.7 曾判"影响小、保持现状"） | 单槽下相邻两条可确认消息会**互相覆盖重发登记**，前一条丢了就永不重发。配网成功时正好是 `wifi_status(connected)` 紧跟 `provision_result(success)` 两条。改为 **4 槽**（各槽独立 2s/3 次重发，槽满淘汰最旧）→ [msg_handler.c](o:/Soft/ESPIDF_Project/ESP_CAM_AllInOne/main/msg_handler.c) |
| ③ | **只写不读的变量** | `webrtc_app.c` 的 `s_room`（仅被赋值、从未读取）与 `s_ever_connected`（注释称"用于区分首次/重连"但从未使用）→ 删除。留着会让维护者以为存在"重连分支"逻辑 |
| ④ | **配网扫描的数组越界隐患** | `WIFI_EVENT_SCAN_DONE` 里直接 `s_scan_chans[s_scan_idx]`。虽然"全部信道启动失败 → 收尾"路径正常不会再来事件，但迟到事件 + 索引已到 `SCAN_CHAN_COUNT` 就是**越界读**。加显式边界检查 → [wifi.c](o:/Soft/ESPIDF_Project/ESP_CAM_AllInOne/components/wifi/wifi.c) |
| ⑤ | **§9.1 多观看者"静默失败"→ 可自诊断** | 设备侧**确实无法**区分"同一用户刷新页面"与"第二个观看者"（两者都只是 `join`），所以记录建议的"明确拒绝"没法安全实现（会把正常刷新也拒掉）。改为**页面侧安全版本**：统计 3 分钟内"连上又掉线"的次数，≥3 次就在状态栏直接写出真因（「同一房间号可能有多个观看者在互相踢掉对方，请只保留一个页面后刷新」）。仍**不改任何协议**，旧页面不受影响 → [index.html](o:/Soft/ESPIDF_Project/ESP_CAM_AllInOne/web/index.html) |

### 14.2 数据核实后确认**不该动**的（推翻"待办"结论）

| 项目 | 核实过程与结论 |
|---|---|
| **§7 / §14.5 暗光噪点：调 ISP tuning** | 记录把它列为"收益最高的待办"。本轮把 [sc2336_custom.json](o:/Soft/ESPIDF_Project/ESP_CAM_AllInOne/components/camera_config/sc2336_custom.json) 的 sharpen 全表拉出来核对，结论是**本工程的 tuning 已经是逐级递减的正确形态，没有可改的余地**：<br>· gain 1 → 矩阵 `1 2 1 / 2 1 2 / 1 2 1`，`m_coeff 1.525`（亮场景：强锐化）<br>· gain 8 → 全 2 环，`1.425`<br>· gain 12 → 全 1，`1.325`<br>· **gain 65（暗光）→ 全 1 矩阵，`m_coeff 1.225`（四档里最弱）**<br>即"增益越高、锐化越轻"已经做对了。记录里那句"高增益档用全 1 矩阵 + m_coeff 1.225 放大噪点"，描述的正是**最弱的那一档**；真正把噪声顶上来的是 **AGC 把增益推到 65**（=没有光），而记录自己的实测解法是**开补光灯**（`meanLuma 76.7 → 195`，噪点基本消失）。<br>剩下唯一能动的 `luma_adjust.target`（=90）降低会**整体压暗画面**，属产品取舍，不该在无客观标准时盲改。⇒ **维持不动**，并把这段数据留在文档里 |
| **§9.3 中继建连 ~4s** | 瓶颈在闭源 `libpeer_default.a` 对 relay 型远端候选的提名调度（同 agent 下 srflx 远端 190ms vs relay 远端 2439ms），**应用层无旋钮** → 只能等官方库 |
| **§9.4 REMB / TWCC** | 仍**不启用**：ABR（§12.1 ⑦）已覆盖"被挤压就降档保命"；TWCC 需显式 `enable` 且要配套的带宽估计消费者，盲开只增加 RTCP 开销与行为不确定性。**启用时的约束已写进文档**：必须让它有权主动降码率（中继余量只有 ~1.75~2.0 Mbps） |
| **§13.5 残余的极窄竞态** | 已加 `running/pc/wait_event` 判空。**本轮进一步查明该路径在本工程是死代码**：浏览器的 `bye` 是经 MQTT 以 `CUSTOMIZED("bye")` 投递的（`mqtt_signal.c` 只构造 SDP/CANDIDATE/CUSTOMIZED，**从不产生 `ESP_PEER_SIGNALING_MSG_BYE`**），而 `CUSTOMIZED` 走的是 `on_custom_data` → `bye_task`，**那条路径持有 `s_peer_mutex`、与 `pc_close` 天然串行**。⇒ 加锁消除残余窗口**不值当**（代价是 MQTT 任务在重连期间被阻塞数秒，而收益为零）；判空保护保留作防御 |
| **部署常量**（MQTT 域名 / `turn.makeiot.cn` / OTA 产品名 `SmartCamera`） | 属现场配置且 OTA 名必须与服务器注册名一致，盲目改会让"无 url 的 ota 指令"下载 404。**TURN 已按部署切换为 `turn.makeiot.cn`（user/psw `device-002`）**；MQTT 地址与 OTA 产品名保持本工程现状 |

### 14.3 本轮验收要点

- [ ] 设备日志里 `Subscribed to topic: device/xxx/cmd` **只出现一次**，重复的那次应打印
      `Skip duplicate subscribe (same session): device/xxx/cmd`（两者并存 = 幂等化生效；
      若看到两条 `Subscribed to topic` 说明没生效，并应警惕 join/answer 被重复处理）
- [ ] 配网过程中同时出现 `wifi_status` 与 `provision_result` 时，两条各自的 ACK 都能被确认
      （日志可见 `ACK 确认 seq=N`；若某条丢包应有 `ACK 重发 seq=N (1/3)`）
- [ ] 配网扫描日志正常走完 2.4G+5G 全信道，无 `扫描索引已越界` 警告
- [ ] 故意开**两个**页面连同一房间号：状态栏应在 3 次"连上又掉"后明确提示「可能有多个观看者…」
      （而不是一直显示"连接抖动"让人以为设备坏了）

---

## 15. 第四轮：外设/收包路径审查（2026-10-16 晚）

前几轮集中在中继/编码/OTA，本轮审查**还没看过的模块**（UART、BLE、MQTT 收包、夜视任务）。
找到 3 个真缺陷，另有 4 处"看着可疑但核实安全"的一并留痕。

### 15.1 【高】UART1 栈缓冲溢出（`data[64]` vs RX 环形缓冲 256）

**位置**：[uart1.c](o:/Soft/ESPIDF_Project/ESP_CAM_AllInOne/components/uart1/uart1.c) `uart1_task()`

**原逻辑**：

```c
uint8_t data[64];                                            // 栈上 64 字节
...
int len = uart_read_bytes(UART_NUM_1, data, event.size, ...); // ← 长度用的是 event.size
```

**问题**：`event.size` 是驱动 RX 环形缓冲里"当前可读字节数"，上限 = **`UART1_RX_BUF_SIZE` = 256**，
而目标是 64 字节的栈缓冲 —— `uart_read_bytes` 会按 `event.size` 拷满 → **最多越界写 192 字节**，
直接破坏 `uart1_task` 的栈（`event` 结构与保存的寄存器），表现为**难查的偶发崩溃/串口解析错乱**。

**触发条件（属必现路径而非边角）**：下位机连发数据、或本任务被 `rx_callback` 里的 BLE/MQTT 发送
阻塞住一会儿，115200 波特下环形缓冲很容易攒到 >64 字节。

**修法**：改成**分块读 + 按 `sizeof(data)` 截断**，并循环读完剩余数据（避免截断丢包）：

```c
size_t remaining = (size_t)event.size;
while (remaining > 0) {
    size_t chunk = remaining < sizeof(data) ? remaining : sizeof(data);
    int len = uart_read_bytes(UART_NUM_1, data, chunk, portMAX_DELAY);
    if (len <= 0) break;
    /* ...逐字节组行 (逻辑不变)... */
    remaining -= (size_t)len;
}
```

### 15.2 【中】MQTT 大载荷被分片 → 分片当整包解析（静默失败）

**位置**：[mqttClient.c](o:/Soft/ESPIDF_Project/ESP_CAM_AllInOne/components/mqttClient/mqttClient.c) `MQTT_EVENT_DATA`

**问题**：esp-mqtt 在载荷超过客户端缓冲（`buffer.size`，本工程 8192）时，会用**多个事件**投递同一条消息
（`current_data_offset` 递增）。原代码不看 offset/total，**每个分片都被当成一条完整消息**交给上层
→ `cJSON_Parse` 拿到截断的 JSON → 解析失败，日志只显示"JSON解析失败"，
**极易被误判成"设备/后端协议出错"**（真实原因是消息体积超缓冲）。

**修法**：识别分片 → **整条丢弃**（不做半截解析），并打印真实原因与体积；
丢弃状态保持到该消息的最后一个分片，避免尾段被漏过：

```c
bool is_last_chunk = (event->current_data_offset + event->data_len >= event->total_data_len);
if (s_frag_drop || event->current_data_offset != 0 || !is_last_chunk) {
    if (!s_frag_drop) { s_frag_drop = true; ESP_LOGE(TAG, "MQTT 载荷被分片(%d/%d)... -> 整条丢弃"); }
    if (is_last_chunk) s_frag_drop = false;
    return;              /* 不调用上层回调 */
}
```

> 📌 与记录 §9 的"MQTT buffer 必须 >2KB（否则 answer SDP 被分片 → DTLS 失败）"是同一根因；
> 那边把缓冲调到 8192 治好了当时的症状，这里补上**超限时的可诊断性**（并把 inbound 上限写明：
> 单条下行消息必须 ≤ `buffer.size`）。

### 15.3 【中】夜视自动补光任务可能被"关又开"toggle 弄成孤儿

**位置**：[night_mode.c](o:/Soft/ESPIDF_Project/ESP_CAM_AllInOne/components/webrtc_app/src/night_mode.c) `night_auto_task()`

**问题**：任务体是 `while (s_night_on)`，夜视关闭即退出、再开时重建。而在
"夜视刚关 → 任务正在退出" 的窗口内又开夜视时：
`night_mode_set(true)` 看到 `s_auto_running == true` → **不重建任务**；
随后旧任务退出并把 `s_auto_running` 清 false → **夜视开着却再没人做自动补光**
（灯在该灭时不灭，直到再手动切一次夜视）。

**修法**：改为**常驻任务**（`while(1)` + 内部判定 `s_night_on`）：只在创建时启动一次、永不退出，
关闭夜视时它负责把自动模式下的灯关掉（手动状态保留）。从根上消除"创建/退出"竞争窗口。
顺带把 `NIGHT_LED_PIN < 0` 分支的 `break` 改为 `continue`（常驻任务里 return/break 后落到
`vTaskDelete` 之外属错误用法）。

### 15.4 审查过、**核实安全**的（留痕）

| 疑点 | 核实结论 |
|---|---|
| `ble_tx_task` 的 `buf[BLE_SEGMENT_SIZE + 1]` 与 `buf[chunk] = EOM` | 缓冲是 **241** 字节（`240+1`），`chunk ≤ 240` → 最大下标 240，**正好在界内**（那个 +1 就是给结束标记留的）。✅ 无溢出 |
| `ble_send_data` 队列满分支 | 已 `free(item.data)` 后再打印丢弃日志 → **无泄漏** ✅ |
| `debug_api.c` 的 `malloc(sizeof(TaskStatus_t) * n)` + `uxTaskGetSystemState` | 这是 FreeRTOS 官方推荐写法；若任务数在两次调用间增长，`uxTaskGetSystemState` 只会少填并返回较小值，**不会越界写** ✅ |
| `mqtt_signal.c` 用 `cJSON_AddStringToObject(..., (const char *)msg->data)`（未用 `msg->size`） | esp_peer 头文件**明确写明** SDP 是 `null-terminated text`、candidate 是裸候选字符串（C 字符串）→ 按 C 字符串读取合法 ✅ |
| `event_handler.c` 收包 | `malloc(len + 1)` + `memcpy` + 补 `\0`，正确处理了 esp-mqtt 非 NUL 结尾的分片数据 ✅ |
| `nvsSet` / `nvsGet` | `nvsSet` 已校验 key 长度（1~15）；`nvsGet` 的多缓冲轮换非严格线程安全，但调用点均为配置读写（串行）→ 不影响 ✅ |

### 15.5 本轮验收要点

- [ ] 下位机（MCU）连续快发数据时设备**不再崩溃/串口错乱**；`UART1` 日志正常成行
- [ ] 若某条下行消息超过 8KB：日志出现 `MQTT 载荷被分片(...) -> 整条丢弃`，
      且**不再出现**莫名其妙的"JSON解析失败"
- [ ] 反复快速切换夜视开/关多次：自动补光仍生效（进入暗环境灯会亮、亮环境灯会灭）





