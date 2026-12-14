# 信息公理复核：信息量 / 自由度 / 静默降级扫查

> 状态：2026-11 快照 / 对应工作树（`b069ba2` + 未提交改动） / 历史记录

> 任务：task-3。证据优先于结论。每条结论后面标 **【实测】**（我跑出来的，含命令或输出）、
> **【读码】**（源码可核对，给 `文件:行`）、**【推断】**（我的判断，无直接证据）。
>
> 基线：**工作树**（= `b069ba2` + 22 个已改文件 +748/−48 + 未跟踪 `tools/batch1_checks.py`，
> 由 `git diff --numstat` 实测）。对照栏另有 `f2caa27`（ARCHITECTURE.md 声称的基线）与
> `HEAD b069ba2`（上次提交）。
> 二进制：`build/cli/dist/autoremesher.exe`，自报 `"describe":"v1.2.0-r6r10-51-gb069ba2-dirty"`、
> `"built":"Nov 27 2026 16:52:42"`；报告里已出现只有工作树才有的 `budgetSolve.qexYield`、
> `diagnostics.qexFallbackIslands`，**确认它包含未提交改动**。【实测】

---

## 0. 结论先行（给 lead 的判决）

1. **『边界异常负担 = 0 处静默降级』——判决：推翻（不成立）。**
   共 8 项（D1–D8）：**3 处结构性静默**（D1 chart 通道整轮清空、D2 参数化失败的岛消失、
   D6 0 面积面 planar 兜底；都是「降级发生、报告全 0/false、无告警、只剩 Debug/Normal 日志」）、
   **3 处输入改写静默**（D3 `--target-quads`、D4 `--auto-candidates`、D7 小岛 target 0→1）、
   **1 处报告失真**（D5 `--feature-deg`）、**1 处库层静默**（D8 NaN→0.955）。见 §3。
   其中 D1 **已端到端实测**。**建议改写成「已定位 8 处：3 结构性 / 3 输入改写 / 1 报告 / 1 库层」，
   不要再写 0。**

2. **§5.1 那 10 个数字，在 `f2caa27` 口径下 7 项成立，在工作树上 6 项偏小。**
   差异不是统计口径，而是**基线漂移**：`m_*` 100→101 是 21 个提交里的真实代码变更
   （`92a2839` 加 `m_remeshedFaceCharts`），Options 67→70 / flag 71→73 是**未提交的 batch-1**。
   详见 §2。

3. **§5.2 五条「说谎的旋钮」在工作树上 5/5 成立**（不再说谎），但「说谎旋钮已清零」的隐含
   结论不成立：`--target-quads` 与 `--auto-candidates` 仍在 CLI 里**静默 clamp**，且没有
   requested/allowed 回写、没有告警。见 §4。

4. **信息量 I 只能给相对量级，不能引用绝对值。** 本仓库**没有**任何成功率/失败率数据；
   p 是我把 N 个独立前置条件按 q 连乘出来的**估计**。q 取 0.95/0.9/0.8 三档时，
   **每条件的信息量差 4.35 倍**（0.074 / 0.152 / 0.322 bit），所以绝对值随假设漂移 4 倍以上，
   只有排序（N 的顺序）是稳的。见 §5。

---

## 1. 基线与口径

### 1.1 三个栏位怎么来的

| 栏位 | 取法 |
|---|---|
| `f2caa27` | `git show f2caa27:<path>` 取文件内容后用同一正则统计 |
| `HEAD b069ba2` | `git show HEAD:<path>` |
| 工作树 | 直接读盘（含未提交改动） |

统计脚本与 `audit/counts.py` **完全同构**：它在工作树上输出
`setters=43, unique m_ members=101 / Options fields=70 / distinct --flag=73`，
我用等价正则复现出同样的 43/101/70/73，因此下面三栏的差**不是口径差**。【实测】

### 1.2 工作树的实际内容（避免与基线混淆）

```
git diff --stat  →  22 files changed, 748 insertions(+), 48 deletions(-)
  最重的四份：quadextractor_holes.cpp +162 / cli_mesh_io.cpp +96 / cli_report.cpp +86 / main.cpp +81
  另有 audit/include_edges.json（+12）与 tools/gen_cli_spec.py（+1）
git status        →  ?? tools/batch1_checks.py, ?? audit/axiom/
```

工作树上 `python tools/gen_cli_spec.py --check` 仍**全绿**，说明 batch-1 把「表 / parser / help /
契约 / 编译产物」四向一致也一起更新了（73 flags、契约 73 条、help 211 行）。【实测】

---

## 2. §5.1「配置自由度」10 个数字逐项复算

