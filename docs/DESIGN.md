# dxh.matter.core.new C++ 单进程完整设计（v2）

> 状态：设计稿，不代表已经实现（当前实现状态见 ARCHITECTURE.md / DEVELOPER_GUIDE.md /
> FEATURE_MATRIX.md）。
>
> 本版按 2026-12-23 的用户决策重写：目标主机为 **Linux ARM**；采用
> **一个 C++ 可执行文件、进程内两个运行时域**的总体架构；所有映射冲突
> 逐项定案；正式认证/VID/DAC 后补；验收容量为 **255 个动态 endpoint**。
>
> 上一版双进程（Go hostd + C++ bridge）方案及完整基线审计保留在
> [DESIGN_V1_TWO_PROCESS.md](DESIGN_V1_TWO_PROCESS.md)。v1 的基线证据、
> 设备映射总表和验证细节仍可查；**架构、线程边界、冲突取舍和容量口径以
> 本文件为准**。两文冲突时执行本文件。
>
> 当前实现细节（模块文件清单、`ProfileTraits` 元数据表、统一 `DXH_LOG_*` 日志与
> `LogBootstrap`、测试支撑层）以 [ARCHITECTURE.md](ARCHITECTURE.md)、
> [DEVELOPER_GUIDE.md](DEVELOPER_GUIDE.md)、[LOGGING.md](LOGGING.md) 为准。

## 0. 结论

### 0.1 采用单进程，不采用 Go 边车、也不采用 cgo 嵌入

用户要求保留当前 C++ 整体架构。因此最终程序是一个可执行文件
`dxh-matter-core`：

* **HostRuntime（主机运行时）**：保留原 `dxh.homekit.core` 的非 HAP 功能，
  包括主机身份/登录、HTTP API、RPS WebSocket、MQTT、LAN UDP、设备与群组
  目录、命令选路、SQLite、日志、OTA、本地管理 HTTP 和硬件事件。
* **MatterRuntime（Matter 运行时）**：connectedhomeip 的 Matter 线程、
  commissioning/fabric、动态 endpoint、cluster 服务、属性上报和控制器
  交互，沿用 `src/bridge` 的职责。
* 两者在**同一进程、不同线程和不同事件域**中运行，以 C++ 值对象和有界队列
  传递状态与命令。没有 Python/Go/Node 运行时、没有 Unix socket、没有
  protobuf 进程协议、没有第二套 TLS。

这意味着非 HAP 的 Go 业务逻辑不是“保留原进程”，而是**用 C++ 重新实现
等价能力**。这是单进程方案的主要成本：Go 代码只能作为行为规格/测试
oracle，不能在生产二进制中复用。方案选择及与备选方案的比较见第 2 节。

### 0.2 不变的正确性规则

1. HostRuntime 是迪惟主机状态、设备/群组目录和命令路由的唯一写者；
   MatterRuntime 是 Matter fabric、ACL、endpoint、cluster 和属性的唯一写者。
   业务状态只沿 HostRuntime → MatterRuntime 方向投影。
2. Matter 命令成功只表示 HostRuntime 已接受/交给迪惟后端，**不等于设备
   已到目标状态**。Current/Measured 属性只在 HostRuntime 提交新状态后改变；
   不得为了“写后马上读一致”先改属性。
3. 状态以**完整实体记录 + hostEpoch + revision** 交接。缺失不是 0/false；
   未知用 nullable 表示；不可 null 的强制字段没有有效值时不发布 endpoint，
   已发布后保留最后有效值并以 `Reachable=false` 表示不可用。
4. 身份、endpoint 号和 `ConfigurationVersion` 分开：`stableUid` 随机且
   持久、`UniqueID` 一经暴露不变、endpointId 持久且不复用给另一稳定身份、
   `ConfigurationVersion` 随结构性配置变化持久递增。
5. `255` 是**同时活跃的动态 endpoint 目标值**（设备 endpoint + 群组虚
   endpoint 合计；由动态 slot 0..254 承载），不是“测试工具恰好看到 255 次”
   或只算设备的数字。endpointId 是另一维的 16-bit 持久标识，会从 3 起
   单调增长并可能超过 257；不能把活跃容量窗口误当成 endpointId 只能用
   3..257。在目标机上实际通过前，不能把这个目标宣传成已验证容量。

### 0.3 相较 v1 的变化

| 项目 | v1 双进程方案 | 本版 |
|---|---|---|
| 部署 | Go hostd + C++ bridge 两个进程 | 一个 C++ 可执行文件 |
| 进程边界 | Unix socket RPC、协议编解码 | 进程内线程/值对象/有界队列 |
| 非 HAP 逻辑 | 直接复用 Go 代码 | C++ 等价重写，Go 基线作为行为 oracle |
| 持久化 | host SQLite + bridge registry 文件 | 一个领域 SQLite（公开元数据）+ SDK KVS |
| 阶段隔离 | 两个 systemd 单元、可分别重启 | 一个 systemd 单元；一次性重启与恢复 |
| 映射冲突 | 部分列为待产品决定 | 第 3 节全部逐项定案 |
| 容量 | 先保 149、255 需再验证 | 验收目标明确为 255 个动态 endpoint |
| 正式认证 | 未决 | 推后进行；第 3.3 节登记认证债，不阻塞功能阶段 |

---

## 1. 目标、边界与沿用的事实

### 1.1 必须保留的 HomeKit 功能语义

这些是基线源码中存在的真实行为，不因换协议而改变：

* 迪惟主机身份、登录/签名/令牌、房屋绑定、`HostControlMode`（auto/lan）；
  云 HTTP、RPS WebSocket、MQTT、LAN UDP 四条业务通道的帧格式和路由规则。
* 设备/群组的全量对账；`isUse` 过滤；群组是独立业务对象，不从成员状态
  聚合；`syncHostSequences` 的逐主机群组 LAN 下发。
