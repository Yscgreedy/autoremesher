# 02 功能域重导：FR × DP 设计矩阵与独立公理（工作树）

> 状态：2026-11 快照 / 对应工作树（`b069ba2` + 未提交改动） / 已被 `audit/axiom/matrix.json` 取代（矩阵唯一真相在那里）

> **基线（按 lead 2026-11-28 更正）**：本次重审的基线是**工作树** = `b069ba2` + **22** 个已修改的受跟踪文件 + 1 个未跟踪文件 `tools/batch1_checks.py`，`git diff --stat` = **748 插入 / 48 删除**。
> 所有行号、字段名、数字均取自**工作树文件**，不是 `git show HEAD:`。未编译、未 checkout/stash/restore/clean、未改动工作树任何文件。
> 唯一的写入是本文件；探针夹具全部写在系统临时目录（`%TEMP%\ar_probe_*`），仓库零写入。
>
> **一句话结论**：工作树上的设计矩阵比现文**更耦合**，不是更解耦。现文「解耦（无环、每个 FR 有唯一末端 owner）」的两个支撑里，第一个（实现无环）成立，第二个（叶子消去 10/10）**不成立：重导后是 1/11，存在 10 行的不可约核**。推翻它的不是某一处标记错误，而是三条真实存在的交付链：预算承诺被 6 个阶段共同决定、四边形质量被孔洞封盖与镜像切割共同决定、可观测性横跨 7 个阶段。

---

## 1. 判定摘要

| 判据 | ARCHITECTURE.md 现文（§3） | 工作树重导（本报告） | 结论 |
|---|---|---|---|
| FR 条数 | 10（FR1–FR10） | **11**：FR10 拆为「契约面」(FR10) + 「候选选优」(FR11) | 现文把两个失败模式不同的承诺压在一行 |
| DP 条数 | 11（DP1–DP11） | **12**：新增 DP12「导出物化」；DP5 的拆列**被否决**（§4.2） | 现文没有「写盘」这个职责单元 |
| X 数 / 密度 | 24 / 110 = 21.8% | **42 / 132 = 31.8%** | +18 新 X，1 格迁移，0 格撤销 |
| 检验一 前缀三角化 | placed 1/10，不可达 | **placed 1/11，仍不可达** | 结论成立；「结构性」的解释要改（聚合度 2–4 → 4–7） |
| 检验二 叶子消去 | 10/10，唯一 owner | **1/11，不可约核 10 行**；42 次单格撤销无一能恢复 | **不成立**，§3.3 的「实质成果」不成立 |
| 独立公理评级 | 解耦（无环、唯一末端 owner） | **实现无环、设计矩阵耦合**（共享 DP，非有向环） | 现文评级需降级并改写理由 |
| §3.4 安全变更顺序 | 由叶子消去给出 10 步序 | **不可导出**（没有完整序） | 应替换为「改 DP → 必须复验哪些 FR」表（§10.5） |
| `audit/triangulate.py` | 「可复跑」 | **矩阵硬编码在脚本第 12–23 行，不解析文档**；无门看守两处一致 | 「可复跑」= 对一份手打矩阵做算术，属自证 |
| §0.2 契约数字 | 71 flags / 54 pushed / 44 键 / 76 文件 | **73 / 55 / 46 / 77** | 数字过期（batch-1 新增 2 flag、1 pushed、2 键、1 文件） |

---

## 2. 基线、方法与可复跑

### 2.1 探针用的二进制确实包含工作树改动

禁止重编译，所以先证明 `build/cli/dist/autoremesher.exe`（2026-11-27 16:52）**包含**未提交的 batch-1 特性。它输出的 result 里有：

```
budgetSolve.qexYield / postGain / extracted / actualScope
budget.actual_scope / qex_yield
holes.open_boundary_skipped
diagnostics.qexFallbackIslands / qexCoverageMin
symmetry.plane_explicit
```

这些字段只存在于工作树源码（`src/cli/cli_report.cpp:791-845, 942-980`；`src/cli/main.cpp:783-794`），HEAD 版本没有。**所以下面所有实测数字描述的是工作树行为**，不是 HEAD，也不是 f2caa27。

### 2.2 只读命令（均已在本机跑过）

```powershell
python tools\check_boundaries.py .     # checked 77 files, 0 violation(s)
python audit\triangulate.py             # 只对脚本内硬编码矩阵生效，见 §11
```

`audit/include_graph.py` **没有**跑：它在第 96 行无条件 `json.dump` 到受跟踪的 `audit/include_edges.json`（那个文件本身已在未提交改动里）。分层结论改引 01 号报告 + `check_boundaries` 的 77/0。

### 2.3 实测探针（夹具在临时目录，仓库零写入）

夹具用 `tools/smoke_cli.py:25` 的 `write_sphere`（48 环 × 96 段，9024 三角面），与现文用的是同一个球——我复现出的 predicted 2053/2023/2006、偏差 2.7%/1.2%/0.3%、yield 1.0472/1.0470/1.0469 与现文 §3.2 的正文**逐位相同**，2023/2118 也与 §4.4 的 2000 行逐位相同。这反过来证明现文那些数字也是这个夹具。

```python
# 要点；完整脚本见本次会话，out 全部落在 tempfile.mkdtemp()
sys.path.insert(0, 'tools'); import smoke_cli as m
m.write_sphere(model)
subprocess.run([EXE,'--input',model,'--output',out,'--target-quads','2000',
                '--exact-target-quads','--json','--quiet'] + extra)
# 读 result.budgetSolve / result.budget / result.holes / result.diagnostics
```

---

## 3. FR 重导（11 条）

FR 只从**用户可见行为**取：`README.md` 的 Architecture/Command line、`docs/cli-protocol.md`（含 v1.3–1.5 与 Batch 1 段）、`autoremesher.exe --help`（73 行 flag）、`gui/internal/job/params.go` 的 16 行 knob 表。

