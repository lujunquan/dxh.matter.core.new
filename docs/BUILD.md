# 构建与运行

## 1. 前置条件

- macOS 13+（Apple Silicon / Intel）或 Linux x86_64/aarch64
- `connectedhomeip` 子模块已初始化（见第 2 节）
- 系统工具：`git`、`python3`、`bash`、`clang`
- SDK 的 `scripts/activate.sh` 会提供 `gn`、`ninja`、`zap` 和 Pigweed Python 环境

首次使用 SDK 时，先确认 SDK 自身可以构建：

```bash
cd third_party/connectedhomeip
scripts/run_in_build_env.sh "./scripts/build/build_examples.py --target linux-x64-tests-clang --quiet build"
```

macOS 使用 `darwin-arm64-...` 或 `darwin-x64-...` 目标。

---

## 2. 初始化 SDK 子模块

`connectedhomeip` 是 git submodule，固定的 URL 和提交记录在 `.gitmodules` 与
父仓库索引中：

```bash
# 首次（或切换分支后）：下载 SDK 及其自身子模块（数 GB）
git submodule update --init --recursive

# 创建构建所需的软链接（幂等，build.sh 也会调用）
./scripts/setup.sh
```

如需更换 SDK 源，修改 `.gitmodules` 中的 URL 后执行
`git submodule sync`，再重新 `git submodule update --init --recursive`。

脚本会创建：

| 软链接 | 指向 | 用途 |
|---|---|---|
| `build_overrides` | `third_party/connectedhomeip/examples/build_overrides` | `build_root` / `chip_root` / 依赖路径 |
| `third_party/connectedhomeip/examples/dxh-matter-core` | 本工程根目录 | 满足 GN 可见性规则 |

SDK 工作区因此仍是只读的：唯一被写入的是这个未跟踪软链接，且它被登记在
submodule 的 `info/exclude` 中，不会污染 `git status`。

### GN 可见性说明

Matter SDK 中部分 codegen 目标（例如 `src/app:required-privileges`）的
`visibility` 只允许 `${chip_root}/examples/*` 依赖。out-of-tree 工程的数据模型
因此必须通过 SDK 的 examples 命名空间引用：

```gn
"${chip_root}/examples/dxh-matter-core/zap:dxh-bridge-data-model"
```

`setup.sh` 创建的 `SDK/examples/dxh-matter-core` 软链接使该路径成立。SDK 的
源码和已跟踪文件不受影响；该软链接在 SDK 中显示为未跟踪项。

移除生成的软链接；如需连子模块工作区一起回收，用 `--deinit`：

```bash
./scripts/setup.sh --clean    # 只删软链接
./scripts/setup.sh --deinit   # 删软链接并 deinit 子模块（保留 .git/modules）
```

---

## 3. 构建

```bash
./scripts/build.sh
```

等价于：

```bash
SDK_ROOT="$(cd third_party/connectedhomeip && pwd -P)"
source "${SDK_ROOT}/scripts/activate.sh"
# build.sh 会按 DXH_ENV 传入下面两个参数
gn gen out/debug --args='chip_device_project_config_include="<env/test/CHIPProjectAppConfig.h>" chip_project_config_include="<env/test/CHIPProjectAppConfig.h>"'
ninja -C out/debug
```

`DXH_ENV` 选择 `config/env/<env>/CHIPProjectAppConfig.h`：

| 环境 | 命令 | 默认输出目录 |
|---|---|---|
| 测试（默认） | `./scripts/build.sh` | `out/debug` |
| 正式 | `DXH_ENV=prod ./scripts/build.sh` | `out/prod` |

测试环境使用 CSA 测试 VID/PID 并允许测试配网参数；正式环境使用 DUWI
的 VID/PID，且 `CHIP_DEVICE_CONFIG_ENABLE_TEST_SETUP_PARAMS` 强制为 0。
正式头文件里还有 `#error` 防呆，VID/PID 未填写时构建会直接失败。

