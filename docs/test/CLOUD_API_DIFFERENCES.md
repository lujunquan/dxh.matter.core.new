# CloudApi 有意差异登记（v2，2026-12-23）

范围：`src/duwi/CloudApi.*` 相对于 HomeKit 基线
`/Volumes/work/Program/dxh.homekit.core`（`8ff93f3`）的 `apiservice` 行为。
依据：实现方/lead 的明确声明（2026-12-23 交付消息）+ `src/duwi/CloudApi.h` 注释 +
`tests/test_cloud_api.cpp`（741 checks, 0 failure）。

这些差异是**有意的**，不是逐字 Go oracle；登记在此以便评审与回归。每项的“测试证据”只引用
实际跑过的 `tests/test_cloud_api.cpp`。

| ID | Go 基线（oracle） | C++ 当前行为 | 为什么有意 | 测试证据（test_cloud_api.cpp） | 覆盖判定 |
|---|---|---|---|---|---|
| CD-01 | `PUT /account/token` 的 body 来自一个字段未导出（小写）的匿名 struct（`module.go:372-375`），`encoding/json` 实际序列化为 `{}`；服务端拿不到 refreshToken | body 为 `{"refreshToken":"<当前 refreshToken>"}` | 修基线 bug，使刷新 token 真正可用 | `TestAccessTokenExpiredRetry`（约 1426）、`TestRefreshReturns10006TriggersRelogin`（约 1555）等断言请求 body `={"refreshToken":"REFRESH-TOKEN-1"}` | **有直接断言** |
| CD-02 | 基线在部分路径遇到 10006 才重新登录；其它业务接口行为不一致（作者声明为差异） | **任意业务接口**收到 10006 都 `HostLogin()` 后重试；重试上限 3；`/account/token` 返回 10006 同样回退 `HostLogin()` | 统一所有业务接口的 refresh-token-expired 恢复 | `TestDirect10006TriggersRelogin`（GetDevices）、`TestDirect10006ForAllBusinessMethodsF17`（GetDevices/GetDeviceGroups/GetRemoteLearnInfo/DeviceBatchCommandOperate/DeviceGroupBatchCommandOperate 各一）、`TestRefreshReturns10006TriggersRelogin`、`TestAuthRetryLimit` | **有直接断言（全部 5 个 business 方法）** |
| CD-03 | `GetDevices` 中 9-002 设备的 `getRemoteLearnItem` 失败时，Go 可返回 `nil,nil`（静默空） | 二次调用失败→**整个 GetDevices 失败**并传播该 error，绝不伪装成空 `remoteInfos`。显式 null 才表示空/无 | 不静默丢数据，保留错误语义 | 代码 `CloudApi.cpp:850-861`；`TestGetDevicesRemoteLearnFailureF16`（deviceInfos 9-002 + getRemoteLearnItem 16001 → GetDevices !ok、kApi、value empty、requests 三次） | **有直接断言**（F-16 已关闭） |
| CD-04 | 成功 envelope 中缺 aggregation 字段时可能返回 nil/空集 | 缺/类型不符的 `devices` / `deviceGroups` → `kProtocol`（不是空列表）；**显式 null** 才等于空数组 | 把“响应坏了”与“确实没有设备”分开 | `TestMalformedResponsesAndTransportErrors`（devices，约 1743-1790）、`TestDeviceGroupsWireAndParse`（deviceGroups，约 1255-1266） | **有直接断言** |
| CD-05 | 本地 refresh token 过期可能走网络或其它错误码 | 本地检查发现 access/refresh 都过期（或 refresh 过期且 access 也过期）→ 不发请求，**仅 `kAuth`** | 无网也能明确区分“本地 token 状态不可用” | `TestLocalTokenExpiry`（约 1651-1657：both expiry in past，no HTTP request，`kAuth`） | **有直接断言** |

补充（非差异，已验证）：GET 签名覆盖**未编码** query、Go `url.Values.Encode` 的 key 排序与编码、
随机码/时间的可注入性、HostLogin 的 body 字段顺序与 headers、HTTP 状态 4xx/5xx 的协议/API 归类、
错误响应不泄漏凭证等见 `test_cloud_api.cpp` 的 `TestHostLoginWire`、`TestDeviceListWireAndParse` 等。

**覆盖补齐（2026-12-23，F-16/F-17 已关闭）**：`tests/test_cloud_api.cpp` 新增
`TestGetDevicesRemoteLearnFailureF16` 与 `TestDirect10006ForAllBusinessMethodsF17`，cloud 套件
685→741 checks，0 failure。`CLOUD-03` / `CLOUD-05` 的逐接口覆盖缺口已补。

**复跑**：`tests/run_host_tests.sh` [10/33] → `tests/test_cloud_api.cpp` **741 checks, 0 failure**（使用 `tests/TestSupport.h` 共享断言框架；loopback HTTP server；fake keys/tokens；OpenSSL libssl/libcrypto+pthread）。ASan/UBSan 为作者报告，本轮未独立复跑。
