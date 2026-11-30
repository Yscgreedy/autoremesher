# 资产管线（#13–#22）审查汇总与执行计划

> 2026-11-30 · lead · 输入：5 份独立审查报告（audit/review/m8..m12）+ 仓库基线 e825b58。
> 状态：M8、M9、M10 完成；M11 #19 基色与 #20 法线烘焙完成，ORM/MTL 回写待做；M12 #21 多 mesh 主链路与 #22 GUI/契约/门禁完成（逐节点烘焙/对称待做）。

## 0. 审查结论（一致意见）

1. 10 个 issue 的缺口描述基本成立；"涉及文件"普遍漏项（cli_spec / cli-contract / CMake / gen_cli_spec / 门表），验收标准有 5 类不可机器判定（"显著低于"、"拖进 Blender 自然"、"字节级不变"、"100% 透传"、"<3s"），已按下文改写。
2. 真正的瓶颈是治理面而不是算法：
   - R8 无豁免：autoremesher.cpp 1481/1500、cli_report.cpp 1475/1500、cli_mesh_io.cpp（删旧 writeGlb 后 1129）、main.cpp ~1100。
   - 新 CLI TU 必须手工登记 CMakeLists.txt；core TU 走 gen_sources.py。
   - 新 flag 必须一次改齐 8 个面（cli_args / cli_internal / cli_spec / gen_cli_spec PLACEHOLDERS / cli-help / cli-contract / cli_usage_generated / effective_params），否则 gen_cli_spec --check 红。
3. M8 的关键教训：GLB 输出路径必须与 OBJ 路径解耦；node.skin 在没有 JOINTS_0/WEIGHTS_0 时必须解绑；loadObjPolygons 空网格必须报错；旧 writeGlb 必须删除而不是并存。

## 1. lead 决策（审查报告要求裁决的项）

| 编号 | 决策 |
|---|---|
| D1 | --output x.glb 就是 GLB（只写 GLB）；--output-format glb/both 保留"OBJ + sidecar"历史语义；.glb 输入无 --output 时默认 <stem>_remeshed.glb。已实现。 |
| D2 | 多 mesh（#21）：--target-quads 是整文件总量，按输入三角面占比分配，每个 mesh 下限 32 quads；budget.actual = Σ，误差按总量 ±5% 判定；低于 --min-remesh-faces（计输入三角面）的 mesh 原样透传。 |
| D3 | --min-remesh-faces 0 非法；单 mesh 输入给 min_remesh_faces_ignored_single_mesh 警告并忽略；全部低于阈值时给 min_remesh_faces_skips_all 警告并放弃过滤。 |
| D4 | asset_preservation 块恒在（非 glb 输入 applicable:false + 零值），放新 TU cli_asset_report.cpp，不进 cli_report.cpp。 |
| D5 | GLB 顶点焊接键 = (vertex, qNormal 1e-5, qUv 1e-6, materialId, tangent w)（按 #14 原文含 material）；AR_quads 使用同一套焊接后索引；面内重复索引的退化三角不写出。 |
| D6 | skin transfer 只在输出能承载蒙皮时执行：--output *.glb 或 --output-format glb/both 或 --export-skin。OBJ-only 默认只计算不写出 → 直接不执行。 |
| D7 | 对称镜像只在"输入源是单侧"且 --symmetry mirror 时置换骨骼；源本身双侧时空间迁移已正确，禁止再置换。单侧判定：源顶点在对称面负侧的最大深度 ≤ 1e-6·diag。 |
| D8 | 切线按角通道（faceTangents），不按顶点；UV 按材质打包后顶层 uvStats = 最差 tile，明细进 uvStats.byMaterial[]；bakeable 取最差 tile。 |
| D9 | 贴图烘焙输出 uint8 RGBA（4096² 约 64 MB/张），glTF 回写做 ORM 打包（R=AO,G=rough,B=metal）；stb 只在 CLI 放行（新增 ALLOWED_THIRD_PARTY_CLI + 反向测试），core 不引。 |
| D10 | #22 新增 flag 的 since 写 "M12"，不扩 roundCoverage；--min-remesh-faces 实现归 #21；GUI 不做 .glb 预览，只做导入开关与结果下载。 |

## 2. 执行顺序与验收

| 阶段 | 内容 | 关键验收 |
|---|---|---|
| M8 ✅ | #13/#14：场景导入、OBJ vt/mtllib、原地 patch、焊接、按材质 primitive、AR_quads、GLB 回读 | rigged.glb → out.glb 保留 nodes/skins/animations/materials；glb_quads 100% 还原；OBJ 回归 smoke PASS；boundaries 0 |
| M9a ✅ | #15：param/skintransfer（均匀网格 + 法线/材质门控 + Top-4 归一 + 可选 1-ring 平滑） | sum(w)=1±1e-4、无 NaN/负权、每顶点 1..4 骨骼；threads 1/N 字节一致 |
| M9b ✅ | #16：pipeline 输出权重、GLB JOINTS/WEIGHTS、对称配对、.skin 侧车、flag | 权重写出后 node.skin 自动复绑；--no-transfer-skin 解绑并告警；autoremesher.cpp 1268 |
| M10 ✅ | #17 padding-px、按材质 atlas、uvByMaterial；#18 逐角 TANGENT + `--uv-relax` | padding 面积随 N 下降；每材质 area≤1；TANGENT 单位/正交/w=±1；relax 20 降低 angleP99；asset gate PASS |
| M12 ◐ | #21 多 mesh：逐节点导入/预算分摊/原地 patch、--min-remesh-faces、全过滤时字节透传 ✅；逐节点烘焙/对称待做。#22 GUI/契约/门禁 ✅ | 双 mesh 场景两节点均重拓扑且节点/TRS 保留；--json 仅 JSON-lines；go test/gen_cli_spec/smoke_contract/check_docs/asset gate PASS |
| M11 ◐ | #19 ✅ 基色重烘焙 + GLB 贴图嵌入；#20 ✅ 切线空间法线；ORM 打包、OBJ+MTL 回写待做 | 2048 基色烘焙 0.9s；平坦面法线中心 (127,127,255)；贴图绑定与 asset gate PASS |
| M12 | #21/#22：多 mesh 预算、asset_preservation 门、契约同步、GUI 开关 | 多节点层级/动画正确；gate 对坏样本变红；gen_cli_spec/smoke_contract/go test PASS |

