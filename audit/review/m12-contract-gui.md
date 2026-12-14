# M12 审查报告

> 状态：2026-11 快照 / 对应 `e825b58` + 在飞改动 / 历史记录

> 范围：issue #21（多 Mesh 节点场景保真重拓扑、预算分配、`--min-remesh-faces`）与 #22（CLI 契约同步、`tools/asset_preservation_gate.py`、Go GUI 参数面板）。
> 性质：只读规格审查，未修改任何被跟踪文件、未构建。基线：**审查开始时**的工作树（当时未跟踪的只有 `src/cli/cli_json.{h,cpp}`，`CMakeLists.txt` 已加一行）；之后的变动见下一条。
> 本次实际跑过的只读门：`check_boundaries.py`（0 违例，R10 42/42）、`gen_sources.py --check`（36 sources up to date）、`gen_cli_spec.py --check`（71 flags / 53 pushed / 46 keys，OK）。
>
> **基线漂移（重要，先读这条）**：本审查开始时 `src/cli/` 只有 6 个文件、全仓无 `cli_gltf_scene.*`；审查进行中另一 agent 把 M8 的实现落了进来（未跟踪）：`src/cli/cli_gltf_scene.{h,cpp}`（119 + 1053 行）、`src/cli/cli_gltf_export.cpp`（480 行），并改了 `src/cli/main.cpp`（+159/−35）与 `CMakeLists.txt`（+3）。凡「是否存在」类判定，本文都标了读取时点；§3.1′ 专门写「按这份在飞接口该怎么接」。**注意**：`main.cpp` / `cli_mesh_io.cpp` / `cli_internal.h` 正在被改，引用这些文件的行号会漂移，按引用的内容/函数名核对。

## 0. 结论先行

1. **#21 的文件前提：读取时不存在，审查中途落地。** 开始时 `src/cli/cli_gltf_scene.{h,cpp}` 不存在（`src/cli/` 只有 6 个文件），GLB 只有写侧 `cli_mesh_io.cpp:769` 与 `--skin-map` 用的切片读取（`:1151-1349`），`main.cpp:108` 只调 `loadObj()`。现在 M8 的实现已经进来（未跟踪）：`cli_gltf_scene.cpp` 1053 行、`cli_gltf_export.cpp` 480 行、`main.cpp` 已按 `isGlbPath()` 分派。`cli_gltf_scene.h:35-36` 自己写着「M8 remeshes the largest one; M12 walks the whole list and splits the quad budget between them」，而 `cli_gltf_scene.cpp:883-886` 目前只选三角形最多的那个 target。**#21 因此是真实的下一步，但必须按在飞接口设计（§3.1′），且新代码不能长进那个 1053 行的文件（R8 余 447）。**
2. **#22 的 8 个 flag 全部不存在。** `--transfer-skin / --uv-pack-by-material / --uv-padding-px / --bake-textures / --bake-res / --bake-normal / --bake-cage-ratio / --min-remesh-faces` 在全仓 grep 只命中 `audit/issue-inbox/*.json`。而 `gen_cli_spec.py --check` 打印 `completeness: parseArgs=71 table=71 -> A == B`——flag 表与 parser 被集合相等绑定。**在 M8–M11 落地前，#22 的"契约同步"无法真正执行，只能先落骨架与防漂移机制。**
3. **契约是单向生成 + 二进制反查。** `cli_spec.cpp` → `gen_cli_spec.py` → `{docs/cli-help.txt, docs/cli-contract.json:flags[], src/cli/cli_usage_generated.h}`，再由 `smoke_contract.py`（对**已编译二进制**的 `--help` 字节比对）与 `check_docs.py:233-270` 反查。`docs/cli-help.txt` 是产物：手改必红（三处同时红）。
4. **R8 是 M12 的真瓶颈，且没有豁免。** `tools/boundary_baseline.json` 的 `r8_exempt_files` 为空；实测余量：`cli_report.cpp` 1475/1500（**余 25 行**）、`src/core/pipeline/autoremesher.cpp` 1481/1500（余 19）、`main.cpp` 1039（余 461）、`cli_mesh_io.cpp` 1351（余 149）、`cli_args.cpp` 814、`cli_spec.cpp` 485。**`asset_preservation` 块必须落新 TU，不能塞进 `cli_report.cpp`。**
5. **`asset_preservation` 一旦写进 contract 的 `json` 块，就必须在普通 OBJ 运行里也出现。** `smoke_contract.py:215-243` 用内置球体默认跑（`--target-quads 800` + `runArguments`）逐字段 `dig()`，缺一个即 `contract: FAIL`。这决定了它的形状：**恒在 + `applicable:false`/零值**，不能只在 `.glb` 运行里出现。
6. **GUI 侧不是"加个 accept"。** `.obj` 被硬编码在四处：`gui/web/index.html:23`（`accept=".obj,model/obj"`）、`gui/web/app.js:282`（`/\.obj$/i` 丢弃门）、`gui/internal/job/workspace.go:96`（`out-<jobID>.obj`）、`gui/web/viewer.js:1-3`（"Minimal WebGL OBJ previewer"）；且 `go test` 强制 knobs ↔ contract ↔ 页面三方一致（`params_test.go:72,116`），**新开关必须等 contract 里已有同名 flag**。

## 1. 现状核实

### 1.1 issue #21 主张 → 证据 → 判定

