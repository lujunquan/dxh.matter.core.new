# 代码架构与开发指南

本文面向本仓库的日常开发：代码怎么分层、运行时怎么流转、改一个功能要动哪些文件。
构建与运行命令见 [BUILD.md](BUILD.md)，总体设计见 [DESIGN.md](DESIGN.md)，
分层与数据流速览见 [ARCHITECTURE.md](ARCHITECTURE.md)。

> 阅读顺序建议：第 1–4 节建立整体印象 → 第 5–7 节看实现 → 第 8 节按任务查配方
> → 第 9 节动手前过一遍约束清单。

---

## 1. 工程目标与当前状态

把 DUWI 生态里的设备与群组，以 Matter **桥接设备**（bridged device）的形式
暴露给 Apple Home / Google Home / Alexa / Home Assistant 等控制器。每个
可发布实体对应一个**动态 endpoint**，挂在 Aggregator endpoint 1 下。

桥接器是**一个 C++ 可执行文件**（`dxh-matter-bridge`），进程内有两个运行时域：
**HostRuntime**（主机业务：云/LAN/MQTT/RPS、SQLite、命令路由、日志、OTA、本地
管理 HTTP）与 **MatterRuntime**（Matter 线程、动态 endpoint、cluster、上报）。

| 能力 | 状态 |
|---|---|
| HostRuntime：配置加载、云登录、全量对账、状态合并、命令路由 | 已完成 |
| 四路数据通道：云 HTTP / RPS WS / LAN UDP / MQTT 云通道 | 已完成 |
| 38 设备 type / 14 群组 type → 27 profile 映射与命令构造 | 已完成 |
| Matter 动态 endpoint / 25 种 `DeviceKind` / BDBI / 属性上报 | 已完成 |
| 持久 endpointId 分配（3..0xFFFE，不复用）、255 活跃容量 | 已完成 |
| 本地管理 HTTP、日志上传、单二进制 OTA、setup PIN 持久化 | 已完成 |
| 桥接器节点名 `DUWI Bridge <短码>`（DNS-SD DN + EP0 NodeLabel） | 已完成 |
| 真实控制器验收、Linux ARM 真机长期验收 | **未完成** |
| 硬件 LED / 掉电检测 / IP-MAC 变化事件 | **未实现** |
| 生产 VID/PID、DAC 证书 | 待替换（当前 `0xFFF1` / `0x8001`） |

**定位**：out-of-tree。`third_party/connectedhomeip` 是只读 git submodule；
本工程拥有构建入口、数据模型、产品配置和全部桥接逻辑。

---

## 2. 代码地图

```
src/
├── model/                          SDK 无关领域模型
│   ├── EntityTypes.h/.cpp          StableUid(128-bit)、EntityKind、ProfileId、EntityRecord、
│   │                               EntityState（partial merge 语义）、SourceKey、HostAvailability
│   ├── ProfileValidation.h/.cpp    发布前校验：必填状态、取值范围（IsStatePublishable）
│   ├── UnitConversions.h/.cpp      规范单位 ↔ Matter 单位（温度/湿度/亮度/色温/HS 等）
│   ├── ProfileTraits.h             profile 元数据单一来源（名称/DeviceKind/group/必填状态/命令能力）
│   └── DeviceTypes.h               桥接设备描述：DeviceKind(25 种)、各状态 struct、
│                                   DeviceState(variant)、DeviceDescriptor
├── duwi/                           SDK 无关 DUWI 协议原语（无 I/O）
│   ├── Crypto.* / Json.* / JsonValue.*
│   ├── Signatures.* / Mqtt.* / MqttCodec.* / MqttClient.*
│   ├── UdpPackage.* / ApiPayloads.* / Url.* / TransportError.h
│   ├── HttpClient.* / NetInternal.* / WebSocketClient.*
│   └── CloudApi.*                  云 HTTP API 封装（凭据/URL 全注入）
├── host/                           SDK 无关主机运行时
│   ├── HostRuntime.h/.cpp          主机运行时核心（对账/RPS/LAN/MQTT/命令/绑定/控制模式）
│   ├── EntityCatalog.*             实体目录与 revision/事件
│   ├── DeviceStateMapper.*         云端 JSON value → 规范 EntityState
│   ├── DeviceCommandBuilder.*      规范控制请求 → DUWI commands
│   ├── StateStore.*                领域 SQLite（schema v4 + 迁移/备份）
│   ├── EventQueue.*                有界事件队列
│   ├── RpsClient.* / LanUdpService.* / MqttCloudService.*
├── platform/                       SDK 无关平台层
│   ├── HostConfig.* / AppConfig.*  运行时 YAML 配置加载与解密
│   ├── Log.* / LogUploader.*       DXH_LOG 宏/LogBootstrap/JSON 日志/轮转/traceId/HTTP 上传
│   ├── OtaManifest.* / OtaInstaller.* / OtaBootGate.* / OtaCloudUpdater.*
│   ├── SetupPasscode.*             首次生成并持久化 Matter setup PIN
│   ├── HostPower.* / SecureRandom.*
├── bridge/                         Matter 语义层（依赖 SDK）
│   ├── MatterRuntime.h/.cpp        记录 → 动态 endpoint 投影、命令 sink、revision/hostEpoch 排序
│   ├── MatterRuntimeMapping.h      EntityRecord → DeviceDescriptor（SDK 无关）
│   ├── BridgeEndpointManager.*     动态 endpoint 模板/分配/删除、BDBI 注册、发布恢复
│   ├── BridgedDevice.h/.cpp        BridgedDevice 基类 + 25 个设备族子类（cluster 镜像/回调）
│   ├── BridgedAttributeAccess.*    ember 外部属性读写回调 + 写 handler 转发
│   ├── EndpointIdAllocator.*       持久 endpointId 分配（SDK 无关）
│   ├── EndpointPublicationJournal.* endpoint 发布变更日志（SDK 无关）
│   └── BridgeNodeName.*            "DUWI Bridge <短码>" 命名与 EP0 NodeLabel 种子
└── app/                            组合根
    ├── main.cpp                    SetupPasscodeArguments → ChipLinuxAppInit → 主循环
    ├── BridgeApplication.h/.cpp    ApplicationInit/ApplicationShutdown 生命周期
    ├── HostBridge.h/.cpp           两运行时接线：host worker 线程、发布定时器、本地 HTTP/OTA 启停
    ├── MatterAdmin.h/.cpp          配网窗口/onboarding/fabric/factory reset 管理接缝
    ├── LocalAdminHttp.h/.cpp       本地管理 HTTP（loopback + 可选 bearer token）
    ├── SetupPasscodeArgs.h/.cpp    setup PIN 注入命令行
    └── BridgeConfigurationManager.* Commissionable 设备名（DNS-SD DN）重写
tests/                              宿主单测（TestSupport.h/HostRuntimeTestFixture.h/lib/common.sh 共用）+ in-process Matter 容量 harness
zap/dxh-bridge.zap                数据模型源文件（输入）
zap/dxh-bridge.matter             由 ZAP 生成的 IDL（输入，必须提交）
config/CHIPProjectAppConfigCommon.h         公共编译期参数（动态 endpoint 数量）
config/env/test/CHIPProjectAppConfig.h      测试环境（CSA 测试 VID/PID）
config/env/prod/CHIPProjectAppConfig.h      正式环境（DUWI VID/PID）
```

