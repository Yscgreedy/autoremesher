# P1 执行记录（2026-11-27）

> 配套：`ARCHITECTURE.md`（诊断）、`P0-REFACTOR-PLAN.md`（计划）、`P0-STATUS.md`（P0 记录）
> 本轮范围：P1 里可验证、低风险的四项 + 环 A/B 的定量诊断
> 全部改动已提交（见 §4）

---

## 1. 本轮做完的四项

### P1-5 effective_params 覆盖（报告必须能复述一次运行）

**问题**：`configureRemesher` 把 42 个 knob 推给核心，`effective_params` 只回显 34 个键。漏掉的 7 个让"照报告重放"变成一次**不同的运行**：`coverAttempts` / `curlMode` 改变求解，`uvSplitSelfOverlap` / `uvOverlapTarget` 改变 UV 修复预算，`featureDegrees` 改变 flow 块，`materialBoundaries` / `intent` / `measureDeviation` 各自改变产物或报告。

**修法**（两层，缺一不可）：

1. **补上 10 个键**（`cli_report.cpp`）：`coverAttempts`、`curlMode`（回显成 flag 的拼写 `full|angle-v` 而不是内部 int，因为这个块的契约是"能和你发的命令行对照"）、`uvSplitSelfOverlap`、`uvOverlapTarget`、`featureDegrees`、`measureDeviation`、`materialBoundaries`、`intent`，外加两个输入存在性布尔 `densityMap` / `skinMap`（路径不可移植，但"这次有没有用密度图"是两次运行的区别）。
2. **让它不可能再漏**（`tools/gen_cli_spec.py --check`）：表里每个 `pushedToCore=true` 的 flag，必须要么按 camelCase 命中一个被回显的键，要么在 `EFFECTIVE_ALIAS` 里声明它落到哪个键（或声明为"只改报告的拼写"，值为 `None`）。反向也查：别名表里出现表已不标 `pushedToCore` 的 flag → 报错。

**证据**：当前 `effective_params: 54 pushed flag(s) covered by 44 echoed key(s)`。负例：把 `coverAttempts` 改名成 `coverAttemptsX`，检查立即红 —— `DRIFT: --cover-attempts is classified as 'coverAttempts' but effective_params has no such key`（exit 1）。运行期另有三条断言在 `smoke_cli`（键存在 + `coverAttempts==2` + `curlMode=="angle-v"` + `intent=="rigged-deform"`）。

**没做**：`--assume-yield` 这个 CLI 开关仍未加（库侧 `setBudgetCalibration` 已通），理由与 P0 相同：会牵动 kUsage 与契约，等 P1-4 的标定策略定了一起加。

### P1-8 `extract()` 的单次性前置条件显式化

**问题**：`QuadExtractor::extract()` 每实例只能调一次——入口只重置统计（`quadextractor.cpp:88`），不清 `m_halfEdges`（唯一清零点在 `holes.cpp:67`），第二次调用会让 `extractMesh` 的否决逻辑几乎不生成面。全仓只有 `autoremesher.cpp:558` 一处调用，前置条件靠"没人这么干"维持。

**修法**：入口加状态位，第二次调用写一条明确日志并返回 `false`（不是静默错答案）。头文件注释写明原因与正确用法（每次提取构造新实例）。

**为什么不是"入口清零"**：一次完整重置需要同时保证 `m_remeshedVertices/Polygons/halfEdges/connectionInfos/projectionTree` 全部回到初态，仓内没有这个用例，做重置等于引入未被验证的行为；显式拒绝是更小的契约。

### 治理：`anchors` 门进 CI

P0-4 写 manifest 时 `tools/eqcheck.py` 与基线还没入库，所以那道门标了 `ci=false` 并写了原因。现在它们已随提交入库，本轮把 `ci` 改 true、补 `ci_runner`：`coverage: OK (11/11 ci gate(s) referenced by a workflow)`，`run.py --gate anchors` PASS。

### P1-4 准备工作：环 A/B 的定量诊断（结论推翻了我自己的归因）

见 `ARCHITECTURE.md` §4.3"环 A/B 的实测修正"与 `audit/ringa_matrix.json`。要点：

- 搜索是准的（`predicted` 与 `requested` 差 0.3%–1.4%）；
- 误差全部来自标定常数：五档目标上实测产出率稳定为 **1.047**，假设是 **0.955**；
- 所以"cover 在吸收引导场的不确定性"（环 A 的原始描述）**不成立**，主环是 B。

新增的门/告警：报告里 `budgetSolve` 已有实测值，本轮再加**一等告警** `budget_calibration_stale`（`main.cpp`）：当 `|measured/assumed − 1| > tolerance` 且 `|errorPct| > tolerance` 时，明确说"标定值对这份资产过期了，不是目标不可达"，并给出回传方法。球体 2000 目标上实测触发：`value=1096`（即比值 1.096）。

---

## 2. 为什么没有直接改 0.955 → 1.047

球体上 1.047 是稳的，但 `quadparameterizer.h` 的注释本来就写着这个数"model dependent"，而仓库里**没有任何 .obj 资产**（`audit/findings-gov.md` 记录：git 跟踪的 obj = 0）。在单资产上把默认值改成 1.047，等于把"一个未经跨模型验证的数"换成"另一个"。所以本轮只做**可测、可传、可告警**，几何不动：

- 可测：`budgetSolve.measuredEfficiency`（P0-1 已做）；
- 可传：`AutoRemesher::setBudgetCalibration`（P0-1 已做）+ 本轮的回传建议；
- 可告警：`budget_calibration_stale`（本轮）。

跨资产重标定需要先有资产库；这是下一轮的前置条件，不是本轮能"修"的东西。

---

## 3. 验证（HEAD 上实跑）

```
build                                   clean
python tools/gen_cli_spec.py --check    OK（table == parser == help == contract == header；
                                            effective_params: 54 pushed / 44 echoed）
python tools/smoke_cli.py               PASS（新增 13 条断言：winner 一致性 3 条 + 预算 4 条 + effective_params 13 项检查）
python tools/smoke_contract.py ...      71 flags / 0 missing / 112 json fields
python tools/eqcheck.py --check         PASS（基线已因 budget_calibration_stale 重新录制）
python tools/check_boundaries.py .      76 files, 0 violation
python tools/check_docs.py              PASS
python tools/gates/run.py --gate cli-spec / anchors   PASS
python tools/gates/run.py --check-coverage            11/11
```

