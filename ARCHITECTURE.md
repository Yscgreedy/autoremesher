# AutoRemesher 架构（当前状态）

> **这份文档描述仓库现在的样子。** 审计过程、被推翻的判断、每一轮的取舍在
> [P0-STATUS.md](P0-STATUS.md) 与 [P1-STATUS.md](P1-STATUS.md)；审计原稿（v1，含当时的五条环与评级）存档在
> [audit/architecture-audit-v1.md](audit/architecture-audit-v1.md)，两边结论不一致时以本文为准。
>
> 基线提交 `f2caa27` ｜ 数字全部可用 §8 的命令复跑 ｜ 引用行号取自同一提交

---

## 0. 一页纸

### 0.1 系统边界

```
gui/autoremesher-gui (Go)  --argv-->  autoremesher (C++ CLI)  -->  autoremesher_core (static)
        ^                                     |
        +---- JSON lines / OBJ / GLB <-------+
```

三条产物、两个进程边界：GUI 不链接引擎，契约是 `docs/cli-protocol.md` 描述的 JSON-lines 协议。

### 0.2 三项评级（当前）

| 判据 | 结论 | 依据 |
|---|---|---|
| 模块依赖（include 层） | **解耦（严格 DAG）** | 76 个文件、**0 条向上边**、188 条去重文件边、17 条非 base 模块边 |
| 功能矩阵（FR × DP） | **解耦（无环、每个 FR 有唯一末端 owner），但非严格下三角** | 叶子消去法 10/10 全通；前缀三角化仍不可行——原因见 §3.3，是结构性的而非缺陷 |
| 信息公理 | **仍不合格，但已从“未量化”收敛到“5 处已定位”** | §5 的六维表；最贵的只剩 4 项（P1-1/2/3、跨资产标定） |

四轮改造的净结果：

| 指标 | 审计时 | 现在 |
|---|---|---|
| 耦合环 | 5 条 | **0 条**（A 被实测证伪、B 转为显式输入、C/D/E 已修——逐条见 §4.1） |
| 参数清单份数 | 5 份手写（71/69/67/60/12） | **1 份表 + 3 份生成物**，四向一致性有门 |
| 静默降级 | 9 处 | **1 处**（其余计数+告警、或复查后属设计意图） |
| 治理门 | 8 道（9 道不在 CI） | **16 道，11 道进 CI**，覆盖自检 11/11 |
| 报告能否复述一次运行 | 34/42 个 knob | **44 个键，覆盖全部 54 个 pushedToCore flag**（有门） |
| 预算漂移 | 只有 +64% 的历史文档 | 每次运行报 `budgetSolve`（实测产出率、采样、误差）+ 过期告警 |

### 0.3 当前验证（HEAD 实跑，全绿）

```
check_boundaries      76 files, 0 violation
gen_sources --check   34 sources up to date
gen_cli_spec --check  表 == parser == help == 契约 == 编译产物；effective_params 54/44
smoke_cli             PASS（含 P0/P1 新增的断言：预算块、winner 一致性、effective_params、diagnostics、材质）
smoke_contract        PASS  71 flags / 0 missing / 112 json fields
eqcheck --check       PASS  7 个用例（计数精确 + 面表精确 + 坐标 1e-6）
check_docs            PASS
gates --profile ci    7 pass / 0 fail / 1 known_failure（metrics 需 numpy）
gates --check-coverage 11/11
go test -race         job / server 全绿
```

---

## 1. 模块与分层

### 1.1 强制分层

`tools/check_boundaries.py` 用层序常量机器强制（R1–R8）：

```
base < geom < numeric < field < cover < param < extract < pipeline      (src/core)
cli -> 只有它可以同时看见全部；不得被 core 反向依赖
```

R2 禁止向上 include；R4/R8 是棘轮（库侧输出调用数、单文件 1500 行预算，豁免表 `tools/boundary_baseline.json`）。

### 1.2 实测的模块边（`audit/include_graph.py`）

```
base      -> base
geom      -> base, geom
numeric   -> base, numeric
field     -> base, geom, numeric, field
cover     -> base, geom, numeric, cover
param     -> base, cover, geom, numeric, field, param
extract   -> base, geom, extract
pipeline  -> base, cover, geom, field, param, extract, pipeline
cli       -> base, geom, param, pipeline
```

