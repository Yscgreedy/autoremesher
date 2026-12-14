# M10（UV 打包增强 + 切线空间）审查报告

> 状态：2026-11 快照 / 对应 `e825b58` + 在飞改动 / 历史记录

> 审查对象：issue #17（按材质独立 Atlas + 像素级 padding）、#18（MikkTSpace 切线 + TANGENT 导出 + UV 畸变松弛）
> 审查基线：工作树 = commit e825b58 + 未跟踪的审计输入；**未构建、未运行二进制**。所有结论来自源码与只读工具（check_boundaries / gen_sources --check / 阅读 gen_cli_spec），测量类结论一律标注"待 lead 实测"。
> 审查期间工作树**不静止**（同一会话里有并发实现者）：
> - 17:43 出现未跟踪的 src/cli/cli_json.cpp / cli_json.h，使 python tools/check_boundaries.py 返回 1 条与 M10 无关的 R10 违规（ghost: src/cli/cli_json.cpp）。
> - 18:0x 前后出现 **M8 的在途改动**：新增 src/cli/cli_gltf_scene.{h,cpp}（1053+119 行）、src/cli/cli_gltf_export.cpp（480 行），并修改 CMakeLists.txt / cli_internal.h / cli_mesh_io.cpp / main.cpp（+168/−37）。其中 **WeldKey 已含 tangentW 与 material、TANGENT accessor 已能写出**（cli_gltf_export.cpp:104-131, 311-313, 368-369），但**没有任何代码计算切线**。
> - 因此：**src/core/param 与 src/core/geom 下被本报告引用的文件当时未被改动**（uvcharts*/uvunwrap* 不在 git status 中），§1.3/§1.2 的 param 证据仍有效；**src/cli 侧行号已漂移**（如 --uv-margin 的换算现在在 main.cpp:289，法线在 :577，collectUvStats 在 :712，uvStatsJson 调用在 :945）。§1.5 专门记录这次并发落地的后果，§3 的方案已按新契约调整。

---

## 0. 结论先行

1. **#17 方向成立，但"最小侵入"的落点不是 Chart 结构**：仓库里没有 Chart 类型，chart 只是 packUvCharts 内部的 std::vector<int> chartOfFace（src/core/param/uvcharts_pack.cpp:182）；材质通道**已经打通到 param 层**（src/core/param/uvunwrap.h:42、uvunwrap.cpp:222-224、src/core/pipeline/autoremesher.h:238-240 与 :750、autoremesher.cpp:756-758、autoremesher_internal.h:310）。最小改法是给 packUvCharts 再传一个 const std::vector<int>*，与现有 chartOfFace 同构。

2. **#17 的真实代价在 uvStats 的语义，不在打包器**：bakeable / area / overlapPct 是"整张 [0,1]^2"的单值语义（uvcharts.h:61-205、uvcharts_stats.cpp:364、cli_report.cpp:422-425）。按材质分块后全局 area = 各 tile 之和（>1）、overlapPct ≈ (N−1)/N，capability_gate.py:474-488 的 "area in (0,1]" 与 uv_accept.py 的 overlapPct<=1 会**把合法输出判死**。必须先定"顶层 = 最差 tile，明细进 uvStats.byMaterial[]"。

3. **#17 的 padding-px 不能直接接到现有 margin**。现有 gap 一个变量干两件事：以 **item 单位**参与放置（uvcharts_pack.cpp:459-462, 477-478），又以**归一化单位**当边框（:545-547 的 usable = 1-2*gap、:562-563 的 origin = gap + …）。按 8 px @2048 反解，现有公式给不出 8 px（推导见 §3.4）。必须把归一化边框 b 与 item 间隙 g 拆开并做 3 次定点迭代；且**可满足性有硬上界**（N·(L+2p)² ≤ W·H）。

4. **#18 的"新增 ARAP 松弛"已经存在**：runGuardedArap 带防翻转回溯线搜索（uvunwrap.cpp:509-632，判定在 :623），在 :800（4 次）与 :877/:883（Tutte 救援后 8 次）被调用，外加 LSCM（:636）与 Tutte 兜底（:803-895）。缺的是**旋钮 + 每 chart 接受判据**，以及 :1026 的平面快通道会完全绕开松弛。第 3 条应改写为"暴露并封锁现有松弛"。

5. **#18 的"焊接键纳入 w"在我初读时是空操作，现在则"键有了、数据契约不对"**：17:42 时 writeObj 用顶点索引同时当 vt/vn 索引（cli_mesh_io.cpp:682-700）、writeGlb 每角展开（:797-839），全仓**没有去重键**；18:0x 并发落地的 M8 已加 WeldKey{vertex,n,uv,material,tangentW}（cli_gltf_export.cpp:104-131），但切线通道是**逐顶点**（cli_gltf_scene.h:82-85），一个顶点带两个 UV 帧（镜像岛）时两半必然共用同一份切线——正是 issue 想避免的缺陷。正解：切线**累积键** (vertexIndex, quantised(u,v)) 用于平均，导出通道改成**逐角**，w 由累积副切线导出（§3.4-C、§1.5）。

6. **两处不可验收必须改口径**：官方 validator 规则表**没有 w∈{±1} 检查**（只有 ACCESSOR_VECTOR3_NON_UNIT、MESH_PRIMITIVE_TANGENT_WITHOUT_NORMAL 等，§5.1）；"Blender 与 Unity/Unreal 明暗一致"在本仓无法机器判定。替代门 = 结构 + 单位 + 与法线正交 + w∈{±1} + 副切线残差 + 共享边一致性，并用**负例注入**（w 批量取反 → 门必须红）证明门有牙。

7. **治理面已经很挤**：cli_report.cpp 1475/1500、autoremesher.cpp 1481/1500、cli_mesh_io.cpp 1351/1500（R8，SIZE_WARN=1500 在 tools/check_boundaries.py 尾部）。本里程碑**必须新增 TU**：core 走 python tools/gen_sources.py，CLI 手改 CMakeLists.txt:343-348；uvStatsJson 必须搬出 cli_report.cpp。

---

## 1. 现状核实

### 1.1 issue #17 逐条主张