| # | 主张 | 证据 | 判定 |
|---|---|---|---|
| 1 | 实际角色 `.glb` 常含多个独立 Mesh 节点 | 仓库不跟踪任何网格资产：`.gitignore` 有 `*.obj`；`tools/gates/gen_glb_fixture.py:5-8` 自述 "the repository tracks no mesh assets" | **外生前提，采信但不可作为验收依据** |
| 2 | 当前管线假设全文件仅一个几何体 | `main.cpp:108` 一次 `loadObj`；`main.cpp:282` `AutoRemesher remesher(vertices, triangles)`；`autoremesher.h:171-176` 构造即吃一份顶点/索引；写出侧 `cli_mesh_io.cpp:941-959` 硬编码 `"scenes":[{"nodes":[0]}]` / `"nodes":[{"mesh":0,"name":"autoremesher"}]` / 单 primitive | **准确** |
| 3 | 改 `src/cli/cli_gltf_scene.{h,cpp}` | 读取开始时不存在；审查中途由 #13 落地为未跟踪文件（`cli_gltf_scene.h:96` `loadGlbScene`、`:104` `writeGltfScene`、`:111` `readGlbMeshPolygons`） | **当时不准确，现已准确**（依赖 #13 的在飞代码） |
| 4 | 按表面积/面数占比分配总 `--target-quads` | `target-quads` 是单标量：`main.cpp:210` `setTargetTriangleCount(options.targetQuads * 2)`；全仓无分配逻辑 | **不准确**（现状不存在） |
| 5 | 原地替换 `meshes[i]`，保留 node 名称/TRS/`matrix`/`skin`/父子层级 | 写出侧无 node 透传（`cli_mesh_io.cpp:944`）；读侧只抓 `JOINTS_0/WEIGHTS_0` 与子节点 `translation`（`:1254-1281`），没有 scenes/nodes/materials/animations 模型 | **现状完全做不到**（依赖 #13/#14） |
| 6 | 新增 `--min-remesh-faces N` 原样透传 | flag 不在 `cli_spec.cpp:44-458` 表里，也不在 `docs/cli-contract.json`（71 条）；`--check` 的集合相等证明 parser 也没有 | **准确**（缺口存在），**未实现** |
| 7 | 涉及文件 `cli_gltf_scene.{h,cpp}`、`main.cpp`、`cli_args.cpp` | `cli_args.cpp` 对；但漏 `cli_spec.cpp` + `docs/cli-help.txt` + `docs/cli-contract.json` + `CMakeLists.txt` | **部分**；照此清单做会踩 R10 与 gen_cli_spec 两道门 |
| 8 | 验收：≥3 独立 Mesh Node 的带骨骼角色重拓扑后层级/挂件/动画正确 | 在飞实现已能读整个场景，但 `selected` 只挑最大 target（`cli_gltf_scene.cpp:883-886`），`writeGltfScene` 一次只写一个 target（`cli_gltf_scene.h:104`），`readGlbMeshPolygons` 只读第一个带 `AR_quads` 的 mesh（`cli_gltf_scene.cpp:968-978`） | **不可达**：正是 #21 要补的三处 |
| 9 | 验收：总四边面数落在 `--target-quads` "合理预算误差内" | 仓库既有口径 ±5%（`docs/cli-protocol.md:24`），且 report 有 `budget.withinToleranceBasis`（`:577-579`、`:590-595`） | **部分**："合理"无数字，不可判定 |
| 10 | （新基线事实）场景容器与 patch 器已存在 | `GltfScene.targets`（`cli_gltf_scene.h:49`）、`GltfMeshOutput` 已预留 `joints/weights/tangents`（`:83-85`）；`loadGlbScene` 也吃 `.gltf`（data: buffer） | **新增依赖**：#21 复用这些字段，不另立场景模型 |

### 1.2 issue #22 主张 → 证据 → 判定

| # | 主张 | 证据 | 判定 |
|---|---|---|---|
| 1 | 仓库通过 `cli-contract.json`、`smoke_contract.py`、`check_boundaries.py`、`params_test.go` 守护协议 | 实际是 5 环：`cli_spec.cpp` → `gen_cli_spec.py`（`--check/--write/--write-inc`，`:640/:743/:818`）→ 3 份产物 → `smoke_contract.py:174-213`（二进制 `--help` 字节比对）+ `:215-243`（result 字段）+ `check_docs.py:233-270` → 门表 `tools/gates/manifest.json` 的 `cli-spec`/`contract`/`docs-consistency` → Go 三方比对 `params_test.go:72,116` | **准确但漏了生成器与门表** |
| 2 | 把 M8–M11 的 flags 同步登记进 `cli_spec.cpp`/`cli-contract.json`/`cli-help.txt` | 8 个 flag 均不存在；`gen_cli_spec.py:559-602` 要求 `parseArgs` 与表集合相等、每个非 Bool 必须在 `PLACEHOLDERS`（`:70`）、`cli_spec.cpp:470` `kExpectedFlagCount=71` 且 `:475` static_assert | **部分**：顺序与"同一 commit"约束被漏掉了 |
| 3 | 在 `--json`/`--report` 追加 `asset_preservation` 块 | `--report` 复用同一 payload（`cli_report.cpp:247` `writeReportFile`），两处自动一致；但 `cli_report.cpp` 余 25 行（R8），且 `smoke_contract.py:215-243` 要求字段在普通运行里出现 | **可行但有两个硬约束未提** |
| 4 | 新增 `tools/asset_preservation_gate.py` 校验 5 类指标 | 仓库唯一登记的三方依赖是 numpy（`tools/gates/run.py:62` `ALLOWED_REQUIRES`；`.github/workflows/gates.yml:54-59` 固定 `numpy==2.3.5`）；**无 pygltflib**，无 vendored 副本；手写解析有范式 `tools/glb_quads.py:22-60` | **可行**，必须纯标准库 |
| 5 | GUI 开放 `.glb` 拖拽 + 3 个开关 | 见 §0.6；另有输入统计 `workspace.go:143-167`（只认 OBJ 文本）与清理 `:107-114`（只删 `.obj`/`.obj.tmp`） | **部分**：改动面被低估 |
| 6 | 验收：4 条命令全 PASS | 这些命令在"71 flag、0 新功能"的今天**已经全绿** | **部分**：验收无区分度，需要新增断言 |

### 1.3 交叉问题

- **`--min-remesh-faces` 双 owner**：#21 说"新增"，#22 说"登记"。必须指定单一实现 owner（建议 #21 实现、#22 只同步契约）。
- **`--transfer-skin` / `--bake-textures` 的"条件默认"无法表达**：contract 的 `defaultValue` 是字符串（`gen_cli_spec.py:525-533`），表达不了"输入含蒙皮时默认开"。GUI 又要求 `defaultValue` 非空且与 knob 的 `def` 一致（`params_test.go:95-110`）。→ 必须在契约里写死 `"true"`/`"false"`，条件逻辑放进行为与帮助文本。

## 2. 规格缺口与矛盾（可验收性问题）