* 全部设备族：on/off 灯与开关、插座、调光、调色温、RGB、窗帘/卷帘/
  百叶/开窗器、空调、地暖、新风、温湿度/光照/CO2/IAQ/人体/运动/多参数
  传感器、遥控器，以及 14 种群组类型（别名共享实现）。
* 部分字段状态更新：缺失字段不是 false/0；云 RPS 与 LAN 之间按原
  `HostControlMode` 和网络状态选路；不能合并两个来源造成一个假状态。
* 主机 OTA、日志、SQLite 绑定、掉电检测、LED、网络变化等系统功能。

基线映射总表在 v1 的 §5.2；单位/取值范围在 §5.4。除本文件 §3 明确改判
的冲突项外，仍按该表执行。v1 第 1 节的基线审计也仍然是事实依据。

### 1.2 不复制哪些基线缺陷

v1 §1.4 的审计仍有效，尤其：HAP 本地乐观改值、云错误/空列表误清空目录、
消息乱序/丢事件、`HapId` 自增身份、状态分支遗漏、空调 mode 的 0..45
范围、温度传感器默认范围导致负温被截、风向 auto/manual 映射相反、恒定
`OutletInUse`、没有 Reachable、群组伪造 CurrentTemperature、TLS 跳过
校验、无鉴权 PIN 路由。C++ 移植要保留的是**业务语义**，不是这些缺陷。

### 1.3 本轮已确认的决定

* 目标运行环境：Linux ARM 主机（用户确认）。系统服务、文件路径、网络、
  BlueZ/IPv6 设计均按 Linux；当前开发机的 x64/macOS 结果不算验收。
* 不保留 Go 运行时，不用 cgo 包 Go library。Go 源码只是迁移的规格和
  行为 oracle；产品二进制为 C++。
* 映射冲突按第 3 节逐项处理；不能以“后续再定”留给实现者猜。
* 正式认证、正式 VID/PID/DAC 工厂数据后补。**后补不等于不记债**：功能
  阶段临时选择产生的认证障碍必须明确记录（§3.3），不能声称已经合规。
* 容量验收目标：255 个同时活跃的动态 endpoint（设备和群组合计），不是
  仅构造 255 个对象或只读一个静态常量。

---

## 2. 纯 C++ 单进程架构

### 2.1 方案比较

| 方案 | 判定 | 说明 |
|---|---|---|
| **A. C++ 单进程，两个运行时域** | **采用** | 一个二进制、一套构建；保留现有 C++ 结构与 Matter SDK；非 HAP 部分用 C++ 重写 |
| B. Go hostd + C++ bridge（v1） | 不再采用 | 复用 Go 最多但有两个进程、UDS 协议、两套构建/升级和双写一致性问题 |
| C. C++ 通过 cgo 链接 Go 共享库 | 不采用 | 形式上单进程，实际把 Go GC/调度器和 C++ 对象生命周期耦合；崩溃/线程/构建复杂度更高 |
| D. Go 实现 Matter（第三方库） | 不采用 | 无证据表明能替代 connectedhomeip 的完整协议、测试和认证生态 |

对 A 的代价要直说：Go 的配置、HTTPS/签名、RPS WebSocket、MQTT、LAN UDP、
SQLite 迁移、OTA、硬件和本地 HTTP 都要从零或第三方库写成 C++。它不是
“继续用 v1 的 hostd”，也不是“只改一个 `IDeviceAdapter`”。因此 C++ 移植
的阶段和退出条件在 §5 单列，不能用现有 C++ 骨架的 43 个 host checks 代替。

### 2.2 单进程的模块边界

继续保持“单向依赖”，但将主机业务放回 C++ 工程内部：

```text
dxh-matter-core（一个可执行文件）
├── src/model/          // SDK 无关：EntityRecord、profile（ProfileTraits 元数据）、规范单位、状态
├── src/duwi/           // SDK 无关：HTTP 签名、RPS、MQTT、LAN UDP 编解码/加解密
├── src/host/           // SDK 无关：HostRuntime、登录/令牌、目录、合并、命令路由
├── src/platform/       // SDK 无关：配置、SQLite、网络/硬件、本地 HTTP、日志、OTA
├── src/bridge/         // Matter SDK：动态 endpoint、cluster、BDBI、上报
└── src/app/            // 组合根：SDK 初始化、HostRuntime/MatterRuntime 接线
```

（v1 骨架阶段的 `src/adapters/IDeviceAdapter` + `MockDeviceAdapter` 以及
`BridgeApplication` 的 mock 回退路径已按本设计移除；配置不可加载时桥接器
fail fast。）

依赖方向：

```text
app ──▶ host ──▶ duwi / platform / model
 │        └──────────────────▶ model
 └────▶ bridge ──▶ model
```

* `src/model`、`src/duwi`、`src/host`、`src/platform` 不得 include
  connectedhomeip。它们必须能脱离 SDK 单测；这是对原 AGENTS 约束的自然
  扩展。
* `src/bridge` 只依赖 SDK 和 `model`；不能直接读 SQLite、不能 include
  云协议实现。它通过 `app` 注入的 HostRuntime 接口取快照/发命令。
* `src/app` 是唯一同时持有 HostRuntime 和 MatterRuntime 的地方。
* v1 的同步 `IDeviceAdapter`（`Discover/SetOnOff`）契约不再足以表达
  20 多类设备、运行期增删、异步确认和群组，已在本实现中移除；主机侧统一
  通过 `HostRuntime` 的初始快照/事件/命令提交接口与 `MatterRuntime` 交互。

### 2.3 线程与所有权

不能在 Matter 线程做 HTTP/WebSocket/MQTT/UDP/SQLite 操作，也不允许网络
线程直接改 Matter 对象。建议的稳定结构：

