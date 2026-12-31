# 架构说明

本文描述 `dxh.matter.core.new` 的分层、数据流、线程模型和不可破坏的约束。
总体设计（含映射冲突定案与认证债）见 [DESIGN.md](DESIGN.md)；代码级模块说明、
开发配方和任务清单见 [DEVELOPER_GUIDE.md](DEVELOPER_GUIDE.md)。

---

## 1. 分层

桥接器是一个单进程 C++ 可执行文件，进程内两个运行时域：HostRuntime（主机
运行时）与 MatterRuntime（Matter 运行时）。

| 层 | 目录 | 是否依赖 Matter SDK | 职责 |
|---|---|---|---|
| 领域模型 | `src/model` | 否 | `EntityRecord`、`ProfileId`、`EntityState`、`StableUid`；`ProfileTraits`（profile 元数据单一来源）；`DeviceKind`/`DeviceDescriptor`/`DeviceState`；单位换算与发布前校验 |
| 协议原语 | `src/duwi` | 否 | DUWI 签名/加密/JSON/MQTT 编解码/HTTP/WebSocket/UDP 帧/CloudApi（传输错误统一 `TransportError`） |
| 主机运行时 | `src/host` | 否 | `HostRuntime`、`EntityCatalog`、`StateStore`（SQLite）、状态映射/命令构造、RPS/LAN/MQTT 服务、命令队列 |
| 平台层 | `src/platform` | 否 | `HostConfig`/`AppConfig`、日志与上传、OTA、setup PIN、电源与随机数 |
| 桥接层 | `src/bridge` | 是 | 动态 endpoint、cluster/BDBI、属性读写、`MatterRuntime`（记录→endpoint 投影）、endpointId 持久分配 |
| 应用层 | `src/app` | 是 | 组合根、生命周期、`HostBridge`（两运行时接线）、本地管理 HTTP、`MatterAdmin`、`SetupPasscodeArgs`、`BridgeConfigurationManager`（`dxh::app`） |
| 数据模型 | `zap/` | 构建期 | 固定 endpoint 与 cluster/attribute 集合 |

依赖方向严格单向：

```
app ──▶ host ──▶ duwi / platform / model
 │        └──────────────────▶ model
 └────▶ bridge ──▶ model
```

规则：

- `src/model`、`src/duwi`、`src/host`、`src/platform` **不得** include
  connectedhomeip 头文件（`tests/check_repo_invariants.sh` 检查）。
- `src/bridge` 不得 include `src/host`/`src/duwi`/`src/platform`；它只认识
  `model::EntityRecord`/`model::DeviceDescriptor`，通过 `src/app` 注入的回调和
  队列与主机侧交互。
- 主机状态/SQLite 的唯一写者是 HostRuntime（运行在 host worker 线程）；
  Matter 对象/endpoint/cluster/属性的唯一写者是 MatterRuntime（运行在 Matter
  线程）。业务状态只沿 HostRuntime → MatterRuntime 方向投影。

---

## 2. 数据流

### 2.1 设备状态 → Matter 上报

```
云 HTTP / RPS WebSocket / LAN UDP / MQTT（各自的网络线程）
   │  仅投递事件/消息（不碰实体表）
   ▼
HostRuntime（host worker 线程）
   │  DeviceStateMapper：原始 JSON → 规范 EntityState
   │  EntityCatalog::ApplyState（partial merge、revision）+ StateStore 持久化
   │  EventSink(shared_ptr<const EntityRecord>)
   ▼
HostBridge 队列 / MatterRuntime::PostApplyRecord（任意线程 → ScheduleWork）
   ▼  (Matter 线程)
MatterRuntime::ApplyRecord / ApplySnapshot
   │  BridgeEndpointManager：AddDevice / RemoveDevice / RestoreEndpointPublication
   ▼
BridgedDevice（BDBI + 各 cluster 镜像状态）
   │  code-driven cluster SetXxx() 或 external attribute + reporting
   ▼
订阅该属性的控制器收到 ReportData
```

要点：

- 实体记录以完整记录 + `hostEpoch` + `revision` 交接；缺失字段不是 0/false
  （`MergeState` 不清空已有值），新记录只有在
  `model::IsStatePublishable()` 为真时才发布 endpoint。
- `Reachable = record.present && availability == kFresh && online == kOnline`；
  未知/过期/离线保持最后有效状态并置 `Reachable=false`。
- 变更事件跨线程一律经 `PlatformMgr().ScheduleWork` / `SystemLayer().ScheduleLambda`
  进入 Matter 线程。

### 2.2 Matter 写命令 → 主机

```
控制器 Write / Invoke
   ▼  (Matter 线程)
BridgedAttributeAccess / BridgedDevice 集群回调
   │  MatterRuntime 安装的 handler（OnOff / Brightness / ColorTemperature / …）
   ▼
MatterRuntime::CommandSink → HostBridge::EnqueueCommand（有界队列）
   ▼  (host worker 线程)
HostRuntime::SubmitCommand
   │  按 HostControlMode/网络状态选路：RPS 云 API 或 LAN UDP
   │  DeviceCommandBuilder → DUWI commands
   ▼
结果异步记录；设备状态仍只通过 2.1 的通道回流
```

