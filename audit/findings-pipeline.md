# Pipeline 层审计 — AutoRemesher 公共门面 + 编排层

> 状态：2026-11 快照 / 对应 2026-11-27 工作树 / 历史记录

审计人：pipeline（task-1）。范围：`src/core/pipeline/` 全部 10 个文件 + `include/AutoRemesher/` 下 4 个相关转发头。只读审计，未修改任何既有文件。
方法：MIT 公理化设计（Suh）——四域只取 FR/DP，设计矩阵 A，独立公理用行列重排 + 维度检查，信息公理用隐含前置条件/隐式顺序/开关组合/共享状态/并行边界/契约重复六项量化，最后之字形下钻。
机器核对：`python tools/check_boundaries.py` 当前输出 `checked 72 files, 0 violation(s)`（本层无 R1/R2/R4/R5/R8 违规）。

## 1. 层概览

| 文件 | 行 | 字节 | 本层职责 |
|---|---|---|---|
| `src/core/pipeline/autoremesher.h` | 775 | 27799 | 公共门面：42 setter / 35 getter / 6 个操作函数 / 14 个度量结构体 |
| `src/core/pipeline/autoremesher.cpp` | 1257 | 62206 | `remesh()` 单体流水线（96-1085，占 989 行）+ 阶段报告 + 后处理入口 |
| `src/core/pipeline/autoremesher_prepare.cpp` | 499 | 22368 | 体素尺寸/面积/简化/重采样 + 进度簿记（`updateProgress`/`makeStageProgress`/`accumulateStageTime`）|
| `src/core/pipeline/autoremesher_internal.h` | 399 | 18388 | 两个 TU 共享的常量与 6 个 inline 自由函数（详见 §5.4）|
| `src/core/pipeline/candidateselector.h` | 97 | 3135 | `CandidateParams`/`CandidateScore`/`AutoSelectResult`/静态选优类 |
| `src/core/pipeline/candidateselector.cpp` | 253 | 9252 | 候选生成 43-104、打分 106-173、并行跑批与选优 175-251 |
| `src/core/pipeline/isotropicremesher.h` | 112 | 3513 | thirdparty isotropic remesher 的适配器声明 |
| `src/core/pipeline/isotropicremesher.cpp` | 95 | 3870 | 95 行适配：`Vector3` 换名、`sharpEdgeDegrees` → `180-degrees` 换算 |
| `src/core/pipeline/meshsymmetry.h` | 137 | 7118 | 对称化 4 个自由函数 + 3 组统计结构体 |
| `src/core/pipeline/meshsymmetry.cpp` | 663 | 30440 | `mirrorHalf` 切-焊-镜（32-371）、`evaluateSymmetry`（439-629）、`snapToPlane`（631-661）|
| `include/AutoRemesher/{AutoRemesher,IsotropicRemesher,MeshSymmetry}` | 各 22 | 各 ~1.2K | 纯转发壳：唯一有效行是最后一行 include（如 `include/AutoRemesher/AutoRemesher:22`）|
| `include/AutoRemesher/CandidateSelector` | 1 | 45 | 同上，但写法不同：`#include <core/pipeline/candidateselector.h>` |

合计 10 个实现文件 4287 行 / 183,589 字节（不含 26 个转发头）。R8 预算 1500 行（`tools/check_boundaries.py:70`），`r8_exempt_files` 为空（`tools/boundary_baseline.json:2`），本层最紧的是 `autoremesher.cpp` 1257 行 = 预算的 84%——重构空间只有约 240 行。R4 基线允许 pipeline 模块 7 处库侧输出，实际 5 处（`autoremesher.cpp:147`、`autoremesher_prepare.cpp:67,193,397,415`），且 5 处全部在 `#if AUTO_REMESHER_DEBUG` 内（如 `autoremesher_prepare.cpp:66-68`），即 Release 下不执行。

本层在管的事只有一句：**把一个三角网格变成一个有预算、有 UV、有度量报告的四边形网格，并把每个下游子系统的旋钮集中到一张扁平配置面上。** 后者是全部结构性问题的来源。

依赖形态（`grep ^#include` 逐文件核对）：`autoremesher.cpp` 向上引 6 个子系统头（`Parameterizer`/`QuadExtractor`/`UvCharts`/`UvTransfer`/`UvUnwrap`/`MeshSeparator`，见 `autoremesher.cpp:32-36`），是唯一的跨子系统汇聚点；`autoremesher.h` 引 8 个 `AutoRemesher/*` + 1 个 geom 内部头（`autoremesher.h:24-34`）；`meshsymmetry.*`、`isotropicremesher.*`、`candidateselector.*` 只引 base/geom，是本层的叶节点。

## 2. FR / DP 提取表

### 2.1 FR（本层必须交付的能力，以调用方可见的契约为准）

| ID | FR 描述 | 物理载体（证据） |
|---|---|---|
| FR-PL-1 | 接收规格：输入网格 + 目标规模，非法前置即失败并给理由 | `autoremesher.h:101-106`（构造即拷贝）、`autoremesher.cpp:100-113`（三项校验 + `m_lastError`）|
| FR-PL-2 | 产出四边形网格（顶点 + 面），跨岛合并、索引重基 | `autoremesher.cpp:692-841`（合并）、`:813-824`（`vertexStartIndex` 重基）|
| FR-PL-3 | 密度/特征驱动的重网格（自适应、各向异性、锐边、平滑法线） | `autoremesher.h:128-146`、`autoremesher_prepare.cpp:265-389`（自适应场）、`:399-413`（isotropic 重网格）|
| FR-PL-4 | UV 产出：面角 + 顶点双通道、打包、重叠修复 | `autoremesher.h:271-342`、`autoremesher.cpp:668-887`（双通道 + 归一化）、`:1087-1097`（打包）|
| FR-PL-5 | 对称化：测量 / 吸附 / 切焊镜像 | `autoremesher.h:503-554`、`autoremesher.cpp:1104-1148`、`meshsymmetry.cpp:32-371,439-661` |
| FR-PL-6 | 洞口与补丁处置：分级填充、投影封盖、焊补丁、保岛 | `autoremesher.h:194-221`、`autoremesher.cpp:530-548`（下发）、`:897-912`（汇总）|
| FR-PL-7 | 退化与长条清理：`cleanDegenerate`、`maximumAspect`、twist relax | `autoremesher.h:231-243,590-598`、`autoremesher.cpp:895`（阈值语义）、`:1150-1154`（twist）|
| FR-PL-8 | 度量与报告：拓扑/质量/morph/flow/偏差/洞/长条/补丁/阶段耗时 | `autoremesher.h:53-97,431-616`、`autoremesher.cpp:936-1070`（报告）、`:1160-1195`（度量）|
| FR-PL-9 | 进度与并行利用观测（含 handler 协议、coresBusy、阶段计时） | `autoremesher.h:47,413-429`、`autoremesher_prepare.cpp:419-496`、`autoremesher.cpp:1025-1066` |
| FR-PL-10 | 岛级并行编排与确定性合并 | `autoremesher.cpp:188-371`（岛上下文 + isotropic 批）、`:579-625`（参数化/抽取批 + 合并）|
| FR-PL-11 | 语义维度：材质 id / 蒙皮 / 用途意图 | `autoremesher.h:148-166`、`autoremesher.cpp:171-249,460-486,709-714,825-830` |
| FR-PL-12 | 候选参数搜索与选优（预算的可控二次求解） | `candidateselector.h:71-93`、`candidateselector.cpp:43-104,106-173,175-251` |
| FR-PL-13 | 后处理二阶段可再入（`finalizePostProcess` 重算 UV + 度量） | `autoremesher.cpp:1198-1244` |
| FR-PL-14 | 错误与契约输出（`lastError`、报告开关、编译期转发路径） | `autoremesher.h:498-501,622-625`、`autoremesher.cpp:107-113,1072-1075`、`include/AutoRemesher/*` |