行为变化（有意，已记录）：

1. 报告多 10 个 `effective_params` 键 —— 纯增量；
2. 预算路径上多一条 `budget_calibration_stale` 告警 —— 只在标定明显过期且真的打偏时出现；
3. `extract()` 第二次调用返回 `false` 并打日志 —— 原先会静默出错结果。

---

## 4. 提交

| # | 提交 | 内容 |
|---|---|---|
| 1 | `1f21132` | feat(cli)：补 10 个 effective_params 键 + 覆盖检查（P1-5） |
| 2 | `2fb8117` | fix(extract)：单次性契约显式化（P1-8） |
| 3 | `142dc39` | feat(cli)：`budget_calibration_stale` 告警 + 重录等价性基线 |
| 4 | `534e38b` | chore(gates)：`anchors` 进 CI（11/11） |
| 5 | `313ac64` | docs(p1)：本轮记录 + ARCHITECTURE.md §4.3 的实测修正 |

---

## 5. 下一轮（按计划顺序）

1. **P1-6 静默降级 → 显式失败**：三处最贵的是 UV 记账失步清表（几何不变、只有 seam 暴涨）、`packUvCharts` 空返回（只能靠 `chartCount==0` 反推）、材质尺寸不符返回全 -1。
2. **P1-1 / P1-2**（extract 层）：顶点+UV 单一容器（13 个维护点）；chart 身份成为 param 的一等输入（3 份 chart 定义收敛成 1 份）。
3. **P1-3**（pipeline）：`ExtractionOptions` 值对象替掉 25 行 relay 与 10 处"只上不下"的映射（这是 `--no-graded-holes` 被下游默认值翻改的根因，目前是潜在陷阱而非可观察缺陷）。
4. **跨资产标定**：需要资产库；有资产后第一步是把 5–10 个模型上的 `measuredEfficiency` 分布记下来，再决定默认值是 1.047 还是分档。
5. **P1-7**（GUI）：参数表驱动 + 生成 `Args()`。

---

## 6. P1-6 追加（同一轮次的后半段）

**目标**：把"静默降级"变成"可见的降级"。原则是**不改几何、不改默认行为**，只让报告说实话——除非降级本身已经改变了交付物，那就计数 + 命名。

### 6.1 新增 `diagnostics` 块（`AutoRemesher::DiagnosticsStats`）

```json
"diagnostics": {
  "vertexUvsDropped": 0, "vertex_uvs_dropped": 0,
  "materialFacesDropped": 0, "material_faces_dropped": 0,
  "uvPackSkipped": false, "uv_pack_skipped": false,
  "uvPackSkipReason": null
}
```

零值也会输出：消费者要能区分"什么都没发生"和"没人填这个字段"。`main.cpp` 里在核心构造前就重置（`m_diagnostics = DiagnosticsStats()`），与 `HoleStats`/`AspectStats`/`PatchStats` 同一位置。

### 6.2 四处降级的处置

| 位置 | 原行为 | 现行为 |
|---|---|---|
| `quadextractor.h` 的 5 个 uv 自愈点 + `quadextractor.cpp:338` 的终检 | 整表清空，只在 Debug 日志里留一行 | 全部计入 `ExtractionStats.vertexUvsDropped`；聚合到 `diagnostics`；`--uv` 时告警 `uv_vertex_channel_dropped` |
| `uvcharts_pack.cpp` 的 5 条提前返回 | 返回默认 `UvPackResult`（全零），调用方只能靠 `chartCount==0` 反推 | 每条写入 `UvPackResult.skipReason`；报告 `uvPackSkipped/uvPackSkipReason`；告警 `uv_pack_skipped` |
| 镜像后的材质数组 | `mirrorHalf` 没有 materialIds 形参，数组与面失配 → 写出端**整块跳过**，无任何提示 | 显式识别失配、丢弃并计数 `materialFacesDropped`；告警 `material_boundaries_dropped` |
| `cli_mesh_io.cpp` 的 OBJ 修复 | 越界角点 `continue`（面被静默降级成更少角）、退化面只计数不报 | `loadObj` 新增两个出参；报告 `input_corners_dropped` / `input_faces_skipped` 告警 |

**为什么先"说出来"再"修好"**：`mirrorHalf` 会切面、复制面，正确搬运材质 id 需要知道面到面的对应。读代码后发现它其实是 **1:1** —— 留整、切、镜像三条路径各自对每个源面恰好产出一个面 —— 所以不需要面映射表，只需要一个平行的 id 数组。已在下一轮修掉，见 §7。

### 6.3 实测证据

```
materials only       diagnostics.materialFacesDropped=0    usemtl_in_obj=1  warnings=[]
materials + mirror   diagnostics.materialFacesDropped=416  usemtl_in_obj=0  warnings=[material_boundaries_dropped, ...]
```

即：镜像下材质确实丢了（416 个面），现在**报告里有数字、告警里有名字**；不镜像时一切照旧。

OBJ 修复：给球体追加一行 `f 1 2 99999 3`，得到 `input_corners_dropped=1`——那个面被降级成三角面，告警说的是同一件事。

### 6.4 新增断言（`tools/smoke_cli.py`）

- 干净运行：`diagnostics` 存在且三项均为零；
- 破损 OBJ：必须出现 `input_corners_dropped`；
- 材质 + 镜像：`diagnostics.materialFacesDropped > 0` 且出现 `material_boundaries_dropped`。

### 6.5 没有动的两处（并说明理由）

- `logging.h:66-75`（无 sink 时丢弃）：这是库的**设计意图**——库不该在没人接管时写 stderr。CLI 在构造对象前装 sink 的顺序约束仍然存在，属于"调用顺序前置条件"，归 P1-3 的值对象一起处理更合适。
- `cli_report.cpp:135` 的 `(void)level`：级别过滤已经在核心侧 `Log::write` 完成，sink 丢弃 level 不会让任何消息漏掉或重复。审计当时记为坏味道，复查后属于**误报**。

