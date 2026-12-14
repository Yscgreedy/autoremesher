# 提交栈代码导读（PR #23–#30）

> 状态：2026-12 快照 / 对应 PR #23–#30 提交栈 / 历史记录

> 目的：评审前先把「这些提交改了什么、代码怎么走、哪里值得盯」讲清楚。
> 事实基线：分支 `pr/01`–`pr/08`（fork `Yscgreedy/autoremesher`），base 链 #23→#24→…→#30。
> 本文按**合并顺序**组织；每节结尾的「盯这里」是可以直接写进评审意见的点。

---

## 0. 一张数据流图

```
输入 .obj ──loadObj──────────────────────────┐
输入 .glb/.gltf ──loadGlbScene──> GltfScene ─┤ (vertices/triangles/faceUvs/faceMaterialIds/skinning)
                                             ▼
                       AutoRemesher 管线（cover → extract → post → UV → 蒙皮迁移）
                                             ▼
        产物数组：remeshedQuads / faceUvs / vertexUvs / joints+weights / normals
                                             ▼
        ┌── 烘焙（可选）：TextureBaker 逐材质 光栅→投射→采样→膨胀 ──┐
        ▼                                                          ▼
     writeObj (+.mtl +png)                                writeGltfScene（原地 patch 文档）
        │                                                          │
        └──────────► 回读校验（loadObjPolygons / readGlbMeshPolygons）
                                             ▼
                                   JSON 报告（topology / uvs / asset / skin / bake）
```

三个贯穿全局的约定：

1. **UV 原点在左下**（OBJ 与数学惯例）。glTF 图像是左上，所以在 `cli_image_io` 进出各翻转一次，采样器永远只认一种约定（`cli_image_io.h:10-13`、`main.cpp:777`）。
2. **角点通道优先于顶点通道**。四边面的 UV 在接缝处一个顶点有两个坐标，所以 `faceUvs`（每角一个）是主通道，`vertexUvs` 只是退化路径（`cli_gltf_scene.h:74-84`、`cli_gltf_export.cpp:177-180`）。
3. **报告说的是「文件里写了什么」**。写完立刻回读，`topology.exported` 与 `topology.same` 就是拿回读结果和内存结果对账（`main.cpp:990-1009`）。

---

## 1. PR 索引

| PR | 分支 | 变更 | 主题 |
|---|---|---|---|
| #23 | `pr/01-gltf-scene` | 13 文件 +2898/−374 | glTF 场景读写（#13/#14） |
| #24 | `pr/02-skin-transfer` | 22 文件 +1415/−223 | 蒙皮迁移 + 管线 R8 拆分（#15/#16） |
| #25 | `pr/03-uv-tangents-gui` | 33 文件 +1262/−49 | 切线、UV 打包/松弛、GUI、资产门禁（#17/#18/#22） |
| #26 | `pr/04-texture-baker` | 27 文件 +10700/−6 | 贴图烘焙地基（#19，含 stb 9744 行） |
| #27 | `pr/05-bake-pbr` | 26 文件 +562/−23 | 法线/MR/自发光/遮蔽 + OBJ&MTL（#20） |
| #28 | `pr/06-multi-mesh` | 18 文件 +515 | 多 mesh 节点（#21） |
| #29 | `pr/07-asset-report` | 2 文件 +21 | 报告 asset 块（#22） |
| #30 | `pr/08-audit-docs` | **0 文件** | 审计文档（见 §9） |

手写净增约 5.7k 行（扣掉 stb 与小夹具）；`main.cpp` 从 1530 行压回 1488 行，卡在 R8 的 1500 红线内。

---

## 2. PR #23：glTF 场景读写（`cli_json` / `cli_gltf_scene` / `cli_gltf_export`）

**为什么需要**：以前 CLI 只认 OBJ 三角汤，导出时拼一个单节点 GLB。结果是带骨骼的 .glb 必须先炸成 .obj + 第二份 skin map，输出丢掉 node/skin/animation/material。
做法不是「重新生成一个 GLB」，而是**把管线当成对文档里一个 mesh 的原地 patch**。

