# DUWI Matter Bridge Core (dxh.matter.core.new)

DUWI 智能家居 Matter 桥接器。工程以 **out-of-tree** 方式引用
`connectedhomeip`（Matter SDK）：SDK 作为 git submodule 固定在
`third_party/connectedhomeip`（fork 自 `lujunquan/connectedhomeip`，
v1.6.1.0），本工程不修改 SDK 源码。

桥接器是**一个 C++ 可执行文件**（`dxh-matter-bridge`），进程内有两个运行时域：

- **HostRuntime**：DUWI 主机身份/登录、云 HTTP API、RPS WebSocket、LAN UDP、
  MQTT 云通道、设备/群组目录与状态合并、命令路由、SQLite、日志上传、OTA；
- **MatterRuntime**：connectedhomeip 的 Matter 事件循环、配网/fabric、动态
  endpoint、cluster 服务与属性上报。

两者只在同一进程的不同线程间通过值对象和有界队列交互。总体设计见
[docs/DESIGN.md](docs/DESIGN.md)，分层与数据流见
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)，数据库设计见
[docs/DATABASE.md](docs/DATABASE.md)，日常开发速查见
[docs/DEVELOPER_GUIDE.md](docs/DEVELOPER_GUIDE.md) 与
[AGENTS.md](AGENTS.md)。

---

## 1. 状态与边界

| 能力 | 状态 |
|---|---|
| HostRuntime：配置加载/解密、云登录、设备/群组全量对账 | 已完成（C++ 移植自 Go 基线 `dxh.homekit.core`） |
| 四路数据通道：云 HTTP、RPS WS 推送、LAN UDP、MQTT 云通道 | 已完成 |
| 38 设备 type / 14 群组 type → 27 profile 的状态映射与命令构造 | 已完成（`src/host/DeviceStateMapper.*`、`DeviceCommandBuilder.*`） |
| Matter 动态 endpoint/集群/BDBI/属性上报（25 种 `DeviceKind`） | 已完成（`src/bridge/*`） |
| 持久 endpointId 分配（3..0xFFFE，不复用）与 255 活跃容量 | 已完成，宿主侧及 in-process provider 验证 |
| 本地管理 HTTP（status/onboarding/配网窗口/fabric/factory reset） | 已完成（loopback + 可选 bearer token） |
| 日志/日志上传、单二进制 OTA（staging/确认/回滚）、setup PIN 持久化 | 已完成 |
| 真实控制器（Apple Home / Google Home / chip-tool）完整验收 | 未完成（见 docs/test/FEATURE_MATRIX.md） |
| Linux ARM 真机运行、systemd 守护、255 endpoint 长时间/资源验收 | 未完成 |
| 硬件 LED / 掉电检测 / IP-MAC 变化事件 | 未实现 |
| 生产 VID/PID、DAC/PAI 工厂数据 | 待替换（当前测试值为 CSA 测试 VID/PID `0xFFF1/0x8001`） |

---

## 2. 架构

```
                 ┌──────────────────────────────┐
                 │       Matter Controller      │
                 └──────────────┬───────────────┘
                                │ Read / Write / Invoke / Subscribe
                 ┌──────────────▼───────────────┐
                 │        connectedhomeip       │
                 │ data model / IM / mDNS / BLE │
                 └──────────────┬───────────────┘
                                │ dynamic endpoints + external attributes
   ┌────────────────────────────┴────────────────────────────┐
   │ src/app    (组合根: main / BridgeApplication / HostBridge)│
   └───────┬───────────────────────────────────────┬─────────┘
           │                                       │
   ┌───────▼────────────┐                  ┌───────▼───────────────┐
   │ src/bridge          │                  │ src/host              │
   │ MatterRuntime        │ 值对象 / 有界队列 │ HostRuntime           │
   │ BridgeEndpointManager│◀───────────────▶│ EntityCatalog/StateStore│
   │ BridgedDevice(+25)   │  stableUid/revision│ RPS/LAN/MQTT/命令路由 │
   │ BridgedAttributeAccess│                 │ DeviceStateMapper     │
   └───────┬─────────────┘                  │ DeviceCommandBuilder  │
           │                                 └──────┬───────┬────────┘
           │                                 ┌──────▼────┐ ┌▼──────────────┐
           │                                 │ src/duwi   │ │ src/platform   │
           │                                 │ 协议原语    │ │ 配置/日志/OTA   │
           │                                 └──────┬────┘ └┬───────────────┘
           └──────────────────────────────────────┴─────────┘
                                ▼
                      ┌──── src/model ────┐
                      │ EntityTypes/Profile │
                      │ DeviceTypes/单位换算 │
                      └────────────────────┘
```

