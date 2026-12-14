# M11 审查报告

> 状态：2026-11 快照 / 对应 `e825b58` / 历史记录

> 范围：issue #19（TextureBaker：CPU TBB PBR 重烘焙 + Dilation）、#20（切线空间法线烘焙 + GLB/MTL 材质贴图回写）。
> 方式：只读审查。**没有构建、没有修改任何被跟踪文件**；唯一写入是本报告。
> 审查快照：HEAD `e825b58`；工作树里另有未跟踪的并发改动 `src/cli/cli_gltf_scene.{h,cpp}`、`src/cli/cli_json.{h,cpp}`（M8 正在写），以及 `CMakeLists.txt` 的已修改状态。凡涉及这些文件的行号，都按"审查时刻"读取，可能随 M8 继续变动；M11 的结论不依赖它们的行号，只依赖它们的接口面。

---

## 0. 结论先行

1. **两份 issue 的"现状缺口"成立，但"涉及文件"与"验收"都不足以施工。** 仓库里确实没有任何图像 IO（`grep -rn 'stb_image|png|jpeg|image' src include` 返回 0 行），`thirdparty/` 只有 eigen/isotropicremesher/meshoptimizer/tbb，没有 stb；`writeGlb()` 完全不写 `materials`/`textures`/`images`/`samplers`（`cli_mesh_io.cpp:943-951`），`loadObj()` 丢弃 `vt`（`cli_mesh_io.cpp:181-183`）也从不解析 `mtllib`（全仓 grep 0 命中）。#20 说的"在 `cli_gltf_scene.cpp` 中回写"依赖 M8 —— 该文件在 HEAD 里**不存在**，是 M8 的新增文件；把它列为"修改"是错的。
2. **#19 的三步算法有两处必须改。** (a) "为每个覆盖像素写世界坐标/法线/切线帧/materialId"的 G-buffer 在 4096² 下是 `4096²×11×8 B ≈ 1.47 GB`，不可行；应只存 `(ownerFace, bary1, bary2)`（12 B/texel）或按 tile 流式处理，P/N/TBN/material 现算。(b) 扩边不能"邻域均值"：均值会跨 chart 混色、把法线平均成非单位向量，且 16 轮后仍可能留洞；应为**最近有效 texel 复制**（离散距离变换），并按 UV 岛门控。
3. **真正决定成败的不是算法而是表示层约定**：glTF 的 UV 原点在图像**左上**、OBJ/`vt` 在**左下**（必须决定翻转策略）；baseColor/emissive 是 sRGB 编码、ORM/normal 是线性；glTF 的 metallicRoughness 是 `G=roughness`/`B=metallic`，occlusion 是另一张贴图的 `R` 通道 —— 三者必须打包成一张 ORM，否则"回写五张贴图"在 glTF 里根本无处安放。#19/#20 对此一字未提。
4. **治理代价被低估，且集中撞在已经快满的文件上。** `tools/check_boundaries.py` 的第三方白名单是全局的（`83-96` 行的 `ALLOWED_THIRD_PARTY`，`426` 行只用 `header.startswith(...)` 判定），**没有"仅 CLI"这种机制**，要"仅 CLI 放行 stb"必须先加目录作用域规则（约 6 行）+ 一条反向测试。#19 的 CLI 工作量还必须避开三个 R8 临界文件：`src/cli/cli_report.cpp` 1475/1500、`src/cli/cli_mesh_io.cpp` 1351/1500、`src/core/pipeline/autoremesher.cpp` 1481/1500。
5. **新增 flag 不是"改 cli_args.cpp"一件事。** 每个 flag 要走 8 个面：`cli_args.cpp` + `cli_internal.h` + `cli_spec.cpp` + `tools/gen_cli_spec.py` 的 `PLACEHOLDERS` + `docs/cli-help.txt` + `docs/cli-contract.json` + `src/cli/cli_usage_generated.h` +（pushedToCore 时）`effectiveParamsJson`；`gen_cli_spec.py --check` 会把表/parser/help/contract/usage 四方对齐当成硬门。`--bake-res` 这类带值 flag 漏 `PLACEHOLDERS` 直接红。
6. **顺序**：#19 的核心模块可与 M8 并行写，但**端到端验收必须等 M8 的 GLB 读取**（否则没有高模 UV/贴图）；#20 的切线空间部分必须等 M10 #18 的 `geom/tangentspace`，不许自己再造一份（R9a 会因同名文件直接报错，重复实现则会在 UV 缝上出现两套切线）。建议拆成 M11a（#19，颜色通道）/ M11b（#20，法线 + 回写），M11a 先行。

---

## 1. 现状核实（逐条 issue 主张 → 证据 → 判定）

### 1.1 issue #19（TextureBaker）

| # | issue 主张 | 证据（file:line） | 判定 |
|---|---|---|---|
| 19-1 | 重拓扑后 UV 全变，原贴图无法直接套用 | `src/core/param/uvcharts.h:32-35`（texel 预算按 1024² 引用，说明 UV 是新布局）；`src/core/param/uvunwrap.cpp` 全量重展；`src/cli/cli_mesh_io.cpp:529-533` 只写 `v/vt/vn` 与面表，无贴图 | **准确** |
| 19-2 | 新增 `src/core/param/texturebaker.{h,cpp}` 与转发头 `include/AutoRemesher/TextureBaker` | `ls src/core/param` 无 texturebaker；`include/AutoRemesher` 的 28 个转发头里无 TextureBaker；转发头格式见 `tools/check_boundaries.py:234-305`（R9） | **准确（作为新增）** |
| 19-3 | 低模光栅化，逐 texel 写 P/N/切线帧/materialId | 无对应实现；可复用的只有 512² 覆盖栅格 `uvcharts_internal.h:48` 与 `:81 rasterizeUvTriangle`（固定 512、且不输出重心） | **部分**：方向对，**G-buffer 表示不可行**（见 2.1 节） |
| 19-4 | 高模射线求交，优先同材质且法线同向 | `grep -rn 'bvh\|ray\|intersect\|aabb' src/core` 无 BVH/射线代码；`geom/deviation.{h,cpp}` 只有"点到面最短距离"（`deviation.h:39-42`、`deviation.cpp:63-107` 只返回距离平方），"最近点兜底"可借鉴其网格（`deviation.cpp:145-182`），但拿不到命中三角形/重心 | **部分**：零件不存在，需新模块 |
| 19-5 | 未命中时回退"带法线门控的最近点投影" | 同上；`measureDeviation` 的采样是"点集→面集"、无材质、无法线门控（`deviation.cpp:111-114`） | **准确（作为新需求）** |
| 19-6 | TBB 并行 | 现成范式：`deviation.cpp:186-233` 用 `parallel_for(blocked_range<size_t>)` 按下标写 `perPointDist[i]`；`src/cli/main.cpp:472-488` 用 `task_scheduler_init`/`global_control` 固定 `--threads`；确定性承诺见 `ARCHITECTURE.md:341-344` | **准确** |
| 19-7 | 默认 1024/2048、`--bake-res` | 现无该 flag；`src/cli/cli_internal.h:73-206` 的 Options 无烘焙字段；flag 表 `src/cli/cli_spec.cpp:45` 的 `kFlags[]`（71 行） | **准确（作为新增）** |
| 19-8 | `--bake-cage-ratio` 可配 | 现无；且 issue 未定义 cage 的**单位**（bbox 对角？平均边长？） | **部分**：缺定义，不可验收 |
| 19-9 | Dilation：k 轮、默认 16 px、邻域均值 | 现无；`uvcharts_internal.h:101-105` 明确"裁剪而非夹取"的覆盖语义，可作为边界语义先例 | **不准确**：均值法会跨 chart 混色、糊掉法线（2.3） |
| 19-10 | 支持按材质槽分别烘焙多套贴图，与 M10 `--uv-pack-by-material` 联动 | `--uv-pack-by-material` 不存在：全仓 grep 0 命中；#17（M10）才是它的 owner（`audit/issue-inbox/issue-17.json`）；输出材质槽真正可拆分要等 M10 的"按材质分区 atlas" | **部分**：把"采样时按材质"与"输出按材质分行"混为一谈 |
| 19-11 | CLI 侧引入 stb（`thirdparty/stb/*`），"仅 src/cli 使用，遵守 R3" | `ls thirdparty` 无 stb；`CMakeLists.txt:74-79` 的 `AR_VENDOR_INCLUDE_DIRS` 无 stb 根；白名单 `tools/check_boundaries.py:83-96` 是全局 tuple，`:426` 的判定不区分目录 | **部分**：文件不存在（对），"仅 CLI"的机制不存在（错） |
| 19-12 | 验收 <3s / 无渗色 / 薄片无脏斑 | 无机器规格、无 mesh 规模、无判据（见 2.6 节） | **不准确（不可验收）** |

