# dxh.matter.core.new 完整功能实现设计（v1 历史：Go hostd + C++ bridge 双进程）

> **历史版本，不再作为当前架构**：2026-12-23 用户已确认采用纯 C++ 单进程方案，
> 当前有效设计见 [DESIGN.md](DESIGN.md)，当前实现/命名/日志约定见
> [ARCHITECTURE.md](ARCHITECTURE.md)、[DEVELOPER_GUIDE.md](DEVELOPER_GUIDE.md)、
> [LOGGING.md](LOGGING.md)。本文件保留作基线审计、设备映射和证据
> 回溯；架构、进程边界及冲突取舍以当前版本为准。
>
> 性质：设计/迁移方案，不代表这些能力已经实现。
>
> 基线：`dxh.homekit.core`，提交 `8ff93f3`；被审计的 Matter 工程：
> `dxh.matter.core.new`，提交 `f090a60`。
>
> 本文只以可读源码、构建文件和实际生成物为事实来源，不用 README 中的营销性描述
> 代替实现。

**阅读路径**：结论 §0 → 基线与边界 §1–2 → 总体架构 §3 → 领域模型与 IPC §4 →
Matter 映射 §5 → 持久化/配网/运维 §6–8 → 实施与验收 §9–10 → 风险 §11。
首次评审建议直接看 §0、§3.2、§5.2、§5.5 和 §9 的 Gate 0。

## 0. 结论

这个工程不是把 HAP 的 service 名逐个换成 Matter cluster 就能完成。HomeKit 基线
真正的价值在 HAP 之外：迪惟主机的 HTTP/WebSocket/MQTT/UDP 连接、设备清单和群组
对账、控制选路、SQLite 状态快照、OTA、日志和硬件事件。Matter 只是替换最上面的
“给控制器看的”那一层。

推荐最终形态是**一个产品、两个协作进程、两类各自唯一的事实来源**：

```text
迪惟云 (HTTP / RPS WebSocket / MQTT)        迪惟局域网主机 (UDP 组播)
                      \                         /
                       ▼                       ▼
                 dxh-duwi-hostd  (Go，保留现有非 HAP 逻辑)
                 ├─ 登录、令牌、房屋绑定、控制模式
                 ├─ 设备/群组目录、规范化状态、命令路由
                 ├─ SQLite、日志、OTA、硬件/网络
                 └─ unix socket：快照/事件/命令
                                      │
                                      ▼
                 dxh-matter-bridge (C++ / connectedhomeip)
                 ├─ Matter 节点、fabric、commissioning、mDNS/BLE
                 ├─ 设备类型模板、动态 endpoint、cluster 服务
                 ├─ Matter 命令 → 领域命令
                 ├─ Matter 属性 → 控制器 Read/Subscribe
                 └─ endpoint 映射与上次发布目录的持久缓存
                                      │
                                      ▼
                    Apple Home / Google Home / Alexa / Home Assistant
```

这里的“两个进程”不是两个产品：主机身份、云连接和房屋绑定仍只有一份。Go 进程
保留已经验证过的迪惟连接行为；C++ 进程保留 Matter SDK 的线程、存储和协议约束。
两者通过本机 Unix domain socket 的版本化协议连接，不把云协议、SQLite 或
go-hap 类型搬进 Matter 层。

五个必须先记住的设计决定：

1. **hostd 是迪惟业务状态与命令路由的唯一写者，bridge 是 Matter fabric、ACL、
   endpoint 映射的唯一写者。** 两侧不得直接改对方的数据库或内存。
2. **状态只来自设备/云/局域网的上报。** Matter 命令返回成功不代表目标状态已经
   到达；不得为了“写后读一致”先改 Current 属性。现有 HAP 库在若干写回调成功
   后会本地乐观改值，这个行为不能复制。
3. **跨层传完整、有版本的实体记录，不传零散 JSON 补丁。** hostd 合并来源、
   校验单位、递增 revision；bridge 只接受更新的 revision，缺口时重新拉快照。
4. **稳定身份、endpoint 号、ConfigurationVersion 是三件事。** 现有工程用稳定
   FNV 值保证了第一件的一部分，但 endpoint 号仍按发现顺序分配，ConfigurationVersion
   每次重启归 1，且没有持久化。必须补成完整生命周期。
5. **不要直接扩展现有的三个 `DeviceKind` 和“每个 endpoint 最多 4 个 cluster”
   的数组。** HomeKit 基线的设备族、群组和强制 cluster 数量都超过这个骨架的
   假设，应改成“能力 profile → endpoint template”的数据驱动模型。

最重要的前置验证不是继续加设备类型，而是第 9 节 Gate 0 的 ARM32/Linux SDK
可构建性、IPv6/mDNS 和最小 Matter 节点验证。该 gate 不通过时，本方案的后半段
不能按当前硬件承诺。

---

## 1. HomeKit 基线事实

### 1.1 实际运行边界

基线是 Go 程序，入口为
[`src/main.go`](../../dxh.homekit.core/src/main.go)，工作目录是
`/mnt/dxh.homekit.core`，systemd 以 root 运行；基线构建脚本交叉编译
`GOARCH=arm`，源码也包含 `/dev/input/event3` 掉电检测、sysfs LED 和
`shutdown/reboot` 等 Linux 主机操作。因此本设计按**Linux 智能家居主机**设计。
README 记载 RK3506J 核心板；CPU 型号需再用目标机确认。

如果用户所说的“不是一个 Linux 系统的硬件”是指实际目标主机不是 Linux，那么
设备目录、IPv6/mDNS、BlueZ/BLE、systemd、OTA 和 GPIO 章节都必须重做，第一步
应先确认操作系统。本方案不把非 Linux 目标当作已知条件。

### 1.2 五条真实数据通道

| 通道 | 代码里的职责 | 对 Matter 迁移的含义 |
|---|---|---|
| 云 HTTP API | 主机登录、令牌、全量设备/群组清单、单设备和群组的批量控制 | 保留在 hostd；Matter 不直连此 API |
| RPS WebSocket | `Duwi.RPS.DeviceValue` / `DeviceGroupValue` 的异步状态推送 | 保留在 hostd；它不负责设备清单增量 |
| MQTT | 云端系统/终端/设备的管理和属性指令、主机回执/上报 | 保留在 hostd；与 RPS 并行，不是可相互替代的“备用通道” |
| LAN UDP 组播 | 主机发现、心跳、局域网状态、局域网设备/群组命令 | 保留在 hostd；UDP 对端是**其他主机控制器**，不是终端设备 |
| 本地 HTTP | 实际只有 `GET /homekit/pin` | 替换为 Matter onboarding 信息；不能保留一个无鉴权的 HAP PIN 路由 |

另外，SQLite、日志、OTA、硬件模块和网络状态检测都在 hostd 中保留。Matter
新增的是自己的 mDNS、运营端口、commissioning 和 fabric 存储，**不替换也不复用**
迪惟 UDP 组播来“发现设备”。

设备清单不是局域网发现的：联网时调用 `GetDevices(route="1")` 取全量，
`DeviceTypeNo` 决定 HAP accessory；离线时用 SQLite 的上次 `Value` 快照重建。
没有真正的增量设备 API、游标或版本；运行期新增/删除/改名实际上要等下一次
HAP 重启式全量重建。群组来自独立的 `deviceGroupInfos`，属于另一种业务对象。

### 1.3 哪些行为是必须保留的契约

这些是家用自动化直接依赖的行为，不能因为换成 Matter 就变成另一种语义：

* `HostControlMode` 为 `auto` 时：网络正常走云 HTTP，网络异常走 LAN UDP；
  `lan` 时始终走 LAN。接收状态也有对称的选路规则，不能把两个通道的状态
  无差别合并。
* LAN 只在主机在线、有 IP 时可用；群组 LAN 命令按 `SyncHostSequences`
  分别发给每台主机。局域网的确认/重试和群组隔离语义至少不能退化。
* 设备状态是**部分字段更新**：云的 `Value` 和 RPS/LAN 推送都可能只带一个
  字段。缺失字段代表“这次没提到”，不是 0、false、空串。
* 控制命令原有 `{code, value}` 的批量语义要保留；例如调色灯一次写可能同时
  含开关和颜色，空调切换模式会同时带开关和 `ac_mode`。只转成普通的
  “一个 Matter 命令对应一个字面字段”会制造新的竞态。
* 原系统的设备/群组身份与名称、云绑定、房屋和控制模式必须只维护一份。
* 原来的设备上限是**约 149 个 accessory（含 bridge）**；Matter 侧目前配置为
  255 个动态 endpoint，但 255 从未经过压力验证。255 是模型配置上限，不是
  产品容量承诺。

### 1.4 基线里不应复制的实现

这不是“重写历史”的苛责：这些缺陷会直接破坏 Matter 最重要的状态可信度，
必须在 Matter 上以新的、可测试的契约替代。

| 基线事实 | 为什么不能照抄 | 新方案 |
|---|---|---|
| HAP 若干写回调成功后库会立即改本地 characteristic；某些 `OnValueRemoteUpdate` 甚至忽略云操作失败 | 控制器看到“已变”，实际设备没收到 | bridge 只接收 hostd 发布的状态记录；命令结果和最终状态分开 |
| 设备状态每条消息起 goroutine，无序号、无去重；事件总线满即丢 | 乱序/丢消息时无法知道该信哪一条 | hostd 每实体串行合并、单调 revision；bridge 缺号回快照 |
| 云请求失败或返回空时可能清空全部设备；离线重建和云清单处理混用 | 瞬时云故障就消失一屋子设备 | 区分错误、成功空集、不完整响应；批量删除有确认窗口和上限 |
| 设备主键用 `HapId` 自增，清表/重置后能复用；清理由 `DeviceNo`，匹配却用三元组 | 删后重加/多主机同号会造成身份串线 | `stableUid` 永久唯一；身份键为 `(houseNo, terminalSequence, routeNum, deviceNo)`，群组独立命名空间 |
| 3-007/3-008/3-009、6-001…6-005、窗帘 `control`、新风部分测量没有运行时更新分支 | 建得出来却不会更新，等于假支持 | profile 表驱动；每个设备类型、每个字段都有映射/更新测试 |
| 空调 `TargetHeatingCoolingState` 设到 0..45；温度传感器保留 0..100 默认范围（负温被截）；新风 auto/manual 映射方向不一致；无百分比窗帘仍暴露 0..100 | 把单位、范围或方向错误带进 Matter 后更难纠正 | 统一规范化单位与范围；缺失即 unknown；所有换算集中到一个经过边界测试的模块 |
| `IsOnline` 只写不读，群组在线值也不驱动可达性 | 离线设备仍表现可用；Matter 的 BDBI.Reachable 没有来源 | 显式区分在线、未知、陈旧；由 hostd 输出，bridge 只负责 `Reachable` |
| 群组温控的“当前温度”直接填设定温度；组状态有假值 | 给控制器一个伪造测量值，可能触发错误自动化 | 没有真实测量时必须是 null/Unknown；组只报告确实收到过的字段 |
| TLS 校验被关闭；本地 PIN 路由无鉴权；静态 AES key/IV；root 运行 | 不能把这些问题复制到 Matter 的 commissioning/OTA 面 | hostd 与 bridge 最小权限；证书校验、受控 onboarding、签名升级 |

另外，README 与实现有明显偏差：例如 `DXH_ENV` 实际不被读取，环境来自
hostconfig 的 `k5`；本地 HTTP 是 10001 且只有一条 PIN 路由，不是 8080 的
“完整 RESTful API”；`RoomNo` 只是入库字段，没有 HomeKit 房间/场景映射。
因此，迁移清单必须以源码为准。

### 1.5 设备族与支撑层不是“换协议”的全部差距

基线的 `hapdevice*.go` 包含约 38 个设备/群组构造器。支持范围包括：

* 开关灯、调光灯、调色温灯、可调光调色温灯、RGB 灯；
* 开关、插座、窗帘/卷帘/开合帘、水平百叶、垂直百叶、开窗器；
* 空调温控、地暖、新风；
* 温度、湿度、光照、CO2、IAQ、人体、运动和多参数传感器；
* 三类遥控器和 14 种设备群组类型（RGB 等别名共享实现）。

这些类型还各自有子类型、范围限制、字段名和阈值。只增加一个 `DeviceKind`
枚举并不能得到完整支持。第 5 节给出逐族的 Matter 映射和不能机械转换的
例外。

---

## 2. 目标、范围与验收口径

### 2.1 必须达到的功能等价

* 继续使用现有 `hostconfig.yaml` 中的主机身份、短码、密钥、产品型号、环境；
  登录、房屋绑定和 `HostControlMode` 的持久化保持同一语义。
* 云 HTTP、RPS、MQTT、LAN UDP 的报文格式、识别字段和选路方式保持兼容；
  Matter 的加入不要求云端另行提供一套 Matter API。
* 支持第 5.2 节表中所有能用标准 Matter device type 表达的设备类型和设备
  群组；5.5 S1 这类没有标准类型的，必须由产品书面选择“降级/暂不发布”
  并在支持清单中明示，不能悄悄丢。未知类型不得被猜成某个标准设备。
