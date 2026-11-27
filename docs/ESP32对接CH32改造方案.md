# ESP32-P4 对接 CH32 改造方案（P4 侧配套文档）

> 目标：CH32 侧（V30_ONE_State_P4，v3.18）已完成 JSON 行协议改造；本文件为 **P4（p4_-cam）侧配套改造方案**，回答"CH32 改完后，ESP32 端需要怎么配合/完善"。
> 权威协议以 **CH32 工程** `V30_ONE_State_P4/docs/CH32串口对接P4改造方案.md`（v3.18）为准；本文只描述 **P4 侧**（本工程 `p4_-cam`）需要动的地方，且给出与 CH32 侧一致的常量/语义。
> 范围：`/Users/a1/dev/Soft/p4_-cam` 工程（main/、components/uart1/、components/syncTime/ 等）。
> **本文只管 ESP32(P4) 设备端**；前端（后端/App：升级入口、固件库、分包下发节奏、版本展示）由用户自理，本文只给出 P4 期待的前端接口契约（§5-C.6）。
> 日期：2026-09-10（草案 **v0.8**：**CH32 OTA 定为方案②（P4 拉取→分包→中继）**；§5-F F1~F19、§5-G G1~G5、§5-H 四项缺口方案；**尚未开始改代码**）
>
> **⚡ v3.25/v3.26 修订（2026-09-13，已实施）**：CH32 OTA 协议**整体切换为 V30 mcuOta**（`ota_start/update/ota_end` + hex + CRC32 + 重传幂等 + `ota_ready/OtaNum/ota_success/ota_skip/ota_err` 应答）——P4 `components/mcu_ota` 已按新协议重写并编译通过（`idf.py build`）；**v3.26 增量**：P4 发送端 update 重试语义精确对齐 `V30/mcu_ota_test.html`（仅 `OtaNum==n` 算确认；超时/陈旧 `OtaNum` → 立即重发，至多 3 次）。本文 §5-C 中 begin/data/end、base64/CRC16、MCUOTA* code 等描述**均已被取代**，新协议以 CH32 侧文档 §16（v3.25/v3.26）与 `V30_ONE_State_P4/docs/CH32-OTA增强改造方案（借鉴V30-mcuOta）.md` 为准。对外 MQTT 契约（`{"type":"ota","target":"mcu","url","fw","code"}` → `confirm(code, ok|no)`）不变。
>
> **⚡ v3.27 修复（2026-09-13，P4 自升级断链）**：`httpOta` 要求先 `init_ota()` 注册回调才能启动（`start_ota_update_with_url` 否则直接返回 `ESP_ERR_INVALID_STATE`），此前全工程无调用点且 `msg_handler` 忽略返回值 → **target=esp32（或缺省）升级静默失败、云端无回执**。修复：`main.c` 增 `ota_p4_init()`（`msg_handler.c` 注册状态回调）；esp32 分支改走 `ota_p4_start()` 检查启动返回值（失败回 `confirm(code,no)`）；**成功**在 `esp_restart()` 前 ~3s 即时回 `confirm(code,ok)`、**失败**由守护任务（`is_ota_in_progress()` 落回 false 后）回 `no`（至多一次，防重复）；重启后新固件 `info.version`（`device/{no}/event`）经后端 `feedFirmwareReport` 兜底对账版本。编译通过。
>
> **⚡ v3.29 变更（2026-09-13，云端拍照回执）**：云端下发 `{"type":"capture",...,"code":"C…"}` 时，P4 `msg_handler` 在调用 `camera_capture_burst()` 后回 `confirm(code, ok|no)`（受理 ok；恰好有人观看/忙 → no）——与 clean/config 同一对账链；无 code 的 MCU 自动抓拍（`mcu_uplink_consumer`）**行为不变**。配套后端去离线拦截/保留观看拦截（App 三阶段等待）。编译通过。

> **⚡ v3.31 修复（2026-09-13，下位机 OTA 全链路打通；真机两次实测定位）**：`target=mcu` 升级此前**必然失败**（前端显示"升级指令下发失败"/"设备回执 no"），含**两个独立根因**：
> 1. **HTTPS 未挂 CA 证书束（功能性根因）**：`mcu_ota.c:ota_fetch()` 的 `esp_http_client_config_t` 缺 `.crt_bundle_attach = esp_crt_bundle_attach` → `esp_http_client_open()` **立即失败（返回 -2，0.24s）**，DNS/TLS 都未开始。参照 `httpOta`（P4 自升级下载同一 COS 域名正常）补齐该项，`CMakeLists.txt` 加 `mbedtls`。
> 2. **任务栈必须从 PSRAM 分配**：`xTaskCreate(ota_task, 8192)` 仅能分配内部 RAM，实测内部最大连续块 32KB 时**仍创建失败** → `mcu_ota_start()` 直接返回 false（0.2s 回 no，任务从未运行）。改用 `xTaskCreateWithCaps(..., MALLOC_CAP_SPIRAM)` + 配套 `vTaskDeleteWithCaps()`。
> 3. **新增远程诊断（串口不可用的替代手段）**：本项目 `ESP_LOG` 走 **UART0**，`/dev/tty.usbmodem*`（USB-CDC）读不到任何固件日志 → 增 `msg_handler.c:ota_diag_publish()` / `mcu_ota.c:mcu_ota_diag()`，把 OTA 分支走向、任务阶段、错误名、内存余量经 MQTT `DEBUG/{device_id}` 上报（`ota_rx` / `ota_path` / `mcu_ota_diag{stage,a,b,err,...}`）；`debug_api.c` 的 `heap` 响应增 `internal_free` / `internal_largest` / `psram_free`。
> ✅ **实测结果**：34508B 下位机固件 **12.11s** 完成（下载 1.07s + 135 页传输 10.8s）→ `ota_success` → `confirm(ok)` → CH32 重启上报 `{"type":"info","fw":"1.0.1"}`；后端 `device.firmware_version_mcu` 与 `firmware-info.mcu.current` 均同步为 `1.0.1`。

---

## 1. 背景与结论速览

### 1.1 目标链路
```
后端 ──MQTT──▶ EMQX ──▶ ESP32-P4 (p4_-cam)
                            │ device/{id}/cmd (订阅·下行)  device/{id}/event (发布·上行)
                            │ UART1 TX22/RX23 @115200, JSON 行 (\n 结尾)
                            ▼
                       CH32V203 (猫砂机 MCU, 已改 JSON)
```

> ℹ️ **系统实际有 3 个可编程器件**：ESP32-P4（主机，本工程 p4_-cam）、**ESP32-C5**（WiFi/BT 协处理器，半卡，经 SDIO）、CH32V203（MCU）。
> **本文的“ESP32 升级 / P4 自升级”一律指 P4 主机固件**；**C5 协处理器固件（`network_adapter.bin`）不支持远程 OTA**，需本地串口烧录（见另一工程/文档）——切勿把它与本文两个升级通道混淆。

### 1.2 结论速览（P4 需要动什么）

| # | 事项 | 优先级 | 说明 |
|---|---|---|---|
| A | **confirm 回执协调**（转发后等 MCU 真回执 ≤3s 再对外发） | ★ 推荐 | 消除"P4 假 ok / MCU 真 no"双重回执歧义；睡眠态 MCU 静默 → 静默超时（2026-10-25） |
| B | **time 定时下发**（ESP32 作 MCU 时钟源） | ★ 必做 | MCU 无 RTC，睡眠判断需时间；SNTP 同步后周期下发 `{"type":"time","time":"HH:MM"}` |
| C | **CH32 OTA＝双芯片升级·设备端**（**方案②**：云端发 url，P4 拉取→256B/页分包→串口中继） | ● 较大 | 现 P4 的 `type=ota` 一律走自升级；需新增 `target:"mcu"` 通道（设备端详设见 §5-C） |
| D | AI 拍照/取消延时联动（`clean_pending`/`ai_no_cat`） | ○ 后续 | CH32 已移除旧文本触发；恢复需 P4 加 JSON 触发 + 抓拍 |
| E | 杂项清理（启动文本、行缓冲权衡、日志） | ○ 顺手 | 见 §5-E |
| F | **跨端阻塞项**：CH32 睡眠态丢弃 `time` → 无法按时间退出睡眠 | ⛔ **P0 阻塞（需 CH32 侧修）** | 见 §5-B 前置阻塞项；P4 侧无法单独修复 |
| G | 复查补充：512B 下行上限、info 早发丢失、OTA 时长预估、uart_debug 并发… | ● 见明细 | 见 §5-F |
| **H** | **四项缺口解决方案**：H1 time 全链路 / H2 CH32 OTA 中继 / H3 启动信息丢失 / H4 OTA 残留会话 | ★ **见 §5-H** | 根因+方案+落点+工作量+实施顺序，确认后即可开工 |

> **上行（MCU→P4→云端）天然已兼容，无需改**：P4 `analysis_uart_data()` 已把 MCU 任意带 `type` 的 JSON 原样 publish 到 `device/{id}/event`，`info/confirm/status/event` 全部直通后端（见 §3）。
> ⚠️ 本行为【改造前现状】：该函数已于 2026-09-10 下沉到组件 `mcu_link`（行为不变），实际结构见 **§5-H.9**；§4 其余内容均为改造前快照。

---

## 2. ESP32 侧现状架构（与 CH32 相关的部分）

### 2.1 模块职责

