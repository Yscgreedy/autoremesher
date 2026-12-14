# M8 审查报告

> 状态：2026-11 快照 / 对应 `e825b58` + 在飞改动 / 历史记录

> 范围：issue #13（GLB/glTF 2.0 场景图导入 + OBJ 原始 UV/MTL）、issue #14（GLB 导出重构）。
> 性质：只读审查。未改动任何被跟踪文件，未构建。允许的只读工具已实跑（见 §1.5 与 §5.4）。
> 基线：git HEAD `e825b58` + 工作树未提交改动（见 §1.0），本机 2026-11-30。

## 0. 结论先行

1. **两条 issue 的现状描述基本准确，但有 3 处必须改写**：#13 的"第 182 行跳过 `vt`"实为"整 token 跳过"（`cli_mesh_io.cpp:181-183`）；#14 的"去重键含 materialId"与它自己"AR_quads 一份角列表"、与 `tools/glb_quads.py:55-74` 的读法互相冲突；#14 的"skins/joints/inverseBindMatrices/animations 100% 透传"在 M8 单独不成立（glTF 要求 `node.skin` 指向的 mesh 带 `JOINTS_0/WEIGHTS_0`，那是 #16 的产出）。
2. **M8 不是从零开始**：工作树已有未提交的 `src/cli/cli_json.{h,cpp}`（89 + 597 行，已在 `CMakeLists.txt:346` 登记）与 `src/cli/cli_gltf_scene.h`（108 行，无 `.cpp`、无人 include）。正确动作是"接续 + 修正接口"，**不要重写 JSON DOM**。
3. **导出侧的正确形态是"一套共享顶点 accessor + 每 primitive 独立 indices"**：材质只决定面归哪个 primitive，**不进顶点键**。这样 `AR_quads` 仍只有一份角列表，`tools/glb_quads.py` 的契约不动，顶点数下降靠 weld 而不是靠拆 accessor。
4. **M8 的 skin 合同必须写成"文档级透传 + 目标节点解绑"**：保持 `skins[]`（含 `inverseBindMatrices`/`skeleton`）、`animations`、`materials/textures/images/samplers` 原样，只摘掉被替换节点上的 `skin` 并告警；#16 补上 `JOINTS_0/WEIGHTS_0` 后自动复绑。
5. **预算可行，但必须删旧代码再谈新增**：删掉 `writeGlb`（`cli_mesh_io.cpp:769-1041`，273 行）后该文件 1351→1078，vt/.mtl 就地加约 140 行仍有余量；新模块单文件估 ~1400 行，**必须拆成读/写两个 TU**，否则 #16/#18/#21 立刻撞 R8。`cli_report.cpp` 已 1475/1500，#22 的 `asset_preservation` 块现在放不进去。
6. **现有验收命令本身有 bug**：`--output out.glb --output-format glb|both` 时 OBJ 先写到 `out.glb`，随后被 GLB 的 rename 覆盖；`main.cpp:594` 再把 GLB 当 OBJ 读回，而 `loadObjPolygons` 无条件 `return true`（`cli_mesh_io.cpp:357`），于是报告的 exported/uvStats 块基于空网格。M8 必须修这个路径碰撞，否则 #13 的验收命令跑出来的数字是假的。

## 1. 现状核实

### 1.0 工作树快照（审查开始时的真实状态）

| 路径 | 状态 | 证据 |
|---|---|---|
| `src/cli/cli_json.h` / `cli_json.cpp` | **未跟踪、已实现**（89 + 597 行，有序 JSON DOM，保留 number 原文 token） | `git status --porcelain`；`cli_json.h:31-85`；`cli_json.cpp:160-499` |
| `src/cli/cli_gltf_scene.h` | **未跟踪、只有头**（108 行，声明 `GltfScene/GltfMeshTarget/GltfMeshOutput` + 4 个函数） | `cli_gltf_scene.h:37-104`；无 `cli_gltf_scene.cpp`；全仓无 include |
| `CMakeLists.txt` | **已修改**（+`cli_json.cpp`，未提交） | `git diff CMakeLists.txt` → `CMakeLists.txt:346` |
| `audit/issue-inbox/` | 未跟踪（lead 抓取） | `git status` |

含义：M8 的"新增模块"实际上已有一份地基，审查与实施都应基于它；把它当成"新文件"重写会丢掉 686 行已验证的解析器。

### 1.0b 审查期间（T1 ≈ 17:56）的并发变动

本报告 §1.3 / §1.4 / §3.10 的行号与"现状"以 **T0 = HEAD e825b58 + 上表快照**为准。审查进行中工作树被并行推进（非本审查所为），T1 实测：

| 变动 | 证据 |
|---|---|
| 新增 `src/cli/cli_gltf_scene.cpp`（1053 行）、`src/cli/cli_gltf_export.cpp`（480 行），均已在 `CMakeLists.txt:347-348` 登记 | `git status`；`wc -l`；`check_targets` 44/44 |
| `cli_internal.h` 的 `loadObj` 已加 `faceCornerUvs` / `mtlLib` 两个尾部参数 | `git diff src/cli/cli_internal.h` |
| `main.cpp` 已重写 GLB 输出段：`glbPath` 由 `options.output` 推导（`main.cpp:604-621`）、`writeGltfScene`（`:671`）、读回改用 `readGlbMeshPolygons`（`:697`） | `git diff --stat`（main.cpp +174） |
| `writeGlb` **仍在**（`cli_mesh_io.cpp:847`，因前置插入从 769 挪到 847，位移 +78）；`cli_mesh_io.cpp` 已 1429 行 | `grep`；`check_boundaries` |
| 头文件 119 行：新增 `readGlbMeshPolygons`；**没有** `worldMatrix / surfaceArea / GltfWriteStats` | `cli_gltf_scene.h:37-111` |
| 已出现夹具 `audit/fixtures/{cube_uv.obj, skinned_multi_material.glb}` 与 `audit/tmp/out.glb` | `ls` |
| T1 门状态：85 文件 0 违例；R10 44/44；R8 最大仍是 `autoremesher.cpp` 1481 | `check_boundaries` / `check_targets` |

对报告结论的影响（三条）：

1. §1.3 的两个缺陷里，**路径碰撞形状上已被 T1 的 `main.cpp:604-621/697` 处理**（本审查未复核其正确性，只记录变化）；`--output-format glb|both` "都写 OBJ" 的语义仍是老样子，G4 仍需 lead 定夺。
2. **`writeGlb` 未删 → `cli_mesh_io.cpp` 1429/1500，只剩 71 行余量**：§3.1 的"删 writeGlb 腾出 281 行"从建议变成了**当前最紧的预算约束**，风险 R3 应上调。
3. 头文件没有 `worldMatrix` / `surfaceArea` / `GltfWriteStats`：§3.2 的这三项（骨骼方向的坐标系、M12 的预算依据、验收要报的顶点下降比例）仍是缺口，`--check-only` 因此也给不出可核对数字。

### 1.1 issue #13 主张 → 证据 → 判定

| # | 主张 | 证据 | 判定 |
|---|---|---|---|
| 13-a | `main.cpp` 写死 `loadObj(options.input,...)` | `main.cpp:108-113`；全仓只有这一个 `loadObj` 调用点；无任何魔数/扩展名分派（`0x46546C67` 只在 `cli_mesh_io.cpp:1156/1298`，属 skin-map 路径） | **准确** |
| 13-b | `loadSkinningFromGlb` 只取 `JOINTS_0/WEIGHTS_0` 与子节点 `translation` | `cli_mesh_io.cpp:1183-1186`（两个 key）、`:1254-1261`（`skins[0].joints`）、`:1262-1281`（`children[0].translation`） | **准确**，且比 issue 更糟（见 1.4） |
| 13-c | 丢弃 nodes 层级 / TRS / `matrix` / `inverseBindMatrices` / `skeleton` / animations / materials / textures / images | 这些字段名在 `cli_mesh_io.cpp` 全文 0 命中；解析只走 `jsonIntField/extractJsonArray/numberArray`（`:1113-1149`） | **准确** |
| 13-d | `loadObj` 第 182 行直接跳过 `f v/vt/vn` 的 `vt` | `cli_mesh_io.cpp:181-183` 是"跳过斜杠之后整段 token"，注释自述 "Skip the texture / normal suffixes"；`vt` 行本身没有分支（`:115-126` 只认 `usemtl/g/o/v `） | **部分**（结论对，行号/措辞偏差） |
| 13-e | 未解析 `mtllib`/`.mtl` | 全仓 `mtllib` 0 命中；只有 `usemtl`（`cli_mesh_io.cpp:115-118`）与写出方向（`:667-674`） | **准确** |
| 13-f | 必须 `.obj` + `--skin-map model.glb` 强行对齐顶点数 | `main.cpp:154-162` + `cli_mesh_io.cpp:1209-1214`（`jCount != expectedVertices` 直接报错），`expectedVertices` 来自 OBJ（`main.cpp:155`） | **准确** |
| 13-g | 验收"`check_boundaries` 0 违例（R8/R10）"可执行 | 实跑：83 文件 0 违例、28/28 相对形式、R10 42/42、`gen_sources` 36 up to date | **准确**（当前） |
| 13-h | 验收"现有 OBJ 回归锚点输出**字节级**不变" | 仓库的锚点门是 `tools/eqcheck.py`：计数与面表精确、坐标 1e-6（`eqcheck.py:11-17,41`），因为核心 `/fp:fast`，字节 hash 不可用 | **不准确**（口径需改写，见 G6） |