---

## 7. 后续轮次：镜像保留材质（P1-6 遗留的能力修复）

### 7.1 判断

P1-6 把"镜像丢材质"变成了"可见的丢失"。要进一步修好，关键是**面到面的对应**能不能建立。读 `mirrorHalf` 后确认是 **1:1**：

| 路径 | 输出 | 材质来源 |
|---|---|---|
| 整个面留在保留侧（`meshsymmetry.cpp:122`） | 每个源面一个面 | 同一 `faceIndex` 的 id |
| 被平面切开（`:185`，Sutherland-Hodgman 每源面一段） | 每个源面一个面 | 同一 `faceIndex` 的 id |
| 从保留半镜像（`:346`） | 每个保留面一个面 | 该保留面的 id |

再加上焊缝压缩循环（`:268-276`）本来就要按同一个过滤条件同时压缩 `faces` 与 `faceUvs`，材质数组照抄即可。**所以不需要映射表，只需要一个平行数组。**

### 7.2 改动

- `SymmetryResult` 新增 `std::vector<int> faceMaterials`（与 `faces` 同序同长）。
- `mirrorHalf` 新增尾部可选形参 `const std::vector<int>* sourceMaterials = nullptr`；三处 `faces.push_back` 都配一次 `materials.push_back`，压缩循环同时压缩三份数组。
- `AutoRemesher` 在材质数组与面数组等长时传入、成功后取回；**不能**搬运时仍走 P1-6 的显式丢弃 + 计数路径（这条 fallback 现在只服务"调用方给的数组本来就不对齐"的库场景）。
- `mirrorSymmetrize` 转发 `nullptr`（它没有材质形参，保持原样）。

### 7.3 证据

两组合材质（`skin` / `sole`，按面顺序切半）的球体：

```
materials only       dropped=0  usemtl=1(组名 skin)  faces=416
materials + mirror   dropped=0  usemtl=1             faces=460   warnings=[]
```

修正前同一用例：`dropped=416`、输出里 `usemtl` **0 行**。现在 `smoke_cli` 的两个用例都断言输出文件里 **同时出现 skin 与 sole 两组**、`materialFacesDropped == 0`、且没有 `material_boundaries_dropped` 告警。

### 7.4 边界

- 材质 id 的**正确性**依赖"每源面一个输出面"这个前提；若将来 mirror 的切分改成一对多（例如按材质边界再切），平行数组就不够了，需要真正的面映射。这一点写进了 `meshSymmetry.h` 的注释。
- `--symmetry` 的三种模式里只有 `mirror`（mode 0）会重写面；`check`/`snap` 不碰面数组，材质本就无损。

---

## 8. GUI 侧的真缺陷：`deviation` 开关从未生效

### 8.1 现象与根因

`index.html:104` 画了 "Measure deviation" 复选框，`Params` 有 `Deviation` 字段，`Args()` 也会拼 `--deviation`。但 HTTP 体不直接解进 `Params`，而是先解进 `paramsWire`（指针字段，用来区分"没传"和"传了 false"）——而 `paramsWire` **少了这一个字段**，`DecodeParams` 也就从不赋值，`Params` 永远停在默认的 `true`。

实测（临时 probe，跑完即删）：

```
输入  {"inputId":"m","deviation":false,"weldPatches":true}
输出  Deviation: true  WeldPatches: true
argv  ... --deviation --exact-target-quads --weld-patches
```

即：界面上取消勾选 → 后端当成没说过 → 作业照旧测量偏差。这是 P1-7 那类"三重定义"里**已经发生**的一处，不是潜在风险。

### 8.2 修法：两行代码 + 一道断言

- `paramsWire` 补 `Deviation *boolean`，`DecodeParams` 补赋值；
- 新增 `gui/internal/job/params_test.go`：
  - `TestParamsWireCoversEveryField`：反射比较两个结构体的 json tag 集合，**双向**报错——`Params` 有而 wire 没有（请求体设不了）、wire 有而 `Params` 没有（读了就扔）都算失败；
  - `TestDecodeParamsHonoursDeviation`：两个方向都断言（`false` 不进 argv；缺省仍是 `true`）；
  - `TestParamsJSONRoundTripIncludesDeviation`：守住序列化侧。

### 8.3 为什么断言比这一处修复重要

这类失效**编译期看不见**：给 `Params` 加一个 knob 忘了接线，代码照样构建、界面照样有控件、值照样被丢弃。断言把它变成一行可读的红字，已用负例验证（临时加一个未接线字段）：

```
Params field "newKnob" has no paramsWire counterpart: the request body cannot set it
```

CI 的 `gates.yml:75` 跑 `go test ./...`，所以这条断言在门里。

### 8.4 没有一起动的三处

`index.html` 的 `data-default`、`DefaultParams()`、`Validate()` 的区间仍是**三份手写**，此刻恰好一致但没有任何东西拦着它们分叉——这是 P1-7 的正题（表驱动 + "GUI ⊆ CLI spec" 断言）。本次只修"值丢在解码路上"这一种。

---

## 9. P1-1：顶点数组的规模只剩三个入口

### 9.1 问题

`QuadExtractor` 维护两个必须等长的数组：`m_remeshedVertices` 与 `m_remeshedVertexUvs`。保持等长是**每个 pass 自己的责任**——每次改顶点数组都要在同一处补一个 uv 调用，可选的是五个 helper 里的某一个。实测手配点 **18 处**：

| 类别 | 处数 | 位置 |
|---|---|---|
| 追加 | 6 | `holes` 3（中心环） / `collapses` 2（分割点） / `optimize` 1（扇形中心） |
| 回滚 | 4 | `holes` 1（新面为空） / `optimize` 3（pop_back + 两次 resize） |
| 整表替换 | 5 | qex 入口 / `extractMesh` 重建 / weld / patch 压缩 / 平滑 |
| 压缩（头文件内） | 3 | `compactRemeshedVerticesAscending` / `compactRemeshedVertices` / `compactRemeshedVerticesIndexed` |

审计写的是"13 个"，实际是 18——少算的是三份压缩与 `extractMesh` 的重建。