```
main.c                初始化顺序: media_lib→nvskv→init_uart1(uart1_rx_callback)→BLE→WiFi
                       ⚠️ 启动向 MCU 发了文本 "UART1 Ready!\n"（非 JSON，见 §5-E1）

components/uart1      uart1.c/h:
                        - UART1 TX=22 RX=23 @115200 8N1
                        - LINE_BUF_SIZE=128, LINE_END_CHAR='\n'（按行回调）
                        - 事件任务收字节拼行，遇 '\n' 调 rx_callback(line,len)
                        - uart1_send_str() 写发送（无 TX 缓冲，阻塞等 TX done）

main/msg_handler.c    三个入口：
  ① uart1_rx_callback(data,len)   ← MCU 上行
       ├─ cJSON 解析成功且有 type → analysis_uart_data(line)
       │     └─ 原样 publish device/{id}/event（上行桥接，已兼容新协议）
       ├─ 非 JSON → 仅日志告警
       └─ BLE 已连时 → 额外转发 {"type":"uart_rx","data":"<原行>"} 给 App（调试）
  ② analysis_ble_data()            ← App(BLE) 下行：配网/activate/uart_debug 透传
       └─ type=uart/uart_debug → 内容追加 '\n' 发 UART1（BLE 串口调试）
  ③ analysis_mqtt_data()           ← 云端下行 (device/{id}/cmd 业务消息)
       ├─ ota(带url)     → P4 HTTP 自升级（start_ota_update_with_url）
       ├─ time           → 被 P4 自己消费（send_time_to_debug）❌ 不下发 MCU
       ├─ wifi/heap/.../DeleteDevice/RestartDevice/timezone → P4 本地处理
       └─ config/mode/clean → 序列化+'\n' → uart1_send_str(MCU)
                              → 立即 publish_config_confirm(ok/no)（自回执，不等 MCU）

main/event_handler.c   MQTT:
        - CONNECTED → 订阅 device/{id}/cmd、上报 {type:info,...}
        - DATA → 按 type 分「信令 join/answer/candidate/bye/night/led」→ mqtt_signal
                 其余 → analysis_mqtt_data
        - GOT_IP → sync_time_init(tz) + time_sync_callback（SNTP 完成点）
        - time_sync_callback()  ← SNTP 同步完成（time 下发的挂钩点，见 §5-B）

components/syncTime    sync_time_get_timestamp()/sync_time_get_current()/get_current_hour_minute()
components/mqttClient  mqtt_client_publish_async(topic,payload,qos,retain)
                       mqtt_client_subscribe(topic,qos)
```

### 2.2 数据通路现状

| 方向 | 现状 | 是否适配 CH32 新协议 |
|---|---|---|
| MCU→云端（上行） | 带 `type` 的 JSON 行原样 publish `device/{id}/event` | ✅ 已适配（info/confirm/status/event 全通） |
| 云端→MCU（下行） | `config/mode/clean` 原样转发 + `\n` | ✅ 格式已适配 |
| 云端→MCU（下行） | `type=time` 被 P4 消费，**不转发** | ❌ 需补（§5-B） |
| 云端→MCU（下行） | `type=ota`(带 cmd) 被当 P4 自 OTA，**丢弃/报错** | ❌ 需补（§5-C） |
| 回执 | P4 转发后**立即自回 confirm ok**，不等 MCU | ⚠️ 需协调（§5-A） |

---

## 3. 已天然兼容、无需改动的部分

1. **上行桥接**〔改造前现状，2026-09-10 后入口改为组件 `mcu_link`〕：`analysis_uart_data()` 对 MCU 上行的 `info/confirm/status/event`（≤120B、`\n` 结尾）原样 publish `device/{id}/event` → 后端 `Webhook::report` 按 type 分流（confirm 对账、其余写 mcu/up + device_event）。CH32 新协议直接可用，**P4 零改动**。
2. **下行转发格式**：`analysis_mqtt_data()` 对 `clean/mode/config` 已做 `cJSON` 序列化 + `\n` → UART1，与 CH32 `json_dispatch` 接收完全匹配。
3. **行帧边界**：P4 按 `\n` 出帧、`LINE_BUF_SIZE=128`；CH32 上行 ≤120B 且只发 `\n` → 在缓冲内，天然安全。
4. **BLE 串口调试透传**：`type=uart/uart_debug` → UART1 追加 `\n`，可继续用于 PC/App 给 MCU 灌 JSON 自测（包括按 CH32 §16.5 直连验证 CH32 的 OTA 接收链路，见 §5-H.3 前提）。
5. **P4 info 上报**：MQTT 连接后 P4 自报 `{type:info,version,device,...}`（P4 自身信息），与 MCU 上行 `{type:info,product,mac,fw}` 主题相同、载荷不同，后端已有区分（P4 info 不带 product/mac 用于回填 model 的判断），不冲突。

---

## 4. 设计原则（P4 侧）

1. **不影响 P4 主功能**：WebRTC/信令/HTTP OTA/配网 一律不动；只动"云端↔MCU"业务转发这一段。
2. **UART1 协议以 CH32 为准**：下行帧 = 原样 JSON + `\n`；上行按行回调，`\n` 分帧。
3. **回执以 MCU 为真实来源**：带 `code` 的命令，P4 转发后登记 pending，**MCU confirm ≤3s 内到达则发布 MCU 的真实 ok/no**；超时/无回执（睡眠/断连/坏帧）→ **静默超时，不上云**（2026-10-25 定稿，P4 不代 MCU 回 ok；策略见 §5-A）。
4. **新增能力尽量自包含**：time 下发、OTA 转发各自独立小模块/小任务，不侵入 webrtc/信令链路。
5. **向后兼容**：云端旧指令（无 `code` 的 clean/mode/config、`target` 缺省的 `ota.url`）行为不变。

---

## 5. 待办/完善项明细

### 5-A. confirm 回执协调（★ 推荐，对应 CH32 文档 §8#5 / §10-3 / §15.2#17）

**现状问题**
- P4 转发 `clean/mode/config` 后**立即自回 `confirm ok`**（`publish_config_confirm(json,"ok")`），不等 MCU。
- MCU 现在会回真实 `confirm`（空闲 ok / busy no / 睡眠静默）。
- 结果：同一条 `code` 有两条 confirm（P4 ok 先到、MCU 后到）。后端以 MCU 为准能覆盖终态（幂等），但 App 若按"最新一条"提示，先 ok 后 no 会有两次状态跳变；睡眠态 MCU 不回 → App 只看到 P4 的 ok（"假成功"）。

**方案（转发后等 MCU，≤3s 窗口）**
- 新增轻量 pending 表：`code → {状态:等待中/已确认, 时间戳, 源json}`（容量小，如 4~8 槽，FIFO/超时回收）。
- 流程：
  1. 收到云端 `config/mode/clean`（带 code）→ 序列化 + `\n` → 发 UART1；
  2. 登记 pending（code + 时间）；**暂不立即发 confirm**；
  3. UART1 上行收到 MCU `{"type":"confirm","code":"X","status":"ok|no"}` → 匹配 pending：
     - 命中 → 立即 publish 该 confirm（真实状态），清 pending；
     - 未命中（后端/旧自回执残留）→ 原样 publish（保持现状，幂等）；
  4. 定时检查（如 500ms tick）：pending 超时未确认 → **静默清槽，不上云**（2026-10-25 定稿：P4 不代 MCU 回 ok；睡眠/断线静默同此路径，App 侧 8s 超时如实提示）。
     - ⚠️ **超时窗口应略大于 CH32 承诺的 3s**（建议 **3.5s**）：给边界回执留余量，避免正常慢回执被误判超时（2026-10-25 起超时已改为**静默**，不再代回 ok，见 §5-A）；具体值见 **§5-H.8 超时常量对照表**。
- 不带 `code` 的旧式指令：维持现状（转发 + 立即 ok）或同规则（无 code 无法对账 → 立即 ok）。
- **落点（已实施 2026-09-10）**：对账表与超时扫描在组件 **`mcu_link`**（`mcu_confirm_expect/take/publish` + 200ms 后台任务内 3.5s 扫描）；`main/msg_handler.c` 的 config/mode/clean 分支只做 `mcu_link_send_json()` + `mcu_confirm_expect(code)`；MCU 真回执在 `mcu_link` 收行处理里配对后原样上云。

> 说明：2026-10-25 起超时改为 **静默**（不代回 ok）：睡眠态/串口异常导致 MCU 静默时，App 8s 超时提示"设备暂时无法操作"；正常（≤3s 回执）与 busy 的 `no` 行为不变；核心收益仍是 **busy 态 MCU 的 `no` 能成为后端操作日志终态、且 App 只看到一条最终 confirm**。

### 5-B. time 定时下发（★ 必做，对应 CH32 §3.1/§15.2#1）

**现状**：云端 `type=time` 被 P4 自行消费（`send_time_to_debug`），**不下发 MCU**；CH32 不自建 RTC，睡眠判断依赖 ESP32 给时间。

**方案**（实现口径以 **§5-H.2（H1）** 为准）
- 新增轻量定时任务（或在现成周期任务/SNTP 回调里挂钩），逻辑：
  1. 触发点：`time_synced==true`（SNTP 同步完成，`time_sync_callback` 之后）→ 立即发一次；
  2. 之后**分钟变化时发一次**（最省流量）；
  3. **每 10 分钟兜底重发一次**（防丢帧、防 MCU 复位后长时间等不到时间）；
  4. 帧格式：`{"type":"time","time":"HH:MM"}\n`（≤120B，`\n` 结尾，建议 `%02d:%02d`）；
  5. 仅在 `time_synced` 为真时发（未同步不发，避免下发错误时间）；
  6. 断电/重启/重配网后，重新同步完成即自动恢复下发。
- 时间来源：`localtime_r(sync_time_get_timestamp())` → `strftime("%H:%M")`（或复用 `get_current_hour_minute()`）。
- **落点（已实施 2026-09-10）**：组件 **`mcu_link`**（`mcu_time_send_now()` + 后台任务的分钟检测/10min 兑底）；`main/main.c` 调 `mcu_link_init()` 启动任务，`event_handler.c` 的 `time_sync_callback` 同步完成立即发一次。
- 与云端 `type=time` 不冲突：P4 本地生成并直发 UART1，不回 MQTT；云端 time（查时间）仍走 debug 通道。

> ⚠️ **前置阻塞项（必须 CH32 侧同步修改，否则 time 下发不生效）**
> CH32 现实现 `json_dispatch()` 中睡眠门 `if (state == MCU_ST_SLEEP) return;` **位于 `type=time` 处理之前**
> → **睡眠期间会丢弃所有 time 帧**；而 `current_hour/current_min` **只有 `type=time` 一个更新来源**
> （无本地时基累计）。又因 `APP_SLEEP` 退出条件是 `!sleep_state_need_sleep()`（靠当前时间判断是否仍在睡眠时段）：
> **进入睡眠后时间冻结 → 永远判定"仍在睡眠时段" → 设备无法按时间自动退出睡眠**（只能靠云端改 mode 或断电重启）。
> **修法（CH32 侧，二选一）**：① 把 `type=time` 处理**移到睡眠门之前**（睡眠态也更新时分，不动作、不回执）；
> ② 或在 CH32 内加本地时基累计推进（§15.2#1 曾提到的可选方案）。
> **P4 侧无法单独修复**（MCU 无论谁发都会丢弃）；P4 侧只需保证**持续周期下发**（本节方案），
> 待 CH32 修好后，MCU 退出睡眠后 ≤1 分钟内即可恢复时间同步。