| ID | 承诺（用户能观察到的那句话） | 主要证据 | 与现文 |
|---|---|---|---|
| FR1 | 读得进、说得清：格式/单位/闭合性/边界/壳体/组，和「这个文件值不值得跑」的预检 | `main.cpp:106-160`（parse + 修复计数）、`:291-456`（`--check-only` 的 advice/symmetry/groups）、`loadObj` `cli_mesh_io.cpp:51-225` | 同 |
| FR2 | 四边形预算被当成承诺：交付面数落在请求的容差内，差在哪要能归因 | `budgetSolve` 块、`budget.withinTolerance`（`cli_report.cpp:942-980`）、`budget_calibration_stale`（`main.cpp:664-684`） | 同（但定义歧义，见 §8） |
| FR3 | 特征与边界保持：锐边、平滑法线、材质边界、crease 覆盖率 | 5 个角度旋钮 + `framefield`/`quadcreasesmoother` + `flow.crease*` | 同 |
| FR4 | 引导场生效：自适应密度、各向异性、意图、蒙皮、外部密度 | `--adaptivity/--anisotropy/--intent/--skin-map/--density-*` → `motionguidance` + `autoremesher_prepare` | 同 |
| FR5 | 四边形提取与拓扑质量：四边形占比、valence、环闭合、aspect、流形性 | `morph`/`flow` 块 + `aspect_clamp` + 提取器 10 TU | 同 |
| FR6 | 多壳体与孔洞治理：保留/焊接 patch、封盖、**开放边界不误封**、壳体数 | `holes`/`patches` 块、`--keep-island-fraction/--weld-patches/--graded-holes/--projected-caps/--seal-closed-holes` | 同（batch-1 加了开放边界语义） |
| FR7 | UV 生成与可烘焙：island/缝/texel-per-quad/重叠率/打包预算 | `uvStats` 块（从写出的文件回读，`main.cpp:591-628`）、`--uv-*` 共 11 个 flag | 同 |
| FR8 | 对称：检测、平面估计、吸附、镜像 | `--symmetry*` + `symmetry` 块 + `plane_explicit/plane_estimate` | 同（batch-1 加了输入侧平面估计） |
| FR9 | 运行可观测性：进度/阶段/告警/诊断/降级账本，只看 JSON 就能复述一次运行 | `--json/--progress/--report/--verbose` + 27 个告警码 + `phases`/`diagnostics` | 同 |
| **FR10** | **参数契约面**：73 个 flag 的拼写/默认值/范围，`--help`、`docs/cli-contract.json`、`effective_params` 四方一致；越界直接报错退出（exit 1）而不是静默 clamp | `cli_spec.cpp:464`、`gen_cli_spec.py`、`--assume-yield 1.5` → exit 1 + 范围错误 | **拆分**（原 FR10 的一半） |
| **FR11** | **候选选优**：`--auto-select` 跑 N 个候选、给分、选胜者，胜者分数必须是交付网格的分数；可选「预算不许被环闭合换掉」 | `candidateselector.cpp`、`--auto-candidates 2..6`、`--candidate-budget-gate`、`auto_select.*` | **拆分**（原 FR10 的另一半） |

**为什么拆 FR10**：两半的失败模式不同，且 batch-1 只影响其中一半。
- 契约半的失败是「flag 说的和做的不一样」（HEAD 的 `b069ba2` 提交标题就是 *four knobs that disagreed with themselves*），载体是表 + 生成物 + parser，与几何无关。
- 选优半的失败是「胜者分数描述的不是交付的那个网格」或「预算被环闭合换掉」，载体是 `CandidateSelector` + 度量，与 flag 拼写无关。
- 证据：`--candidate-budget-gate` 在 `cli_spec.cpp` 里 `pushedToCore=false`（纯 CLI 策略），但它改变胜者；把它塞进「契约」行会让 FR10×DP2/DP11 两格无处安放。

**GUI 覆盖面**（`gui/internal/job/params.go:60-78`）：16 行 knob = 15 个 flag，覆盖 FR2/FR3/FR4/FR5/FR6/FR9 的一部分；**没有** UV、对称、材质边界、auto-select。所以 FR7/FR8/FR11 是 CLI/协议级承诺，不是 GUI 承诺——写文档时不要把 GUI 当成全集。

---

## 4. DP 重导（12 条）

DP 只从**物理实现单元**取：谁的代码被改，谁的默认值被改，谁的输出被下游读。

| ID | 职责单元 | 载体（工作树） | 备注 |
|---|---|---|---|
| DP1 | 输入 IO 与度量 | `cli/cli_mesh_io.cpp:51-225` loadObj（含 batch-1 的 g/o 通道）、`loadDensityMap/loadSkinningFile`、`main.cpp:291-301`、`AutoRemesher::analyzeInput`（`autoremesher.cpp:1488`）+ `geom/topologystats` | 「度量」半在 core，不在 cli；文件级跨层 |
| DP2 | cover 预算求解 | `param/parameterizer.{h,cpp}`（预算环 452-480）+ `cover/quadparameterizer`（MILS/curl/attempts）+ 岛面积份额（`autoremesher.cpp:419-437`） | 70KB 单文件，R8 1414/1500 |
| DP3 | 特征场 | `field/framefield` + `extract/quadcreasesmoother`（只移顶点，不改面数/valence） | |
| DP4 | 引导场 | `field/motionguidance` + `pipeline/autoremesher_prepare` 的三份 kNN 映射 | |
| DP5 | 提取器（策略 + 引擎，**不拆列**） | `extract/` 10 TU + `extractionoptions.h` + `buildExtractionOptions`（`autoremesher.cpp:96-121`） | 拆分判定见 §4.2 |
| DP6 | 孔洞 / patch / 壳体 | `quadextractor_holes.cpp`、`_merges.cpp`、`_finalize.cpp`（同一 `QuadExtractor` 对象） | batch-1 的开放边界保护区在这 |
| DP7 | UV | `param/uvunwrap` → `uvtransfer` → `uvcharts_pack` | |
| DP8 | 对称 | `pipeline/meshsymmetry`（检测/吸附/切割/镜像） | batch-1 的输入侧平面估计在 `autoremesher.cpp:1327-1345` |
| DP9 | 报告与指标 | `cli/cli_report.cpp`（序列化）+ `geom/meshmetrics*` + `geom/topologystats` + `PhaseTiming` | 「测量」与「序列化」同属一个可改单元 |
| DP10 | 参数契约面 | `cli_spec.{h,cpp}` 73 行表 + `cli_usage_generated.h` + `docs/cli-contract.json` + `effectiveParamsJson` | 生成物不算耦合（§8.1 规则 2） |
| DP11 | 标定与证据契约 | `cover/budgetcalibration.h`（BudgetCalibration / BudgetSummary）+ `pipeline/autoremesher.h`（DiagnosticsStats）+ 27 个告警码 | 两个半边，见 §4.3 |
| **DP12** | **导出物化** | `writeObj`（`cli_mesh_io.cpp:545-700`）、`writeGlb`、回读校验 `loadObjPolygons`+`topologiesAgree`（`main.cpp:569-582`） | **现文没有这一列** |

### 4.1 为什么 DP12 必须单独成列

现文把 `cli_mesh_io.cpp` 整个塞进 DP1「输入 IO + 度量」。但这个文件里 **loadObj 与 writeObj/writeGlb 是两个可独立修改的职责**，而且「写盘」有自己的承诺：
- `writeObj` 决定 `uvMode` 实际写成 vertex 还是 corner（`main.cpp:517-539`），即 **FR7 的可烘焙性只通过它才存在**；
- `writeObj` 的面去重/三角化决定文件里的面表是否等于内存面表，`topologiesAgree` 与 `output_reload_failed` 是它的验收（`main.cpp:569-582`）；
- GLB 的 `AR_quads` 通道是另一条写出路径（`main.cpp:546-562`）。
把它并进 DP1 会让「改输入解析」和「改输出写出」看起来是同一个决定——它们不是。故新增 DP12，DP1 只保留输入。

