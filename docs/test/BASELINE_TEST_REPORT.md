# 基线测试报告（v2 测试审计，第 1 轮）

- 日期：2026-12-23（Asia/Shanghai）
- 工作目录：`/Volumes/work/Program/dxh.matter.core.new`
- 仓库 HEAD：`f090a60624ff871aad03f39c08da14cfc25ac7ae`（develop；本轮未改 `HEAD`）
- 设计基线：`docs/DESIGN.md`（v2，单进程 C++）与 `docs/DESIGN_V1_TWO_PROCESS.md`（v1 历史，仅取基线证据/映射表）
- HomeKit 基线：`/Volumes/work/Program/dxh.homekit.core`，`HEAD=8ff93f3694886aa0d56d817058f02dc09a0586ce`
- 平台：macOS 27.3 / arm64（Darwin 27.3.0），Apple clang 21.0.0。**不是验收目标 Linux ARM**。

> 本轮只读生产源码。新增内容只在 `tests/` 与 `docs/test/`。
> 审计过程中其他协作者在 22:16–22:18 左右陆续新增了领域模型文件
> （`src/model/EntityTypes.*`、`src/model/UnitConversions.*`、
> `src/bridge/EndpointIdAllocator.*`、`src/host/EntityCatalog.*`、
> `src/host/EventQueue.*`、`tests/test_domain.cpp`、`tests/test_catalog.cpp`、
> `tests/test_event_queue.cpp`）并修改了
> `scripts/test.sh`（现为 core/domain/catalog/event-queue 四组）；22:37–38 又新增
> `src/platform/HostConfig.*` 与 `tests/test_host_config.cpp`（本审计另补
> `tests/test_host_config_security.cpp`）。下面的“当前”结果反映该并发变更之后的工作树。

---

## 1. 结论速览

| 项 | 实测结果 |
|---|---|
| 宿主单测（初始快照） | `./scripts/test.sh` → `43 checks, 0 failure(s)`，exit 0 |
| 宿主单测（最新：F-11/F-12 修复后） | `43` + `1009` + `57` + `37` checks，均 `0 failure(s)`，exit 0 |
| Matter 构建（无额外 PATH） | **FAIL**：`./scripts/build.sh: line 80: gn: command not found`，exit 127 |
| Matter 构建（带本机工具 PATH） | **PASS**：`gn gen` 6404 targets，`ninja: no work to do`，exit 0 |
| 预置二进制启动烟测 | **PASS**：4 个 Mock 设备，endpoint 3/4/5/6，ready 日志，SIGTERM 正常 shutdown |
| 新宿主入口 `tests/run_host_tests.sh`（含 duwi 913、HostConfig 32+69、net 689、StateStore 837、SecureRandom 2306、CloudApi 741、StateMapper 1293、AppConfig 460、Capacity 348、HostRuntime 460、RpsClient 352、MqttClient 749、HostRuntime RPS 297、LanUdp 571、HostRuntime LAN 248、CommandBuilder 4614、HostRuntime Commands 221、MatterRuntime Mapping 3368、EndpointPublicationRecovery 62、LocalAdmin 472、OTA 1888） | **PASS**：43 + 1009 + 57 + 37 + 93 + 123 + 913 + 32 + 69 + 689 + 837 + 2306 + 741 + 1293 + 460 + 348 + 460 + 352 + 749 + 297 + 571 + 248 + 4614 + 221 + 3368 + 62 + 472 + 1888 checks 全 0 failure，4 项 invariant PASS，exit 0 |
| DUWI 协议原语 golden（已接入 `tests/run_host_tests.sh` [4/26]） | **PASS**：`tests/test_duwi_protocol.cpp` 913 checks, 0 failure；自动探测 OpenSSL，需 libcrypto |
| HostConfig k2/k3 解密 + 错误码（runner [5/26][6/26]） | **PASS**：`tests/test_host_config.cpp` 32 + `tests/test_host_config_security.cpp` 69 checks, 0 failure；需 OpenSSL libcrypto + `src/duwi/Crypto.cpp`；全为 fake-only ciphertext |
| DUWI 网络传输层（runner [7/26]） | **PASS**：`tests/test_net_transport.cpp` 689 checks, 0 failure；loopback HTTP/HTTPS/WS/WSS（运行时自签证书，无真实主机）；需 OpenSSL libssl+libcrypto + pthread |
| SQLite StateStore（runner [8/26]） | **PASS**：`tests/test_state_store.cpp` 837 checks, 0 failure；真实临时 SQLite 文件；需 `-lsqlite3`（macOS `/opt/homebrew/opt/sqlite`） |
| SecureRandom CSPRNG（runner [9/26]） | **PASS**：`tests/test_secure_random.cpp` 2306 checks, 0 failure；OpenSSL `RAND_bytes`；1000 个 stableUid 互异、100 个 32 位大写 hex hostEpoch 互异 |
| DUWI Cloud HTTP API（runner [10/26]） | **PASS**：`tests/test_cloud_api.cpp` 741 checks, 0 failure；loopback HTTP server；fake keys/tokens；需 OpenSSL libssl+libcrypto+pthread |
| StateMapper（runner [11/26]） | **PASS**：`tests/test_state_mapper.cpp` 1293 checks, 0 failure；38 device + 14 group types 的 state 映射；无需 OpenSSL |
| AppConfig（runner [12/26]） | **PASS**：`tests/test_app_config.cpp` 16 test cases, 460 checks, 0 failure；YAML subset + k2/k3-like app secrets 解密；需 OpenSSL libcrypto |
| Matter capacity pre-work（runner [13/26]） | **PASS**：`tests/test_matter_capacity.cpp` 348 checks, 0 failure；host-only 255/allocator/journal/UniqueID；**未** SDK 255/PartsList/ARM |
| HostRuntime phase 1（runner [14/26]） | **PASS**：`tests/test_host_runtime.cpp` 460 checks, 0 failure；只同步云快照核心（fake transport + 真实 SQLite）；00:01–00:02 源码新增 RpsClient 接线；phase 2 suite `test_host_runtime_rps.cpp` 297 checks 已补（§7.11）；MQTT/LAN/commands/event loop/Matter 未接 |
| RPS WebSocket client（runner [15/26]） | **PASS**：`tests/test_rps_client.cpp` 352 checks, 0 failure；LINK/BIND/keepalive/&excision& 状态机（loopback，无自动重连）；HostRuntime 已接 RpsClient 源码，phase 2 RPS 297 checks（§7.11）；Matter 未接 |
| MQTT 3.1.1 client（runner [16/26]） | **PASS**：`tests/test_mqtt_client.cpp` 749 checks, 0 failure；loopback broker；QoS0/QoS1 入站、重连、凭据重算；无 TLS/QoS2/离线队列 |
| HostRuntime phase 2 RPS 状态回填（runner [17/26]） | **PASS**：`tests/test_host_runtime_rps.cpp` 297 checks, 0 failure；真正给 HostRuntime 的 RPS 源接线补上断言 |
| LAN UDP service（runner [18/26]） | **PASS**：`tests/test_lan_udp_service.cpp` 571 checks / 17 test functions, 0 failure；loopback UDP、严格 AES、ACK/重传；HostRuntime phase 3 已接（device only） |
| HostRuntime phase 3 LAN 状态回填（runner [19/26]） | **PASS**：`tests/test_host_runtime_lan.cpp` 248 checks, 0 failure；LAN device-only 状态回填；未做控制模式选路/ACK心跳/终端发现/commands/事件 loop |
| Command builder（runner [20/26]） | **PASS**：`tests/test_command_builder.cpp` 4614 checks, 0 failure；38 device/14 group/27 profiles、C-04 语义修正、window 扩展；未接 HostRuntime |
| HostRuntime phase 4 commands（runner [21/26]） | **PASS**：`tests/test_host_runtime_commands.cpp` 6 test functions / 221 checks, 0 failure；ExecuteCommand 同步 + SubmitCommand 单 worker；旧 460/297/248 无回归 |
| MatterRuntime phase 1 mapping（runner [22/26]） | **PASS**：mapping suite 3368 checks, 0 failure；第五波后 27 profile enumerator 的 record→descriptor mapping；组合根 phase1 已接（§7.17） |
| Endpoint publication recovery（runner [23/26]） | **PASS**：`tests/test_endpoint_publication_recovery.cpp` / script 62 checks, 0 failure；HostRuntime publication wrappers + allocator 恢复顺序 |
| Local admin HTTP security（runner [24/26]） | **PASS**：`tests/test_local_admin_http.cpp` / `run_local_admin_http_test.sh` 472 checks, 0 failure；loopback-only/强制 token/401-before-routing；onboarding 200（payloadAvailable/usable 分离）、fabrics/remove、factory reset 202（SDK fabric only） |
| OTA staging/验证/回滚（runner [25/26]） | **PASS**：`tests/test_ota.cpp` 1888 checks, 0 failure；Ed25519 fail-closed、Stage/Activate/Rollback/RecoverAtBoot、OtaBootGate、fork 掉电注入；HostBridge 可选 `DXH_OTA_ROOT` boot gate（源码/构建）；无 systemd/下载 |
| chip-tool / 控制器 / 255 / Linux ARM | **未执行**（本机没有构建出的 chip-tool，也不是目标平台） |

**重要限定**：当前可运行通过的只是 SDK 无关宿主测试与启动烟测；它们不是
Matter 控制器验收，不能代表 v2 已实现。v2 的 Gate 1–5 尚无通过证据
（实现仍处于模型/骨架阶段，见 `FEATURE_MATRIX.md`）。

