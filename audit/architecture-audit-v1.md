# AutoRemesher 架构诊断报告（MIT 公理化设计）

> 状态：2026-11 快照 / 对应 commit `2586725` / 历史记录（架构现状以 `ARCHITECTURE.md` 为准，逐层结论已被 `audit/reaudit/` 重审取代）

> 基线 commit `2586725` ｜ 范围：全仓库（`src/` `gui/` `tools/` `bench/` `docs/` `ci/` 及构建与治理配置）
> 方法：Suh 公理化设计（四域映射、独立公理、信息公理、之字形分解）
> 产出：本报告 + `P0-REFACTOR-PLAN.md`（可执行的 P0 计划）
> 审计团队：lead（系统级矩阵与合议）+ pipeline / extract / cli / gui / gov 五个分层审计（findings 见 `audit/`）

---

## 0. 结论摘要

### 0.1 一句话结论

**这个仓库的"语法层"已经被治理成教科书级的严格分层 DAG（72 个文件、0 违规、185 条 include 边、0 条向上边），但"功能层"严重耦合：耦合不是以 include 环的形式存在，而是以"共享阶段 + 共享可变状态 + 多点复制的契约"存在——恰好全部落在 `tools/check_boundaries.py` 的视野之外。**

功能耦合的收敛点只有一个：**`src/core/cover/quadparameterizer.cpp` 的预算闭环**。它同时吸收两个上游不确定性（引导场的尺度不确定性、提取器的产出率不确定性），因此成为整条流水线唯一的"耦合吸收器"。

### 0.2 三项正式评级

| 判据 | 结论 | 证据 |
|---|---|---|
| 模块依赖图（include 层） | **解耦（严格 DAG，无环）** | `check_boundaries.py` 实跑 `checked 72 files, 0 violation(s)`；`audit/include_graph.py` 抽出 0 条 upward 边 |
| 功能设计矩阵（FR × DP） | **严重耦合（非下三角，2 条系统性环 + 3 处冲突型耦合）** | §4.1 三角化检验：10 个 FR 中只有 1 个能落位；§4.3 环 A / 环 B |
| 信息公理 | **不合格**（同一参数最多 13 处触达、3 个不同默认值、17 个环境变量、5 份 flag 清单） | §5 量化总表 |

### 0.3 十条核心发现（按危害排序）

| # | 发现 | 关键证据 | 优先级 |
|---|---|---|---|
| F1 | **预算闭环同时吸收两个上游不确定性**（引导场尺度 + 提取产出率），是唯一的耦合吸收器 | `autoremesher.h:173-180`、`quadparameterizer.h:62/99`（`extractionEfficiency=0.955` 硬编码 4 处、**全仓无一处调用 setter**）、`quadparameterizer.cpp:1197-1275`；后果已被实测两次：`docs/quad-budget-drift-20261119.md` 记录 +64% 与代码注释记录的 +157% | **P0** |
| F2 | **参数契约有 5 份真相、无单一权威**：core 42 setter / CLI 67 字段 71 flag / 契约 60–72 键 / Go 16×3 结构 / bench 14 setter | §5.4 表；`--uv-pack-repairs` 一个开关 13 处触达、3 个不同默认值（core 3 / CLI 12 / 文档"默认 12"）、GUI 0 引用 | **P0** |
| F3 | **下发维度 ≠ 回显维度**：42 个 setter 下发，`effective_params` 只回显 34 键，已漏 7 个真实下发过的 knob | `main.cpp:176-230` vs `cli_report.cpp:791-831` | **P0** |
| F4 | **无类型核心边界**：`CandidateParams` 只有 6 字段，实际由 CLI 的 `[&]` lambda 以 42 个 setter 驱动，搜索空间与实现之间没有类型连接 | `candidateselector.h:34-41` vs `main.cpp:176-230`（8 处 `forSearch` 硬改写） | **P0** |
| F5 | **4 个环境变量是行为开关而非调试开关**，其中一个同时改变两个无关阶段 | `AR_LEGACY_EXTRACT`：`quadextractor.cpp:92`（换整条提取实现）+ `quadparameterizer.cpp:857`（snapEps `1e-6`→`0.01`，4 个数量级）；另有 `AR_LEGACY_UV`、`AR_LEGACY_MASKED_SOLVE`、`AUTO_REMESH_PROFILE` | **P0** |
| F6 | **10 个 TU 共享一个 32 成员的可变提取器**，`extract()` 每实例只能调用一次（入口不清 `m_halfEdges`） | `quadextractor_internal.h` fan-in=10；`holes.cpp:67` 是唯一清零点 | P1 |
| F7 | **UV 记账靠人工同步 13 个维护点**，失步即静默清表，几何断言全绿、只有 UV 门禁看得见 ｜ P1-6 已让它**可见**（计数+告警），13 个维护点本身仍待 P1-1 收敛 | `quadextractor.h:458-613`；`quadextractor.cpp:329-333` | P1 |
| F8 | **静默降级代替断言**至少 9 处（坏面跳过、UV 清表、pack 空返回、Log 无 sink、取消静默成功…） | §5.5 表 | P1 |
| F9 | **9 道门不在 CI**，其中 4 道是能力验收门；文档一致性 0 道门，18/25 行已漂移 | `audit/findings-gov.md` §3.4 / §5.7 | P1 |
| F10 | **GUI 存在可复现的 `send on closed channel` panic 路径**，现有测试结构性地抓不到（P0-5 已修：Job 单持有状态与通道） | `manager.go:209-219` vs `:159-166`；`server_test.go:312`、`manager_test.go:53` | **P0**（独立于架构议题，但同级） |

### 0.4 为什么"门是绿的"却仍然耦合

`tools/check_boundaries.py` 的 R2 只做一件事：把 `<AutoRemesher/X>` 经转发壳解析到模块，比较层序排名，禁止向上。它是**充分条件检查器**：

- 它证明了"没有 include 环"，而 include 环早被层序常量构造性地排除了；
- 它看不见：裸指针出参共享可变 UV 表（`qexextractor.cpp:203`，无 include 边）、`SurfaceMesh` 被 5 个模块改写且 extract 内有 44 处字面 `% 3`、5 个 `*_internal.h` 把多 TU 变成一 TU、`pipeline` 的调用顺序（最贵的隐式契约）恰好是向下 include 所以完全放行；
- 真正跨模块的接口只有 **6 条非 base 边**（`cover→numeric`、`param→cover`、`param→field`、`pipeline→geom/extract/param`），其余 80 余条都指向 `base`（`Vector3` 20 次、`logging.h` 17 次）。**R2 的判别力集中在极少数边上，而功能耦合全部发生在它结构性看不见的地方。**

---

## 1. 审计范围、方法与证据基础

### 1.1 本报告使用的判定规则

1. **X 的记法**：`A[FR_i][DP_j] = X` 当且仅当"修改 DP_j 会影响 FR_i 的正确性或契约"。纯工具调用（`Vector3` 数学、Eigen、`logging` 的静默写）不记 X。
2. **不算耦合的三类**（避免过度诊断）：稳定的纯函数基础库；单向的数据产出（下游读上游的输出不是耦合，上游读下游的输出才是）；编译期生成物（`cmake/core_sources.cmake`）。
3. **环的判据**：在"实现依赖图"上存在 `DP_a → DP_b`（a 的实现内嵌了 b 的输出语义）与 `DP → FR`（修改 DP 破坏 FR）交替构成的闭路径。
4. **三角化判据**（可计算）：存在 FR 与 DP 的同序排列使 `X ⇒ 列号 ≤ 行号`。贪心测试写进 `audit/triangulate.py`，结果见 §4.1。

### 1.2 机器可验证事实（完整版见 `audit/evidence/measurements.md`）

