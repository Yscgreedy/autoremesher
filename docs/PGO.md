# PGO（Profile-Guided Optimization）构建

仓库提供可选的 PGO 构建模式，用于本地或专项性能构建。默认 `AR_PGO_MODE=OFF`，不改变现有 Release 的编译/链接参数和产物。

## CMake 开关

| 变量 | 取值 | 说明 |
|---|---|---|
| `AR_PGO_MODE` | `OFF`（默认） / `GENERATE` / `USE` | 关闭 / 插桩生成 profile / 用 profile 优化重链 |
| `AR_PGO_PROFILE_DIR` | 路径，默认 `<build>/pgo-profile` | 存放 .pgd（MSVC）、.gcda（GCC）或 .profraw/.profdata（Clang） |

编译器实现见 `cmake/ar_pgo.cmake`：

- **MSVC**：Release 目标使用 `/GL`，链接使用 `/LTCG:PGInstrument`（`AR_PGO_MODE=GENERATE`）或 `/LTCG:PGOptimize`（`USE`），每个可执行目标绑定独立的 `/PGD:<profile-dir>/<target>.pgd`。
  选择这两个完整拼写是因为 CMake 只有识别它们才会设置 `<LinkTimeCodeGeneration>`；MSBuild 对非 `PGInstrument`/`PGOptimization` 的链接会清空 `<ProfileGuidedDatabase>`（CMake 生成的 `/PGD` 属性），导致 .pgd 落到输出目录。训练后由 `pgomgr /merge` 把训练产生的 `.pgc` 合并进目标 .pgd，再以 `/LTCG:PGOptimize` 重链。
- **GCC**：`-fprofile-generate=<dir>` → `-fprofile-use=<dir>`，并附带 `-fprofile-correction`；可与 Release 的 LTO（`-flto` / IPO）叠加。
- **Clang / AppleClang**：`-fprofile-generate=<dir>` 生成 `.profraw`，训练后用 `llvm-profdata merge -output <dir>/merged.profdata <profraw...>` 合并，再以 `-fprofile-use=<dir>/merged.profdata` 编译。

`AR_PGO_MODE=USE` 在配置阶段检查每个可执行目标所需的 profile 是否存在，缺失时直接报错并提示先运行训练脚本。

## 一键闭环：GENERATE → 训练 → USE

`scripts/pgo_train.py` 完成整条链路：清空 `profile-dir` / `work-dir` → 以 `GENERATE` 配置并构建（移除旧可执行文件强制重新插桩链接）→ 生成轻量夹具并运行训练负载 → 合并 profile → 以 `USE` 重新配置、重链并检查 `--version` 可启动。

Windows（MSVC，Visual Studio 生成器）：

```bat
python scripts\pgo_train.py --build-dir build\pgo --parallel 6 ^
  --tbb-install-dir E:/AI/autoremesher/build/tbb/install
```

Linux / macOS（默认 Unix 生成器或 `--generator Ninja`）：

```bash
python3 scripts/pgo_train.py --build-dir build/pgo --parallel 6 --generator Ninja
```

常用参数：

- `--simd-arch OFF|AVX2|NATIVE`（默认 `AVX2`，与下面的收益测量一致；要镜像 Release 工作流的可移植基线用 `OFF`）
- `--no-bench`：不构建/训练 `arbench`，只训 CLI
- `--repeat N`：每类训练负载重复 N 次
- `--llvm-profdata PATH`：Clang 路径指定 `llvm-profdata`（默认在 PATH/版本化命名中查找，macOS 回退 `xcrun llvm-profdata`）
- `--tbb-install-dir PATH`：oneTBB 安装前缀（Windows 本机可复用主工作区 `build/tbb/install`）

MSVC 插桩可执行文件运行时依赖 `pgort140.dll`，脚本会从 CMake 记录的编译器路径定位 MSVC 的 `bin\Hostx64\x64` 并临时加入训练子进程的 `PATH`；无需打开开发者命令提示符。profile 数据与编译器版本、编译参数强相关，换编译器或改编译选项后应重新跑完整闭环（脚本每次都会清理 profile 目录）。

## 训练负载

`scripts/pgo_workloads.py` 以纯标准库确定性生成轻量夹具（输出到 work-dir，不入 git）：

| 文件 | 场景 | 规模 |
|---|---|---|
| `hard_surface.obj` | L 形棱柱，平面 + 凹/凸锐边 | 3200 个四边面输入 |
| `organic.obj` | 正弦形变 UV 球 | 4608 个四边面输入（9216 三角形） |
| `multi_island.obj` | 8 个互不相连的变换原始体（盒/球） | 1344 个四边面输入 |
| `ico5.obj` / `ico6.obj` | 封闭单岛 icosphere，供 `arbench` 使用 | 20480 / 81920 三角形 |
| `textured.glb` | 带 checker 底色与 ORM 贴图的 UV 球 | 24×48 段，用于 `--bake-textures` |

