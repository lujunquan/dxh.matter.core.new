# docs/test — 测试与验收资料索引

日期：2026-12-23；仓库 HEAD `f090a60`；设计 `docs/DESIGN.md`（v2）；HomeKit 基线
`/Volumes/work/Program/dxh.homekit.core@8ff93f3`。

| 文件 | 内容 |
|---|---|
| [BASELINE_TEST_REPORT.md](BASELINE_TEST_REPORT.md) | 本轮实际执行的命令/输出/exit、构建 PATH 问题、烟测结果、未执行项、文档偏差 |
| [FEATURE_MATRIX.md](FEATURE_MATRIX.md) | 可追踪矩阵：C-01…C-13、38 设备 type、14 群组、单位/未知值、命令失败语义、身份/255、控制器/系统；每项带基线证据、v2 要求、测试方法、当前状态；§9 为领域实现审计发现 |
| [TEST_PLAN.md](TEST_PLAN.md) | 分层入口、fixture 回放 schema 与必做 fixture、Matter/chip-tool/Apple Home 测试位、16 条可测试性缺口与 injection seam、回归流程 |
| [logs/](logs/) | 原始日志（build/test/run） |
| [tests/run_host_tests.sh](../../tests/run_host_tests.sh) | 统一宿主入口（当前全绿） |
| [tests/test_v2_regressions.cpp](../../tests/test_v2_regressions.cpp) | F-01…F-04、F-11、F-12 修复后的正式回归（123 checks）：mired 上界、零 UID 拒绝、CatalogSnapshot revision/tombstone、ValidateState 范围校验、EventQueue 容量边界 |
| [tests/test_duwi_protocol.cpp](../../tests/test_duwi_protocol.cpp) | DUWI 协议原语 golden：913 checks, 0 failure；已接入 `tests/run_host_tests.sh` [4/26]，自动探测 OpenSSL，`scripts/test.sh` 尚未接 |
| [tests/test_host_config.cpp](../../tests/test_host_config.cpp) | HostConfig base64 / k2 k3 解密 / 环境（32 checks）；已接入 runner [5/26]，OpenSSL |
| [tests/test_host_config_security.cpp](../../tests/test_host_config_security.cpp) | 本审计新增 HostConfig 错误码覆盖 69 checks（runner [6/26]）：kCannotRead、k2/k3 归属、损坏 PKCS7 等 |
| [tests/test_net_transport.cpp](../../tests/test_net_transport.cpp) | DUWI 网络传输层：URL/HTTP/WS/TLS 回环 689 checks；已接入 `tests/run_host_tests.sh` [7/26]（OpenSSL libssl+libcrypto+pthread） |
| [tests/test_state_store.cpp](../../tests/test_state_store.cpp) | SQLite StateStore：schema v1→v2、LegacyHomeKitImport（ledger/SourceKey）、`RunLegacyHomeKitStartupImport`、HostBridge `DXH_LEGACY_HOMEKIT_DB`；837 checks；runner [8/26]（sqlite3）；见 docs/LEGACY_HOMEKIT_MIGRATION.md |
| [tests/test_secure_random.cpp](../../tests/test_secure_random.cpp) | CSPRNG stableUid/hostEpoch：OpenSSL RAND_bytes，2306 checks；已接入 runner [9/26] |
| [tests/test_cloud_api.cpp](../../tests/test_cloud_api.cpp) | DUWI Cloud HTTP API：741 checks；已接入 runner [10/26]（OpenSSL libssl+libcrypto+pthread）；有意差异见 [CLOUD_API_DIFFERENCES.md](CLOUD_API_DIFFERENCES.md) |
| [tests/test_state_mapper.cpp](../../tests/test_state_mapper.cpp) | DeviceStateMapper：38 device/14 group state 映射，1293 checks；已接入 runner [11/26]；差异见 [STATE_MAPPER_DIFFERENCES.md](STATE_MAPPER_DIFFERENCES.md) |
| [tests/test_app_config.cpp](../../tests/test_app_config.cpp) | AppConfig：YAML 子集 + app secrets 解密，460 checks；已接入 runner [12/26]（OpenSSL） |
| [tests/test_matter_capacity.cpp](../../tests/test_matter_capacity.cpp) | Matter capacity pre-work：allocator/journal/UniqueID 348 checks；已接入 runner [13/26]；**不是 255 SDK 验收** |
| [tests/test_host_runtime.cpp](../../tests/test_host_runtime.cpp) | HostRuntime phase 1：同步云快照核心，460 checks；已接入 runner [14/26]（OpenSSL + sqlite3）；范围外未做见矩阵 §7.8 |
| [tests/test_rps_client.cpp](../../tests/test_rps_client.cpp) | RPS WebSocket 客户端：352 checks；runner [15/26]（OpenSSL libssl+libcrypto+pthread）；HostRuntime 已接 RpsClient 源码 + phase 2 RPS 297 checks 已测；Matter 未接 |
| [tests/test_mqtt_client.cpp](../../tests/test_mqtt_client.cpp) | MQTT 3.1.1 客户端：749 checks；已接入 runner [16/26]（OpenSSL libcrypto+pthread）；无 TLS/QoS2/离线队列，未接 HostRuntime/service |
| [tests/test_host_runtime_rps.cpp](../../tests/test_host_runtime_rps.cpp) | HostRuntime phase 2 RPS 状态回填：297 checks；已接入 runner [17/26]（OpenSSL+sqlite3）；限制见矩阵 §7.11 |
| [tests/test_lan_udp_service.cpp](../../tests/test_lan_udp_service.cpp) | LAN UDP service：571 checks / 17 test functions；runner [18/26]（OpenSSL libcrypto+pthread）；严格 AES、ACK 重传；HostRuntime phase 3 LAN 248 已接（device-only） |
| [tests/test_host_runtime_lan.cpp](../../tests/test_host_runtime_lan.cpp) | HostRuntime phase 3 LAN 状态回填：248 checks；runner [19/26]（OpenSSL+sqlite3）；device only；限制见矩阵 §7.13 |
| [tests/test_command_builder.cpp](../../tests/test_command_builder.cpp) | DeviceCommandBuilder：4614 checks；runner [20/26]（无第三方）；38 device/14 group/27 profiles；C-04/window 扩展；HostRuntime phase 4 已接 |
| [tests/test_host_runtime_commands.cpp](../../tests/test_host_runtime_commands.cpp) | HostRuntime phase 4 command submission：6 test functions / 221 checks；runner [21/26]（OpenSSL+sqlite3）；ExecuteCommand 同步、SubmitCommand 单 worker；限制见矩阵 §7.15 |
| [tests/test_matter_runtime_mapping.cpp](../../tests/test_matter_runtime_mapping.cpp) | MatterRuntime mapping 第五波后：3368 checks；runner [22/26]；27/27 profile（含 WindowOpener/Binary/Remotes/MultiParameter/OnOffGroup/group records）；未测 MatterRuntime::*；[evidence](../../out/profiles-evidence/SUMMARY-wave5.md) |
| [tests/test_endpoint_publication_recovery.cpp](../../tests/test_endpoint_publication_recovery.cpp) | Endpoint publication recovery：62 checks；runner [23/26]（OpenSSL + sqlite3）；组合根 phase1 HostBridge（§7.17） |
| [tests/test_local_admin_http.cpp](../../tests/test_local_admin_http.cpp) | Local admin HTTP security round2：472 checks；runner [24/26]（SDK-free）；onboarding 200 / fabrics / remove confirm / factory-reset 202；[review](LOCAL_ADMIN_SECURITY_REVIEW.md) |
| [tests/test_ota.cpp](../../tests/test_ota.cpp) + [run script](../../tests/run_ota_test.sh) | OTA staging/验证/回滚 + OtaBootGate（`DXH_OTA_ROOT` optional HostBridge wiring）：1888 checks；runner [25/26]（OpenSSL libcrypto）；见 [docs/OTA.md](../../docs/OTA.md) 与矩阵 §7.23 |
| [DOC_DRIFT.md](DOC_DRIFT.md) | **已解决（RESOLVED）** 文档漂移注记：AGENTS/ARCHITECTURE/DEVELOPER_GUIDE/README 的旧 3..257/4-cluster 描述由 lead 修复并复核；DESIGN 问题陈述保留 |