> 正式环境还缺生产认证证书链。当前 Linux example 应用链接的是
> development DAC provider，只为 CSA 测试 VID/PID 提供证书；填入真实
> VID/PID 后链接会失败，需要接入 factory-data/DAC provider。

常用变体：

```bash
# 干净构建
./scripts/build.sh --clean

# 正式环境
DXH_ENV=prod ./scripts/build.sh

# ASan
DXH_OUT_DIR=out/asan DXH_GN_ARGS='is_asan=true' ./scripts/build.sh

# 只编译指定目标
./scripts/build.sh //src/app:dxh-matter-bridge

# 查看编译命令
ninja -C out/debug -v
./scripts/build.sh -v
```

产物：测试环境 `out/debug/dxh-matter-bridge`，正式环境
`out/prod/dxh-matter-bridge`。

> macOS 上构建的是原生 arm64/x86_64 可执行文件，使用 Darwin 平台层；
> Linux 上使用 Linux 平台层（BlueZ BLE）。两者命令行参数基本一致。

---

## 4. 运行与配网

```bash
./scripts/run.sh
# 等价于：
# out/debug/dxh-matter-bridge --discriminator 1234 \
#   --KVS /tmp/dxh-matter-bridge.kvs
# 配网 PIN 首次启动时随机生成并写入 SQLite 的 t_setup_pin 表（duwiSqliteConfig，
# 默认 db/duwi.db），后续启动保持不变；命令行传 --passcode <PIN> 可显式覆盖。
```

自定义参数：

```bash
./scripts/run.sh \
  --discriminator 1234 \
  --KVS /tmp/dxh-$(date +%s).kvs \
  --trace-to json:/tmp/dxh.trace.json
```

> 每次重新测试配网时使用新的 KVS 路径，否则设备已入网，配对会失败。

编译 chip-tool（一次）：

```bash
cd third_party/connectedhomeip
scripts/run_in_build_env.sh \
  "./scripts/build/build_examples.py --target darwin-arm64-chip-tool-clang --quiet build"
```

配网与验证：

```bash
CT=third_party/connectedhomeip/out/darwin-arm64-chip-tool-clang/chip-tool

# 配网 PIN：SQLite t_setup_pin 表 / 启动时打印的 QR 或 manual pairing code
$CT pairing onnetwork 1 <PIN>
$CT descriptor read parts-list 1 0
# 动态 endpoint 号从 3 起按 stableUid 持久分配，先用 parts-list 找到实际编号
$CT descriptor read device-type-list 1 <endpoint>
$CT bridgeddevicebasicinformation read reachable 1 <endpoint>
$CT onoff read on-off 1 <endpoint>
$CT onoff toggle 1 <endpoint>
```

macOS 使用 on-network 配网。`--ble-controller` 仅在 SDK 的 Linux/BlueZ 平台层
可用。

---

## 5. 调试与排查

| 手段 | 命令 |
|---|---|
| 交互模型 trace | `./scripts/run.sh --trace-to json:/tmp/dxh.trace.json` |
| lldb | `lldb out/debug/dxh-matter-bridge` |
| VS Code 调试 | 装 CodeLLDB 扩展后直接按 F5；配置见 `.vscode/launch.json`、`.vscode/tasks.json` |
| ASan | `DXH_OUT_DIR=out/asan DXH_GN_ARGS='is_asan=true' ./scripts/build.sh` |
| 编译命令 | `ninja -C out/debug -v` |
| 生成代码位置 | `out/debug/gen/third_party/connectedhomeip/examples/dxh-matter-core/zap/zapgen/` |

macOS 的 Darwin 链接器不会把 DWARF 合并进可执行文件，所以 `build.sh` 在
`ninja` 之后会调用 `dsymutil` 生成 `out/debug/dxh-matter-bridge.dSYM`。它与二进制
同名同目录，lldb / CodeLLDB 会自动发现；没有它时断点会停在“未解析”状态（空心
圆），程序照常运行。直接 `ninja` 而不走 `build.sh` 不会生成，需要手动：