### 2.2 DP（实现载体）

| ID | DP 描述 | 物理载体（证据） |
|---|---|---|
| DP-PL-1 | `AutoRemesher` 门面：42 setter + 35 getter 的扁平配置面 + 12 个输出数组 | `autoremesher.h:99-771`（setter 108-622；成员 641-742）|
| DP-PL-2 | `remesh()` 单体流水线（989 行，内含 213 行 UV 合并块） | `autoremesher.cpp:96-1085` |
| DP-PL-3 | `finalizePostProcess()` 第二入口 | `autoremesher.cpp:1198-1244` |
| DP-PL-4 | `IslandContext`：岛级输入/输出中转结构 | `autoremesher.cpp:150-167` |
| DP-PL-5 | `ParameterizationThread`：岛级求解对象与采集槽 | `autoremesher.cpp:374-387` |
| DP-PL-6 | `namespace detail` 共享内联头：8 个常量 + 6 个函数（相位、CPU 时钟、锐边掩码、三个 kNN 映射） | `autoremesher_internal.h:64-396` |
| DP-PL-7 | 进度簿记字段族 + `m_progressMutex` | `autoremesher.h:660-672`、`autoremesher_prepare.cpp:419-464` |
| DP-PL-8 | 阶段计时族：`m_stageTimes` + `m_stageTimingMutex` + `makeStageProgress`/`accumulateStageTime` | `autoremesher.h:672-678`、`autoremesher_prepare.cpp:466-496` |
| DP-PL-9 | 度量结构体族（本层 5 个 + geom 侧 `*_Stats`），单一 getter 出口 | `autoremesher.h:53-97,438-616`、`src/core/geom/meshmetrics.h:121,209-213` |
| DP-PL-10 | `IsotropicRemesher` 适配器（含单位换算） | `isotropicremesher.h:31-108`、`isotropicremesher.cpp:31-79` |
| DP-PL-11 | `MeshSymmetry` 自由函数族 | `meshsymmetry.h:63-133`、`meshsymmetry.cpp:32-661` |
| DP-PL-12 | `CandidateSelector`（静态类 + `configure` 回调契约） | `candidateselector.h:71-93`、`candidateselector.cpp:175-251` |
| DP-PL-13 | `include/AutoRemesher/` 转发壳（26 个，本层涉及 4 个） | `include/AutoRemesher/AutoRemesher:22` 等 |
| DP-PL-14 | 进程环境变量开关（行为暗门） | `autoremesher.cpp:718`（`AR_LEGACY_UV`）|

维度检查：FR=14，DP=14，数量相当；但按“配置旋钮”这一维度展开，DP-PL-1 一个载体携带 42 个独立旋钮去服务 12 个 FR（§3.2 列和 DP-PL-1=13/14），这是典型的**职责过度集中（上帝门面）**；反向看 DP-PL-13 的列和为 0，是**纯语法透传**（零功能足迹）。

### 2.3 七个必答问题的落点

| 问题 | 直答位置 |
|---|---|
| Q1 setter/getter 总数与开关爆炸 | §5.3（42/35、15 bool、786,432 与 1,572,864 两档估算、18 个泄漏旋钮清单）|
| Q2 两阶段契约与半成品 getter | §4 C3、§5.1 第 1-3 条 |
| Q3 `autoremesher_internal.h` 的跨 TU 状态 | §5.4（结论：**没有可变状态**，是常量 + 6 个 inline 函数；任务书中“岛结构/密度网格/计时/缓存”的前提不成立）|
| Q4 岛级并行的锁/原子与隐式并发契约 | §5.5 |
| Q5 CandidateSelector 与主流水线的回环 | §4 C1（成立，且闭环末端破坏闭环起点）|
| Q6 MeshSymmetry 与 extractor 的单/双向依赖 | §4 C6 + §6.1 第 2 条（单向，但会销毁性改写上游产物）|
| Q7 三个新维度是否共用通道 | §4 C5（是：共用 `IslandContext` + 三个同构 kNN 映射 + 同一 `Parameterizer` 入口）|

## 3. 层内设计矩阵

单元格 X = 修改该 DP 会影响该 FR 的正确性或契约；0 = 无影响。图例：D1 facade、D2 remesh、D3 finalize、D4 IslandContext、D5 ParamThread、D6 detail.h、D7 进度簿记、D8 阶段计时、D9 度量结构、D10 IsoAdapter、D11 Symmetry、D12 Selector、D13 转发头、D14 env。

| FR \ DP | D1 | D2 | D3 | D4 | D5 | D6 | D7 | D8 | D9 | D10 | D11 | D12 | D13 | D14 | Σ |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| **FR-PL-1** | X | X | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 2 |
| **FR-PL-2** | X | X | X | X | X | 0 | 0 | 0 | 0 | X | X | X | 0 | 0 | 8 |
| **FR-PL-3** | X | X | 0 | X | 0 | X | 0 | 0 | 0 | X | 0 | X | 0 | 0 | 6 |
| **FR-PL-4** | X | X | X | 0 | 0 | 0 | 0 | 0 | X | 0 | X | X | 0 | X | 7 |
| **FR-PL-5** | X | X | X | 0 | 0 | 0 | 0 | 0 | X | 0 | X | 0 | 0 | 0 | 5 |
| **FR-PL-6** | X | X | 0 | 0 | 0 | 0 | 0 | 0 | X | 0 | 0 | 0 | 0 | 0 | 3 |
| **FR-PL-7** | X | X | X | 0 | 0 | 0 | 0 | 0 | X | 0 | 0 | 0 | 0 | 0 | 4 |
| **FR-PL-8** | X | X | X | 0 | X | 0 | 0 | X | X | 0 | 0 | X | 0 | 0 | 7 |
| **FR-PL-9** | X | X | 0 | 0 | 0 | X | X | X | 0 | 0 | 0 | 0 | 0 | 0 | 5 |
| **FR-PL-10** | 0 | X | 0 | X | X | 0 | X | 0 | 0 | X | 0 | 0 | 0 | 0 | 5 |
| **FR-PL-11** | X | X | 0 | X | 0 | X | 0 | 0 | 0 | 0 | X | X | 0 | 0 | 6 |
| **FR-PL-12** | X | X | X | 0 | 0 | 0 | 0 | 0 | X | 0 | 0 | X | 0 | 0 | 5 |
| **FR-PL-13** | X | 0 | X | 0 | 0 | 0 | 0 | 0 | 0 | 0 | X | 0 | 0 | 0 | 3 |
| **FR-PL-14** | X | X | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 2 |
| **列和** | 13 | 13 | 7 | 4 | 3 | 3 | 2 | 2 | 6 | 3 | 5 | 6 | 0 | 1 | 68 |

