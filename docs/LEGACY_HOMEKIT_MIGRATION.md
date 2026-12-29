# SQLite schema migration 与旧 HomeKit 数据迁移

> 状态：Host 层安全基础已实现并经宿主单测验证；并通过 HostBridge 真实路径的
> `DXH_LEGACY_HOMEKIT_DB` 可选启动钩子接入了 `HostRuntime::Initialize()` 之前
> （未设 env 时路径完全不变）。HostRuntime 本身不自动探测旧库。本文列出已证实
> 的旧库格式、已实现 API、兼容范围和明确未覆盖的 blocker。
>
> 相关验收：`docs/DESIGN.md` Gate 5（SQLite migration、旧 HomeKit 数据迁移）。

## 1. 旧库证据（不是臆造的格式）

基线仓库 `/Volumes/work/Program/dxh.homekit.core`：

* `src/pkg/database/model/hapdevice.go` — 表 `t_hapdevice`：
  `HapId`(自增主键)、`DeviceNo`、`DeviceName`、`DeviceTypeNo`、`DeviceSubTypeNo`、
  `HostSequence`、`TerminalSequence`、`RouteNum`、`IsOnline`、`HouseNo`、`RoomNo`、
  `Value`(JSON 文本)、`RemoteInfo`(后期模型字段)、`CreateTime`、`UpdateTime`。
* `src/pkg/database/model/hapdevicegroup.go` — 表 `t_hapdevicegroup`：
  `HapId`、`DeviceGroupNo`、`DeviceGroupName`、`DeviceGroupType`、`IsOnline`、
  `HouseNo`、`RoomNo`、`Value`、`HostSequence`、`CreateTime`、`UpdateTime`。
* `src/pkg/database/model/binding.go` — 表 `t_binding`：
  `TerminalSequence`(主键)、`ShortCode`、`HouseNo`、`LanSecretKey`、`PinNo`、
  `HostControlMode`、`createTime`、`UpdateTime`。
* `src/pkg/database/database.go` — GORM `AutoMigrate(model.HapDevice{},
  HapDeviceGroup{}, Binding{})`；连接串 `_journal_mode=WAL&_synchronous=NORMAL`。
* 基线样本 `db/duwi.db` 实测：有 `t_hapdevice`（32 行）和 `t_binding`（1 行），
  **没有 `t_hapdevicegroup` 表**（模型里有，只有跑过 AutoMigrate 才会建）。
  因此导入器把 group 表视为可选；设备表缺失才是不是旧库的证据。

导入器只读取上列设备/群组字段中实际用到的列，**不读 `Value`、`HostSequence`、
`RoomNo`、`RemoteInfo`**；`t_binding` 仅 `SELECT count(*)` 用于报告。

## 2. StateStore schema 版本迁移（v1 → v2）

`src/host/StateStore.h`：`kSchemaVersion = 2`。

### 2.1 v2 新增

```sql
CREATE TABLE legacy_homekit_import (
    legacy_kind INTEGER NOT NULL CHECK (legacy_kind IN (1, 2)),
    legacy_id INTEGER NOT NULL CHECK (legacy_id > 0),
    stable_uid BLOB NOT NULL CHECK (typeof(stable_uid) = 'blob' AND length(stable_uid) = 16),
    imported_at TEXT NOT NULL,
    PRIMARY KEY (legacy_kind, legacy_id),
    FOREIGN KEY (stable_uid) REFERENCES entity (stable_uid) ON DELETE CASCADE
);
CREATE INDEX legacy_homekit_import_stable_uid_idx ON legacy_homekit_import (stable_uid);
```

`legacy_kind` 取值与 `EntityKind` 相同：1 = device（`t_hapdevice`），
2 = group（`t_hapdevicegroup`）。`legacy_id` 即旧 `HapId`。
`ON DELETE CASCADE` 让 `ResetForFactoryReset()` 清 entity 时连 ledger 一起清掉。

### 2.2 规则

* `schema_migration` 必须恰好是从 1 开始的连续版本行，每行 `name` 必须是已知迁移名
  （v1 `initial`、v2 `legacy_homekit_import`）。缺行、重名、乱序、更高版本、未知名字
  都是 `kSchemaError`（不是静默接受）。
* 缺失版本按步骤表顺序在**同一个 `BEGIN IMMEDIATE` 事务**中执行 DDL 和
  `schema_migration` 插入；提交前在同一事务里按目标版本再次检查 schema，失败
  `ROLLBACK`。SQLite 的 DDL 是事务性的，所以失败不会留半张表/半条版本行。
