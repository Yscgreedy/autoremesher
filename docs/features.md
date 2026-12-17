# AutoRemesher 已实现功能全景说明

本文档面向开发者与资产管线接入方，系统介绍 `AutoRemesher` 当前主干已落地并受 CI/门禁保护的全部核心能力、CLI 参数、核心模块接口与工程约束。

---

## 1. 功能矩阵总览

| 模块 | 核心能力 | 状态 | 代表性 CLI 参数 | 关键源码与符号 |
|---|---|---|---|---|
| 重拓扑核心管线 | 4-RoSy 交叉场、MIQ 覆盖参数化、QEx/Legacy 提取与预算环控制 | 已实现 | `--target-quads`, `--preset`, `--auto-select` | `FrameField`, `QuadParameterizer`, `QExResult`, `QuadExtractor`, `CandidateSelector`, `BudgetCalibration` |
| 低面升采样光滑 | 折痕感知 Loop / 法线驱动 Phong Tessellation 细分，在等距化前平滑低面输入并校验拓扑健壮性 | 已实现 | `--upsample-smooth`, `--upsample-levels`, `--upsample-mode` | `MeshSubdivision`, `src/core/geom/subdivision.cpp` |
| SubD 极限曲面拟合 | 逆向 Catmull-Clark：按极限位置公式反解控制笼，使 DCC 一级细分贴合高模；折痕与开放边界固定 | 已实现 | `--subd-limit-fit`, `--no-subd-limit-fit` | `fitSubdLimitSurface`, `subdLimitPosition`, `subdivideCatmullClarkOnce`, `collectSubdCreaseEdges`, `src/core/geom/subdlimit.cpp` |
| 碰撞代理导出 | 每连通岛一个极低面碰撞体（凸包生长 / meshoptimizer 简化 + 外扩），水密且包裹输入，`UCX_` 侧车 | 已实现 | `--export-collision`, `--collision-target-faces` | `buildConvexHull`, `buildCollisionProxies`, `writeCollisionSidecar`, `countPointsOutside`, `src/cli/cli_collision.cpp` |
| glTF/GLB 资产保真 | 原地修补节点/骨架/动画/材质，`AR_quads` 四边面保存，BIN 压缩与 meshopt 重排 | 已实现 | `--output-format`, `--min-remesh-faces` | `loadGlbScene`, `writeGltfScene`, `src/core/pipeline/autoremesher_skin.cpp` |
| glTF 导入侧位置焊接（#190） | 按 bbox 对角线比例焊接导出器为 UV/法线/材质缝拆开的重复顶点，逐顶点通道（法线/COLOR_0/TEXCOORD_1/蒙皮/形变/_ 属性）随之重建，per-corner UV 保留为缝 | 已实现 | `--weld-input-tolerance` | `weldSceneVertices`, `src/cli/cli_mesh_weld.cpp`, `result.preprocess.weld` |
| 可选拓扑清洗与微裂缝缝合（#190 Stage 1 item 2） | 边界顶点按 bbox 对角线比例缝合并丢弃塌陷三角形；`>2` 面共享边先删重复面、再删多余鳍面（保正反向面积最大的一对），使脏三角网格回到边流形 | 已实现 | `--stitch-cracks-tolerance`, `--repair-non-manifold` | `PreprocessCleanupOptions`, `MeshSeparator::cleanupTriangles`, `meshcleanup::stitchBoundaryCracks`, `meshcleanup::repairNonManifoldEdges`, `src/core/geom/meshcleanup.cpp`, `preprocessJson` |
| 可选高亏格噪声削减（#190 Stage 1 item 3） | 体素闭运算定位窄通道 + 在网格上精确切除环带并封盖：`diff = closing(solid) \ solid` 的每个连通块就是被封闭的一条通道，绕该块的环带面片若满足 `chi=0 / 单连通 / 两条边界环` 则删除并以质心扇形封盖，每处恰好 −1 亏格（χ +2）；壳数上升时整趟回滚 | 已实现 | `--simplify-genus`, `--genus-voxel-scale`, `--genus-seal-radius` | `TunnelPlugOptions`, `TunnelPlugStats`, `plugTunnels`, `src/core/geom/meshtunnelplug.cpp`, `preprocess.genus` |
| 蒙皮与顶点属性迁移 | 法线+材质双门控防薄片串扰、分叉/末端骨骼主轴估算、`COLOR_0` 与形变目标迁移 | 已实现 | `--skin-map`, `--no-transfer-skin`, `--export-skin` | `SkinTransfer`, `populateGltfBoneDirections`, `buildMirrorJointPairs`, `transferGltfVertexAttributes`, `VertexSourceHit` |
| 扩展属性保真（#105） | Top-8 蒙皮写出 `JOINTS_1`/`WEIGHTS_1`、`TEXCOORD_1` 迁移、形变目标 `NORMAL`/`TANGENT` 增量、`_` 前缀自定义属性透传 | 已实现 | `--max-bone-influences`, `--transfer-texcoord1`, `--no-transfer-texcoord1` | `maxInfluences`, `vertexJoints2`, `GltfCustomAttribute`, `tangentDeltas`, `extended_attributes_check` |
| 语义与运动引导拓扑 | 意图引导场、闭合加厚布料等效边缘、裁片结构缝分离、材质槽/节点覆盖 `--intent-map` | 已实现 | `--intent`, `--intent-map`, `--material-boundaries`, `--density-map` | `MotionGuidance`, `UsageIntent`, `usedProxyBoundary`, `structuralSeamCorners`, `faceCurvatureAnchorScale` |
| 对称重网格化 | 5 种对称模式（含前置半模裁剪镜像 `pre-mirror` 与软拉齐 `soft-snap`）及多 Mesh 节点过滤 | 已实现 | `--symmetry`, `--symmetry-mode`, `--symmetry-min-match` | `clipTrianglesToHalf`, `softSnapSymmetry`, `snapHalfBoundaryToPlane`, `mirrorHalf` |
| UV 与 PBR 贴图烘焙 | 按 chart/face/材质打包、自交切分修复、切线空间与 ORM/Height/ID 多通道烘焙 | 已实现 | `--bake-textures`, `--bake-normal`, `--bake-orm`, `--bake-height`, `--bake-id` | `TextureBaker`, `BakeBudget`, `TangentSpace`, `src/cli/cli_bake_extra.cpp` |
| 多级 LOD 与跨档复用 | 单 Mesh 与多 Mesh 骨骼 GLB `--lods`、分档重烘焙 `--lod-bake` 与跨档预处理复用 | 已实现 | `--lods`, `--lod-bake`, `--bake-res` | `writeGltfLods`, `runMultiMesh`, `SharedPreprocessContext`, `SkinTransferIndex` |
| 质量诊断热力图 | 逐顶点几何偏差 / UV 拉伸 / 奇点 valence 三图层热力图，写 COLOR_0 侧车 glTF + 逐顶点 JSON，Go 预览可切换图层并显示 p50/p95/max 刻度 | 已实现 | `--export-diagnostic`, `--diagnostic-palette` | `buildDiagnosticHeatmap`, `measureDeviationPerPoint`, `src/core/geom/diagnosticheatmap.cpp`, `src/cli/cli_diagnostic.cpp` |
| 契约、协议与 GUI | 分级帮助 `--help`/`--help-all`、JSON-lines 协议、`--check-only` 预检、Go Web GUI 与门禁 | 已实现 | `--json`, `--check-only`, `--help-all`, `--report` | `cli_spec.cpp`, `cli_configure.cpp`, `cli_report.cpp`, `gui/cmd/autoremesher-gui`, `tools/gates/run.py` |