矩阵密度 68/196 = 35%。

### 3.1 逐条 X 判定理由

- **FR-PL-1（规格与校验）**：D1 X——`setTargetTriangleCount` 是唯一规模入口（`autoremesher.h:108`），改它直接改体素尺寸公式（`autoremesher_prepare.cpp:61-69`）；D2 X——空网格/零预算三项校验就在 `remesh()` 开头（`autoremesher.cpp:100-113`）。其余 0：本 FR 与 UV、对称、度量无契约关系。
- **FR-PL-2（四边形产出）**：D1 X（`setExactTargetQuads` 改岛预算分摊，`autoremesher.cpp:389-408`；`setCoverAttempts`/`setCurlMode` 改覆盖解，`:487-490`）；D2 X（合并与重基在 `:692-841`）；D3 X（`finalizePostProcess` 经 `runPostProcessAndMetrics` 触发镜像，`:1242` → `:1138-1146`，会**改写** `m_remeshedQuads`）；D4 X（岛切分决定面归属，`:199-234`）；D5 X（每岛抽取器持有输出，`:525-563`）；D10 X（重采样改变顶点数，`autoremesher_prepare.cpp:409-411`）；D11 X（镜像加面/删面，`meshsymmetry.cpp:331-356`）；D12 X（胜者的几何就是这一实例的几何，`candidateselector.cpp:240`）。D6/D7/D8/D9/D13/D14 为 0。
- **FR-PL-3（密度/特征重网格）**：D1 X（`autoremesher.h:128-146` 五个旋钮）；D2 X（传递到 `IslandContext` 与参数器，`:242-247,456-459`）；D4 X（岛级字段 `:158-163`）；D6 X（`markSharpEdgeVertices` 生成 meshopt 锁定掩码 `autoremesher_internal.h:107-151`，调用点 `autoremesher_prepare.cpp:151-155`；`mapVertexDensityToPoints` 调用点 `:255-261`）；D10 X（`isotropicremesher.cpp:39-46`）；D12 X（候选就在这三个旋钮上扰动，`candidateselector.cpp:56-100`）。
- **FR-PL-4（UV）**：D1 X（7 个 UV 旋钮 + `setExportUvs`，`autoremesher.h:287-342`）；D2 X（双通道生产 + 一致性清理，`:668-887`，失败即双通道清空 `:846-848`）；D3 X（第二轮 `unwrapAppearanceUvs` + 再打包，`:1203-1241`）；D9 X（`UvPackResult` 是唯一打包结果出口，`autoremesher.h:350-353`）；D11 X（镜像切面并插值面角/顶点 UV，`meshsymmetry.cpp:135-188,291-305`）；D12 X（搜索期 `setExportUvs(false)`，`src/cli/main.cpp:204`）；D14 X（`AR_LEGACY_UV` 换回 `UvTransfer` 路径，`autoremesher.cpp:718,731-760`）。
- **FR-PL-5（对称）**：D1 X（5 个旋钮，`autoremesher.h:506-539`）；D2 X（`runPostProcessAndMetrics` 在 remesh 尾部被调用，`:914`）；D3 X（同一条再入路径，`:1242`）；D9 X（`SymmetryStats/SymmetryCheck/SymmetrySnapStats`）；D11 X（实现在 `meshsymmetry.cpp:32-661`）。
- **FR-PL-6（洞/补丁）**：D1 X（`setIslandAreaFraction`/`setWeldPatches`/`setGradedHoleFilling`/`setProjectedHoleCaps`/`setSealClosedInputHoles`，`autoremesher.h:194-221`）；D2 X（下发段 `:530-548`，且 `setSealClosedInputHoles` 的判据是本层自己的输入统计 `:539-543`）；D9 X（`HoleStats/PatchStats`，`autoremesher.h:53-88`）。D3 为 0：`finalizePostProcess` 不碰洞/补丁。
- **FR-PL-7（清理）**：D1 X（`autoremesher.h:231-243,590-598`）；D2 X（阈值语义只在这里成立：`:895`）；D3 X（twist relax 在 `:1150-1154`）；D9 X（`AspectStats`/`twistRelaxMoved`）。
- **FR-PL-8（度量报告）**：D1 X（`setMeasureFlow`/`setMeasureDeviation`/`setReportEnabled`/`setFeatureDegrees`）；D2 X（报告 `:936-1070`，度量 `:1160-1195`）；D3 X（第二次重算，`:1242`）；D5 X（`isotropic*` 系列 getter 全由 `captured*` 槽合并而来，`:590-625`）；D8 X（`m_stageTimes` 进入报告，`:1003-1019`）；D9 X（结构体定义即契约）；D12 X（`CandidateScore` 逐字段抄这些度量，`candidateselector.cpp:118-136`）。D7 为 0：`coresBusy` 用进程 CPU 时钟（`:256,584,1037-1044`），不经进度簿记。
- **FR-PL-9（进度观测）**：D1 X（`setProgressHandler`/`setTag`，`autoremesher.h:118-126`）；D2 X（直接回调点 `:125,131,170,258,587,1082`）；D6 X（相位常量与百分比映射，`autoremesher_internal.h:67-68`，消费点 `autoremesher_prepare.cpp:435-436`）；D7 X（簿记与限流）；D8 X（阶段计时）。
- **FR-PL-10（并行与合并）**：D2 X（三个 `parallel_for`，`:189,359,579`）；D4 X（按索引写 `islandContexes[i]`，`:189-249`）；D5 X（按索引写 `parameterizationThreads[i]`，`:430-568`）；D7 X（并发计数器与锁）；D10 X（`resample` 内再起 4 个 `parallel_for`，`autoremesher_prepare.cpp:278,306,319,356` → 嵌套并行）。
- **FR-PL-11（语义维度）**：D1 X（三个 setter，`autoremesher.h:148-166`）；D2 X（入口分类 `:171-173`、岛内映射 `:195-249`、下发 `:474-486`、输出重映射 `:709-714,825-830`）；D4 X（三份并行数组 + `sourceSkinning`/`sourceVertices`，`:151-157`）；D6 X（两个映射函数，`autoremesher_internal.h:170-308`）；D11 X（镜像丢弃 `m_remeshedFaceMaterialIds`，见 §4 C6）；D12 X（每个候选都要重新下发这三项，`src/cli/main.cpp:185-191`）。
- **FR-PL-12（候选选优）**：D1 X（`configure` 回调必须逐项写全，`src/cli/main.cpp:176-229`）；D2 X（候选 = 一次完整 remesh）；D3 X（胜者被重配后 finalize，`candidateselector.cpp:249-250`）；D9 X（打分只读度量结构体）；D12 X（本体）。
- **FR-PL-13（二阶段再入）**：D1 X（只有 finalize 会读的那 19 个旋钮才有意义）；D3 X（本体）；D11 X（finalize 经 `runPostProcessAndMetrics` 触发镜像，`:1242`）。D2 为 0：finalize 不重跑几何。
- **FR-PL-14（错误与编译期契约）**：D1 X（`lastError()`/`setReportEnabled`）；D2 X（失败分支唯一写入点 `:107-113`）。D13 为 0——转发头只决定**编译期可见性**，改它不改变任何运行时契约；按“语法依赖 ≠ 功能耦合”原则记 0（这也是 DP-PL-13 列和为 0 的原因）。

