# extract / cover / param 三层审计（MIT 公理化：FR/DP、独立公理、信息公理）

> 状态：2026-11 快照 / 对应 2026-11-27 工作树 / 历史记录

审计范围：`src/core/extract/`（10 TU + 2 头 + qexextractor + quadcreasesmoother）、`src/core/cover/quadparameterizer`、`src/core/param/`（parameterizer / uvcharts_pack / uvcharts_stats / uvunwrap / uvtransfer）。
证据口径：行号均为本树实测（`read`/`grep`）；行数与任务书的 KB 数略有差（按物理行计）。
本文件只写审计结论，未改动任何源码。

---

## 0. 九个必答问题（速答，展开见后续各节）

1. **QuadExtractor 规模**：1 个类（quadextractor.h:39），**22 个公有函数**（6 getter + 15 setter + `extract()`，h:50–251）、**47 个私有函数声明**（h:313–614）、**32 个数据成员**（h:277–353）。10 个 `quadextractor_*.cpp` 确实是**同一对象的状态机式分片**：10 TU 共定义 35 个 `QuadExtractor::` 成员函数，全部读写同一批成员。隐式 pass 顺序与症状见 §4 链 3 与 §5.2。
2. **quadextractor_internal.h 共享什么**：**不共享可变状态**，只有 inline 纯函数与 POD（internal.h:49–356：CleanupEdgeHash / CleanupAdjacency / closestPointOnTriangle / RemeshedCreaseData…）。真正跨 TU 的可变状态是**类成员**（h:277–353）。"上一 pass 写给下一 pass 的隐式契约"不是这个头，而是：`m_halfEdges`（h:353）、`m_remeshedVertexUvs` 与顶点数组的同长不变式（h:421–427）、`m_extractionStats`（h:76–110）——都是裸成员，无类型也无接口声明。
3. **cover→FR(UV 不重叠)→pack 这条链**：成立，但**默认路径上误差源已易主**。默认（`AR_LEGACY_UV` 未设）per-face UV 来自 param 自己的 `unwrapAppearanceUvs`（autoremesher.cpp:718–730），cover 的 `UvTransfer` 只作 fallback（731–760）；覆盖 UV 的"外推误差"位置在 uvtransfer.h:56–60（extrapolates outside the triangle）与 uvcharts.h:47–52 的注释；而在新主路径上，自重叠的实际产生点是 uvunwrap.cpp:1054–1056 的 per-face 平面兜底与 1028–1052 的盘性判定，消费点是 uvcharts_pack.cpp:638 → detail::splitChartsAtSelfOverlap（internal.h:381）。判定：**是跨层功能耦合**（param 的修复循环以 cover/unwrap 的数值残差为输入，并以 seam 预算为界），不只是分层。见 §4 链 2。
4. **qex vs quadextractor**：**一主一辅，且辅路是"死回退"**。qex 默认先跑，成功即整段 legacy 跳过（quadextractor.cpp:92–97、:205）；qex 只在"空输入/UV 数不匹配/无有效三角形/无半边/无多边形"时返回 false（qexextractor.cpp:997–999、1026、1260、1375），**没有任何质量门槛**——半坏的覆盖照样"成功"，legacy 永不接管。二者对 FR-extract-1 完全重叠，维护代价 = 2 份实现 + 1 条共享下游（:207–324）+ 1 个跨层环境变量（§4 链 5、6）。
5. **uvunwrap / uvtransfer / parameterizer / uvcharts 边界**：**清晰但无编排**。parameterizer.cpp 只 include QuadParameterizer（:25），**不调用** unwrap/pack/stats；四者是 4 个可独立调用的工具（unwrapAppearanceUvs / UvTransfer / packUvCharts / collectUvStats），"参数化→打包"的顺序由 pipeline 保证（autoremesher.cpp:718→1092）。参数化与打包**没有被同一个数据结构耦合**，而是被 `std::vector<std::vector<Vector2>>` + 6 个 pack 旋钮（autoremesher.h:296–342）连接。
6. **extract 是否依赖 geom 度量**：**extract/ 目录零依赖**（grep 无 meshmetrics/deviation/analyzeTopology；include 只有 base+自身，见 §2 证据）。回环在 pipeline：geom 的 `analyzeTopology`（geom/topologystats.cpp:88）→ `m_inputStats`（autoremesher.cpp:1251）→ 决定 `setSealClosedInputHoles`（:539–543）→ extract 行为；反向 extract 的计数（:900–904）→ `m_patchStats.reason`（:1164）→ 报告/门禁，并进入候选打分（candidateselector.cpp:145–150）。见 §4 链 4。
7. **DP/FR 是否失衡**：extract 9 FR / 11 DP，但 11 个 DP 实质是**1 个对象按行数切成的 10 片**（check_boundaries.py:70 SIZE_WARN=1500，无豁免；internal.h:21–27 自述"原本是单文件 7k 行"）→ **职责堆积＋抽名分片**；cover 4 FR / 5 DP，基本平衡但层内只有 1 个 TU（1412 行 = cover 层 92%）；param 5 FR / 8 DP，**DP>FR**，冗余在"同一度量 2 份实现"与"2 个 unwrapper"。

---

## 1. 层概览

