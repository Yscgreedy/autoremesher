# M9 审查报告

> 状态：2026-11 快照 / 对应 `e825b58` → `df1449d` / 历史记录

> 审查对象：#15（SkinTransfer：抗薄片串扰权重迁移 + Top-4 归一化）、#16（权重输出、GLB JOINTS_0/WEIGHTS_0、对称骨骼镜像）。
> 代码基线：审查起步于 e825b58；审查过程中 M8 的 #13/#14 以 df1449d（2026-11-30 18:02）落地。glTF 场景读写相关证据一律用 df1449d；SkinningData/pipeline/autoremesher 两版一致，用当前 HEAD。基线迁移见 §4.3。
> 审查方式：只读。未修改任何被跟踪文件，未运行构建。已跑的只读门禁：python tools/check_boundaries.py .（审查时点：85 文件 / 0 违规，最大 autoremesher.cpp 1481/1500，R10 44 条登记 0 ghost）、python tools/gen_sources.py --check（up to date: 36 sources）。

## 0. 结论先行

1. **#15 的方向对，但"现状"只对了一半。** 输出侧确实没有任何蒙皮出口（全仓 grep 无 remeshedVertexJoints/Weights），但 SkinningData 的消费面不止"预处理与场求解"：Parameterizer 也经 mapSkinningToPoints 消费（autoremesher.cpp:515-522、autoremesher_internal.h:237-300），而且 SkinTransfer 必须自己补齐 SkinningData.valid() 不检查的全部合法性（归一、负值、NaN、索引范围）。
2. **放 param 层与依赖方向一致。** param 的层序 rank(6) 高于 field(4)，CMake 已经 link ar_core_field（CMakeLists.txt:266-267），ARCHITECTURE.md:240 也把 field/geom 列为 param 直接依赖；UvTransfer 已在该层立了"transfer 模块"先例。不要新建 src/core/skin/：R6 只接受已知模块目录（check_boundaries.py:73-74、436-440），新增目录=改治理脚本。
3. **#16 的 GLB 部分依赖 M8；现在已解阻，但仍要拆成 16a/16b。** e825b58 时代没有 cli_gltf_scene.cpp，写出器只有单 node/单 primitive/无 skins 的 writeGlb。审查中 M8 以 df1449d 落地了场景读写：exporter 在给定 joints/weights 时已写 JOINTS_0/WEIGHTS_0（cli_gltf_export.cpp:320-322、374-376），但 main.cpp 的 GltfMeshOutput 还没填这两组指针（main.cpp:658-668），且缺归一、joint 上界断言与钳位修正（§1.15、§2.8）。16a=核心 API+侧车+镜像映射；16b=GLB 接线（现在可做，但必须先归一）。
4. **"镜像半区一律置换"是错的。** 对"输入本身已经是左右完整"的角色，镜像只是把保留半区复制过去，最近面迁移本来就会落到对侧骨骼；再置换一次会把权重换错。正确判据是**输入源是否单侧**：源双侧→空间迁移、不置换；源单侧→从保留半区的预影像复制权重再按配对表置换（需要 mirrorHalf 输出逐顶点来源，约 18 行）。
5. **配对所需的输入在基线上不存在。** e825b58/df1449d 的 SkinningData 只有 boneDirections（关节引导轴），没有关节名、没有 bind pose 坐标（motionguidance.h:41-52）；HEAD 的 GLB loader 只用"第一个子节点的 translation"猜骨轴（cli_mesh_io.cpp:1268-1279）。18:05 的实现已给 SkinningData 加上可选 jointNames/jointPositions，但 loader 还没填——这是配对链上最后一个缺口。
6. **规格里两条验收不可判定，且 75 度法线门被高估。** "显著低于纯欧氏""拖进 Blender/Unity 自然无撕裂"都不是可判定命题；法线门只对"同一薄片的正反两面（法线相反）"有效，对"袖子贴手臂、并排手指"这类**平行层**无效——那里只有材质（或拓扑/测地）能分开，而材质通道当前与 --material-boundaries 绑死且会改几何（见 §2.6）。

> **18:07 状态（实施并发进行中）**：核心与 CLI 接线已出现但未提交；autoremesher.cpp 已从 1481 涨到 1491/1500（只剩 9 行），表 A 的搬移因此从"建议"变成"下一步必须做"；§3.3.1 列出四处必修与其余差异。

---

## 1. 现状核实

判定口径：准确=主张与代码一致；部分=方向对但事实/边界有偏差；不准确=与代码不符。

| # | issue 主张 | 证据（file:line） | 判定 |
|---|---|---|---|
| 1.1 | #15 称 SkinningData 仅在预处理与场求解阶段被消费，最终四边网格没有任何权重输出 | 消费方：autoremesher.cpp:201-202、255-269（岛级切分复制 joints/weights）、515-522（mapSkinningToPoints 给 Parameterizer）、motionguidance.cpp:329-490；定义 autoremesher.h:233-236、870。输出侧：全仓无 remeshedVertexJoints/remeshedVertexWeights（grep 0 命中）；访问器只到 remeshedFaceUvs/remeshedVertexUvs（autoremesher.h:360-382） | 部分 |
| 1.2 | 在 src/core/param 新增 skintransfer.{h,cpp} 及转发头 | 层序：check_boundaries.py:73-74（param=6、field=4）；CMake param→field/geom：CMakeLists.txt:266-267；ARCHITECTURE.md:240。转发头形式见 include/AutoRemesher/UvTransfer（单行 ../../src/core/param/uvtransfer.h，R9） | 准确（可行） |
| 1.3 | 复用 UvTransfer 的"空间加速 + TBB 并行"模式 | UvTransfer 有均匀网格+环形搜索（uvtransfer.cpp:107-166、189-231），但**没有 TBB**；param 里用 TBB 的是 parameterizer.cpp:36-38 与 uvunwrap.cpp:33；按顶点下标的 TBB 最近点模式实际在 autoremesher_internal.h:266 | 部分 |
| 1.4 | 法线夹角 cos75 + 材质槽可防"腋下、手指间、双层衣物"串扰 | 法线门只在法线夹角大时有效；平行层（袖子/手臂、并排手指）法线几乎平行，点积接近 1，门形同虚设。材质槽能否用取决于 --material-boundaries（见 2.6）。代码里没有任何现成门控可复用 | 部分（对"薄片正反两面"成立，对"平行层"不成立） |
| 1.5 | 合并三顶点权重、Top-4 截断、L1 归一化 | 参考实现：motionguidance.cpp:346-363（归一）、365-410（1-ring 平滑后再截 4）；但那里排序只按权重（motionguidance.cpp:392-394，std::sort 对等权不稳定），不能作为输出契约 | 准确（需补 tie-break 细节） |
| 1.6 | 验收：所有顶点 sum=1±1e-4、无 NaN/负权、骨骼数在 [1,4] | 可实现；但"源无有效权重""最近面全被门控拒绝"这两种情形没有定义输出语义（当前会把 -1/0 漏到写出层） | 部分 |
| 1.7 | 验收：薄片/相邻肢体上误投"显著低于"纯欧氏基线 | 审查前仓库没有任何可量化该命题的夹具（git ls-files '*.obj'=0）；df1449d 刚入库一个 2 骨骼夹具 audit/fixtures/skinned_multi_material.glb，但它是单张平面，没有串扰几何、也没有误投 ground truth；"显著"仍无阈值 | 不准确（不可判定） |
| 1.8 | 验收：--threads 1 与多线程输出逐字节一致 | 可实现（按下标写、无浮点归约）；但 OBJ 没有蒙皮通道，可比较的产物只能是新 .skin 侧车或 GLB accessor 字节，issue 未指定 | 部分 |
| 1.9 | 验收：check_boundaries 与 gen_sources --check 通过 | 实测通过：85 文件 / 0 违规；36 sources up to date（本次审查已跑） | 准确 |
| 1.10 | #16 称 autoremesher.cpp 已达 1480/1500 | 实测 wc -l = 1481，check_boundaries 打印 1481；ARCHITECTURE.md:144 也写 1480（文档滞后 1 行）。结论不变：余量 19 行 | 部分（差 1 行） |
| 1.11 | 按 WS1-B 把 UV 胶水下沉至 uvoutput.{h,cpp} | 仓库无 WS1-B 文档、无 uvoutput（grep 0 命中）；方案可行，但不是唯一选项（见 §3.9） | 部分 |
| 1.12 | 新增 setTransferSkinning(bool) 与 remeshedVertexJoints()/remeshedVertexWeights() | 与既有 setter/访问器风格一致（autoremesher.h:233-236、360-382、454-457）；头文件 906 行，加 30 行无压力 | 准确 |
| 1.13 | 在对称/twist 后处理完成后执行 SkinTransfer | 后处理顺序：autoremesher.cpp:1272-1360（镜像 1332-1353、twist 1356-1360）；runPostProcessAndMetrics 在 remesh 末尾调用（1083），finalize 再调一次（1465，带指纹幂等 1421-1422）。可实现，但"之后"意味着镜像来源信息已丢失 | 准确（需补镜像语义，见 1.14、§3.7） |
| 1.14 | 用骨骼命名（Left/Right、.L/.R、_L/_R）或 Bind Pose 坐标配对 | SkinningData 无名字、无坐标（motionguidance.h:41-52）；HEAD loader 只填 boneDirections（cli_mesh_io.cpp:1254-1281），且是"第一个子节点 translation"，不算父链、不含旋转 | 不准确（缺输入通道） |
| 1.15 | 在 cli_gltf_scene.cpp 中为每个 primitive 写 JOINTS_0/WEIGHTS_0 并绑定 node.skin | e825b58 无 cli_gltf_scene.cpp，只有 writeGlb（cli_mesh_io.cpp:769-1030，单 node/单 primitive/无 skins）。df1449d 已新增 cli_gltf_scene.{h,cpp} 与 cli_gltf_export.cpp：exportSkin 分支写 JOINTS_0/WEIGHTS_0（cli_gltf_export.cpp:320-322、374-376），无蒙皮时主动摘掉 node.skin 以免非法 glTF（398-408）；但 main.cpp 的 GltfMeshOutput（main.cpp:658-668）未填 joints/weights | 部分（对 e825b58 不准确；现已被 M8 预实现，接线在 M9） |
| 1.16 | 新增 --transfer-skin（默认开）/--no-transfer-skin/--export-skin | 现有否定旗标模式：--no-uv/--no-uv-pack/--no-normals（cli_args.cpp:747-752）；--skin-map 已存在（cli_args.cpp:688-694、cli_spec.cpp:372-374）。三旗标冗余 | 部分（设计冗余） |
| 1.17 | 验收：带骨骼动画的 glb 重拓扑后拖进 Blender/Unity/Unreal 播放原动画 | df1449d 的 writeGltfScene 会保留 skeleton/animation 文档结构，但 main.cpp 未填 joints/weights，exporter 因此摘掉 node.skin（cli_gltf_export.cpp:398-408），蒙皮不生效；且该验收本身不可机器判定 | 不准确（需接线 + 改成断言） |
| 1.18 | 验收：--symmetry x 镜像后左右侧权重各自对应 | 可判定，但需先定义"何时置换"（见 1.14、§3.7） | 部分 |
| 1.19 | 验收：autoremesher.cpp ≤1500、check_boundaries PASS | e825b58 时 1481；18:07 的并发接线把它推到 1491/1500（只剩 9 行），仍 PASS 但余量已危险 | 准确（但余量见 §3.9） |