### 1.2 issue #14 主张 → 证据 → 判定

| # | 主张 | 证据 | 判定 |
|---|---|---|---|
| 14-a | `writeGlb` 在 769–1041 行 | `cli_mesh_io.cpp:769-1041`（含 `glbJsonNumber` 在 `:761-767`） | **准确** |
| 14-b | 硬编码单节点 `"nodes":[{"mesh":0,"name":"autoremesher"}]` | `cli_mesh_io.cpp:944`；`scenes:[{nodes:[0]}]` 在 `:943` | **准确** |
| 14-c | 每个 corner 无条件 push 新顶点（约 4×F） | `cli_mesh_io.cpp:809-829`（`base = positions.size()`，每角一 push）；实测 `build/req20261117/acc_b.glb`：6354 faces → 25424 POSITION = **4.00×** | **准确** |
| 14-d | 未按 `remeshedFaceMaterialIds` 拆多 primitive | `cli_internal.h:385-394` 与 `cli_mesh_io.cpp:769-778` 签名里都没有材质参数；`main.cpp:573-574` 也不传 | **准确**，但漏前提：id 只有在 `--material-boundaries` 时才非 -1（`main.cpp:218-219` → `autoremesher.cpp:202,888-892`），否则空表 → 永远单 primitive（见 G8） |
| 14-e | 导出进 Unity/Unreal/Blender 顶点膨胀 3–4 倍 | 机制成立（4×F vs V），但仓库无外部 DCC/validator，未实测 | **机制准确、倍数未验证** |
| 14-f | `AR_quads` 记录无损四边面角计数与索引 | `cli_mesh_io.cpp:951-959`（`note/faces/quads/faceSizesAccessor/faceCornersAccessor/triangles`），语义是"与 POSITION 同一角展开列表"（`:828`） | **准确**，但 14 的材质去重键会破坏它（G3） |
| 14-g | 验收"`tools/glb_quads.py` 仍可无损还原四边面列表" | `glb_quads.py:55-74` 只按 `faceSizes` 切 `faceCorners`；`:111` 只比较**每面角数**，不比索引 | **准确且强于 issue 预期**：weld 后依然过，但需要新增"位置级"比对（§5.3） |

### 1.3 现有 `writeGlb` 的确切结构

**JSON 成员顺序**（`cli_mesh_io.cpp:939-986`，顺序即源码顺序，无空白）：

```
asset{version:"2.0", generator:"AutoRemesher <ver>+<git>"}
scene:0
scenes:[{nodes:[0]}]
nodes:[{mesh:0, name:"autoremesher"}]
meshes:[{ name:"autoremesher",
          primitives:[{attributes:{POSITION[,NORMAL][,TEXCOORD_0]}, indices, mode:4}],
          extras:{AR_quads:{note, faces, quads, faceSizesAccessor, faceCornersAccessor, triangles}} }]
accessors[]
bufferViews[]
buffers:[{byteLength}]
```

**accessor 布局**（下标由 `nextAccessor` 顺序推得，`:905-936`）：

| idx | 内容 | type | componentType | 备注 |
|---|---|---|---|---|
| 0 | POSITION | VEC3 | 5126 | 带 min/max（`:877-886`） |
| 1 | NORMAL（有则） | VEC3 | 5126 | |
| 1 或 2 | TEXCOORD_0（有则） | VEC2 | 5126 | 无 min/max（`:914-930`） |
| 末三 | indices / faceSizes / faceCorners | SCALAR | **5125 UNSIGNED_INT** | `:931-936` |

**bufferView 布局**：与 accessor 一一对应、同序（`:861-903`），每块 4 字节对齐、无 `byteStride`、accessor 无 `byteOffset`；`target` 只有 indices 用 34963，**faceSizes/faceCorners 被误标 34962**（`:982-984`，合法但语义错，新写器应不发 target 或标对）。BIN 尾部 4 字节零填充（`:937`），JSON chunk 空格填充（`:991-993`），总长 `12+8+json+8+bin`（`:993`）。

**`AR_quads` 语义**：`faceSizes` 按面序（角数 <3 的面**整面跳过**，`:799-800`，此时面序与源面序不再一一对应）；`faceCorners` 是**角展开后的顶点下标**，因为角展开使"角序号 == 顶点序号"，所以它退化成 `0..N-1` 的连续序列（`:828`）。这一点是新写器最容易被破坏的不变量。

**两个现存缺陷（都在 #14 的改动面上）**：
- **OBJ/GLB 路径碰撞**：`main.cpp:540` 无条件先写 OBJ 到 `options.output`；`main.cpp:563-570` 若 `options.output` 以 `.glb` 结尾，`glbPath` 就等于同一路径，`:573-579` 的 GLB rename 把它覆盖；`:594` 再读回时拿到的是 GLB 字节，`loadObjPolygons` 空转后 `return true`（`cli_mesh_io.cpp:357`），于是 `haveExported = true` 而 `exportedStats/uvStats` 全是空网格。**#13 的验收命令 `--output out.glb` 正好踩这条路径。**
- `--output-format` 语义重叠：`glb` 与 `both` 今天都写 OBJ+GLB（`main.cpp:540` 无条件写 OBJ），文档也这么写（`docs/cli-protocol.md:43`），需要 lead 定夺是否收紧（G4）。

### 1.4 `loadSkinningFromGlb`：能解析什么、丢了什么

**能解析**：GLB 容器（`:1156-1181`）、第一个出现的 `"JOINTS_0"`/`"WEIGHTS_0"` 键（`:1183`）、对应 accessor 的 `bufferView/componentType/count/byteOffset`（`:1199-1208`）、bufferView 的 `byteOffset/byteStride`（`:1215-1219`）、4 个影响（`:1234-1252`）、`skins[0].joints`（`:1254-1259`）、每个 joint 节点 `children[0].translation`（`:1262-1281`）。

**丢掉的**：`POSITION/NORMAL/TEXCOORD_0` 本身、`scenes` 与节点层级（只走一层 `children[0]`）、TRS 的 `rotation/scale/matrix`、`inverseBindMatrices`、`skeleton`、`animations`、`materials/textures/images/samplers`、`primitive` 归属（多 primitive 时取首个）。

**四个具体缺陷**（新模块必须避免，不能沿用）：
1. **全 JSON 首次命中**：`jsonIntField(json,"JOINTS_0")`（`:1183` → `:1113-1127`）字符串搜整篇 JSON，多 mesh/多 primitive 文件取到的不一定是目标 mesh，且不校验 `type=="VEC4"`。
2. **顶点数硬相等**：`:1209-1214` 要求 `count == OBJ 顶点数`，这就是"必须先拆 OBJ"的根因。
3. **骨骼方向不在同一坐标系**：方向取 `children[0].translation`（局部平移，无父 rotate），而顶点在 mesh 局部空间；两者相加会让 `MotionGuidance`（`src/core/field/motionguidance.cpp:472`）拿到错帧的方向。
4. **静默兜底**：无 `skins` 时 `jointCount = maxJoint+1`、方向全 `(0,1,0)`（`:1260-1261`），报告里没有任何字段说明"方向是猜的"。

