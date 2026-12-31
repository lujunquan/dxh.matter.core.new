# dxh.matter.core — DUWI Matter Bridge Core

单进程 C++ 桥接器工程:进程内 HostRuntime(`src/host`+`src/duwi`+`src/platform`)
从 DUWI 云/LAN 同步设备/群组,`src/bridge` 的 MatterRuntime 把它们以 Matter 动态
endpoint 暴露给控制器,`src/app` 负责组合根与两运行时接线。
总览见 [README.md](README.md),架构见 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md),
设计见 [docs/DESIGN.md](docs/DESIGN.md)。

## 硬性边界

- **SDK 只读**:`third_party/connectedhomeip` 是 out-of-tree git submodule,
  不修改其中任何已跟踪文件。需要 SDK 侧行为时,在本工程侧适配,
  而不是改 SDK 源码。
- 桥接逻辑只写在 `src/`。`src/model`、`src/duwi`、`src/host`、`src/platform`
  是 SDK 无关层,不得 include connectedhomeip 头文件;主机侧与 Matter 侧只通过
  `src/app` 的队列/值对象交互。
- 数据模型的事实来源是 `zap/dxh-bridge.zap` + `zap/dxh-bridge.matter`;
  两者都是提交进仓库的**输入**,不是构建产物。

## 常用命令

```bash
./scripts/setup.sh          # 首次/切换分支后:建 SDK 软链接(幂等)
./scripts/build.sh          # 构建测试环境 out/debug
DXH_ENV=prod ./scripts/build.sh  # 构建正式环境 out/prod
./scripts/build.sh --clean  # 先清输出目录
./scripts/test.sh           # 宿主单测,不需要 SDK 环境
./scripts/format.sh         # clang-format / clang-tidy
```

构建参数通过环境变量传入:`DXH_OUT_DIR`、`DXH_GN_ARGS`(见
[docs/BUILD.md](docs/BUILD.md))。

## Skills(.claude/skills/)

`zap-matter-analysis`、`chip-tool-testing`、`python-test-runner` 三个 skill
是从 `third_party/connectedhomeip/.agents/skills/` 软链过来的,内容按
**SDK 仓库为 cwd** 编写。在本工程里使用时必须翻译路径:

| skill 里的写法 | 本工程实际位置 |
|---|---|
| `scripts/run_in_build_env.sh`、`scripts/build/build_examples.py`、`scripts/activate.sh` | `third_party/connectedhomeip/scripts/...` |
| `src/python_testing/`、`src/app/tests/suites/`、`out/`(SDK 产物) | `third_party/connectedhomeip/src/python_testing/` 等 |
| 构建 example / chip-tool | 本工程构建走 `scripts/build.sh`,不要套用 SDK 的 `build_examples.py --target linux-x64-*` |

skill 里的通用推理(jq/grep 查 ZAP、chip-tool 交互流程、认证用例的跑法)适用;
里面的具体命令行和绝对/相对路径不能照抄。

`code-driven-cluster-*` 系列的 skill 是给「在 `src/app/clusters` 里实现或迁移
cluster」用的,与本工程 out-of-tree 的定位冲突,故不安装。