1. **输出格式与"保真"的冲突被在飞改动缩小，但没有消失。** 现在 `main.cpp` 用 `outputIsGlb`（`--output` 以 `.glb` 结尾）决定"只写 GLB 并回读 GLB"（`readGlbMeshPolygons`），否则维持"写 OBJ（+ sidecar GLB）"。**但 `defaultOutputPath` 仍返回 `_remeshed.obj`（`cli_mesh_io.cpp:732-740`）**：一个 `.glb` 输入在没写 `--output` 时，默认产物是 OBJ，多 Mesh 层级/TRS/skin 在那一步必然丢。**D1 因此收窄为两点：默认输出名是否随输入格式走；多 mesh 时的显式语义（报错 or 警告式扁平化）。**
2. **`budget` 语义未定义。** 现有 `budget.requested/actual/error/withinTolerance` 是**单 mesh** 口径（`cli-protocol.md:157-158`、`:577-579`）。多 mesh 后必须回答：`requested` 是整文件总量还是每 mesh？`actual` 是否等于 Σ？判定用 quad 还是 face（`:218` 已有 face/quad 双口径）？`withinToleranceBasis` 取什么？
3. **`--min-remesh-faces` 语义空缺五处**：(a) 阈值计的是**输入三角面**还是输出四边面；(b) `0`/负数含义（建议 `>=1` 合法，`0` 用法错误）；(c) 单 mesh 输入时命中阈值怎么办（建议：警告 `min_remesh_faces_ignored_single_mesh` 后忽略，保持既有行为）；(d) **全部** mesh 都低于阈值时（建议：`min_remesh_faces_skips_all` 警告并放弃过滤，否则一次"成功"的运行什么都没做）；(e) 透传 mesh 的原有属性（原 UV/原蒙皮/原材质）是否计入 `uvStats`/`budget`。
4. **`asset_preservation` 的形状未定。** 若要进 contract 的 `json` 块就必须恒在；若只在 `.glb` 运行出现，就只能靠 `asset_preservation_gate.py` 断言，不能进 `json` 块。
5. **验收不可判定项**：#21 的"合理预算误差"、#22 的"有效像素覆盖率与非黑屏"（阈值未给）。仓库惯例是给数字 + 给 basis。
6. **门禁盲区（三条，均有证据）**：
   - `docs/cli-protocol.md` 是**手写**的 flags 表（例如 `:126-137`），没有门比对；实测 71 个 contract flags 里有 **4 个**（`--seal-closed-holes`、`--cover-attempts`、`--curl-mode`、`--quiet`）在 protocol.md 里**没有出现**。
   - `ARCHITECTURE.md:568-571` 的数字已过期（写 "73 flags / 55 pushed"，实际 71/53；`:584` 写 R8 "1480/1500"，实际 1481；`:146` 写 R10 "41/41"，实际 42/42；`:574` 说 "docs/ 被 .gitignore 整体忽略"——当前 `.gitignore` 无 docs 规则，`git ls-files docs` = 10 个文件在册）。
   - **GUI 子集无门**：`ARCHITECTURE.md:527-529` 自己写明"CLI 新增 flag 时 GUI 不跟是零成本且不会被发现的"。

### 2.0 必须由 lead 决策的点

| # | 决策 | 建议 |
|---|---|---|
| D1 | 多 Mesh 输入 + `--output-format obj`（默认）的语义 | 用法错误 `rc=1`（"multi-mesh input needs --output-format glb/both"），不做静默扁平化；同时把默认输出名改成格式相关 |
| D2 | `--target-quads` 归属与聚合判定 | 整文件总量；`budget.requested == options.targetQuads`，`actual == Σ 各 mesh 四边面`；判定沿用 ±5% + `withinToleranceBasis:"aggregate"` |
| D3 | `--min-remesh-faces` 计量对象与单 mesh 语义 | 输入三角面；单 mesh 命中→警告+忽略；全命中→警告+放弃过滤 |
| D4 | `asset_preservation` 是否进 contract `json` 块 | 进；恒在，`applicable` 布尔 + 零值 |
| D5 | 每 mesh 执行策略 | 默认**串行**（峰值内存 = 最大单 mesh）；`--threads>1` 且 mesh≥3 时 2 路并行、按下标写回 |
| D6 | 是否为 `cli_report.cpp` 新开 TU | 必须（余 25 行）；新 `src/cli/cli_asset_report.cpp` + `CMakeLists.txt:343-349` 手工登记 |
| D7 | `.glb` 结果预览 | 最小改动：结果面板继续只预览 OBJ（配 `--output-format both`），`viewer.js` 不动；GLB 预览列为可选后续 |
| D8 | `since` 值 | 新 flag 填 `"M12"`。注意：`roundCoverage` 里**不能**加 `M12` 键（`smoke_contract.py:131-133` 判 unknown round），但 `since` 不受限 |
| D9 | 是否把 `smoke_contract.py:83` 的 `REQUIRED_ROUNDS` 扩到 M0..M12 | 建议扩，否则 M8–M12 的 flag 覆盖无人检查 |
| D10 | `--min-remesh-faces` 的 owner | #21 实现；#22 只登记 |

## 3. 实施方案

### 3.1 #21 数据流（前提：#13/#14 已提供场景模型）

`main.cpp:108` 的 `loadObj`（或 #13 的 `loadGlbScene`）→ `SceneInput { meshes[i]: vertices/triangles/materialIds/skin/nodeIndex }` → `allocateMultiMeshBudget()`（纯函数；`--check-only` 时只打印计划）→ 按 `nodeIndex` 顺序逐 mesh 跑 `AutoRemesher r(v_i, t_i)`（默认串行）→ 结果写 `results[i]`（下标写回，与完成顺序无关）→ `patchGlbScene()`（#14）只替换 `node.mesh` 指向的 `meshes[i].primitives`，其余 JSON 原样 → 回读 `.glb` 测 `topology.exported` + 聚合 `budget`。

新文件（**全部在 `src/cli/`，不进 `src/core/`**，保持层序与 R2 豁免语义）：

| 文件 | 内容 | 行预算 |
|---|---|---|
| `src/cli/cli_scene_budget.h` | `MeshBudgetInput/MeshBudget/BudgetAllocation` + 分配函数声明 | ~70 |
| `src/cli/cli_scene_budget.cpp` | 分配算法（§3.2），无 core 依赖，只用 `<vector>/<cstddef>/<cmath>` | ~130 |
| `src/cli/cli_scene_run.h` | `MeshRunResult`、`runSceneMeshes()` 声明（可并入 `cli_internal.h` 省一个文件） | ~45 |
| `src/cli/cli_scene_run.cpp` | 逐 mesh 循环、2 路并行（可选）、结果聚合 | ~260 |
| `src/cli/cli_asset_report.cpp`（#22） | `assetPreservationJson()` | ~140 |

`src/cli` 的新 `.cpp` **必须手工**加进 `CMakeLists.txt:343-349` 的 `add_executable` 列表——`tools/gen_sources.py:17-26` 只扫 `src/core/<module>`，`python tools/gen_sources.py` **不会**登记 CLI 文件；漏了 `check_boundaries.py:357-375` 的 R10 会红。新 `src/core/*.cpp` 才走 `gen_sources.py`（`ARCHITECTURE.md:224` 也是这个口径）。
### 3.1′ 在飞基线（#13 已落地）的真实接口与 #21 必须的扩展

事实（未跟踪文件，读于本审查末段）：

- `loadGlbScene(path, GltfScene*, error)`（`cli_gltf_scene.h:96`）读**整个**容器，`targets` 列出所有 mesh node（`:49`），但只把**最大的** target 导入几何（`cli_gltf_scene.cpp:883-886`）。
- `writeGltfScene(path, scene, GltfMeshOutput&, ...)`（`:104`）一次只 patch 一个 target 并整份写盘（内部取 `scene->targets[scene->selected]`，`cli_gltf_scene.cpp:757`）。
- `readGlbMeshPolygons(path, ...)`（`:111`）只取**第一个**带 `AR_quads` 的 mesh（`cli_gltf_scene.cpp:968-978`），没有 target 参数。
- `GltfMeshOutput` 已预留 `joints/weights/tangents`（`:83-85`），正是 M9/M10 的落点。

#21 需要的增量（建议签名，一个函数一件事）：