* 只有从旧版本升级（`version > 0`）才做备份。全新空库直接建到当前版本，不备份。
* 备份路径确定：`<db>.backup-v<fromVersion>`（`StateStore::MigrationBackupPath()`），
  用 SQLite 在线备份 API 从当前 WAL 连接复制（包含尚未 checkpoint 的已提交事务），
  写临时文件后 `PRAGMA integrity_check`、校验备份的 schema 版本、`chmod 600`、
  fsync、原子 rename。备份失败 → `kBackupFailed`，不执行任何 DDL。
* 已是 `kSchemaVersion` 的库再次 `Open()` 不迁移也不覆盖/重新创建备份（幂等）。
* 失败后原库留在旧版本，备份保留；`LastMigrationBackupPath()` 在失败后仍可取得
  备份路径（`Close()` 或下一次 `Open()` 会清空该访问器）。
* 回滚：迁移失败由事务回滚保证原库不变。备份是完整、自带的 SQLite 数据库快照，
  可手工恢复：停服务 → 用备份替换 DB 文件 → 删除 `-wal`/`-shm`。当前没有
  “自动 restore” API，也没有在失败后自动覆盖（失败本来就没有改库）。
  注意备份文件保留了 WAL 的 header，单独只读打开可能需要可写目录；恢复/打开时
  用可写连接（或先复制/恢复再打开）。
* 新访问器/方法：`StateStore::MigrationBackupPath(path, fromVersion)`、
  `StateStore::LastMigrationBackupPath()`、`StateStoreErrorCode::kBackupFailed`、
  `StateStoreErrorCode::kUidGenerationFailed`。

### 2.3 新增的查询/ledger API

* `StateStore::LoadEntityBySourceKey(const model::SourceKey&, optional<EntityRecord>&)`
  —— 走 `entity_source_key_unique`（source_kind, house_no, terminal_sequence,
  route_num, object_no）；不存在 `kNotFound`，输出每次调用都 reset。
* `StateStore::SaveLegacyHomeKitImport(const StoredLegacyHomeKitImport&)` /
  `LoadLegacyHomeKitImport(kind, legacyId, optional&)` /
  `LoadLegacyHomeKitImports(vector&)` —— ledger 读写。同一 (kind, legacyId) 的
  stableUid 不可改（改则 `kInvalidArgument`）；stableUid 必须已存在于 entity
  （FK，缺失为 `kConstraintViolation`）；重复保存只刷新 `imported_at`。

## 3. 旧 HomeKit 库导入 API

头文件 `src/host/LegacyHomeKitImport.h`，实现 `src/host/LegacyHomeKitImport.cpp`：

```cpp
LegacyHomeKitImportOptions options;
options.stableUidFactory = []() { return dxh::platform::GenerateStableUid(); };
options.skipInvalidRows  = true;
LegacyHomeKitImportReport report;
auto status = dxh::host::ImportLegacyHomeKitDatabase(store, legacyDbPath, options, report);
```

* `store` 必须已 `Open()`，且不能在调用方事务中（`kNotOpen` / `kTransactionError`）。
* `legacyDatabasePath` 以 `SQLITE_OPEN_READONLY` 打开；用 `stat` 的 dev/inode 比较
  拒绝“旧库 == StateStore 当前库”自写自读（`kInvalidArgument`）。空路径、未提供
  factory 也是 `kInvalidArgument`。
* 读快照（内存）成功后才开始写；整个写入在一个 `StateStore` 事务里，任何错误
  （含 factory 失败）`ROLLBACK`，entity 与 ledger 都不留残留。
* 读到的行按 `HapId` 升序处理。device 必需的旧列存在且类型/值合法才进入；
  `t_hapdevicegroup` 存在时同理。旧列不合法时：默认 `skipInvalidRows=true` 跳过并
  在 `report.warnings` 中记录；`false` 时整次导入 `kCorruptData` 回滚。
* sourceKey（v2 身份）来自旧库：
  * device：`kind=device`，`houseNo=HouseNo`，`terminalSequence=TerminalSequence`，
    `routeNum=RouteNum`（uint32），`objectNo=DeviceNo`。
  * group：`kind=group`，`houseNo=HouseNo`，`terminalSequence=""`，`routeNum=0`，
    `objectNo=DeviceGroupNo`。
  * 与 `DeviceStateMapper` 对新云清单的构造一致（同一个 SourceKey），所以旧库导入
    和后续云全量对账能对上同一实体。
