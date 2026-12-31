# 数据库设计说明（SQLite StateStore）

本文描述 `dxh.matter.core` 单进程桥接器使用的领域 SQLite 数据库：表结构、
字段语义、约束、读写流程、事务/迁移/备份策略、线程归属以及运维注意事项。

事实来源（如文档与代码不一致，以代码和测试为准）：

- 表结构、迁移与访问实现：[`src/host/StateStore.h`](../src/host/StateStore.h)、
  [`src/host/StateStore.cpp`](../src/host/StateStore.cpp)
- 领域模型（`EntityRecord` / `EntityState` / `ProfileId` 等）：
  [`src/model/EntityTypes.h`](../src/model/EntityTypes.h)
- 数据库路径配置：[`src/platform/AppConfig.h`](../src/platform/AppConfig.h)、
  [`src/platform/AppConfig.cpp`](../src/platform/AppConfig.cpp)
- 实体状态写入与加载：[`src/host/HostRuntime.cpp`](../src/host/HostRuntime.cpp)
- endpoint 发布关系写入/恢复：[`src/app/HostBridge.cpp`](../src/app/HostBridge.cpp)、
  [`src/bridge/EndpointIdAllocator.h`](../src/bridge/EndpointIdAllocator.h)
- setup PIN 生成与注入：[`src/app/SetupPasscodeArgs.cpp`](../src/app/SetupPasscodeArgs.cpp)、
  [`src/platform/SetupPasscode.cpp`](../src/platform/SetupPasscode.cpp)
- 行为约束测试：[`tests/test_state_store.cpp`](../tests/test_state_store.cpp)、
  [`tests/test_setup_passcode.cpp`](../tests/test_setup_passcode.cpp)、
  [`tests/test_endpoint_publication_recovery.cpp`](../tests/test_endpoint_publication_recovery.cpp)

当前 schema 版本：**v4**（`StateStore::kSchemaVersion = 4`），默认文件
`db/duwi.db`。

---

## 1. 定位与边界

### 1.1 存什么、不存什么

| 数据 | 存储位置 | 说明 |
|---|---|---|
| 设备/群组目录、最后已知状态（以云端快照为准同步删除） | SQLite `t_entity` | HostRuntime 是唯一写者 |
| `stableUid -> endpointId` 发布关系 | SQLite `t_endpoint_publication` | 跨重启保持 Matter 动态 endpoint 编号 |
| DUWI 云绑定（hostSequence、houseNo、LAN secret、控制模式） | SQLite `t_binding` | 一行一个 hostSequence |
| Matter setup PIN | SQLite `t_setup_pin` | 首次生成后不再变化 |
| Schema 迁移历史 | SQLite `t_schema_migration` | 启动时校验 |
| Matter fabric、ACL、Group Key、节点 NodeLabel 等 | Matter SDK KVS | 不在 SQLite 中，不由 StateStore 打开 |
| `hostEpoch`、`revision`、`snapshotRevision` 等进程会话字段 | 仅内存 | **不写 SQLite**，重启后重新生成 |
| 设备状态历史/时序数据 | 不保存 | 只保存最后已知快照，不是历史库 |

设计边界：

- `src/bridge`（Matter 侧）**不读 SQLite**。它只通过 `src/app` 的启动批次、
  事件队列和 publication journal 拿到值对象。
- SQLite 的唯一运行期写者是 `HostRuntime`，并且只在 host worker 线程访问；
  Matter 线程和本地管理 HTTP 线程都不能调用 `StateStore`。
- `StateStore` 本身不加锁、不是线程安全的，只使用 sqlite3 C API，单连接。

### 1.2 核心设计原则

1. **目录与身份持久，状态可重建**：`stable_uid`、源键、endpoint 映射一经建立
   就保持稳定；状态栏位是最后已知值，重启后先按 `availability = stale` 处理，
   不能冒充新鲜读数。
2. **缺省等于不存在**：`state_json` 中未出现的成员表示“未提供/未知”，
   绝不表示 `0` 或 `false`；`"on_off": false` 与没有 `on_off` 成员语义不同。
3. **同步清单为准，缺失即删除**：设备/群组按同步身份（LAN 设备为
   `terminal_sequence + route_num`，群组/无 terminal 的虚拟设备为
   `object_no`）对账；本地存在但不在云端同步清单里的记录直接从
   `t_entity` 删除（`StateStore::DeleteEntities()`），不再保留
   `present = 0` tombstone。`present` 列保留用于历史数据/存储兼容，
   新同步不再写入 0。
4. **endpointId 永不复用给另一个 UID**：`t_endpoint_publication` 的退役记录
   （`active = 0`）是 tombstone，继续占住 `endpoint_id`；只有显式的重置流程
   才会丢弃整段历史。
5. **版本化迁移 + 迁移前备份**：不依赖 ORM 推断；每个 schema 变更都是一个
   不可修改的显式步骤，升级前生成可独立打开的备份。
6. **单写者、批量提交、提交后再对外发事件**：实体变更先进入 dirty 集合，
   一次 `SaveEntities()` 在一个事务中提交；被同步删除的实体进入 deleted 集合，
   通过 `DeleteEntities()` 在同一刷写周期删除，提交成功后才投递实体事件。

---

## 2. 数据库位置与连接配置

### 2.1 配置与路径解析

数据库路径来自 `config/appconfig.yaml` 的 `duwiSqliteConfig`（section 可选）：

```yaml
duwiSqliteConfig:
  schema: duwi.db
  path: db/
  maxIdleConns: 5
  connMaxLifetime: 30
  maxOpenConns: 50
```

字段解析规则（`ResolveSqliteDatabasePath`）：

| `path` | `schema` | 结果 |
|---|---|---|
| 空 | `duwi.db` | `duwi.db`（原样作为文件路径） |
| `db/` | 空 | `db/`（原样作为文件路径） |
| `db/` | `duwi.db` | `db/duwi.db`（去掉 `path` 末尾多余 `/` 后拼接） |

- `HostRuntime::Initialize()` 和 `SetupPasscodeArguments` 都会在打开数据库前
  自动创建父目录。
- `maxIdleConns`、`connMaxLifetime`、`maxOpenConns` 是为兼容 Go 基线配置而
  保留的必填字段，解析和校验会检查它们；**当前 C++ `StateStore` 使用单连接，
  这三个池参数不生效**。
- 若 `duwiSqliteConfig` 缺失或 `stateStorePath` 为空，`HostRuntime::Initialize()`
  以 `kInvalidOptions` 失败；不会退回到内存库。

### 2.2 连接参数

每次 `StateStore::Open(path)` 执行：

1. `sqlite3_open_v2(path, READWRITE | CREATE)`，启用扩展错误码。
2. `PRAGMA foreign_keys = ON`。
3. `PRAGMA journal_mode = WAL`，并确认返回值为 `wal`。
4. 回读 `PRAGMA journal_mode` 与 `PRAGMA foreign_keys`，两者都必须生效，
   否则打开失败。

说明：

- 使用 WAL 模式，运行期会生成 `<db>-wal`、`<db>-shm` 旁路文件；备份/拷贝
  数据库时必须使用 `sqlite3_backup` 或先 checkpoint，不能只拷主文件。