漏一处的代价不是"这个顶点没有 uv"，而是**整表清空**（错误 uv 会把 seam 拉过面的中间，所以宁可全丢）。P1-6 让它可计数（`vertexUvsDropped`），但产生它的结构没变；而且旧 helper 在 channel 已空时会再计一次，一次事故可能被记成多次。

### 9.2 改法

规模只能通过三个入口改变，每个入口自己带 uv：

```cpp
size_t appendRemeshedVertex(const Vector3& position, const Vector2& uv);
void   truncateRemeshedVertices(size_t count);                       // 回滚
void   replaceRemeshedVertices(std::vector<Vector3>&& vertices,
                               std::vector<Vector2>&& uvs);          // 整表
void   replaceRemeshedVertices(std::vector<Vector3>&& vertices);     // 只搬位置
```

- `append` 返回新索引，顺手消掉了调用方 `size() - 1` 的重算（`collapses` 的两处直接把返回值写回 `addedVertex`）；
- 五个 helper（push／drop／truncate／两个 remap）**全部删除**，只剩一个 `dropRemeshedVertexUvs()`：一次丢弃、一次计数，空 channel 不会再被后续 pass 重复计数；
- 三份压缩、patch 压缩、weld 都改成"在同一循环里建 uv 数组，然后把两份一起交出去"。`remapRemeshedVertexUvs` 之所以能删，是因为那张 old→new 表本来就只是在间接说明"哪个 uv 归哪个活下来的顶点"。

weld 的重复顶点规则**原样保留**（后出现者覆盖）：旧 remap 表就是按索引顺序写，最后一个赢。注释里写清了这是刻意的，因为这个仓库里没有资产能走到那条分支（见 9.4）。

### 9.3 验证

```
eqcheck --check        7/7 用例完全一致：顶点/面/uv 计数、面表、坐标 1e-6、报告（vertexUvsDropped 仍为 0）
gates (binary)         smoke / contract / glb-quads / bench-build 4 pass
check_boundaries       76 files, 0 violation
```

因为全部用例都不触发 weld（`keepIslandFraction == 0` 且 `weldPatches == false`），另外做了**前后二进制对照**：在独立 worktree 里按 `361577d` 重建一份未改动的 CLI，同一输入跑两条会触发 weld 的命令行：

```
--weld-patches                OBJ 签名相同（v=2120 vt=8472 f=2118, coords_sha 相同），报告仅版本串不同
--keep-island-fraction 0.5    同上
```

### 9.4 仍然没覆盖的

`metadata.patches.welded_vertices` 在仓库里所有可造资产上都是 **0**：weld 的入口会跑，但没有重复顶点可并。也就是说那条"重复顶点谁赢"的分支是防御性的，本次**没有**资产能证明它，只能证明代码路径没被改动。补覆盖需要一个能产出重复边界顶点的资产（或一个直接测 `weldKeptPatches` 的用例），登记为空洞，不假装已测。

### 9.5 没动的部分

- `m_remeshedVertices[i] = …` 这种**按索引写内容**仍是裸写（`finalize` 的候选位置试探、`surface` 的平滑都会写）。它改不了长度，因此改不了对齐；真要收口得引入位置访问器，收益与改动面不成比例。
- `setRemeshedVertexUv` 保留：它是内容写，不是规模写。

---

## 10. P1-3：提取参数一个值对象，日志先写的不再丢

### 10.1 问题：两份默认表，隔着一个模块边界

`autoremesher.cpp` 的线程体里，25 行把 12 个配置下发到`QuadExtractor`，其中 10 处是"只上不下"：

```cpp
if (m_weldPatches)         setWeldPatches(true);
if (m_gradedHoleFilling)   setGradedHoleFilling(true);
if (m_projectedHoleCaps)   setProjectedHoleCaps(true);
... （共 10 处）
```

这种写法只在**下游默认值恰好是 false** 时等价于"下发这个值"。而下游的默认值在另一个模块里、另一张表上：`quadextractor.h` 的十个成员各带一份初值。两边此刻一致，但没有任何东西拦着它们分叉——一旦 `m_gradedHoleFilling` 的初值被改成 true，`--no-graded-holes` 就会变成一个只改报告、不改行为的开关，而且没有任何测试会红。

### 10.2 改法：一个结构体，一份默认表

新增 `src/core/extract/extractionoptions.h`：

```cpp
struct ExtractionOptions {
    double positionTolerance = 0.0;
    double islandAreaFraction = 0.0;
    bool   weldPatches = false;
    bool   gradedHoleFilling = false;
    bool   projectedHoleCaps = false;
    bool   sealClosedInputHoles = false;
    bool   localRemesh = false;
    bool   cleanDegenerate = true;
    double maximumAspect = 0.0;
    double sharpEdgeDegrees = 0.0;
};
```

两条规则让它不会退化：

1. `QuadExtractor` **不再保留自己的成员副本**——它存 `ExtractionOptions m_options;` 并从中读值。没有第二张表可漂移（十个成员声明删掉，约 37 处读写改成 `m_options.x`）。
2. `AutoRemesher::buildExtractionOptions(voxelSize, sharpEdgeDegrees)` 是唯一的下发点，逐字段写明。其中两个是**推导**而非复制：相对焊缝步长（要有体素尺寸才谈得上相对）、封闭输入补洞（只在输入本来没有边界时才对）。

线程体因此只剩一次调用：

```cpp
thread.remesher->setExtractionOptions(
    thread.autoRemesher->buildExtractionOptions(
        thread.island->voxelSize, thread.island->sharpEdgeDegrees));
```

### 10.3 为什么只有一个值对象，不是计划里写的两个

计划里还点了 `PostProcessOptions`。查下来**后处理段没有 relay**：`autoremesher.cpp` 1328 行往下的那段直接读 `AutoRemesher` 自己的成员，没有第二个对象需要配置；"这段用了哪些设置"已经由 `postProcessFingerprint()` 承担。造一个只有单一消费者、字段和 `AutoRemesher` 成员一一对应的结构体不会消掉任何耦合，只是把同一份数据抄一遍。所以没有造，并在 `ARCHITECTURE.md` 的路线表里写明原因。