```cpp
// 1) 只读容器、不导入几何（避免 N 次全文件解析）
bool loadGlbSceneTargets(const std::string& path, GltfScene* scene, std::string* error);
// 2) 把第 i 个 target 导入几何块（把 loadGlbScene 的导入段提出来）
bool importTarget(GltfScene* scene, size_t targetIndex, std::string* error);
// 3) 一次写盘、N 个 target（现有 writeGltfScene 的循环版）
bool writeGltfSceneAll(const std::string& path, GltfScene* scene,
                       const std::vector<GltfMeshOutput>& meshes,
                       std::string* error, std::string* uvMode, size_t* writtenUvs);
// 4) 按 target 回读（exported topology 用）
bool readGlbMeshPolygonsFor(const std::string& path, size_t targetIndex, ...);
```

**不要**用"调用 `writeGltfScene` N 次"实现多 mesh：它每次都重写整份 JSON+BIN（O(N²) 拷贝）并留下中间落盘状态。

**R8 归属**：这 4 个函数若全加进 `cli_gltf_scene.cpp`（现 1053 行，余 447）会逼近上限。建议只把 `importTarget` 与 `writeGltfSceneAll` 放进去（约 +180 行，余 267），预算分配与逐 mesh 调度放 §3.1 的新 TU。

### 3.2 预算分配算法（面积占比 + 下限 + 取整收敛到 target）

输入：`targetQuads T`、每 mesh `inputTriangles F_i`、`surfaceArea A_i`（**按面索引顺序**单线程求和）、`floorQuads`、`minRemeshFaces`。输出：每 mesh `requestedQuads q_i`，且 `Σ q_i == T`。

1. **透传掩码**：`pass[i] = (n > 1 && minRemeshFaces > 0 && F_i < minRemeshFaces)`；`pass[]` 全真 → 见 §2.3(d)。透传 mesh **不参与预算**。
2. **权重**（只在 `!pass` 上归一）：`w_i = llround(A_i * 1e6)`；若 `Σw == 0`（退化/零面积），改用 `w_i = F_i`；若仍为 0，取等权 `w_i = 1`。`basis` 记 `area|triangles|uniform`。
3. **整数化先于取整误差**：`W = Σ w_i`，`Q_i = (T * w_i) / W`、`rem_i = (T * w_i) % W`（`uint64_t` 整数除法；`T ≤ 2e6`、`w_i ≤ ~1e6·n`，积 < 2^63，**跨平台逐位一致**）。
4. **下限保护**：`f = min(floorQuads, T / n)`（整数除法保证可行）；`q_i = max(Q_i, f)`。
5. **超发回收**（下限把总和顶过 T 时）：只对 `q_i > f` 的余量按 `rem` 比例一次性回退，不逐 1 循环。
6. **取整误差收敛**：`S = Σ q_i`；`S < T` 时按 `(rem 降序, nodeIndex 升序)` 每次 +1 直到 `S == T`；`S > T` 时按 `(rem 升序, nodeIndex 降序)` 每次 −1 但不低于 `f`；平局一律 `nodeIndex`。残余 < n，一轮收敛。
7. **写法**：`requestedTriangles_i = q_i * 2`（溢出检查 `q_i <= SIZE_MAX/2`）；核心只吃三角形数（`main.cpp:210`）。

**确定性**：无 TBB、无浮点归约顺序问题（面积单线程按面序求和，只用于一次 `llround` 量化）；平局规则写死为 `nodeIndex`。`--threads 1` 与多线程一致的前提是**分配与写回都按下标**。

**可观测性（关键设计）**：把分配结果挂到已有的 `--check-only`（`cli_args.cpp:596-597`）上，输出 `multiMesh.plan[]`（`node/triangles/areaShare/quads`）。仓库没有 C++ 测试基础设施（`CMakeLists.txt:434-435` 只有一条 `add_test(cli_help)`），这个 seam 让 python 能断言精确数字，见 §5.4。

### 3.3 每 mesh 独立跑管线：可复用性与内存峰值

- **可复用**：`AutoRemesher` 每实例自持（构造按值吃顶点/索引，`autoremesher.h:171-176`；`m_*` 全是实例成员），`autoremesher.cpp` **无文件级全局**（grep 无 `^static`/`g_`）。"一个 mesh 一个实例、顺序复用"语义安全，无需改核心。
- **进程级全局三处**：`Log::sink()/level()`、`PositionKey::m_tolerance`（`thread_local`）、`getEnvironment()` 记录（`ARCHITECTURE.md:346-353`）。它们不影响按 mesh 复用，但**影响并行**：`emitLine()` 是裸 `fputs`+`fputc`+`fflush`（`cli_args.cpp:87-92`），**无锁**；两路并行时两个实例的 `progress`/`warning` 会撕裂 JSON-lines（GUI 解析器会降级成 `raw`）。缓解：并行时只允许主线程发事件，`progress` 聚合为"Σ 已完成 + 当前 mesh 比例"；或给 `emitLine` 加锁。
- **内存峰值**：串行时峰值 ≈ `max_i(cost(mesh_i)) + Σ 已保留结果`。结果（四边面索引 + 每角 UV + 法线）约 `40–60 B/quad`，比单实例工作区小一个数量级 → **峰值由最大单 mesh 决定**。这正是 `--auto-select` 的既有策略：`candidateselector.cpp:221-224` 在 >4 连通块时 `batchSize = 2`，理由在 `cli-protocol.md:455-458`（"so a multi-shell asset does not double its peak memory"）。沿用即可，不引入新口径。
- **2 路并行**（可选）：`tbb::parallel_for(blocked_range<size_t>(0, n, 1))`，结果写 `results[i]`，事件在 `parallel_for` 之后按序发；`--threads 1` 退化为严格串行。

### 3.4 接口签名

```cpp
// src/cli/cli_scene_budget.h
namespace cli {

struct MeshBudgetInput {
    size_t nodeIndex = 0;          // 场景遍历顺序，也是所有平局的裁决键
    size_t inputTriangles = 0;
    double surfaceArea = 0.0;      // 单线程按面序求和
    bool   skinned = false;        // 仅用于报告
};

struct MeshBudget {
    size_t nodeIndex = 0;
    size_t requestedQuads = 0;      // target 的份额，取整后
    size_t requestedTriangles = 0;  // 2 * requestedQuads，已做溢出检查
    bool   passThrough = false;
    double areaShare = 0.0;         // 报告用，不参与判定
};

struct BudgetAllocation {
    std::vector<MeshBudget> meshes;
    size_t requestedTotal = 0;      // 正常等于 target
    const char* basis = "area";     // area | triangles | uniform
    bool floorsApplied = false;
    bool floorsClamped = false;     // 下限被 T/n 压过
};

BudgetAllocation allocateMultiMeshBudget(const std::vector<MeshBudgetInput>& meshes,
                                         size_t targetQuads,
                                         size_t floorQuadsPerMesh,
                                         size_t minRemeshFaces);
} // namespace cli
```

