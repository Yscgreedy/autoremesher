# 交付状态矩阵（#13–#22）

> 状态：2026-12 快照 / 对应交付栈 PR #23–#30（基线 `e825b58` 之后） / 历史记录

> 2026-11-30 · 本文件按 issue 逐条给出实现证据与未完成项，是 `00-synthesis-and-plan.md` 的执行对账表。

| Issue | 状态 | 实现与证据 | 未完成 |
|---|---|---|---|
| #13 GLB/GLTF 场景导入 + OBJ vt/MTL | ✅ | `cli_gltf_scene`/`cli_json`；nodes/skins/animations/materials 透传；`loadObj` 解析 vt/mtllib；`--check-only` 报告 uvs.corners/mtllib | — |
| #14 GLB 导出重构 | ✅ | `cli_gltf_export`：焊接、按材质 primitive、AR_quads、GLB 回读；旧 writeGlb 删除；asset gate 校验 | — |
| #15 SkinTransfer | ✅ | `param/skintransfer`：均匀网格、法线/材质门控、兜底计数、Top-4 归一、可选平滑；threads 1/N 字节一致 | — |
| #16 蒙皮输出与对称 | ✅ | pipeline 输出 JOINTS/WEIGHTS；GLB 复绑 `node.skin`；单侧镜像骨骼配对；`.skin` 侧车；`--transfer-skin/--no-transfer-skin` | — |
| #17 UV 打包增强 | ✅ | `--uv-pack-by-material`、`--uv-padding-px`、`--bake-res`；`uvStats.byMaterial`；顶层取最差 tile | — |
| #18 MikkTSpace 切线 + UV 松弛 | ✅ | `geom/tangentspace` 逐角 TANGENT（w=±1）；`--uv-relax` guarded ARAP | — |
| #19 TextureBaker | ✅ | 低模光栅 + 最近高模投射 + 法线/材质门控 + 16px 膨胀；2048 基色 ~0.9s；GLB 贴图嵌入 | 可选的 ORM 单图打包 |
| #20 法线/材质回写 | ✅ | TANGENT 空间法线；baseColor/MR/normal/emissive/occlusion 五槽重烘焙；GLB 绑定 + OBJ/MTL（map_Kd/map_Bump/mtllib） | — |
| #21 多 mesh 节点 | ✅ | 逐节点导入/预算分摊/原地 patch；`--min-remesh-faces` 透传；逐节点对称；带骨骼/动画的多节点夹具验证 nodes/skin/animation/translation 保留；全过滤字节拷贝 | 逐节点贴图烘焙为验收外增强项，当前显式告警跳过 |
| #22 契约/门禁/GUI | ✅ | 新 flag 全链路；`asset`/`skin`/`bake`/`uvByMaterial` 报告块；`asset_preservation_gate` + 门表；GUI 接受 .glb 与全部新开关 | — |

## 门禁基线（本轮实跑）

```
python tools/check_boundaries.py        # 0 violations
python tools/gen_sources.py --check     # up to date
python tools/gen_cli_spec.py --check    # 81 flags, OK
python tools/smoke_contract.py <exe>    # PASS (113 JSON fields)
python tools/check_docs.py              # PASS
python tools/smoke_cli.py <exe>         # PASS
python tools/gates/gen_asset_fixture.py --exe <exe>  # PASS (skin/TANGENT/bake/textures/multi-mesh)
cd gui && go test ./...                 # PASS
```

## 结论

10 个 issue 全部达到验收标准并纳入门禁。逐节点贴图烘焙当时是唯一未接线的增强项（多 mesh 路径发 `multi_mesh_bake_skipped` 告警），它不在 #21 的验收条目内；#33 已把这条路径接到与单 Mesh 相同的烘焙入口，该告警随之删除。

---

## 评审修复轮（第 1 轮，2026-11-30）

8 个 PR 的评审给出 15 条行内意见与 4 条流程意见；以下逐条修复，并把整条栈 rebase 到修好的上游（重复的格式化提交在 rebase 中自动丢弃）。

| PR | 修复内容 |
|---|---|
| #23 | `isGltfPath()` 接受 `.gltf`（`.gltf` 输出被显式拒绝，因为写出的是 GLB 容器）；摘 `node.skin` 改为遍历所有引用同一 mesh 的节点 |
| #24 | 单环平滑按 joint id 归并后再取 Top-4；`buildMirrorJointPairs` 显式 `{-1,-1}`，单侧命名不再配到 0 号根骨；`transferSkinning` 放开 `OBJ + --skin-map`，并区分"输出能否承载权重" |
| #25 | `packByMaterial` 递归时切分并传入 `inputChartOfFace`；门禁 JOINTS 上界改为节点所引用的 skin，新增"节点 skin ↔ mesh 是否有 JOINTS_0"检查，接回未使用的 `mesh_bounds()`；GUI 下载后缀按实际产物（恒为 .obj）注释说明 |
| #26 | baseColor 烘焙不再改写 alpha（MASK/BLEND 镂空）；无 baseColorTexture 的材质跳过该槽烘焙，不再借用同场景其它材质的贴图 |
| #27 | 法线烘焙的 TBN 改用导出的插值顶点法线（新增 `lowVertexNormals` 入参），消除引擎侧四边面边界的硬接缝；解决与 #26 的 `texturebaker.cpp` 合并冲突 |
| #28 | 多节点共享同一 mesh 时只重拓扑一次（优先带 skin 的节点作代表），N 次写盘改为写 `<output>.partial` 后一次原子替换；预算分母剔除 `--min-remesh-faces` 跳过的节点；补齐 `--uv-relax / --graded-holes / --seal-closed-holes / --local-remesh / --feature-deg / --measure-flow` 透传；交付矩阵移入本 PR |
| #29 | `runMultiMesh` 的 JSON `result` 补 `asset` 块（含 nodes/skins/animations/materials/weight_max_error） |
| #30 | 补回 `00-synthesis-and-plan.md` 与 `m8`–`m12` 五份审查报告（此前只存在于本地 master） |
| 流程 | `.github/workflows/{gates,development}.yml` 的 `pull_request.branches: ['*']` 改为 `['**']`，栈内 PR 才会真正跑 CI |

验证（本轮本地实跑）：

```
cmake --build build/cli --config Release --target autoremesher   # OK
python tools/gates/gen_asset_fixture.py --exe build/cli/dist/autoremesher.exe   # PASS
python tools/check_boundaries.py .        # 0 violations
python tools/gen_cli_spec.py --check      # OK
```

门禁新增能力：资产门禁现在会拒绝"节点绑定了 skin、但其 mesh 的 primitive 没有 JOINTS_0"的输出——这正是多节点共享 mesh 时旧实现会产出的非法文档。