| 层 | 文件（行） | 在管什么 |
|---|---|---|
| extract | quadextractor.h 619 / quadextractor.cpp 838 / _collapses 864 / _connections 536 / _finalize 1240 / _holes 425 / _merges 150 / _optimize 1304 / _patterns 204 / _surface 315 / _internal.h 361 / qexextractor.cpp 1387 (h 58) / quadcreasesmoother.cpp 190 (h 72) | 把覆盖 UV 变成四边形网格，并把它修到可交付（补洞、去非流形、价数整形、长宽比、投影回源面、每顶点 UV）。 |
| cover | quadparameterizer.cpp 1412 / .h 129 | 解一张无缝的整数覆盖（per-corner UV + 场 + 奇异点 + chart id），可带四边形预算搜索。 |
| param | parameterizer.cpp 476 / .h 180；uvcharts.h 403 / uvcharts_internal.h 725 / uvcharts_pack.cpp 1113 / uvcharts_stats.cpp 355；uvunwrap.cpp 1153 / .h 41；uvtransfer.cpp 298 / .h 95 | 三点：参数化前的场/密度/各向异性；每角 UV 的产出与搬运；UV 布局的打包、切分、度量。 |

机器约束（tools/check_boundaries.py）：分层 `base<geom<numeric<field<cover<param<extract<pipeline`（:6），R2 禁向上 include（:11），R8 单文件 1500 行预算（:26、:70）。**这三层在 R2 上完全干净**：extract 只 include `core/extract/*` + `core/base/logging.h` + 两个允许的第三方 AABB 头（quadextractor.h:25–26）；cover 只 include `core/base/logging.h`（quadparameterizer.cpp:26）；param 只 include `core/param/uvcharts_internal.h` + `core/base/logging.h`。**耦合全部走数据契约、环境变量与共享成员，不走 include**——这是本层审计最重要的一句结论。

---

## 2. FR / DP 提取表

### 2.1 extract

| ID | 描述 | 物理载体（证据） |
|---|---|---|
| FR-E1 | 从覆盖 UV 生成四边形（含 3–7 边环）网格 | 入口 quadextractor.h:251 |
| FR-E2 | 输出封闭：找环、补洞、封边 | holes.cpp:76 fixHoles、:173 fillHoleGraded、:272 fixHoleWithQuads、:377 searchBoundaries |
| FR-E3 | 流形与去重：焊接、去退化/重复/非流形面 | finalize.cpp:173 validateRemeshedMesh、:399 weldCoincidentVertices、:139 removeNonManifoldFaces、:45 removeIsolatedFaces、:92 weldKeptPatches |
| FR-E4 | 四边形质量：价数、长宽比、模式 | patterns.cpp:39、merges.cpp:37、collapses.cpp:39/435/661、finalize.cpp:585/883、optimize.cpp:43/481 |
| FR-E5 | 贴合源表面：投影、平滑、折痕保持 | surface.cpp:53 projectionTree、:113 smoothAndProject、:265 smoothAroundVertices；quadcreasesmoother.h:42/49/60 |
| FR-E6 | 每顶点 UV 通道（跨面连续） | h:284 数组 + h:421–613 记账组 |
| FR-E7 | 提取统计（洞/补面/焊接/长宽比…） | h:76–110 + h:414 recordFilledHole + finalize.cpp:384–385 |
| FR-E8 | 预览用连接线与"被移动"标记 | h:286–287 + quadextractor.cpp:109–143 + connections.cpp:216（holdSingularLines） |
| FR-E9 | 进度与分 pass 计时 | quadextractor.cpp:62–65 report / :71–82 timedPass |
| DP-E1 | 图通道 TU 组（quadextractor.cpp:355–836 + connections.cpp:42/216） | extractEdges/simplifyGraph/collapse*/extractMesh；:606 别名 m_halfEdges |
| DP-E2 | 整数栅格提取器 | qexextractor.cpp:992 extractQuadMeshQEx；qexextractor.h:32 QExResult |
| DP-E3 | 半边集与环/洞 TU | holes.cpp:65 rebuildHalfEdges、:80 ordered copy、:129–142 重复面检查 |
| DP-E4 | 终检 TU | finalize.cpp:202 weldDistance=1e-7·diag、:355–374 压实+重建、:1200–1216 重复面清理 |
| DP-E5 | 价数整形 TU 组（patterns+merges+collapses） | 每支末尾各自 rebuildHalfEdges：patterns.cpp:214、merges.cpp:161、collapses.cpp:428/656/914 |
| DP-E6 | 能量爬山与补片重四边化 | optimize.cpp:43（最大操作数由调用方给：quadextractor.cpp:313 的 4000）、:481（2000） |
| DP-E7 | 投影/平滑/折痕 TU 组 | surface.cpp:76 单例 BVH（每个对象一棵）、quadcreasesmoother.h:60 |
| DP-E8 | uv 记账 helper（8 个） | h:458 push、:467 drop、:476 truncate、:486 set、:496/:535 remap×2、:512/:552/:584 compact×3 |
| DP-E9 | 统计载体 | h:76 ExtractionStats（17 计数字段）+ h:414 recordFilledHole |
| DP-E10 | 预览输出载体 | h:286–287；quadextractor.cpp:128–143 |
| DP-E11 | 进度/计时机制 | quadextractor.cpp:62–82；:70 AR_TRACE_TOPO、optimize.cpp:71/506 AR_TOPO_STATS |

### 2.2 cover

| ID | 描述 | 物理载体 |
|---|---|---|
| FR-C1 | 求无缝整数覆盖的 per-corner UV | quadparameterizer.cpp:852 buildResultUv、:876–881 写 triangleUvs、:834–849 round 求解 |
| FR-C2 | 四边形预算 → 覆盖缩放搜索 | .h:51–67 CoverBudgetAttempt/Report；cpp:1222 采样、:1157–1159 说明非单调、:1379 UV 面积 |
| FR-C3 | 奇异点与旋转 | cpp:863–874 rotation 求和；.h:39–44 singularVertices/cornerRotations |
| FR-C4 | chart 划分（供下游切缝） | cpp:883–941 union-find，:913 chartTolerance=0.05，:887 自述"extractor 尚未消费" |
| DP-C1 | 求解器 TU（SurfaceMesh + CLS + 整数化） | quadparameterizer.cpp:946 parameterize 主体、:51 clampExtractionEfficiency |
| DP-C2 | Result 数据契约 | .h:35–45（5 个字段） |
| DP-C3 | 预算报告 | .h:51–67；cpp:983–991 局部 sink |
| DP-C4 | 环境变量与标定常数 | cpp:857 AR_LEGACY_EXTRACT→snapEps、:1054/1215/1365/1375 AR_TRACE_EXACT_TARGET、:1070 AR_DIAG_CHARTS、.h:62/99 extractionEfficiency=0.955 |

