# 01 依赖域重测：include 图 / 分层 / 文件级耦合环

> 状态：2026-11 快照 / 对应工作树（`b069ba2` + 未提交改动） / 历史记录

> **基线声明（按 lead 2026-11-28 更正）**：本次重审的基线是**工作树** = `b069ba2` + 22 个已修改的受跟踪文件 + 1 个未跟踪文件 `tools/batch1_checks.py`，`git diff --stat` = **748 插入 / 48 删除**。
> 更正一处：不是「21 个已修改文件」，`git diff --stat` 列出 **22** 个（audit 1 + docs 3 + src/cli 7 + src/core 10 + tools 1）。
>
> 本报告所有数字均为**工作树**实测。**依赖域对这批未提交改动不敏感**，见 §2.4：改动文件里新增的 include 行只有 4 条标准头，项目内 include 边一条没变，因此「工作树」与「HEAD」在本域给出**同一张图**（这是本域唯一可以跨基线直接引用的结论）。

---

## 1. 判定摘要

| 判据 | ARCHITECTURE.md 现文 | 工作树实测 | 结论 |
|---|---|---|---|
| 模块依赖是否严格 DAG | 解耦（严格 DAG） | **成立**：9 个模块 SCC 全为单点，向上 include 0 条 | **评级仍成立**（依据见 §7） |
| 文件级是否有环 | 未测（文档只到模块级） | **无环**：77 结点 Tarjan → 77 个单点 SCC；互引 0 对；三元环 0 个；自环 0 个 | 新增证据，支持评级 |
| 文件数 | **76** | **77**（core 69 + cli 8） | **数字错**（差 1，见 §6） |
| 去重文件边 | **188** | **190** | **数字错**（差 2，见 §6） |
| 非 base 模块边 | 17 | **17** | 对 |
| CLI 直连 core 头 | 文档只到模块级（「cli → base, geom, param, pipeline」） | 模块级对；**文件级是 8 个具体头、36 条 include 行** | 结论对，粒度不足 |
| R8 最紧的文件 | `cover/quadparameterizer.cpp` 1414/1500（§7.1） | `pipeline/autoremesher.cpp` **1499/1500** | **数字与排序都错，且只剩 1 行余量** |

---

## 2. 可复跑命令与逐项数字

### 2.1 复跑（注意 `audit/include_graph.py` 会写受跟踪文件）

`audit/include_graph.py:96` 无条件 `json.dump(...)` 到 `audit/include_edges.json`，即**跑一次就改写受跟踪产物**。本次没有原地跑，而是复制到 `build/audit-tmp/` 并把第 96 行的输出路径改指 `build/audit-tmp/include_edges_head.json`：

```powershell
New-Item -ItemType Directory -Force build\audit-tmp | Out-Null
Copy-Item audit\include_graph.py build\audit-tmp\include_graph_head.py -Force
# 只改第 96 行的输出路径：audit/include_edges.json -> build/audit-tmp/include_edges_head.json
python build\audit-tmp\include_graph_head.py
python tools\check_boundaries.py .          # 只读，无副作用
```

我另写的探针脚本都在 `build/audit-tmp/`（未跟踪目录）：`file_scc.py`（文件级 Tarjan）、`mod_scc.py`（模块级 SCC + 可达性）、`linecounts.py`（行数 vs HEAD）、`r4_probe.py`（直接 import `check_boundaries` 取实测棘轮值）、`cmp_edges.py`（入库产物 vs 新跑结果）、`probe_layout.py`（include 形式普查）。

### 2.2 模块级（`include_graph.py` + `check_boundaries.py`）

```
checked 77 files, 0 violation(s)          # check_boundaries.py
total distinct file edges: 190            # include_graph.py
upward edges (R2 violations): 0
total directed module edges (incl. base): 25   # = 8 条进 base + 17 条非 base
edges between non-base modules: 17
```

本次相对入库产物新增的只有两条边，且都是**向下**：

```
src/core/extract/quadextractor.h    -> extractionoptions.h  (extract -> extract)
src/core/pipeline/autoremesher.h    -> extractionoptions.h  (pipeline -> extract)
```

模块边集合（9 行）与 ARCHITECTURE.md §1.2 **逐条一致**（只是集合序不同），17 条非 base 边也逐条对得上。**§1.2 的图不用改，只有 §0.2 的 188 要改 190。**

### 2.3 文件级