- **不支持 `:memory:`**：内存库无法启用 WAL，`Open()` 会失败。
- `foreign_keys` 是每连接参数，不持久化在文件中；每次打开都会重新设置并校验。
  当前 schema **没有声明任何 `FOREIGN KEY`**，表间关系全部由应用层维护，
  因此也不会发生级联删除；该 pragma 是为后续演进保留的一致性开关。
- 没有使用 `PRAGMA user_version`；版本只由 `t_schema_migration` 表维护。

### 2.3 线程与所有权

| 阶段 | 线程 | 对数据库做什么 |
|---|---|---|
| 启动早期 `SetupPasscodeArguments` | 主线程（SDK 初始化前） | 打开 StateStore，读/生成 `t_setup_pin`，随后关闭 |
| 运行期 `HostRuntime` | 唯一 host worker 线程 | 打开/迁移/加载/批量写/关闭全部在此线程 |
| Matter 线程 | Matter 线程 | 不直接访问；publication 变化经队列交给 host 线程 |
| 本地管理 HTTP | HTTP 线程 | 只读内存状态缓存，不访问 SQLite |

`SetupPasscodeArguments` 与 `HostRuntime` 不同时打开同一个数据库：前者在
`ChipLinuxAppInit` 之前完成并关闭，后者在 worker 线程初始化时打开。

---

## 3. Schema 总览

### 3.1 表清单（schema v4）

| 表 | 作用 | 主键 | 关键唯一约束/索引 |
|---|---|---|---|
| `t_schema_migration` | 已应用的 schema 迁移历史 | `version` | — |
| `t_entity` | 设备/群组目录元数据 + `state_json` 最后已知状态 | `stable_uid` | `t_entity_source_key_unique` |
| `t_endpoint_publication` | stableUid 与 Matter endpointId 的持久映射 | `stable_uid` | `t_endpoint_publication_endpoint_id_unique`、`t_endpoint_publication_unique_id_unique` |
| `t_binding` | DUWI 云绑定与 LAN 路由元数据 | `host_sequence` | 主键即唯一 |
| `t_setup_pin` | 设备 Matter setup passcode | `id`（固定 1） | 主键 + `CHECK (id = 1)` |

当前 v4 数据库只使用 `t_` 前缀的表和唯一索引（`ValidateSchema` 只检查必需
的表/列/索引是否存在）。v4 迁移只重命名对象，不复制数据；旧版本库在首次
打开时自动升级并生成 `db/duwi.db.backup-v<旧版本>` 备份。

### 3.2 逻辑关系

```
                 t_entity (stable_uid)
                    │  stable_uid (逻辑关联，无物理 FK)
                    ▼
        t_endpoint_publication (stable_uid)
          endpoint_id 唯一、unique_id 唯一

t_binding (host_sequence) ──逻辑关联── t_entity.host_sequence
                 t_entity.sync_host_sequences（群组，逗号分隔 host sequence）

t_setup_pin (id = 1)
t_schema_migration (version)
```

- 没有数据库级外键，删除/清理顺序由应用保证。
- `t_entity` 与 `t_endpoint_publication` 可以分别存在：例如尚未发布的可发布性
  不足实体只有 `t_entity` 行；`t_endpoint_publication` 行也可能在 `t_entity`
  被显式清空后成为待清理项（应用层在清空时同步处理）。
- `t_binding` 与 `t_entity` 通过 `host_sequence` 文本关联，不是强约束。

---

## 4. 表结构详解

### 4.1 `t_schema_migration`

记录每个已应用的迁移步骤：

```sql
CREATE TABLE t_schema_migration (
    version INTEGER NOT NULL PRIMARY KEY,
    name TEXT NOT NULL,
    applied_at TEXT NOT NULL
);
```

| 列 | 类型 | 约束 | 说明 |
|---|---|---|---|
| `version` | INTEGER | 主键，非空 | 从 1 开始连续递增 |
| `name` | TEXT | 非空 | 必须与代码中该版本注册的名称完全一致 |
| `applied_at` | TEXT | 非空 | SQLite `strftime('%Y-%m-%dT%H:%M:%fZ','now')`，UTC ISO-8601（毫秒） |

当前内置步骤（定义于 `kSchemaMigrationSteps`，步骤内容一旦发布不得修改）：

| version | name | 内容 |
|---|---|---|
| 1 | `initial` | 创建 `schema_migration`、`entity`、`endpoint_publication` 及三个旧名唯一索引 |
| 2 | `binding_and_routing_meta` | `entity` 增加 `host_sequence`、`sync_host_sequences`（默认 `''`）；创建 `binding` |
| 3 | `setup_pin` | 创建 `setup_pin` |
| 4 | `table_name_prefix` | 将 5 张表及 3 个唯一索引重命名为 `t_*`（不复制数据） |

最终 schema v4 的表与索引均使用 `t_` 前缀；v1–v3 步骤保留历史旧名，仅用于
旧库升级路径。

`Open()` 会校验 `t_schema_migration` 的内容必须是 `1..N` 连续版本、名称与内置
步骤逐一匹配、且最大版本不超过二进制支持的 `kSchemaVersion`；空表、缺行、
改名、未知版本都按 `kSchemaError` 拒绝打开。

### 4.2 `t_entity`

每个设备或群组一行，保存身份、源键、展示信息、可用性、LAN 路由信息以及
规范化的最后已知状态。身份、源键、目录与生命周期等元数据保持关系列；
异构、可选、随 profile 变化的状态属性整体以 JSON 存入 `state_json`。

#### 4.2.1 身份、源键、目录与状态存储列（全部 NOT NULL）

| 列 | 类型/约束 | C++ 字段 | 说明 |
|---|---|---|---|
| `stable_uid` | BLOB PK，`CHECK(typeof='blob' AND length=16)` | `EntityRecord::stableUid` | 128 位持久身份；应用层禁止全 0 值 |
| `kind` | INTEGER，`CHECK (kind IN (1,2))` | `record.kind` | 1=设备，2=群组 |
| `source_kind` | INTEGER，`CHECK (source_kind IN (1,2))` | `record.sourceKey.kind` | 源键类型；通常与 `kind` 一致 |
| `house_no` | TEXT | `sourceKey.houseNo` | 房屋编号 |
| `terminal_sequence` | TEXT | `sourceKey.terminalSequence` | 设备所属 terminal；群组不使用 |
| `route_num` | INTEGER，`CHECK BETWEEN 0 AND 4294967295` | `sourceKey.routeNum` | 路由号，`uint32`；群组不使用 |
| `object_no` | TEXT | `sourceKey.objectNo` | 设备为 DeviceNo，群组为群组编号 |
| `present` | INTEGER，`CHECK IN (0,1)` | `record.present` | 1=当前存在；0=历史 tombstone（新同步按“缺失即删除”直接删除行，不再产生新的 0） |
| `name` | TEXT | `record.name` | 实体展示名 |
| `profile_id` | INTEGER，`CHECK BETWEEN 0 AND 65535` | `record.profile` | 能力 profile 枚举，`StateStore` 校验为 0..27（见 5.1） |
| `profile_revision` | INTEGER，`CHECK BETWEEN 0 AND 4294967295` | `record.profileRevision` | profile 版本号 |
| `online` | INTEGER，`CHECK BETWEEN 0 AND 255` | `record.online` | `OnlineState`：0 unknown / 1 offline / 2 online |
| `availability` | INTEGER，`CHECK IN (0,1)` | `record.availability` | `Availability`：0 stale / 1 fresh |
| `source_type_no` | TEXT | `record.sourceTypeNo` | 源设备类型号，诊断用 |
| `source_sub_type_no` | TEXT | `record.sourceSubTypeNo` | 源设备子类型号，诊断用 |
| `model` | TEXT | `record.model` | 型号，诊断用 |
| `firmware` | TEXT | `record.firmware` | 固件版本，诊断用 |
| `state_version` | INTEGER，`CHECK (state_version >= 1)` | — | 状态 JSON 编码版本；当前只写/只接受 `1`（`StateStore::kEntityStateSchemaVersion`） |
| `state_json` | TEXT NOT NULL | `record.state`（编解码） | 规范 JSON 对象，保存全部 `EntityState` 可选字段；见 4.2.2 |
| `host_sequence` | TEXT NOT NULL DEFAULT `''`（v2 添加） | `record.hostSequence` | 设备所属 host sequence；LAN 命令目标 |
| `sync_host_sequences` | TEXT NOT NULL DEFAULT `''`（v2 添加） | `record.syncHostSequences` | 群组成员 host sequence，逗号拼接；读回时按 `,` 拆分并忽略空段 |