| # | 主张 | 证据（file:line） | 判定 |
|---|---|---|---|
| 1 | packUvCharts 已具备重叠修复、自交拆分与缝预算控制 | uvcharts_pack.cpp:662-668（splitChartsAtSelfOverlap）、:673-746（guilty face 拆出）、:1088-1110（seamBudgetDecision 五档）；uvcharts.h:42（UvSeamBudgetPer1kFaces=800）、:298-324 | **准确** |
| 2 | 多材质的 chart 被塞进同一张 [0,1]^2 | 每次 run 只调一次 pack（autoremesher.cpp:1257-1274）；单一 bin + 单一 scale（uvcharts_pack.cpp:464-548，:545-547）；无分组参数（uvcharts.h:400-405） | **准确** |
| 3 | 每个材质槽像素密度缩水 | 由 2 推出：同一方框被 N 份材质瓜分；texelPerQuad 以全局 area 计（uvcharts_stats.cpp:263） | **准确（推论）** |
| 4 | 无法独立替换材质贴图 | OBJ 只写 usemtl 名（cli_mesh_io.cpp:667-674）。**旧** writeGlb 的 JSON 没有 materials（cli_mesh_io.cpp:1019-1040）；**18:0x 落地的 M8 新路径**已能写 materials 数组并按材质分 primitive（cli_gltf_export.cpp:330-350，main.cpp:663-667 传 faceMaterialIds/materialNames）——但**仍然只有一套 UV atlas** | **部分（材质能带、atlas 不能分；#17 的缺口仍在 UV 侧）** |
| 5 | --uv-margin 目前按平均 chart 尺寸的比例设置 | 打包器有绝对/相对两支（uvcharts_pack.cpp:459-462），但 CLI 把所有正值改写成相对（main.cpp:289：margin>0 ? -20*margin : margin；17:42 时在 :248-251）→ **绝对支从 CLI 不可达** | **部分**（"现状"对，"代码里有两支"不完整） |
| 6 | 缺少按目标分辨率的像素安全边距 | 全仓无 padding-px / bake-res（grep 0 命中）；UvStats 无任何像素量（uvcharts.h:61-205） | **准确** |
| 7 | 需补按材质维度的 bakeable/overlapPct/texelPerQuad | UvStats 无 group 维度；uvStatsJson 是单扁平对象（cli_report.cpp:441-639） | **准确** |
| 8 | 涉及文件：uvcharts.h、uvcharts_pack.cpp、uvcharts_stats.cpp、autoremesher.{h,cpp}、cli_args.cpp | 漏 cli_spec.cpp:88-99（flag 表）、cli_internal.h:161-162（Options）、main.cpp:289/945、cli_report.cpp（已 1475 行）、docs/cli-help.txt 与 cli-contract.json（生成物）、tools/uv_accept.py | **不准确（漏项）** |
| 9 | 新增 --uv-pack-by-material、--uv-padding-px N | 目标里还引用了 --bake-res（默认 2048），与"新增开关"清单不一致 | **部分** |

### 1.2 issue #18 逐条主张

| # | 主张 | 证据（file:line） | 判定 |
|---|---|---|---|
| 1 | glTF 2.0 建议带法线贴图的网格携带 TANGENT（VEC4，w=±1） | 规范/validator 见 §5.1；w 的副切线手性语义正确 | **准确（条款名需精确化）** |
| 2 | uvcharts.h 注释提到 angleDistP99Deg 76–110° | uvcharts.h:153-155 原文 "measured 76-110 on the consumer's assets, **which is the cover's own limit**"；定义是**逐角** P99（:169-173），计算在 uvcharts_stats.cpp:335 | **准确（引用无误，但归因被忽略）** |
| 3 | 在 src/core/geom/ 新增无依赖 tangentspace.{h,cpp} | geom 只依赖 base+contract（ARCHITECTURE.md:236；check_boundaries.py:59-60 的 MODULES 顺序），切线只需 Vector2/Vector3 → 合法 | **准确且合规** |
| 4 | 用导出前的三角化索引/位置/法线/TEXCOORD_0 算逐角 Vector4 | 数据齐全（cli_mesh_io.cpp:887-922 已按角展开；初读时 :786-839），但 **base 没有 Vector4**（src/core/base/ 只有 vector2/vector3/double/radians/progress/positionkey/environment/logging） | **部分（类型需先定）** |
| 5 | 在 src/cli/cli_gltf_scene.cpp 导出 TANGENT | 17:42 读取时**该文件不存在**（src/cli 只有 5 个 TU，GLB 写入是 writeGlb，cli_mesh_io.cpp:769-1035）；18:0x 并发 agent 新建了 cli_gltf_scene.{h,cpp}，但**真正的 TANGENT 写出在 cli_gltf_export.cpp:311-313, 368-369**，cli_gltf_scene.cpp 是容器/场景层 | **部分（文件拆分后名字对、职责不对）** |
| 6 | 顶点去重焊接键纳入 w | 17:42 时**没有去重键**（writeObj 用 vertexIndex 当 vt/vn 索引，cli_mesh_io.cpp:682-700；writeGlb 每角展开，:797-839）；18:0x M8 已加 WeldKey{vertex,n,uv,material,tangentW}（cli_gltf_export.cpp:104-131）——**但输入是逐顶点切线**（cli_gltf_scene.h:85 "per-vertex attributes … M10 tangent"），一顶点两帧时两半读到同一份切线，见 §1.5 | **部分（键已加，数据契约仍错）** |
| 7 | 在 uvunwrap.cpp 展平后加可选局部 ARAP/SLIM 几步迭代（带防翻转） | 已实现：runGuardedArap（uvunwrap.cpp:509-632）+ 8 次回溯线搜索（:612-629）+ countFlippedTriangles（:437, :623）；调用点 :800 / :877 / :883 | **不准确（已存在，缺开关与判据）** |
| 8 | 验收：validator 无切线/法线告警 | GLB 无 materials 时 TANGENT 会得到 UNUSED_MESH_TANGENT（Information，非告警）；--no-normals 时得到 MESH_PRIMITIVE_TANGENT_WITHOUT_NORMAL（Warning） | **部分（缺严重级口径）** |
| 9 | 验收：Blender 与 Unity/Unreal 明暗一致 | 本仓无引擎、无夹具、无渲染门 | **不可验收** |

### 1.3 packUvCharts 现状（签名 / 流程 / 字段）

**签名**（src/core/param/uvcharts.h:400-405）：

    UvPackResult packUvCharts(const std::vector<std::vector<size_t>>& faces,
        std::vector<std::vector<Vector2>>* faceUvs,
        std::vector<Vector2>* vertexUvs,
        double margin, size_t maxChartFaces = 0, int repairAttempts = 3,
        bool splitSelfOverlap = true, double overlapTarget = 1.0,
        const std::vector<int>* inputChartOfFace = nullptr);

**流程**（uvcharts_pack.cpp，1133 行）：

1. 校验 → UV 包围盒与容差（:67-90）；无向边→(face,corner) 索引（:94-106）。
2. 用"整格平移"把相邻面归为一个 chart（:137-218）；inputChartOfFace 与 maxChartFaces 只改"哪些面同 chart"，不改数量与位置（:156-158, 202-215）。
3. 每次 attempt 从原始布局重来（:223），按 (chart,vertex) 平均焊角（:246-286）。
4. 每 chart 求 box（:288-296, 366-388）；决定是否 90° 旋转（:428-432，det=+1 保持绕向）。
5. **shelf packing**：按降序高度排序（:447-453，平局用 chart id）→ bin 宽度 12+2×9 次采样搜索"最小外接方"（:502-541）→ scale=(1-2*gap)/extent（:545-547）→ 应用 (u,v)->(localU*scale+origin)（:556-581）。
6. 512² 栅格化测重叠（:586；网格常量 uvcharts_internal.h:48）。
7. **overlap repair**：先 splitChartsAtSelfOverlap（:662-668），再把 guilty 面拆成单面 chart（:673-746），按 (in budget, overlap) 选最优（:614-650），结束可能回滚（:752-770）。
8. 重新焊角（:818-849）→ 折面修复（:934-1012，受缝预算约束）→ 最终归属统计（:1019-1072）→ 预算裁决（:1088-1110）。