---

## 2. 规格缺口与矛盾（可验收性问题）

**2.1 输出通道与默认值矛盾。** OBJ 没有蒙皮通道；--output-format 默认 obj（cli_spec.cpp:427-433）。"输入含蒙皮时默认开启 transfer"在默认输出下是纯计算开销、零产出。默认值必须与"输出能否承载蒙皮"绑定：仅当 --output-format glb/both 或显式 --export-skin 时执行。

**2.2 无骨骼输入的 GLB 写出不成立。** OBJ + --skin-map 的 sidecar 只有 b/w 行（docs/cli-protocol.md:464-470），没有 joints 数组、没有 node 层级、没有 inverseBindMatrices。此时写 JOINTS_0 会指向不存在的 skin。16b 只能对"输入是 rigged GLB（M8）"成立；OBJ 路径只能出 .skin 侧车。df1449d 的 exporter 在没有 JOINTS/WEIGHTS 时会主动摘掉 node.skin（cli_gltf_export.cpp:398-408），这正说明 OBJ→GLB 这条路现在不承载蒙皮，M9 不能靠"文件里有 skins 数组"就写 JOINTS。

**2.3 索引空间未定义。** JOINTS_0 的数值必须索引 skin.joints 数组；SkinningData.boneDirections 的索引空间是"关节槽位"（HEAD loader 用 maxJoint+1 建，cli_mesh_io.cpp:1260-1261），二者只有在 loader 从同一个 skin 建出来时才一致。规格没有要求"写出前断言 joint < len(skin.joints)"，也没有要求写出时把槽位映射到 node 索引（GltfScene.skinJointNodes 已有这个映射，cli_gltf_scene.h:65）。df1449d 的 exportSkin 只检查数组非空与 skinIndex >= 0（cli_gltf_export.cpp:320），没有 joint 上界断言。

**2.4 关节名/bind 坐标缺失。** 见 1.14。另：boneDirections 是给各向异性用的"引导轴"（motionguidance.cpp:463-489），不是骨骼位置，也不是 bind pose 朝向；不要拿它当坐标做配对。

**2.5 法线门的适用域被夸大。** 结论：cos75 只能分开"法线夹角 >75 度"的两片表面（腋下、同一薄片的内外两面）；对平行层（袖子/手臂、并排手指）无效。验收必须写明测的是哪一类，并对平行层承认"只有材质能救"。

**2.6 材质门控的数据来源与几何耦合。** m_faceMaterialIds 只在 --material-boundaries 时传入（HEAD main.cpp:218-219），而它会改变几何：autoremesher.cpp:512 → parameterizer.cpp:366-367、453（SurfaceMesh 的材质边界进入参数化）。为了蒙皮门控而打开它 = 静默改变拓扑。必须新增独立通道（建议 setSkinningFaceMaterials，只给 transfer 用）。

**2.7 输出顶点法线没有核心来源。** SurfaceMesh 只有 faceNormal/normalAngle（surfacemesh.h:63-69），顶点法线是 CLI 自己算的（cli_mesh_io.cpp:490-518）。必须钉死：transfer 内部按面积加权自算，不依赖 CLI 的 normals，否则门控与写出的法线是两套。

**2.8 未匹配/零权重/NaN 的语义未定义，且写出层会"发明"骨骼。** df1449d 的 exporter 把 joint<0 钳成 0（cli_gltf_export.cpp:262），未归一也不校验；若 transfer 漏出 -1/0，整块网格会被绑到 0 号骨（通常是 root），正是"爆点"这一类故障。规格必须写"全有或全无"：只要有顶点无法赋值，整次 transfer 失败并清空输出+告警，而不是部分写出。

**2.9 验收指标不可判定。** "显著低于""自然无撕裂"需要换成：误投顶点计数、阈值（例如 ≤0.5% 顶点且 ≤ 纯欧氏基线的 1/5）、以及夹具里可由 Python 独立算出的 ground truth。

**2.10 确定性比较对象未定义。** 见 1.8。建议以 .skin 侧车字节为主判据（格式里禁止时间戳/路径），GLB accessor 字节为辅。

**2.11 报告面与 R8 冲突。** 新增 result.skin 需要同步 docs/cli-contract.json 的 json 块与 smoke_contract 的字段检查（smoke_contract.py:86-100、235-243）；但契约跑用的是**没有蒙皮输入**的球（smoke_contract.py:217-221），所以 skin 块必须无条件输出（applied:false 也要有全部字段）。同时 cli_report.cpp 已 1475/1500，新 JSON 必须进新 TU。

**2.12 旗标语义。** "默认开的 --transfer-skin"在现有表里没有同型行（否定旗标 --no-uv 的 defaultValue=false 表示"旗标缺席"）。建议只留 --no-transfer-skin + --export-skin；若坚持三旗标，需在 effective_params 回显并解释默认。

**2.13 与 --intent 的关系未写。** transfer 应独立于 intent；MotionGuidance 在 Default 且无 skin 时早退（motionguidance.cpp:504-505），但 SkinTransfer 不应有这条早退。

**2.14 侧车输出格式未定义。** 精度、头行、能否回读都没写；而按"输出顶点数"写出的 sidecar 不能作为同一输入的 --skin-map 回读（HEAD loader 要求 count == 输入顶点数，cli_mesh_io.cpp:1209）。必须声明为 output-only，或另加按 count 匹配的加载模式（不建议在 M9 做）。

---

## 3. 实施方案

### 3.1 文件清单与行数预算

| 路径 | 动作 | 预算 | 说明 |
|---|---|---:|---|
| include/AutoRemesher/SkinTransfer | 新增 | 2 | 单行 #include "../../src/core/param/skintransfer.h"（R9）；名字与 uvtransfer.h 不重名（R9a） |
| src/core/param/skintransfer.h | 新增 | ~170 | SkinTransferLimits/Stats、SkinTransfer 类、mirrorJointPairs 声明；只引 Vector3 与 MotionGuidance |
| src/core/param/skintransfer.cpp | 新增 | ~560 | 网格、最近点、查询、合并、配对 |
| src/core/pipeline/autoremesher_skin.cpp | 新增 | ~170 | 成员函数 applySkinTransfer() 的实现：算输出法线、调 transfer、镜像复制/置换、stats |
| src/core/pipeline/autoremesher_post.cpp | 新增（推荐） | ~215 | 从 autoremesher.cpp 整体搬入三个成员函数（§3.9 表 A） |
| src/core/pipeline/uvoutput.{h,cpp} | 可选 | ~230 | 仅当 lead 选择 §3.9 表 B 的 UV 胶水抽取 |
| src/core/pipeline/autoremesher.h | 修改 | +30 | setTransferSkinning / setSkinningFaceMaterials / setJointBinding（可选）/ 三个访问器 / 五个成员 |
| src/core/pipeline/autoremesher.cpp | 修改 | +4 / -211 | 只留 applySkinTransfer() 的调用与清理；净减（见 §3.9） |
| src/core/pipeline/meshsymmetry.{h,cpp} | 修改（单侧镜像路径需要） | +18 | SymmetryResult 增加 vertexSources（镜像半区顶点→保留半区顶点），只写输出字段，不改几何 |
| src/cli/cli_skin.{h,cpp} | 新增 | ~160 | skinJson()、writeSkinSidecar()、默认策略判定；避免落在 1475 行的 cli_report.cpp |
| src/cli/cli_internal.h | 修改 | +10 | Options 两个字段 + 三个声明 |
| src/cli/cli_args.cpp | 修改 | +25 | --no-transfer-skin、--export-skin 解析与 kUsage |
| src/cli/cli_spec.cpp | 修改 | +6 | 两行 FlagSpec（R8 内，485→491） |
| src/cli/main.cpp | 修改 | +15 | setTransferSkinning(!forSearch && ...)、--export-skin 写出、skinJson 调用（df1449d 1152 行） |
| src/cli/cli_mesh_io.cpp | 不修改 | 0 | M8 已把 GLB 读写迁走（df1449d 1147 行）；M9 不碰，避免冲突 |
| src/cli/cli_gltf_export.cpp | 修改（16b） | -2/+2 | 把 joint<0 钳位改为报错，补 joint 上界断言（496 行） |
| cmake/core_sources.cmake | 生成 | — | python tools/gen_sources.py（自动收录 param/pipeline 新 .cpp） |
| CMakeLists.txt | 修改 | +1 | 仅当新增 CLI TU：add_executable 列表加 src/cli/cli_skin.cpp（R10） |
| docs/cli-help.txt / docs/cli-contract.json / src/cli/cli_usage_generated.h | 生成 | — | python tools/gen_cli_spec.py --write（禁止手改） |