| 量 | 值 |
|---|---|
| 结点（项目内文件） | 77 = core 69（34 `.cpp` + 35 `.h`）+ cli 8（5 `.cpp` + 3 `.h`） |
| 项目内 include 边 | 190（与 `include_graph.py` 独立实现互相校验，数字一致） |
| 跨模块文件边 | 120，其中**向上 0** |
| 模块自环（文件 include 自己模块的头） | 存在于统计口径之外，`include_graph.py` 的模块对统计已排除 |

跨模块文件边按 (from→to) 全表：

```
extract->base 19   cli->base 15   pipeline->base 12   cli->pipeline 11
param->base 10     geom->base 6   cli->geom 5         cli->param 5
pipeline->param 5  cover->base 4  pipeline->geom 4    field->base 3
field->geom 3      param->field 3 cover->numeric 2    extract->geom 2
param->cover 2     pipeline->extract 2  cover->geom 1  field->numeric 1
numeric->base 1    param->geom 1  param->numeric 1  pipeline->cover 1
pipeline->field 1
```

`base` 吸了 8 个模块共 70 条边（19+15+12+10+6+4+3+1）——它是类型/日志层，符合文档「其余指向 geom 与 base」的叙述，但 70 这个绝对量文档里没有。

### 2.4 依赖域对未提交改动不敏感（关键校验）

`git diff -U0 -- src` 里所有增删的 include 行只有 4 条：

```
+#include <utility>   +#include <sstream>   +#include <string>   +#include <cstdint>
```

全是标准头，**没有一条项目内 include**。所以在依赖域内：`HEAD` 与工作树给出同一张 190 边图。批一次的四个特性（BudgetSummary 新字段、开放边界、对称面估计、OBJ group）改变的是**接口形状与行数**，不是 include 拓扑。这对 lead 有用：依赖域的结论只需写一次。

---

## 3. 文件级强连通分量（SCC）与准环

方法：把 77 个项目文件当结点，把 `AutoRemesher/X` 转发头穿透到真实目标、把 `core/<mod>/<f>` 直接映射，然后跑 Tarjan（`build/audit-tmp/file_scc.py`）。

```
== SCC: total 77, size>1: 0, self-loops: 0 ==
  mutual include pairs: 0 []
  3-cycles: 0 []
```

结论：**文件级是严格 DAG**，不只是模块级。三条独立判据（Tarjan 多元素分量、A↔B 互引对、三元环）都为零，说明不是单一算法漏判。

**为什么这是可证的、而不是碰巧**：任何跨模块的文件级环 A→B→…→A 必然包含至少一条**向上**边（沿环走一圈层序不可能单调不增且回到起点）。向上边实测 0，所以跨模块环为空。模块内环则由 Tarjan 直接排除。

**准环（quasi-cycle）检查**：模块图上对每条边 A→B 做可达性，看是否存在 B→*A 的路径：

```
module-graph SCCs: [['base'],['geom'],['numeric'],['field'],['cover'],['param'],['extract'],['pipeline'],['cli']]
module edges that close a cycle: []
```

`cli` 也不在环上：CLI 的出边是 `base/geom/param/pipeline`，而这四个模块都没有任何指向 `cli` 的边（全 `src/core` 搜 `cli_internal|src/cli|cli_` = **0 命中**）。

---

## 4. 头文件反向依赖检查（文档完全没有这一层）

任务点名的那类反例是：「某 `.cpp` 依赖的头的**实现**又回头 include 该 `.cpp` 所在模块的头」。逐条检查如下，四类都为空或已定性：

| 检查 | 方法 | 结果 |
|---|---|---|
| 1. 环回来（头 → 实现 → 原模块头） | 需要一条「目标模块 → 原模块」的 include，等价于模块向上边 | **0 条**（§2.2） |
| 2. 头文件互相 include（H1→H2→H1） | 文件级 SCC + 互引对 | **0**（§3） |
| 3. 头 include 某个 `.cpp` | 全树搜 `#include "*.cpp"` | **0 命中**，所以 `.cpp` 不可能进任何环 |
| 4. `src/core` → `src/cli` | 同上 | **0**；即使出现也会被 R3 判违规（`check_boundaries.py:157-170` 的放开只对 `src/cli/` 自身生效） |

**但「反向依赖」换一个面孔是存在的：共享头不在文档记录范围内。** 被 **≥2 个模块** include 的头有 **27 个**（文档 §1.4 只列了 4 个 `*_internal.h`）：

