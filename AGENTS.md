# AutoRemesher AGENTS.md

C++20 全自动四边面（Quad）重拓扑引擎与资产管线工具，无 Qt 依赖。由纯 C++20 静态核心库（`src/core/`）、无头 CLI（`src/cli/`，`autoremesher`）和纯标准库 Go Web GUI（`gui/`，`autoremesher-gui`，子进程经 stdout JSON-lines 驱动 CLI，无 cgo）三部分组成。

## 代码地图

| 路径 | 职责 |
|---|---|
| `src/core/` | 9 层静态库模块：`base < contract < geom < numeric < field < cover < param < extract < pipeline` |
| `include/AutoRemesher/` | 34 个无扩展名公共转发头（单行相对 `#include "../../src/core/..."`） |
| `src/cli/` | CLI 主程序：参数表（`cli_spec.cpp`）、解析（`cli_args.cpp`）、配置入口（`cli_configure.cpp`）、OBJ/glTF/多 Mesh/LOD/PBR 烘焙/蒙皮/JSON 报告 |
| `gui/` | Go 本地 Web UI（`cmd/autoremesher-gui`、`internal/job`、`internal/server`、`web/`） |
| `bench/` | 无头性能与确定性基准（`arbench`，复用 `cmake/core_sources.cmake`） |
| `tools/` | 代码生成、边界检查、质量门注册表与统一入口（`tools/gates/run.py`） |
| `audit/` | 架构审计证据与 FR×DP 设计矩阵单一真相（`audit/axiom/matrix.json`） |

## 延伸文档（按需查阅）

- **查模块边界、FR×DP 影响面、运行期状态/环境变量或安装面** → 读 `ARCHITECTURE.md`
- **查具体功能对应的源码位置**（升采样、glTF/多 Mesh、蒙皮、语义、对称、烘焙、LOD）→ 读 `docs/features.md`
- **改 CLI 参数、退出码或 `--json` 事件流协议** → 读 `docs/cli-protocol.md`、`docs/cli-contract.json`
- **改 Go Web GUI、HTTP/SSE 接口或参数校验** → 读 `gui/README.md`
- **查/增改质量门或排障 CI 失败** → 读 `tools/gates/README.md`、`tools/gates/manifest.json`
- **跑核心基准测试** → 读 `bench/README.md`

## 构建与常用验证

```bash
# 构建 C++ CLI（macOS/Linux 产物：build/cli/dist/autoremesher；Windows 加 --config Release，产物带 .exe）
cmake -S . -B build/cli -DCMAKE_BUILD_TYPE=Release
cmake --build build/cli -j

# 构建并验证 Go Web GUI
cd gui && go build -o dist/autoremesher-gui ./cmd/autoremesher-gui
gofmt -l . && go vet ./... && go test -race ./...

# 统一门禁（推荐）
python3 tools/gates/run.py --profile ci --runner python --strict
# macOS/Linux 需显式传 --bin（默认路径带 .exe）
python3 tools/gates/run.py --profile ci --runner binary --bin build/cli/dist/autoremesher --strict
python3 tools/gates/run.py --gate docs-consistency --bin build/cli/dist/autoremesher --strict

# 常用单项只读检查
python3 tools/check_boundaries.py .
python3 tools/gen_sources.py --check
python3 tools/gen_cli_spec.py --check
python3 tools/check_docs.py
python3 audit/triangulate.py --check
python3 tools/format_check.py --all   # CI 锁定 clang-format==18.1.8；ci/lint.sh 会原地改写文件
```

## 架构硬约束与常见陷阱