所有新 .cpp 都必须进 CMake（R10）；src/core 下的新文件由 gen_sources.py 自动进 cmake/core_sources.cmake，CLI 的新 TU 必须手加（R10 也检查 CLI）。

### 3.2 SkinningData 的确切语义（必须先钉死，否则写出必错）

| 字段 | 布局 | 语义 | 现状证据 |
|---|---|---|---|
| boneDirections | vector<Vector3>，长度 J | 关节槽位 j 的**引导轴**（单位向量），供各向异性/骨切向用；不是骨骼位置，也不是 bind 朝向 | motionguidance.h:42；消费 motionguidance.cpp:345、472；HEAD 从"第一个子节点 translation"估：cli_mesh_io.cpp:1268-1279 |
| vertexJoints | vector<array<int,4>>，长度 = 源顶点数 | 每顶点最多 4 个关节**槽位索引**，-1 表示空槽 | motionguidance.h:43；HEAD 装载 cli_mesh_io.cpp:1233-1252 |
| vertexWeights | vector<array<double,4>>，同长度 | 与 vertexJoints 对齐的**原始**权重；不保证归一、不保证非负（e825b58 loader 不 clamp） | motionguidance.h:44；M8（df1449d）loader 只把负值 clamp 到 0、不归一：cli_gltf_scene.cpp:720-727 |
| valid(n) | 布尔 | 仅当 boneDirections 非空且两数组长度都等于 n；**不检查** sum、负值、NaN、joint 范围、joint 上界 | motionguidance.h:46-51 |

结论三条：

1. valid() 成立 ≠ 可写 GLB；SkinTransfer 必须自己完成过滤、合并、截断、归一。
2. J（boneDirections.size()）是唯一的关节数上界；写出前必须断言 0 ≤ joint < J，并在 16b 里进一步断言 < len(skin.joints)。
3. 不要在 M9 里改 boneDirections 的既有语义（M6 的引导质量依赖它）；只允许**追加**可选字段（jointNames/jointPositions）。

### 3.3 SkinTransfer 公开接口（命名空间、类、输入输出、误差保证）

~~~cpp
namespace AutoRemesher {

struct SkinTransferLimits {
    double normalCosine = 0.25881904510252074; // cos(75 deg)
    int searchRings = 8;                       // ring cap, same as UvTransfer::locateDetailed
    double windowFactor = 2.0;                 // a gated tier may win only if its distance <= windowFactor * nearest
    size_t emergencyScans = 1024;              // serial full scans for ring-missed vertices
    int smoothingPasses = 0;                   // 0 = off (default)
    double smoothingSelfWeight = 0.6;          // same ratio as motionguidance.cpp:386
};

struct SkinMirrorStats {
    size_t pairedByName = 0;
    size_t pairedByPosition = 0;
    size_t unpaired = 0;      // joints with no partner (kept in place)
    size_t conflicts = 0;     // name pair contradicted by position; dropped
};

struct SkinTransferStats {
    bool applied = false;
    size_t vertices = 0;
    size_t matchedSameMaterial = 0;   // tier 0
    size_t matchedByNormal = 0;       // tier 1
    size_t matchedByMaterialOnly = 0; // tier 2
    size_t matchedByDistance = 0;     // tier 3
    size_t emergencyScans = 0;
    size_t unmatched = 0;
    size_t truncatedVertices = 0;     // more than 4 merged influences
    size_t droppedInfluences = 0;     // non-finite / negative / out-of-range
    size_t fallbackSingleBone = 0;
    size_t smoothingMoves = 0;
    size_t mirrorCopied = 0;          // one-sided source: weights copied from the kept half
    size_t mirrorSwapped = 0;         // joints replaced through the pairing table
    size_t mirrorSwapFallback = 0;    // joint had no partner
    double maxSumError = 0.0;         // max |sum-1| after the final write (double)
    bool mirrorKeepMode = false;      // true when the source already had both sides
};

class SkinTransfer {
public:
    // Borrows every array; they must outlive the object.
    SkinTransfer(const std::vector<Vector3>& sourceVertices,
        const std::vector<std::vector<size_t>>& sourceTriangles,
        const SkinningData& sourceSkinning,
        const std::vector<int>* sourceFaceMaterials = nullptr,
        const SkinTransferLimits& limits = SkinTransferLimits());

    bool valid() const;

    // out->boneDirections is copied from the source; out->vertexJoints/Weights are
    // sized to vertices.size().  sourceTriangleOfVertex (optional) receives the
    // chosen source triangle per output vertex, or UINT32_MAX.
    bool transfer(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces,
        const std::vector<int>* faceMaterials,
        SkinningData* out,
        SkinTransferStats* stats = nullptr,
        std::vector<uint32_t>* sourceTriangleOfVertex = nullptr) const;

    // Name-first pairing, coordinate fallback.  jointNames/jointPositions may be
    // empty: an empty channel simply does not contribute.  Returned table maps
    // joint -> mirrored joint, -1 where there is no partner.
    static std::vector<int> mirrorJointPairs(const std::vector<std::string>& jointNames,
        const std::vector<Vector3>& jointPositions,
        int axis, double plane, double tolerance,
        SkinMirrorStats* stats = nullptr);
};

}
~~~

**误差保证（post-conditions，transfer 返回 true 时逐顶点成立）：**

1. 对每个 v：0 ≤ joints[v][k] < J 或 (joints[v][k] == -1 且 weights[v][k] == 0)；不允许其他组合。
2. 权重全为有限非负数；|sum(weights[v]) − 1| ≤ 1e-12（double 域，实测应为 ≤ 4 ulp）；写成 float32 后 ≤ 3e-7。
3. 有效骨骼数（w>0 的槽）∈ [1,4]；槽位顺序按 (w 降序, joint 升序)。
4. NaN/Inf 既不进入比较也不进入输出；出现即计数并丢弃。
5. 任一顶点无法赋值 ⇒ transfer 返回 false 且 out 被清空（全有或全无），由管线报 warning；不允许"部分顶点 -1/0"流到写出层。

**确定性（跨 --threads）：**

- 构建阶段单线程、按 (cellKey, triangleIndex) 全序排序，不依赖哈希遍历顺序。
- 查询阶段 tbb::parallel_for 按输出顶点下标分块，每顶点只写自己的槽；无任何浮点归约、无 atomic<double>。
- 统计量在并行结束后串行重算一遍（O(V)），避免 atomic 累加引入顺序差异。
- 平局裁决用显式全序（见 3.6）；不依赖 std::sort 的稳定性。

**3.3.1 并发实施快照（18:05-18:07，工作树未提交，供 lead 对照）**

审查收尾时工作树出现了 #15/#16a 的实现：src/core/param/skintransfer.{h,cpp}（106/676 行）、include/AutoRemesher/SkinTransfer、src/core/pipeline/autoremesher_skin.cpp（144 行，applySkinTransfer 定义）、autoremesher.{h,cpp} 的 API 与调用（setTransferSkinning/setSkinningFaceMaterials/访问器；autoremesher.cpp:1362-1370）、motionguidance.h 的 SkinningData 追加 jointNames/jointPositions（正是决策 1 的 (a) 方案），以及 main.cpp 的默认策略与失败告警（main.cpp diff：glb 输入 + glb 载体才开启；setSkinningFaceMaterials 与 --material-boundaries 解耦）。尚无 --no-transfer-skin/--export-skin 旗标与 .skin 侧车。已读代码，与本文建议的对照如下。

已对齐的部分：

- Top-4 在排序后截断、再按截断后的和归一（skintransfer.cpp:351-368）；比较器 (weight 降序, joint 升序)（351-355）。
- NaN/非正权重过滤（332）、sum 退化守卫（361）、全有或全无（602-606）；TBB 按顶点下标写（459），统计只用 atomic 计数、权重无归约。
- 法线门 + 材质门 + 无门控兜底，且分别计数（288-301、478-504）；可选 1-ring 平滑后在 555-563 重归一。
- 配对名字优先、坐标兜底，结果排序去重（610-673）。

必须先修的四处（按严重度）：

1. **关节上界没有校验**：mergeWeights 只查顶点下标（327），不查 joint < boneDirections.size()（330-333）；sidecar 的 b 行少于 joint 编号时会输出越界 JOINTS_0，而且能通过末尾的合法性检查（576-599 只查权重）。修法：过滤 joint >= J，或在 applySkinTransfer 里对每个槽断言。
2. **源顶点权重未先归一**：334 直接用 barycentric × weight；HEAD loader 不归一、sidecar 也接受任意数（cli_mesh_io.cpp:1327-1341），三个角的权重和不同时，重心插值的相对贡献会被各角的和缩放。修法：按 §3.6 步骤 1 先除以每个源顶点的合法槽和。
3. **半身镜像只置换索引、不复制预影像**：autoremesher_skin.cpp:100-136 用输入 bbox 判定单侧（思路正确，等价于 §3.7 的 auto），但对镜像侧顶点直接拿"跨平面查询得到的权重"再换索引；跨平面查询的距离/法线都可能不对，换索引修不了值。修法：mirrorHalf 输出 vertexSources，按 §3.7 从保留半区复制后再置换。
4. **退化三角形的法线门被当成通过**（skintransfer.cpp:283-286：normalLength<=1e-15 时 normalPass 仍为 true）：应显式拒绝并计数，避免零面积三角形参与权重；target 法线在 autoremesher_skin.cpp:37-42 也把退化顶点伪造成 +Y，同样应改为"法线未知→关闭法线门"。

其余差异（不阻塞，但要记录）：