### 10.4 日志：先写的几行不再丢

`Log::write()` 在没有 sink 时直接丢弃，于是宿主里"装 sink"和"构造对象"两行的先后顺序变成了一个隐式前置条件。现在改成**有界缓冲**：没有 sink 时保留最近 16 行（`Log::kPendingLimit`），`setSink()` 时按顺序补发并清空。从不安装 sink 的宿主仍然什么都看不到——没人 `setSink`，就没有人取走。

证据（`audit/logsink_probe.cpp`，可重跑）：

```
g++ -std=c++14 -I src audit/logsink_probe.cpp -o build/logsink_probe.exe
build/logsink_probe.exe
[1] 1 before any sink
[1] 2 also before any sink
[1] 3 after the sink
--- second sink ---
```

两行先写的在 `setSink` 时按序到达；sink 之前那条 Debug 被级别过滤（与有 sink 时行为一致）；第二次 `setSink` 不会重放（队列已空）。

### 10.5 验证与边界

```
eqcheck --check        7/7 完全一致（含报告）
gates (binary)         smoke / contract / glb-quads / bench-build 4 pass
check_boundaries       77 files, 0 violation（新增的 extractionoptions.h 计入）
```

- `QuadExtractor` 的单个 setter **保留**：嵌入方仍可只改一项；流水线不再用它们，头部注释写明了这一点。
- 没有为"翻转某个默认值"加测试——结构上已经不可能，因为只有一张表。
- 一次性探针留在 `audit/` 而不是变成一道门：它验证的是头文件行为，没有现成的 C++ 单元测试落点（`bench` 是基准，不是测试）。

---

## 11. 最后一处静默降级：UV 通道被丢弃时会说出来

### 11.1 问题

UV 装配段（`autoremesher.cpp`）结尾有两处清空：

```cpp
if (!vertexUvsComplete || m_remeshedVertexUvs.size() != m_remeshedVertices.size())
    m_remeshedVertexUvs.clear();                       // 逐顶点通道丢了

if (!uvsComplete || (...)) {
    m_remeshedVertexUvs.clear();
    m_remeshedFaceUvs.clear();                         // 两个通道都丢了
}
```

两处都是**正确决定**（uv 挂错顶点会把 seam 拉过面的中间），但都是**无声的**：调用方要了 `--uv`，拿到的文件没有 `vt`，报告里一个字都没有——只能从 `uvMode: none` 反推"大概是没 UV"。

### 11.2 改法

`DiagnosticsStats` 加两个布尔（不是计数器：丢的是整条通道，一次运行一次），在两处清空处赋值，报告里按既有风格发 camel + snake 两份：

```json
"uvVertexChannelIncomplete": false, "uv_vertex_channel_incomplete": false,
"uvFaceChannelIncomplete": false,   "uv_face_channel_incomplete": false,
```

配两条告警：`uv_vertex_channel_incomplete`（退化为逐面 UV，seam 会落在每条边上）、`uv_face_channel_incomplete`（一个通道都没活下来），各自带下一步建议。

关键的一条：两者都由 `m_exportUvs` 把关。`--no-uv` 是调用方**明确不要** UV，不是降级——否则这条告警会在每次 `--no-uv` 时响，把读者训练成忽略它。

### 11.3 验证

```
smoke_cli.py     干净运行与 --no-uv 运行都断言两个标志为 false
eqcheck --record 基线差异 28 行，全部是新增：4 个键 × 7 个用例，没有删除
gates            python 6 pass + 1 known_failure（本地缺 numpy）、binary 4 pass
check_boundaries 77 files, 0 violation
```

### 11.4 诚实边界：真分支没有可触发资产

试了 12 组输入都没有让通道真的丢掉：极小预算（100 面）、球体旁附一个孤立三角形、开放网格、细长条、`AR_LEGACY_UV`、`AR_LEGACY_EXTRACT`、NaN 坐标……每一组都至少有一条路径产出 UV。所以这两条告警分支**是防御性的**，和 weld 的重复顶点分支同类：代码路径很短（清空处 6 行），但本仓库里没有资产能证明它响过。文档里这么写，而不是暗示"已验证会触发"。

反过来，**误报**这一侧是验证过的——那才是新增告警的主要风险。

---

## 12. P1-2：chart 身份只剩一份，顺带查出重叠数是按 claim 计的

### 12.1 先核对计划的前提

计划写"3 份 chart 定义 / 2 份重叠实现"。逐个查过之后：

| 计划说的 | 实际情况 |
|---|---|
| cover 0.05 / pack 0.25×cell / stats 1e-6 三种 chart 边界 | **只有两份在线**：`packUvCharts` 用 0.25×cell 推断分组；`collectUvStats` 的 `faceCharts` 形参在唯一调用点（`main.cpp:550`）传的是**空 vector**，chart 数随后由 pack 结果覆盖。第三份是死的 |
| `measureLayoutOverlap` 与 `collectUvStats` 两份重叠度量 | **真的两份**，而且**结论不同**——见 12.3 |

所以真正要做的不是"把三份合成一份"，而是：让 chart 身份有唯一的产出者，并把两份重叠度量放到同一张桌子上比。

### 12.2 chart 身份：unwrap 产出，pack 消费

`unwrapAppearanceUvs` 为了展平**本来就必须**切分 chart（`segmentDiskCharts`），这个分区此前被丢掉了，packer 再从 UV 是否沿共享边吻合反推一遍。

现在：

- `unwrapAppearanceUvs(..., std::vector<int>* chartOfFace = nullptr)`：把已有的分区交出去（face → chart id，未入 chart 为 -1）；
- `autoremesher.cpp`：逐岛收集、按岛偏移重编号，与四个输出数组并列存放（`m_remeshedFaceCharts`）；**任一岛走了 fallback（UvTransfer / `AR_LEGACY_UV`）就整表作废**——半份分区比没有更糟；
- `packUvCharts(..., const std::vector<int>* inputChartOfFace = nullptr)`：不同 chart 的两个面**不互为邻居**。上限切分（`maxChartFaces`）、重叠修复、装箱全部照旧，被替换的只有"哪些面属于一组"。

