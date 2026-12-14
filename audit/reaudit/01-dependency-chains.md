# 01 依赖链条度量（重审）

> 状态：2026-11 快照 / 对应 commit `0374d9b` / 历史记录

> 只回答依赖链条的量化问题。数字全部由 `audit/reaudit/chain_graph_metrics.py` 产出，原始值在
> `audit/reaudit/chains.json`（键 A/B/C/D/E/F/G 与本文章节对应）。**测量**=可复跑事实；**判断**=人工结论。

## 0 口径与复跑

    python audit/reaudit/chain_graph_metrics.py --compiler --emit-tables   # 约 15 s，exit 0

| 口径 | 定义 |
|---|---|
| 结点 | `src/**` 的 .h/.hpp/.cpp（38 头 + 41 TU）+ `include/AutoRemesher/*` 26 个无扩展名转发头 = **105** |
| 字面图 | 每条解析成功的 `#include` 一条边，(includer,target) 去重；引号/相对路径均解析 |
| 逻辑图 | 转发头折叠：a.cpp→include/AutoRemesher/Vector3→src/core/base/vector3.h 记为**一条** hops=2 的边 |
| 条件编译 | `<tbb/x.h>` 与 `<oneapi/tbb/x.h>` 同一逻辑头，每文件只计一次（非项目 include 541 行 → 499 条去重边，合并 42 行） |
| 层序 | 用户给定 base<geom<numeric<field<cover<param<extract<pipeline（cli 置顶）；指向更高层 = "向上" |

并行产物 `audit/reaudit/chain_metrics.py`（另一 agent）按**含别名结点**计数：cli_args.cpp 它报 27 头 / depth=12，
本文 16 真实头 + 11 别名 / depth=6；其 umbrella 24 头 = 13 真实 + 11 别名。两套账可互相验算，**不可混用**。

## 1 结论速览（5 个数）

| # | 数 | 值 | 出处 |
|---|---|---:|---|
| 1 | 文件级环（SCC>1） | **0** | §2 |
| 2 | 最长依赖链（真实项目头） | **6** 跳 | §2 |
| 3 | 跨模块边占比 | **120/198 = 60.6%**（头→头 51） | §4 |
| 4 | 单 TU 闭包覆盖全仓项目头最大值 | **55.3%**（21/38，pipeline/autoremesher.cpp） | §3 |
| 5 | 转发层代价 | **26 头 / 132 次使用 / 每次 +1 跳** | §5.1 |

**判断：链条爆炸没有发生。** 图是 DAG（0 环、0 向上边），最长 6 跳，没有 TU 看到超过 56% 的项目头。
解耦产物带来的是**加法**而非爆炸：132 次别名跳、2 个错层契约、1 个 12 头聚合头（§5、§8）。

## 2 图规模与环（测量）

| 量 | 值 | 量 | 值 |
|---|---:|---|---:|
| 结点 / 逻辑结点 | 105 / 79 | 字面边 / 逻辑边 | 225 / 198 |
| `#include` 指令 | 766 | 引号边 / 相对路径边 | 30 / 24 |
| 非项目 include 行 → 去重边 | 541 → 499（外部 445 + 仓库内 thirdparty 54） | 文件级 SCC | **0** |

* 32 个"未解析头"全是编译器自带头：逐条 `#include <x>` 拼成一个 TU 交 g++，`all_system=true`
  （`A_include_graph.system_probe`）。**项目内未解析头 = 0**。
* 深度直方图（79 结点）：0:11，1:5，2:1，3:16，4:22，5:17，6:7 —— 24 个文件在 ≥5 跳。
* 最深链：cli_args.cpp → cli_internal.h → pipeline/autoremesher.h → geom/deviation.h → base/vector3.h →
  base/vector2.h → base/double.h（7 结点 6 边；末段走的是 `<AutoRemesher/Vector2>` 别名）。

## 3 每个 TU 的闭包覆盖（测量）

分母 = 38 个项目头。**没有 TU 超过 70%**，>50% 只有 1 个。

| TU | 闭包头 | 比 | 深度 |
|---|---:|---:|---:|
| src/core/pipeline/autoremesher.cpp | 21 | 0.553 | 6 |
| src/cli/cli_args.cpp / main.cpp / autoremesher_prepare.cpp | 16 | 0.421 | 6 |
| cli_mesh_io.cpp / cli_report.cpp / candidateselector.cpp | 15 | 0.395 | 6 |
| src/core/param/parameterizer.cpp | 13 | 0.342 | 5 |

