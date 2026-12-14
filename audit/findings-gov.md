# 治理门 / 构建路径 / 文档声明 审计（task-5 · gov）

> 状态：2026-11 快照 / 对应 2026-11-27 工作树 / 历史记录（FR-1..FR-10 图例仍被 `tools/gates/manifest.json` 引用）

> 范围：`tools/`（10 个顶层 py + `metrics/` 3 个 py + baseline）、`ci/`、`.github/workflows/`、`scripts/`、`bench/`、根 `CMakeLists.txt`、`cmake/core_sources.cmake`、`docs/*`、`README.md`、`CHANGELOGS.md`。
> 方法：MIT 公理化设计（四域只取 FR/DP；公理一查独立性；公理二查信息量；之字形分解）。
> 约定：本文所有结论带 `file:line`；无法证实的写 `[待核实]`。

**本层结论（先行）**：本层评级 **严重耦合**。10 条治理 FR 由 18 个 DP 承担（DP > FR：冗余），但其中 2 个 DP 是神枢轴（`gates.yml` 触达 9/10 FR，`docs/*.md` 触达 7/10 FR），10×18 矩阵无法经行列重排成下三角 —— 存在 `DP-15↔FR-5↔DP-19↔FR-6↔DP-15` 型环。R2 只锁 include 的**层序**，而本仓 **upward include 实测 = 0 条**（我实算了全部 ~100 条模块边），所以 R2 是「空转通过」而非强约束；真正的功能耦合全部发生在 R2 视野之外：同模块多 TU 共享可变头（5 个 `*_internal.h`）、裸指针传出参（`qexextractor.cpp:203`）、双拼写 JSON（53 对）、5 份互不相等的「参数集真值」、4 份未入 git 的计划文档。

---

## 1. 层概览

### 1.1 文件清单与本层职责

本层不管重网格算法，只管「什么算合法、什么算交付、谁说了算」。共 56 个受审计文件、11 929 行（`docs/cli-help.txt` 184 行、`docs/cli-protocol.md` 520 行、`tools/metrics/README.md` 413 行均计入）。

| 组 | 文件 | 行 | 本层职责（FR 归属见 §2） |
|---|---|---|---|
| 结构门 | `tools/check_boundaries.py` | 345 | R1–R8 八条规则，唯一机器强制的分层约束 |
|  | `tools/boundary_baseline.json` | 8 | R4/R8 棘轮的账本（当前 `r8_exempt_files` 为空） |
| 源清单 | `tools/gen_sources.py` | 74 | 由 `src/core/` 生成 `cmake/core_sources.cmake` |
|  | `cmake/core_sources.cmake` | 38 | 34 条核心源，禁 glob |
| 构建 | `CMakeLists.txt` | 133 | 唯一主干：`autoremesher_core` + `autoremesher` |
|  | `scripts/build_cli.bat` / `build.bat` / `build_topo_build.bat` | 17 / 25 / 4 | 三个 Windows 包装器 |
| CLI 契约 | `tools/smoke_cli.py` | 259 | JSON 信封断言（行为） |
|  | `tools/smoke_contract.py` | 267 | 帮助文本 + 字段名契约（形状） |
|  | `docs/cli-contract.json` / `docs/cli-help.txt` | 515 / 184 | 契约真值 + 帮助快照 |
| 验收门 | `tools/capability_gate.py` | 589 | R1–R11 双侧验收（CLI 报值 vs 独立复算） |
|  | `tools/check_v16_contract.py` | 237 | R14/R16/R17/R18/R19 |
|  | `tools/uv_accept.py` | 203 | R7/R18/R19/R22 UV 接受线 |
|  | `tools/retest_matrix.py` | 169 | 8 组矩阵复测 + 字段名快照 |
|  | `tools/glb_quads.py` | 119 | `AR_quads` 块读取器 |
| 指标域 | `tools/metrics/{mesh_metrics,emit_comparison,test_metrics}.py` | 1497 / 1018 / 365 | numpy 指标 + 自检（10 个 selfcheck json） |
|  | `docs/regression-anchors.json` | 75 | 3 资产 × 5 次的 sha256 锚点 |
| 身份 | `tools/build_manifest.py` + `dist/manifest.jsonl` | 201 / 2 条 | SHA256 → commit 账本，`--verify` 复算 |
| 编排 | `.github/workflows/{gates,development,release}.yml` | 111 / 54 / 154 | 谁在什么时候跑哪些门 |
|  | `ci/lint.sh` | 6 | 未锁版本的 clang-format |
| 影子 | `bench/CMakeLists.txt` / `bench/main.cpp` / `bench/README.md` | 50 / 362 / 182 | 第四套参数集 + 第二套构建 |
| 叙述 | `docs/` 4 份中文计划 + `cli-protocol.md` + `quad-budget-drift` + `README.md` + `CHANGELOGS.md` | 213 + 543 + 249 + 315 + 520 + 414 + 214 + 343 | 架构与验收的「文档真值」 |
| 备注 | `scripts/budget_preflight.py` | 87 | Blender 侧预检，硬编码仓库绝对路径（`:84-86`） |
| 影子治理 | `.agents/`（13 个 `.sh` + 3 个 `.py`，另 `research/` 探针） | — | 门的负例、字节等价门、确定性采样；`git ls-files .agents` = 0 |

### 1.2 两道门的实跑真值（必答 Q1）

    $ python tools/check_boundaries.py .
    checked 72 files, 0 violation(s)
    EXITCODE=0
    $ python tools/gen_sources.py --check
    up to date: 34 sources
    EXITCODE=0

原样记录，**两者一致、均为 0**。口径注解：`check_boundaries` 数 72 个文件（`src/core` 67 + `src/cli` 5，`iter_sources` 递归 `os.walk`，`check_boundaries.py:173-181`）；`gen_sources` 数 34 个 `.cpp`（`gen_sources.py:17-26`）。二者对「源树」的定义**不同**：前者递归、后者 `os.listdir` 非递归（`gen_sources.py:23`）—— 见 §4 CL-2。

实跑补充真值（本轮我执行得到的）：

| 命令 | 结果 |
|---|---|
| `python tools/check_boundaries.py .` | 0 violation，退出码 0 |
| `python tools/gen_sources.py --check` | up to date: 34，退出码 0 |
| `python tools/capability_gate.py --exe build/cli/dist/autoremesher.exe --input nope.obj` | 退出码 1，summary `{'FAIL': 7, 'SKIP': 24, 'PASS': 3}` |
| `python tools/metrics/test_metrics.py` | **退出码 1**：`ModuleNotFoundError: No module named 'numpy'`（`test_metrics.py:16`） |
| `build/cli/dist/autoremesher.exe --version` | `AutoRemesher 1.2.0+v1.2.0-r6r10-7-g113f155-dirty Nov 26 2026 ... 2155520 B` |

### 1.3 跑通全部门的成本（必答 Q7 的后半）

新贡献者需要的前置依赖：**Python 3.12**（其中 metrics 门另需 numpy 2.3.5，见 `gates.yml:109`，但**全仓没有 `requirements*.txt`**，我实测 `grep -r requirements` 为空）、**CMake 3.20+**（`CMakeLists.txt:1`）、**MSVC 或 GCC**、**vendored TBB 先构建一遍**（`CMakeLists.txt:26-28` 找不到头就 FATAL_ERROR）。之后 CI 里的 5 条命令可跑（§3.3）。