| 指标 | 文档 §5.1 | f2caa27 | HEAD b069ba2 | **工作树（应采用的基线）** | 判定 |
|---|---|---|---|---|---|
| `AutoRemesher` setter（`void set*(`) | 43 | 43 | 43 | **43** | ✅ 一致 |
| 唯一 `m_*` 成员 | 100 | 100 | 101 | **101** | ❌ 文档少 1 |
| `Options` 字段 | 67 | 67 | 67 | **70** | ❌ 少 3 |
| `--flag` 字面量（distinct） | 71 | 71 | 71 | **73** | ❌ 少 2 |
| 「布尔」 | 31 | 31（Options bool 字段）/ 34（flag 表 `Kind::Bool` 行） | 31 / 34 | **33 / 35** | ⚠ 口径未声明 |
| `--no-*` 个数 | 7 | 7 | 7 | **7** | ✅ 一致 |
| `getenv` 站点 | 18 | 18 | 18 | **18** | ✅ 站点数一致，见 2.3 |
| `pushedToCore` flag | 54 | 54 | 54 | **55** | ❌ 少 1 |
| `effective_params` 回显键 | 44 | 44 | 44 | **46** | ❌ 少 2 |
| 契约 `flags` 条目 | 71 | 71 | 71 | **73** | ❌ 少 2 |

### 2.1 差异归因：**不是口径，是代码与基线变了**

- **`m_*` 100→101 是真实代码变更**（f2caa27 之后）：`92a2839 feat(param): the packer groups by
  the unwrapper's chart partition…` 加了 `m_remeshedFaceCharts`（`autoremesher.h`）。
  `git log -S m_remeshedFaceCharts -- src/core/pipeline/autoremesher.h` 唯一命中该提交。【实测】
  这条正是 P1-2 的产物——**chart 身份成为一等输入**——文档却没把它的成员计入。
- **Options 67→70 是未提交 batch-1**：新增 `assumeYield`、`assumeYieldSet`、`candidateBudgetGate`
  （`cli_internal.h:129-141` 的 diff 可见）。【实测】
- **flag 71→73 同源**：`--assume-yield`、`--candidate-budget-gate`（`cli_spec.cpp` 表 +2 行），
  契约、help、`cli_usage_generated.h` 同步 +2。【实测】
- `pushedToCore` 54→55、`effective_params` 44→46：`--assume-yield` 既下发也回显，
  `--candidate-budget-gate` 只回显/下发不给几何默认值。【实测：跑 cube，`effective_params` 46 键，
  含 `assumeYield` 与 `candidateBudgetGate`】

> 结论：`counts.py` 与文档**没有口径分歧**；文档是**按 f2caa27 测的，然后 21 个提交 + 一批未提交
> 改动把 4 个数字挪走了**。改写 ARCHITECTURE.md 时应统一到工作树值，并在 §8 写明「数字取自工作树
> `<git diff 的 748/48>`，不是 b069ba2」。

### 2.2 「31 个布尔」是口径陷阱

文档写「31 个布尔；7 个 `--no-*`」。实测两套口径【实测】：

| 口径 | f2caa27 | 工作树 |
|---|---|---|
| `Options` 里 `bool` 字段 | 31 | 33（+`assumeYieldSet`、+`candidateBudgetGate`） |
| flag 表 `Kind::Bool` 行（含 7 个 `--no-*`） | 34 | 35（+`--candidate-budget-gate`） |

文档的 31 只能对上第一套。任何人按「§8 的 `gen_cli_spec.py` 输出」复算会得 34（今天 35），
**当场判文档错**——这是可以被外部审稿人一剑封喉的那种不一致。建议改写时写成
「33 个 bool 字段 / 35 个 Bool 型 flag（含 7 个 `--no-*`）」。

### 2.3 `getenv` 18 站点成立，但「5 个行为开关」我只证到 4 个

18 个 `getenv` 站点在 f2caa27 与工作树上**逐条对齐**（行号平移），10 个不同变量名【实测】：

| 变量 | 站点数 | 我判定的性质 | 证据 |
|---|---|---|---|
| `AR_LEGACY_EXTRACT` | 1 | **行为**（换提取实现） | `quadextractor.cpp:137` |
| `AR_LEGACY_SNAP` | 1 | **行为**（cover 取整 eps 1e-6↔0.01） | `quadparameterizer.cpp:860` |
| `AR_LEGACY_MASKED_SOLVE` | 1 | **行为**（换求解路径） | `constrainedleastsquares.cpp:473` |
| `AR_LEGACY_UV` | 1 | **行为**（跳过 unwrap，回退 UvTransfer） | `autoremesher.cpp:750` |
| `AUTO_REMESH_PROFILE` | 5 | 诊断（只写 `Log::Debug` 计时行） | `constrainedleastsquares.cpp:313-320, 338-346, 540`、`main.cpp:86` |
| `AR_TRACE_EXACT_TARGET` | 4 | 诊断 | `quadparameterizer.cpp:1059,1224,1374,1384` |
| `AR_TOPO_STATS` | 2 | 诊断 | `quadextractor_optimize.cpp:71,506` |
| `AR_TRACE_TOPO` / `AR_DIAG_CHARTS` / `AR_VERIFY_CHARGES` | 1 / 1 / 1 | 诊断 | `quadextractor.cpp:113`、`quadparameterizer.cpp:1075`、`singularitysimplifier.cpp:145` |

