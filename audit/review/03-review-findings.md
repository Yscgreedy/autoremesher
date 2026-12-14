# 评审意见汇总（PR #23–#30，2026-11-30）

> 状态：2026-11 快照 / 对应 PR #23–#30 的评审正文 / 历史记录

> 来源：fork `Yscgreedy/autoremesher` 上 8 个 PR 的 review body + 行内评论（共 1+1+1+1+1+1+1+1 条 review、15 条行内意见）。
> 每个 PR 只有 1 条 COMMENTED review（没有 APPROVE / REQUEST_CHANGES 正式状态），所以 GitHub 的 `reviewDecision` 为空；结论以 review 正文为准。
> 「核实」列是我对每条意见回到代码里的复核结果。

## 0. 总表

| PR | 评审结论 | 阻塞项 | CI |
|---|---|---|---|
| #23 glTF 场景 | 小修后可合 | 2 中危 | **3/3 pass** |
| #24 蒙皮迁移 | 需修改后合入 | 2 高危 + 1 中危 | 未触发 |
| #25 UV/切线/GUI | 小修后可合 | 3 项（1 中危 UI、1 中危 UV、1 低危门禁） | 未触发 |
| #26 烘焙地基 | 需修改后合入 | 2 中危（alpha、串图） | 未触发 |
| #27 PBR 回写 | **阻塞** | 1 高危（法线空间）+ 合并冲突 | 未触发 |
| #28 多 mesh | 需修改后合入 | 1 高危（共享 mesh）+ 2 中危 | 未触发 |
| #29 报告 asset | 小修后可合 | 1 中危（多 mesh 缺 asset） | 未触发 |
| #30 审计文档 | **阻塞** | 空 PR / 文档在 #28 | 未触发 |

## 1. 逐条意见与核实

### #23（2 条，均已核实成立）

| # | 级别 | 位置 | 意见 | 核实 |
|---|---|---|---|---|
| 1 | 中 | `src/cli/cli_gltf_scene.cpp` `isGlbPath` | 只认 GLB 魔数或 `.glb`，`.gltf` 会掉进 `loadObj` | 成立。`loadGlbScene` 的文本 JSON 分支（含 `data:;base64,` buffer）因此不可达 |
| 2 | 中 | `cli_gltf_export.cpp` 摘 skin | 只摘 `targets[selected].node` 的 `skin`，共享同一 mesh 的其他节点仍指向无 JOINTS 的 primitive | 成立。多节点场景会产出 glTF Validator 报错的文档 |

### #24（3 条，均已核实成立）

| # | 级别 | 位置 | 意见 | 核实 |
|---|---|---|---|---|
| 1 | 高 | `skintransfer.cpp` `smoothOneRing` | 平滑时按**槽位下标**相加，未按 joint ID 归并；相邻顶点的 slot 0 可能不是同一根骨 | 成立。`sum[slot] += weights[neighbour][slot]`。该选项默认关，属于「开了就错」的潜伏缺陷 |
| 2 | 高 | `skintransfer.cpp` `buildMirrorJointPairs` | `std::map<std::string,std::pair<int,int>> named` 的 `operator[]` 默认 `{0,0}`，单侧命名骨骼会被配到 0 号根骨 | 成立。`>= 0` 的检查永远为真；应显式 `{-1,-1}` |
| 3 | 中 | `main.cpp:259` | `transferSkinning = options.transferSkinning && glbInput && gltfScene.hasSkinning`，OBJ + `--skin-map` + `--export-skin` 走不通 | 成立。`docs/cli-protocol.md:479` 明确写了「OBJ plus `--skin-map`」这条路径 |

> 附带要求：基于最新 `pr/01-gltf-scene`（`b5b1e28`）rebase，清理重复格式化 diff。

### #25（3 条，均已核实）

| # | 级别 | 位置 | 意见 | 核实 |
|---|---|---|---|---|
| 1 | 中 | `gui/web/app.js:755` | 下载名仍写死 `_remeshed.obj`，GLB 输入也存成 .obj | 成立 |
| 2 | 中 | `uvcharts_pack.cpp:92` | `packByMaterial` 递归时 `inputChartOfFace` 传 `nullptr`，丢了 `unwrapAppearanceUvs` 的精确 chart 分区 | 成立。影响按材质打包时的 chart 复用（退化路径仍能跑，重叠率会变差） |
| 3 | 低 | `tools/asset_preservation_gate.py` | JOINTS 上界写死 `skins[0]`；`mesh_bounds()` 定义了没调用 | 成立 |

### #26（2 条，均已核实成立）

| # | 级别 | 位置 | 意见 | 核实 |
|---|---|---|---|---|
| 1 | 中 | `texturebaker.cpp:425` | `alpha==0` 强制改 255，破坏 MASK/BLEND 镂空（头发、树叶、睫毛） | 成立。覆盖信息本来由 `owner[]`/`filled[]` 跟踪，不需要动 alpha |
| 2 | 中 | `main.cpp:748` | 材质没有 baseColorTexture 时借用 `materialImages.begin()`，把别的材质贴图烘到这个材质上 | 成立（纯色 `baseColorFactor` 材质会被串图） |

### #27（1 条 + 冲突，均成立）

| # | 级别 | 位置 | 意见 | 核实 |
|---|---|---|---|---|
| 1 | 高 | `texturebaker.cpp:369` | 法线烘焙的低模 TBN 用**平坦面法线**，而导出的 `NORMAL` 是平滑顶点法线 → 引擎里出现硬边/枕头状接缝 | 成立。`normal = cross(p1-p0, p2-p0).normalized()`；应改为传入低模顶点法线并按重心插值（理想情况下再用逐角 `faceTangents`） |
| 2 | 阻塞 | — | 合并冲突 `CONFLICTING/DIRTY` | 成立。`git merge-tree pr/04 pr/05` 报 `src/core/param/texturebaker.cpp` 内容冲突（两侧各有一份格式化提交） |