* 新实体：`stableUid` 来自注入的 `LegacyStableUidFactory`（生产传 CSPRNG，测试传
  确定性序列）；全零或已占用的 UID 最多重试 8 次，仍失败返回
  `kUidGenerationFailed` 并回滚。`profile` 用 `MapDeviceProfile(DeviceTypeNo,
  DeviceSubTypeNo)` / `MapGroupProfile(DeviceGroupType)`；不认识的旧类型 →
  `ProfileId::kUnknown`（仍保留身份，`devicesUnknownProfile`/`groupsUnknownProfile`
  计数并写 warning，Matter 发布门会把它当不可发布，不会猜一个类型）。
  `name`、`sourceTypeNo`、`sourceSubTypeNo` 取旧值；`profileRevision=1`；
  `present=true`；`hostEpoch` 空、`revision=0`（session 字段由 HostRuntime 重赋）。
* **不把旧状态当新鲜状态**：`online=OnlineState::kUnknown`（旧 IsOnline 只做
  0/1 校验，不导入）、`availability=Availability::kStale`、`state` 全为空
  （旧 `Value` JSON 不解析、不导入）。`EntityRecord` 的 model/firmware 为空，
  旧库没有对应字段，不编造。
* 幂等：`legacy_homekit_import` ledger 记录 `(legacy_kind, legacy_id) -> stableUid`。
  重跑同一旧库全部计入 `AlreadyImported`，不生成新 UID、不改 entity。
  若 ledger 没有该旧行、但 `SourceKey` 已经有实体（例如云清单先建立了它）：
  只新增 ledger 链接，**不覆盖**现有实体的 name/state/profile；计入
  `LinkedExisting`。同一旧库重复 SourceKey 的两行会链接到同一实体（旧 schema
  没有唯一约束，无法假定一行一设备）；第二行计入 `LinkedExisting`。
* ledger 有行但 entity 不存在（异常，FK cascade 正常时不会出现）：保留 ledger 的
  stableUid 重建实体；若 SourceKey 被另一 stableUid 占用则 `kCorruptData` 回滚。
* `t_binding` 只计数，不导入（见 §4）。

`LegacyHomeKitImportReport` 字段：`deviceRows`/`groupRows`/`bindingRows`、
`groupTablePresent`/`bindingTablePresent`、`devicesImported`/`groupsImported`、
`devicesLinkedExisting`/`groupsLinkedExisting`、
`devicesAlreadyImported`/`groupsAlreadyImported`、
`devicesSkippedInvalid`/`groupsSkippedInvalid`、
`devicesUnknownProfile`/`groupsUnknownProfile`、`warnings`。

### 3.1 启动自动导入：HostBridge + `DXH_LEGACY_HOMEKIT_DB`

真实路径的启动顺序：

1. `HostBridge::CreateFromEnvironment()` 解析 `DXH_LEGACY_HOMEKIT_DB`
   （`HostBridge::LegacyHomeKitDbPath()`；未设或空字符串 → 不启用自动导入，代码
   路径与之前完全一样）。Mock 路径在配置加载失败时提前 return，不受影响。
2. host worker 线程 `ThreadMain()` 在 `HostRuntime::Initialize()` **之前**：
   若配置了 legacy 路径，取 `mOptions.stableUidFactory`；为空时用与 HostRuntime
   相同的 `platform::GenerateStableUid` fallback，然后调用
   `RunLegacyHomeKitStartupImport(mOptions.stateStorePath, legacyPath, factory, report)`。
   该 helper（SDK 无关、见 `host/LegacyHomeKitImport.h`）用**同一个** StateStore
   path：`Open()` → `ImportLegacyHomeKitDatabase()`（`skipInvalidRows=true`）→
   `Close()`。所以 v1 的 StateStore 会在这里先按 §2 迁移+备份，再导入实体；
   随后 `HostRuntime` 重新打开同一 path 并读取到导入后的快照。
3. helper 返回失败（文件不存在、不是旧库、同文件、UID factory 失败、事务错误…）：
   `ChipLogError` 输出 `DXH_LEGACY_HOMEKIT_DB`、stateStore 路径、
   `StateStoreErrorName(code)` 和 detail，随后 **直接 return，不构造/不
   Initialize HostRuntime、不进入 worker tick 循环**（fail closed；绝不把失败
   当成功，也不会悄悄退回 Mock）。此时 `HostBridge::Start()` 已返回 true（线程
   已创建），但本地 admin status 的 `hostInitialized` 会是 false。