但有 6 个门**在干净 clone 上根本跑不了**，因为它们要的网格资产不在库里（`git ls-files` 中 `.obj/.stl/.glb/.fbx` 计数 = **0**）：`capability_gate.py:316-317`（`--exe/--input` required）、`check_v16_contract.py:19-20`（文档示例指向 `build/req20261117/rp_prep_solid.obj`）、`uv_accept.py:79-80`（`--asset NAME=PATH`）、`retest_matrix.py:130-132`、`glb_quads.py:97`、`build_manifest.py:115-117`。这些资产的实际位置是仓库外的 `/e/ComfyUI-aki-v3/zcode_work/char3d/remesh`（`.agents/anchor_sweep.sh:4`、`.agents/equiv_gate.sh:4`）。

结论：**5 步可跑 5 个门；另外 6 个门不可复现**（不是「步骤多」，是「输入不存在」）。

---

## 2. FR / DP 提取表

FR = 治理系统必须保证的事；DP = 承担它的物理载体。

### 2.1 FR

| ID | 描述 | 物理载体（证据） |
|---|---|---|
| FR-GOV-1 | 分层方向约束：下层不得 include 上层 | 机器：`check_boundaries.py:215-230`（R2）；常量：`check_boundaries.py:44`；书面：`docs/算法改进计划_20261125_v1.md:154` |
| FR-GOV-2 | 单文件规模预算（1500 行，棘轮） | `check_boundaries.py:70`（`SIZE_WARN=1500`）、`:271-291`（R8）、`boundary_baseline.json:7`（豁免表空） |
| FR-GOV-3 | 库侧零直接输出（棘轮） | `check_boundaries.py:240-244`（按模块计数）、`:264-269`（对账）；账本 `boundary_baseline.json:2-6` |
| FR-GOV-4 | 源清单与构建同步，禁止 glob 漂移 | `gen_sources.py:1-8`（理由）、`CMakeLists.txt:43-46`、`bench/CMakeLists.txt:15-20` |
| FR-GOV-5 | CLI 接口契约稳定（flags + JSON 字段名/形状） | `smoke_contract.py:2-13`、`docs/cli-contract.json`、`docs/cli-help.txt`；发射端 `src/cli/cli_report.cpp` |
| FR-GOV-6 | 交付物身份可追溯（sha256 ↔ commit ↔ 构建时间） | `build_manifest.py:1-16`、`dist/manifest.jsonl`、`smoke_contract.py:247-252` |
| FR-GOV-7 | 质量指标与确定性可复现 | `tools/metrics/*`、`test_metrics.py`、`docs/regression-anchors.json` |
| FR-GOV-8 | 验收标准可判定（overlap/seams/texel/budget/确定性） | `capability_gate.py:1-17`、`check_v16_contract.py:2-22`、`uv_accept.py:2-29`、`docs/能力改进计划_R1-R12_v1.md:428-438` |
| FR-GOV-9 | 构建可复现（Win/Linux/macOS，CLI+GUI） | `CMakeLists.txt`、`release.yml:29-133`、`README.md:36-74` |
| FR-GOV-10 | 文档声明与实现一致 | 唯一载体 `docs/*.md`（`docs/技术方案…:29-70`、`docs/算法改进计划…:151-157`、`docs/能力改进计划…:105-120`、`README.md:18-34`） |

### 2.2 DP

| ID | 描述 | 物理载体（证据） |
|---|---|---|
| DP-GOV-1 | R2 include 层序判定器 | `check_boundaries.py:207-238`，转发壳解析 `:119-146` |
| DP-GOV-2 | R4 输出棘轮 + 账本 | `check_boundaries.py:240-269`；`boundary_baseline.json` |
| DP-GOV-3 | R8 行数棘轮 | `check_boundaries.py:271-291` |
| DP-GOV-4 | 生成式源清单 + `MODULE_ORDER` 常量 | `gen_sources.py:14,23`、`cmake/core_sources.cmake:3-37` |
| DP-GOV-5 | 26 个转发壳 + `MODULES` 常量 | `include/AutoRemesher/*`（26 个，各 1 条 include，均 1136 B 为 license，最小 39 B）、`check_boundaries.py:44` |
| DP-GOV-6 | 行为冒烟（信封/quiet/exact/对称） | `smoke_cli.py:117-247` |
| DP-GOV-7 | 形状契约（help 快照 + 字段路径 + R1-R22 覆盖） | `smoke_contract.py:83,95-134,174-213`；`docs/cli-contract.json`（60 flags / 112 字段 / 23 rounds） |
| DP-GOV-8 | 双侧验收矩阵（R1-R11） | `capability_gate.py:277-568` |
| DP-GOV-9 | v1.6 门限（margin/seam/split） | `check_v16_contract.py:100-206` |
| DP-GOV-10 | UV 接受线（R19/R22） | `uv_accept.py:38-41,148-176` |
| DP-GOV-11 | 复测矩阵 + 字段名快照 | `retest_matrix.py:25-34,77,104-108` |
| DP-GOV-12 | 指标域 + 自检 | `tools/metrics/`（`mesh_metrics.py` 1497 行、`test_metrics.py` 12 个 `def test_`） |
| DP-GOV-13 | 确定性锚点账本 | `docs/regression-anchors.json`（3 cases，`distinct_sha=1`） |
| DP-GOV-14 | 身份账本 | `build_manifest.py`、`dist/manifest.jsonl`（2 条，2 个 `dist/*.exe` 共 3.8 MB 入库） |
| DP-GOV-15 | CI 编排 | `gates.yml:24-111`、`development.yml:16-54`、`release.yml:28-154` |
| DP-GOV-16 | 影子构建 + 第四参数集 | `bench/CMakeLists.txt:12-50`、`bench/main.cpp:195-266,339`、`bench/build_pristine.bat:8-10` |
| DP-GOV-17 | 叙述真值（6 份 md） | `docs/*.md`、`README.md`、`CHANGELOGS.md` |
| DP-GOV-18 | 并行临时门 | `.agents/`：13 个 `.sh` + 3 个 `.py`，全部 `git ls-files .agents` = 0 |
| DP-GOV-19 | 双拼写发射器 | `src/cli/cli_report.cpp:422-510`（53 对 camel+snake） |

---

## 3. 层内设计矩阵

### 3.1 矩阵（行 = FR，列 = DP；X = 修改该 DP 会破坏该 FR 的正确性或契约）

| FR \ DP | 1 R2 | 2 R4 | 3 R8 | 4 gen_src | 5 转发壳 | 6 smoke_cli | 7 smoke_contract | 8 cap_gate | 9 v16 | 10 uv_accept | 11 retest | 12 metrics | 13 anchors | 14 manifest | 15 CI | 16 bench | 17 docs | 18 .agents | 19 双拼写 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| FR-1 层序 | X |  |  | X | X |  |  |  |  |  |  |  |  |  | X |  | X | X |  |
| FR-2 预算 |  |  | X | X |  |  |  |  |  |  |  |  |  |  | X |  |  | X |  |
| FR-3 零输出 | X | X |  |  |  |  |  |  |  |  |  |  |  |  | X |  |  | X |  |
| FR-4 源清单 |  |  |  | X |  |  |  |  |  |  |  |  |  |  | X | X | X |  |  |
| FR-5 CLI 契约 |  |  |  |  |  | X | X | X | X | X | X |  |  |  | X |  | X |  | X |
| FR-6 身份 |  |  |  |  |  |  | X |  |  |  |  |  |  | X | X |  | X |  |  |
| FR-7 指标复现 |  |  |  |  |  |  |  |  |  |  | X | X | X |  | X |  | X |  |  |
| FR-8 验收判定 |  |  |  |  |  |  |  | X | X | X | X |  |  |  | X |  | X |  |  |
| FR-9 构建复现 |  |  |  | X |  |  |  |  |  |  |  |  |  |  | X | X | X |  |  |
| FR-10 文档一致 |  |  |  |  |  |  |  |  |  |  |  |  |  |  |  |  | X |  |  |