### 1.5 资产与门禁现状

- **0 个被跟踪的网格夹具**：`git ls-files` 里 `.glb/.gltf/.mtl` 全为空，`.obj` 同为 0（`tools/gates/gen_glb_fixture.py:5-6` 自己也这么写）。
- 本机有 3 个**未跟踪**的 `build/req20261117/*.glb`（generator = `AutoRemesher 1.2.0+1.2.0-83-g8a1dccb-dirty`）。**不能当夹具**：不入库、不可复现、且是旧版写器产物。
- 现有 GLB 相关门只有一道：`glb-quads`（`tools/gates/manifest.json:196-220` → `tools/gates/gen_glb_fixture.py`，内部用 `smoke_cli.write_sphere` + `glb_quads.py --compare`）。它只覆盖"OBJ→GLB 的 AR_quads 与面表"，**完全不覆盖 GLB 输入**。
- 锚点门是 `anchors`（`manifest.json:441-462` → `tools/eqcheck.py --check`，7 个 case，全部 OBJ、无 `--output-format glb`，`eqcheck.py:59-67`）。**GLB 路径今天没有任何回归锚点。**
- 文档漂移已存在：`ARCHITECTURE.md:70` 写 "73 flag / 72 Options / 5 TU"，`gen_cli_spec.py --check` 实测 **71 flag / 53 pushed / 46 keys**，help 210 行 15077 字节。任何 M8 文档改动必须重新测数，不能照抄。

## 2. 规格缺口与矛盾（可验收性问题）

| 编号 | 问题 | 严重度 | 建议改写 |
|---|---|---|---|
| **G1** | #14 "skins/joints/inverseBindMatrices/animations **100% 透传**" 与 "替换目标 mesh 的 primitives" 互斥：新 primitive 没有 `JOINTS_0/WEIGHTS_0`（#16 才有），而 glTF 规定带 `skin` 的节点其 mesh 必须有蒙皮属性。二者只能选一个"100%" | **高** | 拆成两句：**文档级**（`skins[]`、`animations[]`、`materials/textures/images/samplers`、其它 mesh/node）100% 原样；**目标节点**的 `skin` 在 M8 解绑并告警，由 #16 复绑。验收改为"`skins/animation/material/texture` 子树 JSON 相等 + 输出 `skin_detached` 警告出现一次"。 |
| **G2** | #14 "顶点数下降 ≥50%" 没有指明 UV 打包模式。`--uv-pack-items face` 下每面自成 chart、每角 UV 都不同 → weld 退化为 0 收益；`--uv-mode corner` 在 seam 处必然分裂 | **高** | 附条件：**在 `--uv-mode vertex`（或默认 chart 打包）的球夹具上**，posCount ≤ 0.35×(4F)；并给出 `corner` 模式的实测值作为信息项，不作门。 |
| **G3** | #14 去重键 `(vertexId, normalQ, uvQ, materialId)` 里的 materialId 是错的：材质是**面**属性；进键会让同一 (pos,uv) 在不同材质下生成两份顶点，迫使每 primitive 自己的 POSITION accessor，从而**破坏 `AR_quads` 的"与 POSITION 同一列表"契约**（`glb_quads.py:55-74` 只看第一份 mesh extras、按单一 accessor 解索引） | **高** | 键 = `(vertexIndex, qNormal, qUv)`；材质只用于**面分组**。精度见 §3.6。 |
| **G4** | #13 验收命令 `--input rigged.glb --output out.glb --target-quads 10000` 没有 `--output-format glb`：今天会得到"扩展名 .glb 的 OBJ"并触发 §1.3 的覆盖/空读 bug | **高** | 二选一（lead 决策）：(a) 命令补 `--output-format glb`（零代码改动，建议先这样写验收）；(b) 当 `--output-format` 未被显式指定且 `--output` 以 `.glb/.gltf` 结尾时自动取 glb（需 `outputFormatSet` 字段 + 契约说明）。两条都必须附带修 §1.3 的覆盖 bug。 |
| **G5** | #13 "自动填充 `SkinningData`（使用真实骨骼层级计算 `boneDirections`）" 没说坐标系、退化兜底、以及"目标 mesh 必须带 skin"，也没说 `--skin-map` 同时给出时谁优先 | 中 | 明确：顶点在 **mesh 局部空间**；方向 = normalize(局部化(子关节世界原点 − 关节世界原点))，无子则父方向取反，退化用 `(0,1,0)` 并在统计里计 `unmappedSkinVertices`；GLB 自带 skin 优先，`--skin-map` 被忽略并告警。 |
| **G6** | #13 "现有 OBJ 回归锚点输出**字节级**不变" 与仓库现实不符（`eqcheck.py:11-17` 明确说字节 hash 在 `/fp:fast` 下无意义） | 中 | 改为"`python tools/eqcheck.py --check` 通过（面表精确、坐标 1e-6、warning code 集合不变）"；外部资产 3 例（`docs/regression-anchors.json`）标"未跑，需仓库外资产"。 |
| **G7** | #13 "OBJ 原始 UV/MTL" 没说清楚要产出什么、写到哪、以及**不能**改变 `usemtl` 编号 | 中 | 只为**输入侧**产生数据（`faceUvs` / `ObjMaterial{name,diffuseMap,normalMap,ormMap}`），不写回 OBJ（写 `mtllib` 会改 OBJ 字节 → 锚点）；`.mtl` 里 `newmtl` 不得预填 `materialTable`（预填会重排 id → 改几何 → 锚点，见 §3.8）。 |
| **G8** | #14 "按 `remeshedFaceMaterialIds` 拆 primitive" 隐含该数组可用，但它只在 `--material-boundaries` 时非空（`main.cpp:218-219` → `autoremesher.cpp:202,888-892`） | 中 | 验收写明"带 `--material-boundaries`"；并在**未开该开关**但输入有 >1 材质时发 `glb_material_split_needs_boundaries` 警告（否则用户以为丢了材质）。 |
| **G9** | 两条 issue 都没写 glTF 的**接受子集**与**拒绝面**：`mode 5/6`、morph targets（`mesh.targets/weights`）、外部 `buffer.uri`、`.gltf` 文本、sparse accessor、`normalized` 整数 UV/权重、`byteStride` 交错 | 中 | 在 #13 里列表化：接受 `mode 4`/单个无 uri 的 buffer/interleaved/normalized；**显式拒绝**且给出可读错误：`.gltf`、外部 uri、`mode 5/6`、morph targets、sparse。 |
| **G10** | 没有规定 M8 的**可观察性**：选了哪个 mesh、丢了多少结构。而 #22 想加的 `asset_preservation` 块被 R8 挡住（`cli_report.cpp` 1475/1500） | 中 | M8 只用 `emitWarning`（在 `main.cpp` 调用，0 行进入 `cli_report.cpp`）+ `--check-only` 结果里加一个 `scene{...}` 块（该 JSON 在 `main.cpp:382-460` 内联生成）。`asset_preservation` 留给 #22，并把"先拆 `cli_report.cpp`"写进 #22 的前置条件。 |
| **G11** | 目标 mesh 选择规则未定义（M8 只能跑一个 mesh，M12 才多） | 中 | 见 §3.5：枚举全部 + 选最大 + 平局取最小 node 下标 + 显式告警；数据结构一次性给足 M12 需要的 `surfaceArea/worldMatrix/skin`。 |
| **G12** | "opens in Blender/Unity/Unreal 播放动画" 不可自动化，仓库也没有 glTF validator | 低 | 换成一个**结构断言脚本**（§5.3 的 8 条），并把"外部 DCC 冒烟"列为 local-only、需人工，不进 CI。 |

## 3. 实施方案

### 3.1 文件清单与行数预算