* 群组仍是可以独立寻址、独立展示、独立下发命令的业务对象。
* SQLite 中留存的设备/群组、上次状态、设备名称、绑定和控制模式可以迁移，
  不丢失主机绑定。
* 日志、OTA、掉电检测、指示灯等主机功能继续工作；OTA 升级后不丢 Matter
  fabric 和 endpoint 身份。

### 2.2 不是本阶段的目标

* 不导入 HAP 配对、HAP setup code 或旧的 Home accessory ID；Matter fabric
  只能重新 commissioning。
* 无法把旧 HomeKit 自动化、场景、房间归属自动迁移成 Matter 对应物；那是
  控制器侧的数据，桥接器无法导入。需要产品明确告知用户重新添加设备和
  重建自动化。
* 基线没有真正将 `RoomNo` 暴露成 HAP 房间；因此不把 Rooms 当成“功能等价”
  的硬要求。Actions、Composed Device、Thread、Matter OTA Provider 等也
  不因出现在现有 Roadmap 就自动进入首版。
* 不承诺所有 Matter 控制器对每个 device type 的 UI 都相同；必须做
  控制器兼容矩阵，不能以“符合规范”代替可用性验收。
* 不把原 HAP 的“命令发出去即成功/本地先改值”包装成 Matter 的成功语义。

### 2.3 关于“是同一台主机”的边界

Matter bridge 运行在现有 Linux 主机上，是一个**桥接节点**，不是把迪惟设备
变成 Thread 设备。桥接设备的子 endpoint 不是独立 Matter 节点。主机需要
IPv6 link-local/组播、mDNS 5353/UDP 和 Matter 运营流量；米家/迪惟 LAN
组播仍走原来的 239.0.0.188:54283。HAP 的 mDNS 与 Matter 的 mDNS 都占
5353；**不能在同一主机上默认同时运行 HAP server 和 Matter bridge**，
请把它们视为一次协议替换，而不是两个可长期并存的 frontend。

---

## 3. 总体架构

### 3.1 为什么保留 Go 控制面，而不是整体改写成 C++

| 方案 | 结论 | 理由 |
|---|---|---|
| A. 全部业务 C++ 重写 | 备选，不推荐作为第一步 | 云登录签名、RPS、MQTT 加密、LAN 报文、SQLite 迁移、OTA、硬件逻辑全部要重写，且 Matter SDK 并不提供这些库；回归面远大于换协议本身 |
| **B. Go hostd + C++ Matter bridge** | **推荐** | 非 HAP 的 Go 代码原样保留；Matter SDK/codegen 留在 C++；两个事件循环独立，任一方重启不会清掉另一方持久身份 |
| C. Go 编译成共享库由 C++ 进程调用（cgo） | 不推荐 | 跨运行时线程/内存/GC/崩溃问题复杂，仍然需要自定义 ABI，收益只是少一个进程 |
| D. Go 侧选一个第三方 Matter 实现 | 不推荐 | 当前唯一有完整 cert/controller 生态的是 connectedhomeip；没有证据表明 Go 侧库具备交付完整性 |

选择 B 后，当前 `dxh.matter.core.new` 里的 C++ 代码继续作为 Matter bridge
的骨架；`dxh.homekit.core` 中不依赖 HAP 的部分变成一个受管 Go 进程。两个进程
都由同一套 systemd/升级/日志机制部署，用户仍把它当作一个主机产品。

### 3.2 进程职责和唯一写者

| 数据/动作 | 唯一写者 | 说明 |
|---|---|---|
| 主机身份、账户 token、houseNo、LAN secret、控制模式 | hostd | 不经过 bridge |
| 设备/群组源目录、原始状态、规范化状态、profile、可用性 | hostd | 由云快照、RPS、LAN、MQTT 合并；SQLite 只由 hostd 打开 |
| 控制命令的选路、DUWI command code、RemoteInfo | hostd | bridge 不感知 HTTP/MQTT/UDP 或 `custom_key1/2/3` |
| `stableUid`、实体生命周期（新增/移除） | hostd 生成；bridge 消费 | 一旦发给控制器就不能换算法或重用 |
| endpointId、Matter UniqueID、ConfigurationVersion、上次 endpoint 目录 | bridge | bridge 持久化自己的发布记录 |
| Matter fabric、运营证照、ACL、组密钥、MRP 会话 | bridge / SDK | 只能由 connectedhomeip 在 Matter 线程访问 |
| 设备状态属性、Matter reporting、订阅 | bridge | bridge 只是 hostd 目录的投影，不能反向覆盖 hostd |
| 设备状态"最后已知值"缓存 | hostd 的 SQLite（节流写）；bridge 的目录缓存 | 缓存不是权威；启动后先标记 stale，直到 hostd 快照确认 |

这条边界使得“把状态写进 Matter 属性”只有一条合法路径：
**hostd 提交状态 revision → bridge 收到完整记录 → 在 Matter 线程更新属性 →
SDK 产生 ReportData。** 命令成功不可能走另一条捷径。

### 3.3 建议的源码与构建布局

在 `dxh.matter.core.new` 中保留现有 C++ 目录，增加独立的 Go 模块和 IPC 契约：

```text
dxh.matter.core.new/
├── hostd/                       # 从 dxh.homekit.core 拆出的非 HAP 进程（新 Go module）
│   ├── internal/entity/         # 目录、state 合并、profile 归一化（新增）
│   ├── internal/control/        # 从 core/command_handler 抽出的控制路由（新增）
│   ├── internal/matteripc/      # Unix socket 服务（新增）
│   └── ...                      # config、hostsystem、database、smarthome、cloud、lan、ota、hardware
├── ipc/                         # 单一 IPC schema（proto）与生成的 Go/C++ 类型（新）
├── src/                         # 现有 C++ Matter bridge：app / bridge / adapters / model
├── config/                      # Matter test/prod 配置；factory provision 接口
├── zap/                         # 仍为数据模型唯一事实来源
├── scripts/                     # build、build-hostd、bundle、test、install
└── docs/
```

注意：

* `hostd` 不得再 import `go-hap`，也不得留下 `internal/core` 的 HAP 实现。
  目前 `internal/core/command` 下的结构是迪惟协议命令，不是 HAP 类型；
  抽取时把它们移到中性的协议包，不要连带 HAP 依赖一起复制。
* `cloud` 和 `webapi` 目前对 `CoreServiceHandler` 的依赖只是为了就绪检查/
  PIN 查询。抽成 hostd 时相应改成对 hostd 服务就绪和 Matter onboarding
  提供器的依赖，不能留一个假的 HAP core。
* `src/model`、`src/adapters` 继续保持 SDK 无关。新的 `HostLink` 客户端和
  规范化记录可以独立测试；`src/bridge` 继续只依赖领域类型，不 include
  云协议或 SQLite 头。
* `src/app/BridgeApplication` 当前成员类型是具体的 `MockDeviceAdapter`；
  应改成接口 + 组合根注入，Mock 只作为开发仿真器保留，不能进生产构建。

### 3.4 启动、退出和故障隔离

建议用两个 systemd 单元（bridge 用 `Wants=` + `After=`，不要用 `Requires=`/
`PartOf`）而不是一个大进程：

1. `dxh-duwi-hostd.service` 先启动。它即使云连不上，也要从 SQLite 提供
   “上次目录 + stale 状态”。
2. `dxh-matter-bridge.service` 启动 Matter 平台和 SDK 存储，读取自己的
   endpoint registry/cache，再连 `/run/dxh/duwi-matter.sock`。
3. hostd 短暂不在时：bridge 保留已注册 endpoint 和 Matter fabric；把已缓存
   的设备标为 `Reachable=false`，拒绝控制命令。不得把整个 Matter 节点停掉，
   也不要清空 endpoint 目录。
4. bridge 重启时不改 hostd 的目录和 stableUid。控制器会重新 explore/订阅；
   不应出现新 UniqueID 或重复设备。
5. 关闭顺序：先让 hostd 停止接受新命令并 flush，再停 bridge；若 bridge 已先
   退出，hostd 只保留待发布快照，等 bridge 重连后从当前会话的快照重新对账。
   `Wants=/After=` 允许 hostd 重启时 bridge 保持在线，不会把“重启 hostd”
   变成“所有 Matter 设备重启/重新入网”。

---

## 4. 领域模型与进程间契约

### 4.1 身份：不要继续用“自增行号 + 显示名”

HomeKit 基线把 `HapId` 当 accessory Id，而它是 SQLite 自增主键；清表、重置
序列或删后重加都会改变。Matter 又不能仅靠“当前这次云返回里没有重复”来保证
UniqueID 唯一。新模型拆成四个独立概念：

| 概念 | 归属 | 规则 |
|---|---|---|
| 源键 `sourceKey` | hostd | 设备：`(houseNo, terminalSequence, routeNum, deviceNo)`；群组：`(houseNo, groupNo)`；另有 kind 区分 |
| `stableUid` | hostd，首次被权威清单接受时生成 | 16 字节随机值（CSPRNG 或 UUIDv4），存 SQLite；不是行号，不由名称/类型算出；永不复用 |
| Matter `UniqueID` | bridge | 由 `stableUid` 固定编码为 32 个大写十六进制字符；**一经暴露不得改变**；同一 bridge 内做显式唯一性检查 |
| `endpointId` | bridge | 由 bridge 持久分配，和 slot 区分；不得把上一实体用过的 ID 分给不同 `stableUid` |

这与现有 `MakeStableUniqueId("duwi", physicalId)` 的 FNV 方案不同。当前工程只有
Mock 设备；如果在正式冻结前尚无真实设备暴露过该 FNV 值，建议直接采用
`stableUid` 方案。**任何已经真正出现在控制器中的 UniqueID 都必须原样保留**，
只能通过迁移表把它和新的 `stableUid` 绑定；不能为了统一算法批量改值。

`stableUid` 与显示名、模型、固件、设备类型都解耦：改名不换 UID；云端暂时
不返回不删 UID；删除后永久保留 tombstone；同源键以后重新出现时仍回到原 UID
（如果确认是同一设备）。若主机被重新绑定到另一个房屋，hostd 生成新的
`datasetEpoch`，旧实体全部退役，新实体使用新 UID，避免跨房屋身份串用。

`ConfigurationVersion` 是另一个独立变量：从 1 开始持久化；只在会导致控制器
需要重新理解该 bridged device 的固定配置变化时递增（profile/能力集改变、
设备类型/model 等固定元数据变化），普通状态更新和显示名修改不递增。当前
bridge 每次启动从 1 重建、`IncreaseConfigurationVersion` 无调用者的情况必须
修；按 SDK 约束，还要同步 bridge 自身的相应版本。

### 4.2 hostd 统一输出“实体记录”

bridge 不应根据 `DeviceTypeNo`、中文注释或状态 map 自己猜设备类型。hostd 把
迪惟原始类型收敛为明确的 `profileId`，并输出已校验的状态。bridge 只实现
“profile → Matter endpoint 模板”。

实体记录至少包含：

```text
EntityRecord {
  datasetEpoch, hostSessionId, revision  // hostSession 内单调；session 变化需重新快照
  stableUid
  kind: device | group
  sourceKey                          // 诊断和对账用
  present                             // false 是明确的删除墓碑
  name
  profileId, profileRevision
  online: true | false | unknown      // 只表示来自来源的在线信息
  availability: fresh | stale         // 是否来自刚接受的快照
  state { ... 全部为 Optional ... }   // wire 缺失；发布前强制非 null 字段必须已有有效值
  metadata { model, firmware, ... }   // 空值不得编造
  sourceTypeNo                        // 仅诊断，bridge 不参与分派
}
```

关键约定：

* `hostSessionId` 是 hostd 每次启动新生成的随机会话标识，`revision` 在
  hostd 完成一次状态合并/目录变更并准备提交时递增，包含目录、在线、名称、
  profile、字段变化。bridge 只比较**同一 hostSessionId** 内的 revision，
  只接受更大的 revision；session 改变时旧基准失效，必须先重新 `GetSnapshot`。
  不要求 revision/seq 跨 hostd 重启续号，也不把它们当全局持久身份。
* 每条记录都是**完整当前值**。hostd 自己负责把部分字段更新合进 full state；
  bridge 不能再把缺失字段解释为 0、false 或 ""。缺失/未知用显式 Optional，
  对应 Matter 的 nullable 或不报告。
* `profileId` 一经发布不可原地改变语义。比如从“开关”变成“调光”必须升
  `profileRevision` 或作为一次结构性配置变更处理，不能只偷偷加一个 cluster。
* hostd 负责把迪惟 source value 校验为定义明确的规范单位（第 5.4 节）。
  bridge 只做“规范单位 ↔ Matter 单位”的换算和协议编码。
* 未知设备类型不要发给 bridge 当某种默认灯。hostd 记录一条 `unsupported`
  诊断原因（类型号、子类型），由本地管理接口可查；bridge 不创建 endpoint。
* 群组与设备走相同结构，但 `kind=group` 和 group profile 另有说明；不能
  拿成员聚合结果伪装成云端发来的群组状态。

### 4.3 IPC：Unix socket 上的版本化 RPC + 事件流

不使用 TCP、HTTP、gRPC 或共享 SQLite：