分层规则：

- `src/model`、`src/duwi`、`src/host`、`src/platform` **禁止** include
  connectedhomeip 头文件，可脱离 SDK 编译和单测
  （`tests/check_repo_invariants.sh` 检查）。
- `src/bridge` 依赖 SDK 与 `src/model`；不读 SQLite、不碰云协议，与主机侧只
  通过 `model::EntityRecord`、命令回调和快照交互。
- `src/app` 是唯一同时持有 HostRuntime 与 MatterRuntime 的组合根。
- 状态唯一写者：HostRuntime 写主机状态/SQLite；MatterRuntime 写 Matter
  fabric/endpoint/属性。业务状态只沿 HostRuntime → MatterRuntime 方向投影。

---

## 3. 目录结构

```
dxh.matter.core.new/
├── .gn / BUILD.gn / args.gni       GN 根配置与默认构建参数
├── .gitmodules                     connectedhomeip 子模块（fork + 固定提交）
├── config/
│   ├── CHIPProjectAppConfigCommon.h        公共编译期参数（动态 endpoint 数量 255）
│   ├── env/{test,prod}/CHIPProjectAppConfig.h  VID/PID、产品名、测试配网开关
│   ├── hostconfig.yaml             主机身份 k1..k6（短码、hostSequence、secretKey…）
│   └── appconfig.yaml              云 API / RPS / SQLite / MQTT / LAN / 日志 / 管理端口
├── zap/
│   ├── dxh-bridge.zap              数据模型源文件（固定 endpoint 0/1/2）
│   ├── dxh-bridge.matter           由 ZAP 生成的 IDL，codegen 的输入（必须提交）
│   └── BUILD.gn                    chip_data_model 目标
├── src/
│   ├── model/                      SDK 无关领域模型（EntityTypes/ProfileTraits/
│   │                               ProfileValidation/UnitConversions/DeviceTypes）
│   ├── duwi/                       SDK 无关 DUWI 协议原语（Crypto/Json/JsonValue/Signatures/
│   │                               Mqtt*/UdpPackage/HttpClient/WebSocketClient/
│   │                               CloudApi/ApiPayloads/Url/TransportError）
│   ├── host/                       SDK 无关主机运行时（HostRuntime/EntityCatalog/
│   │                               DeviceStateMapper/DeviceCommandBuilder/
│   │                               StateStore/EventQueue/RpsClient/LanUdpService/
│   │                               MqttCloudService）
│   ├── platform/                   SDK 无关平台层（HostConfig/AppConfig/Log/LogUploader/
│   │                               Ota*/SetupPasscode/HostPower/SecureRandom）
│   ├── bridge/                     Matter 语义层（MatterRuntime/BridgeEndpointManager/
│   │                               BridgedDevice/BridgedAttributeAccess/
│   │                               EndpointIdAllocator/EndpointPublicationJournal/
│   │                               MatterRuntimeMapping/BridgeNodeName）
│   └── app/                        组合根（main/BridgeApplication/HostBridge/
│                                   LocalAdminHttp/MatterAdmin/SetupPasscodeArgs/
│                                   BridgeConfigurationManager）
├── scripts/
│   ├── setup.sh                    初始化软链接（幂等；--clean/--deinit）
│   ├── build.sh                    gn gen + ninja
│   ├── run.sh                      带开发默认参数运行
│   ├── test.sh                     快速宿主单测（无 SDK/OpenSSL/SQLite）
│   └── format.sh                   clang-format
├── tests/                          33 步宿主测试 + in-process Matter 容量 harness
│                                   （断言/固件/shell 公共工具见 TestSupport.h、
│                                   HostRuntimeTestFixture.h、lib/common.sh）
├── third_party/connectedhomeip     Matter SDK 子模块（只读）
├── docs/                           设计、构建、日志、MQTT、OTA、测试文档
└── out/                            构建输出（已 gitignore）
```

