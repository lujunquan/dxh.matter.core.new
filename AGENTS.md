# Agent.md — DUWI Matter Bridge 开发指南（面向 AI Agent）

本文件写给在本仓库里工作的 AI Agent。先读 [README.md](README.md) 和
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)，本文件是**操作手册**：硬性约束、
代码地图、常见任务流程、验证清单。

---

## 1. 项目速览

- 产品：DUWI 智能家居 Matter 桥接器（`dxh.matter.core.new`）。
- 将 DUWI 云/LAN 设备与群组以 Matter **动态 endpoint** 暴露给 Apple Home /
  Google Home / Alexa / Home Assistant。
- Matter SDK 以 **out-of-tree git submodule** 引用：
  `third_party/connectedhomeip`（fork，固定 `v1.6.1.0`）。
- **单进程、两个运行时域**（见 [docs/DESIGN.md](docs/DESIGN.md)）：
  - **HostRuntime**（`src/host` + `src/duwi` + `src/platform`）：云/LAN/MQTT/RPS
    通道、实体目录、SQLite、命令路由、日志、OTA、本地管理 HTTP；
  - **MatterRuntime**（`src/bridge`）：Matter 线程、动态 endpoint、cluster、上报；
  - **组合根**（`src/app`）：`HostBridge` 在两线程间用值对象/队列接线。
- 构建产物：`out/debug/dxh-matter-bridge`（测试环境）。

依赖方向（严格单向）：

```text
app ──▶ host ──▶ duwi / platform / model
 │        └──────────────────▶ model
 └────▶ bridge ──▶ model
```

---

## 2. 硬性规则（MUST）

1. **SDK 只读。禁止修改 `third_party/connectedhomeip` 中任何已跟踪文件。**
   需要 SDK 侧行为时，在本工程侧适配。`scripts/setup.sh` 创建的软链接：
   - `build_overrides -> <sdk>/examples/build_overrides`
   - `<sdk>/examples/dxh-matter-core -> 本工程根目录`
     两者都是未跟踪项，不要提交。
2. **SDK 无关层不得 include connectedhomeip。**
   范围：`src/model/`、`src/duwi/`、`src/host/`、`src/platform/`。
   这些文件必须能不依赖 SDK 单独编译（`scripts/test.sh`、`tests/check_repo_invariants.sh`
   依赖这一点）。
3. **ZAP 是数据模型唯一事实来源。**
   改数据模型只改 `zap/dxh-bridge.zap`，重新生成 `zap/dxh-bridge.matter`，
   **两个文件都要提交**。
4. **动态 endpoint 用到的每个 cluster 必须同时出现在 endpoint 2（placeholder）。**
   `DECLARE_DYNAMIC_*` 只提供属性元数据；cluster 实现仍由 codegen 按固定
   endpoint 生成。漏加会导致“endpoint 存在但属性读写失败”。
5. **UniqueID 稳定不可变。**
   设备 UniqueID = `model::ToUniqueId(record.stableUid)`。`stableUid` 一经分配并
   暴露给控制器就不可改变；`endpointId` 持久不复用给另一 stableUid。
6. **线程规则。**
   所有 Matter 对象/cluster API/属性存储只能在 Matter 线程访问；
   `HostRuntime`/`StateStore`/网络客户端只能在 host worker 线程调用。
   跨线程一律投递：`PlatformMgr().ScheduleWork` / `SystemLayer().ScheduleLambda`
   或 `HostBridge` 的有界队列。
7. **状态只由 HostRuntime 更新。**
   Matter 写命令只进入 `MatterRuntime` 的 CommandSink → `HostBridge` 队列 →
   `HostRuntime::SubmitCommand()`；不要乐观修改 Matter 侧状态。
8. **不伪造状态。** 缺失字段不是 0/false；未知/离线保持最后有效值并置
   `Reachable=false`；必填状态缺失的记录不发布新 endpoint。
9. **动态 endpoint 容量两处保持一致。**
   `config/CHIPProjectAppConfigCommon.h` 的
   `CHIP_DEVICE_CONFIG_DYNAMIC_ENDPOINT_COUNT` 与 `zap/BUILD.gn` 的
   `-DDYNAMIC_ENDPOINT_COUNT=255` 必须同步。
10. **不要手改生成代码。**
    `out/**/zap-generated/`、`zapgen/`、`zzz_generated/` 均由构建生成。