列和（DP 触达几条 FR）：**15 CI = 9**、**17 docs = 7**、4 gen_src = 4、18 .agents = 3、11 retest = 3、19 双拼写 = 1、2 R4 = 1、3 R8 = 1、5 转发壳 = 1、13 anchors = 1、14 manifest = 1。
行和：FR-5 = 9、FR-1/2/3/4/6 各 4、FR-7/8/9 各 5、**FR-10 = 1（且那唯一一个是没有任何执行器的 docs 自己）**。

### 3.2 逐条 X 的判定理由

**FR-1（层序）**
- ×DP-1：R2 本体，`check_boundaries.py:215-230`。
- ×DP-4：`gen_sources.py:14` 复制了 `MODULE_ORDER`，`check_boundaries.py:44` 有另一份 `MODULES`；改层序必须同时改两处 + `docs/算法改进计划…:154` 的第三份。
- ×DP-5：R2 只认转发壳（`check_boundaries.py:215-222`），26 个壳的 `#include` 指向即层序判定输入；壳里指向哪个文件就直接决定 rank。
- ×DP-15：CI 是它唯一的执行者（`gates.yml:35-36`）。
- ×DP-18：R1/R2/R3/R4/R6/R7/R8 的**唯一负例**在 `.agents/gate_negative.sh:14-48`，未入 CI，且无 R5 负例（`:37-39` 只测 R6）。
- ×DP-17：`docs/算法改进计划…:154` 把层序写成文档契约。

**FR-2（预算）**
- ×DP-3：规则本体；×DP-4：拆出的新文件不进 `core_sources.cmake` 就链接失败，故「拆文件」与「源清单」被强制绑在一起（`CMakeLists.txt:46-55` 只吃生成清单）。
- ×DP-15：CI 执行；×DP-18：`:46-48` 是 R8 唯一负例。

**FR-3（零输出）**
- ×DP-1：R4 计数与 R2 解析在**同一个循环**里（`check_boundaries.py:200-244`），改 R4 的注释剥离规则会同时动 R2 的 include 解析。
- ×DP-2：账本本身就是棘轮；`--write-baseline` 一条命令即可整表抬高（`check_boundaries.py:326-328,335-338`）。

**FR-4（源清单）**
- ×DP-4/15 直接；×DP-16：`bench/CMakeLists.txt:16` 复用同一生成清单（这是 bench 唯一做对的地方）；×DP-17：`docs/算法改进计划…:156` 把「运行 gen_sources.py」写成流程契约。

**FR-5（CLI 契约）**
- ×DP-6：行为断言（`smoke_cli.py:134-137` 列 16 个必在 key）。
- ×DP-7：形状断言，`smoke_contract.py:180` 只做「契约 ⊆ help」单向。
- ×DP-8/9/10/11：四个门各自硬编码字段名（`capability_gate.py:532` 读 `effective_params`、`check_v16_contract.py:161-173`、`uv_accept.py:41`、`retest_matrix.py:104-108`）。
- ×DP-19：字段名的第二份真相就在发射端。
- ×DP-15/17：编排与文档。

**FR-6（身份）** ×DP-7（`smoke_contract.py:247-252` 断言 `build.describe` 非 unknown）、×DP-14、×DP-15（`--verify` 无执行器）、×DP-17（版本号三处不一致，见 §5.7）。

**FR-7（指标复现）** ×DP-11/12/13/15/17。

**FR-8（验收判定）** ×DP-8/9/10/11/15/17。

**FR-9（构建复现）** ×DP-4/15/16/17。

**FR-10（文档一致）** 仅 ×DP-17 —— 且 DP-17 自身没有执行器。

### 3.3 行列重排 + 评级

按「X 的列签名」把 FR 重排为：FR-10 → FR-2 → FR-3 → FR-1 → FR-4/6/9 → FR-7 → FR-8 → FR-5；再按列和降序排 DP：15, 17, 4, 18, 11, …

重排后的形态是 **两个稠密列 + 一条稀疏尾巴**，不是下三角：DP-15 与 DP-17 在 FR-10 之前就已经有 X，且 FR-5 的 9 个 X 横跨整行。**不存在任何行列排列使矩阵成下三角** —— 因为 DP-15 同时是 FR-1..FR-9 的**唯一执行入口**，而 FR-10 的唯一 DP 又反向依赖 DP-15 之外的 7 条 FR。

评级：**严重耦合（含环）**。判据：
1. 环存在：`DP-15 → FR-5 → DP-19 → FR-5`（CI 跑 smoke_contract，smoke_contract 只认契约里的名字，发射端有 74 个 snake 名而契约只列 3 个 → 删掉一个 snake 名 CI 仍绿）与 `DP-17 → FR-8 → DP-9 → FR-8`（文档 §R22 撤掉 texel≥16，`check_v16_contract.py:194` 仍在强制它）。
2. 维度：DP(18) > FR(10)，但多出来的 8 个 DP 并非能力冗余，而是**同一 FR 的重复载体**（DP-8/9/10/11 四套验收门同测 FR-5/FR-8），属公理二的坏味道而非公理一的好解。
3. FR-10 的行只有 1 个 X，且该 X 无量测：文档是**纯依赖节点，无守护者**。

### 3.4 门 → FR 覆盖矩阵（必答 Q2）

| 门 | 执行者 | FR-1 | FR-2 | FR-3 | FR-4 | FR-5 | FR-6 | FR-7 | FR-8 | FR-9 | FR-10 |
|---|---|---|---|---|---|---|---|---|---|---|---|
| `check_boundaries.py` R1/R2/R3/R5/R6/R7 | gates.yml:36 | ✅ | | | | | | | | | |
| `check_boundaries.py` R4 | gates.yml:36 | | | ⚠️棘轮=现状 | | | | | | | |
| `check_boundaries.py` R8 | gates.yml:36 | | ✅ | | | | | | | | |
| `gen_sources.py --check` | gates.yml:34 | | | | ✅ | | | | | | |
| `smoke_cli.py` | gates.yml:84 | | | | | ⚠️单向 | | | | | |
| `smoke_contract.py` | gates.yml:96 | | | | | ⚠️单向 | ⚠️ | | | | |
| `test_metrics.py` | gates.yml:111 | | | | | | | ✅指标 | | | |
| `go vet/test` | gates.yml:58-60 | | | | | | | | | ✅部分 | |
| cmake build | gates.yml:71-73 | | | | | | | | | ✅Win | |
| `capability_gate.py` | **无** | | | | | ❌ | | | ❌ | | |
| `check_v16_contract.py` | **无** | | | | | ❌ | | | ❌ | | |
| `uv_accept.py` | **无** | | | | | ❌ | | | ❌ | | |
| `retest_matrix.py` | **无** | | | | | ❌ | | | ❌ | | |
| `regression-anchors`（G-确定性） | **无** | | | | | | | ❌ | ❌ | | |
| `build_manifest.py --verify` | **无** | | | | | | ❌ | | | | |
| 没有任何门 | — | | | | | | | | | | ❌ |

