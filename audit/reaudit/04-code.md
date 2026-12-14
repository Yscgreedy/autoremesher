# 04 代码面分离审计 — src/core 8 模块 + cli + gui

> 状态：2026-11 快照 / 对应 commit `0374d9b` / 历史记录

基线 `0374d9b`，只读（除本目录外未改任何文件）。方法：自带 resolver 展开三种 include 形式（`<AutoRemesher/X>`、`<core/module/f.h>`、相对）算闭包与模块矩阵；符号级判定逐文件读后手判，不靠图推。机器可读证据见 `code-facts.json`。

## 0. 结论先行

**代码面没有分离，只是分了目录。** 向上 include 确实为 0（`check_boundaries` 79 文件 0 违规），但四个「为减耦合而做」的结构各自生产了新的隐式耦合：

| # | 结构 | 设计意图 | 实测结果 |
|---|---|---|---|
| 1 | 26 个 `include/AutoRemesher/*` 转发头 | 公共 API 边界 | 它其实是库内部接线：src 里 `<AutoRemesher/X>` **132 次** vs `<core/...>` **63 次**；转发层自己不在任何检查范围（`:68`） |
| 2 | 5 个 `*_internal.h` | 模块私有 | `quadextractor_internal.h` 被**对外头** `quadcreasesmoother.h` include（fan-in 10）；internal = 10 个 TU 的私有 ABI |
| 3 | `ExtractionOptions` 值对象 | 一处开关 | 只统一了 extractor；pipeline 仍留 8 个同义成员 + 9 个 0 调用者 setter 别名，靠 `buildExtractionOptions()` 手抄 |
| 4 | QuadExtractor 拆 9 个 TU | 按职责拆 | 拆的是函数不是状态：5 个成员被 7–8 个 TU 同时读写，只有 16/26 属于单个 TU |

判定：**目录分层成立，代码分离不成立**——耦合从 include 面转移到了共享状态与重复真相。

## 1. 头文件契约与转发层

| 模块 | 对外头（经转发） | internal 头 | fan-in | 契约判定 |
|---|---|---|---|---|
| base | Double/Radians/Vector2/Vector3/Progress/PositionKey | — | — | 清晰；隐患：`positionkey.h` 的 `thread_local` 容差被 extract 改写 |
| geom | Deviation/MeshMetrics/MeshSeparator/SurfaceMesh/TopologyStats | `meshmetrics_internal.h` | 2 cpp | 清晰；`topologystats.h` 229 行是报告词表，不含几何 |
| numeric | ConstrainedLeastSquares/MixedIntegerLeastSquares | — | — | 清晰（Eigen + base） |
| field | FrameField/MotionGuidance/SingularitySimplifier | — | — | 清晰；simplifier 自存 `m_sharpEdgeDegrees`（选项第二份） |
| cover | QuadParameterizer（+`budgetcalibration.h`） | — | — | 契约错位：预算词表被 param/pipeline include |
| param | Parameterizer/UvCharts/UvTransfer/UvUnwrap | `uvcharts_internal.h` | 2 cpp | 仅目录：`parameterizer.cpp` 直连 field+cover 四个头 |
| extract | QuadExtractor | `quadextractor_internal.h` | 9 cpp + 1 头 | 粘连：internal 进了对外头 |
| pipeline | AutoRemesher/IsotropicRemesher/CandidateSelector/MeshSymmetry | `autoremesher_internal.h` | 3 cpp（fingerprint 不用） | 粘连：895 行头 / 105 成员 / 3 个外来契约类型 |
| cli | 无对外头（`cli_internal.h` 全局） | `cli_internal.h` | 5 cpp（含未编译的 cli_spec.cpp） | 仅目录 |

**转发层实测**：26 个头里 24 个用相对形式 `../../src/core/...`，2 个用 `<core/...>`（CandidateSelector、MotionGuidance，也是唯一两个没有 license 的 1 行头）。也就是说：**公共头用私有写法，而公共写法又被库内用了 132 次**——同一批头两种方言，边界取决于你看哪一行。