源键唯一索引：

```sql
CREATE UNIQUE INDEX entity_source_key_unique
    ON t_entity (source_kind, house_no, terminal_sequence, route_num, object_no);
```

含义：同一实体源（同类型、房屋、terminal、route、对象号）只允许一行；
`stable_uid` 与源键是同一实体的两个身份面。更换源键但复用同一 `stable_uid`
会触发 `kConstraintViolation`。

#### 4.2.2 状态存储：`state_version` 与 `state_json`

`t_entity` 不再为每个状态属性建列。`EntityState` 作为整体序列化为**规范、紧凑的
JSON 对象**存入 `state_json`；`state_version` 标识编码版本（当前写 1，读取只
接受 1，其他值按 `kCorruptData` 拒绝）。JSON 对象中**成员缺省 = 字段不存在**，
不写 `null`，也不用 `0`/`false` 填充；无任何状态时存 `{}`。成员按固定顺序输出，
键名、JSON 类型与单位如下：

| JSON 成员 | JSON 类型 | C++ 字段 | 单位/范围说明 |
|---|---|---|---|
| `on_off` | boolean | `onOff` | 开关 |
| `brightness_percent` | integer（0..255） | `brightnessPercent` | 亮度百分比（域语义 0..100，由映射层约束） |
| `color_temperature_kelvin` | integer（0..4294967295） | `colorTemperatureKelvin` | 色温 K |
| `color_hue_degrees` | integer（0..65535） | `color.hueDegrees` | 色相 0..360（必须与饱和度成对出现） |
| `color_saturation_percent` | integer（0..255） | `color.saturationPercent` | 饱和度 0..100（必须与色相成对出现） |
| `lift_percent` | integer（0..255） | `liftPercent` | 窗帘开合百分比，0=关 100=开 |
| `target_lift_percent` | integer（0..255） | `targetLiftPercent` | 目标开合百分比 |
| `tilt_degrees` | integer（-32768..32767） | `tiltDegrees` | 倾角 -90..90 |
| `target_tilt_degrees` | integer（-32768..32767） | `targetTiltDegrees` | 目标倾角 |
| `window_motion` | integer枚举（0..2） | `windowMotion` | `WindowMotion`：0 closing / 1 opening / 2 stopped |
| `temperature_centi_c` | integer（int32） | `temperatureCentiC` | 0.01 °C 整数 |
| `target_temperature_centi_c` | integer（int32） | `targetTemperatureCentiC` | 目标温度，0.01 °C |
| `humidity_basis_points` | integer（0..65535） | `humidityBasisPoints` | 0.01 %RH（0..10000） |
| `illuminance_lux` | number（有限 double） | `illuminanceLux` | 照度 lx |
| `co2_ppm` | number（有限 double） | `co2Ppm` | CO₂ ppm |
| `tvoc_ug_m3` | number（有限 double） | `tvocUgM3` | TVOC µg/m³ |
| `pm25_ug_m3` | number（有限 double） | `pm25UgM3` | PM2.5 µg/m³ |
| `pm10_ug_m3` | number（有限 double） | `pm10UgM3` | PM10 µg/m³ |
| `iaq_value` | number（有限 double） | `iaqValue` | IAQ 数值 |
| `air_quality` | integer枚举（0..5） | `airQuality` | `AirQualityLevel`：0 unknown / 1 excellent / 2 good / 3 fair / 4 inferior / 5 poor |
| `occupied` | boolean | `occupied` | 占用状态 |
| `motion_detected` | boolean | `motionDetected` | 移动检测 |
| `hvac_mode` | integer枚举（0..4） | `hvacMode` | `HvacMode`：0 off / 1 heat / 2 cool / 3 auto / 4 dry |
| `ventilation_mode` | integer枚举（0..3） | `ventilationMode` | `VentilationMode`：0 manual / 1 auto / 2 exhaust / 3 indoor-loop |

JSON 编解码与校验约定（实现于 `StateStore.cpp`，使用 SDK 无关的
`duwi::JsonValue`）：

- 序列化只输出有值的字段；布尔输出 JSON boolean，整数输出整数 token（不输出
  小数点/指数），enum 输出稳定的数值编码，double 输出有限 JSON number。
- 读取时顶层必须是 JSON object；未知成员、类型不符、成员为 `null`、整数带
  小数点/指数、整数越界、enum 越界、double 非有限、颜色只出现一半都返回
  `kCorruptData`，不会静默强转或跳过坏行；JSON 重复 key 由 `JsonValue` 解析器
  按后者覆盖（序列化端不会产生重复 key）。
- 颜色用 `color_hue_degrees` + `color_saturation_percent` 两个成员成对表达；
  只有一个时按损坏数据处理。
- 写入前 `ValidateEntityState` 仍校验四个状态枚举的取值范围与所有 REAL 字段
  有限性；JSON 没有 NaN/Infinity 表示，NaN 在上层就被拒绝，避免“存在但为
  NaN”退化成“不存在”。
- 物理列只有 `state_version`（`>= 1`）和 `state_json`（`TEXT NOT NULL`），不再
  对各个状态属性建 SQL `CHECK`；状态级完整性由上述 codec 与读取校验保证（与
  写路径共用同一套范围规则）。应用读写 JSON 不依赖 SQLite JSON1 扩展。
- 业务量程（如亮度 0..100、倾角 -90..90）由映射层和上游约束，`StateStore`
  不重复做量程裁剪，超过字段类型宽度或 codec 范围的值会被拒绝。
- 不使用 `0`/`false` 填充缺失字段；`MergeState` 合并部分状态时，后一次
  更新缺少的字段保持原值。

#### 4.2.3 不在表中的字段

`EntityRecord::hostEpoch` 与 `EntityRecord::revision` 属于 HostRuntime 进程
会话：