- 网格容器仍是 unordered_map<CellKey, pair<size_t,size_t>>（133）加每次查询 find（268），内存量级接近 UvTransfer 而非本文建议的排序 CSR；1M 面上限更高，但不影响确定性（查询只按 key 取，不遍历哈希）。
- 环上限取 min(64, 网格跨度)（245-248），实际由 settled 判定提前退出（252-259），最坏 129³ 次 cell 查找，需在性能门禁里观察。
- stats 只有 matched/fallback/normalRejected/materialRejected/unmatched/最大误差/最大影响数；本文 §3.10 的 result.skin 字段（truncated/dropped/mirror.*）需要裁剪或扩展。
- buildMirrorJointPairs 只输出 pairs，没有 unpaired/conflict 计数（autoremesher_skin.cpp:116-136 无法报告"换不了"的关节）。
- 目标材质取"首个关联面的材质"（autoremesher_skin.cpp:59-66），不是每顶点材质集合；且仅当 m_remeshedFaceMaterialIds 存在（= --material-boundaries 或 glb 输入的 material 分支）时材质门才真正生效——§2.6 的"独立通道"只解决了一半。
- 没有逐顶点 sourceTriangle 输出，门禁只能靠 .skin/GLB 断言；若要按 §3.7 做诊断，可后补一个可选输出。
- CLI 默认策略目前只覆盖"glb 输入 + glb 载体"（main.cpp diff），OBJ+--skin-map+--export-skin 走不到迁移；--no-transfer-skin/--export-skin 旗标未加。

### 3.4 最近面数据结构：均匀网格 vs BVH

| 维度 | 均匀网格（推荐） | 轻量 BVH |
|---|---|---|
| 构建 | O(T log T) 排序；实现 ~120 行 | 中位分割/SAH，~200-300 行；1M 三角形约 0.5-1 s |
| 查询 | 环形展开，局部性好；输出顶点本来就在源面附近 | O(log T)，但每次要遍历栈 |
| 内存 | 扁平三角形 12 B/面 + key 16 B/面 + entries 4-6 B/面 ≈ 40-55 MB / 1M 面 | 节点 ~32 B × 2T ≈ 64 MB / 1M 面 |
| 与仓库一致性 | UvTransfer（uvtransfer.cpp:123-166）与材质映射（autoremesher_internal.h:333-348）都是网格 | 无先例（isotropicremesher 的 AABB 树是第三方，接口不匹配） |
| 平局/确定性 | 排序后 CSR 顺序天然确定 | 同样可确定，但遍历顺序更易受构建细节影响 |

**结论：用均匀网格，但不要照抄 UvTransfer 的容器。** UvTransfer 用 unordered_map<CellKey, vector<size_t>> 再扁平化（uvtransfer.cpp:123-166），并深拷贝顶点/三角形/UV（97-103）；在 1M 面上这套容器约 100-200 MB。SkinTransfer 改为：

- 只借用源数组（不拷贝顶点/权重），扁平化三角形为 uint32（源顶点数 > UINT32_MAX 时 valid()=false）；
- 收集 (cellKey, triIndex) 二元组，按 (x,y,z,tri) 全序排序，扫描压缩成 offsets+entries（CSR）；查询时每个 cell 的三角形天然按 tri 升序；
- 源面法线按需现算（9 乘 6 加），不缓存（省 24 MB）；
- 源顶点归一权重按需现算（3 个顶点 × 4 槽），不缓存（省 48 MB / 1M 顶点）。

**预算（估算，不是实测；按 1M 源三角形 / 200k 输出顶点）：** 构建 0.2-0.4 s（排序主导）；查询 8 线程 0.02-0.05 s，1 线程 0.1-0.3 s；峰值额外内存 ≤ 60 MB。若实测构建 > 0.5 s 或查询 > 0.5 s，再考虑 BVH 或按岛建网格（见 §4.5 决策 5）。

### 3.5 查询、门控与兜底顺序

每个输出顶点 p：

1. n_p = 输出网格上按面积加权的顶点法线（自算，归一）；退化则"法线未知"。
2. 材质集 M(v) = 该顶点所有关联面的材质 id 去重集合；输出材质数组缺失/长度不符 ⇒ 材质未知。
3. 以 p 所在 cell 为中心按 ring 展开（ring 0..searchRings），对每个候选三角形算最近点与重心坐标，并按 tier 记录"最近者"（d²、tri）。

| tier | 谓词 | 计数 | 用途 |
|---|---|---|---|
| 0 | 材质已知且 tri 材质 ∈ M(v)，且法线已知且 dot(n_p, n_f) ≥ cos75 | matchedSameMaterial | 最严格，抗串扰主力 |
| 1 | 法线门通过（材质未知或不同） | matchedByNormal | issue 的主门 |
| 2 | 材质门通过（法线不合格或未知） | matchedByMaterialOnly | 折痕/薄片正反面 |
| 3 | 无门控（纯欧氏） | matchedByDistance | issue 的兜底 |
| — | 环形搜索完全无候选 | emergencyScans | 串行全量扫描，按输出顶点升序，上限 1024 次；仍无则 unmatched |

**选择规则（关键，防"远处的合格面打败近处的真面"）：**

- 设 D² = 四个 tier 各自最近距离的最小值；
- 从 tier 0 起，取第一个满足 d²(tier) ≤ windowFactor² × D² 的 tier 的最近候选；
- 同一 tier 内 d² 相等时取 tri 更小者；跨 tier 不比较 d²，只按上面这条窗口规则。

例：tier 1 的最近面在 3.9 倍平均边长外、tier 3 的真面在 0.1 倍处，则窗口判据让 tier 3 胜出。这个规则替换 issue 里"优先同材质+法线，无匹配才降级"的纯字典序，避免材质门把采样点推到很远的错误表面。

**环形早退：** 不采用 UvTransfer 的 bestRing 单一阈值（它只跟踪一个 tier），而用窗口上界：当 (ring−1) × cellSize > windowFactor × sqrt(D²) 时停止展开（D² 用当前已知最优）。cellSize = 源网格平均边长（与 uvtransfer.cpp:107-120 同法）。这个界是保守的（cell 距离是欧氏距离的下界），不会漏掉可能入选的候选。

**材质门的前提（§2.6）：** 需要独立的源面材质通道 + 输出面材质映射。建议：

- 新增 setSkinningFaceMaterials(sourceFaceMaterials)：只进 transfer，不进 setFaceMaterialIds，避免改了 --material-boundaries 的几何语义；
- 输出面材质在合并岛时用现成的 mapFaceMaterialsToCentroids（autoremesher_internal.h:310-348）另算一份到 m_remeshedSkinMaterialIds（仅当 transfer 开启）；不要复用 m_remeshedFaceMaterialIds，后者只在 hasFaceMaterials 时存在（autoremesher.cpp:202、888-893）。

### 3.6 Top-4 截断与归一化的数值细节

~~~text
输入: 最近三角形 tri=(i0,i1,i2)，重心坐标 (l0,l1,l2)，源 SkinningData skin，J=boneDirections.size()
1) 对每个角 c: sum_c = 所有合法槽的 skin.vertexWeights[ic][s] 之和
   合法 = (j>=0 && j<J && isfinite(w) && w>0)
2) 累加表 infl[]（最多 12 项，joint 去重）:
   for c in 0..2:
     if !isfinite(lc) || lc <= 0 || sum_c <= 0: continue
     for s in 0..3:
       j = skin.vertexJoints[ic][s]; w = skin.vertexWeights[ic][s]
       if (j<0 || j>=J || !isfinite(w) || w<=0) { ++dropped; continue }
       infl.add(j, lc * w / sum_c)      // 先按源顶点归一，再乘重心
3) infl 按 (w 降序, j 升序) 全序排序（joint 已去重，故是全序）
4) k = min(4, infl.size)；若 k==0 → 单骨兜底
5) sum = 前 k 项之和；若 !(isfinite(sum) && sum > 1e-12) → 单骨兜底
6) out.j[t] = infl[t].j; out.w[t] = infl[t].w / sum   (t<k)
   out.j[t] = -1; out.w[t] = 0                        (k<=t<4)
7) 记录 |Σout.w − 1| 到 stats.maxSumError
~~~

**平局裁决：** 合并后 joint 唯一，比较器 (w desc, j asc) 是全序；等权时小 joint 在前，满足 issue 要求。不要用"先出现者优先"——那会依赖三角形角的顺序。

**零权重：** 在进入 infl 前就过滤 w<=0；归一后若某个 w/sum 下溢为 0（极端小权重），该槽仍保留但按"有效骨骼数"统计时不计；只要 k≥1 且 sum>0，至少 1 根骨。

**NaN 的三条来源与处理：**

- 重心坐标 NaN（退化三角形、除零）：closestPointOnTriangle 在退化成点时给出 (1,0,0)（uvtransfer.cpp:70-76 的写法）；若仍非有限，直接按"该角权重 0"跳过；三角都无效 → 单骨兜底。
- 源权重 NaN/Inf：过滤并计数。
- 距离比较 NaN：只在 d² 有限时参与比较（用反向写法 if (!(d2 < best))，NaN 自然落选）。

**单骨兜底：** 取 tri 三角中重心坐标最大且含合法槽的顶点，选其最大合法权重 j，输出 (j:1.0)；若三个角都没有合法槽（源 skinning 在该处全空）→ 该顶点 unmatched；整块 transfer 失败（全有或全无）。计数 fallbackSingleBone。

**为什么不做 residual hack：** 把 1−sum 加到最大权重上可以做到"逐位可验证的 1.0"，但会让最大权重略 >1（1e-16 级），破坏"w ≤ 1"的隐含约定；除以 sum 的误差已经在 4 ulp 内，门禁取 1e-5（float32 后）足够。