### 5-C. 双芯片固件升级——CH32 OTA（P4 拉取 → 分包 → 串口中继）

> 前置结论（产品侧，**已定稿＝方案②**）：**两颗芯片各自独立升级，云端命令形态统一为“给 url”**——
> - ESP32(P4) 自升级：`{"type":"ota","url":...}` → P4 HTTP 下载写自己的 OTA 槽（现状，不改）；
> - CH32 升级：`{"type":"ota","target":"mcu","url":...}` → **P4 下载固件 → 按 256B/页打包 → 经 UART1 逐帧发给 CH32**（本节）。
>
> **为何不用“云端逐帧 MQTT 下发”（原方案①）**：那等于把 MQTT 当固件数据面（176 条消息 / ~70KB）、流控要跨“后端↔P4↔MCU”三方网络、后端得维护每台设备的升级会话状态、总时长受网络往返拖累（15~40s+）。改为 P4 拉取后：**前端只发一条命令**（与 ESP32 升级完全一致）、MQTT 只走控制面、流控在设备内部闭环、更快更稳。
> **前端边界（用户自理）**：后端固件托管/url 生成、App 升级入口与双版本展示不在本文范围；本文给出 **P4 设备端实现** 与 **极简前端契约（§5-C.6）**。

#### 5-C.0 现状与易混点
- **现状**：`analysis_mqtt_data()` 的 `type=ota` 只认 `url` → 一律走 P4 自升级；`target` 字段未使用（因此新增它是**向后兼容**的：缺省 = 现在的行为）；
- **CH32 接收侧已完成**（v3.17）：UART1 收 `begin/data/end` → base64/CRC 校验 → 写暂存区 → 置标志 → 软复位 → IAP boot 搬运 → **本方案下 CH32 侧无需任何改动**（除 §5-H.5 的健壮性建议）。

> ⚠️ **易混点：两条升级链路完全独立**
> | | ESP32(P4) 自升级 | CH32 升级 |
> |---|---|---|
> | 云端下发 | `{"type":"ota","url":...}` | `{"type":"ota","target":"mcu","url":...}` |
> | 谁下载固件 | **P4 自己** HTTP 下载 | **P4 自己** HTTP 下载（同一套能力，复用 `httpOta` 经验） |
> | 固件怎么到目标 | P4 直接写自己的 flash | P4 → **UART1 逐帧**（256B/页 base64）→ CH32 |
> | 谁写 flash | P4（`esp_ota_ops`，ota_0/ota_1 双槽） | CH32（暂存区 → IAP boot 搬运） |
> | 升级后 | P4 重启 | CH32 重启（boot 搬运后跳新 App） |
> | 用 `mcu_ota.c` | ❌ 不用 | ✅ 用 |
>
> 两条链路互不干扰；但**两颗芯片不要同时升级**——P4 升级会重启，重启后无法继续推送 CH32 OTA，且 CH32 会残留会话（见 §5-H.5）。

#### 5-C.1 指令分流：用 `target` 区分“给谁升级”（P4 入口改判）
```c
/* analysis_mqtt_data() 内 type=="ota" 的改造 */
cJSON *url = cJSON_GetObjectItem(json, "url");
cJSON *tgt = cJSON_GetObjectItem(json, "target");
cJSON *cod = cJSON_GetObjectItem(json, "code");
const char *url_s = (url && url->valuestring && url->valuestring[0]) ? url->valuestring : NULL;
const char *tgt_s = (tgt && tgt->valuestring) ? tgt->valuestring : "esp32";  /* 缺省＝ESP32自升级 */
const char *cod_s = (cod && cod->valuestring) ? cod->valuestring : "";

if (!url_s) { ESP_LOGE("OTA", "missing url"); return; }

if (!strcmp(tgt_s, "mcu")) {                 /* ★ 给 CH32：P4 拉取并分包中继 */
    if (!mcu_ota_start(url_s, fw_s, cod_s)) { /* 组件 mcu_ota：起独立任务，立即返回；忙/参数错回 no */
        mcu_confirm_publish(cod_s, "no");
    }
} else {                                     /* "esp32"（缺省）/其它 → P4 自升级（现状不变） */
    ota_in_progress = true;
    start_ota_update_with_url(url_s);
}
```
| 命令 | 判定 | 处理 |
|---|---|---|
| `{"type":"ota","target":"mcu","url":...}` | CH32 升级 | P4 拉取 → 分包 → 逐帧发 CH32（本节） |
| `{"type":"ota","url":...}` / `target:"esp32"` | P4 自升级 | HTTP OTA（**现状完全不变**） |
| 无 `url` | 非法 | 丢弃 + 告警 |

#### 5-C.2 P4 侧升级流程（独立任务，全程设备内闭环）
| 阶段 | 动作 | 失败处理 |
|---|---|---|
| 1 前置检查 | 已有 CH32 升级会话？→ 直接 `confirm(code,no)`；不并发 | — |
| 2 HTTP 下载 | 复用工程内 `esp_http_client`（`httpOta` 已有经验）；整包入 PSRAM（≤176 页 = 44KB，P4 有 32MB PSRAM 毫无压力） | 下载失败/长度或页数超限 → `confirm(code,no)` |
| 3 `begin` | **先补发一次 `abort`（清 CH32 残留会话，幂等）**，再 `{"type":"ota","cmd":"begin","pages":N,"size":M,"fw":"x.y","code":"MCUOTA0"}` → 等 `confirm ok` | 回 `no` 或 5s 超时 → 中止 + `confirm(code,no)`；可再自动 `abort`+重试 1 次 |
| 4 `data`×N | 对 seq=0..N-1 逐页：`{"type":"ota","cmd":"data","seq":k,"d":"<344字符>","code":"MCUOTAk"}`；**收到本帧 `confirm ok` 后才发下一帧**（本地闭环流控） | 某帧 `no`/超时 → 中止 + `confirm(code,no)` |
| 5 `end` | `{"type":"ota","cmd":"end","pages":N,"crc":"0xXXXX","code":"MCUOTAEND"}` → 等 `confirm ok` | 同上 |
| 6 结果上报 | 用**云端下发的 code** publish `{"type":"confirm","code":"<C123>","status":"ok|no"}`；可选中途发进度 event | — |

**帧内容由 P4 自己生成**（不再由云端构造），因此必须遵守 CH32 侧硬约束：
- **一帧 = 恰好一页 256B** → base64 **344 字符**（CH32 `ota_b64[400]` 缓冲，§5-F18）；
- **CRC16/CCITT-FALSE**（poly `0x1021`、init `0xFFFF`、MSB-first），对**补齐到 256B 整页后的全部字节**增量累加（与 CH32 同算法，可对照 CH32 §16.3 的 Python 实现）；
- **帧长 ~380~400B** < CH32 行缓冲 512 ✓（P4 用独立发送缓冲即可，**不走** `char out[512]`）；
- **每帧必须带 `code`**（CH32 仅在 `has_code` 时回执，§5-F12）；P4 自定 code 如 `MCUOTA0/1/…/END`，**≤23 字符**（§5-F17）；
- 因每帧等 ack，无需额外帧间隔；若实现上不等待，则间隔 ≥50ms（CH32 §16.2）。

> ⚠️ **发送 `abort` 后不要等它的回执**：CH32 在**无会话**时收到 `abort` 会走“无会话”分支回 `confirm no`（不执行 `ota_reset`）。P4 应把 `abort` 当“尽力而为之”的清理动作（发完即继续 `begin`），**不得因 abort 回 `no` 而判定升级失败**。

#### 5-C.3 时序（云端只发一条命令）
```
云端(前端自理)        P4(本方案)                        CH32
  │ ota{target:mcu,url,code=C1} │                        │
  │────────────────────────────▶│                        │
  │                             │ HTTP GET url           │
  │                             │◀──固件bin(≤44KB)──     │
  │                             │ begin(MCUOTA0)         │
  │                             │───────────────────────▶│ 校验 → confirm ok
  │                             │◀───────────────────────│
  │                             │ data seq0(MCUOTA1)     │
  │                             │───────────────────────▶│ 写页 → confirm ok
  │                             │◀───────────────────────│   …循环 N 页…
  │                             │ end(MCUOTAEND)         │
  │                             │───────────────────────▶│ 校验 → confirm ok → 复位+搬运
  │                             │◀───────────────────────│
  │ confirm{C1, ok}             │  ★ 只用云端 code 上报最终结果
  │◀────────────────────────────│
```
- **MCU 上行 confirm 由 P4 内部消费**；建议**过滤掉 `MCUOTA*` 的 confirm 上行**（不 publish 到云端），避免 176 条无意义 confirm 刷管理端日志；最终结果由 P4 用云端 code 上报（见 §5-C.4）。

#### 5-C.4 与 §5-A（confirm 对账）的关系
- CH32 的 OTA `confirm`（code 为 `MCUOTA*`）**由 P4 内部消费**，**不进 §5-A 的通用 pending 表**（那是给 clean/mode/config 用云端 code 对账的），两者互不干扰；
- **已实施**：在 `mcu_link` 的收行处理中，code 以 `MCUOTA` 开头的 confirm 先交给注册的内部钩子（`mcu_ota` 的 `mcu_ota_confirm_hook`）→ **消费掉：不上云、不进 uplink sink**（避免 176 条噪音上行；F16 也因此失效）；
- 云端 code（`C123`）的对账由 P4 在结束时 publish `confirm` 完成 → 与 ESP32 升级体验一致；
- ~~会话期间收到 clean/mode/config/time 下行 → 照常转发（CH32 会按自身规则回 no）~~ → **【实施后修正】会话期间通道被 `mcu_ota` 独占：下行在 P4 就被门**拒绝** —— clean/mode/config 因“未发出”直接回 `confirm(code,no)`（前端提示失败/稍后重试），time/BLE 透传静默丢弃；**不向 CH32 发无效帧**（避免污染其 `bad_frame/busy_drop` 计数）；收到新的 CH32 升级命令 → P4 直接回 `confirm(code,no)`（不并发）；收到 P4 自升级 url → **拒绝并告警**（防 P4 重启导致 CH32 会话残留）。