- `SaveEntity()` / `SaveEntities()` 忽略这两个字段；
- `LoadEntity()` / `LoadEntities()` 返回 `hostEpoch == ""`、`revision == 0`；
- 重启后 HostRuntime 生成新的 `hostEpoch`，把加载出的记录重新加入
  `EntityCatalog`，由目录重新分配会话值；`revision` 不能跨 `hostEpoch` 比较。
- 同理，`snapshotRevision` 只存在内存中。

### 4.3 `t_endpoint_publication`

保存 Matter 动态 endpoint 的持久发布关系：一个 `stable_uid` 一行，记录其
永久 `endpoint_id`、对应 Matter `UniqueID`、profile 元数据和墓碑标记。

```sql
CREATE TABLE t_endpoint_publication (
    stable_uid BLOB NOT NULL PRIMARY KEY
        CHECK (typeof(stable_uid) = 'blob' AND length(stable_uid) = 16),
    endpoint_id INTEGER NOT NULL CHECK (endpoint_id BETWEEN 3 AND 65534),
    unique_id TEXT NOT NULL CHECK (length(unique_id) = 32),
    profile_id INTEGER NOT NULL CHECK (profile_id BETWEEN 0 AND 65535),
    profile_revision INTEGER NOT NULL CHECK (profile_revision BETWEEN 0 AND 4294967295),
    configuration_version INTEGER NOT NULL CHECK (configuration_version BETWEEN 0 AND 4294967295),
    active INTEGER NOT NULL CHECK (active IN (0, 1))
);

CREATE UNIQUE INDEX t_endpoint_publication_endpoint_id_unique
    ON t_endpoint_publication (endpoint_id);
CREATE UNIQUE INDEX t_endpoint_publication_unique_id_unique
    ON t_endpoint_publication (unique_id);
```

| 列 | 类型/约束 | C++ 字段 | 说明 |
|---|---|---|---|
| `stable_uid` | BLOB PK，16 字节 | `StoredEndpointPublication::stableUid` | 实体身份，应用禁止全 0 |
| `endpoint_id` | INTEGER，3..65534，唯一 | `endpointId` | Matter 动态 endpoint 编号；3 起，0xFFFE 止；对同一 `stable_uid` 永久不可变 |
| `unique_id` | TEXT，长度 32，唯一 | `uniqueId` | Matter BDBI UniqueID：`stable_uid` 的 32 位大写十六进制编码（`model::ToUniqueId`），应用层强制二者一致 |
| `profile_id` | INTEGER，0..65535 | `profile` | 发布时的 profile（应用校验已知枚举） |
| `profile_revision` | INTEGER，0..2^32-1 | `profileRevision` | 发布时的 profileRevision |
| `configuration_version` | INTEGER，0..2^32-1 | `configurationVersion` | 当前由 HostBridge 写为 1，为后续迁移保留 |
| `active` | INTEGER，`CHECK IN (0,1)` | `active` | 1=当前活跃；0=已退役 tombstone，继续保留 `endpoint_id` |

关键约束（读写语义）：

- **endpointId 不可变**：`SaveEndpointPublication()` 先查已有行，若 `stable_uid`
  已存在且 `endpoint_id` 不同，直接返回 `kInvalidArgument`；SQL UPSERT 的
  `DO UPDATE` 也只更新 `profile_id`、`profile_revision`、
  `configuration_version`、`active`，不会改 `endpoint_id` 或 `unique_id`。
- **全局唯一**：`endpoint_id` 与 `unique_id` 各建唯一索引，若被另一
  `stable_uid` 占用，返回 `kConstraintViolation`，整批事务回滚。
- **退役保留编号**：`SetEndpointPublicationActive(uid, false)` 只改 `active`；
  同一 `stable_uid` 重新出现时恢复原编号，其他 `stable_uid` 永远拿不到它。
- **恢复顺序**：`LoadEndpointPublications()` 按 `endpoint_id ASC` 返回，包含
  `active=0` 行，供启动时先恢复分配器再应用快照。
- **唯一的重置入口**：`ResetForFactoryReset()` 才删除全部发布行并允许
  `endpoint_id` 重新分配；正常删除/退役流程不得调用。

### 4.4 `t_binding`

DUWI 云绑定信息（schema v2 引入），一行对应一个 `host_sequence`：

```sql
CREATE TABLE t_binding (
    host_sequence TEXT NOT NULL PRIMARY KEY,
    short_code TEXT NOT NULL,
    house_no TEXT NOT NULL,
    lan_secret_key TEXT NOT NULL,
    host_control_mode TEXT NOT NULL CHECK (host_control_mode IN ('', 'auto', 'lan')),
    create_time TEXT NOT NULL,
    update_time TEXT NOT NULL
);
```

| 列 | 类型/约束 | 说明 |
|---|---|---|
| `host_sequence` | TEXT PK，非空（应用校验） | 主机唯一序列号；`HostRuntimeOptions::hostSequence` |
| `short_code` | TEXT | 主机短码（`HostConfig::k1`） |
| `house_no` | TEXT | 当前登录会话返回的房屋编号 |
| `lan_secret_key` | TEXT | LAN UDP 加解密密钥（**明文存储**，不写日志） |
| `host_control_mode` | TEXT，`CHECK IN ('', 'auto', 'lan')` | 控制通道模式；`''` 视为 `auto` |
| `create_time` | TEXT | 首次创建时间，格式 `%Y-%m-%d %H:%M:%S`（主机本地时间） |
| `update_time` | TEXT | 最近更新时间，格式同上 |

写入语义：

- `SaveBinding()` 按 `host_sequence` upsert：冲突时更新 `short_code`、
  `house_no`、`lan_secret_key`、`host_control_mode`、`update_time`，
  **保留原 `create_time`**。
- HostRuntime 在云登录成功后合并写入：会话新给的 `houseNo`/`lanSecretKey`
  非空才覆盖，保留已有字段；随后更新 `updateTime`。
- `UpdateBindingHostControlMode()` 只允许 `auto` 或 `lan`，只更新
  `host_control_mode` 与 `update_time`；若该 `hostSequence` 尚无行，会插入
  一条 `short_code`/`house_no`/`lan_secret_key` 为空的最小行。
- `DeleteAllBindings()` 删除所有绑定行，用于 `terminal_unbind` /
  `terminal_clear` 这类显式清除流程。
- 启动时 `LoadBindingLocked()` 读取当前 `hostSequence` 的行：没有行不是错误；
  模式为空或非法值回退为 `auto`；存在 `lan_secret_key` 时，允许在云登录前
  启动 LAN 监听。

### 4.5 `t_setup_pin`

Matter setup passcode，固定单行（schema v3 引入，v4 重命名为 `t_setup_pin`）：

```sql
CREATE TABLE t_setup_pin (
    id INTEGER NOT NULL PRIMARY KEY CHECK (id = 1),
    passcode INTEGER NOT NULL CHECK (passcode BETWEEN 1 AND 99999998)
);
```

| 列 | 类型/约束 | 说明 |
|---|---|---|
| `id` | INTEGER PK，`CHECK (id = 1)` | 单例约束 |
| `passcode` | INTEGER，1..99999998 | Matter setup passcode；完整合法性（排除重复数字、`12345678`、`87654321`）由 `platform::IsValidSetupPasscode` 检查 |

语义：

- **create-once**：`SaveSetupPin()` 使用普通 `INSERT`，第二次调用因主键冲突
  返回 `kConstraintViolation`，已存 PIN 不变，保证配对 PIN 不会在重启后改变。