* socket 路径暂定 `/run/dxh/duwi-matter.sock`，目录 0700，socket 0600；两进程
  同一受控 UID，hostd 用 `SO_PEERCRED` 检查对端身份。bridge 不需要打开
  SQLite。
* 采用 `AF_UNIX/SOCK_STREAM`，4 字节大端长度前缀，payload 为 proto3 定义的
  消息。Go/C++ 共用一份 `ipc/` schema；生成代码和 schema 一起提交。不要用
  JSON 经过文本浮点/整数来承载 64 位 revision 或精确状态。
* 握手协商 `ipcMajor/ipcMinor`。主版本不兼容时 bridge 不 connection-loop
  狂重试，应把它作为 bundle 部署错误；次版本只允许有兼容的默认值。

最小 RPC 集：

| 操作 | 发起方 | 语义 |
|---|---|---|
| `Hello` / `HelloAck` | bridge → hostd | 版本、host 版本、hostSequence、`datasetEpoch`、`hostSessionId`、snapshot seq、能力标志 |
| `GetSnapshot` | bridge → hostd | 返回指定 epoch/session 下完整实体集和 `snapshotSeq`；目录不完整时不得声称成功 |
| `Subscribe(hostSessionId, afterSeq)` | bridge → hostd | 仅在同一 session 内从 `afterSeq` 之后开始；若日志已不够，必须返回 `ResyncRequired`，不能静默丢 |
| `EntityChanged` | hostd → bridge | 每条是完整 `EntityRecord`，包含 revision；还包括删除墓碑 |
| `ExecuteCommand` | bridge → hostd | requestId + stableUid + 领域命令 + 参数 + deadline；只有一个业务结果 |
| `CommandResult` | hostd → bridge | 绑定 requestId；区分成功、拒绝、不支持、超时、结果不确定 |
| `DatasetReset` | hostd → bridge | 房屋解绑/换绑等；显式告知旧 epoch 的所有实体退役 |
| `OnboardingState` | bridge → hostd（事件/查询响应） | Matter setup payload、是否已 commissioning、窗口到期、fabric 数量等信息 |
| `AdminOpenCommissioningWindow(ttlSeconds)` | hostd → bridge | 只有 hostd 的受信本地管理入口收到明确用户动作后才调用；bridge 校验状态后开窗，返回新 setup payload 和到期时间，窗口受 TTL 限制 |
| `AdminCloseCommissioningWindow` | hostd → bridge | 立即关闭 commissioning window，不改 fabric/ACL |
| `AdminRemoveFabric(fabricIndex)` | hostd → bridge | 移除指定 fabric 及关联 ACL/group key；不删除 hostd 的设备目录或云端绑定 |
| `AdminFactoryResetMatter(confirm)` | hostd → bridge | 仅明确本地用户确认后执行；清 fabric/ACL/group key、commissioning 状态及 bridge 的 endpoint registry/cache，是否同时清迪惟云 binding 另行确认 |

启动时先 `GetSnapshot`，成功后再订阅；hostd 在 snapshot 和 subscribe 之间
产生的记录由 `afterSeq` 覆盖，若不能覆盖就用 `ResyncRequired`。bridge 不
消费无编号的 diff。重复的 `(hostSessionId, seq/revision)` 丢弃；发现 gap
或 session 改变就重拉快照并重置比较基准，绝不把新 session 的 r=1 当成旧
session 的“更旧”或“更新”记录。

快照顺序不等于实际来源顺序：RPS 没有序号，局域网也可能乱序。**排序和
去重责任在 hostd**：每条来源事件进入实体 actor，由它合并并分配唯一的
hostd revision。bridge 不需要知道消息原本来自 RPS 还是 LAN。

`Admin*` 只能由 hostd 自己鉴权的本地管理入口发起；浏览器/伴侣应用的
HTTP 服务在 hostd，bridge 不对外提供管理 HTTP。hostd 校验本地管理权限
和用户确认后，再经 UDS 调 bridge；线上 API 不能直接触发开窗或清 fabric。

### 4.4 命令：成功回执与“设备已到态”必须分开

`ExecuteCommand` 的领域命令是语义化的，例如 `SetPower`、`SetLevel`、
`SetColorTemperature`、`SetColorHSV`、`SetCoveringLift`、`SetCoveringTilt`、
`OpenCovering`、`CloseCovering`、`StopCovering`、`SetThermostatMode`、
`SetHeatingSetpoint`、`SetVentilationMode`、`InvokeRemoteKey`。bridge 不发送
`switch/on`、`light`、`ac_set_temp` 这类迪惟内部 code；这些映射和
`HostControlMode`/LAN fallback 全在 hostd。

`CommandResult` 明确定义：

* **成功**：hostd 已把语义命令交给迪惟后端（HTTP 返回成功，或 LAN 数据包已
  发出/获得约定的 ACK）。这只代表**已接受**，不代表属性已到目标值。
* **拒绝**：参数不合法、资源不存在、离线、模式限制、策略禁止。
* **不支持**：当前 profile 没有该能力。
* **超时 / 不确定**：已发请求但未取得可判定结果。bridge 不得自动重放
  非幂等命令（遥控按键、Toggle 等）；重试由调用者或 Matter 层的正常
  消息重传语义决定，并带同一个 requestId 去重。

Matter 层的处理：在调用 hostd 期间不能阻塞 Matter 线程；允许异步完成
Interaction Model 回包。失败必须把错误的 Matter status 返回给控制器，
不能仿照当前 WindowCovering 路径只 `LogErrorOnFailure` 后仍发 Success。
ACL/规格校验仍由 SDK 和 cluster server 做；Admission control 之后，才进入
bridge 的校验、去重、排队和 hostd 调用。

**回执成功后不修改 Current 值。** 目标属性（例如目标位置、目标设定点）
也要和实际状态严格区分：由 hostd 上报确认后再更新，或者作为明确的可写
desired state 单独存在且在失败时恢复。当前 SDK WindowCovering handler 在
delegate 前已经写 Target 属性的行为，要通过自定义 cluster server/命令入口
改掉；不要假设所有 SDK cluster 都天然满足本项目的状态规则。

每个实体在 bridge 和 hostd 各有一条串行命令队列：

* 同一实体 FIFO，跨实体有限并发；命令队列满返回 Busy，不无限堆内存。
* 对可合并的连续设置（如色温、亮度、RGB 开关）在短窗口内生成一个
  `CommandPlan`，一次性交给 hostd。保留 HAP 基线那种“同一次操作合并发送”
  的正确目的，但不要复制其 300ms 睡眠/TryLock 丢最后值的问题。
* 每条命令都有 requestId；hostd 在 TTL 内对重复 requestId 返回同一结果，
  不重复执行。连接断线后，bridge 丢未完成请求并回失败；不自动重试。
* 状态事件可以不经过命令队列，但 bridge 必须在同一 session 内按 revision
  丢弃更旧记录；session 改变时先重拉快照。
* hostd 的选择仍由原 `HostControlMode` + 真实不可用状态决定；bridge 不
  读取或计算“云是否正常”。

### 4.5 断线、背压和线程

* **hostd 断开**：bridge 不删除 endpoint，不清 fabric；已缓存实体的
  `Reachable` 置 false，控制返回失败。重连后先对账快照，不能假设断线期间
  没变。
* **bridge 断开**：hostd 保持业务状态，不把 Matter 的断开义为设备离线。
  只记录 IPC 未连接；重连后若 hostd 还是同一个 `hostSessionId`，可从双方
  确认的 seq 继续，否则必须重发快照并重置基准。
* **状态流积压**：每个实体只保留最新待发布记录，旧快照可被合并，但最终值
  不得丢；命令队列不合并“停止/按键”等动作。UDS 连接采用有界写队列，
  溢出时断开并要求重连，不悄无声息丢一个 revision。
* **Matter 线程**：UDS 读线程只解析消息、校验版本、投递到 Matter 线程；
  所有 cluster/属性/storage 调用在 Matter 线程。hostd 的网络回调只更新
  hostd 自己的 actor，不能跨进程直接碰 Matter 对象。
* **hostd 线程**：每个实体的网络事件、控制命令和数据库提交通过 actor/
  串行队列；发布事件必须在 SQLite 提交成功后。避免基线那种每条消息
  `go Update...` 导致的乱序。

---

## 5. Matter 端点与设备映射

### 5.1 端点、标识和容量

固定拓扑沿用现有工程：endpoint 0 为 root，endpoint 1 为 Aggregator，
endpoint 2 为只供 codegen 的 placeholder（运行时禁用、绝不能出现在
Descriptor 的 PartsList 中）；动态 endpoint 从 3 开始。每个桥接设备都：

* 以 Aggregator 为 parent；
* DeviceTypeList 必须同时包含应用 device type 和 Bridged Node `0x0013`
  （对应所选数据模型目录的 revision）。BDBI 是 Bridged Node device type
  的强制 cluster；只报应用 device type 会让 BDBI 被 TC 当作 extra cluster。
  官方 bridge 示例也是这套成对写法。
* 带 Descriptor、BDBI（code-driven，运行时注册）和所选 device type 的
  功能 cluster；
* 有稳定 `UniqueID` 和持久化 endpointId；
* 在 Add 流程中只有 endpoint、BDBI 注册及所有 cluster 初始化均成功后才
  发布为可见设备。BDBI 注册失败必须回滚，不能像当前代码那样只打日志；
  Remove 失败也要报告状态，不能留下悬空 registry 项。

当前代码的 slot 是 0..254 的动态索引，endpointId 才是 3..257 并在此范围
回绕；而且分配成功后不递增 `mNextEndpointId`。这会让 endpointId 随
discovery 顺序移动，也容易在增删时把已用过的地址重新分给另一设备。
新设计要保留 slot 和 endpointId 的区分，并把 endpointId 从“活动槽位数”
解耦成持久分配：

* **active slot** 由 `CHIP_DEVICE_CONFIG_DYNAMIC_ENDPOINT_COUNT` 决定（当前
  255）；这只是可同时挂载的 endpoint 数。
* **endpointId** 由 bridge 的持久 registry 分配，范围从 3 到协议/控制器可
  接受的上限，按首次发布顺序单调增长；绝不把同一个 ID 分给另一个
  `stableUid`。真正达到范围上限时进入容量阻塞，不能回绕再伪装成新设备。
  如果产品决定终身上限内不复用，应做显式重置/出厂恢复而不能静默回绕。
* slot 可以复用，但 endpointId 不可以。重启时先按持久 registry 恢复同一
  stableUid 的同一 endpointId。
* endpoint 创建失败、达到容量、BDBI 注册失败等都要成为健康状态中的可见
  问题，而不是无声丢掉设备；后续有槽位时按策略重试。

当前实现还有两个硬编码假设需要拆掉：

1. `kMaxClustersPerEndpoint = 4`、`mDataVersions[255][4]`。完整
   Extended Color Light / 带 Identify、Groups、Scenes 的模板会超过 4；
   它只是原型数组大小，不是 Matter 限制。改为由模板生成的最大 cluster
   数/独立结构，并把 Descriptor、BDBI 等运行时 cluster 一并计入容量与
   DataVersion 管理。
2. “最后一个 fixed endpoint 一定是 placeholder”。应在生成配置中显式声明
   哪一个是 placeholder、哪些 cluster 要在其上生成，启动时断言验证。

`CHIP_DEVICE_CONFIG_DYNAMIC_ENDPOINT_COUNT=255` 与 `zap/BUILD.gn` 的
`-DDYNAMIC_ENDPOINT_COUNT` 必须继续同步。产品宣称的容量要另有验收：
先保证 HomeKit 基线已经支持的约 149 个 bridged endpoints（设备+群组，
含 bridge）；255 只有在压力测试与控制器看端到端通过后才能作为承诺。

### 5.2 设备类型到 Matter 的映射

下表只列出**功能性 cluster**；每个 endpoint 还要有 Descriptor、BDBI，
以及所选全局 SpecificationVersion 内该 device type 要求的强制 cluster（例如多种设备类型会要求
Identify、Groups、Scenes Management）。不要像当前骨架那样只声明
OnOff 且没有可信的 revision/强制 cluster 矩阵，就宣称是一个合规的
On/Off Light。device-type 选择必须同时经过形态语义和控制器互操作验证；
表中的建议不是认证声明。