4. helper 成功：`ChipLogProgress` 输出 device/group 的 rows、imported、
   linkedExisting、alreadyImported、skippedInvalid、unknownProfile，以及
   bindingRows（仅计数、不导入）和 warnings 数，然后才 `HostRuntime::Initialize()`
   读取刚导入的快照。
5. 重复启动同一 env + 同一 StateStore：`StateStore::Open` 已是 v2（不迁移、
   不备份），ledger 让导入全部计入 `AlreadyImported`，不产生新 stableUid、不改
   entity。env 指向不存在的旧文件 → `kOpenFailed`；指向 v2 StateStore
   （没有 `t_hapdevice`）→ `kSchemaError`；与 `stateStorePath` 同一文件 →
   `kInvalidArgument`；缺 factory / stateStorePath → `kInvalidArgument`。
6. 没有默认的旧库自动发现路径，必须显式设置 env；没有独立 CLI。

## 4. 未导入项与 blocker（不得声称已完成）

1. **旧 `Value` 状态 JSON 和 `IsOnline` 未导入**。旧库的 Value 是基线云响应
   原文；是否与现在的 `DeviceStateMapper` 完全同形、旧版本字段如何缺省，还没
   有可重放 corpus 证明。按 DESIGN 的 stale 规则，导入记录一律
   `availability=stale`、`online=unknown`、state 为空，等真实云/LAN 全量刷新；
   不把旧读数当 fresh 发布。要做“上次已知状态”导入，需要先冻结旧 JSON 样例
   + 映射兼容测试，再另行实现。
2. **`t_binding` 未导入**：新工程没有 binding 表的落点，`HostControlMode`
   （HOST-02）也还没有 C++ 实现；`HostConfig` 的 k1..k6 与
   `LanSecretKey`/`HostControlMode`/`PinNo` 没有映射。`PinNo` 按设计不再产生。
   目前只报告 `bindingRows`。需要产品/安全设计确定 hostcontrol 与 secret 的
   目标位置后再写（不要从旧库自动搬 HAP PIN）。
3. **`HostSequence` / `syncHostSequences` 未导入**：v2 `EntityRecord` 没有
   该字段（v1 设计里的 `group_host` 规范化表未实现），群组 LAN 逐主机下发也
   未实现。旧 `t_hapdevicegroup.HostSequence`（逗号串）没有安全落点。
4. **`RoomNo`、`RemoteInfo`、`CreateTime`/`UpdateTime`**：v2 模型没有对应字段，
   未导入。
5. **endpoint publication / Matter UniqueID / endpointId 不在此导入器**：
   导入只创建 entity 和旧 HapId ledger。新 stableUid 的 endpointId 由 bridge 的
   publication 恢复/分配决定；旧 HAP accessory id（HapId）不是 Matter 身份，
   只留 ledger 追溯。没有旧 Matter UniqueID 需要保留（旧 HomeKit 从未发过
   Matter UniqueID）。旧 mock 的 FNV `MakeStableUniqueId` 金值与此无关，未处理。
6. **HAP 配对、`db/hapstore`、PIN、自动化/房间**：不可迁移到 Matter；控制器需
   重新添加，按 DESIGN_V1 §8.3 用户迁移说明处理，不在本导入器范围。
7. **启动自动导入只在 `DXH_LEGACY_HOMEKIT_DB` 显式设置时发生**（见 §3.1）；
   没有默认旧库路径探测、没有 CLI、没有 HostRuntimeOptions 新字段。
   `HostRuntime` 自身仍不自动读取该 env。HostBridge 的真实路径已接线；
   MockDeviceAdapter 路径不受影响。导入失败会让 host worker 在
   `HostRuntime::Initialize()` 之前退出——日志有明确错误，但还没有独立的
   `/api/status` 字段/HTTP 错误码表达该失败；进程级测试（真实 SDK 启动 +
   临时旧库 env）也未做（仅 helper 单测 + GN build 通过）。
8. 旧样本 DB **没有 group 表**；有 group 表的旧库按模型列读取。若某旧库存在
   但列集合不同（更老版本），返回 `kSchemaError`，不猜测列语义；需要真实
   旧库样本才能扩兼容范围。
9. 未做：并发写者竞争、真实生产旧库（32 行样本之外）、Linux ARM、掉电过程中
   的迁移中断实测、自动 restore/回滚 API、大规模性能。事务内失败与重试已用
   trigger/UID-factory 注入测试。

