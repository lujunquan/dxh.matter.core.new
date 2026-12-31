# 功能状态矩阵（按当前代码整理）

更新时间：2026-12-31。对照基线：`dxh.homekit.core`（Go + HomeKit HAP）。
本文件只记录当前代码状态；`src/` 的业务逻辑已基本覆盖 Go 基线的云/LAN/RPS/MQTT/命令/存储/OTA/日志，
Matter 层替代了 Go 的 HAP 服务。

## 1. 已完成（有宿主单测或代码路径验证）

| 领域 | 实现位置 | 状态 |
|---|---|---|
| 云 HTTP API | `src/duwi/CloudApi.*` | Login/Token 刷新/10005·10006 重试、设备与群组清单、遥控器 RemoteLearnInfo、设备/群组批量命令 |
| 设备/群组状态映射 | `src/host/DeviceStateMapper.*`、`src/model/ProfileTraits.h`、`src/model/*` | 38 个设备 type、14 个群组 type、27 个 profile、单位换算、部分状态合并；profile 元数据（名称/DeviceKind/group/必填状态/命令能力）由 `ProfileTraits` 单一来源派生 |
| SQLite StateStore | `src/host/StateStore.*`、`src/host/HostRuntime.*` | schema v1→v4 迁移+备份、t_entity/t_endpoint_publication/t_binding/t_setup_pin 持久化、事务/重开/恢复；`duwiSqliteConfig.path/schema` 按 Go 语义拼接并在启动时自动创建目录 |
| HostRuntime | `src/host/HostRuntime.*` | 云快照按身份（terminal+route / objectNo）对账、缺失本地记录删除、pending、RPS/LAN/MQTT 状态回填、binding 与 host_control_mode 持久化、网络探测、云/LAN 命令选路、群组逐主机下发 |
| RPS 通道 | `src/host/RpsClient.*` | LINK/BIND/KEEPALIVE、DeviceValue/DeviceGroupValue 解析与状态机 |
| MQTT 云通道 | `src/duwi/MqttClient.*`、`src/host/MqttCloudService.*` | 5 个订阅主题、DUWI AES 加解密、自动重连、system/terminal/device 命令处理与回执 |
| LAN UDP | `src/host/LanUdpService.*` | DUWI AES 加密帧、ACK/重传、设备/群组命令发送 |
| 命令构造 | `src/host/DeviceCommandBuilder.*` | 38 设备/14 群组 type 的语义命令 → DUWI 协议命令 |
| Matter 桥接 | `src/bridge/*` | 27 profile 的 BridgedDevice 实现、BridgedAttributeAccess code-driven cluster、动态 endpoint、Reachable/NodeLabel、命令分发 |
| 容量与身份 | `src/bridge/EndpointIdAllocator.*`、`EndpointPublicationJournal.*` | 255 动态 endpoint、endpointId 持久单调、UniqueID/stableUid、publication 恢复 |
| 组合根 | `src/app/HostBridge.*` | host worker 线程、HostRuntime↔MatterRuntime 接线、MQTT 触发云重同步、unbind/clear/reboot/OTA 副作用 |
| 本地管理 | `src/app/LocalAdminHttp.*`、`MatterAdmin.*` | 仅 loopback + bearer token；status/onboarding/commissioning window/fabrics/factory-reset |
| OTA | `src/platform/OtaManifest.*`、`OtaInstaller.*`、`OtaBootGate.*`、`OtaCloudUpdater.*` | manifest SHA-256/Ed25519 校验、staging、原子切换、启动确认/回滚、云 OTA 下载安装与进度上报 |
| 日志/电源 | `src/platform/Log*`、`LogUploader.*`、`HostPower.*` | `DXH_LOG_*` 统一入口 + `LogBootstrap`（stderr）、JSON 行文件日志/轮转、`ScopedTraceId` 传播、HTTP 上传、系统重启 |

## 2. 部分完成 / 未完成（相对 Go 基线的功能差距）

### 2.1 硬件与主机系统