| 迪惟 DeviceTypeNo / 子型 | HomeKit 基线 accessory | Matter device type（建议） | 功能 cluster 与关系 |
|---|---|---|---|
| `1-001`, `1-004`, `3-007` | Light（开关灯） | On/Off Light `0x0100` | On/Off；`switch` ↔ OnOff |
| `1-003`, `1-006`, `3-009` | Switch（继电器） | Mounted On/Off Control `0x010F`；若控制器矩阵不支持则回退到 On/Off Plug-in Unit `0x010A` | On/Off；保留开关而非灯的分类需做 Apple Home 实测 |
| `1-002`, `1-005`, `3-008` | Outlet（插座） | On/Off Plug-in Unit `0x010A` | On/Off |
| `3-001` | DimmerLight | Dimmable Light `0x0101` | OnOff + LevelControl；`light` ↔ 亮度 |
| `3-002` | ColoredTemperatureLight（仅色温、无亮度） | 无标准可认证的 CT-only 类型，见 5.5 S1 | **不能**把 ColorControl 加到 On/Off Light 的 cluster 列表（TC 默认判 extra cluster）；`0x010C` 强制 LevelControl，不能伪造亮度 |
| `3-003` | DimmerColoredTemperatureLight | Color Temperature Light `0x010C` | OnOff + LevelControl + ColorControl(CT) |
| `3-004`, `3-005`, `3-006` | ColoredLight | 参见 5.5 S1；标准 Extended Color Light `0x010D` 在当前 SDK 要求 XY **和 CT**，而基线只暴露 HS/V | 若设备确有 CT，可按 Extended Color Light 的 XY+CT 映射；否则不得凭空添加 CT，需按 S1 的产品取舍处理 |
| `4-001`, `4-002`（普通） | WindowCurtain（开合帘/卷帘） | Window Covering `0x0202` | WindowCovering：`LF + PA_LF`；位置 0=open、10000=closed |
| `4-001-010`, `4-002-006` | WindowNoPercent（无百分比） | Window Covering `0x0202` | 只有 `LF`，不声明 PA_LF；Open/Close 命令，不能伪装支持百分点 |
| `4-003` | WindowCurtainHorizontal（百叶） | Window Covering `0x0202` | `LF + PA_LF + TL + PA_TL`；对应 EndProductType；tilt 由 `angle_degree` 映射 |
| `4-004` | WindowCurtainVertical（垂直帘） | Window Covering `0x0202` | 同上，对应垂直百叶 EndProductType；tilt 由 `light_angle` 映射 |
| `4-005` | Window（开窗器） | Window Covering `0x0202` | `LF + PA_LF`；按开窗器语义选 Type/EndProductType |
| `5-001` | Thermostat（空调） | Thermostat `0x0301` | Thermostat；`ac_mode` ↔ SystemMode，`ac_set_temp` ↔ 设定点，`ac_real_temp` ↔ LocalTemperature；详见 5.5 |
| `5-002` | Thermostat_Heater（地暖） | Thermostat `0x0301` | HeatingOnly sequence；SystemMode 仅 Off/Heat；`fh_*` ↔ 对应属性 |
| `5-003` | VentilationSystem（新风） | Air Purifier `0x002D`（备选 Fan `0x002B`） | OnOff + FanControl；可选温/湿/CO2/PM2.5 cluster；`fa_switch` ↔ OnOff，`fa_work_mode` 的合法 FanMode 映射见 5.6（FanControl 没有 manual 枚举） |
| `7-001` | TemperatureSensor | Temperature Sensor `0x0302` | TemperatureMeasurement |
| `7-002` | HumiditySensor | Humidity Sensor `0x0307` | RelativeHumidityMeasurement |
| `7-003` | LightSensor | Light Sensor `0x0106` | IlluminanceMeasurement（需按 Matter 的对数编码换算，见 5.4） |
| `7-006` | CarbonDioxideSensor | Air Quality Sensor `0x002C` | Carbon Dioxide Concentration Measurement + AirQuality（Mandatory）；无独立 CO2 设备类型，`AirQuality` 的取值策略见 5.5 |
| `7-007` | AirQualitySensor | Air Quality Sensor `0x002C` | AirQuality；`iaq_value` 的枚举映射见 5.4 |
| `7-008`, `7-013` | OccupancySensor | Occupancy Sensor `0x0107` | OccupancySensing；`human_state` |
| `7-009` | MotionSensor | Occupancy Sensor `0x0107` | OccupancySensing：必须声明 PIR 等 feature 并设置 SensorType，仅写 SensorType 不够；无独立 Motion 设备类型；`trigger_state` |
| `7-012`, `6-001`…`6-005` | MultiParameterSensor | Air Quality Sensor `0x002C` | 单 endpoint 带 TemperatureMeasurement、RelativeHumidityMeasurement、CO2、TVOC、PM2.5、PM10、AirQuality 等可选 cluster；不要拆成多个 endpoint |
| `9-002-004`、`9-002-005` | RemoteSwitch / RemoteLight | 虚拟 On/Off 动作 endpoint（与开关灯/开关/插座同族的受限模板） | OnOff 命令映射 `custom_key1/2`；不是实体负载，详见 5.5 |
| `9-002-002/003/012/013` | RemoteWindow | Window Covering 的受限模板（只 Open/Close；无百分点） | Open/Close → `custom_key1/custom_key3`；不声称具备定位百分比 |
| 其他/未知/子型 | 无 | 不发布 | hostd 记录 unsupported；打印一次结构化诊断，不默认成灯 |

此外，基线在运行时漏掉的 `3-007/3-008/3-009`、`6-001..6-005` 和部分
`control`/`fa_*` 状态更新，在新设备目录中必须按上表走同一套 profile 更新
路径。不能把“构造器存在”当作“能力已支持”。

**必须连 feature 一起做，不能只把 cluster 放进 Descriptor。**
以下按 1.6.1 的 feature 名称说明；1.4 的旧名称（如 `Lighting` 对 `LT`）
要在选定目录的矩阵里平移到同一 bit：

* On/Off Light、Dimmable Light、Color Temperature Light、Extended Color
  Light、On/Off Plug-in Unit、Mounted On/Off Control 的 OnOff 都要求
  lighting/LT feature。LT 还会强制 GlobalSceneControl、OnTime、OffWaitTime、
  StartUpOnOff 等属性和 OffWithEffect、OnWithRecallGlobalScene、
  OnWithTimedOff 等命令；只把 FeatureMap 的一个 bit 打开不够。
* Dimmable / CT / Extended 的 LevelControl 是强制能力组合（LT + OO/Lighting），
  不是只实现一个 CurrentLevel 属性。Dimmable Light 的 CurrentLevel 还受
  1..254 约束，0 不是合法亮度。
* CT Light 的 ColorControl 强制 CT；Extended Color Light 强制 XY **和 CT**
  （HS、EHUE、CL 才是可选）。所以 HS-only 不能伪装 Extended，CT-only
  不能靠给 On/Off Light 加 ColorControl 绕过：两种都不是标准可认证类型。
* OccupancySensing 的 feature 至少选一个；Motion 传感器必须真正打开 PIR
  feature 并设置相应 SensorType，只设一个类型字段并不够。
* FanControl 没有 manual 枚举，On/Smart 已 deprecated，Auto 又要 AUT
  feature。`fa_work_mode=manual` 不能直写为不存在的值；若采用
  OffHighAuto 序列，可把 manual 映射为 High，把 auto 映射为 Auto，并把
  AUT/FanModeSequence 一并声明。这个 UI 语义必须经产品确认；不能接受
  时用经控制器实测的 ModeSelect 等方案，或明确标为受限。
* Thermostat 开启 AUTO 会强制 HEAT、COOL 和 MinSetpointDeadBand，并要求
  `OccupiedHeatingSetpoint + MinSetpointDeadBand <= OccupiedCoolingSetpoint`；
  现有单设定值的约束见 5.5 S2。
* 每个 Concentration Measurement cluster 至少声明 MEA 或 LEV feature
  （推荐 MEA），并填强制属性 MeasurementMedium；MEA 还带
  MeasuredValue/Min/Max/MeasurementUnit 等强制属性。CO2 的
  MeasurementUnit 必须选 PPM，PM/TVOC 的单位不能猜。

### 5.3 群组的映射

迪惟群组是服务端的独立业务对象，不是 Matter 的 groupcast。为了保留 HomeKit
基线“群组是可独立控制的一个 accessory”这一功能，应继续为每个受支持群组
发布一个**虚拟 bridged endpoint**，并使用独立的群组 `stableUid` 与群组
命令接口。群组状态只来自云端群组推送或 LAN 的群组状态，不根据成员设备的
状态自行聚合；bridge 也不把本地 Matter groupcast 结果冒充群组状态。

| 群组类型 | 端点 profile |
|---|---|
| `Light` | Dimmable Light |
| `Color` | 仅色温调光类（与 `3-002` 同一未决映射） |
| `LightColor` | Color Temperature Light（调光+色温） |
| `RGB` / `RGBW` / `RGBCW` | 见 S1。组值只有 `switch/color`、没有 `color_temp`；若具备真实 CT 才可按 Extended Color Light，否则与 `3-004..006` 走同一合规性/能力取舍 |
| `Retractable` / `Roller` | Window Covering，Lift/PositionAwareLift |
| `Blind` | 水平百叶，含 Tilt/PositionAwareTilt |
| `VerticalBlind` | 垂直百叶，含 Tilt/PositionAwareTilt |
| `Breaker` | 开关/OnOff 端点 |
| `AC` | Thermostat；群组没有真实测量时 LocalTemperature 必须为 unknown/null，不能复制基线“填设定温度”的假值 |
| `FH` | 加热 Thermostat；同上，不编造当前温度 |
| `FA` | 基线组里只有 `fa_switch`，没有 `fa_work_mode`/传感器；因此只发布最小 On/Off 通风组（建议用开关类模板），不伪造 FanMode |
| `RGBCWSegment` | 基线有常量但无构造器；不发布，记录 unsupported |

Matter 设备类型强制要求的 `Groups` 和 `Scenes Management` 是 **Matter 协议
自己的组管理与场景存储**，与迪惟群组是两套对象。它们应按所选 device type
规范实现（优先使用 SDK 提供的服务实现），但绝不能拿 `Groups` cluster
成员表来替代迪惟群组；反过来说 Matter 控制器自己创建的组也不得被当成
云端 `deviceGroupNo`。

### 5.4 单位、范围和“未知值”

所有换算集中在一个无 SDK、无网络依赖的模块，用 golden test 锁边界。
不要把 HAP 的默认范围照抄过来（例如基线温湿度传感器的默认 0..100 会把
负温截断，温控的 Mode 被设到 45）。

| 领域值 | hostd 规范值 | Matter 目标 | 规则 |
|---|---|---|---|
| 开关 | bool，缺失=unknown | OnOff.OnOff | 1:1；命令成功不预先改值 |
| 亮度 | 0..100 `%` | LevelControl.CurrentLevel **1..254**（Dimmable Light 的约束；0 不是合法 CurrentLevel） | 0 用 `OnOff=false` 表示，不写入 CurrentLevel；1..100 用固定公式映射到 1..254，关闭时保留/恢复最后有效 level；测试 1/50/99/100 的双向映射，不允许 100 变成 253。若 LevelControl 值为 null，按未知而不是 0 处理 |
| 色温 | 整数 Kelvin，范围能力另带 | ColorTemperatureMireds | **hostd 只存/传 Kelvin；bridge 在 Matter 边界做且只做一次转换**：云 K → Matter mired 用 HAP 基线的 `ceil(10^6/K)`；Matter mired → 云 K 按基线的 100K 步进取整（`ceil(ceil(10^6/mired)/100)*100`）。hostd 不得再取整/换算一次；不把 100–500 的 HAP 默认当 Matter 物理范围 |
| 颜色 | h 0..360、s 0..100、v/亮度 0..100 | ColorControl 的 Hue/Saturation 0..254 与 LevelControl；或 XY | h/s 线性缩放；在 HS color mode 下同时保持 CurrentX/Y 的一致表达；XY 写入用明确的 sRGB/D65 转换，输出回云端前验证往返和色域 |
| 窗帘位置 | 0=closed..100=open | Percent100ths 0=open..10000=closed | **反向**：`matter = (100 - hk)*100`；Target 与 Current 分开。只上报设备真正传来的 Target/Current，不能只更新其中一个 |
| 帘片角度 | −90..90 度（由 `angle_degree-90` 或 `light_angle` 归一） | WindowCovering 的 Tilt Percent100ths | 先锁产品实测的端点与方向；不要把 HomeKit 角度符号直接当 Matter 0..10000。按 EndProductType 做边界向量，支持配置方向反转时仍可逆 |
| 温度 | 0.01 °C 的 int32，未知为 Optional | TemperatureMeasurement.MeasuredValue（SDK 是 `Nullable<int16_t>`） | 迪惟云浮点数四舍五入到 0.01 °C，允许负温；bridge 必须先校验 int16 与规范范围，再转换/拒绝，不能把 int32 直接强转溢出；不要把未知填 0；Min/Max 范围用有效范围和设备约束 |
| 湿度 | 0.01 %，未知 Optional | RelativeHumidityMeasurement.MeasuredValue 0..10000 | ×100 并 round/限制范围 |
| 光照 | lux（浮点，未知 Optional） | IlluminanceMeasurement.MeasuredValue | Matter 使用对数编码（`10000×log10(lux)+1`）；不要直接把 lux 强转成 uint16。0 有“too low”语义，0.0001 lux 不能用该公式表示（应为 0 或 null），数值低于可编码下限时按规范 clamp/null；还要测 1 lux、100000 lux、边界和 unknown/null，不把 0 当“0 lux 正常读数” |
| CO2 | ppm（数值，未知 Optional） | Carbon Dioxide Concentration Measurement | 数值和 MeasurementUnit 按所选 spec revision 填；`CarbonDioxideDetected` 的 `>1000` 仅是 HAP 层的旧策略，不能直接当浓度值 |
| TVOC/PM2.5/PM10 | 保留原数值和单位 | 对应 Concentration Measurement cluster | 单位必须在 profile 里固定；不能把 µg/m³ 与 mg/m³ 混成一个裸 float |
| AQI | HAP 1 Excellent、2 Good、3 Fair、4 Inferior、5 Poor；无值=0 Unknown | Matter AirQuality 0 Unknown、1 Good、2 Fair、3 Moderate、4 Poor、5 VeryPoor、6 ExtremelyPoor | **不能 1:1**：HAP 1→Matter 1 Good，2→2 Fair（需 FAIR feature），3→3 Moderate（MOD），4→4 Poor，5→5 VeryPoor（VPOOR）；未知→0。基线阈值表（IAQ/PM2.5）集中为常量；没有字段不能变成 Good/Excellent；多个指标合并规则若升级必须写清 |
| 人体/运动 | bool（缺失 Optional） | OccupancySensing.Occupancy | 设置对应 Occupancy 位；OccupancySensing 至少声明一个 feature，Motion 必须打开 PIR 并设置 SensorType，仅写类型字段不够；未知时不要伪造成无人 |
| `Reachable` | hostd 的 online + fresh/来源 | BridgedDeviceBasicInformation.Reachable | host 不连接 IPC（unknown）时标 false；云在线字段为 false 时 false；不把“没有新消息”自动当离线 |