### 1.1 聚合头闭包

`#include <AutoRemesher/AutoRemesher>` → **23 个项目头**（10 个转发头 + 13 个真实头），跨 7 个模块：

| 模块 | 真实头 | 为什么在闭包里 |
|---|---|---|
| base ×4 | double / progress / vector2 / vector3 | 值类型 |
| geom ×3 | deviation / meshmetrics / **topologystats** | TopologyStats 是值成员 |
| cover ×1 | **budgetcalibration** | `m_budgetCalibration` 值成员 |
| extract ×1 | **extractionoptions** | 仅 `buildExtractionOptions()` 返回类型（`autoremesher.h:840`）→ 可前向声明 |
| field ×1 | motionguidance | 值成员 |
| param ×1 | uvcharts | `UvPackResult` 值成员 |
| pipeline ×2 | autoremesher / meshsymmetry | 主体 |

→ **聚合头确实把 extract 与 cover 的契约类型暴露到了外部**；且 `autoremesher.h:29`（转发）与 `:36`（直连）把 `topologystats.h` 各 include 一次——同一文件两票。`cli_internal.h` 闭包 20 个头。

## 2. include-what-you-use 抽样（覆盖 8 模块 + cli，逐文件核对；明细见 code-facts.json）

| 文件 | 项目 include | 未用 | 仅类型可前向/可换成 Vector | 判 |
|---|---|---|---|---|
| `cli_args.cpp` | 9 | **6** | — | 纯 argv 解析，6 个 include 一个符号都没用；`cli_internal.h` 已提供 |
| `cli_mesh_io.cpp` | 8 | **4** | MeshMetrics / MeshSymmetry / UvCharts | 真正要的是 Vector2/3（13/36 处） |
| `cli_report.cpp` | 8 | 1 | MeshSymmetry | 顶部 6 头块与 `cli_internal.h` 重复 |
| `quadextractor.cpp` | 5 | 0 | — | `Log::` 17 处，全用 |
| `quadextractor_optimize.cpp` | 4 | 0 | — | `Log::` 8 处（符号启发式误报，已复核） |
| `quadextractor_finalize.cpp` | 6 | 0 | — | internal.h 与 quadextractor.h 重复，但 detail:: 直用 |
| `quadextractor_connections.cpp` | 5 | 0 | — | `Double::isZero` 4 处 |
| `autoremesher.cpp` | 10 | 0 | UvCharts（只取 UvPackResult） | 3 条与 `autoremesher_internal.h` 重复 |
| `autoremesher_prepare.cpp` | 4 | 0 | — | 2 条重复 |
| `qexextractor.cpp` | 2 | 0 | SurfaceMesh（只要 Vector + 1 个 helper） | — |
| `parameterizer.cpp` | 7 | 0 | — | 真实依赖（field/cover）没写进自己的头 |
| `meshmetrics.cpp` / `_seams.cpp` | 2 / 2 | 0 | — | 干净 |
| `uvcharts_pack.cpp` / `uvcharts_stats.cpp` | 2 / 2 | 0 | — | 自己的头被 internal 头重复带进，合理 |
| `framefield.cpp` | 3 | 0 | — | 干净 |
| `constrainedleastsquares.cpp` / `mixedintegerleastsquares.cpp` | 2 / 2 | 0 | — | 干净 |
| `topologystats.cpp` / `deviation.cpp` / `uvtransfer.cpp` / `singularitysimplifier.cpp` / `quadparameterizer.cpp` | 1–5 | 0 | — | 干净 |

**统计与它对闭包的贡献**：cpp→项目 include 共 **136 条**，其中 **46 条（34%）传递冗余**（目标已被同 TU 另一条 include 完整带到；本 TU 自己的头不计入）。冗余最集中的是 cli：25 条 cli→转发头里 **24 条**冗余（4 个 TU 复制同一个 6–7 头块）。
但把 46 条全删，`<AutoRemesher/AutoRemesher>` 的闭包一个节点也不会少——13 个真实头里只有 `extractionoptions.h` 能靠前向声明摘掉，其余被**值成员**钉住。**所以链膨胀不是 IWYU 问题，是类型所有权问题。**