| 项 | Go 基线行为 | C++ 现状 / 差距 |
|---|---|---|
| LED 状态灯 | `pkg/hardware` 写 `/sys/class/leds/rgb_*`：网络正常绿灯、网络异常黄灯、掉电全灭 | 未实现，没有任何 LED 控制 |
| 掉电检测与关机 | 读 `/dev/input/event3` 检测掉电并 `shutDownOS()`；硬件事件触发重启 | 未实现；`platform::HostPower` 只有 `RequestSystemReboot()`，无掉电检测、无关机 |
| 网络是否正常 | `pkg/hostsystem` 定期 HTTP 探测（baidu/duwi.com.cn 兜底），状态变化发 `NetWorkChangeEvent` | 有 `HostRuntimeOptions::networkProbe`（默认 `CloudApi::HealthCheck()`，20s/3s 周期），但不发网络变化事件，也不驱动硬件灯/LAN 重绑 |
| IP/MAC 变化 | 每 5s 检查本机 IP/MAC，变化发 `NetWorkIPChange`，重启 LAN、刷新硬件状态 | 无；`HostRuntime` 在 `Initialize()` 时快照非 loopback IP 集合，IP 变化后过滤集合过期，需重启进程 |
| 网络配置接口 | `pkg/network.GetIpAndMac()`、有线/无线模式识别 | 部分：`CollectHostIpAndMac()`、`HostStorageUsedPercent()` 已实现（用于 `report_host_info`/`query_info`），`network_mode` 固定上报 `wired` |
| 系统事件总线 | eventbus 订阅硬件/系统/网络事件 | 无独立 eventbus（设计上改为显式回调/队列），硬件类事件整体缺失 |

### 2.2 LAN UDP 完整业务

| 项 | Go 基线行为 | C++ 现状 / 差距 |
|---|---|---|
| 周期心跳/离线发现 | `heartBeatJob` 每 20s（网络异常时）广播心跳，维护 `HouseHostTerminalInfoMap`，处理心跳 ACK，支持 `ReloadHostListEvent` | 未驱动。`LanUdpService` 有 `SendHeartbeat/SendAck/SendJsonWithAck` API，但 `HostRuntime` 不发送周期心跳、不做主机发现、不维护对端主机表 |
| 群组 LAN 下发 | 按 `syncHostSequences` 逐主机发送 `device_group_cmd_down` 并等待 ACK | 已实现；但对端主机 IP 只能来自已收到的入站 LAN 帧 `DeviceID→sourceAddress`，冷启动/对端变化时可能无地址可发 |
| RemoteInfo（遥控器学习表） | `GetDevices` 对 `9-002` 拉取 RemoteLearnInfo 并用于 LAN 遥控命令键名转换 | `CloudApi` 已拉取并保存在 `Device::remoteInfos`，但 `HostRuntime` 未持久化、未用于 LAN 命令构造，按“RemoteInfo 为空”走云端键名字符串 |
| LAN 状态回填 | device/group 状态推送、心跳/忽略自身地址/deviceId 过滤 | 已实现 device 状态回填与过滤；群组状态无 LAN 路径（Go 基线也无独立群组 LAN 状态同步）；`auto`+网络正常时的入站 LAN 忽略逻辑已实现 |
| 网络变化重绑 | 监听 `NetWorkIPChange` 重启 UDP/重载主机列表 | 未实现 |

### 2.3 长连接与自愈

| 项 | Go 基线行为 | C++ 现状 / 差距 |
|---|---|---|
| RPS 自动重连 | 后台 10s 健康检查，未就绪且网络正常时自动重启客户端 | `RpsClient` 本身不重连；`HostRuntime` 只在 `SynchronizeOnce()` 里 `EnsureRpsStartedLocked()`，断开后无后台重连/退避 |
| 周期云重同步 | 启动及收到 `data_change_notice` 等事件时同步设备/群组 | 只有启动首次同步、失败每 30s 重试、MQTT `data_change_notice` 触发；没有周期性成功重同步 |
| MQTT 能力 | paho 客户端 | 自研 MQTT 3.1.1：仅明文 `mqtt://`/`tcp://`、QoS 0，无 TLS/QoS1-2/离线队列；自动重连与 5 主题重订阅已实现 |
| RPS/MQTT/LAN 线程模型 | Go 各服务独立 goroutine + eventbus | 单个 host worker 线程统一串行化，队列有界/无界需注意（LAN/RPS 入站队列只在内存，进程重启丢未处理事件） |
| 入站 ACK 回包 | Go 未自动回 ACK（`NewUDPReplyPackage` 无调用方） | 保持同样行为；`SendAck` 未被 HostRuntime 调用 |

