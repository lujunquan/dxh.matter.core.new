# 单二进制 OTA：staging、校验、原子切换与回滚

对应 `docs/DESIGN.md` Gate 5 的 OTA 部分，SDK 无关实现，位于
`src/platform/OtaManifest.*`、`src/platform/OtaInstaller.*`。

Go 基线（`dxh.homekit.core/src/internal/ota/upgrade`）是“下载 zip → 解压 →
删除旧二进制 → 原地 copy 覆盖”，没有哈希、签名、原子切换或回滚；这里没有
照搬其行为，只保留“OTA 是一次下载 + 安装”的语义。

## 1. 不在本模块内的事

* 下载（HTTP/云 OTA 通知）、压缩包/多文件格式；
* 重启进程或 systemd 单元；
* 本地管理 HTTP 路由、UI、进度上报；
* 生产签名密钥的生成/保管/轮换；
* 旧版本清理（GC）。

这些由组合根/运维层负责；本模块只做文件系统状态机。可选启动恢复已接入
`HostBridge` 真实路径（`DXH_OTA_ROOT`，见 §6）；**没有**下载/OTA HTTP 控制
路由，也没有安装/进度接口。

## 2. 文件与 API

| 文件 | 内容 |
|---|---|
| `src/platform/OtaManifest.h/.cpp` | manifest 解析/序列化、SHA-256、Ed25519 校验、`OtaTrustPolicy` |
| `src/platform/OtaInstaller.h/.cpp` | 目录布局、`Stage`/`Activate`/`ConfirmHealthy`/`Rollback`/`RecoverAtBoot` |
| `src/platform/OtaBootGate.h/.cpp` | 启动 gate：环境开关、`RecoverAtBoot` 结果、延迟健康确认、restart 判定 |
| `tests/test_ota.cpp`, `tests/run_ota_test.sh` | 宿主单测（1888 checks，含 fork 掉电注入与 gate 状态机） |

主要类型（全部在 `dxh::platform`）：

```cpp
struct OtaManifest { std::string version; uint64_t imageSize;
                     std::array<uint8_t,32> sha256;
                     bool hasSignature; std::array<uint8_t,64> signature; };

struct OtaTrustPolicy { std::array<uint8_t,32> ed25519PublicKey;
                        bool hasPublicKey = false;
                        bool requireSignature = true; };   // 默认 fail-closed

struct OtaInstallerOptions { std::string imageName = "dxh-matter-bridge";
                             uint64_t maxImageBytes = 256 MiB;
                             int maxTrialBoots = 3;
                             OtaTrustPolicy trust; };

class OtaInstaller {
  explicit OtaInstaller(std::string root, OtaInstallerOptions = {});
  bool Stage(const OtaManifest&, const OtaImageReader&, OtaStagedRelease*, OtaStatus* = nullptr);
  bool StageFile(const std::string& imagePath, const OtaManifest&, OtaStagedRelease*, OtaStatus* = nullptr);
  bool Activate(const std::string& releaseId, OtaStatus* = nullptr);
  bool ConfirmHealthy(OtaStatus* = nullptr);
  bool Rollback(OtaStatus* = nullptr);
  OtaBootResult RecoverAtBoot();
  std::optional<std::string> CurrentRelease() const;
  std::optional<std::string> PreviousRelease() const;
  std::string ReleaseDirectory(const std::string&) const;  // <root>/releases/<id>
  std::string ImagePath(const std::string&) const;
  void SetFaultHookForTest(std::function<void(OtaFaultPoint)>);  // 生产不用
};
```

`OtaStatus { OtaError code; std::string detail; }`，`OtaError` 枚举覆盖
manifest/签名/截断/摘要/IO/布局/回滚目标等失败类型。`OtaStagedRelease` 返回
`releaseId`、`reused`、`signatureVerified`。

`OtaImageReader` 是一个 `std::function<bool(uint8_t* buf, size_t cap,
size_t* got)>` 流式回调（`got == 0` 且返回 true 为 EOF）。`StageFile` 是
文件便捷封装。单次 `Stage` 不信任 reader 给出的长度：声明之外的字节是
`kImageTrailingData`，提前 EOF 是 `kImageTruncated`，最后计算 SHA-256 与
manifest 比较（`kDigestMismatch`）。