| 项 | 值 | 来源 |
|---|---|---|
| 分层门 | `checked 72 files, 0 violation(s)`，exit 0 | `python tools/check_boundaries.py .` |
| 源清单门 | `up to date: 34 sources`，exit 0 | `python tools/gen_sources.py --check` |
| include 边（去重 file→file） | 185 条 / 72 文件 | `audit/include_graph.py` |
| 向上 include 边 | **0** | 同上 |
| 非 base 跨模块接口边 | **6 条** | `audit/findings-gov.md` §4 CL-0 |
| 最大同模块耦合枢纽 | `quadextractor_internal.h`，fan-in **10** TU | E3 |
| `AutoRemesher` 配置面 | **42** setter / **95** `m_*` 成员 | `audit/counts.py` |
| CLI `Options` | **67** 字段（59 knob + 8 簿记）/ **71** 个 `--flag` 字面量 | `cli_internal.h:73-192`、`cli_args.cpp` |
| 契约 / 快照 / GUI / bench | 60–72 键 / 67 flag / 16×3 / 14 setter | §5.4 |
| 环境变量读取点 | **17** 处，其中 **4** 个是行为开关 | `grep getenv src` |
| 文件规模压力 | `cli_mesh_io.cpp` 1284 行 = R8 预算 1500 的 85.6%，无豁免 | `tools/boundary_baseline.json` `r8_exempt_files` 为空 |

### 1.3 团队分工（谁提供了哪部分证据）

| 代理 | 范围 | 产出 | 本层评级 |
|---|---|---|---|
| pipeline | `src/core/pipeline/` + 公共门面 | `audit/findings-pipeline.md` | 见该文件 |
| extract | `extract/` `cover/` `param/` | `audit/findings-extract.md`（294 行，3 张矩阵、6 条链） | extract 严重耦合 / cover 局部 / param 解耦 |
| cli | `src/cli/` + 契约文档 | `audit/findings-cli.md`（12 FR × 22 DP，4 个闭环） | 严重耦合 + 局部解耦 |
| gui | `gui/` + presets | `audit/findings-gui.md`（15 FR × 15 DP，5 条不可消回边） | 严重耦合（2 条跨进程） |
| gov | `tools/` `ci/` `bench/` `docs/` 构建 | `audit/findings-gov.md`（10 FR × 18 DP，含门→FR 覆盖矩阵） | 严重耦合（含环） |

---

## 2. Step 1：系统级 FR / DP 提取

### 2.1 FR0 的之字形第一跳

```
FR0 = 把一个三角网格自动重构为可交付的四边形资产（拓扑干净、UV 可烘焙、参数可复现）
DP0 = C++14 核心静态库 autoremesher_core + 无头 CLI + Go GUI（进程边界）
```

`FR0 → DP0` 是**解耦**的：GUI 不链接引擎，缓存/格式/协议全部在进程外（`README.md` 架构图；`gui/` 与 `src/` 之间零 include，R5 有门）。这一跳没有问题，问题全部产生于 DP0 的内部**第二跳**。

### 2.2 核心功能需求 FR1–FR10

| ID | 功能需求（系统必须交付什么） | 物理证据 |
|---|---|---|
| FR1 | 输入解析与几何度量：格式、单位、闭合性、输入拓扑画像 | `cli_mesh_io.cpp:50`（loadObj）、`:201`（loadObjPolygons）、`:365/408`（measureGeometry/guessUnit）、`autoremesher.h:448`（analyzeInput） |
| FR2 | 目标密度可控：四边形预算被当成承诺而非建议 | `autoremesher.h:108`（targetTriangleCount）、`:177`（exactTargetQuads）；`quadparameterizer.cpp:1197-1275` |
| FR3 | 特征与边界保持：锐边、平滑法线、材质边界、crease 覆盖率 | `autoremesher.h:133/143/153/345`；`field/framefield.cpp`；`extract/quadcreasesmoother.cpp` |
| FR4 | 引导场生效：自适应密度、各向异性、用途意图、蒙皮先验 | `autoremesher.h:128/138/148/158/163`；`field/motionguidance.h:34-71` |
| FR5 | 四边形提取与拓扑质量：manifold、valence、aspect、twist、ring、pole | `quadextractor.cpp:87-324`（13 个阶段）；`geom/topologystats.h:33`、`meshmetrics.h:52` |
| FR6 | 多壳体与孔洞治理：patch 选择、焊接、封孔、壳体数可解释 | `quadextractor_holes.cpp`、`_merges.cpp`；`autoremesher.h:53`（HoleStats）、`:76`（PatchStats） |
| FR7 | UV 生成与可打包：布局不重叠、可烘焙、seam 在预算内 | `param/uvunwrap.cpp`、`uvtransfer.cpp`、`uvcharts.h:245`（UvPackResult） |
| FR8 | 对称性：检测、吸附、镜像半边 | `pipeline/meshsymmetry.h:46/87`；`autoremesher.h:506-539` |
| FR9 | 运行可观测性：进度、阶段耗时、质量指标、JSON 报告、建议 | `autoremesher.h:93`（PhaseTiming）、`:431/438`；`cli_report.cpp:142-831` |
| FR10 | 参数契约与候选选优：一次运行可被复述、可被脚本复现 | `cli_args.cpp:552-930`；`candidateselector.h:71`；`docs/cli-contract.json`；`gui/internal/job/params.go:29` |

### 2.3 设计参数 DP1–DP10

| ID | 设计参数（物理载体） | 规模 |
|---|---|---|
| DP1 | `cli/cli_mesh_io.cpp` + `geom/topologystats`（输入侧） | 1284 行 |
| DP2 | `cover/quadparameterizer.cpp` 的预算闭环（唯一吸收器） | 70KB |
| DP3 | `field/framefield.cpp` + `quadcreasesmoother.cpp` | 18KB + 9KB |
| DP4 | `field/motionguidance.cpp` + `pipeline/autoremesher_prepare.cpp`（密度映射/蒙皮映射） | 25KB + 22KB |
| DP5 | `extract/quadextractor_*.cpp`（10 个 TU 共享 1 个 32 成员对象） | 约 280KB |
| DP6 | `quadextractor_holes/merges/finalize.cpp` | 82KB |
| DP7 | `param/uvunwrap.cpp` + `uvtransfer.cpp` + `uvcharts_*.cpp` | 约 150KB |
| DP8 | `pipeline/meshsymmetry.cpp` | 30KB |
| DP9 | `pipeline` 的 PhaseTiming/HoleStats/AspectStats/PatchStats + `cli/cli_report.cpp` + `geom/meshmetrics.cpp` | 57KB + 45KB |
| DP10 | 契约面：`cli/cli_args.cpp` + `docs/cli-contract.json` + `gui/internal/job/params.go` + `presets/scan-shell.json` + `bench/main.cpp` | 5 份载体 |

### 2.4 维度检查（Step 1 的硬结论）

**结论：DP > FR（10 vs 10 在系统级持平，但在"配置"这一维上是 1 : 5 的失衡）。** 三个方向都存在：

1. **DP > FR（冗余抽象，公理二坏味道）**
   - 26 个 `include/AutoRemesher/*` 转发壳，每个文件只有一句 `#include "../../src/core/..."` + 一份 license（1.2KB），**零抽象**。它们不隐藏实现，只把路径复制一遍：改模块目录必须同时改 26 个文件。
   - 同一个 FR10（"一次运行可被复述")有 **5 份载体**（§5.4），彼此无语义约束。
   - 同一 UV 概念有 **3 份"chart 定义"**（cover 0.05 / pack 0.25×cell / stats 1e-6）与 **2 份重叠实现**（`meshmetrics_internal.h:314` 与 `uvcharts_stats.cpp:67`），靠注释人工对齐。
2. **DP < FR（职责过度集中）**
   - `AutoRemesher` 一个类 95 个成员承载 42 个 FR 旋钮 + 9 份输出报告（`autoremesher.h:99-775`）。
   - `cli_report.cpp` 一个 TU 承担 12 个 FR 中的 9 个（`audit/findings-cli.md` §3）。
   - `Quadextractor` 一个对象承载 32 个成员、10 个 TU 的 pass 序列。
3. **签名的信息量**：`QuadParameterizer::parameterize` 是 **16 个位置参数**、其中 10 个带默认值（`quadparameterizer.h:82-108`）——这是全仓信息量最大的单个签名，且它的默认值本身就是策略（`extractionEfficiency=0.955`、`curlMode=0`）。

---

## 3. Step 2：FR–DP 设计矩阵

### 3.1 矩阵（不含全局配置列 DP10 的"全 X"效应）