## 3. 已知风险与缓解

- **R8 撞墙**：每个阶段先建新 TU；需要改 autoremesher.cpp 时先把 UV 胶水搬到 uvoutput.cpp（M9b 做，约 -200 行）。
- **确定性**：所有并行按下标写；平局按关节索引/顶点索引裁决；侧车字节作为确定性判据。
- **契约漂移**：每加 flag 立刻跑 gen_cli_spec.py --write + --check + smoke_contract + check_docs。
- **夹具自证**：夹具由独立的 Python 生成器构造（tools/fixtures/），门用另一套解析器测量，不复用被测 C++。
- **M8 临时语义**：目标节点 skin 已解绑并告警 glb_skin_reference_detached；M9b 补权重后自动复绑。

## 4. 审查产物索引

- audit/review/m8-gltf-scene.md（场景 I/O、weld、AR_quads、路径碰撞）
- audit/review/m9-skin-transfer.md（SkinTransfer API、镜像语义、pipeline 行数预算）
- audit/review/m10-uv-tangent.md（padding 公式、uvStats by-material、逐角切线）
- audit/review/m11-texture-bake.md（G-buffer、ORM、stb 治理、PNG 夹具）
- audit/review/m12-contract-gui.md（契约生成链、多 mesh 预算、GUI 改动面）

## 5. 执行进度（2026-11-30）

| 提交 | 内容 | 门禁 |
|---|---|---|
| df1449d | M8 #13/#14：cli_json + cli_gltf_scene/export，OBJ vt/mtllib，原地 patch，weld，按材质 primitive，AR_quads，GLB 回读 | check_boundaries 0；smoke_cli PASS；glb_quads 100%；asset gate PASS |
| 5b349b3 | M9 #15/#16：SkinTransfer、pipeline 输出、JOINTS/WEIGHTS、镜像配对、.skin 侧车、--no-transfer-skin/--export-skin、autoremesher_post.cpp 拆分 | threads 1/N 字节一致；sum(w)=1；JOINTS 索引合法；gen_cli_spec/smoke_contract/check_docs PASS |
| ee4d987 | M10 #18：geom/tangentspace + 逐角 TANGENT；tools/asset_preservation_gate.py + 门表登记 | TANGENT 单位/正交/w=±1；asset-preservation gate PASS |
| 5b0435d | M10 #17：像素 padding、按材质 atlas、uvByMaterial、--bake-res | padding 8px 时 area 0.419→0.324；每材质 tile area≤1；契约/门禁 PASS |
| cb07250 | M12 #22（部分）：GUI 接受 .glb、GLB 统计、skin/UV/bake 开关；--transfer-skin | go test ./...、gen_cli_spec、smoke_contract、check_docs PASS |
| e73b3c4 | M11 #19：TextureBaker 基色重烘焙、stb CLI 作用域、GLB 贴图嵌入、--bake-textures | 2048 烘焙 ~0.9s；PNG 内容含 checker 颜色；asset gate PASS |
| 7853a13 | M11 #20：切线空间法线烘焙、material.normalTexture、--bake-normal | 平坦面法线 (127,127,255)；go test/gen_cli_spec/smoke_contract/check_docs/asset gate PASS |
| 0a44628 | 资产门禁覆盖烘焙：texture/image 图结构、PNG 签名、baseColor/normal 绑定 | asset-preservation gate PASS（含 512 烘焙运行） |
| fa4bd7b | M12 #21：多 mesh 逐节点重拓扑、预算分摊、--min-remesh-faces、字节透传 | 双 mesh 均重拓扑；节点/translation 保留；JSON 协议纯净 |
| ad6d12a | 多 mesh 夹具与门禁 | 双 mesh AR_quads + translation 断言；asset gate PASS |
| 4e80a86 | M10 #18：--uv-relax（guarded ARAP 迭代） | angleP99 6.9756→6.9621；bakeable 不变 |
| 5b4e696 | M11 #20：OBJ+MTL 回写（map_Kd/map_Bump/mtllib） | OBJ/MTL/PNG 实跑生成；OBJ 门禁 PASS |

**剩余**：M10 的 UV 松弛旋钮；M11 #20（切线空间法线烘焙、OBJ+MTL 回写）；M12 #21（多 mesh 预算与透传）、#22 的 asset 报告块。