**可选平滑（默认关）：** 1-ring、读旧写新（ping-pong）、只对 w>0 的槽；邻居过滤条件：d(n_v,n_u) ≥ cos60、且两面材质集有交集；0.6 self + 0.4 邻居均值（motionguidance.cpp:386 的比例），再走一遍步骤 3-6（重截断+重归一）。平滑后重新计数 truncated。默认关的理由：M9 的首要验收是"不串扰 + 确定性"，平滑是观感优化，且会模糊刚性权重。

### 3.7 对称镜像骨骼配对与置换

**配对规则（名字优先，坐标兜底）：**

| 规则 | 例子 | 说明 |
|---|---|---|
| 独立 token Left/Right（不区分大小写，按非字母数字切分） | LeftArm ↔ RightArm、upper_left ↔ upper_right | 最高优先 |
| 尾缀 .L/.R | hand.L ↔ hand.R | |
| 尾缀 _L/_R | thigh_L ↔ thigh_R | |
| 尾缀 -L/-R | arm-L ↔ arm-R | |
| 单独的 L/R token（长度 1，且是独立 token） | arm_L ↔ arm_R | 不接受 armL/armR（歧义太大） |
| CamelCase 内的 Left/Right 词边界 | LeftUpLeg ↔ RightUpLeg | 要求后接大写或结尾 |
| 大小写保留 | left/right、LEFT/RIGHT | 替换时保留风格 |
| 无匹配 | root/spine/hips | 交给坐标规则 |

**坐标规则（需要 bind pose 世界坐标与对称面）：**

- 候选 m = "把 j 的坐标关于平面对称后最近的那个关节"；要求互为最近（m[m[j]]==j）、分居平面两侧（或都在平面上）、且 ||x_j−plane| − |x_m−plane|| ≤ tol。
- tol 取 0.01 × 输入 bbox 对角线（独立于 --symmetry-tolerance 的 0.002 缝容忍），可由 limits 调整。
- 名字与坐标冲突时：名字胜，计 conflicts；坐标只补名字没配上的空位。

**置换策略（关键修正）：不要无条件置换。** 判据是"输入源是否单侧"，不是"顶点在哪一侧"：

~~~text
mode:
  if (!mirrorRun || pairs.empty()) -> keep（不置换，告警计数）
  countPos/countNeg = 源顶点在平面两侧（排除 |x-plane|<=tol 的缝带）的计数
  sourceTwoSided = min(countPos,countNeg) >= max(1, 1% * total)
  if (sourceTwoSided) -> keep：源两侧都有几何，空间迁移已经落到各自骨骼
  else -> copy+swap：源单侧，镜像半区是"造出来的另一半"

copy+swap:
  依赖 mirrorHalf 输出的 vertexSources（新增字段：镜像顶点 -> 保留半区顶点）
  for v on the non-kept side:
      outJ/outW[v] = outJ/outW[vertexSources[v]]        // 复制，不重新查询
      for k: j = joints[v][k]; joints[v][k] = (pairs[j] >= 0 ? pairs[j] : j)
              pairs[j] < 0 -> ++mirrorSwapFallback
  缝上顶点（|x-plane|<=tol）不动
~~~

为什么必须这样：

- **源双侧**（常见：完整角色 + --symmetry x 只想强制对称拓扑）：镜像半区是保留半区的复制，但角色本身左右对称，复制品在语义上就是对侧肢体；源里对侧几何存在，最近面迁移会自然给出对侧骨骼。再置换 = 换错。
- **源单侧**（半身建模，靠镜像补另一半）：镜像半区的几何在源里没有支撑，直接查询会跨过平面、距离 2|x| 且法线可能相反，门控会把结果推到更远的面；正确做法是从保留半区预影像复制权重再置换。
- 若源单侧但骨架也只有单侧（配对表空），无法置换：keep + 告警 skin_mirror_unpaired；此时镜像半区跟随保留半区骨骼（可见变形错误，但不是 NaN/爆点）。

**mirrorHalf 需要的改动（约 18 行，输出字段，不改几何）：** SymmetryResult 增加 std::vector<size_t> vertexSources，语义"输出顶点 -> 输入顶点；镜像顶点指向保留半区的预影像，缝上自反，切割新点为 npos"。填点：meshsymmetry.cpp:92-104（originalToKept）、:335-349（mirrorIndex 建立处）。因为只加字段，顶点/面数组逐字节不变，meshsymmetry.cpp:47-53 提到的 sha 门不受影响。

**备选（不改 mirrorHalf）：** 用"把 v 关于平面对称后，在保留半区输出顶点里做精确查找（tol 1e-9 空间哈希）"找预影像。可行但多一层浮点相等判断，且在缝附近更容易错配；推荐第一个方案。

### 3.8 管线接入

~~~cpp
// autoremesher.h（新增，约 30 行）
void setTransferSkinning(bool enabled) { m_skinTransferEnabled = enabled; }
void setSkinningFaceMaterials(const std::vector<int>& ids) { m_skinningFaceMaterials = ids; }
void setJointBinding(const std::vector<std::string>& names,
                     const std::vector<Vector3>& positions) { ... }      // 见决策 1
const std::vector<std::array<int, 4>>& remeshedVertexJoints() const;
const std::vector<std::array<double, 4>>& remeshedVertexWeights() const;
const SkinTransferStats& skinTransferStats() const;
private:
void applySkinTransfer();          // autoremesher_skin.cpp
bool m_skinTransferEnabled = true;
std::vector<int> m_skinningFaceMaterials;
std::vector<int> m_remeshedSkinMaterialIds;
SkinningData m_remeshedSkinning;
SkinTransferStats m_skinTransferStats;
~~~

**执行点：** runPostProcessAndMetrics 的末尾（autoremesher.cpp:1394-1407 的指标之后、写指纹之前），条件 m_skinTransferEnabled && m_skinningData.valid(m_vertices.size()) && 输出非空。进入函数第一件事是清空 m_remeshedSkinning/stats/材质数组（幂等，重跑覆盖）。

**search 实例跳过：** main.cpp 的 configureRemesher 里加一行 target->setTransferSkinning(!forSearch && <默认策略>)，与 symmetry/twist/deviation 的写法一致（HEAD main.cpp:245、263、258）。这样 --auto-select 的 2-6 个候选不会各付一次迁移成本。

**幂等与 finalize：** finalizePostProcess 的早退分支（1465 附近）要在 return true 前补一条：若 enabled 但 m_remeshedVertexJoints.size() != m_remeshedVertices.size()，调用 applySkinTransfer()。不要把开关加进 postProcessFingerprint（它只该覆盖会移动几何的设置；加进去会导致切换开关时重做镜像）。

**失败语义：** transfer 返回 false（源无有效权重 / unmatched）→ 清空权重、m_diagnostics 计一个 skinTransferFailed、Log::write(Normal) 一条；CLI 侧发 warning code=skin_transfer_failed。不要静默写出空权重。

### 3.9 autoremesher.cpp 行数预算与精确搬移清单

现状：e825b58 为 1481 行；18:07 的并发接线已经加到 1491/1500（只剩 9 行，tools/boundary_baseline.json 的 r8_exempt_files 为空，没有任何豁免）。任何后续修改（joint 上界校验、M10 切线、M12 多 mesh）都会越线，所以表 A 的搬移必须先做。

**表 A（推荐，零语义风险）：整体搬三个成员函数到 src/core/pipeline/autoremesher_post.cpp**

| 行段（HEAD） | 内容 | 目标 | 行数 |
|---|---|---|---:|
| 1256-1270 | AutoRemesher::packRemeshedUvs() | autoremesher_post.cpp 原样 | 15 |
| 1272-1408 | AutoRemesher::runPostProcessAndMetrics() | autoremesher_post.cpp 原样 | 137 |
| 1410-1468 | AutoRemesher::finalizePostProcess() | autoremesher_post.cpp 原样 | 59 |
| 合计 | | | **211** |

搬完 1481 − 211 = 1270，再加 transfer 调用/清理约 6 行 ⇒ **约 1276**，余量 224。新 TU 需 include <AutoRemesher/AutoRemesher>、<AutoRemesher/UvUnwrap>、<AutoRemesher/UvCharts>、<core/pipeline/autoremesher_internal.h> 等（按编译错误补齐），不需要改头文件（三个函数已在 autoremesher.h:510、900-901 声明）。验证：eqcheck 锚点 + 一个固定 fixture 的 OBJ 坐标逐字节不变。

**表 B（issue 原文方案，可选第二步）：UV 胶水抽取到 pipeline/uvoutput.{h,cpp}**

| 行段（HEAD） | 内容 | 目标函数 | 行数 |
|---|---|---|---:|
| 663-671 | polygonUvArea | uvoutput.cpp: polygonUvArea | 9 |
| 675-701 | planarFaceUvs | uvoutput.cpp: planarFaceUvs | 27 |
| 746-751 | 取岛的 vertexUvs、判完整 | buildIslandUvs 入参 | 6 |
| 761-823 | unwrapAppearanceUvs + UvTransfer 兜底 + 面积兜底 | IslandUvResult buildIslandUvs(request) | 63 |
| 832-874 | 岛内 min/max 与 UV 条带平移 | shiftIslandUvs(result, uvCursor, ...) | 43 |
| 894-901 | 追写 m_remeshedVertexUvs/FaceUvs | 调用点保留（约 8 行） | 8 |
| 902-918 | chart id 重基 | rebaseIslandCharts(offset, charts, out) | 17 |
| 923-947 | 通道不完整时的丢弃与计数 | dropIncompleteUvChannels(...) | 25 |
| 948-980 | 双通道统一归一 | normalizeUvChannels(vertexUvs, faceUvs) | 33 |
| 合计 | | | **约 231 行移出，约 45 行调用留下，净 −185** |

**取舍建议：先做表 A，再做/不做表 B。** 理由：R8 只要求"文件不超 1500"，表 A 用逐字搬移就把预算问题永久解决，且能被 eqcheck 机械验证；表 B 的 UV 段与网格合并（876-893）、材质映射（753-759）交织，重排顺序的风险远高于收益。issue 原文是"必要时"，表 A 满足"必要"。若 lead 坚持 uvoutput，按上表逐段搬，做完后另跑 uv_accept.py 与 glb_quads.py。