---

## 4. 快速开始

前置条件：

- Linux x86_64/aarch64 或 macOS 13+；`git`、`python3`、`ninja`、`clang`
  （SDK 的 `activate.sh` 提供 gn/ninja/zap）
- `connectedhomeip` 子模块已初始化（包含 SDK 自身的子模块）

```bash
# 1) 初始化 SDK 子模块与构建软链接（首次会下载数 GB）
git submodule update --init --recursive
./scripts/setup.sh

# 2) 构建（测试环境 -> out/debug/dxh-matter-bridge）
./scripts/build.sh
DXH_ENV=prod ./scripts/build.sh     # 正式环境 -> out/prod

# 3) 运行（开发默认：--discriminator 1234 --KVS /tmp/dxh-matter-bridge.kvs）
./scripts/run.sh
```

> 构建注意：`args.gni` 默认开启 `matter_enable_tracing_support = true`，需要
> SDK 的 `third_party/perfetto/repo` 子模块已初始化。VS Code 的构建任务
> （`.vscode/tasks.json`）使用
> `DXH_GN_ARGS='chip_crypto="boringssl" is_clang=true treat_warnings_as_errors=false matter_enable_tracing_support=false'`
> 关闭 tracing。命令行构建若遇到 perfetto 源文件缺失，请初始化该子模块或传入
> 同样的 `DXH_GN_ARGS`。

运行需要可加载的 `config/hostconfig.yaml` 与 `config/appconfig.yaml`（或通过
`DXH_APP_CONFIG` 指定 appconfig）；两者缺失/不可解析时桥接器 fail fast，以退出码
1 结束（不再有 mock 设备回退路径）。

---

## 5. 运行时配置

- **`config/hostconfig.yaml`**：主机身份
  - `k1` 短码（如 `57515651`）：派生本地加密密钥 `"DUWI2020"+k1`，也是桥接器
    显示名 `DUWI Bridge <短码>` 的后缀
  - `k2` hostSequence（AES-CBC 加密）、`k3` secretKey（AES-CBC 加密）
  - `k4` productModel、`k5` 环境（Debug/Develop/Production）、`k6` root 密码（加密，未解密使用）
- **`config/appconfig.yaml`**：
  - `systemConfig`（日志级别、本地管理 HTTP 端口 `httpServiceListenPort`，默认 10001）
  - `duwiApiConfig`（云 HTTP API 地址、appKey/secretKey 加密字段、版本号等）
  - `duwiRpsconfig`（RPS WebSocket 地址与凭据）
  - `duwiSqliteConfig`（`path/` + `schema`，如 `db/duwi.db`）
  - `duwiMqttBrokerConfig`、`duwiUDPConfig`、`logHttpClientConfig`
- **SQLite（`db/duwi.db`，schema v4）**：`t_entity`、`t_endpoint_publication`、`t_binding`、
  `t_setup_pin`、`t_schema_migration`；`t_entity` 的状态属性整体存 `state_json`；
  完整表结构、约束、迁移与运维说明见 [docs/DATABASE.md](docs/DATABASE.md)。
- **Matter KVS**（`--KVS`，默认 `/tmp/dxh-matter-bridge.kvs`）：fabric/ACL 与
  属性持久化（如 EP0 NodeLabel）。
- **日志**：自有代码统一使用 `DXH_LOG_*` 宏，JSON 行写入 `./logs/log.log`
  （按 `systemConfig.logReportLevels` 过滤；Matter SDK 的 `ChipLog*` 经重定向
  汇入）；Logger 安装前的配置/启动错误以 `[bootstrap] ...` 写 stderr；
  详见 [docs/LOGGING.md](docs/LOGGING.md)。

---

## 6. 配网与常用验证

Matter setup PIN 首次启动时随机生成并持久化在 SQLite `t_setup_pin` 表，后续启动
不变；也可用 `--passcode <PIN>` 显式指定。查看：

```bash
sqlite3 db/duwi.db "SELECT passcode FROM t_setup_pin"
```

