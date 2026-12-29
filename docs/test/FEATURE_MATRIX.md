# v2 功能—验收追踪矩阵

- 版本：2026-12-23（第 1 轮基线 + 并发领域模型首批）
- 仓库 HEAD：`f090a60624ff871aad03f39c08da14cfc25ac7ae`；工作树包含本轮之前/期间他人新增的
  `src/model/EntityTypes.*`、`src/model/UnitConversions.*`、`src/model/ProfileValidation.*`、
  `src/bridge/EndpointIdAllocator.*`、`src/host/EntityCatalog.*`、`src/host/EventQueue.*`
  与 `tests/test_domain.cpp`、`tests/test_catalog.cpp`、`tests/test_event_queue.cpp`、
  `tests/test_v2_regressions.cpp`、`tests/test_host_config.cpp`、
  `tests/test_host_config_security.cpp`、`tests/test_net_transport.cpp`。22:26–29 出现
  `src/duwi/*` 协议原语与 `tests/test_duwi_protocol.cpp`；已接入 `tests/run_host_tests.sh` [4/26]
  （自动探测 OpenSSL），**913 checks, 0 failure**（`scripts/test.sh` 未接入）。22:37–38 出现
  `src/platform/HostConfig.*` 与 HostConfig 测试（32 + 69 checks，已接入 [5/26]/[6/26]）。
  22:44–56 出现 `src/duwi/{NetError,Url,HttpClient,WebSocketClient,NetInternal}.*` 与
  `tests/test_net_transport.cpp`（689 checks，[7/26]）。22:59–23:01 出现 `src/host/StateStore.*`
  与 `tests/test_state_store.cpp`（837 checks，[8/26]，真实临时 SQLite）。23:07 出现
  `src/platform/SecureRandom.*` 与 `tests/test_secure_random.cpp`（2306 checks，[9/26]）。
  23:09–23:11 出现 `src/duwi/{CloudApi,JsonValue}.*` 与 `tests/test_cloud_api.cpp`
  （741 checks，[10/26]；`docs/test/CLOUD_API_DIFFERENCES.md` 登记 5 项有意差异）。
  23:21–23:22 出现 `src/host/DeviceStateMapper.*` 与 `tests/test_state_mapper.cpp`
  （1293 checks，[11/26]；`docs/test/STATE_MAPPER_DIFFERENCES.md` 登记 7 项有意差异）。
  23:22–23:23 出现 `src/platform/AppConfig.*` 与 `tests/test_app_config.cpp`（460 checks，[12/26]）。
  23:20–23:26 matter-capacity 预工作：`BridgeEndpointManager.*`/`BridgedDevice.*`/`BridgeApplication.cpp`、
  `EndpointPublicationJournal.*`、`tests/test_matter_capacity.cpp`（348 checks，[13/26]）。
  23:37–23:38 出现 `src/host/HostRuntime.*` 与 `tests/test_host_runtime.cpp`（460 checks，[14/26]；仅 phase 1 同步云快照）。
  23:51 出现 `src/host/RpsClient.*` 与 `tests/test_rps_client.cpp`（352 checks，[15/26]）。
  00:00 出现 `src/duwi/{MqttClient,MqttCodec}.*` 与 `tests/test_mqtt_client.cpp`（749 checks，[16/26]）。
  00:01–00:02 `HostRuntime` 增加 RpsClient 源码接线（`HostRuntimeOptions::rps`、`ApplyRpsEvent`/`DrainRpsEvents`）。
  00:06–00:07 `tests/test_host_runtime_rps.cpp`（297 checks，[17/26]）补齐 HostRuntime RPS 状态回填断言。
  00:16 出现 `src/host/LanUdpService.*` 与 `tests/test_lan_udp_service.cpp`（571 checks / 17 test functions，[18/26]）。
  00:26–00:27 出现 `tests/test_host_runtime_lan.cpp`（248 checks，[19/26]；HostRuntime phase 3 LAN 状态回填）。
  00:30 出现 `src/host/DeviceCommandBuilder.*` 与 `tests/test_command_builder.cpp`（4614 checks，[20/26]）。
  00:41–00:42 出现 `tests/test_host_runtime_commands.cpp`（6 test functions / 221 checks，[21/26]；HostRuntime phase 4 command submission）。
  00:54–00:55 出现 `src/bridge/MatterRuntime.{h,cpp}`/`MatterRuntimeMapping.h` 与
  `tests/test_matter_runtime_mapping.cpp` + `tests/run_matter_runtime_mapping_test.sh`（3368 checks，[22/26]；第五波后 27/27 profile mapping）。
  07:40–07:52 Matter profile 第五波 FINAL：WindowOpener / WindowCoveringBinary / RemoteSwitch / RemoteLight / RemoteWindow / MultiParameterSensor / OnOffGroup + group records；mapping 3368；证据 `out/profiles-evidence/SUMMARY-wave5.md`。
  01:34–01:39 Matter profile 第一波：Switch→0x010F、Outlet→0x010A、DimmableLight→0x0101+LevelControl、
  WindowCovering tilt→4-003/4-004（0x0202；ZAP generate.py 重生成 .matter）；mapping 78→703；
  证据 `out/profiles-evidence/SUMMARY.md`。
  01:52–01:54 Matter profile 第二波：C-01 CT-only、3-003 Dimmable CT、C-02 Color（ColorControl 26 attrs/19 commands；
  ZAP generate.py 重生成 .matter）；mapping 703→3198；证据 `out/profiles-evidence/SUMMARY-wave2.md`。
  02:08–02:16 Matter profile 第三波：Thermostat 5-001 (C-03/C-09)、Heater 5-002、Ventilation 5-003 (C-04 FanControl)；
  ZAP 加 Thermostat/FanControl 并重生成；mapping 3198→3368；证据 `out/profiles-evidence/SUMMARY-wave3.md`。
  01:14–01:22 组合根 phase 1：新增 `src/app/HostBridge.*`，修改 `BridgeApplication` 配置可用即真实 path 否则 legacy mock；
  HostRuntime 新增 endpointPublication 三个持久化方法，`src/app/BUILD.gn` 接 v2 源 + SQLite/BoringSSL TLS；新增
  `tests/test_endpoint_publication_recovery.cpp` + `tests/run_endpoint_publication_recovery_test.sh`（62 checks，[23/26]）。
- 设计要求：`docs/DESIGN.md`（v2，唯一当前架构/口径）。
- 历史证据与映射：`docs/DESIGN_V1_TWO_PROCESS.md`（v1）；其 §1 基线事实与 §5.2/§5.4 映射仍被 v2 §1.1 沿用。
- 基线证据根：`/Volumes/work/Program/dxh.homekit.core`（`8ff93f3`）。下文 `HK/` = 该根，`src/...` 均为相对该根。
- 本轮实测原件：`docs/test/BASELINE_TEST_REPORT.md` + `docs/test/logs/`。

## 0. 状态记号与使用约定

| 记号 | 含义 |
|---|---|
| `PASS-HOST` | 本轮在本机跑过的宿主测试通过（仅证明这一层的断言） |
| `PARTIAL-MODEL` | 仅 SDK 无关的领域模型/换算/分配器有实现且单元测试通过；Matter endpoint、HostRuntime 接入缺失 |
| `PARTIAL` | 存在可运行实现但只是要求的简化子集（例如旧骨架的 3 个 DeviceKind） |
| `MISSING` | 当前工作树没有该能力的实现 |
| `BLOCKED` | 有实现或条件但本轮环境无法验证（Linux ARM、chip-tool、Apple Home、255 压力） |

**任何 `PASS-HOST` / `PARTIAL-MODEL` 都不等于 v2 验收通过。** v2 的 Gate 1–5 当前都没有通过证据。
“测试方法”列中的 `E-ID` 是待加入的自动化用例；`tests/test_domain.cpp::TestXxx` 是本轮已经存在的用例。
通用模板测试 `T-TEMPLATE` 指对每个 endpoint 模板执行：Descriptor DeviceTypeList（应用 device type 与
Bridged Node `0x0013` 成对、revision 来自锁定的 data_model 目录）→ ServerList/FeatureMap 对照强制/可选表
→ BDBI 与 UniqueID → 每个属性的 Read/Subscribe、每个命令的 Invoke、失败路径返回非 Success。

**整体状态**：`src/host` 现有 `EntityCatalog`、`EventQueue`（有界 4096，F-11 已修）、`StateStore`
（SQLite schema v2，837 checks）、`DeviceStateMapper`（1293 checks）、`HostRuntime` phase 1（460 checks，
只做同步云快照）+ phase 2 RPS 状态回填（297 checks，§7.11）+ phase 3 LAN 状态回填（248 checks，§7.13）+ phase 4 commands 提交（221 checks，§7.15）；`src/duwi` 协议原语（913）、网络传输层（689）、CloudApi（741）、
`src/platform/HostConfig`（32+69）、`SecureRandom`（2306）、`AppConfig`（460）已有宿主测试；
`BridgeEndpointManager` capacity pre-work（§7.7）也已接。HostRuntime phase 1 已把 CloudApi→StateMapper→EntityCatalog→StateStore 串起来；`RpsClient`
（352 checks）、`MqttClient`（749 checks）、`LanUdpService`（571 checks）已有；HostRuntime phase 2 RPS 297 checks 已测（§7.11）；HostRuntime phase 3 LAN 248 checks 已测（§7.13）。
`DeviceCommandBuilder` 4614 checks 已有；HostRuntime phase 4 commands 221 checks 已接（§7.15）。MatterRuntime phase 1 第五波后 27/27-profile SDK-free mapping 3368 checks（§7.16/§7.18/§7.19/§7.20/§7.21/§7.24）；OPS local admin 472 checks（§7.22）；OTA 1888 checks（§7.23）；**组合根 phase 1 已接（§7.17：HostBridge、配置真实 path、endpointPublication 恢复先于 ApplySnapshot）**。
**MQTT/LAN/UDP 高层、commands 超时/取消/幂等/控制模式/LAN/MQTT 命令、后台事件循环、Matter 全量接线（27 profile 等）、旧库 migration、candidateRemoved 保护、有界 outbox 未做**（§7.8/§7.9/§7.10/§7.12/§7.14/§7.15/§7.16/§7.17）。

---

## 1. C-01 … C-13 冲突项（v2 §3.2）