- 首次启动时 `SetupPasscodeArguments`（在 `ChipLinuxAppInit` 之前）打开
  StateStore：查到就复用，查不到则用 CSPRNG 生成合法 PIN 并写入，然后通过
  `--passcode` 注入 SDK 参数。
- 命令行显式给出 `--passcode` / `--spake2p-verifier-base64` 时，数据库中的
  `t_setup_pin` 保持不变。
- 显式重置（`ResetForFactoryReset()`）**不删除** `t_setup_pin`，因为它是设备
  身份的一部分（类似印刷的二维码）；`t_schema_migration` 同样保留。

### 4.6 表间操作汇总（StateStore API）

| API | 表 | 事务行为 |
|---|---|---|
| `SaveEntity` / `SaveEntities` | `t_entity` | 预校验所有记录；无外部事务时整批 `BEGIN IMMEDIATE ... COMMIT`，任一失败整批回滚；若调用方已 `BeginTransaction()` 则加入该事务 |
| `LoadEntity` / `LoadEntities` / `LoadEntityBySourceKey` / `CountEntities` | `t_entity` | 只读；`LoadEntities` 按 `stable_uid ASC`；`LoadEntityBySourceKey` 走唯一索引 |
| `SaveEndpointPublication` / `SaveEndpointPublications` | `t_endpoint_publication` | 与实体写入相同的整批事务/外部事务规则，并额外检查 endpointId 不可变 |
| `SetEndpointPublicationActive` | `t_endpoint_publication` | 只更新 `active`；无行返回 `kNotFound` |
| `LoadEndpointPublication(s)` | `t_endpoint_publication` | 只读；全部按 `endpoint_id ASC`，包含退役行 |
| `SaveBinding` / `LoadBinding` / `UpdateBindingHostControlMode` / `DeleteAllBindings` | `t_binding` | 各自在独立事务中执行（调用方显式事务内则加入） |
| `SaveSetupPin` / `LoadSetupPin` | `t_setup_pin` | 单行读写；写入为 create-once 普通 INSERT |
| `BeginTransaction` / `CommitTransaction` / `RollbackTransaction` | 任意 | 显式 `BEGIN IMMEDIATE`；已有事务时再次 Begin 返回 `kTransactionError` |
| `ResetForFactoryReset` | `t_entity`、`t_endpoint_publication` | 同一事务内 `DELETE` 两表；不动 `t_binding`、`t_setup_pin`、`t_schema_migration` |

读取行为补充：

- 所有 `Load*` 在非成功结果下清空/重置输出参数。
- 读出时检查 SQLite 存储类型与 `state_version`/`state_json`：元数据类型不符、
  JSON 非法、未知成员、成员类型/范围非法、状态枚举越界、颜色不成对等
  都返回 `kCorruptData`，不会静默强转或跳过坏行。
- 写入前验证的实体规则：`stable_uid` 非全零、`kind`/`source_kind` 为 1/2、
  `profile` 为已知 ProfileId、`online`/`availability` 合法、状态枚举合法、
  REAL 字段有限；发布规则：非零 UID、endpointId 在 3..65534、`uniqueId`
  等于 `ToUniqueId(stableUid)`、profile 已知。

---

## 5. 枚举与编码约定

### 5.1 `EntityKind` / `ProfileId`

`kind`、`source_kind`：`1 = kDevice`，`2 = kGroup`。

`profile_id`（`src/model/EntityTypes.h`；`StateStore` 的 `IsKnownProfile` 校验
范围为 0..27，其中 0 为 `kUnknown`，同样能通过存储校验）：

| 值 | 名称 | 类别 |
|---:|---|---|
| 0 | `kUnknown` | 未知 |
| 1 | `kOnOffLight` | 灯/开关负载 |
| 2 | `kSwitch` | 灯/开关负载 |
| 3 | `kOutlet` | 灯/开关负载 |
| 4 | `kDimmableLight` | 灯/开关负载 |
| 5 | `kColorTemperatureOnlyLight` | 灯/开关负载 |
| 6 | `kDimmableColorTemperatureLight` | 灯/开关负载 |
| 7 | `kColorLight` | 灯/开关负载 |
| 8 | `kWindowCoveringPosition` | 窗帘/开窗器 |
| 9 | `kWindowCoveringBinary` | 窗帘/开窗器 |
| 10 | `kWindowCoveringHorizontalTilt` | 窗帘/开窗器 |
| 11 | `kWindowCoveringVerticalTilt` | 窗帘/开窗器 |
| 12 | `kWindowOpener` | 窗帘/开窗器 |
| 13 | `kThermostat` | 温控/暖通 |
| 14 | `kHeater` | 温控/暖通 |
| 15 | `kVentilation` | 温控/暖通 |
| 16 | `kTemperatureSensor` | 传感器 |
| 17 | `kHumiditySensor` | 传感器 |
| 18 | `kLightSensor` | 传感器 |
| 19 | `kCarbonDioxideSensor` | 传感器 |
| 20 | `kAirQualitySensor` | 传感器 |
| 21 | `kOccupancySensor` | 传感器 |
| 22 | `kMotionSensor` | 传感器 |
| 23 | `kMultiParameterSensor` | 传感器 |
| 24 | `kRemoteSwitch` | 遥控器 |
| 25 | `kRemoteLight` | 遥控器 |
| 26 | `kRemoteWindow` | 遥控器 |
| 27 | `kOnOffGroup` | 群组专用（仅开关） |

### 5.2 状态枚举

| 枚举 | 存储位置 | 取值 |
|---|---|---|
| `OnlineState` | `t_entity.online` | 0 unknown、1 offline、2 online |
| `Availability` | `t_entity.availability` | 0 stale、1 fresh |
| `WindowMotion` | `t_entity.state_json.window_motion` | 0 closing、1 opening、2 stopped |
| `HvacMode` | `t_entity.state_json.hvac_mode` | 0 off、1 heat、2 cool、3 auto、4 dry |
| `VentilationMode` | `t_entity.state_json.ventilation_mode` | 0 manual、1 auto、2 exhaust、3 indoor-loop |
| `AirQualityLevel` | `t_entity.state_json.air_quality` | 0 unknown、1 excellent、2 good、3 fair、4 inferior、5 poor |

### 5.3 UID 与编码

- `stable_uid` 一律以 16 字节 BLOB 存储，不存文本；`LoadEntities` 的
  `ORDER BY stable_uid ASC` 即按 16 字节无符号 BLOB 的字节序。
- Matter `UniqueID` 是 `stable_uid` 的 32 位大写十六进制文本
  （`ToUniqueId`），独立存于 `t_endpoint_publication.unique_id` 并受唯一索引
  约束；解析回 UID 使用 `StableUidFromUniqueId`。
- 群组 `sync_host_sequences` 用逗号分隔在单列中，不做规范化子表；空串表示
  空列表，读回时跳过空段。
- `EntityState` 使用 `state_version` + `state_json` 表示；JSON 键名沿用旧列名
  风格，枚举沿用上表的数值编码，成员缺省即字段不存在。

---

## 6. 运行期读写流程

### 6.1 启动