### 3.10 CLI：旗标、默认策略、侧车与报告

**旗标（建议两个）：**

| 旗标 | 类型 | 默认 | 分组 | pushedToCore | 说明 |
|---|---|---|---|---|---|
| --no-transfer-skin | Bool | false（旗标缺席） | output | true | 关掉迁移；与 --no-uv/--no-uv-pack 同型 |
| --export-skin PATH | Path | 无 | io | false | 写 .skin 侧车（输出顶点权重） |

不加 --transfer-skin：默认开由"输入有效 skinning && 输出能承载"决定，正向旗标在现有表里没有同型行（§2.12）；如果 lead 坚持 issue 字面，再加一行 Bool defaultValue "true"，但要在 effective_params 回显，说明它不改变默认。

**默认策略（main.cpp）：**

~~~text
transferWanted = !options.noTransferSkin
                 && skinningData.valid(vertices.size())
                 && (options.outputFormat != "obj" || !options.exportSkinPath.empty());
target->setTransferSkinning(!forSearch && transferWanted);
~~~

**--export-skin 的格式（必须确定性，才能做逐字节门禁）：**

~~~text
# autoremesher skin v1 vertices=<N> joints=<J>
b <joint> <dx> <dy> <dz>                 (J 行，%.9g，单位化后的 boneDirections)
w <vertex> <j0> <w0> <j1> <w1> <j2> <w2> <j3> <w3>   (N 行，%.17g；空槽写 -1 0)
~~~

- 头行只含格式版本与计数，**禁止时间戳、路径、版本号**（否则 --threads 1/4 的字节比较没有意义）。
- 原子写：临时文件 + replaceFile（cli_mesh_io.cpp:520 附近注释的模式），失败时清临时文件。
- 语义声明为 output-only：输出顶点数与输入不同，不能回喂给同一输入的 --skin-map（loader 要求 count 相等，cli_mesh_io.cpp:1209）。要回读就必须另写按 count 匹配的加载模式，不在 M9。

**结果 JSON（新 TU，不碰 cli_report.cpp）：**

~~~json
"skin":{"applied":true,"vertices":20000,"joints":24,
  "matchedSameMaterial":19000,"matchedByNormal":800,"matchedByMaterialOnly":150,
  "matchedByDistance":48,"emergencyScans":0,"unmatched":0,"truncated":12,
  "droppedInfluences":0,"fallbackSingleBone":0,"smoothingMoves":0,
  "maxSumError":3.3e-16,"mirror":{"applied":true,"mode":"keep","axis":1,"plane":0.0,
    "pairedByName":22,"pairedByPosition":2,"unpaired":0,"conflicts":0,
    "copied":0,"swapped":0,"swapFallback":0}}
~~~

- 无条件输出该块（applied:false 时数值全 0/空），因为契约冒烟跑的是无蒙皮球（smoke_contract.py:217-221），列进 docs/cli-contract.json json 块后必须每跑都有。
- 生成器：python tools/gen_cli_spec.py --write（help/contract flags/usage header 一次生成）；随后 --check 必须过。
- 字段表写进 contract 的 json.skin（新块），并在 roundCoverage 里为 M9 记一个 flags:true 或 reason（否则 R20 覆盖检查会问"M9 没有旗标也没有理由"；smoke_contract.py:93-133）。

**GLB（16b，M8 已落地 df1449d）：** 在 main.cpp:658-668 填 meshOut.joints/weights 两个指针（2 行），由 cli_gltf_export.cpp:320-322 的 exportSkin 分支写 accessor、374-376 挂属性。不要在 exporter 里再做归一（归一必须在核心完成）；但要把 joint<0 的钳位（cli_gltf_export.cpp:262）改成报错、补 joint < len(skin.joints) 的断言，否则 §2.8 的静默爆点会回来。核心侧写出前断言 joint < J 且 weights 和 = 1±1e-12。注意 exporter 在缺 JOINTS 时会摘掉 node.skin（398-408）：这是安全退化，但也意味着"忘了接线"会静默变成"没有蒙皮"，所以门禁必须在"输入有 skin 且未 --no-transfer-skin"时断言 JOINTS 存在。

### 3.11 行数预算汇总（实施后必须核对的数）

| 文件 | 现状 | 预算上限 | 预计 | 结论 |
|---|---:|---:|---:|---|
| src/core/pipeline/autoremesher.cpp | 1491（18:07，并发） | 1500 | 1276（表 A）或 1299（表 B） | 现在只剩 9 行；搬移后留 200+ |
| src/core/pipeline/autoremesher_post.cpp | 新 | 1500 | 215 | 通过 |
| src/core/param/skintransfer.cpp | 新 | 1500 | 560 | 通过 |
| src/core/pipeline/autoremesher_skin.cpp | 新 | 1500 | 170 | 通过 |
| src/core/pipeline/autoremesher.h | 906 | 1500 | 936 | 通过 |
| src/cli/main.cpp | 1152（df1449d） | 1500 | 1167 | 通过 |
| src/cli/cli_report.cpp | 1475 | 1500 | 1475（不动） | 任何新增都必须进 cli_skin.cpp |
| src/cli/cli_mesh_io.cpp | 1147（df1449d） | 1500 | 1147（不动） | 通过 |
| src/cli/cli_gltf_export.cpp | 496（df1449d） | 1500 | 496 | 通过 |
| src/cli/cli_spec.cpp | 485 | 1500 | 491 | 通过 |

---

## 4. 依赖、冲突与顺序

### 4.1 依赖图（谁卡谁）

~~~text
M6（已完成）  SkinngingData/boneDirections/MotionGuidance —— M9 只能追加字段，不能改语义
   |
#15 SkinTransfer（param，算法 + 单测夹具） —— 不依赖 M8
   |
#16a 核心 API + autoremesher_skin.cpp + .skin 侧车 + CLI 旗标 + mirror 配对
   |                                   \
   |                                    \--> #22 契约/GUI（新旗标、result.skin 字段）
   v
#16b GLB JOINTS_0/WEIGHTS_0  <—— M8：GLB scene 读入 + 保留 skeleton/animation 的写回（进行中）
   |
   v
M10 切线（共享 primitive 属性写出路径） —— M12 多 Mesh（每个 target 各自一份 JOINTS/WEIGHTS）
~~~

硬依赖两条：

1. #16b 依赖 M8 的 writeGltfScene 与 skin 元数据（node 名、bind 世界坐标、skinJointNodes）。M8 已于 df1449d 落地，writeGltfScene 与 skinJointNodes 就位；仍缺的是 node 名/bind 坐标进入核心的通道（配对用）与 main.cpp 的 joints/weights 接线。
2. #16 的镜像配对依赖"关节名 + bind 坐标"数据通道。若 lead 决定不加字段，则坐标配对只能在显式给了 --symmetry-plane 的 run 里做，默认 run 退化为"不置换 + 告警"。

### 4.2 冲突清单（同一文件/同一 hunk 的竞争）

| 冲突面 | 谁在碰 | 现状 | 处理 |
|---|---|---|---|
| src/cli/main.cpp 的输入/输出段 | M8（已落地）、M9、M10 | df1449d 后 1152 行，已有 GltfScene 分支与 writeGltfScene 调用 | M9 只在 configureRemesher 加 1 行、在写出段加 1 次 sidecar/JSON 调用；以 df1449d 为基线 |
| CMakeLists.txt 的 add_executable 列表 | M8 已加 4 个新 TU（df1449d）；M9 要加 cli_skin.cpp；M10 可能加自己的 TU | 同一 hunk | M9 追加一行；R10 会检查遗漏 |
| src/cli/cli_mesh_io.cpp | M8 已把 writeGlb/loader 迁出（df1449d，1351→1147） | M9 若在这里加蒙皮等于复活第二套写出器 | M9 不动该文件（16b 只碰 cli_gltf_export.cpp 的一处钳位，且需 M8 owner 同意） |
| src/cli/cli_report.cpp（1475/1500） | M9 的 result.skin、M10/M11/M12 的报告字段 | 只剩 25 行 | 每个里程碑新增 JSON 都进各自新 TU（cli_skin.cpp），禁止在 cli_report.cpp 里堆 |
| src/core/pipeline/autoremesher.cpp（1481/1500） | M9 搬 211 行；M10/M12 也要空间 | 只剩 19 行 | 一次性做表 A 的搬移，之后所有里程碑都受益 |
| docs/cli-contract.json / docs/cli-help.txt / cli_usage_generated.h | 所有加旗标的里程碑 | 生成物，--write 会整体重写 flags 数组 | 每次改表后跑 gen_cli_spec.py --write，再 --check；"since" 要先手工写进 contract 才会被保留 |
| src/cli/cli_gltf_scene.h（df1449d 已提交）的 GltfMeshOutput | M9（joints/weights）与 M10（tangents） | 已预留 joints/weights/tangents 三组指针（:83-85） | 冻结该结构；M9 只填，不改字段 |
| src/core/pipeline/meshsymmetry.h（公共头） | M9 加 vertexSources | 未改 | 只加字段，不动已有字段顺序语义；跑 mesh 对称回归 |

### 4.3 基线迁移（审查期间唯一的大事）

- 17:39-18:00：M8 的 #13/#14 以未跟踪文件形式在工作树里长出来（cli_json、cli_gltf_scene、cli_gltf_export、main.cpp/CMake/cli_mesh_io 改动、tools/fixtures/make_glb_fixture.py）。
- 18:02：M8 以 df1449d 提交，工作树恢复干净；18:05 #15 的实现以未跟踪文件出现（skintransfer.{h,cpp}、SkinTransfer 转发头、SkinningData 加 jointNames/jointPositions、core_sources 登记），差异见 §3.3.1。
- 18:02 基线规模：main.cpp 1152 行、cli_mesh_io.cpp 1147（原 1351）、cli_gltf_scene.cpp 1053、cli_gltf_export.cpp 496、cli_gltf_scene.h 119；夹具 audit/fixtures/skinned_multi_material.glb（3088 B）与 tools/fixtures/make_glb_fixture.py 入库。
- 18:04 复跑门禁：check_boundaries 85 文件 / 0 违规（最大 autoremesher.cpp 1481/1500，R10 44 条 0 ghost）；gen_sources 36 sources up to date；gen_cli_spec OK（71 flags；9 个 since=null 是既有欠账，不是本次引入）。