出度最大：autoremesher.cpp 10、cli_internal.h 9、main.cpp 9、cli_args.cpp 9。**判断**：耦合形状是
"少数枢纽 + 大量浅叶"，不是"每个 TU 拖全仓"。

## 4 模块层：依赖、闭包、冗余边（测量）

| 模块 | 头 | TU | 直接依赖 | 文件边 | 头→头 | 闭包 | 比 | 最长链 | 到 base(短/长) |
|---|---:|---:|---|---:|---:|---:|---:|---|---|
| base | 7 | 1 | — | 0 | 0 | 0 | 0.00 | base | 0/0 |
| geom | 6 | 6 | base | 6 | 6 | 1 | 0.12 | geom→base | 1/1 |
| numeric | 2 | 2 | base | 1 | 0 | 1 | 0.12 | numeric→base | 1/1 |
| field | 3 | 3 | base,geom,numeric | 7 | 3 | 3 | 0.38 | field→numeric→base | 1/2 |
| cover | 2 | 1 | base,geom,numeric | 7 | 3 | 3 | 0.38 | cover→numeric→base | 1/2 |
| param | 5 | 5 | base,cover,field,geom,numeric | 17 | 11 | 5 | 0.62 | param→field→numeric→base | 1/3 |
| extract | 5 | 11 | base,geom | 21 | 7 | 2 | 0.25 | extract→geom→base | 1/2 |
| pipeline | 5 | 7 | base,cover,extract,field,geom,param | 25 | 14 | 7 | 0.88 | pipeline→param→field→numeric→base | 1/4 |
| cli | 3 | 5 | base,geom,param,pipeline | 36 | 7 | 8 | 1.00 | cli→pipeline→param→field→numeric→base | 1/5 |

* **向上边 = 0**：120 条跨模块边按给定层序全部向下；最长模块链 6。base 入边合计 70
  （19+15+12+10+6+4+3+1），与 axiom/01 §3 的 70 逐条吻合（独立实现复核，§10）。
* **冗余边候选**：25 个模块对里 13 个存在绕行（A→…→B 且 A→B 直接存在）。逐条符号判定后
  **13/13 都承载"只在该目标头可得"的符号，0 条纯绕行**（`C_per_module.redundant_edges[].instances[].only_reachable_here`：
  取目标头定义的类型名，在 includer 代码里出现且闭包内无第二个头定义它）。例：extract→base 的 19 条里
  PositionKey/PositionKeyHash/ProgressHandler 只在 base；pipeline→cover 的 1 条只为 BudgetCalibration/BudgetSummary。
  **判断**：模块级"冗余"是传递可达，不是多余 include；删任何一条都要在文件级补 include，**删模块边减链条是假动作**。

## 5 变更放大与解耦产物（测量）

| 头文件 | TU 闭包含 | 直接 include | 字面路径 | 放大 |
|---|---:|---:|---:|---:|
| base/vector3.h | 37 | 26 | 1 | 1.42 |
| base/vector2.h | 37 | 17 | 1 | 2.18 |
| **base/double.h** | 37 | 4 | 1 | **9.25** |
| base/progress.h | 21 | 6 | 1 | 3.50 |
| base/logging.h | 20 | 22 | 22 | 0.91 |
| **extract/extractionoptions.h** | 18 | 2 | 2 | **9.00** |
| param/uvcharts.h / geom/meshmetrics.h | 11 | 11 / 10 | 1 | 1.00 / 1.10 |
| field/motionguidance.h | 11 | 4 | 1 | 2.75 |
| **cover/budgetcalibration.h** | 11 | 3 | 3 | **3.67** |
| geom/deviation.h / topologystats.h | 10 | 3 | 1/2 | 3.33 |
| **geom/surfacemesh.h** | 7 | 8 | 1 | 0.88 |

* 放大 >1 = 改一个头要重编的 TU 数超过直接写 include 的文件数（经头链传播）；double.h（9.25×）与
  extractionoptions.h（9.0×）是两个真正的变更放大器。
* 放大 <1（logging 0.91、surfacemesh 0.88、quadextractor.h 0.91）是**扇入平铺**：使用者几乎都直接写它。
  logging.h 的 22 个直接 include 里 **20 个是 .cpp**（仅 cli_internal.h、pipeline/autoremesher_internal.h 是头）。
  **判断**：logging 不是链条问题。

### 5.1 转发层（"为减少耦合而新增的跳"）