CLI 训练命令覆盖硬表面、有机、多岛、UV 解包 + PBR 纹理烘焙；`arbench` 额外在 `ico6`（目标 6000 四边面）与 `ico5`（目标 3000 四边面）上训练，覆盖 bench 的读取、提取与 UV 路径。

## 收益测量

对比脚本 `scripts/pgo_bench.py` 交替运行 baseline / PGO 的 `arbench`，每轮统计 `--repeat` 内最佳时间，报告多轮中位数并校验结果 hash 一致：

```bat
python scripts\pgo_bench.py --baseline build\baseline\dist\arbench.exe ^
  --pgo build\pgo\dist\arbench.exe --work-dir build\pgo-work ^
  --threads 1 --repeat 5 --rounds 3 --json build\pgo-bench-t1.json
```

本机测量环境：Windows，MSVC 19.51.36260（VS 18 2026），CMake 4.3.1，Release + `AR_SIMD_ARCH=AVX2` + LTO（`/GL`+`/LTCG`），mimalloc，oneTBB 12。baseline 为同一份源码、相同参数但 `AR_PGO_MODE=OFF`；PGO 为上述训练负载闭环后的 `USE` 产物。宿主有并行任务，脚本交替执行并按轮取中位数以降低噪声。

单线程（`arbench --threads 1`，3 轮 × 每轮 `--repeat 5`）：

| 任务 | 目标四边面 | baseline | PGO | 额外加速 | 结果 hash |
|---|---:|---:|---:|---:|---|
| ico6 | 6000 | 1.862 s | 1.744 s | **+6.77%**（1.068×） | 一致 |
| organic | 3000 | 0.433 s | 0.420 s | **+3.10%**（1.031×） | 一致 |
| hard-surface | 2000 | 0.448 s | 0.439 s | **+2.05%**（1.021×） | 一致 |
| multi-island | 2000 | 0.222 s | 0.218 s | **+1.83%**（1.018×） | 一致 |

默认线程（`--threads 0`，本机 32 逻辑核）：

| 任务 | baseline | PGO | 额外加速 |
|---|---:|---:|---:|
| ico6 | 1.378 s | 1.365 s | +0.95% |
| organic | 0.386 s | 0.401 s | -3.74% |
| hard-surface | 0.437 s | 0.437 s | 0.00% |
| multi-island | 0.058 s | 0.057 s | +1.75% |

结论：PGO 在单线程重计算场景带来约 2–7% 的额外净收益（长任务 ico6 最明显），但在默认多线程下被并行开销与噪声淹没（无一致收益，organic 一轮中位数回退 3.7%），且所有结果 hash 与 baseline 完全一致。训练/维护成本、三平台发版矩阵的 profile 一致性问题，以及收益幅度有限，因此 **不默认接入 `.github/workflows/release.yml`**；该工作流保持可移植的 `AR_SIMD_ARCH=OFF` 标准 Release，PGO 作为本地/实验性构建开关使用（`AR_PGO_MODE` 与脚本已就绪，可按需在 Release job 中显式开启）。

## Unix 编译器验证

- **GCC**：在 WSL2 Ubuntu 26.04（GCC 15.2.0，CMake 3.31.6，TBB 由 `thirdparty/tbb` 构建）执行完整 `GENERATE → 训练 → USE` 闭环成功：训练产生 111 个 `.gcda`，USE 编译命令行包含 `-fprofile-use=<profile-dir>` 与 `-fprofile-correction`，产物可启动（`autoremesher --version`）。Windows 构建产物与 WSL 构建产物互相隔离在各自 worktree build 目录。
- **Clang/AppleClang**：本机没有 clang / llvm-profdata，CMake 分支与 `llvm-profdata merge` 流程按上述参数实现，**未在本机实测**；在有 LLVM 工具链的平台可按同一脚本运行（可用 `--llvm-profdata` 指定工具）。

## 对 PGO 产物的门禁验证（MSVC）

```bat
python tools\eqcheck.py build\pgo\dist\autoremesher.exe --check
python tools\gates\run.py --profile ci --runner binary --bin build\pgo\dist\autoremesher.exe --strict
```

结果：`eqcheck: PASS (362 tolerated addition(s))`（exit 0）；binary CI 门禁 12 pass / 0 fail / 0 skip（含 `smoke`、`contract`、`glb-quads`、`glb-weld`、`dirty-cleanup`、`genus-plug`、`qex-consistency`、`pcg-determinism`、`bench-build`、`anchors`、`asset-preservation`、`engineering-pareto`；本地按门禁默认路径提供 `build/tbb/install` 后 `bench-build` 通过）。