结论：

1. SkinningData/pipeline/autoremesher 的证据在 e825b58 与 df1449d 上一致；glTF 侧一律引 df1449d。
2. #16 可以以 df1449d 为基线直接排期；GltfMeshOutput 已为 M9 预留 joints/weights（cli_gltf_scene.h:83-84），不要改结构。
3. M8 的 loader 已经比 e825b58 强：世界矩阵链、多子节点骨轴、JOINTS/WEIGHTS 解析、skin/node 关系（cli_gltf_scene.cpp:486-516、577-627、687-727、776-815），但**没有**往 joint 名/坐标字段里填（它只填 boneDirections）。18:05 的实现已经在 SkinningData 里加了 jointNames/jointPositions（§3.3.1），剩下的缺口是 loader 填充这两个字段。

### 4.4 建议落地顺序

1. **以 df1449d 为基线**：M8 已收口（构建与门禁由 lead 复核）；记录 main.cpp 1152 / cli_mesh_io 1147 / autoremesher.cpp 1481 三个数。
2. **#15 + #16a 一次落地**（一个垂直切片）：skintransfer.{h,cpp} + 转发头 + autoremesher_skin.cpp + 表 A 搬移 + 头文件 API + CLI 两旗标 + .skin 侧车 + result.skin + 夹具/门禁。
3. **回归**：eqcheck、glb_quads、smoke_contract、check_docs、gen_* --check、新 skin 门禁，全部绿后再动 16b。
4. **#16b**：在 M8 的 writeGltfScene 路径上填 joints/weights；改掉 joint<0 钳位；加 GLB accessor 断言；contract 增 skin 字段。
5. **M10**：切线走同一条属性路径（一次设计，两个属性）。
6. **M12**：多 mesh 时每个 target 各自一份 skin 数组；镜像/配对按 target 的 skeleton 分别算。
7. **#22**：只有 GUI 要暴露 --no-transfer-skin/--export-skin 时才加 GUI 参数与 params_test.go。

### 4.5 必须由 lead 决策的点

1. **关节名/坐标的载体**：(a) 给 SkinningData 追加可选 jointNames/jointPositions（改动最小，M8 loader 直接填）；(b) 新增 setJointBinding(names, positions)（不污染 SkinningData，但多一个 API 与一处 CLI 搬运）；(c) 不加数据，坐标配对只在显式 --symmetry-plane 时做。推荐 (a)。
2. **行数方案**：表 A 逐字搬（推荐）／表 B UV 胶水抽取（issue 原文）／两者都做。
3. **默认开关**：只在"输出 glb/both 或给了 --export-skin"时执行（推荐）／只要输入有 skin 就执行（issue 字面，OBJ 输出下是纯开销）。
4. **16b 的写出路径**：只走 M8 writeGltfScene（推荐；OBJ 输入只出 sidecar）／同时给 legacy writeGlb 加蒙皮（会维护两套写出器）。
5. **材质门**：新增独立材质通道（推荐）／不做材质门（只法线+距离）／复用 --material-boundaries（会改几何，不建议）。
6. **镜像策略**：auto（源单侧才 copy+swap，推荐）／issue 字面的无条件置换（对完整角色是错的）／加 --skin-mirror auto|swap|keep 暴露给用户。
7. **夹具与门禁归属**：M9 扩展 tools/fixtures/make_glb_fixture.py（推荐，避免第二套生成器）还是新写 tools/gates/gen_skin_fixture.py；skin 门禁在 manifest 里设 ci=true（CI 的 binary 作业会自动选中）还是 local-only。

---

## 5. 测试与门禁

### 5.1 现有门禁（实施后必须逐条绿）

~~~bash
python tools/check_boundaries.py .
python tools/gen_sources.py --check
python tools/gen_cli_spec.py --check
python tools/check_docs.py
python tools/smoke_contract.py build/cli/dist/autoremesher.exe --check-help docs/cli-help.txt
python tools/eqcheck.py --check
python tools/gates/gen_glb_fixture.py --exe build/cli/dist/autoremesher.exe
python tools/gates/run.py --gate structure
python tools/gates/run.py --check-coverage
~~~

说明：check_boundaries 覆盖 R1-R10（含 R8 与 R10）；gen_sources --check 覆盖新 core .cpp；gen_cli_spec --check 覆盖"表 == 解析器 == help == contract flags == usage header"；smoke_contract 覆盖字段路径与 --help 快照；check_docs 覆盖 README 路径、help 快照与计划文档"已实现"行的可定位性；eqcheck 是 7 个 CLI 锚点（坐标 1e-6）。

### 5.2 夹具构造方案（没有真实 rigged glb 也能端到端验）

仓库现在已入库（df1449d）一个 2 骨骼、多材质、带 IBM 和动画的 GLB 生成器：tools/fixtures/make_glb_fixture.py（223 行），产出 audit/fixtures/skinned_multi_material.glb（3088 B）。它的结构正好是 M9 需要的骨架：

- 9 个顶点、8 个三角形、两个材质 primitive 共享同一份 POSITION/JOINTS/WEIGHTS（make_glb_fixture.py:84-119、140-168）；
- 2 骨骼 skin：joints=[1,2]、skeleton=1、inverseBindMatrices（121-123、173-178）；
- 权重沿 x 线性混合（1−x, x），天然覆盖"重心插值 + 归一"（99-106）；
- 节点名 Bone/Bone.001（没有 L/R），动画 1 秒（179-183）。

M9 的夹具建议**扩展这个生成器**（决策 7），加三个变体，而不是再写一套：

1. **crosstalk 变体**：在 z=0 的板之外，加一对 z=±0.02 的薄板，法线相反、分属材质 0/1；再给一个"平行双层"（两层法线相同、材质相同）用于**记录局限**（断言不改善，只记录）。
2. **五影响变体**：让某个输出顶点附近三个源顶点各带 2 个关节（共 6 个影响），专门验 Top-4 截断与重归一；再加一个 4 个等权关节的顶点验平局（joint 升序）。
3. **镜像变体**：关节改名 Bone.L/Bone.R（或 Arm.L/Arm.R），并把几何做成"只保留 x<0 的半身"；另做一份"两侧都有"的完整版，用于验证 §3.7 的 auto 策略（单侧 copy+swap、双侧 keep）。
4. **OBJ 孪生**：生成器顺手写一份顶点顺序完全相同的 .obj（9/16/32 个 v + f），因为 HEAD 的 CLI 只读 OBJ（main.cpp:108），要靠 --skin-map 指向同一个 .glb 才能在当前树上跑；M8 落地后同一夹具可直接当 --input。

生成器必须只依赖标准库（json/struct/math），与现有两个夹具生成器的风格一致（tools/gates/gen_glb_fixture.py:1-17、tools/fixtures/make_glb_fixture.py:1-16）。

### 5.3 校验器断言（新门禁 check_skin_output.py）

1. .skin 侧车：行数 = 1 + J + N；每个 w 行的 4 个权重和 |Σ−1| ≤ 1e-12（用 %.17g 解析成 double）；无 NaN/负数；joint ∈ [−1, J)；每个顶点有效骨骼数 ∈ [1,4]。
2. GLB（16b）：JOINTS_0 的 componentType=5123、type=VEC4、count=POSITION.count；WEIGHTS_0 为 5126/VEC4/同 count；逐元素 sum=1±1e-5；joint < len(skins[0].joints)；primitive 带 JOINTS/WEIGHTS 时 node 必须有 skin。
3. 截断：五影响变体里，含 6 影响的顶点只剩 4 个槽、和仍为 1、被丢弃的 2 个影响可从 stats 里对账（dropped/truncated）。
4. 平局：4 等权关节的顶点输出 joint 升序。
5. 镜像（单侧变体）：保留侧顶点权重不变；非保留侧每个顶点的 joint 集合 = 预影像 joint 集合经配对表映射；缝上顶点不变。
6. 镜像（双侧变体）：输出两侧顶点各自对到源同侧骨骼；stats.mirror.mode == keep，swapped == 0。
7. 串扰：用 Python 在夹具上独立算"纯欧氏最近面"的误投计数 baseline，断言工具结果的误投 ≤ baseline/5 且 ≤ 0.5% 顶点（crosstalk 变体）；平行双层变体只记录不设阈值。
8. 确定性：--threads 1 与 --threads 4 的 .skin 文件 sha256 相同；GLB 的 JOINTS/WEIGHTS accessor 字节相同。
9. 失败语义：源 skinning 全空时 transfer 失败、不写 sidecar、发 warning、rc 非 0（或按 lead 决定 rc=0 + warning，但必须二者其一，不能静默）。
10. 回归：glb_quads.py 对新 GLB 仍报 face list identical；eqcheck 7 个锚点不变。

### 5.4 端到端命令（HEAD 路径与 M8 路径）

HEAD（OBJ + sidecar，验证算法与 sidecar；GLB 蒙皮不适用）：

~~~bash
python tools/fixtures/make_glb_fixture.py --output audit/fixtures/skinned_multi_material.glb
# 新增：从同一几何写 OBJ 孪生（顶点顺序一致）
python tools/fixtures/make_glb_obj_twin.py --glb audit/fixtures/skinned_multi_material.glb --obj audit/fixtures/skinned_multi_material.obj
build/cli/dist/autoremesher.exe --input audit/fixtures/skinned_multi_material.obj \
  --skin-map audit/fixtures/skinned_multi_material.glb \
  --output build/gates-tmp/skin/out.obj --target-quads 200 \
  --export-skin build/gates-tmp/skin/out.skin --threads 1 --json --quiet