**未知值必须有可执行的表示，不能临时编 0：**

* 属性允许 null 时，用 null 表示未知。
* 强制且不可 null 的属性（例如 `OnOff.OnOff`）从未取得有效值时，**不要
  发布这个 endpoint**；不能发布后再用 false/0 顶替。等 hostd 给出首个
  完整且通过该校验的快照后再 Add。
* endpoint 已发布后，若后续 hostd 状态源暂时缺失，hostd 的 full-record
  合并保留最后一次有效值；hostd 断开/数据 stale 时保留该值并把
  BDBI.Reachable 置 false，拒绝新控制命令。不要清零或改 `OnOff=false`。
  非 null 属性无法表达的“未知”，由 Reachable/可用性表达，而不是伪造值。
* 6.5 的缓存恢复也只能用满足所有强制非 null 字段的最后完整记录；否则
  保持未发布，等 hostd 快照。这样“恢复 endpoint”不会迫使 mandatory
  属性返回错误。

`MatterReportingAttributeChangeCallback` 只在值真的变化时调用；target、
current、状态变化和可达性各自有报告路径，不能只保证“读当前值正确”。

### 5.5 不能一一对应的语义：必须在实现前定案

这些不是代码细节，而是“功能等价”与“严格 Matter 合规”相冲突的地方。
建议如下，但都应作为可验证的设计决定，不要静默将就。

**S1. 只具备部分颜色的灯：仅色温（`3-002` / `Color` 群组）与仅 HSV（`3-004..006`）**

Matter 的 Color Temperature Light (`0x010C`) 在该 SDK 的定义中要求
LevelControl 能力，而 HAP 基线只暴露 On 与 ColorTemperature，没有
Brightness。直接套用 `0x010C` 就必须伪造一个不存在的亮度控件。

这不是一个待测的“候选设备类型”。检查 1.4/1.6 数据模型，On/Off Light
的 cluster 表不含 ColorControl（TC 默认的 fail_on_extra_clusters 会判为
多余），而 ColorTemperatureLight 强制 LevelControl。因此
**On/Off Light + ColorControl(CT only) 不是可认证路线**。产品只能显式在
三类不完美方案中选：给 ColorTemperatureLight 加一个实际不支持的亮度
控件；只暴露 On/Off 而损失色温控制；或暂不发布该类设备。若要求完整保留
色温能力，必须让实际设备具备可用亮度/调光能力并改设备 profile，不能在
硬件不支持时两者兼得。

`3-004..006` 有同类但方向相反的问题：当前 SDK 的 Extended Color Light
(`0x010D`) 在 ColorControl 上强制 XY 和 CT，而 HAP 基线只提供 Hue/
Saturation/Brightness（没有 ColorTemperature）。没有依据把 CT 当成存在，
也不能仅凭“填一个可计算的 CT”就宣称合规。应先确认这些迪惟设备是否
实际支持色温；若支持，才使用 `0x010D` 的完整能力。若不支持，1.4/1.6
没有 HS-only 的标准灯设备类型，给 Dimmable Light 加 ColorControl 同样
会被 TC 当作 extra cluster，不能走“超集”绕过。应走与上面相同的三种
不完美取舍：让硬件/协议真的提供 CT，只暴露开关/调光而损失颜色，或暂不
发布；都必须明确告知产品。无论选择哪条，都不得隐藏这个差异。

**S2. 空调 `ac_mode=auto` 只有一个 `ac_set_temp`**

基线 HomeKit 用单一 TargetTemperature + TargetHeatingCoolingState
（0 off、1 heat、2 cool、3 auto）。Matter Thermostat 在 Auto 模式下有
heating/cooling 设定点、死区和 SystemMode，基线没有足够信息区分它们。
1. Heat/Cool 模式分别映射到对应设定点，`ac_set_temp` 作为唯一目标值；
2. **不要**因为 `ac_mode=auto` 就把 `SystemMode=Auto` 打开再把两个设定点
   随手设成相等/复制值。AUTO 强制 HEAT、COOL、`MinSetpointDeadBand`，
   并要求 `OccupiedHeatingSetpoint + MinSetpointDeadBand <=
   OccupiedCoolingSetpoint`；一个 `ac_set_temp` 无法同时推导这两者。
3. 首版如果上游只有单一设定值，应不对外声称支持 Thermostat 的 Auto 模式，
   只暴露 Off/Heat/Cool 并把这记录为功能差异；若产品必须保留 Auto，先让
   迪惟协议/hostd profile 真正提供可区分的加热、制冷设定点和死区，并补
   规范约束测试，或者另行验证 ModeSelect 等控制器支持的表达方式。不能
   用编造的 deadband 或“活动设定点”让界面看起来工作。

地暖 (`5-002`) 是恒热设备，应为 Thermostat 的 HeatingOnly sequence，可
直接映射单设定点，不受这个歧义影响。

**S3. 遥控器不能映射成 Generic Switch**

Matter `Generic Switch` (`0x000F`) 是设备向控制器发 Switch 事件的输入设备，
并没有“控制器调用一个标准命令来按遥控按键”的模型。基线遥控器恰好是
反过来：控制器写 HAP 的 On/Off 或 TargetPosition 来触发 `custom_key1/2/3`。

建议把它们作为**虚拟动作 endpoint**，沿用开关灯/开关/窗帘的 On/Off 语义：
On → `custom_key1`，Off → `custom_key2`，RemoteWindow 用 Open/Close →
`custom_key1/custom_key3`；暴露的状态是“最近一次发出的动作”，不是负载
反馈。必须使用自定义的 OnOff 命令路径，避免 stock OnOff server 因“值已经
是 on”而省略一次真正需要重复发送的按键；遥控器状态不要写进 hostd 的
设备状态数据库。

这是 Matter 语义上的不完美：控制器认为它是可开关设备而不是无状态按钮。
如果产品不能接受，唯一诚实的替代是 Mode Select 等多步选择 UX，或把
“Matter 下遥控器支持”标为受限；不能直接声称 Generic Switch 能实现。

**S4. 没有 CO2-only / Motion-only 标准设备类型**

`0x002C` Air Quality Sensor 是 Air Quality cluster 为强制项的复合类型；
`0x0107` Occupancy Sensor 是通用占用传感类型。对纯 CO2 和纯运动传感器，
应使用相应类型的超集但只报告真实存在的属性：例如 CO2 设备用
AirQualitySensor，`AirQuality` 若无法合理推导就 Unknown，浓度值放在
CO2 concentration cluster；运动设备用 OccupancySensor + PIR sensor type，
不要把 trigger_state 直接塞进一个不相关的 BooleanState 属性。Apple Home
是否显示这些可选 cluster 必须实测；显示不出来不等于应制造假字段。

**S5. 群组没有真实温度、`FA` 群组没有模式**

`AC`/`FH` 群组在 HAP 基线里把设定值拿来当 CurrentTemperature；`FA`
群组只有开关。Matter 不能继续编造当前温度，也不能在没有数据时创建设定
之外的真实测量属性。群组用 null/Unknown；`FA` 只发布最小 On/Off 命令面，
不声称有 FanMode 或传感器。若产品要求这些字段，上游云端协议必须先支持，
那不是 bridge 可以推导的数据。

**S6. NodeLabel 与名称**

BDBI 的 `NodeLabel` 虽是可选的，但一旦提供，规范规定它是可写的
（manage 权限，最大 32 字节）；不能为了“不想回写云端”而把它设成只读。
基线 `Name` 是构建 HAP accessory 时使用的显示名，且本来没有云端改名
API。首版应这样处理：

* 初始 `NodeLabel` = hostd 的 `name`，在 UTF-8 码点边界安全截断到 32
  字节，不能截出半个字符或简单按字符数截断。
* 接受控制器对 `NodeLabel` 的合法写，作为本地覆盖保存在 bridge 的持久
  registry 中；不写回迪惟云（也不调用不存在的改名接口）。有效标签为
  “本地覆盖，若存在；否则 hostd 当前 name”。
* 默认在 hostd 的云端 name 变化时清除本地覆盖，以云端新名称为准；若
  产品更希望保留控制器改名，需要把这个规则写入产品说明。重连/重启后
  覆盖与生效规则必须保持一致。
* `RoomNo` 仍是另一回事：它只有云端库字段，不能被 Matter 一侧偷偷推导
  成 Matter room；不要把 NodeLabel 当房间。

### 5.6 SpecificationVersion、device-type 修订与强制能力

当前仓库存在四个互不一致的版本号来源（应用硬编码、ZAP、SDK metadata、
代码生成默认值）；而且所有 device type version 都传了 1。新工程需要一张
**按 data_model 目录做键的数据模型兼容矩阵**：

* **SpecificationVersion 是整台节点一个全局值，不是每个 template 自选。**
  `BasicInformation.SpecificationVersion` 决定测试与实现采用的 data_model
  目录（例如 1.4.2、1.6.1）；该目录要求 DeviceTypeList 里每个 device type
  的 revision 等于目录中的当前 revision。不能混合目录、按 template 挑
  一个旧 revision，或一律写 1 蒙混过去。Gate 0 要定下一个精确的规范
  基线目录，所有模板从它生成强制/可选/禁止 cluster 与 feature 表。
* **同一个 revision 号在不同 1.4.x 目录里要求也可能不同。** 例如
  OnOffLight 在 1.4、1.4.2 都叫 revision 3，但 Scenes Management 在
  1.4/1.4.1 是 provisional，在 1.4.2+ 才 mandatory；不能用“revision 3”
  当矩阵键。首版如果没有 1.6.1 独占能力，可优先评估 1.4.2 基线，但是否
  能由该 SDK/toolchain 配置支持必须实测，不能把 1.4.2 的设备类型清单直接当
  1.6.1 用。
* **选 1.6.1 会引入 Root Node 的额外条件。** 1.6.1 的灯光等 device type
  带 `GroupcastListenerCond`：只要任何 endpoint 实现 Groups server，Root
  Node 还要满足 Groupcast server 的 LN、AccessControl 的 AUX、
  GroupKeyManagement 的 GCAST 等要求。若首版不做 Root 侧这三项，就不能
  一边声称使用 1.6.1 一边按当前外设清单实现；要么显式把它们纳入，要么
  选择更早且可认证的规范目录。这个决定和 device-type revision 必须一起
  冻结，不能由每个 endpoint 模板各自决定。
* **每个 bridged endpoint 的 DeviceTypeList 必须成对包含应用 device type
  与 Bridged Node `0x0013`。** BDBI 是 Bridged Node 的强制 cluster；
  只报应用类型会被 TC 视为 extra cluster。当前官方 bridge 也采用这对
  写法。
* 该目录下 device type 的强制/可选/禁止 cluster 和 feature bits 必须逐项
  列出并构建校验。例如在 1.4.2/1.6.1 基线，On/Off Light 等要求
  Identify、Groups、Scenes Management 以及 5.2 列出的强制 feature；
  1.4/1.4.1 的 provisional 差异按精确目录处理。当前原型只声明 OnOff
  （外加 Descriptor/BDBI）、且 revision 固定 1，不能作为可认证设备类型
  的终态。实现上优先用 SDK 的 cluster server；但是否 code-driven、
  ember/external storage 或 legacy handler，要按
  `CodeDrivenInitShutdown.cpp` 和实际读/写/报告结果逐项确认，不能只看
  `.matter` 里有没有 cluster。
* `DECLARE_DYNAMIC_ATTRIBUTE` 会强制走 external storage；新模板新增属性
  时不能按“统一用 callback”处理 code-driven cluster。每个模板要有
  “读路径、写路径、报告路径”三列测试项。
* 所有动态 endpoint 需要的 cluster 必须加入 ZAP placeholder endpoint 2。
  改 ZAP → 重生成 `dxh-bridge.matter` → clean build 是同一个变更；不要
  手改生成物。placeholder 是内部构建机制，不作为可被控制器发现的端点。