```bash
dsymutil out/debug/dxh-matter-bridge -o out/debug/dxh-matter-bridge.dSYM
```

常见问题：

| 现象 | 原因 | 处理 |
|---|---|---|
| `PW_ENVIRONMENT_ROOT: unbound variable` | SDK 的 activate.sh 不支持 `set -u` | 已由 `build.sh` 处理；自定义脚本中先 `set +u` |
| `python: No such file or directory` | activate.sh 未真正激活（Pigweed 环境未就绪） | 使用解析后的真实路径：`$(cd third_party/connectedhomeip && pwd -P)`；必要时删除 `third_party/connectedhomeip/.environment` 后重跑 `./scripts/setup.sh` |
| `Environment directory moved` | 子模块工作区被 deinit/重新 checkout，旧 Pigweed 环境路径失效 | 删除 `third_party/connectedhomeip/.environment` 后重新 `./scripts/setup.sh` |
| `Invalid value for '--idl'` | `zap/*.matter` 不存在 | 按 `zap/README.md` 重新生成 |
| `Dependency not allowed` / visibility 错误 | 数据模型没有通过 `${chip_root}/examples/...` 引用 | 确认 `setup.sh` 软链接存在，且 BUILD.gn 使用 examples 路径 |
| 配网失败 | KVS 已入网 / passcode 不匹配 | 使用新的 `--KVS` 路径 |
| 构建报 `third_party/perfetto/repo/sdk/perfetto.cc` 缺失 | `args.gni` 默认开启 tracing，而 SDK 的 perfetto 子模块未初始化 | 初始化该子模块，或传 `DXH_GN_ARGS='... matter_enable_tracing_support=false'`（VS Code 任务即如此） |
| 启动后立即退出（退出码 1） | `HostConfig`/`AppConfig` 不可加载 | 此时 Logger 尚未安装，看 stderr 的 `[bootstrap] ... not loadable` 行；检查 `config/hostconfig.yaml`、`config/appconfig.yaml` 或 `DXH_APP_CONFIG` |
| 启动失败但 `logs/log.log` 无内容 | 失败发生在 Logger 安装之前 | 检查 stderr 的 `[bootstrap]` 行（见 [LOGGING.md](LOGGING.md) §6.4） |
| 动态 endpoint 不存在 | 槽位耗尽或 ZAP placeholder 缺少 cluster | 看日志 `No free dynamic endpoint slot` / 补 ZAP |
| 读属性返回 `Failure` | 外部属性回调未处理，或 `maxReadLength` 与声明大小不符 | 在 `BridgedAttributeAccess.cpp` 下断点 |

---

## 6. 升级 SDK

子模块的版本由父仓库记录的提交决定，因此升级 = 在子模块里切到新版本，再把新
提交登记到父仓库：

```bash
cd third_party/connectedhomeip
git fetch --tags origin
git checkout <tag-or-commit>

cd ../..
git add third_party/connectedhomeip
git commit -m "chore: bump connectedhomeip to <tag-or-commit>"

./scripts/build.sh --clean
```

如果你的 fork 落后于上游，先在 SDK 里同步（建议用 `upstream` 远端）：

```bash
cd third_party/connectedhomeip
git remote add upstream https://github.com/project-chip/connectedhomeip.git
git fetch upstream --tags
git push origin <tag-or-commit>   # 让 fork 也包含该提交/标签
```

升级后重点验证：

1. `BridgedDevice.cpp` 中 BDBI cluster 的 `MutableData` / `FixedData` / `Context`
2. `emberAfSetDynamicEndpointWithEpUniqueId` 的参数
3. `DECLARE_DYNAMIC_*` 宏生成的属性元数据
4. `zap/` 重新生成后 cluster revision 是否变化

---

## 7. 清理

```bash
# 只删除构建产物
rm -rf out/

# 移除生成的软链接（包括 SDK 中的 examples 软链接）
./scripts/setup.sh --clean

# 连 SDK 子模块工作区一起回收（保留 .git/modules 中的对象）
./scripts/setup.sh --deinit
```