**完全无门保护的 FR**：
1. **FR-10 文档一致** —— 0 个门。18/25 行已漂移（§5.7），无任何检查报警。
2. **FR-8 的 4 个验收门全部不在 CI**（grep `.github/workflows` 对 `capability_gate|check_v16|uv_accept|retest_matrix` = 0 命中）。
3. **FR-7 的「确定性」半边**：`regression-anchors.json` 是死账本，无执行器；`docs/能力改进计划…:433` 把它写成 G-确定性门。
4. **FR-6 的完整性**：`dist/` 里 2 个 exe（1.9 MB × 2）靠 `--verify` 守护，而 `build_manifest.py` 不在任何 workflow。
5. **功能耦合环 / 契约重复 / 参数开关爆炸 / 跨进程契约漂移** —— 这四类**根本没有对应的门**（R2 只看 include 图，见 §4）。

**CI 里被跳过的门（必答 Q7 前半）**：CI 实跑 5 条（`gen_sources --check`、`check_boundaries`、`smoke_cli`、`smoke_contract --check-help`、`test_metrics`）+ go 三步 + cmake 构建 + `--version`。**未进 CI 的 9 个门**：capability_gate、check_v16_contract、uv_accept、retest_matrix、glb_quads、build_manifest --verify、anchors 确定性、`ci/lint.sh`、bench 构建；另有 `.agents/gate_negative.sh`（门的负例）与 `.agents/equiv_gate.sh`（字节等价门）也都不在 CI。`development.yml` 的 clang-format 是**替代品**而非 `ci/lint.sh`：前者锁定 `clang-format==18.1.8` 且只查改动文件（`development.yml:37,46,54`），后者不锁版本且 `-i` 原地重写整棵 `src`（`ci/lint.sh:6`）。

---

## 4. 耦合链

### CL-0（前置）：include 无环 ≠ 功能无耦合（必答 Q3）

我实算了 `src/core` 全部模块边（转发壳按 `check_boundaries.py:119-146` 的规则解析）：

    cover→base 4, cover→geom 1, cover→numeric 2, extract→base 19, extract→geom 2,
    field→base 3, field→geom 3, field→numeric 1, geom→base 6, numeric→base 1,
    param→base 10, param→cover 1, param→field 3, param→geom 1, param→numeric 1,
    pipeline→base 12, pipeline→extract 1, pipeline→field 1, pipeline→geom 5, pipeline→param 5
    upward edges: (none)

结论一：**upward edge = 0**，R2 通过 —— 它证明了一个**已经被构造保证**的性质。结论二：真正的模块间接口只有 6 条非 base 边（`cover→numeric`、`param→cover`、`param→field`、`pipeline→{geom,extract,param,field}`），其余 80 余条都是指向 `base`（`Vector3` 20 次、`logging.h` 17 次 —— 按本任务判据属「纯工具，不算破坏独立性」）。**所以 R2 的判别力集中在极少数边上，功能耦合主要发生在 R2 结构性看不见的地方。**

合法 include 但功能耦合的候选（≥3，均指向具体文件）：

**C1｜extract ↔ cover 通过裸指针共享可变 UV 表（无 include 边）**
`src/core/extract/qexextractor.cpp:203` 的签名是 `std::vector<std::vector<Vector2>>* uvs`（出参，可变），`:483` 直接写 `(*uvs)[f][cur % 3] = applyQuarterTurn(...) + fShift`。cover 侧算出的 UV 表被 extract 就地改写；两边**没有任何 include 关系**（`extract→cover` 与 `cover→extract` 均为 0），所以 R2 看不到。这是「共享可变状态」型耦合，且所有权/失效语义只存在于调用者的注释里。

**C2｜`geom/SurfaceMesh` 是被 5 个模块共同改写的共享可变容器**
`AutoRemesher/SurfaceMesh` 被 7 个 TU include（`cover/quadparameterizer.cpp:25`、`extract/qexextractor.cpp:22`、`param/…`、`pipeline/…`）。它内部是 `std::vector<std::array<size_t,3>> m_triangles`（`surfacemesh.h:73`）、`cornerCount()=3*faces`（`:43`）、`cornerVertex(c)=m_triangles[c/3][c%3]`（`:46`）。下游把「它是三角形」这个前提写成 **44 处字面 `% 3`**（`src/core/extract` 下 44 次，其中 `qexextractor.cpp` 41 次）。改 `SurfaceMesh` 的多边形能力 → 44 处静默算错，而 R2 只会说「合法，向下」。

**C3｜5 个 `*_internal.h` 把多 TU 变成一个 TU**
`quadextractor_internal.h` 361 行被 **10** 个 TU 共享（`most-included` 统计 + `core_sources.cmake:22-32` 的 11 个 extract 源）；`uvcharts_internal.h` 725 行 / 2 TU；`meshmetrics_internal.h` 596 / 2；`autoremesher_internal.h` 399 / 3；`cli_internal.h` 356 / 4。`docs/算法改进计划…:224` 把这称为「头文件只放共享的 inline 辅助」，但 725 行的 `uvcharts_internal.h` 与 596 行的 `meshmetrics_internal.h` 已经不可能只是哈希与邻接表。这是**同模块内部**的耦合，R2 按设计不管，`gen_sources` 只数 `.cpp` 也不管。

**C4｜pipeline 是唯一仲裁者，且它的状态头是公共的**
`pipeline/autoremesher.cpp:28-36` 一次 include 了 `Parameterizer/UvCharts/UvTransfer/UvUnwrap/QuadExtractor/MeshSeparator` 六个上层模块入口 —— 它是唯一知道「先 cover 再 param 再 extract」的地方。该顺序不写在任何接口里，只写在 `autoremesher.cpp` 的语句序与 `autoremesher_internal.h`（399 行）的结构体里。R2 允许这条边（向下），因此**调用顺序这一最贵的隐式契约恰好是 R2 完全放行的部分**。

**反证尝试**：我试图在 R2 里找一条真实的 upward 违规来证明「R2 有牙」。失败 —— 0 条。我试图证明「至少某条 base 边是功能耦合」：`geom→base 6` 里含 `PositionKey`（`quadextractor.cpp:39`），而 `PositionKey` 的量化步长直接决定 weld 结果（`bench/README.md:144-151`：绝对 1e-5 会在毫米模型上焊死整面）。**这条边合法、指向 base、却直接决定输出拓扑** —— 说明「指向 base 即无害」这个判据本身在 `PositionKey` 上失效。R7 只防了它的 32 位 long（`check_boundaries.py:24-25,252-262`），不防它的语义。

### CL-1｜DP-19（双拼写）→ FR-5（契约）→ DP-7（只认 3 个 snake 名）

- 源码位置：`src/cli/cli_report.cpp:422-510`（53 对），例 `:463-465`（`overlapPct` / `overlap_pct` / `chart_count`）、`:506-510`（`repairsSpent/repairs_spent`、`overlapBefore/overlap_before`）。
- 传导机制：**契约重复**。发射端为兼容两代消费者，把同一数值发两遍（注释 `:418-421` 自认：「Both spellings are emitted for one release」）。而 `docs/cli-contract.json` 的 112 个字段路径里只有 3 个含下划线（`result:effective_params`、`build:executable_bytes`、`uvStats:pack_seams`），`smoke_contract.py:235-243` 只校验**契约列出的**路径。
- 维护风险（真实场景）：`retest_matrix.py:104-108` 读的是 snake 名（`uv.get("overlap_pct")`、`"chart_count"`、`"pack_overlap_pct"`）。某人为了清理协议、把 `cli_report.cpp:464` 的 `overlap_pct` 删掉 —— CI 全绿（契约不列它、smoke_cli 只查 camel、test_metrics 不碰 JSON），而 `retest_matrix.py` 静默输出 `None`，复测表整列变成空值，报告看起来「没测」。同理删 `chart_count`（`:465`，21 个 snake-only 键之一）会让 `retest_matrix` 的 UV 列永远为 `None`。