### 1.2 issue #20（法线烘焙 + 回写）

| # | issue 主张 | 证据（file:line） | 判定 |
|---|---|---|---|
| 20-1 | 低模丢失高频细节，仅重采样 BaseColor 不够 | 与 19-1 同源；法线通道现无任何产物（`src/cli/cli_mesh_io.cpp:769-1041` 只写 POSITION/NORMAL/TEXCOORD_0） | **准确** |
| 20-2 | 在 `src/cli/cli_gltf_scene.cpp` 中完成材质/贴图回写 | HEAD 中该文件**不存在**（`git ls-files src/cli` 只有 5 个 TU）；工作树里是 M8 的未跟踪新增（`src/cli/cli_gltf_scene.h`，审查时刻 108 行，仍在增长），且 `grep -n writeGltfScene` 只有声明、无定义（审查时刻 writer 尚未落地） | **不准确**：应写"扩展 M8 新增的 `writeGltfScene`"，并加前置依赖 |
| 20-3 | 写入 `images`/`bufferViews`/`textures` 并更新 `materials[i]`，保留标量参数 | `writeGlb()` 的 JSON 只有 `asset/scene/scenes/nodes/meshes/accessors/bufferViews/buffers`（`cli_mesh_io.cpp:941-986`）；`nodes:[{mesh:0,name:autoremesher}]` 无 `material`（:944）；`primitives[0]` 无 `material`（:945-951） | **准确（作为新需求）**，但漏 `samplers` 与"OBJ 输入时材质从哪来" |
| 20-4 | 每张图 → 一个 bufferView | 现 writer 给**每个** bufferView 都写 `target`（`cli_mesh_io.cpp:982-984`，34962/34963）；图像 view 不能带 target | **部分**：照着现有写法会写出不合规的 view |
| 20-5 | OBJ 路径写 `<out>.mtl` 与 `<out>_<mat>_<channel>.png`，OBJ 顶部写 `mtllib` | `writeObj()` 已写 `usemtl`（`cli_mesh_io.cpp:667-674`），但只在 `materialNames` 与面表对齐时；全仓无 `mtllib`/`newmtl`；OBJ 头部只有注释/v/vt/vn（`618-641`） | **准确（作为新增）** |
| 20-6 | 高模自带法线贴图时先解码再融合 | 无任何解码器（`grep -i 'png\|jpeg' src` 0 命中）；高模法线/UV 的来源依赖 M8（`GltfScene.normals`、`GltfScene.faceUvs`）与 M10（切线） | **部分**：缺 TBN 来源定义 |
| 20-7 | 低模 MikkTSpace 切线空间 `(T,B,N)` | `src/core/geom/` 无 tangentspace（只有 deviation/meshmetrics/meshseparator/surfacemesh/topologystats）；#18 才新增它（`audit/issue-inbox/issue-18.json` 涉及文件：新增 `src/core/geom/tangentspace.{h,cpp}`） | **部分**：跨里程碑依赖未声明 |
| 20-8 | 编码 `[-1,1]→[0,255]`、含 Dilation、单位化 | 现无；`writeGlb` 的 accessor 只支持 FLOAT/VEC3、UNSIGNED_INT/SCALAR（`cli_mesh_io.cpp:861-903`），写 TANGENT(VEC4 FLOAT) 需新增 view 类型 | **准确（作为新增）** |
| 20-9 | 新增 `--bake-textures/--bake-res/--bake-normal/--bake-cage-ratio` | 四个 flag 在 `src/cli/cli_args.cpp`（814 行）与 `src/cli/cli_spec.cpp`（485 行 / 71 行表）里都不存在 | **准确（作为新增）**，但"输入含贴图时自动开启"与仓库"缺省不改旧行为"的约定冲突（2.7） |
| 20-10 | 验收：直接打开 .glb 即见完整 PBR；OBJ+MTL 进 Blender；法线 +Y 符合 glTF | 无 glTF Validator 门，无 Blender 门；`tools/` 里没有任何贴图/材质检查脚本 | **不准确（不可自动验收）**：需改成结构断言 + 一个手动视觉项 |

### 1.3 我额外确认的、issue 未提但会咬人的事实

- **`src/cli/cli_mesh_io.cpp:578-599` 的 "hybrid" UV 选择**：写 OBJ 时逐面比较顶点 UV 岛面积与角 UV 面积，比值落在 `(0.5, 2.0)` 就用**顶点** vt（`:690-694`），否则用角 vt。烘焙若一律用 `faceUvs`（角 UV），则被写成顶点 vt 的那些面，**贴图坐标与文件不一致**（面积差最多 2 倍）。这是"烘出来对、导出来错"的典型。
- **`remeshedFaceMaterialIds()` 只在 `setFaceMaterialIds()` 被调用时才有值**（`src/core/pipeline/autoremesher.h:223-226,238-241`；`src/cli/main.cpp:218-219` 只在 `--material-boundaries` 时传）。所以"按材质回写"隐式要求 `--material-boundaries`，否则全模型只有一个 `-1` 槽。
- **`m_remeshedFaceCharts` 没有公共访问器**（`autoremesher.h:750-756`），但 `detail::measureUvLayoutTopology(faces, faceUvs, &stats, &islandOfFace)`（`uvcharts_internal.h:574-576`）能确定性地重建岛号（`std::map` 边表，注释 `:596-599` 明确"不依赖 hash 顺序"）。Dilation 的岛门控用它，不必动 pipeline。
- **`docs/cli-contract.json` 的 `roundCoverage` 只认 `M0` 与 `R1..R22`**：`tools/smoke_contract.py:83` 的 `REQUIRED_ROUNDS` 写死，`:131-133` 对"未知 round"直接判失败。所以**不能**往 `roundCoverage` 里加 `"M11"`；只能给 flag 标 `"since": "M11"`（`since` 不受该检查约束）。
- **并发改动**：`git status` 显示 `cli_gltf_scene.{h,cpp}`、`cli_json.{h,cpp}` 未跟踪、`CMakeLists.txt` 已改（新增 `cli_json.cpp` 到 CLI 目标）。M11 若在同一批文件上做大改，会与 M8 的进行中工作正面冲突。