| 量 | 值 |
|---|---:|
| 转发头 / 使用次数（每次 +1 跳） | 26 / **132**（占字面项目边 225 的 58.7%） |
| 其中同模块自用 / 跨模块 | **37 / 95** |
| 按模块 | pipeline 30、cli 31、param 21、extract 13、geom 13、field 9、cover 7、base 5、numeric 3 |
| 41 个 TU 闭包里的别名结点合计 | **243**（平均 5.9/ TU） |

* **base 自己在用公开转发层**：base/vector3.h:24-25 → `<AutoRemesher/Double>`、`<AutoRemesher/Vector2>`；
  base/vector2.h:24 → `<AutoRemesher/Double>`；base/positionkey.h:24 → `<AutoRemesher/Vector3>`。
  这 4 行把"公开 API 边界"变成"内部 include 风格"，链变成 alias→real→alias→real；37 次同模块别名对
  边界检查零贡献，纯跳数。编译器首入深度 9 vs 静态 6（§7），**差值是别名跳**（-H 只记首次进入，为下界）。

### 5.2 内部头与错层契约

* 5 个 `*_internal.h`（cli、extract/quadextractor、geom/meshmetrics、param/uvcharts、pipeline/autoremesher）：
  **跨模块使用者 = 0**（`E_decoupling_artefacts.internal_foreign_users`）——内部头没泄漏，这层是净收益。
* 错层契约：

| 契约头 | 归属 | 直接 include 者 | 触及模块 | TU 闭包 |
|---|---|---|---|---:|
| extract/extractionoptions.h | extract | extract/quadextractor.h:27、pipeline/autoremesher.h:35 | extract, pipeline | 18 |
| cover/budgetcalibration.h | cover | cover/quadparameterizer.h:28、param/parameterizer.h:26、pipeline/autoremesher.h:34 | cover, **param**, **pipeline** | 11 |

  层序上合法（向下），但这是**只因为类型放错位置才存在的跨模块边**：pipeline→extract 的 2 条文件边里
  1 条头→头就是它，param→cover 的 2 条同理。
* 聚合头：include/AutoRemesher/AutoRemesher → pipeline/autoremesher.h，一次拉进 **12 个真实项目头、跨 7 个模块**
  （除 numeric 全中），12 个文件直接用它（5 cli + 6 pipeline + 别名本身）。**判断**：最大单点扇出。

## 6 基线对照：8 模块并成 1 个（测量 + 判断）

| 量 | 现在（8+1 模块） | 合并成 1 模块 |
|---|---:|---:|
| 跨模块边 | **120**（头→头 51） | 0 |
| 模块链长度 / 平均模块闭包 | **6** / 3.33 | 1 / 0 |
| 文件级边 | 198 | **198（不变）** |
| 41 个 TU 的 include 总数 | 331 | **331（不变）** |

* **减少的边**：120 条模块边 + 6 跳模块链，但只发生在**标签层**：文件图一条没动、闭包一个没小。
* **新增的链/闭包**（分离的真实代价）：26 别名文件、132 次 +1 跳、243 个别名结点散在 TU 闭包、5 个内部头、
  2 个错层契约、1 个 12 头聚合头；其中 37 跳可零代价拿掉。
* **判断**：切分买到的是"可被脚本/评审检查的 DAG 标签"（向上边 0、可逐条列），没买到编译期或闭包上的减少。

## 7 编译器实测（测量）

`g++ -std=c++14 -fsyntax-only -H -D_USE_MATH_DEFINES -DNOMINMAX -Iinclude -Isrc -Ithirdparty/eigen -Ithirdparty/tbb/include -Ithirdparty/meshoptimizer/src -Ithirdparty/isotropicremesher src/core/pipeline/autoremesher.cpp` → **exit 0**

| 量 | g++ -H | 静态闭包 |
|---|---:|---:|
| 真实项目头（-H 只记首次进入，深度为下界） | **21** | **21**（对称差为空） |
| 别名头 | 17 | 17 |
| 预处理文件总数 / -H 行数 | 758 / 1096 | 21 / — |
| 项目内最大深度 / 全部最大深度 | **9** / 23 | 6 / — |

* 首次不加 `-D_USE_MATH_DEFINES` 失败于 `src/core/base/vector3.h:179: 'M_PI' was not declared`；
  代码依赖 CMake 的 PUBLIC 定义（CMakeLists.txt:64）——编译层的**隐含构建契约**（判断）。
* 静态与编译器在"哪些真实头"上完全一致（21=21），§2–§6 的闭包数字可直接当编译成本用。