**向上边 0**。17 条非 base 模块边里，语义接口是 6 条：`cover→numeric`、`param→cover`、`param→field`、`pipeline→{cover,extract,param}`；其余指向 `geom`（数据类型层）与 `base`（纯工具）。

### 1.3 四个冻结契约类型

这是四轮改造新增的架构元素——它们把原先埋在常数、注释与调用顺序里的东西变成了可检查的接口：

| 类型 | 位置 | 冻结的是 |
|---|---|---|
| `BudgetCalibration` | `src/core/cover/budgetcalibration.h` | “多少 UV 面积能活过提取”这个假设，连同它的**来源**（default/measured/caller）；`QuadParameterizer::parameterize` 以 `const BudgetCalibration&` 接收（`quadparameterizer.h:108`） |
| `BudgetSummary` | 同上 | 预算环每次运行的**证据**：requested/predicted/actual、假定 vs 实测产出率、采样序列、是否发散/夹取 |
| `DiagnosticsStats` | `src/core/pipeline/autoremesher.h` | 流水线吞掉的降级（uv 记账、材质、UV 打包），零值也输出 |
| `FlagSpec` | `src/cli/cli_spec.h` | 71 个 flag 的单一真相；`--help`、契约、编译产物都是它的生成物 |

它们都不是抽象层：没有虚函数、没有间接调用，只是**把隐式契约变成值对象**。这是本仓库当前最有价值的结构资产——改动时请复用它，而不是绕过它另开一条通道。

### 1.4 同模块内的共享面

| 头文件 | 行数 | 被几个 TU include |
|---|---|---|
| `src/core/extract/quadextractor_internal.h` | 356 | **10**（quadextractor.cpp 与 9 个 pass 文件） |
| `src/core/param/uvcharts_internal.h` | 725 | 2 |
| `src/core/geom/meshmetrics_internal.h` | 596 | 2 |
| `src/core/pipeline/autoremesher_internal.h` | 399 | 2 |

它们本身不含可变状态（只有常量、inline 纯函数与 POD）；真正跨 TU 共享的状态在 `QuadExtractor` 的 32 个成员里，那是 §4.2 的核心问题。
---

## 2. 功能需求与设计参数（当前）

### 2.1 FR1–FR10

| ID | 功能需求 | 当前载体证据 |
|---|---|---|
| FR1 | 输入解析与几何度量：格式、单位、闭合性、输入拓扑画像 | `cli_mesh_io.cpp` loadObj（含 P1-6 的两个修复计数）/ `analyzeInput` |
| FR2 | 目标密度可控：四边形预算被当成承诺 | `budgetSolve` 块（requested/predicted/actual/measured/error/tolerance/attempts）；`main.cpp:618` 的过期告警 |
| FR3 | 特征与边界保持：锐边、平滑法线、材质边界、crease 覆盖率 | `autoremesher.h` 的 5 个角度旋钮 + `framefield` / `quadcreasesmoother` / `flow` 度量 |
| FR4 | 引导场生效：自适应密度、各向异性、意图、蒙皮 | `field/motionguidance` + `autoremesher_prepare` 的三份 kNN 映射 |
| FR5 | 四边形提取与拓扑质量 | `extract/` 10 个 TU + `geom/topologystats` / `meshmetrics` |
| FR6 | 多壳体与孔洞治理 | `extract/_holes,_merges,_finalize` + `HoleStats` / `PatchStats` |
| FR7 | UV 生成与可烘焙 | `param/uvunwrap` → `uvtransfer` → `uvcharts` |
| FR8 | 对称性：检测/吸附/镜像 | `pipeline/meshsymmetry`（镜像现在搬运材质，`meshSymmetry.h:55`） |
| FR9 | 运行可观测性 | `PhaseTiming` + `budgetSolve` + `diagnostics` + `cli_report` 序列化 |
| FR10 | 参数契约与候选选优 | `cli_spec` 单表 + 生成物 + `candidateselector`（胜者 finalize 后回填分数） |

### 2.2 DP1–DP11