## 3. 契约类型放错层（只判断，不改）

| 类型 | 名义归属 | 实际 include 者 | 上移/独立后的成本 |
|---|---|---|---|
| `extract/extractionoptions.h` | extract | `quadextractor.h`、`pipeline/autoremesher.h:35` | **低**：pipeline 只把它当 `buildExtractionOptions()` 返回类型，改前向声明 + .cpp include，聚合闭包 -1，零语义变化 |
| `cover/budgetcalibration.h` | cover | `quadparameterizer.h`、`param/parameterizer.h:26`、`autoremesher.h:34` | **中**：4 个类型（BudgetCalibration / BudgetAttemptSummary / BudgetSummary / CalibrationSource）被 3 模块共用，值成员钉住不能前向声明；独立成 contract 头要动 3 处 include + 1 处定义，报告 JSON 键不变 |
| `geom/topologystats.h` | geom | `autoremesher.h:36`（且 `:29` 已由转发头带进） | **中**：229 行纯词表、已无几何；直接 includer 只有 pipeline 1 个（CLI 走转发头），边数代价极小，代价在「谁拥有报告 schema」的语义与 12 个 struct 的搬家 |

一句话：**方向合法 ≠ 层次正确**。三者都在 R2 许可的方向上，但它们都是「跨模块契约」被塞进了某一个实现模块的目录里；聚合头因此从「公共 API」变成了「契约泄漏口」。

## 4. 单一职责与共享状态

**QuadExtractor：9 TU 共享 26 个 `m_*`**（`quadextractor.h:293-682`，682 行头）

| TU | 行 | 用到共享成员 | | 成员 | 出现在几个 TU |
|---|---|---|---|---|---|
| `quadextractor.cpp` | 982 | 17 | | `m_vertices` | 8 |
| `_collapses.cpp` | 916 | 5 | | `m_triangles` | 8 |
| `_connections.cpp` | 571 | 6 | | `m_remeshedVertices` | 8 |
| `_finalize.cpp` | 1262 | 8 | | `m_remeshedPolygons` | 8 |
| `_holes.cpp` | 580 | 9 | | `m_options` | 7 |
| `_merges.cpp` | 167 | 2 | | `m_remeshedVertexUvs` / `m_extractionStats` | 3 / 3 |
| `_optimize.cpp` | 1347 | 6 | | `m_triangleUvs` / `m_halfEdges` / `m_addedConnections` | 2 / 2 / 2 |
| `_patterns.cpp` | 222 | 5 | | 其余 16 个 | 1 |
| `_surface.cpp` | 335 | 9 | | | |

共享成员组（按语义）：**网格状态**（vertices/triangles/remeshed*）、**配置**（m_options + 3 个孔洞阈值字段，后者不在 options 里）、**统计/进度**（m_extractionStats、m_progressHandler、m_lastStage/m_stageOrderBroken）。这四组就是隐式耦合本体：任一 TU 都能改写网格状态，签名里看不出来。

| 对象 | 规模 | 结构事实 |
|---|---|---|
| `AutoRemesher` | 895 行头 / **105 数据成员** / 86 公共方法（43 setter + 43 访问器）/ 20 私有方法 / 4 TU | `autoremesher_internal.h` 只被 3 个 TU 用（fingerprint TU 独立）；状态按阶段分组但同处一个类 |
| `cli_report.cpp` | **1415 行 / 30 个自由函数** | 三职责混装：JSON 发射（≈24 函数）、健康/告警策略（7 个 `report*Health` + `buildAdvisory`）、信号与进度胶水（`handleInterrupt`/`reportProgress`）；`g_interrupted` 定义于此、`extern` 声明在 `cli_internal.h:259` 却**无人读** |
| `QExExtractor` vs `QuadExtractor` | 1389 / 6382 行（9 个 TU 合计），`AR_LEGACY_EXTRACT`（`quadextractor.cpp:137`）切换 | 见下 |
| UV 三件套 | uvunwrap 1162 / uvtransfer 310 / uvcharts_pack 1133 + uvcharts_stats 368 | 边界清楚：uvunwrap 不 include UvCharts（0 依赖）、uvtransfer 只依赖 Vector、uvcharts 有 public/internal 双头。唯一隐式：`uvunwrap.cpp:953` 用注释复述了 `packUvCharts` 的扇三角约定（0,2）——**约定靠散文共享** |