### CL-2｜DP-4（生成器）→ FR-1/FR-4 → DP-1/DP-15（两套源树口径）

- 源码位置：`gen_sources.py:23` 用 `os.listdir(directory)`（**非递归**）；`check_boundaries.py:178` 用 `os.walk`（**递归**）。层序常量三份：`gen_sources.py:14`、`check_boundaries.py:44`、`docs/算法改进计划…:154`。
- 传导机制：**隐式顺序 + 同一常量的多副本**。`CMakeLists.txt:46` 在 configure 期 `include` 生成清单；`gen_sources --check` 是唯一守门人（`gates.yml:34`）。
- 维护风险：有人把 `param/uvunwrap.cpp` 的某段抽成 `param/uv/relax.cpp`（子目录），`gen_sources --check` 仍报 `up to date`（`collect` 不进子目录），CMake 静默不编译该文件 → **链接期 undefined symbol** 或更糟：如果那段只被 inline 调用，则**静默用旧行为通过全部门**。同时 `check_boundaries` 会继续 72→73 地检查它，给人「已被守护」的错觉。
- 附带的第二处：`check_boundaries.py:115` 用 `mapping.setdefault(name, module)` 建「文件名→模块」表，重名时**低层模块静默胜出**；配合 `:135-146` 的壳链解析，一旦某头文件名在两个模块重复，壳会解析到低层，upward include 被漏判。当前重名 = 0（我实测），故为**潜在洞**而非现行缺陷。

### CL-3｜DP-16（bench）→ FR-5/FR-9 → DP-4（第四参数集）

- 源码位置：`bench/main.cpp:195-201`（13 个形参）、`:251-266`（默认值，与 `autoremesher.h:716-721` 逐字相同：`islandAreaFraction=0.0 / weldPatches=false / gradedHoleFilling=true / projectedHoleCaps=false / localRemesh=false`）、`:339`（`targetQuads * 2` —— 与 `docs/cli-protocol.md:24` 的「the core receives 2*N triangles」是同一句隐式契约的第二份）。
- 传导机制：**契约重复 + 影子构建**。`bench/CMakeLists.txt:12-13` 硬编码 TBB 路径，`:41-48` 复制编译定义与 MSVC 开关（根 `CMakeLists.txt:64,74-77` 是另一份），`:50` 直接链接 `.lib` 而非 `ar_tbb` target。`bench/build_pristine.bat:8-10` 先 `git archive HEAD` 再 `xcopy` 覆盖 `bench/`。
- 维护风险（**已发生**）：磁盘上的「pristine 基线」是旧口径 —— `build/pristine/bench/main.cpp` 9286 B vs `bench/main.cpp` 13900 B，`Compare-Object` 差异 **114 行**：pristine 版缺 `exactTargetQuads/absoluteTolerance/keepIslandFraction/weldPatches/gradedHoles/projectedCaps/localRemesh` 8 个参数与 hash/写盘逻辑，`build/pristine/b/arbench.exe`（2 270 720 B）就是用它编的。**A/B 基准的「同一把尺子」已经不成立**，而 README 把差别归因为「改边界的性能差」。第二个风险方向：往 `AutoRemesher` 加一个 setter → `bench/main.cpp` 必须同步；不同步则 `build_pristine.bat` 用工作区 harness 编 HEAD core，**编译期直接失败**（新 setter 在 HEAD 头里不存在）—— baseline 构建被参数增加打断。
- 现存影子构建规模：`build/` 下 **10 个 `CMakeCache.txt`**（5 个不同 source dir：仓库根 ×4、`bench/`、`build/pristine/bench`、`build/p1pristine`、`thirdparty/tbb` ×3）、**38 个子目录**、**52 个 `.exe`**（其中 `ar*.exe/arbench*.exe` 11 个同名家族）、**1297 个 `.obj`**。

### CL-4｜DP-15（CI）→ FR-5/FR-8 → DP-15 自身（一支 yaml 关掉 9 个 FR）

- 源码位置：`gates.yml:24-111` 四个 job；`structure` 只有两条命令（`:34,36`）；`build` job 里 `--version` 只验冒烟（`:79`）。
- 传导机制：**单点编排**。DP-15 是全表列和最高（9/10 FR）；它没有 schema、没有自检、没有「哪些门必须存在」的清单。
- 维护风险：删掉 `gates.yml:36` 一行 → R1–R8 全灭；`git diff` 只有 1 行删除，`check_boundaries` 无法自证「我还在 CI 里跑」。反过来，`ci/lint.sh` 与 `development.yml` 是两份格式政策（一份 `-i` 改文件、一份 `--dry-run` 只查改动），没有仲裁者；`release.yml:17` 还引用了一个**不存在的文件** `docs/ARCH-REFACTOR-MERGE-PLAN.md`（`Test-Path` = False）。

### CL-5｜DP-17（文档）→ FR-8 → DP-9（文档与门互相矛盾）

- 源码位置：`uv_accept.py:10-15` 明确写「the consumer withdrew『texelPerQuad >= 16 at 1024^2』because it is arithmetically unreachable」；但 `check_v16_contract.py:194-195` 仍在 `report.check("texelPerQuad >= 16", ... >= 16.0)`。同名门限两份：`check_v16_contract.py:191-193`（`overlapPct<=1`、`seamsPer1kFaces<=800`）与 `uv_accept.py:38-39`（`OVERLAP_MAX=1.0`、`SEAMS_MAX=800.0`）。
- 传导机制：**契约重复 + 无仲裁**。两个门对同一指标给出相反判据，其中一个按文档已作废。
- 维护风险：跑 `check_v16_contract.py` 会因 texel 门限 FAIL，跑 `uv_accept.py` 会 PASS，同一次交付出两个结论；而两者都不在 CI，所以矛盾**永远不会被发现**，只会以「上次那个门过了」的口头形式传播。

### CL-6｜DP-18（.agents）→ FR-1/FR-2/FR-3 → DP-15（门外之门）

- 源码位置：`.agents/gate_negative.sh:14-48` 是 R1/R2/R3/R4/R6/R7/R8 的唯一负例（R5 缺失）；`.agents/equiv_gate.sh:6` 指向 `.agents/worktrees/merge-arch-core/…`，而该 worktree **已不存在**（`.agents/worktrees/` 只有 `.gitignore`）；`.agents/anchor_sweep.sh:4` 硬编码 `/e/ComfyUI-aki-v3/...`。13 个 `.sh` 共 **24 处** `/e/` 绝对路径；`git ls-files .agents` = **0**。
- 传导机制：**影子治理**（门的负例、字节等价门、确定性采样都在版本控制外）。
- 维护风险：`check_boundaries.py` 的任何重构都没有回归保护 —— 包括它自己的 `strip_comments`（`:82-103`，手写状态机）与被 R2 依赖的壳链解析。改坏后 `checked 72 files, 0 violation(s)` 依然会打印（这正是它的输出格式），**一个失效的门和一道通过的门的输出完全一样**。

---

## 5. 信息公理坏味道（量化）

### 5.1 隐含前置条件（7 处，全部会静默降级）

