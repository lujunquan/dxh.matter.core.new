# v2 持续测试计划与自动化入口

- 日期：2026-12-23
- 依据：`docs/DESIGN.md`（v2）§2–6、§10；历史证据 `docs/DESIGN_V1_TWO_PROCESS.md` §10。
- 配套：`docs/test/FEATURE_MATRIX.md`（逐项要求/证据/状态）、`docs/test/BASELINE_TEST_REPORT.md`（本轮实测）、`docs/test/logs/`（原件）。
- 目标：把“设计条款”变成可独立运行、可回归、可追踪（C-01…C-13 / 255 / 单位 / 失败语义）的测试；
  不把设计稿当已实现。

---

## 1. 入口清单（当前可用，已实测）

| 入口 | 内容 | 当前结果 |
|---|---|---|
| `./scripts/test.sh` | SDK 无关宿主单测：`core`（43）+ `domain`（1009）+ `catalog`（57）+ `event-queue`（37） | **全部 0 failure，exit 0** |
| `./tests/run_host_tests.sh` | 26 步：`scripts/test.sh` → `tests/test_contract_v2.cpp`（93）→ `tests/test_v2_regressions.cpp`（123）→ `tests/test_duwi_protocol.cpp`（913，OpenSSL）→ `tests/test_host_config.cpp`（32，OpenSSL）→ `tests/test_host_config_security.cpp`（69，OpenSSL）→ `tests/test_net_transport.cpp`（689，OpenSSL/pthread）→ `tests/test_state_store.cpp`（837，sqlite3）→ `tests/test_secure_random.cpp`（2306，OpenSSL）→ `tests/test_cloud_api.cpp`（741，OpenSSL/pthread）→ `tests/test_state_mapper.cpp`（1293，无 OpenSSL）→ `tests/test_app_config.cpp`（460，OpenSSL）→ `tests/test_matter_capacity.cpp`（348，无第三方）→ `tests/test_host_runtime.cpp`（460，OpenSSL+sqlite3）→ `tests/test_rps_client.cpp`（352，OpenSSL/pthread）→ `tests/test_mqtt_client.cpp`（749，OpenSSL/pthread）→ `tests/test_host_runtime_rps.cpp`（297，OpenSSL+sqlite3）→ `tests/test_lan_udp_service.cpp`（571，OpenSSL/pthread）→ `tests/test_host_runtime_lan.cpp`（248，OpenSSL+sqlite3）→ `tests/test_command_builder.cpp`（4614，无第三方）→ `tests/test_host_runtime_commands.cpp`（221，OpenSSL+sqlite3）→ `tests/run_matter_runtime_mapping_test.sh`（3368，无 SDK/OpenSSL）→ `tests/run_endpoint_publication_recovery_test.sh`（62，OpenSSL+sqlite3）→ `tests/run_local_admin_http_test.sh`（472，无 SDK/OpenSSL）→ `tests/run_ota_test.sh`（1888，OpenSSL libcrypto）→ `tests/check_repo_invariants.sh`；自动探测 OpenSSL 与 sqlite3 | **Host test entry: OK，exit 0** |
| `./tests/check_repo_invariants.sh` | SDK-free include 边界；`CHIP_DEVICE_CONFIG_DYNAMIC_ENDPOINT_COUNT` 与 `-DDYNAMIC_ENDPOINT_COUNT` 两边=255；ZAP 输入存在 | 4 项 PASS |
| `tests/test_duwi_protocol.cpp`（`run_host_tests.sh` [4/26]） | DUWI 协议原语 golden（Crypto/Signatures/Mqtt/UdpPackage/ApiPayloads），需 OpenSSL libcrypto（自动探测） | **913 checks, 0 failure**；已接入 runner；`scripts/test.sh` 尚未接 |
| `tests/test_v2_regressions.cpp`（`run_host_tests.sh` [3/26]） | F-01…F-04、F-11、F-12 修复后的**正式回归**：mired 65279 上界、零 stableUid 拒绝、CatalogSnapshot revision/tombstone、ValidateState 范围校验、EventQueue 容量边界 | **123 checks, 0 failure**；原 `tests/review` 探针已删除 |
| `tests/test_host_config.cpp`（`run_host_tests.sh` [5/26]） | HostConfig base64、k2/k3 解密、环境、错误码既有 32 checks；需 OpenSSL libcrypto + `src/duwi/Crypto.cpp` | **32 checks, 0 failure**；已接入 runner |
| `tests/test_host_config_security.cpp`（`run_host_tests.sh` [6/26]，本审计新增） | HostConfig 安全/错误码补测：kCannotRead、k2/k3 错误归属、损坏 PKCS7、环境、malformed base64、LoadHostConfigFile | **69 checks, 0 failure**；已接入 runner |
| `tests/test_net_transport.cpp`（`run_host_tests.sh` [7/26]） | DUWI 网络传输层（Url/HttpClient/WebSocketClient/TLS）：127.0.0.1 回环 HTTP/HTTPS/WS/WSS，运行时自签证书；需 OpenSSL libssl+libcrypto+pthread | **689 checks, 0 failure**；已接入 runner；ASan/UBSan/TSan 作者报告同过（本轮未独立复跑） |
| `tests/test_state_store.cpp`（`run_host_tests.sh` [8/26]） | SQLite StateStore：**schema v1→v2 迁移+备份+idempotent**、LegacyHomeKitImport（device/group ledger、SourceKey 合并、guards、事务回滚、strict/unknown profile 等；`RunLegacyHomeKitStartupImport` helper）、EntityRecord round-trip、endpoint_publication UNIQUE、事务回滚、reopen/session mark；需 `-lsqlite3` | **837 checks, 0 failure**；已接入 runner；真实临时 SQLite 文件；HostBridge 已接 `DXH_LEGACY_HOMEKIT_DB`（ThreadMain 在 Initialize 前导入；失败不 Initialize；未设 env 行为不变）；无 host 单测/自动探测/CLI/status |
| `tests/test_secure_random.cpp`（`run_host_tests.sh` [9/26]） | CSPRNG stableUid/hostEpoch（OpenSSL RAND_bytes）：1000 UID/100 epoch 唯一性、nil/zero-size 边界；需 `-lcrypto` | **2306 checks, 0 failure**；已接入 runner |
| `tests/test_cloud_api.cpp`（`run_host_tests.sh` [10/26]） | DUWI Cloud HTTP API（CloudApi/JsonValue）：loopback HTTP server，fake tokens；HostLogin/GetDevices/重试/协议错误；需 OpenSSL libssl+libcrypto+pthread | **741 checks, 0 failure**；已接入 runner；差异登记 `CLOUD_API_DIFFERENCES.md` |
| `tests/test_state_mapper.cpp`（`run_host_tests.sh` [11/26]） | DeviceStateMapper：38 device/14 group type → EntityState，strict types/enums、partial Map/Apply/Merge；**无 OpenSSL** | **1293 checks, 0 failure**；已接入 runner；差异登记 `STATE_MAPPER_DIFFERENCES.md` |
| `tests/test_app_config.cpp`（`run_host_tests.sh` [12/26]） | AppConfig：YAML 子集、必选/可选段、appKey/secretKey/log secret 解密、错误码；需 OpenSSL libcrypto | **16 test cases, 460 checks, 0 failure**；已接入 runner |
| `tests/test_matter_capacity.cpp`（`run_host_tests.sh` [13/26]） | capacity pre-work：EndpointIdAllocator 255/256、>257、0xFFFE、restore、EndpointPublicationJournal、FNV UniqueID golden；无第三方库 | **348 checks, 0 failure**；host-only，**不是 255 SDK 验收**；见矩阵 §7.7 / DOC_DRIFT.md |
| `tests/test_host_runtime.cpp`（`run_host_tests.sh` [14/26]） | HostRuntime phase 1：只同步云快照（fake transport + 真实 SQLite）；状态/名称/online/候选 tombstone、stableUid 持久化、失败保留 stale、pending、sink reentrancy、Options wiring | **460 checks, 0 failure**；RPS/MQTT/LAN/commands/event loop/Matter/旧库 migration 未做（§7.8） |
| `tests/test_rps_client.cpp`（`run_host_tests.sh` [15/26]） | RPS WebSocket 客户端：LINK/BIND 状态机、KEEPALIVE 20s、readTimeout、`&excision&`、msg null/absent 不分发、Stop 语义；loopback RFC6455 | **352 checks, 0 failure**；HostRuntime 已接 RpsClient 源码 + phase 2 RPS 297 checks 已测；Matter 未接；无自动重连、inbox unbounded 等限制见 §7.9 |
| `tests/test_mqtt_client.cpp`（`run_host_tests.sh` [16/26]） | MQTT 3.1.1 client：CONNECT/SUBSCRIBE/PUBLISH/PING、QoS0/QoS1 入站+PUBACK、5 主题订阅、自动重连 5s→60s、每连重算 DUWI 凭据 | **749 checks, 0 failure**；限制（无 TLS/QoS2/Unsubscribe/离线队列）见 §7.10；未接 HostRuntime/service |
| `tests/test_host_runtime_rps.cpp`（`run_host_tests.sh` [17/26]） | HostRuntime phase 2 RPS 状态回填：DeviceValue/GroupValue via mapper→ApplyState、strict bound gate、malformed warnings、persist/restart、config/credentials、lifecycle | **297 checks, 0 failure**；限制（无 WS 成功 bind E2E、无 MQTT/LAN/control/commands/loop/后台重连；RPS 仅 present catalog；队列无界；warnings 仅结果暴露）见 §7.11 |
| `tests/test_lan_udp_service.cpp`（`run_host_tests.sh` [18/26]） | LAN UDP service：UdpPackage/AES、Start/Stop/restart、strict AES/acceptPlaintextJson default false、ACK match(source IP+MessageID; multicast 仅 MessageID)/重发 300/600/900ms timeout ~930ms；loopback + 可选 multicast probe | **571 checks / 17 test functions, 0 failure**；无自动 ACK/self-IP/DeviceID 过滤/周期心跳/设备表/命令映射（HostRuntime 负责）；HostRuntime phase 3 LAN 248 已接（device-only） |
| `tests/test_host_runtime_lan.cpp`（`run_host_tests.sh` [19/26]） | HostRuntime phase 3 LAN 状态回填：Go sequence-route→EntityState partial merge、self-IP/DeviceID 过滤、SessionInfo.lanSecretKey、启停/队列、persist/restart；device only（无 group LAN path） | **248 checks, 0 failure**；未做控制模式选路/ACK 心跳/终端发现/commands/事件 loop；见 §7.13 |
| `tests/test_command_builder.cpp`（`run_host_tests.sh` [20/26]） | DeviceCommandBuilder：38 device/14 group/27 ProfileId、C-01/02/04/05/06、window 扩展、27×10 capability sweep、exact JSON golden；无 OpenSSL | **4614 checks, 0 failure**；C-04 语义修正、不复制 300ms/snapshot 去重、RemoteKeyForm 默认 kCustomKeyCode、sensor→kUnsupportedProfile；HostRuntime phase 4 已接 |
| `tests/test_host_runtime_commands.cpp`（`run_host_tests.sh` [21/26]） | HostRuntime phase 4 command submission：ExecuteCommand 同步、SubmitCommand 单 worker + DrainCommandCompletions；builder error→unsupported/rejected；CloudError transport/protocol→indeterminate、api/auth→rejected；accepted 不改 state/revision/availability/outbox；unknown/pending/tombstone/not init；Stop join 排空/Stop 后 Drain | **6 test functions / 221 checks, 0 failure**；无 deadline/timeout/取消/幂等；无控制模式/LAN/MQTT 命令（见 §7.15） |
| `tests/test_matter_runtime_mapping.cpp` + `tests/run_matter_runtime_mapping_test.sh`（`run_host_tests.sh` [22/26]） | MatterRuntime mapping 第五波后（SDK-free；27/27 profile）：含 WindowOpener / WindowCoveringBinary / Remotes / MultiParameterSensor / OnOffGroup + group records + 前四波；reachability、required state/range、brightness/tilt/HS↔XY 换算与 commands、stableUid→physicalId；3368 checks | **3368 checks, 0 failure**；不测 MatterRuntime::*（需 SDK）；组合根 phase1 已接（§7.17）；group records 限 11 IsGroupProfile；C-01/C-02 认证债、HS 中间态、XY 量化 HS、rev=1/Identify/Groups/Scenes、remote mirror 乐观、LF-only 无 position、无 chip-tool/controller/ARM |
| `tests/test_endpoint_publication_recovery.cpp` + `tests/run_endpoint_publication_recovery_test.sh`（`run_host_tests.sh` [23/26]） | HostRuntime Load/Save/SetEndpointPublicationActive 持久化 seam；active+inactive→EndpointIdAllocator 恢复→Acquire；重启同 stableUid 同 id、retired 保留 | **62 checks, 0 failure**；SDK-free 模拟；组合根 phase1 HostBridge 配置真实 path / host worker 200ms / Matter 500ms timer / publications→ApplySnapshot / Stop 顺序（见矩阵 §7.17） |
| `tests/test_local_admin_http.cpp` + `tests/run_local_admin_http_test.sh`（`run_host_tests.sh` [24/26]） | Local admin HTTP security（round2）：loopback-only + 强制 DXH_ADMIN_TOKEN、所有路由先认证/401、无 CORS、请求限制；`/homekit/pin` 404；onboarding 200（真实 SDK payload；usable 仅窗口开）；fabrics GET；fabric remove confirm 绑 index；factory-reset confirm→202（仅 SDK fabric table） | **472 checks, 0 failure**；SDK-free；审查 `LOCAL_ADMIN_SECURITY_REVIEW.md` / §7.22；不清 Host SQLite/endpoint registry/cloud；无 OTA/migration 路由 |
| `tests/test_ota.cpp` + `tests/run_ota_test.sh`（`run_host_tests.sh` [25/26]） | OTA 单二进制 staging/验证/回滚：manifest 严格解析 + SHA-256/Ed25519 fail-closed、Stage/Activate/Confirm/Rollback/RecoverAtBoot、OtaBootGate（DXH_OTA_ROOT optional）、fork 掉电注入；需 OpenSSL libcrypto | **1888 checks, 0 failure**；SDK-free；HostBridge 可选 boot gate 已接（仅编译验证）；无 systemd/下载/OTA HTTP；无生产 pinned key/anti-downgrade/GC/并发锁；见 `docs/OTA.md` §7.23 |
| `PATH=/Users/lujunquan/.local/share/dxh-matter-tools/bin:$PATH ./scripts/build.sh` | Matter 构建（需要该 PATH；否则 gn 缺失） | PASS：gn gen 6404 targets / ninja no work |
| `./scripts/run.sh` | 启动桥接（默认 /tmp KVS） | 用全新 KVS 的 25s 冷启动烟测 PASS；文档中 Mock 表需补 Curtain |
| chip-tool / Python Matter 测试 / Apple Home | 见 §5 | **本机无 chip-tool（未构建），未执行** |

