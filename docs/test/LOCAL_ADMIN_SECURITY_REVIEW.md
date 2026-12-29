# Local admin HTTP — security claim review（round 2，2026-12-24）

Scope: `src/app/LocalAdminHttp.{h,cpp}`、`MatterAdmin.{h,cpp}`、`HostBridge::StartAdminHttp`、
`HostBridge` 的 admin 回调，及 `tests/test_local_admin_http.cpp` / `tests/run_local_admin_http_test.sh`
（**472 checks**, round 1 为 282）。本轮独立复跑 local-admin suite：`472 checks, 0 failure`。
runner 已为 26 步（[24/26] local admin、[25/26] OTA）；最终 26 步全量 = **22352 checks**（2026-12-24，exit 0）。

**结论：round2 新增路由都在同一 bearer token 门后；fabric/remove 的确认短语绑定 index、factory-reset
确认短语固定；未发现认证绕过。onboarding 200 的 payload/usable 区分与 factory-reset scope 已在代码/测试中
如实表达。下述 caveat 不应省略。**

| 声明 | 代码证据 | 测试证据 / 复核结果 |
|---|---|---|
| 仅 loopback 绑定 | `LocalAdminHttpOptions::bindAddress` 默认 `127.0.0.1`；`HostBridge::StartAdminHttp` 显式固定 `127.0.0.1`，无 env/配置覆盖分支 | 测试断言 `BindAddress()=="127.0.0.1"`；类本身允许调用方显式改 options（契约如此，仓内没有） |
| 强制 bearer token，空 token 不监听 | `Start()` 在 socket/bind 前拒绝空 token；HostBridge 在 `DXH_ADMIN_TOKEN` 未设/为空时不构造 listener（还需配置非 0 `httpServiceListenPort`） | `TestNoTokenRefusesStart`（false、不占端口）；HostBridge env gating 无独立单测（代码审查） |
| **所有（含新）路由先认证** | 请求头解析后先做 `ConstantTimeEquals(presentedToken, bearerToken)`；失败统一 401 + `WWW-Authenticate: Bearer`；之后才路由 | 测试：未认证 `/matter/onboarding`、`/matter/fabrics`、`POST /matter/fabrics/remove`、`POST /matter/factory-reset` 均 401，对应 callback count 保持 0 |
| 常量时间比较 | `ConstantTimeEquals` 遍历 max(len)，长度不等 fold 进 accumulator、不早退；只有长度（非 secret）可影响时间 | 代码阅读；无时序统计测试 |
| 无 CORS、POST 必须 JSON型 | 不发送 `Access-Control-*`；POST 缺/错 `Content-Type` → 415；响应 `Connection: close` | `TestAuthRoutesAndStatus` 的 `!HasCorsHeader()` / 415 / connection close 断言 |
| 请求面有界/恢复 | maxHeaderBytes/maxBodyBytes/ioTimeout；拒绝 Transfer-Encoding、重复 Content-Length、畸形头；431/413/400/415/408 后还能服务下一请求 | `TestLimitsAndRecovery`、`TestDisconnectRecovery`、`TestStopWakesBlockedRead` |
| `/homekit/pin` → 404；无 legacy PIN | 认证通过后仍显式 `404 not_found`；无 legacy PIN route | 带 token → 404；未认证 → 401 |
| **GET `/matter/onboarding`** | 200 返回 SDK `SetupPayload` 生成的真实 setup payload（base38 QR）/manual pairing code/discriminator/vendor/product/commissioned/window state；`payloadAvailable` 与 `usable` 分开；`usable = payloadAvailable && windowOpen`（窗口关闭时 payload 可能可用但 usable=false）；生成失败 payloadAvailable=false，不伪造 | `TestAuthRoutesAndStatus`：窗口关 → payloadAvailable=true & usable=false；窗口开 → usable=true；POST onboarding → 405；未认证 →401 |
| **GET `/matter/fabrics`** | 200；fabricIndex + 64-bit IDs 用十进制字符串（不丢精度）、vendorId、label、count | 测试检查 index 1、fabricId/nodeId/compressedFabricId 字符串与 vendorId/label/count；GET-only（POST→405） |
| **POST `/matter/fabrics/remove`** | 必须 `{"fabricIndex":N,"confirm":"remove-fabric-N"}`：index 仅 1..254 整数，confirm 必须字符串且精确 `remove-fabric-<同 index>`；unknown fields 拒绝；缺/错 confirm→400 且 callback 不调用；成功回调后 200 removed/remaining count | `TestFabricAdminRequestParsing` + `TestAuthRoutesAndStatus`：缺 confirm→`confirmation_required`；错 index/case/bool→`confirmation_mismatch`；index 0/255/字符串/1.0/extra field 全拒绝；有效请求才调用 callback 1 次 |
| **POST `/matter/factory-reset`** | 必须仅 `{"confirm":"factory-reset-matter"}`（固定短语，非 index-bound）；错误/缺确认→400 且不调用 callback；成功→202，返回 scheduled/fabricTableCleared/fabricCount/scope | 测试：缺→`confirmation_required`；错短语/非字符串/额外 force 字段→`confirmation_mismatch`/400 且 callback count 0；GET→405；有效→202、scheduled=true、fabricTableCleared=true、scope=`matter-sdk-fabric-table` |
| **factory reset 的实际范围（Darwin）** | `MatterAdmin::FactoryReset`: `Server::ScheduleFactoryReset()` 排队，随后验证 `FabricCount()==0`；`HostBridge::AdminFactoryReset` 说明：清 SDK fabric table + fabric delegates 清 ACL/group/session；`ConfigurationMgr().InitiateFactoryReset()` 平台相关（Darwin no-op）；**不清 Host entity state / endpoint publication registry / endpoint-id history / cloud binding**；scope=`matter-sdk-fabric-table` | 代码 + `MatterAdmin`/HostBridge 注释；SDK 层次操作没有 host 单测（需 SDK）；lead 报真实 SDK commissioning-window smoke 成功，但本轮 `out/` 未找到落盘日志、未独立复跑 |
| 请求 `MatterAdmin` 线程契约 | `PlatformMgr().ScheduleWork` 到 Matter 线程 Query/Open/Close/Onboarding/ListFabrics/Remove/FactoryReset；错误区分 unavailable/invalidTimeout/alreadyOpen/sdk/scheduler/timeout/cancelled/fabricNotFound（+新 fabric）；失败不映射成功 | 通用设计同 round1；local-admin suite 用 fake callback 测路由/解析，不触 SDK |
| token 不泄漏 | HostBridge 日志只报地址/端口并注明 token 不记录；错误/响应不含 token；`LastError` 无 token | 代码审查（未发现 token 出现在日志/响应；不替代独立审计） |