分层依赖是单向的：

```
        ┌──────────── src/app ────────────┐
        │ main / BridgeApplication / HostBridge │
        └───────┬───────────────┬─────────┘
                │               │
                ▼               ▼
        ┌── src/bridge ──┐   ┌── src/host ────┐
        │ endpoint/BDBI  │   │ HostRuntime    │
        │ 属性读写/上报   │   │ StateStore/…   │
        └───────┬────────┘   └───┬───────┬────┘
                │          ┌─────▼──┐ ┌──▼──────────┐
                │          │ src/duwi│ │ src/platform │
                │          └────┬───┘ └──┬───────────┘
                └────────┬──────┴────────┘
                         ▼
                   ┌─ src/model ─┐
                   └─────────────┘
```

硬性规则：

- `src/model`、`src/duwi`、`src/host`、`src/platform` **不得** include
  connectedhomeip 头文件（`tests/check_repo_invariants.sh` 检查）。
- `src/bridge` 不得 include `src/host`/`src/duwi`/`src/platform`；它只认识
  `model::EntityRecord`/`model::DeviceDescriptor`。
- 只有 `src/app` 同时持有 HostRuntime 与 MatterRuntime 并负责接线。

---

## 3. 运行时总览

### 3.1 启动 / 关闭

```
main()                                      src/app/main.cpp
 ├─ SetupPasscodeArguments                  读/生成 SQLite t_setup_pin → --passcode
 ├─ ChipLinuxAppInit(argc, argv)            SDK：平台层、CHIP Server、配网参数
 │    └─ ApplicationInit()                   → BridgeApplication::Init()
 │         ├─ BridgeEndpointManager::Initialize()
 │         │    ├─ 计算 fixed endpoint 数量，动态起点 = lastFixed + 1 (=3)
 │         │    └─ 禁用最后一个 fixed endpoint（ZAP placeholder，endpoint 2）
 │         ├─ HostBridge::CreateFromEnvironment()
 │         │    ├─ LoadDefaultHostConfig / AppConfig 失败 → LogBootstrap 写 stderr → nullptr（fail fast）
 │         │    ├─ 初始化 Logger（DXH_LOG_*）+ ChipLog 重定向 + LogUploader
 │         │    └─ host::MakeHostRuntimeOptions(...)
 │         ├─ InstallCommissionableDeviceName("DUWI Bridge <短码>")
 │         ├─ SeedBridgeNodeLabel(短码)               (EP0 NodeLabel)
 │         ├─ MatterRuntime::Initialize()             (安装写/命令 handler)
 │         └─ HostBridge::Start()                     (创建 host worker 线程)
 │              ├─ (可选) OtaBootGate
 │              ├─ HostRuntime::Initialize()
 │              ├─ RestoreEndpointPublication + ApplySnapshot（投递 Matter 线程）
 │              └─ LocalAdminHttp / MatterAdmin / 周期 Drain
 └─ ChipLinuxAppMainLoop()                   Matter 事件循环（主线程）
      └─ 退出时 ApplicationShutdown()        → BridgeApplication::Shutdown()
           HostBridge::Stop() → MatterRuntime::Shutdown()
           → 丢弃 teardown 期间的发布变更 → 释放
```