1. **setup PIN 引导**（主线程，SDK 初始化前）：
   - `SetupPasscodeArguments` 解析 `DXH_APP_CONFIG` / 默认配置，解析
     `duwiSqliteConfig` 路径，按需创建父目录；
   - 打开 `StateStore`（触发下文迁移/校验）；`LoadSetupPin()`，`kNotFound`
     时生成并 `SaveSetupPin()`；关闭 StateStore；
   - 向 SDK 参数追加 `--passcode <PIN>`。若命令行已有显式配网参数则跳过，
     不碰数据库；若配置不可用或没有 `duwiSqliteConfig`，则保持 argv 不变，
     沿用 SDK 自身的回退规则。
2. **HostRuntime 初始化**（host worker 线程）：
   - 生成新的 `hostEpoch`；
   - 创建 `StateStore` 并 `Open()`：配置 WAL/外键、执行/校验迁移；
   - `LoadEntities()` 加载全部实体（含历史 `present=0` 行和未发布记录）；
   - 把加载记录 `availability` 强制改为 `stale`、清空 `hostEpoch`、
     `revision=0`；可发布（`IsStatePublishable`）的记录加入新的
     `EntityCatalog`（由目录重新赋予会话版 `hostEpoch`/`revision`）；
     历史 tombstone 下次成功同步时若不在云端清单中会被直接删除；
     不可发布记录留在 `pending`；
   - `LoadBindingLocked()` 读取当前 hostSequence 的绑定；有持久化 LAN secret
     时可提前启动 LAN 监听。
3. **endpoint 发布恢复**：
   - `LoadEndpointPublications()` 读出全部行（含 `active=0`），按
     `endpoint_id ASC` 交给 Matter 线程；
   - Matter 线程先对每一行调用
     `BridgeEndpointManager::RestoreEndpointPublication()`，把
     `stableUid -> endpointId`（含退役占位）恢复到 `EndpointIdAllocator`；
   - 之后才 `ApplySnapshot()` 创建 endpoint，因此 `Acquire()` 会命中持久
     编号而不会重新分配。恢复冲突/非法行记录日志并跳过，不影响其余行。
4. **首次云同步**：成功后实体变为 `fresh` 并批量写回；失败则全部标记
   `stale`（持久化）并保留目录供离线使用。

### 6.2 实体状态与目录更新

- 云快照、RPS 推送、LAN UDP、MQTT 消息对实体状态的修改都落在
  `EntityCatalog`；被修改的 `stableUid` 进入 HostRuntime 的 dirty 集合。
- 一个处理批次结束时 `PersistDirtyLocked()` 把 dirty 集合对应的**完整**
  `EntityRecord` 收集起来，调用一次 `StateStore::SaveEntities()`：
  - 一个 `BEGIN IMMEDIATE ... COMMIT` 事务；
  - 按 `stable_uid` 执行 upsert，整行覆盖（除 PK 外的所有列都更新）；
  - 事务提交成功后才 `mDirty.clear()` 并通过事件 sink 投递实体变更；
    **不会在提交前对外发事件**。
- 写入失败时返回 `kPersistenceFailed`，dirty 集合保留，`PersistencePending()`
  为真；下一次同步开始前或 `FlushPendingWrites()` 会重试同一批，成功前不再
  发起新的云调用，避免用新数据覆盖未落盘的数据。
- `Stop()` 先 flush；flush 仍失败则拒绝停止，保持可重试状态。
- 进程崩溃/断电后，数据库里的状态可能落后于内存；重启一律先按 `stale`
  恢复，由后续新鲜来源覆盖。`online` 未由权威来源确认时保持 unknown。

### 6.3 endpoint 发布关系写入

```
BridgeEndpointManager (Matter 线程)
  AddDevice 成功 / RemoveDevice
    -> RecordPublication(uid, endpointId, active)
       -> EndpointPublicationJournal（内存有序日志）
          -> 500 ms SystemLayer 定时器 / Stop 前 CollectPublicationChanges()
             -> HostBridge 队列
                -> host worker 线程 FlushPublicationQueue()
                   -> HostRuntime::SaveEndpointPublication / SetEndpointPublicationActive
                      -> SQLite t_endpoint_publication
```

- 只有 Matter endpoint 操作完全成功后才会记入 journal；失败的 `AddDevice`
  不会产生激活记录。
- `active=true`：完整 upsert，`profile`/`profileRevision` 优先取 HostBridge
  缓存的 profile，否则从 HostRuntime 查询，`configurationVersion` 当前固定 1。
- `active=false`：先调用 `SetEndpointPublicationActive(..., false)` 只翻
  `active`；若行不存在（例如之前激活写入失败），回退为带缓存 profile 的完整
  upsert；若实体和发布行已被清除（显式 reset 流程），该退役事件直接丢弃。
- 写入失败不丢弃事件：`FlushPublicationQueue()` 保留未写成功的尾部并按原
  顺序在下一次 host tick 重试；失败期间只重复打一次错误日志。
- 关闭时先停计时器并收集残余 journal，join host worker；`HostRuntime::Stop()`
  前还会再 flush 一次。`HostRuntime` 停止后 Matter 拆除 endpoint 产生的退役
  记录会被丢弃（关闭不是设备退役）。

### 6.4 绑定更新

- 云登录成功后在 host 线程调用 `PersistBindingFromSessionLocked()`，写入当前
  `hostSequence` 的绑定行。
- MQTT 设置控制模式时调用 `UpdateBindingHostControlMode()` 持久化
  `host_control_mode`；失败只作为 warning 上报，不改变运行期路由状态。
- `terminal_unbind` / `terminal_clear` 触发 `ClearHostEntities(true)`：删除
  `t_entity`、`t_endpoint_publication` 和全部 `t_binding`。随后应用层清空
  profile 缓存/发布队列、重置 endpoint 分配器并重置 Matter fabric。
- `device_clear`（route=1）**不触碰数据库**：它只解绑 Matter 控制器
  （`MatterAdmin::FactoryReset()` 清 fabric/ACL），t_entity/t_endpoint_publication/
  t_binding 与已发布 endpoint 全部保留，重新配网后设备立即可见。
- 注意区分本地管理 HTTP 的“Matter factory reset”：它只清 SDK fabric/配置，
  **不删除** SQLite 中的实体、发布行或绑定（见 `HostBridge.h` 注释）。

### 6.5 关闭

`HostRuntime::Stop()`：

1. 停止命令 worker、网络监控、LAN/RPS/MQTT 服务；
2. `FlushPendingWritesLocked()`：flush dirty 实体并投递事件，失败则保持
   `Ready` 供重试；
3. 状态置 `Stopped`，清空事件 sink；
4. `StateStore::Close()`：若有未提交事务先 rollback，再 `sqlite3_close`；
   关闭后清空路径/schema 版本；
5. 外层 `HostBridge` 在 join host worker 前已完成最后一轮 publication 队列
   flush。

---

## 7. 事务与一致性

### 7.1 事务模型

- 写操作统一使用 `BEGIN IMMEDIATE`，提前获取写锁，避免读转写的锁升级失败。
- `RunInTransaction()` 的规则：
  - 当前没有活动事务：自动 `BEGIN IMMEDIATE`，成功后 `COMMIT`，任何错误
    `ROLLBACK` 并返回原始错误；
  - 当前已有外部事务（`BeginTransaction()` 打开）：只执行语句，不自行
    commit/rollback，由调用方负责 `CommitTransaction()` /
    `RollbackTransaction()`。