| 头 | 模块数 | 谁 include |
|---|---|---|
| `base/vector3.h` | 8 | base, cli, cover, extract, field, geom, param, pipeline |
| `base/logging.h` | 7 | cli, cover, extract, field, numeric, param, pipeline |
| `base/vector2.h` | 7 | base, cli, cover, extract, geom, param, pipeline |
| `geom/surfacemesh.h` | **5** | cover, extract, field, geom, param |
| `numeric/constrainedleastsquares.h` | 4 | cover, field, numeric, param |
| `base/progress.h` | 4 | cover, extract, param, pipeline |
| `cover/budgetcalibration.h` | 3 | cover, **param**, **pipeline** |
| `extract/extractionoptions.h` | **2** | **extract, pipeline**（工作树新入榜） |
| `pipeline/autoremesher.h`、`candidateselector.h`、`meshsymmetry.h` | 各 2 | pipeline, **cli** |

剩下 16 个（各 2–3 个模块，未在上表列出者）：`base/double.h`、`base/positionkey.h`、`cover/quadparameterizer.h`、`field/framefield.h`、`field/singularitysimplifier.h`、`geom/deviation.h`、`geom/topologystats.h`、`numeric/mixedintegerleastsquares.h`、`param/parameterizer.h`、`param/uvtransfer.h`、`param/uvunwrap.h`、`geom/meshmetrics.h`（3）、`geom/meshseparator.h`（3）、`field/motionguidance.h`（3）、`param/uvcharts.h`（3）。完整清单见 `build/audit-tmp/filegraph.json` 的 `shared` 键。

这 27 个里 3 个承载值对象契约：`budgetcalibration.h`（`BudgetCalibration`+`BudgetSummary`）、`autoremesher.h`（`DiagnosticsStats`，同时是 DP11 的载体）、`extractionoptions.h`（`ExtractionOptions`，批一的第 4 个值对象；§1.3 只列了前两个 + `FlagSpec`，而 `FlagSpec` 所在的 `cli_spec.h` 只在 cli 内部被 include，不在本表）。**值对象契约在依赖图上的位置，文档一个都没写**。特别地：

- `extractionoptions.h` 被 **extract 的类头** `quadextractor.h:27` 和 **pipeline 的公开头** `autoremesher.h:32` 同时 include → 它是一个**跨模块扇入为 2 的中枢头**，物理位置在 `extract`（低层），所以向下、合法，但它现在是 extract 与 pipeline 之间的**隐式接口**（pipeline 的公开头把 extract 的值对象暴露出去）。这条边由 `456a2dc` 引入（`git log -S "core/extract/extractionoptions.h" -- src/core/pipeline/autoremesher.h` 只命中它）。
- `include/AutoRemesher/` 有 26 个**无扩展名**转发头，多数是 1.2 KB MIT 头 + 一行 `#include "../../src/core/..."`；`CandidateSelector`(45 B) 与 `MotionGuidance`(39 B) 走的是 `core/...` 形式。**没有 logging 的转发头**，所以 `<core/base/logging.h>` 是唯一以模块路径直连的 core 头：CLI 的 4 个 TU 共 5 处（`cli_args.cpp:7`、`cli_internal.h:23`、`cli_mesh_io.cpp:7`、`cli_report.cpp:7`、`main.cpp:17`）+ `pipeline/autoremesher.cpp:41`。**「公开 API = include/AutoRemesher」这个模型有一个洞。**

### 4.1 CLI 直连的 8 个 core 头（「不能排除」是什么意思）

模块级只有 4 个模块，文件级是 8 个具体头、共 **36 条 include 行**（4–5 个 TU 各抄一遍）：

| # | 头 | 模块 | 到达方式 | 出处 |
|---|---|---|---|---|
| 1 | `pipeline/autoremesher.h` | pipeline | `<AutoRemesher/AutoRemesher>` | cli_args.cpp:1、cli_internal.h:17、cli_mesh_io.cpp:1、cli_report.cpp:1、main.cpp:10 |
| 2 | `pipeline/candidateselector.h` | pipeline | `<AutoRemesher/CandidateSelector>` | main.cpp:11 |
| 3 | `pipeline/meshsymmetry.h` | pipeline | `<AutoRemesher/MeshSymmetry>` | cli_args.cpp:3、cli_internal.h:19、cli_mesh_io.cpp:3、cli_report.cpp:3、main.cpp:13 |
| 4 | `param/uvcharts.h` | param | `<AutoRemesher/UvCharts>` | 同 3 组，行号 +1 |
| 5 | `geom/meshmetrics.h` | geom | `<AutoRemesher/MeshMetrics>` | 同 3 组，行号 +2 |
| 6 | `base/vector2.h` | base | `<AutoRemesher/Vector2>` | 同 3 组，行号 +3 |
| 7 | `base/vector3.h` | base | `<AutoRemesher/Vector3>` | 同 3 组，行号 +4 |
| 8 | `base/logging.h` | base | **`<core/base/logging.h>`（绕过转发头）** | 同 3 组，行号 +5 |