| 执行域 | 所有权 | 规则 |
|---|---|---|
| Matter event loop / `PlatformMgr` | 所有 `BridgedDevice`、endpoint、cluster server、属性、DataVersion、BDBI、fabric/ACL | 只在该线程调用 Matter API；跨线程更新必须投递 |
| Host event loop（单线程） | 登录/令牌、控制模式、云/局域网连接状态、实体目录、revision、命令路由 | 所有 host actor 的状态变更在此串行；网络回调线程只投递消息 |
| Storage writer（单线程） | 领域 SQLite 的写事务、migration、endpoint publication | SQLite 仅此处写；提交后再发状态给 Host/Matter |
| 有界 worker pool | 阻塞的 HTTP POST、下载、压缩、系统查询等 | 不持锁进入事件循环；结果投递回 Host loop |
| 本地管理 HTTP / OTA 控制 | 与 Host loop 共用或投递到 Host loop | 不允许在回调中阻塞 Matter 线程 |

单进程不意味着“共享内存随便改”。每个实体在 Host loop 上有 actor/strand 式
串行队列，所有来源（RPS、LAN、MQTT、本地命令）统一入队、合并、分配
revision。Matter thread 不会被数据来源直接唤醒。

采用 `HostEventLoop` 后，RPS/MQTT/HTTP 客户端线程、定时器、UDP 读线程
都只是事件生产者：不能直接写实体表。这样保留 v1 对乱序/去重的处理，
同时不引入多进程传输。

### 2.4 进程内契约（替代 v1 的 UDS RPC）

不再需要：

* Unix socket、路径权限、对端凭证、IPC 版本协商；
* protobuf/长度前缀的进程间序列化；
* “bridge 先启动等 hostd 连接”的乱线场景。

保留相同的语义模型，改为 C++ 值对象：

```text
EntityRecord {
  hostEpoch, revision
  stableUid
  kind: device | group
  sourceKey
  present
  name, profileId, profileRevision
  online, availability
  state { optional fields in canonical units }
  metadata
}
CommandRequest { requestId, stableUid, command, args, deadline }
CommandResult  { requestId, accepted | rejected | unsupported | timeout | indeterminate }
```

* HostRuntime 启动时给出 `snapshot`（`hostEpoch` + snapshot revision），之后
  用 `EntityChanged` 事件只推新 revision 的**完整记录**。MatterRuntime 若
  发现事件队列溢出/缺口，重新请求完整快照；不能把旧 revision 与
  新 `hostEpoch` 比较。
* `hostEpoch` 在 HostRuntime 每次初始化时随机生成；revision 仅在 epoch 内
  单调。它与 v1 的 hostSessionId 同义。崩溃/重启不需要恢复上次 sent seq。
* 事件/快照传递 `std::shared_ptr<const EntityRecord>` 或在有界队列里转移
  所有权；禁止传指向 Host 可变状态的裸指针。队列有界；满时请求重同步，
  不能丢弃一次“最终状态”后继续装作正常。
* 命令提交返回一个异步 `CommandResult` 句柄。调用方不能阻塞 Matter 线程；
  收到 Host 的完成结果后再由 Matter thread 回 Interaction Model。
* 管理操作（开/关 commissioning window、移除 fabric、Matter factory reset）
  直接是本进程 `MatterRuntime` 的方法，由 Host 的本地认证 HTTP 调用。
  没有 `Admin*` UDS RPC。
* 状态、命令、管理操作的顺序问题仍在：命令队列按实体 FIFO，状态按 revision
  排序，I/O 结果异步回调可能乱序。不要因为“同一进程”就省掉这些检查。

### 2.5 启动、退出和失败恢复

单进程的启动顺序（逻辑）：

1. 读 `/etc/hostconfig/hostconfig.yaml`、环境/版本；解析失败 fail fast。
2. 打开领域 SQLite，执行版本化 migration；加载 t_entity、t_binding、
   endpoint publication/stableUid；生成新的 `hostEpoch`。
3. 以 DB 的 last-known snapshot 建初始实体快照（若字段缺失，不发布该
   endpoint，见 v1 5.4 的未知策略）。
4. `ChipLinuxAppInit()` / SDK 平台和 Matter storage；`ApplicationInit()`
   在 Matter thread 上按快照建立动态 endpoint 和 BDBI。
5. 启动 HostRuntime 的事件循环和网络重连；随后所有变化只通过事件队列
   回投 Matter thread。
6. 进入 SDK 主循环；本地 HTTP、状态上报、Matter 服务就绪由健康状态表达。

退出时先停止接受新命令，flush SQLite，再停止 Host loop 和 SDK。崩溃时
由**一个** systemd 单元重启整个进程；fabric/ACL 在 SDK KVS 中、实体和
endpoint 映射在 SQLite 中，重启后重建 endpoint。因为只有一个进程，
不再存在“hostd 重启后 bridge 保留旧连接”的独立恢复问题；全部恢复就是
完整启动流程。

代价要明确：Host loop 卡死或崩溃会同时停掉 Matter（进程级隔离消失）。
用有界事件、禁止阻塞、watchdog、信号/退出处理和持久化恢复弥补；不把
这个方案说成有双进程一样的故障域隔离。

### 2.6 本地 HTTP、配置、安全

* 沿用 `hostconfig.yaml` 的 k1..k6 语义和云端登录流程，但 C++ 重写
  解析/解密/校验。`Environment` 仍是 hostconfig 的取值，不存在 Go 代码
  里的 README 误述 `DXH_ENV`。
* TLS 的 CA/主机名校验必须打开；不允许把基线的 `InsecureSkipVerify`
  当作兼容性。证书不合法时修证书/仓库，不能降级。
* 本地 HTTP 承载 `/matter/onboarding` 和管理接口；仅本机/受信管理面可用，
  开启 commissioning window、清 fabric 需要已认证的明确用户操作。
  `GET /homekit/pin` 移除（410 或不存在）。不要保留无鉴权局域网入口。