| ID | 设计参数 | 规模/备注 |
|---|---|---|
| DP1 | 输入 IO + 度量 | `cli_mesh_io.cpp` 1297 行（R8 预算 1500 的 86%，无豁免——再长 203 行必须拆） |
| DP2 | cover 预算求解 | `cover/quadparameterizer` 70KB；接受 `BudgetCalibration`（`quadparameterizer.h:108`） |
| DP3 | 特征场 | `field/framefield` + `extract/quadcreasesmoother` |
| DP4 | 引导场 | `field/motionguidance` 25KB + `pipeline/autoremesher_prepare` 22KB |
| DP5 | 提取器 | 10 个 TU 操作 1 个 32 成员对象；`extract()` 单次性已显式（`quadextractor.h:318`） |
| DP6 | 孔洞/patch/壳体 | `_holes` 20KB、`_merges` 7KB、`_finalize` 56KB |
| DP7 | UV | `uvunwrap` 46KB、`uvcharts_pack` 57KB；打包前置失败现在有 `skipReason`（`uvcharts.h:263`） |
| DP8 | 对称 | `meshSymmetry` 30KB；`SymmetryResult::faceMaterials`（`meshSymmetry.h:86`） |
| DP9 | 报告与指标 | `PhaseTiming`/`HoleStats`/`meshmetrics` + `cli_report.cpp` 57KB |
| DP10 | 参数契约面 | `cli_spec.{h,cpp}` 71 行表 + 3 份生成物 + `effective_params`（44 键）+ selector |
| DP11 | 测量与标定契约 | `BudgetCalibration`/`BudgetSummary`/`DiagnosticsStats` + 三个报告块 + 4 个告警码 |

### 2.3 维度检查

- `AutoRemesher`：**43 个 setter / 100 个 `m_*` 成员**（审计时 42/95）。这是本仓库最大的单点配置面。
- `Options`：67 字段（59 knob + 8 簿记）；71 个 `--flag` 字面量；契约 71 条；`effective_params` 44 键。
- 维度结论：**DP 数量不是问题，重复载体才是**——同一个 FR 仍有 2–3 个载体（见 §5.2），但每一处现在都有门或断言盯着。

---

## 3. 设计矩阵与独立公理

### 3.1 矩阵（10 FR × 11 DP，X = 24，密度 21.8%）

|  | DP1 IO | DP2 cover | DP3 特征场 | DP4 引导场 | DP5 extract | DP6 孔洞 | DP7 UV | DP8 对称 | DP9 报告 | DP10 契约 | DP11 标定诊断 |
|---|---|---|---|---|---|---|---|---|---|---|---|
| **FR1** | X | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| **FR2** | 0 | **X** | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | **X** |
| **FR3** | 0 | 0 | **X** | 0 | **X** | 0 | 0 | 0 | 0 | 0 | 0 |
| **FR4** | 0 | **X** | 0 | **X** | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| **FR5** | 0 | **X** | 0 | **X** | **X** | 0 | 0 | 0 | 0 | 0 | 0 |
| **FR6** | 0 | 0 | 0 | 0 | **X** | **X** | 0 | 0 | 0 | 0 | 0 |
| **FR7** | 0 | 0 | 0 | 0 | **X** | 0 | **X** | 0 | 0 | 0 | 0 |
| **FR8** | 0 | 0 | 0 | 0 | **X** | 0 | 0 | **X** | 0 | 0 | 0 |
| **FR9** | **X** | 0 | 0 | 0 | **X** | **X** | 0 | 0 | **X** | 0 | **X** |
| **FR10** | 0 | 0 | 0 | 0 | **X** | 0 | 0 | 0 | **X** | **X** | 0 |

列和：DP5 = **7**，DP2 = 3，DP1/DP4/DP6/DP9/DP11 = 2，DP3/DP7/DP8/DP10 = 1。

### 3.2 与审计时相比变了什么