### 2.3 param

| ID | 描述 | 物理载体 |
|---|---|---|
| FR-P1 | 每角 UV 产出（可烘焙外观 UV） | uvunwrap.cpp:1062 unwrapAppearanceUvs、:237 segmentDiskCharts、:640 solveLscmAndArap、:905 flattenChart |
| FR-P2 | 把覆盖 UV 搬到四边形网格（fallback） | uvtransfer.h:42–60；uvtransfer.cpp:97/241/259/269 |
| FR-P3 | 布局不重叠且可烘焙（含切分与 seam 预算） | uvcharts_pack.cpp:42 packUvCharts、:339 修复循环、:638 splitSelfOverlap；.h:42 预算 800、:355 overlapTarget |
| FR-P4 | UV 度量与报告（面积/重叠/岛/seam/纹素） | uvcharts_stats.cpp:67 collectUvStats、:49 suggestedTexelRes16；uvcharts.h:61–205 UvStats |
| FR-P5 | 预参数化场：密度/各向异性/奇异点简化 | parameterizer.cpp:212 computeFaceScalingField、:44 smoothLogScalingField、:135 computeFaceAnisotropyField、:392–399 SingularitySimplifier |
| DP-P1 | unwrap TU（1 公有 + 11 私有） | uvunwrap.cpp:39 匿名命名空间、:1073 tbb::parallel_for、:1078 crease 角夹到 25–48° |
| DP-P2 | 搬运 TU（自带栅格） | uvtransfer.h:68–90（按值持有 vertices/triangles/uvs 三份拷贝） |
| DP-P3 | 打包 TU | uvcharts_pack.cpp:79–91 边归属、:117–122 chartTolerance=0.25·cell、:160–184 BFS 归并 |
| DP-P4 | 度量 TU | uvcharts_stats.cpp；uvcharts_internal.h:542 measureUvLayoutTopology |
| DP-P5 | 共享 inline 度量/切分 | uvcharts_internal.h:49 UvCoverGridSize=512、:82 rasterizeUvTriangle、:314 measureLayoutOverlap、:381 splitChartsAtSelfOverlap |
| DP-P6 | 场 + cover 适配 TU | parameterizer.cpp:441–442 调 QuadParameterizer::parameterize；.h:148–170 23 成员 |
| DP-P7 | 公有数据契约 | uvcharts.h:61–205（≈40 字段）、:245–357（≈35 字段）、:390–399 两个公有函数签名、:35/:42 两个门限/预算常量 |
| DP-P8 | 路径开关 | autoremesher.cpp:718 AR_LEGACY_UV（决定 P1 还是 P2 产出 faceUvs） |

---

## 3. 层内设计矩阵

### 3.1 extract（行 FR，列 DP）

| | E1 | E2 | E3 | E4 | E5 | E6 | E7 | E8 | E9 | E10 | E11 |
|---|---|---|---|---|---|---|---|---|---|---|---|
| FR-E1 网格生成 | X | X | X | 0 | X | 0 | 0 | X | 0 | 0 | 0 |
| FR-E2 封闭 | X | X | X | X | X | X | 0 | 0 | 0 | 0 | 0 |
| FR-E3 流形去重 | 0 | 0 | X | X | X | X | 0 | 0 | 0 | 0 | 0 |
| FR-E4 质量 | 0 | 0 | 0 | X | X | X | X | 0 | 0 | 0 | 0 |
| FR-E5 贴源面 | 0 | 0 | 0 | X | X | 0 | X | 0 | 0 | 0 | 0 |
| FR-E6 顶点 UV | X | X | X | X | X | X | 0 | X | 0 | 0 | 0 |
| FR-E7 统计 | 0 | 0 | X | X | 0 | 0 | 0 | 0 | X | 0 | 0 |
| FR-E8 预览 | X | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | X | 0 |
| FR-E9 进度 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | X |

X 判定理由（逐条证据）：