桥接器自身名称为 `DUWI Bridge <短码>`：配网发现阶段通过 mDNS `_matterc._udp`
的 `DN` 记录（`src/app/BridgeConfigurationManager.*`）提供；入网后通过 EP0
BasicInformation `NodeLabel`（`src/bridge/BridgeNodeName.*`，仅在 KVS 中尚无
NodeLabel 时写入，控制器改名优先）提供。

chip-tool 验证（动态 endpoint 号从 3 起按 stableUid 持久分配，先用
`parts-list` 查看实际编号）：

```bash
CT=third_party/connectedhomeip/out/linux-x64-chip-tool-clang/chip-tool
$CT pairing onnetwork 1 <PIN>
$CT descriptor read parts-list 1 0
$CT descriptor read device-type-list 1 <endpoint>
$CT bridgeddevicebasicinformation read reachable 1 <endpoint>
$CT onoff read on-off 1 <endpoint>
$CT onoff toggle 1 <endpoint>
```

本地管理 HTTP（`systemConfig.httpServiceListenPort`，默认只绑定 loopback；设置
`DXH_ADMIN_TOKEN` 后所有路由要求 `Authorization: Bearer <token>`）：

- `GET /health`、`GET /api/status`
- `GET/POST /matter/commissioning-window`、`GET /matter/onboarding`
- `GET /matter/fabrics`、`POST /matter/fabrics/remove`、`POST /matter/factory-reset`
  （需要精确确认短语，详见 `src/app/LocalAdminHttp.h`）

---

## 7. 数据模型

- `zap/dxh-bridge.zap` 是唯一数据模型源文件，同时提交 `.matter`（两者都是输入）。
- 固定 endpoint：
  - `0`：root device
  - `1`：Aggregator（所有桥接设备的 parent endpoint）
  - `2`：ZAP placeholder，运行时被禁用；**所有动态 endpoint 用到的 cluster 必须
    同时出现在这里**
- 动态 endpoint 从 `3` 开始，同时活跃最多 255 个（slot 0..254）；endpointId 持久
  单调分配至 0xFFFE，不复用给另一个 stableUid。

修改数据模型的流程见 [zap/README.md](zap/README.md)。

---

## 8. 测试

```bash
./scripts/test.sh                        # 3 组快速宿主单测（无第三方库依赖）
./tests/run_host_tests.sh                # 33 步完整宿主测试（需要 OpenSSL/sqlite3）
./tests/run_matter_capacity_integration.sh  # 进程内 Matter 栈容量 harness（需要 5540 端口空闲）
```

测试代码共用 `tests/TestSupport.h`（断言框架）、`tests/HostRuntimeTestFixture.h`
（HostRuntime 系列测试固件）和 `tests/lib/common.sh`（OpenSSL/SQLite 探测）。

真机/控制器验收与未覆盖项见 [docs/test/TEST_PLAN.md](docs/test/TEST_PLAN.md)、
[docs/test/FEATURE_MATRIX.md](docs/test/FEATURE_MATRIX.md)。

---

## 9. 已知限制 / Roadmap

完整清单见 [docs/test/FEATURE_MATRIX.md](docs/test/FEATURE_MATRIX.md)。主要项：

- 真实控制器（Apple Home / Google Home / chip-tool）完整验收、Linux ARM 真机
  长时间/资源验收尚未完成。
- 硬件 LED、掉电检测、IP/MAC 变化事件未实现。
- Actions / Rooms / Composed Device 未启用。
- 生产 VID/PID、DAC/PAA 证书与工厂数据待补充。
- CI 只跑 SDK 无关单测；完整 Matter 构建在 self-hosted runner 上执行。

---

## 10. SDK 版本

工程只通过软链接引用 SDK，不复制 SDK 源码。升级 SDK 时：

```bash
cd third_party/connectedhomeip && git fetch && git checkout <tag/commit>
cd ../dxh.matter.core.new && ./scripts/build.sh --clean
```

若 SDK 更新导致 API 变化，优先修改 `src/bridge`、`src/app` 中的适配代码，保持
`src/model`、`src/duwi`、`src/host`、`src/platform` 稳定。