**255 capacity FINAL（host/in-process provider；不是 Gate5）**：`tests/run_matter_capacity_integration.sh` → fresh 4475/0、restart 1349/0；255 active（3..257）含 55 kMultiParameterSensor（8 ember server clusters+Descriptor，ServerList max 9）+4 个 wave5 kind + 10 group。root PartsList 256、aggregator 255；256 拒绝；remove→258 不复用；restart 255/255 matched；资源 ~17.6MiB/0.21s（macOS）。**不并入 SDK-free 26 步 total**。需 TCP 5540 空闲，建议 self-hosted matter-build CI job 串行独占；无 controller/ARM/24–72h/长稳（§7.25）。

**本轮实测记录**（原件在 `docs/test/logs/`）：

```text
./scripts/test.sh      -> core 43/0, domain 1009/0, catalog 57/0, event-queue 37/0
tests/run_host_tests.sh -> 以上 + contract 93/0 + v2 regression 123/0 + duwi 913/0 + HostConfig 32/0 + HostConfig security 69/0 + net transport 689/0 + StateStore 837/0 + SecureRandom 2306/0 + CloudApi 741/0 + StateMapper 1293/0 + AppConfig 460/0 + Capacity 348/0 + HostRuntime 460/0 + RpsClient 352/0 + MqttClient 749/0 + HostRuntime RPS 297/0 + LanUdp 571/0 + HostRuntime LAN 248/0 + CommandBuilder 4614/0 + HostRuntime Commands 221/0 + MatterRuntime Mapping 3368/0 + EndpointPublicationRecovery 62/0 + LocalAdmin 472/0 + OTA 1888/0 + invariants 4 PASS; exit 0
```