11. **配置缺失 fail fast。** `hostconfig.yaml`/`appconfig.yaml` 不可加载时桥接器
    以退出码 1 结束；不要把假数据源/回调路径重新引入生产代码。

---

## 3. 常用命令

| 目的 | 命令 |
|---|---|
| 初始化 SDK 子模块 + 创建软链接（幂等） | `./scripts/setup.sh` |
| 移除生成的软链接 | `./scripts/setup.sh --clean` |
| 构建（测试环境） | `./scripts/build.sh`（见下方 tracing 注意） |
| 构建（正式环境） | `DXH_ENV=prod ./scripts/build.sh` |
| 干净构建 | `./scripts/build.sh --clean` |
| 只构建容量 harness | `./scripts/build.sh dxh-matter-capacity-harness` |
| ASan 构建 | `DXH_OUT_DIR=out/asan DXH_GN_ARGS='is_asan=true' ./scripts/build.sh` |
| 快速宿主单测（无 SDK/OpenSSL/SQLite） | `./scripts/test.sh` |
| 完整宿主测试（33 步） | `tests/run_host_tests.sh` |
| 容量集成 harness（需 5540 端口空闲） | `tests/run_matter_capacity_integration.sh` |
| 仓库不变量检查 | `tests/check_repo_invariants.sh` |
| 运行（开发默认参数） | `./scripts/run.sh` |
| 运行正式环境构建 | `DXH_ENV=prod ./scripts/run.sh` |
| clangd 数据库 | `./scripts/build.sh` 自动生成 `out/<env>/compile_commands.json` |
| 格式化 | `./scripts/format.sh`；仅检查：`./scripts/format.sh --check` |
| 重新生成 `.matter` | 见 [zap/README.md](zap/README.md) |

环境变量：

- `DXH_ENV`：`test`（默认）或 `prod`，选择 `config/env/<env>/CHIPProjectAppConfig.h`。
- `DXH_OUT_DIR`：构建输出目录（`test` 默认 `out/debug`，`prod` 默认 `out/prod`）。
- `DXH_GN_ARGS`：传给 `gn gen` 的额外参数（覆盖 `args.gni` 默认值）。
- `DXH_BINARY` / `DXH_KVS`：`run.sh` 的二进制与 KVS 路径覆盖。
- `DXH_TEST_OUT_DIR`：单测输出目录（默认 `out/tests`）。
- `DXH_OTA_ROOT`：启用 OTA boot gate；`DXH_ADMIN_TOKEN`：本地管理 HTTP bearer
  token；`DXH_APP_CONFIG`：appconfig 路径覆盖。

**构建注意**：`args.gni` 默认 `matter_enable_tracing_support = true`，需要 SDK 的
`third_party/perfetto/repo` 子模块已初始化。VS Code 任务（`.vscode/tasks.json`）
使用
`DXH_GN_ARGS='chip_crypto="boringssl" is_clang=true treat_warnings_as_errors=false matter_enable_tracing_support=false'`
关闭 tracing。命令行构建遇到 perfetto 源文件缺失时，请初始化该子模块或传入同样的
`DXH_GN_ARGS`。

注意：`scripts/format.sh` 只调用 `clang-format`；仓库虽有 `.clang-tidy`，
但没有接入任何脚本或 CI。

首次构建/切换分支后先跑 `./scripts/setup.sh`；`build.sh` 会自动调用它。

---

## 4. 代码地图