#### 5-C.5 异常/中止处理（P4 设备端行为表）
| 情况 | P4 动作 |
|---|---|
| HTTP 下载失败 / 长度或页数越界（>176 页） | 未开始会话即中止；`confirm(code,no)` |
| `begin` 被 CH32 回 `no`（忙 / 已有会话 / pages 非法） | 中止；`confirm(code,no)`；不自动重试 |
| **MCU 处于睡眠态**（静默不回执，§5-F9） | `begin` 无回执 → **5s 超时中止** → `confirm(code,no)`；前端提示“设备睡眠中不可升级”（P4 无法预知 MCU 睡眠） |
| 某 `data` 帧 `confirm no`（seq 错 / base64 坏 / 写 flash 失败） | 中止；`confirm(code,no)`；不续传（前端可重新下发 url） |
| 单帧等待超时（5s 无 confirm） | 中止；`confirm(code,no)`；不再发后续帧 |
| 会话中收到新的 CH32 升级命令 | 回 `confirm(code,no)`（不并发） |
| P4 重启 / 断电 | 会话丢失（RAM，不持久化）；CH32 会残留 `ota_active` → 需 §5-H.5 的超时自清 / `begin` 覆盖兜底 |
| 会话期间又收到 P4 自升级 `url` | **建议拒绝执行**（日志告警）——正在给 CH32 升级时不应让 P4 重启（否则 CH32 会残留会话）。若实现上选择执行，需同时依赖 H4 的超时自清/`begin` 覆盖兜底 |

#### 5-C.6 与前端（自理）的接口契约 —— 极简
1. **下发一条命令即可**（与 ESP32 升级同形态，只多一个 `target`）：
   `{"type":"ota","target":"mcu","url":"http://.../ch32_app.bin","fw":"1.1","code":"C123"}`
2. **结果**：P4 完成后 publish `{"type":"confirm","code":"C123","status":"ok|no"}` 到 `device/{id}/event` —— 沿用现有 confirm 处理即可；
3. **超时窗口**：下载（数秒）＋ 176 帧（UART 理论 ≈6s）＋ 页擦写 → 全程约 **15~40s**，前端单次超时建议 **> 90s**；
4. **不要并行**：不要与 P4 自升级同时下发（CH32 OTA 期间 P4 会**拒绝**自升级并告警，§5-C.5）；
5. **版本展示**：CH32 上电 `info.fw` 已上云（§5-G）；升级成功后 MCU 复位会重发 `info`，可用 `fw` 核对新版本（§5-F6）；
6. **不需要**：前端不做分包、不做逐帧流控、不用每帧带 code、**不用在 MQTT 上传固件数据**；
7. **固件托管**：`url` 指向 CH32 的 App bin（**≤44KB / 176 页**上限）；P4 会校验长度/页数，超限直接拒绝；
8. **`code` ≤ 23 字符**（P4 原样回执；CH32 侧承载不了更长的 code，§5-F17）。

#### 5-C.7 P4 落地设计（草案）
- **已实施 2026-09-10**：组件 `components/mcu_ota`（`mcu_ota.c` + `include/mcu_ota.h`）；工作放**独立任务** `ota_task`（在该任务里经 `mcu_link_send_json_ex()` 发送，避开 MQTT 回调阻塞 ~33ms/帧，§5-F15）；
- 对外接口（实际）：
  - `bool mcu_ota_start(const char *url, const char *fw, const char *code);`（起任务立即返回；忙/参数非法返回 false）
  - `bool mcu_ota_busy(void);`
  - `void mcu_ota_init(void);`（向 mcu_link 注册内部 confirm 钩子）
- 会话流程（任务内串行）：`abort(幂等,不等ack) → begin → data[0..pages-1] → end`，每帧等 confirm；
- 会话内 code：`MCUOTAB` / `MCUOTAD<seq>` / `MCUOTAE` / `MCUOTAX`；
- 常量（`mcu_ota.h`）：`MCU_OTA_PAGE_SIZE 256`、`MCU_OTA_MAX_PAGES 176`、`MCU_OTA_FRAME_WAIT_MS 5000`、`MCU_OTA_CODE_PREFIX "MCUOTA"`；
- HTTP：`esp_http_client` 整包读取（≤44KB 直接入 PSRAM，失败回退内部 RAM）；
- base64 / CRC16-CCITT：与 CH32 §16.3 完全一致（自实现，未引入 mbedtls）；
- **通道独占**：任务开始 `mcu_link_lock_acquire()` → 期间其它下行（含 time/BLE 透传/云端命令）被**门**直接拒绝（§5-F4 不再靠 app 判断；F16 由结构自动消除）。

### 5-D. AI 拍照 / 取消延时联动（○ 后续，对应 CH32 §15.2#10/#13）

- CH32 已删除 `CMD:CAPTURE`（拍照）、`CMD:CANCEL_DELAY`（AI 无猫取消延时）发送。
- 若要恢复闭环，P4 需要：
  - 收到 MCU `{"type":"event","event":"clean_pending",...}`（延时进入/即将清扫）→ 触发 P4 抓拍（esp_capture 快照上传）；
  - 或把 AI 侧"无猫"判定映射为动作下发 MCU。
- 涉及 AI 检测/抓拍链路，**本阶段不做**，仅记录。

### 5-E. 杂项
- E1：`main.c` 启动 `uart1_send_str("UART1 Ready!\n")` 是非 JSON 文本 → CH32 会丢弃并计 `bad_frame`。建议**删除**（或改成注释说明），避免上电就污染 MCU 计数。✅ **已删除（2026-09-10）**：只保留 `ESP_LOGI` 日志。
- E2：行缓冲权衡——P4 上行 `LINE_BUF_SIZE=128` 与 CH32 ≤120B 约束已配套，**保持现状即可**；若将来 MCU 上行要变长，再同步放大（改 `components/uart1`，两处：`uart1.h` 宏 + `msg_handler.c` 局部数组）。
- E3：日志——UART1 上下行已有 `ESP_LOGD`/`ESP_LOGI`，联调时开 DEBUG 级别即可；MCU 上行 JSON 在组件 `mcu_link`（旧 `analysis_uart_data`，日志 tag `MCULINK`）落 `device/{id}/event` 的日志清晰可查。

### 5-F. 复查补充（遗漏项 / 待确认 / 建议实现）