| 变化 | 原因 |
|---|---|
| 新增 **DP11**（标定与诊断契约） | P0-1/P1-6 把“假定产出率”和“被吞掉的降级”变成值对象 + 报告块 |
| **FR2 × DP5 从 X 改为 0** | 预算环不再内嵌提取器的行为：产出率由 `BudgetCalibration` 显式传入、由 `measuredEfficiency` 实测回报 |
| **FR2 × DP4 从 X 改为 0** | 实测：adaptivity 0/0.5/1.0 下 predicted 与 requested 的偏差 2.7%/1.2%/0.3%，产出率 1.0472/1.0470/1.0469 —— 引导场对预算**没有可测影响**（见 §4.4） |
| FR9 增加 DP11 | 报告现在承载标定与降级的证据 |

### 3.3 两个检验（`audit/triangulate.py`，可复跑）

```
test 1 - prefix order (weak lower triangular)
  placed 1/10, triangularisable = False
test 2 - leaf elimination (one owner per DP)
  eliminated 10/10 rows            remaining rows: none
verdict: acyclic unique-owner order exists (decoupled, not strictly lower triangular)
```

**怎么读这两个结果**：

- 检验一失败是**结构性的**：本域里一个 FR 是“质量承诺”（预算准、UV 能烘焙），一个 DP 是“计算阶段”，任何承诺都由 2–4 个阶段共同交付。要让检验一通过，只能把 FR 切到“每个阶段一个”，那正是公理二反对的过度抽象。
- 检验二通过是**这次改造的实质成果**：它意味着依赖图上不存在环，且每个 DP 都有一个“最后才改它”的 FR。审计时这个检验过不去（`remesh()` 一个 DP 被 13/14 个 FR 依赖）。

### 3.4 安全变更顺序

叶子消去给出的序（**从左到右改**）：

```
DP2(引导/预算求解) → DP5(提取) → DP6(孔洞壳体) → DP11(标定诊断) → DP1(输入)
   → DP9(报告) → DP8(对称) → DP7(UV) → DP3(特征场) → DP10(契约面)
```

工程上更常用的是模块层序（`base → … → pipeline → cli`，由 R2 强制）——两者不冲突：层序管“能不能 include”，这个序管“改谁的时候谁的断言会动”。

---

## 4. 耦合：断掉的与仍在的

### 4.1 五条环的现状

| 环 | 审计时的形态 | 现在 | 证据 |
|---|---|---|---|
| **A** 预算 ↔ 引导场 | cover 吸收密度场的不确定性 | **证伪**（不是“已修”，是实测不存在） | adaptivity 三档：predicted 2053/2023/2006，measured 1.0472/1.0470/1.0469（`audit/ringa_adaptivity.py`） |
| **B** 预算 ↔ 产出率 | cover 内嵌 `0.955` 常数 | **转化为显式输入** | `BudgetCalibration`（带 source）+ `measuredEfficiency` 回报 + `budget_calibration_stale` 告警；常数仍是 0.955，但已是可覆盖、可观测、可告警的输入 |
| **C** 打分 ↔ 后处理 | 快照与交付物不同源 | **断** | 设置指纹幂等（`autoremesher.h:781-783`）+ finalize 后重测胜者（`candidateselector.cpp:256-259`）+ `smoke_cli` 断言；负例可复现旧行为 |
| **D** 契约 ↔ 帮助 | 5 份清单互不一致 | **断** | 单表 + 四向一致性 + `cli-spec` 门；11 个“代码有契约无”已登记，6 条 TODO 帮助文案已补齐 |
| **E** CI 自守护 | 一行 yaml 灭掉全部门 | **断** | `tools/gates/manifest.json` + `run.py --check-coverage`（11/11，manifest 有条目而 workflow 未引用即红） |

### 4.2 仍然存在的耦合（按代价排序）