### 3.2 行列重排与评级

列和（D1…D14）：**13, 13, 7, 4, 3, 3, 2, 2, 6, 3, 5, 6, 0, 1**。

FR 行序 1→14 已是沿流水线的出现顺序（规格→重网格→产出→UV→对称→洞→清理→度量→进度→并行→语义→选优→再入→错误）。DP 按首次服务的 FR 重排为 D1, D2, D10, D4, D5, D6, D9, D12, D3, D11, D7, D8, D14, D13，重排后仍是**稠密左上块 + 满行**形态，无下三角。

对“无耦合/解耦”的严格判据是能否置换行列得到下三角。这里给出**两个独立的不可解耦证明**：
1. DP-PL-2 的 X 集合 = {FR-1…FR-12, FR-14}（13/14，缺 FR-13）。14×14 下三角矩阵的第 j 列只能占据形如 {j+1…14} 的连续后缀；13 个 X 要成为合法后缀只能取 {1…13} 或 {2…14}，而本集合是“全集减 FR-13”，两者都不是连续后缀 → 无解。
2. DP-PL-1 的 X 集合 = {FR-1…FR-9, FR-11…FR-14}（缺 FR-10），同理无解。

**本层评级：严重耦合。** 三个判据：
- 存在**环**：DP-PL-12 → FR-PL-12 → DP-PL-3 → FR-PL-5/8 → DP-PL-9 → FR-PL-12（§4 C1）。
- 存在**上帝 DP**：DP-PL-1 命中 13/14 个 FR，且以 42 个旋钮的形式承载，无法被单独替换。
- 存在**零足迹 DP**：DP-PL-13 列和 0（纯语法壳）、DP-PL-14 列和 1（行为暗门），两者都在契约之外增加认知面。

## 4. 耦合链

### C1（最严重）预算 → 候选搜索 → 覆盖率 → 交付物【环】

形式：**DP-PL-12（候选打分）→ FR-PL-12/预算 → DP-PL-3（finalize）→ FR-PL-5（镜像）→ 改写 FR-PL-2 的面数 → 使 DP-PL-9 的 `budgetErrPct` 与打分快照不一致**。

- 源码：`candidateselector.cpp:118-136`（打分只读 `outputStats/morphStats/flowStats/deviationStats`）、`:149-152`（`budgetErrPct>8`、`quadRatioPct<98.5` 直接进 `hardPenalty`）、`:164,171`（`budgetScore` 权重 0.05）、`:249-250`（胜者被**重配**后 `finalizePostProcess`）。搜索期关掉对称与 UV：`src/cli/main.cpp:219`（`setSymmetryAxis(forSearch ? 0 : …)`）、`:204`（`setExportUvs(forSearch ? false : …)`）。镜像会添面/丢面：`meshsymmetry.cpp:331-356`。
- 传导机制：**契约重复 + 隐式顺序**。同一个“预算误差”被算两遍（搜索期一次、finalize 后一次）；打分快照 `AutoSelectResult::scores`（`candidateselector.h:65-69`）是值拷贝，**不随对象更新**。CLI 因此同时输出两套口径：`src/cli/main.cpp:731-751`（`auto_select.candidates[].quads/score/ringClosedPct` = 快照）与 `src/cli/cli_report.cpp:662`（`budgetErrPct` = finalize 后实测）。
- 维护风险（真实改动场景）：把搜索期也开镜像（删掉 `src/cli/main.cpp:219` 的 `forSearch ? 0 :`），则 `auto_select.candidates[winner].quads` 与 `topology.faces` 不再相等，按候选 quads 排序/断言预算的消费者脚本全体偏移；同时 `hardPenalty` 里 `inputClosed && boundaryEdges>0` 的判据（`:147-148`）不再描述同一网格。

### C2 门面透传 × 下游默认值【单向开关】

形式：**DP-PL-1（18 个纯透传 setter）→ FR-PL-6/PL-7 → DP-PL-2 的 `if(flag) setX(true)` → 下游 `QuadExtractor` 默认值**。

- 源码：`autoremesher.cpp:530-554` 十处“仅在非默认时才调下游 setter”：`:530`（`islandAreaFraction>0`）、`:532`（`weldPatches`）、`:534`（`gradedHoleFilling`）、`:536`（`projectedHoleCaps`）、`:540-543`（`sealClosedInputHoles`）、`:544`（`localRemesh`）、`:547`（`maximumAspect>0`）、`:487-490`（`coverAttempts`/`curlMode`）。下游默认值在 `src/core/extract/quadextractor.h:292-298`（`m_weldPatches=false`、`m_gradedHoleFilling=false`、`m_sealClosedInputHoles=false`、`m_localRemesh=false`、`m_cleanDegenerate=true`），本层默认值在 `autoremesher.h:717-722`（`m_gradedHoleFilling=true`、`m_sealClosedInputHoles=true`）。
- 传导机制：**契约重复**——同一个逻辑默认值声明两处，且映射是“只上不下”：本层永远只能把下游开关**打开**，无法相对下游默认值关闭。
- 维护风险：把 `QuadExtractor::m_gradedHoleFilling` 默认改成 `true`（“更安全的默认”），`--no-graded-holes` / `setGradedHoleFilling(false)` 静默失效——`:534` 的 `if` 不成立，下游保持 `true`。这是当前代码可复现的失效形态，不是假想。

### C3 二阶段契约 × 破坏性后处理【回调倒置】

形式：**DP-PL-3（finalize）→ FR-PL-13 → DP-PL-9（度量）→ 被 DP-PL-12 当输入**；同时 DP-PL-2 与 DP-PL-3 各调用一次 `runPostProcessAndMetrics`。

- 源码：`autoremesher.cpp:914`（remesh 内调）、`:1241-1242`（finalize 内调 `packRemeshedUvs` + `runPostProcessAndMetrics`）；后者无“已执行”标记，镜像 `:1138-1146`、twist `:1150-1154`、度量 `:1156-1195` 每次都完整重跑。
- 传导机制：**隐式调用顺序 + 破坏性再入**。后处理既被当“末端观测”，又被当“可重复调用的服务”；`autoremesher.h:410-411` 把两个入口并列声明，读代码的人自然以为 `remesh()` 只出几何、`finalizePostProcess()` 才出 UV/度量——实际 `remesh()` 已经全做完了。
- 维护风险：库调用方按直觉写 `remesh(); setTwistRelaxIterations(2); finalizePostProcess();`，`relaxTwist` 会在**已被 relax 过的网格**上再跑 2 遍（`:1150-1154` 无条件调用），输出与 `docs/regression-anchors.json` 的字节锚点不符；`m_patchStats` 的 7 个计数里 6 个来自抽取器（`:897-912`），只有 `remainingShells` 被镜像后拓扑覆盖（`:1161`），一个结构体混了两个网格的统计。