含义（这是任务要求澄清的那条）：**「CLI 只 include 四层」是真的，「CLI 与 core 的编译期接触面小」是假的**——实际接触面是 8 个具体类头，其中 3 个是 `pipeline` 的**具体类**（`AutoRemesher`、`CandidateSelector`、`MeshSymmetry`），所以「CLI 通过一个门面看引擎」这个读法是**错的**；CLI 直接构造/查询 pipeline 与 param 的具体对象来拼报告。模块级 DAG 的成立完全不蕴含这一点，因为 CLI 在层序顶端，它同时看见全部是被**允许**的（见 §7.3 的 R2 盲区）。

---

## 5. R1–R8 与棘轮基线实测

`tools/boundary_baseline.json` 当前内容：

```json
{ "r4_output_counts": { "extract": 12, "param": 2, "pipeline": 7 }, "r8_exempt_files": {} }
```

| 规则 | 检查什么 | 实测 | 余量 |
|---|---|---|---|
| R1 | 无 Qt 头 | 0 违规 | — |
| R2 | 无向上 include（经转发头解析） | **0** | — |
| R3 | 无相对 include / 非法形式 | 0 违规；cli 兄弟头白名单命中 6 处（`cli_internal.h`×3、`cli_spec.h`、`cli_usage_generated.h`） | — |
| R4 | 库侧输出调用数 ≤ 基线 | extract **12**、param **2**、pipeline **7**（合计 21） | **0，正好卡在基线上**；再多一条 `std::cout` / `printf` 即红 |
| R5 | 不 include UI 目录 | 0 | — |
| R6 | `src/core/*` 目录必须是已知模块 | 8 个目录，全部合法 | — |
| R7 | `positionkey.h` 不用 32 位 `long` | 0 | — |
| R8 | `src/core` 单文件 ≤ 1500 行，豁免表**空** | 见下 | `autoremesher.cpp` **1 行** |

R8 前五（工作树行数，`build/audit-tmp/linecounts.py`；与 `check_boundaries.py:283` 的计数公式一致）：

```
src/core/pipeline/autoremesher.cpp          1499   <-- 预算 1500 的 99.93%
src/core/cover/quadparameterizer.cpp        1421
src/core/extract/qexextractor.cpp           1387
src/core/extract/quadextractor_optimize.cpp 1347
src/core/extract/quadextractor_finalize.cpp 1262
```

**这批未提交改动是余量消失的直接原因**：`autoremesher.cpp` HEAD 1466 → 工作树 **1499**（`git diff --stat` 里 +37/−4）。`r8_exempt_files` 是空表，所以下一次往这个文件里加两行，`structure` 门立刻红；而「抬高数字」只能改基线文件（`check_boundaries.py:286-291` 只认豁免表，没有自动放宽）。

R8/R4 的适用范围（值得在文档里写死）：

- R8 只遍历 `MODULES` 下 `src/core/<mod>/*.{cpp,h}`（`check_boundaries.py:272-291`），**不递归子目录、不覆盖 `src/cli`**。所以 `cli_report.cpp` 1380、`cli_mesh_io.cpp` 1347 都不受管。
- R4 只统计 `location.startswith("src/core/")`（`check_boundaries.py:240`）。
- R8 只在「超过 1500 行」时报违规，所以 1499 是**合法但零余量**；这条与「不按文件继续切分」的承诺（§7.1）直接冲突。

---

## 6. 入库的证据产物确实过期了（回答 lead 的判定问题）

**判定：那两条边 HEAD 就有，不是工作树新增；入库的 `audit/include_edges.json` 在 HEAD 上就已经过期。**

证据链：