行 = FR，列 = DP。`X` = 修改该 DP 会破坏该 FR 的正确性或契约。

|  | DP1 输入IO | DP2 cover预算 | DP3 特征场 | DP4 引导场 | DP5 extract | DP6 孔洞壳体 | DP7 UV | DP8 对称 | DP9 报告指标 |
|---|---|---|---|---|---|---|---|---|---|
| **FR1** 输入解析与度量 | X | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| **FR2** 预算可控 | 0 | **X** | 0 | **X** | **X** | 0 | 0 | 0 | 0 |
| **FR3** 特征与边界保持 | 0 | 0 | **X** | 0 | **X** | 0 | 0 | 0 | 0 |
| **FR4** 引导场生效 | 0 | **X** | 0 | **X** | 0 | 0 | 0 | 0 | 0 |
| **FR5** 拓扑质量 | 0 | **X** | **X** | **X** | **X** | 0 | 0 | 0 | 0 |
| **FR6** 多壳体与孔洞 | 0 | 0 | 0 | 0 | **X** | **X** | 0 | 0 | 0 |
| **FR7** UV 可打包 | 0 | 0 | 0 | 0 | **X** | 0 | **X** | 0 | 0 |
| **FR8** 对称性 | 0 | 0 | 0 | 0 | **X** | 0 | 0 | **X** | 0 |
| **FR9** 可观测与报告 | **X** | 0 | 0 | 0 | **X** | **X** | 0 | 0 | **X** |
| **FR10** 契约与选优 | 0 | 0 | 0 | 0 | **X** | 0 | 0 | 0 | **X** |

列和（被几个 FR 依赖）：DP5 = **7** ｜ DP2 = **4** ｜ DP4 = **3** ｜ DP1/DP6/DP9 = 2 ｜ DP3/DP7/DP8 = 1。
行和（一个 FR 牵动几个 DP）：FR5 = 4 ｜ FR2/FR9 = 3 ｜ 其余 2–3。**没有任何一个 FR 只由一个 DP 实现（除 FR1）。**

### 3.2 X 的判定理由（逐格可追溯）

- **FR1×DP1**：解析与度量同属一个 IO 单元；改 `measureGeometry` 的单位判定即改 `--unit` 的语义（`cli_mesh_io.cpp:365-430`）。
- **FR2×DP2**：预算由 cover 的 4 次采样闭环求解（`quadparameterizer.cpp:1197-1275`）。
- **FR2×DP4**：`autoremesher.h:173-180` 的注释是直接证据——"the adaptive scaling field can leave the requested count off by 2x, so the closed loop is what makes 'target quads' an actual promise"。**改引导场的不确定性，预算承诺就失效。**
- **FR2×DP5**：预算的预测公式内嵌"提取产出率"常数（`quadparameterizer.h:69-71`："How much of the cover's UV area survives extraction is model dependent, so the constant is a calibration knob"）。**改提取器的产出率，预算的预测即失准**（`docs/quad-budget-drift-20261119.md` 的 +64% 就是这条链的实测账单）。
- **FR3×DP3**：4-RoSy 场与 crease smoother 决定特征走向（`framefield.h:33`、`quadcreasesmoother.h:36`）。
- **FR3×DP5**：锐角在提取器里二次生效（`quadextractor.h` 的 `setSharpEdgeDegrees`），并且 crease 覆盖率是对提取结果度量后再回灌的（`autoremesher.cpp:529` 传 singular 顶点）。
- **FR4×DP2 / DP4**：引导场最终只能通过 cover 的 `faceScaling/faceScalingU/V` 表达（`quadparameterizer.h:86-88`、`autoremesher.cpp:468-473`）——**FR4 的实现穿过 DP2**。
- **FR5×DP2/DP4/DP5**：cover 的整数解决定四边形布局，引导场决定局部尺度，提取 passes 决定最终合法性。
- **FR6×DP5/DP6**：孔洞与 patch 治理读的是提取器的半边集状态（`quadextractor.h:353`，13 处 rebuild）。
- **FR7×DP5**：顶点 UV 通道由提取器的记账 helper 维护，失步即整表清空（`quadextractor.cpp:329-333`）。
- **FR7×DP7**：unwrap / transfer / pack 三段。
- **FR8×DP5**：镜像 pass 消费提取输出的四边形网格（`meshSymmetry` 在 `runPostProcessAndMetrics` 内，`autoremesher.cpp:1099-1114`），并以 weld 为前置。
- **FR9×DP1/DP5/DP6/DP9**：报告的每一段都是某个模块内部计数器的转述（`cli_report.cpp:142-831` 的 53 对双拼写就是这种"转述契约"的产物）。
- **FR10×DP5/DP9**：候选打分直接用 `CandidateScore` 的 14 个质量字段（`candidateselector.h:43-63`）。

**明确排除的格**：FR7×DP2（cover 的 per-face UV 只在 `UvTransfer` 兜底路径上被消费，`autoremesher.cpp:731`；默认路径已由 `uvunwrap` 产出，`:718`）。我原本以为这是主路径耦合，extract 审计用源码证伪了它，此格记 0。**这是一处"注释滞后于实现"（`uvcharts_internal.h:358-364` 仍按 cover 解释），本身是一条待修的认知债。**

### 3.3 第 10 列：全局配置面（维度失衡而非环）

|  | DP10 契约面 |
|---|---|
| FR1…FR10 | **X X X X X X X X X X** |

`DP10` 对**每一个** FR 都是 X——因为每个 FR 的行为都至少被一个 knob 控制。这不是耦合环，而是**维度失衡**：一个 DP 服务全部 FR，且它有 5 份互不约束的载体：

| 载体 | 位置 | 规模 | 与解析器的差 |
|---|---|---|---|
| 解析器（真相） | `cli_args.cpp:552-930` | 71 个长 flag | — |
| 内联帮助 `kUsage` | `cli_args.cpp:148-551` | 69 | 缺 `--feature-deg`、`--flow-metrics` |
| 帮助快照 | `docs/cli-help.txt` | 67 | 再缺 `--relative-tolerance`、`--seal-closed-holes` |
| 正式契约 | `docs/cli-contract.json` | 60 | 再缺 11 个（`--auto-select` 等） |
| Go 侧 argv | `gui/internal/job/params.go:252-287` | 12 | 从不发 `--preset` |
| benchmark | `bench/main.cpp` | 14 setter | 与 `build/pristine` 版差 114 行、缺 8 个参数 |

**"契约有但代码无"= 空；"代码有但契约无"= 11 个**（含 2 个连 `--help` 都没有的隐形 flag：`--feature-deg`、`--flow-metrics`）。按契约写流水线的用户不知道 `--auto-select`、`--material-boundaries`、`--density-map` 存在。

---

## 4. Step 3：独立公理诊断

### 4.1 三角化检验（三个独立判据，都可复跑）

三角化的严格判据：存在 FR 与 DP 的同序排列，使 `X ⇒ 列号 ≤ 行号`。等价的可执行算法（贪心）：每一步找一个"只需 ≤1 个尚未分配列"的 FR，放进去，分配它用到的列；若某一步找不到，则不可三角化。

**判据一｜系统级（本报告，10 FR × 9 DP + 全局列）**
`audit/triangulate.py` 的结果：只放得下 FR1（只依赖 DP1），随后**没有任何 FR 能只用 1 个新 DP 落位**：

```
placed 1/10 FRs; triangulable = False
  FR2  预算可控        needs DP2,DP4,DP5   (unassigned: DP2,DP4,DP5)
  FR3  特征与边界保持  needs DP3,DP5       (unassigned: DP3,DP5)
  FR4  引导场生效      needs DP2,DP4       (unassigned: DP2,DP4)
  FR5  拓扑质量        needs DP2,DP4,DP5   (unassigned: DP2,DP4,DP5)
  FR6  多壳体与孔洞    needs DP5,DP6       (unassigned: DP5,DP6)
  FR7  UV 可打包       needs DP5,DP7       (unassigned: DP5,DP7)
  FR8  对称性          needs DP5,DP8       (unassigned: DP5,DP8)
  FR9  可观测与报告    needs DP1,DP5,DP6,DP9
  FR10 契约与选优      needs DP5,DP9,DP10
```