### 2.1 `cli_json`（627 行）——自己写一个 DOM
- 对象成员**保序**；解析出的数字保留原始 token（`raw`），没改过的文档 dump 回去逐字节一致（`cli_json.h:20-24`）。
- 无异常、无 locale、无 I/O；错误是 `"JSON: <what> at byte N"`；有嵌套深度上限防栈溢出。
- 取舍：不引第三方。理由写在头注释里——「这是 glTF 读取器，不是库」。

### 2.2 读：`loadGlbScene`（`cli_gltf_scene.cpp:844`）
1. 读入字节 → GLB 走 `parseGlbBytes`，否则按文本 JSON（支持 `.gltf` + `data:` URI）。
2. `normalizeBuffers`：把多 buffer 合成一个 BIN，重定所有 bufferView 的 `buffer/byteOffset`（`cli_gltf_scene.cpp:143`）。之后写入只需往 buffer 0 追加。
3. `computeWorld`：算每个节点的世界矩阵 + 父链（TRS 或 matrix，含 `scenes[].nodes` 根）。
4. `targets` = **默认场景里所有带 mesh 的节点**，`triangleCount` 由 accessor.count 估；`selected` = 最大的那个。
5. `importTarget` → `importPrimitive`：只接受 `mode==4`；读 POSITION/indices/NORMAL/TEXCOORD_0/JOINTS_0/WEIGHTS_0；UV 按 **每三角形三角**展开成 `faceUvs`；材质号按 primitive 记到 `faceMaterialIds`。
6. 骨骼：`skins[i].joints` → `skinJointNodes`；`buildBoneDirections`（`:577`）把每根骨的世界位置和**指向子节点的方向**存进 `SkinningData`，叶子骨用「父→子反向」补方向。
7. 明确拒绝 sparse accessor（`:243`）；Draco/meshopt 压缩流不在支持范围（遇到即失败，不静默降级）。

### 2.3 写：`writeGltfScene`（`cli_gltf_export.cpp:319`）
1. **焊接** `weldMesh`（`:165`）：角点键 = 顶点号 + 法线量化(1e-5) + UV 量化(1e-6) + 材质号 + 切线量化 + 切线 w。所以接缝自动裂成多个导出顶点，一个 glTF 顶点只有一组属性。
2. **按材质分 primitive**：`indicesByMaterial`（`std::map`，顺序稳定），每桶一个 primitive；退化三角形（两角焊接成同一个点）跳过，但 `AR_quads` 仍保留原四边面。
3. **`AR_quads`**：glTF primitive 只能是三角形，所以四边面清单额外写进 `mesh.extras.AR_quads`（faceSizes/faceCorners 两个 accessor + faces/quads/triangles 计数），回读与门禁都靠它。
4. **蒙皮**：只有当 `scene->skinIndex >= 0` 且 joints/weights 齐全才写 JOINTS_0/WEIGHTS_0；否则把目标节点的 `skin` **摘掉**（否则 glTF 非法），并在 CLI 层发 `glb_skin_reference_detached` 告警（`cli_gltf_export.cpp:424-435`、`main.cpp:969`）。
5. **baked 贴图**：每张 PNG 追加 bufferView → image → texture（sampler 0，LINEAR + mipmap）→ 按 `channel` 绑到 baseColor/normal/occlusion/emissive/metallicRoughness（`:453-511`）。
6. 容器：JSON 补齐 4 字节空格、BIN 补齐 0，写 `path.tmp` 再原子替换。

### 2.4 回读：`readGlbMeshPolygons`（`:972`）
只认 `AR_quads`；读 POSITION + 两个拓扑 accessor + TEXCOORD_0，重建多边形与每角 UV。报告里的 `exported` 拓扑就是它算的。