| ID | 基线证据（HK/…） | v2 要求（判定） | 测试方法与必含断言 | 当前状态 |
|---|---|---|---|---|
| C-01 | `src/internal/core/internal/hapdevice_ColoredTemperatureLight.go:12`、`…Group.go:12`（只有 On + 色温，无亮度） | On/Off Light `0x0100` + ColorControl CT-only 额外 server；**不加 LevelControl**、不伪造亮度；额外 cluster 是认证债 | E-C01：T-TEMPLATE；ServerList 含 ColorControl、**不含 LevelControl**；FeatureMap 只声明 CT；Write ColorTemperatureMireds → 只发一次 `color_temp`；读不到 Brightness；记录 TC extra cluster 债 + Apple Home 是否显示 CT | `PARTIAL-MODEL`：`kColorTemperatureOnlyLight` 映射有单测；无模板/无回归 |
| C-02 | `hapdevice_ColoredLight.go:10`（3-004..006 仅 HS/Brightness）、`hapdevice_ColoredLightGroup.go:11` | Dimmable Light `0x0101` + ColorControl HS+XY 额外 server；**不声明 CT**、不发送 CT 命令 | E-C02：模板同 C-01；FeatureMap 为 HS+XY（无 CT）；Hue/Saturation Write 往返；不产生 `color_temp` 命令；Apple Home 实测 UI | `PARTIAL-MODEL`：`kColorLight` 映射有单测 |
| C-03 | `hapdevice_Thermostat.go:11`、`…:35-120`（`ac_mode`、单一 `ac_set_temp`、`ac_real_temp`；Auto 单设定点） | Thermostat 暴露 HEAT+COOL+AUTO；`MinSetpointDeadBand` 显式 0 **且持久化**（1.6.1 默认 20）；`OccupiedHeatingSetpoint == OccupiedCoolingSetpoint` 始终同步；任一写入或 `SetpointRaiseLower` 更新两者且**只发一次** `ac_set_temp` | E-C03：读死区=0；write heat/cool setpoint、SetpointRaiseLower 各 1 次→两个 attr 相等且 command sink 恰 1 条 `ac_set_temp`；`heating + deadband <= cooling`；重启后死区仍 0；Auto 下 heat+cool feature 已声明 | `MISSING`（仅 `kThermostat` profile 映射） |
| C-04 | `hapdevice_VentilationSystem.go:11,26,62,75,94`（`fa_switch`/`fa_work_mode` auto/manual） | Air Purifier `0x002D`；FanControl 的 FanMode/FanModeSequence/PercentSetting/PercentCurrent 全实现；Sequence=`OffHighAuto`；Off→OnOff false/FanMode Off/PercentSetting 0；on+manual→true/High/100；on+auto→true/Auto/**PercentSetting=null**；PercentCurrent 仅 0/100；`fa_switch`/`fa_work_mode` 反向写也按此映射 | E-C04：三态组合逐项查属性值；`PercentSetting` 可为 null；写 FanMode/Percent/OnOff → host sink 恰产生对应 `fa_*`；读特征位含 AUT；不得宣称低/中档；Apple Home 对 Sequence 的显示留证 | `PARTIAL-MODEL`（`kVentilation` 映射）；无 FanControl |
| C-05 | `hapdevice_RemoteSwitch.go:24-60`、`hapdevice_RemoteLight.go:24-60`（On→`custom_key1`，Off→`custom_key2`，写后本地 `SetValue`） | RemoteSwitch→`0x010F`，RemoteLight→`0x0100` 虚拟动作 endpoint；On 永远发 `custom_key1`，Off 永远 `custom_key2`；**同值重复命令不能被 OnOff server 吞掉**；OnOff 只表示最近一次成功动作，不写回云端状态库 | E-C05：Invoke On 两次→sink 见 2 次 `custom_key1`；Off 两次→2 次 `custom_key2`；成功/失败后的 OnOff 属性语义；host 设备状态 DB 不应被更新；两类 endpoint 类型分别断言；重复动作绝不被短路 | `MISSING`（仅 `kRemoteSwitch/kRemoteLight` 映射） |
| C-06 | `hapdevice_RemoteWindow.go:25-62`（Open/Close 键，无定位百分比） | WindowCovering **只声明 Lift，不声明 PositionAwareLift**；**必须自注册** UpOrOpen/DownOrClose 命令入口（不用 stock ember WindowCovering callbacks）；Open→`custom_key1`，Close→`custom_key3`；不暴露 0..100% 真实定位；LF-only 下 stock callbacks 会 silent Success 是回归点 | E-C06：检查 FeatureMap 无 PA_LF；在 LF-only 模板下 Invoke UpOrOpen/DownOrClose 各→sink 恰一次 key1/key3；重复也触发；不得走 `emberAfWindowCoveringCluster*`；GoToLiftPercentage 不可用/被拒绝；不伪造 Current/Target | `MISSING`（仅 `kRemoteWindow` 映射）；现有 `BridgedWindowCovering` 用 LF+PA_LF，不是该路径 |
| C-07 | `hapdevice_CarbonDioxideSensor.go:24-53`（`co2_value > 1000` 告警） | 用 Air Quality Sensor `0x002C` + CO2 Concentration cluster；`co2 ≤ 1000`→AirQuality Good(1)，`> 1000`→Poor(4)，无读数→Unknown(0)；保留阈值；CO2 测量单位 PPM | E-C07：AirQuality 值 0/999/1000/1001/大量；null→0；`MeasurementUnit=PPM`、MEA/LEV feature；浓度裸值与 AirQuality 值分别读；现有 `UnitConversions` **没有** CO2→AQ 函数（待补） | `MISSING`（仅 `kCarbonDioxideSensor` 映射；无 CO2→AQ 规则代码） |
| C-08 | `hapdevice_MotionSensor.go:9-26`（`trigger_state`） | Occupancy Sensor `0x0107` + OccupancySensing；**PIR feature**，`OccupancySensorType=PIR(0)` 且 `OccupancySensorTypeBitmap=0x01`（两者按 FeatureMap 推导）；Occupancy bit = `trigger_state` | E-C08：FeatureMap 含 PIR；两个 type 字段=0/0x01；occupancy 位读写/订阅；未知不伪造无人；Motion 与人体传感共用模板而仅语义不同 | `MISSING`（仅 `kMotionSensor` 映射） |
| C-09 | `hapdevice_ThermostatGroup.go:40-43`、`hapdevice_HeaterGroup.go`（把 `ac_set_temp` 写进 CurrentTemperature） | AC/FH 群组没有真实当前温度：Thermostat.LocalTemperature 用 **null**（nullable），不声明 LTNE；只报告真实存在的模式/设定值 | E-C09：群组 temp 为 null；不声明 LTNE；读 LocalTemperature 得 null 而非设定值；写/读仍工作；订阅正确 | `MISSING`（仅群组 profile 映射） |
| C-10 | `hapdevice_VentilationSystemGroup.go:11,26-34`（只有 `fa_switch`） | FA 群组只发布最小 On/Off 开关组（On/Off Plug-in Unit 模板），名称标“新风组”；**不给** FanMode/传感器，不编造 | E-C10：只存在 OnOff 功能 cluster（无 FanControl）；Read/Write/订阅开关；命名检查；不得因设备版有 FanControl 而复用其模板 | `PARTIAL-MODEL`（`kOnOffGroup` 映射） |
| C-11 | `hapdevice_AirQualitySensor.go:24-39,57-71`（HAP 1..5 的阈值） | HAP→Matter 映射固定：1→1 Good，2→2 Fair，3→3 Moderate，4→4 Poor，5→5 VeryPoor，未知→0；声明对应 FAIR/MOD/VPOOR feature bits；阈值保留 | E-C11：6 个 level 的值+feature 检查；`AirQualityLevelToMatter` 目前单测只查 Good/Poor/Unknown，缺 Excellent/Fair/Inferior；`IaqValueToAirQualityLevel` 阈值已有 0/1.2/2.4/4/6 用例；全量补 6 档 + 边界 1.199/1.2 等 | `PARTIAL-MODEL`（换算有单测；feature bits、endpoint 未接） |
| C-12 | `hapdevice.go:1-60` 用 `DeviceName`；`hapdevice_Light.go:17` 等设 `Info.Name`；无云端改名 API | BDBI.NodeLabel 可写；初始/无覆盖用云端名，UTF-8 **码点安全截断 ≤32 字节**；写入保存为本地覆盖、不回写云端；云端名字变化默认清覆盖 | E-C12：32 字节边界（如 33 个 ASCII、多字节 CJK 截断不可切半）；Write NodeLabel→后读=本地覆盖；重启保持；模拟 host name 改变→覆盖被清；不调用云端改名；RoomNo 不映射为 room | `PARTIAL`：现有 `BridgedDevice::OnNodeLabelChanged` 写 `mName`（内存）且 BDBI NodeLabel 可写；无持久化覆盖、无 UTF-8 安全截断、无云端变化规则 |
| C-13 | 类型分组证据见 §2 D 表 | 锁定：`1-003/1-006/3-009`→Mounted On/Off Control `0x010F`；插座→`0x010A`；`3-001`→Dimmable Light；`3-003`→Color Temperature Light；`4-003/4-004`→带 Tilt WindowCovering；`5-002`→HeatingOnly Thermostat；不得逐现场换类型 | E-C13：逐 type 的 DeviceTypeList 与 D 表一致；控制器不支持时的支持清单/失败 Gate 记录；类型选择进入支持清单 | `MISSING`（只做了 `MapDeviceProfile` profile 对应） |

补充：C-01/C-02 的 ColorControl 额外 server cluster 是**认证债**（TC 会判 extra cluster）；C-05/C-06 的
虚拟动作语义、C-07/C-11 的推导等级、C-04 的 manual→High 都是已知语义债，功能通过 ≠ 认证通过
（v2 §3.3）。测试报告必须单列“认证债不是已还”。

---

## 2. 设备族矩阵（v1 §5.2 全部类型；v2 §1.1 沿用）

基线证据的 `hapdevice.go` 首段 dispatch 行号；构造器文件是各自的 `newHapDevice*` 定义。
`profile map` 指本轮 `tests/test_domain.cpp::TestDeviceProfileMapping` 已覆盖该 type（通过）。
所有 endpoint 的通用模板断言见 §0 的 `T-TEMPLATE`。

| ID | 基线 type / 证据 | Matter 目标（v2） | 测试方法与关键断言 | 当前状态 |
|---|---|---|---|---|
| D-01 | 1-001/1-004/3-007；`hapdevice.go:68`、`hapdevice_Light.go:9` | 0x0100 On/Off Light；OnOff(LT)、Identify、Groups、Scenes 等强制项与锁定 revision | T-TEMPLATE；OnOff Read/Write/Subscribe；LT feature 与强制属性/命令；3-007 更新路径（基线 hapservice 无该分支） | `PARTIAL`：仅 BridgedOnOffDevice→OnOff+Descriptor+BDBI；缺强制 cluster/feature；device type revision 固定 1；无控制器实测 |
| D-02 | 1-003/1-006/3-009；`hapdevice.go:109`、`hapdevice_Switch.go:9` | `0x010F` Mounted On/Off Control | 同 D-01，类型清单必须 0x010F（C-13） | `PARTIAL-MODEL`（映射） |
| D-03 | 1-002/1-005/3-008；`hapdevice.go:151`、`hapdevice_Outlet.go:9` | `0x010A` On/Off Plug-in Unit | 同 D-01，类型 0x010A | `PARTIAL-MODEL` |
| D-04 | 3-001；`hapdevice.go:192`、`hapdevice_DimmingLight.go:11` | `0x0101` Dimmable Light（OnOff+LevelControl；CurrentLevel 1..254） | 同 D-01 + LevelControl 强制 feature/属性、brightness 换算边界、OnOff=0 时不落 CurrentLevel=0 | `PARTIAL-MODEL`（换算有部分单测） |
| D-05 | 3-002；`hapdevice.go:233`、`hapdevice_ColoredTemperatureLight.go:12` | C-01：0x0100 + CT-only ColorControl | 见 E-C01 | `PARTIAL-MODEL` |
| D-06 | 3-003；`hapdevice.go:274`、`hapdevice_DimmerColoredTemperatureLight.go:13` | `0x010C` Color Temperature Light：OnOff+Level+Color(CT) | T-TEMPLATE；Level + CT 强制；CT-only 不声明 HS/XY；写色温、亮度的批量语义 | `PARTIAL-MODEL` |
| D-07 | 3-004..006；`hapdevice.go:315`、`hapdevice_ColoredLight.go:10` | C-02：0x0101 + ColorControl HS+XY | 见 E-C02 | `PARTIAL-MODEL` |
| D-08 | 4-001/4-002 普通子型；`hapdevice.go:356,397`、`hapdevice_WindowCurtain.go:11` | 0x0202 WindowCovering；LF+PA_LF；位置 0=open..10000=closed；Target 与 Current 分开 | T-TEMPLATE；位置换算反向、Target/Current 独立订阅、GoToLift/Stop 失败不假 Success | `PARTIAL`：已有通用 BridgedWindowCovering（LF+PA_LF feature map 0x5）；无子型区分、无控制器验证、Mode/ConfigStatus 等状态来源有限 |
| D-09 | 4-001-010 / 4-002-006（无百分比）；`hapdevice.go:391-397`、`hapdevice_WindowNoPercent.go:9` | 0x0202 只 LF；仅 Open/Close，不声明 PA_LF；不能暴露百分比 | E-D09：FeatureMap 无 PA_LF；Open/Close 命令；GoTo 百分比被拒绝；无定位属性伪造 | `MISSING`：当前所有 4-001/4-002 都按 kWindowCovering 走同一条（含 PA_LF） |
| D-10 | 4-003 水平百叶；`hapdevice.go:407`、`hapdevice_WindowCurtain_Horizontal.go:11` | 0x0202 LF+PA_LF+TL+PA_TL；`angle_degree`→Tilt | T-TEMPLATE + tilt 单位/方向边界（−90..90→0..10000）与 EndProductType | `PARTIAL-MODEL`（无 tilt 域/换算/模板） |
| D-11 | 4-004 垂直百叶；`hapdevice.go:448`、`..._Vertical.go:11` | 同 D-10，`light_angle`→Tilt | 同 D-10 | `PARTIAL-MODEL` |
| D-12 | 4-005 开窗器；`hapdevice.go:489`、`hapdevice_Window.go:11` | 0x0202；LF+PA_LF；开窗器语义的 Type/EndProductType | 同 D-08 + Type/EndProductType 值 | `PARTIAL-MODEL` |
| D-13 | 5-001 空调；`hapdevice.go:530`、`hapdevice_Thermostat.go:11` | 0x0301 Thermostat；C-03/C-09；mode/setpoint 批量语义 | E-C03 + T-TEMPLATE；SystemMode；SetpointRaiseLower；LocalTemperature null/读数；一个操作只一条 set_temp | `PARTIAL-MODEL` |
| D-14 | 5-002 地暖；`hapdevice.go:571`、`hapdevice_Heater.go:11` | HeatingOnly Thermostat（`fh_*`） | T-TEMPLATE；SystemMode 仅 Off/Heat；单 setpoint；无 AUTO 声明 | `PARTIAL-MODEL` |
| D-15 | 5-003 新风；`hapdevice.go:612`、`hapdevice_VentilationSystem.go:11` | 0x002D Air Purifier；C-04 全映射 | 见 E-C04 | `PARTIAL-MODEL` |
| D-16 | 7-001 温度；`hapdevice.go:653`、`hapdevice_Thermometer.go:9` | 0x0302 Temperature Sensor；TemperatureMeasurement；负温、0.01 °C、nullable | T-TEMPLATE；MeasuredValue Min/Max/FeatureMap/单位、−40..125 与 int16 边界、负温；未知/null；Range 可达 | `PARTIAL`：已有 BridgedTemperatureSensor+code-driven Temp cluster（SetMeasuredValue/Range）；无 nullable/未知发布策略；无控制器验证 |
| D-17 | 7-002 湿度；`hapdevice.go:694`、`hapdevice_HumiditySensor.go:9` | 0x0307 Humidity Sensor | T-TEMPLATE；0..10000→单位；0/100 边界 | `PARTIAL-MODEL`（`HumidityPercentToMatter` 有测试） |
| D-18 | 7-003 光照；`hapdevice.go:735`、`hapdevice_LightSensor.go:9` | 0x0106 Light Sensor；IlluminanceMeasurement 对数编码 | T-TEMPLATE；0/1/10/100000 lux 与 0="too low" 断言 | `PARTIAL-MODEL`（`IlluminanceLuxToMatter` 有测试） |
| D-19 | 7-006 CO2；`hapdevice.go:776`、`hapdevice_CarbonDioxideSensor.go:9` | C-07 | 见 E-C07 | `PARTIAL-MODEL`（无 CO2→AQ 规则） |
| D-20 | 7-007 空气质量；`hapdevice.go:817`、`hapdevice_AirQualitySensor.go:9` | 0x002C Air Quality Sensor；C-11 | 见 E-C11 | `PARTIAL-MODEL` |
| D-21 | 7-008/7-013 人体；`hapdevice.go:858`、`hapdevice_OccupancySensor.go:9` | 0x0107 Occupancy Sensor；`human_state`→Occupancy | T-TEMPLATE；至少一个 feature 声明；Occupancy 订阅 | `PARTIAL-MODEL` |
| D-22 | 7-009 运动；`hapdevice.go:899`、`hapdevice_MotionSensor.go:9` | C-08 | 见 E-C08 | `PARTIAL-MODEL` |
| D-23 | 7-012 + 6-001..6-005 多参数；`hapdevice.go:940`、`hapdevice_MultiParameterSensor.go:9` | 0x002C 单 endpoint 带 Temp/Humidity/CO2/TVOC/PM2.5/PM10/AirQuality 等可选 cluster | T-TEMPLATE；部分字段缺失只更新存在字段；不得拆成多个 endpoint；每个 cluster 的固定单位/feature | `PARTIAL-MODEL` |
| D-24 | 9-002-004 RemoteSwitch；`hapdevice.go:981,1030`、`hapdevice_RemoteSwitch.go:10` | C-05：0x010F 虚拟动作 | 见 E-C05 | `MISSING` |
| D-25 | 9-002-005 RemoteLight；`hapdevice.go:981,1031`、`hapdevice_RemoteLight.go:10` | C-05：0x0100 虚拟动作 | 见 E-C05 | `MISSING` |
| D-26 | 9-002-002/003/012/013 RemoteWindow；`hapdevice.go:981,1034`、`hapdevice_RemoteWindow.go:10` | C-06：WindowCovering Lift-only | 见 E-C06 | `MISSING` |
| D-27 | 未知类型/子型；`hapdevice.go` 各分支之外 / `9-002` 限制 | 不发布 endpoint，记录 `unsupported` 诊断（不漏成默认灯） | E-D27：未知 type/subtype→`MapDeviceProfile` nullopt、catalog/health 有诊断、无 endpoint；不改变其它合法 type 的映射 | `MISSING`（`MapDeviceProfile` 对未知返回 nullopt 有单测，但 host 尚无 unsupported 诊断路径） |

补充：基线运行时更新分支 `hapservice.go::UpdateHapDeviceStatus` 中 `3-007/3-009/6-001..6-005` 的
字符串计数为 0（grep 实测），说明仅“构造器存在”不等于状态可更新；v2 必须用统一 profile 全量覆盖
（v1 §5.2 末段）。

---

## 3. 群组矩阵（v1 §5.3；群组是独立业务对象，绝不从成员聚合）

基线 group 常量：`HK/src/internal/smarthome/apiservice/base.go:14-29`；分派：
`hapdeviceGroup.go::buildDeviceGroupTypeAccessoryMap`（约 235 行起）；每类型覆盖命令 key：
`hapdeviceGroup.go:18-30`。`tests/test_domain.cpp::TestGroupProfileMapping` 已对本表 14 个 type 断言。

| ID | 基线 groupType | v2 profile / 要求 | 必须验证 | 当前状态 |
|---|---|---|---|---|
| G-01 | `Light` | Dimmable Light | 独立 endpoint，命令发到 group API、不是成员聚合 | `PARTIAL-MODEL` |
| G-02 | `Color` | CT-only（C-01） | 同 C-01；不伪造亮度 | `PARTIAL-MODEL` |
| G-03 | `LightColor` | Dimmable Color Temperature Light | 同 D-06 | `PARTIAL-MODEL` |
| G-04 | `RGB` | HS-only（C-02） | 同 C-02 | `PARTIAL-MODEL` |
| G-05 | `RGBW` | HS-only（C-02） | 别名共享实现；无 CT 声明 | `PARTIAL-MODEL` |
| G-06 | `RGBCW` | HS-only（C-02） | 同上 | `PARTIAL-MODEL` |
| G-07 | `Retractable` | WindowCovering Position | Target/Current 独立、方向、组命令独立 | `PARTIAL-MODEL` |
| G-08 | `Roller` | WindowCovering Position | 与 Retractable 同实现 | `PARTIAL-MODEL` |
| G-09 | `Blind` | WindowCovering + horizontal Tilt | tilt 映射与水平方向 | `PARTIAL-MODEL` |
| G-10 | `VerticalBlind` | WindowCovering + vertical Tilt | tilt 映射与垂直方向 | `PARTIAL-MODEL` |
| G-11 | `Breaker` | OnOff 端点 | 独立 group 命令；非 Matter groupcast | `PARTIAL-MODEL` |
| G-12 | `AC` | Thermostat；LocalTemperature=null（C-09） | 不填设定值为当前温度 | `PARTIAL-MODEL` |
| G-13 | `FH` | HeatingOnly Thermostat；LocalTemperature=null | 同上 | `PARTIAL-MODEL` |
| G-14 | `FA` | C-10 最小 On/Off 组（`kOnOffGroup`） | 无 FanMode/传感器；名称标注 | `PARTIAL-MODEL` |
| G-15 | `RGBCWSegment` / 未知 | 不发布，记 unsupported | `MapGroupProfile` nullopt 单测；无伪造默认 | `PARTIAL-MODEL` |

通用群组测试（全部必做）：G-CMD：`DeviceGroupBatchCommandOperate`/`lanDeviceGroupOperate` 的语义由 HostRuntime
承接；组命令**不得**改为遍历成员或者 Matter groupcast；组状态只来自组状态消息；组离线/成员离线不改变
组本身的字段语义；`syncHostSequences` 的逐主机 LAN 下发保持（v1 §1.3/§5.3）。以上全未实现。

---

## 4. 单位、未知值与状态语义（v1 §5.4 / §10.3）

| ID | 要求 / v2 基准 | 测试方法与边界 | 当前状态 |
|---|---|---|---|
| U-01 | 开关 bool；缺失=unknown（不是 false） | `EntityState::onOff` optional + `MergeState` 缺字段不写零；显式 false 必须能写入（补 `patch.onOff=false` 用例，当前测试只覆盖 true） | `PARTIAL-MODEL`（`TestPartialStateMerge` 通过） |
| U-02 | 亮度 0..100% ↔ Matter CurrentLevel **1..254**；0 只由 OnOff=false 表示；关闭再开恢复最后 level；100 不得变 253 | 现 `BrightnessPercentToMatterLevel` 覆盖 1→1、50→126、100→254、0→nullopt；**缺** 99、反向换算（`MatterLevel→percent` 函数不存在）、恢复语义 | `PARTIAL-MODEL` |
| U-03 | K→mired `ceil(1e6/K)`；mired→K `ceil(ceil(1e6/mired)/100)*100`；极值 clamp | 6500→154、2700→371、反向 154→6500 有单测；**F-01 已修复**：`kMatterColorTemperatureMiredMax=65279`，K=1/10/15→nullopt、K=16→62500、Mired 65280→nullopt（正式回归 `TestMiredBounds`）；缺写入后回云端 K 的一致性端到端 | `PARTIAL-MODEL`（上界已修） |
| U-04 | Hue 0..360 → 0..254；Saturation 0..100 → 0..254；XY 一致 | 已有 0/180/360、0/50/100 单测；**XY、HS/CT 模式切换未实现/未测** | `PARTIAL-MODEL` |
| U-05 | 窗帘 open%=0..100 反向映射到 Matter Percent100ths（0=open,10000=closed） | `OpenPercentToMatterLift/MatterLiftToOpenPercent` 有 0/25/100 与 10000/7500/0 单测 | `PASS-HOST`（纯换算层） |
| U-06 | Tilt −90..90 ↔ Percent100ths 方向，按 EndProductType 配置 | 无任何 tilt 转换/测试 | `MISSING` |
| U-07 | 温度 0.01 °C；负温；int16 范围校验；未知不填 0 | `CelsiusToMatterTemperature` 测 21.234→2123、−273.15、327.66 通过、越界拒绝；host int32 centi 的边界校验桥接未接 | `PARTIAL-MODEL` |
| U-08 | 湿度 0..100% → 0..10000，round/clamp | `HumidityPercentToMatter` 50.006→5001、100→10000、越界拒绝单测通过 | `PASS-HOST`（纯换算层） |
| U-09 | 光照 `10000*log10(lux)+1`；0/lower/upper/unknown | 0→0、0.5→0、1→1、10→10001、100000→50001、负数 nullopt 单测通过；上限溢出仅到 65533 的判断，未专门边界测试 | `PARTIAL-MODEL` |
| U-10 | CO2/TVOC/PM2.5/PM10 各自固定单位，不能混 | `EntityState` 字段为 optional double；无固定单位约束代码/单测；浓度 cluster 未接 | `PARTIAL-MODEL` |
| U-11 | AQI HAP 1..5→Matter 枚举，unknown→0，对应 feature bits | 见 C-11：只测了 2/5/0；缺 1/3/4 及阈值边界 | `PARTIAL-MODEL` |
| U-12 | 人体/运动 bool 缺失≠无人；运动 PIR feature | 模型字段 optional；无桥接/feature 测试 | `PARTIAL-MODEL` |
| U-13 | Reachable：host 不可用→false；online=false→false；无新消息≠离线；`online + fresh` 合成 | 旧 BridgedDevice::SetReachable 只跟 descriptor 的 bool；无 online/fresh 合成；无测试 | `PARTIAL` |
| U-14 | 部分状态更新缺失字段不变：云/ LAN 推送只带一个字段 | `MergeState` 部分 merge 单测通过（空 patch/同值 no-op） | `PASS-HOST`（模型层） |
| U-15 | 强制非 null 字段首次未知：**不发布 endpoint**；已发布后源缺失保留最后有效值只置 Reachable=false；不能清 0/false | 无发布校验函数/无测试；`EntityCatalog::Add` 当前允许 OnOffLight 无 `onOff` 就发布（见 §9 F-03） | `MISSING`/`PARTIAL-MODEL` |
| U-16 | 非 null 的未知用 null 表示（Temp/Humidity/AirQuality/LocalTemperature 等 nullable） | `EntityState` optional 支持“缺失”；无 bridge setter/null 用法 | `PARTIAL-MODEL` |
| U-17 | 状态先由 host 提交，属性只从 host 快照更新；命令成功≠到态；Target 与 Current 分离 | 旧 `HandleMatterOnOffWrite` 同步走 Mock 并立即回写（Mock 即时改态）；WindowCovering stock server 会在 delegate 前写 Target。无 T/Current 区分测试 | `PARTIAL` |

---

## 5. 命令与失败语义（v1 §4.4 / §10.2；v2 §2.4）

| ID | 要求 | 必须断言 | 当前状态 |
|---|---|---|---|
| CMD-01 | Matter 命令成功 = Host 已接受，**不等于**设备到态；Current 只由 host 上报改 | 注入 CommandResult accepted 后读 Current 仍是旧值；host 推新状态后才变；不得先改属性 | `PARTIAL`（旧路径仅同步 Mock；无异步结果） |
| CMD-02 | 异步 CommandResult（accepted/rejected/unsupported/timeout/indeterminate），Matter 线程不阻塞；requestId 幂等 | 命令返回 Deferred；回包前可服务其它工作；同 requestId 重复→同一结果、后端只执行一次；TTL 过期语义 | `MISSING`：`AdapterStatus` 无 timeout/indeterminate；`IDeviceAdapter::SetOnOff` 同步 bool-like |
| CMD-03 | 失败必须回非 Success（rejected/unsupported/timeout/indeterminate），不得 `LogErrorOnFailure` 后仍 Success | 对 OnOff / WindowCovering / Thermostat 等逐条注入失败；读 Matter Status；Current 不变；订阅无假上报 | `PARTIAL`：OnOff 路径转失败为 Failure；WindowCovering 走 stock server 风险未验证 |
| CMD-04 | 语义命令经 host 下发，不塞 `switch/on` 等 DUWI code | 记录 CommandRequest：`SetPower` 等 semantic + args；host 负责 code 映射/选路（auto/lan） | `MISSING` |
| CMD-05 | 同值重复命令/按键动作不得被 OnOff server same-value 短路吞掉 | 见 C-05/C-06：重复 On 两次仍两次 host 收到 key1 | `MISSING` |
| CMD-06 | Target/Current 不乐观写；SDK stock handler 先写 Target 的行为要绕开 | WindowCovering UpOrOpen/DownOrClose/Stop/GoTo 的 target 写路径断言；delegate 失败时 Status 非 Success 且属性不变 | `MISSING`（stock ember WindowCovering 仍在用） |
| CMD-07 | 每实体 FIFO、有界；跨实体有限并发；合并连续设置（短窗口）但不合并停止/按键；队列满回 Busy | 单实体顺序、跨实体并发/限流、队列上限、合并计划内容、Stop/按键不合并 | `MISSING` |
| CMD-08 | 超时/不确定不自动重放非幂等命令；断开丢未完成并回失败；同 requestId 去重 | 注入 host 超时→Matter 失败；断线→失败；无重复 effect；超时后慢到结果不覆盖新状态 | `MISSING` |
| CMD-09 | host 断开：保留 endpoint，Cached `Reachable=false`，拒新命令；重连先对账快照 | 断线/重连 fixture；endpoint 不消失、UniqueID 不变、无假状态 | `MISSING` |
| CMD-10 | host 状态流：同 session 只接受更大 revision；gap/epoch 变更→重同步；队列满不得静默丢最后值 | `EntityCatalog` 有 per-entity revision、全局 `SnapshotRevision`、tombstone 与 `CatalogSnapshot{hostEpoch,revision,records}`（F-02 已修）；`EventQueue` 有单 worker FIFO（37 checks）且**有界**（默认 4096，满时 Post false；F-11 已修）；仍无 Consumer/afterSeq/gap/resync，满时也无显式 resync 信号 | `PARTIAL-MODEL` |
| CMD-11 | 启动/恢复：snapshot+subscribe 无缝；重复 `(epoch,revision)` 丢弃 | fixture replay（待建） | `MISSING` |

**基线失败语义证据（不可复制）**：`hapdevice.go:52-57` 云返回空即清本地库；
`hapdevice_RemoteSwitch.go:54` 的 `_ = DeviceBatchCommandOperate(...)` 忽略结果并 `SetValue(on)`；
`hapservice.go:1226-1310` `lanDeviceOperate` 发布后即 `return true`（无 ACK）；
`hapdevice_WindowCurtain.go:47-56` 写 remote target 后本地写回；`hapdevice.go:1-60` HAP 无 Reachable。
v2 的 CMD-01…11 正是对这些缺陷的替代契约（v1 §1.4）。

---

## 6. 身份、持久化与 255 容量

### 6.1 身份与生命周期（ID）

| ID | 要求（v2 §4.1/§4.3/§6） | 测试方法 | 当前状态 |
|---|---|---|---|
| ID-01 | `stableUid` 16 字节随机且持久，sourceKey 首次接受生成，永不复用 | `SecureRandom::GenerateStableUid` 2306 checks（1000 个非零唯一 UID）；StateStore 837 checks 持久化；仍未做 sourceKey 首次接受/HostRuntime 接线/重启后回原 UID 的集成测试 | `PARTIAL-MODEL`（随机生成 + DB 存储有单测） |
| ID-02 | UniqueID=32 大写 hex，由 stableUid 固定编码，一经暴露不变 | `ToUniqueId/StableUidFromUniqueId` 单测 PASS；新旧两套并存：旧 `MakeStableUniqueId` FNV 仍被 `BridgeApplication.cpp:143` 使用，需迁移映射 | `PARTIAL`（新格式有单测；桥接未接，旧 FNV 还在用） |
| ID-03 | endpointId 与 slot 分离，持久单调、不重用；同 stableUid 重回原 ID | `test_domain::TestEndpointIdAllocator` + `test_matter_capacity`（348 checks：255/256、>257、0xFFFE、restore）PASS；`BridgeEndpointManager` 已接 EndpointIdAllocator（Add/Restore/Remove）；无 SDK 255 实测 | `PARTIAL-MODEL` |
| ID-04 | ConfigurationVersion 持久；仅结构配置变化递增；与桥自身版本一致 | 同 stableUid 改 name/state 不增；profile/type 结构变化增；重启保持；`IncreaseConfigurationVersion` 要调用到 | `PARTIAL`：BridgedDevice 有 get/increase（初始 1），无持久化/无触发 |
| ID-05 | hostEpoch 每次 HostRuntime 初始化随机生成；revision 只在 epoch 内单调 | `SecureRandom::GenerateHostEpoch` 2306 checks（100 个 32 位大写 hex 且互异）；EntityCatalog 接收 epoch；仍无 HostRuntime 初始化接线与 cross-epoch 集成测试 | `PARTIAL-MODEL`（生成已有单测） |
| ID-06 | 初始 snapshot 含 hostEpoch + snapshot revision；之后只推更新 revision 的完整记录；缺失用 Optional，非裸指针 | `EntityCatalog::Snapshot()` 返回 `CatalogSnapshot{hostEpoch, revision, records}`、`SnapshotRevision()`（F-02 已修，正式回归 `TestSnapshotRevision`）；shared_ptr 事件、stableUid 排序；无 consumer/afterSeq/gap/resync | `PARTIAL-MODEL` |
| ID-07 | 重启恢复：fabric 在 SDK KVS，实体/发布映射在 SQLite；恢复后同 UID/endpointId | StateStore reopen + session mark + publication recovery 837 checks 通过；HostRuntime 启动恢复/fabric KVS 集成未实现 | `PARTIAL-MODEL`（StateStore 837 checks） |
| ID-08 | 删除 tombstone：present=false；同 stableUid 重加回原 endId；不同 stableUid 永不复用；slot 可复用 | allocator 单测覆盖 258 后新增 / 复用同 uid / 容量满；`BridgeEndpointManager` RemoveDevice→allocator Release 并把 retire 写 EndpointPublicationJournal（源码）；无 SDK 级 255 重加测试 | `PARTIAL-MODEL` |
| ID-09 | 16-bit ID 空间耗尽停止接受新 stableUid + 健康告警；factory reset 才能重置历史 | allocator `IdSpaceExhausted`/`ResetForFactoryReset` 单测有；`BridgeEndpointManager::GetLastAddError`/`AddDeviceErrorName` 暴露 `capacity_exhausted`/`endpoint_id_space_exhausted`（源码）；无健康告警结构 | `PARTIAL-MODEL` |
| ID-10 | 同 bridge 内显式检查 UniqueID 唯一（stableUid 不等于旧 FNV） | 对全部 snapshot 目录断言 UniqueID 无重复；碰撞/迁移处理 | `MISSING` |

### 6.2 255 容量验收（v2 §4.4 的 7 条，原样保留）

| ID | 验收标准（v2 §4.4） | 测试方法/证据 | 当前状态 |
|---|---|---|---|
| CAP-01 | 255 个同时活跃动态 endpoint 成功；第 256 个明确拒绝且不破坏既有状态；0/1/2 不动态计数 | **in-process provider FINAL（fresh 4475 checks/0）**: 通过 MatterRuntime::ApplySnapshot→AddDevice→ember 255 active（3..257）；256th rejected `capacity_exhausted`，state intact（active=255,nextId=258）；0/1/2 不进 dynamic | `PARTIAL（host/provider PASS；controller/ARM 未）` |
| CAP-02 | root PartsList=1 aggregator + 255 动态 = 256 条；aggregator=255 条；无重复/漏/旧；0/2 不出现；重启 UID→endpointId 不变 | in-process provider：root PartsList 256、aggregator 255，无重复/0/2；重启 255/255 UID→endpointId 一致（1349 checks/0）；**不是 chip-tool/controller 读取** | `PARTIAL（provider-level PASS；controller 未）` |
| CAP-03 | 最占 cluster 的合法组合（Dimmable/Color/Thermostat/MultiSensor 与群组）跑 255，不只 255 On/Off；内存/启动/响应门槛 | **FINAL 混合 255**：包含 55 multi-parameter（8 ember server clusters+Descriptor；ServerList max 9）+4 个 wave5 kind +10 group records + color/thermostat/ventilation 等；255 active。仍非全部最坏组合/ARM 门槛 | `PARTIAL（host/provider）` |
| CAP-04 | 255 个 endpoint 的 Descriptor/BDBI 可读；随机/分层抽样 cluster Read/Write/Invoke/Report 成功；常用订阅路径不崩 | provider：255 Descriptor DeviceTypeList/PartsList、BDBI Reachable/UniqueID/EndpointUniqueID 可读；抽检 Thermostat SystemMode、WindowCovering Mode reads/writes；无 controller/订阅/report session | `PARTIAL（provider-level；controller/会话未）` |
| CAP-05 | 增删重加至边界；UniqueID 不重复；不同 stableUid 不复用 endpointId；删除后新 stableUid 得 >257 的下一个（例 258）；同 stableUid 回原 ID；hostEpoch 变化/重启一致 | fresh：remove endpoint 126→新 uid 得 258（不复用）；persisted 256 rows(active255,tombstone1)；restart 1349/0 restore 256 (nextId 259)+重放 255/255 matched；无 controller | `PARTIAL（host/provider）` |
| CAP-06 | 目标 ARM：启动时间、稳态/峰值 RSS、CPU、Flash 写放大、堆碎片、24–72 h；无不可控增长 | 目标机+采样/长跑；**macOS host 报告 ~17.6MiB / 0.21s 不能算 Gate5** | `BLOCKED`（无 Linux ARM 目标） |
| CAP-07 | chip-tool 全量协议验收；Apple Home 255 可发现、读 PartsList、典型控制；生态上限单独记录 | chip-tool 脚本+Apple Home 记录；现有 chip-tool 未构建；in-process provider 不是 controller | `BLOCKED` |
| CAP-08 | §4.2 硬限制移除：每 endpoint 4-cluster 静态数组 / `mDataVersions[255][4]`；cluster 元数据共享 | 已移除（源码）；multi-param 55 × 8 ember server clusters+Descriptor 的 255 组合 provider 通过；SDK/ARM 未 | `已移除（源码 + provider 255 观察）` |
| CAP-09 | Descriptor 保持 code-driven（`provider.Endpoints()`）；PartsList 256/255 经动态路径编码 | provider 读 root 256/aggregator 255；codegen provider 路径；无 chip-tool | `PARTIAL（provider-level）` |
| CAP-10 | 配置两端同步 255（`CHIP_DEVICE_CONFIG_DYNAMIC_ENDPOINT_COUNT` 与 `-DDYNAMIC_ENDPOINT_COUNT`） | `tests/check_repo_invariants.sh` PASS（config=255, zap=255） | `PASS-HOST` |
| CAP-11 | endpointId 3..0xFFFE 持久单调、永不回绕、不重用；达到 16-bit 上限停新 + 告警 | `EndpointIdAllocator` 单测 + 255 harness：3..257 active、256 拒绝、remove→258 不复用、restart nextId 259/255 映射一致、tombstone；无 controller | `PARTIAL（host/provider）` |
| CAP-12 | 群组与设备共享同一 admission control；255 设备不得把群组挤成无健康告警的 unsupported | **FINAL mix 含 10 个 group records**，与设备共享 255 quota；第 256 拒绝；未测 deferredCapacity/health 告警和其他 group profile | `PARTIAL（host/provider）` |

**不能声称**：`CHIP_DEVICE_CONFIG_DYNAMIC_ENDPOINT_COUNT=255` 只是配置常量（CAP-10 仅配置同步）。
4-cluster 静态上限已移除；allocator/journal/rollback 已做（§7.7）；2026-12-24 **in-process provider FINAL** 的 255 证据
（fresh 4475/0，restart 1349/0，§7.25）已通过——但它是 **host/macOS in-process provider 子集**，**不是** chip-tool/controller、
Linux ARM、长期稳定或 Gate5 验收。CAP-06/07 仍 BLOCKED。

---

## 7. 控制器 / 系统 / 运维测试位（v2 §6）

| ID | 测试位 / 必做断言 | 当前状态 |
|---|---|---|
| INT-01 | chip-tool `pairing onnetwork 1 20202021`（test VID/PID）→ `descriptor read parts-list 1 0` → 期望 PartsList（不含 placeholder 2，含 1 + 动态） | `BLOCKED`：本机没有 `third_party/connectedhomeip/out/*chip-tool`；未构建 |
| INT-02 | `descriptor read device-type-list 1 <ep>`：应用 type + `0x0013` 成对；每 type 的 revision 来自锁定目录 | `BLOCKED`/`MISSING` |
| INT-03 | `onoff read/toggle`；`temperaturemeasurement read measured-value`；`windowcovering` read/command；`bridgeddevicebasicinformation read reachable` + `subscribe reachable …` | `BLOCKED`（可用预置 binary 做 smoke，但无 controller） |
| INT-04 | 配网→重启（同 KVS）→fabric 保留、UniqueID/endpointId 不变、无重复设备 | `BLOCKED` |
| INT-05 | 命令失败（host rejected/timeout/offline）→非 Success；Current 不变；订阅不上报假值 | `MISSING` |
| INT-06 | Apple Home（首要）对 C-01/C-02/C-04/C-11 的显示/操作矩阵；Google/Alexa/HA 支持范围 | `BLOCKED`（无控制器/人工 UI） |
| INT-07 | 255 全量控制器验收（CAP-07） | `BLOCKED` |
| INT-08 | multi-fabric、ACL、commissioning window、factory reset、TLS pin 校验、本地 HTTP 鉴权 | `MISSING`（无实现） |
| SYS-01 | Linux ARM 构建/启动/重启/掉电/无互联网、mDNS/IP 变化、OTA/回滚 | `BLOCKED`（当前只 macOS arm64） |
| HOST-01 | HostRuntime 云登录/签名/token/refresh（Go oracle 对照）；HTTP/RPS/MQTT/LAN 全部错误/重试/重连/乱序 | `PARTIAL`：HostRuntime phase 1 已做 CloudApi HostLogin + 同步云快照（460 checks）；HostRuntime 已接 RpsClient 源码且 phase 2 RPS 297 checks 已测；RpsClient 352 + MqttClient 749 + LanUdpService 571 + HostRuntime phase 3 LAN 248 + duwi 913 + net 689 + CloudApi 741 已进 runner；MQTT/LAN/UDP 高层、HostControlMode 选路、连接维持/重连未做 |
| HOST-02 | `HostControlMode` auto/lan 选路、LAN 逐主机群组下发、来源冲突不合并 | `MISSING` |
| HOST-03 | 全量清单对账、错误/空列表保护（不误清目录）、部分状态合并后再 revision | `PARTIAL`：HostRuntime phase 1 云快照对账/tombstone/partial merge/revision/失败保留/stale 已测 460；LAN/RPS 对账、candidateRemoved 保护、后台事件循环未做 |
| HOST-04 | SQLite migration（旧 HomeKit DB → entity/binding/publication）；重启恢复 | `PARTIAL`：StateStore v1→v2+备份、LegacyHomeKitImport+ledger（837 checks）；**HostBridge 真实 path 已接 `DXH_LEGACY_HOMEKIT_DB`**（ThreadMain 在 HostRuntime::Initialize 前调 helper；失败 ChipLogError+return 不 Initialize；未设 env 行为不变）；仍无自动探测/CLI/status 错误码/进程级实测 |
| HOST-05 | 本地管理 HTTP onboarding/管理、无鉴权 PIN 路由删除、TLS 校验、secrets 权限 | `MISSING` |
| HOST-06 | OTA staging/签名/回滚；日志/硬件事件/LED/掉电 | `PARTIAL`：OtaManifest/OtaInstaller/OtaBootGate 1888 checks（staging/签名/回滚/fork 掉电注入）已测；**HostBridge 可选 `DXH_OTA_ROOT` boot gate 已合入（源码/构建）**；无 systemd/下载/云 OTA worker；无生产 pinned key/anti-downgrade；系统级掉电/ARM 未测 |
| HOST-07 | v2 §2.6 hostconfig k1..k6：加载、环境、`DUWI2020+shortCode` 的 AES key/IV、k2/k3 AES-CBC PKCS7 解密 | `PARTIAL`：HostConfig loader 实现并有 32+69 checks（runner [5/26]/[6/26]，fake-only ciphertext）；base64 与 kSyntax 的问题 F-14/F-15 已修复（32+69 checks）；未接 HostRuntime |
| TST-01 | 纯 C++ 无 SDK 单元测试：`scripts/test.sh`（core 43 / domain 1009 / catalog 57 / event-queue 37）+ `tests/run_host_tests.sh`（contract 93 + v2 regression 123 + duwi 913 + HostConfig 32 + HostConfig security 69 + net transport 689 + StateStore 837 + SecureRandom 2306 + CloudApi 741 + StateMapper 1293 + AppConfig 460 + Capacity 348 + HostRuntime 460 + RpsClient 352 + MqttClient 749 + HostRuntime RPS 297 + LanUdp 571 + HostRuntime LAN 248 + CommandBuilder 4614 + HostRuntime Commands 221 + MatterRuntime Mapping 3368 + EndpointPublicationRecovery 62 + LocalAdmin 472 + OTA 1888 + invariants） | `PASS-HOST`（本轮实跑） |
| TST-02 | 构建：`./scripts/build.sh`（需先 `PATH=/Users/lujunquan/.local/share/dxh-matter-tools/bin:$PATH`） | `PASS-HOST`（带 PATH）；无 PATH `FAIL`（环境缺 gn） |
| TST-03 | Go 基线 fixture 对照 / byte-level golden（HTTP 请求、RPS/MQTT/LAN 帧） | `MISSING`（无 HostRuntime，无抓包 fixture） |
| TST-04 | DUWI 协议原语 golden：`tests/test_duwi_protocol.cpp`（Crypto/Signatures/Mqtt/UdpPackage/ApiPayloads） | `PASS-HOST`（`tests/run_host_tests.sh` [4/26]，913 checks/0 failure；OpenSSL 自动探测；`scripts/test.sh` 尚未接） |
| TST-05 | HostConfig loader/错误码覆盖：`tests/test_host_config.cpp`（32）+ `tests/test_host_config_security.cpp`（69，本审计新增） | `PASS-HOST`（runner [5/26]/[6/26]，0 failure；OpenSSL；fake-only ciphertext） |
| TST-06 | 网络传输层：`tests/test_net_transport.cpp`（Url/HttpClient/WebSocketClient/TLS 回环） | `PASS-HOST`（runner [7/26]，689 checks/0 failure；libssl+libcrypto+pthread；ASan/UBSan/TSan 作者报告通过，本轮未独立复跑） |
| TST-07 | StateStore 持久化/迁移：`tests/test_state_store.cpp`（837 checks，真实临时 SQLite 文件；schema v1→v2 + LegacyHomeKitImport + startup helper） | `PASS-HOST`（runner [8/26]，0 failure；HostBridge `DXH_LEGACY_HOMEKIT_DB` 接线源码级，无 host 单测） |
| TST-08 | SecureRandom CSPRNG：`tests/test_secure_random.cpp`（2306 checks，OpenSSL RAND_bytes） | `PASS-HOST`（runner [9/26]，0 failure；需 OpenSSL libcrypto；1000 UID/100 epoch 唯一性） |
| TST-09 | DUWI Cloud API：`tests/test_cloud_api.cpp`（JsonValue/CloudApi，loopback HTTP server，fake tokens） | `PASS-HOST`（runner [10/26]，741 checks/0 failure；OpenSSL libssl+libcrypto+pthread；ASan/UBSan 作者报告，本轮未独立复跑） |
| TST-10 | DeviceStateMapper：`tests/test_state_mapper.cpp`（1293 checks，无 OpenSSL） | `PASS-HOST`（runner [11/26]，0 failure；38 device/14 group type + state union；差异见 STATE_MAPPER_DIFFERENCES.md） |
| TST-11 | AppConfig：`tests/test_app_config.cpp`（16 test cases，460 checks） | `PASS-HOST`（runner [12/26]，0 failure；OpenSSL libcrypto；YAML subset + 解密） |
| TST-12 | Matter capacity pre-work：`tests/test_matter_capacity.cpp`（348 checks） | `PASS-HOST`（runner [13/26]，0 failure；allocator/journal/UniqueID；无 SDK 255；见 §7.7） |
| TST-13 | HostRuntime phase 1（同步云快照核心）：`tests/test_host_runtime.cpp`（460 checks，fake transport + 真实 SQLite） | `PASS-HOST`（runner [14/26]，0 failure；ASan/UBSan 作者报告，本轮未独立复跑） |
| TST-14 | RPS WebSocket client：`tests/test_rps_client.cpp`（352 checks，loopback RFC6455） | `PASS-HOST`（runner [15/26]，0 failure；OpenSSL libssl+libcrypto+pthread） |
| TST-15 | MQTT 3.1.1 client：`tests/test_mqtt_client.cpp`（749 checks，loopback broker） | `PASS-HOST`（runner [16/26]，0 failure；OpenSSL libcrypto+pthread；无 TLS/QoS2；未接 HostRuntime/service） |
| TST-16 | HostRuntime phase 2 RPS 状态回填：`tests/test_host_runtime_rps.cpp`（297 checks，ApplyRpsEvent seam + 真实 SQLite） | `PASS-HOST`（runner [17/26]，0 failure；限制见 §7.11 HRPS-06） |
| TST-17 | LAN UDP service：`tests/test_lan_udp_service.cpp`（571 checks / 17 test functions，loopback） | `PASS-HOST`（runner [18/26]，0 failure；OpenSSL libcrypto+pthread；HostRuntime phase 3 已接 device-only） |
| TST-18 | HostRuntime phase 3 LAN 状态回填：`tests/test_host_runtime_lan.cpp`（248 checks，ApplyLanEvent seam + 真实 SQLite + loopback UDP） | `PASS-HOST`（runner [19/26]，0 failure；限制见 §7.13 HLAN-05） |
| TST-19 | DeviceCommandBuilder：`tests/test_command_builder.cpp`（4614 checks，38 device/14 group/27 profiles，无 OpenSSL） | `PASS-HOST`（runner [20/26]，0 failure；C-04/window 扩展；HostRuntime phase 4 已接） |
| TST-20 | HostRuntime phase 4 command submission：`tests/test_host_runtime_commands.cpp`（6 test functions / 221 checks，fake CloudApi transport） | `PASS-HOST`（runner [21/26]，0 failure；限制见 §7.15 HC-05） |
| TST-21 | MatterRuntime mapping 第五波后：`tests/test_matter_runtime_mapping.cpp`（3368 checks，SDK-free；27/27 profile enumerator） | `PASS-HOST`（runner [22/26]，0 failure；不测 MatterRuntime::*；组合根 phase 1 已接 §7.17；见 §7.18–§7.24） |
| TST-22 | Endpoint publication recovery：`tests/test_endpoint_publication_recovery.cpp`（62 checks，真实 SQLite + EndpointIdAllocator） | `PASS-HOST`（runner [23/26]，0 failure；恢复顺序/重启/retired 保留；SDK-free 模拟） |
| TST-23 | Local admin HTTP security：`tests/test_local_admin_http.cpp` / `run_local_admin_http_test.sh`（472 checks，loopback + bearer token） | `PASS-HOST`（runner [24/26]，0 failure；安全声明审查见 `LOCAL_ADMIN_SECURITY_REVIEW.md` / §7.22） |
| TST-24 | OTA staging/验证/回滚 + OtaBootGate：`tests/test_ota.cpp`（1888 checks，SDK-free；OpenSSL libcrypto） | `PASS-HOST`（runner [25/26]，0 failure；见 §7.23；HostBridge `DXH_OTA_ROOT` wiring 源码级，无 systemd/下载） |

### 7.1 网络传输层契约（`src/duwi/NET_TRANSPORT.md`）

| ID | 契约 | 测试 / 证据 | 状态 |
|---|---|---|---|
| NET-01 | URL 解析与 Go `net/url` 兼容转义（QueryEscape/PathEscape/EncodeQuery；拒绝 userinfo、非法 `%XX`、控制字符；fragment 丢弃；path 原样） | `test_net_transport` TestUrlParsing/TestUrlEncoding（Go golden） | `PASS-HOST`（loopback） |
| NET-02 | HTTP/1.1：GET/POST/PUT/DELETE、headers、chunked/close-delimited、1xx/204/304/HEAD、大小限制、超时/连接拒绝/畸形响应/并发 Send；HTTP 状态码不是传输错误；不跟重定向、不自动 gzip | TestHttp* 8 组 | `PASS-HOST`（无慢 connect/writeTimeout 专项、仅 loopback） |
| NET-03 | WebSocket RFC 6455：握手 Accept 校验、text/binary/分片/ping-pong/Close、非法帧/UTF8、读超时、重连/并发、大消息（>65535）；无扩展/子协议 | TestWebSocket* 8 组 | `PASS-HOST`（loopback） |
| NET-04 | TLS：始终 `SSL_VERIFY_PEER`，SNI/主机名/IP 校验（`SSL_set1_host`/`set1_ip_asc`），caFile/caPath 只追加；**无** InsecureSkipVerify；最低 TLS1.2、ALPN http/1.1 | TestTlsHttp/TestTlsWebSocket/Concurrent（运行时自签证书；可信 CA 成功、无 CA、hostname 不匹配失败、SNI、wss） | `PASS-HOST`（loopback；Linux ARM 未实测） |
| NET-05 | Linux SIGPIPE 防护（忽略进程级、非 TLS 用 MSG_NOSIGNAL/SO_NOSIGPIPE）；HTTP 无连接池、WS 无 permessage-deflate；getaddrinfo 不受 connectTimeout 约束 | `NET_TRANSPORT.md` 自述 + 源码；本轮只看 689 checks 的 loopback 结果 | `PARTIAL`：仅 macOS arm64 实测，Linux 实机与慢网络未验 |

---


### 7.2 SQLite StateStore 契约（`src/host/StateStore.*`）

| ID | 契约 | 测试 / 证据 | 状态 |
|---|---|---|---|
| STORE-01 | schema **v1→v2 迁移**：BEGIN 内 DDL + migration rows；备份（SQLite online backup→integrity/schema check→chmod 600→fsync→rename）且备份失败 fail-closed；idempotent；版本序列校验；WAL + foreign_keys；空库自动建表；未知/更新/损坏 schema 报 kSchemaError | `TestSchemaV2MigrationWithBackupAndIdempotence`、`TestSchemaV2MigrationFailureRollsBackAndRetries`、`TestSchemaMigrationPreflightAndBackupFailure`、`TestSchemaMigrationVersionSequenceValidation`、`TestEmptyDatabaseMigrationAndPragmas`、`TestSchemaErrorsAndCorruption` | `PASS-HOST` |
| STORE-02 | EntityRecord 全字段 round-trip：每个 EntityState optional 含 null 缺失 vs 0/false 区分、sourceKey upsert/约束、LoadEntities 按 stable_uid 排序 | TestEntityRoundTripAllFields、TestEntityOptionalAbsenceAndZeroValues、TestUpsertOverwriteAndSourceKeyConstraint、TestSnapshotOrdering | `PASS-HOST` |
| STORE-03 | endpoint_publication：stableUid→endpointId/uniqueId 唯一约束、endpointId 对同一 stableUid 不可改、active=false tombstone 保留、恢复走 `LoadEndpointPublications→EndpointIdAllocator::Restore` | TestEndpointPublicationUniquenessAndRecovery | `PASS-HOST`（DB 层） |
| STORE-04 | 事务：SaveEntities/SaveEndpointPublications 整批原子与失败回滚；显式 BeginTransaction/Commit/Rollback、嵌套拒绝、InTransaction | TestExplicitTransactionsAndRollback | `PASS-HOST` |
| STORE-05 | reopen 持久化、session mark、载入记录在新 hostEpoch 下重入 EntityCatalog、非法参数/closed store/factory reset | TestReopenPersistenceAndSessionMark、TestInvalidArgumentsAndClosedStore、TestFactoryReset、TestLoadedRecordsReenterCatalogUnderNewEpoch | `PASS-HOST` |
| STORE-06 | HostRuntime 启动恢复：从 DB 先 publication→allocator→catalog→endpoint/fabric，失败不覆盖；旧 HomeKit SQLite 数据迁移 | HostRuntime phase 1 已从 StateStore LoadEntities、重启 460 checks；legacy importer + ledger 837（STORE-07）；**HostBridge `DXH_LEGACY_HOMEKIT_DB` 已在 ThreadMain（HostRuntime::Initialize 前）接 helper**；无自动探测/CLI/status 错误码/进程级实测；publication→allocator→endpoint 端到端未 | `PARTIAL` |
| STORE-07 | LegacyHomeKitImport：旧 HomeKit device/group/binding 只读导入、字段映射、ledger/SourceKey、重复合并、strict rollback、UID factory 回滚、guards/error；`RunLegacyHomeKitStartupImport` helper + HostBridge env wiring；`docs/LEGACY_HOMEKIT_MIGRATION.md` | `tests/test_state_store.cpp` 837（TestLegacyHomeKitImport* + `TestLegacyHomeKitStartupImportHelper`）；HostBridge wiring 只源码/build（SDK，host runner 无单测） | `PASS-HOST`（import/helper；env wiring source-only） |


### 7.3 CSPRNG 契约（`src/platform/SecureRandom.*`）

| ID | 契约 | 测试 / 证据 | 状态 |
|---|---|---|---|
| RAND-01 | `FillRandomBytes` 用 OpenSSL `RAND_bytes` 填字节；size=0 必须成功，null+非零 size 必须失败 | `test_secure_random`（16 字节非零、nullptr 0/1） | `PASS-HOST` |
| RAND-02 | `GenerateStableUid` 返回非零 128-bit；`GenerateHostEpoch` 返回 32 位大写 hex，均凭 CSPRNG | 1000 个 uid 互异且含非零字节、100 个 epoch 互异、长度/字符集断言（2306 checks） | `PASS-HOST`（概率性唯一性） |
| RAND-03 | RNG 失败可注入（fake RNG/失败注入）→ Generators 返回 nullopt + error；零 UID 重试路径可测 | 无 RNG 注入 seam；本轮未能触发 RAND_bytes 失败路径 | `MISSING`（G-02） |


### 7.4 DUWI Cloud API（`src/duwi/CloudApi.*` / `JsonValue.*`）

| ID | 契约 | 测试 / 证据 | 状态 |
|---|---|---|---|
| CLOUD-01 | JsonValue：全部 JSON 类型、严格 parse 错误、字符串/Unicode、对象顺序、数字原文保留、int64 边界、double round-trip | `test_cloud_api` TestJson* 6 组 | `PASS-HOST` |
| CLOUD-02 | Wire：HostLogin/GetDevices/GetDeviceGroups/GetRemoteLearnInfo/批量命令的 URL/query/headers/body/sign 字节；Go url.Values 编码；任意 Device.value 保留 | TestHostLoginWire、TestDeviceListWireAndParse、TestDeviceGroupsWireAndParse、TestRemoteLearnInfo、TestBatchCommandBodies | `PASS-HOST`（loopback HTTP server，fake keys/tokens） |
| CLOUD-03 | Auth lifecycle：10005→PUT /account/token→retry；10006→HostLogin→retry（含 token 接口返回 10006）；重试上限 3；本地 token 过期判定 | TestAccessTokenExpiredRetry、TestAuthRetryLimit、TestRefreshReturns10006TriggersRelogin、TestDirect10006TriggersRelogin、TestDirect10006ForAllBusinessMethodsF17、TestLocalTokenExpiry、TestTokenExpiryBoundary | `PASS-HOST`（10006 逐接口覆盖已补齐） |
| CLOUD-04 | 错误模型：HTTP 4xx/5xx→kProtocol（带 httpStatus）；非 JSON→kProtocol；业务 code 原样 kApi；transport→kTransport；missing/wrong aggregate→kProtocol（显式 null=空） | TestHostLoginErrorOutcomes、TestMalformedResponsesAndTransportErrors、TestDeviceGroupsWireAndParse | `PASS-HOST` |
| CLOUD-05 | **有意差异**（CD-01…CD-05）见 `docs/test/CLOUD_API_DIFFERENCES.md`：token body 带 refreshToken、10006 任意业务接口重登重试、remoteLearn 失败整调用失败、missing aggregate→kProtocol、本地 refresh 过期仅 kAuth | 登记文档；5 项均有直接断言（F-16/F-17 已补：`TestGetDevicesRemoteLearnFailureF16`、`TestDirect10006ForAllBusinessMethodsF17`） | `PASS-HOST`（差异全覆盖） |


### 7.5 StateMapper 契约（`src/host/DeviceStateMapper.*`）

| ID | 契约 | 测试 / 证据 | 状态 |
|---|---|---|---|
| SMAP-01 | 全 38 设备 type、14 group type、9-002 全部 6 个 remote 子型、4-001/4-002 binary 子型 → profile/state | TestDeviceTypeCoverage、TestSpecialSubtypes、TestGroupTypeCoverage | `PASS-HOST` |
| SMAP-02 | EntityState 全 optional 字段；strict wrong type/invalid enum/out-of-range；missing/null→nullopt；unknown key 忽略；partial Map/Apply/Merge 缺字段不覆盖、错误不改 destination；全部 ProfileId | TestCanonicalFields、TestWrongTypes、TestOutOfRange、TestPartialUpdates、TestNullAndUnknownKeys、TestAllProfileIdsHandled | `PASS-HOST` |
| SMAP-03 | record-level：SourceKey/name/online/profile/state/availability；group online true/false→online/offline、missing→unknown | TestRecordIdentityAndMetadata、TestGroupOnline | `PASS-HOST` |
| SMAP-04 | 声明的 7 项有意差异（missing switch→nullopt、strict enum/type、rounding、control 不合成 lift、group missing online→unknown、multi-param airQuality merged-state max、union 字段） | 见 `docs/test/STATE_MAPPER_DIFFERENCES.md`；`TestAirQualityDerivation` 等有直接断言 | `PASS-HOST`（差异已登记） |
| SMAP-05 | HostRuntime 接线（Map 输出 → EntityCatalog → endpoint）与从周数据写库 | 尚无 HostRuntime；mapper 是纯函数（不生成 stableUid/hostEpoch/revision） | `MISSING` |

### 7.6 AppConfig 契约（`src/platform/AppConfig.*`）

| ID | 契约 | 测试 / 证据 | 状态 |
|---|---|---|---|
| ACFG-01 | 必选段 duwiApiConfig/duwiRpsconfig/logHttpClientConfig；可选段 systemConfig/duwiSqliteConfig/duwiMqttBrokerConfig；缺段/缺字段报错；`duwiApiConfig.clientId` 仅 optional | TestFullConfig、TestOptionalSectionsAbsent、TestMissingSectionsAndFields、TestWrongTypes | `PASS-HOST` |
| ACFG-02 | `duwiApiConfig.appKey/secretKey`、`duwiRpsconfig.appKey/secretKey`、`logHttpClientConfig.secretKey` 都 AES-CBC 解密；base64；空 secret→kEmptySecret；坏 base64/cipher 错误；不泄漏密文 | TestInvalidBase64、TestBadCiphertext、TestEmptySecrets | `PASS-HOST` |
| ACFG-03 | YAML 子集：block map、quoted/plain scalar、单行数组、注释、CRLF；拒绝 block sequence/anchors/inline mapping 等（kSyntax） | TestInlineArrayVariants、TestQuotedScalarsAndComments、TestCrlfAndMissingTrailingNewline、TestSyntaxErrors、TestEmptyAndCommentOnlyDocument | `PASS-HOST` |
| ACFG-04 | 错误码/字段 detail 不带 secret；unknown keys 忽略；文件加载；MakeCloudApiOptions 输出 | TestUnknownKeysIgnored、TestLoadAppConfigFile、TestMakeCloudApiOptions、TestErrorNames | `PASS-HOST` |
| ACFG-05 | 无 env 默认路径 API（不按 DXH_ENV 找文件）；无 HostRuntime 接线/AppConfig 的 env 分支 | source 检查 + 测试（无 env helper）；HostRuntime 未接 | `MISSING`（集成） |


### 7.7 matter-capacity 预工作（host-only，348 checks；**不是 255 验收**）

| ID | 预工作 / 证据 | 状态 |
|---|---|---|
| CAP-PRE-01 | 4-cluster 静态上限移除：grep 无 `kMaxClustersPerEndpoint`；`mDataVersions` 改为 per-slot `std::array<std::vector<chip::DataVersion>, kMaxDevices>`；AddDevice 按 `emberAfClusterCountForEndpointType()` 分配，DataVersion span 与 cluster 数一致 | 源码已改；无 SDK 255 实测 |
| CAP-PRE-02 | `BridgeEndpointManager` 接入 `EndpointIdAllocator`（Acquire/Release/RestoreEndpointPublication；static_assert 预算=kMaxDevices）与 `EndpointPublicationJournal`（activate/retire callback + pending） | 源码已改；host 348 checks 只覆盖 allocator/journal/UniqueID |
| CAP-PRE-03 | 失败 rollback：SDK endpoint 创建失败 / BDBI 注册失败 → ClearSdkEndpoint、ResetSlotData、device endpointId 清空、allocator Release 保留 tombstone、GetLastAddError；失败不 produce publication | 源码已改；**无 SDK 级失败注入测试** |
| CAP-PRE-04 | 255 slot/boundary host tests：`tests/test_matter_capacity.cpp` 348 checks（255 active/256 capacity、id 300..554→555、0xFFFE、restore invalid no-change、publication journal、4 个 FNV UniqueID golden） | `PASS-HOST`（runner [13/26]） |
| CAP-PRE-05 | 独立 smoke（新 KVS，`timeout 25`）：启动日志 `Dynamic bridged endpoints: 255 slots ... endpointIds persist from 3 to 0xFFFE`；4 个 endpoint 3/4/5/6；ready；SIGTERM shutdown | `PASS`（4-device smoke；未触发 capacity exhausted 警告） |
| CAP-PRE-06 | 真正的 255 SDK 端点 / Descriptor/PartsList / 内存/资源 / Linux ARM / 控制器矩阵 | **`MISSING`**（见 CAP-01..12；不能以 348 checks 当 255） |
| CAP-PRE-07 | 旧文档漂移（已解决） | **已由 lead 修复并复核**（`docs/test/DOC_DRIFT.md` = RESOLVED）：AGENTS/ARCHITECTURE/DEVELOPER_GUIDE/README 的 3..257、4-cluster、最多 16 旧描述已消除；AGENTS 已补 Mock 6=Curtain 1；AGENTS.md:226 启动日志示例现为 discovered 4 device(s) 且含 Curtain 1 endpoint 6 (slot 3)；DESIGN 旧实现问题陈述保留 |


### 7.8 HostRuntime phase 1（`src/host/HostRuntime.*`；只同步云快照）

| ID | 契约 | 测试 / 证据 | 状态 |
|---|---|---|---|
| HR-01 | Initialize：StateStore Open+LoadEntities；新 hostEpoch（SecureRandom）；初始化不发事件；Stop flush+Close、可再 Initialize（新 epoch） | TestFirstSnapshotSyncAndRestart、TestRandomFactories、TestCloudFailuresKeepLastValidState | `PASS-HOST` |
| HR-02 | SynchronizeOnce：HostLogin（一次）→ GetDevices/GetDeviceGroups → mapper→catalog→StateStore；snapshot/事件；重复输入 no-op（revision/snapshot revision 不变） | TestFirstSnapshotSyncAndRestart、TestUpdatesMergeTombstonesAndResurrection、TestMappingAndIdentityFailures | `PASS-HOST` |
| HR-03 | 名称/online/state 更新与 partial merge；disappear→present=false + reappear 同 stableUid；isUse!=1 过滤；pending 不可发布 state 保留身份但不进 Snapshot/事件 | TestUpdatesMergeTombstonesAndResurrection、TestIsUseFilterAndPendingPublication | `PASS-HOST` |
| HR-04 | cloud/protocol/API/mapping/profile-change 失败保留最后有效记录、availability=stale、错误返回、下一轮重试；persistence 失败保留 dirty 并重试（FlushPendingWrites）；sink reentrancy/replacement；MakeHostRuntimeOptions 配置接线 | TestCloudFailuresKeepLastValidState、TestLoginFailureRetriedNextSync、TestPersistenceFailureAndRetry、TestEventSinkReentrancyAndReplacement、TestMakeHostRuntimeOptionsFromConfig | `PASS-HOST` |
| HR-05 | **Phase 1 范围之外（后续）**：RPS（phase 2 已补 297 checks→§7.11）；LAN UDP 回填（phase 3 已补 248 checks→§7.13）；MatterRuntime 第五波后 27/27-profile mapping 3368 checks→§7.16/§7.18/§7.19/§7.20/§7.21/§7.24；MQTT/LAN/UDP 高层；commands；后台事件循环；旧 HomeKit SQLite migration；candidateRemoved 保护；有界 outbox（phase-1 outbox unbounded） | lead 范围声明 + test header；RPS/LAN/mapping 已测，其他无实现 | `PARTIAL`（phase 2 RPS + phase 3 LAN + MatterRuntime phase1 mapping 已做） |
| HR-06 | 线程：HostRuntime 非线程安全、全部调用与 sink 在同一 host 线程；CloudApi 内部串行；不能在 Matter 线程用 Snapshot/sink | host header；尚无 Host 事件循环调度 | `PARTIAL`（单线程契约有文档，未接 loop） |


### 7.9 RPS WebSocket 客户端（`src/host/RpsClient.*`；host-only，352 checks）

| ID | 契约 / 限制 | 测试 / 证据 | 状态 |
|---|---|---|---|
| RPS-01 | 状态机 kDisconnected→kConnecting→kLinking→kBinding→kBound；LINK→BIND；wire 字节/注入 UUIDv4/time/lowercase md5 sign；BIND 凭据不可用（provider 缺/空/throw）→kFailure+kDisconnected，不发 BIND | TestRps… 成功/失败路径（test_rps_client.cpp） | `PASS-HOST` |
| RPS-02 | KEEPALIVE 文本每 keepAliveInterval（默认 20s）发送、incoming KEEPALIVE 忽略；readTimeout 默认 120s，超时→kFailure+kDisconnected；`&excision&` 在所有 JSON 解析前剥除 | Test…KEEPALIVE/timeout/excision | `PASS-HOST`（注入时间，loopback） |
| RPS-03 | `msg` null/absent 不产生 DeviceValue/GroupValue 事件，只 kProtocolWarning；wrong-state/unknown namespace/invalid JSON/non-success/business-before-bound 为 non-fatal warning；LINK/BIND 业务失败为 fatal；msg 非 null 任意 JSON 类型保留 | Test…protocol warnings / null msg | `PASS-HOST` |
| RPS-04 | 生命周期：Stop 唤醒 blocked Receive（握手等待/已 bound）、Stop 在 sink 内、Stop 后无 callback、Start 两次 false、Stop 后可再 Start、peer close/connect failure→kFailure+kDisconnected | Test…Stop/restart/peer close | `PASS-HOST` |
| RPS-05 | **限制**：本 suite 无 wss 专用 loopback（WebSocketClient 套件已有 TLS/wss 测试）；**无自动重连/backoff**（HostRuntime 负责）；int inbox **unbounded**（无背压）；Stop during in-flight Connect 可等最多 connectTimeout；callback 在 run thread 同步、sink 不得阻塞；getters thread-safe | header/RpsClient 源码 + test 说明 | `PARTIAL`（限制已记录，非缺陷） |
| RPS-06 | **HostRuntime 已接 RpsClient 源码 + phase 2 RPS suite（297 checks）已测**：`HostRuntimeOptions::rps`/`ApplyRpsEvent`/`DrainRpsEvents`；`tests/test_host_runtime_rps.cpp` 覆盖 297 checks；Matter 未接，其他限制见 §7.11 HRPS-06 | 源码 + `TestRpsConfigBindCredentialsAndLifecycle` 等 | `PASS-HOST`（297 checks；限制仍见 §7.11） |


### 7.10 MQTT 3.1.1 客户端（`src/duwi/MqttClient.*` / `MqttCodec.*`；host-only，749 checks）

| ID | 契约 / 限制 | 测试 / 证据 | 状态 |
|---|---|---|---|
| MQTT-01 | MQTT 3.1.1 wire：CONNECT/CONNACK、SUBSCRIBE/SUBACK、PUBLISH、PINGREQ/PINGRESP；remaining-length varint、incremental framing、严格畸形输入拒绝、长 payload | `tests/test_mqtt_client.cpp`（codec + loopback fake broker） | `PASS-HOST` |
| MQTT-02 | 每次 CONNACK 后五个 DUWI 订阅主题（QoS 0，一个 topic 一个 SUBSCRIBE）；QoS0 入站、QoS1 入站+PUBACK（onMessage 前发）；出站 PUBLISH QoS0；收到 raw topic+payload 不解析/不解密 | same | `PASS-HOST` |
| MQTT-03 | 自动重连 5s→60s 默认 backoff、可注入；**每次 reconnect 重新计算** DUWI clientId/username/password（`hostSequence` + current unixMillis）；Go AddBroker host:port plain TCP | same（凭据重算/重连路径） | `PASS-HOST`（loopback） |
| MQTT-04 | Stop 唤醒 blocked reader、DISCONNECT、CONNACK 拒绝、malformed server、Ping timeout | same | `PASS-HOST` |
| MQTT-05 | **限制**：无 TLS（与 Go AddBroker host:port 一致）、无 QoS2（入站 QoS2 拒绝）、无 Unsubscribe 公开 API、无离线队列、回调在 worker thread 且不可调用 Stop/destroy；**未接 HostRuntime/service** | header 注释 + 测试范围 | `PARTIAL`（限制已记录，非缺陷） |


### 7.11 HostRuntime phase 2 — RPS 状态回填（`tests/test_host_runtime_rps.cpp`，297 checks）

| ID | 契约 / 限制 | 测试 / 证据 | 状态 |
|---|---|---|---|
| HRPS-01 | `ApplyRpsEvent()` DeviceValue/GroupValue → StateMapper → EntityCatalog::ApplyState merge：缺字段保持、availability=kFresh、revision/事件、dirty 持久化；msg 数组/单对象/`value` 成员按序遍历 | TestPartialDeviceAndGroupUpdates、TestBoundSuccessAndMessageGate | `PASS-HOST` |
| HRPS-02 | strict gate：kBound 前 / kFailure / kDisconnected 后 / code!="success" / msg absent/null → 全部 skip；kProtocolWarning 不改变 bound view | TestBoundSuccessAndMessageGate | `PASS-HOST` |
| HRPS-03 | malformed msg/item、缺失/错误 deviceNo、DeviceGroupValue 当成 DeviceValue、unknown/ambiguous id、unknown state key、缺失 state、mapping error → stats+warnings only，不 crash | TestMalformedUnknownAndMappingErrors、TestAmbiguousDeviceIdIsSkipped | `PASS-HOST` |
| HRPS-04 | 持久化重启（新 hostEpoch、同 stableUid、loaded stale、kBound reset）；persistence failure → kPersistenceFailed、dirty 保留、事件 withheld、FlushPendingWrites 重试 | TestPersistenceRestartAndStop、TestPersistenceFailureAndRetry | `PASS-HOST` |
| HRPS-05 | AppConfig.duwiRpsConfig 的 url/appKey/secretKey 接线；CloudApi::SessionInfo() bindCredentials；HostLogin 成功后才 Start RpsClient，Stop 时停；host 线程 Drain、refused loopback 的 kFailure/kDisconnected 生命周期 | TestRpsConfigBindCredentialsAndLifecycle | `PASS-HOST` |
| HRPS-06 | **仍有限制**：无 WS 成功 bind E2E（RpsClient suite 352 覆盖）；无 MQTT/LAN/控制模式/commands/事件 loop/后台重连；RPS 只作用于 present catalog；队列无界；warnings 仅 HostRuntimeRpsResult 暴露 | lead 范围声明 + test header | `PARTIAL`（限制已记录） |


### 7.12 LAN UDP service（`src/host/LanUdpService.*`；host-only，571 checks / 17 test functions）

| ID | 契约 / 限制 | 测试 / 证据 | 状态 |
|---|---|---|---|
| LUDP-01 | wire frame：header/special/version/msgType/reserved、DeviceID/MessageID、payloadLenByteCount、AES ciphertext；unicast loopback 收 source IP/port/MessageID/DeviceID/msgType/raw/plaintext/json/ackRequested/heartbeat/stats；SendAck（MsgType2、同 MessageID、空 payload、heartbeat=true、无需 key）、SendHeartbeat（MsgType0 空 payload）；Start/Stop/restart、Start 校验错误 | `tests/test_lan_udp_service.cpp` | `PASS-HOST` |
| LUDP-02 | **默认严格 Go AES**：空 key 丢弃非空 payload（framesMissingKey），wrong/non-hex key 丢弃；decrypt 成功后再 JSON parse（失败计数不 crash）；空 payload 不需 key；`acceptPlaintextJson` **默认 false，仅测试显式打开** | same（strict/default + plaintext opt-in 路径） | `PASS-HOST` |
| LUDP-03 | ACK 成功仅在 matched **source IP + MessageID**（multicast 仅 messageId；任何 MsgType）；重发 300/600/900ms（默认 maxAttempts 4）→ timeout ~930ms；wrong MessageID 不成功；SendJsonWithAck 成功/超时/kStopped；retry 同 MessageID 且字节一致 | same（SendJsonWithAck success/timeout/retransmits） | `PASS-HOST` |
| LUDP-04 | 生命周期：Stop 唤醒 blocked ACK waiter、Stop from sink 不自 join 可 restart、destructor stop、idempotent Stop；畸形 datagram 计数后继续可服务；发送错误可观察（不泄漏 key） | same（Lifecycle/errors/malformed） | `PASS-HOST` |
| LUDP-05 | **限制**：不自动 ACK（调用者 SendAck）；不做 self-IP / DeviceID 过滤；无周期心跳、无设备表、无命令映射（HostRuntime 负责）；除 SendJsonWithAck 外无重试；无 ordering/persistence/dedupe 保证 | header + test scope | `PARTIAL`（限制已记录） |
| LUDP-06 | 可选 multicast probe（加入/发送失败打印 SKIP 不计 failure）；本机日志无 SKIP 行，571 checks 全过 | test optional multicast probe | `PASS-HOST`（可选） |
| LUDP-07 | **HostRuntime phase 3 已接 LanUdpService（device-only，248 checks）；Matter 未接**：HostRuntime 仍未做控制模式选路/ACK 心跳发送/终端发现/commands/事件 loop | 见 §7.13 | `PARTIAL`（已接，功能不完整） |


### 7.13 HostRuntime phase 3 — LAN 状态回填（`tests/test_host_runtime_lan.cpp`，248 checks）

| ID | 契约 / 限制 | 测试 / 证据 | 状态 |
|---|---|---|---|
| HLAN-01 | Go device-command payload `{type,data{sequence,route,property}}` → `DeviceStatusSyncEvent{DeviceNo=sequence-route, Property}` → MapDeviceValue(profile, property) → EntityCatalog::ApplyState partial merge（未知 key 忽略、availability=kFresh、revision/事件/persist） | TestLanDeviceStateUpdates | `PASS-HOST` |
| HLAN-02 | 所有 Go IsDeviceCommandType 接受；non-device 命令（sys.reply / terminal.host）skip；**self-IP（非 loopback）过滤 + DeviceID == sendDeviceId（默认 FFFFFFFFFFFF）过滤** + Go heartbeat(msgType 2 + 空 payload)/空 payload；坏 JSON/坏 command/未知或 ambiguous id/mapping error → counters+warnings only | TestLanFiltersAndGate、TestLanMalformedCommandsAndUnknownIds、TestLanAmbiguousDeviceNo | `PASS-HOST` |
| HLAN-03 | Stop 后事件 kNotInitialized；Stop+Initialize（new hostEpoch）后 state/stableUid/event sink/SQLite 持久，loaded kStale 直到 next accepted update；persistence failure → kPersistenceFailed + dirty retained + event withheld → FlushPendingWrites 重试 | TestLanPersistenceRestartAndStop、TestLanPersistenceFailureAndRetry | `PASS-HOST` |
| HLAN-04 | 生命周期：options.lan 可选；只有 HostLogin 成功且 CloudApi SessionInfo().lanSecretKey 非空才 Start LanUdpService（login 失败/空 secret 不 start）；callback 线程只入队，DrainLanEvents() 在 host 线程应用；Stop join 并清 port | TestLanOptionsLifecycleAndQueue | `PASS-HOST` |
| HLAN-05 | **仍有限制**：**LAN device only（无 group LAN path）**；未做控制模式选路、ACK/心跳发送、终端/发现、commands、事件 loop；Matter 未接 | lead 范围 + test header | `PARTIAL`（限制已记录） |


### 7.14 DeviceCommandBuilder — cloud 控制命令（`src/host/DeviceCommandBuilder.*`；host-only，4614 checks）

| ID | 契约 | 测试 / 证据 | 状态 |
|---|---|---|---|
| CB-01 | 38 device type（含 9-002 六子型、4-001/4-002 binary window 子型）、14 group type、27 ProfileId 全部 covered；每个 accepted command list 是 exact compact JSON golden（`{"code":...,"value":...}` 与 value 类型/顺序） | TestDeviceTypeCoverage、TestSpecialSubtypes、TestGroupTypeCoverage、TestAllProfileIdsCovered、Test*Goldens | `PASS-HOST` |
| CB-02 | per-profile capability matrix (27×10 sweep)、unsupported action、missing field、out-of-range、invalid enum、multi-field order；structured errors with field，无 pseudo command；group 输出复用同一 device builder | TestFieldSweep、TestUnsupportedActions、TestMissingAndUnknown、TestRangeAndInvalidEnums、TestErrorNames、TestGroupUsesSameBuilder | `PASS-HOST` |
| CB-03 | C-04 语义修正：ventilation kManual→`fa_work_mode "manual"`、kAuto→`"auto"`（按名；不采用 Go numeric write 的反向映射）；window 扩展：`control` 含 `"stop"`（Matter StopMotion；Go only control_percent）、tilt raw=+90、binary only windowMotion | TestVentilationGoldens、TestWindowGoldens | `PASS-HOST` |
| CB-04 | 不复制 ColoredLight 300ms/snapshot 去重：builder 纯函数（不读 clock/state）、same request 重复产出、same-value/remote key 不吞；**RemoteKeyForm 由调用方选，默认 kCustomKeyCode**（kRemoteExecute 为 LAN shape） | TestLightGoldens、TestRemoteGoldens、header | `PASS-HOST` |
| CB-05 | sensor 等无可控 profile → kUnsupportedProfile（8 sensor profiles；group-only passed to BuildDeviceCommands / device-only to BuildGroupCommands）；kUnknownProfile/kUnsupportedAction/kMissingField/kOutOfRange/kInvalidValue error 语义 | TestUnsupportedActions、TestRangeAndInvalidEnums、TestErrorNames | `PASS-HOST` |
| CB-06 | **HostRuntime phase 4 已接 DeviceCommandBuilder（221 checks）**：`ExecuteCommand` 使用 builder；builder 自身仍无 I/O/transport/clock；限制见 §7.15 | TestCommandWireBodiesAndAcceptedDoesNotChangeState | `PASS-HOST` |


### 7.15 HostRuntime phase 4 — 命令提交（`tests/test_host_runtime_commands.cpp`，6 test functions / 221 checks）

| ID | 契约 / 限制 | 测试 / 证据 | 状态 |
|---|---|---|---|
| HC-01 | `ExecuteCommand` **同步 host 线程阻塞**（device 与 device group）；DeviceCommandBuilder→CloudApi batch body（houseNo、deviceNo / deviceGroupNo、commands 字段/顺序）、requestId 透传/生成、accepted | TestCommandWireBodiesAndAcceptedDoesNotChangeState | `PASS-HOST` |
| HC-02 | **成功仅 accepted，不改 EntityState / revision / availability / present / outbox / event sink**；builder error→kUnsupported（profile/action）或 kRejected（missing/range/invalid），不 HTTP；unknown stableUid/pending/tombstone/not-init 各 distinct status | TestBuilderValidationRejections、TestUnknownPendingTombstoneAndNotInitialized | `PASS-HOST` |
| HC-03 | CloudApi 业务 error→kRejected（kApi+code）、transport/protocol→kIndeterminate；state/revision/events 不变、requestId 保留 | TestCloudFailuresAndRequestIds | `PASS-HOST` |
| HC-04 | `SubmitCommand` **单 worker**：validation on host thread、CloudApi on worker、completion 只从 `DrainCommandCompletions()` 在 host thread 取；FIFO；validation error 走同一 completion 队列；Stop 时 blocked command + queued 第二条都 complete，**Stop join worker、Stop 后 Drain 仍可取**，Stop 后 Submit 返回空 | TestAsyncSubmitAndDrain、TestSubmitWhileWorkerBlockedThenStop | `PASS-HOST` |
| HC-05 | **限制**：无 deadline/timeout/取消/幂等；无控制模式/LAN/MQTT 命令；无事件 loop；成功 accepted 仍不改 state/revision/availability/outbox | lead 范围 | `PARTIAL`（限制已记录） |


### 7.16 MatterRuntime phase 1 — mapping（第五波后 27/27 个 profile enumerator；`src/bridge/MatterRuntime.*` / `MatterRuntimeMapping.h`）

| ID | 契约 / 范围 | 测试 / 证据 | 状态 |
|---|---|---|---|
| MTR-01 | 第五波后 **27/27 个 profile enumerator** 的 record→DeviceDescriptor mapping：原 kOnOffLight/kTemperatureSensor/kWindowCoveringPosition + kSwitch/kOutlet/kDimmableLight/kWindowCoveringHorizontalTilt/kWindowCoveringVerticalTilt（→kWindowCoveringTilt）+ kColorTemperatureOnlyLight/kDimmableColorTemperatureLight/kColorLight + kThermostat/kHeater/kVentilation + kHumiditySensor/kLightSensor/kCarbonDioxideSensor/kAirQualitySensor/kOccupancySensor/kMotionSensor + kWindowOpener/kWindowCoveringBinary/kRemoteSwitch/kRemoteLight/kRemoteWindow/kMultiParameterSensor/kOnOffGroup；DeviceKindForProfile、IsRecordReachable、缺失 state/invalid range、温度 centi range、window lift 反向 `(100-open)*100`、target fallback、motion enum switch、physicalId = ToUniqueId(stableUid) | `tests/test_matter_runtime_mapping.cpp` 3368 checks、`run_matter_runtime_mapping_test.sh` | `PASS-HOST` |
| MTR-02 | MatterRuntime wiring：`Initialize`/`Shutdown`/`SetCommandSink`、`ApplySnapshot`/`ApplyRecord`、`PostApplyRecord`/`PostApplySnapshot`（ScheduleWork 到 Matter 线程）、`GetStats`；stableUid 是唯一 identity（UniqueID=ToUniqueId(record.stableUid)，不调用 MakeStableUniqueId）；snapshot 全量 retire 缺席端点、ApplyRecord 不删无关；revision 旧记录忽略/hostEpoch 重置；reachable=false；缺 mandatory state 不发布，已有保持 last valid；idempotent | 源码 header + `src/app/BUILD.gn` 已加源；lead build.sh exit0 + 本轮独立 build.sh exit0（ninja no work）；**无 SDK 语义单测** | `PARTIAL`（源码/build，无 SDK 测） |
| MTR-03 | 组合根 phase 1 已接（§7.17）；**wave5 后 27/27 non-Unknown profile 均 mapping**；group records 限 11 个 IsGroupProfile；控制器/255/ARM 未验证；Post* work 线程无 SDK 测 | lead 范围 + test header + §7.18–§7.24 | `PARTIAL` |
| MTR-04 | 3368-check suite **只测 SDK-free mapping**（含第一至第五波 conversions 与 commands），不 exercise MatterRuntime / connectedhomeip endpoint stack | 测试 header 自述 | —（范围说明） |


### 7.17 组合根 phase 1 — HostBridge（`src/app/HostBridge.*`；host + app 源码/构建、无专门 SDK 单测）

| ID | 契约 / 范围 | 测试 / 证据 | 状态 |
|---|---|---|---|
| CR-01 | 真实 path 配置：`HostBridge::AppConfigPath()` = `$DXH_APP_CONFIG`（非空）或 `/etc/hostconfig/appconfig.yaml`；HostConfig 只用 `LoadDefaultHostConfig()`；两者可加载→HostRuntime+MatterRuntime path，否则 legacy MockDeviceAdapter；真实 path Start 失败不 fallback mock | 源码 + `run-composition-root-mock.log`：无配置时 `HostConfig not loadable ... code=1 ... /etc/hostconfig/hostconfig.yaml ... using the legacy MockDeviceAdapter path`；4 mock endpoint 3/4/5/6；ready/shutdown | 无配置 smoke `PASS`；真实 path 配置未在本机配通 |
| CR-02 | **host worker 线程独占 HostRuntime**：初次 `SynchronizeOnce`；**200ms tick**；**30s** 失败重试；Matter 线程不做 HostRuntime/SQLite | HostBridge.cpp 常量 200ms/30s；head 文档；无独立单测 | 源码（`PARTIAL`） |
| CR-03 | **Matter 线程 500ms timer 只拉 `TakePendingEndpointPublicationChanges()` → host queue**，不触 HostRuntime/SQLite | HostBridge.cpp `kPublicationTimerMs=500`；head | 源码（`PARTIAL`） |
| CR-04 | 启动顺序：**先恢复 endpoint publications 再 ApplySnapshot**（LoadEndpointPublications → active/inactive 全部 restore → 再 ApplySnapshot）；event sink→`MatterRuntime::PostApplyRecord`；command sink→host queue→`SubmitCommand`；completion/DrainRps/DrainLan 在 host worker | recovery suite 62 checks + HostBridge.cpp | 恢复序列 `PASS-HOST`（SDK-free allocator 模拟，BridgeEndpointManager 需 SDK 未直接测） |
| CR-05 | publication 持久化 active/inactive：HostRuntime `LoadEndpointPublications`、`SaveEndpointPublication`、`SetEndpointPublicationActive`（真实 SQLite） | `tests/test_endpoint_publication_recovery.cpp` 62 checks（重启同 stableUid 同 id、retired id 不复用） | `PASS-HOST` |
| CR-06 | **Stop 顺序**：停 publication timer→交完 journal→join host worker（`HostRuntime::Stop`）→清 command sink→`MatterRuntime::Shutdown`；teardown 产生的 publication change 丢弃 | HostBridge.h/cpp | 源码（`PARTIAL`） |
| CR-07 | 构建：`src/app/BUILD.gn` 接 v2 host/duwi/platform 源 + SQLite/BoringSSL TLS sources/cflags；BoringSSL cast/#if 适配；**Security TLS 未降级**；独立 `build.sh` exit0；HostBridge.cpp.o/MatterRuntime.cpp.o 存在 | `docs/test/logs/build-composition-root.log`；binary 01:22:25 > HostBridge 01:22:19 | `PASS`（build） |
| CR-08 | **限制**：成功后无周期 resync；命令完成目前只日志；控制模式/MQTT/ARM 未做；**OTA OtaBootGate 已可选接 HostBridge（DXH_OTA_ROOT；未用真实配置跑 smoke）**；admin HTTP 已有（§7.22）；27/27 profile mapping 有但无 controller；真实 path 端到端未在无配置本机验证 | lead 范围 + 源码 | `PARTIAL` |


### 7.18 Matter profile 第一波 — Switch / Outlet / Dimmable Light / WindowCovering Tilt

| ID | 新增 / 范围 | 测试 / 证据 | 状态 |
|---|---|---|---|
| MFW-01 | 新增 mapping/template：**kSwitch→0x010F**（Mounted On/Off Control v1）+BridgedNode；**kOutlet→0x010A**（On/Off Plug-in Unit v1）；**kDimmableLight→0x0101**（Dimmable Light v1）+LevelControl；**kWindowCoveringHorizontalTilt/VerticalTilt→4-003/4-004**（0x0202 Window Covering v1，Lift+Tilt FeatureMap 0x17，Type 8，EndProductType 12/11，都映射 kWindowCoveringTilt）；原 3 profile 不变 | `tests/test_matter_runtime_mapping.cpp` 3368 checks；`out/profiles-evidence/SUMMARY.md` | `PASS-HOST` |
| MFW-02 | DimmableLight：onOff+brightnessPercent required；brightness 1..100→LevelControl.CurrentLevel（1→1、50→126、99→251、100→254），0→currentLevel=nullopt（OnOff=false 承载；first level 1）；tilt：lift+tiltDegrees required，tilt -90→0 / 0→5000 / 90→10000 往返；新 UnitConversions helpers；CommandRequest 新 brightnessPercent/tiltDegrees → HostBridge→DeviceCommandRequest；WindowCovering 委托 tilt | mapping 3368 + `out/profiles-evidence/SUMMARY.md` | `PASS-HOST` |
| MFW-03 | ZAP：endpoint2 WindowCovering 加 TargetPositionTiltPercent100ths(12)、CurrentPositionTiltPercent100ths(15)、GoToTiltPercentage(8)；FeatureMap 5→0x17；**generate.py 重生成 `.matter`，未手改生成物**（SUMMARY 报 diff 5 lines；`out/profiles-evidence/zap-generate.log`） | lead evidence；`git diff` 对旧 baseline 不可直接比较 | 证据复核通过 |
| MFW-04 | build/smoke evidence 已复核：`out/profiles-evidence/build.log` exit0（编译 2 objects + link）；4 个 seeded real-path smoke（switch/outlet/dimmable/tilt）endpoint 42 `added=1 ... failed=0`；mock smoke 4 device→3/4/5/6；scripts/test 43/1009/57/37；run-host-tests mapping 3368/Host test entry OK；本轮独立 `docs/test/logs/build-profiles.log` exit0（gn 6405 targets/613 files、ninja no work）；无 chip-tool/controller/ARM | `out/profiles-evidence/SUMMARY.md` + logs + 本轮 runner 26 步 | `PASS`（evidence review） |
| MFW-05 | **wave5 后 27/27 non-Unknown profile 均支持**（group records 限 11 个 IsGroupProfile）；无其他 unsupported profile；仍无 controller/ARM | SUMMARY-wave5 / §7.24 | 全部覆盖（host mapping） |
| MFW-06 | **phase1 缺口（继承）**：所有 DeviceTypeList revision 仍 1；Identify/Groups/Scenes 未暴露；OnOff FeatureMap 不在 dynamic metadata；Generated/AcceptedCommandList/AttributeList 不暴露；LevelControl 跳 OnOffTransitionTime 等；tilt 方向为工程选择需 Gate3；无 chip-tool/controller/ARM | SUMMARY | `PARTIAL` |


### 7.19 Matter profile 第二波 — C-01 CT-only / 3-003 Dimmable CT / C-02 Color

| ID | 新增 / 限制 | 测试 / 证据 | 状态 |
|---|---|---|---|
| W2-01 | **C-01** kColorTemperatureOnlyLight (3-002) → **0x0100 On/Off Light** + ColorControl(CT-only)，**无 LevelControl**；required onOff+colorTemperatureKelvin；CT FeatureMap/ColorCapabilities 0x10、ColorMode/Enhanced=2、物理范围 1..65279、StartUp null | mapping 3368；`SUMMARY-wave2.md` | `PASS-HOST` |
| W2-02 | **3-003** kDimmableColorTemperatureLight → **0x010C Color Temperature Light** + LevelControl + ColorControl(CT-only)；同 CT 参数、brightness 同 DimmableLight 映射 | mapping 3368；smoke-dimmable-ct | `PASS-HOST` |
| W2-03 | **C-02** kColorLight (3-004..006) → **0x0101 Dimmable Light** + LevelControl + ColorControl(**HS+XY only**)；ColorCapabilities/FeatureMap 0x9，无 CT attrs/commands，**不冒充 0x010D**；ColorMode mirror；CT/color commands 分别 4 / 12 | mapping 3368；smoke-color | `PASS-HOST` |
| W2-04 | HS↔XY 换算（sRGB/D65→XYZ→xy）`HsvColorToMatterXy`/`MatterXyToHsvColor`、`MatterHueToDegrees`/`MatterSaturationToPercent`；round-trip ±1，saturation 0=D65；`CommandRequest` 新 colorTemperatureKelvin/color→HostBridge→DeviceCommandRequest；ColorControl external write | mapping TestColorXyConversions 等；`SUMMARY-wave2.md` | `PASS-HOST` |
| W2-05 | ZAP endpoint2 加完整 **ColorControl 26 attrs/19 commands**（generate.py；FeatureMap default 0x1F、revision 9），ember server + external attributes；颜色 smoke 均 endpoint 42 `added=1 failed=0`；build exit0；host tests 3368 0 failure | `SUMMARY-wave2.md` + `wave2-*.log`；本轮 runner 26 步 OK | `PASS`（evidence review） |
| W2-06 | **限制**：C-01/C-02 认证债（额外 ColorControl 挂在 0x0100/0x0101）；StartUpColorTemperatureMireds null；HS/XY ember 写入可能产生中间态 host color 命令（最终值正确）；XY 输入量化到 canonical HS；ColorMode mirror；DeviceTypeList revision 仍 1；Identify/Groups/Scenes、AcceptedCommandList/AttributeList 不暴露；无 chip-tool/controller/ARM | SUMMARY-wave2「Limits / debt」 | `PARTIAL`（限制已记） |


### 7.20 Matter profile 第三波 — Thermostat 5-001 / Heater 5-002 / Ventilation 5-003

| ID | 新增 / 限制 | 测试 / 证据 | 状态 |
|---|---|---|---|
| W3-01 | **Thermostat 5-001** → `0x0301` Thermostat + `0x0013` BridgedNode；LocalTemperature(nullable)、OccupiedCooling/HeatingSetpoint、MinSetpointDeadBand、ControlSequenceOfOperation、SystemMode、FeatureMap **0x23** (HEAT/COOL/AUTO)、SetpointRaiseLower；ControlSequence CoolingAndHeating 0x04；SystemMode Off0/Auto1/Cool3/Heat4 | mapping 3368；wave3-smoke-thermostat | `PASS-HOST` |
| W3-02 | **C-03**：两个 occupied setpoint 读同一 target；写任一个→target（两读同值）且只发一个 `targetTemperatureCentiC`；写等值 no-op（把 ember deadband0 的 cooling/heating 两次 Set 折叠成一次）；MinSetpointDeadBand 读 0（非零写→ConstraintError）；ControlSeq 固定值。**C-09**：无 temperatureCentiC 时 LocalTemperature=null（不复制 target），有则 int16 range 内报告 | mapping 3368；SUMMARY-wave3 | `PASS-HOST` |
| W3-03 | **Heater 5-002** → 同 `0x0301`，HeatingOnly attribute set；FeatureMap 0x1；ControlSeq HeatingOnly 0x02；SystemMode 仅 Off/Heat（Cool/Auto 拒：kInvalidState / ConstraintError）；OccupiedHeatingSetpoint→targetTemperatureCentiC；无 cooling setpoint/deadband | mapping 3368；wave3-smoke-heater | `PASS-HOST` |
| W3-04 | **Ventilation 5-003** → `0x002D` Air Purifier + `0x0013`；OnOff + **FanControl**（code-driven，FanControl delegate）；FanModeSequence 4 OffHighAuto；**manual→High**；off→Mode0/Percent0/Current0/OnOff false；manual→3/100/100/true；auto→5/null/100/true；FeatureMap 0x2 AUT；Step→Failure；controller fan delegate On→host mode | mapping 3368；wave3-smoke-ventilation-{off,manual,auto} | `PASS-HOST` |
| W3-05 | **AddDevice 初始化 bug fix**：`mDevices[slot]`/`mStableUids[slot]` 必须在 `emberAfSetDynamicEndpoint` 前发布——dynamic cluster init 会读 external attribute callback；修复前 FanControl FeatureMap=0/sequence OffLowHigh。失败路径 ResetSlotData；回归 Dimmable/CT-only/Color/tilt smoke 仍 added=1 failed=0 | SUMMARY-wave3 + smoke logs；本轮 wave3 runner 26 步通过 | `PASS`（fix verified by smoke） |
| W3-06 | ZAP endpoint2 加 **Thermostat** attrs+SetpointRaiseLower 与 **FanControl** attrs；generate.py 重生成 `.matter`（delta ~920 lines）；wave3-build exit0；wave3-host-tests 3368；wave3-test-sh exit0；wave3 smoke thermostat/heater/vent+旧 profile regression | `out/profiles-evidence/SUMMARY-wave3.md` + `wave3-*.log` | `PASS`（evidence review） |
| W3-07 | **限制**：C-03 依赖相等 setpoint+deadband0；C-09 LocalTemperature nullable；dynamic endpoint cluster functions=NULL → SDK pre-attribute-changed callback 不跑，validation 由 external write handler；FanModeSequence OffHighAuto+manual→High 是 C-04 工程选择（Gate3）；mirror 乐观：拒绝时可能保持请求值直到下个 host record；DeviceTypeList rev1/Identify/Groups/Scenes；无 chip-tool/ARM；5-002 仍是 0x0301 HeatingOnly（无独立类型） | lead 范围 + SUMMARY-wave3 | `PARTIAL` |
| W3-08 | **wave3 时 unsupported（wave4 补 sensors，wave5 补至 27/27，见 §7.21/§7.24）** | SUMMARY-wave3/4/5 | 已补全 |


### 7.21 Matter profile 第四波 — 六传感器（Humidity / Light / AirQuality / CO2 / Occupancy / Motion）

| ID | 新增 / 限制 | 测试 / 证据 | 状态 |
|---|---|---|---|
| W4-01 | **Humidity 7-002** → `0x0307` Humidity Sensor + `0x0013`；RelativeHumidityMeasurement MeasuredValue 0..10000（0.01%RH，Min0/Max10000；>10000 invalid） | mapping 3368；wave4-smoke-humidity | `PASS-HOST` |
| W4-02 | **Light 7-003** → `0x0106` Light Sensor；IlluminanceMeasurement（10000*log10(lux)+1；min1/max65533；missing/negative/too-large invalid） | mapping 3368；wave4-smoke-light | `PASS-HOST` |
| W4-03 | **AirQuality 7-007** → `0x002C` Air Quality Sensor + AirQuality（C-11 表：Excellent1…Poor5，FeatureMap FAIR/MODERATE/VERYPOOR 0x7） | mapping 3368；wave4-smoke-airquality | `PASS-HOST` |
| W4-04 | **CO2 7-006** → `0x002C` + AirQuality + CarbonDioxideConcentrationMeasurement（MEA only, Air, PPM；min0/max10000；FeatureMap 0x1）；**C-07**: co2Ppm≤1000→AirQuality Good 1，>1000→Poor 4，独立于 HAP airQuality 字段；缺失 co2Ppm 不发布新端，已有保持 last valid | mapping 3368；wave4-smoke-co2 | `PASS-HOST` |
| W4-05 | **Occupancy 7-008 / Motion 7-009** → `0x0107` Occupancy Sensor；OccupancySensing PIR FeatureMap 0x202/SensorType PIR/bitmap0x01；`bool→Occupancy bit0`；**替换 codegen 注册实例**（Unregister→注册 PIR cluster；shutdown清理；日志 benign-if-SDK-changes） | mapping 3368；wave4-smoke-occupancy/motion | `PASS-HOST` |
| W4-06 | **profile 20/27**；code-driven RH/Light cluster init；AirQuality 自建 instance；ZAP 加六组 cluster via generate.py（wave4-zapgen-*.log）；wave4 smoke + 全 20 profile regression 都 added=1 failed=0；build exit0 | `SUMMARY-wave4.md` + `wave4-*.log`；本轮 runner 26 步 OK | `PASS`（evidence review） |
| W4-07 | **wave4 时 unsupported；wave5 已补 kMultiParameterSensor/remotes/WindowCoveringBinary/WindowOpener/kOnOffGroup（§7.24）**。wave4 留下的限制仍：min/max 与 AQ feature set 固定；CO2 AQ 仅 C-07 阈值；OccupancySplice workaround；DeviceTypeList rev1/Identify/Groups/Scenes 缺口；无 chip-tool/ARM | SUMMARY-wave4/5 | 历史 / 见 §7.24 |

### 7.22 OPS local admin HTTP（round 2；`src/app/LocalAdminHttp.*` + `MatterAdmin.*`；host suite **472 checks**）

| ID | 契约 / 审查 | 测试 / 证据 | 状态 |
|---|---|---|---|
| LA-01 | 默认/组合根 **127.0.0.1 loopback**；`DXH_ADMIN_TOKEN` 强制、空 token `Start()` 在 socket/bind 前拒绝或 HostBridge 根本不启动 listener | 源码，`TestNoTokenRefusesStart`；独立 runner [24/26] | `PASS-HOST`（HostBridge env gating 无独立单测） |
| LA-02 | **所有路由**（含 round2 新路由）先认证；无/错/Basic/空 Bearer/多字符 token→401，回调不调用；constant-time 比较；无 CORS；`WWW-Authenticate: Bearer`；token 不记日志 | `TestAuthRoutesAndStatus` 等；未认证 onboarding/fabrics/fabrics-remove/factory-reset 也 401+callback 0 | `PASS-HOST` |
| LA-03 | 请求面有界：header/body/io 超时、Transfer-Encoding/重复 Content-Length 拒绝、畸形→400、431/413/415/408 后可继续服务 | `TestLimitsAndRecovery`、`TestDisconnectRecovery` | `PASS-HOST` |
| LA-04 | 路由：`/health`、`/api/status`、GET/POST `/matter/commissioning-window`、**GET `/matter/onboarding`**、**GET `/matter/fabrics`**、**POST `/matter/fabrics/remove`**、**POST `/matter/factory-reset`**；`/homekit/pin`→**404**；无 OTA/migration HTTP 路由；GET-only/POST-only 方法限制 | 472 suite auth+path；route 表源码 | `PASS-HOST` |
| LA-05 | **Onboarding 200**：真实 SDK `SetupPayload` 编码的 base38 QR string + manual pairing code + discriminator/vendor/product/commissioned/windowState；**`payloadAvailable` 与 `usable` 分开**（窗口关闭时 payloadAvailable 可 true 而 usable=false）；生成失败 payloadAvailable=false，不伪造 | `TestAuthRoutesAndStatus`：window closed → payloadAvailable=true, usable=false；window open → usable=true；POST→405 | `PASS-HOST` |
| LA-06 | **Fabrics**：GET 200 list（fabricIndex/十进制字符串的 64-bit IDs/vendorId/label/count）。Remove 必须 `{"fabricIndex":N,"confirm":"remove-fabric-N"}`，index 1..254 整数，confirm 精确绑定同 index，unknown field 拒绝；缺/错 confirm→400 且不调用 callback；成功→200 removed/remaining | `TestFabricAdminRequestParsing`、`TestAuthRoutesAndStatus`；删除成功后 `ExpireAllSessionsForFabric(index)`，失败不调用 | `PASS-HOST`（SDK 调用本身无 host 单测） |
| LA-07 | **Factory reset**：必须 exactly `{"confirm":"factory-reset-matter"}`（固定短语，非 index-bound）；缺/错/额外字段→400 且 callback 0；成功→**202** scheduled；实际 scope=`matter-sdk-fabric-table`：SDK fabric table + delegates 的 ACL/group/session；**Darwin `ConfigurationMgr().InitiateFactoryReset()` no-op；不清 Host SQLite、endpoint publication registry、endpoint-id history、cloud binding** | 472 suite `TestAuthRoutesAndStatus`/`TestFabricAdminRequestParsing`；范围来自 HostBridge/MatterAdmin 代码；**SDK 操作无 host 单测** | `PARTIAL`（范围如实；SDK 未独立复跑） |
| LA-08 | `MatterAdmin`：ScheduleWork 到 Matter 线程 Query/Open/Close/Onboarding/ListFabrics/Remove/FactoryReset；错误区分 unavailable/invalidTimeout/alreadyOpen/sdk/scheduler/timeout/cancelled/fabricNotFound；factory reset 后验证 FabricCount==0，不把失败当成功 | HostBridge/MatterAdmin 源码（host suite 用 fake callback）；lead 报 real SDK commissioning-window smoke 成功但 **out/ 无落盘日志、本轮未独立复跑** | `PARTIAL` |
| LA-09 | **限制/残余**：HTTP 明文仅 loopback；无 rate limiting/持久审计（仅 ChipLog）；单测不含 HostBridge env gating；factory reset 不清 Host 数据；onboarding 200 可能 usable=false（window closed）；factory reset 是固定短语（可重放；依赖 token）；无 `/homekit/pin`；无 OTA/migration 路由；profile 27/27（controller/ARM 未） | `LOCAL_ADMIN_SECURITY_REVIEW.md`；472 checks 独立复跑 | 已记录 |

### 7.23 OTA 单二进制 staging / 验证 / 回滚（`src/platform/OtaManifest.*`、`OtaInstaller.*`；1888 checks）

| ID | 契约 / 限制 | 测试 / 证据 | 状态 |
|---|---|---|---|
| OTA-01 | manifest 严格解析 `dxh-ota-v1`（version/size/sha256/signature）；SHA-256 已知答案；Ed25519 RFC8032 已知答案；pinned key fail-closed；无 key 默认拒绝（`kMissingPublicKey`）；hash-only 必须显式 `requireSignature=false` | TestSha256KnownAnswers、TestEd25519KnownAnswer、TestManifestParseAndSerialize、TestManifestTrustPolicy | `PASS-HOST` |
| OTA-02 | Stage：流式 reader、size/sha 校验、截断/超长/坏摘要/过大/读错误/非法 manifest、不可写；reuse 幂等；staging 不改变 current；失败清理 | TestStageRejectionsKeepCurrent、TestActivateRejections、TestFailureEdges | `PASS-HOST` |
| OTA-03 | Activate/ConfirmHealthy/Rollback/RecoverAtBoot：原子 symlink（previous/current）、旧镜像 inode/bytes 不变、trial boot 计数/超限自动回滚、显式回滚、损坏 current 恢复、重启后清理 staging | TestStageActivateConfirmAndRunningBinary、TestTrialBootCountAndAutoRollback、TestExplicitRollback、TestRecoveryFromDamage、TestRecoveryCleanup | `PASS-HOST` |
| OTA-04 | fork+`_exit(86)` 掉电注入覆盖每个 OtaFaultPoint（stage/activate/confirm/rollback/auto rollback/boot restore），新 installer RecoverAtBoot 不 kError、回到最后已知良好 release、旧镜像摘要不变、staging 清空 | TestFaultInjection* 五组 | `PASS-HOST` |
| OTA-05 | **范围/限制**：HostBridge 可选接 `OtaBootGate`（`DXH_OTA_ROOT`；补丁在 legacy import 前，`/api/status` 增加 ota 对象）；**无**下载/云 OTA worker、systemd、LocalAdmin OTA 控制路由/进度；无生产 pinned key/key rotation/anti-downgrade/多签/GC/并发锁；每次启动不重算 hash；HostBridge 接线仅编译验证，未用真实配置跑带 DXH_OTA_ROOT smoke | `docs/OTA.md` §6 | `PARTIAL` |
| OTA-06 | 证据：`tests/test_ota.cpp` 1888 checks（本轮独立复跑 0 failure；含 OtaBootGate）；`tests/run_ota_test.sh` [25/26]；`docs/OTA.md`；未做 Linux ARM/systemd/真实掉电 | 独立 runner [25/26]；本机为 macOS fork 注入 | `PASS-HOST`（host only） |



### 7.24 Matter profile 第五波 — 27/27 补全（WindowOpener / WindowCoveringBinary / Remotes / MultiParameterSensor / OnOffGroup / group records）

| ID | 新增 / 限制 | 测试 / 证据 | 状态 |
|---|---|---|---|
| W5-01 | **27/27 non-Unknown profile** 有 mapping：新增 kWindowOpener→既有 position template；kWindowCoveringBinary→0x0202 LF-only FeatureMap 0x1；kRemoteSwitch→0x010F、kRemoteLight→0x0100（per-endpoint CommandHandlerInterface，仅 On/Off/Toggle；record 无 state、mirror 是最后 accepted 不是设备状态）；kRemoteWindow→0x0202 LF-only（仅 UpOrOpen/DownOrClose）；kOnOffGroup→0x010A group-only | mapping 3368；wave5-* smoke | `PASS-HOST` |
| W5-02 | kMultiParameterSensor 7-012 → 0x002C 单 endpoint：TemperatureMeasurement + RelativeHumidityMeasurement + AirQuality + CO2 + TVOC + PM2.5 + PM10 concentration（MEA only，min0/max10000）；所有字段 optional（absent→nullable null，任一 present 可发布）；airQuality 仅 C-11 derived，iaqValue 不单独暴露 | mapping 3368；wave5-smoke-multiparameter | `PASS-HOST` |
| W5-03 | **group records**：11 个 IsGroupProfile 接受（同一 descriptor/template/state mapping as device；无 group-specific model）；其余 group profile unsupported；kOnOffGroup device record unsupported（group-only）；FA group 0x010A OnOff template；修了 OnOff external read 的 kOnOffGroup case | mapping 3368；wave5-smoke-group-dimmable / onoff-group | `PASS-HOST` |
| W5-04 | **FINAL mixed 255（capacity harness）**：55 multi-parameter（8 ember server clusters+Descriptor；ServerList max 9）+4 个 wave5 kind +10 group；255 active/3..257；root PartsList 256 / aggregator 255；fresh 4475/0、restart 1349/0；remove→258不复用、restart 255/255 matched；host ~17.6MiB/0.21s（macOS，非 Gate5） | `SUMMARY-wave5.md` + out/capacity-integration；§7.25 | `PASS`（host/provider；controller/ARM 未） |
| W5-05 | **限制**：无 controller/chip-tool 命令 round-trip；remote mirror 乐观/不持久；LF-only 无 position；WindowCoveringBinary/RemoteWindow Type=4/EndProductType=16；WindowOpener 用 position template（非专门开窗器语义）；MultiParameter 不含 CO/NO2/O3/PM1 等，Identify 仍缺；group records 同 template；DeviceTypeList rev1；无 ARM | SUMMARY-wave5 | `PARTIAL` |
| W5-06 | 证据：wave5-build exit0；mapping 3368；7 新 profile smoke + 27/27 regression smoke + group record smoke all added=1 failed=0（out/profiles-evidence/wave5-*.log）；capacity final 已重跑§7.25 | 本轮 26 步 runner 全量 + out/capacity-integration | `PASS`（evidence review） |

### 7.25 255 endpoint host/in-process provider integration（capacity FINAL；2026-12-24）

| ID | 证据 | 状态 |
|---|---|---|
| CAP-INT-01 | **fresh 4475 checks/0 failure**：MatterRuntime::ApplySnapshot→BridgeEndpointManager::AddDevice→ember 255 个同时活跃 dynamic endpoints（3..257）；第 256 个 `capacity_exhausted` 拒绝且 state intact（active=255, nextId=258）；remove endpoint 126 → 新 uid 得 258（不复用）；persist 256 rows（active=255, tombstone=1） | `PASS`（host/provider） |
| CAP-INT-02 | **FINAL 混合 255**：55 kMultiParameterSensor（8 ember server clusters+Descriptor；ServerList max 9）+ 4 个 wave5 kind + 10 group records + color/thermostat/ventilation 等；255 active；root PartsList 256、aggregator 255、无重复/0/2；255 Descriptor/BDBI/UniqueID 可读；样本 reads/writes | `PASS`（host/provider） |
| CAP-INT-03 | **restart 1349 checks/0**：新进程加载 256 publication rows（active=255, tombstone=1，nextEndpointId=259）、RestoreEndpointPublication + 重放快照 → 255/255 stableUid→endpointId 不变；tombstone uid 仍 258 | `PASS`（host/provider） |
| CAP-INT-04 | **范围/限制**：in-process `CodegenDataModelProvider` 的 provider 读取，不是 chip-tool/Apple Home/Google controller；无 CASE 会话/订阅/report；无 Linux ARM；无 24–72h soak；macOS host 资源 ~17.6MiB / 0.21s **不能算 Gate5**；capacity不并入 SDK-free 26 步 total | host/provider-only，**非 Gate5** |
| CAP-INT-05 | **命令/CI**：`tests/run_matter_capacity_integration.sh`（先 `scripts/build.sh dxh-matter-capacity-harness`，再 fresh/restart 两进程；需 TCP 5540 空闲，最多等 180s；日志 `out/capacity-integration/{run,fresh,restart}.log`）；**不加入 SDK-free `run_host_tests.sh`**；建议加入 self-hosted **matter-build** CI job，串行独占 5540 | 独立 standalone；未入 26 步 total |
| CAP-INT-06 | capacity 最终补测已包含 kMultiParameterSensor：55 multi-param 与 mixed 255；此前未含的 4058 checks/10 fail（kOnOffGroup OnOff read）已修并复跑 | FINAL |

## 8. 本轮已通过 / 未通过一览

**已实测通过（宿主层）**

- `scripts/test.sh`：core 43 + domain 1009 + catalog 57 + event-queue 37，全部 0 failure，exit 0。
- `tests/run_host_tests.sh`：上述四组 + contract 93 + v2 regression 123 + duwi 913 + HostConfig 32 + HostConfig security 69 + net transport 689 + StateStore 837 + SecureRandom 2306 + CloudApi 741 + StateMapper 1293 + AppConfig 460 + Capacity 348 + HostRuntime 460 + RpsClient 352 + MqttClient 749 + HostRuntime RPS 297 + LanUdp 571 + HostRuntime LAN 248 + CommandBuilder 4614 + HostRuntime Commands 221 + MatterRuntime Mapping 3368 + EndpointPublicationRecovery 62 + LocalAdmin 472 + OTA 1888 + invariant 4 项 → `Host test entry: OK`。
- `PATH=<dxh-matter-tools> ./scripts/build.sh`：gn gen 6404 targets / ninja no work，exit 0。
- `tests/test_duwi_protocol.cpp`（经 `tests/run_host_tests.sh` [4/26]，OpenSSL libcrypto）：**913 checks, 0 failure**。
  `scripts/test.sh` 尚未接入它；日志见 `docs/test/logs/host-tests-v2.log`。
- `tests/test_host_config.cpp` + `tests/test_host_config_security.cpp`（runner [5/26]/[6/26]）：**32 + 69 checks, 0 failure**；
  含 kCannotRead、k2/k3 错误归属、损坏 PKCS7 等新增安全错误码测试。
- `tests/test_net_transport.cpp`（runner [7/26]，libssl+libcrypto+pthread）：**689 checks, 0 failure**；loopback HTTP/HTTPS/WS/WSS。
- `tests/test_state_store.cpp`（runner [8/26]，sqlite3）：**837 checks, 0 failure**；endpoint UNIQUE、全状态 round-trip、事务、reopen。
- `tests/test_secure_random.cpp`（runner [9/26]，OpenSSL RAND_bytes）：**2306 checks, 0 failure**；1000 个 stableUid/100 个 hostEpoch 唯一。
- `tests/test_cloud_api.cpp`（runner [10/26]，CloudApi loopback HTTP）：**741 checks, 0 failure**；有意差异登记于 `docs/test/CLOUD_API_DIFFERENCES.md`。
- `tests/test_state_mapper.cpp`（runner [11/26]，无 OpenSSL）：**1293 checks, 0 failure**；差异见 `STATE_MAPPER_DIFFERENCES.md`。
- `tests/test_app_config.cpp`（runner [12/26]，OpenSSL libcrypto）：**16 test cases, 460 checks, 0 failure**。
- `tests/test_matter_capacity.cpp`（runner [13/26]，host-only）：**348 checks, 0 failure**；未含 SDK 255 实测。
- `tests/test_host_runtime.cpp`（runner [14/26]，HostRuntime phase 1，fake transport + 真实 SQLite）：**460 checks, 0 failure**；只同步云快照，范围外未做。
- `tests/test_rps_client.cpp`（runner [15/26]，OpenSSL libssl+libcrypto+pthread）：**352 checks, 0 failure**；LINK/BIND/KEEPALIVE/`&excision&` 状态机（loopback；无自动重连）。
- `tests/test_mqtt_client.cpp`（runner [16/26]，OpenSSL libcrypto+pthread）：**749 checks, 0 failure**；MQTT 3.1.1 loopback；无 TLS/QoS2/离线队列，未接 HostRuntime/service。
- `tests/test_host_runtime_rps.cpp`（runner [17/26]，HostRuntime phase 2，ApplyRpsEvent seam + 真实 SQLite）：**297 checks, 0 failure**；RPS 状态回填；限制见 §7.11 HRPS-06。
- 预置 binary 冷启动烟测：endpoint 3–6 四个设备，ready 后 SIGTERM 退出；无 crash。

**未通过 / 未验证（不能报完成）**

- 无 HostRuntime / IHostRuntime；`src/duwi`、`src/platform` 有协议/配置/传输层原语但未接 HostRuntime；所有 HOST-xx、CMD-xx（除旧 OnOff mock 路径）、
  C-01…C-13 的 bridge 实现、设备族除 3 个外的模板、群组、255 SDK 验收、控制器、Linux ARM 全部缺失。
- `tests/run_host_tests.sh` 的 `tests/test_contract_v2.cpp` 只覆盖旧骨架 3 个 DeviceKind；不代表新模型全量。

---

## 9. 本轮领域实现审计发现（对 `src/model`、`src/bridge` 新文件；未改生产源码）

已验证正确/有单测的语义：38 个设备 type 全覆盖的 `MapDeviceProfile`（含 9-002 仅接受 6 个子型、4-001/4-002
的特殊子型→binary、6-001..005→multi）；14 个群组 type（RGBCWSegment 返回 nullopt）；部分 merge 的
optional 语义；温度/湿度/亮度/色相/饱和/CT/窗帘方向/光照/AQI 阈值换算的已列单测；endpointId 255 边界、
258 增长、同 UID 回原 ID、Restore 校验、IdSpaceExhausted、ResetForFactoryReset。

**修复跟踪（2026-12-23，第 4 轮）**：F-01…F-04、F-11、F-12、F-14、F-15 已确认并修复；原 `tests/review` 非门禁探针
（8 checks）已转成正式回归 `tests/test_v2_regressions.cpp`（123 checks, 0 failure，由
`tests/run_host_tests.sh` [3/26] 执行）；`tests/review/` 已删除。F-05…F-10、F-13 仍开放/待确认。

| 编号 | 级别 | 发现（证据） | 建议失败用例 / 断言 |
|---|---|---|---|
| F-01 | 已修复 | 原：`KelvinToMatterMired()` 不校验 Matter 上界（K=10→100000 等）；现新增 `kMatterColorTemperatureMiredMax=65279`：K=1/10/15→nullopt、K=16→62500，`MatterMiredToKelvin(65280)`→nullopt。 | 正式回归 `tests/test_v2_regressions.cpp::TestMiredBounds`；`tests/test_domain.cpp` 同边界断言 |
| F-02 | 已修复 | 原：`EntityCatalog::Snapshot()` 只有 vector；现 `CatalogSnapshot{hostEpoch, revision, records}` + `SnapshotRevision()`，每次成功 Publish 递增（≥ 各 record.revision），no-op 不变，tombstone 在 snapshot 中。 | 正式回归 `TestSnapshotRevision`；`tests/test_catalog.cpp` 的 SnapshotRevision 断言 |
| F-03 | 已修复（存在性） | 原：Add 对无 onOff 的 OnOffLight 仍 true/Publish；现 `model::IsStatePublishable` 由 `EntityCatalog::Add` 调用：缺强制字段拒 Add、不 Publish（snapshot revision 不变）。F-12 已补 ValidateState 的范围校验。 | 正式回归 `TestPublishValidation`；`tests/test_catalog.cpp` missingOnOff 断言 |
| F-04 | 已修复 | 原：`Restore(zeroUid,3,true)`→kOk 并占 3；现 `Acquire/Restore` 返回 `kInvalidUid`，不占 id、不消耗 3。 | 正式回归 `TestZeroUidRejected`；`tests/test_domain.cpp` kInvalidUid 断言 |
| F-05 | 低 | 亮度只有单向 `BrightnessPercentToMatterLevel`；v1 §10.3 明确要 1/50/99/100 **双向**映射，且 99 未测；没有 `MatterLevel→percent` 函数。close/reopen 恢复 last level 也无模型。 | `E-F05`: 99→? 单调、100→254；反向；1..254→percent；关闭再开恢复 last level（当前 API 不存在） |
| F-06 | 低 | C-07 的 CO2→AirQuality 阈值（≤1000→Good(1)，>1000→Poor(4)，null→Unknown(0)）在 `UnitConversions` 无函数、无单测；`IaqValueToAirQualityLevel` 只处理 IAQ，不能替代。 | `E-F06`: 999/1000→Good, 1001→Poor, null→Unknown；CO2 cluster 的 Unit=PPM |
| F-07 | 低 | `UnitConversions` 无 tilt（−90..90↔Percent100ths）与 XY 转换；`MapDeviceProfile` 的 `kWindowCoveringHorizontalTilt/VerticalTilt` 仅有名字。 | 见 U-06/U-04 的边界用例 |
| F-08 | 低 | `EntityCatalog` 不拒绝空 `sourceKey`/空 name；`ApplyState` 对 `present=false` 的 tombstone 仍会变更/发事件（无明确策略）；无 snapshot 消费接口（Subscribe/afterSeq/resync）和队列满重同步。 | 与 HostRuntime 一起定契约再落 fixture；见 TEST_PLAN §4 |
| F-09 | 信息 | 旧 `MakeStableUniqueId`（FNV）与新 `StableUid` 的 128-bit 大写 hex 编解码**共存**；`BridgeApplication.cpp:143` 仍用旧 FNV，`EntityCatalog` 未接。UniqueID 迁移/锁定测试必须显式处理旧 4 个 FNV 值（本轮已在 `test_contract_v2.cpp` 钉 golden）。 | 迁移测试：旧 FNV 已暴露值不得改；新 entity 用随机 stableUid；不得出现两个身份体系同时给同一实体编号 |
| F-10 | 信息 | `EntityCatalog::Add` 无条件覆盖 `hostEpoch`/`revision`（契约可接受但未文档化）；无版本/ProfileRevision 改变接口；无主动 `health`/`deferredCapacity` 可观测结构。 | 与 HostRuntime 接口一起补 |
| F-11 | 已修复 | 原：`EventQueue` 无界（`Post` 无容量检查）；现 `EventQueue(std::size_t capacity=4096)` + `Capacity()`，满时 `Post` 返回 false 且不丢弃已排队事件；0 容量构造抛 `invalid_argument`（37 checks 的 `TestBoundedCapacity` 覆盖）。 | 正式回归 `tests/test_v2_regressions.cpp::TestEventQueueCapacity`；`tests/test_event_queue.cpp` 的 Capacity 断言 |
| F-12 | 已修复 | 原：`IsStatePublishable` 只查 `has_value`（brightness=200、temp=400000、K=0 仍 publishable）；现 `ValidateState()` 返回 `{code,reason}`（kUnknownProfile/kMissingRequiredState/kOutOfRange），校验 brightness/temperature/K/humidity/lift/tilt/illuminance/AQ 等范围，`EntityCatalog::Add` 拒绝并保持 snapshot revision 不变。 | 正式回归 `TestValidationRanges`（+ `tests/test_catalog.cpp` 的 badBrightness/badTemperature/badKelvin 断言） |
| F-13 | 信息（部分已补） | `src/duwi/{ApiPayloads,Crypto,Json,Mqtt,Signatures,UdpPackage}.*` + `tests/test_duwi_protocol.cpp`：经 `tests/run_host_tests.sh` [4/26] 运行 913 checks/0 failure（需 OpenSSL libcrypto；`scripts/test.sh` 未接入）。本轮只跑测试，未逐行审实现与 Go oracle 的一致性。 | 将该套件接入 `scripts/test.sh`（含 OpenSSL 检测）；HostRuntime 接入后按 v2 §6 做端到端故障注入 |
| F-14 | 已修复 | 原：Base64Decode 去全部 isspace 且自动补 `=`，接受 `" SGVs\nbG8= "` 与 `"SGVsbG8"`（Go StdEncoding 拒绝）；现只忽略 CR/LF、要求 len%4==0、合法 padding 与尾部零位，`tests/test_host_config.cpp` 已改为拒绝断言（32 checks）；我的安全套件 69 checks 仍 0 failure。注：Go 默认（非 Strict）不校验尾部零位，C++ 这一点更 strict（安全保守）。 | 正式用例：`tests/test_host_config.cpp::TestBase64`；我安全套件 `TestMalformedBase64Shapes` 兼容 |
| F-15 | 已修复 | 无冒号行与空 key 行现 SetError(kSyntax)；`tests/test_host_config.cpp` 新增 malformed 行断言（32 checks）；安全套件同时覆盖空 key 分支（69 checks）。 | `tests/test_host_config.cpp::TestParseAndDecrypt` malformed 行断言；`tests/test_host_config_security.cpp` 空 key 断言 |
| F-16 | 已关闭（覆盖） | 原：CD-03 remoteLearn 失败路径无直接断言；**已补** `tests/test_cloud_api.cpp::TestGetDevicesRemoteLearnFailureF16`：deviceInfos 含 9-002 + getRemoteLearnItem 返回 16001 → GetDevices !ok、kApi/error 传播、value 为空（不是空列表成功）。cloud suite 从 685 增到 741 checks。 | 已加入 `TestGetDevicesRemoteLearnFailureF16`（直接断言，0 failure） |
| F-17 | 已关闭（覆盖） | 原：10006 重登重试只直接测 GetDevices；**已补** `TestDirect10006ForAllBusinessMethodsF17`，对 GetDevices/GetDeviceGroups/GetRemoteLearnInfo/DeviceBatchCommandOperate/DeviceGroupBatchCommandOperate 五个业务方法各一次 10006→HostLogin→retry，并断言 retry 后的 accessToken/请求数/重登 body。 | 已加入 `TestDirect10006ForAllBusinessMethodsF17`（直接断言，0 failure） |
**未发现**：38 个 type 的映射遗漏/错配；14 群组映射错配；Iaq 阈值方向/数值错配；温度上界 32766 与
Matter 规范一致（本地 SDK TemperatureMeasurement.xml min −27315/max 32766）；`AirQualityLevelToMatter`
的 FAIR/MOD/VPOOR feature 位与值 2/3/5 一致（本地 AirQuality.xml bit0/1/2）。以上经代码对照与测试复核。

**对审计范围的限定**：`docs/DESIGN.md` 里 v2 的“单进程 + 255”仍是设计；本矩阵中的 `PARTIAL-MODEL`
不表示 Matter 验收。F-01…F-04、F-11、F-12、F-14、F-15 已修复（正式回归 123 checks + HostConfig 32+69 checks 覆盖）；F-16/F-17 已关闭（CloudApi 741 checks 补直接断言）；F-05…F-10、F-13 仍开放。
