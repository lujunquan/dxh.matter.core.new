# docs/test — 测试与验收资料索引

更新时间：2026-12-31；设计文档 `docs/DESIGN.md`；旧 HomeKit 基线 `dxh.homekit.core`。

| 文件 | 内容 |
|---|---|
| [FEATURE_MATRIX.md](FEATURE_MATRIX.md) | 当前功能实现状态与未完成项（按 `src/` 现状整理） |
| [TEST_PLAN.md](TEST_PLAN.md) | 宿主测试入口、分层覆盖、未覆盖的验收项与回归流程 |
| [CLOUD_API_DIFFERENCES.md](CLOUD_API_DIFFERENCES.md) | CloudApi 相对 Go 基线的有意差异 |
| [STATE_MAPPER_DIFFERENCES.md](STATE_MAPPER_DIFFERENCES.md) | DeviceStateMapper 相对 Go 基线的有意差异 |
| [LOCAL_ADMIN_SECURITY_REVIEW.md](LOCAL_ADMIN_SECURITY_REVIEW.md) | 本地管理 HTTP 安全审查结论 |

宿主测试入口：

- `./scripts/test.sh`：SDK 无关的 domain/catalog/event-queue 单测。
- `./tests/run_host_tests.sh`：33 步宿主测试（需 OpenSSL、sqlite3；不依赖 Matter SDK）。
- `./tests/run_matter_capacity_integration.sh`：in-process 255 endpoint provider 集成测试（需 5540 空闲）。

测试支撑层：断言统一用 `tests/TestSupport.h`；HostRuntime 系列共用
`tests/HostRuntimeTestFixture.h`；各 runner 的 OpenSSL/SQLite 探测来自
`tests/lib/common.sh`。

状态口径：`PASS-HOST` 仅表示宿主代码可编译、单测通过，**不等于 Matter 控制器/认证或 Linux ARM 验收**。