**盯这里**
- 写 primitive 时**替换整个 `primitives` 数组** → 目标 mesh 上的 `primitive.targets`（morph targets）会丢；文档其余部分不动。评审值得确认这是有意的范围。
- 焊接量化：UV 1e-6、法线 1e-5 是**绝对阈值**，UV 通常在 [0,1] 没问题；法线 1e-5 意味着 0.0006° 的差异就会裂点（影响顶点数/draw 调用，不影响正确性）。
- `targets` 的顺序是「节点顺序」，`selected` 只选最大者；多节点时的行为在 PR #28 才补齐。
- `asset` 报告的 nodes/skins/animations/materials 是**输入文档**的计数（`main.cpp:1224`），不是产物；产物里材质可能因烘焙而新增，这一点报告看不出来。

---

## 3. PR #24：蒙皮迁移（`skintransfer`）＋ 管线拆分

### 3.1 算法（`src/core/param/skintransfer.cpp`，677 行）
- **加速结构**：源网格三角形塞进均匀网格（`buildGrid`，按包围盒/边长定 cell），查询按环扩张；两个候选（门控命中 / 任意最近）都收敛到「环半径下界大于已知最近距离」时提前停（`:248-307`）。这比 BVH 简单，够用。
- **门控**：候选面法线与目标顶点法线夹角 ≤75°（`normalCosine=0.2588`），且（可选）材质号一致；退化面（法线长度≈0）**不放过**门控（`:284-296`）。
- **兜底**：门控全败时用「纯最近面」，但会计数 `fallback`，不藏。
- **权重合并**（`mergeWeights`，`:315`）：三个角点的 4 个影响按重心坐标加权、同 joint 合并、按权重排序取前 4、归一化到 1。最多见过 12 个候选。
- **合法性**（`:574-607`）：逐顶点检查有限、非负、和≈1、影响数 1..4；`result.valid = allValid && unmatched == 0`。**只要有一个顶点没匹配上，整份蒙皮作废**，数组清空。
- **镜像修复**（`autoremesher_skin.cpp:86-138`）：只在「对称模式=mirror 且源是单侧」时，把镜像侧的 joint 索引按左右配对交换。源本身对称时**不换**，否则会把权重挪到对侧骨。
- 管线接入：`applySkinTransfer()`（`autoremesher_skin.cpp:48`）自己算面积加权顶点法线（不复用 CLI 的，避免两套法线不一致）。

### 3.2 R8 拆分
`autoremesher.cpp` 里 213 行被搬到 `autoremesher_post.cpp`（243 行）与 `autoremesher_skin.cpp`（144 行），只是搬家 + 成员可见性调整，无逻辑改动。

### 3.3 CLI 侧
- `--transfer-skin` / `--no-transfer-skin`（默认开）；`--export-skin` 写输出网格的 `.skin` 侧车（`cli_skin.cpp`，明确标注「不是 --skin-map 输入」）。
- 失败时发 `skin_transfer_failed` 告警并**不写权重**，随后 GLB 写出会摘 `node.skin`（这条链路要连起来读：`main.cpp:614` → `main.cpp:969`）。

**盯这里**
- **全有或全无**：一个孤立顶点没匹配上，整个角色就掉 rig。要不要改成「按顶点降级 + 阈值告警」是产品决策，值得在评审里定。
- `smoothOneRing` 默认关（look 决策，不是正确性）；平滑里有 `dot(normal) < 0.5` 的法线保护。
- 门控阈值 75° 与材质门控是**硬编码默认值**，CLI 没暴露。

---

## 4. PR #25：切线 / UV 打包 / 松弛 / GUI / 资产门禁