**行为开关 = 4 个，不是 5 个**。第 5 个我找不到；若把 `AUTO_REMESH_PROFILE` 算进去，它只改日志
密度（我读了三个站点，均只 `Log::write(Log::Debug, …)`）。这条建议：把「5 个」改成「4 个几何行为
开关 + 6 个诊断开关」，并写明「`AR_LEGACY_*` 一变量一效果」是**工作树才成立**的事实——
f2caa27 上 `AR_LEGACY_EXTRACT` 同时控 `snapEps`（`quadparameterizer.cpp:857`），拆分发生在
f2caa27 之后。

---

## 3. 【关键可证伪点】『0 处静默降级』判决

### 3.1 我用的判据（先声明，免得各说各话）

一条降级算「静默」当且仅当**同时**满足：

- **A 类（输出级）**：交付物少了/差了，**且** `diagnostics` 里没有任何字段计数，**且** 没有任何
  warning 码，**且** 只有 `Log::Debug/Normal` 一行（`--log-level quiet` 下完全消失）；
- **B 类（输入级）**：调用者给的值被改写成别的值，**且** 报告里没有 requested/allowed 对照，
  **且** 无告警；
- **C 类（报告级）**：报告回显的值不是运行实际使用的值（「照报告重放」得到不同的运行）。

§5.1 的原话是「UV 通道丢弃写 `uvVertexChannelIncomplete`…被拒绝的岛写 `islandsRefused`
并发 `island_extraction_refused`」，也就是它自己把标准定成了「计数 + 告警 + 可归因」。
下面按这个标准判。

### 3.2 反例清单

| # | 类 | 降级 | 证据 | 可观测性 |
|---|---|---|---|---|
| **D1** | A | **chart 分区被整轮丢弃** | `autoremesher.cpp:698` `chartsComplete=true`；`:886` 某岛无 chart 分区即置 false；`:898-899` `if (!chartsComplete …) m_remeshedFaceCharts.clear();` —— **无计数、无日志、无 warning**，packer 转而「推断 chart」 | `diagnostics` 8 个字段无一覆盖；实测两次运行 diagnostics **完全相同（全 0/false）**，而 `uvStats.chart_count` 6→8、`seams` 76→50、`pack_attempts` 1→2 |
| **D2** | A | **参数化失败的岛整体消失** | `autoremesher.cpp:548` `if (parameterizeSucceeded) {…}` **没有 else**；`refused` 只在 `extract()` 失败时置位（`:580`）；合并循环 `:972-973` `if (nullptr == thread.remesher) continue;` **不计任何数**；失败原因只有 `Log::Normal`（`parameterizer.cpp:363/384/388/454`） | `DiagnosticsStats`（`autoremesher.h:104-138`）没有 parameterize 字段；`islandsRefused` 注释明写「extract() returned false」。报告里 `islands` 仍是输入岛数 → 读者只看到面数偏少 |
| **D3** | B | `--target-quads 0` → 1 | `cli_args.cpp:242` `std::max(1.0, number)`；preset 通道 `:422` 同样 | 实测：start 行 `"targetQuads":1`，stderr **无相关告警**，退出码 0。help 只写 `">=1 (clamped)"`，run 内无 requested/actual 对照 |
| **D4** | B | `--auto-candidates 99` → 6 | `cli_args.cpp:496` `std::max(2, std::min(6, n))` | 同 D3，全 CLI 只有 3 处 clamp，这里是第 3 处 |
| **D5** | C | `--feature-deg` 的护栏与核心不一致 | CLI 接受 `(0,180)`（`cli_args.cpp:625`），核心再夹到 `[1,179]`（`meshmetrics.cpp:577`）→ `--feature-deg 179.5` 报告回显 179.5，实际用 179 | `effective_params.featureDegrees` 回显用户值 |
| **D6** | A | **0 UV 面积的面改用 planar 投影** | `autoremesher.cpp:787-790`：`!fabs(area)>0` → 用 `planarFaceUvs` 兜底，注释自认「do not tile with the chart」 | 无计数（`uvStats` 只有 `foldedFacesRepaired/Deferred`，语义不同） |
| **D7** | B | 小岛 target 从 0 抬到 1 | `autoremesher.cpp:433-434` | 只体现为 `budget.error` 变大，无告警 |
| **D8** | — | 库层 `clampBudgetEfficiency` 对 NaN/≤0 **静默返回 0.955** | `budgetcalibration.h:128-134` | CLI 侧已被 `--assume-yield` 拒绝（见 §4.1），但库入口仍静默；嵌入方无法得知 |

#### D1 的实证（这条最硬）

`AR_LEGACY_UV=1` 让 unwrap 整段跳过 → `islandCharts` 为空 → `chartsComplete=false` →
`m_remeshedFaceCharts.clear()` → packer 推断。两次同参数运行（`--target-quads 200`）对比【实测】：