**判据二｜pipeline 层（14 FR × 14 DP，两个独立证明）**
pipeline 审计给出了两个"后缀悖论"证明，形式更硬：一个 14×14 下三角矩阵的第 j 列只能占据形如 `{j+1…14}` 的**连续后缀**；而 DP-PL-2（`remesh()`）的 X 集合是"全集减 FR-13"、DP-PL-1（门面）是"全集减 FR-10"，两者都不是连续后缀 → **任何置换都无解**（`audit/findings-pipeline.md:131-133`）。这比我的贪心判据更强：它不依赖具体算法。

**判据三｜其余三层的评级**
- CLI：12 FR × 22 DP，重排后仍有 **4 个闭环**（`audit/findings-cli.md:113-118`）。
- GUI：15 FR × 15 DP，X 密度 23.6%，**5 条不可消回边**（2 条跨进程）。
- 治理：10 FR × 18 DP，**2 条环**，其中 `DP-15（CI 编排）`列和为 9/10，是"一支 yaml 关掉 9 个 FR"的上帝 DP。

### 4.2 根因：两条切分轴不正交

这是本报告最重要的一条判断。

- **DP 是按"计算阶段"切的**：输入 → 下采样 → 引导场 → 四元覆盖 → 四边形提取 → UV → 报告。
- **FR 是按"质量承诺"切的**：预算要准、特征要保住、拓扑要干净、UV 要能烘焙、运行要可复现。

一个"质量承诺"必然横切 2–4 个计算阶段。矩阵的列和给出硬数字：**DP5（提取器）被 7 个 FR 依赖，DP2（cover）被 4 个 FR 依赖**。因此在这个问题域里，**纯下三角是不可达的**；追求它只能靠把 FR 切到"每个阶段一个"的粒度——那恰好是"为了对角矩阵而引入高信息量的过度抽象"，违反公理二，正是任务书禁止的。

所以本报告的治理目标不是"纯对角"，而是三条同时成立的工程判据：

1. **依赖图有向无环**（没有环）；
2. **每个 FR 有唯一 owner DP**（改这个 FR 时只需改一个地方）；
3. **交叉点全部显式化**（值对象/参数，而不是共享可变状态与隐式顺序）。

### 4.3 五条环（逐条给边与证据）

#### 环 A｜预算 ↔ 引导场（系统级，跨 3 个模块）
```
DP4 引导场 ──(破坏)──▶ FR2 预算可控 ──(由)──▶ DP2 cover 预算环
    ▲                                              │
    └────────(faceScaling 是 DP2 的输入之一)────────┘
```
- 边上证据：`autoremesher.h:173-180` 的注释直接承认"adaptive scaling field can leave the requested count off by 2x"；`quadparameterizer.h:86-88` 的 `faceScaling/faceScalingU/V` 是 DP4 交给 DP2 的输入；`quadparameterizer.cpp:1197-1275` 是吸收了这份不确定性的 4 次采样闭环。
- 维护风险：调整密度/各向异性的空间分布（例如把环形壳搜索从 4 圈扩到 6 圈，`autoremesher_internal.h:170-235`）→ 预算的收敛行为随之改变 → 交付面数漂移，而改动点在"引导场"，断言点在"预算"。**没有任何门能提示这两者相关。**

#### 环 B｜预算 ↔ 提取产出率（系统级，跨 2 个模块）
```
DP5 提取器 ──(破坏)──▶ FR2 预算可控 ──(由)──▶ DP2 cover 预算环
    ▲                                              │
    └──────(0.955 = 对 DP5 产出率的硬编码标定)──────┘
```
- 边上证据：`quadparameterizer.h:62/99/123` 三处默认值 `extractionEfficiency = 0.955`，注释自认"How much of the cover's UV area survives extraction is model dependent, so the constant is a calibration knob"，而 **全仓没有一处调用 `setExtractionEfficiency`**（`grep` 只在 `quadparameterizer.{h,cpp}` 内部命中）。
- 已支付的账单：`docs/quad-budget-drift-20261119.md:59-89` 记录 +64%（4 次采样、predicted 128,254 vs target 20,000、最终落地 32,793）；`quadparameterizer.cpp:1160-1163` 的注释记录上一代循环"shipping the last attempt at +157%"。
- 维护风险：改提取器的补洞/塌陷策略（§10 个 TU 里任何一处）→ 产出率变化 → 预算预测失准 → 用户拿到的面数系统性偏移，**而 cover 的 4 次采样会把它掩盖成"收敛了"**。

#### 环 A/B 的实测修正（P1 阶段补，推翻本报告第 4.3 节的归因）

P0 把预算环的采样接进报告之后，第一次可以拿数据回答"这个环到底在吸收什么"。在球体上跑 500 / 1000 / 2000 / 4000 / 8000 五档目标（`audit/ringa_matrix.json`）：

| target | predicted | actual | error% | measured yield | assumed |
|---|---|---|---|---|---|
| 500 | 493 | 516 | 3.2 | 1.0467 | 0.955 |
| 1000 | 1001 | 1048 | 4.8 | 1.0470 | 0.955 |
| 2000 | 2023 | 2118 | 5.9 | 1.0470 | 0.955 |
| 4000 | 4042 | 4232 | 5.8 | 1.0470 | 0.955 |
| 8000 | 8064 | 8444 | 5.6 | 1.0471 | 0.955 |

三条结论，其中前两条推翻了本报告原来的归因：

1. **搜索本身是准的**：`predicted` 与 `requested` 的偏差在 0.3%–1.4%，4 次采样里通常 2 次就收敛。所以"环 A 的反馈边是 cover 在吸收引导场的不确定性"这个判断**不成立**——采样环并没有在吸收尺度误差。
2. **误差全部来自那个常数**：实测产出率在五档上稳定为 **1.047**，而假设是 **0.955**（低 9.6%）。`actual = predicted × 1.047`，所以 5% 左右的落差是标定值，不是算法、不是折叠、不是引导场。
3. 因此环 B 才是主环：`0.955` 是**上一代提取器的产出率**，提取器改过（提交 `1f631bd` 退掉六个清理 pass、`qex` 路径上线）而常数没跟着动。P0-1 之所以是正确的一步，正是因为它把这个数变成显式输入、并让每次运行都报出实测值；要让几何也跟上，需要跨资产证据（球体上的 1.047 不能直接当默认值）。

修正后的治理优先级：**先让标定值可测、可传、可告警（P0-1 + P1 的 `budget_calibration_stale`，已做），再谈跨资产重新标定（需要资产库，未做）**；环 A 的"显式化 `ScalingPlan`"从"破环必需"降级为"结构改善"。

#### 环 C｜候选打分 ↔ 后处理（pipeline 层，**已导致交付物与报告不一致**）
```
DP-PL-12 打分 ──▶ FR-PL-12 预算 ──▶ DP-PL-3 finalizePostProcess
      ▲                                        │
      └──── DP-PL-9 度量快照 ◀── FR-PL-5 镜像（添面/删面）
```
- 边上证据：`candidateselector.cpp:118-152`（打分读 `budgetErrPct`）、`:249-250`（胜者被重配后 `finalizePostProcess`）、`main.cpp:219`（搜索期 `setSymmetryAxis(forSearch ? 0 : …)`）、`:204`（搜索期 `setExportUvs(false)`）、`meshsymmetry.cpp:331-356`（镜像添/删面）。
- 后果（不是假想，是当前输出）：CLI 同时输出两套口径——`main.cpp:731-751` 的 `auto_select.candidates[].quads/score` 是**搜索期快照**，`cli_report.cpp:662` 的 `budgetErrPct` 是 **finalize 后实测**。开启对称时两者描述的不是同一个网格。

#### 环 D｜契约 ↔ 帮助（CLI 层）
`FR1 解析 → DP19 契约 → FR12 自我描述 → DP3 kUsage → FR1`。四份 flag 清单（71/69/67/60）相互不一致，任改一处都可能让另一处成为权威。