1. `git cat-file -e HEAD:src/core/extract/extractionoptions.h` → 存在（exit 0）。
2. 该文件的作者提交是 `456a2dc refactor(pipeline): one value object for the extractor knobs...`（2026-11-27 11:35）；`git merge-base --is-ancestor 456a2dc HEAD` → 是 HEAD 的祖先。
3. `git show HEAD:src/core/extract/quadextractor.h` 已含 `#include <core/extract/extractionoptions.h>`；`git show HEAD:src/core/pipeline/autoremesher.h` 也含同一行。**工作树与 HEAD 的这两行完全相同**（§2.4 的 include 行 diff 里没有它们）。
4. 三个边集对比（`build/audit-tmp/cmp_edges.py`）：

```
HEAD  git 版 audit/include_edges.json : 188
worktree    audit/include_edges.json  : 190
本次新跑                              : 190
fresh - HEAD(stale):
  + (src/core/extract/quadextractor.h, extractionoptions.h, extract, extract)
  + (src/core/pipeline/autoremesher.h, extractionoptions.h, pipeline, extract)
HEAD(stale) - fresh: 无
```

5. 文件数同理：`git diff --name-status --diff-filter=A f2caa27 HEAD -- src/` **只返回一个文件**——`src/core/extract/extractionoptions.h`。所以 76 → 77 的差就是它：68+8=76（f2caa27）→ 69+8=77（HEAD/工作树）。

**结论**：`188`/`76` 是 `f2caa27` 当时的真值；`456a2dc`（21 个提交里的第 6 个）之后一直是 `190`/`77`，产物没重生成，文档数字停在旧值。这**不是**工作树引入的漂移，而是一次「代码改了、证据产物没重跑」的欠账；lead 重新生成后 `audit/include_edges.json` 显示为 M 正是这笔欠账被补上的样子（内容与新跑结果已逐条核对，完全一致）。

旁证两条：

- `20781b4 docs(architecture): correct the two figures that drifted from the tree` 只改了报告键对数与 §7.1 的文件尺寸，**没碰 76/188**；`git log --oneline -S "188 条" -- ARCHITECTURE.md` 只命中 `072a12d`（数字的引入提交）。
- 演进曲线：`audit/evidence/measurements.md:30` 记 `185 条边 / 72 个文件`（基线 `2586725`）→ f2caa27 的 188/76 → 现在 190/77。**依赖图只增不减，增量全部来自新文件的引入，没有一次是改名/重构造成的噪声。**

---

## 7. 「严格 DAG 的解耦评级」在 HEAD 是否成立

### 7.1 结论：成立（且比文档声称的更强）

四个独立判据全部通过：

| 判据 | 证据 | 值 |
|---|---|---|
| 模块级向上 include | `check_boundaries.py` R2 | 0 |
| 模块级 SCC | 9 结点 Tarjan | 9 个单点分量 |
| 模块边闭合环（A→B 且 B→*A） | 可达性 | 0 |
| **文件级** SCC / 互引对 / 三元环 / 自环 | 77 结点 Tarjan + 3 个独立计数 | 0 / 0 / 0 / 0 |

所以 §0.2 的「解耦（严格 DAG）」**在 HEAD 与工作树都成立**，而且「文件级也无环」这条文档没测过、现在测了也是干净的。评级可以**保留，但依据要换**：现有依据里的两个数字（76、188）是错的，必须换成 77、190；同时建议把「文件级 SCC=0」补成新依据——模块级「0 向上边」在逻辑上推不出模块内无环，而模块内环正是本域最脆的地方。

### 7.2 若「不成立」，反例会长什么样（可证伪的判据规格）

任一条命中即评级下降：

1. **模块反例**：存在一条 include 使 `LAYER[目标] > LAYER[来源]`（`check_boundaries.py:219` 的判定）。等价于把 17 条非 base 边里任意一条反向。
2. **文件反例**：Tarjan 出现 size>1 的分量。当前最接近的是模块内的中枢头：`extract/quadextractor.h`（扇入 10）、`extract/quadextractor_internal.h`（扇入 10）、`param/uvcharts.h`（扇入 10）、`base/vector3.h`（扇入 25）。例如让 `quadextractor_internal.h` 去 include `quadextractor.h`（现在不 include），立刻形成 2-环：**10 个 TU 共享的 361 行头，与类头只隔一次 include 决策。**
3. **跨层头反例**：某低层头 include 高层头（当前 0），哪怕只为一个 enum。`extractionoptions.h` 是最新一例「克制成功」：它被 pipeline 需要，却被放在 extract（低层）而不是塞进 `autoremesher.h`，因此边是向下的。**若当初把 `ExtractionOptions` 放进 pipeline，`quadextractor.h` 就会 include 它 → 一条 7→6 的向上边 → 评级当场崩。** 这段历史值得写进文档，它是「层序真的在起作用」的最强证据。
4. **CLI 反例**：core 任一文件 include `cli_internal.h`（R3 会拦）。当前 0。