写命令**不会**直接修改 Matter 侧状态：成功仅表示命令已提交给主机侧；Current /
Measured 属性只在 HostRuntime 提交新状态（2.1）后改变。

### 2.3 启动顺序

```
main()
 ├─ SetupPasscodeArguments（读/生成 SQLite t_setup_pin → --passcode）
 ├─ ChipLinuxAppInit()                  SDK：平台层、Server、KVS
 │    └─ ApplicationInit() → BridgeApplication::Init()
 │         ├─ BridgeEndpointManager::Initialize()   (动态起点=3，禁用 EP2 placeholder)
 │         ├─ HostBridge::CreateFromEnvironment()
 │         │    HostConfig/AppConfig 缺失/不可解析 → LogBootstrap 写 stderr、停止事件循环、退出码 1
 │         │    配置加载成功后安装 Logger，并把 SDK ChipLog 重定向进 Logger
 │         ├─ InstallCommissionableDeviceName("DUWI Bridge <短码>")  (mDNS DN)
 │         ├─ SeedBridgeNodeLabel(短码)                              (EP0 NodeLabel)
 │         ├─ MatterRuntime::Initialize()          (安装写/命令 handler)
 │         └─ HostBridge::Start()                  (host worker 线程)
 │               ├─ (可选) OtaBootGate
 │               ├─ HostRuntime::Initialize()      (SQLite/迁移/hostEpoch/加载实体)
 │               ├─ RestoreEndpointPublication + ApplySnapshot → Matter 线程
 │               └─ LocalAdminHttp / MatterAdmin / 周期 Drain 与命令处理
 └─ ChipLinuxAppMainLoop()              Matter 事件循环（主线程）
      └─ ApplicationShutdown() → BridgeApplication::Shutdown()
           HostBridge::Stop() → MatterRuntime::Shutdown()
           → 丢弃 teardown 期间产生的 endpoint 退休记录 → 释放
```

### 2.4 本地管理与 OTA

- 本地管理 HTTP（`src/app/LocalAdminHttp.*`）只绑定 loopback（默认 10001），可选
  Bearer token；需要操作 Matter 的请求经 `MatterAdmin` 投递到 Matter 线程执行
  （配网窗口开关、onboarding、fabric 列表/删除、factory reset）。
- OTA（`src/platform/Ota*`）：MQTT `ota_upgrade` 系统命令或本地管理触发
  `OtaCloudUpdater` 下载安装；`OtaInstaller` staging/原子切换 `current`；
  重启后 `OtaBootGate` 确认健康或自动回滚（`DXH_OTA_ROOT` 启用）。

### 2.5 日志与可观测性

- 自有代码统一用 `DXH_LOG_DEBUG/INFO/WARN/ERROR/FATAL`（消息前缀 `<组件>: <事件>`）；
  Matter SDK 自身的 `ChipLog*` 由 `HostBridge` 安装的 `ChipLogRedirect` 汇入同一
  `platform::Logger`（JSON 行写 `<logDirectory>/log.log`，按 `systemConfig.logReportLevels`
  过滤，支持轮转与 HTTP 上传）。
- Logger 安装前的启动阶段（配置加载失败、`SetupPasscodeArgs`）使用 `platform::LogBootstrap()`
  写 stderr 的 `[bootstrap] <时间戳> ...` 行；宿主单测中无默认 Logger 时 `DXH_LOG_*` 为空操作。
- `ScopedTraceId` 为线程级日志上下文：MQTT 命令处理 `mqtt:<traceId>`、host worker tick
  `hostd:<递增序号>`、云 OTA 线程 `ota:<version>`；细节见 [LOGGING.md](LOGGING.md)。

---

## 3. Endpoint 模型

| Endpoint | 类型 | 说明 |
|---|---|---|
| 0 | root device | SDK 必需 |
| 1 | Aggregator | 所有桥接设备的 parent endpoint |
| 2 | ZAP placeholder | 包含动态 endpoint 所需的全部 cluster；运行时被禁用 |
| 3..0xFFFE | 动态 | 最多 255 个同时活跃（slot 0..254）；endpointId 持久单调、不复用给另一 stableUid |

- 每个动态 endpoint 的 device type、cluster/attribute 模板由
  `BridgeEndpointManager.cpp` 中的 `DECLARE_DYNAMIC_*` 声明，并在
  `AddDevice()` 按 `DeviceKind` 选择（灯/开关/插座/调光/色温/RGB/窗帘/空调/地暖/
  新风/各类传感器/遥控器/群组等 25 种）。
- 每个动态 endpoint 拥有独立的 DataVersion 存储，BDBI cluster 在端点创建后
  通过 `CodegenDataModelProvider::Registry()` 注册，失败会完整回滚。
- endpointId 由 `EndpointIdAllocator` 按 `stableUid` 持久分配；变更通过
  `EndpointPublicationJournal` → `HostBridge` → `StateStore::t_endpoint_publication`
  落库，重启后由 `RestoreEndpointPublication` 恢复。

