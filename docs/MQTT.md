# MQTT 云通道

本工程 MQTT 通道移植自 Go 基线 `dxh.homekit.core` 的：

- `src/internal/cloud/module.go`（连接、凭据、自动重连、订阅、10s 健康检查）
- `src/internal/cloud/internal/subscribe_handler.go`（订阅主题 → 解密 → 分发）
- `src/internal/cloud/internal/publish_handler.go`（JSON → 加密 → 六个发布通道）
- `src/internal/core/command_handler.go`（接收指令的语义与回执）

实现位于 `src/duwi/MqttClient.*`（MQTT 3.1.1 客户端，已有）+
`src/host/MqttCloudService.*`（连接/订阅/加解密/发布服务）+
`src/host/HostRuntime.*`（消息队列、命令处理、回执与动作请求）。

## 1. 配置与启动

配置来自两份文件（`MakeHostRuntimeOptions()` 映射）：

| 来源 | 字段 | 用途 |
|---|---|---|
| `hostconfig.yaml` | `k2` | `hostSequence`：DUWI clientId/username/订阅主题/命令 sequence 匹配 |
| `hostconfig.yaml` | `k3`（解密后） | `secretKeyHex`：AES key（hex），用于 MQTT 密码与 payload 加解密 |
| `hostconfig.yaml` | `k4` | `productModel`：主题前缀 |
| `appconfig.yaml` | `duwiMqttBrokerConfig.host` / `port` | broker 地址；`mqtt://`、`tcp://` 前缀会被剥离（`NormalizeMqttBroker()`），嵌入的 `:port` 优先于 `port` 字段 |
| `appconfig.yaml` | `duwiMqttBrokerConfig.port` | 默认 1883 |

- 只支持明文 `mqtt://` / `tcp://`（与 Go `AddBroker(host+":"+port)` 一致）；`mqtts://` / `ssl://` 会被拒绝（`MqttClient` 无 TLS）。
- `HostRuntime::Initialize()` 成功后即启动（不依赖 HTTP 登录，与 Go cloud service 一致）；失败不阻塞 HostRuntime 就绪，原因在 `MqttLastError()` / `GET /api/status` 的 `host.mqtt.lastError`。
- `HostRuntime::Stop()` 停止并 join MQTT worker，清空未处理队列。
- `duwiMqttBrokerConfig` 缺失、`host` 非法或 `k2/k3/k4` 为空时 MQTT 通道禁用；HostBridge 在启动日志中记录原因（`DXH_LOG_WARN/ERROR`）。

凭据（`MqttClient` DUWI 模式，每次重连重算）：

- clientId = `duwi_host_<hostSequence>_<unixMillis>`
- username = `duwi_host_0_<hostSequence>`
- password = AES-CBC/PKCS#7(clientId, key=HexDecode(secretKeyHex), IV=MD5(key))，大写 hex

连接参数沿用 Go：CleanSession=1、KeepAlive=20s、PingTimeout=120s、自动重连 5s→60s 退避。

## 2. 订阅与入站

自动订阅 5 个主题（QoS 0，每次 CONNACK 后由 `MqttClient` 重新订阅）：

| subscribe 主题 | `MqttCloudTopic` | 对应发布通道 |
|---|---|---|
| `sys/{model}/{seq}/general/service/send` | `kSystemService` | `sys/.../general/service/post` |
| `terminal/{model}/{seq}/thing/property/set` | `kTerminalProperty` | `terminal/.../thing/property/post` |
| `terminal/{model}/{seq}/thing/service/operate` | `kTerminalService` | `terminal/.../thing/service/operate_reply` |
| `device/{model}/{seq}/thing/property/set` | `kDeviceProperty` | `device/.../thing/property/post` |
| `device/{model}/{seq}/thing/service/operate` | `kDeviceService` | `device/.../thing/service/operate_reply` |

入站处理（`MqttCloudService::HandleMessage`，MQTT worker 线程）：