**注意 build 的 PATH 陷阱**：`third_party/connectedhomeip/.environment` 中 `pw_env_setup`
会报 Environment passes all checks，但 host_tools 的 `gn` 没装；直接 `./scripts/build.sh` 会
`gn: command not found`（exit 127，日志 `logs/build-baseline.log`）。本机工具在
`/Users/lujunquan/.local/share/dxh-matter-tools/bin`（gn/ninja/protoc/zap-cli）。本轮未修改
`scripts/`；每次改源代码后的构建都需要这个 PATH。另一条路是修好 SDK 的 host_tools 安装（需网络/CIPD，当前超时）。

---

## 2. 测试层次与职责（对齐 v2 §6 表）

| 层 | 目的 / 必含测试 | 当前可用入口 | 现状 |
|---|---|---|---|
| L0 SDK 无关宿主单测 | 稳定 ID、profile 映射、单位/枚举、partial merge、revision、endpointId 分配、未知值策略 | `scripts/test.sh` + `tests/run_host_tests.sh` | 部分存在（本轮 43+1009+57+37+93+123+913+32+69+689+837+2306+741+1293+460+348+460+352+749+297+571+248+4614+221+3368+62+472+1888 全绿）；EventQueue 已有有界单 worker FIFO（默认 4096，F-11）；HostConfig、网络传输层、StateStore、SecureRandom、CloudApi、StateMapper、AppConfig、HostRuntime phase 1/2/3 已接入；commands/后台事件循环/Matter 接线未实现 |
| L1 HostRuntime 协议 + fixture 回放 | 云登录/签名/refresh、HTTP/RPS/MQTT/LAN 全错误、重试、重连、乱序、队列满；与 Go oracle 对比；SQLite migration | `tests/test_host_runtime.cpp`（460 checks，只同步云快照；fake transport + 真实 SQLite） | **PARTIAL**：云快照核心 460；HostRuntime phase 2 RPS 297 + phase 3 LAN 248 已测；RpsClient 352 + MqttClient 749；MQTT/LAN/UDP 高层、commands、fixture 回放/afterSeq、后台重连/事件 loop 未做 |
| L2 进程内线程契约 | 跨线程投递对象生命周期；队列满重同步；超时/取消；关闭时旧回调；无阻塞/无死锁；TSan | 待建（需 `IHostRuntime`/假 Host） | 只有 `EventQueue` 的基本 FIFO/停止/异常/容量测试（37 checks）；无 `IHostRuntime`；无 TSan/shutdown 顺序 |
| L3 Matter 集成 | 每个 template 的 descriptor/强制 cluster/feature、BDBI、read/write/invoke/subscribe、失败不 Success、Target+Current 都上报 | 待建 `tests/matter/`（需要 chip-tool；本机无） | 现有 `out/debug` 只能启动，不是集成测试 |
| L4 控制器互操作 | Apple Home 第一；Google/Alexa/HA 支持矩阵（C-01/02/04/11 特别需要 UI 证据） | 人工 Gate 记录模板（待建） | 无 |
| L5 系统/容量 | Linux ARM 启动/重启/掉电/网络/mDNS/无网/多 fabric/factory reset/OTA；255 压力、24–72h、资源 | 目标机 + 采样脚本（待建）；**255 host/provider**: `tests/run_matter_capacity_integration.sh`（需 5540） | **255 host/in-process provider FINAL**：fresh 4475/0、restart 1349/0（§7.25）；**仍无 controller/ARM/24–72h，不能 Gate5**；OTA host 单测 1888 已有、系统级 OTA/ARM 仍缺 |
| L6 静态/仓库 | SDK 目录只读、SDK-free include 边界、ZAP/`.matter` 配对、255 配置同步 | `tests/check_repo_invariants.sh` | PASS（4 项） |