| 路径 | 职责 |
|---|---|
| [src/app/main.cpp](src/app/main.cpp) | `SetupPasscodeArguments` → `ChipLinuxAppInit()` → `ChipLinuxAppMainLoop()` → 退出码 |
| [src/app/BridgeApplication.cpp](src/app/BridgeApplication.cpp) | `ApplicationInit/ApplicationShutdown` 钩子；初始化 endpoint manager、节点名、HostBridge |
| [src/app/HostBridge.cpp](src/app/HostBridge.cpp) | 两运行时组合根：host worker 线程、发布定时器、本地 HTTP/OTA 启停、队列接线 |
| [src/app/LocalAdminHttp.cpp](src/app/LocalAdminHttp.cpp) | 本地管理 HTTP（loopback + 可选 bearer token） |
| [src/app/MatterAdmin.cpp](src/app/MatterAdmin.cpp) | 配网窗口/onboarding/fabric/factory reset 管理接缝（投递 Matter 线程） |
| [src/app/SetupPasscodeArgs.cpp](src/app/SetupPasscodeArgs.cpp) | 首次生成/读取 setup PIN 并注入 argv |
| [src/app/BridgeConfigurationManager.cpp](src/app/BridgeConfigurationManager.cpp) | mDNS `DN` 配网发现名 `DUWI Bridge <短码>` |
| [src/host/HostRuntime.cpp](src/host/HostRuntime.cpp) | 主机运行时核心：对账、RPS/LAN/MQTT 回填、命令路由、绑定/控制模式 |
| [src/host/StateStore.cpp](src/host/StateStore.cpp) | 领域 SQLite（schema v4 + 迁移/备份） |
| [src/host/EntityCatalog.cpp](src/host/EntityCatalog.cpp) | 实体目录与 revision/事件 |
| [src/host/DeviceStateMapper.cpp](src/host/DeviceStateMapper.cpp) | 云端 JSON → 规范 `EntityState` |
| [src/host/DeviceCommandBuilder.cpp](src/host/DeviceCommandBuilder.cpp) | 控制请求 → DUWI `commands` |
| [src/host/RpsClient.cpp](src/host/RpsClient.cpp) / [LanUdpService.cpp](src/host/LanUdpService.cpp) / [MqttCloudService.cpp](src/host/MqttCloudService.cpp) | 三条推送/控制通道 |
| [src/duwi/CloudApi.cpp](src/duwi/CloudApi.cpp) | 云 HTTP API |
| [src/duwi/](src/duwi/) `Crypto/Json/JsonValue/Signatures/Mqtt*/UdpPackage/HttpClient/WebSocketClient/TransportError` | 协议原语与传输客户端（`TransportError.h` 为错误类型；`NetInternal.*` 为内部实现） |
| [src/platform/](src/platform/) `HostConfig/AppConfig/Log*（含 LogBootstrap）/Ota*/SetupPasscode/SecureRandom` | 平台层 |
| [src/bridge/MatterRuntime.cpp](src/bridge/MatterRuntime.cpp) | 记录 → 动态 endpoint 投影、命令 sink、revision/hostEpoch 排序 |
| [src/bridge/MatterRuntimeMapping.h](src/bridge/MatterRuntimeMapping.h) | EntityRecord → DeviceDescriptor（SDK 无关） |
| [src/bridge/BridgeEndpointManager.cpp](src/bridge/BridgeEndpointManager.cpp) | 动态 endpoint 模板、分配、释放、BDBI 注册、发布恢复 |
| [src/bridge/BridgedDevice.cpp](src/bridge/BridgedDevice.cpp) | BridgedDevice 基类 + 25 个设备族子类 |
| [src/bridge/BridgedAttributeAccess.cpp](src/bridge/BridgedAttributeAccess.cpp) | ember 外部属性读写回调；写 handler 转发 |
| [src/bridge/EndpointIdAllocator.cpp](src/bridge/EndpointIdAllocator.cpp) | 持久 endpointId 分配（SDK 无关） |
| [src/bridge/EndpointPublicationJournal.cpp](src/bridge/EndpointPublicationJournal.cpp) | endpoint 发布变更日志（SDK 无关） |
| [src/bridge/BridgeNodeName.cpp](src/bridge/BridgeNodeName.cpp) | `DUWI Bridge <短码>` 命名与 EP0 NodeLabel 种子 |
| [src/model/EntityTypes.h](src/model/EntityTypes.h) | 规范实体模型（StableUid/ProfileId/EntityRecord/EntityState） |
| [src/model/ProfileTraits.h](src/model/ProfileTraits.h) | ProfileId 元数据单一来源（名称/DeviceKind/group/必填状态/命令能力位） |
| [src/model/DeviceTypes.h](src/model/DeviceTypes.h) | DeviceKind/DeviceState/DeviceDescriptor |
| [src/model/ProfileValidation.cpp](src/model/ProfileValidation.cpp) / [UnitConversions.cpp](src/model/UnitConversions.cpp) | 发布前校验（由 ProfileTraits 派生）、单位换算 |
| [config/CHIPProjectAppConfigCommon.h](config/CHIPProjectAppConfigCommon.h) | 动态 endpoint 数量等公共参数 |
| [config/env/test/CHIPProjectAppConfig.h](config/env/test/CHIPProjectAppConfig.h) | 测试环境 VID/PID、测试配网开关 |
| [config/env/prod/CHIPProjectAppConfig.h](config/env/prod/CHIPProjectAppConfig.h) | 正式环境 VID/PID、生产约束 |
| [zap/dxh-bridge.zap](zap/dxh-bridge.zap) | 数据模型源文件 |
| [tests/TestSupport.h](tests/TestSupport.h) / [HostRuntimeTestFixture.h](tests/HostRuntimeTestFixture.h) | 测试断言框架 / HostRuntime 测试共用固件 |
| [tests/lib/common.sh](tests/lib/common.sh) | 各测试 runner 共用的 OpenSSL/SQLite 探测 |
| [tests/test_device_types.cpp](tests/test_device_types.cpp) | DeviceTypes 契约单测 |
| [tests/matter_capacity_integration/main.cpp](tests/matter_capacity_integration/main.cpp) | in-process 255 endpoint 容量 harness |

