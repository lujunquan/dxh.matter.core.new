# 日志方案

本工程日志方案移植自 Go 基线 `dxh.homekit.core`
（`src/pkg/logs/log.go`、`src/pkg/logs/upload_client.go`），用不依赖
connectedhomeip 的 C++ 实现放在 `src/platform/`，由组合根
`src/app/HostBridge.cpp` 在真实路径装配。

## 1. 组件

| 文件 | 职责 |
|---|---|
| `src/platform/Log.h/.cpp` | `Logger`：级别过滤、JSON 文件输出、控制台输出、轮转与保留、线程上下文 `traceId`、全局默认 logger、`DXH_LOG_*` 宏与 `LogBootstrap()`（Logger 安装前的 stderr 输出） |
| `src/platform/LogUploader.h/.cpp` | `LogUploader`：后台线程扫描已轮转日志并 multipart 上传到日志服务器，成功后删除 |
| `src/app/HostBridge.cpp` | 装配：`CreateFromEnvironment()` 读取 `HostConfig` + `AppConfig` 创建 `Logger` 并设为默认；把 Matter SDK 的 `ChipLog*` 通过 `SetLogRedirectCallback` 重定向进 `Logger`；`Start()` 启动上传线程，`Stop()` 停止上传线程，`~HostBridge()` 解除重定向并清空默认 logger |

## 2. 级别与过滤

级别编号与 `systemConfig.logReportLevels` 完全一致：

| 编号 | 级别 | JSON `level` |
|---|---|---|
| 1 | Debug | `debug` |
| 2 | Info | `info` |
| 3 | Warn | `warn` |
| 4 | Error | `error` |
| 5 | Fatal | `fatal` |

只有出现在 `logReportLevels` 里的级别才会输出（基线的
`slices.Contains` 语义）；空数组或不含某级别则该级别在格式化之前就被丢弃。
`AppConfig` 没有 `systemConfig` 节时回退到基线按环境内置的级别：
Debug/Develop 为 `1..5`，Production 为 `2..5`。
`DXH_LOG_*` 宏先查 `LoggerForLevel()`，级别未启用时不格式化消息。

Matter SDK `ChipLog` 类别映射：

| ChipLog 类别 | Logger 级别 |
|---|---|
| `kLogCategory_Error` | Error |
| `kLogCategory_Progress` | Info |
| `kLogCategory_Detail` / `kLogCategory_Automation` | Debug |

`caller` 记为 `chip/<模块短名>`（如 `chip/SVR`）；业务代码已统一使用 `DXH_LOG_*`，caller 为 `文件:行号`，`chip/` 仅用于 SDK 内部日志。

## 3. 输出

### 文件（始终，按级别过滤）

`<logDirectory>/log.log`（默认 `./logs/log.log`，已在 `.gitignore`），每行一条
JSON，字段顺序与 Go 基线 zap 编码一致：

```json
{"level":"info","logTime":"2025-11-05T21:34:21.465+0800","caller":"platform/Log.cpp:42","content":"...","hostSequence":"00A610000002","serviceId":"dxh.matter.core","traceId":""}
```