`tests/test_contract_v2.cpp` 是**旧骨架契约**（43/1009/57/37 之外）的 golden 补充：把 5 个已暴露 FNV
UniqueID 值、4 个 Mock 设备顺序与名称、窗帘/温度边界、失败 status 钉住。它不覆盖 v2 新模型；不要把它
误报为 v2 验收。

---

## 3. 持续回归流程（收到 lead 进度/修订时）

1. `cd /Volumes/work/Program/dxh.matter.core.new && git status --short && git rev-parse HEAD`；
   先看是否出现新的 `src/`/`tests/`/`scripts/test.sh` 变更（本轮曾并发出现 EntityTypes/UnitConversions/
   EndpointIdAllocator/EntityCatalog 及 test_domain/test_catalog）。
2. 读新增实现与对应测试，更新 `FEATURE_MATRIX.md` 的“当前状态”。**不要把模型层单测 PASS 写成集成通过。**
3. 跑：

   ```bash
   ./tests/run_host_tests.sh | tee docs/test/logs/host-tests-$(date +%Y%m%d-%H%M%S).log
   ```

   期望四组 `scripts/test.sh`（core/domain/catalog/event-queue）+ contract + invariants 全 PASS。
4. 改动了 `src/` 才跑 Matter 构建（带 §1 的 PATH）：

   ```bash
   PATH="/Users/lujunquan/.local/share/dxh-matter-tools/bin:$PATH" \
     ./scripts/build.sh 2>&1 | tee docs/test/logs/build-$(date +%Y%m%d-%H%M%S).log
   ```

   成功后再用新 KVS 冒烟（不能复用旧已配网 KVS）：

   ```bash
   KVS=/tmp/dxh-smoke-$(date +%s).kvs
   timeout 25 out/debug/dxh-matter-bridge --discriminator 1234 --passcode 20202021 --KVS "$KVS" \
     > docs/test/logs/run-$(date +%Y%m%d-%H%M%S).log 2>&1
   # exit 124 是 timeout 预期；检查 discovered/Added/ready/shutting down 行
   ```