- 多步逻辑可用显式事务组合，例如“新实体 + 其发布行”：
  `BeginTransaction(); SaveEntity(record); SaveEndpointPublication(pub); CommitTransaction();`
  失败时 `RollbackTransaction()`。
- 显式事务不可嵌套（再次 `Begin` 返回 `kTransactionError`）；未在事务中
  `Commit`/`Rollback` 也返回 `kTransactionError`。
- `SaveEntities()` / `SaveEndpointPublications()` 批量写入前先整体校验参数；
  校验失败不执行任何 SQL（无外部事务时不开启事务；若处于调用方的显式事务
  中，是否回滚由调用方决定）；执行中 SQLite 约束失败则整批回滚。
- `ResetForFactoryReset()` 的两次 `DELETE` 在同一事务内，要么都生效要么都
  回滚；`t_setup_pin`/`t_schema_migration` 不受影响。

### 7.2 并发与重入约定

- `StateStore` 无互斥锁，所有调用必须串行；HostRuntime 的 API 通过
  `mInProgress`/`mDispatching` 检查禁止在事件回调/操作内部重入，冲突调用
  返回 `kBusy` 或 `kTransactionError`（publication 包装层）。
- `HostRuntime::LoadEndpointPublications()` /
  `SaveEndpointPublication()` / `SetEndpointPublicationActive()` 只允许在
  `Ready` 状态、host 线程调用；未初始化或已停止返回 `kNotOpen`，重入返回
  `kTransactionError`。
- 没有后台写线程与连接池；所有数据库访问都在 host worker 的单次 tick 或
  同步调用内串行完成。

---

## 8. 迁移、校验与备份

### 8.1 `Open()` 完整流程

```
Open(path)
  ├─ 已打开 -> kAlreadyOpen；空路径 -> kInvalidArgument
  ├─ sqlite3_open_v2(RW|CREATE，自动建文件)
  ├─ ConfigureConnection()
  │    ├─ PRAGMA foreign_keys = ON
  │    ├─ PRAGMA journal_mode = WAL（必须返回 wal）
  │    └─ 回读校验 WAL=on, foreign_keys=on
  ├─ MigrateSchema()
  │    ├─ 无 schema_migration / t_schema_migration 表：
  │    │    └─ 库中已有任何非 sqlite_* 对象 -> kSchemaError（拒绝改写）
  │    │       （全新空库则 version=0）
  │    ├─ 有迁移表（旧版 schema_migration 或新版 t_schema_migration）：
  │    │    └─ ReadAppliedSchemaMigrations()
  │    │         必须 1..N 连续、名称匹配内置步骤、最新 <= kSchemaVersion
  │    ├─ version == kSchemaVersion：跳过迁移与备份
  │    ├─ version > 0（旧版本库）：
  │    │    ├─ ValidateSchemaAtVersion(version)（先确认库真的匹配声称版本）
  │    │    └─ CreateMigrationBackup(version)
  │    ├─ BEGIN IMMEDIATE
  │    │    ├─ 按顺序执行每个缺失步骤 SQL（v4 步骤包含对象重命名）
  │    │    ├─ 插入对应迁移表(version, name, applied_at)（v4 写入 t_schema_migration）
  │    │    ├─ 事务内 ValidateSchemaAtVersion(kSchemaVersion)
  │    │    └─ COMMIT（任何错误 -> ROLLBACK）
  └─ ValidateSchema()（当前版本再次校验）
失败路径：回滚活动事务、关闭连接、保持 closed
```

### 8.2 Schema 校验内容

`ValidateSchemaAtVersion(version)` 会：

1. 重新读取迁移历史表并确认连续/名称/最新版本等于期望版本（v1–v3 读
   `schema_migration`，v4 起读 `t_schema_migration`）；
2. 用真实的 `SELECT <columns> FROM <table> LIMIT 0` 探测必需表与列：
   - 表名按版本选择：v1–v3 使用旧名，v4 使用 `t_` 前缀；
   - 实体列按版本裁剪（v1 不含 v2 新增的两列）；
   - v2 起探测 binding 表；v3 起探测 setup PIN 表；
3. 检查三个必需唯一索引名称存在：v1–v3 检查旧索引名，v4 检查
   `t_entity_source_key_unique`、`t_endpoint_publication_endpoint_id_unique`、
   `t_endpoint_publication_unique_id_unique`。

校验在迁移事务提交前执行一次，保证坏步骤不会提交；失败后数据库停留在旧
版本，连接关闭。

### 8.3 迁移前备份

- 路径规则：`<databasePath>.backup-v<fromVersion>`，例如 v3 -> v4 升级会生成
  `db/duwi.db.backup-v3`。
- 生成步骤：
  1. 在 `backupPath + ".tmp"` 创建目标库；
  2. 用 `sqlite3_backup` 把 `main` 全量复制到临时文件（含 WAL 中已提交内容，
     备份文件自包含）；
  3. 以读写方式重新打开临时备份，执行 `PRAGMA integrity_check` 必须返回
     `ok`，并查询迁移历史表的 `MAX(version)`（v1–v3 为 `schema_migration`，
     v4+ 为 `t_schema_migration`）必须等于迁移前版本；
  4. `chmod 0600`、对临时文件 `fsync`、`rename` 到最终路径、对父目录 `fsync`；
  5. 记录到 `LastMigrationBackupPath()`。
- 备份失败会阻止迁移（返回 `kBackupFailed`），原库保持旧版本。
- 迁移步骤失败时事务回滚，备份保留供人工恢复；修正故障后重试会复用并覆盖
  同名备份。
- 数据库已经是最新版本时既不迁移也不创建新备份；全新空库没有可备份内容。

### 8.4 新增迁移的约定

新增 schema 变更（例如 v5）时：

1. 在 `kSchemaMigrationSteps` 追加不可变步骤 `{5, "<name>", "<SQL>"}`；
2. 同步提升 `StateStore::kSchemaVersion`；
3. 若新表/列/索引需要启动校验，扩展 `ValidateSchemaAtVersion()` 的探测 SQL
   和必需索引列表（新增索引名要加入校验）；
4. 已发布版本的旧步骤 SQL 不得修改，保证历史库升级路径一致；v4
   `table_name_prefix` 只做对象重命名，不复制数据；
5. 在 `tests/test_state_store.cpp` 增加“旧版本构造 -> 打开 -> 校验升级/备份/
   幂等/失败回滚”的用例。

---

## 9. 错误模型

`StateStore` 使用 `StateStoreStatus { code, sqliteCode, detail }` 返回错误；
`sqliteCode` 保留扩展 SQLite 结果码，`detail` 仅用于日志诊断，不应被解析。
打开/配置/迁移/schema 校验失败与损坏行会同时以 `DXH_LOG_ERROR` 输出 `store: ...`
前缀的错误（含 path/code/detail，见 [LOGGING.md](LOGGING.md)）；返回码仍由调用方
（HostRuntime/HostBridge）处理。