---

## 2. 规格缺口与矛盾（可验收性问题）

### 2.1 图像缓冲与 G-Buffer：类型、色彩空间、内存

- **必须定义**：内部缓冲是 `float RGBA`（线性）+ 每通道色彩空间标签，还是 `uint8 RGBA + sRGB 标志`。建议：
  - **输入（源贴图）**：`uint8 RGBA + bool srgb`。理由：一张 4096² 源贴图若用 float 是 268 MB，四张就 1 GB；采样时用 256 项 sRGB→线性 LUT 即时转换，代价可忽略。
  - **输出（烘焙结果）**：`float RGBA`（issue 要求，且 HDR emissive 与法线单位化需要精度）。但要在文档里写清 4096²×4 通道 ≈ **1.07 GB**，并在 `bake` 报告块里回显 `bytes`；或在 4096 时降级为 uint8（决策点 D1）。
  - **行序**：内部统一"第 0 行 = v=0"（OBJ 约定）。glTF 的 UV 原点在图像**左上**，所以**写 GLB 图像时必须垂直翻转**，写 OBJ/MTL 用的 PNG 时不翻转。这条不写进规格，验收时"看起来对但上下反了"极难定位。
- **通道语义**：`baseColor = baseColorFactor × texture.rgb`（线性）；`emissive = emissiveFactor × texture.rgb`；`metallic = metallicFactor × tex.B`；`roughness = roughnessFactor × tex.G`；`occlusion = 1 + occlusionStrength×(tex.R − 1)`；`normal = decode(rgb) × normalScale`。这些是 glTF 的乘法规则，issue 只说"采样各通道贴图"。
- **G-Buffer 不可行**（见 0.2）：4096² × (P3+N3+T4+mat1) × 8 B ≈ 1.47 GB。改为 `TexelOwner{int32 face; float b1, b2;} = 12 B/texel`（4096² → 201 MB），P/N/TBN/materialId 在采样时用重心插值现算。**这同时回答了"透视校正"问题：UV 空间是仿射的，没有 w，不需要透视校正；需要的是重心坐标 + 逐 texel 重正交化。**

### 2.2 低模光栅化的边界语义

- 扇三角化必须是 `(0,k,k+1)`：`src/cli/cli_mesh_io.cpp:831-838`（GLB）与 `uvcharts` 的覆盖统计都用它，验收脚本 `tools/uv_accept.py:66-73` 也是按面读。换个三角化方式，烘焙结果的 UV 缝会和 `overlapPct` 对不上。
- texel 中心采样 `(x+0.5)/res`、按 `det` 符号翻转边函数、`|det| < 1e-18` 丢弃 —— 直接沿用 `uvcharts_internal.h:54,92-130` 的口径，否则和 `UvStats.overlapPct` 的 512² 判定不一致。
- **重叠裁决**：低模 UV 有 0.2–11% 的重叠（`src/cli/cli_spec.cpp` 里 `--uv-pack-items` 的 help 记录 chart 11.1% / face 0.4%）。必须规定"同一 texel 被两个面覆盖时保留 face 索引较小者，并计入 `overlapTexels`"，否则输出随线程/遍历顺序漂移。
- **越界 UV**：`uvcharts_internal.h:101-105` 的口径是"裁剪而非夹取"，烘焙必须一致（`outsideAtlas` 计数），不能 clamp 到边上（会把越界部分折回边缘，产生假覆盖）。

### 2.3 Dilation：均值 vs 距离场

issue 写"k 轮邻域均值"。问题有三：

1. **跨 chart 混色**：两个 chart 相距 3 px 时，均值会把 A 的颜色抹进 B 的 gutter，mip 缩小后就是彩色脏边。
2. **法线被平均成非单位向量**：每轮都要重新单位化，否则 16 轮后 `|n|` 掉到 0.6。
3. **填不满**：均值只能向内推进，遇到窄缝（两个 chart 的 gutter 重叠）会互相污染而不是各自扩散。

建议改为**最近源复制 + 岛门控**：

- 每轮双缓冲（读本轮，写副本），对每个空 texel 取 8 邻域中"已有源"的最近者；距离用整数 BFS 层数（8 邻接 = Chebyshev 距离），平局按 `(y*W+x)` 最小者 —— 完全确定。
- 复制时记住源的 `islandId`（由 `measureUvLayoutTopology` 给出），**只允许同岛扩散**；岛外的空 texel 保持哨兵色 (0,0,0,0)，mip 时不会把邻岛颜色吸进来。这与 `uvcharts_internal.h:73-80` 的 intra/cross 岛归属同一套语义。
- 迭代次数与 mip 级别是算术关系：mip L 的一个 texel 覆盖 `2^L` 个 level-0 texel，所以"L 级不渗色"要求 `dilation ≥ 2^L − 1` 像素。默认 16 px 在 1024/2048 覆盖 L≤4（16 ≥ 15），4096 覆盖 L≤3。这条应写进 `--help` 与验收，而不是"16 看着够"。

### 2.4 高模投射：顺序、单位、epsilon

issue 只给了一句"优先同材质且法线同向，未命中回退最近点"。缺的是：

- **射线段**：从 `P + N·cage` 沿 `−N` 射到 `P − N·cage`（一条段覆盖正反两侧），`tMax = 2·cage`；`epsilon = 1e-6 × meanEdge` 防止自交。
- **cage 单位**：建议 `cage = F × 低模平均边长`（`--bake-cage-ratio F`，默认 0.5，范围 0..5）。理由：`src/core/geom/deviation.cpp:120-137` 已经用"面平均边长 × cellScale"做尺度归一，同一套口径可复现；bbox 对角在手指/薄片上是错的（1 m 角色 → 1% = 10 mm，比指头还粗）。
- **门控顺序**（确定性级联，每一级都计数）：
  1. 材质门（若两侧都有 id 且 `materialGate`）+ 法线门 `dot(n, N) ≥ normalCosine`（n 为命中面几何法线）；
  2. 放宽材质门，只保留法线门；
  3. `closestPoint(P, maxDist=2·cage)` + 法线门；
  4. 仍无 → texel 无效，交给 dilation。

  绝不允许"无法线门的最近点"—— 那就是手指/薄片穿帮的来源（对侧表面的点更近）。
- **命中后的 UV**：用命中三角形的重心插值角 UV；**按 sampler 的 wrap 模式**采样（glTF 默认 REPEAT=10497；CLAMP_TO_EDGE=33071 也要支持），否则 UV 在 [0,1] 外的资产会采到黑边。

### 2.5 材质槽：三件事被混成一件

issue #19-10 的"按材质槽分别烘焙多套贴图"其实是三件独立的事：

- **采样源**按材质（每个 low texel 用自己面的材质去取高模贴图）—— 必需，且只需要一份 atlas；
- **输出按材质分图**—— 只有当 M10 #17 的"按材质分区 atlas"落地、各材质占据互不重叠的 UV 矩形时才有意义；否则每张图只有一部分 texel 有效，白白多花内存；
- **glTF 材质**按槽引用（`materials[i]` 各自引用同一批 baked texture + 自己的 factor）—— 这才是"材质槽"在 glTF 里的正确表达。