5. 对失败：保留日志与命令；只报事实（failed 断言/exit），先确认是否环境（gn、KVS、芯片工具）问题。
6. 记录写入 `BASELINE_TEST_REPORT.md` 或新 `docs/test/REGRESSION-<date>.md`；矩阵状态随之更新。

---

## 4. Fixture 回放设计（L1/L2 待建）

### 4.1 目的

让 HostRuntime 状态机、事件、命令结果、队列背压、重同步能脱离真实网络/SQLite 逐行重放；
和 Go 基线 `dxh.homekit.core` 的行为 oracle 做对照。当前 `EntityCatalog` 已提供 `EntityRecord`、
`hostEpoch`、per-entity `revision` 与 `SetEventSink(shared_ptr<const EntityRecord>)`，可直接作为回放
第一个落点；HostRuntime phase 1 已有 Initialize/SynchronizeOnce/Snapshot/SetEventSink（460 checks，只同步云快照），但 `CommandRequest/CommandResult/IHostRuntime` 与 fixture runner 尚未定义。

### 4.2 建议格式（`tests/fixtures/host/*.jsonl`，逐行 JSON；先定契约，再写 loader）

```jsonc
// 第 1 行：初始 snapshot
{"type":"snapshot","hostEpoch":"epoch-A","snapshotRevision":10,
 "entities":[ {"stableUid":"0102…0F","kind":"device","sourceKey":{…},"present":true,
                "profile":"on-off-light","profileRevision":1,"online":"online","availability":"fresh",
                "revision":10,"state":{"onOff":true}} ]}
// 后续每个事件/命令一行
{"type":"entityChanged","entity":{…完整 EntityRecord…}}
{"type":"command","requestId":"req-1","stableUid":"…","command":"SetPower","args":{"on":true}}
{"type":"commandResult","requestId":"req-1","status":"accepted"}  // 或 rejected/unsupported/timeout/indeterminate
{"type":"expect","assert":"endpointPublished","stableUid":"…","present":false}
{"type":"expect","assert":"attribute","stableUid":"…","path":"onOff","value":true}
```

断言器需要能查询：当前 endpoint 集合、每个 endpoint 的属性值、最后上报次数/DataVersion、
命令 sink 收到的 `(requestId, stableUid, command, args)` 序列。若接口用 C++ 值对象，fixture 的
`args` 应按字段一一映射，不能 JSON 浮点丢失精度（revision/Temperature 用整数）。

### 4.3 必做 fixture 清单（首版）

| Fixture | 序列 / 期望（对应 v2 §6 边界） |
|---|---|
| `snapshot_basic.jsonl` | 1 lamp + 1 temp + 1 covering；全量快照 → endpoint 3/4/5、属性、BDBI、UniqueID；0/1/2 不在动态 parts |
| `partial_unknown.jsonl` | snapshot 缺 OnOff（强制非 null）→ **不发布**该 endpoint；后来补 onOff → 发布；已发布后收到缺字段 patch → 保留最后值、Reachable=false、不发 0/false |
| `revision_gap_resync.jsonl` | rev 10 快照；event rev 9 → 丢；event rev 12（gap）→ 触发 ResyncRequired，重拉快照；hostEpoch 改变 → 不比较旧 rev，先快照 |
| `queue_overflow.jsonl` | 有界队列满 → 明确 resync，不静默丢最终状态；恢复后收敛到最后一个完整记录 |
| `command_outcomes.jsonl` | rejected / unsupported / timeout / indeterminate → Matter 非 Success；Current 保持；requestId 重放同结果、后端只执行一次；非幂等超时不自动重试 |
| `command_same_value.jsonl` | 遥控 On 两次 → 两次 `custom_key1`（不吞）；Off→custom_key2；RemoteWindow Open/Close → key1/key3 |
| `remove_readd.jsonl` | present=false → PartsList 少一项；同 stableUid 重现 → 原 endpointId/UniqueID；新 stableUid → 258；重启（同 DB/KVS）一致 |
| `capacity_255.jsonl` | 255 活跃混合 profile + 群组；第 256 → `deferredCapacity` + 健康告警；释放一个再进入；0/1/2 不计 |
| `host_disconnect.jsonl` | host 不可用 → endpoint 保留、Reachable=false、命令失败；重连快照对账后恢复，不重复身份 |
| `restart_remote_name.jsonl` | NodeLabel 本地覆盖、32 字节 UTF-8 截断、重启保持；host name 变→清覆盖 |