| # | 项 | 类型 | 说明与建议 |
|---|---|---|---|
| F1 | **P4 下行转发缓冲 512B 硬上限** | 说明（方案②下已不构成 OTA 限制） | `msg_handler.c` 转发 `config/mode/clean` 用 `char out[512]`，`snprintf` 不完整则**不发送**并回 `confirm no` → **云端下发的 config 必须 < 512B**（CH32 估算 ≈330B，安全）。**OTA 帧由 P4 自己生成（~400B），不走这个缓冲**，故不受此限（§5-C.2）。 |
| F2 | **MCU 上电 `info` 早于 P4 MQTT 就绪会丢失** | P4 建议实现 | `mqtt_client_publish_async` 在未连接时直接丢弃（`Async publish dropped (not connected)`）；CH32 已删"2s 未 ACK 重发"，`info` 只发一次。设备冷启动时 MCU 先发 info、P4 还要 BLE+WiFi+MQTT（数秒~数十秒）→ **必然丢失**（云端/管理端看不到 CH32 版本型号，直到 MCU 下次上电）。建议 P4 **缓存最近一条 MCU 上行 info，在 MQTT CONNECTED 后补发一次**（P4 侧可独立解决）。**同上，§17.1 的启动事件（含复位原因）也会一并丢失，见 §5-G5 —— 实现口径以 §5-H.4（H3）为唯一准：16 槽 × 128B 环形，缓存到首次 MQTT 连上为止，连上后按序补发。** |
| F3 | **P4 重启后 CH32 状态不同步** | 已知限制 | MCU 只在**上电**发 info；P4 单独重启（含 P4 自身 OTA）后不会重新上报 CH32 信息。F2 的缓存若落 NVS 可缓解，否则记为已知限制。 |
| F4 | **BLE `uart_debug` 与 OTA 会话并发** | P4 建议实现 | BLE 调试透传可直发 UART1，若在 OTA 会话期间灌帧会干扰帧序。建议 OTA 会话期间**忽略/拒绝** `uart_debug` 透传并回错误提示。 |
| F5 | **`restart` 在 P4 无路由** | 确认一致 | P4 `analysis_mqtt_data()` 无 `restart` 分支（`RestartDevice` 是重启 P4 自身）→ 不转发 MCU；与 CH32"收到即忽略"一致，**双方都无需改**。 |
| F6 | **OTA 成功后 MCU 会重发 `info`** | 可用于验收 | MCU 复位搬运新固件后上电，会再发一次 `{"type":"info",...,"fw":...}` → P4 原样上云，可作为"CH32 已运行新固件"的**侧证**（前端可用 `fw` 核对版本）。 |
| F7 | **P4 侧 time 与云端 time 的语义区分** | 说明 | 云端 `{"type":"time"}`（无 `time` 字段）= P4 debug 查询（回 `DEBUG/{id}`），**与 MCU 无关**；P4 下发给 MCU 的是**本地生成**的 `{"type":"time","time":"HH:MM"}`。同名不同载荷/方向，互不干扰。 |
| F8 | **CH32 睡眠态不回执 vs P4 超时策略** | ✅ **已修（2026-10-25，P4 侧）** | 睡眠态 MCU 静默 → P4 3.5s **静默超时不上云**（不代回 ok），App 8s 超时如实提示"设备暂时无法操作"；与 CH32 §15.2#17 语义一致。 |
| F9 | **睡眠态不能升级 CH32**（已核实） | 已知限制（设计如此，v3.19 未改） | `json_dispatch()` 睡眠门在 `type=ota` 分支**之前** → 睡眠期间 OTA 帧（begin/data/end）**全部静默丢弃**（不回执）；`ota_dispatch()` 注释亦印证（`sleep 已在分发入口静默挡掉`）；begin 还要求 `runStatus==0`。**P4 侧表现**：转发 begin 后无回执 → 5s 超时中止 + 补发 `confirm(code,no)`；无任何 MCU 副作用（不写 flash、不置标志、不复位）。**P4/前端无法提前感知**（睡眠态不上报；进入/退出睡眠不发事件；`status` 只报 run_status）→ 只能靠超时判定。**若要支持**：需 CH32 侧改（最小：睡眠态对 `ota` 回 `confirm no` 快速失败，避免 P4 空等 5s；或把 ota 分支移到睡眠门之前，但会“半夜升级”，需产品确认）。**v3.19 部分缓解**：F10 已阻止“会话进行中入睡”，故只有“设备已在睡眠中提 begin”才会失败（产品侧建议避开睡眠时段升级） |
| F10 | **OTA 会话进行中进入睡眠会中断升级**（新发现） | ✅ **已修复（v3.19，CH32 侧，采用建议②）** | 原：`app_state.c` 的 `APP_IDLE` 每轮 `if (mode==0 && sleep_state_need_sleep()) → APP_SLEEP`，**无 `ota_active` 互斥**。**现（v3.19）**：新增 `bool ota_session_active(void)`（`esp32_comm.c` / 声明于 `esp32_comm.h`），入睡条件改为 `if (mode == 0 && sleep_state_need_sleep() && !ota_session_active())` → **OTA 传输不再被入睡中断**；升级完成后自然按时间窗口入睡。另：失败可安全重试（CH32 不置升级标志、不复位，暂存残留无影响） |
| F11 | **CH32 OTA 会话无超时自清 → 残留会话会“半瘫”设备** | ✅ **已修复（v3.19，CH32 侧；P4 侧 ①② 仍建议做）** | CH32 `ota_active` 仅在 `ota_reset()` 清零（调用点：data/end 校验失败、abort、end 成功）。**现（v3.19）**：新增 `ota_last_ms` + `OTA_SESSION_TIMEOUT_MS=30000` + `void ota_tick(void)`（由 `app_periodic()` 低频调用），**连续 30s 无 ota 帧 → `ota_reset()` + `ota_err_cnt++` + 事件 `ota_timeout`**（治本）；且 `begin` 改为**覆盖重开**（见 H4-②）→ 不可能再被残留会话阻塞。**P4 侧仍建议**：① begin 前先发一次 `abort`（幂等）；② begin 被回 `no` 时自补 `abort`+重试一次（§5-C.2） | **对策记录**：原建议 ① P4 每轮 begin 前发 `abort`；② P4 begin 被拒后 abort+重试；③ CH32 加会话超时自清（已实施）。 |
| F12 | **发往 CH32 的帧必须带 `code`** | P4 实现约束（方案②） | CH32 所有回执都包在 `if (has_code)` 内 → **无 code 不回执**。方案②下 OTA 帧由 P4 生成，P4 自己保证每帧带 code（`MCUOTA*`），不会缺；对 clean/mode/config 仍建议云端带 code（无 code 时 P4 发送成功即回 ok，无法对账）。 |
| F13 | **BLE `uart_debug` 透传用原始字符串** | P4 说明 | 方案②下 OTA 帧由 P4 生成，**本项不再适用于 OTA**；仅 BLE/PC 串口调试透传时相关：内容原样 + `\n` 发送（`analysis_ble_data` 已是该做法，可直接用它验证 CH32 §16.5）。 |
| F14 | **`night`/`led` 不是 MCU 命令（易混）** | 说明 | `night`/`led` 是 P4 的 **WebRTC 信令类型**（`event_handler.c` 转 `mqtt_signal`，控制夜视/补光灯），**不下发 MCU**；CH32 的灯控是 `config.light`。两者通道/字段不同，勿混。 |
| F15 | **P4 在 MQTT 回调里同步阻塞写 UART1** | P4 实现建议 | `uart1_send()` 内部 `uart_wait_tx_done`，TX 无缓冲 → 380B@115200 ≈ **33ms 阻塞**，且发生在 MQTT 任务上下文。OTA 中继建议**独立任务 + 小队列**（投递后由任务串行发送），避免拖慢 MQTT 处理。✅ **已实施（2026-09-10）**：OTA 在独立任务 `ota_task` 内发送；且所有下行经 `mcu_link` 走 TX 互斥，帧不会交织。 |
| F16 | **OTA 期间 BLE 回显放大** | ✅ **已解决（2026-09-10）** | 原：`uart1_rx_callback` 在 BLE 已连时会把**每条 MCU 上行**回显给 App（`{"type":"uart_rx",...}`）→ OTA 的 176+ 条 confirm 会产生同量 BLE 流量。**现**：OTA 的 `MCUOTA*` 回执由内部钩子消费，**不再进入上行监听**（`mcu_link` 的 uplink sink 只收未被消费的行）→ OTA 期间无 BLE 回显放大。 |
| F17 | **`code` 长度硬上限 23 字符** | P4/前端约束 | CH32 `char code[24]` + `json_get_str()` **超长静默截断但仍返回 true** → 回执 code 与请求不一致 → 对账失败。方案②下：**P4 生成的 `MCUOTA*` 很短（天然安全）**；但**云端下发的 `code` 也建议 ≤23**（P4 用它向上回执，后端按它对账）。 |
| F18 | **CH32 内部字段缓冲上限** | P4 实现约束（方案②） | `ota_b64[400]` → base64 **必须恰好 344 字符**（=256B/页）；`cmd[8]`→cmd≤7；`hm[8]`→time≤7。方案②下由 **P4 组帧时遵守**（§5-C.2）；若改用 BLE/PC 直连调试下发，则由下发方遵守。 |
| F19 | **重复下发可能被 MCU 重复执行** | P4 可选增强（仅限 clean/mode/config） | CH32 无 code 去重；`clean` 非幂等（重复帧可能再触发一次清扫：首次若已进入 BUSY 会被挡回 no，但**清扫结束后到达的重复帧会真的再执行一次**）。建议 P4 在 §5-A 的 code 表上顺带做**短窗去重**（同一 code 在 N 秒内只转发一次）。**方案②下 OTA 只有一条命令，本项不适用于 OTA**（P4 会话互斥已有保护）。 |

### 5-G. 上行 → 管理端（云端）链路：完整性核对

**结论：CH32 的 4 类上行（`info` / `confirm` / `status` / `event`（含 `fault`））P4 全部原样转发，一条不漏**
——`analysis_uart_data()` 对任何"可解析且带 `type` 的 JSON 行"都直接 publish 到 `device/{id}/event`（不做 type 白名单，也不改内容）。

| CH32 上行 | P4 处理 | 到达管理端/后端 |
|---|---|---|
| `info`（上电一次） | 原样 publish | ✅ 后端 `Webhook::report` → `DeviceDataLog(mcu/up)` → 管理端设备日志页 |
| `confirm`（带 code） | 原样 publish（§5-A 改后：先匹配 pending 再发）；**例外：`MCUOTA*` 为 P4 自己生成的 OTA 会话 code，被 P4 内部消费、不上云**（§5-C.4） | ✅ 后端 `handleConfirm` 更新操作日志终态（ok/no） |
| `status`（run_status 变化） | 原样 publish | ✅ `DeviceDataLog` + `ws_push device_event` |
| `event`（业务事件，共 §17 表 92 项） | 原样 publish | ✅ 同上 |
| `event/fault`（NMI/HardFault 现场） | 原样 publish | ✅ 同上 |

**但有以下“上行会被丢掉”的场景（P4 侧需处理或明示，否则管理端会缺数据）**：

| # | 场景 | 后果 | 建议 |
|---|---|---|---|
| G1 | **冷启动**：MCU 先于 P4 连上 MQTT 就发了 `info` → `mqtt_client_publish_async()` 未连接**直接丢弃** | 管理端看不到该设备的 CH32 版本/型号，直到 MCU 下次上电 | 用 H3 启动期缓存覆盖（实现口径见 §5-H.4） |
| G2 | **MQTT/WiFi 断线期间**的 MCU 上行（含 confirm/status/event）全被丢弃（`Async publish dropped (not connected)`） | 管理端设备日志出现空档；confirm 丢 → 后端操作日志停在 pending | 可接受（云端本已断）；如需补齐，P4 可做小容量断线缓存（不建议复杂化） |
| G3 | **发布队列满**：`MQTT_PUB_QUEUE_LEN=32` 且 `xQueueSend(...,0)` 非阻塞 → 积压 >32 条时丢弃（`Async publish queue full`） | 突发上行可能丢（正常业务量远低于此；OTA 的 176 条 confirm 因 ack 流控是稀疏到达，一般不会满） | 监控日志；不建议为 OTA 合并 confirm（会破坏前端流控） |
| G4 | 单条上行 ≥ `MQTT_PUB_DATA_MAX`(32KB) 或 topic >64B | 丢弃 | MCU 上行 ≤120B、topic 约 29B → **实际不可能触发**，仅记录 |
| G5 | **冷启动时 CH32 的“启动事件 + info”必然丢失**（新发现，重点） | ⚠️ 管理端看不到“复位原因/启动日志” | CH32 `main()` 在开机 **毫秒级**即发 `sys_init_ok` / `wdg_enabled` / `boot_rst_iwdg\|soft\|power\|pin` / `app_ready`（§17.1，共 4~6 条）+ 上电 `info`；而 P4 从复位到 `init_uart1()` 需数百 ms、到 `pub_queue` 创建（`GOT_IP` 后 `mqtt_client_init()`）需**数秒~数十秒**。因此：最早几条帧**可能直接丢在串口上**（UART1 还未就绪），后续帧虽被 P4 收到，但 `mqtt_state.pub_queue == NULL` → `mqtt_client_publish_async()` **静默 return false（连日志都没有）**；BLE 回显那时也未连接 → **无任何地方留存**。后果：管理端看不到该设备的**复位原因**（IWDG/软复位/上电/引脚复位）与 CH32 版本——恰是运维排查最需要的信息。 |