推断保留为回退，因为无 unwrap 的路径（cover 自己的布局、UvTransfer、`AR_LEGACY_UV`）没有分区可交。

**验证**：`eqcheck --check` 7/7 完全一致（含报告）。但"输出没变"也可能意味着"代码没走到"，所以临时加了一行日志确认真的在用：

```
TEMP pack charts=2118 faces=2118
```

即：分区被完整送进 packer，且分组结果与推断一致——两个定义本来就是同一个，现在只剩一个。日志已删除。

### 12.3 查出的真缺陷：一份数量 claim，一份数 cell

`audit/uvoverlap_probe.cpp` 用**已知重叠**的合成布局同时喂两份实现（这是本仓库唯一能造出非零重叠的办法——所有实际资产都是 0）：

```
two identical squares    pack over=23932 / covered=23716   stats over=23716   DIFFERENT
half overlap             pack over=21106                   stats over=21007   DIFFERENT
one inside another       pack over=10448                   stats over=10405   DIFFERENT
```

根因：packer 的 `rasterizeOwnedTriangle` 对**每一次追加声明**都 `++overlappedCells`，导出端对**每一个被覆盖两次以上的格子**只计一次。于是同一个布局，packer 报 **100.9%**，导出端报 100.0%——`overlapPct` 可以超过 100。

改法：packer 也数 cell（`claimCount` 逐格饱和到 2），intra/cross 跟随同一规则，第三个来自别的 chart 的声明仍会把 intra 提升为 cross（与导出端对 island 的规则一致）。`guiltyFaces` 仍数 claim——修复循环要的是"谁打得凶"，不是"打在哪"。修完 9 个布局全部一致：

```
AGREE (0 mismatch(es))
```

方向：`overlapPct` 只会变小，重叠修复可能更早停止。本仓库资产上两边都是 0（`eqcheck` 7/7 不变）。

### 12.4 顺带发现的第二件事（没改）

**一个面自己的扇形三角会和自己重叠。** 一个轴对齐的方格在 512 网格上贡献 108 个被声明两次的格子——布局里再没有别的面，`overlapPct` 也不是 0。两份实现对此**一致**，所以这不是"两份实现打架"，而是两个都错。是否把"同面自重叠"排除，会改变每个布局的 `overlapPct`，进而改变修复循环的停止点；这需要单独一轮决定，本轮只登记。

### 12.5 验证与边界

```
eqcheck --check      7/7 完全一致（计数、面表、uv 坐标 1e-6、报告）
gates                python 6 pass + 1 known_failure（本地缺 numpy）、binary 4 pass
check_boundaries     77 files, 0 violation
uvoverlap_probe      9 布局 AGREE
```

- **两份重叠度量没有合并成一份**：packer 要在同一次栅格化里拿到 chart 归属、guilty face 排名和冲突对；导出端要 island 归属与 area/stretch。合并等于让一个函数背两种归属，收益不明而风险明确。本轮做到的是"同一语义 + 可重跑的对比"。
- `collectUvStats` 的 `faceCharts` 形参仍是死的（CLI 传空、随后被 pack 结果覆盖）。它是公开头文件里的 API，可能有嵌入方在用，所以没删；记录在此。

---

## 13. P1-7：GUI 参数从五份列表收成一张表，剩下两份用测试看守

### 13.1 五份列表

`gui/internal/job/params.go` 里，同一批 16 个参数被写了五遍：

| 位置 | 作用 |
|---|---|
| `Params` 结构体 | 带 json tag 的类型 |
| `paramsWire` | 一堆指针字段，用来区分"没传"和"传了 false" |
| `DefaultParams()` | 默认值字面量 |
| `Validate()` | 区间与枚举的硬编码 |
| `Args()` | 手写 if 链拼 flag |

加一个 knob 只改其中两三处，**照样编译、照样上线**。`deviation` 就是这样漏掉的：`paramsWire` 少一个字段，界面上取消勾选，后端从没读过那个值。

### 13.2 一张表

```go
type knob struct {
    name, flag string
    kind       kind    // int / float / bool / enum
    def        string  // 服务端默认值，也是页面显示的值
    min, max   float64
    values     []string
    cliDiffers string  // 与 CLI 默认值不同时，必须写理由
}
var knobs = []knob{ /* 16 项，顺序即 argv 顺序 */ }
```

`Params` 改成 `map[string]string`（name → 值的规范拼写）。这样 `Defaults`/`DecodeParams`/`Validate`/`Args` 全走同一张表，第二份结构体自然消失。**线格式没变**：请求体还是那些 JSON 键，而 `Params` 从不发回客户端（`Job.params` 是私有字段，`Snapshot` 不含它）。

### 13.3 剩下两份不能生成，那就对比

`index.html` 是静态页面、`docs/cli-contract.json` 是 C++ 侧生成的——都无法从这里生成，所以用两道测试把三角闭合：

```
TestKnobsExistInTheCliContract   每个要变成 flag 的 knob 必须在契约里存在、kind 相同、
                                 默认值相同（除非 knob.cliDiffers 写明理由）
TestKnobDefaultsMatchThePage     每个 knob 在页面上有行、data-default 相同、data-min/max
                                 相同、控件类型能表达这个值（bool 不能画成滑块）
```

负例都跑过：

```
sharpEdge 60 -> 61
  FAIL sharpEdge: default "61" differs from the CLI's "60" without a reason in cliDiffers
  FAIL sharpEdge: page default "60", table default "61"
--local-remesh -> --local-remesh-typo
  FAIL localRemesh sends --local-remesh-typo, which the CLI contract does not list
```

`deviation` 是唯一一条 `cliDiffers`：面板默认要显示偏差数字，CLI 保持 opt-in。测试会在"理由还在但值已一致"时也报错——免得借口比差异活得久。

### 13.4 有意保留的行为

- argv 顺序与旧版逐字相同（数字/枚举先、开关后，各按表内顺序）——`TestParamsArgs` 与 fakecli 的集成测试都验证了这一点；
- 整数 knob 仍然截断（旧 `int` 字段的隐式行为，现在在解码处显式做一次）；
- 未知 JSON 键继续忽略（页面可能先于服务端加字段）。

### 13.5 验证与边界