#### 环 E｜CI 自我守护（治理层）
`DP-15 CI 编排 → FR-5 契约 → DP-19 双拼写 → FR-5`：`cli_report.cpp:422-510` 发射 53 对 camel+snake 双拼写，契约只登记 3 个 snake 名，而 `retest_matrix.py:104-108` 恰好读 snake 名——删一个键，CI 全绿，复测表整列变空。

### 4.4 三处冲突型耦合（无环，但两个 FR 抢同一个 DP，无法同时最优）

| 冲突 | 两个 FR 争的 DP | 证据 | 现实后果 |
|---|---|---|---|
| seam 预算 vs 重叠率 | DP7 的切分次数 | `uvcharts.h:42`（800/1k seam 预算）vs `:293/355`（overlap 目标、`budgetStopped`） | 切得多则 overlap 降、seam 超；切得少则反之。两个指标不能同时满足，只能选一个姿态 |
| aspect 钳制 vs 流形性 | DP5 的塌陷 | `autoremesher.h:64-67`：`AspectStats::rejected` 统计"因为会让某条边有第三个面而不得不放过的塌陷" | 提高质量目标的直接代价是流形约束被违反，代码只能拒绝执行并记账 |
| 预算精度 vs 耗时 | DP2 的采样次数 | `quadparameterizer.cpp:1166-1171`：`--cover-attempts 12` 也只跑 `min(4, …)` 次 | 用户买了 12 次采样，实际最多 4 次——**旋钮在说谎**（归入 §5.4） |

### 4.5 评级汇总

| 层 | 评级 | 判据 | 关键证据 |
|---|---|---|---|
| 模块依赖（include） | **解耦（严格 DAG）** | 0 向上边、6 条非 base 接口边 | `check_boundaries.py` 0 违规 |
| 系统功能矩阵 | **严重耦合** | 不可三角化（只放得下 1 个 FR）+ 环 A/B | §4.1 / §4.3 |
| pipeline | **严重耦合** | 两个后缀悖论 + 环 C + 上帝 DP（13/14） | `findings-pipeline.md:131-138` |
| extract / cover / param | extract **严重耦合**，cover 局部，param **解耦** | extract 含环（uv 记账、半边集）；param 重排后可达下三角 | `findings-extract.md` §3 |
| CLI | **严重耦合 + 局部解耦** | 4 个闭环、DP 22 > FR 12（冗余载体） | `findings-cli.md:113-119` |
| GUI | **严重耦合** | 5 条不可消回边，其中 2 条跨进程自环 | `findings-gui.md` §3 |
| 治理 | **严重耦合** | 2 条环；9 道门不在 CI；文档一致性 0 门 | `findings-gov.md` §3.3-3.4 |

**总评：模块边界已解耦，功能契约严重耦合。** 用 Suh 的话说：这个设计的 [A] 矩阵在"阶段"这一维度上是对角的，但被三个"承诺"维度（预算、质量、可复现）横切，而这三个维度恰恰是产品真正卖的东西。

---

## 5. Step 4：信息公理审计

### 5.1 六维量化总表

| 维度 | 实测 | 证据 |
|---|---|---|
| 隐含前置条件 | 13 条（pipeline）+ 6 条（GUI）+ 5 条（extract）+ 7 条（治理），**全部可以静默触发** | 各 findings §5.1 |
| 隐式调用顺序 | `remesh→finalize` 双阶段、extract 13 阶段（4 处注释自认"反了会坏"）、pack 4 阶段、CLI 必须先装 Log sink 再构造对象 | §5.3 |
| 配置自由度 | 42 setter（15 个 bool → **2^15 = 32,768** 离散组合，再乘 `AR_LEGACY_UV` 等行为开关）、67 Options 字段、71 flag、31 个布尔 flag、7 个 `--no-*` 负向拼写、**4 处同 flag 多次出现语义不同**（`--quiet --log-level normal` 与反序结果不同） | `findings-pipeline.md` §5.3、`findings-cli.md` §5.1 |
| 跨模块隐式同步 | 5 份参数真相；同一 chart 3 份定义；2 份重叠实现；53 对双拼写；6 处 3 种角度单位；44 处字面 `% 3` | §5.6 |
| 异步/并行边界 | 14 个并行点、2 mutex、9 atomic；`m_threadStatus` 存裸 `const char*` 且**按指针比较**（`autoremesher_prepare.cpp:427-442`）；GUI 的 `send on closed channel` | §5.5 |
| 边界异常负担 | 9 处静默降级 + 4 处"失败即清空" + 1 处 GUI panic | §5.5 |

### 5.2 最贵的八条隐含前置条件

| # | 前置条件 | 违反后的表现 | 证据 |
|---|---|---|---|
| 1 | `QuadExtractor::extract()` **每实例只能调一次**（入口不清 `m_halfEdges`） | 第二次调用几乎不生成面，无报错 | 唯一清零点 `holes.cpp:67`；`quadextractor.cpp:631-638` |
| 2 | `remesh()` 已经跑完全部后处理（`:914`），`finalizePostProcess()` 会**再跑一遍** | 依直觉 `remesh(); setTwistRelax(2); finalize();` 会在已 relax 过的网格上再 relax 2 遍，字节锚点全红 | `autoremesher.cpp:914`、`:1241-1242`、`:1150-1154` |
| 3 | 19/42 个旋钮属于 finalize 窗口；**23 个旋钮在 remesh 之后再设无效且无提示** | 配置"看起来生效了" | `findings-pipeline.md` §5.1 |
| 4 | CLI 必须在构造 `AutoRemesher` 之前装好 `Log::sink()` | 核心诊断**永久静默**且不报错（无 sink 时 `Log::write` 直接返回） | `logging.h:66-75`、`main.cpp:87-90` vs `:232` |
| 5 | `packUvCharts` 要求 `faceUvs->size()==faces.size()`，否则**静默返回空结果** | 调用方只能靠 `chartCount==0` 反推失败 | `uvcharts_pack.cpp:49-50,61-73` |
| 6 | `mapFaceMaterialsToCentroids` 尺寸不符即返回**全 -1** | 材质静默丢失 | `autoremesher_internal.h:318-320` |
| 7 | 顶点 UV 记账必须与顶点数组同长（13 个维护点人工同步） | 失步即整表清空 → 全部岛退回 per-face UV → seam 暴增，**几何与 quad_ratio 完全不变** | `quadextractor.h:458-613`、`quadextractor.cpp:329-333` |
| 8 | GUI 的 `Cancel` 在 `cmd==nil` 时静默成功；`cancelling` 是粘性标志 | 已产出的 result 被判成 cancelled 并丢弃 | `manager.go:272-274,555-558` |

### 5.3 隐式调用顺序（四处"反了会坏"）

- `extract()` 的 13 个阶段（`quadextractor.cpp:87-324`），其中 4 处注释明确写了顺序约束：validate 与 seal 的先后（`:293-298`）、seal 之后不得再 removeIsolatedFaces（`:302-307`）、重复点必须先焊再补洞（`:287-288`）、changed 之后必须重建再补洞（`:246-249`）。
- `packUvCharts` 的 4 阶段：重置 → 重建 chart → weld → shelf 打包 → 按 (in budget, overlap) 选优（`uvcharts_pack.cpp:340-342,339,284`）。
- `remesh/finalize` 的双阶段（上表 #2）。
- CLI：§5.2 #4。

### 5.4 配置自由度的真相（含 4 个"说谎的旋钮"）

| 旋钮 | 声明的语义 | 实际的语义 | 证据 |
|---|---|---|---|
| `--cover-attempts N` | N 次采样 | 最多 `min(4, N)` 次 | `quadparameterizer.cpp:1166-1171` |
| `--legacy-target-quads` | 关闭精确预算 | GUI 只发 `--exact-target-quads`，极性单向 → 取消勾选是 no-op | `params.go:271-273`、`cli_args.cpp:634` |
| `--no-graded-holes` | 关闭分级补洞 | 下游默认值可把它翻回 true（映射是"只上不下"） | `autoremesher.cpp:534` + `quadextractor.h:292-298` |
| `--uv-pack-repairs N` | 修复预算 | core 默认 3 / CLI 默认 12 / 文档写"默认 12" / CLI 还把 0 改写成 1 | §E5；GUI 0 引用 |