**QEx 一致性门实测**（`tools/qex_consistency.py`，manifest `ci=true`）：

| 断言 | 内容 |
|---|---|
| 拓扑 | 闭合输入两条路 0 边界边；流形 0 非流形边、1 连通分量；亏格 0/1 的 V−E+F = 2/0 |
| 质量 | quad 比 ≥0.95 且两路差 ≤0.05；面数在 0.75–1.35×target 且两路相差 ≤25%；包围盒各轴 5% 内 |
| 回退 | `check_fallback`：人造 cover 上 `qexFallbackIslands ≥ 1`，且回退输出与 legacy **逐字节相同**（`:289`） |
| **不**断言 | 面数相等（圆柱 2111 vs 2102）、顶点坐标相等（sphere-2k 同 2118 面、不同 sha256） |

→ 门是**带宽检查**，不是等价性证明；唯一逐字节断言只覆盖回退路径。两套实现（QEx 1389 行 vs legacy 6382 行）没有结构性共享，改一侧不影响另一侧的正确性。

## 5. 幽灵源与重复真相（调用者计数）

| 项 | 结论 | 证据 |
|---|---|---|
| **`src/cli/cli_spec.cpp`（466 行）** | **未参与编译**，且无人 include `cli_spec.h` | ① `CMakeLists.txt:101-105` 只列 main/cli_args/cli_mesh_io/cli_report ② `build/cli/autoremesher.vcxproj:373-375` 同样三个 TU ③ `build/cli/autoremesher.dir/Release/` 无 `cli_spec.obj` ④ 该目录全部 `.tlog`（CL.read/CL.write/Cl.items/link）grep `cli_spec` = 0 |
| `src/cli/cli_usage_generated.h` | 生成物，但**在用** | `gen_cli_spec.py --write-inc` 产出，`cli_args.cpp:151` 以 `kUsageText` 使用，`--check` 逐字节复现（224 行） |
| `docs/cli-contract.json` | 生成物 + 外部契约 | 73 条 flags，11 条 `since=null`；与表的唯一关系是 `gen_cli_spec.py --check` 文本比对 |
| `gui/internal/server/paths.go` | **0 调用者** | `resolveDir`/`withinRoots`/`isWithin` 在 gui 内除 `paths_test.go` 外 0 引用（文件自述「nothing calls these functions yet」） |
| `extern g_interrupted`（`cli_internal.h:259`） | **0 外部读者** | 定义与全部 3 处使用都在 `cli_report.cpp` |
| QuadExtractor 9 个单选项 setter | **0 调用者** | `setPositionTolerance/setIslandAreaFraction/setWeldPatches/setGradedHoleFilling/setProjectedHoleCaps/setSealClosedInputHoles/setCleanDegenerate/setMaximumAspect/setLocalRemesh` 全是写 `m_options` 的 inline 别名；唯一配置入口是 `autoremesher.cpp:579` 的 `setExtractionOptions` + `:585-586` 两个孔洞 setter |
| `UvTransfer::locate` | **0 外部调用者** | 管线用 `evaluate`/`locateTriangle`（`autoremesher.cpp:805`） |

「一份表 + 三份生成物」的真相是：**表不编译**，可执行真相是 `parseArgs()`；表是文档镜像，靠 `gen_cli_spec.py:309-320` 的正则（只认 `arg == "--x"` 这一种写法）与 `parseArgs` 对齐。门是真的，但它守的是「文档与解析器不漂移」，不是「一个数据结构驱动一切」。

## 6. 接口宽度