## 8 判定：链条爆炸发生在哪

1. **结构性爆炸：否（测量）**。0 环、0 向上边、最长 6 跳、无 TU >56%、13/13 冗余边承载真实符号。
2. **"解耦产物"造成的链条：是（测量）**：转发层 132 跳（37 跳同模块自用，深度 +3）；错层契约
   extractionoptions（9× 放大 / 18 TU）与 budgetcalibration（3.67× / 11 TU）制造 pipeline→extract、
   param→cover 的位置性边；聚合头 12 头 / 7 模块被 12 个文件一次吃下。
3. **判断**：内部头是净收益（0 泄漏），转发头是净成本（37 跳纯开销 + 深度 +3），错层契约是净成本
   （2 条边、29 个 TU 闭包）。

## 9 三个最该修的链条点（按可测量收益排序）

| # | 点 | 证据 | 修法与收益 |
|---|---|---|---|
| 1 | base 内部走公开别名 | base/vector3.h:24-25、base/vector2.h:24、base/positionkey.h:24 | 改 `#include "vector2.h"` 或 `<core/base/vector2.h>`；消 37 跳同模块开销，-H 首入深度 9 随之下降（逻辑 6 跳不变：别名只加字面层） |
| 2 | 契约类型放低层 | extract/quadextractor.h:27、pipeline/autoremesher.h:35（extractionoptions）；autoremesher.h:34（budgetcalibration） | 移到"两边共用且不反向依赖"的位置，或 autoremesher.h 只前置声明、pipeline 的 .cpp 取定义；消 2 条位置性边，9× 放大才有机会降 |
| 3 | 聚合头一次 12 头 | pipeline/autoremesher.h 闭包 12 头 / 7 模块；12 个文件直接用 | 拆成"前端契约头（Options/Result）+ 实现头"；拆出的头不得再 include 回去，否则只是把 132 跳换成另一种 +1 跳（§5.1 的教训） |

**反面清单（不要动）**：logging.h（20/22 使用者是 .cpp，放大 0.91）、`*_internal.h`（跨模块 0）、
11 个 `<core/...>` 直连（比走别名少一跳）。

## 10 与旧文档冲突 / 已过期（只列本域实测能判定的）

| 旧说法 | 位置 | 本轮测量 | 结论 |
|---|---|---|---|
| "C++17" | ARCHITECTURE.md:3 | CMakeLists.txt:7 = C++14；`-std=c++14` exit 0 | **过期/写错** |
| 项目内 include 边 **192** | ARCHITECTURE.md:73 | 字面 225 / 逻辑 198（30 条引号、24 条相对路径） | **数字过期**（旧脚本按 ARCHITECTURE.md:106 自述会跳过这两类） |
| **77 结点 / 190 边** | audit/axiom/01:15-17 | 79 个项目文件（+26 别名 = 105）/ 198 逻辑边 | **过期**：多了 2 个 TU（41 vs 39） |
| 无环、向上边 0、跨模块 120、非 base 模块边 17、base 入边 70 | axiom/01 §1-§3 | 0 / 0 / 120 / 17 / 70 | **逐条复现**（独立实现） |
| "`<core/base/logging.h>` 是唯一以模块路径直连的 core 头" | axiom/01:149 | 11 个 core 头经 `<core/...>` 直连（quadextractor.h×9、quadextractor_internal.h×10、quadcreasesmoother.h×6、budgetcalibration.h×3、extractionoptions.h×2、qexextractor.h×2、meshmetrics_internal.h×2、uvcharts_internal.h×2、autoremesher_internal.h×2、topologystats.h×1、logging.h×22） | **已过期** |
| "被 ≥2 个模块 include 的头 27 个" | ARCHITECTURE.md:110 | 记入归属模块 = **27**（复现）；只算外部模块 = **11** | **口径未写明**，非冲突 |
| `cli→param(1)` / `cli→pipeline(1)` | ARCHITECTURE.md:98 | 文件边 5 / 11；头对数 1 / 2 | **单位不同**（条 vs 头对） |
| extractionoptions 跨模块扇入 2 | axiom/01:141 | 确认；补充 2 个直接 include → 18 个 TU 闭包（9×） | 成立但**低估影响** |
| 无 TU 覆盖率数字 | — | 最大 55.3%，>50% 仅 1，>70% 为 0 | **本轮新增** |

---
`chains.json` 键 ↔ 章节：A→§2，B→§3，C→§4，D→§5，E→§5.1-5.2，F→§6，G→§7。