| 字段 | 正常 | `AR_LEGACY_UV=1` |
|---|---|---|
| `uvStats.chart_count` / `packed_charts` | 6 / 6 | **8 / 8** |
| `uvStats.islands` | 6 | **12** |
| `uvStats.seams` | 76 | **50** |
| `uvStats.pack_attempts` | 1 | **2** |
| `diagnostics` 全部 8 项 | 0/false | **0/false（逐字节相同）** |
| `suggestions` | 1 条（内容相同） | 同 |
| 顶层键集合 | 37 | 37（无新增） |

**注意这里的分量**：`AR_LEGACY_UV` 是「opt-in 的调试口」，所以「用这个开关的人自认降级」可以接受；
但**同一段清除代码**在非 opt-in 路径上同样走到——只要某个岛的 `unwrapAppearanceUvs` 返回 false 或
`islandFaceUvs/islandCharts` 尺寸不齐（`autoremesher.cpp:752-763`），整轮（不是该岛）的
chart 分区就被清掉，而报告一个字都不说。**这就是 §5.1「跨模块隐式同步：chart 定义 3→1」那条声称
已闭合的反面**：代码结构确实只剩一份定义，但「回退发生了」这件事没有出报告。

#### D2 的实证边界（我诚实标注的部分）

我**没有**在现成资产上真正触发 `parameterize()` 返回 false（需要病态岛：拓扑拒绝非三角面、
frame field 求解失败、cover 求解失败）。证据是**读码 + 报告字段缺席**：`DiagnosticsStats` 在
**真实运行的报告**里就是那 8 项（`cube` 报告实测：`vertexUvsDropped/materialFacesDropped/
uvPackSkipped/uvVertexChannelIncomplete/uvFaceChannelIncomplete/islandsRefused/
uvPackSkipReason/qexFallbackIslands/qexCoverageMin`），**没有任何一项能表达「某岛参数化失败」**。
这与 D1 不同：D1 我拿到了端到端实证，D2 是「字段缺失 + 控制流读码」。

### 3.3 已经真正收口的（避免把话说过头）

这些我核过，**确实**从「静默」变成了「计数 + 告警 + 可归因」，写在这里供 lead 平衡叙述：

| 机制 | 证据 |
|---|---|
| UV 两个输出通道丢弃 → `uvVertexChannelIncomplete` / `uvFaceChannelIncomplete` + 2 条 warning | `autoremesher.cpp:901-912`；`cli_report.cpp:722-760` |
| `extract()` 被拒的岛 → `islandsRefused` + `island_extraction_refused` | `autoremesher.cpp:966-971`；`cli_report.cpp:735-742` |
| 孔洞填/留/封 → `holes` 四个计数 + `holes_left_open` | `quadextractor_holes.cpp:206-266`；`cli_report.cpp:1081-1095` |
| **新增**（工作树）开放边界与裂缝分开 → `openBoundaryLoopsSkipped` + 独立告警 | `quadextractor_holes.cpp:214,247-252`；`cli_report.cpp:1085-1089`；实测 cube 报告有 `holes.open_boundary_skipped` |
| **新增**（工作树）QEx 回退 → `qexFallbackIslands` / `qexCoverageMin` | `autoremesher.cpp:988-989`；实测报告有该键 |
| pack 前置失败 → `uvPackSkipped` + `uvPackSkipReason` + `uv_pack_skipped` | `autoremesher.cpp:952-955`；`cli_report.cpp:731` |
| 材质通道丢失 → `materialFacesDropped` + `material_boundaries_dropped` | `cli_report.cpp:768` |
| 输入丢角/丢面 → 2 条 warning | `main.cpp:126,134` |
| `--cover-attempts` 被封顶 → requested/allowed + `cover_attempts_capped` | 见 §4.1（实测复现） |
| `extract()` 单次性 → 显式拒绝（false + 日志），不再是「安静地少面」 | `quadextractor.h:285-291` |

### 3.4 判决

> **『0 处静默降级』不成立。** 按 §5.1 自己的标准（计数 + 告警 + 可归因），当前工作树至少还有
> **2 处结构性静默（D1 chart 通道、D2 参数化失败）**，另有 **3 处输入改写静默（D3/D4/D7）** 与
> **1 处报告失真（D5）**。其中 D1 **已被端到端实测**（同一二进制、同参数、diagnostics 逐字节相同
> 而 UV 布局显著不同）。
>
> 另有一条**文档内部矛盾**需要 lead 一并处理：`ARCHITECTURE.md:36` 的汇总表写「静默降级 9 → **1** 处」，
> 而 `§5.1`（:263）与 `§5.3`（:282）写「**0** 处」。文档自己就没对齐。

建议的改写口径（可直接抄）：