建议规格写成：**一份 atlas + 每通道一张图；每张图被多个 material 共享，材质差异留在 factor 里**；`--bake-split-by-material` 留到 M10 #17 之后再谈（并且必须与 #17 同一轮评审）。这条也解释了为什么 #19 的"多套贴图"在 M10 落地前不该进验收。

### 2.6 #19 的三条验收都不可执行

- "<3s"：没有机器规格（核数/频率）、没有高模规模、没有通道数。建议改成"在 CI 机器上，`--bake-res 2048`、单通道 baseColor、高模 156,800 三角形（`write_sphere(rings=200, segments=400)`），wall clock ≤ 8 s"，并把它放 **local-only 门**（仓库已有 5 道 local-only，`ARCHITECTURE.md:550-563`），因为时间门在 CI 上必 flaky。
- "UV 接缝无黑线/白线"：没有判据。应改成"对每个有效 texel，其所在 mip-1 texel 覆盖的 2×2 全部被填（mask 检查）+ 填充色不等于哨兵色"—— 纯 mask 可判，不需要渲染。
- "薄片/手指无脏斑"：需要一个专门夹具（两片相距 0.5×cage 的平行面，A 红 B 蓝，只以 A 为低模烘焙，断言输出中无蓝色 texel）。

### 2.7 "输入含贴图时自动开启 --bake-textures" 与仓库约定冲突

`effective_params` 的存在意义是"同 argv 可复现"（`src/cli/cli_report.cpp:1139-1146`），而"自动开启"让**同一份 argv 在不同输入上做不同的事**，还绕过了 flag 表（`--help` 里看不到这次到底烘没烘）。建议：默认关；要么显式 `--bake-textures`，要么 `--bake-textures auto`（Enum，`off|auto|on`），并在 `effective_params.bakeTextures` 回显 `"off"/"auto-on"/"on"`。这是决策点 D4。

### 2.8 #20 缺的两个硬约定

- **TBN 必须是"导出的那一份"**。法线贴图只有在"烘焙用的 (T,B,N)"与"引擎/查看器用的 (T,B,N)"一致时才对。glTF 的 TANGENT 是逐顶点 VEC4，而烘焙需要逐角（UV 缝两侧切线不同）。所以 M10 的接口必须同时给 `perCornerTangent` 与 `weldedVertexTangent`，**M11 消费 perCorner，导出消费 welded**。两边各自重算 = 缝上出现明暗跳变（正是 #18 背景里说的问题）。
- **镜像 UV 岛**：MikkTSpace 的 `w = ±1` 必须在导出时保留（#18 已写"把 w 纳入去重键"），否则镜像岛的法线贴图 G 通道反号。M11 的验收要包含一个"UV 镜像"夹具（把一个 UV 岛沿 u=0.5 镜像），断言镜像侧的 G 通道相对非镜像侧取反。

### 2.9 其它未写但会咬人的点

| 项 | 后果 | 建议 |
|---|---|---|
| `KHR_texture_transform` | 忽略它 → UV 缩放/偏移错，烘出来整体错位 | 检测到就**报 warning 并跳过该材质**（`bake_texture_transform_ignored`），不静默 |
| `KHR_texture_basisu`（KTX2） | stb 解不了 | 明确不支持，报错退出（不是 warning） |
| 源图是 JPEG | stb 支持；但 mimeType 要写真值 | `images[j].mimeType` 优先，缺失则嗅探魔数 |
| `baseColorFactor` 带 alpha / alphaMode | 烘出的 A 通道被 dilation 污染 | alpha 不参与 dilation（gutter 的 A=0），`alphaMode` 原样保留 |
| 贴图尺寸非 2 的幂 | glTF 允许；mip 由查看器生成 | 不强制 POT，但 `--bake-res` 只给 512/1024/2048/4096（与 `tools/uv_accept.py:40` 的 ladder 含 1536 不一致 → 决策点 D6） |
| 4K 内存 | 见 2.1 | 报告 `bake.bytes`，并在 4096 时打 warning |

---

## 3. 实施方案

### 3.1 文件清单与行数预算（R8 逐文件 ≤1500，且新 .cpp 必须进 CMake）

| 文件 | 类型 | 预估行 | 说明 |
|---|---|---:|---|
| `src/core/geom/surfacequery.h` | 新增 | 120 | 只读加速器声明（BVH + 两类查询） |
| `src/core/geom/surfacequery.cpp` | 新增 | 420 | 构建 + 射线 + 最近点 + 确定性平局 |
| `src/core/param/texturebaker.h` | 新增 | 200 | 值对象 + 一个入口函数 |
| `src/core/param/texturebaker.cpp` | 新增 | 520 | 光栅化 + TexelOwner + mask + 岛号 |
| `src/core/param/texturebaker_sample.cpp` | 新增 | 480 | 投射级联 + 通道采样 + 法线解码 + dilation |
| `include/AutoRemesher/TextureBaker` | 新增 | 1 | 一行 include 指向 texturebaker.h（R9 相对形式） |
| `src/cli/cli_textures.h/.cpp` | 新增 | 90/380 | stb 封装、PNG 编解码、文件命名、MTL 文本 |
| `src/cli/cli_gltf_textures.h/.cpp` | 新增 | 60/320 | 从 `GltfScene.json` 取 materials/textures/images，解码后回写 |
| `src/cli/cli_mtl.cpp` | 新增 | 180 | OBJ `mtllib` 与 `.mtl` 写出（避开 cli_mesh_io 的 149 行余量） |
| `src/cli/main.cpp` | 修改 | +60 | 编排：选通道、调 baker、传图给 writer |
| `src/cli/cli_args.cpp` | 修改 | +45 | 4 个 flag 的解析与守卫 |
| `src/cli/cli_internal.h` | 修改 | +10 | Options 字段 + 3 个新函数声明 |
| `src/cli/cli_mesh_io.cpp` | 修改 | +6 | `writeObj` 增加一个 `const std::string* mtllib` 参数 + 一行 `fprintf` |
| `src/cli/cli_gltf_scene.h` | 修改 | +12 | `GltfMeshOutput` 增加 baked 纹理指针（或由一个 `BakedTextures` 结构承载） |
| `src/cli/cli_gltf_scene.cpp` | 修改 | +4 | 在 writer 末尾调一次 `appendBakedTextures()`（实现放在新 TU） |
| `src/cli/cli_spec.cpp` | 修改 | +40 | 4 行 FlagSpec（放 Input / output 段） |
| `tools/check_boundaries.py` | 修改 | +8 | `ALLOWED_THIRD_PARTY_CLI` + 目录作用域判定 |
| `CMakeLists.txt` | 修改 | +4 | CLI 目标加 4 个 TU；并给 CLI 私有加 `thirdparty/stb` 的 include 根 |
| `cmake/core_sources.cmake` | 生成 | +3 | `python tools/gen_sources.py` |
| `thirdparty/stb/stb_image.h` 与 `stb_image_write.h` | 新增（vendored） | ~7k/~1.8k | 不计入 R8（`SIZE_DIRS` 只扫 src/core 与 src/cli，`tools/check_boundaries.py:106`） |
| `docs/cli-help.txt`、`docs/cli-contract.json`、`src/cli/cli_usage_generated.h` | 生成 | — | `gen_cli_spec.py --write` 与 `--write-inc` |
| `docs/cli-protocol.md` | 修改 | +80 | 新 `## Texture baking` 段（约定、flag、JSON 块） |
| `ARCHITECTURE.md` | 修改 | +10/-6 | 29 个转发头、依赖清单加 stb（仅 CLI）、门表加 bake |
| `ACKNOWLEDGEMENTS.html` | 修改 | +15 | stb 的 public-domain 声明 |
| `tools/gates/gen_bake_fixture.py` 与 `tools/png_probe.py` | 新增 | 220/150 | 夹具生成 + stdlib-only PNG 解码 |
| `tools/gates/manifest.json` 与 `.github/workflows/gates.yml` | 修改 | +12 | 注册新门（否则 `--check-coverage` 会红） |