## 5. 验证证据

`tests/test_state_store.cpp`（`tests/run_host_tests.sh` [8/26]，真实临时 SQLite
文件）由 384 增至 **837 checks / 0 failure**：

* 既有 v1 断言更新为 v2（两条 schema_migration、ledger 表/索引）。
* `TestSchemaV2MigrationWithBackupAndIdempotence`：造出 v1 真库 → Open 升 v2 并
  校验数据保留、备份是 v1 完整快照（无 v2 对象）、重开不再迁移/不再造备份。
* `TestSchemaV2MigrationFailureRollsBackAndRetries`：trigger 在 v2 版本行插入时
  RAISE(ABORT) → `kConstraintViolation`，DDL/版本行/entity 无残留、备份保留；
  去掉注入后重试成功且原 entity 保留。
* `TestSchemaMigrationPreflightAndBackupFailure`：备份路径被目录挡住 →
  `kBackupFailed` 且库不动；v1 缺 entity 表 → 预检 `kSchemaError`、不备份。
* `TestSchemaMigrationVersionSequenceValidation`：缺版本行 / 版本名不符 →
  `kSchemaError`。
* `TestLegacyHomeKitImportImportsDevicesAndGroups`：按基线 DDL 的三表旧库，
  3 device + 2 group + 1 binding；字段映射、profile、stale/unknown/空 state、
  ledger、重复导入 no-op、旧库只读未改、`ResetForFactoryReset` 级联清 ledger。
* `TestLegacyHomeKitImportLinksExistingSourceKey`：已有 SourceKey 的实体不被覆盖，
  只链接 ledger（stableUid 不变）、再次导入 AlreadyImported。
* `TestLegacyHomeKitImportUnknownProfileAndMissingGroupTable`：无 group 表的旧库
  正常导入 device；未知 device/group 类型以 kUnknown 身份保留并 warning。
* `TestLegacyHomeKitImportInvalidRowsAndStrictMode`：坏行 skip + 计数；strict
  `kCorruptData` 全回滚无残留。
* `TestLegacyHomeKitImportRollsBackOnUidFailureAndRetries`：UID factory 第 2 次
  返回 nullopt → `kUidGenerationFailed`、0 entity/0 ledger；重试成功。
* `TestLegacyHomeKitImportDuplicateSourceKeysShareOneEntity`：旧库重复 SourceKey
  两行合到一个实体、两条 ledger。
* `TestLegacyHomeKitImportGuardsAndErrors`：未 open、空路径、缺 factory、同文件、
  在事务中、旧库不存在、非 SQLite、无 `t_hapdevice` 的错误码。
* `TestLegacyImportLedgerAndSourceKeyLookup`：ledger 的 FK 约束、immutable
  stableUid、非法 key、重复保存幂等、`LoadEntityBySourceKey` 命中/未命中、
  factory reset 级联清 ledger。
* `TestLegacyHomeKitStartupImportHelper`：启动 helper 的空路径 no-op 且不触碰
  StateStore 文件/factory；fresh state path 的 Open→import→Close 后实体/ledger
  可见；再次调用 ledger 幂等（不新生成 UID）；旧文件不存在 `kOpenFailed` 且无
  entity；v2 StateStore 当旧库 `kSchemaError`；同文件 `kInvalidArgument`；
  factory/stateStorePath 缺失 `kInvalidArgument`；helper 打开 v1 StateStore
  时先按 §2 迁移（备份存在）再导入，旧实体保留。

复验命令（2026-12-24，macOS arm64）：

```bash
c++ -std=c++17 -Wall -Wextra -Werror -pedantic -Isrc \
  tests/test_state_store.cpp src/model/EntityTypes.cpp src/model/UnitConversions.cpp \
  src/model/ProfileValidation.cpp src/host/StateStore.cpp src/host/LegacyHomeKitImport.cpp \
  src/host/EntityCatalog.cpp src/bridge/EndpointIdAllocator.cpp \
  $(pkg-config --cflags --libs sqlite3) -lsqlite3 -o out/tests/dxh-state-store-tests
./out/tests/dxh-state-store-tests
# 837 checks, 0 failure(s)
```

`tests/run_host_tests.sh` [8/26] 的编译源已加入
`src/host/LegacyHomeKitImport.cpp`；`src/app/BUILD.gn` 已加入该 .cpp/.h。