**G5 建议**：按 **§5-H.4（H3）启动期上行缓存** 实现（16 槽×128B，MQTT 未就绪时暂存，`MQTT_CLIENT_EVENT_CONNECTED` 后按序补发）——本节与 §5-F2 均以该节为准。
**补充方案（可选，CH32 侧配合）**：CH32 在**本次上电首次收到 `time` 帧**时补发一次 `info`（P4 下发 time 意味着它已同步时间、通常 MQTT 已就绪），可作为“版本信息必达”的兼底。

**未上报的部分（按设计，非缺陷）**：
- **P4 → MCU 的下行帧不上报云端** —— ✅ **已确认（2026-09-10）：不需要留档**。管理端只看**结果**（MCU 上行的 `confirm`/`status`/`event`），不需要看下发过程；因此**不新增下行留档上报**，P4 也不为此改动。
- MCU 的 `status` 只带 `run_status`（CH32 §15.3 已定“事件化精简上报”），设置类字段不回传——以后端 `device_settings` 为准。
- P4 自身 `info`（版本/型号）与 MCU `info`（product/mac/fw）同主题不同载荷，后端按字段区分，不冲突。

---

### 5-H. 四项缺口解决方案（H2 已定稿＝方案②；H1/H3/H4 为建议方案，确认后按 §5-H.6 开工）

> 编号说明：**H1~H4 是缺口编号**，对应小节 §5-H.2 ~ §5-H.5（错位一格，已在各标题里同时标出）。

> 本节把前面散落的阻塞项收敛为 **4 个必须解决的缺口**，给出「根因 → 方案 → 归属 → 工作量 → 取舍」，每项都标了**改动落点**，确认后可直接开工。

#### 5-H.1 速览

| # | 缺口 | 归属与工作量 | 优先级 |
|---|---|---|---|
| **H1** | **time 下发全链路**：P4 从不下发；CH32 睡眠期丢弃 `time` → 时间冻结 → 永远退不出睡眠 | CH32 ~8 行 + P4 ~30 行（组件 `mcu_link`） | ✅ **已完成（2026-09-10，两侧）** |
| **H2** | **CH32 OTA 下发**（**方案②**：云端只给 url，P4 拉取→256B/页分包→串口中继） | P4 ~250 行（组件 `mcu_ota`）；**前端只发一条命令** | ✅ **已完成（2026-09-10）** |
| **H3** | **冷启动启动信息丢失**：MCU 的 `info` + `boot_rst_*` 在 P4 MQTT 就绪前全丢，管理端查不到复位原因 | P4 ~40 行（组件 `mcu_link`；＋CH32 可选 ~5 行） | ✅ **已完成（2026-09-10）**；CH32 侧可选兜底未做（P4 缓存已覆盖） |
| **H4** | **OTA 残留会话“半瘫”**：`ota_active` 无超时 → 非 ota 下行全回 `no`、新 `begin` 被拒 | CH32 ~13 行（＋P4 可选 ~15 行） | ✅ **已完成（v3.19 CH32 侧：30s 自清 + begin 覆盖）**；P4 侧只做了“begin 前 abort”（③），④ 未做 |

---

#### 5-H.2（H1）：time 下发全链路

**根因（两处，缺一不可）**
- P4：`analysis_mqtt_data()` 的 `type=time` 只调 `send_time_to_debug()`（P4 自己的调试查询），**从不下发给 MCU**；
- CH32：`json_dispatch()` 第一句 `if (state == MCU_ST_SLEEP) return;` 拦在 `type=time` 之前 → 睡眠期丢 `time`；而 `current_hour/current_min` **只有 `type=time` 一个来源** → 时间冻结 → `sleep_state_need_sleep()` 恒真 → `APP_SLEEP` 永远不退出。

**方案 A（CH32，必须，~8 行）**：把 `time` 处理**提到睡眠门之前**
```c
/* ★ 时钟同步先于睡眠门：睡眠是“免打扰命令”，不是“停止计时”；
   不动作、不回执 → 不破坏睡眠语义 */
if (!strcmp(type, "time")) { /* 更新 current_hour/current_min */ return; }

if (state == MCU_ST_SLEEP) return;   /* 其余下行：睡眠静默（行为不变） */
```
> 修完后：睡眠期间 P4 仍持续校准时间 → 到达 `sleep_end` 时 `!sleep_state_need_sleep()` 成立 → 自动回到 `APP_IDLE`。

**方案 B（P4，必须，新增组件 `mcu_link` 内的 `mcu_time_send_now()`，~30 行）**
1. **仅 `time_synced == true` 后发送**（未同步不发，避免下发错误时间）；
2. **分钟变化时发一次** `{"type":"time","time":"HH:MM"}\n`（最省流量）；
3. **每 10 分钟兜底重发一次**（防丢帧、防 MCU 复位后长时间等不到时间）；
4. 在 `time_sync_callback()`（SNTP 同步完成）里**立即发一次**，让时间尽快到达 MCU；
5. 与云端 `{"type":"time"}` 不冲突（那是 P4 的 debug 查询，回 `DEBUG/{id}`，不下发 MCU）。

**取舍**：不做 A 则 B 无效（MCU 睡眠期仍丢弃）；不做 B 则 A 无用（P4 根本不发）。两者必须同时做。

---

#### 5-H.3（H2）：CH32 OTA（**方案②**：P4 拉取 → 分包 → 串口中继）

**根因**：P4 的 `type=ota` 只认 `url` 且一律走自升级，没有“给 CH32 升级”的通道。

**方案（已定稿，P4 新增 `main/mcu_ota.c/.h`，~250 行）**
1. **协议**：新增 `target` 字段 —— `{"type":"ota","target":"mcu","url":...,"fw":"x.y","code":"C123"}`；缺省/`"esp32"` 保持现状（**向后兼容**），无 `url` 拒绝（§5-C.1）；
2. **HTTP 拉取**：P4 用 `esp_http_client` 下载 CH32 App bin（≤176 页 = 44KB，入 PSRAM）并校验长度/页数；
3. **分包组帧**：按 **256B/页 + base64(344 字符)** 生成 `begin`/`data`×N/`end`，**CRC16/CCITT** 与 CH32 同算法、每帧带自定 `code`（`MCUOTA*`）；
4. **本地闭环流控**：每帧等 CH32 `confirm ok` 才发下一帧（5s 超时）；`no`/超时 → 会话中止；
5. **结果上报**：用**云端 code** publish `confirm(code, ok|no)`；**过滤掉 `MCUOTA*` 的内部 confirm 上行**（避免 176 条噪音）；
6. **独立任务**：`uart1_send()` 在任务里调用（避开 MQTT 回调阻塞 ~33ms/帧，§5-F15）；会话期拒绝 BLE `uart_debug`（§5-F4）、可暂停 BLE 回显（§5-F16）。

**为何不用“云端逐帧 MQTT 下发”（原方案①）**：MQTT 被当成固件数据面（176 条消息/~70KB）、流控跨三方网络、后端要维护每设备升级会话、总时长受网络往返拖累；而方案②让**前端只发一条 url 命令**（与 ESP32 升级完全一致），复杂度全部落在 P4 一个模块里，CH32 侧**零改动**。

**前提**：CH32 接收链路已可用 → 建议**先用 BLE `uart_debug` 或 PC 串口直连跑通 CH32 §16.5**，再联调 P4 的拉取/分包/中继。

---

#### 5-H.4（H3）：启动期上行缓存（P4 侧）

**根因**：`mqtt_client_publish_async()` 在 `pub_queue == NULL`（MQTT 尚未 `init`）时**静默 `return false`**（连日志都没有）→ MCU 毫秒级发出的 `sys_init_ok`/`wdg_enabled`/`boot_rst_*`/`app_ready`/`info` 全部蒸发，P4 侧无任何留存。

**方案（P4，~40 行）**
1. 新增**启动期上行缓存**：`static char s_boot_cache[16][128]; static uint8_t s_boot_cnt;`
2. 在 MCU 上行唯一入口（现为组件 `mcu_link` 的收行处理；旧址 `analysis_uart_data()` 已删除）发布前判断：若 MQTT 未就绪（`!mqtt_client_is_connected()`，含 `pub_queue` 未创建）→ **存入缓存**；缓存满则**丢弃新帧并计数**（保留最早的启动信息，`boot_rst_*` 正是最早的那几条）；
3. 在 `event_handler.c` 的 `MQTT_CLIENT_EVENT_CONNECTED` 分支：先发 P4 自己的 `info`，**再按序补发缓存**，然后清空缓存；
4. 给 `mqtt_client_publish_async()` 补一条 `"queue not ready, dropped"` 告警日志（当前完全静默，排查困难）。

**关键取舍：只缓存到“首次连接成功”为止**
- 启动窗口（MCU 上电后 P4 连上 MQTT 之前）正是需要保住的信息，缓存 16 条足够覆盖整段启动序列；
- **断线重连期间不缓存**：那时可能积累整轮清扫的大量事件，补发会造成“陈旧事件倒灌”、打乱管理端时序 → 断线丢失按已知限制接受（§5-G2）。

**可选 CH32 侧兜底（~5 行）**：CH32 在**本次上电首次收到 `time` 帧**时补发一次 `info`（P4 能下发 time 说明它已起来且时间已同步），作为“版本信息必达”的额外保障。

---

#### 5-H.5（H4）：OTA 残留会话“半瘫”

**根因**：`ota_active` 只在 `ota_reset()` 中清零，**没有超时**；期间 `json_dispatch()` 的 `if (ota_active) { 回 no }` 会把 `clean/mode/config/time` 全部回 `no` 丢弃，且新 `begin` 也被拒（无法重试升级）→ 只能靠 `abort` 或断电恢复。

**方案（组合拳，推荐 ①②③）**

