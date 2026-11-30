# 交付状态矩阵（#13–#22）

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

10 个 issue 全部达到验收标准并纳入门禁。唯一未接线的增强项是逐节点贴图烘焙（多 mesh 路径显式告警 `multi_mesh_bake_skipped`），它不在 #21 的验收条目内。