| 量 | 值 | 说明 |
|---|---|---|
| flag / pushedToCore | 73 / 55 | `gen_cli_spec.py --check` 实测 |
| `Options` 字段 | 72 | `cli_internal.h` |
| AutoRemesher setter | 43 | `main.cpp` 43 处 `target->set*`，全部有调用者 |
| AutoRemesher 公共方法 | **86**（43 setter + 43 访问器） | CLI（唯一外部消费者）用到 71 个方法名 = 43 setter + 28 访问器，即 15 个访问器无外部调用者 |
| 回显键 | 46（`effectiveParamsJson`）+ 30 条 `EFFECTIVE_ALIAS` | 55 个 pushed flag 被 46 键覆盖 |

**同一事实的存储点**（以 `--sharp-edge` 为例，12 处）：`cli_spec.cpp:185` → `cli_usage_generated.h:96` → `docs/cli-help.txt` → `docs/cli-contract.json` → `cli_internal.h:80`(Options) → `cli_internal.h:209`(Preset) → `cli_args.cpp:453`(解析) → `cli_args.cpp:259`(preset 键) → `cli_report.cpp:1049`(回显) → `main.cpp:199/212`(下发) → `autoremesher.h`(成员) → `extractionoptions.h`(第二份字段)。

**新增一个 flag 要改几处**：手改 **8 个文件**（cli_spec.cpp、cli_internal.h、cli_args.cpp、main.cpp、autoremesher.h、autoremesher.cpp、cli_report.cpp、tools/gen_cli_spec.py〔PLACEHOLDERS；若驼峰名对不上回显键还要加 EFFECTIVE_ALIAS〕）+ 重新生成 3 个文件 + 视情况改 `presets/*.json`。这正是「一处事实多处存储」的量化：一条用户可见的开关，跨 3 层（cli 表/解析/回显 → 核心 setter → extractor options）、12 个存储点。

## 7. 规则：`check_boundaries.py` 拦什么、漏什么

| 规则 | 实际行为 | 行 | 缺口 |
|---|---|---|---|
| R2 向上 include | 只对 `src/core` 有约束：`includer_rank` 对 core 外返回 `len(MODULES)=8` | `:149-154` | **对 cli 恒真**——`LAYER[owner] > 8` 永不成立，cli 可 include 任意模块 |
| R2 形式 | 只认 `<AutoRemesher/X>`（`:215`）与 `<core/module/f.h>`（`:223`） | — | 相对形式落到 R3「unexpected include」，**只判形状不判方向** |
| 扫描范围 | `SCANNED_ROOTS = (src/core, src/cli)` | `:68` | **`include/AutoRemesher` 完全不在扫描内**；其中 24 个文件用相对形式，正是 R3 在 src 里会拦的写法 |
| 名字解析 | 模块按 basename 映射，`setdefault` | `:115` | 两模块同名头 → 归第一个模块，静默错判 |
| 转发目标 | 取转发头第一条 include 的 basename | `:130` | 多 include 的转发头只看第一条 |
| R8 尺寸 | `for module in MODULES: os.listdir(dir)` | `:272-276` | **不递归、不含 cli**；`cli_report.cpp`(1415)、`cli_mesh_io.cpp`(1351) 天然豁免 |
| R8 阈值 | `SIZE_WARN = 1500` | `:70` | 最大 core 文件 `autoremesher.cpp` **1479** 行 → 今天一条也拦不住，`r8_exempt_files` 为空 |

→ **目录分层 ≠ 代码分离**：R2 保证的只是「core 里不出现向上 include 这条语句」，它既不检查 public 转发层，也不检查跨 TU 的共享状态、不检查类型归属、不检查 cli 与 core 的耦合方向。上面 1–6 节的问题没有一条会被它拦住。

## 8. 代码面分离评分