| # | 改动 | 落点 | 工作量 | 说明 |
|---|---|---|---|---|
| **①** | **会话超时自清**：`if (ota_active && (now - s_last_ota_ms) > 30000) { ota_reset(); report_event_json("ota_timeout"); }` | CH32 `app_periodic()` 内（`report_status_json()` 旁） | ~10 行 | ✅ **已实施（v3.19）**：`OTA_SESSION_TIMEOUT_MS=30000` / `ota_last_ms` / `ota_tick()`；每条 ota 帧刷新计时；超时 `ota_err_cnt++` + 事件 `ota_timeout` |
| **②** | **`begin` 允许覆盖旧会话**：把 `if (ota_active) { 回 no; return; }` 改为先 `ota_reset()` 再开新会话 | CH32 `ota_dispatch()` | ~3 行 | ✅ **已实施（v3.19）**：`begin` 时 `ota_reset()` + 事件 `ota_restart`，不再回 no；新的升级**永远能开始**。代价：后端重复投递 `begin` 会重传（未到 `end` 不置标志、不复位，无风险）。已同步 CH32 文档 §16.2/§17.7 |
| **③** | **P4 在每轮 `begin` 前先发一次 `abort`**（方案②下由 P4 统一做） | P4 `components/mcu_ota` | — | ✅ **已实施（2026-09-10）**：`begin` 前先发一次 `abort`（幂等、不等 ack）；失败收尾再补发一次，避免 CH32 残留会话 |
| ④ | 可选：P4 在 `begin` 被回 `no` 且本地无会话时，自动补发 `abort` 后重试一次 `begin` | P4 `components/mcu_ota` | ~15 行 | ○ 未实施（可选）：现已靠“begin 前 abort + CH32 30s 会话自清 + `begin` 覆盖重开”三道兵，无“半瘫”路径 |

---

#### 5-H.6 实施顺序（按“收益/成本”）

| 顺序 | 改动 | 归属 | 工作量 | 依赖 |
|---|---|---|---|---|
| **1** | H1-A（time 放行）＋ H4-①（会话超时自清）＋ H4-②（begin 覆盖）＋ F10（OTA 期间禁止入睡） | **CH32** | ~25 行 | ✅ **已完成（v3.19，2026-09-10）**：`esp32_comm.c/.h` + `app_state.c`；⚠️ 待 Windows/MounRiver 编译验证 |
| **2** | H3（启动期上行缓存 + 告警日志） | **P4** | ~40 行 | ✅ **已完成（2026-09-10）**：组件 **`mcu_link`**（上行缓存 16×192B + `mcu_uplink_on_connected()` 补发；mqttClient 补 pub_queue 未就绪告警）；MCU 上行入口整体下沉到该组件（原 `main/msg_handler.c` 的 `uart1_rx_callback`/`analysis_uart_data` 已删除）；编译通过 |
| **3** | H1-B（time 定时下发） | **P4** | ~30 行 | ✅ **已完成**：组件内 `mcu_time_send_now()` + 后台任务（200ms 节拍，分钟变化 + 10min 兑底）；`time_sync_callback()` 同步完成即发一次；未同步（`sync_time_is_synced()==false`）不发 |
| **4** | §5-A confirm 对账（3.5s 窗口） | **P4** | ~80 行 | ✅ **已完成**：`mcu_confirm_expect/take/intercept/publish`；UART 任务 vs 后台任务用 portMUX 保护；下发登记→MCU 真回执原样上云→3.5s 未等得兑底回 ok |
| **5** | H2（CH32 OTA：**P4 拉取→分包→中继**，方案②） | **P4** | ~250 行 | ✅ **已完成**：独立组件 **`mcu_ota`**（`mcu_ota_start/busy` + 独立任务）；HTTP 拉取→PSRAM→256B/页 base64+CRC16-CCITT→begin/data×N/end 逐帧等 confirm(5s)；begin 前先发 abort（§5-H.5③）；结果用云端 code 回 confirm；会话期拒 BLE `uart_debug`（F4）。**分层**：`mcu_ota → mcu_link`（内部 confirm 钩子 + confirm 上报），`mcu_link` 不反向依赖 → 无循环依赖 |

> **为什么 CH32 那 20 行排第一**：同时解开“睡眠死锁”与“半瘫”两个最影响体验的问题，且**不依赖任何其它改动**。

#### 5-H.7 需同步修改的其它文档 / 标记

| 文档 | 需同步点 | 触发时机 |
|---|---|---|
| CH32 方案文档 §5.2(3)/§14.2 | `time` 在睡眠态**放行**（仅更新时分，不动作不回执） | ✅ H1-A 实施时已同步（v3.19） |
| CH32 方案文档 §16.2 | `begin` 语义：允许**覆盖**旧会话；新增**会话超时自清**（30s） | ✅ H4-①② 实施时已同步（v3.19）；另新增 §17.7 事件表（`ota_restart`/`ota_timeout`） |
| 本文 §5-B“前置阻塞项”、§5-F9/F10/F11 | 实施完成后标记为**已解决** | ✅ F10/F11 已标（v3.19）；F9 保持“已知限制”（设计如此） |
| 本文 §5-H.6 步骤 2~5（P4 侧） | 完成后标记实施位置 | ✅ 全部已实施（2026-09-10）：新增两个组件 **`components/mcu_link`**（链路层：上行缓存/time/confirm对账/内部钩子）与 **`components/mcu_ota`**（CH32 OTA 中继）；各自 `CMakeLists.txt + <name>.c + include/<name>.h`；`main/config.h` 只 `#include` 两个组件头，`main/CMakeLists.txt` 加 `REQUIRES mcu_link mcu_ota` |
| 部署注意 | 下行帧不再由 P4 “转发成功即回 ok” | 现为“等 MCU 真回执（≤3.5s），超时**静默不上云**”（2026-10-25）；前端按收到 `confirm` 处理即可，超时由 App 侧提示 |

#### 5-H.8 超时/时间常量对照（避免混用）

| 常量 | 值 | 用在哪 | 归属 |
|---|---|---|---|
| **普通命令回执窗口** | **3.5s** | clean/mode/config：P4 等 MCU `confirm`；超时**静默**（不代回 ok） | P4（§5-A） |
| **OTA 单帧等待** | **5s** | CH32 OTA：begin/每帧 data/end 等 `confirm`；超时则中止 | P4（§5-C.2） |
| **CH32 OTA 会话超时** | **30s** | CH32：无 ota 帧超过 30s → 自动 `ota_reset()`（防“半瘫”） | CH32（§5-H.5①） |
| **CH32 回执时效承诺** | **≤3s** | CH32：收到带 code 的命令到发出 confirm 的间隔 | CH32（CH32 文档 §3.2） |
| **前端整体超时建议** | **>90s** | 前端等 `confirm(code, ok|no)` 的最长时间 | 前端（§5-C.6） |
| **帧间隔下限** | **50ms** | 仅当不逐帧等 ack 时才需要 | P4（§5-C.2） |
| **MCU 时间同步周期** | 分钟变化 + 10min 兜底 | time 下发频率 | P4（§5-H.2） |

#### 5-H.9 P4 侧落地结构（2026-09-10 实施后，权威）

> 本小节描述**实际代码结构**；本文 §4 描述的是改造前现状（`analysis_uart_data`/`uart1_rx_callback` 等旧落点）。

```mermaid
flowchart TB
    M["main：只做 type 语义路由 + 装配"] --> O["mcu_ota 组件：OTA 会话（拉取/分包/流控）"]
    M --> L["mcu_link 组件：MCU 唯一通道门 + 云端桥"]
    O -- "lock + send_json_ex" --> L
    L -- "注册收行回调/发帧" --> U["uart1 组件：字节·行分帧"]
    U --> C["CH32"]
```

| 组件/文件 | 职责 | 对外关键接口 |
|---|---|---|
| `components/uart1` | 驱动：UART1 收发、按 `\n` 分帧（上行单行 ≤127B，发送阻塞） | `init_uart1(cb)` / `uart1_send_str()` |
| `components/mcu_link` | **唯一门 + 云桥**：独占注册 uart1 回调；JSON **只解析一次** → ①内部钩子 ②§5-A 对账 ③启动期缓存→MQTT ④sink 通知；下行 `send_json[_ex]()`（TX 互斥、帧原子、会话独占）；time 定时下发 | `mcu_link_init` `mcu_link_send_json[_ex]` `mcu_link_lock_*` `mcu_link_set_internal_confirm_cb` `mcu_link_set_uplink_sink` `mcu_uplink_on_connected` `mcu_time_send_now` `mcu_confirm_expect` `mcu_confirm_publish` |
| `components/mcu_ota` | CH32 OTA 会话：HTTP 拉取→256B/页 base64+CRC16→begin/data×N/end；持通道独占锁；结果用云端 code 回 confirm | `mcu_ota_init`（注册钩子）`mcu_ota_start` `mcu_ota_busy` |
| `main/` | 装配与语义路由：`main.c` 调 `mcu_link_init()`→`mcu_link_set_uplink_sink()`→`mcu_ota_init()`；`msg_handler.c` 按 type 路由并调 `mcu_link_send_json()`；`event_handler.c` 在 MQTT CONNECTED 时调 `mcu_uplink_on_connected()`、SNTP 完成时调 `mcu_time_send_now()` | — |

**三条不变量（重构后由结构保证，而非靠调用方自觉）**：
1. **单写者**：任何 MCU 下行都必须过 `mcu_link_send_json*()` → TX 互斥，帧不会被交织；
2. **单读者**：上行只有 `mcu_link` 一个入口，JSON 只解析一次；
3. **先到先服务/会话优先**：OTA 会话持独占锁期间，其它下行（含 time/BLE 透传/云端命令）被门直接拒绝——`§5-F4` 不再需要 app 层打补丁。

**单向依赖**：`main → mcu_ota → mcu_link → uart1`；`mcu_link` 不反向依赖任何上层（靠钩子/sink 注册），无循环依赖。

---

## 6. 协议/常量对齐速查（与 CH32 §3.3 对照）