- **严格分层 DAG**：`base < contract < geom < numeric < field < cover < param < extract < pipeline`，`cli` 在最顶层。每个模块仅通过生成视图 `build/.../views/<module>/core/` 编译，越层 include 直接编译失败并被 `tools/check_boundaries.py` 拦截。
- **契约与公共头纯净**：`src/core/contract/` 为 header-only，只能依赖 `base`。公共头 `<AutoRemesher/AutoRemesher>` 仅靠 `-Iinclude` 即可通过编译（无需 `-D_USE_MATH_DEFINES`），零 `-Isrc`/Eigen/TBB/meshoptimizer/isotropicremesher 泄漏。
- **边界规则 R1–R10（`tools/check_boundaries.py`）**：禁止 Qt/UI include；禁止相对路径 include（转发头除外）；`PositionKey` 禁止 32 位 `long`；库侧日志输出受 `tools/boundary_baseline.json` 棘轮约束；**单文件上限 1500 行**（`pipeline/autoremesher.cpp` 与 `cover/quadparameterizer.cpp` 已拆分，当前最大文件是 `extract/qexextractor.cpp` 1382/1500，其次 `cli/cli_mesh_io.cpp` 1326、`extract/quadextractor_finalize.cpp` 1321，新增逻辑优先拆独立 TU）。
- **状态与可复述性**：
  - `AutoRemesher` 已通过 PIMPL（`autoremesher_impl.h` 中的 5 个分组结构 + `autoremesher_state.cpp`）收束内部状态，但仍不可重入；新增后处理设置必须同步并入 `m_postProcessAppliedFingerprint`（`src/core/pipeline/autoremesher_fingerprint.cpp`），否则重复调用 `finalizePostProcess()` 会静默复用旧结果。
  - 所有环境变量必须经 `getEnvironment()`（`src/core/base/environment.h`）读取，确保进入报告 `runConfig.env`；GUI 子进程默认调用 `stripAutoRemesherEnv` 剥离宿主机 `AR_*`/`AUTO_REMESH_*`。
  - 默认 `QExExtractor` 与回退路径 `QuadExtractor`（`AR_LEGACY_EXTRACT=1`）彼此独立，只锁质量 bands，不承诺字节一致，保持两条路径分离。
- **GUI 双向覆盖守卫**：`gui/internal/job/report_coverage_test.go` 校验录制 `result` 的每个顶层键均已在 `job.Result` 镜像或在 `ignoredResultKeys` 登记理由；`gui/internal/job/flag_coverage_test.go` 校验 `docs/cli-contract.json` 中每个非废弃 flag 均已在 `knobs` 暴露或在 `ignoredCliFlags` 登记理由，并由 `TestArgsAcceptedByRealCli` 验证真二进制接受度。

## 改动后的同步生成与检查

| 改动内容 | 必须同步执行 |
|---|---|
| 增删 `src/core/**/*.cpp` | 运行 `python3 tools/gen_sources.py` 更新 `cmake/core_sources.cmake` |
| 增删 `src/cli/*.cpp` | 手动同步更新 `CMakeLists.txt`（由 R10 校验） |
| 增改 CLI 参数（`cli_spec.cpp` / `cli_args.cpp` / `cli_report.cpp`） | 先在 `docs/cli-contract.json` 为新参数手填 `"since"`，再依次运行 `python3 tools/gen_cli_spec.py --write`（更新 `cli-help.txt`、`cli-help-all.txt`、`cli-contract.json`）与 `python3 tools/gen_cli_spec.py --write-inc`（更新 `src/cli/cli_usage_generated.h`，该参数会提前退出，须单独执行） |
| 修改 FR×DP 关系 | 同步更新 `audit/axiom/matrix.json`、`ARCHITECTURE.md` §4.3 与 `audit/axiom/verify/`，运行 `python3 audit/triangulate.py --check` |
| 增改质量门 | 同步 `tools/gates/manifest.json` 与 `.github/workflows/gates.yml`，运行 `python3 tools/gates/run.py --check-coverage` |

## 交付自检

完成改动后，向用户汇报：已运行的门禁与结果，以及未运行的门禁和原因（如缺少 `numpy` 或需外部资产的 local-only 门）。