（当前均**未运行**：HostRuntime phase 1 存在并覆盖同步云快照 460 checks，但逐行 fixture runner / 命令结果 / 队列回放未实现。`EntityCatalog` 的 API 目前只足以覆盖
`snapshot`/`partial_unknown` 的模型侧一半；`Snapshot()` 的 hostEpoch + snapshot revision 已由
F-02 修复提供（`CatalogSnapshot{hostEpoch, revision, records}`、`SnapshotRevision()`），但
consumer/afterSeq/gap/resync 仍未实现。）

### 4.4 假时钟与 RNG

fixture 的“时间”应是显式 step，不用真实 sleep：`advance(ms)` 驱动 TTL/超时/退避/commissioning
window/stale 计时。`hostEpoch`、`stableUid`、随机重试抖动必须有可注入的 RNG/failing RNG；
测试同一输入得到同一输出（或明确测试碰撞路径）。当前无这些 seam（§6）。

---

## 5. Matter 集成 / 控制器测试位（L3/L4，当前 BLOCKED）

### 5.1 构建与工具

chip-tool 预期在 `third_party/connectedhomeip/out/<platform>-chip-tool-clang/chip-tool`，当前
`out` 不存在、`third_party/connectedhomeip/out` 无该二进制（本轮未构建；本机无目标 controller）。
Linux 目标机把 SDK 的 `linux-x64-chip-tool-clang` / ARM 对应产物构建后，使用以下脚本骨架
（**待建** `tests/integration/chip_tool_smoke.sh`，不要直接照抄 README 的旧 3-device 假设）：

```bash
CT=third_party/connectedhomeip/out/<target>/chip-tool
$CT pairing onnetwork 1 20202021                 # 使用配网前的 test KVS；每次换新 --KVS
$CT descriptor read parts-list 1 0               # root：不出现 placeholder 2；见 CAP-02
$CT descriptor read device-type-list 1 3         # 0x0100 + 0x0013
$CT descriptor read server-list 1 3
$CT onoff read on-off 1 3
$CT onoff toggle 1 3
$CT temperaturemeasurement read measured-value 1 5
$CT bridgeddevicebasicinformation read reachable 1 5
$CT bridgeddevicebasicinformation subscribe reachable 1 5 1 10
$CT windowcovering read current-position-lift-percent100ths 1 6
```

### 5.2 必测位（按矩阵 §2–§9 的 E-ID 逐项落）

- **INT-01/02**：root PartsList（1 aggregator + N dynamic；**不出现 0/2**）；每 endpoint
  `device-type-list` = 应用 type + Bridged Node 0x0013、revision 与锁定 data_model 一致；server-list/feature 表。
- **INT-03**：OnOff、Temperature、WindowCovering 的 Read/Write/Invoke/Subscribe（每 profile 用其
  D/C/U 行提取断言）。
- **INT-04**：配网→重启（同 KVS，非新 KVS）→ fabric/endpointId/UniqueID 不变，不重复设备；新 KVS 重配网验证。
- **INT-05**：注入 host 失败（rejected/timeout/offline）→ Matter status 非 Success，Current 不变，
  无假上报。WindowCovering 必须专门验证 LF-only 的 C-06 路径不走 stock callbacks。
- **INT-06**：Apple Home：C-01/C-02 的 CT/HS 是否显示；C-04 FanModeSequence 是否显示；
  C-11 AQI 枚举显示；C-03 Auto 双设定点；C-12 NodeLabel。**逐个留 UI 证据**；不支持按 Gate 失败报告，
  不允许现场偷偷换 type（v2 §7）。
- **INT-07**：255 压力（CAP-01…07）；Apple Home 若上限较低要记为生态限制，不能与协议容量混同。
- **INT-08**：multi-fabric/ACL/commissioning window/factory reset、无未授权开窗入口、TLS 校验。
- **SYS**：Linux ARM（非本机 macOS）的启动/重启/掉电/断网/mDNS/IP 变化/无互联网/OTA 回滚。

控制器验收记录模板（建议字段）：日期/固件提交/`hostEpoch`/controller+OS 版本/添加方式/可见性/
endpoint→设备/读/写/订阅/错误提示/重启后状态/截图/结论（Gate 通过/失败）。测试人员**不得**把
chip-tool 成功当 Apple Home 可用。

### 5.3 其他 Gate 位置

- Gate 0（Linux ARM + 最小 Matter 闭环）：本机无 Linux ARM，未做。先测 `gn gen` / 起服务 / IPv6+mDNS /
  1 endpoint read/invoke/subscribe / RSS。
- Gate 1 HostRuntime：phase 1 云快照核心 460 checks；`tests/host/` fixture 回放 + Go oracle 待建（见 §4）。
- Gate 2 线程契约：`tests/thread/`（fake Host、TSan；无阻塞 Matter 线程、关闭旧回调）。
- Gate 3 设备族/C 项：矩阵 §1–§4 的 E-ID 逐项。
- Gate 4 安全/commissioning：§5.2 INT-08。
- Gate 5 255/OTA/迁移：CAP-01…12 + SYS/OTA。

