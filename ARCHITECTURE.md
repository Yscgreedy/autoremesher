# AutoRemesher 架构（现状）

> 版本：**v3.2**｜描述对象：当前 `master` 工作树｜参见 [`docs/features.md`](docs/features.md) 获取面向功能维度的全景说明
> 本文只描述**架构边界与当前事实**。审计方法与矩阵证据见 [`audit/README.md`](audit/README.md)；历史审计快照已于 2026-12 清理。
> 引用以符号名为主，行号只作辅助。

---

## 0. 系统概览

### 0.1 是什么

AutoRemesher 是一个 **C++20 四边形重网格化引擎**，对外有三层：

| 层 | 载体 | 职责 |
|---|---|---|
| 核心库 | `src/core/`，9 个模块 | 网格分析、预算、升采样、引导场、参数化、提取、UV/烘焙、蒙皮、对称、报告数据 |
| 命令行 | `src/cli/`，33 个 `.cpp` | argv → 统一配置入口 → OBJ/glTF 多 Mesh、LOD 链、PBR 烘焙、JSON-lines / report |
| GUI | `gui/`，Go | 浏览器 UI；**不链接 C++**，通过子进程驱动 CLI |

不包含：Qt、内置渲染器、插件 ABI、跨平台 GUI 框架。C++ 侧只依赖标准库、Eigen、TBB、meshoptimizer、isotropicremesher。

### 0.2 边界与接口

```
gui/autoremesher-gui (Go)                                autoremesher (C++ CLI)
  浏览器 ⇄ HTTP/SSE  │  argv ────────────────────────────▶  解析 → 重网格 → 写盘
                     │  ◀──────────────────────────────── stdout JSON-lines
                     │  ◄──────────────────────────────── 产物文件（<out>.obj，写 .tmp 后 rename）
                     │  ◄──────────────────────────────── 退出码
                     │  ◄──────────────────────────────── --version 首行
```

| # | 接口 | 方向 | 载体 | 检查者 |
|---|---|---|---|---|
| I1 | argv | GUI → CLI | `job.Args()` 按 37 行 knobs 表（36 个 flag + `inputId`）编码 | `params_test.go`（存在性/类型/默认值/极性）；不检查真实二进制 |
| I2 | 事件流 | CLI → GUI | stdout 每行一个 JSON | 协议测试 + 真实 CLI 录制夹具 |
| I3 | 产物 | CLI → GUI | `writeObj` 先写 `.tmp` 再 rename；GUI 清理边车 | 一条取消清理测试 |
| I4 | 退出码 | CLI → GUI | `main.cpp` 返回 | GUI 只在失败文案里用它；终态由 `cancelled` 与 `result` 决定 |
| I5 | `--version` | CLI → GUI | `discover.go` 解析首行 | 只显示，无最低版本门槛 |

**GUI/CLI 的进程边界是整个仓库唯一达到 L4 的分离**：两种语言、两个进程、零共享地址空间。env 继承是这条边界上唯一的配置泄漏（§3.1）。

### 0.3 一次运行的形状

```
parseArgs
  → loadObj / analyzeInput          输入计数、单位提示、闭合性、壳体、组
  → 预算准备（voxel / target / calibration）
  → 每岛参数化 + cover 预算环
  → 特征场 / 引导场
  → QuadExtractor（QEx 或 legacy）→ 孔洞 / patch / 收尾
  → 对称 / twist / UV / 指标
  → 写 OBJ/GLB + JSON report / warnings
```

阶段之间通过一个 `AutoRemesher` 对象与 `ExtractionOptions` 等值对象传递，不是通过显式 stage 接口。这决定了运行期的耦合形状（§3.2）。

### 0.4 关键数字

| 量 | 值 |
|---|---|
| 模块 | **9**：`base < contract < geom < numeric < field < cover < param < extract < pipeline` |
| 源文件 | **195**（`src/core` 132 + `src/cli` 63）；**102 个 `.cpp` 全部在 CMake 中登记**（core 68 + cli 34） |
| 公共转发头 | **35** 个，35/35 相对形式 |
| CLI | **125** flag（`--help` 列 36 个核心、`--help-all` 列全量；77 个 `pushedToCore` / 72 个 `effective_params` 回显键）/ 34 个 `.cpp` |
| 设计矩阵 | 14 FR × 16 DP，**94** 个填充格（X71 / D6 / C17） |
| 门 | manifest **29** 道（CI 22，其余 7 道 local-only；以 `tools/gates/manifest.json` 为准） |

### 0.5 代码地图

```text
src/core/
  base/       值类型、日志、进度、PositionKey
  contract/   BudgetCalibration、TopologyStats、ExtractionOptions
  geom/       SurfaceMesh、Subdivision、MeshMetrics、TopologyStats 实现、Deviation、MeshSeparator
  numeric/    ConstrainedLeastSquares、MixedIntegerLeastSquares
  field/      FrameField、MotionGuidance、SingularitySimplifier
  cover/      QuadParameterizer（预算环）
  param/      Parameterizer、SkinTransfer（含 SkinTransferIndex）、TextureBaker、TangentSpace、UvUnwrap、UvTransfer、UvCharts
  extract/    QuadExtractor（13 TU）、QExExtractor（qexextractor）、QuadCreaseSmoother
  pipeline/   AutoRemesher（含 SharedPreprocessContext）、CandidateSelector、IsotropicRemesher、MeshSymmetry
src/cli/      main、cli_args(+_parse_groups)、cli_configure、cli_spec、cli_run_stages、cli_result_emit、
              cli_mesh_io、cli_mesh_weld、cli_gltf_*（scene/export/accessor/attributes/compress/lod/
              textures/weld）、cli_glb_pipeline、cli_bake_*（extra/geom/pbr_ext/write）、cli_multi_mesh、
              cli_image_io、cli_json、cli_health、cli_report、cli_skin、cli_uv_report、cli_collision、
              cli_diagnostic、cli_check_only、cli_process_metrics
include/AutoRemesher/   35 个公共转发头（无扩展名）
gui/          Go：cmd/、internal/job、internal/server、web/
```

---

## 1. 构建与分层

### 1.1 目标图

```
autoremesher (EXE, 33 CLI TU)
  └─ autoremesher_core (INTERFACE; include/src/TBB, 3 macros, /bigobj /utf-8, Release /LTCG)
       ├─ ar_core_pipeline  → param, field, extract, geom, numeric, contract, base
       ├─ ar_core_extract   → geom, contract, base
       ├─ ar_core_param     → cover, field, geom, numeric, contract, base
       ├─ ar_core_cover     → geom, numeric, contract, base
       ├─ ar_core_field     → geom, numeric, base
       ├─ ar_core_geom      → contract, base
       ├─ ar_core_numeric   → base
       ├─ ar_core_base
       ├─ autoremesher_thirdparty (isotropicremesher 3 + meshoptimizer 4)
       └─ ar_tbb (IMPORTED STATIC)
```

| target | 类型 | 源 | 对外 |
|---|---|---|---|
| `ar_core_{base,geom,numeric,field,cover,param,extract,pipeline}` | 8 × STATIC | 68 个模块 TU（2/0/16/3/3/2/13/17/12） | include/defs/第三方 **PRIVATE**；层间 PUBLIC link；模块视图只含允许的下层（注：`pipeline` 已不再直接 include `cover` 头） |
| `autoremesher_thirdparty` | STATIC | isotropicremesher 3 + meshoptimizer 4 | PRIVATE 到各模块 |
| `autoremesher_core` | INTERFACE | 无（聚合 8 模块 + thirdparty + TBB） | include、src、TBB、3 个宏、`/bigobj /utf-8`、Release `/LTCG` |
| `autoremesher` | EXE | 33 个 CLI TU | `PRIVATE autoremesher_core` |
| `ar_tbb` | IMPORTED STATIC | `build/tbb/tbb_static.lib` | 最终链接一次 |