```cpp
// src/cli/cli_internal.h 追加（沿用现有声明风格）
struct MeshRunResult {
    size_t nodeIndex = 0;
    bool passThrough = false;
    bool ok = false;
    std::string error;
    std::vector<AutoRemesher::Vector3> vertices;
    std::vector<std::vector<size_t>> quads;
    std::vector<std::vector<AutoRemesher::Vector2>> faceUvs;
    std::vector<AutoRemesher::Vector3> normals;
    size_t quadCount = 0, nonQuadCount = 0;
    double seconds = 0.0;
};
bool runSceneMeshes(const Options& options,
                    const SceneInput& scene,            // #13 的类型
                    const BudgetAllocation& budget,
                    const AutoRemesher::SkinningData& skinning,
                    ProgressSink* sink,
                    std::vector<MeshRunResult>* results,
                    std::string* error);
```

```cpp
// src/cli/cli_asset_report.cpp（#22）
namespace cli {
struct AssetPreservationStats {
    bool   applicable = false;       // 本次运行是否真的涉及场景/蒙皮/烘焙
    size_t nodesKept = 0, meshesTotal = 0, meshesRemeshed = 0, meshesPassthrough = 0;
    size_t skinsKept = 0, jointsKept = 0;
    size_t animationsKept = 0, animationChannelsKept = 0;
    size_t meshesWithWeights = 0, verticesWithWeights = 0;
    double maxWeightError = 0.0;     // max |sum(w) - 1|
    size_t materialsKept = 0, texturesKept = 0, imagesKept = 0;
    size_t bakedMaterials = 0, bakedImages = 0;
    double bakeSeconds = 0.0;
    std::string bakeResolution;      // "" 或 "2048"
};
std::string assetPreservationJson(const AssetPreservationStats& stats);
}
```

`maxWeightError` 由 CLI 自己从 M9 的 `remeshedVertexJoints()/remeshedVertexWeights()` 算，**不需要动 `autoremesher.cpp`**（该文件余 19 行）。

### 3.5 报告块

```json
"multiMesh":{"nodes":3,"meshes":3,"remeshed":2,"passthrough":1,"basis":"area",
  "requested":20000,"allocated":19000,"floorsApplied":true,"floorsClamped":false,
  "minRemeshFaces":200,
  "items":[{"node":0,"name":"body","triangles":102400,"areaShare":0.812,
            "quads":16240,"actual":16012,"error":-0.014,"passthrough":false},
           {"node":2,"name":"eye","triangles":80,"areaShare":0.004,
            "quads":0,"actual":20,"error":0.0,"passthrough":true}]}
```

`budget` 保持**聚合**口径：`requested == options.targetQuads`、`actual == Σ items[].actual`、`withinToleranceBasis:"aggregate"`。透传 mesh 的 `quads` 记 0、`actual` 记其原四边面数——**它们不参与预算**，否则"透传"与"重拓扑"两种语义会互相污染。

### 3.6 #22 契约同步的最小正确改动序列

对**每一个**新 flag（以 `--min-remesh-faces` 为例，8 个 flag 重复 8 次）：

1. `src/cli/cli_args.cpp` 的 `parseArgs()` 加分支（照 `--uv-overlap-target` 形状：取值 + 范围守卫 + `*exitCode = 1; return false;`）。**这是拼写的唯一真相**（`gen_cli_spec.py:16-19`）。
2. `src/cli/cli_internal.h` 的 `Options`（`:73`）加字段 + 默认值。
3. `src/cli/cli_spec.cpp` 加一行（8 字段：long/short/kind/range/default/help/contractGroup/pushedToCore）放进正确 `@@section`；**同时**把 `kExpectedFlagCount`（`:470`）从 71 改成新数，否则编译期 `static_assert`（`:475-478`）直接失败；顺手修掉 `:464` 注释里过期的 "73"。
4. `tools/gen_cli_spec.py` 的 `PLACEHOLDERS`（`:70`）加占位符（`N`/`F`/`PATH`；Bool 绝不能加，否则 `validate()` 报错 `:579-581`）。
5. 若 `pushedToCore = true`：新 flag 必须在 `effectiveParamsJson()`（`cli_report.cpp:1102-1170`）里以 camelCase 键出现，或在 `EFFECTIVE_ALIAS`（`gen_cli_spec.py:413`）登记，否则 `--check` 报 "pushed to a core setter but not echoed"（`:502-504`）。CLI-only flag 也**建议回显**（`outputFormat` 就是，`cli_report.cpp:1167`），否则该运行无法从 `effective_params` 复现。
6. `python tools/gen_cli_spec.py --write` → 重写 `docs/cli-help.txt` + `docs/cli-contract.json:flags[]`（自动备份到 `audit/backup/`，该目录在 `.gitignore`）。
7. `python tools/gen_cli_spec.py --write-inc` → 重写 `src/cli/cli_usage_generated.h`（二进制打印的是 `kUsageText`，`cli_args.cpp:151`；漏这步 `--check` 报 "generated help header differs"）。
8. 在 contract 里给新 flag 填 `"since": "M12"`：`--write` 会保留已存在的 `since`（`gen_cli_spec.py:537-554`），新行首次写出来是 `null`，所以顺序是"先 write，再手填 since，再 check"。
9. 校验：`python tools/gen_cli_spec.py --check` 必须打印 `gen_cli_spec: OK` 与 `completeness: parseArgs=N table=N -> A == B`；**构建后**再跑 `python tools/smoke_contract.py build/cli/dist/autoremesher.exe --check-help docs/cli-help.txt`（二进制视角）与 `python tools/check_docs.py --bin build/cli/dist/autoremesher.exe`（文档视角）。

**不要**手改 `docs/cli-help.txt` 或 `docs/cli-contract.json` 的 `flags[]`：前者被三方字节比对（`gen_cli_spec.py:653-660`、`smoke_contract.py:204-213`、`check_docs.py:233-270`），后者被 `gen_cli_spec.py:704-718` 逐字段重建比对。

### 3.7 `asset_preservation_gate.py`：检查项 → 独立测量 → 依赖

**依赖结论：纯标准库**（`json`/`struct`/`zlib`/`argparse`/`os`/`sys`/`tempfile`）。**不用 pygltflib**——它不在 `tools/gates/run.py:62` 的 `ALLOWED_REQUIRES` 里，不在 `gates.yml:54-59` 的安装步骤里（那里只固定装 `numpy==2.3.5`），仓库也没有 vendored 副本；引入它等于给 CI 加一条未登记依赖，`--strict` 下这类 SKIP 是红。GLB 容器解析照抄 `tools/glb_quads.py:22-60`（`struct.unpack_from("<I4s", ...)` + `accessor_values()`）；PNG 用 `zlib.decompress` + 5 种 filter 逆变换（`stb_image_write` 写的是 8-bit、非隔行、color type 2/6）。