---

## 2. 四边面重拓扑核心管线与预算控制

### 2.1 主管线阶段
1. **输入拓扑分析与清理**：`AutoRemesher::analyzeInput()` 统计开放边界环/边、非流形边、连通壳体数与退化面；`--clean-degenerate`（默认开启）清理零长边与重复/退化面。
2. **岛拆分与等距重采样**：`MeshSeparator::splitToIslands()` 按连通分量拆分；各岛经 `AutoRemesher::resample()`（含稠密输入预抽稀 `decimateIfTooDense` 与基于曲率/外部密度的 `IsotropicRemesher`）得到均匀三角网格。
3. **交叉场与奇点简化**：`FrameField::create()` 求解带锐边锁定（`--sharp-edge`）与运动引导的 4-RoSy 交叉场；`SingularitySimplifier` 配对抵消邻近奇点并将残留极点驱离高惩罚区。
4. **覆盖参数化与四边提取**：`QuadParameterizer` 通过全局混合整数求解生成带预算标定（`BudgetCalibration`）的无缝参数化；`qexextractor.cpp`（或传统 `QuadExtractor`）提取四边面。
5. **后处理收尾**：包括分级孔洞封堵（`--graded-holes` / `--projected-caps` / `--seal-closed-holes`）、长宽比限制（`--max-aspect`）、补丁保留/焊接（`--keep-island-fraction` / `--weld-patches`）与切向去扭曲（`--twist-relax` / `--twist-relax-strength`）。

### 2.2 glTF 导入侧位置焊接（#190）

导出器按角点切分顶点：两个角点只要 UV、法线或材质槽不同，就会写成两个顶点。PolyHaven 的 1k 雕塑分裂比落在 `1.12x–2.41x`，于是一个闭合雕塑导入后变成 24–158 个开放碎岛，管线永远走不到"闭合输入"路径，补洞反而把缝放大成上千条边界边。

**做法（`src/cli/cli_mesh_weld.cpp`）**
- 容差按 AABB 对角线比例给出（`--weld-input-tolerance F`，默认 `0` = 不焊），而不是绝对距离：绝对 `1e-5` 在毫米级模型上会把整张面焊成一个点。上限 `0.5` 直接拒绝，因为再粗就是把模型焊成一点。
- 网格哈希（cell = 容差，`floor` 取整保证负坐标对称）+ 26 邻域搜索 + 精确距离判定，避免"同一格才算重合"漏掉跨格边界的点对。顶点按索引顺序访问、簇首为代表，焊接结果对输入顺序是纯函数，可复现。
- 逐顶点通道按合并后的索引重建：`NORMAL`、`COLOR_0`、`TEXCOORD_1`、`JOINTS_*/WEIGHTS_*`（两套）、形变目标的 `POSITION`/`NORMAL`/`TANGENT` 增量、`_` 前缀自定义属性。per-corner UV 按角点索引，不受焊接影响，UV 缝因此仍是缝。
- 折叠成零面积的三角形直接丢弃，并按同样顺序重映射 `faceMaterialIds` 与 per-corner UV 面表；`result.preprocess.weld` 汇报前后顶点数、合并数、丢弃面数与实际容差。

**实测（`build/local-assets` 真实资产）**

| 资产 | 未焊接 | 焊接 | 结论 |
|---|---|---|---|
| `open/marble_bust_01.glb`（`--check-only`） | 24 shell / 2006 边界边 | **1 shell / 0 边界边**（9746 → 8730 顶点） | 闭合水密路径恢复 |
| `open/marble_bust_01.glb` @2000 | 2155 quads, 1068 边界边, 23 shell | **1994 quads, 0 边界边, 1 shell, 0 non-quad** | 交付面数与预算对齐 |
| `rigged/CesiumMan.glb` @1500 | 1435 quads, 515 边界边, 17 shell | **1526 quads, 0 边界边, 1 shell** | 骨架/动画/节点全保留（`asset.weight_max_error = 0`） |