**UvStats 字段**（uvcharts.h:61-205）：
覆盖/重叠：area(66)、overlapPct(77)、overlapIntraIslandPct/Cross(87-88)、overlap*Cells(89-91)、overlapIslands(94)；
charts/seams：chartCount(96)、islands(105)、seams(106)、seamsPer1kFaces(109)；
预算：texelPerQuad(118)、requiredRes16Texel(119)；
拉伸：maxStretch/medianStretch(128-129)、areaDistP99/P99AreaWeighted(178-179)、angleDistP99Deg(180)、angleDistP99WorstCornerDeg(181)、texelCv/texelCvArea(182-183)、itemsPer1kFaces(184)；
可用性：bakeable(135)、strayTriangles(142)；
参照区域（MeshMetrics 填）：haveSeamRegion(192) 起 12 字段。
**关键：没有任何字段带组/材质维度。**

### 1.4 --uv-margin 的三处语义冲突（必须由 lead 裁决）

| 位置 | 说法 |
|---|---|
| src/cli/main.cpp:289（初读时 :248-251） | F>0 → margin = -20*F（+0.5 变 −10，按 |m|/100 的 5% 粒度 = 50% **相对**） |
| src/cli/cli_spec.cpp:88-99（→ --help 与 cli-contract.json） | "+0.5 = 50%"，**相对**；范围 0..0.5 or -40..0 |
| docs/cli-protocol.md:394 | "a gap between packed items, **in layout units when F >= 0**"，**绝对** |

uvcharts_pack.cpp:459-462 的两支在库层都存在，但 CLI 只送到相对支。**结论：文档错，代码对；#17 的"现状"按代码成立。** 这也是 padding-px 必须先说清单位的根因。

---

### 1.5 并发落地后的现状（18:0x 复读，M8 在途）

M8 的实现者已经在本工作树里落地了 GLB 场景容器与新的导出器（未提交）。与 M10 直接相关的七点：

1. **去重键已经有了**：WeldKey{vertex, nx,ny,nz, u,v, material, tangentW}（src/cli/cli_gltf_export.cpp:104-131），量化精度 quantizeNormal ×1e5（:95-98）、quantizeUv ×1e6（:100-103），键含 material 与 tangentW —— 与 #18 第 2 条**字面一致**。
2. **TANGENT 已经能写出**：appendFloatAccessor(..., components=4, "VEC4", withBounds=false)（:311-313）+ attributes.set("TANGENT", …)（:368-369）；withBounds=false 是对的（GlbAccessor 的 min/max 只有 3 槽，且 VEC4 非 POSITION 不要求 min/max）。
3. **但数据契约是逐顶点**：GltfMeshOutput::tangents = const std::vector<std::array<double,4>>*，头文件注释写明 "per-vertex attributes (M9 skin, M10 tangent)"（src/cli/cli_gltf_scene.h:82-85）。而 weldMesh 在逐角循环里读的正是同一份 mesh.tangents->at(vertexIndex)（cli_gltf_export.cpp:220-223, 250-255）：
   - 键里的 tangentW 取自这份逐顶点值 → **一个顶点只能有一个 w**；
   - 一个顶点带两个 UV 帧（镜像/旋转岛）时，两个角会算成两个唯一顶点，但**两份切线完全相同**——这正是 #18 想避免的"镜像 UV 岛共享同一切线"；
   - 结论：**通道必须改成逐角**（与 faceUvs 同形），或至少在逐顶点通道上拒绝"一顶点多帧"并计数上报。这是本报告对 #18 的第 1 优先级修正。
4. **还没有人算切线**：src/ 与 include/ 下 grep computeFaceTangents / computeTangents / MikkTSpace 均为 0 命中 → 生产端是 M10 的空位。
5. **回读侧看不到切线**：readGlbMeshPolygons 只读 POSITION + AR_quads + 逐角 TEXCOORD_0（src/cli/cli_gltf_scene.h:111-115），不读 NORMAL/TANGENT。所以"报告里的数字是回读文件测的"这条既有约定（main.cpp:712 附近 collectUvStats）**无法覆盖切线**，M10 的门必须自己解析 GLB（§5.2）。
6. **旧 writeGlb 已成死代码**：main.cpp 的 GLB 分支只调 writeGltfScene（main.cpp:671），全仓对 writeGlb 的调用为 0（只剩声明 cli_internal.h:391 与定义 cli_mesh_io.cpp:802）。它一个人占着约 265 行 R8 预算，M8 迁移完成后应删除；**M10 不要往它上面加 TANGENT**。
7. **材质已能进 GLB**：meshOut.faceMaterialIds / materialNames 由 main.cpp:663-667 传入，导出器写 materials 数组并按材质分 index（cli_gltf_export.cpp:330-350）。所以 #17 的"独立贴图"缺的**不是材质通道，而是第二套 UV**——这正好把 #17 的范围收窄到 UV/atlas 一侧。

**对方案的净影响**：M10 的切线工作 = (a) geom 生产端 + 累积键；(b) 在 M8 的逐顶点通道旁增加一条**逐角**通道，并把 WeldKey 的 tangentW 改为"该角的 w"；(c) 门与夹具。**不重写 M8 的导出器**，改动限制在 GltfMeshOutput 加一个字段 + weldMesh 里 3 行取值。

## 2. 规格缺口与矛盾（可验收性问题）

- **G1 按材质后的顶层统计语义未定义。** bakeable 被 capability_gate.py:474-488 与 uv_accept.py 当单值门用；分块后全局 area>1 必然出现。**要求**：顶层 = "最差 tile"（overlapPct 取 max、area 取最差 tile、texelPerQuad 取 min），明细进 uvStats.byMaterial[]；默认路径逐字节不变。
- **G2 padding 的可满足性未给条件。** p=8@2048 时约 N ≲ 2000–3000 个 chart；N=8000 时**数学上不可能**（§3.4）。验收必须绑定 nCharts，并新增 paddingAchievedPx；不达标要**报告而非静默**。
- **G3 没有"间距"的度量。** 现有重叠只在 512² 网格判（uvcharts_internal.h:48）；8 px @2048 = 2 个格子，看不见 1 px 级渗色。必须新增解析式 paddingMinPx（chart box 对间距）。
- **G4 非方形与 mip 深度未定义。** --bake-res 是单值，但贴图可 W×H；8 px 只保护 floor(log2 8)=3 级 mip。规格要写"保护到第几级"。
- **G5 by-material 与既有开关的组合未定义。** --uv-mode vertex（uvcharts.h:237-242 明确无法打包）、--no-uv-pack、--uv-pack-items face、--material-boundaries 关闭（此时 faceMaterialIds 不进 pipeline，main.cpp:218-219）四种组合必须逐条写死（建议前三条跳过 + skipReason + warning；最后一条硬错误）。
- **G6 "每个材质槽占满 [0,1]^2" 与 GLB/OBJ 编码的关系未定义。** 分块后同一 vt 空间是"每材质各一套 tile"，消费方必须按 usemtl 拆开；GLB 的材质数组已能写（cli_gltf_export.cpp:330-350），但每个 primitive 仍共用同一套 UV。必须给出"材质→tile 索引"字段并在 docs 写清"UV 只在同材质内可比"。
- **G7 --uv-padding-px 与 --uv-margin 并存时的优先级未定义**（建议 CLI 直接拒绝）。
- **G8 #18 的类型未定**：Vector4 不在 base；加它会牵动公共别名（28→30）与 ARCHITECTURE.md 计数。
- **G9 #18 的累积键未定**：是否跨 UV 接缝共享、是否按 UV 量化分组、平局如何裁决——三条决定确定性。
- **G10 切线基与法线来源不一致的风险未写**：法线是**逐顶点面积加权**（main.cpp:577 → computeVertexNormals 在 cli_mesh_io.cpp:523-551），接缝两侧共享同一条法线；切线按 (vertex,uv) 分组后接缝两侧不同但法线相同——这是 glTF 期望行为，需在文档说明。
- **G11 validator 验收口径错**：应写"无 Error、无 Warning；Information 级 UNUSED_MESH_TANGENT 在 M8 引入 materials 前允许"。
- **G12 松弛默认值未定**：默认开启会改动所有既有 UV（uv_accept.py:149-151 字节对比、eqcheck 的 UV 汇总）。建议默认 0。
- **G13 收益承诺不可测**："typical 资产 P99 下降"缺夹具与基线；应改为三档迭代的表格（angleDistP99Deg / texelCv / maxStretch，翻转数不变），并允许"无收益 → 关闭"作为合法结论。
- **G14 契约文件的暗坑**：smoke_contract.py:83 的 REQUIRED_ROUNDS 只含 M0 + R1..R22；:131-133 对 roundCoverage 里的未知轮次**报错**。所以**不要**加 roundCoverage.M10；新 flag 用 "since": "M10" 即可。