### 4.2 DP5 该不该拆成「策略值对象」与「提取引擎」？——**不拆**

先按任务要求真的拆了一次，13 列（DP5p 策略 / DP5e 引擎），逐格重判后：

| 列 | 拥有的 FR |
|---|---|
| DP5p（`ExtractionOptions` 10 字段 + `buildExtractionOptions` 的 3 条派生规则） | FR2, FR3, FR5, FR6 |
| DP5e（`QuadExtractor` 的格子行走/连接/塌陷/优化） | FR2, FR3, FR5, FR6, FR7, FR8, FR9, FR11 |

**DP5p 的 owner 集是 DP5e 的真子集**：没有任何 FR 只依赖策略而不依赖引擎。两个检验也不变（T1 1/11、T2 1/11，X=45/143）。所以拆列**没有区分力**，只会让矩阵多一列、让「改默认值」和「改算法」看起来是两件事。

但「策略值对象」本身是真实的，只是它应该写成 **DP5 的一行字段级子表**，而不是一列：

| `ExtractionOptions` 字段 | 被谁读 | 影响的 FR |
|---|---|---|
| `islandAreaFraction`, `weldPatches` | `_finalize`（patch 保留/焊接） | FR6，且经丢面影响 FR2 |
| `gradedHoleFilling`, `projectedHoleCaps`, `sealClosedInputHoles` | `_holes.cpp:224-280` | FR6；封盖补面同时影响 FR2/FR5 |
| `localRemesh`, `cleanDegenerate`, `maximumAspect` | 优化/清理/塌陷 pass | FR5；塌陷删面影响 FR2 |
| `sharpEdgeDegrees` | crease 掩码 | FR3 |
| `positionTolerance` | 焊接（由 voxelSize 派生，`autoremesher.cpp:114-115`） | FR5/FR6 的边界情形 |

**给 lead 的结论**：不新增 DP 列；在 DP5 的说明里写「策略表是 DP5 的唯一默认值来源（P1-3 的成果），改一个字段等于改 DP5」。真正值得写进文档的是 *策略与引擎同属一个 DP 是因为它们已被冻结成一个接口*（`QuadExtractor` 存的就是 `ExtractionOptions`，没有第二份默认表），而不是把它们拆开。

### 4.3 DP11 的两个半边

DP11 现在是两类东西：**输入标定**（`BudgetCalibration.efficiency/tolerancePct/source`）与**输出证据**（`BudgetSummary` 14 个字段 + `DiagnosticsStats` 9 个字段）。它们的消费者不同：
- FR2 只依赖**输入半**（efficiency 除数，`quadparameterizer.cpp:55`）；
- FR9 只依赖**输出半**（`budgetSolve`/`diagnostics` 块与告警码）；
- FR11 依赖**派生值**（`budgetErrPct`）。

不建议拆列（拆了 FR2/FR9 的格都还在，行模式不变），但文档里应写成两行子表——否则「FR2×DP11」和「FR9×DP11」看起来是同一种依赖，其实是「输入参数」与「输出契约」两种。

---

## 5. 矩阵（11 FR × 12 DP，X = 42，密度 31.8%）

`X` = 改该 DP 会破坏该 FR 的正确性或契约；`·` = 不会。`†` = 只在可选开关打开时成立（`--symmetry` / `--auto-select --candidate-budget-gate`），矩阵按 X 计。

|  | DP1 输入 | DP2 cover | DP3 特征场 | DP4 引导场 | DP5 提取 | DP6 孔洞 | DP7 UV | DP8 对称 | DP9 报告 | DP10 契约 | DP11 标定/证据 | DP12 导出 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| **FR1** 输入/预检 | X | · | · | · | · | · | · | · | · | · | · | · |
| **FR2** 预算承诺 | · | X | · | X | X | X | · | X† | · | · | X | · |
| **FR3** 特征/边界 | X | X | X | · | X | · | · | · | · | · | · | · |
| **FR4** 引导生效 | X | X | · | X | · | · | · | · | · | · | · | · |
| **FR5** 拓扑质量 | · | X | · | X | X | X | · | X† | · | · | · | X |
| **FR6** 壳体/孔洞 | X | · | · | · | X | X | · | · | · | · | · | · |
| **FR7** 可烘焙 UV | · | · | · | · | X | · | X | · | · | · | · | X |
| **FR8** 对称 | · | · | · | · | X | · | · | X | · | · | · | · |
| **FR9** 可观测性 | X | · | · | · | X | X | X | · | X | · | X | X |
| **FR10** 参数契约 | · | · | · | · | · | · | · | · | X | X | · | · |
| **FR11** 候选选优 | · | X† | · | · | X | · | · | · | X | X | X† | · |
| **列和** | **5** | **5** | **1** | **3** | **8** | **4** | **2** | **3** | **3** | **2** | **3** | **3** |

行和：1 / 6 / 4 / 3 / 6 / 3 / 3 / 2 / 7 / 2 / 5。

读法：
- **DP5 仍是最大共享点（8 个 FR）**，比现文的 7 还多一个（FR11：每个候选都是一次完整 remesh）。
- **DP1 从 2 升到 5**：材质通道、密度/蒙皮输入、输入边界都从 DP1 进入 FR3/FR4/FR6。
- **DP12 一进来就 3 个 owner**：写盘不是「IO 的尾巴」，是 FR5/FR7/FR9 的共同交付点。
- 没有一个 DP 只有一个 owner 且独占一行；唯一「干净」的 FR1 也共享 DP1。

---

## 6. 逐格证据（41 条）

判据一律写成「改 DP_j 的哪一处 → FR_i 的哪个承诺失效」。只写「看起来有关」的不算，故每格都指到函数/字段/分支。行号是工作树行号。

### FR1（1 格）

| 格 | 判据 | 现文 |
|---|---|---|
| FR1×DP1 | 改 `loadObj` 的三角化或丢弃计数（`cli_mesh_io.cpp:115-225`）→ `topology.input` 与 `input_corners_dropped`/`input_faces_skipped`（`main.cpp:121-136, 296-301`）就不再描述输入；`--check-only` 的 advice 也跟着错 | X |

### FR2 预算承诺（5 格）