| # | 前置条件 | 证据 |
|---|---|---|
| 1 | metrics 门需 numpy，仓库无 `requirements*.txt` | `test_metrics.py:16`；我实测退出码 1；CI 用 `numpy==2.3.5`（`gates.yml:109`），文档却让人用 `build\cfvenv\Scripts\python.exe`（`docs/演进计划…:223`，该 venv 在 `build/`，不受版本控制） |
| 2 | 6 个门需仓库外网格资产 | `git ls-files` 中 `.obj/.stl/.glb` = 0；资产在 `/e/ComfyUI-aki-v3/...`（`.agents/anchor_sweep.sh:4`） |
| 3 | `check_v16_contract.py` 的 seam/split 检查需 `--asset`，不给就只跑 margin | `:222-225` |
| 4 | `capability_gate.py` 的 `supports()` 用「stderr 里有没有 unknown」判断 flag 是否存在 | `:254-260` —— 报错文案一改，能力探测即失真 |
| 5 | bench 改类布局必须先删 `build\bench` | `bench/README.md:17-19` |
| 6 | bench 需 `C:\Program Files\Microsoft Visual Studio\18\Community\…\vcvars64.bat` | `bench/build_bench.bat:4`、`bench/build_pristine.bat:5` |
| 7 | `budget_preflight.py` 把结果写进硬编码的 `E:\AI\autoremesher\diag_fbx` | `:84-86` |

### 5.2 隐式调用顺序（4 条，跨 3–7 个文件）

1. **改层序**：`check_boundaries.py:44` + `gen_sources.py:14` + `docs/算法改进计划…:154` = 3 份。
2. **加一个 CLI 参数**：`autoremesher.h` setter（42 个）→ `cli_internal.h:73-190` `Options`（67 字段）→ `cli_args.cpp` 解析（71 个字面量）→ `cli_report.cpp` 发射 → `docs/cli-help.txt`（184 行快照）→ `docs/cli-contract.json`（60 flags）→ `bench/main.cpp`（13 参数）= **7 处**，其中只有 help 快照有门（`smoke_contract.py:205-213`）。
3. **拆文件**：先 `gen_sources.py` 再 configure（`CMakeLists.txt:43-46`），顺序错了就是 undefined symbol 或静默漏编（CL-2）。
4. **交付记账**：build → `build_manifest.py`（`build_manifest.py:147-197`）→ `dist/`；顺序错了 snapshot 指向旧二进制。

### 5.3 配置开关数（实际计数，不估算）

| 计数对象 | 实测值 | 证据 |
|---|---|---|
| 二进制 `--help` 的 flag | **66** | 我跑 `autoremesher.exe --help` 去重统计 |
| `cli_args.cpp` 里的 `--xxx` 字面量 | **71** | 正则去重 |
| `cli_internal.h` `Options` 字段 | **67**（含 6 个 `*Set` 哨兵：`adaptivitySet/anisotropySet/sharpEdgeSet/edgeScalingSet/uvMarginSet/symmetryPlaneSet`） | `cli_internal.h:73-190` |
| `docs/cli-contract.json` flags | **60** | `flags[]` 长度 |
| 核心 `AutoRemesher` 公开 setter | **42** | `autoremesher.h` 的 `void set…(` |
| bench 覆盖的参数 | **13**（42 个 setter 里 14 个被调，28 个无路径） | `bench/main.cpp:203-218` |
| 核心环境变量 | **9** | `src/core` 的 `getenv` 去重：`AR_DIAG_CHARTS, AR_LEGACY_EXTRACT, AR_LEGACY_MASKED_SOLVE, AR_LEGACY_UV, AR_TOPO_STATS, AR_TRACE_EXACT_TARGET, AR_TRACE_TOPO, AR_VERIFY_CHARGES, AUTO_REMESH_PROFILE` |
| 文档承诺的环境变量 | **14**，其中 **11 个在 `src/` 中 0 命中** | `bench/README.md:114-121` 列 `AR_PATCH_{FAN,REFLEX,SINE,VALENCE,VALENCE_FLOOR,FAN_MAX,REBUILD,PLANARITY,FACES,CORNERS}` + `AR_SIDE_DOT`；我逐个 grep = 0（`docs/算法改进计划…:231` 说已固化为常量，README 未同步） |
| preset 文件 | **1**（`presets/scan-shell.json`） | 目录实测；`--preset` 只能填 5 个旋钮（`docs/quad-budget-drift…:240`） |

组合自由度：66 flag × 9 env × 42 setter 无法枚举；仅 `Options` 的 6 个 `*Set` 哨兵就让「默认值」本身成为隐式状态（`:496,504-506` 有 `namedAny` 特判：`--graded-holes`/`--legacy-holes` 同时出现时**后写的静默胜出**）。

### 5.4 共享可变状态

| 头 | 行 | 共享 TU 数 | 证据 |
|---|---|---|---|
| `uvcharts_internal.h` | **725** | 2（`uvcharts_pack.cpp:28,30`、`uvcharts_stats.cpp:29`） | 3 处 include |
| `meshmetrics_internal.h` | 596 | 2（`meshmetrics.cpp:26,28`、`meshmetrics_seams.cpp:26`） | 3 处 include |
| `autoremesher_internal.h` | 399 | 2（`autoremesher.cpp:29`、`autoremesher_prepare.cpp:30`） | 含 TBB 分支 `:47-61` |
| `quadextractor_internal.h` | 361 | 多 TU | 10 处 include（全仓最高） |
| `cli_internal.h` | 356 | 4 | 47 个函数声明 |

另有 `qexextractor.cpp:203` 的裸指针出参（C1）、`base/logging.h:44-54` 的 `static Sink/sink()` 与 `static int level()`（全库共享的全局可变状态，经函数内 static 隐藏）。

### 5.5 异步 / 并行边界

- `autoremesher.cpp` 用 TBB `parallel_for` 跑各岛（`:62-82` 的 include 丛），per-island 状态放在 `autoremesher_internal.h`；
- `bench/main.cpp:317-319` 用 `tbb::task_scheduler_init` 手动钉线程数，是为了「同结果 bit 相等」；
- 但此事唯一的验证手段是 5×sha256（`.agents/anchor_sweep.sh:20-31`）+ `docs/regression-anchors.json` 的 `distinct_sha=1` —— **两者都不在 CI**。并发正确性 = 手工抽样。

### 5.6 契约重复份数

| 契约 | 份数 | 证据 |
|---|---|---|
| JSON 键 | **413**（cli_report 257 + main 119 + mesh_io 37，去重前），其中 snake 74、**53 对双拼写**、21 个 snake-only | `cli_report.cpp:422-510` |
| 帮助文本 | 3（`docs/cli-help.txt` 184 行、`cli_args.cpp` usage 字符串、`docs/cli-protocol.md:13-55` 表格） | 只有第 1 份有门 |
| 参数集真值 | **5**（help 66 / `Options` 67 / contract 60 / core setter 42 / bench 13） | §5.3 |
| 验收门限 | 2（`check_v16_contract.py:191-195` vs `uv_accept.py:38-41`），且一处已作废 | CL-5 |
| 「quads→triangles = 2N」 | 3（`docs/cli-protocol.md:24`、`bench/main.cpp:339`、`bench/README.md:30`） | — |
| 格式政策 | 2（`ci/lint.sh:6` 无版本 `-i` vs `development.yml:37,54` 锁 18.1.8 `--dry-run`） | — |
| 版本号 | 3（`CMakeLists.txt:2` = 1.2.0、二进制 `--version` 报 1.2.0、`docs/cli-protocol.md` 却分节写 1.3/1.4/1.5/1.6、`docs/能力改进计划…:359` 写「契约 v1.1 草案」） | — |
| 层序常量 | 3（见 §5.2） | — |

### 5.7 文档-代码漂移（必答 Q6）

**(a) 文档声明 vs 代码实际**