### #28（3 条，均已核实成立）

| # | 级别 | 位置 | 意见 | 核实 |
|---|---|---|---|---|
| 1 | 高 | `cli_multi_mesh.cpp` 主循环 | 多节点共享同一 `mesh`、蒙皮状态不同时互相覆写：`Prop`（无 skin）覆盖 `meshes[0]` 后 `Body.skin` 悬空；且 N 个节点写盘 N 次 | 成立。夹具正是 `Body(skin:0)` + `Prop(无 skin)` 都引用 `mesh:0`；现有门禁只查节点数/skins 存在，查不出非法引用 |
| 2 | 中 | 同上 | `totalTriangles` 未剔除被 `--min-remesh-faces` 跳过的节点，预算总和小于 `--target-quads` | 成立 |
| 3 | 中 | `configure()` | 漏 `setUvRelaxIterations(options.uvRelax)`；单 mesh 路径在 `main.cpp:323` 有 | 成立 |
| 4 | 建议 | `audit/review/01-delivery-status.md` | 审计文档应移入 #30 | 成立（见 §3） |

### #29（1 条，成立）

| # | 级别 | 位置 | 意见 | 核实 |
|---|---|---|---|---|
| 1 | 中 | `cli_multi_mesh.cpp` JSON result | 多 mesh 路径自拼的 result 没有 `asset` 块，破坏「asset 永远存在」的契约 | 成立。`runMultiMesh` 的输出只有 multiMesh/meshes/passedThrough/skippedByMinimum/quads |

### #30（无行内意见，review 正文判定阻塞）

- PR 描述是「五份 issue 审查 + 综合决策 + 交付矩阵」，实际 diff 里**没有任何 `.md`**；
- 12 个文件全是旧 base 的格式化/重复补丁噪声；
- `01-delivery-status.md` 被提交在 #28。

与我此前的独立核实一致：`pr/08` 与 `pr/07` 的树完全相同，`00-synthesis-and-plan.md` 与 `m8`–`m12` 只在本地 `master`。

## 2. 横向事实

1. **没有正式 review 状态**：8 条全是 `COMMENTED`，`reviewDecision` 空。要用「Request changes」卡住合并得重新提交一次 review，或靠人工约定。
2. **CI 只有 #23 跑过**（build / checks / clang-format 3/3 pass）。#24–#30 全是 `no checks reported`，根因是 `pull_request.branches: ['*']` 不匹配含 `/` 的分支名——这条没修，下游 PR 永远没有 CI 背书。
3. **#27 冲突根因**：`pr/04` 与 `pr/05` 各带一份 clang-format 提交，同一文件格式化的结果不同 → `texturebaker.cpp` 三方合并失败。不是逻辑冲突，rebase 后重跑 clang-format 即可。
4. **每个下游 PR 还带 3 个重复提交**（两份 format + 一份 anchors fix，SHA 与上游不同），这是「基于最新 base rebase」被反复要求的真正原因；rebase 后这些重复会自然消失。

## 3. 建议的修复顺序（自底向上，一次性解决重复提交）

1. **#23**：`isGlbPath` 接受 `.gltf`（或改名 `isGltfPath`）；摘 skin 时遍历所有 `node.mesh == meshIndex` 的节点。
2. **#24**：`smoothOneRing` 改按 joint 归并 Top-4；`named` 初始化 `{-1,-1}`；`transferSkinning` 放开 OBJ+`--skin-map` 组合。然后 rebase 到 #23。
3. **#25**：`packByMaterial` 递归切分并传 `inputChartOfFace`；GUI 下载后缀跟随产物；门禁 JOINTS 上界按节点 `skin` 取、删掉未用的 `mesh_bounds`。rebase 到 #24。
4. **#26**：去掉强制 alpha=255；无贴图材质跳过 baseColor 烘焙（保留 `baseColorFactor`）。rebase 到 #25。
5. **#27**：法线烘焙改用插值平滑顶点法线构 TBN（`bakeNormalMap` 增加低模顶点法线入参）；rebase 到 #26 解决 `texturebaker.cpp` 冲突。
6. **#28**：按 `(mesh, hasSkin)` 去重/克隆 mesh，循环内只 patch 内存、最后统一写盘一次；预算分母剔除跳过节点；`configure()` 补 `uvRelax`；把 `01-delivery-status.md` 移出。rebase 到 #27。
7. **#29**：`runMultiMesh` 的 result 补 `asset` 块。rebase 到 #28。
8. **#30**：从本地 `master` 取回 `00-synthesis-and-plan.md` + `m8`–`m12` + `01-delivery-status.md`，重建分支。rebase 到 #29。
9. **额外**：`.github/workflows/*.yml` 的 `branches: ['*']` → `['**']`，让下游 PR 也有 CI。

## 4. 备注

- 评审对 #23 的架构评价（自写 DOM、焊接、按材质 primitive、`AR_quads`）与代码实际一致；没有出现「意见与实现不符」的情况。
- 我最认同的两条：#27 的平坦法线 TBN（会直接体现在引擎观感上）、#28 的共享 mesh 覆写（会产出**非法 glTF**，而现有门禁恰好查不出来——门禁只验证 JOINTS 上界，不验证「节点引用的 mesh 是否带 JOINTS」）。