---

## 3. 实施方案

### 3.1 文件清单与行数预算

| 动作 | 文件 | 现况→预算 | 说明 |
|---|---|---|---|
| 改 | src/core/param/uvcharts.h | 414 → ~470 | UvPackSettings、新重载、UvMaterialPackResult、collectUvStatsByMaterial；UvStats **不加字段** |
| 改 | src/core/param/uvcharts_pack.cpp | 1133 → ~1230 | 旧函数转发 + padding 分支（375 行余量） |
| 增 | src/core/param/uvcharts_pack_material.cpp | 0 → ~210 | packUvChartsByMaterial 驱动 |
| 改 | src/core/param/uvcharts_stats.cpp | 368 → ~415 | collectUvStatsByMaterial（复用 collectUvStats） |
| 增 | src/core/geom/tangentspace.h | 0 → ~95 | 值类型 + 入口 + stats |
| 增 | src/core/geom/tangentspace.cpp | 0 → ~270 | 累积 + 单位化 + w + 统计 |
| 增 | include/AutoRemesher/TangentSpace | 1 行 | R9 相对形式；别名 28→29 |
| 改 | src/core/param/uvunwrap.h | 47 → ~57 | UvRelaxOptions（默认关闭） |
| 改 | src/core/param/uvunwrap.cpp | 1162 → ~1215 | 迭代数透传 + 每 chart 接受判据 |
| 改 | src/core/pipeline/autoremesher.h | 只加 inline setter | 不受 1500 约束 |
| 改 | src/core/pipeline/autoremesher.cpp | **1481 → ≤1497** | packRemeshedUvs（:1257-1274）只加 ≤8 行；再多必须新 TU（建议把该函数迁到 autoremesher_uvpack.cpp，可回收约 20 行） |
| 增 | src/cli/cli_report_uv.cpp | 0 → ~250 | uvStatsJson 从 cli_report.cpp:441-639 迁出 + byMaterial + padding 块 |
| 改 | src/cli/cli_report.cpp | 1475 → ~1250 | **净减**（否则无空间） |
| 改 | src/cli/cli_mesh_io.cpp | 1351 → ~1400 | 仅 loadObjPolygons 增材质出参（TANGENT accessor 已由 M8 落在 cli_gltf_export.cpp:311-313） |
| 改 | src/cli/cli_gltf_scene.h / cli_gltf_export.cpp | 119 / 480 → +12 / +18 | 增加逐角切线通道（GltfMeshOutput 加 faceTangents）+ WeldKey 的 w 取该角的值；**不重写导出器** |
| 增 | src/cli/cli_tangent.cpp | 0 → ~120 | CLI 语义到 geom 调用的胶水 |
| 改 | src/cli/main.cpp | 1039 → ~1065 | 推设置、算切线、传 writeGlb |
| 改 | cli_args.cpp / cli_spec.cpp / cli_internal.h | +30 / +30 / +8 | 新 flag 与 Options |
| 改 | CMakeLists.txt:343-348 | +2 TU | **手写**（不走 gen_sources） |
| 生成 | cmake/core_sources.cmake | python tools/gen_sources.py --write | 3 个新 core TU |
| 生成 | docs/cli-help.txt、docs/cli-contract.json | python tools/gen_cli_spec.py --write | 禁止手改 |
| 改 | docs/cli-protocol.md、ARCHITECTURE.md | 手改 | 修 §1.4 矛盾 + 计数（28→29、geom 5→6 头 / 6→7 TU） |
| 增 | tools/glb_tangents.py、tools/gates/gen_tangent_fixture.py、tools/gates/gen_material_fixture.py | 0 → ~190 / ~120 / ~110 | 夹具与门 |
| 改 | tools/uv_accept.py | 203 → ~265 | 加 padding/切线列，**不改**既有判定 |

合计 C++ 约 +1050 / −260 行。

### 3.2 接口签名

**(A) 打包设置（旧签名保留为转发）**

    struct UvPackSettings {
        double margin = -1.0;        // 语义不变：<0 相对（×5%），>=0 绝对值；paddingPx>0 时忽略
        int paddingPx = 0;           // 0 = 关闭，走旧路径（必须逐字节复现）
        int bakeResX = 2048;
        int bakeResY = 2048;
        size_t maxChartFaces = 0;
        int repairAttempts = 3;
        bool splitSelfOverlap = true;
        double overlapTarget = 1.0;
    };

    struct UvPackPaddingStats {
        bool enabled = false;
        bool satisfied = false;
        double requestedPx = 0.0;
        double achievedMinPx = 0.0;   // 最终布局按 chart box 对实测的最小值
        int iterations = 0;
        double gapU = 0.0; double gapV = 0.0;       // item 单位间隙
        double borderU = 0.0; double borderV = 0.0; // 归一化边框
        size_t infeasiblePairs = 0;
    };

    UvPackResult packUvCharts(const std::vector<std::vector<size_t>>& faces,
        std::vector<std::vector<Vector2>>* faceUvs,
        std::vector<Vector2>* vertexUvs,
        const UvPackSettings& settings,
        const std::vector<int>* inputChartOfFace = nullptr,
        UvPackPaddingStats* paddingStats = nullptr);

**(B) 按材质打包（新增 TU）**

    struct UvMaterialTile {
        int materialId = -1;
        size_t tileIndex = 0;   // 0..N-1，按 materialId 升序
        size_t faces = 0;
        UvPackResult pack;
        UvPackPaddingStats padding;
    };
    struct UvMaterialPackResult {
        bool ok = false;
        std::string skipReason;  // "no face material ids" / "single material" / ...
        size_t tiles = 0;
        size_t chartCount = 0;
        double worstOverlapPct = 0.0;
        std::vector<UvMaterialTile> byMaterial;
    };

    UvMaterialPackResult packUvChartsByMaterial(
        const std::vector<std::vector<size_t>>& faces,
        std::vector<std::vector<Vector2>>* faceUvs,
        std::vector<Vector2>* vertexUvs,
        const std::vector<int>& faceMaterialIds,   // 长度必须 == faces.size()
        const UvPackSettings& settings,
        std::vector<int>* chartOfFace /* in/out，全局编号 */);