再加两处系统级暗门：
- **`AR_LEGACY_UV`**：整网 UV 的兜底路径（`UvTransfer`）只在这个环境变量为真时可达（`autoremesher.cpp:718`），而它不是任何 CLI 参数，报告里也没有字段。
- **`AR_LEGACY_EXTRACT`**：同时切换两个无关阶段——提取实现（`quadextractor.cpp:92`）与 cover 的 `snapEps`（`quadparameterizer.cpp:857`，`1e-6 ↔ 0.01`，4 个数量级）。删掉提取侧的开关会静默改变 cover 的精度。

另有 18/42 个"下游泄漏旋钮"（43%），其中 10 处使用"仅非默认才下发"的写法（`autoremesher.cpp:487-554`），与下游默认值构成两份真相。

### 5.5 静默降级清单（9 处）

| 位置 | 降级行为 |
|---|---|
| `cli_mesh_io.cpp:168,172` | OBJ 越界索引直接 `continue`，只在整体无面时才报 ｜ **P1-6 已处理**：越界角点与退化面分别计数，报告 `input_corners_dropped` / `input_faces_skipped` 告警 |
| `quadextractor.cpp:329-333` | 顶点 UV 失步 → 整表清空 ｜ **P1-6 已处理**：5 个自愈点计入 `ExtractionStats.vertexUvsDropped`，报告 `diagnostics` + 告警 `uv_vertex_channel_dropped` |
| `autoremesher.cpp:846-848` | UV 双通道失败 → 双清空 |
| `uvcharts_pack.cpp:49-73` | 前置不满足 → 空结果 ｜ **P1-6 已处理**：5 条提前返回写入 `UvPackResult.skipReason`，报告 `diagnostics.uvPackSkipReason` + 告警 `uv_pack_skipped` |
| `autoremesher_internal.h:318-320` | 材质尺寸不符 → 全 -1 ｜ 该路径在两处调用点都先校验长度，实际不可达。**可观察的材质丢失在镜像**：P1-6 先做成显式丢弃 + 计数 + 告警；**随后修好**——`mirrorHalf` 的留/切/镜像三条路径都是"每个源面恰好一个输出面"，所以材质 id 可以精确搬运（新增可选 `sourceMaterials` 入参 + `SymmetryResult::faceMaterials` 出参），`--symmetry` + `--material-boundaries` 现在两组材质都保留（实测 416→460 面，两组都在） |
| `logging.h:66-75` | 无 sink → 静默丢弃 |
| `manager.go:272-274` | 无进程可取消 → 静默成功 |
| `cli_report.cpp:135` | `(void)level;` 丢弃级别，过滤只在核心侧发生 |
| `candidateselector.cpp:1260-1375`（qex 路径） | 覆盖质量不达标也不回退 legacy（只判非空） |

**公理二判据**：每一次静默降级都把"判断成本"从代码转移到了使用者的经验里——这正是信息量 I 的定义。

### 5.6 契约重复清单（8 组）

1. **参数契约 5 份**（71/69/67/60 + Go 12）：§3.3。
2. **camel + snake 双拼写 53 对**（`cli_report.cpp:422-510`），契约只登记 3 个。
3. **"同一 chart" 3 份定义**：cover `0.05`（`quadparameterizer.cpp:913`）、pack `0.25×cell`（`uvcharts_pack.cpp:122`）、stats/island `1e-6`（`uvcharts_internal.h:534,608`）。
4. **"UV 重叠" 2 份实现**：`meshmetrics_internal.h:314`（给修复用）与 `uvcharts_stats.cpp:67`（给报告/门禁用），靠注释人工对齐。
5. **角度单位 6 处 3 种**（度 / 弧度 / 包含角）+ 2 套 clamp 区间：`autoremesher_internal.h:107`、`autoremesher_prepare.cpp:151-155`、`isotropicremesher.cpp:43`、`parameterizer.cpp:379`、`uvunwrap.cpp:1078`、`quadextractor_surface.cpp:211`。
6. **"闭合输入"判定 2 处**：pipeline 用 `boundaryLoops≤0 && boundaryEdges≤8`（`autoremesher.cpp:539-543`），extract 只看开关（`holes.cpp:99`）。
7. **"失败" 4 种载体**：`fprintf`、`*error`、`writeObj`、`errorEvent`，无统一错误类型。
8. **三角形假设 44 处**：`SurfaceMesh` 是三角容器，`extract/` 下 44 处字面 `% 3`（`qexextractor.cpp` 41 处）。

### 5.7 治理与文档漂移

- **9 道门不在 CI**（`capability_gate`、`check_v16_contract`、`uv_accept`、`retest_matrix`、`glb_quads`、`build_manifest --verify`、锚点确定性、`ci/lint.sh`、bench 构建）。
- **4 道能力验收门全部不在 CI**：`grep .github/workflows` 对四个脚本 **0 命中**。
- **文档一致性 0 道门**，而 18/25 行已漂移；两道门（`check_v16_contract.py:194` 仍强制 `texelPerQuad>=16`，`uv_accept.py:10-15` 声明该要求已撤销）**互相矛盾**且都不在 CI。
- **`docs/` 被 `.gitignore:82` 忽略**：4 份架构级计划文档未入 git（含 `quad-budget-drift` 与三份中文计划），而 `docs/cli-contract.json`、`cli-help.txt` 是 CI 的必需输入，靠 force-add 存活。
- **bench 是第四套参数集**，且 `bench/main.cpp` 与 `build/pristine/bench/main.cpp` 差 114 行、缺 8 个参数 → A/B 基线不成立。
- **README 的架构表**写 core 在 `src/AutoRemesher`，实际是 `src/core/`（该路径不存在）。

### 5.8 信息量最贵的五处（排序）

1. **DP2 的预算闭环**（环 A + 环 B 的交点）：一处代码承担两个上游不确定性，且用 4 次采样掩盖。
2. **DP5 的 32 成员 + 10 TU 状态机**（13 个维护点、1 次性前置条件）：改任一 pass 要同时读 4 处注释里的顺序约束。
3. **DP10 参数契约面**（5 份真相、一个 knob 13 处触达、3 个默认值）。
4. **DP-PL-12 打分快照**（报告与交付物不同源）。
5. **治理门与 CI 的脱节**（4 道验收门无人执行，文档 0 门）。

---

## 6. Step 5：Zigzag 分层治理与重构路线

### 6.0 排序原则

**先破环（公理一），再降噪（公理二）**。判断"是否值得做"的成本函数是：**消除的耦合链数 ÷ 改动文件数**，并要求每一步都能用现有门或新增断言证明等价。

另外三条自我约束（防止把审计做成重构狂欢）：

- **不追求纯下三角**（§4.2）：这个域的 FR 是承诺、DP 是阶段，两者天然横切。
- **不拆更细的模块**：R8 已经满足（除 `cli_mesh_io.cpp` 1284/1500），继续按文件切分只会把耦合推得更深。
- **不动公开签名**：42 个 setter、35 个 getter、`remesh/finalize`、4 个 CLI 已消费的 JSON 块保持向后兼容，新增一律走"可选参数/新字段"。

### 6.1 P0：破环 + 止血（详细执行版见 `P0-REFACTOR-PLAN.md`）