### 7.3 三条必须同时写进文档的盲区

1. **R2 对 `src/cli` 完全没有约束力。** `includer_rank()`（`check_boundaries.py:149-154`）对任何不在 `src/core/<module>` 下的文件返回 `len(MODULES)` = 8，而 rank 检查是 `LAYER[owner] > includer_rank`，8 永远不成立。所以「cli 可以同时看见全部」不是**设计**，是**检查器的一个常量**；CLI→core 的真实约束只有 R3 的形式白名单。§1.1 把这条写成层序的顶点，读起来像被强制的规则，实际是空规则。
2. **层序只有 include 级证据，没有链接级证据。** `cmake/core_sources.cmake` 是**一个** `AUTOREMESHER_CORE_MODULE_SOURCES` 列表，`CMakeLists.txt:47/51` 把它装进**单个** `autoremesher_core` 静态库，`:101/106` 的 `autoremesher` 只链接这一个库。没有 per-module target ⇒ 编译器不会替 R2 拦任何东西，模块边界 100% 靠 `check_boundaries.py` 的文本扫描。
3. **`audit/include_graph.py` 只认两种 include 形式。** `:53-57` 只处理 `AutoRemesher/...` 与 `core/<mod>/<file>`；裸文件名与相对路径它**静默跳过**。当前不成问题（`check_boundaries.py` 的 R3 证明 `src/core` 里没有这两种形式：非项目头只有 6 处 cli 兄弟头 + 标准/第三方头），但这是两个脚本之间的**隐含契约**：谁哪天在 core 里加一个 `#include "../geom/foo.h"`，R3 会红、`include_graph.py` 却会安静地少一条边（不报错）。

---

## 8. 与 ARCHITECTURE.md §1.1–§1.4 逐条比对（含 §7.1，因为 R8 数字在那里）