拆分现在同时给出两件事：

- **链接粒度**：改一层只重编/重归档一层，链接图可核对。
- **编译边界**：每个模块 target 编译时 include 的是 `build/views/<module>/core/`，其中只链接该模块允许的下层目录（外加自己）；`src` 不在模块的 include 路径上。越层 include 因此是编译错误，不再只靠 R2 文本扫描。`autoremesher_core` 仍把 `src` 暴露给 CLI——程序层是显式例外。

### 1.2 层序与规则

`tools/check_boundaries.py` 是唯一强制者。层序常量：

```
base < contract < geom < numeric < field < cover < param < extract < pipeline
cli（程序，不是层；恒在最顶层）
```

| 规则 | 内容 | 实现 |
|---|---|---|
| R1 | core/cli 不得 include Qt | 文本扫描 |
| R2 | 不得向上 include | `<AutoRemesher/X>` 经转发头解析；`<core/...>` 直接判层；`src/cli` 显式豁免（程序可看全部模块） |
| R3 | 不得用相对路径；只允许标准头、白名单第三方头、两种项目形式 | 文本扫描 |
| R4 | 库侧输出调用按模块设棘轮 | `boundary_baseline.json` |
| R5 | 不得 include UI 目录 | 文本扫描 |
| R6 | `src/core` 下只能是已知模块（含 `contract`） | 目录扫描 |
| R7 | `PositionKey` 不得用 32 位 `long` 存量化键 | 文本扫描 |
| R8 | 模块文件 ≤ 1500 行；覆盖 `src/core` 与 `src/cli` | 当前最大 `cli/cli_mesh_io.cpp` **1385/1500**（`extract/qexextractor.cpp` 1382、`extract/quadextractor_finalize.cpp` 1324 紧随其后；最大文件与余量以 `python3 tools/check_boundaries.py .` 输出为准；`pipeline/autoremesher.cpp` 已拆出 `autoremesher_merge/_state/_post.cpp`，`cover/quadparameterizer.cpp` 已拆出 `quadparameterizer_solve.cpp`，`param/uvcharts_pack.cpp` 已拆出 `uvcharts_pack_repair/_stages.cpp`，`cli/cli_report.cpp` 已拆出 `cli_health.cpp`） |
| R9 | 公共转发头恰好一条 include、目标存在、相对形式 | 35/35 通过 |
| R10 | `src/**/*.cpp` 必须出现在某个 CMake 源列表 | 102/102，0 ghost |

R9 守转发层自身，R10 守幽灵源：`cli_spec.cpp` 曾不在任何 target 里，两者现在都会红。

### 1.3 公共接口

`include/AutoRemesher/` 是 35 个**无扩展名**转发头，每个只有一行：

```cpp
#include "../../src/core/<module>/<header>.h"
```

它们的作用是给公共 API 一个稳定拼写，同时让实现头可以在 `src/core` 内搬家。代价是每次公共 include 多一次文件打开（全仓 34 个别名被使用 277 次）。

核心公共类型：

| 头 | 内容 | 备注 |
|---|---|---|
| `AutoRemesher` | `class AutoRemesher`、结果结构、`HoleStats`/`AspectStats`/`DiagnosticsStats` 等 | 聚合头；直接 include 11 个项目头（真实闭包 13 个），0 个 `<core/...>` |
| `BudgetCalibration` | 预算标定值对象 | contract 层 |
| `TopologyStats` | 拓扑/报告 schema | contract 层 |
| `ExtractionOptions` | 提取器配置值对象 | contract 层；公共类里只前向声明 |
| `Vector2/Vector3/Double/...` | 值类型 | base 层 |

消费者实测：`-Iinclude` 即可编译 `<AutoRemesher/AutoRemesher>`，不再需要 `-D_USE_MATH_DEFINES`（`base/radians.h` 与 `base/vector3.h` 已改用常量 `kPi`）；**不需要** `-Isrc`、Eigen、TBB、meshopt、iso，也不需要 `NOMINMAX`/TBB 宏。

### 1.4 安装与消费

`cmake --install` 安装两半：编译面与链接面。

| 内容 | 位置 |
|---|---|
| 35 个公共别名 | `include/AutoRemesher/` |
| 真实头（**0 个 `.cpp`**） | `src/core/**/*.h`，保持 `<prefix>/src/core/...` 相对布局（别名里的 `../../src/core/...` 要在 prefix 内解析） |
| 8 个模块库 + thirdparty | `lib/ar_core_*.lib`、`lib/autoremesher_thirdparty.lib` |
| bundled TBB 归档与第三方头 | `lib/tbb_static.lib`、`include/vendor/{tbb,isotropicremesher,meshoptimizer}/` |
| 包配置 | `lib/cmake/AutoRemesher/{AutoRemesherConfig,AutoRemesherTargets}.cmake` |

`AutoRemesherConfig.cmake` 定义：

| target | 用途 |
|---|---|
| `AutoRemesher::core` | 默认链接面：8 个模块 + thirdparty + `ar_tbb`，并带公共 include/宏/`/LTCG` |
| `AutoRemesher::headers` | 只编译：两个 include 根（无需 `_USE_MATH_DEFINES`） |
| `AutoRemesher::{base,geom,numeric,field,cover,param,extract,pipeline,thirdparty}` | 细粒度链接（尺寸敏感的 consumer 可只取需要的层） |

TBB 在 config 里以 imported `ar_tbb` 落地：优先 `<prefix>/lib/*tbb*.lib`，否则 `find_package(TBB)`。

仓库外实测（`build/d2b-consumer`，只给安装前缀）：

```cmake
find_package(AutoRemesher REQUIRED CONFIG)
target_link_libraries(consumer PRIVATE AutoRemesher::core)
```

`consumer.exe` 用 8 顶点立方体跑 `remesh()` → `quads=39 vertices=41`。`AutoRemesher::headers` 只给 `-Iinclude` 编译面；`<AutoRemesher/QuadExtractor>` 需要的 isotropic 头由 `include/vendor/isotropicremesher` 提供。Eigen 不进安装面：公共头不 include 它，核心库已编译成归档。

### 1.5 编译面现状

| 量 | 值 |
|---|---|
| 改 `base/vector3.h` 的重编 TU | **93/102 = 91.2%**（历史 40 TU 基线 MinGW `-O3` 实测 19.3 s） |
| `base/double.h` 的闭包放大 | 93 TU / 3 直接 = **31.0×** |
| `contract/extractionoptions.h` | 18 TU / 3 直接 = **6.0×**（已是 contract 类型，不再是反转） |
| 公共入口 | 24 个直接 include / 38 个真实闭包 |
| LTCG | 8 个模块 lib 都是 `/GL`，最终 exe `/LTCG`；链接仍全量 |
| 越层 include | **编译失败**：模块视图不含上层目录。probe 在 `geo` 的 include 集里 include `<core/pipeline/...>` → C1083；同集 include `<core/base/...>` 正常 |