1. 主题不在上表 → `unknownTopics++`，日志 Warn，丢弃；
2. payload 为空 → `emptyPayloads++`（Go: "the message is empty and cannot be parsed"），丢弃；
3. `DuwiAesDecrypt(payload, secretKeyHex)`（key=HexDecode，IV=MD5(key)，AES-CBC/PKCS#7）失败 → `decryptFailures++`，日志 Error，丢弃；
4. 成功 → `MqttCloudMessage{topic, topicName, plaintext}` → sink 只做有界队列入队（`HostRuntimeOptions::maxQueuedMqttEvents`，默认 256；满了丢弃并计数 `DroppedMqttEventCount()`）；
5. Host 线程 `DrainMqttEvents()`（HostBridge `PollHostOnce()` 每 200ms 调用）取出并处理；`ApplyMqttMessage()` 是同语义同步注入缝（测试用）。

已订阅未全部收到 SUBACK 且连接仍在时，`DrainMqttEvents()` 会调用 `MqttCloudService::Tick()`：
按 `subscribeRetryInterval`（默认 10s，对应 Go 健康检查周期）重新发送 5 个 SUBSCRIBE。

## 3. 命令处理（对应 Go `src/internal/core/command_handler.go`）

消息体为 DuwiCommand JSON：`{traceId, version, type, data}`；`data` 必须是对象。解析/形状错误计入 `malformed` 并带 warning，不会崩溃或回包。

### SystemService（`data` 下的字段独立处理）

| 字段 | 匹配条件 | 回执（`sys.reply`，新 traceId） | 动作 |
|---|---|---|---|
| `terminal_unbind` | `sequence` 非空且等于 hostSequence | `terminal_unbind{sequence, resultCode}` 0000/9999 | 成功置 `terminalUnbindRequested` |
| `terminal_clear` | 同上 | `terminal_clear{...}` 0000/9999 | 成功置 `terminalUnbindRequested` |
| `terminal_reboot` | `sequence == hostSequence` | `terminal_reboot{...}` 0000/9999 | 成功置 `rebootRequested` |
| `ota_upgrade` | 数组首项 `sequence[0] == hostSequence` | `ota_upgrade{...}` 0000/9999，**traceId 沿用入站值**（Go 行为） | 成功记录 `otaUpgradeVersion/Url` |
| `account_bind` | 字段存在且非 null | 发布 `terminal.host` property 主机信息（`report_host_info`） | 上报 mac/network_mode=wired/use_storage_percent/lan_ip/host_control_mode |
| `terminal_data_up` / `terminal_search` | 字段存在 | 无 | 仅计 `ignored`（Go 也不处理） |

回执 `sequence` 一律填 hostSequence（Go 行为）。

### TerminalProperty（`sequence == hostSequence`）

- `property.host_control_mode` 为 `auto` 或 `lan`：更新内存 `HostControlMode()`，并在 `terminal.host` property 回显；
- 其它值/缺字段/sequence 不符：忽略（不计回执）。

### TerminalService（`sequence == hostSequence`）

- `service.device_clear.route == 1`：回执 `terminal.host` service `device_clear{route:1, resultCode:"0000"}`，置 `deviceClearRequested`；
- `service.query_info.params` 含 `"use_storage_percent"`：回执 `query_info{use_storage_percent:<0..100>, resultCode:"0000"}`（`std::filesystem::space("/")`，与 Go `disk.Usage("/")` 的 used percent 取整一致）；
- `device_group_cmd_down`：仅计 `ignored`（Go core handler 未处理）。

### DeviceService（`sequence == hostSequence && route == 1`）

- `service.data_change_notice` 非 null：回执 `device.protocol`（`device/.../thing/service/operate_reply`）`data_change_notice{resultCode:"0000"}`，置 `resyncRequested`；
- HostBridge 收到 `resyncRequested` 后调用 `SynchronizeOnce()` 并把新快照投递到 Matter（等价 Go `syncHapDeviceList()` 重载设备列表）。

### DeviceProperty

Go 基线未订阅 core handler，本实现也忽略（计 `ignored` + warning）。

## 4. 出站

- `MqttCloudService::PublishCommand(channel, JsonValue)`：`Serialize()` → `DuwiAesEncrypt`（同一 secretKeyHex）→ `MqttClient::PublishDuwi(channel)`，QoS 0；
- HostRuntime 内部所有回执/主机信息上报走此接口；`HostRuntime::PublishMqttCommand(channel, JsonValue)` 对外暴露，供后续 OTA 事件等使用；
- 发布失败计数 `repliesFailed` / `publishFailures`，错误文本进 `LastError()`，不含 secretKey。