- `logTime`：本地时间 ISO8601 + 毫秒 + 数字时区偏移（`%z`）；
- `caller`：源码路径最后两级 + 行号（zap `ShortCallerEncoder` 等价）；
- `content`：消息；控制字符和 `"`、`\` 做 JSON 转义；
- `hostSequence`：`HostConfig k2`（已解密）；
- `serviceId`：默认 `dxh.matter.core`（基线为 `dxh.homekit.core`）；
- `traceId`：线程级 traceId，由 `ScopedTraceId` / `SetThreadTraceId()` 设置，
  默认空串（等价于基线 `context.Context` 里的 `traceId`）。

每条记录写完立即 `fflush`。

### 控制台（仅 Debug / Develop）

`HostEnvironment::kDebug` / `kDevelop` 时同时向 stdout 输出制表符分隔的可读行：

```text
2025-11-05T21:34:21.465+0800	info	platform/Log.cpp:42	message
```

`kProduction` 不输出控制台。重定向 `ChipLog` 后 SDK 默认的 stdout 输出被替换，
不会重复打印。

## 4. 轮转与保留

参数与基线 lumberjack 配置一致，定义在 `LogOptions`：

- 活动文件 `log.log`；周期轮转间隔默认 10 分钟（`rotateInterval`，0 关闭轮转线程）；
  写满前若结果超过 10 MB（`maxFileBytes`）也会先轮转；
- 轮转文件名 `log-YYYY-MM-DDTHH-MM-SS.mmm.log`（本地时间、毫秒）；
- 周期轮转遵守基线文件数上限 `maxBackups/2 + 1`（默认 30 → 16 个文件），
  达到上限时跳过轮转，避免未上传日志被覆盖；空文件不轮转；
- 轮转后按 `maxBackups`（默认 30）保留最新备份，并按 `maxAge`
  （默认 7 天，`last_write_time` 判定）清理过期备份。

## 5. 上传（`LogUploader`）

配置来自 `AppConfig::logHttpClientConfig`（`serverIp` / `port` / 已解密的
`secretKey`），经 `MakeLogUploaderOptions()` 映射：

- 默认每 60 s 扫描一次日志目录，只匹配
  `(log|running)-YYYY-MM-DDTHH-MM-SS.mmm.log`，绝不会上传活动文件 `log.log`；
  按文件名升序（最旧优先）；
- 请求：`POST http://<serverIp>:<port>/logfileUpload?type=hostRunningLog`
  （`serverIp` 自带 scheme 时原样使用），请求头
  `secretKey: <secretKey>`、`Content-Type: multipart/form-data; boundary=ASSDFWDFBFWEFWWDF`；
- multipart：表单字段 `userfile`，文件名 `duwihost_<轮转文件名>`，
  `Content-Type: application/octet-stream`；
- 单文件最多尝试 3 次（`maxTryCount`），失败间隔 5 s（`retryDelay`），
  每次失败记一条 Warn；最终仍失败则留在磁盘等下一轮，文件不删；
- 只有 HTTP 200 才删除文件；空白轮转文件不发请求直接删除；
- 单请求超时 15 s（`requestTimeout`）；默认传输实现复用
  `duwi::HttpClient`，`LogUploaderOptions::transport` 是可注入测试缝。

与 Go 基线线格式的刻意差异：multipart 使用标准 CRLF 行尾和结束边界
`--<boundary>--`；文件名在各平台统一取 basename（基线只按 `\` 切路径）。

## 6. 使用方式与约定

### 6.1 统一入口

自有代码（`src/app`、`src/bridge`、`src/host`、`src/duwi`、`src/platform`）统一使用
`DXH_LOG_DEBUG/INFO/WARN/ERROR/FATAL`；Matter SDK 自身的 `ChipLog*` 只通过
`ChipLogRedirect` 汇入，业务代码不再直接调用 `ChipLog*`，这样 `caller` 统一为
`文件:行号`（此前 app/bridge 为 `chip/<模块>`）。

日志消息统一使用 `<组件>: <事件> [key=value...]` 前缀（如 `mqtt: command ...`、
`rps: ...`、`lan: ...`、`ota: ...`、`admin-http: ...`、`store: ...`、`cloud: ...`、
`setup-pin: ...`、`hostd: ...`）。

### 6.2 级别策略

| 级别 | 使用场景 |
|---|---|
| Fatal | 仅用于必须终止进程的不可恢复错误；当前代码未产生 Fatal 记录 |
| Error | 操作失败、数据损坏、无法恢复的配置/迁移/OTA/鉴权错误 |
| Warn | 可恢复降级：断链重连、重试、忽略不支持的类型/消息、鉴权拒绝 |
| Info | 生命周期切换：服务启动/停止、监听地址、登录成功、OTA 阶段成功、同步入口 |
| Debug | 每条消息/实体的状态变更（高频路径） |

### 6.3 traceId 传播

`ScopedTraceId` 目前在这些线程/作用域设置：

- `HostRuntime::ApplyMqttMessageStateLocked`：`mqtt:<消息 traceId>`，覆盖该 MQTT 命令处理期间
  的所有日志；
- `HostBridge::PollHostOnce`：`hostd:<递增序号>`，覆盖一次 host worker tick；
- `HostBridge::RunCloudOtaUpgrade`：`ota:<version>`，覆盖整个云 OTA 下载/安装线程。

新增后台线程/单次请求处理时应在入口设置 `ScopedTraceId`，使 JSON 日志的 `traceId` 可串联
同一操作的跨线程记录。

### 6.4 Logger 安装前的 bootstrap 输出

`HostBridge::CreateFromEnvironment()` 在加载 `HostConfig`/`AppConfig` 失败时 Logger 尚不存在，
`SetupPasscodeArgs` 的启动准备也发生在 SDK 启动之前。这两处使用
`platform::LogBootstrap()` 写 stderr：

```text
[bootstrap] 2025-11-05T21:34:21.465+0800 HostConfig not loadable (...)
```

格式固定带时间戳与 `[bootstrap]` 前缀，不进入 JSON 文件；`docs/DEVELOPER_GUIDE.md` 的启动排障
应以 stderr 的 `[bootstrap]` 行为准。

### 6.5 代码示例

```cpp
#include "platform/Log.h"