| 格 | 判据 | 现文 |
|---|---|---|
| FR2×DP2 | 改预算环的采样上限/收敛判据（`parameterizer.cpp:452-480`；`quadparameterizer.cpp:61-78`）→ `predicted`/`attempts` 变，交付数 = `predicted × yield` 跟着变 | X |
| FR2×DP5 | 改提取产出（QEx 闸门 `quadextractor.cpp:139-210`、塌陷/丢弃）→ `facesBeforeHoles`（`:326`）即 `extracted` 变，`actual = extracted × postGain`（`autoremesher.cpp:1276-1286`） | **0 → X**（§8.2） |
| FR2×DP6 | 改 `fixHoles` 封盖（`quadextractor_holes.cpp:261-280`）→ `holesFacesAdded` 计入 `actual`（`budgetcalibration.h:102-108`；`autoremesher.cpp:1288`），而 `budget.withinTolerance` 用交付 quads（`cli_report.cpp:942-980`）。代码注释自述「moves the quad count towards the budget」（`holes.cpp:259-260`） | **0 → X** |
| FR2×DP8 | `--symmetry` 时 `mirrorHalf` 追加面（`autoremesher.cpp:1349`）→ `mirrorFacesAdded` 计入 `actual`；实测 2000 请求 → 2488 交付（+24.4%，§9.3） | **0 → X†** |
| FR2×DP11 | 改 `BudgetCalibration::efficiency`（`budgetcalibration.h:45-51`）→ cover 面积目标按它除（`quadparameterizer.cpp:55` clamp；`autoremesher.cpp:524` 每次传入）；实测 0.955→1.047 把误差从 +5.9% 拉到 −3.9% | X |

### FR3 特征/边界（4 格）

| 格 | 判据 | 现文 |
|---|---|---|
| FR3×DP1 | 改 `usemtl` 解析或 g/o 与 usemtl 的分离（`cli_mesh_io.cpp:112-120, 205-217`）→ `faceMaterialIds` 断链，材质边界不再锁 cross field（`quadparameterizer.cpp:976-977`；`main.cpp:216-217` 只在 `--material-boundaries` 时下发） | **0 → X** |
| FR3×DP2 | 改 cover 对 `faceMaterialIds`/`hardEdgeDegrees` 的消费（`quadparameterizer.cpp:962-977`；签名 `quadparameterizer.h:93-122`）→ 材质边界与硬边不再约束场 | **0 → X** |
| FR3×DP3 | 改 `framefield` 的方向/奇异点（`field/framefield.cpp`）→ 边流与 crease 对齐失效 | X |
| FR3×DP5 | 改 `quadcreasesmoother` 的 crease 掩码/平滑（`quadcreasesmoother.cpp:88-200`）→ crease 覆盖率失效 | X |

### FR4 引导（3 格）

| 格 | 判据 | 现文 |
|---|---|---|
| FR4×DP1 | 改 OBJ 顶点色读取 / `loadDensityMap` / `loadSkinningFile`（`main.cpp:106-160`）→ 自适应密度、外部密度图、蒙皮三个引导输入消失 | **0 → X** |
| FR4×DP2 | 改 cover 对 `faceScaling*`/guidance 的消费（`quadparameterizer.h:93-122`；`parameterizer.cpp:486-503`）→ 自适应/各向异性/密度场不生效 | X |
| FR4×DP4 | 改 motionguidance / kNN 映射（`autoremesher_prepare.cpp`）→ 引导方向本身变 | X |

### FR5 拓扑质量（6 格）

| 格 | 判据 | 现文 |
|---|---|---|
| FR5×DP2 | 改 cover 的整数化/尺度（MILS/curl）→ 提取器脚下的格子几何变，valence/irregular 变 | X |
| FR5×DP4 | 改引导场 → cover 奇异点分布变 → valence/irregular 变 | X |
| FR5×DP5 | 改提取器本体（连接/塌陷/优化）→ 拓扑本身变 | X |
| FR5×DP6 | 改封盖：奇数长度环必出一个三角形（`holes.cpp:404, 416`；3 边环直接三角形 `:451`）→ `nonQuads` 上升，quad ratio 跌破选择器的 98.5% 阈值（`candidateselector.cpp:161-163`） | **0 → X** |
| FR5×DP8 | 平面切割把四边形切成 3–5 边形（`meshsymmetry.cpp:149-201`）→ 实测 `nonQuads` 0→134，quad ratio 94.6%（§9.3） | **0 → X†** |
| FR5×DP12 | 改 writer 的面去重/三角化/逐角 UV（`cli_mesh_io.cpp:545-700`）→ 落盘面表与内存不一致，`topology.same=false`（`main.cpp:569-582`） | 无此列 |

### FR6 壳体/孔洞（3 格）

| 格 | 判据 | 现文 |
|---|---|---|
| FR6×DP1 | 改 `analyzeInput` 的 boundaryEdges/loops（`autoremesher.cpp:1488-1500`）或 loadObj 的边拓扑 → `sealClosedInputHoles` 的推导（`autoremesher.cpp:114-119`）与 `fixHoles` 的输入边界保护（`quadextractor_holes.cpp:224-253`）判错：该开的封上、该封的留着。实测 open 球 `open_boundary_skipped=1`（§9.2） | **0 → X** |
| FR6×DP5 | `extract()` 返回 false 的岛整体消失（`quadextractor.cpp:579-581`；`islandsRefused`）→ 壳体数变 | X |
| FR6×DP6 | 孔洞/patch/壳体本体（`_holes/_merges/_finalize`） | X |

### FR7 可烘焙 UV（3 格）

| 格 | 判据 | 现文 |
|---|---|---|
| FR7×DP5 | 提取器产出 per-vertex/per-face UV 通道，失败才回退 `uvtransfer`（`autoremesher.cpp:702-705, 765-768`）→ 缝布局变 | X |
| FR7×DP7 | unwrap/pack 本体 | X |
| FR7×DP12 | `uvMode` 的写盘通道（vertex/corner/none）由 writer 决定（`main.cpp:517-539`）；`uvStats` 从写出的文件回读（`main.cpp:591-596`）→ 改 writer 等于改「可烘焙」的定义 | 无此列 |

### FR8 对称（2 格）

| 格 | 判据 | 现文 |
|---|---|---|
| FR8×DP5 | 镜像的输入是提取后的四边形网格（`autoremesher.cpp:1349`）；接缝/边界质量决定镜像是否自交 | X |
| FR8×DP8 | 检测/平面估计/吸附/镜像本体 | X |

### FR9 可观测性（7 格）

| 格 | 判据 | 现文 |
|---|---|---|
| FR9×DP1 | 输入块/单位/组计数（`main.cpp:296-301, 766-771`） | X |
| FR9×DP5 | 提取统计（aspect/holes/islandsRefused/qex）进报告与 diagnostics（`autoremesher.cpp:976-990`；`cli_report.cpp:671-703`） | X |
| FR9×DP6 | `holes`/`patches` 块（`main.cpp:783-794`）与 `holes_left_open`（`cli_report.cpp:1077-1095`） | X |
| FR9×DP7 | `uvStats` 块 + 打包遥测（`main.cpp:591-628`；`cli_report.cpp:410`） | **0 → X** |
| FR9×DP9 | 序列化 + `phases`/`quality`/`morph`/`flow`（`cli_report.cpp:285-940`） | X |
| FR9×DP11 | `budgetSolve`/`diagnostics` 块 + 27 个告警码（`cli_report.cpp:791-845`；`main.cpp:654-684`） | X（§8.3） |
| FR9×DP12 | `topology.exported`/`same` + `output_reload_failed`（`main.cpp:569-582, 771-772`） | **0 → X** |