没有 PCH、unity build、ccache；CMake 已提供 `AR_ENABLE_CCACHE`（自动探测 sccache/ccache）、`AR_ENABLE_LTCG` / `AR_ENABLE_LTO`（默认 Release 开，Windows 使用 `/GL`+`/LTCG`，Clang 使用 `-flto=thin`，GCC 通过 `CheckIPOSupported` 启用 IPO 并保留 `-ffat-lto-objects`，GCC/Clang 同时启用安全浮点 `-fno-math-errno -ffp-contract=fast`）、`AR_SIMD_ARCH`（`OFF`/`AVX2`/`NATIVE`，默认 `OFF` 保持可移植基线；MSVC 下开启 `AVX2`/`NATIVE` 时自动切至 `/fp:precise` 以保证多线程确定性与 `eqcheck`）、`AR_STRICT_FP`（默认 `OFF`，出厂构建保持 `/fp:fast`；`ON` 时 MSVC 切 `/fp:precise`、GCC/Clang 切 `-ffp-contract=off`，且**对所有构建配置生效**（Debug/RelWithDebInfo 的测量构建同样是严格口径，只有出厂的 `/fp:fast` 与 `/O2` 一类优化开关仍仅在 Release），只用于跨构建 A/B 测量，配置期会打印实际生效的 FP 口径，见 `tools/gates/README.md` 的「Cross-build measurement protocol」）与 `AR_ALLOCATOR`（`mimalloc`/`tbbmalloc`/`system`，默认 `mimalloc`，仅链接至可执行目标 `autoremesher` 与 `arbench` 而不侵入 `AutoRemesher::core`）选项。头文件变更的传播仍是这个仓库的主要编译成本；拆 target 只摊薄了重编译，不改变全量 Release LTCG 链接。

### 1.6 构建

```powershell
cmake -S . -B build/cli -DCMAKE_BUILD_TYPE=Release
cmake --build build/cli --config Release --parallel
# -> build/cli/dist/autoremesher.exe
```

`core_sources.cmake` 由 `tools/gen_sources.py` 生成；CLI 的 33 个 TU 手写在 `CMakeLists.txt`，由 R10 保证没有漏登记。

---

## 2. 代码结构

### 2.1 模块职责

| 模块 | 头 | TU | 职责 | 直接依赖 |
|---|---:|---:|---|---|
| `base` | 9 | 2 | Vector2/3、Double、Radians、Progress、PositionKey、logging、environment | — |
| `contract` | 4 | 0 | BudgetCalibration/BudgetSummary、TopologyStats、ExtractionOptions | base（TopologyStats 用 Vector3） |
| `geom` | 15 | 16 | SurfaceMesh、Subdivision、TangentSpace、MeshMetrics（+`seams`）、TopologyStats 实现、Deviation、MeshSeparator、MeshCleanup、TunnelPlug、DiagnosticHeatmap、CollisionProxy、SubdLimit | base, contract |
| `numeric` | 4 | 3 | 最小二乘（稠密/稀疏/混合整数）、法方程后端 | base |
| `field` | 3 | 3 | FrameField、MotionGuidance、SingularitySimplifier | base, contract, geom, numeric |
| `cover` | 2 | 2 | QuadParameterizer（预算环 + `quadparameterizer_solve`） | base, contract, geom, numeric |
| `param` | 11 | 13 | Parameterizer、SkinTransfer、TextureBaker、UvUnwrap、UvTransfer、UvCharts | base, contract, cover, field, geom, numeric |
| `extract` | 8 | 17 | QuadExtractor（13 TU）、QExExtractor、QuadCreaseSmoother | base, contract, geom |
| `pipeline` | 8 | 12 | AutoRemesher（10 TU，含 `autoremesher_impl.h` PIMPL）、CandidateSelector、IsotropicRemesher、MeshSymmetry | base, contract, extract, field, geom, param |
| `cli` | 29 | 34 | 参数（`cli_options.h`）、IO（`cli_mesh_io.h`）、报告（`cli_report.h`）、glTF/多 Mesh/LOD、PBR 烘焙、蒙皮、健康检查、碰撞/诊断侧车 | base, contract, geom, numeric, param, pipeline（程序层） |

### 2.2 契约层

`src/core/contract/` 是 header-only，只有三个值对象：

| 类型 | 内容 | 使用者 | 为什么独立 |
|---|---|---|---|
| `BudgetCalibration` / `BudgetSummary` | 预算标定的输入/输出与证据字段 | cover、param、pipeline | 以前在 cover，导致 param/pipeline 依赖 cover 的类型；现在 owner 与功能方向一致 |
| `TopologyStats` | 拓扑/报告 schema（含 genus/handles） | geom 的实现、pipeline 的公共头 | 报告 schema 不属于几何实现；放在 contract 后公共头只经别名暴露 |
| `ExtractionOptions` | 提取器的一次性配置 | extract、pipeline | pipeline 只做前向声明；定义在 .cpp 取，避免公共头拉进提取器实现 |

规则：contract 只能依赖 base。`topologystats.h` 通过 `<AutoRemesher/Vector3>`（base）取类型；另外两个不依赖任何项目头。R2 实测 0 向上边。

### 2.3 公共 API

`AutoRemesher` 是唯一的公共入口类：

| 量 | 值 |
|---|---|
| 头文件 | `pipeline/autoremesher.h`，**523 行**（PIMPL 瘦身） |
| 数据成员 | 仅 `std::unique_ptr<Impl> m_impl`（原 118 个 `m_*` 收敛至 `autoremesher_impl.h` 的 5 个分组结构：`InputData`/`CoreConfig`/`PostProcessConfig`/`RuntimeState`/`ResultData`） |
| 公共方法 | 71 个 `set*` + 访问器/执行入口（构造/析构/移动/转发实现在 `autoremesher_state.cpp`） |
| 私有方法 | 18+ 个，含 `remesh()` 内部阶段、`mergeIslandOutputs`、`buildPhaseReport` 等 |
| 生命周期 | 构造 → 一系列 setter → `remesh()` → `finalizePostProcess()` |
| PIMPL | **有**（`std::unique_ptr<Impl> m_impl`，禁止拷贝、支持移动） |

公共方法里稳定配置面是 `set*` 系列，访问器多为报告/测试用的窄接口。新增一个 flag 仍要跨 CLI 表、解析、核心 setter、报告回显与 extractor options 多处修改（§4.3 的“参数面”）。

### 2.4 多 TU 对象

模块内的大类被拆成多个 TU，但拆的是**函数**，不是**状态**：

| 对象 | TU | 共享状态 | 约束 |
|---|---:|---|---|
| `AutoRemesher` | 10（主 + budget、fingerprint、internal、merge、post、prepare、skin、stages、state） | 通过 `AutoRemesher::Impl` 的 5 个分组结构共享状态 | 阶段顺序由调用点保证；`finalizePostProcess` 用指纹做幂等 |
| `QuadExtractor` | 13（主 + collapses/connections/finalize/holes/internal/merges/optimize/patterns/quadopt/requadloop/requadsolve/surface） | 状态收在 `quadextractor_impl.h` 的 `Impl`（`input`/`output`/`graph`/`proj`/`ctrl` + `RequadState`）里，13 个 TU 共读共写同一 `Impl` | `extract()` 单次；第二次直接返回 false 并写日志 |
| CLI | 33 | `Options` + `ProgressSink` + `g_interrupted` | 共享 `cli_internal.h`（fan-in 15） |

`quadextractor_internal.h` 与 `cli_internal.h` 的 fan-in 都是 15（前者含 `quadcreasesmoother.h` 与 `quadextractor_impl.h` 两个对外/半对外头），是全仓最高。跨模块泄漏为 0，但“internal”不是编译器强制的私有。

### 2.5 两个提取器

| 路径 | 规模 | 切换 | 一致性 |
|---|---|---|---|
| `QExExtractor` | 1382 行 | 默认 | `qex_consistency` 锁 bands：闭合/流形/genus、quad ≥0.95、面数 0.75–1.35×target、两路差 ≤25%、包围盒 5% |
| legacy `QuadExtractor` | 13 TU 合计 8715 行 | `AR_LEGACY_EXTRACT=1` | 回退路径与 legacy **逐字节相同**（门断言）；常规两路不承诺坐标相等 |