---

## 4. 线程模型

| 线程 | 来源 | 允许的操作 |
|---|---|---|
| Matter 线程 | `PlatformMgr().RunEventLoop()` | 所有 SDK 对象、cluster、endpoint、属性存储、`BridgedDevice`/`MatterRuntime` 状态 |
| host worker 线程 | `HostBridge::ThreadMain` | 唯一操作 `HostRuntime`、`StateStore`、`CloudApi`、RPS/LAN/MQTT 客户端的线程 |
| 网络/服务线程 | RpsClient、LanUdpService、MqttCloudService、LogUploader 等 | 只投递事件/消息，不直接写实体表，不碰 Matter |
| 本地管理 HTTP 连接线程 | `LocalAdminHttp` | 读缓存状态快照；要改 Matter 的经 `MatterAdmin` 投递到 Matter 线程 |

规则：

- 跨线程更新一律走 `PlatformMgr().ScheduleWork` / `SystemLayer().ScheduleLambda`
  或 `HostBridge` 的有界队列。
- 不在 Matter 线程做阻塞 IO（网络/SQLite 都在 host worker 线程）。
- `HostRuntime`/`StateStore` 非线程安全，全部调用必须在 host worker 线程。

---

## 5. 不可破坏的约束

1. **ZAP placeholder 必须包含动态 endpoint 用到的 cluster。**
   `DECLARE_DYNAMIC_*` 只提供属性元数据；cluster 的实现注册由 codegen 根据固定
   endpoint 生成。新增动态 cluster 时必须同时在 `zap/dxh-bridge.zap` 的
   endpoint 2 中加入并重新生成 `.matter`。
2. **UniqueID 必须稳定。**
   设备 UniqueID = `model::ToUniqueId(record.stableUid)`；`stableUid` 一旦分配给
   某个源实体并暴露给控制器就不能改变。`bridge` 使用 `record.stableUid` 作为
   唯一身份，不依赖发现顺序或主机命名。
3. **动态 endpoint 数量有限。**
   同时活跃最多 `CHIP_DEVICE_CONFIG_DYNAMIC_ENDPOINT_COUNT`（255）个；超出时
   `AddDevice()` 返回失败原因（`capacity_exhausted`），不覆盖、不丢旧设备。
   endpointId 持久单调至 0xFFFE，不复用给另一 stableUid。
4. **SDK 树保持只读。**
   唯一写入的是 `setup.sh` 创建的未跟踪软链接
   `connectedhomeip/examples/dxh-matter-core` 与 `build_overrides`。
5. **SDK 无关层不得 include SDK**（`src/model`、`src/duwi`、`src/host`、`src/platform`）。
6. **写命令不乐观更新**；设备离线/不可用不得伪造状态；状态只随 HostRuntime 记录变化。

---

## 6. 扩展点

| 需求 | 修改位置 |
|---|---|
| 新云接口/协议 | `src/duwi/`（原语/CloudApi）+ `src/host/HostRuntime.cpp` |
| 新设备类型/映射 | `src/model/ProfileTraits.h`（profile 名称/分组/DeviceKind/必填状态/命令能力）+ `EntityTypes.h`（ProfileId/EntityState）+ `DeviceStateMapper`、`DeviceCommandBuilder`、`UnitConversions` + `MatterRuntimeMapping.h` + `BridgeEndpointManager`（模板）+ `BridgedDevice` 子类 + ZAP endpoint 2 |
| 新主机通道/事件 | `src/host/` 新服务 + `HostRuntime` 队列与 `Drain*()` + `HostBridge` 周期循环 |
| 新管理接口 | `src/app/LocalAdminHttp.*` 路由 + `HostBridge`/`MatterAdmin` 回调 |
| 新配置项 | `src/platform/AppConfig.*`/`HostConfig.*` + `host::MakeHostRuntimeOptions` |
| 房间 / Actions | 重新在 ZAP 中启用 Actions，并实现 `Actions::Delegate` |
| 组合设备 | `AddDevice` 支持 parentEndpointId |

---

## 7. 与 SDK 示例的关系

`src/bridge` 中的动态 endpoint 声明和外部属性回调基于 Matter SDK 的
`examples/bridge-app`，但有以下差异：

- 无 Actions/Rooms/Composed Device；
- 设备来源是 HostRuntime 的应用快照（`EntityRecord`），而不是编译期设备或
  同步的本地适配器接口；
- UniqueID 来自持久 `stableUid`（不是哈希或随机值）；
- 写命令转发给 HostRuntime，不直接改本地状态；
- 数据模型、产品配置、构建入口都由本工程拥有。

后续 SDK 升级时重点核对：

- `BridgedDeviceBasicInformationCluster` 的 `MutableData` / `FixedData` / `Context`
- `emberAfSetDynamicEndpointWithEpUniqueId` 签名
- `DECLARE_DYNAMIC_*` 宏
- `ServerClusterInterfaceRegistry::Register/Unregister`
- code-driven cluster 的 `CodegenIntegration`（Temperature/Humidity/Occupancy/…）