| 文件 | 动作 | 预估行数 | R8 风险 |
|---|---|---|---|
| `src/cli/cli_json.h` | 采纳现有（未跟踪） | 89 | — |
| `src/cli/cli_json.cpp` | 采纳现有；只补 2 处（见 §3.10） | 597 | 安全 |
| `src/cli/cli_gltf_scene.h` | **改写现有草稿**：加 `worldMatrix/surfaceArea/skin/faceNormals/GltfWriteStats/gltfInputKind` | ~150 | — |
| `src/cli/cli_gltf_scene.cpp` | **新增**：容器解析 + accessor 解码 + 节点图 + 导入装配 + skin/骨骼方向 | ~820 | 安全 |
| `src/cli/cli_gltf_write.cpp` | **新增**：UV 通道决策 + weld + 按材质拆 primitive + append accessor/bufferView + 原地 patch + GLB 落盘 | ~560 | 安全 |
| `src/cli/cli_mesh_io.cpp` | 删 `writeGlb/glbJsonNumber`（−281），加 `vt`/`mtllib`/`.mtl`（+140） | **1210**（现 1351） | 从 149 余量变 290 |
| `src/cli/cli_internal.h` | 删 `GlbAccessor`/`writeGlb`/`glbJsonNumber`；加 `loadObj` 尾部参数、`ObjMaterial`、`UvChannelPlan/planUvChannels` | ~400 | — |
| `src/cli/main.cpp` | 格式分派、GLB 写出、告警、输出路径去碰撞 | ~1150（现 1039） | 余量 350 |
| `src/cli/cli_report.cpp` | **不动**（1475/1500） | 1475 | 余量 25，任何新增都红 |
| `CMakeLists.txt` | `add_executable` +2 行（`cli_gltf_scene.cpp`、`cli_gltf_write.cpp`） | 347 | R10 立即生效 |
| `tools/gates/gen_gltf_scene_fixture.py` | 新增：造 GLB + 断言 | ~420 | — |
| `tools/gates/manifest.json` | +1 道门（lead 决定） | — | 门数 20→21，ARCHITECTURE 要同步 |

> 为什么拆两个 TU：单文件估 ~1400 行（容器 120 + 解码 180 + 节点 150 + 装配 220 + skin 160 + 空场景 60 + UV 决策 40 + weld/拆 primitive 130 + patch 200 + 落盘 80 + 错误 60），#16（写 JOINTS/WEIGHTS）、#18（TANGENT）、#21（多 mesh）都还要加在这个模块上，R8 会立刻红。拆读/写后每个 TU 都在 900 以内，且与仓库现有 `cli_mesh_io`/`cli_report` 的切分习惯一致。
> `tools/gen_sources.py` 只扫 `src/core`（`gen_sources.py:14-26`），**不覆盖 `src/cli`**；新 CLI TU 必须手改 `CMakeLists.txt:343-348`（或走 `target_sources`），R10 由 `check_targets.py` 兜底。

### 3.2 数据结构（在现有草稿上的修正版）

```cpp
// src/cli/cli_gltf_scene.h
namespace cli {

struct GltfPrimitiveInfo {
    size_t primitive = 0;   // index into meshes[mesh].primitives
    int material = -1;      // materials[] index, -1 = glTF default material
    size_t indexCount = 0;
    size_t triangleCount = 0;
};

// 文档里每一个 mesh 节点。M8 只读 selected，M12 遍历整个列表并切预算，
// 所以这里一次性给出 M12 需要的东西（面积、世界矩阵、skin），避免二次改结构。
struct GltfMeshTarget {
    size_t mesh = 0;
    int node = -1;                          // 首个引用它的节点；-1 = 不可达
    size_t primitiveCount = 0;
    size_t triangleCount = 0;
    size_t vertexCount = 0;                 // 跨 primitive 去重后的 POSITION 数
    double surfaceArea = 0.0;               // M12 的预算分配依据
    int skin = -1;                          // node.skin
    bool hasMorphTargets = false;
    // 默认场景下的 node->world，列主序（glTF 约定）。骨骼方向要用它的
    // 逆把世界方向拉回 mesh 局部空间；M12 还要用它把结果放回层级。
    std::array<double, 16> worldMatrix = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
};

struct GltfScene {
    JsonValue json;                  // 整篇文档；未触碰的成员 dump 时原样回去
    std::vector<uint8_t> bin;        // buffer 0（GLB 的 BIN chunk）
    std::string sourcePath;
    bool fromGlb = false;

    std::vector<GltfMeshTarget> targets;   // 默认场景可达的 mesh 节点，文档顺序
    size_t selected = 0;                   // M8：面数最多者（见 3.5）

    // ---- 管线消费的部分：targets[selected]，mesh 局部空间 ----
    std::vector<AutoRemesher::Vector3> vertices;                 // 与 POSITION 一对一，不按 UV 分裂
    std::vector<std::vector<size_t>> triangles;                  // 每个 3 个下标
    std::vector<std::vector<AutoRemesher::Vector2>> faceUvs;     // 每三角 3 个；无 TEXCOORD_0 时为空
    std::vector<std::vector<AutoRemesher::Vector3>> faceNormals; // 每三角 3 个源法线，仅供 M11 迁移
    std::vector<int> faceMaterialIds;                            // 每三角 -> materials[]
    std::vector<std::string> materialNames;

    AutoRemesher::SkinningData skinning;
    bool hasSkinning = false;
    int skinIndex = -1;
    std::vector<int> skinJointNodes;       // joint slot -> node index

    size_t skippedPrimitives = 0;          // mode 5/6、无 POSITION 的 primitive
    size_t skippedDegenerateTriangles = 0; // 重复下标三角
    size_t unmappedSkinVertices = 0;       // 无有效 joint 的顶点
};

struct GltfMeshOutput {                    // 借用指针，只在该次调用内有效
    const std::vector<AutoRemesher::Vector3>* vertices = nullptr;
    const std::vector<std::vector<size_t>>* faces = nullptr;
    const std::vector<AutoRemesher::Vector2>* vertexUvs = nullptr;
    const std::vector<std::vector<AutoRemesher::Vector2>>* faceUvs = nullptr;
    const std::vector<AutoRemesher::Vector3>* normals = nullptr;
    const std::vector<int>* faceMaterialIds = nullptr;
    const std::vector<std::string>* materialNames = nullptr;
    const std::vector<std::array<int, 4>>* joints = nullptr;      // M9；M8 传 nullptr
    const std::vector<std::array<double, 4>>* weights = nullptr;   // M9；M8 传 nullptr
    std::string uvMode = "none";            // corner|vertex|hybrid|none，与 OBJ 写器同义
};

struct GltfWriteStats {
    size_t vertices = 0, corners = 0, weldedAway = 0;
    size_t primitives = 0, quads = 0, triangles = 0;
    size_t appendedAccessors = 0, appendedBufferViews = 0;
    bool skinDetached = false;
};

// 魔数优先、扩展名兜底：这是 main.cpp 唯一需要的分派判据。
bool gltfInputKind(const std::string& path, bool* isGlb, std::string* error);
bool loadGlbScene(const std::string& path, GltfScene* scene, std::string* error);
void makeEmptyGltfScene(GltfScene* scene);
bool writeGltfScene(const std::string& path, GltfScene* scene, const GltfMeshOutput& mesh,
    GltfWriteStats* stats, std::string* error);

} // namespace cli
```

在 `cli_internal.h` 里（两个写器共用，避免两套 UV 决策分叉）：

```cpp
// 哪一面用逐角 UV、哪一面用逐顶点 UV。writeObj 与 writeGltfScene 必须给出
// 同一个答案，否则 OBJ 与 GLB 的 vt 会不一致。
struct UvChannelPlan {
    bool hasVertexUvs = false;
    bool hasFaceUvs = false;
    std::vector<char> cornerFace;   // 1 = 该面用逐角 UV
};
UvChannelPlan planUvChannels(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<AutoRemesher::Vector2>& vertexUvs,
    const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs,
    const std::string& mode);

struct ObjMaterial {
    std::string name;
    std::string diffuseMap;   // map_Kd
    std::string normalMap;    // map_Bump / bump
    std::string ormMap;       // map_Ks 等，M12 再接
};
```

接口设计要点（相对草稿的修改理由）：
- `faceNormals` 取代 `normals`：glTF 的法线是"每个索引一份"，共享 POSITION 的硬边只能靠逐角法线表达；逐顶点数组会把硬边抹平，也会让 M11 的迁移源失真。
- `worldMatrix`：草稿没有它，骨骼方向就只能像旧代码那样拿局部 `translation` 糊（§1.4 缺陷 3）。
- `vertices` **不按 UV 分裂**：管线只吃 positions+triangles，UV 走 `faceUvs`。这样顶点数 == POSITION 数、skin 下标天然对齐，也避免"导入时先裂一次、导出时再 weld 回来"的无谓往返。
- `GltfWriteStats`：验收要报"下降了多少"，没有它就只能是人工对数。
- 保留草稿的 `joints/weights` 字段并**现在就实现写出**（约 25 行）：M8 传 nullptr 时行为不变，#16 传值即生效，且能顺带把"要不要摘 `skin`"变成一个条件而不是一次改造。