两条路径的产物本就不承诺字节相等；门锁的是“同一张网格该怎么判”，不是“同一次输出”。这也是为什么不能简单合并两个实现。

### 2.6 依赖形状

| 量 | 值 |
|---|---|
| 文件级项目边 | **586**（扫描 1734 条 include，R2 向上违例 0） |
| 文件级环 | **0** |
| 最大项目深度 | **14 个文件**（`src/cli/main.cpp` → `cli_internal.h` → … → `base`） |
| 模块对 | **43**（含各模块自环；其中 9 个其他模块直接依赖 base）（`cli` 是唯一看到六个下层模块的程序层；`pipeline` 不直接 include `cover`） |
| `base` 文件级入边 | **141** |
| 被 ≥2 模块 include 的头 | **41**（其中 4 个在 `contract`） |
| 单 TU 最大闭包 | **42/195 = 21.5%**（含自身，`cli/cli_run_stages.cpp`；core 最大 `pipeline/autoremesher_post.cpp` **30/195**） |
| TU 闭包中位数 | **15/195 = 7.7%**（含自身） |
| 公共别名使用 | **34** 个别名（共 35 个转发头）/ **277** 次 |

依赖图是 DAG，且很浅；真正的成本是**宽度**：`base/vector3.h` 与 `base/double.h` 各被 **93/102（91.2%）** 个 TU 传递包含，改一行仍要重编九成 TU。alias 层每次多一跳，静态最长包含链达 14 个文件。

---

## 3. 运行期

### 3.1 进程边界

GUI 用 `exec.CommandContext` 启动 CLI，读 stdout JSON-lines、stderr 文本、退出码；超时/取消走 `killTree`（Windows `taskkill /T /F`）。Go 侧只有 5 个包：

```
cmd/autoremesher-gui → internal/job, internal/server
internal/server      → internal/job
```

无 cgo、无 C++ 符号导入。`envSnapshot()` 默认调用 `stripAutoRemesherEnv(os.Environ())` 剥离宿主机 `AR_*` 与 `AUTO_REMESH_*` 环境变量，避免开发者 shell 环境静默改变 GUI 按钮的几何产物。

### 3.2 阶段与状态

`remesh()` 在一个 `AutoRemesher` 对象上按顺序跑：

| 阶段 | 主要载体 | 产物/状态 |
|---|---|---|
| 输入分析 | `analyzeInput`、`TopologyStats` | `m_inputStats`、边界/壳体/退化计数 |
| 预算准备 | `BudgetCalibration`、cover 预算环 | `m_budgetSummary`、voxel/target |
| 场 | `framefield`、`motionguidance` | 边长/方向场 |
| 参数化 + 提取 | `Parameterizer`、`QuadExtractor` | 每岛四边形/UV/统计 |
| 孔洞/收尾 | `fixHoles`、`weldPatches`、`finalize` | `HoleStats`、`PatchStats`、最终面表 |
| 后处理 | `meshsymmetry`、twist、UV、指标 | 镜像/UV/质量统计 |

阶段间通过成员隐式传值。几个高风险例子：`m_voxelSize` 为 0 会让相对焊接步长静默退回 1e-5；`m_inputStats` 陈旧会让“闭合输入补洞”判断失效；`m_postProcessAppliedFingerprint`（`autoremesher_fingerprint.cpp`）逐项混合 `postConfig` 里的全部设置（含蒙皮迁移、材质拆 UV 打包、UV 边距/烘焙分辨率/松弛迭代、`pre-mirror` 状态，以及按需混合的 `max-bone-influences` 与 `subd-limit-fit` 三项），但后续若新增后处理 knob 仍需同步入指纹，否则会静默复用旧结果。

### 3.3 线程与确定性

- TBB 并行：岛级 `parallel_for`（建上下文、参数化+提取）、几何内层（field/cover/extract/metrics）。
- 进度回调从多个 worker 线程调用；`progress.h` 明说 handler 必须线程安全。`updateProgress` 用 `progressMutex` 串行化计算进度后**先释放锁再调用 handler**，消除宿主回调再入死锁风险。
- 实测：`smoke_cli.py` 已在闭合球体与开放壳体双夹具上验证 `--threads 1` 与 `--threads 4` 产物逐字节相同（此前亦在 `two_shells.obj` 验证 `--threads 1/2/4/8` 逐字节相同）。这仍只覆盖所测夹具，不自动等价于所有任意输入。
- 该口径现由 `pcg-determinism` 门禁（`tools/gates/pcg_determinism_gate.py`，§3.4「求解路径」）对拍：直解 `--threads 1` vs `--threads 8`、PCG `--threads 1` vs `--threads 8` 在产品路径上均逐字节相同；**跨求解路径只承诺容差内一致**，见下节。
- `--threads > 0` 在 `main.cpp` 建 `task_scheduler_init`/`global_control`；库本身不管线程数，嵌入方要自己配。

### 3.4 全局状态与配置

| 状态 | 位置 | 语义 |
|---|---|---|
| `Log::sink()/level()` | `base/logging.h` 函数内 static | 进程级；已改 `std::atomic`；未装 sink 时缓存最近 16 行，超出丢弃 |
| `PositionKey::m_tolerance` | `base/positionkey.h` `thread_local` | 默认 1e-5；`QuadExtractor::extract()` 每岛设置；只在 extract 栈内有调用者 |
| `static thread_local` scratch | `quadcreasesmoother.cpp`、`quadextractor_surface.cpp` | 每次 `clear()` 复用容量；线程亲和，良性 |
| `verifyCharges` | `singularitysimplifier.cpp` | `static const bool = environmentPresent(...)`，首次调用定型 |
| env 读取记录 | `base/environment.h` | 进程级 map + mutex；首次读取记名/值/是否存在，report 的 `runConfig.env` 由此生成 |
| TBB 调度器 | CLI `main.cpp` | 库不持有；嵌入方负责 |
| `g_interrupted` | CLI `cli_report.cpp` | `atomic<bool>`；所有 run 都装 handler 消费它 |

环境变量：**23 个登记变量**，唯一声明表是 `base/environment.h` 的 `AUTOREMESHER_ENVIRONMENT_VARIABLES`（enum、类型、默认值、说明、`testOnly` 一处维护），调用点统一经 `EnvironmentVariable` / `getEnvironment()` 读取并进入 `runConfig.env`。其中影响几何/求解/烘焙行为的主要有 `AR_LEGACY_EXTRACT`、`AR_LEGACY_SNAP`、`AR_LEGACY_UV`、`AR_REDUCED_MASKED_SOLVE`、`AR_FIXED_MASKED_SOLVE`、`AR_BAKE_TEXEL_BUDGET`、`AR_PARDISO_MIN_SIZE`、`MKL_NUM_THREADS`、`AR_SOLVER_PCG_THRESHOLD` / `AR_SOLVER_PCG_ALWAYS`（及只调数值的 `AR_SOLVER_PCG_TOLERANCE`、`AR_SOLVER_PCG_ITERATIONS`），其余为诊断/日志开关（`AUTO_REMESH_PROFILE` 被读 5 处）；此外 `emitWarning` 当前共定义 **48 个**唯一告警码（含 D1–D3 补齐的 `uv_planar_fallback`、`island_target_floored`、`budget_efficiency_clamped`）。

稀疏法方程的求解路径（`numeric/constrainedleastsquares.cpp`）按规模自动选择：法方程非零元 ≥ **1,250,000**（`defaultIterativeThresholdNnz`）时走 IC-PCG（不完全 Cholesky 预条件的共轭梯度，容差 1e-10、上限 5000 次迭代），否则直解（Eigen `SimplicialLDLT`；编译了 MKL / Accelerate 时为对应 LLT）。法方程只保留下三角，非零元计数即该三角的计数；此前的 2,500,000 是上下两份合计，故阈值随口径同步折半，两个口径下的实际切换点相同。要点：