`BridgeApplication` 只实现 SDK 要求的 `ApplicationInit()` /
`ApplicationShutdown()` 两个钩子；配置缺失/不可解析时 `ApplicationInit` 记录错误、
停止事件循环，`main()` 返回退出码 1（没有 mock 设备回退）。

### 3.2 两个方向的数据流

**主机 → 控制器（状态上报）**

```
HostRuntime（host worker 线程）
   │  EventSink(shared_ptr<const EntityRecord>)
   ▼
HostBridge 队列 → PlatformMgr().ScheduleWork → Matter 线程
   ▼
MatterRuntime::ApplyRecord / ApplySnapshot
   ├─ 新/变更记录：CreateDevice + BridgeEndpointManager::AddDevice
   ├─ 移除记录：RemoveDevice（BDBI 注销 + 清 endpoint + allocator tombstone）
   └─ 状态变化：BridgedDevice::ApplyXxx() → cluster 更新 / changed callback
   ▼
订阅者收到 ReportData
```

**控制器 → 主机（写命令）**

```
Matter Write / Invoke（Matter 线程）
   ▼
BridgedAttributeAccess / BridgedDevice 集群回调
   │  MatterRuntime 安装的 handler
   ▼
MatterRuntime::CommandSink → HostBridge::EnqueueCommand
   ▼  (host worker 线程)
HostRuntime::SubmitCommand
   │  HostControlMode/网络状态选路 → 云 API 或 LAN UDP
   │  DeviceCommandBuilder 构造 DUWI commands
   ▼
结果异步记录；状态回流走上面的“主机 → 控制器”路径
```

关键语义：**写命令不会乐观更新 Matter 侧状态**。命令成功只表示主机侧已接受；
真正的状态由 HostRuntime 的对账/推送回报后写入。设备离线/不可用时不伪造状态：
保持最后有效值并置 `Reachable=false`。

### 3.3 属性有两套存储模型

这是读代码时最容易困惑的点：

| Cluster（动态 endpoint） | 存储/实现方式 | 读 | 写 | 上报 |
|---|---|---|---|---|
| `OnOff` 等多数集群 | ember **external storage** | `emberAfExternalAttributeReadCallback` | `emberAfExternalAttributeWriteCallback` | 业务代码显式调 `MatterReportingAttributeChangeCallback` |
| `TemperatureMeasurement`、`RelativeHumidityMeasurement`、`OccupancySensing`、`AirQuality`、`ConcentrationMeasurement`、`FanControl`、`WindowCovering`(code-driven 部分)、`Thermostat` 等 | SDK **code-driven cluster** | cluster 内部状态 | 按集群 | SDK setter 内部触发 |
| `BridgedDeviceBasicInformation`（BDBI） | SDK **code-driven cluster**，运行时注册 | cluster 内部状态 | node-label 走 delegate | cluster 自行上报 |

所以 `MatterRuntime::ApplyState()` 里不同设备子类的更新动作不同：external 存储的是
“通知 IM 有变化”，code-driven 的是“把新值写进 cluster”。

---

## 4. 模块详解

### 4.1 `src/model`

- `ProfileTraits.h`：`ProfileId` 的单一元数据表，`ProfileName`、`DeviceKindForProfile`、
  `IsGroupProfile`、`IsKnownProfile`、`SupportedCommandFields` 与 `ProfileValidation` 的必填字段
  规则都由它派生；新增 profile 时优先只改这一处和其类型映射。
- `EntityTypes.h`：v2 的规范实体模型。`EntityRecord` 带 `hostEpoch`、`revision`、
  `stableUid`、`sourceKey`、`present`、`name`、`profile`、`profileRevision`、
  `online`、`availability`、`state`（`std::optional` 字段组成的 partial state）、
  `metadata`。
- `ProfileValidation.h`：`IsStatePublishable(profile, state)`——必填状态缺失或越界
  的记录不发布 endpoint（新记录进入 pending，已发布记录保持最后有效值并
  `Reachable=false`）。
- `UnitConversions.h`：规范单位（0.01°C、%RH、0..100%、开尔文、mired、hue/sat）
  与 Matter 属性单位之间双向换算，非法值返回 `nullopt`。
- `DeviceTypes.h`：桥接层内部使用的设备描述。`DeviceKind`（25 种，覆盖灯/开关/
  插座/调光/色温/RGB/窗帘/空调/地暖/新风/各类传感器/遥控器/群组）、每种设备的状态
  struct、`DeviceState`（variant，当前持有的类型即 kind）、`DeviceDescriptor`
  （physicalId/name/location/reachable/state）。

### 4.2 `src/duwi` — DUWI 协议原语

对齐 Go 基线 `dxh.homekit.core` 的纯函数与客户端，全部不 include SDK：