**(C) 按材质统计**

    struct UvMaterialStats {
        int materialId = -1;
        size_t tileIndex = 0;
        size_t faces = 0;
        UvStats stats;
    };
    std::vector<UvMaterialStats> collectUvStatsByMaterial(
        const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces,
        const std::vector<std::vector<Vector2>>& faceUvs,
        const std::vector<int>& faceMaterialIds,
        const std::vector<int>& faceCharts);

**(D) 切线（geom 层）**

    struct UvTangent {          // base 无 Vector4：direction + 手性，避免新增公共值类型
        Vector3 direction;      // 单位、与顶点法线正交
        double handedness = 1.0;// 严格 +1.0 或 -1.0
    };
    struct TangentSpaceStats {
        size_t triangles = 0;
        size_t degenerateUvTriangles = 0;
        size_t degenerate3dTriangles = 0;
        size_t fallbackGroups = 0;
        size_t zeroBitangentGroups = 0;
        double wMinusShare = 0.0;
        double maxNormalDotResidual = 0.0;
        double bitangentResidualP99Deg = 0.0;
    };

    bool computeFaceTangents(const std::vector<Vector3>& positions,
        const std::vector<Vector3>& normals,
        const std::vector<std::vector<size_t>>& faces,
        const std::vector<std::vector<Vector2>>& faceUvs,
        std::vector<std::vector<UvTangent>>* faceTangents,
        TangentSpaceStats* stats = nullptr);

**(E) GLB 写出（按 M8 已落地的契约调整）**

    // src/cli/cli_gltf_scene.h：在 GltfMeshOutput 里增加一条逐角通道（与 faceUvs 同形）
    const std::vector<std::vector<std::array<double, 4>>>* faceTangents = nullptr;

    // src/cli/cli_gltf_export.cpp 的 weldMesh：逐角循环里改为
    //   const std::array<double,4>& tangent = mesh.faceTangents->at(faceIndex)[corner];
    //   key.tangentW = tangent[3] < 0.0 ? -1 : 1;
    // 逐顶点 tangents 保留（用于回读 M8 导入的带 TANGENT 的 GLB），二者互斥：
    //   两者同时给 → 报错（契约歧义）；都没有 → 不写 TANGENT。
    // 旧的 writeGlb（cli_mesh_io.cpp:802，5 TU 路径）保持原样。

**(F) 松弛（uvunwrap）**

    struct UvRelaxOptions {
        int iterations = 0;         // 0 = 关闭（默认，保证既有输出不变）
        double maxAngleGain = 0.01; // 接受阈值：角度误差至少改善 1%，否则保留原解
        bool allowFlip = false;     // 恒 false：防翻转是硬约束
    };
    bool unwrapAppearanceUvs(..., const UvRelaxOptions* relax = nullptr);

### 3.3 数据结构要点

- **不新增 Chart 类型**。chart 仍是 std::vector<int> chartOfFace（uvcharts_pack.cpp:182）；按材质只增加"哪些面属于哪个 tile"的划分，由新 TU 在调用前切片。
- UvStats **保持原样**：按材质明细放在 UvMaterialStats，避免动 8 个既有 gate 读的字段语义。
- UvPackResult 增加 padding（UvPackPaddingStats）与 tiles，其余不动。

### 3.4 算法步骤（含公式）

**(A) padding-px → 归一化间距（精确换算）**

记号：目标贴图 W×H px；p = paddingPx；图箱在 item 单位下为 w_i,h_i；extent = max(usedW,usedH)；s 为归一化缩放。

1. 归一化边框：b_u = p / W，b_v = p / H（图箱到 tile 边的距离，最终布局恒等于 b）。
2. item 间隙：g_u = p / (s·W)，g_v = p / (s·H)（令 g·s 在归一化空间恰为 p px）。
3. shelf 放置改为 cursorX += w_i + g_u；shelfHeight = max(h_i + g_v)（uvcharts_pack.cpp:469-491 的 packInto 改 4 行）。
4. 归一化：s' = min((1-2b_u)/usedW, (1-2b_v)/usedH)；uv' = (b_u + localU·s', b_v + localV·s')。
   （W=H 且 b_u=b_v 时退化为现有 scale=(1-2g)/extent 的**同形**目标"最小外接方"，宽度搜索可原样复用。）
5. **定点迭代 3 次**：s ← 1/extent(0) → 求 (g_u,g_v) → 重打包 → s ← s'；|Δs|/s < 1e-3 提前收敛；取仍满足 g·s ≥ p 的最大 s 那一版。
6. 实测：achievedMinPx = min over chart pairs (Δu·W, Δv·H)，按最终 box 解析求（G3）。
7. **可满足性上界**：Σ (w_i·s + 2b_u)(h_i·s + 2b_v) ≤ (1-2b_u)(1-2b_v)；等大岛近似 N·(L+2p)² ≤ W·H。
   例：W=H=2048、p=8、N=2000 → L ≤ 29.7 px；N=8000 → L ≤ 6.5 px（要求 8 px 间距即不可能）。所以 --uv-padding-px 8 --bake-res 2048 只在 chart 数约 ≤2000–3000 时可达；CLI 必须允许"达不到 → paddingSatisfied=false + uv_padding_short warning"，而不是失败或静默。

**为什么不能沿用现有 gap**（回答"与 uvMargin 负值语义的兼容"）：现有 gap 既进 item 单位（:477-478）又进归一化边框（:545-547, :562-563）。默认 -1（5% 相对）时 gap = 0.05·avgItem：边框 = gap（归一化），图箱间隙 = gap·s（归一化）。按 8 px@2048 = 0.0039 归一化反解，需要 gap = 0.0039/s；而 s 又依赖 gap，且 N 个大 chart 时 g 会把 usedW 撑爆导致 s 崩塌（同上不等式）→ 名义 8 px、实测远小于 8 px。结论：**必须拆 b 与 g**。兼容策略：paddingPx == 0 **完全走旧分支**（不改 :459-462 / :545-547 / :562-563 任何一行），保证 uv_accept.py:149-151 的字节级对比与 eqcheck 不变。

**mip 说明**：p px 只保护 floor(log2 p) 级 mip（8 → 3 级）；保护到 1×1 需 p = 2^k。文档要写清目标 mip 深度。

**"chart 内部边距"**：图箱是刚体，chart 内部无需额外 padding；需要的是 (a) tile 边框 b、(b) 图箱间隙 g。若 M11 拼 texture array（每 tile 独立），各自贡献 b；若拼单张 atlas（不建议），相邻 tile 各出 b 合成 2b，此时 b 可减半。

**(B) 按材质独立打包**