* `/etc/hostconfig`、SQLite、SDK KVS、日志和 OTA 文件的权限按真实服务
  账号设置；Bridge 部分不需要 root。硬件/LED/重启等特权操作最小化。
* 基于现有同步/云 API 的协议细节（app secret、签名、AES）继续兼容，
  但凭据不放源码、不放日志；正式替换密钥与证书属于后补认证阶段。

### 2.7 依赖和构建选择

先复用 connectedhomeip 已经带入的 TLS/密码学/工具链，不急着为所有
模块各选一套。Gate 0 评估并固定版本：

* SQLite（官方 amalgamation 或固定版本，单写线程）；
* libevent 或 libuv 作为 Host 事件循环/定时器/本地 HTTP 基础；
* libcurl（HTTPS，必要时 WebSocket）或等价的异步 HTTP 库；
* Paho MQTT C（现有云端主题/自动重连语义要复刻）；
* mbedTLS/OpenSSL（与 SDK build 兼容的那一套）、JSON（如
  nlohmann/json 或 rapidjson）、YAML 解析（hostconfig）、zip 解压/哈希；
* OpenSSL 与 mbedTLS 同时带入会使内存和攻击面上升；实际以 SDK 的
  TLS 选择为主，评估能否共享密码学库。

不是必须在方案阶段锁定某个库版本。**必须锁定的是行为契约**：不阻塞
Matter 线程、证书校验、有界内存、超时/重试、CORS/鉴权边界。把选择结果、
哈希和许可证写入 `docs/BUILD.md`，并在目标 ARM 环境重做构建验证。

---

## 3. 映射冲突：逐项定案

### 3.1 原则

先把“功能保真”作为本阶段目标。对于标准 Matter 无法同时表达 HAP
能力的情况，选择一个明确的功能路径，记录其后果；正式认证阶段必须
逐条复审。**不能**同时声称“能力一致”和“完全符合认证”，也不能把
冲突留成“待测试后再定”。

### 3.2 冲突登记表

| ID | 基线能力 / 冲突 | 本阶段决定 | 后果 / 认证债 |
|---|---|---|---|
| C-01 | `3-002` 与 `Color` 群组：只有 On + 色温，没有亮度 | 用 `0x0100 On/Off Light` + `ColorControl` 的 CT-only 额外 server cluster；不加 LevelControl，不伪造亮度 | ColorControl 不在 0x0100 的 cluster 表内，TC 会判 extra cluster → **认证债**；Apple Home 实际是否展示 CT 必须进 Gate 3 与 §6 的控制器验收 |
| C-02 | `3-004..006` 与 RGB/RGBW/RGBCW 群组：只有 HS/Brightness，没有 CT | 用 `0x0101 Dimmable Light` + `ColorControl` 的 HS+XY 额外 server cluster；不声明 CT、不发送 CT 命令 | 同上是额外 server cluster **认证债**；不把 HS-only 冒充需要 XY+CT 的 0x010D |
| C-03 | `5-001` 空调 Auto 只有一个 `ac_set_temp` | 暴露 Thermostat 的 HEAT+COOL+AUTO；`MinSetpointDeadBand` 显式写 0 并持久化（1.6.1 默认是 20，不能吃默认值），`OccupiedHeatingSetpoint` 与 `OccupiedCoolingSetpoint` 始终相等并同步为那一个目标；任一写入/`SetpointRaiseLower` 都更新两者并只发一次 `ac_set_temp` | 控制器可能显示两个数值相同的设定点；死区=0 有依据（规范允许 0..127 并满足 `heating + deadband <= cooling`），无需伪造第二个目标。实测云端 `ac_mode` 还会上报 `"wet"`（除湿）：映射为 `kDry` ↔ Thermostat SystemMode Dry；其它未知非空模式按 auto 处理，不使整次同步失败 |
| C-04 | `5-003` 新风只有 `fa_work_mode` 的 auto 或 manual，FanControl 没有 manual 枚举 | Air Purifier；FanControl 的 mandatory 属性 FanMode、FanModeSequence、PercentSetting、PercentCurrent 全部实现。`FanModeSequence=OffHighAuto`，开启 `AUT`；Off→OnOff false/FanMode Off/PercentSetting 0；on+manual→OnOff true/FanMode High/PercentSetting 100；on+auto→Auto/PercentSetting=null。PercentCurrent 用 0（停）/100（运行）表示，不声称多档。`fa_switch`/`fa_work_mode` 反向写入同此映射 | “manual”在控制器显示为 High；不宣称有低/中档。若 Apple Home 不显示该 sequence，必须在 Gate 3 改映射并重测。实测云端 5-003 还会上报 `fa_work_mode="exhaust"` / `"indoor_loop"` 等非 auto 模式：分别映射为 `kExhaust` / `kIndoorLoop`（其它未知非空模式按 manual 处理），展示为 High 且不使整次同步失败；反向控制仍只写 manual/auto |
| C-05 | `9-002-004/005` 遥控开关/灯：控制器写入触发 `custom_key1/2`，设备没有真实负载状态 | 虚拟 On/Off 动作 endpoint：RemoteSwitch→`0x010F Mounted On/Off Control`，RemoteLight→`0x0100 On/Off Light`；On 永远调用 `custom_key1`，Off 永远调用 `custom_key2`，不能被 OnOff server 的“同值短路”吞掉 | `OnOff` 只表示最近一次成功发出的动作，不是负载反馈；不写回云端状态数据库。语义债记录，正式阶段复审 |
| C-06 | `9-002-002/003/012/013` 遥控窗帘只有 Open/Close 键动作 | WindowCovering（只声明 Lift，不声明 PositionAwareLift）；**必须自注册 UpOrOpen/DownOrClose 命令入口，不能用 stock ember WindowCovering callbacks**（LF-only 分支不会调用 delegate，直接发 Success）；Open→`custom_key1`，Close→`custom_key3`，不暴露 0..100% 的真实定位 | 从基线“任意百分比都映射到 open”修正为真实的两键能力；不伪造百分比。语义债与 C-05 同类；LF-only 若用 stock callbacks 会 silent no-op，见 3.2 补充 |
| C-07 | `7-006` 只有 CO2，没有“纯 CO2 传感器” device type | 用 Air Quality Sensor `0x002C` + CO2 Concentration Measurement；`co2≤1000`→AirQuality Good(1)，`>1000`→Poor(4)，无读数→Unknown(0)，保留基线 >1000 的告警阈值 | 给 AirQuality 增加了一个由 CO2 推导的等级，属于产品语义决定；CO2 真实数值仍来自浓度 cluster |
| C-08 | `7-009` 只有 Motion，没有 Motion 专用标准 device type | 用 Occupancy Sensor `0x0107` + OccupancySensing；打开 PIR feature，`OccupancySensorType=PIR(0)` 且 `OccupancySensorTypeBitmap=PIR bit 0x01`（两者都按 FeatureMap 推导），Occupancy bit 映射 `trigger_state` | HAP Motion 与 Matter Occupancy 的语义合流；保留布尔语义，不额外宣称存在其他 occupancy 来源 |
| C-09 | `AC`/`FH` 群组没有真实当前温度（基线把设定值当 CurrentTemperature） | Thermostat 的 LocalTemperature 用 null（该属性 nullable）；只报告实际有的模式/设定值 | 不复制伪造温度；控制器可能显示无当前温度，这是正确结果 |
| C-10 | `FA` 群组只有 `fa_switch`，没有 `fa_work_mode`/传感器 | 仅发布最小 On/Off 开关组（On/Off Plug-in Unit 模板），名称标注为“新风组”；不给 FanMode/传感器 | 不把缺失的 fan mode 编出来；不宣称它是完整 Air Purifier 语义 |
| C-11 | HAP AirQuality 1..5 与 Matter AirQuality 枚举不是一一对应 | 基线 1 Excellent→Matter 1 Good；2→2 Fair(FAIR)；3→3 Moderate(MOD)；4→4 Poor；5→5 VeryPoor(VPOOR)；未知→0。声明对应 feature bits；保留 v1 的阈值计算 | 这是确定映射，不是 1:1。没有 Matter Excellent 对应；需 §4 检查 Apple Home 显示 |
| C-12 | `Name` 是云端可变显示名；BDBI.NodeLabel 一旦提供则可写、最大 32 字节 | NodeLabel 可写；初始/无覆盖时用云端名（UTF-8 码点安全截断）；控制器写入保存为本地覆盖，不回写云端；云端名字变化时默认清覆盖 | 写回只在本地生效；32 字节截断；不把 RoomNo 当 room/label |
| C-13 | 其余之前“要等控制器矩阵决定”的选择 | 本版锁定：`1-003/1-006/3-009` 用 `0x010F Mounted On/Off Control`；插座用 `0x010A On/Off Plug-in Unit`；`3-001` Dimmable Light；`3-003` Color Temperature Light；`4-003/4-004` 带 Tilt 的 Window Covering；`5-002` HeatingOnly Thermostat | 控制器不识别这些类型时是 Gate 3 失败，不允许逐现场偷偷换类型；型别选择进入支持清单 |