### 4.1 `TangentSpace::computeFaceCorners`（`tangentspace.cpp:45`）
- 每个三角形按 UV 梯度算 tangent/bitangent；退化 UV 用边投影兜底。
- 按 **(顶点, UV)** 为键累加，再正交化到顶点法线；法线同、UV 不同的角点会**保留两个 frame**（接缝），岛上内部则被平均。
- handedness 取累加符号，输出 `w=±1`，与 MikkTSpace 约定对齐，正是法线贴图解码要的。
- 导出：切线进入焊接键，所以切线不同的角点自然裂点（`cli_gltf_export.cpp:230-246`）。

### 4.2 UV 打包：像素边距 + 按材质图集（`uvcharts_pack.cpp`）
- **`--uv-padding-px`**：`border = min(0.24, px/res)`；先按 `gap=2*border` 排一次得到 `scale`，再用不动点迭代把 shelf gap 放大到 `gap*scale ≥ 2*px`（最多 3 轮，`:528-640`）。0 保持历史的 `--uv-margin` 语义。
- **`--uv-pack-by-material`**：把面按材质拆成子集，**每个材质单独装满 [0,1]²**，再把子结果写回原 face；顶层统计取「最差 tile」并把 `vertexUvs` 清空（一个顶点可能属于多张图集，顶点通道没有唯一正确答案）（`:65-131`）。
- 统计：`UvStats.byMaterial`（faces/area/overlap_pct/texel_per_quad/bakeable），`byMaterialSummary` 标明顶层是「最差」而不是「并集」。CLI 侧 `uvByMaterial` 单独出 JSON（`cli_uv_report.cpp`）。

### 4.3 `--uv-relax`（`uvunwrap.cpp`）
- 透传到 per-chart 的 `runGuardedArap`，带翻转检查：翻面就被拒，所以加大只会更慢，不会更错。
- **注意**：实现是 `relaxIterations > 0 ? relaxIterations : 4`，即**替换**默认的 4 次，不是「额外加 N 次」；头文件注释写的 "Extra ... after the initial flatten" 与实现口径不完全一致（评审可提）。

### 4.4 GUI（`gui/`）
- `scanGLB`（`workspace.go:150`）：解析 GLB 头 → 只读 JSON chunk → 累加 POSITION.count 与 indices.count/3；无 indices 时按顶点数/3。**faces 直接等于 triangles**（GLB 没有多边形概念），与 OBJ 路径的 `faces≠triangles` 语义不同，UI 上要能区分。
- 新增 8 个 knob（`params.go:79-88`），`app.js` 接受 `.glb`、下载名去掉扩展。

### 4.5 资产门禁
- `tools/asset_preservation_gate.py`（330 行，纯标准库手写 glTF 读取）：结构/accessor 越界、`AR_quads` 一致性、JOINTS 范围与 WEIGHTS 求和、TANGENT 单位长且与 NORMAL 正交、`w=±1`、TEXCOORD∈[0,1]、贴图 bufferView 边界与 PNG magic、以及 `--input` 时的场景级保留（skins/animations/materials 数量不减、节点名与 TRS 不变）。
- `tools/gates/gen_asset_fixture.py`：造夹具 → 真实跑 CLI → 交给门禁断言；夹具生成与断言**分两个程序**，门禁不信任被测代码（文件头注释明确写了这条）。
- 门表新增 `asset-preservation` gate（`tools/gates/manifest.json:546`）。

**盯这里**
- `packByMaterial` 只处理「有材质号且长度对齐」的情况，否则整条路径静默退回普通打包（没有材质就当作单材质），这符合预期但要确认调用侧一定传了 `faceMaterialIds`。
- 按材质分包时 `aggregate.fillRatio = min(...)`、`overlapPct = 最差`，报告数字是「最差 tile」——读报告的人容易误解为整体。
- 门禁**不检查**法线贴图的语义（只查单位长/正交），也不检查 UV 重叠——它只管「资产没丢、属性合法」。

---

## 5. PR #26：贴图烘焙地基（`texturebaker` + stb）

### 5.1 依赖
`thirdparty/stb/stb_image.h`、`stb_image_write.h`（9744 行）只给 CLI 用；`check_boundaries.py` 里加了 CLI 专用第三方白名单，核心库不碰 stb。