> 降级的处理分三档：**已计数 + 告警**（uv 通道、被拒岛、孔洞、pack、材质、输入丢面、QEx 回退、
> 开放边界）、**已拒绝**（`--assume-yield`、`--uv-margin`、`--uv-overlap-target`、`--feature-deg`）、
> **仍是静默**（chart 分区整轮清空、参数化失败的岛、`--target-quads`/`--auto-candidates` 的 clamp）。
> 前两档 13 条，第三档 7 条（4 个主项 + D6/D7/D8 三个小口）。

---

## 4. §5.2「仍然说谎的旋钮」逐条复核（工作树）

### 4.1 `--cover-attempts N` —— 成立（且我实测到告警）

- 封顶仍在核心：`quadparameterizer.cpp:1176` `maximumCoverAttempts = tightenTarget ?
  std::min(4, std::max(1, requested)) : 1;` → **注意 `tightenTarget=false` 时一律 1 次**，
  这也是一个「声明 N 实得 1」的分支，好在 requested/allowed 会回写。
- 实测：`--target-quads 200 --cover-attempts 12` 输出
  `{"type":"warning","code":"cover_attempts_capped","value":4,"message":"--cover-attempts asked for
  12 cover solve(s) and the loop spent at most 4…"}`，并``budgetSolve.attemptsRequested=12,
  attemptsAllowed=4``。【实测】
- 一个语义粗糙点（不构成说谎）：`attemptsAllowed` 跨岛取 **max**（`autoremesher.cpp:1020-1023`），
  所以它是「本轮允许的上限」而非「每个岛真的花了 4 次」。

### 4.2 `--uv-pack-repairs N` —— 成立

- CLI 直传，无 0→1 改写：`main.cpp:249` `target->setUvPackRepairAttempts(options.uvPackRepairs);`
- 核心把 0 和 1 读成同一件事：`uvcharts_pack.cpp:306` `maximumAttempts = (maxChartFaces > 0) ? 1 :
  std::max(1, repairAttempts);`
- 默认值分工与文档一致：CLI `12`（`cli_internal.h:163`）、库 `3`（`uvcharts.h:403`）。
- 报告回显 `uvPackRepairs` 与 `repairsSpent`（实测 cube：`"repairsSpent":0`）。

### 4.3 `--legacy-target-quads` 的 `offFlag` —— 成立

- `gui/internal/job/params.go:48-53,74` 定义 `offFlag`，`:254-255` 在值为 false 时追加该 flag；
- 双向看守：`params_test.go:87-92` 断言 off-flag 必须在 CLI 契约里且 `Kind==Bool`；
  `:225` 断言取消勾选时 argv 里出现 `--legacy-target-quads`。【读码】

### 4.4 `AR_LEGACY_EXTRACT` 与 `AR_LEGACY_SNAP` 拆分 —— 成立（f2caa27 上不成立！）

- 工作树：`quadparameterizer.cpp:860` 用 `AR_LEGACY_SNAP`（snapEps），
  `quadextractor.cpp:137` 用 `AR_LEGACY_EXTRACT`（提取实现）——一变量一效果。
- **f2caa27 上两者是同一个变量**：`git show f2caa27:src/core/cover/quadparameterizer.cpp:857`
  → `const double snapEps = (nullptr != getenv("AR_LEGACY_EXTRACT")) ? 0.01 : 1e-6;`。
  也就是说 §5.2 这条描述的是 **HEAD 之后**的状态，而文档头部声称数字/行号取自 f2caa27 —— 属于
  「文档与自称基线不一致」，不是内容错误。
- 实测「三种组合三个不同 OBJ」：我跑 4 个组合（none / EXTRACT / SNAP / BOTH）得 **4 个不同 MD5**，
  但四者面数**都是 228**。所以「不同 OBJ」成立、差异可测，但差异不在面数上；文档的措辞
  （「三种组合实测三个不同 OBJ」）方向正确、精度不足，建议补一句「面数相同，差异在顶点/UV 上」。

### 4.5 `--no-*` 系列 —— 成立

- 单一默认表：`buildExtractionOptions()`（`autoremesher.cpp:96-121`）把 `m_*` **全量复制**，
  注释明写「a false here means "off" on both sides instead of "leave the other side alone"」；
  `QuadExtractor` 只存一份 `ExtractionOptions m_options`（`quadextractor.h:333`），
  通过 `setExtractionOptions`（`:169`）注入。没有第二份默认值可翻。【读码】
- 一处需要 lead 知道的口径：`--no-uv-pack` 与 `--uv-pack` 在
  `EFFECTIVE_ALIAS`（`tools/gen_cli_spec.py:399-400`）里都落到 `uvPackItems` 键，
  报告里**没有** `uvPacking` 布尔；`exactTargetQuads` 则另有独立键
  （`EFFECTIVE_ALIAS`:409 → `exactTargetQuads`）。两种写法并存，复述运行时要靠 alias 表才看得懂。

### 4.6 §5.2 的整体判决