## Caveats / residual（不是 host suite 的失败）

- HTTP 明文、仅 loopback；**不要暴露到非 loopback 网络**；`DXH_ADMIN_TOKEN` 等同于管理口令，必须按 secret 保护。
- `POST /matter/factory-reset` 是破坏性的 Matter SDK fabric reset（202）：**不清 Host SQLite / endpoint
  registry / endpoint-id history / cloud binding**；也没有 OTA/migration 触发路由。不要宣称“恢复出厂设置整机清零”。
- onboarding 200 可能 `payloadAvailable=true` 而 `usable=false`（commissioning window 未开）——不表示可立即配对；
  仅在 `usable=true`（窗口开）时可用。setup payload/manual code 是真实敏感凭证，token 泄漏会扩大影响。
- fabric remove 的确认短语绑定 index（防错删）；factory reset 是固定短语 **不是 nonce**，重放防护依赖 token。
- 未设 rate limiting / 无持久审计（只有 ChipLog，不含 token）；单测不含 HostBridge 级 env gating；`MatterAdmin`
  的 SDK 调用没有 host 单测；未发现 SDK commissioning-window smoke 的落盘证据，未独立复跑。
- 无 `/homekit/pin`、无 onboarding 伪造数据；无 OTA HTTP 路由 / migration 路由。
- 本轮 local-admin 472 checks（较上一轮 +5：/api/status 的 OTA `enabled/action/releaseId/trialBootCount/confirmationPending` 字段断言）；
  **26 步统一全量已重跑：22352 checks, 0 failure, exit 0**（2026-12-24）。
- OTA gate：`/api/status` 新增只读 `ota` 对象；无 OTA 控制/下载路由。

复跑：`tests/run_local_admin_http_test.sh` → **472 checks, 0 failure**（2026-12-24 本轮独立复跑）。