### C4 共享头 × 同一旋钮的多种单位【契约重复】

形式：**DP-PL-6（`detail::markSharpEdgeVertices` 收弧度）→ FR-PL-3 → DP-PL-10（`IsotropicRemesher` 把度翻成包含角）→ 下游 `FrameField`/`unwrap` 各自再解释一次**。

- 源码：`autoremesher_internal.h:107-110`（形参 `sharpEdgeRadians`）、`autoremesher_prepare.cpp:151-155`（调用点乘 `M_PI/180`）、`isotropicremesher.cpp:43`（`setSharpEdgeIncludedAngle(180.0 - m_sharpEdgeDegrees)`）、`src/core/param/parameterizer.cpp:379`（按度用）、`src/core/param/uvunwrap.cpp:1078`（clamp 到 [25,48]）、`src/core/extract/quadextractor_surface.cpp:211`（`<=48` 切硬钉角点）。另有一个长得一样但语义不同的旋钮 `m_featureDegrees`（`autoremesher.h:345,695`，只喂 flow 度量 `:1190,1193`）。
- 传导机制：**契约重复**——同一个用户旋钮在 6 处、3 种单位（度 / 弧度 / 包含角）+ 2 套 clamp 区间。
- 维护风险：给 `markSharpEdgeVertices` 加一个“更方便”的 degrees 重载并在内部换算，而调用点 `autoremesher_prepare.cpp:154` 忘删 `M_PI/180` → 实际阈值从 60° 变成 0.017°，去抽壳全变，`--sharp-edge 60` 的字节锚点全红。

### C5 三个语义维度挤在一条通道【共享可变状态】

形式：**DP-PL-1（3 个 setter）→ FR-PL-11 → DP-PL-6（三个同构 kNN 映射）→ DP-PL-4/DP-PL-5（同一个岛级中转结构 + 同一个 `Parameterizer` 入口）**。

- 源码：入口分类 `autoremesher.cpp:171-173`（三个 `has*` 布尔）、岛内搬家 `:195-249`、下发 `:460-486`（密度 `:468`、材质 `:476`、用途 `:478`、蒙皮 `:481`）、输出重映射 `:709-714,825-830`；映射函数 `autoremesher_internal.h:170-235`（密度）、`:237-308`（蒙皮）、`:310-394`（材质），三者共用 `cellSize = voxelSize*2` + 环形壳搜索（maxRing 4/4/6）。
- 传导机制：**共享可变状态 + 以“长度相等”代替显式有效性**。有效性判据全是 `size()==` 比较（`autoremesher.cpp:171-173,460-462,474-475,479`），失败静默降级：`mapFaceMaterialsToCentroids` 尺寸不符就返回**全 -1**（`autoremesher_internal.h:318-320`），管道不报错。
- 维护风险：加第四个维度（例如 UV 岛 id 继承）只能继续往 `IslandContext`（`:150-167`）加字段 + 在 `:460-486` 再加一段 `if`，四个 size 相等校验漏一个就静默输出默认值；而材质在镜像后必丢（C6），三条维度已在同一处开始分叉。

### C6 对称化销毁性改写上游产物【下游改写上游】

形式：**FR-PL-2/PL-4/PL-11 的产物 → DP-PL-11（`mirrorHalf`）→ 直接覆盖 `m_remeshedVertices/Quads/FaceUvs/VertexUvs`**。

- 源码：`autoremesher.cpp:1138-1146`（`mirrored` 结果 `std::move` 覆盖四个数组，随后 `packRemeshedUvs()` 再打包一次）。`mirrorHalf` 签名只有 `vertices/faces/faceUvs/vertexUvs`（`meshsymmetry.h:78-82`）——**没有材质 id 参数**，因此 `m_remeshedFaceMaterialIds`（`:825-830` 按抽取器面数生成）在镜像后与 `m_remeshedQuads` 不再等长。
- 传导机制：**契约重复**（面数组与面属性数组的对应关系只由“同长度”维持）+ **单向依赖但破坏性副作用**。
- 维护风险：`--symmetry x --material-boundaries` 同时使用 → 写出端 `src/cli/cli_mesh_io.cpp:598-599` 的 `faceMaterialIds->size() == faces.size()` 不成立 → 材质分组静默消失（不报错、不告警），JSON 里 `materialBoundaries` 仍为 true；`finalizePostProcess` 同一处判据（`autoremesher.cpp:1207`）也会把材质感知 UV 解算静默关掉。

## 5. 信息公理坏味道

### 5.1 隐含前置条件（13 条，全部可触发）

1. `remesh()` 必须先于 `finalizePostProcess()`：后者首行即 `if (m_remeshedVertices.empty() …) return false;`（`autoremesher.cpp:1200-1201`），失败且不写 `m_lastError`。
2. `finalizePostProcess()` 只覆盖 42 个 setter 中的 19 个；另外 23 个在它内部**永不被读**（逐个核对 `:1198-1244` 与 `:1087-1196` 的成员引用）。remesh 后再改 `setSealClosedInputHoles`/`setCoverAttempts`/`setCurlMode`/`setIslandAreaFraction` 等，无效果也无提示。
3. 跳过 `finalizePostProcess()` 时的半成品 getter：`setExportUvs(false)` 时 `remeshedFaceUvs()/remeshedVertexUvs()` 为空、`uvPackResult()` 为默认值（`:1089` 只在打包被调用时才重置）；`symmetryStats()/symmetryCheck()/symmetrySnapStats()` 只有在 `setSymmetryAxis` 之后再调 `finalizePostProcess` 才被填（`:1101-1148`）。
4. `setTargetTriangleCount>0` 是硬前置：`:105-106` 直接判失败，但错误信息不含“未设置”。
5. `analyzeInput()` 可被提前调用以复用结果（`autoremesher.h:446-448`），而 `setSealClosedInputHoles` 的判定依赖它（`autoremesher.cpp:539-543`）——时序只靠注释维持。
6. 构造即拷贝输入（`autoremesher.h:101-106`）：构造后改调用方数组无效。
7. `updateProgress` 在无 handler 时直接 return（`autoremesher_prepare.cpp:421-422`），但 `m_threadProgress*` 仍被初始化（`:265-272`）→ 纯开销。
8. `makeStageProgress` 的返回值只能由该岛自己的工作线程调用（`autoremesher.h:428-429` 的注释是唯一约束），其 lambda 内有可变状态 `lastTime/lastName/lastOrder`（`autoremesher_prepare.cpp:468-471`）→ 跨线程复用即数据竞争。
9. 进度回调不得重入对象：`m_progressHandler` 在 `m_progressMutex` 持有期间被调用（`autoremesher_prepare.cpp:424-463`），handler 内再调 `updateProgress`/`accumulateStageTime` 即自锁。
10. `m_threadStatus` 存**裸 `const char*`**（`autoremesher.h:662`，写入 `autoremesher_prepare.cpp:427-428`）并按指针比较（`:442`）→ 下游传入的名字必须比对象活得久。今天全是字符串字面量（`quadextractor.cpp:98-325`、`parameterizer.cpp:310-472` 逐条核对），但这只是约定。
11. `m_uvPackMargin` 是三态：未设置 / 负值（相对）/ 正值（绝对），靠额外布尔 `m_uvPackMarginSet`（`autoremesher.h:319,690`）承载，CLI 侧再包一层 `options.uvMarginSet`（`src/cli/main.cpp:207-210`）。
12. 候选搜索的 `configure` 回调必须**两次都写全**，且第二次发生在 `remesh()` 之后（`candidateselector.cpp:194,249`）——契约里没有一个字说明这一点（`candidateselector.h:89`）。
13. `AR_LEGACY_UV` 可整体切换 UV 来源（`autoremesher.cpp:718`），不在任何 CLI 契约文件里。