### 5.2 `TextureBaker::bake`（`texturebaker.cpp:259`）
1. **低模光栅**：只取该材质的面 → 扇形三角化 → 在 `resolution²` 上按重心坐标判断覆盖；`owner[]` 记录每个 texel 属于哪个三角形，**先写者胜**（重叠时后面的不覆盖），并缓存两个重心坐标。
2. **高模投射**：对每个覆盖 texel，用低模三角形的重心插值出 3D 点与面法线，在源网格的均匀网格里查最近三角形；命中门控（法线 ≤60°、同材质）优先，纯最近兜底并计数。
3. **采样**：双线性；baseColor 取源图在该投射 UV 处的颜色，正常（法线通道）则构造低模切线基，把高模（插值顶点法线或面法线）转到切线空间后编码到 0..255。
4. **膨胀**：`dilationPixels=16`，BFS 逐环复制边缘 texel，避免 mipmap 采到黑边（`:431-468`）。
5. 统计 `texels/covered/projected/fallback/unmatched/dilated` 全量上报。
6. 输出方向：核心给「左下原点」，CLI 在编码 PNG 前翻一次（`main.cpp:777`）。

### 5.3 CLI 侧
`cli_image_io`（stb 封装 + 翻转 + PNG 编码/落盘）、`cli_gltf_textures`（把材质槽的 `baseColorTexture` 解码成 RGBA，已翻转到左下）、`main.cpp` 的烘焙块（:710）。

**盯这里**
- **色彩空间**：所有槽都按 8-bit 直接做双线性。baseColor 是 sRGB，MR/occlusion 是线性——严格做法是线性空间重采样；当前实现没有区分。评审可确认是否接受。
- **重叠 texel 先写者胜**，没有优先级/深度裁决；UV 重叠时结果取决于面序。
- 内存：2048² × RGBA = 16 MB/材质 + owner/bary 数组；多材质串行，峰值可控但仍值得记录。
- `bakeBaseColor` 被复用来烘焙 MR 图（PR #27），命名与语义不完全匹配。

---

## 6. PR #27：法线 / MR / 自发光 / 遮蔽 + OBJ&MTL

- **法线贴图**：低模切线基由同一套 UV 梯度构造；高模法线优先用插值顶点法线；bitangent 按 UV 方向翻号 → glTF/OpenGL 的 +Y 约定（`texturebaker.cpp:382-417`）。
- **MR**：把 `metallicRoughnessTexture` 当图像重采样后写回 `pbrMetallicRoughness.metallicRoughnessTexture`（`main.cpp:846-877`）。
- **emissive / occlusion**：抽到 `cli_bake_extra.cpp:10`，避免 `main.cpp` 撞 R8 红线。
- **OBJ 回写**：写 `<stem>_mat<N>_basecolor.png` / `_normal.png`，再写 `.mtl`（`newmtl/map_Kd/map_Bump`，`cli_bake_extra.cpp:64`），OBJ 头写 `mtllib`（`main.cpp:903-918`）。
- 门禁同步加断言：GLB 里的贴图存在且可解码、OBJ 有 mtllib 与 PNG、MTL 有三个关键字（`gen_asset_fixture.py:79-108`）。

**盯这里**
- 每个槽**独立生成一张同尺寸图**，没有 ORM 单图打包（交付状态里明确列为「验收外增强项」）。
- MR 重采样沿用 color 通道的双线性与膨胀；数值上 OK，语义上要确认（见 §5 色彩空间）。
- 法线贴图的门禁只验证 TANGENT 属性合法性，**不验证烘焙出的法线图是否正确**（这是人力评审项）。

---

## 7. PR #28：多 mesh 节点（`cli_multi_mesh.cpp`，223 行）

入口在 `main.cpp:356`：`glb 输入 && targets>1 && 输出是 .glb` 才走 `runMultiMesh`；否则单 mesh 老路径。