1. 校验 faceMaterialIds.size() == faces.size()，否则 skipReason="no face material ids" 返回（CLI 出 warning uv_pack_by_material_skipped）。
2. 收集**升序** material id（std::sort + unique，与 uvcharts_stats.cpp:76-80 一致）；-1（无材质）**并入"未分组"tile**并置 materialId=-1（否则那些面没有 UV）。
3. 每组建局部数组（faces/faceUvs/vertexUvs 视图 + localChartOfFace），调 packUvCharts(..., settings, &localChart)；UV 写回全局对应面。
4. 全局编号：globalChart = chartBase + localChart[face]；chartBase += result.chartCount。
5. 聚合：tiles、chartCount 求和、worstOverlapPct = max、ok = 所有 tile 的 ok；各 tile 的 skipReason 进 byMaterial[i].pack.skipReason。
6. 确定性：组按 materialId 升序、组内面按全局序号升序、每组 pack 自身已确定（uvcharts_pack.cpp:243-244 注释 + :447-453 排序平局）；**不引入 TBB**。

**(C) 切线空间（MikkTSpace 简化版）**

输入 positions[n]、normals[n]（长度不等 → 拒绝）、faces、faceUvs（每面角数相等）。输出与 faceUvs 同形的 UvTangent。

1. 逐面 fan 三角化 (0,k,k+1)，与导出器完全一致（cli_mesh_io.cpp:909-917 的旧路径；cli_gltf_export.cpp 的 weldMesh 用同一顺序）。
2. 逐三角形：e1=p1-p0, e2=p2-p0；duv1=uv1-uv0, duv2=uv2-uv0；det = duv1.x*duv2.y - duv2.x*duv1.y。
   - |det| ≤ 1e-20（退化 UV）→ 计数跳过；
   - T_face = (e1*duv2.y - e2*duv1.y)/det；B_face = (e2*duv1.x - e1*duv2.x)/det；
   - 权重 w_tri = 0.5*|det|（UV 面积；MikkTSpace 同样按 UV 面积加权）。
3. **累积键** key = (vertexIndex, quantize(u), quantize(v))，quantize(x)=llround(x*1048576.0)（2^20；@4096 仍远小于 1 texel）。用 std::map 或"排序后的 vector"，**禁止 unordered_map 的迭代顺序参与浮点累加**（否则破坏 --threads 1 与多线程一致性）。
4. 每组收尾：t = sumT - n*dot(n,sumT)（Gram-Schmidt）；|t| 过小 → 确定性兜底（取 n 绝对值最小的分量轴构造正交基，平局按 x<y<z）；t /= |t|；w = dot(cross(n,t), sumB) < 0 ? -1 : +1（**等于 0 取 +1** 并计 zeroBitangentGroups，把平局裁决写死）。
5. 写回该 key 覆盖的每个角（同 key 同帧 → 共享边连续；跨 UV 接缝不同 key → 切线可不同，符合 MikkTSpace）。
6. 统计：maxNormalDotResidual（应 ≈0）、bitangentResidualP99Deg（UV 梯度重建 B 与 w*cross(n,t) 的夹角 p99）、wMinusShare、退化计数。
7. 线程/确定性：单线程 O(corners)；若并行，先写 (key, triIndex, contribution) 数组 → std::sort → 按 key 顺序归约（平局由 triIndex 定）。

**关于 w 是否进"焊接键"（M8 已落地，需修正取值）**：键已存在（cli_gltf_export.cpp:104-131，含 material 与 tangentW）。**顺序约束**：先算逐角切线（得到每角的 w）→ 再去重 → 再写索引；反过来无法把 w 放进键。当前实现从**逐顶点** tangents 取 w，等于把"一顶点多帧"折叠成一个 w，必须改为从该角的 faceTangents 取（§1.5 第 3 点）。分组键 (vertex,uv) 用于跨面平均，去重键 (vertex,uv,w,material) 用于合并重复角点——前者是生产端，后者是导出端，两处用同一量化精度（建议统一 ×1e6，与 M8 的 quantizeUv 一致）。

**(D) 松弛的最小实现**

1. 旋钮 --uv-relax-iterations N（默认 0；0 时不进入任何新代码，保证既有输出逐字节不变）。
2. 透传：unwrapAppearanceUvs → flattenChart → solveLscmAndArap → runGuardedArap(vCount, pinA, tris, meanTriArea, N, &uvs)（uvunwrap.cpp:800 的 4 与 :877/:883 的 8 改为 std::max(N, 默认值)）。
3. 防翻转：沿用 :612-629 的 8 次回溯线搜索（countFlippedTriangles == 0 才接受）；allowFlip 恒 false。
4. 每 chart 接受判据（便宜、无需 512² 栅格）：angleScore = mean over corners |θ3d − θuv|（度）；接受 iff flipped==0 且 |uvArea/3dArea − 1| ≤ 0.05（重归一化后）且 angleScore_new ≤ (1 − maxAngleGain)·angleScore_old；否则**回滚**（纯 per-chart，无跨 chart 状态）。
5. 确定性：flattenChart 已在 tbb::parallel_for 里按下标写 perChartFaceUvs[ci]（uvunwrap.cpp:1099-1102）；chart 内顶点编号由 localToGlobal 首次出现顺序决定（:918-928）。
6. 可测收益：angleDistP99Deg 是逐角 P99（uvcharts_stats.cpp:335），ARAP 是面积能量，预期改善有限。必须跑 0/8/32 三档；若无显著改善或 texelCv 变差，**结论就是保持 0 并关闭该子项**（合法交付）。

### 3.5 线程与确定性总则

- packUvCharts 现状全单线程：**M10 不引入 TBB**。若将来并行，只能"按下标写 + 平局用 chart id"（与 :447-453 同一规则）。
- 新增 geom 切线：单线程；并行版必须"先物化贡献、排序、再顺序归约"。
- 所有新浮点累加不得依赖容器迭代顺序；新字段必须在 --threads 1 与 --threads N 下逐位一致（GLB 字节比较验证，§5.3）。

---

## 4. 依赖、冲突与顺序

**对外依赖**

| 里程碑 | 关系 | 具体 |
|---|---|---|
| M8（GLB 场景/材质/Primitive，#13/#14） | **部分已落地，但契约要改** | 工作树已有 cli_gltf_scene.{h,cpp} + cli_gltf_export.cpp：materials 数组可写（:330-350）、按材质分 primitive、WeldKey 含 tangentW（:104-131）；**缺的是切线生产端，且切线通道是逐顶点（§1.5）**，M10 需把它改成逐角。另：旧 writeGlb（cli_mesh_io.cpp:802）已无调用者，是 M8 迁移中的死代码，**不要**在它上面加 TANGENT。 |
| M9（蒙皮，#15/#16） | 冲突点 | JOINTS_0/WEIGHTS_0 校验顶点数一致（cli_mesh_io.cpp:1212）；TANGENT 不改变顶点数（仍每角展开）→ 无冲突；但若 M9 合并顶点，切线键必须同一处改 |
| M11（烘焙，#19/#20） | **硬后继** | 烘焙器必须用同一套切线基，并按 tile 索引取图；M10 要输出 byMaterial[].tileIndex，且 docs 写清"UV 只在同材质内可比" |
| M12（契约/GUI，#21/#22） | 下游 | 新 flag 进 cli-contract.json（生成）+ GUI 参数面；GUI 读 uvStats 需处理 byMaterial[] |

**与既有门禁的冲突（必须逐条处理）**