| 单元 | 判定 | 一条证据 | 最该做的一件事 |
|---|---|---|---|
| base | **契约清晰** | 跨模块出边 1 条；`PositionKey` 容差是 `thread_local` 静态量，被 extract 当配置写 | 容差改由调用方显式传参 |
| geom | **仅目录（类型业主）** | `topologystats.h` 229 行纯报告词表；`meshmetrics_internal.h` fan-in 2 是干净缝 | topologystats 独立成 contract |
| numeric | **契约清晰** | 2 TU，只依赖 Eigen + base | 不动 |
| field | **契约清晰** | 3 TU；但 simplifier 自存 `m_sharpEdgeDegrees` | 删掉该成员，改走参数 |
| cover | **契约错位** | `budgetcalibration.h` 被 param、pipeline include | 预算词表独立 |
| param | **仅目录** | `parameterizer.cpp` 直连 FrameField/SingularitySimplifier/QuadParameterizer/SurfaceMesh | 依赖收进 `parameterizer.h` 或拆参数化驱动 |
| extract | **共享状态粘连** | 9 TU / 26 成员 / 5 个成员被 7–8 TU 共用；internal 头进了对外头 | 把 `m_options` 与网格状态的读写收进一个 facade |
| pipeline | **共享状态粘连** | 895 行头、105 成员、3 个外来契约类型；`TopologyStats` 双 include | 前向声明 ExtractionOptions + 阶段状态拆子对象 |
| cli | **仅目录** | 一个程序按体积切 4 TU，共享 `Options` + 全局；`cli_report.cpp` 三职责 30 函数；`cli_spec.cpp` 死 466 行 | 删 `cli_spec.cpp`（或让它真编译），`cli_report` 按 JSON/健康/信号拆 3 个 TU |
| gui | **契约清晰（包级）** | `internal/job` + `internal/server`，22 个 .go（非测试 2941 行），无 import 环；`paths.go` 0 调用者 | 保留或删 `paths.go`，二选一 |

## 9. 与旧文档冲突 / 过期

| 旧说法 | 位置 | 实测 | 性质 |
|---|---|---|---|
| 「`cli_spec.cpp` 是唯一真相」 | `ARCHITECTURE.md:329` | 该 TU 不在 CMake/vcxproj/obj/tlog 任何一处；无 obj、无符号、无人 include | **过度断言**：可执行真相是 `parseArgs()`，表是文档镜像，靠正则门对齐 |
| 「源文件 79（core 71 + cli 8）」「向上边 0」 | `ARCHITECTURE.md:72, 74` | 计数正确；但「向上边 0」用的是 `audit/include_graph.py:53,55` 的两种形式，既不覆盖 `include/AutoRemesher`，也不覆盖相对形式 | **口径不完整**：0 是「core 内两种写法里没有向上边」，不是「没有向上依赖」 |
| 「项目内 include 边 192」 | `ARCHITECTURE.md:73` | 我按可解析项目边算到 **226**（含转发头与头→头），其中 cpp→项目 include **136** | **不可比**：两套口径（是否展开转发层、是否计头→头）|
| 「核心环境变量 9 个」 | `audit/findings-gov.md:321` | `src/core` 去重 **10 个**：多出 `AR_LEGACY_SNAP`（`quadparameterizer.cpp:860`） | **过期**（拆分后未回填）|
| 「公开 setter 42」「contract flags 60」 | `audit/findings-gov.md:319-320` | **43** 个 setter（`main.cpp` 43 处调用全中）；contract **73** 条 | **过期** |
| 「回退路径与 `AR_LEGACY_EXTRACT=1` 逐字节相同」 | `ARCHITECTURE.md:508` | 成立，`qex_consistency.py:289` 确实断言 `fallback-identical` | **无冲突**（核对后保留；但同段没说两条路的常规输出不逐字节相同，见 `:35` sphere-2k 同面数不同 sha256）|

## 10. 复现

```
python tools/check_boundaries.py .            # 79 files, 0 violation
python tools/gen_cli_spec.py --check          # 73 flags / 55 pushed / 46 keys, OK
find build/cli -name '*.obj' | grep -c cli_spec   # 0
grep -rn cli_spec src --include=*.h            # 仅 cli_spec.cpp/h 自身
```