---

## 2. 本轮实际执行的命令与原始输出

### 2.1 初始宿主单测（并发变更前）

```text
$ cd /Volumes/work/Program/dxh.matter.core.new
$ ./scripts/test.sh
Compiling core tests with c++
43 checks, 0 failure(s)
[exit 0]
```

### 2.2 构建（默认环境，失败）

```text
$ ./scripts/build.sh
...
Environment: test (config/env/test) -> out/debug
./scripts/build.sh: line 80: gn: command not found
exit=127
```

原始日志：`docs/test/logs/build-baseline.log`（第 10–11 行）。
`third_party/connectedhomeip/scripts/activate.sh` 会打印
`Environment passes all checks!`，但 `.environment/pigweed-venv/bin` 与该
checkout 的 `third_party/pigweed/repo/out/host/host_tools` 中没有 `gn`；
`.environment/packages` 为空。这是 SDK 环境缺宿主工具，不是本仓库源码错误。

### 2.3 构建（找到本机已有 gn 后，成功）

本机已有工具目录（非本轮创建）：
`/Users/lujunquan/.local/share/dxh-matter-tools/bin/{gn,ninja,protoc,zap-cli}`。
把该目录前置到 `PATH` 后重跑：

```text
$ PATH="/Users/lujunquan/.local/share/dxh-matter-tools/bin:$PATH" ./scripts/build.sh
Environment: test (config/env/test) -> out/debug
Generating compile_commands took 48ms
Done. Made 6404 targets from 611 files in 832ms
ninja: Entering directory `out/debug'
ninja: no work to do.
Built: /Volumes/work/Program/dxh.matter.core.new/out/debug/dxh-matter-bridge
[exit 0]
```

原始日志：`docs/test/logs/build-baseline-toolpath.log`（第 11、13、15 行）。
`out/debug/dxh-matter-bridge` 是 2026-12-20 20:21 的已有产物；本次 `ninja`
没有重新链接（源文件未改）。**后续改了 src 后必须先让这个 PATH 可用再构建**，
否则 `build.sh` 仍在 gn 那一步失败。本轮未改 `scripts/`。

补充：`ninja -C out/debug -n` 与 `ninja -C out/debug` 都是 `no work to do`，
exit 0，日志在 `docs/test/logs/ninja-dryrun.log`、`ninja-baseline.log`。

### 2.4 二进制启动烟测

```text
$ KVS=/tmp/dxh-matter-smoke-1798035105.kvs
$ timeout 25 out/debug/dxh-matter-bridge \
      --discriminator 1234 --passcode 20202021 --KVS "$KVS"
[exit 124 —— timeout 到期，预期]
```

日志关键行（已去 ANSI 色码；`docs/test/logs/run-baseline.log`）：

```text
92:  Dynamic bridged endpoints start at 3 (placeholder endpoint 2 disabled)
93:  Adapter "duwi" discovered 4 device(s)
96:  Added on-off-light device "DUWI Lamp 1" at endpoint 3 (slot 0)
99:  Added on-off-light device "DUWI Lamp 2" at endpoint 4 (slot 1)
102: Added temperature-sensor device "DUWI Temperature 1" at endpoint 5 (slot 2)
105: Added window-covering device "DUWI Curtain 1" at endpoint 6 (slot 3)
109: DUWI Matter bridge ready. Console: c=toggle lights, t=+1C, ...
160: DUWI Matter bridge shutting down
```

结论：启动路径可运行，SIGTERM 能退出（exit 124 来自 `timeout`，不是崩溃）。
**发现的文档偏差**：当前 `MockDeviceAdapter.cpp:71-77` 有 **4** 个设备（多出
WindowCovering，endpoint 6）；README §5 与 AGENTS §4 的 Mock 表仍只列 3 个
（且 AGENTS 仍写“最多 16 个”，与 255 配置不一致）。这对后续 controller
endpoint 采样有影响，需同步文档。

### 2.5 本轮新增的宿主测试入口（修复 F-01…F-04 之后的最新一次）

```text
$ tests/run_host_tests.sh
== [1/26] existing SDK-independent suites: scripts/test.sh ==
Compiling core tests with c++
43 checks, 0 failure(s)
Compiling domain tests with c++
1009 checks, 0 failure(s)
Compiling catalog tests with c++
57 checks, 0 failure(s)
Compiling event queue tests with c++
37 checks, 0 failure(s)

== [2/26] v2 baseline contract suite: tests/test_contract_v2.cpp ==
Compiling with c++
93 checks, 0 failure(s)

== [3/26] v2 domain regression suite: tests/test_v2_regressions.cpp ==
Compiling with c++
123 checks, 0 failure(s)

== [4/26] DUWI protocol golden suite: tests/test_duwi_protocol.cpp ==
913 checks, 0 failure(s)

== [5/26] HostConfig loader suite: tests/test_host_config.cpp ==
32 checks, 0 failure(s)

== [6/26] HostConfig security/error-code suite: tests/test_host_config_security.cpp ==
69 checks, 0 failure(s)

== [7/26] DUWI network transport suite: tests/test_net_transport.cpp ==
== URL parsing/encoding ==
== HTTP ==
== WebSocket ==
== TLS (run-time self-signed loopback certificate) ==

689 checks, 0 failure(s)

== [8/26] SQLite StateStore suite: tests/test_state_store.cpp ==
837 checks, 0 failure(s)

== [9/26] SecureRandom CSPRNG suite: tests/test_secure_random.cpp ==
2306 checks, 0 failure(s)

== [10/26] DUWI cloud API suite: tests/test_cloud_api.cpp ==
741 checks, 0 failure(s)

== [11/26] device/group state mapper suite: tests/test_state_mapper.cpp ==
state-mapper tests: 1293 checks, 0 failures

== [12/26] application config suite: tests/test_app_config.cpp ==
16 test cases, 460 checks, 0 failure(s)

== [13/26] Matter capacity pre-work suite: tests/test_matter_capacity.cpp ==
348 checks, 0 failure(s)

== [14/26] HostRuntime phase 1 cloud snapshot suite: tests/test_host_runtime.cpp ==
host-runtime tests: 460 checks, 0 failures

== [15/26] RPS WebSocket client suite: tests/test_rps_client.cpp ==
  [credential case] no provider
  [credential case] nullopt
  [credential case] empty accessToken
  [credential case] empty houseNo
  [credential case] provider throws
[ RUN ] full success flow: LINK -> BIND -> values
[ OK  ] full success flow: LINK -> BIND -> values
[ RUN ] arbitrary non-null JSON msg values
[ OK  ] arbitrary non-null JSON msg values
[ RUN ] documented defaults + default CSPRNG/clock
[ OK  ] documented defaults + default CSPRNG/clock
[ RUN ] restart after Stop
[ OK  ] restart after Stop
[ RUN ] excision + diagnostics + invalid frames
[ OK  ] excision + diagnostics + invalid frames
[ RUN ] missing BIND credentials
[ OK  ] missing BIND credentials
[ RUN ] LINK failure
[ OK  ] LINK failure
[ RUN ] BIND failure
[ OK  ] BIND failure
[ RUN ] KEEPALIVE + read timeout
[ OK  ] KEEPALIVE + read timeout
[ RUN ] Stop wakes blocked ReceiveMessage
[ OK  ] Stop wakes blocked ReceiveMessage
[ RUN ] Stop during handshake wait
[ OK  ] Stop during handshake wait
[ RUN ] Stop from the event sink
[ OK  ] Stop from the event sink
[ RUN ] peer Close
[ OK  ] peer Close
[ RUN ] connect failure + invalid options
[ OK  ] connect failure + invalid options
352 checks, 0 failure(s)
14 test case(s), 0 failed

== [16/26] MQTT 3.1.1 client suite: tests/test_mqtt_client.cpp ==
749 checks, 0 failure(s)

== [17/26] HostRuntime phase 2 RPS state-backfill suite: tests/test_host_runtime_rps.cpp ==
host-runtime RPS tests: 297 checks, 0 failures

== [18/26] LAN UDP service suite: tests/test_lan_udp_service.cpp ==
== constants/defaults
== start/stop lifecycle
== start validation errors
== send-json wire header/MessageID
== receive encrypted JSON -> event
== ACK reply
== heartbeat/empty payload without key
== missing key + key provider
== wrong key + send errors
== plaintext default vs opt-in
== malformed frames ignored/counted
== SendJsonWithAck success
== SendJsonWithAck timeout/retransmits
== ACK matches any parsed frame with same MessageID
== Stop from sink
== Stop wakes ACK waiter
== optional multicast probe

LAN UDP service tests: 17 test functions, 571 checks, 0 failure(s)

== [19/26] HostRuntime phase 3 LAN state-backfill suite: tests/test_host_runtime_lan.cpp ==
host-runtime LAN tests: 248 checks, 0 failures

== [20/26] DUWI command builder suite: tests/test_command_builder.cpp ==
command-builder tests: 4614 checks, 0 failures

== [21/26] HostRuntime phase 4 command submission suite: tests/test_host_runtime_commands.cpp ==
host-runtime command tests: 221 checks, 0 failures

== [22/26] MatterRuntime phase 1 mapping suite: tests/run_matter_runtime_mapping_test.sh ==
Compiling MatterRuntime mapping tests with c++
3368 checks, 0 failure(s)