python tools/gates/check_skin_output.py --sidecar build/gates-tmp/skin/out.skin --joints 2
~~~

M8 之后（GLB 进、GLB 出）：

~~~bash
build/cli/dist/autoremesher.exe --input audit/fixtures/skinned_multi_material.glb \
  --output build/gates-tmp/skin/out.glb --output-format glb --target-quads 200 --json --quiet
python tools/gates/check_skin_output.py --glb build/gates-tmp/skin/out.glb --expect-skin
~~~

镜像：

~~~bash
build/cli/dist/autoremesher.exe --input audit/fixtures/half_rigged.obj \
  --skin-map audit/fixtures/half_rigged.glb --output build/gates-tmp/skin/half.obj \
  --symmetry x --symmetry-mode mirror --export-skin build/gates-tmp/skin/half.skin --quiet
python tools/gates/check_skin_output.py --sidecar build/gates-tmp/skin/half.skin --mirror x --plane 0
~~~

### 5.5 确定性与"逐字节"的正确比较对象

- OBJ 没有蒙皮通道，所以"权重逐字节一致"只能比 .skin 或 GLB accessor；建议主判据 .skin（格式固定、无时间戳），辅判据 GLB 的 JOINTS/WEIGHTS accessor 字节。
- 比较前不要整文件 diff GLB 的 JSON chunk（generator 字符串含版本，但同一 binary 内稳定；仍建议只比 BIN 里对应 bufferView 的区间，避免 JSON 键顺序受未来改动影响）。
- 并行正确性自查：transfer 内部无 atomic<double>、无哈希遍历、无"最后写入者"；统计量串行重算。这三条要在代码注释里写死，避免后来者加一个 parallel_reduce 破坏确定性。

### 5.6 门禁注册与文档

- tools/gates/manifest.json 加一条 skin：cmd 为 python tools/skin_gate.py 或现成脚本；requires [python, binary]；ci true、ci_runner binary；after [smoke]。CI 的 binary 作业用 --profile ci --runner binary 选择（.github/workflows/gates.yml:109），新 gate 会被自动选中，无需改 workflow。
- 若要加 local-only 的串扰基线测量，单独放 profile local 并写 why_not_ci。
- docs/cli-protocol.md 要补 .skin 侧车格式（输出）与 GLB 蒙皮段落；docs/cli-help.txt 与 contract 由 gen_cli_spec --write 生成，禁止手改。
- 不要提前在计划文档里写"已实现"：check_docs.py 的 C 检查要求"已实现"行里点名的标识符/路径在代码树中存在（tools/check_docs.py:15-17），SkinTransfer 落地前写会红。

---

## 6. 风险清单（按 概率×影响 排序）

| # | 风险 | 概率 | 影响 | 缓解 |
|---|---|---|---|---|
| 1 | 16b 与刚落地的 M8 接口（GltfMeshOutput/skin 语义）不一致，接线接错 | 中 | 高 | 以 df1449d 为基线；只填已预留的 joints/weights 指针；不改结构；门禁断言 JOINTS 存在 |
| 2 | 镜像无条件置换，完整角色的一侧权重被换错 | 高 | 高（可见爆点） | 采用 §3.7 的 auto（源单侧才 copy+swap）；双侧变体夹具断言 swapped==0 |
| 3 | 未匹配顶点以 -1/0 流出，写出层钳成 joint 0，整网绑根骨 | 中 | 高 | transfer 全有或全无；写出前断言；把 exporter 的 joint<0 钳位改成报错 |
| 4 | R8 溢出：autoremesher.cpp / cli_report.cpp 已近顶 | 高 | 中 | 表 A 先搬；新 JSON 进 cli_skin.cpp；每次改动后跑 check_boundaries |
| 5 | 法线门在平行层无效，验收"显著降低"无法复现 | 高 | 中 | 夹具分两类；平行层只用材质门并记录局限；指标改成可计算计数 |
| 6 | 材质门依赖 --material-boundaries，误开导致几何变化 | 中 | 高 | 新增独立材质通道；绝不复用 setFaceMaterialIds |
| 7 | 配对所需的 jointNames/jointPositions 不到位，镜像功能只能降级 | 中 | 中 | lead 决策 1；M8 的 scene 已有 world/parents（cli_gltf_scene.cpp:485-515），补两个数组成本低 |
| 8 | 并行查询引入顺序依赖（统计用 atomic、哈希遍历） | 中 | 高 | 设计约束写死；确定性门禁（--threads 1/4 字节比较） |
| 9 | 契约漂移：手改 help/contract、忘记 gen_cli_spec --write | 中 | 中 | 只改 cli_spec.cpp 表；--write 后 --check；CI 的 cli-spec gate |
| 10 | 两套 GLB 写出器（legacy writeGlb 与 writeGltfScene）行为分叉 | 中 | 中 | 16b 只走 scene writer；OBJ 输入只出 sidecar，并在 help/协议里写明 |
| 11 | sidecar 被误当 --skin-map 回读，因顶点数不等而报错 | 中 | 低 | 头行写 counts；文档标 output-only；错误信息直指原因 |
| 12 | 1M 面资产的额外内存（网格 40-60 MB）在低配机触发 OOM | 低 | 中 | 预算写进报告；可加按岛建网格的降级开关（决策 5 之外的后续项） |

---

## 7. 非目标 / 不做清单（明确不改什么）

1. 不改几何：transfer 只写权重数组，绝不移动顶点、不改面表、不改 UV、不改材质 id、不影响任何现有指标的数值。
2. 不改 SkinningData 的既有字段语义（boneDirections 仍是引导轴；vertexJoints 仍是槽位索引）；只允许追加可选字段。
3. 不碰 UvTransfer / UvUnwrap / Parameterizer / FrameField / SingularitySimplifier；M9 不重构 UV 管线。
4. 不改 --material-boundaries 的几何语义，不复用 setFaceMaterialIds 做蒙皮门控。
5. 不做权重绘制、骨骼创建/重定向、动画烘焙、IK、bind pose 拟合、动作重采样；M9 只做"迁移 + 截断 + 归一 + 镜像置换"。
6. 不做超过 4 影响的输出，不做 per-corner（按面角）蒙皮，不做 GPU skinning、不做 dual-quaternion。
7. 不在 M9 里给 OBJ 增加自定义蒙皮扩展；OBJ 路径只出 .skin 侧车。
8. 不在 M9 里给 legacy writeGlb 增加蒙皮（避免两套写出器）；GLB 蒙皮只走 M8 的 writeGltfScene。
9. 不改 GUI（gui/）；GUI 参数镜像留给 #22 决策。
10. 不改 tools/check_boundaries.py 的模块表、不新建 src/core/<新模块> 目录、不申请 R8 豁免（baseline 目前为空，保持为空）。
11. 不在 M9 里引入第三方 JSON/glTF 库（M8 已自带 cli_json.h）；不引入 Eigen/TBB 之外的新依赖。
12. 不把 transfer 的中间统计做成新的 CLI 子命令；统计只进 result.skin。
13. 不追求"逐字节等于某个 DCC 的权重"；验收以不变量（和、非负、Top-4、joint 范围、确定性、镜像对应）为准。
14. 不在计划文档里提前标"已实现"（check_docs C 会查标识符是否存在）。

---

## 附：关键证据索引（e825b58 + df1449d）

- SkinningData：src/core/field/motionguidance.h:41-52；消费 src/core/field/motionguidance.cpp:329-490；参数化侧 src/core/pipeline/autoremesher.cpp:515-522、src/core/pipeline/autoremesher_internal.h:237-300。
- 管线出口与后处理：src/core/pipeline/autoremesher.h:360-382、900-901；src/core/pipeline/autoremesher.cpp:1083、1256-1270、1272-1408、1410-1468、1277-1360。
- 镜像：src/core/pipeline/meshsymmetry.cpp:32-37、92-104、330-349、382-399；src/core/pipeline/meshsymmetry.h:46-59；autoremesher.cpp:1310-1353。
- 空间加速参考：src/core/param/uvtransfer.cpp:97-166、189-231；TBB 参考：src/core/pipeline/autoremesher_internal.h:266、src/core/param/parameterizer.cpp:36-38、222-223。
- CLI（e825b58 行号；df1449d 下 main.cpp 的写出段为 658-671）：src/cli/main.cpp（e825b58）:108-162、218-222、245、263-268、559-580；src/cli/cli_spec.cpp:141-168、372-374、427-433；src/cli/cli_args.cpp:688-694、747-752；src/cli/cli_mesh_io.cpp（e825b58）:769-1030、1151-1283、1287-1349；src/cli/cli_internal.h:297-300、385-394。
- 协议与治理：docs/cli-protocol.md:425-470、472-501；docs/技术方案_运动与语义引导拓扑_20261126_v1.md:100、176-180；ARCHITECTURE.md:144、240、274-280、339-344；tools/check_boundaries.py:73-74、109、405-412、484-491；tools/gen_sources.py:14-26；tools/smoke_contract.py:86-100、179-243；tools/gen_cli_spec.py:690-729、743-768；tools/gates/manifest.json（structure/cli-spec/smoke/glb-quads 条目）。
- 夹具先例：tools/gates/gen_glb_fixture.py:1-17、64-95；tools/fixtures/make_glb_fixture.py（df1449d）:84-119、121-123、130-188。
- M8（df1449d）：src/cli/cli_gltf_scene.h:43-69、71-89（joints/weights 在 83-84）；src/cli/cli_gltf_scene.cpp:485-515、577-627、687-727、776-815；src/cli/cli_gltf_export.cpp:262（钳位）、320-322（exportSkin）、374-376（属性）、398-408（无蒙皮时摘 node.skin）；main.cpp:658-671（GltfMeshOutput/writeGltfScene）。