### 3.3 导入算法（`cli_gltf_scene.cpp`）

1. **读容器**：4 字节魔数 `glTF` + `version==2`；按 chunk 循环取 `JSON`/`BIN`，未知 chunk 跳过；JSON chunk 去尾部空格后 `parseJson`（`cli_json.cpp:582-588`）。`.gltf`/外部 uri → 明确报错（G9）。
2. **校验**：`asset.version == "2.0"`；`buffers.size()==1` 且无 `uri`；否则名字带下标的可读错误。
3. **枚举 target**：默认场景根（`scenes[scene].nodes`，无 `scenes` 时按节点顺序把无父者当根）做 DFS，`std::vector<char> visited` 防环；每个含 `mesh` 的节点记一个 `GltfMeshTarget`，同时累乘 TRS/`matrix` 得 `worldMatrix`。
4. **选择**（§3.5）。
5. **每个 primitive**：`mode` 必须缺省或 4；解码 `POSITION`（VEC3/FLOAT）；对 `accessors[POSITION]` **按 accessor 下标缓存基址**（`std::map<size_t,size_t>`），同一 mesh 的多个 primitive 共用 POSITION 时只导入一份顶点；indices 拼成 triangles（越界即错）。
6. **逐角属性**：按 `primitive.indices` 的顺序解 `NORMAL/TEXCOORD_0` → `faceNormals/faceUvs`（每三角 3 条）；解码器统一处理 `byteStride`、`normalized`（5121/5123 × 1/255、1/65535）、`componentType` 全集；**sparse 直接拒绝**。
7. **材质**：`primitive.material` → `faceMaterialIds`；`materialNames` 取 `materials[i].name`，缺失填 `"material_<i>"`（确定性）。
8. **skin**：`node.skin` → `skins[s]`；`JOINTS_0` 的值是 `skins[s].joints[j]` 的**槽位**；`count` 必须等于该 primitive 的 POSITION count，否则报错（不像旧代码那样要求等于 OBJ 顶点数）。权重按 `normalized` 归一；4 个影响里 `w<1e-6` 的槽位记 `-1`。
9. **骨骼方向**：对每个 joint slot，`p_j = worldMatrix(jointNode)`、`p_c = worldMatrix(firstChild)`；`d_world = normalize(p_c − p_j)`（无子则 `normalize(p_j − p_parent)`）；`d_local = normalize(R(meshNodeWorld)`{-1} · d_world)`；退化则 `(0,1,0)` 并计 `unmappedSkinVertices`。**只算一次，不做 TBB**。
10. **统计**：`skippedPrimitives / skippedDegenerateTriangles / unmappedSkinVertices` 交给 `main.cpp` 变成告警（G10）。

### 3.4 导出算法（`cli_gltf_write.cpp`）

1. 校验：`faces` 非空、下标在 `vertices` 内、`faceMaterialIds` 若给出则长度必须等于 `faces.size()`（不等则忽略 + 告警，照抄 `writeObj:645-652` 的口径）。
2. `planUvChannels` 决定每面的 UV 来源（与 OBJ 写器同一函数）。
3. **weld**（见 3.6）：得到 `welded[f][c]`、`POSITION/NORMAL/TEXCOORD_0`、可选 `JOINTS_0/WEIGHTS_0`。
4. **按材质拆 primitive**：按材质升序分桶（`-1` 最后），每桶生成独立 indices 数组（面序稳定），全部 primitive **共享同一套属性 accessor**。
5. **append**：在 `bin` 尾部 4 字节对齐追加若干 bufferView + accessor；**绝不移动/删除已有 bufferView**（images 可能指进来）。
6. **patch JSON**：`meshes[target.mesh]` 的 `primitives` 整体替换；`extras.AR_quads` 重写；`mesh.name` 保留原名（OBJ 输入用 `"autoremesher"`）；`materials` 只在 OBJ 输入时按 `materialNames` 追加占位（GLB 输入**不动** `materials`）。
7. **skin 处置**：目标节点有 `skin` 且本次写出了 `JOINTS_0/WEIGHTS_0` → 保留；否则 `remove("skin")` + `stats.skinDetached = true`（G1）。
8. **落盘**：JSON dump → 空格补 4 → `header + JSON + BIN`（BIN 补零），`path + ".tmp"` 后 `replaceFile`（复用 `cli_mesh_io.cpp:527-534` 的语义）。
9. 返回 `GltfWriteStats`；`main.cpp` 用它出告警/结果字段。

### 3.5 目标 mesh 选择规则（M8 与 M12 不打架）

- **先枚举全部** mesh 节点（`targets[]`），不因为 M8 只用一而少收信息；M12 只改"循环 + 预算切分"，结构不动。
- **选择**：`triangleCount` 最大者；平局取 `node` 下标最小（文档顺序决定，确定性）；`targets` 为空 → 报错 "GLB has no mesh"。
- **不合并、不改动其它 mesh**：M8 只 patch `selected` 的那一个 `meshes[i]`，其余原样 —— 这正是 M12 之后要逐个 patch 的前提。
- **必须告警**：`targets.size() > 1` 时发 `glb_multiple_meshes`（value = 节点数，suggestion 说明 M12 会逐个处理）。理由：没有选择器时静默挑"最大"会在"身体小、盔甲大"的资产上挑错，而 M8 不引入 `--glb-mesh` 就是为了不让 M12 的 UX 被这个临时开关绑住。若 lead 认为必须先给逃生口，则加 `--glb-mesh N`（1 个 flag，走 gen_cli_spec 全链路）。

### 3.6 角属性去重键、精度、索引映射、按材质拆 primitive

**键与精度**

| 属性 | 键里的表示 | 精度 | 理由 |
|---|---|---|---|
| POSITION | **顶点下标**，不是坐标 | 精确 | 输入顶点数组本身唯一；两个同坐标不同下标的顶点必须保持分开（OBJ/glTF 语义） |
| NORMAL | 顶点下标隐含（逐顶点） | 精确 | `computeVertexNormals` 逐顶点（`cli_mesh_io.cpp:490-518`）；若 M10 引入逐角切线/法线，加入 `q = 1/1024`（≈0.098°） |
| TEXCOORD_0 | `llround(u × 65536)`, `llround(v × 65536)` | 1/65536 ≈ 1.5e-5 | 比 2048² 的一格（4.9e-4）细 30 倍，比 float32 在 1.0 附近的分辨率（6e-8）粗 250 倍：既不误合也不同分 |
| materialId | **不进场** | — | 材质是面属性；进键会按材质复制顶点，破坏"一份 POSITION + 一份 AR_quads"（G3） |

**算法（串行、确定性）**

```text
for f in 0..F-1 (面序):
    local = {}                                  // 面内已用过的 welded 下标
    for c in 0..n_f-1:
        key = { vertex = faces[f][c],
                qn = hasNormal ? llround(n[vertex]*1024) : 0,
                qu = hasUv ? llround(uv(f,c).x*65536), llround(uv(f,c).y*65536) : 0 }
        if key not in map or map[key] in local:  // 面内重复角：不焊接，保持 n_f 个不同下标
            map[key] = out.size()
            out.push(POSITION[vertex], NORMAL[vertex], TEXCOORD(uv(f,c)))
        welded[f][c] = map[key]
        local += welded[f][c]