```
go test ./...     internal/job 7.8s、internal/server 4.6s，全绿
go vet ./...      clean
gofmt             params.go / params_test.go 无改动
```

- **页面的控件与布局仍手写**：这轮做的是"值、区间、控件类型"三重一致，不是"页面由 Go 生成"。
- **区间无法从契约机检**：`cli-contract.json` 的 `range` 是散文（`">=1 (clamped)"`），所以 GUI 的区间是它自己的服务端策略，只与页面互校。

---

## 15. A1：`extract()` 的阶段顺序从注释变成可执行约束

### 15.1 问题

`extract()` 是一条 300 行的直线，顺序靠四段注释守着：

- `weldCoincidentVertices()` 必须在封盖之前（走过同一个顶点两次的边界环只能焊，不能盖）；
- `validateRemeshedMesh()` 必须在封盖之前（validate 合并顶点、丢掉因此退化的面——6k 预算上正是它把已经封好的 19 条边重新打开）；
- 封盖块里**不得**再调 `removeIsolatedFaces()`（它会只保留最大岛，20k 上会丢掉一个真 patch）；
- 改过面之后必须先 `rebuildHalfEdges()` 再 `fixHoles()`。

顺序错了**不崩溃**——它交出一个不同的网格。

### 15.2 改法：非递减的阶段声明

```cpp
enum ExtractStage {
    StageExtract, StageFixHoles, StageTopologyCleanup, StageCompact, StageSmooth,
    StageRelax, StageWeldCoincident, StageValidate, StageSeal, StageClampAspect,
    StageLocalRemesh, StageCount
};
bool enterStage(ExtractStage stage);   // 违反顺序 → 记一行日志 + 返回 false
```

规则是**不递减**：一个阶段可以重复（`fixHoles` 确实跑两次），但不能跑到声明在它后面的阶段之后。`extract()` 在每个阶段边界调一次，返回 false 时该岛被拒绝、不产出网格。

四段注释里，**两条变成了可执行约束**（weld 先于 seal、validate 先于 seal——它们现在正是枚举里的先后关系）；另外两条仍是注释，原因写进了文档：

- `removeIsolatedFaces` 不是阶段级规则：该函数在封盖**之后**还会被 `validateRemeshedMesh()` 合法调用（`--local-remesh` 路径），把它做成全局禁令会误伤；
- 「先 rebuild 再 fixHoles」是阶段内的调用点职责，不是阶段之间的次序。

### 15.3 负例证据

把 `validateRemeshedMesh()` 挪到封盖块之后（就是历史上真实发生过的那个 bug），构建并运行：

```
QuadExtractor: stage "validate" ran after "seal"; the passes are ordered because each
one leaves the mesh in a state the next expects, so this island is refused instead of
returning a different mesh
quads 0
```

然后还原、重建，`eqcheck --check` 7/7 完全一致——守卫在正确顺序下是惰性的。

### 15.4 顺带补上的归因（负例暴露出来的）

第一次跑负例时，报告里只有 `target_quads_off (-100%)` 和一条**误导性的** `budget_calibration_stale`（「measured yield 0，偏离 -100%」）——一个空结果被说成「标定过期」。两处修掉：

- `DiagnosticsStats::islandsRefused`：被拒绝的岛计数（在并发汇那段统计，早于 `nullptr == thread.remesher` 的 continue），报告 `islandsRefused` / `islands_refused` 两个键；
- 告警 `island_extraction_refused`：说清「这些岛没有产出网格，输出缺了它们那部分表面」，并把归因指向日志里的阶段名；
- `budget_calibration_stale` 增加 `measuredEfficiency > 0` 条件——没有任何产出时不存在「产出率过期」。

### 15.5 验证

```
eqcheck --check      7/7 一致；基线差异 14 行，全是新增（2 键 × 7 用例），无删除
gates                python 6 pass + 1 known_failure（本地缺 numpy）、binary 4 pass
check_boundaries     77 files, 0 violation
gen_cli_spec --check OK
负例                 阶段跑反 → 日志点名两个阶段 + islandsRefused=1 + island_extraction_refused
```

### 15.6 没解决的部分

守卫管的是**阶段之间**的次序，不管阶段**内部**。例如「改面之后忘了 rebuild」仍在阶段内部，只能靠调用点纪律和等价性用例（7 个用例覆盖 qex/legacy/sym/uvpack/autoselect/cover1，`--local-remesh` 未被覆盖）。要让阶段内部也成契约，得给面数组引入版本号——那是 P1-1 在顶点上做过的事，面数组还没有同等的收口。

---

## 16. B 批：四个「声明与实现不符」的旋钮

### 16.1 B3 是真缺陷，不是记录问题

`--legacy-target-quads` 这一条原来是按"GUI 极性单向"记的。实测之后它比记录严重：

```
勾选 exact-target-quads   → 2118 quads，effective_params.exactTargetQuads=true
不勾（什么都不发）        → 2118 quads，effective_params.exactTargetQuads=true
显式 --legacy-target-quads → 1626 quads，effective_params.exactTargetQuads=false
```

也就是说**界面上取消勾选 "Exact target quads" 什么也不会发生**——CLI 的默认是 true，不发音就是保持 true。和 `deviation` 是同一类事故：正极性 flag 无法用"不发"表达"关闭"。

修法：`knobs` 表加 `offFlag`，值为 false 时发对应的否定 flag；`Args()` 按值选择正/负。契约测试同时要求 `offFlag` 在 CLI 契约里存在且是 Bool。新增 `TestExactTargetQuadsCanBeTurnedOff` 钉住双向。

### 16.2 B1：封顶不再无声

`--cover-attempts 8` 实际最多 4 次（一次 solve 约 1.8 s，多采样只改善面积估计、不改善命中）。封顶保留，但变成可读的：

- 报告新增 `budgetSolve.attemptsRequested` / `attemptsAllowed`（跨岛取最大，因为封顶是整轮属性）；
- 触发时发 `cover_attempts_capped`，说明"多要的次数不会让计数更准"；
- 帮助文本写明"capped at 4"。

实测：`--cover-attempts 8` → `requested=8 allowed=4` + 告警；`--cover-attempts 1` → 无告警。