### 5.2 隐式调用顺序

- `remesh()` 内 15 个阶段按固定次序进入 `m_phaseReport`（`autoremesher.cpp:968-1069`），其中 3 个阶段耗时靠**外部传入的 `order` 常量**排序：`-1.0f`（isotropic，`:303`）、`0.0f`（parameterize，`:453`）、`1.0f`（extract，`:557`），排序在 `:1003-1008`。这三个魔数不在 `detail` 常量区（`autoremesher_internal.h:67-105` 只有相位比例，没有 order）。
- 相位映射硬编码 `0.03→0.95`（`autoremesher_internal.h:67-68`），岛内三段 `0→0.17→0.50→1.0`（`:100-102`）；这些数字同时出现在注释（“measured cost”，`:97-99`）与调用点，改一处不改另一处只影响观感、不报错。
- `packRemeshedUvs()` 被调用 **3 次**（`:887`、`:1146`、`:1241`），`runPostProcessAndMetrics()` **2 次**（`:914`、`:1242`）——顺序即契约，无断言。

### 5.3 配置开关数与组合爆炸

- Setter **42** 个（`autoremesher.h:108-622`，逐个数过）；Getter/只读访问器 **35** 个（`:168-614`）；操作函数 **6** 个（`remesh`/`finalizePostProcess`/`analyzeInput`/`updateProgress`/`accumulateStageTime`/`makeStageProgress`）；公开面合计 **83** 个成员 + 1 个静态常量（`:627`）。
- 按参数类型：`bool` **15** 个（`:177,186,199,204,209,218,223,240,287,296,333,536,582,609,622`）→ **2^15 = 32,768** 种布尔组合；`int/size_t` **8** 个（`:108,248,256,308,323,506,531,590`）；`double` **13** 个（`:113,128,133,138,143,194,231,316,339,345,511,519,595`）；容器/指针/回调 **6** 个。
- 离散组合估算：`symmetryAxis`(4) × `symmetryMode`(3) × `curlMode` 有/无(2) × `coverAttempts` 有/无(2) × 15 个布尔 = **786,432**；再乘 `AR_LEGACY_UV`（`autoremesher.cpp:718`）= **1,572,864**。这还没算 8 个整数与 13 个连续量的取值空间。
- 其中**不属于本层 FR 的泄漏旋钮 18 个**（占 43%）：下游 extractor 细节 11 个（`setRelativePositionTolerance`、`setIslandAreaFraction`、`setWeldPatches`、`setGradedHoleFilling`、`setProjectedHoleCaps`、`setSealClosedInputHoles`、`setLocalRemesh`、`setMaximumAspect`、`setCleanDegenerate`、`setCoverAttempts`、`setCurlMode`）+ UV 子系统 7 个（`setExportUvs`、`setUvPacking`、`setUvPackItemFaces`、`setUvPackMargin`、`setUvPackRepairAttempts`、`setUvSplitSelfOverlap`、`setUvOverlapTarget`）。判定依据：`autoremesher.cpp:487-554` 与 `:1087-1097` 中它们只被原样转发，本层不再参与决策；唯一例外是 `m_weldPatches`/`m_maximumAspect`/`m_cleanDegenerate` 在 `:895,1163-1166` 被报告语义复用——这本身是语义双重占用。
- 对外开关面：CLI 侧 **71** 个 `--flag`（`src/cli/cli_args.cpp` 中 `arg == "--…"` 去重计数），其中 6 个是同一旋钮的否定形式（`--no-clean-degenerate`/`--no-flow-metrics`/`--no-seal-closed-holes`/`--no-uv`/`--no-uv-pack`/`--no-uv-split-self-overlap`）→ 否定形式与库内默认值成对维护，任一侧改动都会让另一侧变成“静默无效的 flag”。

### 5.4 `autoremesher_internal.h` 到底共享了什么（修正任务书前提）

逐行核对 399 行：**没有任何可变状态**——没有岛结构、没有密度网格缓存、没有计时累加器。内容是：
- 8 个 `const`/`inline` 常量：`parallelPhaseBegin=0.03`、`parallelPhaseEnd=0.95`（`:67-68`）、`islandResampleEnd=0.17`、`islandParameterizeEnd=0.50`（`:100-101`）、`decimateTriggerRatio=8.0`、`decimateTargetRatio=4.0`（`:104-105`）；
- 6 个 inline 纯函数：`processCpuTimeUs`（`:74-95`）、`markSharpEdgeVertices`（`:107-151`）、`mapVertexDensityToPoints`（`:170-235`）、`mapSkinningToPoints`（`:237-308`）、`mapFaceMaterialsToCentroids`（`:310-394`），加两个局部哈希体（`:153-168`）。
- 真正的跨 TU 耦合是**语义耦合而非状态耦合**：`autoremesher.cpp` 与 `autoremesher_prepare.cpp` 共同解释同一组相位/比例常量（消费点 `autoremesher.cpp:258,303,317,447,453,515,557,587,982` 与 `autoremesher_prepare.cpp:104,107,435-436`），任一常量改动同时改变两个 TU 的进度与报告语义，无任何编译期约束。
- 附带发现：三个 `map*` 各自复制了一份“同 `cellSize` 网格 + 环形壳 kNN”（`:189-235`、`:260-307`、`:342-393`，约 140 行近重复），差别只在 `maxRing`（4/4/6）与命中后写的字段。这是本层最容易被误认为“共享缓存”的地方，实际是三份拷贝。

### 5.5 岛级并行的并发契约