```

- 顶点顺序 = **首次触达顺序**，由面序/角序唯一决定；`std::map`（有序）只做查找，**从不遍历**来生成输出 → 与 hash 顺序、线程数无关。
- **面内不焊接**：一个退化面若两个角同键，仍分配两个下标，避免 0 面积三角（这是角展开唯一比 weld 更"安全"的地方，必须显式保留）。
- 复杂度 O(角数 × log V)，20k 四边面 = 80k 角 → 亚毫秒级；**不并行**（weld 是内存受限，不是 CPU 受限；并行会引入合并顺序）。

**索引映射**
- `welded[f][c]` 既是新 POSITION 的下标，也是 **AR_quads.faceCorners** 的值，也是各 primitive 扇形三角化的下标。三者共用同一编号空间，这是"AR_quads 与 POSITION 同列表"的唯一实现方式。
- `glb_quads.py` 重建出的是"焊接后的角列表"：面数与每面角数不变（`:111` 只比角数），因此 `--compare` 仍过；要抓 weld 错误必须比**位置**（新增工具，§5.3）。

**按材质拆 primitive 的数据流**

```text
faces + faceMaterialIds + welded[][] + 共享属性 accessor {POSITION,NORMAL,TEXCOORD_0[,JOINTS,WEIGHTS]}
        │
        ├─ bucket[mat] = [f...]            // 材质升序，-1 最后；桶内保持面序
        ▼
primitives[i] = { attributes: 同一组 accessor,
                  indices: 桶内每面的扇形三角化（3·(n_f-2) 个下标）,
                  material: mat }          // mat == -1 时省略该字段
        │
        └─ extras.AR_quads = { faceSizes: 全部面的角数,
                               faceCorners: 全部面的 welded[f][c] }   // 仍是**一份**
```

- primitive 数 = 使用到的材质数（+1 若存在 `-1`）；材质顺序 = {`materials[]` 中出现的下标升序, `-1` 最后}，可复现。
- 同一面不会被拆到两个 primitive（材质是面属性），所以每个 primitive 的三角形数之和 = 总三角形数，可作为自检。
- **禁止**为每个 primitive 各建一份 POSITION：那会让 `AR_quads` 的角列表指向多份顶点，`glb_quads.py` 会静默解错（风险 R4）。

### 3.7 skin / morph / 纹理的处置矩阵

| 输入情况 | M8 行为 | 依据 |
|---|---|---|
| 目标 mesh 有 `skin`，本次无 `JOINTS_0` | 保留 `skins[]` 全量；摘掉该 `node.skin`；`skin_detached` 告警 | G1 |
| 目标 mesh 有 `skin` 且 M9 提供了 weights | 保留 `node.skin`，写 `JOINTS_0`(VEC4/5123)/`WEIGHTS_0`(VEC4/5126)，权重再归一 | #16 直接复用 |
| 目标 mesh 有 morph `targets/weights` | **报错退出**（不静默丢） | 顶点数变化后 morph 必错，且 #22 的门抓不到 |
| 其它 mesh / node / skin / animation / material / texture / image / sampler | 原样（`JsonValue` 未触碰成员 dump 时保持一致；number 保留原文 token，`cli_json.h:42-44`） | #14 |
| 纹理 `image.bufferView` 指进 BIN | 安全：写器只 append，不搬动旧 bufferView | §3.4-5 |
| 目标 mesh 无 `POSITION` / 无 indices | 报错（名字带 mesh/primitive 下标） | G9 |

### 3.8 OBJ `vt` / `mtllib` 的兼容策略

**硬约束（一个都不能破）**：顶点顺序、三角化顺序与绕向、`faceMaterialIds` 的数值、`g/o` 的 id、`droppedCorners/skippedFaces` 计数、`materialGroupCount/objectGroupCount` —— 任何一项变了，`eqcheck` 的面表/计数门就红。

1. **`vt` 行**：新增 `else if (line[0]=='v' && line[1]=='t')` 分支（现有分支条件是 `line[1]==' '||'\t'`，`vt` 落不进去，`cli_mesh_io.cpp:126`）。解析 2 个 double，缺 `v` 记 0（与 `loadObjPolygons:265-276` 同口径，可直接照抄那段 tokenizer）。
2. **面里的索引**：把 `:181-183` 的"跳到空白"换成"解析 `/vt[/vn]` 三段"（照 `loadObjPolygons:303-337`），**保留**现有 `0 == index → continue`（`:184-185`）、负索引 `vertexCount - back`（`:189-196`）、越界丢弃计数（`:191-199`）。vt 越界不丢角、只把该角 UV 记 (0,0)，不增加 `droppedCorners`（否则计数门红）。
3. **`faceUvs` 输出**：在扇形三角化同一个循环里 push（`:203-213`），保证与 `triangles` 一一对应；仅当调用方传了指针才构造（默认路径零开销）。
4. **`mtllib`**：支持一行多个名字与引号；**先记录，不解析**。解析放在可选阶段（`--check-only` 或材质通道被请求时），因为 `.mtl` 缺失不能让一次几何运行失败。
5. **`.mtl` 解析**：`newmtl` 建槽、`map_Kd/map_Bump|bump/map_Ks` 记路径；路径按 **mtl 所在目录**解析。**绝不预填 `materialTable`**：那会改变 `usemtl` 的 id（`:96-104` 的 `idOf` 按出现顺序分配），进而改变 `--material-boundaries` 的场约束 → 几何变 → 锚点红。`ObjMaterial` 用**名字**索引，与 id 表并列存放。
6. **OBJ 写器不动**：不加 `mtllib` 输出、不加新通道（`writeObj:536-730` 保持逐字节稳定）。

### 3.9 线程与确定性

- 新模块**不使用 TBB**。导入解码 1M float 是 ~10 ms 量级；weld 是 O(角·logV) 的内存受限循环。串行既不慢，也天然满足"`--threads 1` 与多线程可复现"。
- 输出顺序全部由**下标/面序/材质升序**决定：顶点 = 首次触达；primitive = 材质升序（`-1` 最后）；accessor/bufferView = 固定顺序（POSITION → NORMAL → TEXCOORD_0 → JOINTS_0 → WEIGHTS_0 → 每 primitive indices → faceSizes → faceCorners）。
- 唯一的外部不确定性是核心的多线程几何输出，它已由 `ARCHITECTURE.md:339-344` 的实测保证（同输入同参数 1/2/4/8 线程逐字节相同）。M8 的门要在 **`--threads 1` 与默认线程数**下对输出 GLB 做 sha256 相等断言（§5.3）。
- 若 M12 以后要按节点并行：按 **target 下标**写入（每个 target 一份 `GltfMeshOutput` 与一份 stats），最后按下标合并；平局/顺序裁决一律"最小下标优先"。这条现在写进设计注释，避免 M12 再来一次结构改造。
- JSON DOM 的 `at()` 越界返回**函数内 static 空对象**（`cli_json.cpp:116-128`）：只读安全，但若将来并行写就会共享竞争。M8 的约定是"DOM 只在主线程改"，写入注释。

### 3.10 与现有代码的具体改动点

| 位置 | 现状 | 改动 | 回归风险 |
|---|---|---|---|
| `main.cpp:108-119` | 直接 `loadObj` | 先 `gltfInputKind`：GLB → `loadGlbScene`；否则 `loadObj`（新增 vt/mtl 输出） | 纯 OBJ 路径只在尾部追加默认参数 |
| `main.cpp:154-162` | `--skin-map` 无条件覆盖 | GLB 自带 skin 优先；同时给则告警 `glb_skin_overrides_skin_map` | 低 |
| `main.cpp:218-219` | 只有 `--material-boundaries` 才推 `faceMaterialIds` | 不变（G8：拆 primitive 依赖它，加告警） | 不动即安全 |
| `main.cpp:315` 起 | `--check-only` 结果 | 加 `scene{meshNodes,selected,skinned,animations,materials,textures}`（本文件内联 JSON） | 需同步 `docs/cli-protocol.md`，不影响门 |
| `main.cpp:540-580` | OBJ 恒写 + GLB 条件写 + 路径碰撞 | 去碰撞：primary = `options.output`，另一格式落到同 stem 的另一扩展名；只有 `both` 写两份；GLB 分支改 `writeGltfScene` | `glb-quads` 门（`--output-format both -o ...obj`）与 `anchors` |
| `main.cpp:594` | 只读 OBJ 回填 | 未写 OBJ 时跳过 `haveExported`（`loadObjPolygons` 空网格返回 true 是陷阱） | 修掉 §1.3 的假数字 |
| `cli_mesh_io.cpp:761-1041` | writeGlb + glbJsonNumber | **整段删除** | 唯一调用点 `main.cpp:573` |
| `cli_mesh_io.cpp:569-599` | `cornerFace` 决策内联 | 提成 `planUvChannels()`，`writeObj` 调用之（行为等价） | OBJ 输出必须不变 → `eqcheck` |
| `cli_mesh_io.cpp:51-241` | loadObj | +vt / +mtllib / +faceUvs / +objMaterials | 面表/计数/材质 id 不变 |
| `cli_internal.h:248-256,384-394` | `GlbAccessor/writeGlb/glbJsonNumber` | 删除；新结构搬进 `cli_gltf_scene.h`（带 `byteOffset/normalized/stride`） | 头变更 → 5 TU 全重编 |
| `cli_json.cpp` | 现有 | 仅两处小修：`at()` 的 static 空对象注释"主线程 only"；`parseNumber` 的 `strtod` 依赖 C locale（CLI 从未调用 `setlocale`，安全，但要写下来） | 低 |

## 4. 依赖、冲突与顺序

### 4.1 依赖图

```text
#13 导入 ──┬─→ #15 SkinTransfer（要 mesh 局部空间的 source weights/dirs）
           ├─→ #16 权重输出/GLB JOINTS_0（要 writeGltfScene 的 attributes 钩子 + node.skin 处置）
           ├─→ #19/#20 烘焙（要 materials/textures/images 与"原 UV"在手里；M11 才有消费者）
           ├─→ #21 多 Mesh（要 targets[] 与 worldMatrix；M8 已给）
           └─→ #22 契约/门/GUI（要 flag 面与 asset_preservation 块）