### 16.3 B2：0 不再被改写成 1

CLI 原来发 `setUvPackRepairAttempts(options.uvPackRepairs > 0 ? ... : 1)`。核心对 `repairAttempts` 取 `max(1, N)`，所以 0 和 1 本来就是同一个意思（第一版布局不动）。改写只让 `effective_params.uvPackRepairs` 回显一个用户没发过的数。

现在原样下发，帮助写明"0 和 1 都表示不修复"。实测 `--uv-pack-repairs 0` → 回显 0、`repairsSpent: 0`，与改前行为一致。

关于"三处默认值"：core 3 / CLI 12 / 文档 12。CLI 总是自己传值，core 的默认对用户不可达——这属于库与产品的分工，不是不一致；记录在此以免再被当成缺陷。

### 16.4 B4：一个环境变量只做一件事

`AR_LEGACY_EXTRACT` 原来同时切提取实现（`quadextractor.cpp:100`）和 cover 的取整精度（`quadparameterizer.cpp:857`，`snapEps` 1e-6↔0.01）。拆成两个：

- `AR_LEGACY_EXTRACT` — 走旧提取路径；
- `AR_LEGACY_SNAP` — cover 取整用 0.01。

实测三种组合产出三个不同 OBJ（默认 / extract / snap），互不牵连。

### 16.5 验证

```
eqcheck --check      7/7 一致；基线差异 24 行，全是新增（budgetSolve 的 4 个键 × 5 个走预算路径的用例），无删除
gates                python 6 pass + 1 known_failure、binary 4 pass
check_boundaries     77 files, 0 violation
gen_cli_spec         OK（help / 契约 / 生成头已重写，smoke_contract 快照同步）
go test ./...        job 7.2s、server 4.3s
```

### 16.6 边界

§5.2 那张表现在全部划掉，但这不等于"没有 knob 会说谎"——它等于"已知的四个都说清楚了"。新增旋钮的守卫是：`cli-spec` 门（表 ↔ parser ↔ help ↔ 契约 ↔ 生成头）+ GUI 的两道交叉断言。**没有**的是"旋钮声明的行为等于它的实现"，那要靠每个旋钮自己的用例，目前只有少数有。



---

## 14. 跨资产产出率的分布（前置调查，`0.955` 仍是 0.955）

用户问「这个重标定值有什么实际意义」。用生成的结构性不同资产量了一遍（`audit/efficiency_spread.py`，可重跑，资产在 `build/efficiency/`）：

| 资产 | 目标 5000 时实得 | 偏离 | 实测产出率 | 运行自己说了什么 |
|---|---|---|---|---|
| sphere（封闭光滑） | 5272 | +5.4% | 1.0471 | `budget_calibration_stale` |
| torus（亏格 1） | 5340 | +6.8% | 1.0471 | `budget_calibration_stale` |
| grid20（开放边界） | 5402 | +8.0% | 1.0763 | `budget_calibration_stale` |
| cyl（开放 + 硬边） | 5428 | +8.6% | 1.0761 | `budget_calibration_stale` |
| terrain（噪声开放） | 5453 | +9.1% | 1.0832 | `budget_calibration_stale` |
| box8（6 个壳） | 5580 | +11.6% | 1.1205 | `target_quads_off` + `budget_calibration_stale` |

```
measured yield: min 1.0471 / median 1.0763 / max 1.1205 (spread 7.0%)
assumed 0.955 is 12.7% below the median
```

### 14.1 这个值的实际含义：它决定「交出去多少个面」

`neededUvArea = target / efficiency`，`predictedQuads = uvArea * efficiency`。所以 `efficiency` 不是诊断量，它是**唯一的换算系数**：假定值低 12%，cover 就多分配 12% 的面积，抽出来就多 12% 的面。

关键是**循环看不见这件事**：它收敛的是 `predicted` 与 target 的差（六个资产都 <1%），所以 `--exact-target-quads` 在一个错误的模型上收敛得很好——实得 5580、predicted 4980、循环认为达标。唯一暴露它的是 `budgetSolve.errorPct` 和 `budget_calibration_stale`。

### 14.2 一个具体的读数

sphere 与 torus 的实测产出率**正好是 1.0471 = 1/0.955**。按定义 `measured = actual/(uvArea*0.955)`，也就是在这两个资产上 **actual 恰好等于 uvArea**——每个 cover 格子产出一个面。也就是说：错的不是「格子→面」的比率，而是那个 0.955 的折扣本身。

开放/硬表面资产落在 1.076–1.12，说明格子数与面数不再是 1:1（边界、壳数、chart 切分都在加面）。这解释了为什么「一个常数」只能近似。

### 14.3 它不影响什么

几何、拓扑、四边形比例、seam、UV 布局——这个系数只决定「要覆盖多大面积」。把 0.955 改成 1.08 不会让任何面变好或变差，只会让**面数**落在你要的位置。

### 14.4 为什么还没改，缺的不是数字

改它需要一个能验证反事实的开关：今天只能由库调用方 `setBudgetCalibration` 设置，CLI 上**没有** `--assume-yield`（P0 时点名的遗留项）。没有它就无法证明「传 1.076 之后同一资产交 5000 而不是 5580」，只能从公式推断。

所以下一步不是「把 0.955 改成 1.08」，而是**先把开关加上**：`--assume-yield` 一行表项（`cli_spec` 已表驱动），然后这张表就能直接给出改前/改后对照。

> 2026-11-27 决定：这一项**不再作为架构债**。`efficiency` 是拟合常数，算法一改就作废，重标定只是追着算法跑；架构该做的（可注入、可测量、可告警）已经做完。这个脚本改为「算法改动前后」的对照工具。要让面数自动落位，方向是每岛自标定（把上一轮实测产出率喂给下一轮），属于算法工作。

### 14.5 边界

这七个资产是**我生成的**（球、环、开放网格、地形、盒、柱、细条），结构性覆盖封闭/开放/硬边/多壳，但不是资产库——真实扫描与 CAD 模型的 chart 形状、边界长度分布都不同。这张表足以说明「0.955 偏低、单个常数有 7% 的天然散布」，**不足以**定新的默认值。