门禁 `glb-weld`（`tools/gates/glb_weld_gate.py`，CI `binary` 组）在脚本内生成"每个角点独立顶点"的球体 GLB，断言三条：未焊接时确实碎（>1 shell 且边界边 >0，防止门禁空转）、焊接后 1 shell / 0 边界边 / 顶点数回到源球体数、结果块数字自洽（`input - merged == output`）。实测 9024 shell / 27072 边界点 → 1 shell / 4514 顶点。

### 2.2b 可选拓扑清洗：微裂缝缝合与非流形边修复（#190 Stage 1 item 2）

导入焊接处理的是"同一位置写了多个顶点"的导出器分裂；仍然会进管线的脏网格还有两类：**边界顶点成对重合但索引不同**（缝被拆成两条边界行，mesh 读作多个开放壳）与**一条边被三张以上的面共享**（两片曲面沿一条边捏在一起，多出来的面是鳍）。两者都会让"闭合输入"路径走不到，并且都会在报告里被计成缺陷。

**做法（`src/core/geom/meshcleanup.cpp`，由 `MeshSeparator::cleanupTriangles` 按 `stitch → non-manifold → debris → winding → hole-fill` 顺序调用）**
- **`--stitch-cracks-tolerance F`**：容差按 AABB 对角线比例给出（与 `--weld-input-tolerance` 同一量纲，默认 `0` = 不缝，上限 `0.5` 拒绝）。只合并**边界顶点**——内部顶点与边界顶点重合是曲面刻意保留的 T 型接缝，焊上去会把一层折到另一层。网格哈希（cell = 容差，`floor` 取整）+ 26 邻域 + 精确距离，按索引升序访问、簇首为代表，因此缝出的索引表是输入顺序的纯函数。塌陷成零面积的三角形被丢弃，`survivingSourceFaceIndices` / `survivingSourceVertexIndices` 同步重映射，`AutoRemesher::runInputCleanup()` 据此重排 `faceMaterialIds`/`faceGroupIds`/`skinningFaceMaterials`/`faceIntents`/`faceCornerNormals` 与逐顶点法线、密度权重、两套蒙皮影响。
- **`--repair-non-manifold`**（布尔，默认关）：先删**完全重复的三角形**（同一顶点集的第一张保留，因为一张翻倍的面片会让它自己的每条边都报非流形，删一份修六条）。剩下的捏边逐个判定：保留一对**绕向相反、面积和最大**的面（一致曲面在一条边上必然一正一反），其余删除；若该边上根本没有正反配对（两片同向），退化为保留面积最大的两张、按面索引打破平局，交给 winding 修复统一朝向。整个判定跑到定点：删掉一张鳍面可能让同一片曲面的另一条边降为捏边，一次扫描会漏掉它。
- 顺序上两个新 pass 必须在最前：缝被拆成两行时 debris pass 会先把"另一个壳"当碎片删掉，之后再没有东西可缝。

**实测（真实资产，`--check-only --json`）**

| 资产 | 原始 | 启用后 | 结论 |
|---|---|---|---|
| `ai_stress/head_in.obj` | 229282 v / 399710 tris，8979 shell，54014 边界边 / 14226 环，0 非流形 | `--stitch-cracks-tolerance 1e-6 --repair-non-manifold`: 199734 v / 399706 tris，**3 shell，10 边界边 / 3 环，0 非流形** | 54014 条裂缝确认全部是未焊接的重合边界顶点（29548 个被缝合）；缝合后只剩 1 条 3 面边（删 2 重复 + 2 鳍面） |
| `ai_stress/head_in.obj` + debris/hole | 同上 | 再加 `--fill-small-holes 12 --remove-debris-ratio 1e-6 --min-island-faces 4`: **1 shell，4 边界边 / 1 环，0 非流形** | 三个 pass 协同后壳体归一；剩余 4 条边界边是两处真实开放孔（各自超过 12 条边，或环自交无法耳切） |
| `ai_stress/body_clean.obj` | 74786 v / 149708 tris，1 shell，8 边界边 / 2 环，**14 非流形边** | `--repair-non-manifold`: 149685 tris，**0 非流形边**，51 边界边 / 11 环，面积 0.580452 → 0.580410（-0.0073%） | 14 条捏边各有 2 张鳍面，删 27 张薄片面，曲面其余部分不动 |

**真实重网格对比（`--target-quads 3000/6000`）**

| 资产 | 默认 | 清洗后 | 差异 |
|---|---|---|---|
| `head_in.obj` @3000 | 3328 quads / **236 non-quad**，**771 shell，3706 边界边**，poles 13.65%，aspect95 4.61 | 2525 quads / 1 non-quad，**1 shell，177 边界边**，poles 11.30%，aspect95 2.77 | 交付面数偏低 15.8%（输入已归并为单壳，预算预测按新拓扑重算），但**壳体数与 long-tail 边界边数量级下降**、极点与长宽比更优 |
| `head_in.obj` @6000 | 6112 quads / 231 non-quad，**773 shell，4102 边界边** | 5340 quads / **0 non-quad**，**1 shell，26 边界边**，poles 9.45%，aspect95 2.73 | 边界边 4102 → 26，非四边面 231 → 0 |
| `body_clean.obj` @3000 | 2806 quads / 0 non-quad，1 shell，0 边界边，poles/aspect 未变 | `--repair-non-manifold`: 2870 quads，误差 -0.0433（原 -0.0647）；`+--fill-small-holes 12`: 2894 quads，-0.0353 | 修复后预算命中更准，输出拓扑不变（本来已是单壳） |

注意：`head_in.obj` 在 3000 quads 下清洗后交付面数低于原始运行，这不是回归——原始运行把 3328 张四边面铺在 771 个碎壳上，其中 236 张根本不是四边面；清洗后 2525 张四边面覆盖同一张单壳曲面，`--exact-target-quads` 在 3000 档下受单壳面积/预算标定影响。6000 档下清洗后 0 张非四边面、预算误差 -11%，未开启 `--exact-target-quads`。