#14 导出 ──┬─→ #17 按材质 UV atlas（primitive 划分必须与材质 id 对齐）
           ├─→ #18 切线（TANGENT 要与 NORMAL+TEXCOORD 同 primitive）
           └─→ #21（每个 mesh 原地 patch 的写器就是 M12 的执行体）
```

### 4.2 冲突

| 冲突 | 表现 | 处置 |
|---|---|---|
| #14 删 `writeGlb` vs 其它在飞的改动 | `main.cpp:573` 是唯一调用点，删除安全；但若 #16 先落地会在此处冲突 | 顺序上先删（M8），#16 基于新写器改 |
| #22 的 `asset_preservation` 块 vs `cli_report.cpp` 1475/1500 | 一行都加不进去 | M8 只发 warning；把"拆 `cli_report.cpp`"写进 #22 前置 |
| `--material-boundaries` 与拆 primitive | 不开就没有 per-face 材质 id | G8：告警 + 文档；不擅自打开（会改几何） |
| 新告警 vs `anchors` 基线 | `eqcheck` 会比较 warning code 集合（`eqcheck.py:16-18,131-145`） | 所有新告警都必须**条件触发**（只在 GLB 输入/多材质/mtl 缺失时），球夹具上一条都不许响 |
| 文档数字 vs 实测 | ARCHITECTURE 说 73 flag，实测 71 | 任何文档改动后跑 `gen_cli_spec --check` 并抄实测值 |

### 4.3 建议顺序（每步都可独立验收）

1. **接续地基**：保留 `cli_json.{h,cpp}`，把 `cli_gltf_scene.h` 改成 §3.2 的形状（先只加类型与声明）。门：`check_boundaries` / `check_targets`。
2. **只读导入 + 分派**：`loadGlbScene`（容器/解码/节点/选择/装配/skin）+ `main.cpp` 分派；此步**不碰导出**。门：新夹具的 import 断言、`eqcheck`（OBJ 不变）、`smoke_cli`。
3. **OBJ vt/mtllib**：`loadObj` 扩展 + `--check-only` 报材质量。门：新增手写 OBJ 夹具（带 `vt`+`mtllib`）与 `eqcheck`。
4. **写器替换（weld，单 primitive）**：删 `writeGlb`，`makeEmptyGltfScene` + `writeGltfScene` 只做 weld，不 patch 场景。门：`glb-quads` 必须仍过。
5. **场景原地 patch + skin 解绑**：GLB 输入走 patch 路径。门：夹具的"结构守恒 + skin_detached"断言。
6. **按材质多 primitive**。门：夹具的 primitive/material 断言 + `glb-quads`。
7. **收尾**：`--check-only` 的 `scene{...}`、告警文案、文档（`cli-protocol.md` / ARCHITECTURE 数字）、新门登记（lead）。

## 5. 测试与门禁

### 5.1 精确命令（可复制）

```bash
# --- 必须全绿（本机已实跑前四条，当前状态见 §1.5） ---
python tools/check_boundaries.py                     # T0 83 / T1 85 文件，均 0 违例；R8/R9/R10
python tools/check_targets.py                        # R10 单独：T0 42/42、T1 44/44，0 ghost
python tools/gen_sources.py --check                  # 36 sources（M8 不动 core，应保持）
python tools/gen_cli_spec.py --check                 # 表/parser/help/contract/usage 四向一致（71 flag）
# 若新增/改动 flag：先 --write 再 --write-inc，然后再 --check
#   python tools/gen_cli_spec.py --write
#   python tools/gen_cli_spec.py --write-inc

# --- 需要已构建二进制（lead 串行构建后跑） ---
python tools/smoke_cli.py build/cli/dist/autoremesher.exe
python tools/smoke_contract.py build/cli/dist/autoremesher.exe --check-help docs/cli-help.txt
python tools/gates/gen_glb_fixture.py --exe build/cli/dist/autoremesher.exe   # glb-quads 门
python tools/eqcheck.py --check                                               # anchors 门（7 case，OBJ）
python tools/check_docs.py --bin build/cli/dist/autoremesher.exe              # help 快照 + 文档路径

# --- 新增 M8 门（见 5.2/5.3） ---
python tools/gates/gen_gltf_scene_fixture.py --exe build/cli/dist/autoremesher.exe