Endpoint 布局：

| Endpoint | 内容 |
|---|---|
| 0 | root device |
| 1 | Aggregator（所有桥接设备的 parent） |
| 2 | ZAP placeholder（运行时禁用；必须包含动态 endpoint 用到的 cluster） |
| 3..0xFFFE | 动态 endpoint（最多 255 个同时活跃；slot 0..254，ID 持久不复用） |

---

## 5. Matter 语义与易踩的坑

- **属性有两套存储模型**：
  - ember external storage（多数 cluster，如 OnOff）：读走
    `emberAfExternalAttributeReadCallback`，写走
    `emberAfExternalAttributeWriteCallback`，变更要显式
    `MatterReportingAttributeChangeCallback`。
  - SDK code-driven cluster（如 BDBI、TemperatureMeasurement、
    RelativeHumidityMeasurement、OccupancySensing、AirQuality、
    ConcentrationMeasurement、FanControl、Thermostat、WindowCovering 部分等）：
    由 cluster 内部状态提供读写与上报，必须调用 SDK 的 `SetXxx()` 更新，
    外部属性回调不会参与读取。
- **外部属性回调的 `maxReadLength` 必须严格匹配**属性宽度，不匹配直接返回
  `Failure`。
- **Descriptor 是 code-driven**：device type list 来自
  `emberAfSetDynamicEndpointWithEpUniqueId(...)` 的参数。
- **Bridged Device Basic Information（BDBI）是 code-driven**：每个动态 endpoint
  在 `BridgeEndpointManager::AddDevice()` 中注册；`SetReachable()` 自行上报
  `reachable` 与事件。
- **动态 endpoint 分配**：endpointId 由 `EndpointIdAllocator` 按 `stableUid`
  从 3 单调分配至 0xFFFE，同一 stableUid 永远回原 ID，不同 stableUid 不复用；
  `kMaxDevices=255` 是同时活跃 slot 上限。
- **重新配网**必须换新的 `--KVS` 路径（或删除旧 KVS），否则会因已入网而失败。
- **配网 PIN**：首次启动生成并持久化在 SQLite `t_setup_pin` 表；查看用
  `sqlite3 db/duwi.db "SELECT passcode FROM t_setup_pin"`。

---

## 6. 常见任务流程

### 6.1 新增/扩展云接口或协议

1. 协议原语放 `src/duwi/`（保持 SDK 无关、可单测）。
2. 在 `src/duwi/CloudApi.*` 增加 API 调用。
3. 在 `src/host/HostRuntime.cpp` 的对账/命令/推送路径接入（host worker 线程；
   变化经 `EntityCatalog` 产生新 revision）。
4. 在 `tests/` 增加单测。

### 6.2 新增设备类型

1. `src/model/EntityTypes.h`：增加 `ProfileId` 与状态字段；
   `ProfileValidation.cpp` 增加必填/范围校验；`UnitConversions.*` 增加换算。
2. `src/model/DeviceTypes.h`：增加 `DeviceKind`、状态 struct、`DeviceState`
   variant 与 `DeviceKindName()`。
3. `src/host/DeviceStateMapper.*`、`DeviceCommandBuilder.*`：云端字段映射与命令。
4. `src/bridge/MatterRuntimeMapping.h`：`EntityRecord → DeviceDescriptor`。
5. `src/bridge/BridgeEndpointManager.cpp`：增加动态属性表、cluster 表、
   `DECLARE_DYNAMIC_ENDPOINT`，并在 `AddDevice()` 中映射 endpoint type。