**关键**：`src/cli/cli_report.cpp`（1475 行）一行都不加 —— `bake` 报告块在 `src/cli/main.cpp` 的结果 JSON 里拼（`main.cpp:800-874` 就是拼装处），或在新 TU 里提供 `std::string bakeJson(const BakeStats&)`。`cli_mesh_io.cpp` 只加 `mtllib` 一行（+6）。

### 3.2 接口签名

#### 3.2.1 `src/core/geom/surfacequery.h`（geom 层，param 可以 include 它）

```cpp
namespace AutoRemesher {

struct SurfaceHit {
    bool hit = false;
    double distance = 0.0;          // 射线：t（direction 单位）；最近点：欧氏距离
    double barycentric[3] = { 1.0, 0.0, 0.0 };
    size_t face = 0;
    Vector3 point;
    Vector3 normal;                 // 命中三角形的几何法线（单位）
};

// 只读加速器：build() 之后不再改状态，可被任意多线程并发查询。
// 确定性：单线程构建；分裂在等距时取较小 face 索引；
// 查询命中距离相等时返回 face 索引较小者，因此结果与线程数无关。
class SurfaceQuery {
public:
    bool build(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles,   // 必须是三角形
        std::string* error);

    // 从 origin 沿 direction（不必单位化）到 maxDistance，epsilon 加到入射距离上。
    SurfaceHit rayCast(const Vector3& origin, const Vector3& direction,
        double maxDistance, double epsilon = 0.0) const;

    // 距离 point 不超过 maxDistance 的最近点；找不到 hit=false。
    SurfaceHit closestPoint(const Vector3& point, double maxDistance) const;

    size_t triangleCount() const;
    size_t nodeCount() const;
    size_t bytesUsed() const;
};
}
```

构建成本：binned SAH（12 bin，最长轴），1M 三角形约 0.15–0.4 s、内存约 40 MB/1M 三角形；报告里回显 `bvhNodes` 与 `bvhBytes`。查询并行粒度：`parallel_for(blocked_range<size_t>(0, texels, 4096))`，每 texel 只写自己的槽位，**没有任何归约**（计数用每块局部数组，最后按块号串行合并）。

#### 3.2.2 `src/core/param/texturebaker.h`

```cpp
namespace AutoRemesher {

// 源贴图：8bit RGBA + 是否 sRGB。采样时按 LUT 转线性，省 4x 内存。
struct SourceImage {
    size_t width = 0, height = 0;
    std::vector<uint8_t> rgba;      // width*height*4
    bool srgb = false;
    const uint8_t* at(size_t x, size_t y) const;
};

// 输出：float RGBA，线性；第 0 行是 v=0（OBJ 约定，写 glTF 时翻转）。
struct BakeImage {
    size_t width = 0, height = 0;
    std::vector<float> rgba;        // width*height*4
    bool valid() const;
};

enum class BakeChannel { BaseColor = 0, Orm, Emissive, Normal, Count };

struct BakeMaterial {
    int texture[4] = { -1, -1, -1, -1 };   // 按 BakeChannel 序号索引 SourceImage
    double baseColorFactor[4] = { 1, 1, 1, 1 };
    double metallicFactor = 1.0, roughnessFactor = 1.0;
    double emissiveFactor[3] = { 0, 0, 0 };
    double normalScale = 1.0, occlusionStrength = 1.0;
    bool hasNormalTexture = false;          // 决定是否走 TBN 解码
};

struct BakeOptions {
    size_t resolution = 1024;
    double cageRatio = 0.5;       // × 低模平均边长
    int dilationPixels = 16;
    double normalCosine = 0.0;    // 法线门：cos 阈值（0 = 90 度）
    bool materialGate = true;
    bool bakeNormal = false;
    int threadBudget = 0;
};

struct BakeChannelStats {
    size_t coveredTexels = 0, rayHits = 0, materialRejected = 0,
        materialRelaxed = 0, normalRejected = 0, closestFallbacks = 0,
        unresolved = 0, dilatedTexels = 0, texelOverlaps = 0, outsideAtlas = 0;
};

struct BakeStats {
    size_t resolution = 0, lowTriangles = 0, highTriangles = 0;
    double seconds = 0.0, meanEdge = 0.0, cageDistance = 0.0;
    size_t bvhNodes = 0, bvhBytes = 0, outputBytes = 0;
    BakeChannelStats channels[4];
    bool normalBaked = false;
    std::string error;            // 只放"限制了什么"，不放大段文本
};

// 低模 = 将被写出的那份（角 UV、逐面材质）；高模 = 输入那份（三角形 + 角 UV）。
// 切线只对法线通道必需；空指针 = 没有（法线烘焙会被拒绝并报错，不静默降级）。
struct BakeRequest {
    const std::vector<Vector3>* lowVertices;
    const std::vector<std::vector<size_t>>* lowFaces;
    const std::vector<std::vector<Vector2>>* lowFaceUvs;
    const std::vector<Vector3>* lowNormals;
    const std::vector<int>* lowFaceMaterialIds;      // 可空
    const std::vector<Vector3>* lowCornerTangent;    // 逐角，M10 提供；可空
    const std::vector<double>* lowCornerSign;        // w = +1 或 -1
    const std::vector<Vector3>* highVertices;
    const std::vector<std::vector<size_t>>* highTriangles;
    const std::vector<std::vector<Vector2>>* highFaceUvs;
    const std::vector<Vector3>* highNormals;
    const std::vector<int>* highFaceMaterialIds;     // 可空
    const std::vector<Vector3>* highCornerTangent;   // 解码高模法线贴图用；可空
    const std::vector<double>* highCornerSign;
    const std::vector<SourceImage>* images;
    const std::vector<BakeMaterial>* materials;
};

bool bakeTextures(const BakeRequest& request, const BakeOptions& options,
    std::vector<BakeImage>* images,        // 按 BakeChannel 序号，未要求的留空
    BakeStats* stats);
}
```

### 3.3 算法步骤（精确顺序）

**阶段 A：低模光栅化（单线程，确定）**

1. 计算 `meanEdge`（面所有边的平均长度；退化边跳过）。空 mesh 直接报错。
2. 逐面、逐扇三角 `(0,k,k+1)`：取角 UV `(a,b,c)`，`det = cross(b-a, c-a)`；`|det| < 1e-18` 跳过。
3. 按 `uvcharts_internal.h:92-130` 的边函数写 texel：`sign = det > 0 ? 1 : -1`，`edge2 = |det| * res`。
4. 命中 texel：若空则写 `face, b1, b2`；否则 `++texelOverlaps`，并**保留 face 更小者**（不覆盖）。
5. UV 全在 [0,1] 外 → 该三角覆盖 0 texel（裁剪），计入 `outsideAtlas`。

**阶段 B：岛号（复用 param 内部实现）**

6. 调 `detail::measureUvLayoutTopology(*lowFaces, *lowFaceUvs, &tmpStats, &islandOfFace)`；每个 texel 的岛号取其 owner face 的岛号（`-1` 视为独立岛）。