- **阈值的依据是实测**：到 60000 目标档为止最大的系统是 curl 修正（ico6：全对称计 2,391,760 非零元，下三角计约 1.2M），该档 PCG 比直解慢 1.5–6.6×；150000 目标档的系统下三角计在 1.25M–4.6M 之间，直解的 L 因子是矩阵的 9–13 倍并决定峰值。阈值落在两档之间，**阈值以下的一切（含全部 CI 夹具与 eqcheck 基线）逐位不变**。
- **判定先于 PARDISO 最小规模**：`AR_PARDISO_MIN_SIZE` 只在未走迭代路径时才有意义。`AR_SOLVER_PCG_THRESHOLD=<nnz>` 覆盖阈值，`-1` 或 `off` 关闭，`AR_SOLVER_PCG_ALWAYS=1` 全量启用。
- **一次迭代，之后沿用**：同一求解器对象一旦走了迭代路径就保持；`MixedIntegerLeastSquares` 把这个选择带到后续的 cover 尝试与抛光求解（`startIterative()`），否则抛光系统会因略小于阈值而退回直解，重新建出一个 L 因子。
- **热启动**：取整逐轮只多固定一批变量，上一轮的解是下一轮的近似解，迭代路径以它为初值（`Cache::previousSolution`），而不是每轮从零迭代。PCG 不收敛时仍回退直解重试一次。
- **直解路径逐位可复现，PCG 路径只在容差内收敛**：直解（`SimplicialLDLT`/厂商 LLT）是不带旋转的固定分解、装配顺序确定，同输入同参数同构建在任意 `--threads` 下逐字节相同，所以**直解产物可以作为 SHA-256 golden 基准**（`tools/eqcheck.py` 与 `anchors` 门禁正是这么用的）；PCG 在残差足够小（`AR_SOLVER_PCG_TOLERANCE`，默认 1e-10）时停止，坐标与直解相差几个 ULP（门禁夹具上实测 2.1e-09），这是设计而非缺陷，**故 PCG 产物不作为 SHA-256 golden 基准**。
- PCG 的被约束口径（`pcg-determinism` 门禁每次 CI 执行）：`v`/`vt`/`f` 计数精确相等、`f` 面拓扑表逐行精确相等、坐标绝对/相对误差 ≤ **1e-6**（组合式 `|a-b| <= 1e-6 + 1e-6*|a|`；闭合网格必然跨坐标平面，单看 `|a-b|/|a|` 会在近零分量上把 2e-9 的一致读成 2e-5，门禁日志同时打印两个数）。门禁跑三对：直解 vs `AR_SOLVER_PCG_ALWAYS=1`（同线程数）、直解 `--threads 1` vs `8`、PCG `--threads 1` vs `8`；并要求 `AR_SOLVER_PCG_TOLERANCE=1e-2` 的负例**必须 FAIL**——负例在同一夹具上是 1994 行面表不同、坐标偏移 1.99，它若通过说明对比看不见求解器，门禁自身判红。
- 比较两次输出前先看 `runConfig.solver`：`name`（编译期后端）、`pcgThreshold`（生效阈值，-1 为关闭、0 为全量）、`pcgFactorizations`（本进程走迭代路径的分解次数，0 即直解）、`threads`（**求解后端的**线程数，不是 `--threads`；后者看 `effective_params.threads`）。`AR_SOLVER_TRACE=1` 每次分解打印 `[solver] <路径> rows= nnz=`。

`runConfig.env` 记的是**首次读取那一刻**的值（未设置为 `null`）：进程中途改 env 不会重初始化。`runConfig.postProcessFingerprint` 给出后处理指纹。

### 3.5 取消与日志

信号处理器只 `store(true)`；两个 progress handler 共享 `exitIfInterrupted()`：

- 有 `--json/--progress` 的非搜索 run 用 `reportProgress`（发 progress，取消时发 abort、删 `.tmp`、`_Exit(130)`）；
- 其他 run（含 `--auto-select` 搜索实例）用 `reportCancelOnly`（只检查取消，不写正常输出）。

因此 SIGINT 在 remesh 阶段一定会被消费。`loadObj` 与 `writeObj` 已接入每 16,384 行的低开销 `g_interrupted` 检查点（写盘取消时清理 `.tmp`）；仍不可取消的窗口主要是 `--check-only` 与非 OBJ 写盘阶段。GUI 用强杀，CLI 的 abort/130 清理分支在 GUI 下不可达。

`--log-level` 接受 `quiet|normal|debug` 与 `0|1|2`；表、`--help`、contract 已同步。`--log-level 2 --version` 重建后 exit 0。

### 3.6 降级三档

| 档 | 含义 | 现有条目 |
|---|---|---|
| 已计数 + 告警 | 报告有字段，并有一条 warning | UV 双通道丢弃、被拒岛、孔洞四计数、开放边界、QEx 回退、pack 前置、材质通道、输入丢面、`--cover-attempts` 封顶、`extract()` 单次性、D1 零面积 UV 回退 planar、D2 小岛 target 0→1、D3 `clampBudgetEfficiency` 钳制 |
| 已拒绝 | 越界直接报错退出 | `--assume-yield`、`--uv-margin`、`--uv-overlap-target`、`--feature-deg` |
| 仍静默 | 降级发生但没有可归因输出 | 无已知条目（D1–D3 已全部接入 `DiagnosticsStats` 与 `emitWarning`） |

三档的分界是“能不能从 JSON 复述”。D1–D3 只在特定输入/嵌入调用下发生，不是常规路径，但仍是下一阶段要补的账。

---

## 4. 功能设计与信息量

### 4.1 功能需求

FR 只从**用户能观察到的承诺**取；判据必须是可验证的，不是目录名。

| ID | 承诺 | 判据/载体 |
|---|---|---|
| FR1 | 读得进、说得清：格式、单位、闭合性、壳体、组、预检 | `loadObj`、`cli_gltf_scene`、`analyzeInput`、`--check-only` |
| FR2 | 目标密度可控：**最终交付面数**落在请求容差内（`budget.withinTolerance` / `withinToleranceBasis="delivery"`）；报告同时给 `budgetSolve` 与 `prediction*`/`delivery*` 双侧归因 | `budgetSolve` 块、`BudgetSummary`、`prediction*/delivery*` |
| FR3 | 特征与边界保持：锐边、平滑法线、材质边界、布料缝、crease 覆盖率 | `framefield`、`motionguidance`、`quadcreasesmoother` |
| FR4 | 引导场生效：自适应密度、各向异性、逐材质/节点意图（`--intent-map`）、预蒙皮、外部密度图 | `motionguidance`、三份 kNN 映射、`autoremesher_prepare` |
| FR5 | 四边形提取与拓扑质量：四边形占比、valence、环闭合、aspect、流形性 | `extract/`、`meshmetrics`、`topologystats` |
| FR6 | 多壳体与孔洞治理：保留/焊接 patch、封盖、不误封开口、壳体数 | `_holes`、`_merges`、`_finalize` |
| FR7 | UV 生成与可烘焙：island、缝、texel-per-quad、重叠率、打包预算 | `uvunwrap` → `uvtransfer` → `uvcharts_pack` |
| FR8 | 对称：检测、平面估计、吸附（`soft-snap`）、镜像 / `pre-mirror`、最小匹配门控 | `meshsymmetry`、`autoremesher_prepare`、`cli_multi_mesh` |
| FR9 | 运行可观测性：只看 JSON 就能复述一次运行（含多 Mesh/LOD/蒙皮/烘焙与告警码） | `cli_report.cpp`、`cli_multi_mesh.cpp`、告警码 |
| FR10 | 参数契约与候选选优：契约漂移 vs 胜者与交付物不同源 | `cli_spec` 表 + `cli_configure` + 生成物、`candidateselector` |
| FR11 | glTF/GLB 资产保真：节点树、骨架、动画、材质、`AR_quads`、BIN GC、meshopt 重排 | `cli_gltf_scene`、`cli_gltf_export`、`asset_preservation_gate` |
| FR12 | 蒙皮与顶点属性迁移：4 影响归一化、材质/法线串扰门控、镜像骨骼交换、顶点色/Morph | `SkinTransfer`、`autoremesher_skin`、`cli_skin` |
| FR13 | PBR 多通道贴图烘焙与切线空间：BaseColor/Normal/ORM/Height/ID、纹素预算、`TANGENT` | `TextureBaker`、`TangentSpace`、`cli_bake_extra` |
| FR14 | 多级 LOD 链与跨档预处理复用：`--lods`、`--lod-bake`、共享岛/统计/蒙皮索引 | `cli_gltf_lod`、`cli_multi_mesh`、`SharedPreprocessContext` |