流程（`cli_multi_mesh.cpp:81`）：
1. 累计总三角形，按**三角形占比**分摊 `--target-quads`，每个节点下限 16、上限总量。
2. 跳过 `triangleCount < --min-remesh-faces` 的节点（`skippedByMinimum`）。
3. 逐节点 `importGltfMesh` → 新建 remesher（同一套 `configure()`，包含逐节点对称）→ 失败则该节点**原样透传**并告警 `multi_mesh_node_failed`。
4. 每个节点算法线/角点切线/蒙皮，构 `GltfMeshOutput` → `writeGltfScene` 写一次文件（把该节点 patch 进同一文档）。
5. 一个都没成功 → 直接字节拷贝输入到输出（保住 nodes/skin/animation）。
6. JSON 汇总 `multiMesh/meshes/passedThrough/skippedByMinimum/quads`。
7. `--bake-textures` 在这条路径与单 Mesh 共用 `bakeMeshTextures()`：每个重拓扑成功的唯一 Mesh 各烘一张图集，共享材质按需克隆材质槽（后一个节点不覆盖前一个），源贴图钉在输入文档上，整轮共享 `BakeBudget`（超限发 `bake_pixel_budget_exceeded` 并整体跳过该 Mesh）。旧的 `multi_mesh_bake_skipped` 降级路径已删除（门禁在 `gen_asset_fixture.py` 里断言它不再出现）。

**盯这里**
- **N 个节点 = N 次整文档序列化写盘**，中途失败会留下「部分节点已替换」的输出文件，没有回滚/临时目录再改名。评审值得决定是否接受。
- 每节点预算下限 16 会让「很多小节点 + 大总量」时总量超发，报告里只给合计，没有逐节点预算回执（人读部分有）。
- `--bake-textures` 与多 mesh 组合是「告警后静默降级」，GUI 默认不拦。

---

## 8. PR #29：报告永远带 asset 块（`main.cpp:1215-1293`）

- `asset` 块**无条件**出现：OBJ 运行给 `applicable:false` + 0 计数，而不是缺字段——调用方的门禁可以无条件读。
- 同时补 `bake`（materials/resolution/requested）与 `skin`（requested/applied/vertices/max_error/fallback/unmatched）两块。
- 只改 `main.cpp` 与 `docs/cli-contract.json`，是**纯报告面**变更：没有几何影响，风险集中在契约字段（`smoke_contract` 的 113 个字段里新增这几项）。

**盯这里**
- `asset` 的四个计数取自**输入文档**（`gltfScene.json`），不是写出后的文档；如果将来烘焙新增材质，这个块不会反映。语义最好在文档里写死「这是输入侧保留声明」。

---

## 9. PR #30：审计文档 —— **当前是空 PR**

实测：

```
$ git diff --shortstat pr/07-asset-report pr/08-audit-docs
（空）
$ git ls-tree -r --name-only pr/08-audit-docs -- audit/review
audit/review/01-delivery-status.md
$ git ls-tree -r --name-only master -- audit/review
00-synthesis-and-plan.md  01-delivery-status.md  m8…m12（共 7 个）
```

即：
- `#30` 的头分支树与 base **完全一致**，GitHub 上显示的 12 文件 +124/−104 是 merge-base 算法把「格式提交」算进了差异，不是真实内容。
- 真正的审计文档（`00-synthesis-and-plan.md`、`m8`–`m12`，约 270 KB）**只在本地 `master`**，没进任何 PR 分支；栈里只有 `01-delivery-status.md`（由 PR #28 的 `58ee7f0` 带进去）。
- 结果是：评审若只看 PR，看不到 D1–D10 决策与逐里程碑审查报告；而这些正是解释「为什么这样实现」的一手材料。

建议二选一：把 `audit/review/00,m8..m12` 作为新提交补进 `pr/08` 再推；或明确 `#30` 取消、文档合并到别处。