门禁 `dirty-cleanup`（`tools/gates/cleanup_gate.py`，CI `binary` 组）在脚本内合成一个"缝被拆开 + 带重复面 + 带鳍面"的球，断言：不带新参数时缺陷可复现（多个壳 / 有边界边 / 有非流形边，防止门禁空转）、带新参数时 1 壳 / 0 边界边 / 0 非流形边、`result.preprocess` 的计数自洽（缝合顶点数与面数变化对得上）。

### 2.2c 可选高亏格噪声削减（#190 Stage 1 item 3）

AI 生成（SDF / Marching Cubes）资产的曲面在细节尺度上会留下大量**一两个三角形宽的通道**，每一条都是一个亏格：`ai_stress/rp_prep_solid.obj` 是 1.28M 三角形、单壳、0 边界边、0 非流形边、**亏格 153**；`hard_surface_shoe.obj` 亏格 45。参数化必须绕开每一个亏格，于是在 @2000 档上换来满屏极点和反向四边面。

**做法（`src/core/geom/meshtunnelplug.cpp`，在 `cleanupTriangles` 里排在 stitch/non-manifold 之后、debris 之前）**

两个阶段刻意分开，因为两者的可靠性差一个数量级：

1. **定位只由体素闭运算完成**。三角形保守栅格化（格心到三角形距离 ≤ 0.87 cell，保证墙体不漏），从网格边界对空腔做 6 邻接洪泛，外部到不了的都是实体；再对实体做 k 次膨胀 + k 次腐蚀。**窄于 2k 格的通道会被填掉**，而腐蚀把其余形状还回来——于是 `closed & ~solid`（闭运算"新增"的体素）天然就是"每条被封闭通道一个连通块"的地图，不需要任何曲面拓扑。
2. **封盖在原始网格上精确完成**。取该块膨胀 `growCells` 后的体素区域，收集**面心落在其中**的面作为环带面片 S；接受判据是**欧拉示性数算术**而不是启发式：S 必须单连通、`chi(S)=0`（环带）、恰好留下 2 条边界环。删除环带使 χ 不变，用两个圆盘封两条环使 χ +2——**正好少一个亏格**；反过来，扔在一个平面墙上的球只会删出两张互不相连的圆盘（`chi=2`），被拒绝而不是白白压平墙面。封盖是质心扇形，绕向由边界环自身方向决定（`(next, current, centre)`），扇心必须落在环的投影多边形内，否则判为不可封。

**为何不做"体素重采样 + 等值面提取"**：会做，但被实测否掉了。体素实体的零等值面是一个阶梯面，实测面积达到输入的 2 倍并留下数百条非流形边（`chi` 差 4–8 倍、3–69 个壳）；而上面的环带切除是**按构造精确**的，除被切除的环带外一个三角形都不动。**安全阀**：整趟结束后比较壳数，一旦比输入多就整体回滚（`preprocess.genus.rejected_shell_split=1`）——减少亏格的预处理永远不该成为壳数变化的理由。

**参数与内存**

- `--simplify-genus`（布尔，默认关）：开关本趟；关闭时报告、输出与 master 逐字节一致。
- `--genus-voxel-scale F`（默认 `1`，`0.25..4` 拒绝越界）：体素边长 = F × 输入三角形**中位边长**。用中位而不是平均，是因为 MC 网格满是长条薄片，平均值会被它们带走。
- `--genus-seal-radius K`（默认 `2`，`1..8`）：闭运算半径（格），窄于 2K 格的通道被封闭。
- **硬性内存上限**：`maxGridCells`（默认 64M 格）。若 `nx*ny*nz` 超限，按超限量的立方根一次性粗化体素并重算，**实际使用的体素边长与格数写进 `preprocess.genus`**（`voxel_size` / `grid_cells`），调用方因此看得见自己被粗化过。
- 实测成本：`rp_prep_solid.obj` 在默认参数下 4493 万格、7.5 s（单线程栅格化 + 洪泛 + 形态学 + 面查找），`hard_surface_shoe.obj` 422 万格、2.4 s。8 线程构建下这部分是整趟 `--check-only` 的主要耗时。

**实测（真实资产，`--check-only --json`）**

| 资产 | 原始拓扑 | `--simplify-genus` 后 | 结论 |
|---|---|---|---|
| `ai_stress/hard_surface_shoe.obj` | 223772 v / 447720 tris，1 壳，0 边界，0 非流形，**亏格 45** | 面数与面积、体积**逐字节不变**，`rejected_shell_split=1` | 找到的环带都是**分离**环带（切开会把壳一分为二），安全阀整体回滚：本资产上该参数是显式 no-op |
| `ai_stress/rp_prep_solid.obj` | 640722 v / 1282052 tris，1 壳，0 边界，0 非流形，**亏格 153** | 同上（`rejected_shell_split=1`） | 同上 |

这两个数字是**测量结论，不是失败重试**：两个资产是**薄壁双曲面**（厚度 `2V/A` = 1.75 / 2.0 倍中位边长，面积≈包围盒自身的表面积），而亏格来自**小于一个体素的通道**——即使在 `--genus-voxel-scale 0.5`（R4 资产的 3322 万格）下，保守栅格化出的曲面带**本身就已经把每一条通道封死**（洪泛进不了内腔，`solid_cells > band_cells`），也就是说 153/45 个亏格的通道都窄于 0.5 倍中位边长。要用体素看见它们需要 ~0.25 倍边长、即 ~2×10⁹ 格的网格，不可接受。因此本趟在这两个资产上不产生任何改动，而"薄壁 + 亚体素通道"的根治需要**分辨率无关的回路收紧**（Guskov–Wood：在网格上找最短非分离环并切割封盖），已在 issue #190 里作为后续项记录。