### 4.2 设计参数

| ID | 载体 | 规模 |
|---|---|---|
| DP1 | 输入 IO 与度量 | `cli_mesh_io.cpp` + `analyzeInput` + `topologystats` |
| DP2 | cover 预算求解 | `parameterizer` 的预算环 + `quadparameterizer` |
| DP3 | 特征场 | `framefield` + `quadcreasesmoother` |
| DP4 | 引导场 | `motionguidance` + `autoremesher_prepare`（含布料缝与 `--intent-map`） |
| DP5 | 提取器 | `quadextractor` 的 9 个 TU + `QExExtractor` |
| DP6 | 孔洞 / patch / 壳体 | `_holes`、`_merges`、`_finalize`（同一对象） |
| DP7 | UV | `uvunwrap`、`uvtransfer`、`uvcharts_pack` |
| DP8 | 对称 | `meshsymmetry` + 平面估计 + `preparePreMirror` / `softSnapSymmetry` |
| DP9 | 报告与指标 | `cli_report.cpp` + `meshmetrics` + `PhaseTiming` |
| DP10 | 参数契约面 | `cli_spec` 表 + `cli_configure.cpp` + 4 份生成物 + `effective_params` |
| DP11 | 标定与证据契约 | `BudgetCalibration`/`BudgetSummary`/`DiagnosticsStats`（contract） |
| DP12 | 折痕感知升采样 | `subdivision` + `autoremesher.cpp`（`--upsample-smooth`） |
| DP13 | glTF 场景与多 Mesh 管线 | `cli_gltf_scene`、`cli_gltf_export`、`cli_multi_mesh` |
| DP14 | 蒙皮与属性迁移 | `SkinTransfer`、`autoremesher_skin`、`cli_skin` |
| DP15 | PBR 烘焙与切线空间 | `TextureBaker`、`TangentSpace`、`cli_bake_extra`、`cli_gltf_textures` |
| DP16 | 多级 LOD 与预处理复用 | `cli_gltf_lod`、`SharedPreprocessContext`、`SkinTransferIndex` |

DP5 名下有两条实现（QEx / legacy），同一职责，不承诺字节相等；门锁的是判定 bands（§2.5）。

**参数与模式（#230）**：`--preset` 单独选出一个显式的 `FeaturePolicy`（`contract/featurepolicy.h`，`Organic` / `HardSurface`），算一次后经各层 options / settings 结构传到所有消费者；`--sharp-edge`、`--feature-deg` 等数值只作为几何判据或候选筛选阈值，不充当模式标识。规则：阈值只作候选/几何筛选，不作模式标识；需要模式分支时使用显式字段并在结构体中转发，不新增 `<= 某预设阈值` 或 `preset == "..."` 的分叉。

### 4.3 设计矩阵

符号：

| 符号 | 名称 | 判据 |
|---|---|---|
| `X` | 实现耦合 | 改 DP 的实现，FR 的产物会变 |
| `D` | 定义性耦合 | 产物不变，判据/公式变，结论变 |
| `C` | 契约回显 | 产物与判定不变，可核对性变 |
| `·` | 无依赖 | 以上都不成立 |

收录规则：只记“不改代码就能触发的路径”（旗标、输入类别、默认值）。一格多命中取 `X` > `D` > `C`。
独立性检验只跑 `X`+`C`：`D` 回答“承诺由谁定义”，不是“改哪里会坏”。

|  | DP1 输入 | DP2 cover | DP3 特征场 | DP4 引导场 | DP5 提取 | DP6 孔洞 | DP7 UV | DP8 对称 | DP9 报告 | DP10 契约 | DP11 标定 | DP12 升采样 | DP13 glTF/多Mesh | DP14 蒙皮迁移 | DP15 烘焙/切线 | DP16 LOD/复用 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| **FR1** | X | · | · | · | · | · | · | · | · | · | · | · | X | · | · | · |
| **FR2** | · | X | · | · | X | X | · | X | D | · | X | · | · | · | · | · |
| **FR3** | · | · | X | X | X | · | · | · | D | · | · | X | · | · | · | · |
| **FR4** | X | X | · | X | · | · | · | X | D | · | · | X | X | · | · | · |
| **FR5** | X | X | X | X | X | X | · | X | D | · | · | X | · | · | · | · |
| **FR6** | X | · | · | · | X | X | · | · | D | · | · | · | · | · | · | X |
| **FR7** | · | · | · | · | X | X | X | · | D | · | · | · | · | · | · | · |
| **FR8** | X | · | · | · | X | · | · | X | · | · | · | · | X | · | · | · |
| **FR9** | C | · | · | · | C | C | C | C | X | C | C | C | C | C | C | C |
| **FR10** | X | X | · | · | X | X | · | C | X | X | X | X | C | C | C | C |
| **FR11** | X | · | · | · | X | · | X | · | · | · | · | · | X | X | X | · |
| **FR12** | X | · | · | · | X | · | · | X | · | · | · | · | X | X | · | X |
| **FR13** | X | · | · | · | X | · | X | · | · | · | · | · | X | · | X | · |
| **FR14** | X | X | · | · | X | · | X | · | · | · | X | · | X | X | X | X |
| **X 列和** | **10** | **5** | **2** | **3** | **11** | **5** | **4** | **5** | **2** | **1** | **3** | **4** | **7** | **3** | **3** | **3** |
| **D 列和** | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | **6** | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| **C 列和** | 1 | 0 | 0 | 0 | 1 | 1 | 1 | **2** | 0 | 1 | 1 | 1 | **2** | **2** | **2** | **2** |

94 格：X 71、D 6、C 17，密度 42.0%（94/224）。最大列是 DP5（11 格 X），其次是 DP1（10 格 X）与 DP13（7 格 X）：输入决定“看到什么”，提取器决定“留下什么”，glTF/多 Mesh 管线串联资产进出。最窄是 DP10（1 格 X）。

`D` 现覆盖 DP9 下的全部 6 个已核实定义耦合（FR2 `withinTolerance`/0.05、FR3 折痕覆盖率、FR4 `edgeFlow*`、FR5 `quality`、FR6 `shell_split`、FR7 `uvLayoutBakeable`）；FR6×DP1 依 `X > D > C` 保留 `X`，FR8 的对称度定义位于 DP8（`meshsymmetry.cpp`）。`C` 集中在 FR9（报告对各阶段的回显）与 FR10（CLI 契约层与多 Mesh/蒙皮/烘焙/LOD 参数表）。

### 4.4 独立性