| # | 目标 | 破的环 | 解耦 DP（新增的显式契约） | 改动面 | 验收 |
|---|---|---|---|---|---|
| **P0-1** | 预算标定外置 | **环 B** | `BudgetCalibration{ efficiency, tolerancePct, source }` + 把 `CoverBudgetReport` 接进报告 | `parameterizer.cpp:442-447`（字面量 `0.955` → 成员）、`parameterizer.h`（3 行）、`autoremesher.cpp` 一处中继、`cli_report.cpp` 新增一个 JSON 块 | `budget_err_pct ≤ tolerance` 于全部锚点；报告出现 `extraction_efficiency` 与 `budget_attempts`；不开 `AR_TRACE_EXACT_TARGET` 也能诊断 |
| **P0-2** | 后处理幂等 + 打分回填 | **环 C** | `PostProcessPolicy`（值对象）+ `PostProcessApplied`（幂等标记） | `autoremesher.cpp:1099-1146/1198-1244`、`candidateselector.cpp:246-250`；签名不变 | `auto_select.candidates[winner].quads == topology.faces`；二次 `finalizePostProcess()` 字节相同；三组 sha 锚点不变 |
| **P0-3** | 参数单真值 | **环 D** | `cli_spec.{h,cpp}` 单一 FlagSpec 表 → 生成 `--help` 与 `cli-contract.json` | 新增 2 文件 + `cli_args.cpp` 三个入口 + `CMakeLists.txt:101-105` | 71 个拼写与 `kUsage` 逐字节不变；新增断言 `parseArgs ⊆ spec ⊆ contract`（当前会红 11 个） |
| **P0-4** | 门注册表 + CI 补位 | **环 E** | `tools/gates/manifest.json` + `tools/gates/run.py` 单入口 | 新增 2 文件 + `.github/workflows/gates.yml` | `run.py --gate structure` 与今日两条命令逐字一致；每条 negative 必非 0；"manifest 有但 CI 未引用"报错 |
| **P0-5** | GUI 崩溃与取消语义 | （与 AD 正交，但同级） | `Job` 单一状态权威 + 通道单持有者关闭 | `manager.go`、`handlers.go:120-147`、`sse.go:35-76`、`app.js:424-438` | `go test ./...` 全绿；新增 `stop-while-running`（`-race` ×200）与 `cancel-before-cmd-start` |

**P0-1 的 AD 论证**（最关键的一条）：环 B 的反馈边是"`0.955` 隐含了提取器的行为"。这里有一个几乎零成本的破环点：`QuadParameterizer::parameterize` **本来就有** `extractionEfficiency` 形参（`quadparameterizer.h:99`），只是调用方（`param/parameterizer.cpp:447`）传的是字面量。所以破环不需要新接口，只需要三步：

1. 把字面量换成可注入的成员（`Parameterizer::setExtractionEfficiency`，值来自 pipeline 的 `BudgetCalibration`）；注意 `m_extractionEfficiency` 与 `setExtractionEfficiency` 现在**全仓无调用者**——两条入口，一条在用、一条是死路。
2. 把 `CoverBudgetReport`（attempts / diverged / clamped / efficiency）接出到报告。这个结构**被计算、被保存、然后被丢弃**：`budgetReport()` 的消费者是 0。这正好解释了为什么 `AR_TRACE_EXACT_TARGET` 必须存在——唯一能看见 4 次采样的通道是日志。
3. 新增建议码 `budget_calibrated`：当 `|budget_err_pct| > tolerance` 时明确说"标定值可能需要更新"，而不是只说"面数超了"。

这一步同时满足两条公理：依赖从"隐式常数"变成"显式输入"（公理一），诊断信息从"要开环境变量才看得见"变成"一等字段"（公理二）。**预计 5 个文件、约 80 行。**

**P0-2 的 AD 论证**：`remesh()` 与 `finalizePostProcess()` 现在的关系是"后处理既是末端观测、又是可重复服务"，而 `AutoSelectResult::scores` 是值拷贝、冻结在 finalize 之前。修复只需把"哪些步骤已应用"变成显式状态（`PostProcessApplied`），并在 finalize 后回填胜者分数。**这条不只是架构债，它已经产生错误输出**：开启 `--symmetry` 时，`auto_select` 报告的候选面数与交付面数描述的不是同一个网格。

**P0-5 的性质**：与公理化设计无关，是并发缺陷——`send on closed channel` 会让整个 GUI 进程 panic（作业与 HTTP 服务一起死）。放进 P0 是因为它与 P0-3 共用 `params.go` 的改动窗口，且是当前唯一的进程级崩溃路径。

### 6.2 P1：降噪（消除信息量，不新增抽象层）

| # | 项 | 消除的坏味道 | 来源 |
|---|---|---|---|
| P1-1 | 顶点 + UV 合成单一 `RemeshedVertex` 容器，新增/删/重排只走 3 个方法 | 13 个手工维护点、失步即清表 | extract 候选 1 |
| P1-2 | "chart 身份"成为 param 的一等输入；`measureLayoutOverlap` 与 `collectUvStats` 合并 | 3 份 chart 定义、2 份重叠实现 | extract 候选 2 |
| P1-3 | `ExtractionOptions` / `PostProcessOptions` 值对象，替掉 25 行 relay 与 10 处"只上不下" | 18 个泄漏旋钮、双份默认值 | pipeline R2 |
| P1-4 | **环 A**：`ScalingPlan / BudgetPlan` 显式化，cover 变成 `(plan, calibration)` 的纯函数 | 环 A、16 参签名 | 本报告 §4.3 |
| P1-5 | `effective_params` 覆盖断言：下发集合 ⊇ 回显集合（当前漏 7 个） | 报告不可复现一次运行 | cli 链 2 |
| P1-6 | 静默降级 → 显式失败（至少 UV 清表、pack 空返回、材质 -1 三处） | 9 处静默降级 | §5.5 |
| P1-7 | GUI 参数表驱动 + 生成 `Args()`，加"GUI ⊆ CLI spec"断言 | 16×3 三重定义、6 处已发生的静默失效 | gui R2 |
| P1-8 | `extract()` 的单次性前置条件显式化（入口清零或 `enum class Phase` 状态机） | 每实例只能调一次 | extract §5.1 |

### 6.3 P2：收尾

- 26 个 `include/AutoRemesher/*` 转发壳收成 1 个聚合头，随后删掉 `check_boundaries.py` 里"跟随转发链"的 40 行逻辑。
- `SurfaceMesh` 的"三角容器"前提显式化（`class TriMesh` 或文档化约束），消掉 44 处字面 `% 3`。
- `docs/` 入 git（修 `.gitignore:82`）；文档一致性门接入 CI（README 路径、4 份计划文档的"已实现/未实现"标记）。
- bench 与 CLI 共用 `cli_spec`，消除第四套参数集。
- 统一错误类型（`fprintf` / `*error` / `errorEvent` 四种 → 一种 `Error{code,message,field}`）。

### 6.4 安全修改顺序（下三角部分 + 必须同改的簇）

**可以独立修改的（层序由 `check_boundaries.py` 保证，向下只读）**

```
base → geom → numeric → field → cover → param → extract → pipeline → cli → gui
```

只要不改变跨层契约（结构体字段、函数签名、JSON 键），每层都可以单独提交、单独回归。这是当前设计**真实拥有的**资产，不要破坏它。

**必须同改的 6 个簇（改动时必须一起 review，否则静默失效）**

| 簇 | 成员 | 为什么必须同改 |
|---|---|---|
| C-A | cover 预算环 + `param 的 0.955 字面量` + pipeline 中继 | 环 A/B：三处共同定义一个承诺 |
| C-B | `candidateselector` + `cli/main.cpp:176-230` 的 configure lambda + `finalizePostProcess` | 环 C：打分口径与交付物必须同源 |
| C-C | `parseArgs` + `kUsage` + `cli-help.txt` + `cli-contract.json` + `params.go` + `bench/main.cpp` | 5 份参数真相 |
| C-D | `quadextractor.h` 成员 + 13 个 UV 记账点 + 13 个 `rebuildHalfEdges` 点 | 同长/重建是隐式契约 |
| C-E | `configureRemesher` 的 42 个 setter + `effectiveParamsJson` 的 34 键 | 下发必须 ⊇ 回显 |
| C-F | `docs/` 与 `.gitignore:82` | 文档不入库，任何"改了文档"的提交都不存在 |

### 6.5 重构后的期望设计矩阵（证明环消失，且不增信息量）

P0 + P1 之后的目标形态（粗体 = 该 FR 的 **owner DP**，其余 = **显式声明的交叉点**）：