| 文件 | 职责 |
|---|---|
| `Crypto.*` | hex/MD5/AES-CBC/PKCS#7（key=hexDecode，IV=MD5(key)） |
| `Json.*` / `JsonValue.*` | 保序 JSON 解析/序列化；Go 风格字符串转义 |
| `Signatures.*` | HostLogin `authCode`、云 API 签名、RPS LINK/BIND 帧 |
| `Mqtt.*` / `MqttCodec.*` / `MqttClient.*` | MQTT 3.1.1 凭据派生、编解码、自研客户端（重连/订阅 5 主题） |
| `UdpPackage.*` / `ApiPayloads.*` | LAN UDP 帧 `FAAF…FBBF`；批量命令 JSON 体 |
| `HttpClient.*` / `NetInternal.*` / `WebSocketClient.*` / `Url.*` / `TransportError.h` | HTTP/1.1+TLS、RFC6455 ws/wss（强制校验证书，无跳过开关）与共用 `TransportError` |
| `CloudApi.*` | 云 HTTP API：登录/token/设备/群组/批量命令 |

### 4.3 `src/host` — 主机运行时

- **`HostRuntime`**（约 3.7k 行，全仓最大）：
  - `Initialize()`：打开 SQLite、执行迁移、生成 `hostEpoch`、加载实体；
  - `SynchronizeOnce()`：调云登录 + 全量拉取设备/群组，`DeviceStateMapper` 映射后
    按同步身份（`model::SameEntityIdentity`：LAN 设备为 terminalSequence+routeNum，
    群组/虚拟设备为 objectNo）对账：已有记录更新基础信息（名称/online/源键/路由等），
    profile 相同则 `MergeState` 合并状态，profile 变化保留旧 profile/state 并给 warning；
    新记录分配 stableUid 加入；不在同步清单中的本地 catalog/pending 记录从
    `EntityCatalog` 与 StateStore 删除（`DeleteEntities`，最终以同步数据为准）；
  - `DrainRpsEvents()` / `DrainLanEvents()` / `DrainMqttEvents()`：推送通道的状态
    回填与 MQTT 命令/回执处理；
  - `SubmitCommand()`：按 `HostControlMode` 与网络状态选云端或 LAN，构造命令、
    异步完成；
  - 绑定表（binding）/控制模式持久化、网络探测、`SaveEndpointPublication` 等。
  - 生命周期约定：所有调用都在 host worker 线程；`Initialize()` 成功后调用
    `SetEventSink` 再取 `Snapshot()`。
- **`EntityCatalog`**：实体集合 + 每实体 revision，`ApplyState()` 做 partial merge，
  变更后通过 `EventSink` 发出新的完整记录；`Snapshot()` 给 Matter 侧。
- **`DeviceStateMapper`**：云端/群组 JSON `value` → 规范 `EntityState`（按 profile
  解析、单位换算、未知值不伪造）。
- **`DeviceCommandBuilder`**：规范控制请求 → DUWI `commands` 数组
  （`{"code":...,"value":...}`，对齐 Go 字段顺序；遥控器按键不做同值短路）。
- **`StateStore`**：领域 SQLite，schema v4（`t_entity`、`t_endpoint_publication`、
  `t_binding`、`t_setup_pin`、`t_schema_migration`）；`t_entity` 的元数据为关系列，
  `EntityState` 整体存 `state_json`（`state_version` 标识编码版本），JSON
  编解码/校验在 StateStore 内完成；版本化迁移 + 自动备份。
- **`EventQueue`**：有界队列。
- **`RpsClient`**：RPS WebSocket 状态机（Disconnected→Connecting→Linking→Binding→Bound），
  收 `Duwi.RPS.DeviceValue/DeviceGroupValue`。
- **`LanUdpService`**：IPv4 UDP 监听 + 组播、帧解密/事件、ACK/重试/心跳发送。
- **`MqttCloudService`**：MQTT 云通道生命周期、5 个主题订阅、解密与回复发布、
  `Tick()` 健康检查、系统命令分发。

### 4.4 `src/platform` — 平台层

- `HostConfig.*`：`hostconfig.yaml` k1..k6（k2/k3 AES 解密；`shortCode`=k1）。
- `AppConfig.*`：`appconfig.yaml` 各节解析与解密。
- `Log.*` / `LogUploader.*`：`DXH_LOG_*` 宏（`LoggerForLevel` 先做级别过滤）、
  `LogBootstrap()`（Logger 安装前写 stderr 的 `[bootstrap]` 行）、JSON 行日志
  （`logs/log.log`，按 `systemConfig.logReportLevels` 过滤、轮转与保留）、控制台输出
  （Debug/Develop）、线程级 `ScopedTraceId`、Matter SDK `ChipLog` 重定向、HTTP 上传。
  自有代码统一使用 `DXH_LOG_*`，不再直接调用 `ChipLog*`；详见 [LOGGING.md](LOGGING.md)。
- `OtaManifest.*` / `OtaInstaller.*` / `OtaBootGate.*` / `OtaCloudUpdater.*`：
  单二进制 OTA（manifest 校验、staging、原子切换、试运行确认/回滚、云下载）。
- `SetupPasscode.*`：首次启动随机生成合规 PIN 存 SQLite `t_setup_pin`。
- `HostPower.*` / `SecureRandom.*`：系统重启辅助、CSPRNG（stableUid/hostEpoch）。

### 4.5 `src/bridge` — Matter 语义层

- **`MatterRuntime`**：记录 → endpoint 投影核心。
  - `ApplySnapshot/ApplyRecord`（Matter 线程）：按 revision 排序、去重；
    支持/可发布记录 → `CreateDevice` + `BridgeEndpointManager::AddDevice`，
    移除/缺席 → `RemoveDevice`；不可发布不建 endpoint。
  - `PostApplyRecord/PostApplySnapshot`：任意线程调用，经 `ScheduleWork`
    投递 Matter 线程。
  - `SetCommandSink`：接收各 cluster 的写命令并回调上层（`HostBridge`）。
  - `Initialize/Shutdown`：安装/清除 `BridgedAttributeAccess` 与
    `BridgedWindowCovering` 的写命令 handler。