**门禁 `genus-plug`（`tools/gates/genus_gate.py`，CI `binary` 组）**在脚本内合成 **12 个圆环**（每个 1 亏格、各为独立闭合壳，共亏格 12、12 壳、0 边界边、0 非流形边），断言：不带参数时亏格 12 可复现（防止门禁空转）、带 `--simplify-genus --genus-seal-radius 3` 时**亏格 0**、壳数仍为 12、0 边界边、0 非流形边、面积变化 <5%、体积变化在 −2%..+25%（封盖只会增材）、`preprocess.genus` 自洽（`faces_removed>0`、`cap_faces_added>0`、`vertices_added == 2 × tunnels_plugged`、`rejected_shell_split=0`），并重跑一次比较两个 JSON 块**逐字节相同**（确定性）。

### 2.3 SubD 极限曲面拟合与碰撞代理导出（#106）

重拓扑结束时内存里已经有低模/高模两套几何，两类下游需求可以直接从这里接走，两个开关默认关闭（关闭时写出的 OBJ/GLB 与 master 逐字节一致）：

**SubD 极限曲面控制笼拟合（`--subd-limit-fit`）**
- 四边面控制笼的 Catmull-Clark 极限曲面位于控制笼内侧，这是"四边面导入 Blender/Maya 加细分修改器后向内收缩、不再贴合高模"的根因。反解方式不是"细分再拉回"，而是把每个控制点沿它自己的极限位置偏移反向修正：`subdLimitPosition()` 用 1-ring 极限模板
  `L = ( n(n-1)V + 2Σ邻点 + 4Σ面心 ) / ( n(n+5) )`（由 (2n+1) 状态转移算子求不动点推得；在立方体角点 n=3 上与真实细分收敛值 0.75 一致，而 issue 里给的 `4Σ边中点 + 1Σ面心` 变体给出 0.875，故不采用），迭代 `V += damping·(T-L)`，`T` 为 `projectToSurface()` 给出的高模最近点。Jacobi 迭代 4 轮，阻尼 0.8。
- 折痕（二面角 ≥ `--sharp-edge`，默认 60°）、开放边界与非流形边两侧的顶点全部 pin 住不参与修正——否则特征边会被抹平；`collectSubdCreaseEdges()` 同时把 pin 集合写成 `<output stem>.crease`（`e a b weight`，特征边 1、开放边界 0.5，0 基）供 DCC 导入。
- `result.subdLimitFit` 给出"控制笼一级 Catmull-Clark 细分后相对高模"的 before/after（样本数、mean、rms、p95、max，以及 `improvement_pct`），这就是验收数字本身。
- 结果：2000 四边面球体夹具上，一级细分相对解析球面的 rms 由 0.01043 降到 0.00533（-48.9%，独立 Python 复算），`result.subdLimitFit` 内部统计为 -50.8%，max 由 0.0185 降到 0.0098。

**碰撞代理导出（`--export-collision hull|simplified`）**
- 先按共享顶点把输出四边面分成连通岛（镜像/焊接之后的分岛，与输入的岛拆分不同），每岛产出一个碰撞体，写入 `<output stem>_collision.obj`，对象名 `UCX_<mesh>_<island>`（Unreal 导入约定）。
- `hull`：`buildConvexHull()`（增量式 3D 凸包，horizon 重建，自带水密校验）从 FPS 分层采样的角点起建，再逐轮把最远越界点并入角点半集重建（`growHullToContain`），直到包含整岛或触及角预算（`--collision-target-faces`，0 = 64 面）；预算先到时按面法向外扩（`dilateToContain`，带安全系数与重测循环）。
- `simplified`：四边面三角化后用 vendored `meshoptimizer` `meshopt_simplify`（`SimplifyLockBorder`）压到预算，再同样外扩到包住整岛，保留凸包会填平的凹陷。
- 两种模式都输出水密三角面（`watertight_islands`），`countPointsOutside()` 逐岛测量"仍在体外"的顶点数与最大外露距离；`result.collision` 与 `result.collisionFile` 汇报。2000 四边面球体：hull 66 面（3.3%）、simplified 38 面（1.9%），均 0 个体外顶点、无破边。

### 2.4 预算求解与自动寻优
- `--target-quads N`（默认 `20000`）默认启用精确预算求解（`--exact-target-quads`），按岛面积比例分配预算并由封面求解自适应迭代收敛。
- `--preset organic|hard-surface` 填充未显式指定的特征角、平滑法线角、自适应度与各向异性默认组合，并**单独选定一次特征策略** `FeaturePolicy`（`Organic` / `HardSurface`，`contract/featurepolicy.h`）。该策略随参数结构传到所有消费者：cover 内部对齐放宽（30° vs 20°）、交叉场是否接受非边界特征命中、平滑期浅折痕保护（32°/36° 强制阈值）、提取两条路径的折痕角点硬钉、奇点简化的特征顶点惩罚、预简化硬表面模式（medium crease 与边界锁定），以及 `--auto-select` 的 `crease-tight` 候选方向。
- preset 决定 feature policy，`--sharp-edge` / `--feature-deg` 只改阈值，不再隐式切换任何模式分支：交叉组合按 preset 定策略——`--preset organic --sharp-edge 40` 仍是 organic 策略（旧版因 `sharpEdgeDegrees <= 48` 会误开硬表面分支），`--preset hard-surface --sharp-edge 55` 仍是 hard-surface 策略（旧版会误关）；`--auto-select` 的 `base` / `crease-tight` 等参数候选继承该 preset 的策略，候选自己的 `sharpEdgeDegrees` 只改阈值；hard-surface 且 `--auto-candidates >= 4` 时额外显式加入 `organic-fallback` 安全兜底候选（基础参数不变，仅将声明的 `FeaturePolicy` 设为 `Organic`，并在 `auto_select.candidates[].featurePolicy` 披露）。默认 `RemeshOptions::featurePolicy` / `FeaturePolicy` 为 `Organic`，显式 API 设置见 `AutoRemesher::setFeaturePolicy()`。
- `--auto-select`（配合 `--auto-candidates N`、`--candidate-budget-gate`）在多个候选参数间并行评估并自动择优：选优顺序为 `succeeded` → `surfacePenalty`（自交面数 ×500 + 负缩放雅可比占比 ×1000，对应 #189 下游可见指标）→ `hardPenalty`（非流形、领结、边界、预算、四边率、Hausdorff）→ 质量分；`ringClosedFacePct` 仍记录但不参与选优。