五条**全部成立**（在工作树上）。但 §5.2 只审了「已经被点名的旋钮」，
**没有审一遍全表**；补审结果是：`--target-quads`（D3）与 `--auto-candidates`（D4）
仍在 CLI 里静默 clamp，`--feature-deg`（D5）的护栏区间比核心宽。所以「旋钮都不再说谎」不能写。

---

## 5. 信息公理量化

### 5.1 方法（先说道具的成色）

- **不是成功率。** 本仓库没有失败率/成功率数据；`bench/` 不看成功率，`tools/retest_matrix.py`
  需要仓库外资产，CI 里的 7 个门是**自检**而非**成功率**。任何「本仓库 p=0.83」的说法都是编的。
- 我用的是 §8.1 规则 5 的**代理量**：把每个 FR 仍然**隐式**（没被告知就会违反）的独立前置条件
  数 N 数出来，令 `p = q^N`，`I = log2(1/p) = N · log2(1/q)`。
- **只数隐式的**：已经被「计数 + 告警」或「显式拒绝」覆盖的条件记 0（失败会被告知，就不再消耗
  信息量）。这是 Suh 的原意，也让 §3 的结论与本节直接挂钩。
- q 是对「单个条件在无人告知时能自动成立」的主观先验，**必须给敏感度**（见 5.3）。

### 5.2 逐 FR 的清点与 I

| FR | N | 我数进去的隐式条件（每条后面的括号是证据/判据） | I@0.95 | I@0.9 | I@0.8 |
|---|---|---|---|---|---|
| FR1 输入与度量 | 3 | 单位猜测只是猜（`unit_guess`，不参与几何）；重复/悬浮顶点的去重口径；非流形输入的**可修复上界**未声明 | 0.22 | 0.46 | 0.97 |
| FR2 目标密度 | 5 | 0.955 与实测 1.047 不符（可观测不自动纠正）；5% 容差是硬编码承诺；attempts 上限 4；岛份额 0→1 抬升（D7）；qex 产出率随形状分布 1.047–1.120 | 0.37 | 0.76 | 1.61 |
| FR3 特征与边界 | 4 | crease 阈值 1..179 与 CLI (0,180) 不一致（D5）；6 处角度单位靠调用者对齐；材质边界在拓扑重写后可能丢（有计数，但仍需调用者读）；crease 覆盖率两向定义（`sourceToOutput` vs `outputToSource`） | 0.30 | 0.61 | 1.29 |
| FR4 引导场 | 4 | 三份 kNN 映射要求 `voxelSize>0`；density map 尺寸须等于输入顶点数；`skinning.valid()` 前置；guidance 只在 active 时生效 | 0.30 | 0.61 | 1.29 |
| FR5 提取与拓扑 | 4 | 参数化必须成功（失败静默，D2）；`takeTriangleUvs()` 必须非空；半边修复的上界；aspect clamp 是尽力（有计数） | 0.30 | 0.61 | 1.29 |
| FR6 多壳体与孔洞 | 5 | `sealClosedInputHoles` 的三重条件（boundaryEdges/loops/components）；孔洞长度阈值的单位归一依赖 `voxelSize>0`（否则 `holeEdgeScale()` 静默返回 1.0，`quadextractor_finalize.cpp:587-604`）；patch 的 gap 容差；开放边界保护阈值 0.75×meanEdge；**没有**「这次封了几个洞」的承诺 | 0.37 | 0.76 | 1.61 |
| FR7 UV 与可烘焙 | 6 | unwrap 成功（失败回退 UvTransfer，不报）；**chart 分区完整性（失败整轮丢弃，不报，D1）**；repair 预算；1% 重叠目标 vs 800/1k seam 预算的冲突由 pack 内部选优；UV 通道完整性（有标志）；0 面积面 planar 兜底（D6） | 0.44 | 0.91 | 1.93 |
| FR8 对称 | 4 | 平面估计阈值 `matchPct>=80`（新）；tolerance 语义（负/NaN → 0）；镜像是否搬运材质/组；`keepPositive` 的裁剪会改面数 | 0.30 | 0.61 | 1.29 |
| FR9 可观测 | 4 | 报告键形状手写（实测 399 条键路径）；camel+snake 双拼写副本须一致；阶段计时并发累加口径；warnings 只走协议/stderr，**不在 report 文件里** | 0.30 | 0.61 | 1.29 |
| FR10 参数契约 | 4 | 四向一致有门（记 0）；11 个 `plannedFlags` 未实现；`EFFECTIVE_ALIAS` 手工维护；knob 默认值三处（表 `defaultValue` / `Options` 初始值 / core 成员默认）；clamp 与报告脱节（D3/D4） | 0.30 | 0.61 | 1.29 |
| **合计** | **43** | — | **3.18** | **6.54** | **13.84** |

排序（三档一致）：**FR7 (6) > FR2 = FR6 (5) > FR3 = FR4 = FR5 = FR8 = FR9 = FR10 (4) > FR1 (3)**。