- **`MatterRuntimeMapping.h`**（SDK 无关）：`DeviceKindForProfile()`、
  `IsRecordReachable()`、`MapRecordToDeviceDescriptor()`（含单位换算与
  `physicalId = ToUniqueId(stableUid)`）。
- **`BridgeEndpointManager`**：动态 endpoint 管理。`Initialize()` 计算动态起点并
  禁用 placeholder；`AddDevice()` 按 `DeviceKind` 选择 endpoint 模板/device type
  列表，取持久 endpointId，创建动态 endpoint，注册 BDBI（失败完整回滚）；
  `RemoveDevice()` 逆序注销；`RestoreEndpointPublication()` 恢复持久映射；
  endpointId 来自 `EndpointIdAllocator`，变更经 `EndpointPublicationJournal` 通知。
- **`BridgedDevice`**：基类持有 BDBI 与设备元数据；25 个设备族子类维护 cluster
  镜像状态与 `Apply*` / 写回调。子类只处理状态变化和变更通知。
- **`BridgedAttributeAccess`**：ember 外部属性读/写回调；`maxReadLength` 必须
  精确匹配属性宽度，否则返回 `Failure`。写命令经函数指针转发给 MatterRuntime。
- **`EndpointIdAllocator` / `EndpointPublicationJournal`**（SDK 无关）：
  endpointId 3..0xFFFE 持久单调、不再复用；发布变更日志。
- **`BridgeNodeName`**：显示名 `DUWI Bridge <短码>` 的构造与 EP0 NodeLabel 种子。

### 4.6 `src/app` — 组合根

- **`main.cpp`**：`SetupPasscodeArguments` → `ChipLinuxAppInit()` →
  `ChipLinuxAppMainLoop()` → 根据 `BridgeApplication::InitFailed()` 返回退出码。
- **`BridgeApplication`**：生命周期钩子与 v2 路径启动/关闭（初始化 endpoint
  manager、创建/启动 `HostBridge`、安装节点名、初始化 MatterRuntime）。
- **`HostBridge`**：v2 组合根。
  - 一个 host worker 线程是唯一操作 HostRuntime/SQLite/网络客户端的线程；
  - 启动批次：恢复持久 endpoint 发布记录 + 应用初始快照（投递 Matter 线程）；
  - 事件/命令/发布在两条线程间通过有界队列交接；
  - 启停本地管理 HTTP 与 OTA gate（`DXH_OTA_ROOT` 可选）。
- **`MatterAdmin`**：HTTP 线程 → Matter 线程的配网窗口/onboarding/fabric/
  factory reset 管理接缝，带超时和结果语义。
- **`LocalAdminHttp`**：本地管理 HTTP（默认 127.0.0.1:10001；`DXH_ADMIN_TOKEN`
  时要求 Bearer token；仅 GET/POST；请求大小/超时上限）。
- **`SetupPasscodeArgs`**：在 `ChipLinuxAppInit` 之前把 SQLite 中持久化的 setup
  PIN 注入命令行。
- **`BridgeConfigurationManager`**（`dxh::app`）：`SetConfigurationMgr` 安装的自定义
  `ConfigurationManagerImpl`，在配网发现阶段提供 mDNS `DN` 记录
  （`DUWI Bridge <短码>`）。

---

## 5. Matter 数据模型（ZAP）

数据模型源：[zap/dxh-bridge.zap](../zap/dxh-bridge.zap)，生成的 IDL
[zap/dxh-bridge.matter](../zap/dxh-bridge.matter) 是 codegen 的输入，两者都必须提交。

| Endpoint | 内容 | 运行时 |
|---|---|---|
| 0 | Root device（Descriptor、AccessControl、BasicInformation、网络/诊断、OperationalCredentials…） | 正常 |
| 1 | Aggregator：Identify + Descriptor | 正常；所有桥接设备的 parent |
| 2 | ZAP **placeholder**：集中声明动态 endpoint 用到的 cluster | **启动后被禁用**，仅用于生成 cluster 实现 |
| 3..0xFFFE | 动态 endpoint（最多 255 个同时活跃） | 运行时按主机记录创建；endpointId 持久不复用 |

为什么需要 placeholder：`DECLARE_DYNAMIC_*` 只提供属性元数据，cluster 的实现和
回调注册由 codegen 根据固定 endpoint 生成。动态 endpoint 用到的每个 cluster
都必须先在某个固定 endpoint（endpoint 2）上存在：

> **新增动态 cluster 时，必须同时在 endpoint 2 加入该 cluster，并重新生成
> `.matter`**，否则会出现“endpoint 可见但属性读写全 Failure”。

Endpoint 数量有两个同步点：

- `config/CHIPProjectAppConfigCommon.h` 的 `CHIP_DEVICE_CONFIG_DYNAMIC_ENDPOINT_COUNT`
- `zap/BUILD.gn` 的 `-DDYNAMIC_ENDPOINT_COUNT=`