---

## 3. 低面输入折痕感知升采样

针对低面数输入（如 AI 生成或硬表面粗模直接重拓扑易出现棱角/体积塌陷的问题）：
- `--upsample-smooth` 开启等距化前处理，通过 `MeshSubdivision`（`src/core/geom/subdivision.{h,cpp}`）执行细分；支持 `--upsample-mode loop|phong`（默认 `loop` 折痕感知 Loop 细分；`phong` 消费输入法线 `vn` / `NORMAL` 或几何折痕平滑法线执行 Phong Tessellation 保体积投影）；
- `--upsample-levels N`（默认 `2`）限制最大细分级数，仅当输入三角面数低于目标预算估算阈值时按需细分；入口预检过滤重复索引与零面积退化三角，并锁定蝴蝶结（bowtie）非流形顶点；
- `--json` 输出中的 `result.upsample` 汇报 `mode`、实际升采样级数、前后三角面数、过滤三角数与蝴蝶结顶点数，默认关闭以保证常规路径零回归。

---

## 4. 资产保真管线（glTF/GLB、多 Mesh、蒙皮、顶点色、Morph Targets）

### 4.1 glTF/GLB 容器级原地修补与多 Mesh 场景
- 通过 `loadGlbScene()` / `writeGltfScene()` 原地替换目标网格的 `primitives`，完整保留场景树 `nodes`（TRS/matrix）、`skins`（`inverseBindMatrices`、`skeleton`）、`animations`、`materials`、`textures`、`images` 与扩展字段。
- 在 `mesh.extras.AR_quads` 中同时保存原始四边面拓扑（面大小数组 + 角点索引数组），同时标准 `primitives` 写入三角化索引并通过 `meshoptimizer` 进行顶点缓存与获取重排。
- 导出执行 BIN chunk 垃圾回收与紧密重排，剔除被替换旧网格遗留的孤立 `bufferView`/`accessor` 字节。
- 当输入 GLB 包含多个 Mesh 节点时，自动进入 `runMultiMesh()`：按唯一网格遍历、优先选择绑定了蒙皮的节点作为代表、按三角面数占比切分 `--target-quads`，并支持 `--min-remesh-faces` 透传小型配饰节点。

### 4.2 蒙皮权重迁移与骨骼主轴估算
- `SkinTransfer`（`src/core/param/skintransfer.{h,cpp}`）对每个输出顶点执行**法线夹角（默认 75°）+ 材质槽双重门控**的最近三角面重心插值，防止薄壳布料内外层或贴合指节之间发生权重串扰；无合格命中时回退最近面并在 `skinTransferStats` 中记录。
- 支持 `--skin-map`（读取 `.skin` 侧车或外部带骨骼 `.glb`）、`--no-transfer-skin`（跳过权重迁移）、`--export-skin PATH`（额外导出 `.skin` 侧车）。
- **Top-8 蒙皮（#105）**：`--max-bone-influences 8` 时 `SkinTransferOptions::maxInfluences` 放宽到八，超过四根的影响按权重降序拆成 `JOINTS_0`/`WEIGHTS_0` 与 `JOINTS_1`/`WEIGHTS_1` 两组写出，两组之和仍归一化为 1（`skinTransferStats.maximumNormalizationError` 继续作为证据）。结果用并行字段 `joints2`/`weights2` 承载，默认四影响时为空，因此 `--export-skin` 侧车、LOD 档与既有调用点的形状不变。
- GLB 加载器（`src/cli/cli_gltf_scene.cpp`）中的 `populateGltfBoneDirections()` 支持扫描未挂入默认场景根节点的孤立骨骼子树，并按「蒙皮关节子节点 → 无 mesh 辅助子节点 → 其它子节点」分级估算骨骼主轴；分叉骨骼对消或末端叶骨骼自动沿父/祖先链延续方向估算，避免退化。

### 4.3 顶点色与形变目标迁移
- `transferGltfVertexAttributes()`（`src/cli/cli_gltf_attributes.cpp`）复用 `SkinTransfer` 生成的 `VertexSourceHit`（在无蒙皮网格上按需调用 `SkinTransfer::mapVertices()`），将输入网格的 `COLOR_0`（归一化 RGBA）与 `primitive.targets[]`（Morph Targets 位置/法线增量）精确插值迁移到重拓扑结果。
- **第二套 UV 与形变目标法线/切线（#105）**：输入携带 `TEXCOORD_1` 时按同一套重心映射迁移为输出的 `TEXCOORD_1`（默认开启，`--no-transfer-texcoord1` 可关）；形变目标除 `POSITION` 外还迁移 `NORMAL` 与 `TANGENT` 增量，其中 `TANGENT` 只迁移 xyz、w（手性）继承基准值，写成 glTF 规定的 `VEC3`。
- **自定义顶点属性透传（#105）**：输入 `attributes` 中以 `_` 开头的 FLOAT `SCALAR`/`VEC2`/`VEC3`/`VEC4`（例如 `_MASK`、`_AO`）经同一套重心插值保留，并按原类型写回；整型或归一化整型属性不动。

---

## 5. 语义与运动引导拓扑