| FR | owner | 显式交叉点（值对象/参数，不再是共享可变状态） |
|---|---|---|
| FR1 输入解析与度量 | **DP1** | — |
| FR2 预算可控 | **DP_plan**（预算计划） | DP_cal（标定值）、DP5（实测产出，单向测量） |
| FR3 特征与边界保持 | **DP3** | DP5（`ExtractionOptions.sharpEdge` 显式传参，单一单位） |
| FR4 引导场生效 | **DP4** | DP_plan（`ScalingPlan` 显式交接） |
| FR5 拓扑质量 | **DP5** | DP2（`QuadLayoutInput` 值对象） |
| FR6 多壳体与孔洞 | **DP6** | DP5（`MeshView` 只读视图） |
| FR7 UV 可打包 | **DP7** | DP5（`RemeshedVertex` 单一容器） |
| FR8 对称性 | **DP8** | DP5（`QuadMeshView` + 显式 `materialIds` 参数） |
| FR9 可观测与报告 | **DP9** | DP1/DP5/DP6（只读 `RunReport` 快照） |
| FR10 契约与选优 | **DP10** | DP9（`CandidateScore` 来自 `RunReport`）、DP5 |

**环消失的证明**：目标形态里每条依赖都是"上游产出 → 值对象 → 下游消费"，方向唯一；两个新增 DP（`DP_plan`、`DP_cal`）只被 FR2/FR4 读、不被任何 DP 写，因此**依赖图上不存在闭路径**。环 A 的反馈边（cover 内嵌密度场语义）由 `ScalingPlan` 切断；环 B 的反馈边（cover 内嵌产出率）由 `BudgetCalibration` 切断；环 C 的反馈边（打分快照 vs 交付物）由 `PostProcessApplied` + 回填切断。

**信息量对比（可测量的目标）**

| 指标 | 现在 | 目标 | 验证方式 |
|---|---|---|---|
| 新增一个 knob 的触达点 | **13** | **3**（spec 表 + owner setter + 生成物） | `grep` 该 knob 名，数文件 |
| flag 清单份数 | 5（71/69/67/60/12） | **1**（spec）+ 生成物 | 生成后与旧 `--help` 空 diff |
| 行为型环境变量 | 4 | **1**（只留 trace 类） | `grep getenv` |
| 静默降级点 | 9 | **3**（都带 `lastError` 或统计字段） | 新增负例测试 |
| "反了会坏"的顺序注释 | 4 处 | **1 处**（其余由 `enum class Pass` 或值对象表达） | 代码审阅 |
| 下发 ⊇ 回显 | 漏 7 个 | **0** | 结构性断言 |
| 文档/契约漂移 | 11 flag + 18/25 行 | **0** | `docs-consistency` 门 |
| 环 | **5 条** | **0 条** | 依赖图 DAG 检查（可脚本化） |

**刻意不追求的**：纯下三角矩阵；每 FR 一个 DP；把 989 行的 `remesh()` 拆成 5 个服务；引入依赖注入框架。这些都会把信息量 I 推高（更多间接层、更多配置），属于公理二明确反对的方向。

### 6.6 分阶段验收门

| 阶段 | 必须通过 | 新增断言 |
|---|---|---|
| P0-1 | `docs/regression-anchors.json` 三组 sha 不变；`smoke_cli` / `smoke_contract` 全绿 | `budget_err_pct ≤ tolerance`；报告含 `extraction_efficiency` |
| P0-2 | 同上 + `--symmetry x` 用例的材质不丢 | `auto_select.candidates[winner].quads == topology.faces`；二次 finalize 幂等 |
| P0-3 | `--help` 与旧快照空 diff；71 拼写不变 | `parseArgs ⊆ spec ⊆ contract`（当前红 11） |
| P0-4 | `run.py --gate structure` exit 码与今日一致 | manifest 覆盖 CI；negative 全非 0 |
| P0-5 | `go test ./...` 全绿 | `-race` 下的 `stop-while-running` ×200 |
| P1 | 每项独立回归 | 见 §6.5 的"验证方式"列 |

---

## 7. 附录

### A. 证据索引

| 主题 | 位置 |
|---|---|
| 分层强制 | `tools/check_boundaries.py:6-33`（层序与规则）、`:219-230`（R2 实现） |
| 转发壳 | `include/AutoRemesher/*`（26 个，每个一句 `#include`） |
| 预算闭环 | `quadparameterizer.cpp:1160-1290`、`quadparameterizer.h:51-71`、`parameterizer.cpp:442-447` |
| 产出率标定 | `quadparameterizer.h:62/99/123`、`quadparameterizer.cpp:1213/1265/1394-1410` |
| 打分与后处理 | `candidateselector.cpp:118-152,249-250`、`autoremesher.cpp:914/1099-1146/1198-1244` |
| 提取器状态机 | `quadextractor.h:39-619`、`quadextractor_internal.h`（fan-in 10） |
| UV 记账 | `quadextractor.h:458-613`、`quadextractor.cpp:329-333` |
| 契约面 | `cli_internal.h:73-192`、`cli_args.cpp:148-551,552-930`、`docs/cli-contract.json`、`params.go:29-287` |
| 环境变量 | `quadextractor.cpp:92`、`quadparameterizer.cpp:857/1054/1070/1215/1365/1375`、`autoremesher.cpp:718`、`constrainedleastsquares.cpp:473` |
| 静默降级 | `cli_mesh_io.cpp:168,172`、`logging.h:66-75`、`uvcharts_pack.cpp:49-73`、`autoremesher_internal.h:318-320` |
| 治理 | `.github/workflows/gates.yml`、`ci/lint.sh`、`.gitignore:82`、`tools/boundary_baseline.json` |
| GUI 并发 | `manager.go:159-166,209-219,555-558`、`sse.go:35-76` |

### B. 待核实（跨五个审计汇总）

| # | 待核实项 | 需要看什么 |
|---|---|---|
| 1 | 三组 sha 锚点属于哪次构建、是否进 CI | `docs/regression-anchors.json` 与 `gates.yml`（当前无对应 job，输入在仓库外） |
| 2 | `optimizeLocalTopology` 的接受准则与 `collapses` 的启发式是否互相抵消 | `quadextractor_optimize.cpp:43-200`、`quadextractor_collapses.cpp:39-200` |
| 3 | `triangleCharts` 是否有消费者（cover 自述 extractor 尚未消费） | 全仓 `grep triangleCharts` |
| 4 | `budgetReport()` 是否真的 0 消费者 | 全仓 `grep budgetReport`（我抽到 9 处，全在 `quadparameterizer.{h,cpp}`） |
| 5 | GUI 的 Windows 强杀清理路径是否漏 `.tmp` | 实测 `taskkill` 后目录 |
| 6 | `bench/main.cpp` 与 `build/pristine` 版的 114 行差异是否影响 A/B 结论 | 两文件 diff |
| 7 | `m_singularVertices` 在各 pass 中是否被读取 | 逐个 TU grep |
| 8 | `--auto-select` 下"整网 UV 兜底"是否可达（`AR_LEGACY_UV` 之外） | `autoremesher.cpp:718-760` 的分支条件 |

### C. 复现命令

```powershell
python tools/check_boundaries.py .          # checked 72 files, 0 violation(s) / exit 0
python tools/gen_sources.py --check         # up to date: 34 sources / exit 0
python audit/include_graph.py               # 模块边、0 向上边、internal 头 fan-in
python audit/counts.py                      # 42 setter / 67 Options / 71 flag / 72 契约键
python audit/triangulate.py                 # placed 1/10, triangulable = False
```

### D. 五个分层 findings 的导航

| 文件 | 内容 | 直接可用的结论 |
|---|---|---|
| `audit/findings-pipeline.md` | 14 FR × 14 DP、6 条链、13 条前置条件、并发契约 | 两个不可三角化证明；环 C；18 个泄漏旋钮 |
| `audit/findings-extract.md` | 3 张矩阵、6 条链、契约重复 6 组 | UV 记账 13 点；chart 三份定义；qex/legacy 双实现 |
| `audit/findings-cli.md` | 12 FR × 22 DP、7 条链、4 份 flag 清单 | 11 个未入契约的 flag；7 个未回显的 knob；42 setter vs 6 字段 |
| `audit/findings-gui.md` | 15 FR × 15 DP、8 条链、6 处已验证的静默失效 | `send on closed channel`；paramsWire 缺字段；无超时 |
| `audit/findings-gov.md` | 10 FR × 18 DP、门→FR 覆盖矩阵、漂移 18/25 | R2 零判别力的论证；9 道门不在 CI；docs 未入库 |
| `audit/evidence/measurements.md` | 本报告的全部机器可验证数字 | 可直接复跑 |