**对 C-01/C-02 的补充**：不能改用 `0x010C Color Temperature Light` 来
“吸收”色温-only 灯，因为该 device type 强制 LevelControl（亮度），而基线
设备没有；也不能把 `0x010D Extended Color Light` 当成 HS-only，因为它强制
XY+CT。本阶段为了功能保真采用额外 cluster 的明确 superset；**它不是已认证
配置**，正式认证阶段可能需要硬件支持更多能力、采用 CSA 认可的方案，或者
产品书面接受能力降级。这个债务不能隐藏在“Matter 兼容”措辞后面。

**对 C-05/C-06 的补充**：Matter `Generic Switch` 是设备向控制器发按钮
事件的输入语义，没有“控制器调用标准命令让设备按一个键”的方向，因此
不能用它实现基线遥控器。选择虚拟 On/Off 动作 endpoint 是行为上最接近
HAP 的组合；它需要专门的命令处理，不能用 stock OnOff server 的“值相同
就不执行”路径。该语义必须列入产品差异说明。

**C-06 的 LF-only 陷阱**：stock `WindowCoveringCluster` 的 UpOrOpen/
DownOrClose 只有在声明 PositionAwareLift feature 时才调用 delegate；只声明
Lift 的 C-06 正好在分支外，既不写 Target 也不回调，却仍会向控制器
AddStatus(Success)。因此 C-06 必须自注册 WindowCovering 命令入口（或等价
包装）；回归测试必须断言 LF-only 模型下 Open/Close 各产生一次
`custom_key1`/`custom_key3`。不能直接复用
`emberAfWindowCoveringClusterUpOrOpenCallback`/`DownOrCloseCallback`。

**对 C-03 的补充**：`MinSetpointDeadBand` 在 1.6 数据模型允许 0..127，
因此“两个设定点相等 + 死区 0”满足 Auto 的约束。不要把 v1 中“不能设成
相等”的保守结论当作本版决定；本版按规范约束和实际测试为准。仍需验证
Apple Home 在 Auto 下如何写两个设定点，且所有路径都只产生一个
`ac_set_temp`。

**对 C-09 的补充**：LocalTemperature 在 1.6.1 是 nullable，允许组 endpoint
报告 null；不要顺便声明 LTNE feature（声明后会有额外的永远 null/校准
约束）。

### 3.3 正式认证后补清单

2026-12-23 用户确认正式认证后补。以下不是“无问题”，而是**已知的
认证债**，在功能实现/控制器测试中允许存在，认证前必须处理：