### 2.4 持久化、配置与身份

| 项 | Go 基线行为 | C++ 现状 / 差距 |
|---|---|---|
| 数据库结构 | `t_hapdevice`/`t_hapdevicegroup`/`t_binding` | 新 schema（t_entity/t_endpoint_publication/t_binding/t_setup_pin）+ migration 备份；不再做旧 HomeKit 数据迁移；`RoomNo`、`RemoteInfo`、`CreateTime/UpdateTime` 未落入模型 |
| ConfigurationVersion | Go 无对应（HAP accessory 重建） | `BridgedDevice` 初始为 1；publication 持久化时固定写 1，结构变化（profile/type）递增与持久化未实现 |
| NodeLabel | Go 名称来自云端，无写覆盖 | BDBI NodeLabel 可写但仅内存生效：无本地覆盖持久化、无 32 字节 UTF-8 码点安全截断、云端名称变化清覆盖规则未实现 |
| SourceKey/stableUid | Go 用 HAP accessory/DeviceNo 稳定身份 | 新随机 `stableUid` + `SourceKey` 唯一约束已实现；无旧身份迁移（本项目全新部署不需要） |
| binding 持久化 | `t_binding` 存 hostSequence/ShortCode/HouseNo/LanSecretKey/HostControlMode 等 | 已实现 schema v4 `t_binding` 表与 upsert；旧 `PinNo` 不落库（Matter 不需要 HAP PIN） |
| 本地管理 HTTP 鉴权 | 无/仅 HAP PIN 路由 | 仅 loopback + bearer token（需 `DXH_ADMIN_TOKEN` + `systemConfig.httpServiceListenPort`）；无 rate limit/持久审计；token 泄漏等同管理口令 |

### 2.5 Matter 语义与命令

| 项 | 要求 / Go 对应 | C++ 现状 / 差距 |
|---|---|---|
| 命令返回语义 | Matter 命令成功只表示 host 接受；失败需返回非 Success；异步结果可区分 accepted/rejected/timeout/indeterminate | Matter write 在 `EnqueueCommand`/`SubmitCommand` 入队成功即返回 Success；云/LAN 的真实结果异步只打日志，不回传给控制器；`HostCommandStatus::kTimeout` 保留未实现，无 deadline/超时；无按实体 FIFO/合并/背压（仅全局有界队列，满时拒绝） |
| 失败与离线下发 | 不得乐观写 Current；失败保留旧状态；断线不丢实体 | 状态只在 host 快照/事件后更新，已实现；命令离线时按选路走 LAN/云，无重试队列；LAN/云失败只记录结果 |
| 群组 | 群组是独立实体，命令发群组 API/LAN 群组命令，不从成员聚合 | 已实现；只发布 `model::IsGroupProfile`（`ProfileTraits` 表）的 11 个 profile（覆盖 Go 14 个 group type）；`RGBCWSegment`/未知 group 类型按 unsupported 跳过；无 Matter groupcast |
| 设备类型/模板 | 38 device type → Matter 设备类型/集群 | 27 profile、27 个 `BridgedDevice` 子类已实现并有 mapping 单测；部分语义债/认证债（如 C-01/C-02 的 ColorControl CT-only/HS 额外 server cluster、遥控器虚拟动作、CO2→AirQuality 推导）未经过真实控制器/认证验证 |
| Reachable / 未知值 | host 不可用/offline → false；缺失不伪造 0/false；强制字段未知不发布 | `MatterRuntime` 已按 availability/online 计算 Reachable，缺失不覆盖、不可发布状态不建 endpoint；nullable/未知字段在部分集群的语义未逐一控制器验证 |
| 订阅/属性上报 | 状态变化触发 AttributeChange 上报 | code-driven cluster 的 `MatterReportingAttributeChangeCallback` 已接；真实控制器订阅路径未验收（INT-03/CAP-04） |
| 本地 factory reset | 整机恢复需清配对/状态/绑定 | `/matter/factory-reset` 只清 Matter SDK fabric/config；不清 Host SQLite 实体/发布记录/Cloud binding。完整清理由 MQTT `terminal_unbind/terminal_clear` 触发；`device_clear` 只解绑 Matter 控制器（fabric reset），保留云同步数据 |
| commissioning / 配网 | Matter 标准配网；BLE 或 on-network | Linux 示例默认 on-network QR/manual code；BLE 当前环境无适配（`BLE adapter unavailable`）；无生产 factory data/PAI/DAC；无 multi-fabric/ACL/factory-reset 的控制器实测 |