1. **R8 空间**：cli_report.cpp 1475、autoremesher.cpp 1481、cli_mesh_io.cpp 1351 → 必须新建 TU；autoremesher.cpp 最多 19 行净增（建议把 packRemeshedUvs 整体迁出）。
2. **R10**：3 个新 core .cpp 走 python tools/gen_sources.py；2 个新 CLI .cpp 手改 CMakeLists.txt:343-348。
3. **uv_accept.py:149-151 字节级对比**：padding 关闭 / 松弛默认 0 时必须逐字节不变。
4. **eqcheck.py:159-183**：新增 JSON 字段在**非 strict** 下是 "~xx added (tolerated)"，通过；--strict 会红 → lead 决定是否重录 tools/eqcheck_baseline.json。
5. **capability_gate.py:474-488** 的 area ∈ (0,1]：by-material 顶层必须给"最差 tile"，否则该门在开启新模式时必红。
6. **smoke_contract.py:131-133**：不要加 roundCoverage.M10（会报 unknown round）；json.uvStats 必须补新字段名。
7. **check_boundaries 当前已红**（并发写入的 src/cli/cli_json.cpp）。lead 串行验收时要先区分这条与 M10 改动。

**建议顺序（每步独立可验收）**

1. **P0-padding（不动 schema）**：UvPackSettings + 拆 b/g + 定点迭代 + paddingMinPx + --uv-padding-px/--bake-res + uv_accept 加列。默认关闭，旧输出逐字节不变。
2. **P0-tangent 导出**：geom tangentspace + writeGlb TANGENT + tools/glb_tangents.py + 负例注入门。与 M8 解耦（无 materials 时允许 Information 级）。
3. **P1-by-material**：packUvChartsByMaterial + collectUvStatsByMaterial + uvStats.byMaterial[] + uv_accept 分块列。**必须先定 G1/G5/G6**。
4. **P2-relax**：开关 + 接受判据 + 实测表格；无收益则保持关闭并在 issue 留证据。

---

## 5. 测试与门禁

### 5.1 glTF Validator 能否离线？

- **可以，但不建议进 CI**：官方 gltf-validator 的 JS/WASM 包公开（本机实测 npm view gltf-validator version → 2.0.0-dev.3.10，网络可用），装好后**运行时不需网络**。
- **不能直接进门禁**：tools/gates/run.py:203-243 的 requirement_problem 只认 python/binary/asset/numpy/cmake/tbb-static-lib/bash/go/clang-format，没有 node；ARCHITECTURE.md:574 把 "metrics 需 numpy" 记为全仓唯一第三方依赖。引入 node 等于改治理口径（M12 议题）。
- **推荐替代（CI 门）**：新增 tools/glb_tangents.py，覆盖官方规则 + 官方**不查**的那条：
  - accessor type=="VEC4"、componentType==5126、count==POSITION.count（对应 MESH_PRIMITIVE_ATTRIBUTES_ACCESSOR_INVALID_FORMAT）；
  - 有 TANGENT 必须有 NORMAL（MESH_PRIMITIVE_TANGENT_WITHOUT_NORMAL）；
  - |t.xyz| == 1 ± 1e-5（ACCESSOR_VECTOR3_NON_UNIT）；
  - **官方不查的**：w ∈ {−1.0, +1.0} 精确；
  - t·n ≤ 1e-6；bitangentResidual = angle(w·cross(n,t), B_uv) 的 p99 ≤ 5°；
  - 共享边一致性：同一 UV 岛内相邻三角形在公共顶点上的 (t,w) 一致；
  - padding：min chart-box 间距 × min(W,H) ≥ p（新增量，官方不覆盖）。
- **一次性人工验收（不入 CI）**：lead 在有网机器上跑官方 validator，报告 JSON 存 audit/evidence/。判定：**无 Error、无 Warning**；UNUSED_MESH_TANGENT（Information）在 M8 引入 materials 前允许；MESH_PRIMITIVE_GENERATED_TANGENT_SPACE 不应出现。

### 5.2 夹具构造（仓库确实没有任何 .glb 夹具）

可复用生成器：tools/gates/gen_glb_fixture.py（用 tools/smoke_cli.py:write_sphere 造球 → CLI --output-format both → tools/glb_quads.py 断言）。M10 沿用同一模式：

| 夹具 | 构造 | 用途 |
|---|---|---|
| F1 球（无材质） | python tools/gates/gen_tangent_fixture.py --exe … --target-quads 2000 --output-format both | 切线结构/单位/正交/w/残差；padding 在约 N 个 chart 下是否可达 |
| F2 多材质 | 新 tools/gates/gen_material_fixture.py：读 write_sphere 的 OBJ，按 x 符号把面切成 2–3 组并写 usemtl mat0/mat1/mat2（面序号升序） | --material-boundaries --uv-pack-by-material；每 tile 的 area/overlap/texelPerQuad |
| F3 负例（门有牙） | tools/glb_tangents.py --mutate flip-w in.glb out.glb（w 全部取反）/ --mutate scale-tangents | 门**必须**失败；沿用仓内负例模式（tools/gates/manifest.json 的 negative 字段，.agents/gate_negative.sh） |
| F4 退化 UV | F1 副本，把某些面的 TEXCOORD_0 改成共线（--mutate degenerate-uv） | 退化兜底后仍 |t|=1、w∈{±1}，且不产 NaN |
| F5 松弛对照 | F1 上跑 --uv-relax-iterations 0/8/32 | angleDistP99Deg / texelCv / 翻转数三列表 |

**关键点**：镜像 UV 岛（w=−1）在本管线**不会自然出现**——打包器只做 90° 旋转（det=+1，uvcharts_pack.cpp:556-561），解算器把每 chart 定向成 CCW（uvunwrap.cpp:791-800）。所以 w 的负半轴只能靠 F3 **人工注入**证明门有牙，不能靠"找个镜像资产"。这一点必须写进 issue，否则验收会写成永远无法自然触发的场景。

**回读限制**：readGlbMeshPolygons 只读 POSITION / AR_quads / TEXCOORD_0（src/cli/cli_gltf_scene.h:111-115），**不读 NORMAL 与 TANGENT**，所以报告里"文件测得"的约定覆盖不到切线。tools/glb_tangents.py 必须自己解 GLB 的 accessors（可复用 tools/glb_quads.py 的 read_glb/accessor 读取骨架，注意它只处理 UNSIGNED_INT/SCALAR，FLOAT/VEC4 需另写一个 accessor 读取器）。