# --- 只跑某一道门 / 全门 ---
python tools/gates/run.py --gate gltf-scene --runner binary --bin build/cli/dist/autoremesher.exe --verbose
python tools/gates/run.py --profile ci --runner binary --bin build/cli/dist/autoremesher.exe --strict --json build/gates-binary.json
python tools/gates/run.py --check-coverage
```

不适用/未跑（写清楚原因）：
- `tools/uv_accept.py`、`retest_matrix.py`、`v16-contract`：需要仓库外 `.obj` 资产（local-only，`manifest.json` 里 `ci:false`）。
- `go test ./...`：M8 不碰 `gui/`，#22 才需要。
- 外部 DCC（Blender/Unity/Unreal）冒烟：不可自动化，列为人工 local-only。

### 5.2 夹具构造方案（仓库现在 0 个 tracked `.glb`）

新增 `tools/gates/gen_gltf_scene_fixture.py`，**纯标准库**，分两段：

**A. 基础几何复用现成资产生成器**（不手写顶点，避免夹具本身错）
1. `from smoke_cli import write_sphere`（`tools/smoke_cli.py:25`）→ `sphere.obj`；
2. 跑 CLI `--output-format both --target-quads 2000` → `sphere.obj + sphere.glb`（这一步已被 `glb-quads` 门守着，所以基础 GLB 的 AR_quads/属性可信）；
3. 以 `sphere.glb` 为底，**注入**场景结构（下面 B），得到 `rigged.glb`。

**B. 注入（本脚本自己的 ~200 行，只改 JSON + append BIN）**

| 注入项 | 做法 | 目的 |
|---|---|---|
| 2 个材质 | `materials[0/1]`（一个 `baseColorFactor`，一个 `baseColorTexture`） | 多 primitive 与材质名守恒 |
| 纹理链 | `images[0]={bufferView:new, mimeType:"image/png"}`（内置 67 字节 1×1 PNG）+ `samplers[0]` + `textures[0]` | images/textures/samplers 透传 |
| 2 个 primitive | 把原 indices 数组对半切：primitive0 用前一半 + material 0，primitive1 用后一半 + material 1，**attributes 都指向同一组 accessor** | 共享 POSITION 的拆 primitive（G3 的正例） |
| skin | `JOINTS_0`(VEC4/5121, count=POSITION count, 全 = joint 0)、`WEIGHTS_0`(VEC4/5126, 全 1.0)、`skins[0]={joints:[0,1], inverseBindMatrices:k, skeleton:0}` | 蒙皮导入 + 骨骼方向 |
| 节点树 | `nodes[0]={name:"joint_root",children:[1]}`，`nodes[1]={name:"joint_tip",translation:[0,1,0]}`，`nodes[2]={name:"body",mesh:0,skin:0,translation:[0,0.5,0]}` | 层级/TRS 透传 + 局部空间骨骼方向 |
| 动画 | `animations[0]`：一个 channel 打 `nodes[1].rotation`，input/output 两个 accessor | animations 透传 |
| 未知成员 | 文档级 `"extensionsUsed":["AR_fixture"]` + `meshes[0].extras.AR_fixture` | 验"未触碰成员原样" |

BIN 只 append、旧 offset 不动；每个 bufferView 4 字节对齐；最后补零到 4 的倍数并改 `buffers[0].byteLength`。这正是新写器的算法，等于用 python 先把写器要走的路径走一遍（**独立实现**，所以能当 oracle）。

**C. 负例（同一脚本 `--negative` 分支，每个都断言退出码 + 错误文案包含关键字）**
- `.gltf` 文本输入 → rc=1；
- `buffers[0].uri="x.bin"` → rc=1；
- primitive `mode:5` → rc=1；
- 加 `mesh.targets` → rc=1；
- 节点环（0→1→0）→ 20 s 内 rc=1，不许挂死；
- indices 越界 → rc=1。

### 5.3 判定口径（8 条断言，全部可机器判定）

1. **结构守恒**：输出 JSON 的 `skins / animations / materials / textures / images / samplers / scenes` 与输入**深度相等**，node 数与名字/TRS 相同（除目标节点的 `skin` 键）。
2. **未知成员守恒**：`extensionsUsed` 与 `meshes[0].extras.AR_fixture` 相等。
3. **skin 处置**：输入该节点有 `skin`、M8 未出权重 → 输出该节点**无** `skin`，且 JSON 流里 `skin_detached` 警告恰好 1 条；`skins[0]` 仍存在。
4. **primitive/材质**：输出 `meshes[i].primitives.length == 2`，`material` 分别指向 0/1；`materials` 名字与输入一致；两 primitive 的 `POSITION` accessor **相同**（G3 的执行断言）。
5. **weld 收益**：同一夹具再跑一次 `--uv-mode vertex`，断言 `POSITION.count ≤ 0.35 × (4 × AR_quads.faces)`（球面网格 V/(4F) ≈ 0.25–0.30）；同时报 `corner` 模式的实测值（信息项）。
6. **AR_quads 位置级正确**：用 `glb_quads.py` 的 `read_glb/accessor_values`（import 复用，**不改该文件**）重建面表，对每个角取其 POSITION，与 `out.obj` 的 `f` 行同名角位置比较，容差 1e-6；再断言 `[len(f) for f in faces]` 与 OBJ 完全一致（现有 `--compare` 的更强版本）。
7. **确定性**：`--threads 1` 与默认线程数各跑一次，输出 GLB **sha256 相等**；连跑两次同参数也相等。
8. **导入正确性**：`--check-only --json` 的 input 事件里 `vertices==POSITION.count`、`triangles==索引数/3`，且 `scene.selected` 指向面数最大的节点。

### 5.4 已实跑/未跑清单（本次审查）

- 实跑（只读）：`check_boundaries.py`（T0 83 文件 / T1 85 文件，均 0 违例）、`gen_sources.py --check`（36）、`check_targets.py`（T0 42/42、T1 44/44）、`gen_cli_spec.py --check`（OK，71 flag）；`git status/ls-files/diff`；用 python 解析 `build/req20261117/acc_b.glb` 的 JSON chunk。
- 未跑：任何构建、`smoke_cli/smoke_contract/eqcheck/glb_quads`（需要二进制；按约定由 lead 串行执行）。

## 6. 风险清单（概率 × 影响排序）

| # | 风险 | P | I | 缓解 |
|---|---|---|---|---|
| R1 | M8 保留 `node.skin` 导致输出文件不合法/拖进 Blender 不变形，而 #14 的验收写的是"100% 透传" | 高 | 高 | G1 改写验收；M8 解绑 + 告警；#16 复绑；实现上把"是否解绑"写成条件（3.7），#16 零改造 |
| R2 | OBJ/GLB 路径碰撞使验收命令的报告块基于空网格（§1.3） | 高 | 高 | 3.10 的路径去碰撞 + `haveExported` 只在真写了 OBJ 时置真；夹具断言 exported 块非零 |
| R3 | R8 预算：单文件新模块 ~1400 行；`cli_report.cpp` 仅剩 25 行 | 高 | 中 | 拆读/写两 TU；M8 只发 warning；#22 前置拆 `cli_report.cpp` |
| R4 | 为每个 primitive 各建 POSITION accessor，`AR_quads` 静默失配（`glb_quads.py` 只读第一份） | 中 | 高 | 共享 accessor（3.6）；夹具断言两 primitive 的 POSITION accessor 相同；位置级比对（5.3-6） |
| R5 | 新告警在球夹具上触发 → `anchors` 基线需要 `--record`（改被跟踪文件） | 中 | 高 | 所有新告警条件化；`eqcheck` 先跑确认；若必须改基线 → lead 批准 |
| R6 | `.mtl` 预填 `materialTable` 改变 `usemtl` id → 几何变化 → 锚点红 | 中 | 高 | `ObjMaterial` 用名字索引，与 id 表并列；3.8-5 |
| R7 | 夹具由本仓写器产物派生，写器自身 bug 会污染夹具 | 中 | 中 | 基础 GLB 由 `glb-quads` 门守着；注入器独立实现并校验 count/offset；负例覆盖拒绝面 |
| R8 | 多 mesh 资产 M8 静默挑错 mesh（"盔甲比身体大"） | 中 | 中 | `glb_multiple_meshes` 告警 + `--check-only` 输出 `targets`；M12 补选择器 |
| R9 | 节点环/越界下标 → 挂死或崩溃 | 低 | 高 | `visited` 集 + 全程边界检查；负例含环 |
| R10 | 交错/归一化/sparse accessor 处理不全 → 导入错位 | 低 | 中 | 统一解码器支持 `byteStride`/`normalized`；sparse 显式拒绝 |
| R11 | 文档数字继续漂移（73 vs 71 flag；门数 20→21） | 低 | 中 | 以 `gen_cli_spec --check`/门清单实测值为准；ARCHITECTURE 同步 |
| R12 | 有人按 issue 字面去追"字节级不变"，把 `--record` 当解法 | 低 | 中 | G6 改写验收；`eqcheck` 的口径写进 PR 说明 |

## 7. 非目标 / 不做清单

**不做（M8 之外）**
- 不读/不写 `.gltf` 文本格式，不支持外部 `.bin` / `data:` uri / 多 buffer。
- 不支持 `TRIANGLE_STRIP/FAN`（`mode 5/6`）、morph targets、sparse accessor、Draco/meshopt 压缩、任何 `KHR_*` 的**语义**（只原样保留）。
- 不出 `JOINTS_0/WEIGHTS_0` 的真实权重（#16）、不出 `TANGENT`（#18）、不重烘焙贴图（#19/#20）、不按材质分 UV atlas（#17）。
- 不遍历/重拓扑多个 mesh，不切预算（#21）。
- 不做任何 DCC 互操作验证，不引第三方 glTF 库或 validator。
- 不加新 CLI flag（`--glb-mesh` 留给 M12；若 lead 要求现在加，走 gen_cli_spec 全链路 + 契约 + help 快照）。

**不改**
- `src/core/**` 一行不改（M8 是纯 CLI 层）；`cmake/core_sources.cmake` 与 `tools/boundary_baseline.json` 不动。
- `writeObj` 的输出字节、`loadObj` 的顶点/三角化/材质 id 语义、`loadObjPolygons` 的测量口径。
- `tools/glb_quads.py`（它是 `AR_quads` 的契约读端，只能被满足，不能被改）。
- `tools/eqcheck.py` 及其基线（除非 lead 批准 `--record`）。
- `docs/cli-help.txt`、`docs/cli-contract.json`、`src/cli/cli_usage_generated.h` 只能由 `gen_cli_spec.py` 生成，不手改。
- 不删除/重命名现有 `src/cli` 文件；`cli_gltf_scene.h` 就地改写（它未跟踪，不构成对已跟踪文件的改动）。