- **FR-E1×E2**：qex 成功即 `m_remeshedPolygons` 直接换掉（quadextractor.cpp:94）；legacy 由 `extractMesh` 写同一成员（:831–835）。两者互斥但满足同一 FR。
- **FR-E1×E3**：fixHoles 向同一多边形表追加面（holes.cpp:147–151 计数差值），即"生成"这一步的产物边界由补洞决定。
- **FR-E1×E5**：`extractMesh` 拿 `m_halfEdges` 当否决（:631–638、:661），而这个集合的全部写入者是 E3/E4/E5 的 13 处 rebuild（patterns.cpp:214 等）→ 同一成员被"生成"与"整形"两个 FR 的所有者共写；当前顺序下 extractMesh 在 :203 先跑、集合为空所以侥幸成立，任何提前的重建都会改变可生成的面数。
- **FR-E1×E8**：extractMesh 直接把 `pointUvs` 拷进 uv 数组（:835），拷贝前必须与顶点同长。
- **FR-E2×E2**：qex 丢弃 3–5 边以外的环（qexextractor.cpp:1357–1360），这些丢弃直接表现为待补的洞。
- **FR-E2×E4**：validate 的焊接会重开洞——源码注释自证（quadextractor.cpp:293–298："validate merges vertices and drops the faces such a merge degenerates … 正是它重开了 19 条边"）。
- **FR-E2×E5**：三支 collapse 都可能开口；且 `removeIsolatedFaces` 在 seal 之后会删掉真实补片（:302–307 注释：20k 预算下 patches.dropped 0→1）。
- **FR-E2×E6**：`optimizeLocalTopology`/`requadrangulateNonQuadPatches` 改写边界补片（:313–316），并自带 uv 截断/重映射（optimize.cpp:1156/1232/1326）。
- **FR-E3×E3/E4/E5/E6**：非流形面的来源被注释点名"merge 会把同一四边形从两个邻居读出来并追加两次"（finalize.cpp:175–181），而 merge 属 E5、清理属 E4、补片重四边化属 E6。
- **FR-E4×E7**：smoothAndProject 改变边长（surface.cpp:113），aspect 的判定基准随之移动；clamp 后又用 `measureAspect` 复测（finalize.cpp:1218–1227）。
- **FR-E4×E5**：clamp 直接合并超长边两端（finalize.cpp:1130–1138）。
- **FR-E5×E4**：clamp 合并顶点后位置取平均并把 uv 也平均（finalize.cpp:1137）→ 几何位置与 UV 同时改变。
- **FR-E5×E6**：请求"再投影"的补片来自 optimize（:505 取 projectionTree）。
- **FR-E6 × E1..E6,E8（7 个 X）**：每一个增删或重编号顶点的 pass 都必须在改顶点数组的同一处调用记账 helper（h:421–427 注释），全部命中。
- **FR-E7×E3/E4/E9**：recordFilledHole（h:414）、holesIgnored 复位（holes.cpp:83）、finalize 的 17 个计数写点中的多数（:236/:272/:293/:336/:384…）。
- **FR-E8×E1/E10**：连接线由 extractConnections/holdSingularLines 产出（quadextractor.cpp:106–143），载体是 E10 的两个成员。

行/列重排（把 E6 单列出来、FR-E6 单行出来）：

可见结构 = **一个 5×5 的稠密块（E1–E5 × FR-E1–E5）+ 一条横跨 7 列的行（FR-E6）+ 两个孤点（FR-E8、FR-E9）**。FR-E6 在 E1–E6、E8 上都有 X，意味着"uv 正确"这件事同时依赖 7 个 DP；而 E1–E5 的稠密块说明"网格形态"这件事被 5 个 DP 共同决定、且其中 E5（价数）反向影响 E1（能否生成）。**含环**：FR-E2 → E4 → FR-E3 → E5 → FR-E2（补洞→验证焊接重开洞→再去非流形→collapse 再开口）。

**评级：严重耦合**（含环；DP 维度严重不足：11 列里 10 列最终落在同一个类的成员上，E2 是唯一的独立自由函数，所以列与列之间没有真正的封装边界，修改任一 pass 的成员使用都会影响多个 FR）。

### 3.2 cover

| | C1 | C2 | C3 | C4 |
|---|---|---|---|---|
| FR-C1 覆盖 UV | X | X | 0 | X |
| FR-C2 预算→缩放 | X | 0 | X | X |
| FR-C3 奇异点 | X | X | 0 | 0 |
| FR-C4 chart 划分 | X | X | 0 | X |

- **FR-C1×C2**：`Result` 既是 UV 载体也是预算循环的落点，改字段必改两处写点（cpp:863–941）。
- **FR-C1×C4**：snapEps 直接改写 UV 数值（cpp:857–862），而 chart 判定又在同一批 UV 上做容差比较（:913）——**一个常数同时决定"UV 值"和"chart 边界"**。
- **FR-C2×C1**：每个采样点重解一次覆盖（cpp:1222，`CoverBudgetAttempt` 逐次记录），预算是外层循环、UV 是内层求解。
- **FR-C2×C3**：预算确实改变缩放/回合（.h:66 targetQuads + :51 attempts）。
- **FR-C2×C4**：extractionEfficiency 是预算公式的乘数（.h:62、:99），并通过 `clampExtractionEfficiency`（cpp:51）限幅。
- **FR-C3×C1/C2**：奇异点由 rotation 求和得出（cpp:863–874），rotation 是求解器产物。
- **FR-C4×C2**：chart 判定与预算无关，但同在 buildResultUv 内执行，共享函数作用域（cpp:852 起），改签名会连带。

重排：行 C1,C3,C2,C4；列 C1,C2,C3,C4 → 仍是 C2 行在 C4 列有 X，**不构成下三角**；但 X 的**性质**是"同一函数内的顺序依赖"而非"契约传导"，没有反向单元成环。

**评级：层内解耦（弱）**。层内唯一真正的跨 FR 共享是 `Result` 契约；**跨层 X 一处**：DP-C4 的 extractionEfficiency 是 extract 的产出率被写进 cover 的预算策略（见 §4 链 4）。

### 3.3 param

| | P1 | P2 | P3 | P4 | P5 | P6 | P7 | P8 |
|---|---|---|---|---|---|---|---|---|
| FR-P1 每角 UV | X | 0 | 0 | 0 | 0 | 0 | 0 | X |
| FR-P2 搬运 | 0 | X | 0 | 0 | 0 | 0 | 0 | X |
| FR-P3 不重叠/可烘焙 | X | X | X | 0 | X | 0 | X | 0 |
| FR-P4 度量报告 | 0 | 0 | X | X | X | 0 | X | 0 |
| FR-P5 场/奇异点 | 0 | 0 | 0 | 0 | 0 | X | 0 | 0 |