## 3. Manifest 与信任模型（哈希 ≠ 签名）

manifest 是带格式版本的小型纯文本（严格解析：未知字段、重复字段、缺字段都
拒绝）：

```
dxh-ota-v1
version=1.4.0
size=12345678
sha256=<64 hex>
signature=<128 hex>          # 可选
```

* **完整性**：`size` + `sha256` 描述镜像字节。`Stage` 边写边算 SHA-256，
  `Activate` 再次从磁盘复核（防 staged 后被改写）。
* **真实性**：`signature` 是对 `OtaManifestSigningBytes()`（前四行、不含
  `signature` 行）的 Ed25519 签名。只有 `OtaTrustPolicy` 里配置了**固定
  pinned public key** 并验证成功，`OtaManifestVerification.signatureVerified`
  才为 true。
* **没有密钥时不能假装**：默认 policy `requireSignature = true` 且
  `hasPublicKey = false` → 任何 manifest 都被拒绝（`kMissingPublicKey`）。
  显式 `requireSignature = false` 是“只要哈希、不要真实性”的明确选择，结果
  标 `acceptedHashOnly = true` 且 `signatureVerified = false`；签名存在但无
  公钥也不会被算作已验证。
* 已配置 pinned key 时：签名缺失 → `kSignatureMissing`，签名错 →
  `kSignatureInvalid`；`requireSignature=false` 时无签名可接受为 hash-only，
  但有效的 Ed25519 仍会报告 `signatureVerified`。
* `Activate` 会重新解析并复核 `manifest.txt` 与磁盘镜像摘要，再按当前
  policy 验签；policy 变严后旧 staged release 不会被激活。

**限制（明确未做）**：仓库/生产配置中尚未提供真实 OTA 公钥（无密钥 → 只能
显式 hash-only，不能当签名满足）；仅支持一把 pinned key，无轮换/多 key；
无 anti-downgrade（manifest 无 serial/minVersion，旧签名版本可被重放，需
调用方拒绝）；无证书链、时间戳或 TUF 类元数据。

## 4. 磁盘布局与状态机

```
<root>/current  -> releases/<id>        # 相对 symlink，通过 rename() 原子替换
<root>/previous -> releases/<id>        # 上一次激活的回退目标
<root>/releases/<id>/dxh-matter-bridge  # 可执行镜像，0755，complete 后不再改写
<root>/releases/<id>/manifest.txt       # 规范化 manifest
<root>/releases/<id>/.complete          # staging 最后一步写；存在才可用
<root>/releases/<id>/.healthy           # 候选进程健康检查确认
<root>/releases/<id>/.trial             # 已激活未确认
<root>/releases/<id>/.boots             # trial 启动计数（十进制文本）
<root>/releases/<id>/.bad               # 被回滚拒绝，不再自动选择
<root>/staging/...                      # staging 中间文件，启动时清空
```

`<id>` = `<version>-<sha256 前 16 hex>`（`MakeOtaReleaseId`）。版本字符集限制
在 `[A-Za-z0-9._+-]`，id 单独再校验（1..96 字符、无 `/`、无 `..`），绝不把
未校验的输入拼进路径。

顺序与原子性（每一步 fsync 文件/目录；symlink 用“临时 symlink + rename +
fsync 目录”原子替换）：

1. `Stage`：`staging/` 新建文件 → 流式写、hash → fsync → `releases/<id>/`
   → rename 进镜像 → 写 `manifest.txt` → 写 `.complete`。**不改变
   `current`**；如果 `<id>` 已存在且 manifest 完全一致，则返回 `reused`
   且不动任何字节（`.bad` 的 release 拒绝）。任何常规失败都会清理本次
   新建的 staging/incomplete release。
2. `Activate`：校验 release 完整/未 bad → 复核 manifest、签名、镜像摘要 →
   `previous = current`（失败时它是旧值；可用来回退）→ 清 `.healthy`/`.boots`
   → 写 `.trial` → 原子替换 `current`。之后 `current` 指向新 release，旧
   release 目录/文件 bytes 和 inode **保持不变**（运行中的二进制不会
   被原地写入或截断）。