换算成「一次运行从头走到尾、没人告诉它这 43 条」时的**接口成功概率估计**：
`0.95^43 ≈ 0.11`、`0.9^43 ≈ 0.011`、`0.8^43 ≈ 6.9e-5`。
**再次强调：这不是本仓库的实测成功率**，它只是「43 条隐式条件全需自动成立」这句话的算术后果；
真正该读的是**排序**与**N 的差分**。

### 5.3 敏感度（0.95 / 0.9 / 0.8 三档）

| 量 | q=0.95 | q=0.90 | q=0.80 |
|---|---|---|---|
| 每条件 bit（`log2(1/q)`） | 0.0740 | 0.1520 | 0.3219 |
| 合计 I（N=43） | 3.18 | 6.54 | 13.84 |
| 一个 N 判错的代价 | ±0.074 | ±0.152 | ±0.322 |
| 与我结论的比值 | 1× | 2.05× | 4.35× |

怎么用这张表：

- **排序可信**：N=6 与 N=4 之间至少差 2 个条件，任何一档都拉开（0.15 / 0.30 / 0.64 bit）。
- **绝对值和「评级」不可信**：同一份代码在 q=0.8 下的 I 比 q=0.95 大 4.35 倍。若 lead 想在文档里写
  「I ≈ x bit」，必须先声明 q —— 而 q 无法从仓库测得，所以**我建议文档只写 N 与排序，不写 I 的绝对值**。
- **N=4 的那 6 个 FR 之间不要排先后**：它们相差 0，且单条件不确定性就吃掉 1 个条件的量级。

### 5.4 如果 D1/D2/D3 被收口，I 会降多少（可执行的前后对照）

| 动作 | Δ-N | ΔI@0.95 | ΔI@0.9 | ΔI@0.8 |
|---|---|---|---|---|
| D1：给「chart 分区被推断」一个计数 + 告警 | FR7 −1 | −0.074 | −0.152 | −0.322 |
| D2：给「参数化失败的岛」一个计数 + 告警 | FR5 −1 | −0.074 | −0.152 | −0.322 |
| D3/D4：给两个 clamp 加 requested/actual + 告警 | FR10 −1 | −0.074 | −0.152 | −0.322 |
| 三项全做 | 43 → 40 | 3.18 → 2.96 | 6.54 → 6.08 | 13.84 → 12.88 |

**读法**：收口这三处，I 只降约 7%（0.22 bit @0.95）。这不是说它不值得做——**它把「0 处静默」
这句话从假变成真**，价值在可证伪性而不在 bit 数。别用 I 的绝对值去向人证明改进。

### 5.5 方法局限（必须随结论一起引用）

1. **N 是我判的**，不是机器数的。判据写在 5.2 的第三列，可被逐条反驳——请按列反驳，别按结论反驳。
2. **条件不独立**（例如 FR5 的参数化失败与 FR7 的 unwrap 失败同源），连乘会**高估** I。
3. **q 不可测**：仓库没有失败率数据；三档只为展示敏感度，不代表我相信其中任何一档。
4. **I 不能跨项目比较**：不同仓库的「条件」粒度不同。
5. 我**没有**把「审计时」的 9 处静默折算成 I 的下降量——那批计数的口径无法复现（`audit\
   architecture-audit-v1.md` 与 P0/P1 的状态文档互相引用但口径不同），强行做 ΔI 会是编数。

---

## 6. 与 ARCHITECTURE.md 的矛盾汇总（按可否证伪排序）

| # | 文档位置 | 文档说 | 实测/读码 | 性质 |
|---|---|---|---|---|
| 1 | §5.1 :263、§5.3 :282 | 静默降级「**0 处**」 | 至少 D1/D2 两处结构性静默（D1 端到端实证） | **结论错误（最重要的可证伪点）** |
| 2 | §0.2 :36 | 静默降级「9 → **1** 处」 | 与同文 §5.1/§5.3 的「0 处」互相矛盾 | 内部不一致 |
| 3 | §5.1 :260 | 43 setter / **100** `m_*` | 工作树 101（HEAD 已 101，`92a2839` 加 `m_remeshedFaceCharts`） | 数字失效（基线漂移） |
| 4 | §2.3 :149、§5.1 :260 | **67** Options 字段 / **71** flag | 工作树 70 / 73（未提交 batch-1） | 数字失效（基线漂移） |
| 5 | §5.1 :260 | **31 个布尔** | 口径未声明：bool 字段 31→**33**，`Kind::Bool` flag 34→**35** | 口径缺陷 + 数字失效 |
| 6 | §5.1 :260 | **5 个** getenv 行为开关 | 我只证到 4 个（`AR_LEGACY_{EXTRACT,SNAP,MASKED_SOLVE,UV}`） | 计数可疑 |
| 7 | §0.2 :39、§5.1 :261 | 44 键覆盖 **54** pushedToCore | 工作树 46 覆盖 55 | 数字失效 |
| 8 | §5.2 :272 | `AR_LEGACY_EXTRACT` 已拆分 | 工作树成立；**f2caa27 上不成立**（同一变量控 snapEps） | 与自称基线不一致 |
| 9 | §5.3 :282 | 降级「9 处静默 → 0」 | 见 #1/#2 | 内部不一致 |
| 10 | §4.2 :228 | 报告「291 个键」 | 实测 cube 报告 **399 条键路径**（含 camel+snake 双发） | 口径/数字未更新 |