| 判据 | 结果 |
|---|---|
| 实现图是否有环 | 否（文件级 0 SCC） |
| 设计矩阵能否前缀三角化 | 否：**0/14**（XC 读法）/ **1/14**（仅 X） |
| 叶子消去（唯一 owner） | 否：**0/14**（XC 读法）/ **2/14**（仅 X） |
| 结论 | **coupled** |

独立重导（12 FR × 12 DP，68 个有证据的格）给出同一结论：XC 读法前缀 **0/12**，XD 读法 **4/12**（能排的 4 行全是元层：报告→契约→输入→归因），叶子消去 0–1/12。两套划分的 FR 名字不同、格子数不同，但都判 coupled；重跑方法见 [`audit/README.md`](audit/README.md) 第 2 节。

“实现无环”与“设计解耦”是两件事：矩阵不可三角化不是 include 环，而是预算、质量、可观测性都是聚合承诺，一个 FR 由 1–8 个阶段共同交付。

### 4.5 信息量

N = 仍然隐式、没被告知就会违反的独立前置条件数；I = N·log2(1/q)。

| 来源 | N | I@q=0.95 |
|---|---:|---:|
| AD 重导的 12 条 FR（含 2 条元层） | 44 | 3.26 bit |
| 缺失的 FR0「作为库被嵌入」 | 4 | 0.29 bit |
| 合计 | **48** | **3.55 bit** |

FR0 的 4 条是：单二进制/全量链接、进程级 Log 单例、4 个几何 env（现已由 `runConfig.env` 复述，但仍需被告知才不违反）、单对象两阶段/单次提取。S1（公共头要 `-Isrc`）、S2（Eigen）、S4（install 不装头）、S9（幽灵源）以及 `_USE_MATH_DEFINES` 宏依赖已修掉。

FR2 主判据已统一为最终交付面数（`withinToleranceBasis: "delivery"`），消除了“规格写预测、payload 判交付”的口径分裂（`predictionWithinTolerance` 保留为求解阶段归因）。

### 4.6 改一个 DP 要复验什么

| 改 | 必须复验（X 产物 / D 判定 / C 回显） |
|---|---|
| DP1 输入/度量 | FR1, FR4, FR5, FR6, FR8, FR10, FR11, FR12, FR13, FR14 / — / FR9 |
| DP2 cover | FR2, FR4, FR5, FR10, FR14 / — / — |
| DP3 特征场 | FR3, FR5 / — / — |
| DP4 引导场 | FR3, FR4, FR5 / — / — |
| DP5 提取 | FR2, FR3, FR5, FR6, FR7, FR8, FR10, FR11, FR12, FR13, FR14 / — / FR9 |
| DP6 孔洞 | FR2, FR5, FR6, FR7, FR10 / — / FR9 |
| DP7 UV | FR7, FR11, FR13, FR14 / — / FR9 |
| DP8 对称 | FR2, FR4, FR5, FR8, FR12 / — / FR9, FR10 |
| DP9 报告 | FR9, FR10 / FR2, FR3, FR4, FR5, FR6, FR7 / — |
| DP10 契约 | FR10 / — / FR9 |
| DP11 标定 | FR2, FR10, FR14 / — / FR9 |
| DP12 升采样 | FR3, FR4, FR5, FR10 / — / FR9 |
| DP13 glTF/多Mesh | FR1, FR4, FR8, FR11, FR12, FR13, FR14 / — / FR9, FR10 |
| DP14 蒙皮迁移 | FR11, FR12, FR14 / — / FR9, FR10 |
| DP15 烘焙/切线 | FR11, FR13, FR14 / — / FR9, FR10 |
| DP16 LOD/复用 | FR6, FR12, FR14 / — / FR9, FR10 |

矩阵的单一真相是 `audit/axiom/matrix.json`；`python audit/triangulate.py --check` 逐格、逐列和比对本文表格。改矩阵必须同时改 JSON、本表和 `audit/axiom/verify/` 的证据，否则门会红。

---

## 5. GUI 过程域

### 5.1 包与职责

| 包 | 职责 | 依赖 |
|---|---|---|
| `cmd/autoremesher-gui` | 启动、HTTP 服务、浏览器打开 | `job`、`server` |
| `internal/job` | 参数 knobs、进程管理、JSON-lines 解析、workspace、取消 | 标准库 + `os/exec` |
| `internal/server` | 路由、token 守卫、5 个 handler、SSE | `job` |
| `assets`/`web` | 嵌入式前端 | — |
| `internal/testutil` | 测试替身构建 | — |

无 cgo、无 C++ 符号导入；GUI 与 CLI 只通过 §0.2 的 5 个接口耦合。`internal/server/` 当前无已知死代码。

### 5.2 参数与报告覆盖

| 量 | 值 |
|---|---|
| knobs 表 | 37 行（36 个 flag；`inputId` 由 server 转成 `--input`） |
| 覆盖 CLI flag | 36/125 = 28.8% |
| `result` 顶层键 | 85 |
| GUI 镜像 | 13 个顶层键（`job.Result`）；其余 72 个在 `ignoredResultKeys` 逐条带理由 |
| 覆盖守卫 | `report_coverage_test.go` 校验录制 `result` 键；`flag_coverage_test.go` 校验 `docs/cli-contract.json` 非废弃 flag 双向覆盖；`TestArgsAcceptedByRealCli` 与 `smoke_contract.py` 校验真二进制 `--check-only` |

“GUI 是子集”是设计；缺口是**没有一条 FR 要求子集跟上**。CLI 新增 flag 时 GUI 不跟是零成本且不会被发现的。

### 5.3 事件协议

| 来源 | 类型 |
|---|---|
| 协议文档 | start、input、warning、progress、report、result、error |
| 真实 CLI | start、input、progress×N、warning、report、result；失败 error；SIGINT abort |
| GUI Parser | 全部原样透传；progress 节流并钳制 0..1；result/error 触发 flush；未知类型降级 log/raw |
| `fakecli` | 与协议一致 |

`abort` 是第 8 种：CLI 收到 SIGINT 时发它、再以 130 退出；GUI 用强杀，abort/130 在 GUI 下不可达，所以它只是诊断事件。终态由 `cancelled` 标志与 `result` 事件决定，退出码只进错误文案。

---

## 6. 质量门与治理

### 6.1 门表

`manifest.json` 登记 **29** 道（CI **22** = python 10 + binary 12、local-only 7）；`--check-coverage` **22/22**。

| 门/类别 | 保护 |
|---|---|
| `sources` | `core_sources.cmake` 与 `src/core` 一致（68） |
| `cli-spec` | 表/parser/`--help`/`--help-all`/contract/usage 一致（125/77/72），含分级与 deprecated 替代写法 |
| `structure` | R1–R10：层序、输出棘轮、尺寸、转发层、幽灵源 |
| `manifest-verify` | 构建清单快照 |
| `docs-consistency` | `--help` / `--help-all` 快照、文档路径/符号可定位 |
| `metrics` | Python 指标探针（需 numpy） |
| `matrix` / `matrix-variants` | 94 格（14 FR × 16 DP）与三列和；五种读法下 prefix 仍失败 |
| `smoke` / `contract` / `glb-quads` / `glb-weld` / `dirty-cleanup` / `genus-plug` / `qex-consistency` / `anchors` | CLI 端到端、OBJ/GLB/Weld 一致性、脏网格清洗、高亏格封堵、QEx/legacy 一致性、7 个回归锚点 |
| `asset-preservation` | rigged two-material GLB 资产保真（node/skin/animation/material/`WEIGHTS_0`/`JOINTS_0`/`TANGENT`/`AR_quads`） |
| `bench-build` | 复用 `cmake/core_sources.cmake` 验证基准构建 |
| `gui` | `gofmt -l` 空 → 逐个 `node --check` → `go vet` → `go test -race` |
| local-only | 需仓库外资产或工具（`capability`、`v16-contract`、`uv-accept`、`retest-matrix` 要 `.obj`；`format` 要 pinned clang-format；`local-real-assets` / `local-real-assets-acceptance` 要 `build/local-assets/`） |