3. 启动：`RecoverAtBoot()` 见 §5。
4. `ConfirmHealthy()`：由新 release 的进程在健康检查通过后调用 → 写
   `.healthy` → 清 `.trial`/`.boots`。幂等。
5. `Rollback()`：`current` 标 `.bad`（清 healthy/trial/boots）→ 原子切回
   `previous` → 删除 `previous` 链接；要求存在“不同、完整、非 bad”的
   previous，否则 `kNoRollbackTarget`。

## 5. 启动恢复与失败闭环（含掉电）

`RecoverAtBoot()` 每次启动都应调用，行为：

1. 无 root 则建目录；清空 `staging/` 的所有残留；清理未被 current/previous
   引用且缺少 `.complete` 的 release 目录（完整孤儿保留，`.bad` 保留作审计）。
2. 规范化链接（`previous == current` 或 previous 坏链接 → 删）。
3. 若 `current` 不存在/坏链接/目录不完整/缺镜像/`.bad` → 若 `previous`
   可用则切到 previous（`kRestored`），否则 `kError`；完全没有 OTA 时
   `kNoRelease`（回退到内置二进制）。
4. `current` 有 `.healthy` → `kBootConfirmed`（顺手清掉崩溃遗留的 `.trial`
   / `.boots`；`.healthy` 胜出）。
5. 否则（未确认的 trial）：`boots = 读 .boots + 1`，先写盘再返回。
   - `boots > maxTrialBoots`（默认 3）：标记 `.bad`，切回 `previous` 并删除
     previous 链接 → `kRolledBack`；没有可用 previous → `kError` +
     `kNoRollbackTarget`。
   - 否则 `kBootTrial`（`trialBootCount` 给出本次计数）。

调用方协议（`main`/组合根）：

```cpp
auto boot = installer.RecoverAtBoot();
switch (boot.action) {
case kNoRelease:      // 还没装过 OTA：用随包二进制
case kBootConfirmed:  // 正常启动
case kBootTrial:      // 这是候选进程：做健康检查后 ConfirmHealthy()；失败则 Rollback()
case kRolledBack:
case kRestored:       // current 已切换：退出，让 systemd 重新 exec <root>/current/<imageName>
case kError:          // 不要继续当作成功启动
}
```

**systemd 单元应把 ExecStart 指向 `<root>/current/dxh-matter-bridge`**（每次
启动重新解析 symlink），`Restart=always`。`Activate()` 成功后调用方负责让
进程退出/重启。主机侧可选接线（`DXH_OTA_ROOT`）已按上述协议实现，见 §6；
systemd 单元不在本仓库内。

掉电/中断模拟：`tests/test_ota.cpp` 在 fork 出的子进程里给
`SetFaultHookForTest` 提供钩子，到达指定 `OtaFaultPoint` 时直接 `_exit(86)`
（无析构、无清理），模拟真实断电；每个持久化步骤后都有钩子点：

* stage：staging 文件 fsync 后、镜像搬入 release 后、manifest 写后、
  `.complete` 写后；
* activate：`previous` 链后、`.trial` 后、`current` 切换后；
* confirm：`.healthy` 后、清 trial 后；
* 自动回滚：`.boots` 后、`.bad` 后、切回后、删 previous 后；
* 损坏 current 恢复：切回 previous 后；启动清理完成时。

测试对每个 fault point 都断言：新 installer 的 `RecoverAtBoot()` 不会
`kError`；最终回到最后已知良好的旧 release（必要时经过 trial 预算耗尽
自动回滚），旧镜像摘要不变，staging 清空。显式 `Rollback()` 的每个点也做
同样注入。

## 6. HostBridge 启动接线（已实现，可选）

`src/platform/OtaBootGate.*` 是 `HostBridge` 与 `OtaInstaller` 之间的 SDK 无关
状态机；只有 `DXH_OTA_ROOT` 非空时才启用：