* `MatterReportingAttributeChangeCallback`、DataVersion 和 report 必须由
  SDK 正确维护；不能绕过 SDK 手改缓存导致“读得出、订阅不到”。

**命令实现特别要求**：不要把“SDK 默认 server 有 handler”当作命令语义
正确。WindowCovering 的 SDK handler 会在 delegate 前写 Target，并且无论
delegate 返回什么都会给控制器 Success；OnOff 也有“当前值已等于目标时不
调用外部写回调”的路径。针对本项目“写必须到 hostd，状态只从 hostd 回”
的规则，要使用自行注册的 cluster server/命令入口或在 SDK 外做等价包装
并验证返回路径。若采用 SDK 自带服务以通过规范，必须锁版本并用回归测试
证明：命令失败不被当 Success、Target/Current 均有报告、重复命令不被错误
短路。

---

## 6. 持久化、启动恢复和身份生命周期

### 6.1 hostd 的 SQLite

保留现有数据库文件、WAL、单写者约束和云绑定数据。逻辑模型从
`t_hapdevice` / `t_hapdevicegroup` 改为中性的 `t_entity`：

* `t_entity`：`stableUid` 主键、`datasetEpoch`、kind、源键各列、name、源
  type/subtype、`profileId`、`profileRevision`、`online`、最近一次被接受
  的云 `Value`/规范化状态、时间戳、tombstone 字段。对设备源键和群组源键
  分别建唯一索引，避免现在“查询用三元组、清理只比 DeviceNo”的不一致。
* `group_host`：群组与 `syncHostSequences` 的规范化关联；群组 LAN 命令
  需要逐 host 下发，不能继续把逗号字符串当唯一来源。
* `t_binding`：保留 hostSequence 对应的 houseNo、LAN secret、HostControlMode
  等；HAP 的 `PinNo` 不再产生，也不再暴露。是否保留旧列只影响迁移，
  不应成为运行时依赖。
* `t_schema_migration`：明确版本与升级脚本。现有 AutoMigrate 可以保留在
  开发模式，但生产升级必须是版本化、可回滚的迁移，不依赖 GORM 推断。

`hostSessionId` 和流内 `revision/seq` 属于 hostd 进程会话，不写 SQLite；
每次 hostd 启动生成新 session，bridge 看到 session 变化就重拉快照。这样
不需要在崩溃后恢复一个“上次发到哪”的数字，也不会把新进程的 r=1 当成
旧进程的旧消息。跨重启真正需要持久的是目录、stableUid、hostd DB 提交和
bridge 的 endpoint registry。

新增实体的 `stableUid` 在第一次被**成功且完整的云清单**接受时生成。事务
内完成实体插入/更新/弃用标记、revision 推进和 outbox 记录，再提交 IPC
事件。不要在 commit 前把“已删除”事件发出去；bridge 如果收到后又重连，
会导致状态倒退。

状态持久化策略要和闪存寿命折中：

* 绑定、房屋、控制模式、实体目录和 tombstone 这类低频且关键的数据立即
  提交；状态高频变化不能每条都写盘。
* 状态可以节流/合并写入，但要记录“最后已知”；干净退出时 flush。崩溃
  后数据库里的状态一律视为 `stale`，不能拿它冒充当前设备读数。
* 启动时，在拿到云端或 LAN 的新鲜状态前：
  * hostd 仍可向 bridge 提供上次目录（让主机重启后不至于全屋设备消失）；
  * 实体 `availability=stale`，bridge 不把 stale 值当成新鲜测量或控制依据；
  * `online` 未被真实来源确认时是 unknown，不能仅因有 DB 行就设 true。
* 状态清零仅发生在权威事件（解绑、换房屋、明确的清除命令）或成功空快照
  的删除策略中，具体见 6.3。

### 6.2 bridge 自己的持久化

bridge 不打开 hostd 的 SQLite。它需要三块自己的持久数据：

1. **SDK KVS**：fabric、运营证书、ACL、group key 等，路径由 SDK 配置，
   独立于旧 HAP 的 `db/hapstore/hapdb`。旧 HAP 目录只能归档，不能导入
   成 Matter 密钥。
2. **发布注册表**（例如 `/var/lib/dxh/matter/published.json` 及备份）：
   每个 `stableUid` 对应 `UniqueID`、持久 endpointId、profileRevision、
   `ConfigurationVersion`、已发布的 metadata 和 tombstone。写入使用
   “临时文件 + fsync + rename + fsync 目录”，两份校验；损坏时不要
   随机重算新 ID，应保留 KVS 并进入显式恢复状态。
3. **上次实体目录缓存**：至少保存上次已发布实体的完整可重建记录
   （不含机密）。hostd 断开时，用它恢复 endpoint 并标 `Reachable=false`；
   hostd 回来再以新快照对账。缓存只是投影，不是 hostd 状态权威。

endpointId 不能由“注册表数组下标”临时分配。每个已发布的 `stableUid`
都要有确定的 endpointId；已退役 UID 也要留在 tombstone 中，防止同一个
数字后来被分给另一个设备。新增设备拿一个全新的 endpointId，不复用旧的；
只有**同一 stableUid** 重新出现才回到原 endpointId。如果产品要长期支持
极高换机频率，应规定达到 ID 上限后的维护流程，而不是自动回绕。

### 6.3 清单对账和删除的安全规则

Hostd 的输入是不完整的：云 API 有错误响应、空列表、网络中断；一个坏的
空列表可以清空整座房子。因此不能沿用基线“成功且空就 DeleteAll”的
直接行为。建议规则：

* 网络/鉴权/解析失败：**不改变**实体目录；不把失败响应当“没有设备”。
* 成功的完整清单：按稳定源键 upsert，记录本批 endpoint/device 的存在
  集合。`isUse=0` 是业务上的明确不发布。
* 对“这次成功清单里消失”的实体：
  1. 先标 `candidateRemoved`，不在一次快照里立刻物理删除；
  2. 下一次成功完整快照再次缺失，且与上次快照的上下文一致，才提交删除；
  3. 一次消失比例很大（例如整座房屋、超过预设比例）时进入“需要确认”
     健康状态，只有再次完整成功或显式 user/cloud clear 才执行批量删除；
  4. 已确认删除后发 tombstone；`stableUid`、ID 和 endpointId 不复用。
* 云明确下发“清除/解绑/换绑”与普通快照不同：它是一等事件，必须让 hostd
  和 bridge 都清理目录/配对（见第 7 节），不能假装那是一次空轮询。
* 设备改名：成功后在下一条 revision 按 S6 的名称规则更新 NodeLabel（默认
  清本地覆盖、跟随云端名），不建新 entity、不变 UniqueID、不变 endpointId；
  不因为名字不是“合法 Matter 字符串”而生成新身份。

重连后先做全量快照。即使重连发生在两次快照间，也不能推断“少一个”。
hostd 的 `datasetEpoch` 变化表示旧目录整体失效，bridge 退役旧 endpoint
并接受新目录；不能把新 house 的同名 `DeviceNo` 当成旧设备继续复用。

### 6.4 能力/模板变更

`profileId + profileRevision` 是设备的功能契约。普通状态变化和显示名变化
不改变它。若新版本软件要改变 endpoint 的 cluster 结构或 device type：

* 如果只是增加兼容的可选 cluster，可在同一 stableUid 上更新模板，同时
  递增 ConfigurationVersion 并让控制器重新读 Descriptor；必须在所有目标
  控制器上验证旧缓存刷新。
* 如果设备从一种语义变成另一种（例如 On/Off Light 变 Thermostat），不要
  原地偷偷改 DeviceTypeList；应按明确的实体替换流程退役旧 UID，创建
  新 stableUid 并让用户重新确认设备。否则旧自动化可能把新类型当旧设备。
* `ConfigurationVersion`、模板版本和 `profileRevision` 都要进 bridge 的
  持久注册表。当前只在内存里从 1 开始的实现无法知道升级前控制器的缓存。

### 6.5 恢复状态机

```text
Boot
  ├─ load SDK storage ──► Matter fabric 可用
  ├─ load endpoint registry/cache ──► 仅恢复强制非 null 字段有最后有效值的 endpoint（暂 Reachable=false）
  ├─ connect hostd ─┬─ 成功：GetSnapshot → Subscribe
  │                 └─ 失败：保持缓存拓扑、拒绝命令，重连并重试
  ├─ apply snapshot（按 hostSessionId、stableUid、revision）→ 对账 endpoint
  └─ 对外 operational；是否可 commissioning 由 fabric/窗口单独决定
```

bridge 起来但没有 hostd 时仍应能响应 Matter 的 BasicInformation、
已保存 fabric 和 Reachable=false 的端点；这样主机进程短暂重启不会把
全屋桥接设备从控制器里“删除”。反过来，第一次安装没有 cache 时，
bridge 可以无子 endpoint 运行，等 hostd 第一份目录后增量发布。若缓存
记录缺少某个强制且不可 null 的属性（例如从未拿到合法 OnOff），不要先
发布该 endpoint 再去猜 false（见 5.4）；等 hostd 首个完整快照。

---

## 7. Commissioning、网络、安全与生产数据

### 7.1 Matter 节点身份与工厂数据

baseline 的 HAP PIN/SetupId 完全不能复用。Matter 需要按产品逐台产出的
factory data：

* 正式 Vendor ID / Product ID，`VendorName`、`ProductName`、产品
  `SerialNumber`、`HardwareVersion`、`SoftwareVersion` 等。当前
  `0xFFF1/0x8001` 和开发 DAC 只能留作实验室；
* 每台独立的 discriminator、setup passcode（遵循 Matter 的禁用码和
  随机要求）、PAKE verifier、DAC 及其 PAA/PAI 证书链。不能用
  `20202021`、固定 QR 或从 hostSequence 可预测推导的 setup code；
* 工厂数据必须由工厂工具写入并只读保护/限制访问，不在 git、日志或
  `hostconfig.yaml` 的普通明文字段中放私钥。没有安全元件时至少限制
  文件权限并明确物理攻击边界；
* 生产构建必须让 `config/env/prod` 可真实编译，不能继续 `#error`。
  认证/证书供应链是产品前置条件，不是软件最后一天可以补的细节。

`BasicInformation.SerialNumber` 应至少和主机/产品序列号绑定，但不要
把 `stableUid` 与“可被跨节点推断”的云端账号标识混在一起。旧的
`hostSequence` 仍是迪惟云身份，不必成为 Matter setup code 的一部分。

### 7.2 配网入口与用户体验

旧的 `GET /homekit/pin` 应删除或明确返回 410；不能把 HAP PIN 误当
Matter setup code。保留同样的“本地管理端点查配网信息”入口：

* `GET /matter/onboarding`（名称可定）只对本地管理员/受信管理通道开放，
  返回 Hostd 能理解的 Matter setup payload/QR（二维码由 SDK 的
  `SetupPayload` 编码器生成，别手拼字节）、manual code、是否已配网、
  当前窗口到期时间。配网码是敏感能力，不应在匿名局域网接口长期可见。
  查询走 hostd 的 `OnboardingState`；开窗/关窗分别走上面 IPC 契约的
  `AdminOpenCommissioningWindow` / `AdminCloseCommissioningWindow`，由
  hostd 的鉴权入口转发，bridge 不直接暴露管理 HTTP。
* 初始状态打开一个有限时长的 commissioning window；成功后关闭。另开
  窗口必须由明确用户动作触发，并配置超时和可审计日志。多 fabric 的
  “打开 commissioning window”同样受此限制。
* 工厂复位/解除 Matter 配对是显式流程：清除 fabric、ACL、endpoint
  注册表和 bridge cache；是否同时清 hostd 的迪惟云绑定要与产品定义
  分开。基线云端 `clear/unbind` 会清 HAP 配对和本地设备，这两类清除
  不能混成一个含糊按钮。

### 7.3 运行网络

* Matter over IP 需要 IPv6 link-local 和组播；确认目标 Linux 内核/网卡/
  防火墙满足，并给 bridge 指定真实 LAN 接口（不要把 Docker、VPN、
  虚拟网卡误选为广告接口）。hostd 目前取“第一块可用接口”的规则不适合
  直接复用：生产环境还需要接口优先级和稳定选择。
* 运营/配网使用 SDK 的 mDNS 与 Matter UDP 端口；HAP server 必须先
  停掉，否则两个 mDNS responder/同一发现端口会互相干扰。主机重启后
  的 mDNS 重新广告、IP 变化（基线有 IP 变更事件）要经过端到端测试。
* 若目标机没有 BLE，先用现有 IPv6 网络的 on-network commissioning；
  SDK 的 Linux BlueZ 路径不是“只要有 Linux 就有 BLE”的证明，需单独
  验证 DBus、BlueZ、权限和适配器。若要求 Apple Home 通过 BLE 首次配网，
  这是明确的硬件/平台 gate；不能默认它能工作。
* 不把 Matter 的 `NetworkCommissioning` 变成第二套 Wi-Fi 配置系统：
  主机联网仍由 hostd/系统网络管理；只有经过测试的 Ethernet/on-network
  commissioning 路径才能作为首版产品声明。Thread 不是本产品必需的
  桥接传输路径，不声称 Thread border router 能力。