| 错误码 | 典型触发 |
|---|---|
| `kNone` | 成功 |
| `kNotOpen` | 在 `Open()` 前或 `Close()` 后调用 |
| `kAlreadyOpen` | 重复 `Open()` |
| `kOpenFailed` | 文件无法打开、WAL/外键无法生效 |
| `kSchemaError` | 非 SQLite 文件、非空无迁移表、未知/不连续迁移历史、schema 缺表缺列缺索引 |
| `kInvalidArgument` | 空路径、非法实体/发布参数、尝试修改已有 `endpoint_id`、非法 t_binding 模式/PIN 范围 |
| `kNotFound` | `LoadEntity`/`LoadEndpointPublication`/`LoadBinding`/`LoadSetupPin` 无对应行 |
| `kConstraintViolation` | SQLite 约束错误：源键冲突、endpointId/uniqueId 冲突、重复写 setup PIN |
| `kTransactionError` | 嵌套 Begin、无活动事务 Commit/Rollback、publication 调用重入 |
| `kCorruptData` | 读出的列类型/枚举非法、颜色只存一列、存储 PIN 越界等 |
| `kSqliteError` | 其他 SQLite 执行错误 |
| `kBackupFailed` | 迁移备份无法创建/校验/落盘 |
| `kUidGenerationFailed` | 上层生成 stableUid 失败（非 StateStore 文件操作） |

SQLite 结果码归类（`ClassifySqliteResult`）：`SQLITE_CONSTRAINT` ->
`kConstraintViolation`，`SQLITE_NOTADB` -> `kSchemaError`，
`SQLITE_MISMATCH` -> `kCorruptData`，其余 -> `kSqliteError`。

上层映射：HostRuntime 启动失败返回 `kStateStoreOpenFailed` /
`kStateStoreLoadFailed`，flush 失败返回 `kPersistenceFailed`，关闭失败返回
`kStateStoreCloseFailed`；HostBridge 启动时若 `Initialize()` 失败，HostRuntime
不会进入 `Ready`，host worker 线程记录错误后退出。

---

## 10. 安全、运维与已知限制

### 10.1 敏感数据

数据库中有两类未加密内容：

- `t_binding.lan_secret_key`：LAN UDP 通信密钥；
- `t_setup_pin.passcode`：Matter 配对 PIN。

因此部署时应将数据库文件及 `-wal`/`-shm` 限制为服务账号可读（建议
`0600`/目录 `0700`），并同样保护 `.backup-v*` 备份文件（迁移备份写完后
会 `chmod 0600`）。代码不会把这些值写入日志；`LAN secret` 只通过内存
提供者交给 LAN 服务。当前不提供数据库加密、字段级加密或 PIN 哈希。

### 10.2 备份与恢复建议

- 迁移备份只覆盖“升级前”的版本，不是常规备份机制；需要定期备份时使用
  SQLite backup API / `VACUUM INTO` / 先 checkpoint 再拷贝，确保包含 WAL
  内容或正确合并。
- 恢复时同时恢复主库与一致的 `-wal`（最好停机后操作）；不要只拷贝主文件
  而丢掉未 checkpoint 的 WAL。
- 打开前可用 `PRAGMA integrity_check` 或外部工具检查；启动时 `Open()` 会做
  schema 校验但不会运行全量 integrity_check。

### 10.3 常用排查 SQL

```sql
-- 当前迁移版本与历史
SELECT version, name, applied_at FROM t_schema_migration ORDER BY version;

-- 实体数量与 stale / 历史 tombstone 统计（历史存量数据）
SELECT count(*) AS total,
       sum(present = 0) AS tombstones,
       sum(availability = 0) AS stale
FROM t_entity;

-- 实体与发布关系对照
SELECT count(*) AS entities_without_publication
FROM t_entity e LEFT JOIN t_endpoint_publication p USING (stable_uid)
WHERE p.stable_uid IS NULL;

-- endpoint 使用范围与墓碑数量
SELECT count(*) AS total,
       sum(active = 0) AS retired,
       min(endpoint_id) AS min_ep,
       max(endpoint_id) AS max_ep
FROM t_endpoint_publication;

-- 绑定与控制模式
SELECT host_sequence, short_code, house_no, host_control_mode, create_time, update_time
FROM t_binding;

-- setup PIN
SELECT passcode FROM t_setup_pin WHERE id = 1;
```

直接使用 `sqlite3` 或脚本读写数据库前，必须确保桥接器已停止，避免与唯一
写者冲突。

### 10.4 开发库现状与遗留表

对当前仓库中的开发库 `db/duwi.db` 核对时的结果（样例数据，会随运行变化，
不属于 schema 契约）：

- v4 启动时会将旧 v3 库的表和索引重命名为 `t_*` 并记录 `table_name_prefix`；
- `t_schema_migration`：版本 1/2/3/4 均已应用；
- `t_entity`：与云端同步清单一致的 10 行（`present=1`）；`t_binding`：1 行；
  `t_setup_pin`：1 行；`t_endpoint_publication` 包含活跃发布行及保留
  `endpoint_id` 的 `active=0` 退役行；
- **额外存在 `session_mark` 表**：

  ```sql
  CREATE TABLE session_mark (
      id INTEGER NOT NULL PRIMARY KEY CHECK (id = 1),
      host_epoch TEXT NOT NULL,
      snapshot_revision INTEGER NOT NULL CHECK (snapshot_revision >= 0)
  );
  ```

  该表不在 StateStore 的迁移 DDL 中，当前源码既不创建也不读写它，
  `ValidateSchemaAtVersion()` 也不校验它（校验只要求必需对象存在，允许额外
  表）。设计上 `hostEpoch`/`snapshotRevision` 属于进程会话、**不持久化**；
  因此该表属于历史遗留/实验残留，不应作为数据源依赖，后续可清理或在一次
  显式迁移中移除。

### 10.5 已知取舍与限制

- **状态使用 JSON 存储**：`EntityState` 整体存于 `state_json`，新增/调整状态
  属性只需更新编解码与 `state_version`，不再增加表列或迁移；代价是状态字段的
  类型/范围约束从 SQL `CHECK` 移到 C++ 编解码，且不能直接按普通列建索引；
  需要 SQL 过滤时可用 SQLite JSON 函数按需查询（应用读写路径不依赖 JSON1）。
- **无状态历史**：只存最后已知值；断网重启后的值一律视为 `stale`，不能用于
  冒充新鲜测量。
- **群组 host 列表反规范化**：`t_entity.sync_host_sequences` 用逗号字符串存储，
  不是设计稿中提过的 `group_host` 子表；当前约定成员 host sequence 不含
  分隔符，且查询时按完整字符串拆分。
- **无物理外键/级联**：清理、发布、绑定的一致性由 HostRuntime/HostBridge
  按顺序保证；直接手改数据库可能留下孤儿行。
- **配置池参数不生效**：`maxIdleConns`/`connMaxLifetime`/`maxOpenConns`
  仍按必填解析，但 C++ 端单连接串行访问。
- **endpoint 容量**：活跃 endpoint 上限 255（动态 slot 0..254），`endpoint_id`
  空间到 0xFFFE；退役 tombstones 长期累积会消耗 ID 空间，只有显式重置
  （`ResetForFactoryReset`）才回收。
- **本地产物**：WAL 模式下运行期会有 `-wal`/`-shm` 文件；迁移备份是
  `*.backup-vN`，均需纳入部署目录权限与磁盘规划。