* C-01/C-02：ColorControl 作为设备类型外的额外 server cluster；当前
  Matter 数据模型没有对应的“CT-only Light”/“HS-only Light”标准类型。
* C-05/C-06：用有状态 OnOff/WindowCovering 承载无状态遥控动作的语义；
  如果认证对 device type 的运行语义有要求，需要另行设计。
* C-07/C-11：AirQuality 的推导等级、HAP 到 Matter 的枚举换算需要产品
  与测试确认其语义；不要对客户说“同一 AQI 数值”。
* C-04：manual→High 是工程映射；是否能在各控制器显示、是否应换成
  ModeSelect 或增加真实 FanControl 能力，需要认证前复审。

其余标准映射继续按 v1 §5.2/5.4/5.6 执行：不要丢 Identify、Groups、
Scenes Management；使用所选全局 SpecificationVersion 对应的
device-type revision；1.6.1 的 Root Groupcast 条件必须按 v1 处理。

---

## 4. 255 个动态 endpoint 的容量设计

### 4.1 容量口径

**验收目标**：同时活跃的 bridged dynamic endpoint 数量最多 255 个，由
SDK 的动态 slot 0..254 承载；其中设备 endpoint 与群组虚拟 endpoint 共用
这 255 个名额；固定 root/aggregator/placeholder（0/1/2）不计入。这与
当前构建的 `CHIP_DEVICE_CONFIG_DYNAMIC_ENDPOINT_COUNT=255` 一致。

如果产品要求“255 个真实设备，另外还要群组”，那就超过当前 255 个
动态槽位，必须扩展配置并重新做本节的验证；本方案不偷偷把群组排除。

**endpointId 不等于活跃容量窗口。** `EndpointId` 是 16-bit 值，SDK 的
`emberAfSetDynamicEndpoint(slot, endpointId, ...)` 本来就分开接收 slot 与
endpointId。新方案让 endpointId 从 3 起按“首次发布”持久单调分配，允许
超过 257（例如 255 个活跃 endpoint 删除一个后，**另一个 stableUid** 的
新设备应拿 258，而不是复用刚释放的 ID）。有效分配范围至少到 0xFFFE，
避开 0xFFFF 无效值；不要为了方便把 endpointId 硬限在 3..257。达到 16-bit
ID 空间上限后停止接受新的 stableUid、点亮健康告警；只有经过明确的
factory reset/重新 commissioning 流程（确认所有控制器已移除旧节点）才能
重置 endpointId 分配历史。删除后同一 stableUid 重新出现可以回到它原来的
endpointId；不同 stableUid 永远不得复用。

### 4.2 当前代码在 255 下会直接失败或不可验证的点

1. `BridgeEndpointManager` 的 `kMaxClustersPerEndpoint = 4` 和
   `mDataVersions[255][4]` 是固定数组。On/Off Light 加 Identify、Groups、
   Scenes Management、BDBI 相关，Dimmable/Color/Thermostat 更容易超过 4；
   它不是 Matter 的容量限制，是原型实现限制。
2. **不要把 `kDescriptorAttributeArraySize = 254` 误当成 PartsList 瓶颈。**
   在当前 1.6.1 生成物里 Descriptor 是 code-driven：生成代码有
   `MatterDescriptorClusterInitCallback`，Descriptor cluster 注册到
   `CodegenDataModelProvider`；`ReadPartsAttribute` 经
   `provider.Endpoints()` 动态编码 PartsList，不走 ember 的 254 字节
   metadata/maxReadLength 路径。所以“把 254 改成 512”不是 Gate 0 的修复。
   仍需保证 Descriptor 保持 code-driven 并实测：root endpoint 0 的
   PartsList 在满配时是 `1 个 Aggregator + 255 个动态 endpoint = 256` 条
   （原始 512 字节 + TLV 包装）；aggregator endpoint 1 的 PartsList 是
   255 条（510 字节）。不要因错误地改 metadata 掩盖 Provider 路径的问题。
3. endpointId 当前没有持久化，按 discovery 顺序从 3..257 回绕；分配成功后
   `mNextEndpointId` 也没有推进的缺陷会让地址随重连/发现顺序变化。
   255 个设备时，重启后序号漂移会放大控制器缓存问题，而且删除后新建的
   不同 stableUid 会错误复用旧 ID。
4. `kMaxClustersPerEndpoint`、动态属性元数据、`DataVersion`、BDBI registry、Groups/
   Scenes server 的每 endpoint 状态、报告和订阅在 255 下没有测量；
   `std::variant`/per-device object、每 endpoint 复制模板会放大 RAM。
5. 需要确认真实的 32 位 ARM 进程能同时装下 Matter stack + C++ HostRuntime +
   libevent/libcurl/Paho/SQLite + 255 个 endpoint 及其 cluster server 状态。
   “主机编译通过”“二进制 8.5MB”不是容量证据。

### 4.3 设计对 255 的要求

* 把 slot 和 endpointId 分开：slot 仍是 SDK 的 0..254 动态索引；
  endpointId 由持久表从 3 起单调分配，可增长到 0xFFFE，永不复用于另一
  stableUid；重启按 DB 恢复。不能沿用“endpointId 只取 3..257 的 255 个值”
  的假设；ID 空间耗尽的策略见 §4.1。
* 去掉“每 endpoint 一个 4-cluster 数组”的静态假设：模板使用共享的
  cluster/attribute metadata；每个 endpoint 只保存状态、cluster count 和
  与 cluster 数一致的 DataVersion 数组。最大 cluster 数由构建期校验得到，
  不能硬编码 4。
* Descriptor 继续使用 code-driven `CodegenDataModelProvider` 的
  `provider.Endpoints()`；PartsList 的 256 条/255 条由该动态路径编码，
  不要为它去改 `kDescriptorAttributeArraySize`。测试实际返回数量、TLV
  长度和报告，不依赖旧的 ember metadata 假设。