* 时间：证书有效期、TLS 校验和日志都依赖正确的墙上时钟；无 RTC 时
  启动必须保证对时后再做依赖证书的操作。用单调时钟计超时，不因校时
  把命令 TTL 算错。

### 7.4 Fabric、ACL 和多管理员

用 SDK 的 operational credentials、ACL、group key management，不自行
实现密码学。明确 `CHIP_DEVICE_CONFIG_MAX_FABRICS` 或等价配置与持久
存储容量；至少支持“先 Apple、再打开窗口给 Google/Alexa/HA 添加”，
删除 fabric 后清理对应 ACL/group key。ACL 按规范建立，不授予一个
fabric 管理其他 fabric 的权力，不暴露“全部可写”的默认项。

事件报告、属性读写的权限仍由 SDK 强制；应用层要再做“这个 profile
有没有该属性/命令”的校验。不能因为 `OnOff` cluster 存在于 placeholder
就接受所有 endpoint 的 OnOff 写入。

### 7.5 主机侧安全整改

这些属于“连接方式相同、安全边界不能相同”的项：

* 所有云 HTTP、健康检查、RPS 等 TLS 路径启用证书链与主机名校验；当前
  多处的 `InsecureSkipVerify: true` 不能带进新 hostd。若云端证书链不
  合规，先修证书/CA，而不是继续跳过校验；必要时使用可有计划轮换的
  证书固定，但默认仍是系统 CA 校验。
* 报表/日志不输出 token、LAN secret、云 app secret、setup passcode、DAC
  私钥。hostconfig 和云端共享凭据由工厂/部署流程保护，不复用当前固定
  IV 和硬编码 key 的做法。迁移要保留云端签名/加密协议的兼容性，但
  存储层可以升级 root-only、按设备派生或安全存储。
* hostd/bridge 默认服务账号最小权限。只有确需重启/关机、读 `/dev`、
  写 sysfs LED 的硬件操作由 hostd 或受控 helper 执行；bridge 不需要
  root，但需访问已授权的 BlueZ/网络资源。
* localhost 管理接口要有 origin/peer 认证，不在 LAN 上无鉴权广播
  onboarding 码；接口响应体含敏感码时日志脱敏。

---

## 8. 运维、升级与从 HAP 版本迁移

### 8.1 服务、日志和健康信息

两个单元（名字可定）：

```text
dxh-duwi-hostd.service
dxh-matter-bridge.service    Wants=dxh-duwi-hostd.service
                             After=dxh-duwi-hostd.service
```

都要 `Restart=always` 或合理的 `Restart=on-failure`、`RestartSec` 带退避；
目录用 systemd 的 `StateDirectory/RuntimeDirectory/LogsDirectory` 或
等价权限设置，避免硬编码当前服务里的绝对 `/mnt` 路径。把云连接状态、
hostd 就绪、IPC 状态、快照 revision、endpoint 数量、被跳过/不支持的设备、
待重试计数和 commissioning 状态分开描述。

日志至少保留基线的主机身份和协议字段，但不要把 Matter 的 endpoint 日志
与迪惟 source 类型混成不可读的一条。端到端排障至少要能回答：
“这个控制器读的 endpoint 是哪个 stableUid、哪条迪惟设备、哪次 revision、
最近一次云/LAN 状态来源是什么”。日志格式/轮转可沿用 hostd。

### 8.2 OTA：从“替换一个 Go 文件”改成“一致升级两个进程”

基线 OTA 从云端拿 version/url，下载 zip、解压并覆盖单个可执行文件，
退出并依赖 systemd 重启。换成双进程后，不能只换 matter 二进制或只换
hostd：

* 发布包是经过签名的 bundle manifest：共同 release 版本、hostd/bridge
  版本、IPC schema 兼容范围、数据库 schema 版本、最小 bootloader/OS
  要求、文件哈希。
* 下载后校验签名/哈希再进入 staging；先确认两组件兼容，再短暂停写。
  安装采用版本目录 + 原子切换，保留上一个可回滚 release。不能用当前
  那种 root 解压覆盖后“重启碰运气”。
* 升级顺序：停 bridge 的新命令入口 → 停 hostd 并 flush → 原子切换
  → 迁移 DB（备份快照/事务）→ 启动 hostd 等 ready → 启动 bridge 等
  Matter/fabric 和目录 ready → 再向云端报告成功。失败则回滚到旧 release；
  不能先报告 100 再发现 bridge 起不来。
* Matter 的 KVS、fabric、ACL、endpoint registry/cache 不能因为 OTA 被清。
  OTA 不是重新配网，不能在升级中生成新 UniqueID/endpointId。
* 云端 OTA 进度语义可保留，但“成功”必须代表 bundle 已切换且 bridge
  真正可服务；报告失败要可重试且不留下半升级状态。

### 8.3 从当前 HomeKit 主机迁移

推荐按以下顺序，不要在同一个主机上长时间同时跑两套 HAP/Matter：

1. **备份**：现有 `duwi.db`、`db/hapstore`、hostconfig、unit 文件、版本
   信息；记录旧主机仍绑定在哪个云端房屋、是否已从 Apple Home 移除。
2. **安装 hostd**：保留 hostSequence、secret、houseNo 等云绑定，不再
   生成 HAP PIN；验证云登录、设备/群组全量同步、LAN 通道和 SQLite 数据
   迁移成功。此时 Matter bridge 还未配网，设备不向控制器暴露。
3. **首次 Matter 配网**：读取本地 onboarding QR，在 Apple Home 等控制器
   重新添加桥。Matter 建立新 fabric；不存在旧 HAP 配对自动继承。
4. **用户迁移**：用户必须从 Apple Home 移除旧 HAP bridge，重建或重新
   分配自动化、房间；bridge 无法自动导入这些控制器侧数据。应把这一点
   放在升级说明里，而不是宣称无缝。
5. **回滚**：保留旧 HAP 二进制/数据库/密钥，可在 Matter 故障时回退旧
   release；但 Matter 配网期间用户可能已删掉旧 HAP 配对，回滚后要在
   Apple Home 里重新添加旧 HAP bridge。保留“最后已知 good release”和
   恢复脚本，并在升级前明确回滚代价。

安全删除 `db/hapstore` 只能在确认不会回退、且产品明确撤销 HAP pairing
后做；旧 pairing 不会给 Matter 提供任何能力。不要在 hostd 的新启动逻辑
里悄悄调用删除。

---

## 9. 实施顺序和退出条件

不要按“先把 30 个设备类都加出来，最后再补生命周期”的顺序推进。先把
影响全系统的契约做对，再铺设备数。

### Gate 0：目标平台和最小 Matter 节点

**工作**：在当前目标 Linux 主机/ARM32 工具链上构建 connectedhomeip 并实际
运行一个最小 bridge；验证 IPv6 link-local、组播、mDNS、Matter 配网、
chip-tool 或控制器对一个 endpoint 的 Read/Command/Subscribe；测启动时间、
RSS、内存峰值、Flash/目录占用。确认现有 SDK build 是否支持目标
`target_cpu`/ABI 和 BlueZ（若需要 BLE）。同时用 5.6 的方法冻结一个精确的
`SpecificationVersion` 与 data_model 目录（1.4.2 或 1.6.1 等），并确认
所选目录的 device-type 强制 cluster/feature 和 Root 条件可在该 SDK 构建中
满足。

**退出**：目标机上可重复构建、启动、commission、重启保持 fabric；确认为
何有些资料只列 x86_64/aarch64 而目标基线是 32-bit ARM。若不能通过，
选择受支持的硬件/架构或明确移植路径，再决定继续；不要用 mac/Linux x64
上的成功代替它。

### Gate 1：拆出 hostd，证明连接不变

**工作**：从 Go 代码抽离非 HAP 部分；移除 go-hap、HAP store、PIN 生成和
`internal/core` 的 HAP 实现；保留并搬迁 DUWI command 类型。新增实体目录、
规范化 profile、控制路由和 UDS IPC 服务。做一个可录制的 fake DUWI 云端/
LAN 对端，保留现在真实协议行为作为 oracle。

**退出**：用脚本回放基线场景，确认 HTTP 请求体/签名、RPS/MQTT 连接与
消息、LAN 命令的 code/value 和选路、SQLite 迁移结果一致。此时 hostd
可以没有 Matter，也能独立通过测试。

### Gate 2：重做 bridge 核心和一条完整闭环

**工作**：`BridgeApplication` 换成 `HostLink`；实现快照/事件/命令 IPC；
重写 endpoint 生命周期（持久 endpointId、无 4 cluster 硬限制、BDBI
注册失败回滚、remove 释放）、endpoint registry/cache、revision 对账。
先只接一条 OnOff / 一条温度 / 一条窗帘，但把：

* 命令失败 → 正确 Matter status；
* 状态失败/延迟 → 不改 Current；
* Target/Current 都按 SDK 方式上报；
* 重复、乱序、重连、重启；
* hostd 断开时 Reachable=false、不断 fabric；

全部做正确，再进入设备扩展。

**退出**：chip-tool/控制器读、命令、订阅、重启、故障注入全通过；无“被
吞掉的 Success”。这一步通过的 OnOff/窗帘路径成为后续模板的范本。

### Gate 3：设备类型、群组和规范符合性

**工作**：按 5.2/5.3 表分批实现 profile：先 On/Off、Dimmable、CT、颜色、
WindowCovering；再温控、地暖、新风；再各类传感器、多参数与遥控；
最后群组。每加入一族时同时补：

* device type/revision、强制 cluster/feature 矩阵；
* 单位换算测试边界；
* 必需/可选属性的读写/报告；
* 控制器 UI 中实际出现什么，而不是只看日志。

先定案 5.5 的 S1/S2/S3/S4/S5/S6，不能带着“先发出去再解释”的模糊映射编码。

**退出**：5.2/5.3 列出的、尚未被产品正式豁免的设备族全部实现并通过
读/写/命令/订阅；每个输入都有确定的 profile。允许保留 unsupported 的
输入仅限：未列入 5.2/5.3 的未知类型及子型、`RGBCWSegment`，以及 S1 中
被产品书面接受“暂不发布/降级能力”的设备族——这些例外必须进入支持清单，
不能用一条通用 `unsupported` 逃过功能等价验收。群组命令走群组接口且
状态不被成员聚合覆盖；控制器互操作矩阵有记录。

### Gate 4：生产 commissioning 与安全

**工作**：正式 VID/PID、DAC/PAI 和工厂数据流程；setup payload/QR、窗口
管理、multi-fabric/ACL；本地 onboarding API；启用 TLS 校验和凭据整改；
按最小权限拆分服务账号。检查旧 HAP 的 mDNS 不再运行。

**退出**：在目标控制器上实际添加、移除、再添加；重启不丢 fabric；
不同 fabric 权限正确；产测工具能验证每台 setup code/cert；不允许的
证书/日志不出现在发布包。

### Gate 5：OTA、迁移与规模验收

**工作**：bundle 签名、原子切换、回滚、SQLite 迁移、双进程兼容协议；
从旧 HAP release 的迁移流程；149 个 endpoint 的容量/内存/长时间运行
测试；崩溃、掉电、磁盘满、网络抖动。

**退出**：从旧版本以一条可重复脚本升级/回滚；升级不改变 Matter fabric，
不丢设备 ID；压力测试结果支撑产品容量声明；运维日志能定位 endpoint
到设备。

---

## 10. 验证与验收

### 10.1 测试层次

| 层次 | 重点 | 不通过即停止的条件 |
|---|---|---|
| 纯 C++ / 无 SDK | profile 映射、单位换算、state merge、revision、稳定 ID、容量分配、去重 | 任意输入会编译成默认灯；未知值被填 0；换算边界错误 |
| hostd 协议测试 | 登录/签名/refresh、云端/局域网多来源、部分更新、重连、摘除安全规则、SQLite 迁移 | 云错误清空目录；不同来源乱序后 revision 倒退；LAN/云选路与基线不一致 |
| IPC 契约测试 | Go/C++ 双向 golden 消息、版本协商、snapshot+subscribe 无 gap、requestId 幂等、断开行为 | 丢事件无感知；64 位值被 JSON 丢精度；协议版本不兼容仍启动 |
| Matter bridge 集成 | 每个模板的 Descriptor/强制 cluster、Read/Write/Invoke/Subscribe、BDBI、重启 | 命令失败仍 Success；Target 或 Current 漏报；mandatory cluster 缺失；BDBI 注册失败仍暴露 |
| 控制器互操作 | Apple Home（首要）、Google Home、Alexa、Home Assistant 的可用路径 | 仅在 chip-tool 成功但主控制器无法显示/控制，不得称完成 |
| 系统与可靠性 | 掉电、磁盘满、kill、hostd 重启、IP/mDNS 改变、无互联网启动、多 fabric、OTA 回滚 | 重启后重复设备/UniqueID 改变/丢 fabric；设备消失但无 Reachable 语义 |
| 资源与耐久 | 目标机 RSS、CPU、启动时间、Flash 写放大、长稳、149 容量 | 以 x64 数值或 “二进制只有 8.5MB” 代替目标板实测 |