| 检查 | 独立测量 | 失败判据 |
|---|---|---|
| glTF 结构 | JSON chunk 解析；`asset.version == "2.0"`；每个 `bufferView` 的 `byteOffset+byteLength <= BIN 长度`；每个 `accessor` 的 `bufferView` 在界内且 `count*elemSize(+stride) <= byteLength` | 任一处越界/缺字段 |
| 骨骼/动画守恒 | 输入/输出分别取 `skins[]`（`joints` 逐元素）、`animations[]`（`channels[].target.node` 集合 + `samplers[]` 数）、`nodes[]` 的 `children` 边集 | 集合不相等（node 索引位移用 `nodes[].name` 建映射表） |
| `JOINTS_0`/`WEIGHTS_0` | 解 `WEIGHTS_0`（FLOAT/UBYTE/USHORT，按 `normalized` 归一），每顶点 `abs(sum(w)-1) <= 1e-4`；`JOINTS_0 < len(skin.joints)`；无 NaN/负权重 | 任一顶点越界 |
| UV `bakeable` | 解 `TEXCOORD_0` + `indices`，扇形三角化，算 UV 总面积 `area`；256² 网格上数被 ≥2 个三角形覆盖的格子 `overlapPct` | `area` 不在 (0,1] 或 `overlapPct >= 1` |
| 贴图覆盖率/非黑屏 | 解 `images[]` 的 PNG：`coverage = 非全透明(或非精确黑) 像素 / 总像素`；`dilated = 覆盖区外向 1px 环内的黑像素比例` | `coverage < 0.5` 或 `dilated > 0.02`（阈值待 lead 定，见 §2.5） |
| 与 CLI 自述交叉 | 读输出的 `asset_preservation` + `uvStats`，与上面独立测量比对 | 差异超容差即 FAIL（"自述与实物不符"比"数字不好"更严重） |

### 3.8 Go GUI 最小改动面

| 文件 | 改动 | 为什么必须一起改 |
|---|---|---|
| `gui/internal/job/params.go:59-79` | 每开关一行 `knob{name, flag, kind: kindBool, def: "true"/"false"}` | 表是唯一真源；`def` 必须等于 contract 的 `defaultValue`，否则 `params_test.go:104-110` 红 |
| `gui/web/index.html:33-104` | 每开关一行 `div class="row check" data-param=... data-type="bool" data-default=...` | `params_test.go:116-184` 逐行比对 default/min/max/type；`app.js:119-202` 靠 `data-param` 自动收集，**无需改 JS** |
| `gui/internal/job/workspace.go:96` | `OutputPath` 增格式参数（`.obj`/`.glb`） | `--output-format glb` 的产物今天不会被 `/api/model` 取到 |
| `gui/internal/job/workspace.go:16-24,143-167` | `Input` 增 `Format`；`.glb` 不做 OBJ 文本扫描（计数留 0 或读 glb 头） | 否则上传卡片显示 "0 v / 0 f" |
| `gui/internal/job/workspace.go:107-114` | `RemoveOutput` 也删 `.glb`（及 `.glb.tmp`） | 否则淘汰任务留垃圾 |
| `gui/web/app.js:282` | 允许 `.glb`（`/\.(obj|glb)$/i`） | 今天直接丢弃 |
| `gui/web/app.js:755-757` | 下载名按输入扩展名 | 硬编码 `_remeshed.obj` |
| `gui/web/index.html:23` | `accept=".obj,.glb,model/obj,model/gltf-binary"` | 同上 |
| `gui/web/viewer.js` | **不改**（结果面板继续预览 OBJ，配 `--output-format both`） | 见 D7 |
| `gui/README.md:104-` | 参数表补行（`## Parameters`）；API 表在 `:74-` | 文档一致性文化 |
| `gui/internal/job/testdata/*.jsonl` | 新增一条含 `asset_preservation` 的录制 | `report_coverage_test.go:180-227` 的键集**只来自录制**；没有录制，新块既不会红也不会被覆盖 |

`go test` 运行方式（与 CI 同口径）：`cd gui && gofmt -l . && go vet ./... && go test ./... -race`，或一条 `python tools/gates/gochecks.py`（`tools/gates/gochecks.py:14-28` 说明这三步就是 `gui` 门）。注意 `params_test.go:25` 读 `../../../docs/cli-contract.json`、`:117` 读 `../../web/index.html`，所以**必须在 `gui/` 目录下跑**。

## 4. 依赖、冲突与顺序

### 4.1 依赖图（"→"表示"被谁需要"）

```text
#13 (M8a 场景读入 + OBJ vt/mtllib) ──┬──► #14 (M8b 原地 patch 写出 / 去重 / 多 primitive)
                                     │        ├──► #16 (M9b JOINTS/WEIGHTS 写出 + --transfer-skin)
                                     │        ├──► #18 (M10b TANGENT 写出)
                                     │        └──► #20 (M11b 贴图写回 + bake flags)
                                     ├──► #21 (M12a 多 mesh 预算 / 透传 / 场景保真)
                                     └──► #22 的 gate（没有 .glb 读入就无法喂夹具）
#15 (M9a SkinTransfer，纯 core) ─► #16
#17 (M10a 按材质 UV + padding-px) ─► #18, #20
#19 (M11a TextureBaker，纯 core) ─► #20
#16 + #17 + #20 ─► #22 的"契约登记"（8 个 flag 存在才有得登记）
#21 ─► #22 的 --min-remesh-faces 登记
```

**可并行起点**：#15、#17、#19 是纯 core 模块，不依赖 #13/#14，可立即开工（各自过 `check_boundaries` + `gen_sources --check`）。

### 4.2 建议顺序

1. **#13/#14**（本审查期间已在飞）。#21/#22 的接口前提就是它——它一合并，#21 就可以按 §3.1′ 的 4 个函数接手；#16/#18/#20 也才能落地。
2. 并行：**#14** / **#15** / **#17** / **#19**。
3. **#16** → **#18** → **#20**（写出侧串行：都改同一个 patch 器，避免同一文件三路冲突）。
4. **#21**（在 #14 之上；皮肤透传依赖 #16，贴图重烘焙依赖 #20）。
5. **#22**：先落可立即做的——`asset_preservation` 恒在骨架（零值）+ `asset_preservation_gate.py` 骨架（自带夹具 + negative fixtures）+ manifest 登记（`ci:false` 起步）+ Go 的 "knob-or-declared" 测试 + `docs/cli-protocol.md` 棘轮；**再做** 8 个 flag 的契约登记与 gate 转 `ci:true`。

### 4.3 冲突点