== [23/26] endpoint publication recovery suite: tests/run_endpoint_publication_recovery_test.sh ==
Compiling endpoint publication recovery tests with c++
endpoint publication recovery tests: 62 checks, 0 failure(s)

== [24/26] local admin HTTP security suite: tests/run_local_admin_http_test.sh ==
Compiling local admin HTTP tests with c++
472 checks, 0 failure(s)

== [25/26] OTA staging/verification/rollback suite: tests/run_ota_test.sh ==
Compiling OTA tests with c++
1888 checks, 0 failure(s)

== [26/26] repository invariants ==
PASS  SDK-free boundary: 7 path(s) contain no SDK includes
PASS  dynamic endpoint count: config=255, zap=255 (v2 target 255)
PASS  data model input present: zap/dxh-bridge.zap
PASS  data model input present: zap/dxh-bridge.matter

Host test entry: OK
[exit 0]
```

日志：`docs/test/logs/host-tests-v2.log`。

`tests/test_duwi_protocol.cpp`（22:29 由他人新增）现已接入 `tests/run_host_tests.sh` [4/26]
（自动探测 OpenSSL：`OPENSSL_PREFIX` > pkg-config > Homebrew / /usr/local / /usr 常见路径 > 默认 `-lcrypto`）：
**913 checks, 0 failure**（log `docs/test/logs/host-tests-v2.log`）。`scripts/test.sh` 仍未接入它。
它覆盖 Crypto/Signatures/Mqtt/UDP/ApiPayloads 的协议原语 golden；本轮只跑测试，未逐行审 duwi 实现与
Go oracle 的一致性。

`src/platform/HostConfig.*` + `tests/test_host_config.cpp`（32 checks）与新增的
`tests/test_host_config_security.cpp`（69 checks）也已接入 runner [5/26]、[6/26]：k2/k3 解密、错误码归属、
kCannotRead、PKCS7 损坏、环境值、base64 形状。F-14（strict base64）与 F-15（kSyntax）已修复并复核。

`tests/test_net_transport.cpp`（22:56 新增）已接入 runner [7/26]：**689 checks, 0 failure**（约 4–5s）。
编译加 `-lssl -lcrypto -pthread` + OPENSSL_FLAGS；测试全为 127.0.0.1 回环与运行时自签证书，不访问
真实 DUWI 主机。覆盖 URL（Go golden）、HTTP/1.1、chunked/1xx/超时/大小限制/畸形响应/并发、
RFC6455 handshake/分片/ping-pong/Close、TLS 自签链与主机名校验、SNI、wss。作者报告
ASan/UBSan/TSan 同过（本轮未独立复跑）；未做 Linux ARM 实机与慢 connect/timeout 测试（其 doc 自述）。

`tests/test_state_store.cpp`（22:59–23:01 新增，runner [8/26]）已接入：**837 checks, 0 failure**；
真实临时 SQLite 文件（`-lsqlite3`，macOS 自动探测 `/opt/homebrew/opt/sqlite`）。覆盖：schema migration v1
与 PRAGMA WAL/foreign_keys、EntityRecord 全 optional 字段 round-trip（NULL≠0）、
endpoint_publication 的 `endpointId`/`uniqueId` UNIQUE 约束与 stableUid 不可变、显式事务/整批回滚、
reopen 持久化与 session mark、schema 错误/损坏/非法参数/factory reset、载入记录在新 hostEpoch 下重入
EntityCatalog。**未** 完成旧 HomeKit SQLite → 新 schema 的迁移、fabric/KVS 的 HostRuntime 集成。

`src/platform/SecureRandom.*` + `tests/test_secure_random.cpp`（23:07，runner [9/26]）已接入：
**2306 checks, 0 failure**；复用 OPENSSL_FLAGS + `-lcrypto`，链接 `SecureRandom.cpp`、`Crypto.cpp`、
`EntityTypes.cpp`。1000 次 stableUid 全部非零且互异、100 个 hostEpoch 为 32 大写 hex 且互异，覆盖
`FillRandomBytes(nullptr,0)` 成功与 `nullptr,1` 失败。使用 OpenSSL `RAND_bytes`。未做 RNG 故障注入
/ 确定性 RNG seam（G-02 仍开放）。

`src/duwi/{CloudApi,JsonValue}.*` + `tests/test_cloud_api.cpp`（23:09–23:11，runner [10/26]）已接入：
**741 checks, 0 failure**；loopback HTTP server + FAKE keys/tokens；编译走
CloudApi/JsonValue/Signatures/Json/Crypto/HttpClient/Url/NetInternal + OPENSSL_FLAGS + -lssl -lcrypto -pthread。
覆盖 JSON 严格解析/数字保真、HostLogin/GetDevices/GetDeviceGroups/GetRemoteLearnInfo/批量命令 wire 字节、
10005→refresh→retry、10006→HostLogin→retry（含 /account/token 返回 10006）、retry limit=3、本地 token 过期、
畸形响应/transport 错误。**有意差异**（详见 `docs/test/CLOUD_API_DIFFERENCES.md`）：
/account/token body 带 refreshToken（修 Go 空 struct bug）、10006 任意业务接口重登重试、9-002 remoteLearn
失败整调用失败、missing 聚合字段 kProtocol、本地 refresh 过期仅 kAuth。F-16/F-17 覆盖缺口已补：
新增 `TestGetDevicesRemoteLearnFailureF16` 与 `TestDirect10006ForAllBusinessMethodsF17`，cloud suite
685→741 checks，全过。ASan/UBSan 为作者报告，本轮未独立复跑。

`tests/test_state_mapper.cpp`（23:21–23:22，runner [11/26]）已接入：**1293 checks, 0 failure**；
无 OpenSSL。覆盖全部 38 个设备 type、14 个群组 type、全部 6 个 9-002 remote 子型与 4-001/4-002
binary 子型，所有 EntityState optional 字段、wrong type/invalid enum/out-of-range、partial
Map/Apply/Merge 及 union 字段。声明的有意差异：missing `switch`→nullopt（Go 0=off）；
strict enum/wrong type 报错；数值 rounding 代替 Go int() 截断；`control` 不合成 lift
（不复制 CurrentPosition 100/0）；group missing `online`→unknown；multi-param airQuality 按
merged-state 的 max 组合；union 字段（同一 EntityState 的 multiple sources）。详见
`docs/test/STATE_MAPPER_DIFFERENCES.md`。

`tests/test_app_config.cpp`（23:22–23:23，runner [12/26]）已接入：**16 test cases, 460 checks,
0 failure**。编译 `AppConfig.cpp + HostConfig.cpp + Crypto.cpp` + OPENSSL_FLAGS + `-lcrypto`。
语义：`duwiApiConfig.clientId` 仅 optional；缺段/缺字段报错；`logHttpClientConfig.secretKey`
同样解密；无 env 默认路径 API（不按 DXH_ENV 找文件）；YAML 子集拒绝 block sequence / anchors /
inline mapping。覆盖 config loader、base64/AES 字段、错误码与文件加载。**无** HostRuntime 接线，
`AppConfig` 没有 env 快捷默认。test 自述 "runner does not compile this suite yet" 已过时（现已在 runner）。

`tests/test_matter_capacity.cpp`（23:20–23:22，runner [13/26]）已接入：**348 checks, 0 failure**；
无第三方库。编译 tests/test_matter_capacity.cpp + bridge/EndpointIdAllocator.cpp +
EndpointPublicationJournal.cpp + model/EntityTypes.cpp + bridge/StableId.cpp。覆盖
EndpointIdAllocator 的 255 active / 第 256 拒绝、id 超过 257（300..554 恢复后下一个 555）、0xFFFE 边界、
Restore 无效输入不改状态、EndpointPublicationJournal callback/pending、以及既存 4 个 FNV UniqueID
golden 不变（StableUidFromUniqueId round-trip）。**不** exercise connectedhomeip：SDK 255
端点/PartsList/内存/ARM 均未验证。

本轮独立构建 + smoke（matter-capacity 改动后）：
- `PATH=/Users/lujunquan/.local/share/dxh-matter-tools/bin:$PATH ./scripts/build.sh` → exit 0，
  `gn gen` 6404 targets / `ninja: no work to do`（binary mtime 23:26:51，晚于 source 23:25；strings 含
  新 `Dynamic bridged endpoints: ... endpointIds persist...` / `capacity_exhausted` / `Endpoint capacity exhausted`）；
  日志 `docs/test/logs/build-matter-capacity.log`。
- 全新 KVS smoke：KVS=/tmp/dxh-matter-capacity-smoke-1798039754.kvs，`timeout 25 out/debug/dxh-matter-bridge ...
  --KVS ...` → exit 124（timeout 预期）。日志 `docs/test/logs/run-matter-capacity.log`：
  `Dynamic bridged endpoints: 255 slots (placeholder endpoint 2 disabled); endpointIds persist from 3 to 0xFFFE`；
  `discovered 4 device(s)`；endpoint 3/4/5/6（Lamp1/Lamp2/Temperature1/Curtain1）；ready 后 SIGTERM
  `DUWI Matter bridge shutting down`。**未出现** capacity exhaustion 警告：Mock 只有 4 个，未触发 255 满；
  容量错误原因通过 allocator 单测覆盖，不宣称 255 运行时通过。
- 文档漂移已由 lead 修复并复核：`docs/test/DOC_DRIFT.md` 标记 **RESOLVED**（AGENTS/ARCHITECTURE/
  DEVELOPER_GUIDE/README 的 3..257、4-cluster/最多 16 旧描述已消除；AGENTS 已补 6=Curtain 1；DESIGN 中
  旧实现的问题陈述保留）。AGENTS.md:226 启动日志示例也已修为 discovered 4 device(s) 并含 Curtain 1（endpoint 6, slot 3），无残余。

`tests/test_host_runtime.cpp`（23:37–23:38，runner [14/26]）已接入：**460 checks, 0 failure**；
真实临时 SQLite + 注入 fake CloudApi transport。覆盖：first HostLogin + GetDevices/GetDeviceGroups
→ mapper/catalog 快照与事件；重复同步 no-op；name/online/state 更新与 partial merge；
消失→present=false、同 stableUid 重现；cloud/protocol/mapping/profile-change 失败保留最后有效值并
设 stale；stableUid 持久化跨重启（新 hostEpoch）；isUse 过滤；pending（不可发布 state）保留身份但不进
Snapshot/事件；持久化失败重试与 FlushPendingWrites；事件 sink reentrancy/replacement；MakeHostRuntimeOptions。

**第一阶段范围（lead 声明，已入矩阵 §7.8）**：只做**同步云快照核心**（SynchronizeOnce，单线程）；
**未做**：RPS/MQTT/LAN/UDP、commands、后台事件循环、Matter 接线、旧库 migration、
candidateRemoved 保护、有界 outbox（§7.8 HR-07/HR-08；矩阵标 PARTIAL/MISSING）。
**00:01–00:02 更新**：HostRuntime 源码增加 `HostRuntimeOptions::rps` / ApplyRpsEvent / DrainRpsEvents 的
RpsClient 接线（我把 RpsClient.cpp + WebSocketClient.cpp 补进其链接源后 460 checks 仍通过）；
**00:06–00:07 phase 2 suite `tests/test_host_runtime_rps.cpp`（297 checks）已交付并接入**（见下）。
ASan/UBSan 为作者报告，本轮未独立复跑。

`tests/test_rps_client.cpp`（23:51，runner [15/26]）已接入：**352 checks, 0 failure**；
loopback RFC6455 server + fake keys/tokens；源集不含 HttpClient.cpp。覆盖：LINK→BIND 状态机
（kDisconnected→kConnecting→kLinking→kBinding→kBound）与 wire 字节、注入的 UUIDv4/time、lowercase md5 sign；
BIND 凭据不可用 fatal；KEEPALIVE（默认 20s）/readTimeout（默认 120s）；`&excision&` 在 JSON 解析前从
Link/Bind/value 全部剥除；absent/null `msg` 不产生 value 事件、只 kProtocolWarning；wrong-state/unknown
namespace/invalid JSON/non-success/business-before-bound 等 non-fatal 警告；LINK/BIND 失败 kFailure
+kDisconnected；Stop 唤醒 blocked Receive、Stop 从 sink、Start 两次 false、Stop 后可重新 Start、Stop 后
无 callback、peer close/connect failure。**限制**：RPS suite 本身无 wss 专用 loopback（但 WebSocketClient
套件有 TLS/wss 测试）；无自动重连/backoff（HostRuntime 负责）；inbox 为 unbounded int（无背压）；
Stop during in-flight Connect 可等最多 connectTimeout；sink 必须在 run thread 不阻塞。**HostRuntime 已接 RpsClient 源码（HostRuntimeOptions::rps / ApplyRpsEvent / DrainRpsEvents）并已有
phase 2 RPS suite 297 checks（§7.9 RPS-06 / §7.11）；Matter 未接**。

`tests/test_mqtt_client.cpp`（00:00，runner [16/26]）已接入：**749 checks, 0 failure**；loopback fake
broker + fake creds；编译 MqttClient.cpp + MqttCodec.cpp + Mqtt.cpp + Crypto.cpp + OPENSSL_FLAGS +
`-lcrypto -pthread`（**不需要 -lssl**）。覆盖 MQTT 3.1.1 CONNECT/SUBSCRIBE/PUBLISH/PINGREQ/PINGRESP、
remaining-length varint、QoS0 入站与 QoS1 入站+PUBACK、五个 DUWI 订阅主题（QoS0，每 CONNACK 后重订）、
自动重连 5s→60s（可注入）、每次连接重新计算 DUWI clientId/username/password（时间戳重算）、
ping timeout、Stop 唤醒 reader、CONNACK 拒绝与 malformed server。**限制**：无 TLS（与 Go
AddBroker host:port 一致）、无 QoS2、无 Unsubscribe 公开 API、无离線队列、回调在 worker thread 且
不可调用 Stop/destroy；**未接 HostRuntime/service**。

`tests/test_host_runtime_rps.cpp`（00:06–00:07，runner [17/26]）已接入：**297 checks, 0 failure**；
host-only，fake CloudApi transport + `ApplyRpsEvent()` seam + 真实临时 SQLite。覆盖：DeviceValue /
DeviceGroupValue 经 mapper→EntityCatalog::ApplyState merge（缺字段保留、availability=kFresh、revision/事件、
dirty 持久化）；msg 数组/单对象/object.value 按序处理；strict gate（kBound 前/kFailure/kDisconnected 后、
code!="success"、msg absent/null 全 skip；kProtocolWarning 不改 bound view）；malformed msg/item/
缺失或错误 deviceNo/DeviceGroupValue-as-DeviceValue/unknown 或 ambiguous id/unknown state key/缺失 state/
mapping error 仅 stats+warnings，不 crash；持久化重启（新 hostEpoch、loaded stale、kBound reset、fresh
再更新→kFresh）；persistence failure（kPersistenceFailed、dirty 保留、事件 withheld、FlushPendingWrites
重试）；AppConfig.duwiRpsConfig 的 url/appKey/secretKey 配置、CloudApi::SessionInfo() 的 bindCredentials、
HostLogin 成功后才 Start RpsClient / Stop 时停；RpsClient 事件队列由 host 线程 Drain、拒绝连接后的
kFailure/kDisconnected 生命周期。

**仍有限制**：无 WS 成功 bind 的 E2E（由 RpsClient suite 352 覆盖；HostRuntime 只测 ApplyRpsEvent seam 与
refused loopback 生命周期）；无 MQTT/LAN/控制模式/commands/事件 loop/后台重连；RPS 只作用于 present
catalog；队列无界；warnings 仅通过 HostRuntimeRpsResult 暴露。矩阵 §7.11 HRPS-*。

`tests/test_lan_udp_service.cpp`（00:16，runner [18/26]）已接入：**17 test functions, 571 checks, 0 failure**；
loopback 127.0.0.1 + 可选 multicast probe（加入/发送失败打印 SKIP，不计 failure）；编译 LanUdpService.cpp +
UdpPackage.cpp + Crypto.cpp + JsonValue.cpp + OPENSSL_FLAGS + `-lcrypto -pthread`。覆盖：wire frame
（header/special/version/msgType/DeviceID/MessageID/payload-len/ciphertext）、Start/Stop/restart、
unicast 收到 event 的 source IP/port/MessageID/DeviceID/msgType/raw/plaintext/json/stats；
**默认严格 Go AES**（空 key 丢弃非空 payload、wrong/non-hex key 丢弃，invalid JSON 丢弃）；
`acceptPlaintextJson` **默认 false**，仅测试显式打开；空 payload heartbeat 无需 key；SendAck 无 key；
**ACK 仅在 matched source IP + MessageID（multicast 仅 messageId；任何 MsgType）时成功**；
重发 300/600/900ms、timeout ~930ms（默认 4 次 = initial+3 resends）；`SendJsonWithAck` 匹配成功/错 ID
不成功/超时；Stop 唤醒 ACK waiter、sink 内 Stop 不自 join 可 restart；畸形包只计数；发送错误可观察。
**限制**：不自动 ACK（调用者 SendAck）；不做 self-IP / DeviceID 过滤（HostRuntime 负责）；无周期心跳、
无设备表、无命令映射（HostRuntime 负责）；除 SendJsonWithAck 外无重试；**HostRuntime phase 3 LAN 248 已接（device only），Matter 未接**。

`tests/test_host_runtime_lan.cpp`（00:26–00:27，runner [19/26]）已接入：**248 checks, 0 failure**；
host-only，fake CloudApi transport + `ApplyLanEvent()` seam + 真实临时 SQLite（另用 loopback UDP frame +
acceptPlaintextJson=true 测真实 LanUdpService 启停/接收线程队列）。覆盖 Go device command payload
{type,data{sequence,route,property}} → DeviceNo=sequence-route → MapDeviceValue(profile, property) →
EntityCatalog::ApplyState partial merge（未知 key 忽略、availability=kFresh、revision/事件/持久化）；
所有 Go IsDeviceCommandType 接受、non-device(sys.reply/terminal.host) skip；**self-IP（非 loopback）/DeviceID==
sendDeviceId（默认 FFFFFFFFFFFF）/Go heartbeat(msgType2+空payload)/空payload/坏JSON/坏command/未知/歧义
id/mapping error 仅 counters+warnings**；Stop 后事件 kNotInitialized、Stop+Initialize 后 state/stableUid/event
sink/SQLite 持久（新 hostEpoch，loaded kStale 直到 accepted）；persistence failure→kPersistenceFailed+dirty
retained+event withheld→Flush retry；**LAN 生命周期**：options.lan 可选，只有 HostLogin 成功且
CloudApi SessionInfo().lanSecretKey 非空才 Start LanUdpService（login 失败/空 secret 不 start）；callback
线程只入队，DrainLanEvents() 在 host 线程应用；Stop join 并清 port。

**仍有限制**：**LAN device only（无 group LAN path）**；未做控制模式选路、ACK/心跳发送、终端/发现、
commands、事件 loop；未接 Matter。HostRuntime phase3；旧 460 / RPS 297 无回归（已把
LanUdpService.cpp + UdpPackage.cpp 补进旧两套链接源）。

`tests/test_command_builder.cpp`（00:30，runner [20/26]）已接入：**4614 checks, 0 failure**；无 OpenSSL；
测试源：DeviceCommandBuilder.cpp + JsonValue.cpp + model EntityTypes.cpp + UnitConversions.cpp。覆盖：
**38 device type（含 9-002 六子型及两个 binary window 子型）、14 group type、27 ProfileId** 枚举；
每个 accepted command 全量 exact compact JSON golden（`{"code":...,"value":...}` 与 value 类型/顺序）；
profile capability matrix（27×10 sweep）、unsupported action、missing/range/invalid enum、多字段顺序；
C-01/02/04/05/06 逐项；group 输出与共享 device builder 相同。**C-04 语义修正**：ventilation
kManual→`fa_work_mode "manual"`、kAuto→`"auto"`（按名映射，不采用 Go numeric write 的反向映射）；
**window 扩展**：支持 `control` 含 `"stop"`（Matter StopMotion；Go 的 position covering 只发 control_percent）；
**不复制 ColoredLight 300ms/snapshot 去重**（builder 纯函数、same request 重复产出、不吞 same-value/remote key）；
**RemoteKeyForm 由调用方选，默认 kCustomKeyCode**（kRemoteExecute 为 LAN shape；不选路径）；
**sensor 等无可控 profile → kUnsupportedProfile**（8 sensor profile）；错误带结构 field、无 pseudo command；
**HostRuntime phase 4 已接（221 checks）**（此前 lead 边界：没有调用 builder；现在 ExecuteCommand 使用 builder）。

`tests/test_host_runtime_commands.cpp`（00:41–00:42，runner [21/26]）已接入：**6 test functions / 221 checks,
0 failure**；host-only，fake CloudApi transport。覆盖：ExecuteCommand（device 与 device group）用
DeviceCommandBuilder 输出 → CloudApi batch body（houseNo、deviceNo|deviceGroupNo、commands 字段/顺序）、
requestId 透传/自动生成、accepted 结果；多命令 Go order；**accepted 只是 Host 接受，不改 EntityState /
revision / availability / present / event sink**；builder error→kUnsupported（profile/action）或 kRejected
（missing/range/invalid），不发 HTTP；unknown stableUid、pending、tombstone、not-initialized 各自 distinct
status、不发 HTTP；CloudApi 业务 error→kRejected（kind=kApi+code），transport/protocol→kIndeterminate，
state/revision/events 不变、requestId 保留；**SubmitCommand 异步**：validation 在 host 线程、CloudApi 在
single worker、completion 只从 `DrainCommandCompletions()` 在 host 线程取，FIFO，validation error 走同一
completion 队列；**Stop 时 worker 中已有 blocked command + 第二条 queued**：Stop join worker、两条都
complete，Stop 后 completion 仍可 Drain；Stop 后 Submit 返回空。
**仍有限制**：无 deadline/timeout/取消/幂等；无控制模式/LAN/MQTT 命令；无事件 loop。旧 460/297/248
无回归（4 套 HostRuntime 源集均补 DeviceCommandBuilder.cpp）。

`tests/test_matter_runtime_mapping.cpp` + `tests/run_matter_runtime_mapping_test.sh`（00:54–00:55，runner [22/26]）已接入：
**3368 checks, 0 failure**；SDK-free（只编 EntityTypes.cpp + UnitConversions.cpp，无 connectedhomeip/OpenSSL）。
覆盖：**原 3 profile（kOnOffLight / kTemperatureSensor / kWindowCoveringPosition）+ 第一波 5 个**
（kSwitch/kOutlet/kDimmableLight/kWindowCoveringHorizontalTilt/kWindowCoveringVerticalTilt→kWindowCoveringTilt）
的 record→DeviceDescriptor mapping；其他 profile/group → unsupported (nullopt)；IsRecordReachable
（present && fresh && online）；缺失必填 state / invalid range；温度 centi 范围、window lift 反向量
(100-open)*100 / target fallback / motion switch；physicalId = ToUniqueId(stableUid)。第一波另含
DimmableLight brightness↔LevelControl 换算（1→1、50→126、99→251、100→254；0→currentLevel=nullopt/OnOff=false）
与 tilt 换算（-90→0、0→5000、90→10000，可往返）、新 UnitConversions helpers、MatterRuntime CommandRequest
brightnessPercent/tiltDegrees → HostBridge→DeviceCommandRequest。此 suite **只测 SDK-free mapping**，不测
`MatterRuntime::*`（需 SDK）。

**Matter profile 第一波（01:34–01:39，主证据 `out/profiles-evidence/SUMMARY.md`；本轮已复核）**：
kSwitch → 0x010F、kOutlet → 0x010A、kDimmableLight → 0x0101+LevelControl、kWindowCovering tilt →
4-003/4-004（0x0202，Lift+Tilt FeatureMap 0x17，horizontal EndProductType 12 / vertical 11 / Type 8）。
ZAP endpoint2 WindowCovering 加 TargetPositionTiltPercent100ths(12)、CurrentPositionTiltPercent100ths(15)、
GoToTiltPercentage(8)，FeatureMap 5→0x17；由 generate.py 重生成 .matter，未手改（SUMMARY：diff 5 lines）。
证据复核：build.log exit0（01:41，2 objects 编译并 link）；4 个 seeded real-path smoke（switch/outlet/
dimmable/tilt）均在 endpoint 42 `added=1 ... failed=0`；mock smoke 4 device → 3/4/5/6；scripts/test
43/1009/57/37；run-host-tests mapping 703 + Host test entry OK。本轮 runner 全量 26 步 exit0、独立
`docs/test/logs/build-profiles.log` exit0（gn 6405 targets/613 files，ninja no work）。无 chip-tool/controller/ARM。
**wave5 后 27/27 non-Unknown profile 均有 mapping**（wave4 时 unsupported 的 kMultiParameterSensor/remotes/WindowCoveringBinary/WindowOpener/kOnOffGroup 已补，group records 见 §7.24）。**Phase-1 缺口**：DeviceTypeList revision 全部仍 1；Identify/Groups/Scenes
未暴露；OnOff FeatureMap 不在 dynamic metadata；Generated/AcceptedCommandList/AttributeList 不暴露；
LevelControl 跳 OnOffTransitionTime 等；tilt 方向为工程选择，需 Gate3 确认。

**Matter profile 第二波（01:52–01:54，主证据 `out/profiles-evidence/SUMMARY-wave2.md`；本轮已复核）**：
C-01 `kColorTemperatureOnlyLight` (3-002) → `0x0100` On/Off Light + ColorControl(CT-only)，**无 LevelControl**；
3-003 `kDimmableColorTemperatureLight` → `0x010C` Color Temperature Light + LevelControl + ColorControl(CT-only)；
C-02 `kColorLight` (3-004..006) → `0x0101` Dimmable Light + LevelControl + ColorControl(**HS+XY only**，
ColorCapabilities/FeatureMap 0x9，无 CT attrs/commands，**不冒充 0x010D**)。CT: FeatureMap/ColorCapabilities 0x10，
ColorMode/Enhanced=2，物理范围 1..65279，StartUp null；CT commands 4、HS+XY commands 12。
ZAP endpoint2 ColorControl 26 attrs/19 commands（generate.py 重生成 .matter；wave2-zap-generate.log）。
`UnitConversions` 新 HS/XY helpers（sRGB/D65→XYZ→xy，inverse，±1 round-trip，saturation0=D65，out-of-gamut clamp）；
`CommandRequest` 新 colorTemperatureKelvin/color → HostBridge→DeviceCommandRequest。
mapping suite **3198 checks**（TestColorTemperatureMapping/TestColorLightMapping/TestColorXyConversions）。
证据复核：wave2-build-final.log exit0（9 objects + link）；wave2-host-tests-final.log 26 步 + mapping 3198；
wave2-smoke ct-only/dimmable-ct/color/dimmable-after-color 均 endpoint 42 `added=1 ... failed=0`；scripts/test exit0；
无 chip-tool/controller/ARM。**限制**：C-01/C-02 认证债；StartUpColorTempMireds null；HS/XY ember 写入可能有中间态
host color 命令（最终值正确）；XY 输入量化到 canonical HS；ColorMode 是 mirror；DeviceTypeList revision 仍 1；
Identify/Groups/Scenes、AcceptedCommandList/AttributeList 不暴露；无 chip-tool/controller/ARM。wave3（Thermostat/
Heater/Ventilation）已启动，后续会改代码。


**Matter profile 第三波（02:08–02:16，主证据 `out/profiles-evidence/SUMMARY-wave3.md`；本轮已复核）**：
Thermostat 5-001 → `0x0301` Thermostat + `0x0013` BridgedNode；FeatureMap 0x23 (HEAT/COOL/AUTO)、
ControlSequenceOfOperation 0x04、SystemMode Off0/Auto1/Cool3/Heat4、SetpointRaiseLower。C-03：两个 occupied
setpoint 读同一 target；写任一个→target 且只发一个 `targetTemperatureCentiC`；等值 no-op（折叠 ember deadband0
的两次 Set）；MinSetpointDeadBand 0（非零 ConstraintError）；C-09 LocalTemperature 无 temperatureCentiC 时为 null、
不复制 target。Heater 5-002 → 同 `0x0301` HeatingOnly 模板（FeatureMap 0x1、ControlSeq 0x02、SystemMode 仅
Off/Heat，Cool/Auto 拒）。Ventilation 5-003 → `0x002D` Air Purifier + OnOff + FanControl（code-driven delegate）：
FanModeSequence OffHighAuto(4)、manual→High、off 0/0/0、manual 3/100/100、auto 5/null/100、FeatureMap 0x2 AUT、
Step→Failure。**AddDevice 初始化 bug fix**：mDevices[slot]/mStableUids[slot] 须在 emberAfSetDynamicEndpoint 前发布
（dynamic cluster init 读 external attribute callback；修复前 FanControl featureMap=0/sequence OffLowHigh）；
失败 ResetSlotData；Dimmable/CT-only/Color/tilt regression 仍 added=1 failed=0。ZAP endpoint2 加 Thermostat
(attrs+SetpointRaiseLower) 与 FanControl attrs，generate.py 重生成 .matter（delta ~920 lines）。
证据：wave3-build.log exit0；wave3-host-tests.log 3368；wave3-test-sh.log exit0；wave3 smoke thermostat/heater/
vent off/manual/auto endpoint42 added=1 failed=0。本轮独立 `docs/test/logs/build-profiles-wave3.log` exit0
（gn 6406 targets/616 files、ninja no work）。**限制**：C-03 相等 setpoint+deadband0；C-09 LocalTemperature nullable；
dynamic cluster functions=NULL → pre-attribute-changed callback 不跑，由 external write handler 验证；manual→High 为
C-04 工程选择（Gate3）；mirror 乐观；DeviceTypeList rev1/Identify/Groups/Scenes 缺口；无 chip-tool/ARM；
5-002 仍是 0x0301 HeatingOnly。wave4（sensors/window/remote/groups）已启动。


**Matter profile 第四波（02:30–02:38，主证据 `out/profiles-evidence/SUMMARY-wave4.md`；本轮已复核）**：
六传感器 profile 加入，**20/27**：Humidity 7-002→`0x0307` + RelativeHumidityMeasurement（0..10000，Min0/Max10000）、
Light 7-003→`0x0106` + IlluminanceMeasurement（min1/max65533，10000*log10(lux)+1）、AirQuality 7-007→`0x002C` +
AirQuality（C-11 表，FeatureMap 0x7）、CO2 7-006→`0x002C` + AirQuality + CarbonDioxideConcentrationMeasurement（MEA only,
Air, PPM；co2Ppm≤1000→Good 1，>1000→Poor 4独立于 HAP airQuality；min0 max10000）、Occupancy 7-008 / Motion 7-009→
`0x0107` + OccupancySensing PIR（FeatureMap 0x202、SensorType PIR/bitmap 0x01；替换 codegen 注册的实例）；
Motion 用同一 Occupancy bit。code-driven RH/Light cluster；AirQuality 自建 instance；occupancy 用 Unregister codegen +
注册 PIR cluster。ZAP 加六组 cluster via generate.py（wave4-zapgen-*.log）。**证据**：wave4-build exit0；mapping
**3368 checks**；wave4 smoke humidity/light/airquality/co2/occupancy/motion endpoint42 added=1 failed=0；全 27 profile
regression smoke 都 added=1 failed=0。**限制**：**kMultiParameterSensor(7-012) 未实现**；其他仍未支持
WindowCoveringBinary/WindowOpener/RemoteSwitch/RemoteLight/RemoteWindow/kOnOffGroup/all groups；min/max 和 AQ feature set 固定；
CO2 AQ 仅 C-07 阈值；Occupancy 替换 codegen 是 workaround；DeviceTypeList rev1/Identify/Groups/Scenes 缺口；无
chip-tool/controller/ARM。wave5 已完成（§7.24）。


**Matter profile 第五波（07:40–07:52，主证据 `out/profiles-evidence/SUMMARY-wave5.md`；本轮已复核）**：
**27/27 non-Unknown profile 全部有 mapping**。新增 7：kWindowOpener→既有 position template（kWindowCovering，需 liftPercent）；
kWindowCoveringBinary→0x0202 **LF-only FeatureMap 0x1**（无 PA_LF/target/position 属性；CommandHandler UpOrOpen/DownOrClose/StopMotion）；
kRemoteSwitch→0x010F / kRemoteLight→0x0100（per-endpoint CommandHandlerInterface 仅 On/Off/Toggle；record 无 state，mirror = 最后
accepted action，不是设备状态/不持久）；kRemoteWindow→0x0202 LF-only（仅 UpOrOpen/DownOrClose；StopMotion unsupported）；
kMultiParameterSensor→0x002C 单 endpoint 7 cluster（TemperatureMeasurement / RelativeHumidityMeasurement / AirQuality /
CO2 / TVOC / PM2.5 / PM10 concentration（后者 MEA only）；全部字段 optional，absent→nullable null，任一 present 可发布）；
kOnOffGroup→0x010A group-only；**group records** 对 11 个 host IsGroupProfile 接受（同 device template/state；其余 group profile unsupported）。
ZAP 加 TVOC/PM2.5/PM10 concentration clusters（generate.py，1399 insertions）。证据：wave5-build exit0；mapping **3368 checks**；
wave5 7 profile smoke + 27/27 regression smoke + group record smoke 都 added=1 failed=0；lead 的 capacity harness 4058 checks/10 fail
正好是 kOnOffGroup OnOff read（已修） → 等补测。**限制**：无 controller/chip-tool；remote mirror 乐观/不持久；
LF-only 无 position；WindowCoveringBinary/RemoteWindow Type=4/EndProductType=16；WindowOpener 用 position template；
MultiParameter 不含 CO/NO2/O3/PM1 等，Identify 仍缺；group records 用同 template；no ARM。


**Gate5 wiring update（08:00–08:01；StateStore 767→837；OTAs 1888）**：新增 `RunLegacyHomeKitStartupImport` helper
（`tests/test_state_store.cpp::TestLegacyHomeKitStartupImportHelper`；空路径 no-op、fresh open→import→close、ledger 幂等、
missing→kOpenFailed、v2 当旧库→kSchemaError、同文件→kInvalidArgument、v1 StateStore 先迁移+备份再导入）。
HostBridge 真实 path 已接 **`DXH_LEGACY_HOMEKIT_DB`**：`ThreadMain` 在 `HostRuntime::Initialize()` 前 import；
失败 ChipLogError 并 return 不 Initialize；成功 ChipLogProgress 计数；未设 env 行为不变；factory 用 mOptions.stableUidFactory
或 `platform::GenerateStableUid()`。仍未做：自动探测/CLI/status 错误码/进程级实测（HostBridge 无 host runner 单测，仅 build）。
**OtaBootGate**（`DXH_OTA_ROOT` optional；`DXH_OTA_CONFIRM_DELAY_SECONDS` 默认30）已合入 HostBridge，gate 在 legacy import
之前调用 `RecoverAtBoot`；kRolledBack/kRestored → RequestMatterEventLoopStop 重新由 service manager 启动；`/api/status`
新增 `ota` 对象；无下载/OTA HTTP 控制 route；未用真实配置跑带 DXH_OTA_ROOT smoke。OTAs suite 1756→**1888**。


新增 `src/bridge/MatterRuntime.{h,cpp}`、`MatterRuntimeMapping.h`（`src/app/BUILD.gn` 已加源）；lead 复跑
build.sh exit0，本轮另跑 `scripts/build.sh` exit0（gn 6404、ninja no work；日志
`docs/test/logs/build-matter-runtime.log`）。API/语义：`Initialize`/`Shutdown`/`SetCommandSink`、
`ApplySnapshot`/`ApplyRecord`、`PostApplyRecord`/`PostApplySnapshot`（ScheduleWork 到 Matter 线程）、
`GetStats`；**stableUid 是唯一身份**（UniqueID = ToUniqueId(record.stableUid)，不调用 MakeStableUniqueId）；
snapshot 全量删未出现端点、ApplyRecord 不删无关端点；reachable=present && fresh && online；revision
旧记录忽略/hostEpoch 重置；缺 mandatory state/超 range 不发布、已有端点保持 last valid 并 Reachable=false；
empty name 不覆盖；重复快照 idempotent。
**phase 1 之后**：组合根 phase1（§7.17）已接 BridgeApplication 真实 path、HostRuntime 事件 sink、恢复持久 endpointPublication；
wave5 后支持 **27/27** non-Unknown profile（group records 限 11 个 IsGroupProfile）；无 chip-tool/controller/ARM 验证（§7.24）。

`tests/test_endpoint_publication_recovery.cpp` + `tests/run_endpoint_publication_recovery_test.sh`（01:14–01:17，runner [23/26]）
已接入：**62 checks, 0 failure**；SDK-free（无 connectedhomeip），真实临时 SQLite；测 `HostRuntime::LoadEndpointPublications` /
`SaveEndpointPublication` / `SetEndpointPublicationActive` 的 StateStore 封装、**恢复顺序**（Load→active 与
inactive 全部 restore→再 Acquire；与 BridgeEndpointManager::RestoreEndpointPublication+AddDevice 同序列，manager 本身需
SDK）、重启（新 HostRuntime/新 hostEpoch 同 SQLite 文件）同 stableUid 同 endpointId、retired 行保留 id 不被新 stableUid 复用。

**OPS local admin round 2（runner [24/26]，472 checks, 0 failure）**：新增 `src/app/LocalAdminHttp.*` + `MatterAdmin.*`
与 `tests/test_local_admin_http.cpp` / `run_local_admin_http_test.sh`（**472 checks**）。安全审查（`LOCAL_ADMIN_SECURITY_REVIEW.md`）：
默认/组合根 **loopback 127.0.0.1**；`DXH_ADMIN_TOKEN` 强制（空/未设 → HostBridge 不启动 listener；`Start()` 在 socket 前拒绝空 token）；
**所有路由先认证**（无/错 token/Basic→401，回调不调用；constant-time；无 CORS）；请求头/体/超时有限制。
Round 2 新路由：**GET `/matter/onboarding` 200** 返回真实 SDK SetupPayload 的 QR base38/manual code/discriminator/vendor/
product/window state；`payloadAvailable` 与 `usable` 分开（window closed 时 payloadAvailable 可 true 而 **usable=false**）；
GET `/matter/fabrics`、POST `/matter/fabrics/remove`（**确认短语绑定 index：`remove-fabric-N`、index 1..254，缺/错→400 且不回调**）；
POST `/matter/factory-reset` 必须 exactly `{"confirm":"factory-reset-matter"}` → **202**，scope=`matter-sdk-fabric-table`：
仅清 SDK fabric table + delegates ACL/group/session；`ConfigurationMgr().InitiateFactoryReset()` 在 Darwin no-op；
**不清 Host SQLite / endpoint publication registry / endpoint-id history / cloud binding**。`/homekit/pin`→**404**；无 OTA/migration
路由。`MatterAdmin` 经 PlatformMgr ScheduleWork 到 Matter 线程，错误区分 unavailable/invalidTimeout/alreadyOpen/sdk/scheduler/
timeout/cancelled/fabricNotFound，不把失败当成功；token 不写日志（代码审查）。Caveat：HTTP 明文仅 loopback；无 rate limiting/
持久审计；本 suite SDK-free，不含 HostBridge env gating；`out` 下无 SDK commissioning smoke 落盘日志（lead 报告成功，本轮未独立复跑）。

**组合根 phase 1（`src/app/HostBridge.*`，01:14–01:22）**：`BridgeApplication` 配置可加载时走真实 path，否则 legacy
MockDeviceAdapter（真实 path Start 失败也不再 fallback）。真实 path 配置：`HostBridge::AppConfigPath()` =
`$DXH_APP_CONFIG`（非空时）或 `/etc/hostconfig/appconfig.yaml`；HostConfig 用 `LoadDefaultHostConfig()`。
**host worker 线程独占 HostRuntime**（`ThreadMain`: 初次 `SynchronizeOnce`；**200ms tick**；失败重试 **30s**；不碰
Matter 对象）；**Matter 线程 500ms timer 只拉 `TakePendingEndpointPublicationChanges()` → host queue**（不触 HostRuntime/SQLite）。
启动顺序：**先恢复持久 endpointPublication 再 `ApplySnapshot`**；publication 持久化 active/inactive；event sink→
`PostApplyRecord`；command sink→host 队列→`SubmitCommand`；completion/DrainRps/DrainLan 在 host worker。
**Stop 顺序**：停 timer→交完 journal→join host worker（HostRuntime::Stop）→清 command sink→`MatterRuntime::Shutdown`；
teardown 产生的 publication change 丢弃。`src/app/BUILD.gn` 接入 v2 host/duwi/platform 源 + SQLite/BoringSSL TLS sources/cflags
（BoringSSL cast/#if 适配；Security TLS 未降级）。
**限制**：成功后无周期 resync；命令完成目前只日志；控制模式/MQTT/ARM 未做；27/27 profile mapping 与 admin HTTP 已做；OTA OtaBootGate 可选接 HostBridge（`DXH_OTA_ROOT`）但无 systemd/下载；无 controller。
**独立证据**：`scripts/build.sh` exit0（log `docs/test/logs/build-composition-root.log`；binary 01:22:25 晚于
HostBridge.cpp 01:22:19；HostBridge.cpp.o/MatterRuntime.cpp.o 存在）。无配置 mock smoke（cwd=/tmp，
`DXH_APP_CONFIG` unset、无 hostconfig/appconfig）：`HostConfig not loadable (... /etc/hostconfig/hostconfig.yaml ...)
using the legacy MockDeviceAdapter path`；discovered 4；endpoint 3/4/5/6；ready；SIGTERM shutdown；timeout exit 124
（log `docs/test/logs/run-composition-root-mock.log`）。

**255 endpoint host/in-process provider capacity FINAL（2026-12-24，证据 `out/capacity-integration/{run,fresh,restart}.log`）**：
fresh **4475 checks/0**、restart **1349 checks/0**。255 active（3..257）含 55 kMultiParameterSensor（8 ember server
clusters+Descriptor；ServerList max9）+ 4 个 wave5 kind + 10 group records；root PartsList 256、aggregator 255；
256th 拒绝 `capacity_exhausted` 且 state intact；remove endpoint126→新 uid 258（不复用）；persist 256 rows
(active=255,tombstone=1) → restart nextEndpointId=259 且 255/255 stableUid→endpointId matched。host 资源
~17.6MiB / 0.21s（macOS，不是 Gate5）。**范围**：host in-process CodegenDataModelProvider，不是 chip-tool/
controller session；无订阅/report；无 Linux ARM；无 24–72h 长稳；无 controller；不并入 SDK-free 26 步 total。
**命令/CI**：`tests/run_matter_capacity_integration.sh`（build `dxh-matter-capacity-harness` 后 fresh+restart；
需 TCP 5540 空闲，等待最多180s）；建议 self-hosted matter-build CI job 串行/5540 独占，不加进 run_host_tests.sh。

### 2.6 未执行/不可测

| 测试 | 原因 |
|---|---|
| chip-tool pairing / Descriptor / OnOff / Temperature / BDBI Read/Invoke/Subscribe | 本机 `third_party/connectedhomeip/out` 不存在已建 chip-tool；本轮未构建（SDK 环境仅勉强可 gen） |
| Apple Home / Google / Alexa / HA 互操作 | 无目标控制器/人工 UI，且不是 Linux ARM |
| 255 真实 controller / ARM / 长稳验收 | host/in-process provider FINAL 已通过（fresh 4475/0、restart 1349/0；§7.25），但无 chip-tool/controller、无 Linux ARM、无 24–72h 长稳；不能作 Gate5 |
| 真实 OTA 系统 / 重启保持 fabric / 多 fabric / 真实掉电 | OTA host 单测 1888 + OtaBootGate + fork 掉电注入已过；HostBridge 可选 `DXH_OTA_ROOT` 仅编译验证（未用真实配置跑 smoke）；无 systemd/真实断电/ARM |
| Linux ARM 构建/资源 | 本机是 macOS arm64，按 v2 §1.3 不能作为验收 |

---

## 3. 本轮新增的测试资产（未改生产源码）

| 文件 | 作用 |
|---|---|
| `tests/test_contract_v2.cpp` | 93 checks：把现有 3 个 DeviceKind、Mock 发现快照/顺序/失败 status、窗帘与温度边界、可达性通知，以及 **StableId 的 5 个 golden 向量** 锁住（防止已暴露 UniqueID 被静默改掉） |
| `tests/test_v2_regressions.cpp` | 123 checks：F-01…F-04 以及 F-11/F-12 修复后的正式回归（mired 65279 上界、零 stableUid 拒绝、CatalogSnapshot revision/tombstone、ValidateState 范围校验、EventQueue 容量边界）；原 `tests/review` 探针已转正并删除 |
| `tests/run_host_tests.sh` | 统一宿主入口（26 步）：`scripts/test.sh` → contract → v2 regression → duwi protocol golden → HostConfig → HostConfig security → net transport → StateStore → SecureRandom → CloudApi → StateMapper → AppConfig → matter capacity → HostRuntime → RPS client → MQTT → HostRuntime RPS → LAN UDP → HostRuntime LAN → command builder → HostRuntime commands → MatterRuntime mapping → endpoint recovery → local admin → OTA → repository invariants；不依赖 SDK（需 OpenSSL libssl/libcrypto + sqlite3） |
| `tests/test_net_transport.cpp` | 689 checks：URL/HTTP/WebSocket/TLS 回环测试（运行时自签证书）；需 OpenSSL libssl+libcrypto+pthread |
| `tests/test_host_config_security.cpp` | 本审计新增 69 checks：HostConfig 错误码覆盖（kCannotRead、k2/k3 错误归属、损坏 PKCS7、环境、malformed base64、文件加载往返） |
| `tests/test_state_store.cpp` | 837 checks：SQLite StateStore schema/round-trip/endpoint UNIQUE/事务/reopen 等（真实临时 DB） |
| `tests/test_secure_random.cpp` | 2306 checks：stableUid/hostEpoch CSPRNG（OpenSSL RAND_bytes）；1000 UID + 100 epoch 唯一性 |
| `tests/test_cloud_api.cpp` | 741 checks：CloudApi/JsonValue，可用 loopback HTTP server 模拟完整登录/重试/协议错误 |
| `tests/test_state_mapper.cpp` | 1293 checks：38 device/14 group type 的 state 映射、strict type/enum、partial merge（无 OpenSSL） |
| `tests/test_app_config.cpp` | 16 test cases / 460 checks：AppConfig YAML 子集、解密、错误码与 MakeCloudApiOptions |
| `tests/test_matter_capacity.cpp` | 348 checks：capacity pre-work（allocator/journal/UniqueID；host-only，不是 255 SDK 验收） |
| `tests/test_host_runtime.cpp` | 460 checks：HostRuntime phase 1 同步云快照核心（fake transport + 真实 SQLite）；RpsClient 源码接线由 phase 2 suite 覆盖 |
| `tests/test_host_runtime_rps.cpp` | 297 checks：HostRuntime phase 2 RPS 状态回填（ApplyRpsEvent seam、persist/restart、config/lifecycle） |
| `tests/test_rps_client.cpp` | 352 checks：LINK/BIND/KEEPALIVE/`&excision&` 的 RPS 客户端状态机（loopback；无自动重连） |
| `tests/test_mqtt_client.cpp` | 749 checks：MQTT 3.1.1 client（CONNECT/SUBSCRIBE/PUBLISH/PING、QoS0/1、重连、凭据重算；loopback） |
| `tests/test_lan_udp_service.cpp` | 571 checks / 17 test functions：LAN UDP service（loopback、严格 AES、ACK 重传、可选 multicast probe） |
| `tests/test_host_runtime_lan.cpp` | 248 checks：HostRuntime phase 3 LAN 状态回填（device only；self-IP/DeviceID filter、sequence-route merge、lanSecretKey、启停/队列） |
| `tests/test_command_builder.cpp` | 4614 checks：DUWI cloud command builder（38 device/14 group/27 profiles；C-04；window 扩展；纯函数不去重） |
| `tests/test_host_runtime_commands.cpp` | 6 test functions / 221 checks：HostRuntime phase 4 command submission（ExecuteCommand 同步、SubmitCommand 单 worker、completion Drain、Stop join） |
| `tests/test_matter_runtime_mapping.cpp` + `tests/run_matter_runtime_mapping_test.sh` | 3368 checks：MatterRuntime wave5 后 SDK-free mapping（27 profile enumerator；含 switch/outlet/dimmable/tilt、CT/Color、Thermostat/Heater/Ventilation、humidity/light/CO2/air-quality/occupancy/motion、WindowCoveringBinary/Opener、Remote*、MultiParameterSensor、OnOffGroup 与 group records） |
| `tests/test_endpoint_publication_recovery.cpp` + `tests/run_endpoint_publication_recovery_test.sh` | 62 checks：HostRuntime endpoint publication 三个方法 + allocator 恢复顺序/重启/retired 保留 |
| `tests/test_local_admin_http.cpp` + `tests/run_local_admin_http_test.sh` | 472 checks：LocalAdminHttp loopback/token/路由/限制安全测试（见 LOCAL_ADMIN_SECURITY_REVIEW.md） |
| `tests/test_ota.cpp` + `tests/run_ota_test.sh` | 1888 checks：OTA manifest/Ed25519 fail-closed、stage/activate/rollback、fork 掉电注入；见 docs/OTA.md |
| `tests/check_repo_invariants.sh` | SDK-free include 边界、配置/ZAP 两端 255 同步、数据模型输入存在性 |

运行方式（绝对路径）：

```bash
cd /Volumes/work/Program/dxh.matter.core.new
./tests/run_host_tests.sh
```

`scripts/test.sh` 仍可单独运行。`tests/run_host_tests.sh` 不替代 `scripts/test.sh`；
它在其上补 contract/golden 与不变量检查，可放进未来的 CI/提交前入口。
未来 v2 实现落地后，`tests/test_contract_v2.cpp` 的模型假设需随
`DeviceKind`/`AdapterStatus` 演进而修订（见矩阵与 TEST_PLAN 的“测试位”）。

---

## 4. 本轮观察到的缺口（摘要；完整矩阵见 FEATURE_MATRIX.md）

1. 实现仍远未达到 v2：HostRuntime **phase 1** 已存在（`SynchronizeOnce` 同步云快照，460 checks），
   RpsClient 状态机 352 checks、MQTT client 749 checks 与 LanUdpService 571 checks 已有；
   HostRuntime 已接入 RpsClient 源码；phase 2 RPS suite 297 checks 已测（§7.11）；HostRuntime phase 3 LAN 248 checks 已接（device only）；
   DeviceCommandBuilder 4614 checks 已有；HostRuntime phase 4 commands 221 checks 已接；MatterRuntime mapping wave5 后 3368 checks（§7.16/§7.18/§7.19/§7.20/§7.21/§7.24）；组合根 phase 1 已接（§7.17）；
   RPS/MQTT/LAN/UDP 高层、commands 超时/取消/幂等/控制模式/LAN/MQTT 命令、后台事件循环、Matter 接线、旧库 migration、
   candidateRemoved 保护、有界 outbox 仍未做。现有 `EntityCatalog`、`EventQueue`（有界 4096，F-11 已修）、
   `StateStore`（837）、SecureRandom 2306、StateMapper 1293、AppConfig 460、duwi 协议 913、
   网络 689、CloudApi 741、HostConfig 32+69 等零件已有宿主测试；没有控制器管理面。
2. Mock 路径仍是固定 4 设备（Lamp1/2、Temp1、Curtain1）；MatterRuntime mapping 已覆盖 27/27 profile
   （含 group records），但真实 DUWI 协议适配器/端到端 controller 验收仍缺。
3. **255 capacity FINAL（host/in-process provider）已通过，不是 Gate5**：fresh 4475/0、restart 1349/0；
   255 active（3..257）、256th rejected、root PartsList 256 / aggregator 255、mixed 255 含 55
   kMultiParameterSensor（8 ember server clusters+Descriptor；ServerList max9）+4 wave5 kind+10 group；
   资源 ~17.6MiB / 0.21s（macOS）。仍无 chip-tool/controller、Linux ARM、24–72h 长稳；CAP-06/07 仍 BLOCKED
   （§7.25；证据 out/capacity-integration/run.log）。
4. 模型补丁（EntityTypes/UnitConversions/EndpointIdAllocator/EntityCatalog/StateMapper/
   AppConfig）已有宿主/模型层进展；HostRuntime phase 1 已把 CloudApi→StateMapper→EntityCatalog→
   StateStore 的同步云快照串起来（460 checks）；MatterRuntime mapping wave5 后（3368 checks；§7.18/§7.19/§7.20/§7.21/§7.24）
   与组合根 phase 1 已存在，但 StateMapper→Matter endpoint 端到端集成仍未验证，不能算集成通过。
5. 测试可注入性不足（详见 TEST_PLAN §6）：无 fake clock、无网络/IPC fixture
   注入、无异步 CommandResult sink、无健康/容量可观测接口、单例/静态 handler
   难隔离；Mock 适配器仍编入生产 target（`src/app/BUILD.gn`）。

---

## 5. 原始证据文件

- `docs/test/logs/baseline-meta.txt` — 时间、OS、HEAD、`git status`
- `docs/test/logs/build-baseline.log` — 无 PATH 的 build 失败（exit 127）
- `docs/test/logs/build-baseline-toolpath.log` — 带 PATH 的 build 成功
- `docs/test/logs/ninja-baseline.log` / `ninja-dryrun.log` — `no work to do`
- `docs/test/logs/run-baseline.log` — 25s 启动烟测原日志（187 行）
- `docs/test/logs/host-tests-v2.log` — 新宿主入口实测
- `docs/test/TEST_PLAN.md` — 分层入口、fixture replay 位、控制器测试位、可测试性缺口
- `docs/test/FEATURE_MATRIX.md` — 可追踪要求矩阵（C-01…C-13、设备/群组、255、失败语义）

---

## 6. 历史观察项（已解决）

- **RPS read-timeout 偶发 — RESOLVED（2026-12-24）**。Root cause：KeepAlive 漂移 + send 失败覆盖了 reader
  terminal，导致 detail 在 "read timeout" 与 terminal race 文案之间竞态。修复：`src/host/RpsClient.cpp` 增加
  `kReaderTerminalGrace=200ms`、`TakeReaderTerminal`、固定步进心跳；`tests/test_rps_client.cpp` 的
  `TestKeepAliveAndReadTimeout` 接受 canonical 或 terminal race 文案。回归：40 轮 RPS 全绿；本轮 [15/26]
  **352 checks, 0 failure**（计数仍 352）。
- **MQTT suite SIGPIPE — RESOLVED（2026-12-24）**。Root cause：`tests/test_mqtt_client.cpp` fake broker 的
  socket `send` 没有 `MSG_NOSIGNAL`/`SO_NOSIGPIPE`，对端关闭/自身 shutdown 后写会触发 SIGPIPE 杀进程
  （exit 141）。修复在测试侧 fake broker 按平台设 `SO_NOSIGPIPE`/`MSG_NOSIGNAL`；新增回归
  `TestMqttBrokerWriteAfterOwnShutdownDoesNotKillTest`（不计 check）。本轮 [16/26] **749 checks, 0 failure**
  （计数仍 749）。
- 2026-12-24 最终确认：`tests/run_host_tests.sh` **26 步 exit 0、22352 checks、0 failure**；独立 build
  `docs/test/logs/build-flake-fixes.log` exit 0。此前两项仅保留为历史记录，不再算未解决观察项。