改一处必须改另一处（`tests/check_repo_invariants.sh` 会检查）。

---

## 6. 线程、生命周期与内存

| 线程 | 来源 | 允许做什么 |
|---|---|---|
| Matter 线程 | `ChipLinuxAppMainLoop` / `PlatformMgr().RunEventLoop()` | 所有 SDK 对象、cluster、属性、endpoint、`BridgedDevice`/`MatterRuntime` |
| host worker 线程 | `HostBridge::ThreadMain` | 唯一调用 `HostRuntime`、`StateStore`、`CloudApi`、RPS/LAN/MQTT 客户端 |
| 网络/服务线程 | RpsClient / LanUdpService / MqttCloudService / LogUploader | 仅投递事件/消息 |
| 本地管理 HTTP 连接线程 | `LocalAdminHttp` | 读缓存快照；改 Matter 的经 `MatterAdmin` 投递 |

跨线程规则：

- Matter 对象只能由 Matter 线程访问；跨线程更新走 `PlatformMgr().ScheduleWork`
  或 `SystemLayer().ScheduleLambda`。
- `HostRuntime`/`StateStore` 只能在 host worker 线程调用；结果通过
  `HostBridge` 队列或 `MatterRuntime::PostApplyRecord` 投递。
- 禁止在 Matter 线程做阻塞 IO（网络/SQLite 在 host worker 线程）。
- 关闭顺序：`HostBridge::Stop()`（停发布定时器 → 交接发布变更 → join host
  worker → 清命令 sink）→ `MatterRuntime::Shutdown()`（移除 endpoint、清写
  handler）→ 丢弃 teardown 期间产生的发布变更。

所有权：

- `HostBridge` 拥有 host worker 线程与 HostRuntime（在其线程中创建/销毁）。
- `MatterRuntime` 拥有每个实体的 `BridgedDevice`；`BridgeEndpointManager` 只持有
  裸指针，不负责释放。
- 保存的所有权：endpoint 先创建再注册 BDBI；删除时先 `Unregister()` 再清 endpoint。

---

## 7. 构建系统速查

- 可执行目标：`//src/app:dxh-matter-bridge`
  （[src/app/BUILD.gn](../src/app/BUILD.gn)），`include_dirs = [".."]`，
  `cflags = ["-Wconversion"]`。
- 容量 harness 目标：`//tests/matter_capacity_integration:dxh-matter-capacity-harness`
  （`./scripts/build.sh dxh-matter-capacity-harness`）。
- 数据模型目标：`//zap:dxh-bridge-data-model`，依赖里通过
  `${chip_root}/examples/dxh-matter-core/zap:...` 引用（`setup.sh` 建软链接）。
- 产品配置：`config/env/<env>/CHIPProjectAppConfig.h`，由 `scripts/build.sh`
  通过 `chip_device_project_config_include` / `chip_project_config_include`
  注入到所有编译单元；`DXH_ENV=test|prod` 切换。
- 构建参数：`args.gni`（standalone 配置、tracing、endpoint unique id）。
- `build.sh`：`setup.sh` → 在 SDK 目录内 source `activate.sh` → `gn gen` →
  `ninja`；每次 `gn gen --export-compile-commands` 更新 clangd 数据库。
- 新增源文件：加进 `src/app/BUILD.gn` 的 `sources`；若引入新依赖补 `deps`
  （优先复用 SDK 已有库）。

> 注意：`args.gni` 默认 `matter_enable_tracing_support = true`，需要 SDK 的
> `third_party/perfetto/repo` 子模块。VS Code 构建任务通过 `DXH_GN_ARGS` 关闭
> tracing（`is_clang=true ... matter_enable_tracing_support=false`）。

---

## 8. 开发配方

### 8.1 新增/扩展云接口或协议

1. 协议原语放 `src/duwi/`（保持 SDK 无关、可单测）。
2. 在 `src/duwi/CloudApi.*` 增加 API 调用（URL/凭据通过 options 注入）。
3. 在 `src/host/HostRuntime.cpp` 的对账/命令/推送路径接入，注意：
   - 所有调用都在 host worker 线程；
   - 变化通过 `EntityCatalog` 产生新 revision，不要绕过 catalog 直接写 Matter。
4. 在 `tests/` 增加协议/状态机单测（参考 `test_cloud_api.cpp`、`fake` 传输）。

### 8.2 新增一种设备类型 / 动态 endpoint

1. **模型**：`src/model/EntityTypes.h` 增加 `ProfileId`/状态字段；
   在 `src/model/ProfileTraits.h` 的 `kProfileTraits` 表增加一行（名称、group、
   `DeviceKind`、必填状态位、命令能力位），`ProfileName`/`DeviceKindForProfile`/
   `IsGroupProfile`/`IsKnownProfile` 与 `ProfileValidation` 的必填校验会自动派生；
   如范围校验需要额外规则，再改 `src/model/ProfileValidation.cpp`；
   `src/model/UnitConversions.*` 增加单位换算；
   `src/model/DeviceTypes.h` 增加 `DeviceKind` 与状态 struct，加入 `DeviceState`
   variant 与 `DeviceKindName()`。
2. **映射**：`src/host/DeviceStateMapper.*`（云端 JSON → EntityState）、
   `src/host/DeviceCommandBuilder.*`（控制请求 → DUWI commands）、
   `src/bridge/MatterRuntimeMapping.h`（EntityRecord → DeviceDescriptor）。