### 5.1 用途意图模式（`--intent`）
`MotionGuidance`（`src/core/field/motionguidance.{h,cpp}`）根据下游用途调整交叉场锚定、各向异性、关节密度与极点惩罚：
- `default`：平衡通用路径；存在蒙皮时温和沿骨骼引导并在高权重熵关节带适度加密。
- `static-detail`：增强曲率锚定与多尺度高频褶皱引导（`minimumAnisotropy = 0.5`），保留硬表面与静态雕塑细节。
- `rigged-deform`：强化骨骼环流对齐与关节弯折区（`vertexBendZone`）密度提升及极点驱离。仅在此意图的面上，关节名末段中独立的 `Skirt`、`Cloth`、`Cape` 词（忽略大小写，按分隔符、数字及小写转大写断词）不提供肢体轴向；权重仍参与弯折区估计及蒙皮传递。未命名和其他名称沿用原算法。
- `cloth-sim`：强制全各向同性（`forceIsotropic = true`）、忽略静态静态褶皱干扰（`kWrinkle = 0`），沿开放边缘与结构缝引导规整网格。

### 5.2 服装拓扑语义增强
- **闭合加厚布料等效边缘**：当 `ClothSim` 面对无开放边界的双层加厚布料时，`detectThinShellRimSeeds()` 基于强薄壳折痕、倒角边缘（1-ring 法线反转）与材质/结构缝自动检测等效边界（记录 `usedProxyBoundary`），避免平滑垂坠褶皱误触发。
- **裁片结构缝分离**：`computeStructuralSeamField()` 沿材质边界与显式结构缝（`structuralSeamCorners`）引导裁片接缝对齐，同时施加轻度奇点惩罚限制。

### 5.3 按材质槽与多 Mesh 节点覆盖（`--intent-map`）
- 支持通过 `--intent-map KEY=INTENT[,...]`（可重复传参，支持 `mat:` 与 `node:` 作用域前缀、通配符 `*`/`?` 及 CamelCase/词边界匹配）在同一模型内混排不同意图（例如 `skin=rigged-deform,cloth=cloth-sim`）。
- Core 层支持逐面 `faceIntents`：均匀意图走原快速路径零回归；混合意图时按面计算参数并在意图交界处执行 2 轮 Jacobi 平滑过渡，通过 `faceCurvatureAnchorScale` 传入 `FrameField`，并在岛拆分与重采样后按材质槽或质心精确映射。

### 5.4 外部密度与材质边界
- `--density-map PATH` 与 `--density-from-vertex-color` 支持 `[0.25, 4.0]` 逐顶点密度倍率引导；
- `--material-boundaries`（GLB 默认启用，OBJ 显式启用）沿 `usemtl`/材质槽边界锁定交叉场、四边流向与 UV 接缝。

---

## 6. 对称能力

`MeshSymmetry`（`src/core/pipeline/meshsymmetry.{h,cpp}`）与后处理管线提供 5 种对称模式（通过 `--symmetry x|y|z` 与 `--symmetry-mode` 组合，支持 `--symmetry-plane`、`--symmetry-tolerance`、`--symmetry-keep`）：
- `check`：仅测量输入/输出的对称匹配度（`matchPct`）与偏差，不修改几何。
- `snap`：仅将容差带内的接缝顶点吸附到对称面。
- `soft-snap`：`softSnapSymmetry()` 在不增删或重排面的前提下，将容差带内成对的镜像顶点拉向彼此的镜像中点。
- `mirror`：后处理阶段按对称面裁剪并镜像焊接（`mirrorHalf()`），同时按关节名称或位置自动配对镜像骨骼权重（`buildMirrorJointPairs()`）。
- `pre-mirror`：`clipTrianglesToHalf()` 在等距重采样前先沿对称面切半并共享切割边顶点，仅对半模求解与提取后由 `snapHalfBoundaryToPlane()` 吸附开放中线并 `mirrorHalf()`，使对称中线保持 100% 规整四边面（`nonQuads == 0`）且消除 `symmetry_clip_heavy` 裁剪三角行。
- **多 Mesh 节点对称过滤**：`--symmetry-min-match PCT` 在多 Mesh 场景中自动跳过对称度低于阈值的非对称节点（如单手武器/披风）。

---

## 7. UV 展平、打包与 PBR 贴图烘焙

- **UV 展平与打包**：`--uv-mode corner|vertex|hybrid`（默认 `corner`）、`--uv-pack-items chart|face`、`--uv-pack-by-material`、`--uv-margin`、`--uv-padding-px`、`--uv-relax`、`--uv-split-self-overlap`（默认开启，自交切分并将重叠率压至 `--uv-overlap-target` 默认 `1%` 以下）。导出 GLB 时计算每角切线空间 `TangentSpace::computeFaceCorners`。
- **PBR 多通道烘焙**：`TextureBaker`（配合 `BakeBudget` 全局 texel 上限保护与 sRGB↔Linear LUT）：
  - `--bake-textures` + `--bake-res N`（512 / 1024 / 1536 / 2048 / 4096，默认 2048）烘焙基础色、自发光、金属度/粗糙度、AO 等；
  - `--bake-normal` 烘焙切线空间法线贴图；
  - `--bake-orm` 将 Occlusion(R) / Roughness(G) / Metallic(B) 打包为单张 ORM 图并同时绑定到 glTF 双槽位；
  - `--bake-height` 与 `--bake-id` 额外烘焙高度图与材质/块 ID 图；
  - `--bake-geom-ao`、`--bake-bent-normal`、`--bake-curvature`、`--bake-thickness`（配合 `--bake-ao-samples`、`--bake-ao-distance`）支持直接基于高模 BVH 与离散曲率烘焙几何 AO、Bent Normal、曲率与厚度图（无需输入自带贴图或 UV，支持嵌入 glTF `occlusionTexture` / `KHR_materials_volume.thicknessTexture` 或打包进 `--bake-orm` R 通道）；
  - 支持将烘焙贴图嵌入 GLB，或写入 OBJ 同级 `.mtl`（含 `map_Ka` / `map_Pr` / `map_Pm`）与 PNG 侧车；多 Mesh 场景共享同一材质槽时自动克隆独立材质槽，避免节点间相互覆盖。

---

## 8. 多级 LOD 链生成与跨档加速复用