| 冲突 | 说明 | 处置 |
|---|---|---|
| `cli_json.{h,cpp}` 正在飞 | 未跟踪文件 + `CMakeLists.txt:346` 已加一行；`writeGlb` 的字符串手术（`cli_mesh_io.cpp:1151-1283`）正是被它替换的对象 | 新 TU 以当前 `CMakeLists.txt:343-349` 为基线**追加**、不重排；`cli_mesh_io.cpp` 的 skin 读取迁移归 #13/#14，M12 不碰 |
| **M8 整个模块正在飞**（`cli_gltf_scene.{h,cpp}` + `cli_gltf_export.cpp` + `main.cpp` 大改） | #21 的接口扩展点就在别人正在编辑的文件里；两人同时改 `cli_gltf_scene.cpp` 必冲突 | **串行化**：#21 等 M8 合并后再动，且只在 `cli_gltf_scene.cpp` 加 `importTarget` / `writeGltfSceneAll` 两个函数；调度与预算放新 TU |
| R8 | `cli_report.cpp` 余 25、`autoremesher.cpp` 余 19 | M12 只新增 TU；"顺手加两行"会被 R8 挡下 |
| #21 vs #22 的 flag owner | `--min-remesh-faces` 双写 | D10 |
| M10 的"按材质 atlas" vs M12 的"按 mesh atlas" | 两个正交切分同时生效时，一张贴图里既有 mesh 边界又有材质边界 | 明确：**每 mesh 一个 [0,1]²**，mesh 内再按材质切（#17）；报告同时给两级 `uvStats`；两者同开时加 `uv_atlas_split_by_mesh` 警告 |
| M11 的"按材质烘焙" vs 多 mesh | 每 mesh 每材质一套贴图 → `images[]` 数量 = Σ(mesh×material)，可能爆内存 | 预算上限 `bakeRes² × 4 B × 套数`，超阈值报 `bake_budget_exceeded` 而不是 OOM |

## 5. 测试与门禁

### 5.1 精确命令（M12 完成时必须全绿）

```bash
# 结构 / 生成物 / 契约 / 文档（纯 python，无需构建）
python tools/check_boundaries.py .
python tools/gen_sources.py --check
python tools/gen_cli_spec.py --check
python tools/check_docs.py
python tools/gates/run.py --profile ci --runner python --strict

# 二进制侧（需要 build/cli/dist/autoremesher.exe）
python tools/smoke_contract.py build/cli/dist/autoremesher.exe --check-help docs/cli-help.txt
python tools/gates/gen_glb_fixture.py --exe build/cli/dist/autoremesher.exe
python tools/gates/run.py --profile ci --runner binary --bin build/cli/dist/autoremesher.exe --strict
python tools/glb_quads.py out.glb --compare out.obj

# 门表自身（防孤儿：ci:true 的门必须被某条 run.py 调用选中）
python tools/gates/run.py --check-coverage
python tools/gates/run.py --dry-run --profile ci --runner binary

# Go GUI（与 CI 同口径）
cd gui && gofmt -l . && go vet ./... && go test ./... -race
# 或一条：python tools/gates/gochecks.py

# M12 新增
python tools/gates/gen_asset_fixture.py --out build/fixtures/rigged3.glb
python tools/asset_preservation_gate.py build/fixtures/rigged3.glb --exe build/cli/dist/autoremesher.exe --json build/asset-gate.json
python tools/asset_preservation_gate.py build/fixtures/rigged3.glb --exe build/cli/dist/autoremesher.exe --negative
```

### 5.2 夹具怎么造（仓库没有任何 `.glb` 夹具）

事实：`.gitignore` 忽略 `*.obj`（网格资产进不了库）；`gen_glb_fixture.py:5-8` 明说仓库不跟踪网格资产；现有 GLB 夹具是**运行时生成**的：`write_sphere()`（`tools/smoke_cli.py:25`）→ 跑一次 CLI `--output-format both` → 用 `tools/glb_quads.py` 判读（`gen_glb_fixture.py:83-94`）。M12 沿用这个范式，新增 `tools/gates/gen_asset_fixture.py`，用纯 stdlib 写 GLB：

```python
def write_glb(path, doc, binary):
    js = json.dumps(doc, separators=(",", ":")).encode("utf-8")
    js += b" " * ((4 - len(js) % 4) % 4)           # JSON chunk 用空格补齐
    binary += b"\0" * ((4 - len(binary) % 4) % 4)  # BIN chunk 用 0 补齐
    total = 12 + 8 + len(js) + 8 + len(binary)
    with open(path, "wb") as f:
        f.write(struct.pack("<4sII", b"glTF", 2, total))
        f.write(struct.pack("<I4s", len(js), b"JSON")); f.write(js)
        f.write(struct.pack("<I4s", len(binary), b"BIN\0")); f.write(binary)
```

`rigged3.glb` 内容（够小、够全，覆盖 #21/#22 的每条验收）：

- **3 个 mesh / 3 个 node**：`body`（立方体细分 ~96 tri）、`eye`（二十面体 20 tri，**故意低于 `--min-remesh-faces 200`**）、`sword`（8 tri，挂在非根 node 下，带 `translation`/`rotation`）；
- **1 个 skin**：2 个 joint + `inverseBindMatrices`（2×16 float）+ `skeleton`；`JOINTS_0` = `UNSIGNED_BYTE VEC4`、`WEIGHTS_0` = `FLOAT VEC4`，权重精确归一（0.5+0.5）；
- **1 个 animation**：2 个 channel（node0 rotation、joint1 translation）+ 2 个 sampler；
- **1 个 material**：`baseColorTexture` → `textures[0]` → `images[0]`（16×16 PNG，用 `zlib.compress` 手写，"左半红右半蓝"，作为非黑屏基线）；
- **反向夹具**（证明 gate 不是永真）：权重和 0.98、`JOINTS_0` 越界、缺 `WEIGHTS_0`、BIN 截断、PNG 全黑、UV 全重叠。

### 5.3 新门怎么挂 CI（精确回答）

1. `tools/gates/manifest.json` 加一条：`id:"asset-preservation"`、`cmd:["python","tools/asset_preservation_gate.py","{bin}","--self-fixture"]`、`requires:["python","binary"]`、`protects:["FR-5","FR-7","FR-8"]`、`ci:true`、`ci_runner:"binary"`、`profile:["ci","local"]`。
   **`requires` 里不能有 `asset`**：`run.py:62` 的 `ALLOWED_REQUIRES` 允许它，但 CI 没有 `--asset` 会 SKIP，而 `gates.yml:109` 用 `--strict`，SKIP 即红。所以新门必须**自带夹具**（`--self-fixture` 自己调 `gen_asset_fixture.py` 到临时目录），与 `glb-quads` 门同构。