（#10 属于别的 task 的领域，我只作旁证列出。）

---

## 7. 我没验证到的（明确边界）

1. **D2 没有端到端触发**：没有构造出 `parameterize()` 返回 false 的病态岛（拓扑拒绝 / frame field
   求解失败 / cover 求解失败）。结论靠「报告字段缺席 + 控制流读码」，强度低于 D1。
2. **D1 的非 opt-in 路径未触发**：我用 `AR_LEGACY_UV=1` 走到同一段清除代码；
   「`unwrapAppearanceUvs` 自己返回 false」那条路我没有造出实例（需要特定岛形状）。
3. **没有跑完整门禁**（只跑了 `gen_cli_spec.py --check`）。`smoke_cli` / `eqcheck` / `gates`
   / `go test` 未跑：它们不改我的结论，但「HEAD 全绿」这句话我**没有**独立确认。
4. **没有重新编译**（按约束）。因此 `build/cli/dist/autoremesher.exe` 与工作树源码严格一致这件事，
   我只能用「`describe` 里的 `-dirty` + 报告里出现 batch-1 独有字段（`budgetSolve.qexYield`、
   `diagnostics.qexFallbackIslands`）+ 时间戳晚于改动」三条旁证支持，**没有逐字节对账**。
5. **并行点 14 / mutex 2 / atomic 9 未逐点核**：我只数到 `std::mutex` 3 个（2 个在
   `AutoRemesher`、1 个在 `logging.h` 的队列里）与 `std::atomic` 对象 9 个，**与文档的 2/9 相容**
   （若「2 mutex」指 AutoRemesher 自己的两个），但「14 个并行点」我没有定义可复现的口径，不敢背书。
6. **GUI 侧的开箱验证没做**：`offFlag` 只做了读码 + 承认它自带测试，没有跑 `go test`。
7. **q 的取值没有任何仓库内依据**：见 5.5。
8. **`--assume-yield` 的“越界拒绝”我只验了 CLI**（`1.5` → stderr + exit 1）；
   库层的 `clampBudgetEfficiency` 仍会静默把 NaN 变成 0.955（D8），这条**没有**在嵌入方验证。

---

## 8. 复现

```powershell
# 1) 计数：三栏对照（本报告 §2 的数字）
python audit/counts.py                        # 工作树：43 / 101 / 70 / 73（与文档 43/100/67/71 的差都来自基线）
git show f2caa27:src/core/pipeline/autoremesher.h | Select-String "m_[A-Za-z]"
git log -S m_remeshedFaceCharts --oneline -- src/core/pipeline/autoremesher.h   # → 92a2839

# 2) 契约口径（§2 / §4）
python tools/gen_cli_spec.py --check          # 73 flags, Bool=35, pushedToCore 55/73, effective_params 55 / 46

# 3) 静默降级：D3/D4/D5（§3.2）
& build/cli/dist/autoremesher.exe --input cube.obj --output o.obj --target-quads 0 --auto-candidates 99
#   → start 行 "targetQuads":1，stderr 无相关告警，exit 0
& build/cli/dist/autoremesher.exe --input cube.obj --output o.obj --assume-yield 1.5
#   → "--assume-yield 1.5 is out of range …" + exit 1（对照：这是新策略，没推广到 target-quads）

# 4) 静默降级：D1（chart 通道）
$env:AR_LEGACY_UV="1"; & build/cli/dist/autoremesher.exe --input cube.obj --target-quads 200 --json --report r1.json
Remove-Item Env:AR_LEGACY_UV
& build/cli/dist/autoremesher.exe --input cube.obj --target-quads 200 --json --report r0.json
#   对比 r0/r1：uvStats.chart_count 6 vs 8、seams 76 vs 50、diagnostics 逐字节相同

# 5) §4.1 封顶告警
& build/cli/dist/autoremesher.exe --input cube.obj --target-quads 200 --cover-attempts 12 --json
#   → warning cover_attempts_capped value=4；budgetSolve.attemptsRequested=12 / attemptsAllowed=4

# 6) §4.4 两个 legacy 变量各自生效
foreach ($c in "EXTRACT","SNAP","BOTH") { $env:AR_LEGACY_EXTRACT=$null; $env:AR_LEGACY_SNAP=$null; … }
#   → 4 组合 4 个不同 MD5，面数均为 228
```

（cube.obj 是我放在 `%TEMP%` 的 12 面合成夹具；未写仓库任何文件。）