### FR10 参数契约（2 格）

| 格 | 判据 | 现文 |
|---|---|---|
| FR10×DP9 | 契约文件显式枚举 result 块与 `morph/flow/uvStats` 字段（`docs/cli-contract.json` 的 `json.*`）→ 改序列化即破契约 | X（§8.4） |
| FR10×DP10 | 73 行 flag 表/help/契约/`effective_params` 单源（`cli_spec.cpp:464`；`gen_cli_spec.py`） | X |

### FR11 候选选优（5 格）

| 格 | 判据 | 现文 |
|---|---|---|
| FR11×DP2 | `--candidate-budget-gate` 的惩罚项读 `morph.budgetErrPct`（`candidateselector.cpp:158-160`），该值由 cover 预算派生（`meshmetrics.cpp:284`）→ 胜者改变 | **0 → X†** |
| FR11×DP5 | 每个候选是一次完整 remesh，提取质量进评分（`candidateselector.cpp:108-180`） | 原 FR10×DP5（迁移） |
| FR11×DP9 | 分数由 quality/morph/flow 度量算出，胜者 finalize 后重测（`candidateselector.cpp:110-180, 271`） | 原 FR10×DP9 |
| FR11×DP10 | `--auto-candidates 2..6`、`--preset`、`--candidate-budget-gate` 定义搜索空间（`cli_args.cpp:673-676`） | 原 FR10×DP10（拆分后新） |
| FR11×DP11 | 预算闸门读的是 BudgetSummary 派生的 `budgetErrPct`（`candidateselector.cpp:158`；`meshmetrics.cpp:284`） | **0 → X†** |

---

## 7. 与 §3.1 的逐格 diff

### 7.1 结构变化

| 变化 | 内容 |
|---|---|
| 新列 | **DP12 导出物化**（FR5/FR7/FR9 各一格） |
| 行拆分 | 文档 FR10 = 本报告 **FR10（契约）∪ FR11（选优）**；文档 FR10×DP5 迁到 FR11×DP5，FR10 保留 DP9/DP10 |
| DP5 拆列 | 试过、**否决**（owner 集真包含，检验结果不变；§4.2） |
| 数字 | 24/110（21.8%）→ **42/132（31.8%）**：24 = **23 保留 + 1 迁移**；42 = 23 + 1 + **18 新增** |

### 7.2 新增 X（18 格；另 1 格迁移）

| 格 | 一句话 |
|---|---|
| FR2×DP4 | 交付误差随 adaptivity 从 7.5% 变到 5.0%，跨过 ±5% 判据（§8.1） |
| FR2×DP5 | `extracted` 由提取器决定，`actual` 以它为基数（§8.2） |
| FR2×DP6 | 封盖补面计入交付数；代码注释自述会把计数推向预算 |
| FR2×DP8 | 镜像面计入交付数；实测 +24.4% |
| FR3×DP1 | 材质通道从 loadObj 进来 |
| FR3×DP2 | 材质/硬边在 cover 里锁场 |
| FR4×DP1 | 密度图/顶点色/蒙皮是 DP1 的输入 |
| FR5×DP6 | 奇数环封盖产生三角形 |
| FR5×DP8 | 切割产生 3–5 边形；实测 134 个 nonQuads |
| FR5×DP12 | 写盘决定落盘的面还是不是四边形 |
| FR6×DP1 | 开放边界保护以输入边界为参照 |
| FR7×DP12 | `uvMode` 的写盘通道由 writer 决定 |
| FR9×DP7 | `uvStats` 块是 DP7 的证据 |
| FR9×DP12 | `exported/same` 与回读告警 |
| FR11×DP2 | 预算闸门读预算误差 |
| FR11×DP11 | 同上，读的是 BudgetSummary 派生值 |
| FR11×DP10 | 契约表定义搜索空间（`--auto-candidates`/`--candidate-budget-gate`） |
| FR11×DP9 | 文档 FR10×DP9 的选优半独立成格：分数决定胜者（契约半保留在 FR10×DP9） |

### 7.3 撤销 / 迁移

| 格 | 处理 | 理由 |
|---|---|---|
| FR10×DP5 | **迁移**到 FR11×DP5 | 文档 FR10 是「契约+选优」的合体；契约半不碰 DP5，选优半碰 |
| （无） | 没有真正撤销的 X | 我逐格复核了现文 24 个 X，全部有代码证据；问题不在多标，而在少标 |

---

## 8. 四个争议格的裁定

四个格子有同一个根因：**FR2 的定义在「求解预测」与「交付计数」之间摇摆**。现文 §2.1 的 FR2 证据是 `budgetSolve(actual/measured/error/tolerance)`（交付读法），§4.4 的结论却按 `predicted vs requested`（求解读法）判 0。CLI 实现的是交付读法：`budget.withinTolerance` 用交付 `quads`（`cli_report.cpp:942-980`），`reportTargetHealth` 也用交付数（`main.cpp:640`）。**lead 必须在文档里二选一**；选交付读法，下面 8.1/8.2 都是 X，且 FR2 变成 5 个 owner 的聚合承诺。

### 8.1 FR2×DP4：现文 0（「实测证伪」）→ 本报告 **X（弱，条件明确）**

现文用 `audit/ringa_adaptivity.py` 的三档数据判 0。我用同一个球、同一条命令复跑（§9.1），结果与现文表**逐位相同**：

| adaptivity | predicted | actual | err% | measured yield |
|---|---|---|---|---|
| 0.0 | 2053 | 2150 | **+7.5** | 1.0472 |
| 0.5 | 2023 | 2118 | **+5.9** | 1.0470 |
| 1.0 | 2006 | 2100 | **+5.0** | 1.0469 |

裁定 X 的理由：
1. 同一 target 下，DP4 的取值让 `predicted` 移动 **2.3%**（2053→2006）、交付数移动 **2.4%**（2150→2100）。这不是「无可测影响」，而是「可测但小于容差」——现文自己的表就写着 47 个四边形的差。
2. 交付误差从 **7.5% 走到 5.0%**，**跨过了文档自己的 ±5% 判据**。也就是说 `--adaptivity` 的取值决定 FR2 是过还是不过。
3. 「产出率与引导场无关」只证明了 `yield` 这一项稳定（1.0472/1.0470/1.0469），没有证明 `predicted` 与引导场无关——恰恰相反，`predicted` 随 adaptivity 单调下降。

**反证条件（写进文档前必须定）**：若 FR2 定义为「predicted 与 requested 的差 ≤5%」，则三档误差 2.7%/1.2%/0.3% 全在容差内，本格应为 0。现文正是在这个读法下判 0，却用交付读法的 `actual` 做证据——两者互相矛盾。