- **多级 LOD 链（`--lods`）**：接受逗号分隔的比例列表（如 `100%,50%,25%`）或绝对面数（如 `20000,8000`），输出 `--output` 作为 Level 0 及同目录 `<stem>_LOD<i>.glb`；同时支持单 Mesh 与多 Mesh 骨骼动画 GLB，完整保留节点层级、骨架与动画。
- **分档独立或共享贴图烘焙（`--lod-bake [off|per-level|shared]`）**：在 `--lods` 与 `--bake-textures` 下启用 `--lod-bake`（即 `per-level`）时，LOD1+ 会按各自生成的 UV 布局以逐档减半分辨率（下限 `128`）独立重烘焙 PBR 贴图；启用 `--lod-bake shared` 时，仅 LOD0 执行 UV 展开与全分辨率烘焙，LOD1+ 通过 `UvTransfer::transferSharedAtlasUvs` 接缝感知地投影 LOD0 UV 并直接复用 LOD0 的材质与贴图图集；未传 `--lod-bake` 时仅 LOD0 携带重烘焙贴图并发出 `lods_bake_not_shared` 提示。
- **跨档共享高模预处理**：`AutoRemesher::buildSharedPreprocess()` 与 `SkinTransfer::buildIndex()` 构建只读 `SharedPreprocessContext`（含输入面积、`TopologyStats`、连通岛拆分与 `SkinTransferIndex` 空间网格），在 `--lods` 各档与 `--auto-select` 候选运行间直接复用，避免重复建树并保持多线程确定性。

---

## 9. 预检、机器协议、质量门禁与 Go Web GUI

- **输入预检**：`--check-only` 在不执行重拓扑的前提下完成几何体检、对称度三轴评估与预设建议。
- **分级 CLI 契约**：`src/cli/cli_spec.cpp` 集中管理 123 个参数（36 个 Core + 76 个 Advanced + 11 个 Deprecated），`--help` 仅展示 Core，`--help-all` 展示全量；过时参数触发结构化告警。`--json` 输出标准事件流，`--report PATH` 落盘完整 JSON 结果（含 `effective_params` 与 `runConfig` 以保证可复现）。
- **Go Web GUI**：`gui/` 为纯 Go 标准库本地 Web 服务（`127.0.0.1` 随机端口 + 会话 Token），通过子进程驱动 CLI，支持拖拽上传、参数调节、SSE 实时进度/日志流与 WebGL 四边面线框预览。
- **自动化门禁**：`tools/gates/run.py` 统一调度 26 道注册门禁（20 道在 CI 执行，其余 6 道 local-only），覆盖源码注册、模块分层与行预算（R1–R10）、CLI 契约与文档一致性、设计矩阵三角化、回归锚点、GLB `AR_quads` 位置级比对、脏网格清洗、高亏格封堵及资产保真测试。

---

## 9.1 质量诊断热力图（#107）

数值报告回答"平均偏了多少"，回答不了"哪里偏了"。某个复杂模型 p95 偏大时，美术需要的是位置而不是分位数，所以 `--export-diagnostic` 把三组已经测过的逐顶点量做成可看的图：

| 图层 | 数据来源 | 归一化窗口 | 计量单位 |
|---|---|---|---|
| `deviation` | `measureDeviationPerPoint`（Deviation 的精确 BVH 逐点查询） | `[p05, p95]` | 模型单位 |
| `uv-stretch` | 逐面最差扇三角的 (UV 最长边 / 3D 最长边)，再除以本网格该比值的中位数 | `[p05, p95]` | 比值（1.0 = 中位密度） |
| `valence` | 唯一无向边集上的顶点度数，仅内部顶点（无边界边） | 固定 `[3, 5]` | 计数 |

- **窗口为什么不是 `[min, max]`**：一个塌陷面在 40 倍中位数处设下 max，整张图就会被压成一色；截断到 p95 让梯度落在网格真正所在的区间，越界值钳到端色，最坏点仍然是端色，只是不再是全部信息。
- **valence 为什么用固定窗口**：它是离散量，95% 的顶点度数为 4 时百分位窗口会把整个健康网格压到 0、只剩几个极点有色，恰好抹掉了"3 和 5"这条流向信息。固定 `[3, 5]` 也让两个模型之间可以通过颜色比较。
- **百分比口径**：全部是顺序统计量（最近秩，不插值），与 `quality` / `deviation` 已有口径一致；`uv-stretch` 除以自身中位数与 `uvStats.maxStretch` 的定义完全相同。
- **两个产物，同一份数字**：`<stem>_diag_<layer>.glb` 把色带烤进 `COLOR_0`（DCC 可直接打开），`<stem>_diag.json` 给 Web GUI 逐顶点数值与色标表。浏览器端用同一张 33 级采样表插值，所以屏幕上某一面片的颜色与侧车 glTF 里的颜色是同一个映射。
- **正式输出零变化**：侧车是与主输出并列的额外文件，主输出与关闭开关时逐字节一致（PR 里有 sha256 证据）；开关关闭时整条导出路径不执行，`result` 里的新键为 `null`。

---

## 10. 后续演进方向（当前开放 P2 Issue）

1. **#57 `[geom]` 升采样增强**：补齐基于输入顶点法线的 Phong Tessellation 保体积曲面投影，以及重复索引/零面积面/蝴蝶结非流形顶点的输入拓扑预检。
2. **#53 `[semantic]` 外部语义标签与骨骼命名语义**：拟增可选 `--semantic-map`（如面部五官、关节禁区，当前 CLI 尚未提供该 flag）；现有服装辅助骨过滤不做人体部位识别。
3. **#60 `[gui]` Go Web GUI 面板参数补齐**：将对称、升采样光滑、`--lods` 及 `--bake-orm` / `--bake-height` / `--bake-id` 开关接入 GUI 面板并同步清理历史 deprecated flag 拼写。