using dxh::platform::ScopedTraceId;
// 任意线程（SDK 无关层同样可用）：
DXH_LOG_INFO("endpoint %u restored for %s", endpoint, uid.c_str());
{
    ScopedTraceId trace("hostd:sync-e5b3..."); // 本作用域内记录带 traceId
    DXH_LOG_WARN("...");
}
```

- `DXH_LOG_DEBUG/INFO/WARN/ERROR/FATAL` 支持 printf 格式，编译期有
  `format(printf)` 检查；未安装默认 logger（宿主单测、或组合根安装之前）
  或级别未启用时为空操作；
- 该窗口内需要保留的启动信息用 `platform::LogBootstrap("...", ...)`（stderr，
  固定 `[bootstrap] <timestamp> <message>`），例如配置加载失败与 setup-pin bootstrap；
- `platform::Logger` 的所有方法线程安全，可从 Matter 线程、host worker、HTTP
  线程同时写入；
- 需要显式 caller 或已有 `va_list` 时用 `WriteWithCaller()`；
- 宿主机测试用 `ScopedDefaultLogger` 临时安装 logger。

## 7. 安全

- 不记录 `secretKey`、token、LAN secret、云 app secret、passcode、DAC 私钥；
  `LogUploader` 的 Warn 只包含文件名和错误文本，不含 `secretKey`；
- `TransportError::ToString()` 的消息约定可进日志（见 `duwi/TransportError.h`）。

## 8. 测试

- `tests/test_log.cpp`：级别过滤、JSON 字段/转义/时间格式、宏与默认 logger、
  `ScopedTraceId`、周期/大小轮转、文件数保护、`maxBackups`/`maxAge` 清理、
  `MakeLogOptions()`（无 SDK / OpenSSL 依赖）；
- `tests/test_log_uploader.cpp`：文件名匹配、multipart 构造、URL/配置映射、
  上传选择与删除、重试/失败/空文件、后台线程 Start/Stop、借助回环 HTTP 服务
  走真实 `duwi::HttpClient` 的端到端用例（需要 OpenSSL）；
- 两者都接入 `tests/run_host_tests.sh`（第 28、29 步）。
- `LogUploader` 的告警通过 `Logger::Write(level, __FILE__, __LINE__, ...)` 输出，
  `caller` 保留真实源码位置，不再使用写死的 `platform/LogUploader.cpp`。
- 日志套件与上传套件都使用 `tests/TestSupport.h` 的共享断言框架。