### 5.3 精确命令（lead 串行执行）

    # 0) 先记录当前树状态，区分并发写入
    git status --short
    python tools/check_boundaries.py            # 当前会红在 src/cli/cli_json.cpp（R10 ghost），与 M10 无关
    python tools/gen_sources.py --check

    # 1) 构建（lead）
    cmake -S . -B build/cli -DCMAKE_BUILD_TYPE=Release
    cmake --build build/cli --config Release --parallel
    # -> build/cli/dist/autoremesher.exe

    # 2) 治理门
    python tools/check_boundaries.py
    python tools/gen_sources.py --check
    python tools/gen_cli_spec.py --check
    python tools/check_docs.py --bin build/cli/dist/autoremesher.exe
    python tools/smoke_contract.py build/cli/dist/autoremesher.exe --check-help docs/cli-help.txt
    python tools/smoke_cli.py build/cli/dist/autoremesher.exe

    # 3) GLB / 切线
    python tools/gates/gen_glb_fixture.py --exe build/cli/dist/autoremesher.exe
    python tools/gates/gen_tangent_fixture.py --exe build/cli/dist/autoremesher.exe --target-quads 2000
    python tools/glb_tangents.py build/gates-tmp/tangent/sphere.glb --res 2048 --padding 8
    python tools/glb_tangents.py build/gates-tmp/tangent/sphere_flipw.glb --expect-fail   # 必须非 0

    # 4) UV 契约（既有）
    python tools/uv_accept.py --binary build/cli/dist/autoremesher.exe --asset rp=<rp.obj> --asset shoe=<shoe.obj> --target-quads 20000 --out build/r19
    python tools/check_v16_contract.py --binary build/cli/dist/autoremesher.exe --asset <asset.obj> --target 20000
    python tools/capability_gate.py <exe> …    # R9 段见 :455-488

    # 5) 等价性（新增字段：非 strict 容忍，strict 会红）
    python tools/eqcheck.py --check
    python tools/eqcheck.py --check --strict     # 预期红，除非重录 baseline

    # 6) 确定性（UV 与切线都必须逐位一致）
    build/cli/dist/autoremesher.exe -i <asset.obj> -o /tmp/t1.obj --target-quads 2000 --threads 1 --output-format both --quiet
    build/cli/dist/autoremesher.exe -i <asset.obj> -o /tmp/t4.obj --target-quads 2000 --threads 4 --output-format both --quiet
    cmp /tmp/t1.glb /tmp/t4.glb && echo "glb identical"

（--threads 的拼写以 cli_spec.cpp 为准；ARCHITECTURE.md:678 记录同 sha 的 thr1/2/4/8 复现口径。）

### 5.4 新门注册（可选，M12 决定）

若把 glb_tangents 登记成门：tools/gates/manifest.json 增一条（id: glb-tangents、cmd: [python, tools/gates/gen_tangent_fixture.py, --exe, {bin}]、requires: [python, binary]、ci: true、ci_runner: python、protects: [FR-5, FR-8]），并确保 .github/workflows/gates.yml 由 run.py 选中（--check-coverage 会验）。**不需要新的 requirement token**。

---

## 6. 风险清单（概率×影响降序）

| # | 风险 | 概率 | 影响 | 缓解 |
|---|---|---|---|---|
| R1 | by-material 顶层统计语义未定就开写 → capability_gate R9 / uv_accept 把合法输出判红、返工 | 高 | 高 | 先定 G1：顶层=最差 tile，明细进 byMaterial[]；默认路径逐字节不变 |
| R2 | padding 沿用现有 gap 双单位 → 名义 8 px、实测远小于 8 px，验收假通过 | 高 | 高 | 拆 b/g + 定点迭代 + paddingAchievedPx；验收绑定 chart 数 |
| R3 | padding 在 N≈数千 chart 时**数学不可达**，被当 bug 反复修 | 高 | 中 | 文档写不等式与 paddingSatisfied/infeasible；验收用小 chart 数配置 |
| R4 | cli_report.cpp(1475)/autoremesher.cpp(1481) 无余量，改动直接触发 R8 | 高 | 中 | 先搬迁 uvStatsJson / packRemeshedUvs 到新 TU |
| R5 | 切线按角独立计算（不做 (vertex,uv) 累积）→ 平滑面面片化明暗 | 中 | 高 | 强制累积键 + bitangentResidualP99Deg + 共享边一致性门 |
| R6 | 浮点累加顺序依赖容器 → --threads 1 与多线程不一致 | 中 | 高 | std::map / 排序后归约；GLB 字节比较作为门 |
| R7 | 松弛默认开启，改动既有 UV → uv_accept 字节对比与 eqcheck 全红 | 中 | 中 | 默认 0；收益不显著就保持关闭 |
| R8 | w 的负半轴在本管线不可自然触发，验收写成空语句 | 中 | 中 | 负例注入（--mutate flip-w）；文档写清"镜像岛由 M8/M11 引入" |
| R9 | OBJ 输入 / 无材质时 GLB 不写 materials → validator 只给 UNUSED_MESH_TANGENT（Information），被误读为"没通过" | 中 | 低 | 验收按严重级写死；M8 落地后升级为 Warning 级门 |
| R10 | 新 flag 的 since/roundCoverage 处理不当 → smoke_contract 报 unknown round M10 | 中 | 低 | 只写 since:"M10"，**不加** roundCoverage.M10 |
| R11 | 并发写入（src/cli/cli_json.cpp）与本分支改动混在同一份 git status / 门输出 | 高 | 低 | lead 串行验收前先 git status 划分；M10 不动该文件 |
| R12 | --uv-pack-by-material 与 --uv-mode vertex / --no-uv-pack / 无材质 组合未拦截 | 中 | 低 | G5 四条写死并加 CLI 校验 + warning |
| R13 | 切线通道沿用 M8 的**逐顶点**契约 → 一顶点两帧时两岛共用切线，法线贴图在接缝处反向（正是 #18 要修的缺陷） | 高 | 高 | 增逐角通道 faceTangents；w 取该角的值；逐顶点通道只用于回读带 TANGENT 的 GLB；新增"一顶点多帧"计数并在 >0 时 warning |
| R14 | 旧 writeGlb（cli_mesh_io.cpp:802，约 265 行）是死代码，仍占 R8 预算且在 review 时被误认为导出主路径 | 中 | 低 | 由 M8 迁移完成后删除；在此之前所有 TANGENT/padding 改动只落在 writeGltfScene 路径 |

---

## 7. 非目标 / 不做清单

1. **不改** UvStats 既有字段语义、UvSeamBudgetPer1kFaces=800、UvCoverGridSize=512（uvcharts.h:42、uvcharts_internal.h:48）——它们是 8 个既有 gate 的读面。
2. **不改** packUvCharts 旧签名（UvCharts 公共头兼容）；新能力走新重载 + UvPackSettings。
3. **不改** writeObj 的 vt 索引策略（vertex 模式下 vt index = vertex index，cli_mesh_io.cpp:682-700）；分块只改数值，不改编码。
4. **不改** GLB 的 AR_quads extras 与三角化方式（cli_mesh_io.cpp:750-759, 834-838）。
5. **不引入** Vector4 到 base（用 geom 的 UvTangent）；若 lead 要求 glTF 习惯的 Vector4，需另批 28→30 别名与文档计数。
6. **不引入** node/npm 依赖到 CI 门（validator 只做一次性人工验收；run.py 的 requirement token 不动）。
7. **不做** SLIM 完整实现、不做全局重参数化、不改 LSCM/ARAP 的能量与权重；只做"迭代数 + 接受判据"。
8. **不做** 贴图烘焙、不做材质/纹理写入 GLB（M11）、不做 primitive 拆分（M8）、不做顶点去重（M8/M9）。
9. **不改** GUI（M12），不改 docs/ 里被 .gitignore 忽略的其它文档（只改 cli-protocol.md 与 ARCHITECTURE.md 两处已跟踪文件）。
10. **不重录** tools/eqcheck_baseline.json（是否重录由 lead 决定；非 strict 可容忍新增字段）。

---

### 附：本次审查用到的只读命令

    python tools/check_boundaries.py      # 82 文件 / R10 ghost: src/cli/cli_json.cpp（并发写入，与本审查无关）
    python tools/gen_sources.py --check   # up to date: 36 sources
    git log --oneline -1                  # e825b58