| 环境变量 | 含义 |
|---|---|
| `DXH_OTA_ROOT` | 非空=启用；空/未设=不构造 gate、不访问任何 OTA 路径 |
| `DXH_OTA_CONFIRM_DELAY_SECONDS` | 0..86400；`HostRuntime::Initialize()` 成功后等待多久再 `ConfirmHealthy()`；默认 30；非法值按默认 |

接线点（`src/app/HostBridge.cpp` / `HostBridge.h`）：

* `Start()`（Matter 线程）只读环境并构造 `OtaBootGate`；构造不碰文件系统。
* host worker 的 `ThreadMain()` 最开头
  （`HostRuntime::Initialize()` 之前）调用 `gate.Start()` → `RecoverAtBoot()`：
  - `kNoRelease` / `kBootConfirmed`：清晰日志后正常继续；
  - `kBootTrial`：日志；`HostRuntime::Initialize()` 成功后
    `gate.ReportHostHealthy(now)` 开始计时；`PollHostOnce()` 每次 tick 调
    `gate.PollConfirmation(now)`；到达延迟后 `ConfirmHealthy()`（成功→
    `kBootConfirmed`，失败→日志 + `kError`，不再重试，boot count 会在下次
    重启时触发回滚）。全程在 host worker 线程，不在 Matter 线程做文件 I/O。
  - `kRolledBack` / `kRestored`：日志 + `RequestMatterEventLoopStop()`：
    `SystemLayer().ScheduleLambda(StopEventLoopTask)` 让 `RunEventLoop()` 返回 →
    `ApplicationShutdown()` → 进程退出，由 service manager 从
    `<root>/current/<imageName>` 重启；`ThreadMain` 直接返回，不初始化
    HostRuntime。
  - `kError`：`DXH_LOG_ERROR`（`ota:` 前缀）带错误码和 detail；不做 OTA 确认，正常
    boot 继续（fail-open 记录，不假称成功）。
  - disabled（未设 `DXH_OTA_ROOT`）：`mOtaGate==nullptr`，所有 OTA 分支都不执行。
* `/api/status` 新增 `ota` 对象（host worker 写入、HTTP 线程只读快照）：
  `enabled`, `action`（`OtaBootActionName` 值，禁用时为空）, `releaseId`,
  `trialBootCount`, `confirmationPending`。没有 OTA 控制/下载路由。
* systemd 单元仍不在仓库内：部署方须
  `ExecStart=<root>/current/dxh-matter-bridge`（每次启动解析 symlink）、
  `Restart=always`。

### 云 OTA 下载/安装（已实现）

MQTT `ota_upgrade` 系统命令由 `HostBridge` 启动后台线程调用
`platform::DownloadAndInstallOtaPackage()`（`src/platform/OtaCloudUpdater.*`）：

- HTTP(S) GET `url`（`duwi::HttpClient`，默认 connect 10s / write 30s /
  read 60s / total 180s，最大 256 MiB）；非 ZIP 响应按裸镜像处理；
- ZIP（stored/deflate，zlib）解包：按 basename 找 `dxh-matter-bridge`
  （`imageName` 可配）与可选 `manifest.txt`；ZIP64/加密/多盘/未知压缩方式拒绝，
  CRC 校验；存在 `manifest.txt` 时用 `ParseOtaManifest` 解析且 version 必须
  等于命令里的 version；否则根据命令 version + 镜像 SHA-256 合成 manifest；
- 默认 `OtaTrustPolicy{requireSignature=false}`（hash-only，因为命令来自
  已认证的 MQTT 通道）；可注入 pinned Ed25519 key 改为验签；
- 镜像经 `OtaImageReader` 流式送入 `OtaInstaller::Stage` → `Activate`
  （trial release，`DXH_OTA_ROOT` 未配置时直接失败）；
- 进度通过 MQTT `terminal.host` 的 `event.ota_process`（TerminalEvent 通道）
  上报 10/50/80/100，失败 -1；成功后延迟 2 s 请求 Matter event loop 退出，
  由 systemd 从 `<root>/current` 重启，后续由 `OtaBootGate` 走 ConfirmHealthy
  或回滚；
- 对应 `tests/test_ota_cloud.cpp`（34 checks）。

### 日志与追踪