### 2.6 运维（日志/OTA/设置）

| 项 | Go 基线行为 | C++ 现状 / 差距 |
|---|---|---|
| 日志与上传 | lumberjack 轮转 + HTTP multipart 上传 | `Logger`/`LogUploader` 已实现 host 单测；自有代码统一 `DXH_LOG_*`（SDK `ChipLog` 经重定向汇入）、关键路径（store/cloud/rps/lan/ota/admin-http）已补日志、`traceId` 已接入 MQTT/host tick/OTA；真实服务器联调/权限/轮转长期运行未验证；配置里 `secretKey` 等敏感性由 config 管理 |
| OTA 升级 | 下载 zip → 解压 → 覆盖二进制 → 重启，MQTT 报进度 | 已实现 manifest SHA-256/Ed25519 校验、staging、原子切换、启动确认/回滚、云 OTA 下载/ZIP/安装/MQTT 进度；缺：生产 pinned 公钥（默认只能 hash-only）、anti-downgrade、systemd 重启脚本/unit、失败回滚的进程级实测 |
| 配置与密钥 | 配置文件明文/加密字段，启动读取 | 本地 `config/hostconfig.yaml` + `config/appconfig.yaml` 已放置且可被 `HostConfig`/`AppConfig` 成功解析（2026-12-30 验证：环境 Develop、httpServiceListenPort 10001、sqlite `db/`+`duwi.db`）；两文件被 `.gitignore` 忽略，当前权限 `0644`，生产建议 `0600`；prod 编译期 VID/PID 仍为 `0x0000` 占位并被 `#error` 拦截，未提供真实 VID/PID、DAC/PAI/factory data |
| HostBridge 真实路径 | Go 架构服务常驻 | 需要配置加载成功才启动；配置加载失败时 fail fast（退出码 1，不建 SQLite/不连云）；日志/HTTP 线程模型已实现，但缺 systemd 守护/自启动 |

## 3. 部署与验收尚未完成

- **状态口径**：`scripts/test.sh` / `tests/run_host_tests.sh` 只验证 SDK-free 宿主层；Matter SDK 构建（本机缺 `third_party/perfetto` 子模块）与真机运行未纳入本次宿主测试。
- **控制器验收**：chip-tool 配网/读 PartsList/读写/订阅、Apple Home 配网与控制矩阵、Google/Alexa/HA 支持范围均未验证（无 controller 证据）。
- **容量验收**：`run_matter_capacity_integration.sh` 仅 in-process provider 255 证据；缺控制器 255 全量读写/订阅、ARM 启动时间/RSS/CPU/Flash 写放大/24–72h 长稳。
- **真机与系统**：无 Linux ARM 构建/运行证据；无 systemd 单元/掉电恢复/看门狗；无硬件 LED/掉电检测/物理按键；真机网络 mDNS/IPv6/多网卡环境未验收。
- **生产配置**：prod VID/PID 与 DAC/PAI/factory data 未就绪（prod 配置 `#error` 阻断构建）；OTA 无生产签名公钥与防降级；本地配置文件未提交（含真实设备序列号/密钥，属于部署输入）且权限需加固。
- **部署前置**：`config/hostconfig.yaml` 与 `config/appconfig.yaml` 已放入并可解析；`duwiSqliteConfig.path/schema` 已按 Go 语义拼接并自动创建目录（当前配置会落到 `db/duwi.db`）。MQTT broker/RPS/云 API/日志上传的真实联调与网络异常场景仍未验证。