## 5. 状态与诊断

- `GET /api/status` → `host.mqtt`：`started`、`running`、`connected`、`subscribed`、`broker`、`pendingEvents`、`droppedEvents`、`lastError`；`host.hostControlMode`：`auto`/`lan`；
- `HostRuntime::MqttServiceStats()`：`received`、`decrypted`、`decryptFailures`、`emptyPayloads`、`unknownTopics`、`publishFailures`、`subscribeFailures`、`resubscribeAttempts`；
- 连接/断开/订阅/解密失败/重试日志走 `platform/Log.h`（`./logs/log.log` 与控制台，见 `docs/LOGGING.md`）。

## 6. 副作用接线（已实现）

`t_binding` 表（StateStore schema v4）保存 `hostSequence/shortCode/houseNo/lanSecretKey/hostControlMode/create_time/update_time`：

- `Initialize()` 按 hostSequence 加载 t_binding：恢复 `host_control_mode` 与 LAN secret（持久 LAN secret 让 LAN UDP 监听在无需云登录时也可启动）；
- 每次 `HostLogin()` 成功把 session 的 houseNo/lanSecretKey + `HostConfig.shortCode` + 当前控制模式 upsert 进 t_binding；
- `terminal property host_control_mode` 校验 `auto|lan` 后通过 `UpdateBindingHostControlMode()` 持久化；
- t_entity 表新增 `host_sequence`（设备所属主机）与 `sync_host_sequences`（群组同步主机列表，逗号分隔），用于 LAN 命令目标。

命令副作用（`HostBridge::PollHostOnce()` 消费 `HostRuntimeMqttResult` 动作标记）：

| 命令 | 实际动作 |
|---|---|
| `terminal_unbind` / `terminal_clear`（sequence 匹配） | `HostRuntime::ClearHostEntities(true)`：删除 StateStore 全部 t_entity / t_endpoint_publication / t_binding，清空并推进 `EntityCatalog` revision；`HostBridge` 投递空快照（MatterRuntime 移除全部 endpoint）、重置 `EndpointIdAllocator`、调用 `MatterAdmin::FactoryReset()` 清空 Matter fabrics，并在 fabric 数归零后自动重新打开 basic 配网窗口；控制模式回到 `auto`。失败只日志，不假装成功 |
| `device_clear`（route=1） | **仅解绑 Matter 控制器**（Apple Home / Google Home 等）：调用 `MatterAdmin::FactoryReset()` 清空 fabric/ACL，并在 fabric 数归零后自动重新打开 basic 配网窗口；**不清理**云同步的 t_entity/t_endpoint_publication/t_binding，已发布的 endpoint 与 endpointId 全部保留，重新配网后控制器立即可见同一批设备。云端解绑主机请用 `terminal_unbind`/`terminal_clear` |
| `terminal_reboot`（sequence 匹配） | `platform::RequestSystemReboot()`：Linux 执行 `sync()` + `reboot(RB_AUTOBOOT)`（需 CAP_SYS_BOOT）；非 Linux 返回失败并日志 |
| `ota_upgrade`（sequence[0] 匹配） | `HostBridge` 启动后台线程执行 `platform::DownloadAndInstallOtaPackage()`：HTTP(S) 下载 → ZIP 解包（stored/deflate，按 basename 匹配 `dxh-matter-bridge`，可选 `manifest.txt`，版本必须与命令一致）或裸镜像回退 → 生成/解析 manifest（默认 hash-only 信任策略）→ `OtaInstaller::Stage/Activate`；进度通过 `terminal.host` `event.ota_process` 在 TerminalEvent 通道上报（10/50/80/100，失败 -1）；成功后延迟 2 s 请求 Matter event loop 退出，由 systemd 从 `<DXH_OTA_ROOT>/current` 重启（需配置 `DXH_OTA_ROOT`，未配置则失败上报 -1） |
| `account_bind` → `report_host_info` | 上报 `mac`、`version`（`$DXH_VERSION` → 编译宏 `DXH_HOST_VERSION` → `"dev"`）、`network_mode=wired`、`use_storage_percent`、`lan_ip`、`host_control_mode` |

