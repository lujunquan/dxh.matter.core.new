# 测试计划与自动化入口

更新时间：2026-12-31。

## 1. 入口清单

| 入口 | 内容 | 说明 |
|---|---|---|
| `./scripts/test.sh` | domain / catalog / event-queue 三组 SDK-free 单测 | 不依赖 OpenSSL/SQLite/SDK |
| `./tests/run_host_tests.sh` | 33 步宿主测试 | 需 OpenSSL、sqlite3；不依赖 Matter SDK |
| `./tests/run_matter_capacity_integration.sh` | in-process 255 endpoint provider 集成测试 | 需 TCP 5540 空闲；不是控制器/ARM 验收 |

测试代码支撑：`tests/TestSupport.h`（`Check`/`CheckEqStr`/`CheckEqInt`/`CHECK*` 宏与共享
计数）、`tests/HostRuntimeTestFixture.h`（`TempFile`/`FakeCloud`/`DeviceSpec`/`TestEnv`）、
`tests/lib/common.sh`（`dxh_detect_openssl`/`dxh_detect_sqlite`）。新增测试复用这些定义，
不要各自复制断言框架或固件。
| `./scripts/build.sh` | GN + ninja 构建 `out/debug/dxh-matter-bridge` | 需 SDK submodule 完整 |
| `./scripts/run.sh` | 启动网关（默认 test 配网参数） | 需 `hostconfig.yaml` + `appconfig.yaml` 才进入真实 HostRuntime 路径；本地已放置两份配置（可解析，SQLite 路径按 `path/schema` 拼接并自动建目录） |

### run_host_tests.sh 步骤

1. `scripts/test.sh`
2. `tests/test_device_types.cpp` — DeviceTypes 契约（DeviceKind/DeviceState/DeviceDescriptor）
3. `tests/test_v2_regressions.cpp` — 领域回归（F-01…F-04/F-11/F-12）
4. `tests/test_duwi_protocol.cpp` — DUWI 协议原语
5. `tests/test_host_config.cpp` — HostConfig 加载/解密
6. `tests/test_host_config_security.cpp` — HostConfig 错误/安全
7. `tests/test_net_transport.cpp` — URL/HTTP/WS/TLS 传输
8. `tests/test_state_store.cpp` — SQLite StateStore
9. `tests/test_secure_random.cpp` — CSPRNG stableUid/hostEpoch
10. `tests/test_cloud_api.cpp` — 云 HTTP API
11. `tests/test_state_mapper.cpp` — 设备/群组状态映射
12. `tests/test_app_config.cpp` — AppConfig YAML/解密
13. `tests/test_matter_capacity.cpp` — 容量预工作（allocator/journal/UniqueID）
14. `tests/test_host_runtime.cpp` — 云快照同步
15. `tests/test_rps_client.cpp` — RPS WebSocket 客户端
16. `tests/test_mqtt_client.cpp` — MQTT 3.1.1 客户端
17. `tests/test_host_runtime_rps.cpp` — RPS 状态回填
18. `tests/test_lan_udp_service.cpp` — LAN UDP 服务
19. `tests/test_host_runtime_lan.cpp` — LAN 状态回填
20. `tests/test_command_builder.cpp` — 设备/群组命令构造
21. `tests/test_host_runtime_commands.cpp` — 命令提交
22. `tests/run_matter_runtime_mapping_test.sh` — 27 profile mapping
23. `tests/run_endpoint_publication_recovery_test.sh` — 发布恢复
24. `tests/run_local_admin_http_test.sh` — LocalAdminHttp 安全
25. `tests/run_ota_test.sh` — OTA manifest/staging/回滚/BootGate
26. `tests/test_mqtt_cloud_service.cpp` — MQTT 云服务
27. `tests/test_host_runtime_mqtt.cpp` — HostRuntime MQTT 命令/回执
28. `tests/test_log.cpp` — 平台日志
29. `tests/test_log_uploader.cpp` — 日志上传
30. `tests/test_host_runtime_control.cpp` — binding/控制模式/命令选路/LAN 命令
31. `tests/test_ota_cloud.cpp` — 云 OTA 下载/ZIP/激活
32. `tests/test_setup_passcode.cpp` — Matter setup passcode 规则/SQLite bootstrap/argv
33. `tests/check_repo_invariants.sh` — SDK-free 边界、255 配置一致性、ZAP 输入

## 2. 覆盖分层

- **协议/传输**：DUWI 签名/加密/UDP/MQTT/HTTP/WebSocket/TLS。
- **存储**：SQLite schema 迁移/备份/幂等、实体与发布记录、binding。
- **运行时**：HostRuntime 云快照、RPS/LAN/MQTT 回填、命令提交、控制模式/选路。
- **映射**：38 设备 / 14 群组 type → 27 profile、MatterRuntime mapping。
- **Matter 层（宿主内）**：BridgedDevice/BridgedAttributeAccess、endpoint allocator/publication、in-process provider 255。
- **运维**：LocalAdminHttp 鉴权/管理路由、OTA、日志上传、重启。

## 3. 未被宿主测试覆盖（必须另行验收）

- 真实 Matter 控制器：chip-tool、Apple Home 配网/控制/订阅/重启保持。
- 255 endpoint 的控制器全量发现/读写/订阅及 ARM 性能/长稳。
- Linux ARM 真机、systemd 服务与重启/掉电恢复。
- 硬件 GPIO/LED/掉电检测/网络变化事件。
- 生产 VID/PID、DAC/PAI/factory data、签名 OTA 公钥、真机网络环境。

## 4. 回归流程

1. 代码改动后运行 `./scripts/test.sh` 与 `./tests/run_host_tests.sh`
   （步骤 17 `test_host_runtime_rps` 依赖 `127.0.0.1:1` 立即连接拒绝；在丢包而非
   拒绝的 WSL/网络环境中该用例可能等待超时）。
2. 涉及 SDK / 应用层改动运行 `./scripts/build.sh` 并用 `./scripts/run.sh` 做启动烟测（需有效 hostconfig/appconfig）。
3. 涉及容量/发布逻辑运行 `./tests/run_matter_capacity_integration.sh`。
4. 真机/控制器验收按上节单独记录，不能用宿主测试结果替代。
5. 启动/配置排查：Logger 安装前的错误看 stderr 的 `[bootstrap]` 行；日志约定见
   [../LOGGING.md](../LOGGING.md)。