3. **端点声明**：`src/bridge/BridgeEndpointManager.cpp` 增加属性表、cluster 表、
   `DECLARE_DYNAMIC_ENDPOINT`，并在 `AddDevice()` 的 `switch` 里映射 device type 列表。
4. **设备类**：`src/bridge/BridgedDevice.h/.cpp` 增加子类（或扩展现有类），
   维护镜像状态 + `ApplyXxx()` + 写回调。
5. **属性读写**：`src/bridge/BridgedAttributeAccess.cpp` 按存储模型二选一：
   - external storage：在读/写回调里增加分支，注意 `maxReadLength` 精确匹配；
   - code-driven cluster：调用 SDK 的 `SetXxx()`，不要在外部回调里重复实现。
6. **ZAP**：在 `endpoint 2` 加入该设备用到的 cluster，重新生成 `.matter`
   （见 [zap/README.md](../zap/README.md)）。
7. **验证**：`./scripts/test.sh`、`./tests/run_host_tests.sh`、`./scripts/build.sh`、
   `tests/run_matter_capacity_integration.sh`，以及 chip-tool 读写/订阅。

### 8.3 新增属性（现有 cluster）

- 先判断它属于 external storage 还是 code-driven：
  - external：加 `DECLARE_DYNAMIC_ATTRIBUTE`，在读回调（以及写回调，如果可写）
    加分支；在值变化处调 `MatterReportingAttributeChangeCallback`。
  - code-driven：用 SDK 的 cluster API 更新，不要重复实现读写。
- 若属性在固定 endpoint 上（非动态），同时更新 ZAP 并重新生成。
- 单测里覆盖“值未变化不触发回调”。

### 8.4 修改 ZAP 数据模型

1. 用 ZAP GUI 打开 `zap/dxh-bridge.zap`（命令见 [zap/README.md](../zap/README.md)）。
2. 修改固定 endpoint（0/1/2）；动态 endpoint 的 cluster 必须先在 2 上存在。
3. 重新生成 `zap/dxh-bridge.matter`，与 `.zap` 一起提交。
4. `./scripts/build.sh --clean`，确认 codegen 产物和 cluster revision。

### 8.5 新增本地管理接口

1. `src/app/LocalAdminHttp.*`：加路由（遵循现有 GET/POST、JSON body、大小/超时
   限制、认证契约；破坏性操作需确认短语）。
2. 需要访问 SDK 的操作加到 `src/app/MatterAdmin.*`（或 `HostBridge` 的状态快照/
   队列），**不得在 HTTP 线程直接调用 Matter 或 HostRuntime**。
3. 补充 `tests/test_local_admin_http.cpp` 或 `run_local_admin_http_test.sh`。

### 8.6 调试

- lldb / VS Code：`launch.json` 已配置；macOS 断点依赖 `build.sh` 生成的 `.dSYM`。
- IM trace：`./scripts/run.sh --trace-to json:/tmp/dxh.trace.json`。
- 断点建议：`ApplicationInit`、`MatterRuntime::ApplyRecord`、
  `BridgeEndpointManager::AddDevice`、`emberAfExternalAttributeReadCallback`、
  `HostRuntime::SynchronizeOnce`、`HostBridge::ThreadMain`。
- 重新配网用新的 `--KVS` 路径。
- 日志：见 [LOGGING.md](LOGGING.md)。运行日志在 `./logs/log.log`（JSON 行）；
  自有代码用 `DXH_LOG_*`，配置/启动早期失败看 stderr 的 `[bootstrap]` 行；
  `ScopedTraceId` 用于关联 MQTT/同步/OTA 跨线程日志。
- MQTT 云通道：见 [MQTT.md](MQTT.md)。`GET /api/status` 的 `host.mqtt` 给出状态。
- OTA：见 [OTA.md](OTA.md)。`DXH_OTA_ROOT` 启用 boot gate。
- 测试：`./scripts/test.sh`（快速）、`tests/run_host_tests.sh`（完整 33 步）；
  新增测试复用 `tests/TestSupport.h`、HostRuntime 固件 `tests/HostRuntimeTestFixture.h`，
  runner 的依赖探测用 `tests/lib/common.sh`。

---

## 9. 约束清单（动手前过一遍）

1. **SDK 只读**。不要改 `third_party/connectedhomeip` 的已跟踪文件；需要 SDK
   行为变化时，在 fork 上改并走 submodule 升级流程。
2. **placeholder 规则**。动态 endpoint 用到的 cluster 必须出现在 endpoint 2。
3. **UniqueID 稳定**。设备 UniqueID = `ToUniqueId(stableUid)`；`stableUid` 一旦
   分配/暴露不可变，endpointId 不复用给另一 stableUid。
4. **endpoint 数量双点同步**。`CHIPProjectAppConfigCommon.h` 与 `zap/BUILD.gn`。
5. **写命令不乐观更新**。状态以 HostRuntime 的记录为准。
6. **设备离线/未知不伪造状态**。`Reachable=false` + 保留最后有效值；必填字段
   缺失不发布新 endpoint。
