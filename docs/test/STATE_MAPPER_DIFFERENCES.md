# StateMapper 有意差异登记（v2，2026-12-23）

范围：`src/host/DeviceStateMapper.*` 相对于 HomeKit 基线
`/Volumes/work/Program/dxh.homekit.core`（`8ff93f3`）的 `hapdevice*.go` 初始云值 /
`hapservice.go` RPS/LAN 状态更新语义。依据：lead 交付声明 + `DeviceStateMapper.h`
文件头注释 + `tests/test_state_mapper.cpp`（1303 checks, 0 failure）。
这些是**有意的改进/取舍**，不是逐字 Go oracle；登记以便评审与回归。

| ID | 声明差异（lead/实现方） | C++ 当前行为 | Go 基线（为什么差异） | 测试证据 | 判定 |
|---|---|---|---|---|---|
| SMD-01 | missing `switch` → `nullopt`（Go 视作 0=off） | 缺失/JSON null 的 `switch` 保持 `EntityState.onOff = std::nullopt`，不是 false；只有显式 `"off"` 才写 false | Go 的 HAP 初始化代码把没有 switch 当 false（0） | `TestNullAndUnknownKeys`、`TestCanonicalFields`、`TestPartialUpdates`（missing never overwrites） | 有直接断言 |
| SMD-02 | strict enum / wrong type 报错 | JSON 类型不符→`kWrongType`；未知 enum 字符串→`kInvalidEnum`；不 coercion，不把未知当 0/默认 | Go 常做类型断言/default 分支，值可能被静默吞掉 | `TestWrongTypes`、`TestOutOfRange`（invalid enum/out-of-range）、`TestErrorNames` | 有直接断言 |
| SMD-03 | 数值 rounding 而非 Go `int()` 截断 | 校验范围后 round-to-nearest 到 canonical 整数/单位（如整数亮度 0..100、温度 centi-C）；不截断小数 | Go 的 `int(float64)` 会向 0 截断，丢失分数 | `TestCanonicalFields` 等数值断言（含临界/边界） | 有直接断言 |
| SMD-04 | `control` 不合成 lift（不复制 `CurrentPosition 100/0`） | `control` 只设置 `windowMotion`；不产生 `liftPercent/targetLiftPercent`；`control_percent` 才同时写当前/目标 | HAP 基线把 `control` 的 open/close 映射为 CurrentPosition 100/0（伪造位置） | `TestCanonicalFields`（`control` only 的 state 中 lift 没有值） | 有直接断言 |
| SMD-05 | group missing `online` → unknown | group 的 `value.online` 缺失/null → `OnlineState::kUnknown`；true/false 才对应 online/offline；非 bool→`kWrongType` | Go 基线 group 用“否则 online”默认（乐观） | `TestGroupOnline`（false/true/missing/null/wrong type） | 有直接断言 |
| SMD-06 | multi-param `airQuality` 按 merged-state max 组合 | `MultiParameterSensor` 的 airQuality 由 `iaq_value`/`pm25_value`/`tvoc_value` 的 band 取**最大**；`Apply/Merge` 后按合并后的完整 state 重新计算，部分更新不把已有等级降低 | Go 构造函数以三个指标组合（最大值）；RPS 更新当时可能未统一重算 | `TestAirQualityDerivation`（阈值、组合、partial merge 后不降/再升） | 有直接断言 |
| SMD-07 | union 字段 | `EntityState` 是跨 profile 的 optional union（所有 profile 字段）；mapper 按 `ProfileId` 白名单读取，union 中与当前 profile 无关的键忽略；缺省保持 nullopt，不写 0/false。`MultiParameterSensor` 接受 union 中的 temperature/humidity/co2/tvoc/pm25/pm10/iaq 全部字段 | Go 每个 type 的 constructor 只读自己的字段；本项目把不同来源字段并入同一个 canonical union 状态，避免多套状态结构 | `TestCanonicalFields`、`TestAllProfileIdsHandled`、`TestNullAndUnknownKeys`（unknown key 不影响） | 有直接断言（口径按 lead 的 "union 字段" 记为 EntityState union） |

## 其他已验证语义（非“差异”登记，但同套件覆盖）

- 38 个 device type、14 个 group type、9-002 全部 6 个 remote 子型、4-001/4-002 两个 binary 子型：
  `TestDeviceTypeCoverage`、`TestSpecialSubtypes`、`TestGroupTypeCoverage`。
- 每个 canonical `EntityState` optional 字段至少一个 positive 断言：`TestCanonicalFields`。
- partial `MapDeviceValue/MapGroupValue`、`Apply*`、`Merge*`：missing 不覆盖已有值，错误不改变
  destination state（先 parse 后 commit）：`TestPartialUpdates`。
- 每个 `ProfileId` enumerator 都处理；unknown profile 失败：`TestAllProfileIdsHandled`。
- `MapDevice/MapGroup` 只填 record-level 可得的字段（name/sourceKey/online/profile/state，
  `availability=kFresh`）；stableUid/hostEpoch/revision 不生成，留给 HostRuntime。

**复跑**：`tests/run_host_tests.sh` [11/33] → `tests/test_state_mapper.cpp` **1303 checks, 0 failure**
（无 SDK、无 OpenSSL）。编译与运行见 `tests/run_host_tests.sh`；`scripts/test.sh` 尚未接入该 suite。
DeviceStateMapper 已在 HostRuntime 云/LAN/RPS 路径中使用；本套件只验证纯函数语义。