当前实测（2026-12-24 07:54 CST，wave5 final + OTA + LocalAdmin round2 后）：

```text
scripts/test.sh              core 43 / domain 1009 / catalog 57 / event-queue 37，全 0 failure
tests/run_host_tests.sh      以上 + contract 93 + v2 regression 123 + duwi 913 + HostConfig 32 + security 69 + net transport 689 + StateStore 837 + SecureRandom 2306 + CloudApi 741 + StateMapper 1293 + AppConfig 460 + Capacity 348 + HostRuntime 460 + RpsClient 352 + MqttClient 749 + HostRuntime RPS 297 + LanUdp 571 + HostRuntime LAN 248 + CommandBuilder 4614 + HostRuntime Commands 221 + MatterRuntime Mapping 3368 + EndpointPublicationRecovery 62 + LocalAdmin 472 + OTA 1888 + invariants 4 PASS，exit 0
scripts/build.sh (带 PATH)   PASS（见 docs/test/logs/build-profiles-wave5.log）
startup smoke (fresh KVS)    4 mock devices → endpoint 3,4,5,6；ready；SIGTERM shutdown
```


**255 host/in-process provider capacity FINAL**（独立命令，不并入上面 26 步 SDK-free total）：
`tests/run_matter_capacity_integration.sh` → fresh **4475 checks/0**、restart **1349 checks/0**；
255 active/3..257（含 55 kMultiParameterSensor + 4 wave5 kind + 10 group，root PartsList 256、aggregator 255）；
host ~17.6MiB / 0.21s（macOS，**非 Gate5**）；需 TCP 5540 空闲，建议 self-hosted matter-build CI 串行独占。
证据 `out/capacity-integration/{run,fresh,restart}.log`，矩阵 §7.25；仍无 controller/ARM/24–72h。
构建需要 `PATH=/Users/lujunquan/.local/share/dxh-matter-tools/bin:$PATH`
（否则 `gn: command not found`，exit 127）。**没有** chip-tool / Linux ARM / Apple Home 证据。

**状态口径**：`PASS-HOST` / `PARTIAL-MODEL` 只表示宿主/模型层，不等于 Matter 验收；v2 Gate 1–5 目前未通过。