* 达到容量时拒绝第 256 个并记录可见原因（`deferredCapacity`/容量满），
  不覆盖、不丢最旧设备、不分配重复 UniqueID。释放一个再进入。
* 群组与设备共享同一个 admission control；不要让 255 个设备把群组全部
  挤成 unsupported 而没有健康告警。
* 初始化/恢复要支持 255 个 endpoint 的并发注册；不要在 Matter 线程做
  N 次同步网络调用；快照提交和 endpoint 创建分阶段完成。

### 4.4 255 验证矩阵（必须全部通过才能宣称）

| 测试 | 通过标准 |
|---|---|
| 精确边界 | 255 个同时活跃动态 endpoint 成功；第 256 个被明确拒绝且不破坏既有状态；0/1/2 不在动态计数中 |
| PartsList | root endpoint 0 的 PartsList = 1 个 aggregator + 255 个动态 endpoint = 256 条；aggregator endpoint 1 的 PartsList = 255 条动态子项；无重复/漏项/旧项，0/2 不出现；重启后 stableUid→endpointId 不变 |
| 最坏 profile 组合 | 用声明容量内最占 cluster 的合法组合（至少覆盖 Dimmable/Color/Thermostat/MultiSensor 与群组）跑 255，而不仅是 255 个 On/Off；通过内存/启动/响应门槛 |
| 读/写/订阅 | 对 255 个 endpoint 的 Descriptor/BDBI 可读；随机/分层抽样的 cluster 读写/Invoke/报告成功；常用订阅路径无崩溃 |
| 增删与复位 | 添加/移除/重加直至边界；不重复 UniqueID、不复用 endpointId 给别的 stableUid；删除后新 stableUid 拿到 >257 的下一个 ID；同 stableUid 重加可回原 ID；hostEpoch 变化/重启能恢复一致 |
| 资源 | 目标 ARM 机的启动时间、稳态 RSS/峰值、CPU、Flash 写放大、堆碎片和 24–72 小时长稳有实测数字；无不可控增长 |
| 控制器 | chip-tool 做全量协议验收；Apple Home 至少验证 255 可被发现/读 PartsList/典型控制；若某个生态自身有更低上限，记录为该生态限制，不混同协议容量 |

当前仓库的 255 只是 config 常量，未证明；`255` 不达标时 Gate 5 不通过，
不能以“设计上支持”通过验收。

---

## 5. 实施顺序（新的 Gate）

### Gate 0：目标 Linux ARM + SDK 最小闭环

在真实 Linux ARM（不是 macOS/x64）上构建 connectedhomeip 和本工程；启动
一个最小 Matter bridge；验证 IPv6 link-local、mDNS、commissioning、一个
endpoint 的 Read/Invoke/Subscribe；记录 RSS、启动、Flash/目录占用；确认
SDK 支持所需构建参数。

同时做 255 的前置验证：把 endpoint 模板最大 cluster 数和 DataVersion
数组改成可承载 255 的结构；确认 Descriptor 仍走 code-driven Provider，
并用构造数据验证 root PartsList 256 条、aggregator 255 条、无内存/编码
层先被截断。不要把 `kDescriptorAttributeArraySize=254` 当修点。不要求
此 gate 就完成所有设备和长稳。

**退出**：目标机可重复构建/运行/重启保留 fabric；IPv6/mDNS 工作；255
容量路径没有已知静态上限；否则不得继续按 255 承诺。

### Gate 1：C++ 重写 HostRuntime（连接行为同等）

按 `duwi/` → `host/` → `platform/` 的模块顺序实现：

1. 配置加载/解密、host 身份、日志；
2. 云登录/签名/token、HTTP API；
3. RPS WebSocket、MQTT、LAN UDP 和源选路；
4. 实体目录/partial merge/命令路由、SQLite 迁移、绑定/控制模式；
5. 本地管理 HTTP、基础 OTA、硬件事件。

Go 基线在开发/CI 中可作为行为 oracle：抓取真实 HTTP 请求、RPS/MQTT 帧、
LAN 包并做 byte-level/golden 对比；Go 代码不进最终二进制。

**退出**：在可重放 fixture 下，登录、完整清单对账、状态来自 RPS/LAN、
auto/lan 切换、群组 LAN、失败/空响应的保护、恢复等结果与基线一致；
HostRuntime 的纯 C++ 单测覆盖所有协议状态机。

### Gate 2：进程内线程契约与 endpoint 生命周期

接上 HostRuntime 和 MatterRuntime：初始快照、`hostEpoch`/revision、
事件队列、命令异步完成、全量重同步；重写 endpoint 管理（持久 endpointId、
去 4-cluster 限制、BDBI 失败回滚、Remove 释放、PartsList 容量）；
先打通 On/Off、Temperature、WindowCovering 三个样板的完整读写/命令/
订阅/重启/异常。

**退出**：无被吞掉的命令错误；状态只由 HostRuntime 更新；host 不可用
时 cached endpoint `Reachable=false`；重连/重启不产生重复身份；无阻塞
Matter 线程。

### Gate 3：设备族、群组与冲突决定落地

按 v1 映射表 + 本文件 §3：

* 先实现标准可表达族：On/Off、Dimmable、Color Temperature(dimmable)、
  WindowCovering（位置/无位置/tilt）、Thermostat、HeatingOnly、传感器、
  Air Quality 等；
* 再逐项实现 C-01…C-13；每一项有 **特定回归测试**，且不能以“通用
  unsupported”替代；
* 认证债项（C-01/02/05/06 等）单独标记，功能通过并不等于 TC 通过。

**退出**：§3.2 的每个 ID 都有代码路径与测试；所有标准映射族通过读/写/
命令/订阅；群组仍走独立命令/状态接口；控制器的显示/操作矩阵有记录。

### Gate 4：Matter 运营安全与命令入口