---

## 10. 跨切面：契约与门禁

**一条 flag 定义，五处生成物**（`src/cli/cli_spec.cpp` → `tools/gen_cli_spec.py`）：

```
cli_spec.cpp ──gen_cli_spec.py --write --write-inc──> docs/cli-help.txt
                                                   docs/cli-contract.json
                                                   src/cli/cli_usage_generated.h
                                                   kExpectedFlagCount（81）
```

`--check` 会双向核对：解析器的字面量、--help、契约 JSON、编译期 usage 头必须四方一致，本次新增 8 个 flag（`--bake-normal/--bake-res/--bake-textures/--min-remesh-faces/--transfer-skin/--uv-pack-by-material/--uv-padding-px/--uv-relax`）。

**门禁集合**（`tools/gates/manifest.json`）：`sources`、`cli-spec`、`structure`（R1–R10）、`smoke-contract`、`docs`、`smoke-cli`、本 PR 栈新增的 `asset-preservation`；CI 另跑 `go test`、`clang-format-check`（pinned 18.1.8）、MSVC 构建 + 二进制门禁。

**R8（文件 ≤1500 行）** 是这次反复撞线的原因：`main.cpp` 1530 → 抽 `cli_bake_extra`、`cli_multi_mesh`、`cli_uv_report`、`cli_skin` 后回到 1488。PR #27 的 `fcfaeda` 是这条约束的直接产物，评审时不要把它当纯风格提交。

---

## 11. 建议的评审顺序（约 15 分钟看骨架，2 小时看细节）

1. `src/cli/cli_internal.h` 的 `Options`（416 行里前 180 行）——所有开关的语义都在这里。
2. 三个新头：`cli_gltf_scene.h`、`skintransfer.h`、`texturebaker.h`——接口即契约。
3. `main.cpp` 的主干：137（读 GLB）→ 356（多 mesh 分叉）→ 697–901（烘焙）→ 924–974（写 GLB）→ 1220–1300（报告）。
4. 再看实现细节：`cli_gltf_export.cpp:165/319`、`skintransfer.cpp:427`、`texturebaker.cpp:259`、`uvcharts_pack.cpp:65/528`。
5. 最后读门禁：`tools/asset_preservation_gate.py`（它定义了「什么叫没丢资产」）。

---

## 12. 评审要点清单（可直接勾）

| # | 点 | 位置 | 我的判断 |
|---|---|---|---|
| 1 | #30 无内容、审计文档滞留在本地 master | `pr/08` vs `master` | 需要动作 |
| 2 | 蒙皮「全有或全无」：一个顶点未匹配即整份作废 | `skintransfer.cpp:603` | 产品决策，建议明确记录 |
| 3 | `--uv-relax` 语义是「替换 4」而非「额外加」 | `uvunwrap.cpp:798` vs `uvunwrap.h:44` | 文档/命名需对齐 |
| 4 | 多 mesh 逐节点整文件重写、无回滚 | `cli_multi_mesh.cpp:196` | 可接受但应记录 |
| 5 | 烘焙不做色彩空间区分（sRGB vs 线性） | `texturebaker.cpp:230` | 需确认验收口径 |
| 6 | 目标 mesh 的 morph targets 会随 primitives 替换丢失 | `cli_gltf_export.cpp:423` | 确认范围 |
| 7 | `asset` 计数来自输入文档而非产物 | `main.cpp:1224` | 文档写死语义 |
| 8 | 多 mesh + `--bake-textures` 静默降级（仅告警） | `cli_multi_mesh.cpp:92` | 已在门禁里固定为契约 |
| 9 | UV 量化 1e-6 / 法线 1e-5 绝对阈值 | `cli_gltf_export.cpp:95-103` | 影响顶点数，不影响正确性 |
| 10 | GUI 的 GLB 统计 `faces==triangles` 与 OBJ 不同 | `workspace.go:150` | UI 需区分展示 |