| 参数 | CH32 现值（已改） | P4 现值 | P4 需动作 |
|---|---|---|---|
| 波特率/格式 | 115200 8N1 | 115200 8N1 | 无 |
| 下行（P4→CH32） | JSON 行，行长 512 | 原样 JSON + `\n`（无长度上限） | 无（§5-A 只改回执时序） |
| 上行（CH32→P4） | ≤120B，仅 `\n` | `LINE_BUF_SIZE=128`，按 `\n` 回调 | 无 |
| 下行 type 集合 | clean/mode/config/restart/time/ota | 只转 clean/mode/config | +time(§5-B)、+ota cmd(§5-C) |
| 上行 type 集合 | info/confirm/status/event | 原样 publish event topic | confirm 需进 §5-A 对账 |
| 回执 | confirm(code,ok/no) ≤3s | 等 MCU ≤3s；超时静默（2026-10-25） | 无需再改（§5-A） |
| CH32 OTA 下行 | CH32 协议：begin/data/end/abort（一帧≤512B、base64+CRC） | 云端**不再直接下发**这些帧（改由 P4 生成） | 新增 `target:"mcu"` + url，P4 自行拉取并生成帧（§5-C） |
| CH32 版本展示（前端用） | 上电 info.fw 已上云 | 原样透传 | 无需改（前端消费即可） |
| 下行帧长度上限 | CH32 行缓冲 512 | 转发缓冲 `char out[512]`（超限不发+回 no） | 任何下行 <512B；OTA 建议独立加大缓冲（§5-F1） |
| 下行 `code` 长度 | CH32 缓冲 24B（**>23 会截断→回执对不上**） | 无限制 | 后端保证 `code` ≤23 字符（§5-F17） |
| `ota.data.d` | 缓冲 400B（**base64 必须恰好 344 字符 = 256B/页**） | 不校验 | 前端组帧严守一页 256B（§5-F18） |

---

## 7. 改动文件清单（P4，预计）

| 文件 | 改动 |
|---|---|
| `main/msg_handler.c` | `analysis_mqtt_data`：config/mode/clean 分支接入 pending（§5-A）、ota 新增 `target:"mcu"` 分支（§5-C）；**【实施后】MCU 上行第一跳（`uart1_rx_callback`/`analysis_uart_data`）已删除**，下行统一走 `mcu_link_send_json()`；仅保留 `mcu_raw_uplink_handler()`（BLE 调试镜像，注册给 mcu_link 的 uplink sink） |
| `components/mcu_link/`（新增） | **唯一门+云桥**：上行缓存（§5-H.4）/ time 下发（§5-H.2）/ confirm 对账（§5-A）/ 内部钩子与 uplink sink / 下行 `send_json[_ex]` + 通道独占锁 |
| `components/mcu_ota/`（新增） | CH32 OTA：HTTP 拉取固件 → 256B/页 base64 分包 → 逐帧 `send_json_ex` + ack 流控（本地闭环）→ 结果上报（§5-C / §5-H.3） |
| `main/main.c` | 装配：`mcu_link_init()` → `mcu_link_set_uplink_sink(mcu_raw_uplink_handler)` → `mcu_ota_init()`；删除 `UART1 Ready!`（§5-E1）→ ✅ 已实施 |
| `main/config.h` | 只 include 两个组件头（`mcu_link.h`/`mcu_ota.h`），不再直接依赖 `uart1.h`（组件私有） |
| `main/event_handler.c` | ✅ 已实施：`MQTT_CLIENT_EVENT_CONNECTED` 调 `mcu_uplink_on_connected()` 补发启动期缓存（§5-H.4）；`time_sync_callback` 调 `mcu_time_send_now()`（§5-H.2） |
| `components/mqttClient/mqttClient.c` | ✅ 已实施：`mqtt_client_publish_async()` 在 `pub_queue==NULL` 时补告警日志（原完全静默，§5-H.4） |
| `components/uart1/` | 默认不改（行缓冲 128 仍够用；下行由 `mcu_link` 的 `MCU_LINK_TX_MAX=640` 先做长度校验） |

> 实施顺序建议：**以 §5-H.6 为准**（CH32 三个小改动→P4 启动缓存→time 下发→confirm 对账→OTA 中继）；5-D 视产品需要另行立项。前端（后端/App）部分由用户并行自理，仅需按 §5-C.6 契约对接。

---

## 8. 验收建议

1. **上行闭环（应已通过，回归即可）**：MCU 上电发 `info`、命令回 `confirm`、状态变化发 `status`、业务日志发 `event` → 管理端设备日志可查（P4 零改动即可通，主要回归）。
2. **confirm 协调**：串口/云端触发带 code 的 clean/mode/config：
   - 空闲态 → P4 只发一条 confirm（= MCU 的 ok，3s 内）；
   - busy 态（MCU 清扫/复位中触发）→ P4 发布 MCU 的 `confirm no`（code 原样）；
   - 睡眠态 → **3.5s 静默超时，不上云**（App 8s 后提示失败，不再假成功）；
   - 观测：同一 code 只产生一条 confirm（无 P4 ok + MCU no 双发）。
3. **time 下发**：SNTP 同步后，P4 串口/逻辑日志能看到周期下发 `{"type":"time","time":"HH:MM"}`；拔网重连后恢复下发。
4. **CH32 OTA（设备端验收）**：A) 先用 BLE `uart_debug`/PC 串口按 CH32 §16.5 验证 CH32 侧接收链路；B) 再从 `device/{id}/cmd` 下发一条 `{"type":"ota","target":"mcu","url":...,"code":"C123"}` → 验证：P4 下载成功→逐帧推送（每帧等 confirm）→ `end` 后 CH32 复位搬运新固件→ P4 回 `confirm(C123,ok)`；失败分支（错误 url/超限/CH32 回 no/MCU 睡眠超时）均应回 `confirm(C123,no)` 且不损坏设备。完整“前端→P4→CH32”端到端验收由用户（前端）配合进行。
5. **睡眠/时间回归（阻断项验收）**：先修 §5-B 前置阻塞项，再用紧凑睡眠窗口（如 22:00~22:05）验证：P4 持续下发 time → MCU 到点**能自动退出睡眠**（不再时间冻结）；同时确认睡眠期间 MCU 对 clean/mode/config 仍静默不回执、P4 静默超时不上云（§5-F8）。
6. **冷启动一次性信息**：设备冷启动后确认管理端/云端能看到 CH32 的 `info` **与启动事件（含 `boot_rst_*`）**（验证 §5-H.4（H3）启动期缓存是否生效）。

---

## 9. 风险与回退

| 风险 | 缓解 |
|---|---|
| §5-A 改回执时序影响 App 提示节奏 | 正常回执不变；超时改为静默（2026-10-25）→ App 8s 超时提示，无假成功；带 code 才走新逻辑，无 code 老指令行为不变 |
| §5-C 与 P4 HTTP OTA 的 type 冲突 | 按 `target` 分流（缺省/`"esp32"` → P4 自升级；`"mcu"` → CH32），**向后兼容**且互不干扰（§5-C.1） |
| 后端固件托管/分包 | **方案②下后端无需分包**：只需托管 CH32 的 App bin 并生成 url（与 ESP32 升级完全一致） |
| 时间源未同步就下发错误时间 | 仅在 `time_synced==true` 后下发；重配网/断网自动恢复 |
| UART1 行缓冲/丢帧 | 上行 ≤120B 已配套；如实测需放大再同步改 uart1 |
| CH32 OTA 命令被误当 P4 自升级 | 严格按 `target` 判定（缺省＝espp32，保持现状），无 `url` 直接拒绝（§5-C.1） |
| 固件搞错（把错误 bin 喂给 CH32） | P4 校验下载长度/页数（≤176 页）；CH32 侧 `iap_finalize()` 首向量校验为最后防线（§5-H.3） |
| OTA 期间与 P4 自升级并发 | 两芯片升级互不阻塞；建议前端串行下发（§5-C.5） |
| **睡眠态丢弃 time → 无法按时间唤醒（P0）** | CH32 侧把 `time` 处理移到睡眠门之前（§5-B 前置阻塞项）；未修复前不建议启用睡眠时段功能 |
| MCU info 冷启动丢失 / P4 重启后状态不同步 | P4 缓存 info 并在 MQTT 连上后补发（§5-F2/F3） |
| 下行帧超 512B 被静默不发（仅日志） | 云端下发的 config 限长；P4 自己生成的 OTA 帧不走该缓冲（§5-F1） |
| 睡眠时段升级 CH32 必失败（不能OTA） | 前端提示“睡眠中不可升级”；或 CH32 侧改睡眠态对 ota 回 no 快速失败（§5-F9）；**F10 已保证会话开始后不会入睡（v3.19）** |
| OTA 中途跨入睡眠时段导致升级中断 | ✅ **已消除（v3.19，F10）**：CH32 `ota_active` 时禁止进入 APP_SLEEP；失败仍可安全重试 |
| **CH32 OTA 残留会话导致设备“半瘫”**（非 ota 全回 no、新 begin 被拒） | ✅ **已消除（v3.19，F11/H4-①②）**：CH32 30s 无帧自动中止 + `begin` 覆盖重开；P4 侧可选 abort+重试为双保险 |
| 缺 `code` 导致 OTA 回执无法对账 | 方案②下由 P4 生成帧（自带 `MCUOTA*` code）；云端只需保证其 `code` ≤23（§5-F12/F17） |
| `code` 超 23 字符被 CH32 截断 → 回执对不上 | 后端限长 + P4 转发前校验告警（§5-F17） |
| `ota.data.d` 非 344 字符（非 256B/页）→ 升级必失败 | 前端组帧严守一页 256B（§5-F18） |
| 重复下发导致重复执行（`clean` 非幂等） | P4 加短窗 code 去重（§5-F19） |
| **冷启动 MCU `info` 丢失**（管理端看不到 CH32 版本） | P4 缓存 info 并在 MQTT 连上后补发（§5-G1） |
| 断线期间 MCU 上行全丢（管理端日志空档、操作日志挂 pending） | 已知限制；如需补齐可加小容量断线缓存（§5-G2） |
| **冷启动 CH32 启动事件/复位原因丢失**（管理端排查缺关键信息） | P4 加“启动期上行缓存”并在 MQTT 连上后补发（§5-G5） |

---

*本文件为 CH32 方案（`V30_ONE_State_P4/docs/CH32串口对接P4改造方案.md` v3.18）的 P4 侧配套文，存放于本工程 `p4_-cam/docs/`。P4 代码未开始改动。*