1. **`QuadExtractor` 的状态机**：32 个成员被 10 个 TU 读写。**阶段顺序已成声明**：`ExtractStage` 枚举 + `enterStage()`，规则是「不递减」（`fixHoles` 可以跑两次，但不能跑到声明在它后面的阶段之前）；四个「反了会坏」里，*weld 先于 seal* 与 *validate 先于 seal* 现在是可执行的约束，跑反了会让该岛 `extract()` 返回 false 并在日志里点名两个阶段。**仍只有注释的两条**：seal 块内不得调 `removeIsolatedFaces`（那不是阶段级规则，该函数之后还会被 validate 合法调用）、以及「改面之后先 `rebuildHalfEdges()` 再 `fixHoles()`」（调用点职责）。阶段**内部**做什么，守卫管不了。
2. ~~13 个 uv 记账点~~ **已收口**：顶点数组的规模只在三个入口改变（`appendRemeshedVertex` / `truncateRemeshedVertices` / `replaceRemeshedVertices`），每个入口自己带 uv，漏写不再是可能发生的事故。仍然裸露的是**内容**——按索引写位置（`m_remeshedVertices[i] = …`）不受约束，不过它改不了对齐。下一条是同一个模块里剩下的顺序问题。
3. ~~25 行 relay 与“只上不下”的映射~~ **已收口**：`autoremesher.cpp` 里 12 处条件下发、10 处 `if (flag) setX(true)` 换成一次 `setExtractionOptions(buildExtractionOptions(...))`；`QuadExtractor` 不再保留第二份默认值（它存的就是 `ExtractionOptions`），两边没有可以漂移的默认表。
4. ~~3 份 chart 定义 / 2 份重叠实现~~ **已收口**：chart 身份由 `unwrapAppearanceUvs` 产出（它本来就得为此切分）、`packUvCharts` 消费；推断保留为回退（无 unwrap 的路径）。两份重叠度量仍在（各自要 island / chart 归属，不能合并），但**已被测量**：`audit/uvoverlap_probe.cpp` 在已知重叠的合成布局上逐格比对，并抓出真差异（见下条）。
5. **报告的字段形状是手写序列化**：`cli_report.cpp` 的 291 个键里 157 个是 camelCase，其中 **51 个**另发一份 snake_case 同名副本（cited 的 420–660 区间里 32 对）；内容覆盖有门（`gen_cli_spec --check`），字段**形状**没有。

### 4.3 冲突型耦合（不是环，是两个 FR 抢一个 DP）

| 冲突 | 争的 DP | 现状 |
|---|---|---|
| seam 预算 vs 重叠率 | DP7 的切分次数 | 800/1k seam 预算 vs overlap 目标，pack 内部按 (in budget, overlap) 选优；`UvPackResult.seamBudgetDecision` 说明它选了哪边 |
| aspect 钳制 vs 流形性 | DP5 的塌陷 | `AspectStats.rejected` 记录“会让某条边出现第三个面而不得不放过的塌陷” |
| 预算精度 vs 耗时 | DP2 的采样次数 | `--cover-attempts N` 实际封顶 4 次（`quadparameterizer.cpp` 的 `min(4, …)`）——仍是“说谎的旋钮”，见 §5.2 |

### 4.4 环 A 的实测修正（保留，因为它是当前证据）

| target | predicted | actual | error% | measured yield | assumed |
|---|---|---|---|---|---|
| 500 | 493 | 516 | 3.2 | 1.0467 | 0.955 |
| 1000 | 1001 | 1048 | 4.8 | 1.0470 | 0.955 |
| 2000 | 2023 | 2118 | 5.9 | 1.0470 | 0.955 |
| 4000 | 4042 | 4232 | 5.8 | 1.0470 | 0.955 |
| 8000 | 8064 | 8444 | 5.6 | 1.0471 | 0.955 |

结论：搜索准（predicted 与 requested 差 0.3–2.7%），误差来自常数本身（实测 1.047 vs 假定 0.955，稳定），与引导场无关。
`autoremesher.h` 里“adaptive scaling field can leave the requested count off by 2x”那句注释描述的是**闭环出现之前**的行为，不是现在的。
---

## 5. 信息公理：现在的信息量在哪

### 5.1 六维量化表（当前实测）