### 8.2 FR2×DP5：现文从 X 改 0 → 本报告 **恢复 X**

现文的理由（§3.2）是「预算环不再内嵌提取器的行为：产出率由 `BudgetCalibration` 显式传入、由 `measuredEfficiency` 实测回报」。这个理由证明的是**预算环被打开了**，不是**提取器与预算承诺无关**。矩阵判据是后者。

证据：
- `facesBeforeHoles` 在 `fixHoles` 之前钉住（`quadextractor.cpp:326`），`extracted` 就是提取器的产出（`autoremesher.cpp:1037`）；
- `actual = extracted × postGain`（`autoremesher.cpp:1276-1286`），而 `withinTolerance` 判 `actual`；
- 工作树新增的 `extracted/qexYield/postGain/actualScope`（`budgetcalibration.h:87-113`；`cli_report.cpp:791-845`）**本身就是「提取器贡献单列」的自认**：如果提取器与承诺无关，这三个字段没有存在必要。
- 任何让提取少出 5% 面的改动（一个 pass 的阈值、QEx 闸门的 20% 覆盖率线）都会让交付数跌出容差。

**反证条件**：把 FR2 收窄为「求解预测精度」，则 DP5 应为 0——与 8.1 同一个定义选择。

### 8.3 FR9×DP11：现文 X → 本报告 **X（最硬的一格，保留）**

`BudgetSummary`/`DiagnosticsStats` 的字段就是报告的 `budgetSolve`/`diagnostics` 块（`cli_report.cpp:671-703, 791-845`）；27 个告警码里 `budget_calibration_stale`/`cover_attempts_capped`/`island_extraction_refused`/`holes_left_open` 的触发条件都长在这些字段上（`main.cpp:654-684`；`cli_report.cpp:1077-1095`）。删一个字段就少一条可归因路径，FR9 的「只看 JSON 能复述一次运行」直接失效。
**唯一要改的表述**：这是 DP11 的**输出半**；FR2 依赖的是**输入半**。合并成一列掩盖了这个区别。

### 8.4 FR10×DP9：现文 X（合体行）→ 拆分后 **两半都 X，理由不同**

- FR10×DP9（契约半）：`docs/cli-contract.json` 的 `json.*` 显式枚举 `result`/`morph`/`flow`/`uvStats` 字段（我读了该文件，`json.result` 18 项、`morph` 17 项、`flow` 13 项、`uvStats` 50+ 项）。改 `cli_report.cpp` 的键名/形状即破契约。
- FR11×DP9（选优半）：分数由 `qualityStats/morphStats/flowStats` 算出，胜者在 finalize 后重测（`candidateselector.cpp:110-180, 271`）。改度量即改胜者。
现文的 X 没错，错在把「字段形状契约」和「选优度量」压成一格。

---

## 9. 实测（可复跑，夹具在临时目录）

### 9.1 预算 × 引导场（同 §3.2/§4.4 的球，target 2000，exact）

| 运行 | predicted | extracted | actual | quads | qexYield | postGain | err% | measured | calibration |
|---|---|---|---|---|---|---|---|---|---|
| adaptivity 0 | 2053 | 2150 | 2150 | 2150 | 1.0472 | 1.0000 | +7.50 | 1.0472 | default |
| adaptivity 0.5 | 2023 | 2118 | 2118 | 2118 | 1.0470 | 1.0000 | +5.90 | 1.0470 | default |
| adaptivity 1.0 | 2006 | 2100 | 2100 | 2100 | 1.0469 | 1.0000 | +5.00 | 1.0469 | default |
| adaptivity 0.5 + `--assume-yield 1.047` | 2012 | 1922 | 1922 | 1922 | 0.9553 | 1.0000 | **−3.90** | 0.9553 | caller |

读法：
- 默认 0.955 下，**三档全部踩线或超线**（+7.5/+5.9/+5.0），这就是 `budget_calibration_stale` 想抓的东西；
- 把实测值 1.047 喂回去，误差 −3.9%，承诺成立 → **FR2×DP11（输入半）是主项**；
- `postGain=1.0`、`holesFacesAdded=0`：这个球在这个预算下不出孔，所以 DP6 的效应没被触发（见 §12）。

### 9.2 开放边界（去掉北极盖的同一球，target 2000）

| 量 | 值 |
|---|---|
| quads / nonQuads | 2059 / 0 |
| holes | `filled 0, ignored 1, facesAdded 0, open_boundary_skipped 1` |
| err% | +2.95 |
| patches | kept 1, dropped 0, remaining_shells 1 |

`open_boundary_skipped=1` 是 batch-1 开放边界保护在真实运行里的证据：这个 loop 贴着输入自己的边界，所以**故意不封**。它同时是 FR6×DP1 的证据——判据「贴不贴输入边界」来自 `m_vertices/m_triangles`，即 DP1 的数据。

### 9.3 镜像（同一闭合球，target 2000，`--symmetry x`）

| 量 | 无镜像（9.1 的 0.5 档） | `--symmetry x` | 变化 |
|---|---|---|---|
| quads | 2118 | 2354 | +236 |
| nonQuads | 0 | **134** | +134（quad ratio 94.6%） |
| actual | 2118 | **2488** | +370（mirrorFacesAdded） |
| err% | +5.9 | **+24.4** | 预算承诺破裂 |
| extracted | 2118 | 2118 | 提取阶段没变 |

这一组数字同时钉死两格：**FR2×DP8**（交付数 +24.4%）与 **FR5×DP8**（nonQuads 0→134，跌破 98.5% 的选择器阈值）。现文这两格都是 0。

### 9.4 闭合球 6000（反例记录）

quads 6208、nonQuads 0、err% +3.47、holes 全 0。说明「孔洞补面」不是每个资产都触发；FR2×DP6 在本夹具上**未复现**，只有代码证据（§12）。

---

## 10. 独立公理结论

### 10.1 检验一：前缀三角化（仍不可达）

```
placed 1/11, triangularisable = False
stuck: FR2, FR3, FR4, FR5, FR6, FR7, FR8, FR9, FR10, FR11
```

与现文（1/10）一致：**§3.3 的结论成立**。但解释要改：
- 现文说「任何承诺都由 2–4 个阶段共同交付」；实测聚合承诺是 **4–7**（FR3 4、FR11 5、FR2/FR5 6、FR9 7）。
- 现文把「前缀失败」当成可以豁免矩阵的理由；但它同时用「叶子消去 10/10」给解耦评级。前者只能说明「不能排成严格下三角」，后者才是评级的支点。支点塌了。

### 10.2 检验二：叶子消去（不成立）

```
eliminated 1/11   remaining rows: FR1 FR2 FR4 FR5 FR6 FR7 FR8 FR9 FR10 FR11
```