- 并行点 **14** 处：`autoremesher.cpp:189,359,579`；`autoremesher_prepare.cpp:278,306,319,356`；`autoremesher_internal.h:115,125,139,195,266,348`；`candidateselector.cpp:212`。
- 有锁保护的共享计数：`m_progressMutex` 保护 6 个字段（`m_threadProgress`、`m_threadStatus`、`m_progressSum`、`m_reportedPermille`、`m_reportedStatus`、`m_slowestIsland`+`m_lastSlowestScan`，见 `autoremesher.h:660-672` 与 `autoremesher_prepare.cpp:424-461`）；`m_stageTimingMutex` 保护 `m_stageTimes`（`:488-495`，每次线性扫描 → O(岛数) 争用）。
- 原子量 **9** 个：`DecimationStats` 5 个（`autoremesher.h:632-638`）、`resampleTime`/`adaptiveFieldTime`（`autoremesher.cpp:260-261`）、`parameterizeTimeAccumulated`/`extractTimeAccumulated`（`:576-577`）。
- **无锁但并发**的隐式契约：`islandContexes[i]` 与 `parameterizationThreads[i]` 只由处理第 i 个岛的线程写（`:189-249`、`:430-568`），靠“索引不相交”而非锁保证；`m_isotropicTriangleUvs` 等输出只在并行区**之后**串行合并（`:590-625`）。无注释、无断言——往并行体里加一行 `m_remeshedVertices.push_back(...)` 就会破坏它。
- 嵌套并行：自动选优同时跑最多 6 个 `AutoRemesher` 实例（`candidateselector.cpp:209-217`，`batchSize` 由 `inputComponents` 决定），每个实例内部又各起 TBB 并行（`:359,579`），仅由 CLI 的 `tbb::global_control` 兜底（`src/cli/main.cpp:403-407`）。库侧无人约束这一层级。
- 进度回调的线程契约：直接调用点全部位于并行区之外（`autoremesher.cpp:125,131,170,258` 在 `:359` 之前；`:587,1082` 在 `:583` 之后），并发只来自 `updateProgress`——但“不并发”是由**调用点在源码中的位置**保证的，不是锁。

### 5.6 契约重复份数（8 组）

1. “四边形预算 = 三角面/2” **3 份**：`src/cli/main.cpp:179`（`targetQuads*2`）、`autoremesher.cpp:390`（`m_targetTriangleCount/2`）、`:1187`（`collectMorph(..., m_targetTriangleCount/2)`）。
2. `sharpEdgeDegrees` 语义 **6 份 / 3 种单位**（见 C4）。
3. 下游默认值 **2 份**（`autoremesher.h:717-722` vs `src/core/extract/quadextractor.h:292-298`，见 C2）。
4. 进度回调协议 **2 套 + 1 桥**：C 风格 `AutoRemesherProgressHandler(void*, float, const char*)`（`autoremesher.h:47`）与 `std::function<void(float,const char*)>`（`src/core/base/progress.h:36`），桥在 `makeStageProgress`（`autoremesher_prepare.cpp:466-482`）。
5. 岛内阶段比例 **2 处解释**（定义 `autoremesher_internal.h:100-102`，使用 `autoremesher.cpp:303,453,557` + 注释 `autoremesher.h:413-429`）。
6. 转发头 **2 种写法**：相对路径（`include/AutoRemesher/AutoRemesher:22`）与 `<core/...>`（`include/AutoRemesher/CandidateSelector:1`）。
7. UV 通道 **2 套并存 + 一致性清理**（`autoremesher.cpp:668-881`；不一致即双清空 `:843-848`）。
8. “面数”口径 **2 个来源混在一个结构体**：`m_patchStats` 里 6 个计数来自抽取器（`:897-912`），`remainingShells` 来自镜像后拓扑（`:1161`）。

## 6. 反证与待核实

### 6.1 我试图证伪、但失败的假设

1. **“`finalizePostProcess()` 是死代码”** —— 失败。CLI 单跑路径确实不调它（`src/cli/main.cpp:424`），但自动选优路径依赖它（`candidateselector.cpp:250`），而且它是唯一能对**合并后的整网**重做 UV 的入口（`autoremesher.cpp:1203-1239`）。附带发现：因此“per-island UV 全部失败 → 双通道被清空（`:846-848`）后由整网 unwrap 兜底”这条恢复路径**只在 `--auto-select` 下存在**；单跑 `--uv` 失败后 `remeshedFaceUvs()` 为空且无人兜底。可用性差异由一个无关开关决定。
2. **“`finalizePostProcess()` 会把镜像跑两遍导致网格损坏”** —— 部分证伪成立，因此我把 C3 的风险限定在 twist relax 与统计/UV 插值，而非“网格破损”。理由：`mirrorHalf` 对已对称网格近幂等（只保留 `>= plane` 半边再镜像，`meshsymmetry.cpp:117-132,314-356`），几何近似不变；但 seam 顶点每次重裁、面角 UV 每次重新插值（`:135-167`）、`stats.clippedFaces/mirroredFaces` 每次重计（`:172,355`），而 `relaxTwist` **不**幂等（`autoremesher.cpp:1150-1154` 无标记）。
3. **“`autoremesher_internal.h` 是共享可变状态重灾区”** —— 失败。见 §5.4：全文件无可变状态；真正的重灾区是 `autoremesher.h:641-742`（102 行成员）与 `autoremesher.cpp:96-1085`（989 行单函数）。
4. **“材质/蒙皮/用途只在入口出现、不影响拓扑”** —— 失败。`setFaceMaterialIds` 一路进到 `QuadParameterizer`（`src/core/cover/quadparameterizer.cpp:974`）与 isotropic 重网格（`autoremesher_prepare.cpp:407-413`），即**会影响拓扑**；`setUsageIntent`/`setSkinningData` 只汇入 `computeMotionGuidance`（`src/core/param/parameterizer.cpp:371-372` → `src/core/field/motionguidance.cpp:495`）。三个维度对本层是同一 FR 的三种输入，但下游影响面不同（2 个改拓扑 + 1 个改场）。
5. **“`detail::` 三个 kNN 是同一模板的三次实例化”** —— 失败。是三份手写拷贝（`autoremesher_internal.h:189-235/260-307/342-393`），`maxRing` 已分叉为 4/4/6。

### 6.2 [待核实] 单元

| 单元 | 为什么不确定 | 需要看的文件 |
|---|---|---|
| FR-PL-10 × DP-PL-2 的**确定性** | 14 处并行 + `parallel_sort`（`autoremesher_internal.h:139`）是否 bit 级稳定，我只能引用 `docs/regression-anchors.json` 的三组 `distinct_sha:1`，无法确认它在 CI 中执行（`.github/workflows/gates.yml` 无对应 job，输入文件在仓库外，见 `docs/regression-anchors.json:74`）| `docs/regression-anchors.json`、`tools/retest_matrix.py`、`tools/capability_gate.py` |
| FR-PL-12 × DP-PL-12 的**对外影响** | `gui/` 里 grep `auto_select` 与 `budget` 均无命中，但 GUI 是否间接消费 `morph` 块未验证 | `gui/` 下解析 result JSON 的 Go 文件 |
| DP-PL-14 的**契约地位** | `docs/cli-contract.json` 是否登记 `AR_LEGACY_UV`/`AR_TRACE_TOPO` 等环境开关未验证 | `docs/cli-contract.json`、`docs/cli-protocol.md` |
| FR-PL-8 的 **flow/morph 定义重复份数** | 头注释声称与 `scripts/pipeline/quad_metrics.py` 逐字段一致（`autoremesher.h:563-567`），但仓库内 `scripts/` 只有 `budget_preflight.py`、`build_cli.bat`、`build_tbb.bat`；另有 `tools/metrics/mesh_metrics.py` 与 `CHANGELOGS.md:173` 的讨论 | `scripts/`、`tools/metrics/mesh_metrics.py`、`CHANGELOGS.md` |
| DP-PL-10 的**双调用行为** | `IsotropicRemesher::remesh()` 入口不清空输出数组（`isotropicremesher.cpp:31-36` 无 clear，`:56-64` 直接 push_back），二次调用会追加。今天所有调用点都是新实例（`autoremesher_prepare.cpp:399`），故未暴露 | 同文件 + 全仓 `IsotropicRemesher` 构造点 |