2. **不需要改 `.github/workflows/gates.yml`**：`gates.yml:109` 的 `--profile ci --runner binary` 按 manifest 自动选中新门；`gates.yml:20-23` 的 `--check-coverage` 就是"ci:true 的门是否被活着的 run.py 调用选中"的检查。落地后跑 `python tools/gates/run.py --check-coverage`，应看到 `covered asset-preservation ci_runner=binary`。
3. 契约侧防漂移**已经在 CI 里**：`cli-spec` 门（`gen_cli_spec.py --check`，python runner，`gates.yml:64`）、`contract` 门（`smoke_contract.py --check-help`）、`docs-consistency` 门（`check_docs.py`）、`gui` 门（`gochecks.py`）。M12 真正缺的三块这样补：
   - **protocol.md 棘轮**：新 `tools/cli_protocol_sync.py` + `tools/protocol_baseline.json`（先装今天缺的 4 个：`--seal-closed-holes`、`--cover-attempts`、`--curl-mode`、`--quiet`）；规则：contract 里 `since` 属于 M12 及以后的 flag 必须出现在 `docs/cli-protocol.md`，或登记进 baseline。挂 `ci_runner:"python"`（不需要二进制）。
   - **GUI 子集棘轮**：在 `params_test.go` 加 `TestNewFlagsAreKnobsOrDeclared`（复用 `:23-47` 的 contract 解析），规则同上；这正好补上 `ARCHITECTURE.md:527-529` 自己点名的空洞。
   - **数字漂移**：`ARCHITECTURE.md:568-571`（"73 flags / 55 pushed"）、`:584`（"1480/1500"）、`:146`（"41/41"）已过期；要么删掉这些数字，要么让 `check_docs.py:339-388` 的 C 段也扫这类断言（会先把现状判红，需要 baseline）。

### 5.4 预算分配的可执行验收（不依赖 C++ 测试框架）

用 `--check-only` 的 `multiMesh.plan[]` 做纯 python 断言：

```text
python tools/asset_preservation_gate.py ... --expect-plan build/fixtures/rigged3.plan.json
```

断言项（都可算）：`Σ items[].quads == target`；`items[eye].passthrough == true` 且 `quads == 0`；非透传项的 `Σ requested == target`；同一夹具两次运行 `plan` 逐字节相同；`--threads 1` 与 `--threads 8` 的 `plan` 相同；`--min-remesh-faces 0` 时 `eye.passthrough == false`。

## 6. 风险清单（概率 × 影响排序）

| # | 风险 | 概率×影响 | 缓解 |
|---|---|---|---|
| 1 | **#22 在 M8–M11 之前"完成契约同步"**：登记了不存在的行为，help 承诺而二进制做不到 | 高×高 | 拆成 22a（骨架/门/棘轮，可先落）与 22b（flag 登记，门禁 `since` + 实跑证据） |
| 2 | **R8 撞墙**：`asset_preservation` 塞进 `cli_report.cpp`（余 25），或有人"顺手"改 `autoremesher.cpp`（余 19） | 高×中 | 新 TU + `CMakeLists.txt` 手工登记；PR 模板加"`check_boundaries.py .` 0 违例" |
| 3 | **多 mesh 预算不可复现**：浮点归约/并行完成顺序导致每 mesh 差 1 面 | 中×高 | §3.2 的整数化 + 下标写回 + 平局规则；`plan` 两次运行/两种线程数逐字节比对 |
| 4 | **`--output-format obj`（默认）+ 多 mesh 静默丢层级** | 中×高 | D1：报错或显式警告 `multi_mesh_flattened`，并在 `result` 写 `outputFormat` 与 `multiMesh.passthrough` |
| 5 | **gate 自证**：gate 若复用 CLI 报告的数字 = 自己证明自己 | 中×中 | §3.7 独立测量 + 反向夹具必须能红；`--negative` 本地跑、CI 跑正向 |
| 6 | **`emitLine` 无锁**：2 路并行时 JSON-lines 被撕裂，GUI 降级成 `raw` | 中×中 | 并行只在主线程发事件；或给 `emitLine` 加 `std::mutex`（`cli_args.cpp:87-92`） |
| 7 | **Go 三方比对拦路**：先加 knob 后补 contract、或反之，都红 | 高×低 | 同 commit 三处齐改（`params.go` + `index.html` + contract） |
| 8 | **条件默认表达不了**：`--transfer-skin` 写死 `"true"` 后与行为不符 | 中×低 | 帮助文本写清 "when the input carries a skin"，`effective_params` 回显 `transferSkinApplied` |
| 9 | **`.glb` 夹具体积进库** | 低×中 | `.gitignore` 加 `*.glb`（与 `*.obj` 同策略），夹具一律运行时生成 |
| 10 | **废弃文档漂移**（protocol.md / ARCHITECTURE.md）继续扩大 | 高×低 | §5.3 的两个棘轮 + 删除 ARCHITECTURE 里的易腐数字 |
| 11 | **基线在审查/实施期间被并行改动**（本次已发生：M8 module 中途落地） | 高×中 | 每个 PR 只动自己那份文件；`git status` 里的未跟踪 `src/cli/cli_gltf*` 由 lead 指定 owner；#21 开工前重新读一次接口 |
| 12 | **`cli_gltf_scene.cpp` 逼近 R8**（1053/1500，余 447）且它是 #21 唯一"合法"的扩展点 | 中×中 | 见 §3.1′：只加两个函数，其余进新 TU；PR 前跑 `check_boundaries.py` |

## 7. 非目标 / 不做清单

- **不把 #21 的调度塞进 `cli_gltf_scene.cpp`**：该文件 1053 行（余 447）且正在被 M8 作者编辑；M12 只在其中加 `importTarget` / `writeGltfSceneAll` 两个函数，逐 mesh 循环与预算分配放新 TU。
- **不改 `src/core/` 的层序与公共头**：`asset_preservation`、预算分配、场景遍历全部落在 `src/cli/`；不新增 `include/AutoRemesher/*` 转发头（R9 别名只服务 core 模块）。
- **不碰 `autoremesher.cpp`**（余 19 行）：`maxWeightError` 从 M9 的只读接口算，不在核心加代码。
- **不把 `--min-remesh-faces` 下推到核心**：它是 CLI 层的场景过滤（`pushedToCore=false`），核心只看到需要重拓扑的 mesh。
- **不重写 `writeGlb` 为场景 patch 器**：那是 #14 的范围；M12 只消费 #14 的 `patchGlbScene()`。
- **不给 `viewer.js` 加 GLB 解析**（D7）：结果预览继续用 OBJ；GLB 预览是独立需求。
- **不改 `--target-quads` 的单 mesh 行为**：`n==1` 时分配器是恒等函数，且**不施加上下限**——否则 `--target-quads 100` 会被下限抬到 200，破坏既有 anchor。
- **不引入 pygltflib / three.js / 任何新三方依赖**：gate 与 web 全部标准库。
- **不动 `tools/glb_quads.py` 的判定口径**：新 gate 复用其 AR_quads 语义，但不改其阈值。
- **不改 CI 工作流文件**：新门通过 `tools/gates/manifest.json` 登记即被现有 `--runner binary` 选中（§5.3）。
- **不做 `--min-remesh-faces` 的"按材质透传"**：透传粒度是 mesh，材质不在本里程碑展开。