6. `src/bridge/BridgedDevice.h/.cpp`：增加设备类或扩展现有类。
7. `src/bridge/BridgedAttributeAccess.cpp`：只有当该 cluster 不是 code-driven
   时才需要外部属性读写回调。
8. `zap/dxh-bridge.zap`：**在 endpoint 2 中加入新 cluster**，重新生成 `.matter`。
9. 增加单测 + 更新文档。

### 6.3 新增 cluster

- 优先使用 SDK 的 code-driven cluster（`DefaultServerCluster`）。
- 若 cluster 是 code-driven，读取走已注册的 `ServerClusterInterface`，外部属性
  回调**不会**生效。
- 无论哪种实现，都必须把 cluster 加到 ZAP endpoint 2。
- 重新生成 `.matter` 后执行 `./scripts/build.sh --clean`，避免 codegen 缓存。

### 6.4 修改数据模型

1. 编辑 `zap/dxh-bridge.zap`（推荐 ZAP GUI）。
2. 重新生成 `zap/dxh-bridge.matter`（步骤见 [zap/README.md](zap/README.md)）。
3. `./scripts/build.sh --clean`。
4. 同步检查 `BridgeEndpointManager.cpp` 的属性/cluster 声明与文档。

### 6.5 新增本地管理接口

1. `src/app/LocalAdminHttp.*` 加路由（遵循认证、大小/超时限制；破坏性操作需确认短语）。
2. 需要访问 SDK 的操作加到 `MatterAdmin.*` 或 `HostBridge`，不得在 HTTP 线程直接调用。
3. 补充 `tests/test_local_admin_http.cpp` 或 `tests/run_local_admin_http_test.sh`。

### 6.6 升级 SDK

1. 在子模块中切换 tag/commit，并更新父仓库索引。
2. `./scripts/build.sh --clean`。
3. 重点复核：BDBI cluster 的 `MutableData`/`FixedData`/`Context`、
   `emberAfSetDynamicEndpointWithEpUniqueId` 签名、`DECLARE_DYNAMIC_*` 宏、
   `ServerClusterInterfaceRegistry::Register/Unregister`、各 code-driven cluster 的
   `CodegenIntegration`。

---

## 7. 验证与验收

提交前至少执行：

```bash
./scripts/test.sh             # 必须 0 failure
tests/run_host_tests.sh       # 33 步宿主测试
./scripts/build.sh            # 必须成功（参数见第 3 节注意）
tests/check_repo_invariants.sh
```

涉及 Matter/endpoint 改动时运行：

```bash
tests/run_matter_capacity_integration.sh   # 需 TCP 5540 空闲
```

启动日志应包含（真实路径；Logger 安装前/配置加载失败看 stderr 的 `[bootstrap]` 行）：

```text
HostConfig + AppConfig loaded (appConfig=config/appconfig.yaml stateStore=db/duwi.db); starting the real HostRuntime path
Bridge NodeLabel seeded: "DUWI Bridge <短码>"
MatterRuntime initialized: ...
DUWI Matter bridge ready (HostRuntime path): ...
```

日志约定：自有代码统一用 `DXH_LOG_DEBUG/INFO/WARN/ERROR/FATAL`（`<组件>: <事件>` 前缀），
SDK 的 `ChipLog*` 仅经 `ChipLogRedirect` 汇入；跨线程关联用 `ScopedTraceId`
（MQTT `mqtt:<traceId>`、host tick `hostd:<seq>`、OTA `ota:<version>`）。
详见 [docs/LOGGING.md](docs/LOGGING.md)。

chip-tool 验证（动态 endpoint 号从 3 起，先用 `parts-list` 查看实际编号）：

```bash
CT=third_party/connectedhomeip/out/linux-x64-chip-tool-clang/chip-tool
PIN=$(sqlite3 db/duwi.db "SELECT passcode FROM t_setup_pin")
$CT pairing onnetwork 1 "$PIN"
$CT descriptor read parts-list 1 0
$CT descriptor read device-type-list 1 <endpoint>
$CT bridgeddevicebasicinformation read reachable 1 <endpoint>
```

验收清单：

- [ ] `./scripts/test.sh` 通过。
- [ ] `tests/run_host_tests.sh` 通过（注：`test_host_runtime_rps.cpp` 依赖本地
      loopback 端口 1 立刻返回连接拒绝；在会丢包而非拒绝的 WSL 环境里可能超时）。