消去 FR3（唯一 owner 是 DP3）之后，**没有任何 DP 只剩一个 owner**：

| DP | 残余 owner 数 | 残余 owner |
|---|---|---|
| DP1 | 4 | FR1, FR4, FR6, FR9 |
| DP2 | 4 | FR2, FR4, FR5, FR11 |
| DP4 | 3 | FR2, FR4, FR5 |
| DP5 | **7** | FR2, FR5, FR6, FR7, FR8, FR9, FR11 |
| DP6 | 4 | FR2, FR5, FR6, FR9 |
| DP7 | 2 | FR7, FR9 |
| DP8 | 3 | FR2, FR5, FR8 |
| DP9 | 3 | FR9, FR10, FR11 |
| DP10 | 2 | FR10, FR11 |
| DP11 | 3 | FR2, FR9, FR11 |
| DP12 | 3 | FR5, FR7, FR9 |

我对 42 个格子逐一做过「撤销这一格再跑 T2」：**42 次全部仍然失败**。所以不可约核不是某一处误标造成的，是共享结构本身。

### 10.3 是「耦合」还是「有环」？

- **实现层无环**：`check_boundaries` 77 文件 0 违反；调用链是 `DP1 → DP2 → DP5 → {DP6, DP7, DP8} → DP12`，`DP4 → DP2`、`DP3 → DP2`，没有 DP→DP 回边。
- **设计矩阵耦合**：Suh 意义上的耦合是「矩阵不能三角化 / FR 不能逐个满足」，不是「代码有环」。这里正是前者：改 DP6 必须同时复验 FR2（计数）与 FR5（四边形占比）；改 DP5 要复验 7 个 FR。
- 因此评级应写成：**实现无环、设计矩阵耦合（共享 DP，非有向环）**。现文的「解耦（无环、每个 FR 有唯一末端 owner）」只剩前半句成立：无环对，「唯一末端 owner」错；而「解耦」这个评级正是用后半句支撑的。

### 10.4 §3.3 的「结构性」是否仍成立

成立，但要换论证：
- 仍然成立的部分：**前缀三角化不可达**，且不可达的原因是 FR 的粒度——预算、质量、可观测性都是**聚合承诺**，天然由多阶段共同交付。把它们切到「一个阶段一个 FR」就是公理二反对的过度抽象。
- 不再成立的部分：不能再用「结构性」给「唯一 owner」背书。恰恰是同一批聚合承诺让叶子消去失败。文档要么承认「耦合但不可避免」，要么把 FR2/FR5/FR9 重新定义成更窄的承诺（代价是矩阵失去用户视角）。

### 10.5 §3.4 的安全变更顺序：删掉，换成复验表

现文的 10 步序是叶子消去的输出；叶子消去 1/11，所以那个序不存在。可操作的替代是「改这个 DP，必须复跑哪些 FR 的检查」：

| 改 | 必须复验 |
|---|---|
| DP1 输入/度量 | FR1, FR3, FR4, FR6, FR9 |
| DP2 cover | FR2, FR3, FR4, FR5, FR11 |
| DP3 特征场 | FR3 |
| DP4 引导场 | FR4, FR5 |
| DP5 提取 | FR2, FR3, FR5, FR6, FR7, FR8, FR9, FR11 |
| DP6 孔洞 | FR2, FR5, FR6, FR9 |
| DP7 UV | FR7, FR9 |
| DP8 对称 | FR2, FR5, FR8 |
| DP9 报告/指标 | FR9, FR10, FR11 |
| DP10 契约 | FR10, FR11 |
| DP11 标定/证据 | FR2, FR9, FR11 |
| DP12 导出 | FR5, FR7, FR9 |

这张表的实际用途：它是「矩阵的列」的直接读法，比任何排序都稳（不依赖三角化假设）。

---

## 11. `audit/triangulate.py` 的同源性判定

**结论：矩阵是硬编码的，脚本与文档是两份手打副本；「可复跑」只证明算术，不证明矩阵。**

证据：
1. 脚本 66 行，第 12–23 行是一个字面量 `M = {...}`，直接写死 10 行 FR 的 DP 列表；全文没有 `open()`、没有 `ARCHITECTURE.md`、没有 markdown 解析。
2. `git log`：`audit/triangulate.py` 只在 `a0640b3`（审计）与 `072a12d`（重写报告）出现；`git diff f2caa27..HEAD` 对这个文件是 **58 插入 / 25 删除（83 行 diff）**——和文档 §3.1 的矩阵在同一轮里被一起改。这是「人工同步两份」的直接痕迹。
3. 没有任何门引用它：`tools/*.py`、`tools/gates/*`、`ci/*` 里 grep `triangulate` 零命中。所以文档矩阵与脚本矩阵漂移时不会变红。
4. 脚本输出里的 `triangularisable = False` / `eliminated 10/10` 是**这份 dict 的性质**，不是代码的性质。任何人不改代码、只改 dict，就能让第二个结论变绿。

**建议**（给 lead 写进 §8.1/§8.2）：矩阵只留一个真相源——要么让 `triangulate.py` 从 `docs/architecture-matrix.json` 读并在 `gates` 里加一道「文档表格 == json」的检查，要么干脆删掉脚本、把两个检验改成对源码的静态提取（如从 `buildExtractionOptions` 的字段与调用点推导）。现状下引用它的数字必须注明「该结果由脚本内字面量 M 决定」。

---

## 12. 没验证到的 / 需要 lead 知道的风险

1. **FR2×DP6 只有代码证据，没有复现**：4000/6000 的闭合球与 2000 的开放球都没有 `holes.filled>0`（`facesAdded=0`）。现文 §4.2/§5.1 提到「6k 预算下 8 个 82 边的环」，那需要另一个资产（或更低的预算/不同的拓扑），仓库里没有。代码路径（`holes.cpp:261-280` + `BudgetSummary.actualIncludesHoleFaces`）足以判 X，但「影响多大」未测。
2. **FR11 的预算闸门没有端到端跑**：`--auto-select` 3 候选 × 球体约需 1 分钟以上，本次只读了调用链（`candidateselector.cpp:158-160`）。未验证「开启后胜者确实变化」。
3. **FR2 的定义**：本报告的 X 判据按「交付计数」读法；若 lead 选「求解预测」读法，8.1/8.2 两格要改回 0，矩阵降到 40/132，叶子消去仍然 1/11（因为 FR5×DP6 独立地破坏了它）。这一点很重要：**即使把 FR2 收窄，唯一 owner 也回不来**。
4. **资产单一**：所有实测只用一个 48×96 球。现文 §4.4 的表能被逐位复现，说明它也是这个球；但「孔洞/材质/多壳体」的行为没有第二个资产佐证。
5. **GUI**：只读了 `params.go` 的 knob 表，没有跑 GUI；`TestKnobDefaultsMatchThePage` 等测试未跑（`go test` 需要 Go 工具链，且可能写缓存）。
6. **文档数字**：§0.2 的 71/54/44/76 全部过期（现为 73/55/46/77）。§3.4 的 `DP2(引导/预算求解)` 标签把 DP2 与 DP4 混了（DP2 是 cover，DP4 才是引导）。§3.2 的「FR2×DP5 改为 0」与「FR2×DP4 改为 0」两条，本报告都反向裁定。
7. **未复核**：现文 §1.2 的模块边与 17 条非 base 边（引 01 号报告与 `check_boundaries` 77/0）；`audit/include_edges.json` 本身在未提交改动里，本次没有重跑 `include_graph.py`。