| 文档声明 | 代码实际 | 判定 |
|---|---|---|
| `README.md:22`：core 在 `src/AutoRemesher` | 实际 `src/core/`（`core_sources.cmake:4-37`） | 路径已不存在 |
| `bench/README.md:3`：pipeline 在 `src/AutoRemesher` | 同上 | 同上 |
| `docs/算法改进计划…:165`：门禁含「`quadextractor.cpp <= 7285` 行」 | `check_boundaries.py:70` 是 1500；`quadextractor.cpp` 实际 **838** 行 | 数字陈旧 6 倍 |
| `docs/算法改进计划…:214-224` 拆分表 25 行 | **18 行已漂移**（`_merges` 1130→166、`_collapses` 1256→919、`autoremesher_internal.h` 155→399、`cli_mesh_io.cpp` 859→1284、`quadextractor_internal.h` 179→361…） | 72% 失真 |
| `docs/算法改进计划…:239-244`：`32 sources` / `68 files` / `58 flags` / 三个锚点 sha 前缀 `dc47d999/a092f4e9/4d5985cb` | 实测 `34 sources` / `72 files` / `60 flags`；`regression-anchors.json` 三个锚点是 `8dfd8c0e/d713b891/54c6661d` | **3/3 锚点对不上**，「逐字节不变」无从复核 |
| `docs/能力改进计划…:118`：R10「无 `--preset-file`、无 `effective_params`」 | `--preset-file` 在 help（`docs/cli-help.txt:153`）；`effective_params` 在契约与 `capability_gate.py:532` | 已落地，文档仍标「半做」 |
| `bench/README.md:114-121`：11 个 `AR_PATCH_*`/`AR_SIDE_DOT` 旋钮 | `src/` 中 0 命中 | 承诺不存在 |
| `docs/能力改进计划…:433`：G-确定性门「工具 = docs/regression-anchors.json」 | 无执行器（该 json 只是数据） | 门不存在 |
| `release.yml:17`：见 `docs/ARCH-REFACTOR-MERGE-PLAN.md` | `Test-Path` = False | 悬空引用 |
| `retest_matrix.py:5`：见 `docs/autoremesher_复测_v2.md` | 不存在 | 悬空引用 |
| `CHANGELOGS.md:6-7`：`docs/` 被 `.gitignore` 忽略 | 确实（`.gitignore:82` = `docs`），但 `git ls-files docs` = 6 个受跟踪文件，其中 `docs/cli-help.txt` 是 CI 的必需输入（`gates.yml:96`） | 并存且互斥 |
| `base/logging.h:28-32`：核心库不产生任何诊断 | 实测 R4 计数 extract 12 / param 2 / pipeline 7 = **21 处直接输出**，与 baseline 逐字相同 | 注释不实 |

**(b) 4 份中文计划文档的入库状态（决定性事实）**

`git ls-files docs` 只有 6 个文件：`cli-contract.json`、`cli-help.txt`、`cli-protocol.md`、`gui-screenshot.png`、`regression-anchors.json`、`能力改进计划_R1-R12_v1.md`。**`算法改进计划_20261125_v1.md`、`演进计划_多核与工作流增强_20261126_v1.md`、`技术方案_运动与语义引导拓扑_20261126_v1.md`、`quad-budget-drift-20261119.md` 四份都不在 git 里**（被 `.gitignore:82` 的 `docs` 规则忽略）。`.agents/` 同样 0 跟踪。

这解释了 §5.7(a) 的 18/25 漂移：**被声明为架构真值的文档，本身不在版本控制中，任何 review 都看不到它们的 diff**。而 `docs/` 里同时放着 CI 必需的 6 个既成文件 —— 一个被 ignore 的目录承担了「契约输入」与「本地草稿」两种互斥角色。

**(c) 代码有而文档未提**

- `tools/retest_matrix.py` 读 snake_case（`:104-108`），`cli-protocol.md` 全文只讲 camelCase → 「协议旧名仍然有效」这一事实未入文档，只在 `cli_report.cpp:419-421` 的注释里。
- `docs/回归门表`（`能力改进计划…:428-438`）5 个门只列了 3 个工具（capability_gate / anchors / metrics），未提 `check_v16_contract.py`、`uv_accept.py`、`retest_matrix.py`、`glb_quads.py`、`build_manifest.py` 这 5 个真实存在的门。
- `crash` 路径（`bench/main.cpp:86-129` 的 DbgHelp 符号化）与 `GetProcessMemoryInfo`（`:353-355`）只在 `bench/README.md:173` 一句带过，`README.md` 未提。

---

## 6. 反证与待核实

### 6.1 我试图证伪但失败的假设

| 假设 | 尝试 | 结果 |
|---|---|---|
| `capability_gate.py` 是死代码（无入口） | 读 1–539 行未见 `main()` 调用，遂实跑 | **失败**：`:588-589` 有 `sys.exit(main(sys.argv[1:]))`，实跑退出码 1、打印 `{'FAIL':7,'SKIP':24,'PASS':3}`。是真门，只是不在 CI 且需仓库外资产 |
| `dist/*.exe` 有完整性守护 | 查 `build_manifest.py:127-145` 的 `--verify` | **失败**：`grep build_manifest .github/workflows` = 0。2 个 exe（各 1.9 MB）入库但从不复算 |
| R2 至少能抓到一条真实违规 | 按 `check_boundaries.py:119-146` 规则重算全部模块边 | **失败**：upward = 0。R2 是「空转通过」 |
| `gen_sources` 与 `check_boundaries` 对源树口径一致 | 对比 `gen_sources.py:23` 与 `check_boundaries.py:178` | **失败**：一非递归一递归，当前巧合一致（`src/core` 无子目录），CL-2 的洞成立 |
| R4 已不再需要（`logging.h` 已收口） | 去注释后按模块计数 | **失败**：12/2/7 = 21 处仍在，与 baseline 逐字相同；`logging.h:28-32` 的自我声明不实 |
| bench 是唯一「第四真相」 | 追查字段名 | **失败**：字段名本身有第二真相（53 对双拼写），故「真相」至少 5 重（§5.6） |
| `.agents/gate_negative.sh` 至少覆盖了所有规则 | 逐条读 `:14-48` | **失败**：有 R1/R2/R3/R4/R6/R7/R8 的负例，**无 R5**（UI 目录），也无 R2 链解析的重名歧义用例 |

### 6.2 `[待核实]` 的矩阵单元

| 单元 | 为什么没定 | 需要再看哪个文件 |
|---|---|---|
| FR-8 × DP-12（metrics 能否替代验收门） | `tools/metrics/README.md` 413 行的阈值是否与 `mesh_metrics.py` 常量一致未逐条比对；且 numpy 缺失导致无法实跑 | `tools/metrics/README.md` 与 `tools/metrics/mesh_metrics.py` 的常量区 |
| FR-7 × DP-13（锚点是否仍对应当前二进制） | `docs/regression-anchors.json` 的 `binary` 只写路径不写 sha（`:2`），无法判断这 3 个 sha 属于哪次构建 | `dist/manifest.jsonl` 的 2 条记录 vs 锚点 sha |
| FR-3 × DP-2（R4 的 `--write-baseline` 是否被用滥） | 需要 git 历史统计 baseline 被抬高的次数；本会话只读工作区 | `git log -p tools/boundary_baseline.json` |
| FR-5 × DP-19（74 个 snake 名是否都有活消费者） | 我只确认 `retest_matrix.py` 消费其中 6 个；其余 68 个是否还有外部消费者（消费方在仓库外） | 消费方脚本（BlenderProject 侧），不在本仓 |
| FR-9 × DP-16（bench 在当前 HEAD 能否编过） | 未实编（需要 MSVC + 11 分钟级 TBB） | 实跑 `bench/build_pristine.bat`，看 HEAD core + 工作区 harness 是否编译失败 |
| FR-10 × 全部 | 4 份计划文档不在 git，无法看它们的演化 diff，只能比对当前文本 | `git log --all -- docs/`（预计为空） |