### 6.2 当前状态

```text
check_boundaries   0 violation；35/35 relative；R10 无幽灵源（精确计数见命令输出）
gen_sources        68 core sources up to date
gen_cli_spec       125 flags / 77 pushed / 72 keys; help/help-all/contract/usage 一致
check_docs         PASS
triangulate        94 cells OK (14 FR x 16 DP: X 71 / D 6 / C 17)
registered gates   29 total (22 CI: 10 python + 12 binary; 7 local-only)
gui 门             gofmt / JS syntax / vet / test -race PASS (CI)
```

### 6.3 已知空洞

- `metrics` 需 numpy；7 道 local-only 门需仓库外 `.obj` 资产或工具（见 §6.1）。
- `gui` 域部分新近 CLI 能力（如对称/升采样/LOD/扩展烘焙）待在 `#60` 接入面板（已由 `flag_coverage_test.go` 的 `ignoredCliFlags` 显式登记）。
- R8 余量：`pipeline/autoremesher.cpp` 和 `cover/quadparameterizer.cpp` 均已拆分；当前最大文件为 `cli/cli_mesh_io.cpp`（1385/1500），新增逻辑仍应先拆 TU。

---

## 7. 边界与后续

### 7.1 已知限制


| 项 | 现状 | 影响 |
|---|---|---|
| 运行配置 | Log 仍是进程级 sink；`PositionKey` 容差是 thread_local；后处理指纹逐项覆盖 `postConfig` | env 已进报告（`runConfig.env`），但同一 argv 仍可因 env 不同而不同；新 knob 漏进指纹会静默复用旧结果 |
| 单对象状态 | `AutoRemesher` 状态收进 `autoremesher_impl.h` 的 5 个分组结构，但仍两阶段 | 不可重入；阶段顺序错会产物错 |
| 提取器双实现 | QEx 1382 行 / legacy 8715 行 | 同一职责两条路径，只承诺 bands，不承诺坐标 |
| GUI env 隔离 | `stripAutoRemesherEnv(os.Environ())` | 已剥离宿主机 `AR_*` / `AUTO_REMESH_*` 开关，防止隐式改变按钮产物 |

### 7.2 不做什么

- **不要删审计时判为“冗余”的 13 条模块边**：逐条核符号时 13/13 都承载只在该目标头里可得的符号；删边要在文件级补 include，收益为零。
- **不要为了三角化而拆 FR**：把“一个阶段一个 FR”能过检验，但那是把用户承诺降级为实现细节。
- **不要合并 QuadExtractor 与 QExExtractor**：两条路径本就不承诺字节相等；要做的是让“哪条路径”可归因。
- **不要拿 logging.h 开刀**：21/23 个直接使用者是 `.cpp`，放大良性，是平铺扇入，不是链条。
- **不要让 contract 反向依赖 geom 及以上**：contract 只依赖 base；新契约先问 owner。

### 7.3 验收口径

任何改动至少回答：

1. 它属于哪个模块/contract？层序是否仍然 DAG（`check_boundaries` R2/R9/R10）？
2. 它改了哪些 FR/DP？矩阵是否需要更新（`triangulate --check`）？
3. 它在公共头/安装树里可见吗？consumer 是否仍能只用 `-Iinclude` 编译？
4. 它是否新增 env/全局状态/指纹遗漏？如果是，报告里能否复述？
5. 它跑了哪些门？没跑的写“未跑 + 原因”。

---

## 8. 复现

### 8.1 只读

```powershell
python tools/check_boundaries.py .            # 195 files, 0 violation; R10 102/102

# 编译边界（MSVC 探针；先配置出 build/cli/views）
cmake -S tools/d4b_probe -B build/d4b-probe
cmake --build build/d4b-probe --config Release --target downward   # 通过
cmake --build build/d4b-probe --config Release --target upward     # 预期 C1083
python tools/gen_sources.py --check           # 68 core sources
python tools/gen_cli_spec.py --check          # 125 / 77 / 72
python tools/check_docs.py
audit/triangulate.py --check                  # 94 cells
python audit/axiom/probe_matrix_variants.py --check
python tools/gates/run.py --profile ci --runner python
python tools/gates/run.py --gate gui
python tools/gates/run.py --gate smoke --gate contract --gate glb-quads --gate glb-weld --gate anchors --bin build/cli/dist/autoremesher.exe
```

### 8.2 构建与安装

```powershell
cmake -S . -B build/cli -DCMAKE_BUILD_TYPE=Release
cmake --build build/cli --config Release --parallel
cmake --install build/cli --prefix build/install
```

安装树 = 34 个公共别名 + 61 个 `src/core/**/*.h` + 9 个静态库 + vendor 头（tbb / isotropicremesher / meshoptimizer）+ `AutoRemesherTargets/Config.cmake` + exe；0 个 `.cpp`。

仓库外链接实测（`tools/link_consumer`）：

```bash
cmake --install build/cli --prefix build/install
cmake -S tools/link_consumer -B build/link-consumer \
      -DCMAKE_PREFIX_PATH="$PWD/build/install"
cmake --build build/link-consumer --config Release
build/link-consumer/Release/consumer.exe   # quads=39 vertices=41
```

### 8.3 三个最小实验

**(a) 公共头**

```bash
printf '#include <AutoRemesher/AutoRemesher>\nint main(){return 0;}\n' > /tmp/consumer.cpp
g++ -std=c++20 -fsyntax-only -Iinclude /tmp/consumer.cpp
# 通过；无需 -D_USE_MATH_DEFINES，也不需要 -Isrc/Eigen/TBB/meshopt/iso
```

**(b) 同一 argv、不同几何**

```bash
build/cli/dist/autoremesher --input <input.obj> --target-quads 3000 --threads 4 --output a.obj
build/cli/dist/autoremesher --input <input.obj> --target-quads 3000 --threads 4 --output b.obj
sha256sum a.obj b.obj
# 同一 argv 多线程两次应逐字节一致；只改 AR_LEGACY_EXTRACT 等 env 会改变面集
```

**(c) 幽灵源回归**

```bash
grep -n 'cli_spec' CMakeLists.txt
python tools/check_targets.py .
# 60/60；未登记的 .cpp 会红
```

### 8.4 会写文件的脚本

| 脚本 | 覆盖 |
|---|---|
| `audit/include_graph.py` | 默认写 `build/include_edges.json`；`--no-write` 只打印 |
| `ci/lint.sh` | 原地 `clang-format -i`（改工作树，不是判据） |

---

## 附录 A. 证据与历史

| 文件 | 内容 |
|---|---|
| `audit/README.md` | 审计方法与过期判据（唯一保留的审计文档） |
| `audit/axiom/matrix.json` | §4.3 矩阵的单一真相（94 格，14 FR × 16 DP） |
| `audit/axiom/verify/*.json` | 每格的 `file:line` / 注入 / 门 |
| `audit/triangulate.py` | 矩阵与本文逐格比对；两个独立性检验 |
| `audit/axiom/probe_matrix_variants.py` | 同一批格子在三种符号集与 FR2 换读法下的独立性判定 |
| `audit/include_graph.py` | include 图导出（默认写 `build/include_edges.json`） |

**口径说明**：本文数字来自当前工作树，不是历史提交。依赖图的“深度 6”按真实头计；把转发别名算作结点时深度会更大，两套数不可混用。运行期 hash/确定性只在 `two_shells.obj` / `-q 3000` 一个 fixture 上验证；不是所有输入的性质。评级（L0–L4）是判断，不是测量。