---

## 13. 给 lead 的改写要点（按优先级）

1. **§0.2/§3 的评级改口**：不要再写「解耦（无环、每个 FR 有唯一末端 owner）」。改成「实现无环（77/0，01 号报告）；设计矩阵耦合：叶子消去 1/11，不可约核 10 行；不存在唯一 owner 的变更序」。
2. **§3.1 矩阵换成本报告的 11×12**（或至少：加 DP12、拆 FR10、补上 18 个 X）。若不想改粒度，必须删掉「叶子消去 10/10」这句话——它与矩阵不自洽。
3. **先定 FR2 的定义**（交付计数 vs 求解预测），再定 8.1/8.2 两格。这是全篇唯一需要 lead 做价值判断的地方；其余格子都有代码证据。
4. **§3.3 保留「前缀不可达是结构性」，但把 2–4 改成 4–7，并删掉用它给解耦背书的写法**；§3.4 的十步序删掉，换成 §10.5 的复验表。
5. **§4.2 的「32 个成员/10 TU」仍然对**；补一句 DP5 的「策略表是唯一默认值来源」（`ExtractionOptions`），但不要把它升成独立 DP——owner 集是引擎的真子集。
6. **§11 的三角化脚本**：要么让它读单一真相源并加门，要么在引用处注明「结果由脚本内硬编码矩阵决定」。
---

## 14. 与 lead 新版 §3（29 X）的逐格对照（收口时补，2026-11-28）

lead 已按工作树重写 `ARCHITECTURE.md`，新版 §3.2 是 **10 × 11、X = 29**。把本报告映射到同一口径（去掉 DP12 的 3 格、把 FR10/FR11 合并回去、消掉重复的 DP9/DP10 两格）后是 **37 格**，且 **新版 29 格是本报告 37 格的子集**：没有一格「我判 0 而新版判 X」。差异是单向的 8 格（我 X、新版 0）：

| # | 格 | 我的证据（一句） | 严重度 |
|---|---|---|---|
| 1 | FR2×DP4 | 同一 target 下 adaptivity 让交付误差 7.5%→5.0%，跨过 ±5%（§8.1/§9.1） | 中（取决于 FR2 定义） |
| 2 | FR2×DP5 | `extracted` 由提取器决定，`actual=extracted×postGain`（§8.2） | 中（同上） |
| 3 | FR3×DP1 | 材质通道从 `loadObj` 的 usemtl 进来，断了就不锁 cross field | 中 |
| 4 | FR3×DP2 | cover 读 `faceMaterialIds`/`hardEdgeDegrees` 锁场 | 中 |
| 5 | FR4×DP1 | 顶点色/密度图/蒙皮是 DP1 的输入 | 中 |
| 6 | **FR5×DP6** | 奇数长度环封盖必出一个三角形（`quadextractor_holes.cpp:404,416,451`）→ nonQuads 上升 | **高：叶子消去的支点** |
| 7 | **FR5×DP8** | 平面切割把四边形切成 3–5 边形（`meshsymmetry.cpp:149-201`）；实测 nonQuads 0→134（§9.3） | **高** |
| 8 | FR9×DP7 | `uvStats` 块是 DP7 的证据契约 | 低 |

### 14.1 在新版 29 格上逐格加这 8 格（不改其它格）

| 变体 | X | T1 前缀 | T2 叶子消去 |
|---|---|---|---|
| 新版 29 格 | 29 | 1/10 | **10/10 pass** |
| + FR2×DP4, FR2×DP5, FR3×DP1, FR3×DP2, FR4×DP1 | 34 | 1/10 | 10/10 pass |
| **+ FR5×DP6** | 35 | 1/10 | **6/10 FAIL**（残余 FR1/FR4/FR5/FR6） |
| + FR5×DP8 | 36 | 1/10 | 5/10 FAIL |
| + FR9×DP7 | 37 | 1/10 | 5/10 FAIL |

**这就是新版 §3.4「叶子消去 10/10 对修正稳健」的边界**：它只差一格。支点是 **FR5←DP6**，不是那 5 个新增格。若新版要保留 10/10，必须在文中明确「孔洞封盖不改变四边形占比」——`quadextractor_holes.cpp` 的封盖分支不支持这句话（奇数环出一个三角形；3 边环直接三角形）。

### 14.2 我同意的新增 5 格

| 格 | 我是否同意 | 补充证据 |
|---|---|---|
| FR2×DP6 | **同意** | `BudgetSummary.actualIncludesHoleFaces` + 代码注释「moves the quad count towards the budget」（`holes.cpp:259-260`） |
| FR2×DP8 | **同意，且比新版写的更硬** | 实测 2000→2488（+24.4%），`mirrorFacesAdded=370`（§9.3） |
| FR10×DP2 | **同意**（仅 gate 开启） | `candidateselector.cpp:158-160`；新版引的 batch1 数字（winner 1/0）我没复跑，但调用链成立 |
| FR10×DP11 | **同意**（仅 gate 开启） | 同上；`budgetErrPct` 来自 `meshmetrics.cpp:284` |
| FR6×DP1 | **同意** | 开放边界保护以输入边界为参照；实测 `open_boundary_skipped=1`（§9.2） |

### 14.3 结构口径的两处差异（不影响上面的判定）

1. **DP12 未采纳**：新版仍把 `writeObj/writeGlb` 放在 DP1 的文件里。若保留 11 列，建议至少在新版 §2 的「跨模块共享」里点明写盘是独立职责，否则 FR7 的「可烘焙」在矩阵里没有落点（本报告 FR7×DP12）。
2. **FR10 未拆**：新版 §3.6 已建议拆，但矩阵按 1 行计。按本报告的口径拆开后是 FR10（契约，2 格）+ FR11（选优，5 格），两半的 X 不重叠（DP9 各一格、DP10 各一格），比合体行更准确。新版若不想改矩阵，可在 §3.6 里引用本报告的 2/5 分配。

### 14.4 一句话给 lead

新版 29 格**方向对、无假阳性**（我逐格复核，没有一格我判 0）；问题只剩「少标 8 格」和由此带来的 **T2 10/10 结论**——它建立在「孔洞封盖不影响四边形占比」这个代码不支持的前提上。把 FR5←DP6 补上（或明确豁免并说明理由），新版的公理判决就能自洽。