### 6.3 我认为最该被反驳的一条

如果有人说「本仓已经是解耦设计，因为 `check_boundaries` 零违例、模块边全向下」，那么反驳点是：**`param→cover` 只有 1 条边，而 `cover/quadparameterizer.cpp` 单个 1412 行文件同时实现了预算求解、UV 面积测量、尺度回代三层职责（`:1126-1294` 的 `[exact-target] attempt=…` 循环）**。矩阵在这个位置是「1 列吃掉 3 个 FR」，而不是「3 列各司其职」。真正的耦合计数不该数 include 边，该数「一个文件里出现几个 FR 的可变状态」。

---

## 7. 本层 Top-3 重构候选

### R1｜把「谁跑哪些门」变成数据：门注册表 + 单入口 runner（消除 CL-4 / CL-6 / CL-2 的常量副本）

- **要消除的耦合链**：`DP-15 → FR-1..FR-9`（列和 9，一支 yaml 可静默关掉 9 个 FR）+ `DP-18 → FR-1/2/3`（门的负例在版本控制外）+ `MODULE 常量 3 份`。
- **引入的解耦 DP**：`tools/gates/manifest.json`（每条门：`id / cmd / requires(asset|binary|python-deps) / protects: [FR-…] / negative: <命令> `）+ `tools/gates/run.py`（唯一入口，`--list` 打印覆盖矩阵，`--gate <id>` 单个跑，缺前置时输出 `BLOCKED` 而不是静默跳过）。CI 的 `structure`/`metrics` 两个 job 合并为一条 `python tools/gates/run.py --ci`。防腐层原则：**runner 不重写任何门脚本**，只做编排与前置声明。
- **MVP 边界**：新增 2 个文件；改 `gates.yml:24-111`（4 个 job → 2 个）；把 `.agents/gate_negative.sh` 的 8 条负例搬成 manifest 里的 `negative` 字段（顺带补 R5 负例）。**必须保持不动**：`check_boundaries.py` / `gen_sources.py` / `smoke_*.py` 的 CLI 与退出码（外部脚本按退出码消费）。
- **回归怎么验**：① `run.py --list` 必须列出当前 12 个门且 `protects` 覆盖 §3.4 的 10 个 FR；② `run.py --gate structure` 的退出码与 `check_boundaries.py .` + `gen_sources.py --check` 逐字一致（今日均为 0）；③ manifest 里每条的 `negative` 必须实跑出非 0；④ 加一条自检：若某条门在 manifest 里但 CI 未引用，`run.py --ci --dry-run` 必须报错。

### R2｜把「层序 / 源清单 / 转发壳」收成单一真值（消除 CL-2 与 §5.2 第 1 条）

- **要消除的耦合链**：`DP-4 → FR-1 → DP-1`（`MODULE_ORDER` 与 `MODULES` 两份，加文档第三份）+ `gen_sources` 非递归导致的静默漏编。
- **引入的解耦 DP**：`cmake/modules.json`（唯一层序表：`[{"name":"base","rank":0}, …]`）+ `tools/modules.py`（读表，导出 `LAYER`/`MODULE_ORDER`/`forwarder_target`）。`check_boundaries.py`、`gen_sources.py` 都 `from modules import …`；`gen_sources.py` 改 `os.walk` 并把「子目录」直接判为违规（与 R6 一致：`check_boundaries.py:246-250` 已规定 `src/core/` 下只能是已知模块目录）；新增 `--check-forwarders`：用同一张表校验 `include/AutoRemesher/` 的 26 个壳与表一一对应。
- **MVP 边界**：新增 2 个文件；改 `check_boundaries.py:44`、`gen_sources.py:14,17-26` 的常量来源（不改任何判定逻辑）。**必须保持不动**：`cmake/core_sources.cmake` 的 34 条内容与顺序、26 个壳的文件名与内容、`CMakeLists.txt:46` 的 include 路径。
- **回归怎么验**：① 重构后重生成 `core_sources.cmake` 必须与现状 **byte-identical**（`git diff --stat cmake/core_sources.cmake` 为空）；② `check_boundaries.py .` 仍输出 `checked 72 files, 0 violation(s)`；③ `gen_sources.py --check` 仍 `up to date: 34 sources`；④ 新增负例：在 `src/core/param/sub/` 放一个 `.cpp`，`gen_sources --check` 必须非 0（今日会静默通过）。

### R3｜把 JSON 契约收成单向真值：弃用表 + 双向校验（消除 CL-1 与 CL-5）

- **要消除的耦合链**：`DP-19 → FR-5 → DP-7`（53 对双拼写里 50 对无门）+ `DP-17 → FR-8 → DP-9`（texel 门限两份、一份已作废）。
- **引入的解耦 DP**：`docs/cli-contract.json` 增 `deprecated[]`（每条：`old` snake 名 / `replacement` camel 名 / `removeAfter` 版本）+ `smoke_contract.py` 增三项检查：(a) **反向** help→contract（当前 12 个 help flag 不在契约里，含 `--legacy-target-quads`、`--target-quads`、`--symmetry`）；(b) 每个 `deprecated.old` 必须与它的 `replacement` 数值相等（实跑解析 JSON 后逐对比）；(c) 契约 + deprecated 必须覆盖 `cli_report.cpp` 实际发射的全部键（用 `--json` 输出反推键集合，缺一个就 FAIL）。同时把 `check_v16_contract.py:194` 的 `texelPerQuad>=16` 改为读 `uv_accept.py:40` 的 ladder 判据（保留一份）。
- **MVP 边界**：只改 2 个文件（`docs/cli-contract.json`、`tools/smoke_contract.py`）+ `check_v16_contract.py:194` 一处；**必须保持不动**：`src/cli/cli_report.cpp` 的发射顺序与数值精度（消费方按 SHA256 钉住二进制），`docs/cli-help.txt` 快照字节。
- **回归怎么验**：① `smoke_contract.py <exe> --check-help docs/cli-help.txt` 今日基线 `contract: PASS` 必须仍 PASS；② 新增的「53 对相等」断言今日必须全过（值来自同一变量 `stats.overlapPct`，`:463-464`，所以必然相等 —— 这条是**防回归**而非找 bug）；③ 新增反向 help→contract 断言后，把 `docs/cli-contract.json` 补到 66 flags，否则该断言失败（用它来量化「未登记 flag」的存量）；④ `check_v16_contract.py` 与 `uv_accept.py` 对同一 OBJ 必须给出一致 verdict（当前在 texel 上相反）。

---

### 附：本次审计的一页速查

- 真值基线：`checked 72 files, 0 violation(s)` / `up to date: 34 sources`，均退出码 0。
- 门的数量：`tools/` 下 13 个 py（10 个顶层门 + `metrics/` 3 个）+ 3 个 workflow + 1 个 `ci/lint.sh` + `.agents/` 16 个脚本；**进 CI 的只有 5 条命令**。
- 无门区：FR-10 文档一致（0 门）、FR-8 四个验收门（0 门进 CI）、FR-6 完整性（`--verify` 无执行器）、FR-7 确定性（锚点是死账本）。
- 最贵的一条：`DP-19 双拼写 → FR-5 → DP-7 只认 3/74` —— 删一个 snake 键，CI 全绿而 `retest_matrix.py` 静默交空表。
- 最该先修的一条：`DP-15 CI 单点` —— 一行 yaml 就能关掉 9 个 FR 的守护，且没有任何自检会发现。