## 7. 本层 Top-3 重构候选

### R1（Top-1）切断预算→选优→后处理的环：后处理改为幂等一次性应用 + 冻结/回填打分

- **消除哪条链**：C1（环）。
- **引入什么解耦 DP**：`PostProcessPolicy` 值对象（镜像轴/平面/模式、twist 迭代与强度、UV 与度量开关）+ `PostProcessApplied` 幂等标记（记录已应用的 `symmetryAxis` 与 `twistIterations`）。方向：**接口倒置**——`finalizePostProcess()` 不再“再跑一遍后处理”，而是“在当前策略下补齐未应用的步骤”，并把最终度量写成 `PostProcessResult`，由 `CandidateSelector` 在 finalize 后**回填** `scores[winner]`。
- **MVP 边界**：改 `autoremesher.cpp:1099-1146`（`runPostProcessAndMetrics` 入口加 applied 判定）、`:1198-1244`（finalize 分支化）、`candidateselector.cpp:246-250`（finalize 后重算并写回 `result->scores[winnerIdx]`）；新增 1 个私有结构体，不上公共头。**必须保持不动**：`autoremesher.h:410-411` 两个函数签名、42 个 setter、35 个 getter、`AutoSelectResult` 布局（`candidateselector.h:65-69`）。
- **回归怎么验**：(a) `docs/regression-anchors.json` 三组字节锚点（`body_clean`/`body_vox`/`head_in`，各 5 次同 sha）不变——镜像路径被注释明确标为 byte-for-byte gate（`meshsymmetry.cpp:51-56`）；(b) `python tools/smoke_cli.py` 与 `python tools/smoke_contract.py … --check-help docs/cli-help.txt`（`.github/workflows/gates.yml` 已接）；(c) 新断言：`--auto-select --symmetry x` 下 `auto_select.candidates[winner].quads == topology.faces`（今天为假，改造后须为真）；(d) 新断言：连续两次 `finalizePostProcess()` 输出字节相同且 `twistRelaxMoved` 第二次为 0。

### R2 把 18 个泄漏旋钮收进两个策略对象，去掉“只上不下”的映射

- **消除哪条链**：C2（+ C5 的一半：维度下发也走同一策略对象）。
- **引入什么解耦 DP**：`ExtractorPolicy`（11 字段）与 `UvPackPolicy`（7 字段）两个值对象 + `applyPolicy()` 无条件下发。**防腐层**思路：门面只保留真 FR 旋钮（规模、自适应三件、材质/蒙皮/用途），其余以“策略”为单位整体替换，默认值只在策略对象里声明一次。
- **MVP 边界**：`autoremesher.h:186-259` 与 `:287-342` 的 18 个 setter 改为薄包装（写进策略对象），新增 `setExtractorPolicy/setUvPackPolicy/getExtractorPolicy/getUvPackPolicy`；`autoremesher.cpp:487-554` 改无条件 `applyPolicy`，`packRemeshedUvs`（`:1087-1097`）改读策略。**必须保持不动**：`src/core/extract/quadextractor.h` 与 `src/core/param/uvcharts.h` 的下游 setter、`src/cli/main.cpp:176-229` 的 `configure` 回调形态（旧 setter 仍在，CLI 不用改）。
- **回归怎么验**：(a) `tools/check_boundaries.py` 的 R8——`autoremesher.h` 775 行只能降不能升（预算 1500，`r8_exempt_files` 为空）；(b) `python tools/check_boundaries.py` 仍须 0 violation（R4 pipeline ≤7）；(c) `tools/smoke_cli.py` 全绿；(d) 新断言：在**临时**把 `QuadExtractor::m_gradedHoleFilling` 默认改为 `true` 的分支上，`--no-graded-holes` 仍生效（今天会失败的反例，改造后必须通过；验完回退该临时改动）；(e) 三组字节锚点不变。

### R3 按之字形把 989 行 `remesh()` 拆成三段 + 一个显式上下文

- **消除哪条链**：C3 的一半与 C5，并把 §5.5 的“索引不相交”隐式契约变成显式的分区写入端口。
- **引入什么解耦 DP**：`PipelineContext`（合并 `IslandContext` `:150-167` 与 `ParameterizationThread` `:374-387`）+ 三个函数对象 `IslandPreparation`（`:188-371`）、`IslandSolve`（`:374-625`）、`MeshAssembly`（`:668-912`，含 213 行 UV 合并块）+ `ProgressPort`/`TimingPort` 两个端口（把 `autoremesher.h:660-678` 的字段族收进去）。
- **MVP 边界**：只在 `autoremesher.cpp` 内部搬代码（匿名命名空间的 3 个静态函数 + 1 个结构体），**不动公共头**（`remesh()` 签名不变）。**必须保持不动**：15 行 `m_phaseReport` 的顺序与名称（`:968-1069`）、3 个 `order` 常量（`-1/0/1`）、`detail::` 常量（`autoremesher_internal.h:67-105`）——它们是 CLI/GUI 的输出契约。
- **回归怎么验**：(a) 三组字节锚点 + `tools/smoke_cli.py`；(b) `phases` 数组逐项 diff 为空（`src/cli/main.cpp:756` 的 `phasesJson(active->phaseTimings())` 是机器可读出口）；(c) `coresBusy` 仍 ≥1.0，多岛输入下 >1.0（语义见 `autoremesher.cpp:1037-1044`）；(d) `autoremesher.cpp` 行数必须净减（R8 余量仅 243 行，拆分本身不能增加行数）；(e) 把“每岛只写自己的槽位”写进 `PipelineContext` 接口（以 `islandIndex` 为唯一写入口），使 §5.5 的隐式契约可测。

---

附：只读证据链——`tools/check_boundaries.py` 运行结果 `checked 72 files, 0 violation(s)`；`tools/boundary_baseline.json`（`r8_exempt_files` 空、`r4_output_counts.pipeline=7`）；`.github/workflows/gates.yml` 的 4 个 job（structure / go / build / metrics）；行数用 `(Get-Content <file>).Count` 逐个核实；转发头内容用 `Get-Content include/AutoRemesher/<name>` 逐个核对。