7. **`maxReadLength` 精确匹配**。按属性宽度返回，否则控制器读到 Failure。
8. **`ApplyXxx` 只在值变化时通知**，避免上报风暴。
9. **线程规则**：Matter 对象只在 Matter 线程；HostRuntime/网络/SQLite 只在 host
   worker 线程；跨线程一律投递。
10. **注册/注销顺序**：endpoint 先创建再注册 BDBI；删除时先 `Unregister()`
    再清 endpoint。
11. **`zap/*.matter` 是输入不是产物**，必须和 `.zap` 一起提交。
12. **SDK 无关层禁止 include SDK**（`src/model`、`src/duwi`、`src/host`、`src/platform`）。
13. **配置缺失 fail fast**：不再有 mock 设备回退；不要重新引入假数据源到生产
    路径（模拟数据请写在 `tests/` 里）。

---

## 10. 验证矩阵（chip-tool）

```bash
CT=third_party/connectedhomeip/out/linux-x64-chip-tool-clang/chip-tool

# 配网 PIN：SQLite t_setup_pin 表
PIN=$(sqlite3 db/duwi.db "SELECT passcode FROM t_setup_pin")
$CT pairing onnetwork 1 "$PIN"

# 拓扑：endpoint 0 的 parts-list 应包含 1 和所有动态 endpoint（从 3 起）
$CT descriptor read parts-list 1 0
$CT descriptor read device-type-list 1 <endpoint>

# 读写/订阅
$CT bridgeddevicebasicinformation read reachable 1 <endpoint>
$CT bridgeddevicebasicinformation subscribe reachable 1 <endpoint> 1 10
$CT onoff read on-off 1 <endpoint>
$CT onoff toggle 1 <endpoint>
```

预期：主机侧状态变化后，已订阅的控制器收到 ReportData；写命令触发主机命令，
状态回流后属性才变化。

---

## 11. SDK 升级重点核对

升级 `third_party/connectedhomeip` 后，优先验证：

1. `BridgedDeviceBasicInformationCluster` 的 `MutableData` / `FixedData` /
   `Context` 字段（本工程在 `CreateBridgedDeviceInfo()` 里构造）。
2. `emberAfSetDynamicEndpointWithEpUniqueId()` 的参数与返回值。
3. `DECLARE_DYNAMIC_*` 宏与 external attribute 回调签名。
4. `CodegenDataModelProvider::Registry().Register/Unregister`。
5. 各 code-driven cluster 的 `CodegenIntegration`（Temperature/Humidity/
   Occupancy/AirQuality/Concentration/FanControl/Thermostat/WindowCovering 等）。
6. ZAP 重新生成后 cluster revision 是否变化。

---

## 12. 代码索引

| 想改什么 | 改哪里 |
|---|---|
| 云接口/协议 | `src/duwi/`、`src/host/HostRuntime.cpp` |
| 设备类型/映射 | `src/model/*`、`DeviceStateMapper`、`DeviceCommandBuilder`、`MatterRuntimeMapping.h`、`BridgeEndpointManager.cpp`、`BridgedDevice.*` |
| 单个设备的状态/属性语义 | `src/bridge/BridgedDevice.h/.cpp` |
| 属性读写/上报 | `src/bridge/BridgedAttributeAccess.cpp`、`BridgedDevice::Apply*` |
| endpoint 数量 | `CHIPProjectAppConfigCommon.h`、`zap/BUILD.gn` |
| 数据模型/cluster 集合 | `zap/dxh-bridge.zap` + 重新生成 `.matter` |
| 构建目标/源文件/依赖 | `src/app/BUILD.gn` |
| 产品 VID/PID、产品名 | `config/env/<env>/CHIPProjectAppConfig.h` |
| 本地管理接口 | `src/app/LocalAdminHttp.*`、`MatterAdmin.*`、`HostBridge.*` |
| 桥接器节点名 | `src/bridge/BridgeNodeName.*`、`src/app/BridgeConfigurationManager.*` |
| 日志/日志上传 | `src/platform/Log.*`、`LogUploader.*`、`src/app/HostBridge.cpp`、`docs/LOGGING.md` |
| 测试断言/固件/runner 工具 | `tests/TestSupport.h`、`tests/HostRuntimeTestFixture.h`、`tests/lib/common.sh` |
| 启动参数/调试 | `scripts/run.sh`、`.vscode/launch.json` |

## 命名约定（新增代码遵循）

- 目录与命名空间对应：`src/model` → `dxh::model`、`src/duwi` → `dxh::duwi`、
  `src/host` → `dxh::host`、`src/bridge` → `dxh::bridge`、`src/platform` → `dxh::platform`、
  `src/app` → `dxh::app`；`platform` 保持 SDK-free，不把 SDK 依赖类放进该命名空间。
- 文件与主类型同名：`FooBar.h` 导出 `FooBar`；纯工具函数文件用职责名（如
  `TransportError.h` 只导出 `TransportError`/`TransportErrorKind`）。
- 错误类型：错误枚举用 `XxxErrorCode` + `XxxErrorCodeName()`；错误详情结构用 `XxxError`；
  操作结果用 `XxxStatus` 或 `XxxResult<T>`（新代码不再新增 `*Outcome`）。
- 测试：断言统一用 `tests/TestSupport.h`；HostRuntime 系列共用
  `tests/HostRuntimeTestFixture.h`；shell 依赖探测共用 `tests/lib/common.sh`。