- [ ] `./scripts/build.sh` 通过。
- [ ] 改动 ZAP 时，`zap/dxh-bridge.matter` 已重新生成并一起提交。
- [ ] `src/model`、`src/duwi`、`src/host`、`src/platform` 仍无 SDK 头文件。
- [ ] 已有设备的 UniqueID/stableUid 未变化。
- [ ] 动态 endpoint 增删后 ID 在 3..0xFFFE，同 stableUid 不换 ID，活跃数 ≤255 且无重复 endpoint。
- [ ] 控制器读/写/订阅行为与主机状态一致。
- [ ] `./scripts/format.sh` 已执行（本机需安装 `clang-format`）。

排障提示：

- `PW_ENVIRONMENT_ROOT: unbound variable`：`build.sh` 已处理；自定义脚本先 `set +u`。
- 构建报 `perfetto.cc` 缺失：见第 3 节 tracing 注意。
- 修改 ZAP 后行为未变化：确认 `.matter` 已更新，并做一次 `--clean` 构建。
- 读属性返回 `Failure`：检查 `maxReadLength`、外部属性回调、以及该 cluster
  是否已变成 code-driven。
- 启动后立即退出（退出码 1）：在 stderr 查找 `[bootstrap] ... HostConfig/AppConfig
  not loadable` 行（此时 Logger 尚未安装），检查 `config/hostconfig.yaml`、
  `config/appconfig.yaml` 或 `DXH_APP_CONFIG`。

---

## 8. 已知限制（不要假装已实现）

- 真实 Matter 控制器（Apple Home / Google Home / chip-tool）完整验收、Linux ARM
  真机长期/资源验收尚未完成；宿主测试通过不等于控制器验收。
- 硬件 LED、掉电检测、IP/MAC 变化事件未实现；RPS 断开后无后台自动重连/周期云重同步。
- 无旧 HomeKit/Go 数据迁移（全新部署不需要）。
- 未启用 Actions / Rooms / Composed Device。
- 生产 VID/PID、DAC/PAA 证书、工厂数据仍使用 CSA 测试值。
- CI 的 `core-tests` 只覆盖 SDK 无关单测；完整 Matter 构建在 self-hosted
  runner 上执行。

## 9. 不要做的事

- 不要修改 SDK 子模块中的已跟踪文件，也不要提交其中的软链接。
- 不要把 `out/`、`logs/`、`*.kvs`、`.env` 提交进仓库。
- `.vscode/` 下的 `settings.json`、`launch.json`、`tasks.json`、`extensions.json`
  是团队共享配置（只使用 `${workspaceFolder}` 和 `/tmp` 等不含机器信息的值），
  应当提交；个人定制放用户级设置，不要写进仓库配置。
- 不要在 `src/model`、`src/duwi`、`src/host`、`src/platform` 中引入 SDK 头文件。
- 不要手改生成代码或只改 `.zap` 而忘记 `.matter`。
- 不要把设备状态直接写进 Matter 属性：状态只能由 HostRuntime 更新。
- 不要在非 Matter 线程访问 cluster / 属性存储，不要在非 host worker 线程调用
  `HostRuntime`/`StateStore`。
- 不要改变已分配设备的 `stableUid` 或 UniqueID 映射规则。
- 不要把 mock/假设备回退路径重新引入生产代码。

## 10. Skills 与外部文档

`.claude/skills/` 下的 `chip-tool-testing`、`python-test-runner`、
`zap-matter-analysis` 是从 SDK 仓库软链过来的，命令与路径按 **SDK 为 cwd**
编写。在本工程使用时必须翻译路径：

| skill 中的写法 | 本工程实际位置 |
|---|---|
| `scripts/run_in_build_env.sh`、`scripts/build/build_examples.py`、`scripts/activate.sh` | `third_party/connectedhomeip/scripts/...` |
| `src/python_testing/`、`src/app/tests/suites/`、SDK 的 `out/` | `third_party/connectedhomeip/...` |
| SDK 的 `build_examples.py --target linux-x64-*` | 本工程用 `./scripts/build.sh`，不要套用 |

skill 里通用的推理（用 jq/grep 查 ZAP、chip-tool 交互流程、认证用例跑法）适用，
具体命令和路径不能照抄。`code-driven-cluster-*` 系列 skill 面向 SDK 内部
cluster 开发，与本工程 out-of-tree 定位不符，不要套用。