| 维度 | 实测 | 与审计时相比 |
|---|---|---|
| 隐含前置条件 | `extract()` 单次（**已显式拒绝**）、`remesh→finalize` 窗口（**已幂等**）、pack 前置（**已报**）、材质映射（**已报**）、uv 与顶点对齐（**已收口到 3 个入口**）、日志 sink 顺序（**已缓冲区兜底**：先写的几行在 `setSink` 时补发）、`m_threadStatus` 裸指针按指针比较（未变） | 7 条最贵的里 6 条已处理 |
| 隐式调用顺序 | extract 的 11 个阶段改为非递减声明并由 `enterStage()` 强制（跑反即拒绝该岛并点名）、pack 4 阶段 | sink 顺序（P1-3）与 extract 阶段顺序都已显式；pack 的顺序仍是直线代码 |
| 配置自由度 | **43** setter / **100** `m_*` 成员；67 Options 字段；71 flag；31 个布尔；7 个 `--no-*`；**18 处 getenv，其中 5 个是行为开关**（已各自只做一件事） | setter +1（标定入口），getenv +1（从 `AR_LEGACY_EXTRACT` 拆出 `AR_LEGACY_SNAP`），语义污染减少 |
| 跨模块隐式同步 | **1 份 flag 表 + 3 份生成物**（审计时 5 份手写）；44 个 `effective_params` 键覆盖 54 个 pushedToCore flag；chart 定义 3→1（unwrap 产出、pack 消费）；仍有 2 份重叠度量（已测一致）与 6 处角度单位 | flag 清单 5→1，chart 3→1 |
| 异步/并行边界 | 14 个并行点、2 mutex、9 atomic；`m_threadStatus` 存裸 `const char*` 且按指针比较（`autoremesher_prepare.cpp`） | 未变 |
| 边界异常负担 | **0 处静默**：UV 通道丢弃写 `uvVertexChannelIncomplete`/`uvFaceChannelIncomplete`，被拒绝的岛写 `islandsRefused` 并发 `island_extraction_refused`（此前「一个岛没出网格」只表现为面数不够） | 9 → 1 → 0，且拒绝路径现在可归因 |

### 5.2 仍然“说谎”的旋钮

| 旋钮 | 声明 | 实际 |
|---|---|---|
| ~~`--cover-attempts N`~~ | N 次采样 | **已修**：封顶仍是 4（一次 solve 约 1.8 s，更多采样只改善面积估计、不改善命中），但报告写 `attemptsRequested` / `attemptsAllowed`，被截时发 `cover_attempts_capped` |
| ~~`--uv-pack-repairs N`~~ | 修复预算 | **已修**：0 不再被改写成 1（核心本来就把 0 和 1 都读成「第一版布局不动」），帮助里写明；core 默认 3 与 CLI 默认 12 属于库/产品分工——CLI 总是自己传值，core 的默认到不了用户 |
| ~~`--legacy-target-quads`~~ | 关闭精确预算 | **真缺陷，已修**：GUI 只发正向 flag，取消勾选后什么都不发，CLI 保持默认 true——实测 2118 / 2118 / 1626（勾选 / 取消 / 显式 legacy）。`knobs` 表现在带 `offFlag`，值为 false 时发 `--legacy-target-quads` |
| ~~`AR_LEGACY_EXTRACT`~~ | 调试开关 | **已修**：拆成 `AR_LEGACY_EXTRACT`（提取实现）与 `AR_LEGACY_SNAP`（cover 取整），一变量一效果；三种组合实测三个不同 OBJ |
| ~~`--no-graded-holes` 等 `--no-*`~~ | 关闭该行为 | **已修**：提取器读的就是 `ExtractionOptions` 本身，没有第二份默认值可翻 |

### 5.3 已消除的对照

| 项 | 之前 | 现在 |
|---|---|---|
| flag 真相 | 5 份手写、11 个“代码有契约无”、2 个隐形 flag | 1 份表 + 3 份生成物 + 四向校验 + `cli-spec` 门 |
| 报告复述 | 34/42 个下发的 knob | 44 键覆盖 54 个 pushedToCore flag，`EFFECTIVE_ALIAS` 声明每个落点 |
| 预算证据 | 需要 `AR_TRACE_EXACT_TARGET` 才看得见采样 | `budgetSolve` 一等字段 + 过期告警 |
| 降级 | 9 处静默 | **0 处静默**：计数 + 告警 + 显式拒绝 + 复查定性各就其位；其中 2 条告警分支在本仓库没有可触发资产，登记为防御性代码 |

---

## 6. 治理

### 6.1 门（16 道，11 进 CI）