在这台单进程主机上实现：Matter setup payload/QR、commissioning window
与开关、multi-fabric/ACL、IPv6/mDNS/BlueZ（若需要）、本地管理 HTTP 的
认证、TLS 校验、secrets 权限、SDK KVS、Root Groupcast 条件（如果选
SpecificationVersion 1.6.1）。

**退出**：实际控制器一次添加、移除、再次开窗添加；重启不丢 fabric；
ACL/移除 fabric 正确；无未授权开窗入口；所有已知安全缺陷有回归测试。

### Gate 5：255、OTA、迁移和发布验收

完成 §4.4 的 255 验证矩阵；实现单二进制 OTA/staging/符号校验/回滚；
SQLite 持久化/迁移；耐久与掉电测试。正式 VID/DAC/
认证按用户决定后补，不阻止本阶段验收，但必须在发布说明列出未认证债。

---

## 6. 测试与验收

v1 §10 的层次仍适用，但把 `IPC 契约测试` 替换为 **HostRuntime ↔
MatterRuntime 线程边界测试**：

| 层 | 必备测试 |
|---|---|
| 纯 C++/无 SDK | HTTP 签名、SQLite migration、状态合并、单位/枚举、命令路由、容量/ID 分配、未知值策略 |
| HostRuntime 协议 | fake 云/局域网回放；HTTP/RPS/MQTT/LAN 全部错误、重试、重连、乱序、队列满；与 Go 基线 oracle 对比 |
| 进程内线程 | 跨线程投递的对象生命周期；队列满重同步；超时/取消；关闭时旧回调；无阻塞/无死锁；TSan（可在非 SDK 部分启用） |
| Matter 集成 | 每个 endpoint 模板的 descriptor/强制 cluster feature、BDBI、读写/命令/订阅；失败不被当 Success；Target/Current 都上报 |
| 控制器 | Apple Home 首位；Google/Alexa/HA 的支持范围矩阵。chip-tool 通过不等于控制器 UI 可用 |
| 系统 | 已确认的 Linux ARM 机上启动/重启/掉电、网络断线、mDNS/IP 变化、无互联网、多 fabric、factory reset、OTA 回滚 |
| 资源/容量 | §4.4 的 255 矩阵；24–72 小时稳定；内存、CPU、Flash、启动时间有目标机记录 |

必须新增的边界用例：255 达到/超限、永久 endpointId 不重用、255 时
PartsList 长度、C-01/02 的 controller 是否显示 CT/HS、C-03 两个设定点
按规范同步、C-04 FanMode 序列、C-05 同值按键可重复、C-07 阈值、
C-11 AQI 映射、未知值不发布 endpoint。v1 §10.3 的数值/单位边界仍全部适用。

---

## 7. 风险与未完成后补

| 风险 | 处理/门槛 |
|---|---|
| C++ 重写非 HAP 连接层的工程量最大 | 分 Gate 1 四层实现；以 Go 基线的可重放结果为 oracle；不让 Go 代码进最终二进制 |
| 单进程故障域 | 单 systemd 重启、持久化、禁止阻塞、watchdog、异常/队列监控；接受不能单独重启 Host 的代价 |
| 255 端点内存/堆碎片/PartsList 截断 | Gate 0/5 实测；先修复 §4.2 的硬限制；不得只凭 config 常量 |
| 1.6.1 Root Groupcast / 强制 feature 配错 | 采用全局 SpecificationVersion；使用 data_model 1.6.1 的完整矩阵；Gate 4 前端测试 |
| 认证债 C-01/02/05/06 等 | 正式阶段逐项还债；本阶段在支持清单和发布说明明确说明 |
| ARM32 编译/依赖/性能 | Gate 0 目标机构建；不能用 x64/macOS 替代；库锁定版本和许可证 |
| 认证、VID/PID、DAC 工厂数据后补 | 不阻塞 Gate 1–2；Gate 4 前必须有生产方案；测试用 ID/DAC 不得进量产 |

**本版不再把以下作为待产品确认的问题**：目标 OS（Linux ARM 已确认）、
总体语言（C++ 单进程已确认）、容量目标（255 动态 endpoint 已确认）、
§3.2 的冲突路径（逐项定案）。若控制器实测显示 C-01/C-02 的额外 cluster
不可用，或 C-04 的 FanMode 序列不被支持，按 Gate 失败处理并回报，不在
代码中临时换类型。

---

## 附录：版本关系与证据

* 上一版（Go hostd + C++ bridge）的完整基线审计、设备映射总表、单位
  换算、规范修订讨论和全部源码证据在
  [DESIGN_V1_TWO_PROCESS.md](DESIGN_V1_TWO_PROCESS.md)。本版沿用其
  **基线事实与标准映射**，替换其架构/线程/IPC/容量/冲突取舍章节。
* 关键代码位置：`src/app/BridgeApplication.*`/`HostBridge.*`（组合根）、
  `src/bridge/MatterRuntime.*`、`src/bridge/BridgeEndpointManager.*`
  （动态 endpoint + 持久 endpointId）、`src/bridge/BridgedDevice.*`、
  `zap/dxh-bridge.zap/.matter`、`config/CHIPProjectAppConfigCommon.h`。
* 关键规范证据（SDK 本地）：
  `third_party/connectedhomeip/data_model/1.6.1/device_types/` 与
  `.../clusters/` 中 OnOffLight、ExtendedColorLight、WindowCovering、
  Thermostat、AirQuality、FanControl、ConcentrationMeasurement；
  `data_model/1.4/` 与 `1.4.2/` 的 Scenes Management 差异；1.6.1
  RootNodeDeviceType 的 GroupcastListenerCond。
* 本版设计按“Linux ARM 的真实目标 + 255 个动态 endpoint”重新计算；
  v1 中任何“先保 149”或“Go hostd 作唯一写者”的措辞均不再作为验收口径。