当前仓库能用 `./scripts/test.sh` 跑的只是 SDK 无关的 C++ host checks
（StableId、Mock 设备等）；现有 `out/debug` smoke 只能证明可启动和发现
Mock 设备。不能把它们当作 Matter 控制器测试，更不能用“可编译”替代
commissioning/读写/订阅。

### 10.2 必做的端到端场景

1. **正常状态**：云正常时，hostd 收到 RPS 状态 → bridge 只上报一次新值；
   Read / Subscribe 看到相同值，DataVersion 合法变化。
2. **云故障**：HTTP/RPS/MQTT 分别断线，目录不应被空列表清空；LAN 可用时
   是否按原 `auto/lan` 规则接管，恢复后重新对账。
3. **命令失败**：hostd 返回 rejected/timeout、hostd 断、设备 offline；Matter
   向控制器回错误，所有 Current 属性保持上一个真实状态；不能“看起来变成”。
4. **乱序/重复**：同一设备的旧事件晚于新事件、相同 revision 重复、socket
   中途断开、snapshot 与订阅间有更新；最终必须收敛到权威快照。
5. **窗帘专项回归**：UpOrOpen/DownOrClose/Stop/GoToLiftPercentage/Tilt
   路径中任一 hostd 拒绝都必须报错；Target 与 Current 的变化都可订阅；
   `WC_PERCENT100THS_MIN_OPEN` 与 `MAX_CLOSED` 方向不能反。
6. **新增/删除/改名/重加**：运行期新增；已删除设备从 PartsList 消失；
   改名只改 NodeLabel；重启后 endpointId 和 UniqueID 不变；同 ID 不重用
   于另一设备。
7. **重启边界**：cloud-only、LAN-only、完全离线三种启动；重启主机、
   只重启 hostd、只重启 bridge、掉电；Matter fabric 不应丢，已上线设备
   在 hostd 恢复后重新可读。
8. **多 fabric**：Apple 添加后再用另一生态打开窗口添加；移除一个 fabric
   不影响另一个；ACL 拒绝跨 fabric 管理。
9. **OTA/回滚**：从旧版面软件升级并回滚；升级前后 UniqueID、endpointId、
   fabric 保持一致；old HAP pairing/store 不会被误读为 Matter。
10. **容量**：在目标机实际发布“声明容量”的混合设备与群组；读 PartsList、
    内存、启动和可用性；不要把 255 配置常量当测试结论。

### 10.3 单位/行为的边界用例

至少覆盖：

* 亮度 1/50/99/100 与 Matter 1..254 的往返；0 经 OnOff=false 表达而不是写
  `CurrentLevel=0`；关闭再打开时 level 的恢复语义；
* 首个快照缺少 OnOff 等强制非 null 字段时不得发布 endpoint；已经发布后
  hostd 断开/stale 时保留最后有效值、Reachable=false、命令失败，不能把
  OnOff 清零或改成 false；
* 色温两端（K 到 mired 取整）、极值 clamp、写入后返回云端 K 的一致性；
* 色相 0/360、饱和度 0/100、XY 与本征色温模式切换；
* 窗帘 0/100 与 0/10000 相反方向、Target/Current、运动停止、tilt
  −90/+90 端点和禁用定位的子型（只能 Open/Close）；
* 温度负值、0.01 °C 舍入、未知/超范围；湿度 0/100；光照 0、下限、
  上限、未知的 Matter 特殊编码；
* CO2 正常/临界/高值、HAP 1..5 → Matter AQI 枚举映射与 FAIR/MOD/VPOOR
  feature bits、unknown、多参数部分字段缺失；
* 群组离线、成员部分离线、群组状态字段缺失、`AC`/`FH` 无真实 Current；
* 遥控器 on→key1、off→key2、RemoteWindow open→key1/close→key3，
  重复同一动作仍触发（如果该动作在 Matter 层可重复）。

---

## 11. 风险、未决点和需要确认的事项

### 11.1 风险最高的六件事

1. **目标机的 Matter SDK 可运行性**：当前工程只在开发主机上构建；HomeKit
   基线却使用 32-bit ARM Linux。必须做 Gate 0。这个风险不通过，其他
   设备映射工作可能全部返工。
2. **Matter 合规 vs HAP 基线功能**：CT-only、Auto  thermostat、遥控器、
   CO2/motion 等没有直接等价标准设备类型。把它们硬映射成“差不多”的
   类型会带来控制器错误 UI 或控制失败。见 5.5 的 S1–S5。
3. **Matter 对 endpoint 身份/配置版本的缓存**：控制器会缓存 descriptor。
   当前 endpoint 号不稳定、ConfigurationVersion 不持久化；即使规范层
   读得通，控制器也可能出现重复/旧设备。必须实现 registry/cache 和
   升级矩阵。
4. **bridge 与 hostd 的写一致性**：两进程崩溃窗口和重连可能制造重复命令
   或“回执成功但无状态”。必须采用 requestId 幂等、revision、快照、
   不自动重试非幂等命令；这些需要故障注入，不是写文档就能证明。
5. **Factory certificate / production VID/PID**：没有正式证书链就不能
   交付认证/Apple 互操作，不应在量产固件保留 test DAC。认证周期是产品
   依赖，不是代码重构的一部分。
6. **网络与安全硬化**：IPv6、mDNS、BlueZ 权限、TLS 校验和共享凭据都
   有现场差异。先修链路需把“当前云服务证书是否合规”验证做完，不能
   用关闭校验回归。

### 11.2 需要在开发前确认的决定

1. **实际目标 OS/硬件**：仓库证据是 Linux ARM 主机。请确认是否确实如此；
   若生产目标不是 Linux，操作系统集成/OTA/BLE 章节要重写。
2. **是否允许双进程交付**：本方案推荐 hostd + bridge；若产品硬性要求
   单可执行文件，需要把它视为一次单独的 C++ 重写项目（接口契约仍可
   沿用），并重新评估资源/进度。
3. **Matter 控制器优先级和验收范围**：Apple Home 是首要目标，但 Google
   Home/Alexa/Home Assistant 是否都要首版支持，会决定 device type 选择
   （例如 `0x010F` 是否可接受）和测试矩阵。
4. **5.5 的产品取舍**：CT-only 的能力取舍、空调 Auto 单设定点规则、
   遥控器是否以虚拟 On/Off 动作设备暴露、群组字段缺失时如何展示。
   建议按文档的候选方案先做小范围实验，再冻结 profile。
5. **产品容量**：保证 149（基线）还是承诺 255（当前配置上限）？必须
   给出目标硬件内存/Flash 和验收方法。
6. **认证/工厂数据与是否保留旧 HomeKit 共存期**：影响 VID/PID/DAC、
   OTA、mDNS 和用户迁移。旧的 HomeKit 配对/自动化不能自动迁移，这一点
   需要被产品承认。

---

## 附录 A：关键证据索引

以下路径用于回查；文档相对路径均从本文件所在目录解析。

### HomeKit 基线

| 主题 | 源码 |
|---|---|
| 模块入口、真实启动依赖 | [`src/main.go`](../../dxh.homekit.core/src/main.go) |
| 配置来源和 hostconfig | [`src/config/config.go`](../../dxh.homekit.core/src/config/config.go) |
| 云登录、签名、token、选路接口 | [`src/internal/smarthome/apiservice`](../../dxh.homekit.core/src/internal/smarthome/apiservice) 目录、[`device.go`](../../dxh.homekit.core/src/internal/smarthome/apiservice/device.go) |
| RPS WebSocket | [`src/internal/smarthome/rpsservice/module.go`](../../dxh.homekit.core/src/internal/smarthome/rpsservice/module.go) |
| MQTT | [`src/internal/cloud/module.go`](../../dxh.homekit.core/src/internal/cloud/module.go) |
| LAN UDP 地址与包格式 | [`udp_service.go`](../../dxh.homekit.core/src/internal/lan/internal/udp/udp_service.go)、[`udp_package.go`](../../dxh.homekit.core/src/internal/lan/internal/udp/udp_package.go) |
| 设备目录/类型分派 | [`hapdevice.go`](../../dxh.homekit.core/src/internal/core/internal/hapdevice.go) |
| 群组类型/群组命令 | [`hapdeviceGroup.go`](../../dxh.homekit.core/src/internal/core/internal/hapdeviceGroup.go) |
| 状态更新与命令入口 | [`hapservice.go`](../../dxh.homekit.core/src/internal/core/internal/hapservice.go) |
| 事件总线（有界队列） | [`src/pkg/eventbus/base.go`](../../dxh.homekit.core/src/pkg/eventbus/base.go) |
| SQLite 模型 | [`hapdevice.go` 模型](../../dxh.homekit.core/src/pkg/database/model/hapdevice.go)、[`binding.go`](../../dxh.homekit.core/src/pkg/database/model/binding.go)、[`database.go`](../../dxh.homekit.core/src/pkg/database/database.go) |
| HAP PIN/存储/重置 | [`hapservice.go`](../../dxh.homekit.core/src/internal/core/internal/hapservice.go)、[`src/internal/webapi`](../../dxh.homekit.core/src/internal/webapi) |
| 原始 OTA 流程 | [`upgrade.go`](../../dxh.homekit.core/src/internal/ota/upgrade/upgrade.go) |

### 当前 Matter 工程

| 主题 | 源码/说明 |
|---|---|
| 组合根和启动发现 | [`src/app/BridgeApplication.cpp`](../src/app/BridgeApplication.cpp) |
| 接口限制 | [`src/adapters/IDeviceAdapter.h`](../src/adapters/IDeviceAdapter.h) |
| 三类 DeviceKind 和当前状态模型 | [`src/model/DeviceTypes.h`](../src/model/DeviceTypes.h) |
| 动态 endpoint 分配、当前 4 cluster 上限 | [`BridgeEndpointManager.cpp`](../src/bridge/BridgeEndpointManager.cpp)、[`BridgeEndpointManager.h`](../src/bridge/BridgeEndpointManager.h) |
| 当前 OnOff/温度/窗帘属性路径 | [`BridgedAttributeAccess.cpp`](../src/bridge/BridgedAttributeAccess.cpp)、[`BridgedDevice.cpp`](../src/bridge/BridgedDevice.cpp) |
| 稳定 ID 算法 | [`src/bridge/StableId.cpp`](../src/bridge/StableId.cpp) |
| 数据模型和 placeholder | [`zap/dxh-bridge.zap`](../zap/dxh-bridge.zap)、[`zap/dxh-bridge.matter`](../zap/dxh-bridge.matter) |
| 动态数量配置 | [`config/CHIPProjectAppConfigCommon.h`](../config/CHIPProjectAppConfigCommon.h)、[`zap/BUILD.gn`](../zap/BUILD.gn) |
| 当前生产配置阻塞 | [`config/env/prod/CHIPProjectAppConfig.h`](../config/env/prod/CHIPProjectAppConfig.h) |
| SDK 强制 cluster 示例 | [`WindowCovering.xml`（1.4.2）](../third_party/connectedhomeip/data_model/1.4.2/device_types/WindowCovering.xml)、[`WindowCovering.xml`（1.6）](../third_party/connectedhomeip/data_model/1.6/device_types/WindowCovering.xml) |
| 强制 feature / 数值约束 | [`LevelControl.xml`](../third_party/connectedhomeip/data_model/1.6/clusters/LevelControl.xml)、[`AirQuality.xml`](../third_party/connectedhomeip/data_model/1.6/clusters/AirQuality.xml)、[`FanControl.xml`](../third_party/connectedhomeip/data_model/1.6/clusters/FanControl.xml)、[`ConcentrationMeasurement.xml`](../third_party/connectedhomeip/data_model/1.6/clusters/ConcentrationMeasurement.xml) |
| 1.6.1 Root Groupcast 条件 | [`RootNodeDeviceType.xml`](../third_party/connectedhomeip/data_model/1.6.1/device_types/RootNodeDeviceType.xml) |
| SDK WindowCovering 命令路径 | [`WindowCoveringCluster.cpp`](../third_party/connectedhomeip/src/app/clusters/window-covering-server/WindowCoveringCluster.cpp) |
| 文档/代码偏差示例 | [`AGENTS.md`](../AGENTS.md) 中的旧 16 槽位段落、[`README.md`](../README.md) 的 Mock 设备清单 |

## 附录 B：术语

* **hostd**：`dxh-duwi-hostd`，保留迪惟云/局域网链路、SQLite、业务状态的 Go 进程。
* **bridge**：`dxh-matter-bridge`，现有 C++ Matter 工程的 Matter 前端。
* **Entity / 实体**：一个桥梁暴露的设备或群组；`kind=device|group`。
* **Profile**：与具体迪惟类型号解耦的规范能力集，例如
  `dimmable-color-temp-light.v1`；bridge 只用它选 endpoint 模板。
* **stableUid**：实体永久标识；Matter `UniqueID` 的稳定来源。
* **snapshot/revision/seq**：hostd 的完整目录和单调更新号；用于 IPC 去重/重对账。
* **HAP**：Apple HomeKit Accessory Protocol，原基线的对外协议；不再出现在新运行时。
* **DUWI 设备群组**：迪惟云上的独立群组对象；不是 Matter 的 Groups cluster 或 groupcast。