- **FR-P1×P1/P8**：unwrap 是否跑由 `AR_LEGACY_UV` 决定（autoremesher.cpp:718），失败即回退 P2（:731）。
- **FR-P3×P1**：chart 平坦化非单射时用 per-face 平面兜底（uvunwrap.cpp:1054–1056），同 chart 内两面即互压 → 直接进 FR-P3 的修复输入。
- **FR-P3×P2**：UvTransfer 按"面质心定 chart、四角过同一仿射图"（uvtransfer.h:37–41），且 `evaluate` 会**外推**（:56–60）→ 大四边形角点的 UV 由外推得来，邻面只在误差内一致。
- **FR-P3×P5**：冲突图与栅格都来自 detail（internal.h:236–356），切分算法本体在 internal.h:381–525，pack 只是调用方（pack.cpp:638）。
- **FR-P3×P7**：5 个形参（margin/maxChartFaces/repairAttempts/splitSelfOverlap/overlapTarget，.h:390–394）+ 800 seam 预算（:42）共同定义"可接受"。
- **FR-P4×P3**：pack 自己回填 overlapPct/seams/seamBudgetDecision 等（.h:255–356），其定义必须与 collectUvStats 一致，否则报告自相矛盾（两处各自实现：internal.h:314 与 stats.cpp:67）。
- **FR-P4×P5/P7**：UvStats 与 measureUvLayoutTopology 共享字段（internal.h:542–712）。
- **FR-P5×P6**：场与简化只在 parameterizer.cpp 内（:44/:135/:212/:392–399）。

重排（行 P5,P1,P2,P3,P4；列 P6,P8,P1,P2,P7,P3,P5,P4）：所有 X 落在对角线及其下方 → **严格下三角**。

**评级：解耦（良性）**。无环；但信息量高：FR-P3 一行依赖 4 个上游 DP，且其"达成"靠一个以修复次数/接缝预算为界的循环（pack.cpp:284、:339），属于**补偿式设计**（见 §5.6）。

---

## 4. 耦合链

### 链 1（最严重）uv 记账 → FR-E6 → 顶点 UV 通道与 pack 的重导出
- 位置：helper 组 quadextractor.h:458–613；维护点 13 处（holes.cpp:224/233/251/264；collapses.cpp:371/595；optimize.cpp:1115/1139/1156/1232/1326；finalize.cpp:134/1137）；出口 quadextractor.cpp:329–333；消费 autoremesher.cpp:678–706、uvcharts.h:238–242。
- 传导机制：**共享可变状态 + 隐式顺序**（uv 数组必须与顶点数组同长，且必须在"改顶点"的同一语句处维护）。
- 风险场景：给 `collapseThreeValenceEdgePairs`（collapses.cpp:661）新增一次顶点合并却漏了配对 helper → uv 与顶点失步 → extract 末尾整表清空（:330–333）→ pipeline `vertexUvsPossible=false`（:684–687）→ 所有岛退回 per-face UV → 导出文件 seam 数暴增、`itemsPer1kFaces` 跳变，**几何与 quad_ratio 完全不变**，几何类断言全绿，只有 UV 门禁能看见。

### 链 2（本层最重要的一条跨层链）unwrap 的平坦化保真 → FR-P3 → pack 的切分与 seam 预算
- 位置：产生 uvunwrap.cpp:1028–1056（盘性+翻转判定 / per-face 平面兜底）、:1078–1095；消费 uvcharts_pack.cpp:638 → uvcharts_internal.h:381–525；界限 uvcharts.h:42。
- 传导机制：**契约重复 + 指标回灌**：internal.h:358–368 明确写"一个 chart 的面由 cover 的 per-face 仿射片布局，片之间可以不一致……20,113 面实测 98.6% 的双覆盖格在同一 chart 内"，修复只能靠切 chart；切出来的 seam 又受 800/1k 预算约束。
- 风险场景：为了让大面更"平"而放宽 `segmentDiskCharts` 的切分（uvunwrap.cpp:237）→ chart 变大 → `flattenChart` 走 LSCM/ARAP（:1042）或兜底（:1055）的概率上升 → pack 的 `splitChartsAtSelfOverlap` 切更多刀（pack.cpp:638）→ `seamsPer1kFaces` 越过 800 → `budgetStopped=true`、`overlapTargetReached=false`（uvcharts.h:293/355）→ 报告里"可烘焙"变假，而改动看似只是让 unwrap 更宽容。

### 链 3 半边集 m_halfEdges → FR-E1/FR-E2 → 13 处 rebuild
- 位置：成员 quadextractor.h:353；唯一清零/重建 holes.cpp:65–71；重建点 finalize.cpp:373/1194/1215、collapses.cpp:428/656/914、quadextractor.cpp:94/247/300/317、merges.cpp:161、patterns.cpp:214、holes.cpp:169；读取 quadextractor.cpp:606–644（extractMesh 的否决）、holes.cpp:80/292–345。
- 传导机制：**共享可变状态 + 隐式顺序**（"改面必重建"，无编译期强制）。
- 风险场景：在 `clampQuadAspect` 的循环里加一个删面分支而不 `rebuildHalfEdges()`（finalize.cpp:1189–1195 是现有范式）→ 下一次 fixHoles 走旧半边集 → 把已存在的面再补一遍 → `duplicateFacesRemoved`/`nonManifoldEdges` 上升（:293、:384–385）。症状出现在 600 行外的 JSON，不在崩溃点。

### 链 4 cover 的 extractionEfficiency → FR-C2 → 实际四边形数 → 候选打分
- 位置：常数 quadparameterizer.h:62/99、:51 限幅；预算使用 cpp:1222/1379；实际面数 autoremesher.cpp:900–904；惩罚 candidateselector.cpp:149–152（`budgetErrPct > 8.0` → +100/点）。
- 传导机制：**跨层标定常数 + 指标回环**（cover 用"提取产出率 0.955"预测预算，extract 的实际产出再回到打分器）。
- 风险场景：改 extract 的补洞策略让封边更彻底（holes.cpp:99–106）→ 输出面数系统性上升 → `budgetErrPct` 越过 8% → 候选被罚分 → `-auto-select` 选到另一个候选（不同 sharpEdge/adaptivity）→ 用户看到的模型换了一个，而改动点是 extract 的一个洞分支。