- 自有日志统一使用 `DXH_LOG_*`（不再直接调用 `ChipLog*`）；OTA 相关记录前缀为 `ota:`，
  包括 `Stage`/`Activate`/`ConfirmHealthy`/`Rollback` 成功或失败、`RecoverAtBoot` 失败、
  boot gate 决策、试验确认失败与云升级失败/成功；
- `HostBridge::RunCloudOtaUpgrade` 在升级线程入口设置 `ScopedTraceId("ota:" + version)`，
  该线程的 JSON 日志记录带同一 `traceId`（见 [LOGGING.md](LOGGING.md) §6.3）；
- Logger 安装前的配置加载失败由 `platform::LogBootstrap()` 写 stderr，不属于 OTA 模块。

### 仍未接的清单

1. 显式 `Rollback()` 管理入口（HTTP/local admin）未接；trial 预算耗尽或
   `ConfirmHealthy()` 失败后的自动回滚路径已接。
2. 生产 pinned Ed25519 公钥、key rotation、anti-downgrade 仍未提供
   （云 OTA 默认 hash-only，不校验版本高低）。
3. OTA 历史/状态持久化未做；进度只通过 MQTT 事件上报。
4. ARM/systemd 实机启动未验证。
5. `HostBridge` 的 OTA 接线只有编译验证 + worker/gate host 单测；没有在真实
   `DXH_OTA_ROOT` + 真实云 OTA 命令下跑过完整运行时启动。

## 7. 验证与边界

已执行（macOS arm64 宿主，2026-12-24）：

```text
tests/run_ota_test.sh                 1888 checks, 0 failure
PATH=... ./scripts/build.sh           PASS (Ota*.cpp 编译进 out/debug/dxh-matter-bridge)
scripts/test.sh / run_host_tests.sh   见本次交付报告
```

覆盖：SHA-256 已知答案、RFC 8032 Ed25519 已知答案、manifest 解析/拒绝表、
fail-closed 与 hash-only 语义、Stage 截断/超长/坏摘要/读错误/过大/非法
manifest、StageFile、重入 reuse、Activate 各类拒绝（缺失/不完整/bad/重复/
staged 后篡改 manifest 或镜像/签名/公钥不符）、激活后旧镜像 inode 与 bytes
不变、试启动计数与自动回滚、显式回滚、current 损坏/坏链接/`.bad`/无
previous 的恢复、staging 清理、全部 `OtaFaultPoint` 的 fork 掉电注入；
`OtaBootGate` 的环境解析/disabled no-op、健康报告 + 延迟确认（含 0 延迟）、
确认失败转 `kError` 且不重试、`kRolledBack`/`kRestored`→`RestartRequired`、
`kNoRelease`、`kError` 等状态。

**没有验证/未做**：

* 没有在 Linux ARM 目标机、真实 systemd 单元、真实断电/磁盘 pin 掉电上
  运行；本机是 macOS 宿主（fork + `_exit` 只是语义级中断模拟），
  不能作为线下 flash/ARM 证据。
* 没有接真实下载/云 OTA 通知、LocalAdmin HTTP 控制路由、进度上报；已接
  `HostBridge` 可选启动恢复与 `/api/status` 的只读 `ota` 对象（§6），但没有用
  真实配置跑过 HostBridge + `DXH_OTA_ROOT` 的运行时 smoke；
* 没有生产 OTA 公钥；无 key rotation、anti-downgrade、多签名；
* `RecoverAtBoot` 只看 `.complete` + 镜像存在，不在每次启动重算 hash（hash
  在 `Stage` 和 `Activate` 验证）；如担心磁盘静置损坏，可由调用方定期重算
  或扩展。
* 无并发锁：假定单一 OTA worker 顺序调用，`RecoverAtBoot` 在所有其他调用
  之前；多写者/并发不保证。
* 没有旧 release 的 GC（除启动时清理 incomplete）；磁盘占用会随版本累积，
  可后续加 prune。
* 未在模块内限制“同版本不同内容”的版本语义；版本比较/anti-downgrade 由
  调用方负责。测试用 Ed25519 key 是自造 seed（OpenSSL 生成），只在测试中。