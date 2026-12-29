# 文档漂移注记 — 已解决（RESOLVED）

- 日期：2026-12-23（原漂移 23:28，lead 修复并复核 23:33）。
- 状态：**RESOLVED**（全部已知漂移已消除）。此前 matter-capacity pre-work 后留在
  `AGENTS.md`、`docs/ARCHITECTURE.md`、`docs/DEVELOPER_GUIDE.md`、`README.md` 的旧 3..257 /
  4-cluster / 最多 16 描述，lead 已完成修复；本文件保留为需求/证据历史，并记录复核结果。

## 修复后的复核（2026-12-23 23:33 之后）

复核命令（仅只读）：

```bash
grep -rnE '3\.\.257|3\.\.18|最多 16 个|kMaxClustersPerEndpoint|mDataVersions\[255\]\[4\]' \
  AGENTS.md docs/ARCHITECTURE.md docs/DEVELOPER_GUIDE.md README.md
```

结果只剩两类**正确**文字：AGENTS 的“不能恢复 3..257 回绕”警示，以及 DEVELOPER_GUIDE 的
“不再有 kMaxClustersPerEndpoint=4”说明；旧的现状描述已不存在。当前文档为：

| 文件 | 修复前（历史） | 修复后复核（现在） |
|---|---|---|
| `AGENTS.md` endpoint 表/流程/检查项 | `3..18` 动态 endpoint（最多 16 个）；Mock 表缺 Curtain | endpoint 表 `3..0xFFFE`（最多 255 同时活跃，slot 0..254，ID 持久不复用）；Mock 顺序加 `6 = Curtain 1`；流程/验收项改为 3..0xFFFE、同 stableUid 不换 ID、活跃 ≤255 |
| `docs/ARCHITECTURE.md:107` | `3..257` 动态（DYNAMIC_ENDPOINT_COUNT=255） | `3..0xFFFE`，最多 255 个同时活跃，slot 0..254，endpointId 持久不复用 |
| `docs/DEVELOPER_GUIDE.md` §4.5 / 表 / 其他 | `kMaxClustersPerEndpoint=4`、`mDataVersions[255][4]`、`3..257` 回绕、容量>4 补丁提示 | per-slot `std::vector<DataVersion>`、`EndpointIdAllocator` 3..0xFFFE 持久映射、失败 rollback 流程；dynamic 表 `3..0xFFFE`；删除 4-cluster 补丁提示 |
| `README.md:165` | parts-list 注释 `动态 3..257` | 注释改为“最多 255 个活跃；ID 3..0xFFFE”，以实际读数为准 |

仍保留的旧文字（不是漂移）：
- `docs/DESIGN.md` §4.2 的 `kMaxClustersPerEndpoint`、3..257 回绕等是**设计稿对旧实现的问题陈述**，
  其目标仍为 endpointId 3..0xFFFE 且无静态上限；§4.2 保留不动（lead 明确）。
- `docs/DESIGN_V1_TWO_PROCESS.md` 是历史 v1 文档。

当前实现事实（capacity pre-work，见 `FEATURE_MATRIX.md` §7.7 / CAP-PRE-01..07）：
slot 0..254；endpointId 由 `EndpointIdAllocator` 从 3 持久到 0xFFFE、不回绕、同 stableUid 回原 ID；
per-slot `mDataVersions` 向量长度来自 `emberAfClusterCountForEndpointType()`；`EndpointPublicationJournal`
记录 activate/retire；Add 失败会 rollback 并在 `GetLastAddError()` 表明原因。
**这些是 host-only/source-level 证据；真实 255 SDK endpoint / Descriptor/PartsList / 内存 / Linux ARM /
控制器矩阵仍 MISSING，不能以 348 checks 当 255 验收。**

证据日志：`docs/test/logs/host-tests-v2.log`（24 步中的 [13/24] = 348 checks）、
`docs/test/logs/build-matter-capacity.log`、`docs/test/logs/run-matter-capacity.log`。

## 复核补齐（已解决）

lead 已把 `AGENTS.md` 的“启动日志应包含（Mock 配置下）”示例改为
`Adapter "duwi" discovered 4 device(s)` 并补
`Added window-covering device "DUWI Curtain 1" at endpoint 6 (slot 3)`（当前 AGENTS.md:226、230）。
复核 `grep 'discovered 3 device'` 无命中；AGENTS / ARCHITECTURE / DEVELOPER_GUIDE / README 中
无旧 3..257 / 3..18 / 最多 16 / kMaxClustersPerEndpoint / mDataVersions[255][4] 的现状描述
（仅剩“不能恢复 3..257 回绕”“不再有 kMaxClustersPerEndpoint=4”两处正确说明），**无剩余漂移**。