---

## 6. 设计可测试性缺口 → 需要实现方提供的注入点

以下不是“测试以后补”的借口，而是当前接口无法写测试的硬缺口（按 v2 的要求列出；与矩阵 §9 的
具体审计项互补）。

| # | 缺口（现状） | 影响 | 建议 seam / 验收 |
|---|---|---|---|
| G-01 | **无时钟/定时器注入**：无 fake clock；重试/TTL/命令 deadline/开窗到期/长稳只能用真实 sleep | 超时、背压、重试、stale 测试不稳定；96h 等用例无法加速 | `IClock`（now/monotonic） + `ITimer`/`Scheduler` 可推进 `advance(ms)`；HostRuntime 和 MatterRuntime 的 timer 都走它 |
| G-02 | **SecureRandom 已有但不可注入**：`FillRandomBytes`/`GenerateStableUid`/`GenerateHostEpoch` 存在（2306 checks，OpenSSL RAND_bytes），但没有 IRandom seam 或失败注入；零 UID 重试路径无法确定性触发 | 无法确定性重放身份/碰撞/迁移、失败路径未测 | `IRandom`（随机字节注入）；HostRuntime 生成 hostEpoch 时可直接注入/断言；补 RAND_bytes 失败/零 UID 重试用例 |
| G-03 | **无 `IHostRuntime`**（现有 EntityRecord/EntityCatalog/EventQueue/StateStore 与 HostRuntime phase1 非接口）；`EntityCatalog` 提供同步 `EventSink` 回调；`EventQueue` 有界（默认 4096，F-11 已修） | 无法测异步 snapshot/event/command；无 afterSeq、gap、Resync、关闭旧回调 | 定义 `IHostRuntime`（或 HostLink）接口：`snapshot()`、订阅事件、`execute(CommandRequest)` 返回异步 `CommandResult`；提供 fake 实现/可控队列（有界、可灌满、可断线） |
| G-04 | **无命令 sink / 异步结果**：`IDeviceAdapter::SetOnOff` 同步返回旧 `AdapterStatus`（kOk/NotSupported/InvalidArgument/NotFound/TransportError）；无 timeout/indeterminate/requestId | CMD-01/02/03/08 无法测；命令成功/到态分不开 | 新 `CommandSink`/`IHostRuntime::ExecuteCommand` 接收语义命令+requestId+deadline，返回可完成的 async result；测试侧记录序列/计数/注入结果/延迟 |
| G-05 | **无网络/协议 transport 注入**：HTTP/WS/TLS 传输层（689 checks）、CloudApi（741 checks）与 HostRuntime phase 1 已实现，但 RPS/MQTT/LAN 高层未实现，且无 fixture 回放入口 | Gate 1 无法回放；乱序/重连等高层不能测 | 抽象 HTTP/WS/MQTT/UDP 为可替换 transport；fixture 回放按脚本返回响应/推送/超时；用 Go 抓包做 oracle |
| G-06 | **StateStore 无 IStore 抽象/in-memory 注入**：StateStore（837 checks，真实 SQLite）已有 schema v2、LegacyHomeKitImport + `DXH_LEGACY_HOMEKIT_DB` HostBridge wiring；但无 `IStore` 抽象/in-memory 注入，无自动探测/CLI/status、无进程级实测 | 无法测 255 重启、掉电事务、发布记录/UniqueID 端到端；只能在 StateStore 层测 | 定义 `IStore`（in-memory + 真 SQLite）；HostRuntime 启动恢复接 StateStore；`Restore(publication)` fixture；事务提交/失败钩子 |
| G-07 | **endpointId allocator 是纯类但不是 BridgeEndpointManager 的一部分**；旧 manager 是单例 + static handler | 新分配器无法与真 endpoint 联动；测试无法隔离多实例 | 以依赖注入替代 `Instance()` / `sHandler` 静态；manager 持有 allocator/store；测试构造全新实例 |
| G-08 | **`BridgeEndpointManager`/`BridgeApplication` 全局单例与静态回调**；`MockDeviceAdapter` 仍编入生产 target（`src/app/BUILD.gn`） | 测试互相污染/不能并行；设计 §2.2 说 mock 只在 tests；生产二进制带 mock | 工厂/组合根注入 IHostRuntime；mock 移到 tests target；无静态可变全局 |
| G-09 | **无 endpoint 容量/健康可观测**：无 `deferredCapacity`/健康状态结构；allocator 的 Error 无上层暴露 | 无法断言 256 拒绝原因/告警/群组共享 quota | `HealthStatus`/`CapacityStatus` 可查询对象（含原因枚举）；记录拒绝事件；测试断言 |
| G-10 | **无 report/DataVersion 观测**：直接调 `MatterReportingAttributeChangeCallback` 静态函数；无 DataVersion 读取接口 | 订阅“无假上报/一次上报”无法断言 | 可在 SDK 集成层用 read/subscription 观察；或提供测试 hook 记录 `(endpoint, cluster, attr, value, dataVersion)`；建议注入 reporter |
| G-11 | **无配置版本/事务性 profile 变换接口**：`EntityCatalog` 无 profile/profileRevision 更新；无 ConfigVersion | 无法测结构变更增版本、不增 name/state、持久化 | 带 profileRevision 的 SetProfile/事务与 publication 存储；断言 ConfigurationVersion 只在结构变更增 |
| G-12 | **已关闭（F-12 修复）**：`ValidateState()` 返回 `{code, reason}` 并做范围校验（亮度≤100、温度 Matter 范围、K 可转 mired、湿度/位置/tilt/光照/AQ 等）；`EntityCatalog::Add` 调 `IsStatePublishable` 拒超范围。仍缺 bridge 发布路径的端到端接入 | U-15 模型侧可测；端到端仍缺 | 接 bridge 时复用 ValidateState；已发布后缺失仅 Reachable=false |
| G-13 | **模型字段/单位契约部分未定义**：亮度无反向函数；tilt/XY 无转换/feature；Co2→AQ 无规则（CT mired 上界已由 F-01 修复：>`65279` reject） | U-02/03/04/06、C-07/11 边界只能浅测 | 补 `MatterLevelToBrightnessPercent`、tilt/XY 换算、CO2→AQ；为其写边界表（v1 §10.3） |
| G-14 | **线程模型不可注入**：无 fake Host loop / 在测试中执行调度；TSan 无入口；无 shutdown 钩子 | 无法测“旧回调/关闭后回调/无阻塞/无死锁” | `IHostRuntime` + `IEventLoop`；测试可同步 drain；TSan 构建目标（非 SDK 部分）+ 关闭顺序测试 |
| G-15 | **无 255 真实压测工具/内存数据**：只有常量 255 与纯 allocator；无 ARM 测量 | CAP-01…07 不能宣称 | 目标机测试驱动：批量 Add（混合模板）→读 PartsList/抽样 cluster/subscription→测 RSS/启动/CPU/写放大/24–72h；结果入 `BASELINE_TEST_REPORT` |
| G-16 | **已关闭（F-11 的容量部分）**：`EventQueue(std::size_t capacity=4096)` + `Capacity()`，满时 `Post` false 且不丢已接受事件，0 容量抛 `invalid_argument`；37 checks 含 `TestBoundedCapacity`。**仍需** HostRuntime 在 `Post` 返回 false 时显式 resync（v2 §2.4 的“满时请求重同步”） | backpressure 可测；resync 调用方未实现 | 后续 HostRuntime 在容量满时请求重同步；补 fixture |