### 链 5 AR_LEGACY_EXTRACT → FR-E1 → cover 的 snapEps
- 位置：extract quadextractor.cpp:92；cover quadparameterizer.cpp:857。
- 传导机制：**进程级全局配置被两层各读一次**（同一开关含两层语义，无共享声明）。
- 风险场景：下线 legacy 提取器（删 :92 的判断）→ cover 的 snapEps 静默从 0.01 变 1e-6 → qex 的整数点定位（qexextractor.cpp:538 `isCloseInt(tol=1e-5)`）开始丢点 → 输出更碎、`skippedLoops` 上升。删 extract 的开关要改 cover 的常数，没有任何工具会提醒。

### 链 6 qex 与 legacy 双实现 → FR-E1 → 共享下游
- 位置：qexextractor.cpp:992–1385 与 quadextractor.cpp:355–836；共享下游 quadextractor.cpp:207–324。
- 传导机制：**契约重复 2 份 + 单侧死代码**（默认只跑 qex，legacy 仅由环境变量激活）。
- 风险场景：修一个只在 legacy 路径上出现的 bug（例如 collapseShortEdges 的 1% 平均边长阈值，quadextractor.cpp:512）——默认路径根本不经过它，测试也不会覆盖；反过来，下游所有 pass 的回归证据只来自 qex 的产物，legacy 产物在下游的行为无门槛（例如 3–7 边环与 3–5 边环对 optimize 的输入分布不同）。

---

## 5. 信息公理坏味道（分类 + 量化）

### 5.1 隐含前置条件
- `extract()` **每实例只能调用一次**：`m_halfEdges` 入口不清零（唯一清零 holes.cpp:67），而 extractMesh 拿它当否决（quadextractor.cpp:631–638）→ 第二次调用会几乎不生成面。仓内仅一处调用（autoremesher.cpp:558），前置条件靠"没人这么干"维持。
- 状态清零位置错位：`m_connectionInfos`/`m_addedConnections` 在 `extractConnections` 里清（connections.cpp:49–50），而 `extract()` 入口只清统计（quadextractor.cpp:88）→ "extractConnections 必须第一个跑"是隐式契约。
- `packUvCharts` 要求 `faceUvs->size()==faces.size()` 且非空，否则**静默返回空结果**（pack.cpp:49–50、61–73）→ 调用方只能靠 `chartCount==0` 反推。
- `unwrapAppearanceUvs` 要求面绕向一致（靠 internal.h:652–663 的 forward/backward 双比较兜住），并要求 UV 可比 → 面顺序/绕向变化会静默增大 seam 数（stats）。
- `QuadExtractor` 构造要求三个指针非空（h:41–48，无校验）；pipeline 用局部变量的地址传入（autoremesher.cpp:525–527），生命周期由调用方维护。
- 覆盖求解要求 `scaling>0`（quadparameterizer.cpp:967–968），否则直接 false。
- `QuadExtractor` 的 uv 记账 helper **自愈即清空**（h:460–463、469–472、478–481、488–491）：失步不抛错，只降级。这是"静默降级代替断言"的设计选择，认知成本落在下游。

### 5.2 隐式调用顺序
`extract()` 是一条 17 步的流水线（quadextractor.cpp:87→324）：setTolerance(87) → qex/legacy(92–205) → fixHoles(207) → isolated(237) → weldKeptPatches(239) → removeNonManifold 循环(241–244) → 若 changed: rebuild+fixHoles(246–249) → 升序压实(251–265) → smoothAndProject(269) → 五个价数 pass(273–281) → weldCoincident(289) → validate(292) → 若 seal: rebuild+fixHoles(299–302) → clamp(309–310) → localRemesh+requad(313–322) → uv 终检(329–333)。
其中 **4 处顺序在注释里被明确判定"反了会坏"**：293–298（validate 与 seal 的先后）、302–307（不要在 seal 后再 removeIsolatedFaces）、287–288（重复点必须先焊才能补洞）、246–249（changed 后必须重建再补洞）。
pack 内 4 阶段：重置 UV→重建 chart→weld（pack.cpp:340–342）→ shelf 打包→按 (in budget, overlap) 选优（:339、:284）。

### 5.3 配置开关数（实测）
- `QuadExtractor`：**15 个 setter**（h:125–239），其中 6 个布尔（weldPatches/gradedHoleFilling/projectedHoleCaps/sealClosedInputHoles/localRemesh/cleanDegenerate）→ **2⁶=64 种组合**，另有 5 个连续量（positionTolerance/islandAreaFraction/maximumAspect/sharpEdgeDegrees/holeTargetEdgeLength）+ 2 个洞阈值。
- `Parameterizer`：**14 个 setter**（parameterizer.h:71–143）。
- `QuadParameterizer`：2 个 setter + 静态入口 16 个形参（.h:82–108）——16 个位置参数、其中 6 个带默认值，**信息量最大的一处签名**。
- pack：5 个形参（uvcharts.h:390–394）+ `AutoRemesher` 上 6 个 uv-pack 旋钮（autoremesher.h:296–342，默认 0/3/true/1.0，:687–694）。
- **环境变量 6 个、读取点 10 处**：AR_LEGACY_EXTRACT（cover:857、extract:92）、AR_TRACE_EXACT_TARGET（cover:1054/1215/1365/1375）、AR_DIAG_CHARTS（cover:1070）、AR_TRACE_TOPO（extract:70）、AR_TOPO_STATS（optimize:71/506）、AR_LEGACY_UV（pipeline:718，直接决定 param 走 unwrap 还是 transfer）。