**阶段 C：投射（TBB 并行，只读 BVH）**

7. 对每个有效 texel：`P = sum(b_i * V_i)`，`N = normalize(sum(b_i * N_i))`（长度 < 1e-12 时用面几何法线）。
8. 若烘法线：插值角切线得 `T`，做 `T -= N * dot(T, N)` 后单位化，`B = sign * cross(N, T)`；退化则用面 UV 梯度重建，仍退化则把该 texel 的法线通道写 (0.5, 0.5, 1) 并计入 `unresolved`。
9. `cage = cageRatio * meanEdge`；射线段 `O = P + N * cage`，方向 `d = -N`，`tMax = 2 * cage`，`epsilon = 1e-6 * meanEdge`。
10. 按 2.4 的四级级联取命中，命中后：
    - `uv_h = sum(b_i * uv_h_i)`（高模角 UV）；
    - 采样：texel 中心对齐后做 4 邻域双线性；wrap 模式由调用方按 sampler 归一（见 3.4）；
    - 逐通道按 2.1 的乘法规则写 `images[ch]`；
    - 法线：高模若有法线贴图，先用高模角 TBN 解码并乘 `normalScale`，再投影到低模 TBN，最后单位化写盘。
11. 未命中 → texel 无效（mask 0）。

**阶段 D：Dilation（串行，确定）**

12. 每个通道独立：`for (i = 0; i < dilationPixels; ++i)` 做双缓冲 8 邻域最近复制，只允许同岛扩散；平局取 `y*W+x` 最小。
13. 法线通道每轮复制后重新单位化，不参与均值。
14. 剩余空洞数写 `unresolved`（> 0 时报告 warning `bake_holes_remain`）。

**确定性核对**：A/B/D 串行且顺序固定；C 只读 BVH 并按下标写。因此 `--threads 1` 与 `--threads N` 的 PNG 字节应完全相同（stb 编码确定、无时间戳）。

### 3.4 坐标 / 色彩 / 尺寸约定（写进 `docs/cli-protocol.md`）

| 项 | 决定 |
|---|---|
| 内部行序 | 第 0 行 = v=0 |
| 写 GLB 图像 | 垂直翻转（glTF UV 原点在左上） |
| 写 OBJ/MTL 的 PNG | 不翻转（OBJ `vt` 原点在左下） |
| baseColor / emissive | sRGB 编码（解码时 8bit 转线性，输出时线性转 8bit sRGB） |
| ORM / normal | 线性，直接量化 |
| 法线编码 | `0.5 * n + 0.5`，+Y 向上（glTF / OpenGL），G 通道随 `w` 反号 |
| ORM 打包 | `R = AO`、`G = roughness`、`B = metallic`；occlusionTexture 与 metallicRoughnessTexture 指向同一张图 |
| alpha | baseColor 保留 A；gutter 的 A=0；不参与 dilation |
| 采样地址模式 | 读 sampler 的 `wrapS / wrapT`（REPEAT / CLAMP），默认 REPEAT |

### 3.5 GLB 回写的数据流（PNG bytes → bufferView + image）

```
bakeTextures() -> vector<BakeImage>（float）
  -> cli_textures::encodePng(img, sRGB?) -> vector<uint8_t>（stbi_write_png_to_func）
  -> appendBakedTextures(scene, images):
      1. 每个 PNG：bin 追加（4 字节对齐）-> bufferViews.push({buffer:0, byteOffset, byteLength})
         ※ 不写 target（target 只属于顶点/索引数据）
      2. images.push({bufferView: k, mimeType: "image/png", name: "<mat>_<ch>"})
      3. samplers.push({magFilter:9729, minFilter:9987, wrapS:10497, wrapT:10497})  或复用已有的
      4. textures.push({sampler: s, source: imageIndex})
      5. 目标 primitive.material = m；materials[m] 按 `3.4 挂纹理，保留 factor/alphaMode/doubleSided
```

要点：`buffers[0].byteLength` 必须同步更新（`src/cli/cli_gltf_scene.cpp` 的 `normalizeBuffers` 已经在维护它）；图像 view 不能带 `target`；GLB 里图像必须内嵌（无 uri）；文件名要 sanitize（把 `[^A-Za-z0-9._-]` 换成 `_`，冲突加 `_2`）。

### 3.6 OBJ + MTL 的数据流

```
OBJ 头部（在 usemtl 之前）：mtllib <out>.mtl        ← 仅当本次烘焙写了贴图
每个材质前：usemtl <name>                            ← 已有逻辑（cli_mesh_io.cpp:667-674）
MTL：
  newmtl <name>
  map_Kd   <out>_<mat>_basecolor.png
  map_Bump -bm <normalScale> <out>_<mat>_normal.png
  map_Ka   <out>_<mat>_orm.png        # AO 在 R 通道
  map_Pr   <out>_<mat>_orm.png        # PBR 扩展，读不到不致命
  map_Pm   <out>_<mat>_orm.png
  map_Ke   <out>_<mat>_emissive.png
```

诚实说明：Blender 的 OBJ 导入器对 `map_Kd` / `map_Bump` 稳定支持，`map_Pr` / `map_Pm` 属于 MTL PBR 扩展、不同版本行为不同，所以**验收只承诺 baseColor + normal + AO**，MR 标为 best-effort（写进 `docs/cli-protocol.md`，避免"导入 Blender 全对"这种无法兑现的承诺）。

---

## 4. 依赖、冲突与顺序

### 4.1 依赖图

```
M8 #13/#14 (cli_gltf_scene: 读 materials/textures/images + 写回)
     │  ← 提供高模 UV/贴图，以及 GLB 回写的容器
     ├── M11a #19 (baker 核心 + 颜色通道 + PNG 出)     ← 本轮 P0
     │        │