**优先级建议**：G-03/G-04/G-01 是 HostRuntime 第一批的必需 seam（否则 Gate 1/2 无从测）；
G-07/G-08/G-09 是接 `EntityCatalog` 到 bridge 前必须解决；G-05/G-06 是 Gate 1 协议回放；
G-10/G-11/G-14/G-15 是后续集成/容量前。

---

## 7. 测试数据与环境注意

- **KVS 必须每次新路径**（`/tmp/dxh-smoke-<epoch>.kvs`）；复用旧 KVS 可能已配网而失败（README）。
- 本机 `run.sh` 默认 `--KVS /tmp/dxh-matter-bridge.kvs` 已存在旧文件；不要直接用来做冷启动断言。
- 构建环境：`third_party/connectedhomeip/.environment` 的 host_tools 缺失；需 PATH 加
  `/Users/lujunquan/.local/share/dxh-matter-tools/bin`；macOS 时间/路径与 Linux ARM 不同，
  **不可把本机当 Gate 0/5 证据**。
- `scripts/test.sh` 已由其他协作者改四组（core 43/domain 1009/catalog 57/event-queue 37）；**不要**再用旧日志的
  43-only 数；每次记录 `date`/HEAD/`git status`（本轮 `docs/test/logs/baseline-meta.txt` 是初始快照）。
- 并发编辑：本轮期间他人新增了 5 个 src 文件与 2 个 test；跑测试前先 `git status`，避免把“别人刚改”
  误判为此轮测试失败；新增文件未提交时为 untracked。

---

## 8. 下一步（测试侧，等 lead 实现进度）

1. HostRuntime 落地后，先按 §4 建 `tests/host/host_fixture_runner` + `tests/fixtures/host/*.jsonl`；
   用 `EntityCatalog` 直接跑 snapshot/partial/unknown 的模型侧 fixture，再接真实 Host。
2. 每个 C 项/设备族有对应 `E-*` 用例后才把矩阵状态从 MISSING 改成通过；每次改状态必须附日志。
3. 计算 `tests/run_host_tests.sh` 的 CI 注入（当前 `.github/workflows/ci.yml` 只跑 `scripts/test.sh`；
   scripts 不允许本轮改，后续由 lead 决定是否把新入口加入 CI）。
4. §9 的 F-01…F-04、F-11、F-12、F-14、F-15 已修复并转为正式回归（`tests/test_v2_regressions.cpp` 123 checks + HostConfig 32+69 checks）；网络传输层 689、StateStore 837、SecureRandom 2306、CloudApi 741、StateMapper 1293、AppConfig 460、Capacity 348、HostRuntime 460、RpsClient 352、MqttClient 749、HostRuntime RPS 297、LanUdp 571、HostRuntime LAN 248、CommandBuilder 4614、HostRuntime Commands 221、MatterRuntime Mapping 3368、EndpointPublicationRecovery 62、LocalAdmin 472、OTA 1888 已接入；F-16/F-17 已关闭（云 API 直接断言补齐）；F-05…F-10、F-13 等缺口逐条落 seam。