| id | profile | runner | 保护 | 说明 |
|---|---|---|---|---|
| `sources` | ci,local | python | FR-1/2/4/9 | `cmake/core_sources.cmake` 必须等于源树 |
| `structure` | ci,local | python | FR-1/2/3 | R1–R8 分层与预算棘轮 |
| `cli-spec` | ci,local | python | FR-5/10 | 表 == parser == help == 契约 == 编译产物 |
| `manifest-verify` | ci,local | python | FR-6 | `dist/` 交付物身份 |
| `metrics` | ci,local | python | FR-7 | 指标脚本自检（本地缺 numpy → known_failure） |
| `smoke` | ci,local | binary | FR-5 | CLI 行为与报告断言 |
| `contract` | ci,local | binary | FR-5/6 | 契约字段 + `--help` 快照 |
| `glb-quads` | ci,local | binary | FR-5 | 自造 GLB 夹具的四边形往返 |
| `bench-build` | ci,local | binary | FR-4/9 | bench 可构建 |
| `docs-consistency` | ci,local | python | FR-10 | README 路径 + help 快照 + 计划文档声明可定位 |
| `anchors` | ci,local | python | FR-7 | `tools/eqcheck.py --check`（7 用例语义等价） |
| `capability` / `v16-contract` / `uv-accept` / `retest-matrix` | local | — | FR-5/8 | 需要仓库外的 `.obj` 资产 |
| `format` | local | — | — | `ci/lint.sh` 是原地重写，不是检查；CI 用 `development.yml` 的 pinned clang-format |

`run.py --check-coverage` 会拦住“登记了但 workflow 没引用”的门（当前 11/11）。

### 6.2 已知空洞（不影响当前绿）

- `metrics` 需要 `numpy`，本地未装 → CI 里 `known_failure`，装 `numpy==2.3.5` 即绿。
- 4 道验收门需要资产库，manifest 里写了原因；补资产后可一键提升。
- `docs/` 仍被 `.gitignore:82` 整体忽略，但 `cli-help.txt`/`cli-contract.json`/`regression-anchors.json` 是 force-add 跟踪的——新文档放进去会静默消失。
- `check_v16_contract.py`（强制 `texelPerQuad>=16`）与 `uv_accept.py`（声明该要求已撤销）互相矛盾，登记为 `known_conflict`，未擅自改判。

---

## 7. 剩余路线

| # | 项 | 消除什么 | MVP 边界 |
|---|---|---|---|
| ~~P1-1~~ | ~~顶点+UV 收敛到 3 个变更入口~~ **已完成** | 18 处手配（6 次追加、4 次回滚、5 次整表替换、3 份压缩）+ 5 个 helper → 3 个入口 + 1 个计数型丢弃；`vertexUvsDropped` 不再重复计数 | 返回类型未动，7 个等价性用例与 weld 路径前后二进制逐字节一致 |
| ~~P1-2~~ | ~~chart 身份成为 param 的一等输入~~ **已完成（连同一次实测发现的缺陷）** | 3 份 chart 定义 → 1 份（unwrap 产出、pack 消费、推断作回退）；2 份重叠度量**经实测修正为同一语义** | 顺带查出：packer 的重叠数**按 claim 计**、导出端按 cell 计，同一布局会给出 100.9% vs 100.0%。已改为数 cell，`audit/uvoverlap_probe.cpp` 作为可重跑的对比 |
| ~~P1-3~~ | ~~`ExtractionOptions` / `PostProcessOptions` 值对象~~ **已完成（一个，不是两个）** | 25 行 relay、10 处“只上不下”、日志 sink 顺序约束 | 后处理段没有 relay——它直接读 `AutoRemesher` 自己的成员，所以 `PostProcessOptions` 没有消费者，未造。`QuadExtractor` 的单个 setter 保留给嵌入方 |
| ~~P1-7~~ | ~~GUI 参数表驱动~~ **已完成** | 5 份手写定义（struct / wire struct / 默认值 / 区间 / `Args()` 的 if 链）→ 1 张 `knobs` 表；剩下的两份（`index.html`、`docs/cli-contract.json`）**用测试对比**而不是靠人记 | `Params` 改成 name→value 的 map（不发回客户端，线格式不变）；`TestKnobsExistInTheCliContract` / `TestKnobDefaultsMatchThePage` 双向看守，负例已验证 |
| — | ~~跨资产重新标定~~ **不算架构债**（2026-11-27 决定） | 它是**拟合常数**：`efficiency` 是「cover 面积 → 面数」的换算率，算法一改就作废，重标定只是追着算法跑。架构该做的三件事已完成：可注入（`setBudgetCalibration`）、可测量（`budgetSolve.measuredEfficiency`）、可告警（`budget_calibration_stale`）。实测分布（1.047–1.120，中位 1.076）留在 `audit/efficiency_spread.py` 里，作为**算法改动前后的对照工具**，不是待办 | 若要让面数自动落在目标上，正确的方向是让循环把上一轮的实测产出率喂给下一轮（每岛自标定），而不是维护一个全局常数——那是算法工作 |
| ~~—~~ | ~~UV 双通道失败仍静默~~ **已完成** | 最后一处降级 | 两个布尔进 `diagnostics`，两条告警各自说清退路；`--no-uv` 明确不算降级。无资产能触发真分支，已登记 |