控制模式选路（`HostRuntime`）：

- 网络状态：`HostRuntimeOptions::networkProbe` 在独立线程按 20 s（正常）/3 s（异常）周期探测（可注入；默认可由 `CloudApi::HealthCheck()` 实现：GET `duwiApiConfig.healthCheckUrl` + `appkey` 头，JSON `code == "10000"`）；`SetNetworkNormal()` / `IsNetworkNormal()` 为线程安全接缝；
- RPS 状态：`host_control_mode == "lan"` 时忽略 DeviceValue/DeviceGroupValue（计 `skippedByControlMode`）；
- LAN 状态：`host_control_mode == "auto"` 且网络正常时忽略入站 LAN 设备命令（Go `updateHapDeviceStatusByDuwiLan`）；`lan` 模式始终接受，`auto` + 离线接受；
- 命令路由：`HostCommandRoute kCloud/kLan`（`HostCommandResult::route`）。`auto`+网络正常 → `CloudApi` HTTP；`auto`+离线或 `lan` → LAN UDP：设备命令按 `sourceTypeNo` 前缀生成 `device.power/light/curtain/hvac/switch_panel/security_sensor/video/remote` DuwiCommand，`remote_execute` 走 service，其余 code/value 合并成 property；群组命令按 `syncHostSequences` 对每个在线主机生成 `terminal.host` `service.device_group_cmd_down{group_no, property:[commands]}` 并用 `SendJsonWithAck`；目标主机 IP 来自 LAN 入站帧 DeviceID→sourceAddress 映射，端口固定 `kLanUdpPort`(54283)，与 Go `SendUDPPackage` 一致；离线/无地址主机跳过，全部失败返回 `kRejected`，部分成功返回 `kIndeterminate`；
- 已知边界：装置 RemoteInfo（遥控器学习表）未持久化，LAN 遥控命令按 Go “RemoteInfo 为空”路径发送 `remote_execute` 云端键名字符串；未做独立外网连通性探测（只探测 `healthCheckUrl`）。

## 7. 测试

- `tests/test_mqtt_cloud_service.cpp`（117 checks）：broker URL 规范化、DUWI AES、配置映射、回环 broker 下的凭据连接/5 订阅/入站解密/各类丢弃/出站加密/断线重连/SUBACK 失败后 `Tick()` 重订阅；
- `tests/test_host_runtime_mqtt.cpp`（249 checks）：`HostRuntime::Initialize()` 启动 MQTT、经回环 broker 走完整 `加密 PUBLISH → 解密 → 队列 → DrainMqttEvents → 回执加密 PUBLISH` 链路，覆盖上表所有 System/Terminal/Device 命令分支、队列上限丢弃、MQTT 禁用与错误凭据场景；
- `tests/test_host_runtime_control.cpp`（109 checks）：binding 登录写入/控制模式持久化与重启恢复、`ClearHostEntities`（两种 clearBinding）、网络监视器、RPS/LAN 选路 gate、LAN UDP 设备命令加密帧与参数、`host_control_mode` 持久化；
- `tests/test_ota_cloud.cpp`（34 checks）：裸镜像/ZIP stored+deflate 安装、manifest 版本校验、CRC/缺项/HTTP/大小/根目录错误、进度回调、重启 hook；
- 接入 `tests/run_host_tests.sh`（第 26、27、30、31 步）。

## 8. 日志与 traceId

- `MqttCloudService` 使用 `DXH_LOG_*`（前缀 `mqtt:`）记录启动/连接/断开/订阅/解密失败/
  发布失败等；`HostRuntime` 在 `ApplyMqttMessageStateLocked` 解析入站命令后为当前线程设置
  `ScopedTraceId("mqtt:" + traceId)`，该处理路径上的日志 `traceId` 字段与该消息一致；
- host worker tick 的日志带 `hostd:<递增序号>` traceId（见 [LOGGING.md](LOGGING.md) §6.3）；
- 配置加载失败等 Logger 安装前错误以 `[bootstrap]` 行写 stderr。