### 5.4 共享可变状态
- `QuadExtractor` 32 个数据成员，跨 10 TU 读写；引用频次：`m_halfEdges` 29 处、`m_extractionStats` 37 处、`m_remeshedVertexUvs` 19 处（含声明）。
- 缓存型成员：`m_projectionTree`（surface.cpp:55–78 单例，源面不变所以安全）、`m_vertexFaceScratch`（surface.cpp:277–285，按需 resize 并复用）。
- `uvcharts_internal.h`/`quadextractor_internal.h` **无共享可变状态**（全 inline + POD）；`UvPackResult`/`UvStats` 是输出值对象。

### 5.5 异步/并行边界
- pipeline 按岛并行（autoremesher.cpp:579–582），每岛一个 `Parameterizer`+`QuadExtractor` 实例（:448、:525）→ 对象级不共享。
- `PositionKey::setTolerance` 是 **thread_local**（positionkey.h:58），在 `extract()` 入口按岛设置（quadextractor.cpp:87）→ 不会跨岛污染；**残余**：调用结束不恢复，同线程后续使用者继承该岛容差——源码注释自认（:84–86）。
- `unwrapAppearanceUvs` 内 `tbb::parallel_for`（uvunwrap.cpp:1073）只写各面自己的 `faceGeoms[f]`，无共享累加 → 安全；但 512² 栅格的度量被声明为**单线程确定性**（uvcharts.h:74–77 自述），与 pack 的栅格共用同一常量（internal.h:49），并行化会同时破坏两处可比性。

### 5.6 契约重复份数
- **"同一 chart" 三份定义**：cover 0.05（quadparameterizer.cpp:913，容差比较 UV 差）、pack 0.25×cell（uvcharts_pack.cpp:122，带整数平移的容差）、stats/island 1e-6（uvcharts_internal.h:608、:534）。三者语义不同却都被称为 chart/island 边界。
- **"UV 重叠" 两份实现**：detail::measureLayoutOverlap（internal.h:314）与 collectUvStats（uvcharts_stats.cpp:67）；前者给修复用，后者给报告/门禁用，靠"同一栅格同一扇形三角化"（internal.h:202–204 注释）人工对齐。
- **扇形三角化约定 2 份实现 + 1 处注释契约**：(0,k,k+1) 在 internal.h:335（栅格与统计共用）与 uvunwrap.cpp:1017（chart 平坦化时自建三角化，靠 :957 的注释"matching packUvCharts fan diagonal"对齐）。
- **"闭合输入" 判定 2 处**：pipeline（autoremesher.cpp:540–542，用 inputStats 的 boundaryLoops≤0 且 boundaryEdges≤8）与 extract（holes.cpp:99，只看开关）。
- **报告契约体积**：UvStats ≈40 字段（uvcharts.h:61–205）、UvPackResult ≈35 字段（:245–357）、ExtractionStats 17 字段（quadextractor.h:76–110）→ 这些字段全部是下游 CLI/门禁的**隐式契约**（cli_report.cpp:484、main.cpp:528）。

---

## 6. 反证与待核实

**试图证伪但失败的假设（即"确实没问题"的部分）**
1. *"extract 直接依赖 geom 的度量"* → **证伪成功**：extract/ 下 grep `meshmetrics|Deviation|analyzeTopology|Symmetry` 零命中；include 只有 base+自身。耦合在 pipeline（autoremesher.cpp:539/1251）。
2. *"共享内部头里藏可变全局"* → **证伪成功**：两个 internal 头全是 inline 函数与 POD（internal.h:49–356、uvcharts_internal.h:57–720），无 static 变量、无 extern。共享状态在类成员，不在头文件。
3. *"PositionKey 的容差破坏多岛并行"* → **证伪成功**（thread_local，positionkey.h:58）；仅留"退出不恢复"的残余。
4. *"两条提取路径互为冗余备份"* → **证伪成功（作为优点不成立）**：qex 只判非空不判质量（qexextractor.cpp:1260、1375），坏覆盖不会回退 → 是单主路 + 死回退。
5. *"per-face UV 的外推误差来自 cover"* → **部分证伪**：默认路径已改由 uvunwrap 产出（autoremesher.cpp:718），cover 的 UvTransfer 只在失败时用（:731）；但 uvcharts_internal.h:358–364 的注释仍按 cover 解释，**注释滞后于实现**，容易误导下一次改动。
6. *"quadextractor_internal.h 是 10 TU 之间的契约头"* → **证伪成功**：它只提供哈希/几何工具；10 TU 的契约是 `quadextractor.h` 的成员，后者才是真正的"共享头"（619 行里约 270 行是成员声明与 uv 记账约定，h:277–353 + h:421–613）。

**[待核实] 单元与需要再看的文件**
- [待核实] FR-E4 × DP-E6：`optimizeLocalTopology` 的能量接受准则与 collapses 的启发式是否互相抵消（可能造成"跑了 4000 次操作却回到原价数"）。需读 quadextractor_optimize.cpp:43–200 的接受判定与 collapses.cpp:39–200。
- [待核实] FR-E6 × DP-E9：`holesIgnored` 每 pass 复位（holes.cpp:83）而 `holesFilled` 累加，两套语义是否被 CLI 正确解释。需读 cli_report.cpp 的 hole 段落。
- [待核实] FR-P4 × DP-P3：pack 回填的 `seamsPer1kFaces` 是否与 collectUvStats 在同一 layout 上给出同一数值（两实现只靠注释对齐）。需在 uvcharts_pack.cpp 中定位该字段的写入行（本次未逐行定位）。
- [待核实] FR-P2 × DP-P8：`UvTransfer` 的 `m_cellSize` 选取（uvtransfer.cpp:97–168）与 unwrap 的 chart 粒度是否匹配。需读该区间。
- [待核实] FR-C4：`triangleCharts` 是否真无消费者（cover 自述"extractor does not consume these ids yet"，quadparameterizer.cpp:887）。需全仓 grep `triangleCharts`（本次仅 grep 过 cover 与 param 的 getter 链，pipeline 侧未确认）。
- [待核实] extract 的 `m_singularVertices`（h:289，由 pipeline:529 传入）是否在任何 pass 中被读取——本次 grep 未覆盖全部 TU。