### 7.1 明确的非目标

- **不追求纯下三角矩阵**（§3.3 已说明为什么在本域不可达）；
- **不按文件继续切分**（R8 只在 `src/core` 生效；当前最大是 `cover/quadparameterizer.cpp` **1414/1500**，其次 `pipeline/autoremesher.cpp` 1395、`extract/qexextractor.cpp` 1387。`src/cli/cli_mesh_io.cpp` 1297 行，不在 R8 的检查范围里）；
- **不引入 DI 框架或虚接口层**：当前的结构收益来自四个值对象契约，不是来自间接层；
- **不动公开签名**：43 个 setter、CLI 已消费的 JSON 块、`--help` 的 71 个拼写。

---

## 8. 方法与复现

### 8.1 判定规则

1. `A[FR_i][DP_j] = X` 当且仅当修改 `DP_j` 会影响 `FR_i` 的**正确性或契约**；纯工具调用（`Vector3`、Eigen、`logging` 的静默写）不记 X。
2. 不算耦合的三类：稳定的纯函数基础库；单向数据产出（下游读上游不是耦合）；编译期生成物。
3. 环的判据：实现依赖图上的 `DP_a → DP_b`（a 的实现内嵌了 b 的输出语义）与 `DP → FR`（修改破坏承诺）交替构成闭路径。
4. 三角化判据（可执行）：见 `audit/triangulate.py` 的两个检验；前缀序失败 ≠ 有环，叶子消去失败才是有环的必要信号。
5. 信息量 I 的代理指标：隐含前置条件数、隐式顺序数、配置自由度、跨模块隐式同步、异步边界数、静默降级数。

### 8.2 复现

```powershell
scripts\build_cli.bat
python tools/check_boundaries.py .
python tools/gen_sources.py --check
python tools/gen_cli_spec.py --check
python tools/smoke_cli.py
python tools/smoke_contract.py build/cli/dist/autoremesher.exe --check-help docs/cli-help.txt
python tools/eqcheck.py --check
python tools/check_docs.py
python tools/gates/run.py --profile ci --runner python
python tools/gates/run.py --check-coverage
cd gui; go vet ./...; go test ./... -race

# 架构分析（本文的数字来源）
python audit/include_graph.py     # 模块边、向上边、内部头 fan-in
python audit/counts.py            # 配置面计量
python audit/triangulate.py       # 两个独立公理检验
python audit/ringa_probe.py       # 预算矩阵（500..8000）
python audit/ringa_adaptivity.py  # 引导场对预算的影响
```

### 8.3 文档地图

| 文件 | 是什么 |
|---|---|
| `ARCHITECTURE.md` | **本文**：当前架构、矩阵、评级、剩余路线 |
| `P0-REFACTOR-PLAN.md` | P0 的计划（含未采纳的写法与原因） |
| `P0-STATUS.md` | P0 执行记录：证据、偏差、负例测试、8 个提交 |
| `P1-STATUS.md` | P1 执行记录：四项修复、环 A/B 的实测修正、环 C/D/E 的关闭、材质保留 |
| `audit/findings-*.md` | 五层审计原始证据（pipeline/extract/cli/gui/gov） |
| `audit/evidence/measurements.md` | 机器可验证的数字底稿 |
| `audit/architecture-audit-v1.md` | 审计原稿（v1）：当时的五条环、评级与推断 |