M10 #18 (geom/tangentspace) ──┴── M11b #20 (法线通道 + 回写)
M10 #17 (--uv-pack-by-material) ─── 只有它落地后，"输出按材质分图"才成立
M9  #16 (JOINTS_0/WEIGHTS_0) ────── 同一个 writeGltfScene，需约定属性写入是"表驱动"
M12 #21 (多 Mesh) ───────────────── 每节点一次 bake；baker 不得假设"整个文件一个 mesh"
M12 #22 (契约/GUI) ──────────────── 4 个 flag 的表/契约/help/GUI 暴露
```

### 4.2 明确冲突

1. **`src/cli/cli_gltf_scene.cpp` 是 M8 的进行中文件**（审查时未跟踪、正在被写）。M11 只允许"加一个调用点 + 在头里加一个结构指针"，实现全部放 `cli_gltf_textures.cpp`。任何对大段 JSON 拼装逻辑的改写都会和 M8 打架。
2. **#20 的 flag 链 vs #22**：`cli_spec.cpp`、`docs/cli-help.txt`、`docs/cli-contract.json`、`cli_usage_generated.h`、`cli_report.cpp` 都在 #22 的涉及文件里。但 `gen_cli_spec --check` 要求 parser 与表同步，所以 **flag 必须在引入它的同一轮里把表与生成物一起改**。结论：M11 自己改这 4 行并跑生成器；GUI（`gui/internal/job/params.go` 的 16 个 knob）留给 #22。
3. **M9 / M11 抢同一个 writer**：#16 要写 `JOINTS_0 / WEIGHTS_0`，#20 要写 `TANGENT`，M11 要写 `material`。建议 M8 的 `writeGltfScene` 用"属性表 + 材质表"两段式，M9 / M11 只是往表里加行；否则三家的 diff 会在同一函数里互相覆盖。
4. **`writeObj` 的 hybrid UV**（见 1.3）与烘焙的角 UV 冲突：烘焙开启时强制 `writerMode = "corner"`（`src/cli/main.cpp:539`），并在报告里把 `uvMode` 写成 `corner`。这会改变该次运行的 OBJ 字节（相对不烘焙的同参运行），属于**可接受且必须声明**的差异。
5. **`roundCoverage` 不能加 `"M11"`**（`tools/smoke_contract.py:131-133`）；只能给 flag 标 `"since": "M11"`。

### 4.3 建议顺序（每步可独立合并）

1. **D0 决策（lead）**：D1 输出浮点还是 uint8（2.1）；D2 stb 是否 vendored（3.1）；D3 cage 单位与默认（2.4）；D4 `--bake-textures` 是否允许 auto（2.7）；D5 4096 是否进 P0；D6 `--bake-res` 是否含 1536；D7 公共转发头是否真的加（issue 要，但会扩大公共面）。
2. **S1**：`geom/surfacequery` + 自测（先用探针程序，或直接靠 S3 的 gate 覆盖）。只动新文件与 `cmake/core_sources.cmake`。
3. **S2**：`param/texturebaker`（光栅 + 投射 + 膨胀，先只做 BaseColor）；`include/AutoRemesher/TextureBaker`；`check_boundaries` 的 stb 作用域规则与 stb vendored；`cli_textures`（PNG 编解码）。
4. **S3**：CLI 接线（4 个 flag + 生成物 + `bake` 报告块 + `mtllib` / MTL）与新门 `gen_bake_fixture`。**这是 #19 的可交付点**。
5. **S4**：#20 颜色回写（GLB images / textures / materials），依赖 M8 的 writer 已合入。
6. **S5**：#20 法线通道，依赖 M10 的 `geom/tangentspace`；同时把 `TANGENT` 导出纳入。
7. **S6**：#22 补 GUI knob 与契约复审。

---

## 5. 测试与门禁

### 5.1 精确命令（按依赖顺序）

```bash
# 0) 只读结构门（随时可跑，当前应 0 违例）
python tools/check_boundaries.py .
python tools/gen_sources.py --check
python tools/check_targets.py

# 1) 契约面（新增或改动 flag 后必须绿，这几条互为因果）
python tools/gen_cli_spec.py --check
python tools/gen_cli_spec.py --write-inc        # 改了表之后
python tools/gen_cli_spec.py --write            # 改表后重写 help 与 contract.flags
python tools/smoke_contract.py build/cli/dist/autoremesher.exe --check-help docs/cli-help.txt
python tools/check_docs.py

# 2) 既有二进制门（lead 串行构建后）
python tools/gates/run.py --gate glb-quads --bin build/cli/dist/autoremesher.exe
python tools/gates/run.py --gate smoke --gate contract --bin build/cli/dist/autoremesher.exe
python tools/gates/run.py --check-coverage      # 新门注册后必须仍然全绿

# 3) 新烘焙门（本轮新增）
python tools/gates/gen_bake_fixture.py --exe build/cli/dist/autoremesher.exe

# 4) 确定性（本机，非 CI）
python tools/gates/gen_bake_fixture.py --exe ... --threads 1 --keep build/bake/t1
python tools/gates/gen_bake_fixture.py --exe ... --threads 8 --keep build/bake/t8
# 断言：两侧的 *.png / *.obj / *.glb 逐字节相同（sha256 相同）

# 5) 不回归
python tools/gates/run.py --gate anchors --asset <外部 .obj>   # local-only
```

> 注意：`tools/uv_accept.py` 需要仓库外 .obj 资产（local-only）；本报告不把它列为 M11 的门，但**UV 布局语义若被 M11 改动**就必须跑它 —— 而第 7 节明确不改 UV 布局。

### 5.2 夹具构造（仓库没有任何 .glb，也没有任何贴图）

仓库的既有范式是"**门自己造夹具**"：`tools/gates/gen_glb_fixture.py:10-15` 用 `smoke_cli.write_sphere` 写球再让 CLI 自己产出 GLB，`tools/glb_quads.py:21-52` 用纯标准库读 GLB。M11 照抄这个范式，**不往仓库塞二进制资产**。

**夹具 1：UV 斜坡 GLB（一次抓住翻转 / 偏移 / 缩放）**

- `write_sphere(rings=96, segments=192)`（约 36k 三角形）取位置与法线；
- 球面 UV：`u = theta / 2pi`、`v = phi / pi`；
- 贴图 256×256 PNG，`R = u`、`G = v`、`B = 0.5`（sRGB 编码）——用 `zlib` 手写 PNG（见下）；
- 组装 GLB：POSITION / NORMAL / TEXCOORD_0 + indices + 1 material + 1 image（bufferView，**不带 target**）+ 1 sampler + 1 texture；
- 断言：重拓扑并烘焙后，对任意有效 texel，其颜色 `(R, G)` 必须约等于该 texel 自己的 `(u, v)`（容差 3%）。**V 翻转会让 G 约等于 1-v，u/v 互换会让 R 约等于 v —— 两种常见错误都被这一条抓住**。极点附近（`v < 0.02` 或 `v > 0.98`）跳过。

**夹具 2：双面薄片（cage 与法线门的判据）**

- 两片 1×1 平面，法线都朝 +Z，间距 0.5×cage，A 面贴纯红、B 面贴纯蓝；
- 以 A 为低模，`--bake-cage-ratio` 取 0.5 与 5 各跑一次；
- 断言：输出中**没有任何蓝色 texel**（`B > 0.9 且 R < 0.1`）；`bake.hits.materialRejected` / `normalRejected` 非零；把 `--bake-cage-ratio` 调到 5 时允许出现蓝 texel，但必须被计数（"cage 过大"要有可观测证据，而不是静默穿帮）。

**夹具 3：单向斜坡法线（定 +X / +Y 符号）**

- 球面沿 `+u` 方向做锯齿位移（一半经度），沿 `+v` 方向做锯齿位移（另一半）；
- 低模用光滑球，烘法线；
- 断言：在 `+u` 位移区 `mean(R) > 0.55`；在 `+v` 位移区 `mean(G) > 0.55`；全图 `mean(B) > 0.9`、每个 texel 的 `|n|` 落在 [0.98, 1.0]。这同时验证了 OpenGL +Y 约定与单位化。

**夹具 4：镜像 UV 岛（G 通道反号）**

- 把一个 UV 岛沿 `u = 0.5` 镜像（对应低模镜像拓扑）；
- 断言：镜像侧相对非镜像侧的 G 通道均值反号（这是 #18 要求"w 进入去重键"的验收对应项）。

**PNG 编解码（stdlib only，无 PIL / numpy）**

```python
import struct, zlib

def png_rgb(w, h, rows):                        # rows: list[bytes]，每行长度 3*w
    raw = b"".join(b"\x00" + r for r in rows)   # filter 0
    def chunk(t, d):
        return (struct.pack(">I", len(d)) + t + d
                + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF))
    header = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", header)
            + chunk(b"IDAT", zlib.compress(raw, 9))
            + chunk(b"IEND", b""))