---

## 7. 本层 Top-3 重构候选

### 候选 1：把"顶点 + UV"合成不可失步的单一数组（消除链 1）
- **消除的耦合链**：DP(uv 记账 helper) → FR-E6 → DP(顶点 UV 通道/pack 重导出)。
- **解耦 DP**：`struct RemeshedVertex { Vector3 position; Vector2 uv; bool hasUv; };`，`std::vector<RemeshedVertex>` 单一容器；对外仍由两个 getter 派生视图（`remeshedVertices()` 返回 `const std::vector<Vector3>&` 需要缓存视图，或改成按需构建 —— 见 MVP 边界）。新增/删除/重排只走 3 个方法（`appendVertex`/`dropVertices`/`remapVertices`），13 个维护点全部改调这 3 个方法，"同长"由类型保证，`h:460–491` 的 4 处"失步即清空"自愈可以退化成断言。
- **MVP 边界**：只改 `quadextractor.h` 成员 + 13 个调用点（holes/collapses/optimize/finalize）；**必须保持不动**：`remeshedVertices()`/`remeshedVertexUvs()`/`remeshedQuads()` 的签名与返回类型（autoremesher.cpp:683–703 依赖两个数组同长语义）、构造函数三指针（:525–527）、`extractionStats()`。
- **回归**：AR_LEGACY_UV=1/0 双跑，断言 (a) `uvs.size()==vertices.size()` 恒成立（不变量取代修复），(b) 导出文件的 `seamsPer1kFaces`/`bakeable`（cli_report.cpp:484 附近）与基线逐位相同，(c) `nonManifoldEdges` 不变。

### 候选 2：让"chart 身份"成为 param 的一等输入，并把 UV 度量收敛为一份（消除链 2）
- **消除的耦合链**：DP(unwrap 平坦化保真) → FR-P3 → DP(pack 切分与 seam 预算)，以及"同一 chart 三份定义/重叠两份实现"。
- **解耦 DP**：定义 `struct UvLayout { faces; cornerUvs; std::vector<int> chartOfFace; UvLayoutMetrics metrics; }`；unwrapp 在 flattenChart 时就知道盘性与是否走了兜底（uvunwrap.cpp:1028–1052），把它作为 `chartOfFace` + `bool chartFolded` 输出；pack 直接消费该 id，不再用 0.25×cell 阈值**重新发明** chart（uvcharts_pack.cpp:117–148）；`measureLayoutOverlap` 与 `collectUvStats` 合并为一份实现（internal.h:314 + stats.cpp:67），并以 `UvSeamBudgetPer1kFaces`（uvcharts.h:42）作为唯一界限声明。这是防腐层：cover/unwrap 的数值残差被挡在 `chartFolded` 这个显式布尔之后，而不是靠节点阈值传播。
- **MVP 边界**：给 `packUvCharts` 增加可选形参 `const std::vector<int>* chartOfFace = nullptr`（默认 nullptr = 现行为完全不变，pack.cpp:117–148 的分支保留）；给 `unwrapAppearanceUvs` 增加可选输出参；**必须保持不动**：`QuadParameterizer::Result`（cover 契约）、`UvPackResult` 已有字段（CLI JSON 已消费）、`AutoRemesher` 6 个 uv-pack setter 语义。
- **回归**：`--uv-pack-item-faces 0/1` 与 `--uv-split-self-overlap on/off` 四组合双跑，断言 `attempts/repairsSpent/overlapBefore/overlapAfter/splitCharts` 逐字段不变，`seamBudgetDecision` 不变，512² 栅格的 overlap 百分比不变（同一栅格实现保证可比）。

### 候选 3：把"层间标定"从环境变量提成显式策略对象（消除链 4+5）
- **消除的耦合链**：DP(cover extractionEfficiency + snapEps) → FR-C2 → DP(candidateselector 罚分)，以及 DP(AR_LEGACY_EXTRACT) → FR-E1 → DP(cover snapEps)。
- **解耦 DP**：`struct ExtractionPolicy { enum Path { QEx, Legacy } path; double coverSnapEps; double extractionEfficiency; double budgetTolerancePct; }`，由 pipeline 在唯一一处填充（autoremesher.cpp:539–543 附近，正是它已经在读 inputStats 的地方），cover 与 extract 都从参数接收，**取消 4 个 getenv 读取点**（quadextractor.cpp:92、quadparameterizer.cpp:857/1054/1070）。副产物：extractionEfficiency 的"预测 vs 实际"（budgetErrPct）可以在同一对象里闭环，而不是靠 candidateselector 的 8% 硬阈值（candidateselector.cpp:149–150）。
- **MVP 边界**：新增 1 个头（pipeline 层）+ 改 3 个 .cpp 的入口签名；**必须保持不动**：`QuadParameterizer::parameterize` 的 16 参静态签名（.h:82–108，注释明说"callers that never instantiate this class"要靠它）、`QuadExtractor` 的 15 个 setter（CLI/GUI 已绑定）。
- **回归**：`AR_LEGACY_EXTRACT=1` 与不设的双跑必须与改前逐位一致（这是策略对象唯一必须证明的等价性）；再加一条断言：`budgetReport.attempts` 的采样序列在关闭 AR_TRACE_EXACT_TARGET 时不变。