| 文档位置 | 文档值 | 工作树实测 | 判定 |
|---|---|---|---|
| §0.2 / §0.3 | 「76 个文件」 | **77** | 错（+1 = `extractionoptions.h`） |
| §0.2 | 「188 条去重文件边」 | **190** | 错（+2，见 §6） |
| §0.2 | 「0 条向上边」 | 0 | 对 |
| §0.2 | 「17 条非 base 模块边」 | 17 | 对 |
| §1.1 | 层序 `base<geom<numeric<field<cover<param<extract<pipeline` | 与 `check_boundaries.py:44` 一字不差 | 对 |
| §1.1 | 「R2 禁止向上 include」 | 对，但**对 `src/cli` 无效**（§7.3-1） | 部分对，需加限定 |
| §1.1 | 「R4/R8 是棘轮（…豁免表 `tools/boundary_baseline.json`）」 | R4 对（12/2/7，零余量）；**R8 豁免表是空的**，措辞读起来像已有豁免，实际没有 | 措辞误导 |
| §1.2 | 9 行模块边表 | **完全一致**（含 `cli -> base, geom, param, pipeline`） | 对 |
| §1.2 | 「语义接口 6 条」 | 6 条（cover→numeric、param→cover、param→field、pipeline→{cover,extract,param}）可对上；剩 11 条 = 6 条进 geom、2 条进 numeric、`pipeline→field` 1 条、`cli→{param,pipeline}` 2 条 | 数字对，但「其余指向 geom 与 base」漏了 `pipeline→field` 与 2 条 cli 边；`pipeline→field`(motionguidance)、`cli→param`(uvcharts) 按同一标准也该算语义接口 |
| §1.3 | `BudgetCalibration` 由 `QuadParameterizer::parameterize` 以 `const BudgetCalibration&` 接收（`quadparameterizer.h:108`） | 该参数在 **`quadparameterizer.h:113`**；108 行是注释 | 行号偏 5 |
| §1.3 | `BudgetSummary` 冻结「requested/predicted/actual、产出率、采样、发散/夹取」 | `budgetcalibration.h:78-123`；工作树**新增 6 字段**：`extracted(92)`、`uvArea(96)`、`qexYield(98)`、`postGain(101)`、`holesFacesAdded(102)`、`mirrorFacesAdded(103)` | 描述**不完整**（漏了批一次的产物分解） |
| §1.3 | `DiagnosticsStats` 在 `autoremesher.h` | 声明在 `autoremesher.h:104`；工作树加 `qexFallbackIslands`/`qexCoverageMin` | 位置对，内容待补 |
| §1.3 | `FlagSpec`：71 个 flag | HEAD **71**；工作树 **73**（`cli_spec.cpp:43` 起表，新增 `:290 --assume-yield`、`:343 --candidate-budget-gate`） | 基线下错（71→73） |
| §1.3 | 「`extract()` 单次性已显式（`quadextractor.h:318`）」 | `extract()` 声明在 `quadextractor.h:291`；拒绝消息在 `quadextractor.cpp:96`；318 行是 `m_triangles` | 行号错 |
| §1.4 | `quadextractor_internal.h` 356 行 / 10 TU | **361** / **10** | 行数错，扇入对 |
| §1.4 | `uvcharts_internal.h` 725 / 2 | **763** / 2 | 行数错 |
| §1.4 | `meshmetrics_internal.h` 596 / 2 | 596 / 2 | 对 |
| §1.4 | `autoremesher_internal.h` 399 / 2 | 399 / 2 | 对 |
| §1.4 | 「它们本身不含可变状态（只有常量、inline 纯函数与 POD）」 | 无 `extern`、无 static 数据；但有**一个非 inline 的 `static` 函数定义**：`meshmetrics_internal.h:419 static long long clampCell(...)`（每 TU 一份副本） | 实质对，措辞需加「internal linkage 函数」 |
| §1.4 | 「跨 TU 共享的状态在 QuadExtractor 的 32 个成员」 | 未定论：`quadextractor.h` 里 `m_*` 声明行粗计 **37**、`m_` 总出现 101 次；32 的计法（是否含嵌套 struct 字段）无法从文本判定 | **未验证**，建议改成可复跑的计数口径 |
| §7.1 | 「最大是 `cover/quadparameterizer.cpp` 1414/1500，其次 `autoremesher.cpp` 1395、`qexextractor.cpp` 1387」 | `autoremesher.cpp` **1499**（HEAD 1466）> `quadparameterizer.cpp` **1421** > `qexextractor.cpp` 1387 | **排序与数字都错**，真实余量 1 行 |
| §7.1 | 「`cli_mesh_io.cpp` 1297 行，不在 R8 检查范围」 | 不在范围 ✓；行数 **1347**，且 `cli_report.cpp` **1380** 更大（文档没提） | 结论对，数字旧 |
| §2.2 DP1 | 「`cli_mesh_io.cpp` 1297 行（R8 预算 1500 的 86%，无豁免——再长 203 行必须拆）」 | R8 **根本不检查 `src/cli`**；同一份文档 §7.1 也这么说 | **文内自相矛盾**，且 1297→1347 |

---

## 9. 未验证 / 不可判定（留给 lead 与其他域）

1. **`QuadExtractor` 32 个成员**的计数口径（§8 倒数第 2 行）。
2. **`ExtractStage` 枚举成员数**：`extract()` 里有 **11** 处 `enterStage(Stage*)` 调用（`quadextractor.cpp:322,329,373,391,398,411,421,426,445,449,466`），与 §5.1 的「11 个阶段」吻合；但枚举体不在 `quadextractor.h`（`:369` 只有声明），我没定位到，**没数成员**。
3. **语义耦合**（「DP2 内嵌了 DP5 的输出语义」这类）不是 include 图能回答的；本报告只给结构证据。
4. **GUI 侧**只验了一条：`gui/` 无 cgo（`grep "import \"C\""` 0 命中），跨进程用 `exec.Command`（`job/manager.go:608`、`discover.go:114`）⇒ §0.1「GUI 不链接引擎」成立。其余 GUI 参数表与契约的一致性不在本域。
5. **没有重新编译**（按要求），所以 `build/cli/dist/autoremesher.exe` 是否真含工作树改动未验证；本报告不含任何运行期证据。
6. **`tools/gen_sources.py --check` 未跑**（属源清单门）；只静态度量到 `cmake/core_sources.cmake` 的列表有 **34** 条 = `src/core` 的 `.cpp` 数（34），与 §0.3 的「34 sources」一致。