```

读取侧（验收用）同理：解析 `IHDR` 后逐行反滤波，约 120 行，放 `tools/png_probe.py`；断言只需要 mask、mip-1 覆盖和少量探针 texel。

**mip 渗色的判据（不需要渲染器）**

- 在读出的 RGBA 上重建 level-1（2×2 box）；对每个 level-0 有效 texel，检查它所属 level-1 texel 的 2×2 源块**全部非空**（哨兵色检测）；
- 任一不过就报 `insufficient dilation at (x,y)`，并打印该处的 island id。默认 16 px 在 1024 / 2048 下必然通过；把 `--bake-dilate 1` 作为负例（必须红）写进门里，防止门本身失效。

### 5.3 门注册（否则 --check-coverage 会红）

`python tools/gates/run.py --check-coverage` 要求任何 `ci: true` 的门都被 `.github/workflows/gates.yml` 里某次 `run.py` 调用选中。所以新门要么标 `"ci": "local"`（时间类），要么同时改 manifest 与 workflow。建议：`gen_bake_fixture` 标 `ci: true`（结构断言，快），计时断言单独走 local-only。

---

## 6. 风险清单（概率 × 影响，降序）

| # | 风险 | P | I | 缓解 |
|---|---|---|---|---|
| R1 | **R8 溢出**：`src/cli/cli_report.cpp` 1475/1500、`src/cli/cli_mesh_io.cpp` 1351/1500、`src/core/pipeline/autoremesher.cpp` 1481/1500 | 高 | 高（门直接红，阻塞合并） | 报告块放 `main.cpp` 或新 TU；MTL 放 `cli_mtl.cpp`；pipeline 一行不改 |
| R2 | **与 M8 并发改同一文件**（`cli_gltf_scene.cpp` 未跟踪、正在写） | 高 | 高（丢工作 / 冲突） | 只加一个调用点与一个结构字段；实现进 `cli_gltf_textures.cpp`；合并前对齐 |
| R3 | **V 翻转 / sRGB 双重编码** | 高 | 中（资产在 Blender 里明显错） | 夹具 1 一条断言同时抓翻转与缩放；编码路径单点（`cli_textures::encodePng`） |
| R4 | **TBN 与 M10 不一致**（各算一份）导致法线缝跳变 | 中 | 高 | 冻结 `geom/tangentspace` 的 per-corner 接口；M11 只消费不实现；夹具 4 |
| R5 | **Dilation 跨岛串色** | 中 | 中 | 最近复制 + 岛号门控；mip-1 全覆盖断言 |
| R6 | **cage 过大导致对侧采样**（手指 / 薄片） | 中 | 中 | 四级级联 + 夹具 2；报告给四级计数 |
| R7 | **`roundCoverage` 加 `"M11"` 打红 contract 门** | 高 | 中（易犯的低级错） | 只写 `"since": "M11"`；写进评审清单 |
| R8 | **stb 白名单全局化**，core 也能 include 图像库 | 中 | 中（架构承诺被悄悄打破） | `ALLOWED_THIRD_PARTY_CLI` + `location.startswith("src/cli/")`；再加一条"core 引用 stb 必须红"的反向测试 |
| R9 | **4096² 内存**（float 输出 1.07 GB 加源图） | 中 | 高（OOM / 交换） | 默认 2048；4096 需显式请求并报告 `bake.bytes`；或输出降 uint8（D1） |
| R10 | **glTF 结构不合规**（图像 view 带 target、bufferView 越界、byteLength 未更新） | 中 | 中 | 写回集中在一处；验收脚本按规范断言（图像 view 无 `target`、`buffers[0].byteLength` 覆盖最大偏移） |
| R11 | **anchors 字节漂移**：无条件写 `mtllib` | 中 | 中（回归门红） | `mtllib` 仅在有贴图时写；烘焙关闭时输出必须逐字节不变 |
| R12 | **材质名 sanitize 冲突**（两个名字映射到同一 PNG） | 低 | 中（覆盖文件） | 冲突加后缀并在 `bake.files` 报告 |
| R13 | **`KHR_texture_transform` / KTX2 被静默忽略** | 中 | 中（整体错位） | 检测后 warning 并跳过；KTX2 直接报错 |
| R14 | **"自动开启"改变缺省行为** | 中 | 中（同 argv 不同产物） | 默认 off，auto 需显式（D4） |
| R15 | 计时门在 CI 上 flaky | 高 | 低 | 计时只进 local-only |
| R16 | OBJ 的 hybrid UV 与烘焙角 UV 不一致 | 中 | 中（烘对了导错了） | 烘焙时强制 `writerMode = "corner"` 并在报告回显 |

---

## 7. 非目标 / 不做清单（明确写进 PR，防止审查跑偏）

1. **不做 GPU / CUDA / OpenCL 烘焙**：纯 CPU + TBB，与 `--threads` 共用同一套调度。
2. **不改 UV 布局算法**（`uvunwrap` / `uvcharts_pack` / `uvtransfer` 一行不改）。UV 质量问题属于 M10 #17 / #18；M11 只是 UV 的消费者。
3. **不改 `AutoRemesher` 管线的公共 API**（不加 setter，不改 `remeshed*` 访问器）；烘焙由 CLI 用现有访问器驱动。若最终决定加 `include/AutoRemesher/TextureBaker`，也只新增转发头，不动现有 28 个。
4. **不重写 `writeGlb()`**：M8 的 `writeGltfScene` 是唯一写回入口；`writeGlb` 保持现状（OBJ 输入的旧路径）。M11 不改单节点 / 单 primitive 的既有行为。
5. **不引第三个图像库**：只允许 stb（若 D2 决定引入）或自写 PNG 编解码；不引 libpng / zlib-ng / OpenImageIO。
6. **不往仓库提交任何 .glb / .png / .obj 资产**：夹具一律由 `tools/gates/*.py` 现场生成（与 `gen_glb_fixture.py` 同一范式）。
7. **不支持**：KTX2 / basisu、UDIM / 多 tile UV、`KHR_texture_transform` 的完整实现（检测后跳过）、OBJ 输入端的 mtllib 贴图读取（属 #13）、多 Mesh 节点分预算（属 #21）。
8. **不改 `docs/cli-contract.json` 的 `roundCoverage` 键集合**（只加 flag 的 `since`），不改 `REQUIRED_ROUNDS`。
9. **不动 `tools/uv_accept.py` / `glb_quads.py` / `smoke_cli.py` 的既有断言**；新门单独成文件。
10. **不改 `--output-format` 的语义**（OBJ 仍然总是写，GLB 是附加产物），`<out>.glb` 的取名规则不变（`src/cli/main.cpp:563-570`）。
11. **不把烘焙结果塞进 `uvStats`**：新开 `bake` 块，避免把"布局质量"与"烘焙产物"两个量混进一个 schema。
12. **不改 `src/core/pipeline/autoremesher.cpp`（1481/1500）**：若确实需要新字段，先按 WS1-B 的下沉方案另开一轮。

---

## 附：审查中确认的"现状"数字（供 lead 对表）

```
python tools/check_boundaries.py .
  checked 80 files under src/core + src/cli; 28 forwarding headers (28 relative)
  80 files under R8 scope; largest src/core/pipeline/autoremesher.cpp 1481 lines
  R10: 41 CMake source entries, 41 .cpp on disk, 0 ghost, 0 missing
  checked 108 files, 0 violation(s)
```

（审查时刻另有 M8 的未跟踪文件，未计入上述 80 / 41；合并后需重跑。）
