# AutoRemesher 架构

C++17 四边形重网格化引擎（分层静态库 + CLI）与一个 Go GUI。两者不共享代码，只通过进程边界耦合。
本文描述**工作树当前的结构**：数字的测量命令见 §7，逐项证据见 §8 的审计报告。
引用一律用**符号名**（函数/枚举/字段），行号只作辅助——插一行就会失效。

---

## 0. 系统边界

```
gui/autoremesher-gui (Go)                                autoremesher (C++ CLI)
  浏览器 ⇄ HTTP/SSE  │  argv ────────────────────────────▶  解析 → 重网格 → 写盘
                     │  ◀──────────────────── stdout JSON-lines
                     │  ◀──────────────────── 产物文件（<out>.obj，写 .tmp 后 rename）
                     │  ◀──────────────────── 退出码
                     │  ◀──────────────────── --version 首行（仅探测，不比较版本）
```

### 0.1 五个接口

| # | 接口 | 方向 | 载体 | 谁在检查 |
|---|---|---|---|---|
| I1 | argv | GUI → CLI | `job.Args()` 按 knobs 表编码 | `params_test.go` 校验存在性/类型/默认值/极性；**不检查真实二进制是否接受** |
| I2 | 事件流 | CLI → GUI | stdout 每行一个 JSON | 协议测试 + 真实 CLI 录制夹具（`gui/internal/job/testdata/`） |
| I3 | 产物 | CLI → GUI | `writeObj` 先写 `.tmp` 再 rename；GUI 负责清理边车 | 一条取消清理测试 |
| I4 | 退出码 | CLI → GUI | `main.cpp` 返回；GUI 只在没有 result 事件时用它 | 一条错误路径测试 |
| I5 | `--version` | CLI → GUI | `discover.go` 解析首行 | 无（只显示，无最低版本门槛） |

这张表回答"改一处会不会惊动对面"：**I1 与 I2 是全量契约面，I3/I4/I5 是窄面**。
后三个各只有一个测试或完全没有，改动它们不会红。

### 0.2 三个判据

| 判据 | 结论 | 依据 |
|---|---|---|
| 依赖结构 | **严格 DAG**：模块级与文件级都无环 | §1.2 |
| 功能分解 | **耦合**：矩阵不可三角化，也不存在唯一 owner 的变更序 | §2.5 |
| 信息量 | **偏高**：39 条隐式前置条件；3 条降级没有可归因的输出 | §3.2、§3.4 |

---

## 1. 依赖结构

### 1.1 层序与规则

`tools/check_boundaries.py` 是唯一的强制者，层序常量在 `:44`：

```
base < geom < numeric < field < cover < param < extract < pipeline     src/core，8 个模块
cli                                                                    src/cli，1 个程序，恒在最顶层
```

| 规则 | 内容 |
|---|---|
| R1 | `src/core` 与 `src/cli` 不得 include Qt |
| R2 | 不得向上 include（`<AutoRemesher/X>` 经转发头解析到模块后比层序） |
| R3 | 不得用相对路径；只允许标准头、白名单第三方头、两种项目形式 |
| R4 | 库侧输出调用（`std::cout`/`printf` 等）按模块设棘轮，不得增长 |
| R5 | core 与 cli 不得 include UI 目录 |
| R6 | `src/core` 下的目录必须是已知模块 |
| R7 | `geom/PositionKey` 不得用 32 位 `long` 存量化键 |
| R8 | 模块文件 ≤ 1500 行（豁免表当前为空） |

R4/R8 是**棘轮**：现状已违反理想值（库不该输出、文件该更小），棘轮让欠账可见并禁止变大，
放宽只能改 `tools/boundary_baseline.json`——一次显式、可复审的 diff。

### 1.2 实测

| 量 | 值 | 怎么测 |
|---|---|---|
| 源文件 | **79**（core 71 + cli 8） | `check_boundaries.py` |
| 项目内 include 边 | **192** | `audit/include_graph.py` |
| 向上边 | **0** | 同上（R2） |
| 非 base 模块边 | **17** | 同上 |
| 文件级强连通分量 | **0**（77 结点 Tarjan；互引对 0、三元环 0、自环 0） | `audit/axiom/01` 的探针 |
| `base` 的跨模块入边 | **70** | 同上 |

文件级无环不是碰巧：跨模块的环必然含一条向上边，而向上边为 0；模块内的环由 Tarjan 排除。
**`base` 吸收 70 条入边**这一条决定了改动代价——任何 `base` 的修改都是全局广播。

### 1.3 模块边

```
base      -> base
geom      -> base, geom
numeric   -> base, numeric
field     -> base, geom, numeric, field
cover     -> base, geom, numeric, cover
param     -> base, cover, geom, numeric, field, param
extract   -> base, geom, extract
pipeline  -> base, cover, extract, field, geom, param, pipeline
cli       -> base, geom, param, pipeline
```

17 条非 base 边里，语义接口是 6 条：`cover→numeric`、`param→cover`、`param→field`、
`pipeline→{cover,extract,param}`。其余 11 条指向 `geom`(6)、`numeric`(2)、`field`(1)、
`cli→param`(1)、`cli→pipeline`(1)。前两者是数据类型层，后三条是"CLI 直接读 phase 与 UV 报告"。

### 1.4 三条盲区

| 盲区 | 实情 | 后果 |
|---|---|---|
| R2 对 `src/cli` 无约束 | `includer_rank()` 对非 core 文件返回 `len(MODULES)=8`，判据 `LAYER[owner] > 8` 恒假 | "CLI 能看到全部"不是设计，是常量；CLI→core 的真实约束只剩 R3 的形式检查 |
| 无 per-module 编译目标 | `cmake/core_sources.cmake` 把所有模块装进**一个** `autoremesher_core` 静态库 | 编译器不替 R2 拦任何东西，模块边界 100% 靠文本扫描 |
| `include_graph.py` 只认两种 include 形式 | 裸文件名与相对路径被静默跳过 | R3 会红、`include_graph.py` 会安静地少一条边——两个脚本间的隐含契约 |

### 1.5 跨模块共享头

被 ≥2 个模块 include 的头有 **27 个**，名列前几的是：

| 头 | 模块数 | 说明 |
|---|---|---|
| `base/vector3.h` | 8 | 全仓库值类型 |
| `base/logging.h` | 7 | 唯一日志通道，**且没有转发头**：CLI 用 `<core/base/logging.h>` 直连 5 处 |
| `base/vector2.h` | 7 | UV 值类型 |
| `geom/surfacemesh.h` | 5 | 曲面容器 |
| `cover/budgetcalibration.h` | 3 | 值对象契约（cover/param/pipeline） |
| `extract/extractionoptions.h` | 2 | 值对象契约（extract/pipeline） |

后两行是**契约类型放在低层**的例子：`ExtractionOptions` 被 pipeline 需要，却放在 `extract`，
于是 `autoremesher.h → extract` 是向下边。若把它放进 pipeline，`quadextractor.h` 就要向上 include，
层序当场失效。共享头的位置和层序是同一件事。

### 1.6 预算余量

| 规则 | 实测 | 余量 |
|---|---|---|
| R4 | extract 12 / param 2 / pipeline 7（合计 21，等于基线） | **0**：再多一条输出即红 |
| R8 | `pipeline/autoremesher.cpp` **1479** / 1500 | **21 行** |
| | `cover/quadparameterizer.cpp` 1421、`cli_report.cpp` 1415、`extract/qexextractor.cpp` 1389、`cli_mesh_io.cpp` 1351 | — |

R8 **只遍历 `src/core/<module>/*.{cpp,h}`**：不递归子目录，不覆盖 `src/cli`。
所以 `cli_report.cpp`、`cli_mesh_io.cpp` 不受它管，尽管它们比多数 core 文件更长。

---

## 2. 功能分解

### 2.1 功能需求

| ID | 承诺（用户能观察到的那句话） | 主要载体 |
|---|---|---|
| FR1 | 读得进、说得清：格式、单位、闭合性、壳体、组，以及"这个文件值不值得跑"的预检 | `loadObj`、`analyzeInput`、`--check-only` |
| FR2 | 目标密度可控：**求解预测**落在容差内（predicted 与 requested 之差 ≤ tolerance，默认 ±5%） | `budgetSolve` 块、`BudgetCalibration` |
| FR3 | 特征与边界保持：锐边、平滑法线、材质边界、crease 覆盖率 | `framefield`、`quadcreasesmoother` |
| FR4 | 引导场生效：自适应密度、各向异性、意图、蒙皮、外部密度图 | `motionguidance`、三份 kNN 映射 |
| FR5 | 四边形提取与拓扑质量：四边形占比、valence、环闭合、aspect、流形性 | `extract/`、`meshmetrics`、`topologystats` |
| FR6 | 多壳体与孔洞治理：保留/焊接 patch、封盖、**不误封调用者的开口**、壳体数 | `_holes`/`_merges`/`_finalize` |
| FR7 | UV 生成与可烘焙：island、缝、texel-per-quad、重叠率、打包预算 | `uvunwrap` → `uvtransfer` → `uvcharts_pack` |
| FR8 | 对称：检测、平面估计、吸附、镜像 | `meshsymmetry` |
| FR9 | 运行可观测性：只看 JSON 就能复述一次运行 | `cli_report.cpp`、27 个告警码 |
| FR10 | 参数契约与候选选优（两个失败模式不同：契约漂移 vs 胜者与交付物不同源；拆开的代价见 §2.5） | `cli_spec` 表 + 生成物、`candidateselector` |

FR2 的判据是**求解预测**：比 `predicted` 与 `requested`，不是交付面数。
这个判据可以换，换法与其代价写在 §3.3 末尾；报告侧目前仍有一处按交付数算（F7）。

### 2.2 设计参数

| ID | 载体 | 规模 |
|---|---|---|
| DP1 | 输入 IO 与度量 | `cli_mesh_io.cpp`（1351 行）+ `analyzeInput` + `topologystats` |
| DP2 | cover 预算求解 | `parameterizer` 的预算环 + `quadparameterizer`（1421 行） |
| DP3 | 特征场 | `framefield` + `quadcreasesmoother` |
| DP4 | 引导场 | `motionguidance` + `autoremesher_prepare` |
| DP5 | 提取器 | `quadextractor` 的 9 个 TU，26 个 `m_*` 成员；另有第二实现 `QExExtractor` |
| DP6 | 孔洞 / patch / 壳体 | `_holes`、`_merges`、`_finalize`（同一 `QuadExtractor` 对象） |
| DP7 | UV | `uvunwrap`、`uvtransfer`、`uvcharts_pack` |
| DP8 | 对称 | `meshsymmetry` + `m_symmetryPlaneKnown` 的平面估计 |
| DP9 | 报告与指标 | `cli_report.cpp` + `meshmetrics` + `PhaseTiming` |
| DP10 | 参数契约面 | `cli_spec` 表（73 flag）+ 3 份生成物 + `effective_params`（46 键） |
| DP11 | 标定与证据契约 | `BudgetCalibration`/`BudgetSummary`/`DiagnosticsStats` |

DP5 名下有**两个实现**：`QuadExtractor`（9 个 TU）与 `QExExtractor`（1389 行），
后者由 `AR_LEGACY_EXTRACT` 切换，带 `QExResult` 的 12 个计数器。两者是同一职责的两条路径，
但没有任何门要求它们在相同输入上给出一致结果。

### 2.3 设计矩阵

X = 改这个 DP 会破坏这个 FR 的正确性或契约。

|  | DP1 输入 | DP2 cover | DP3 特征场 | DP4 引导场 | DP5 提取 | DP6 孔洞 | DP7 UV | DP8 对称 | DP9 报告 | DP10 契约 | DP11 标定 |
|---|---|---|---|---|---|---|---|---|---|---|---|
| **FR1** | X | · | · | · | · | · | · | · | · | · | · |
| **FR2** | · | X | · | · | · | · | · | · | · | · | X |
| **FR3** | · | · | X | · | X | · | · | · | · | · | · |
| **FR4** | · | X | · | X | · | · | · | · | · | · | · |
| **FR5** | · | X | · | X | X | X | · | · | · | · | · |
| **FR6** | X | · | · | · | X | X | · | · | · | · | · |
| **FR7** | · | · | · | · | X | · | X | · | · | · | · |
| **FR8** | · | · | · | · | X | · | · | X | · | · | · |
| **FR9** | X | · | · | · | X | X | · | · | X | · | X |
| **FR10** | · | X | · | · | X | · | · | · | X | X | X |
| **列和** | **3** | **4** | **1** | **2** | **7** | **3** | **1** | **1** | **2** | **1** | **3** |

X 共 **28**，密度 25.5%（28/110）。**DP5 = 7** 是最大共享点：提取器一改要复验 7 条承诺。
DP3/DP7/DP8/DP10 各只有 1 个 owner，是矩阵里最窄的四列。

### 2.4 矩阵怎么读

**按列看是行动指南**，§2.6 就是它的直接读法。四个不显然的格子：

- **FR5 × DP6**：封盖不是"只补面"。`fixHoleWithQuads` 对奇数长度的环必须出一个三角形
  （循环 `k < (count-1)/2` 之后那条三顶点的 `addFace`），3 条边的洞直接变成一个三角形。
  四边形占比因此随封盖次数变化，而它是 FR5 的核心指标。
- **FR6 × DP1**：`fixHoles` 读输入的开口。`InputBoundarySegments` 只把"恰好被一个三角形使用"
  的边登记为边界，用来判定"这条输出边界是不是调用者开的门"。输入边界结构因此参与孔洞决策。
- **FR10 × DP2 / DP11**（仅 `--candidate-budget-gate` 开启）：候选打分的惩罚项读
  `morph.budgetErrPct`，该值由 cover 预算派生。gate 默认关闭，但路径存在，开启时会改变胜者。
- **FR2 的 DP6/DP8**：若把判据换成**交付面数**（`actual`，含孔洞补面与镜像面），这一行要再加两格，
  X 变 30。当前不记，理由见 §3.3 末尾。

### 2.5 独立性结论

| 判据 | 结果 |
|---|---|
| uncoupled（矩阵为对角） | 否 |
| decoupled（矩阵可三角化） | 否：前缀三角化 1/10，六种变体一致失败 |
| coupled | **是** |
| 是否存在唯一 owner 的变更序 | **否**：叶子消去 6/10，不可约核 {FR1, FR4, FR5, FR6} |
| 实现层是否有环 | 否（§1.2） |

"实现无环"和"设计解耦"是两件事。本域不可三角化的原因是 FR 的粒度：预算、质量、可观测性都是
**聚合承诺**，一个 FR 由 4–7 个阶段共同交付（行和）。切到"一个阶段一个 FR"能过检验，
但那是把用户可见的承诺拆成实现细节，代价比耦合更高。

不可约核由一格决定：去掉 **FR5 × DP6**，叶子消去回到 10/10。
`audit/axiom/probe_matrix_variants.py` 里有一条对照组固定这件事。

FR10 把「契约」与「选优」压在一行，这一点是评估过的：拆成两行（FR10 = DP9+DP10，
FR11 = DP2+DP5+DP9+DP10+DP11）会让 X 从 28 升到 30，但**叶子消去从 6/10 掉到 3/11**，
不可约核由 {FR1,FR4,FR5,FR6} 扩到 {FR1,FR2,FR4,FR5,FR6}。原因是 DP9 与 DP10 现在各只有一个
owner（FR10），而这两个唯一 owner 正是消去序列的能量来源；拆开后各有两个。
所以保留一行：**拆开更准确，但更耦合**，而这张表的用途是回答"改一处要复验什么"，
不是给需求分类。

矩阵本身存在 `audit/axiom/matrix.json`；`python audit/triangulate.py --check` 会把它与 §2.3 的表
逐格、逐列和、连同 X 总数比对，不一致即非零退出。所以这张表不是手抄的。

### 2.6 改一个 DP，要复验什么

| 改 | 必须复验 | 格数 |
|---|---|---|
| DP1 输入/度量 | FR1, FR6, FR9 | 3 |
| DP2 cover | FR2, FR4, FR5, FR10 | 4 |
| DP3 特征场 | FR3 | 1 |
| DP4 引导场 | FR4, FR5 | 2 |
| **DP5 提取** | FR3, FR5, FR6, FR7, FR8, FR10 | **7** |
| DP6 孔洞 | FR5, FR6, FR9 | 3 |
| DP7 UV | FR7 | 1 |
| DP8 对称 | FR8 | 1 |
| DP9 报告 | FR9, FR10 | 2 |
| DP10 契约 | FR10 | 1 |
| DP11 标定/证据 | FR2, FR9, FR10 | 3 |

---

## 3. 信息量

### 3.1 配置面

| 量 | 值 | 口径 |
|---|---|---|
| `AutoRemesher` setter | 43 | `void set*` |
| `AutoRemesher` 成员 | 101 | 唯一 `m_*` 标识符 |
| CLI `Options` 字段 | 70 | 结构体字段 |
| `--flag` | 73 | `cli_spec` 表行（Bool 35 / Int 6 / Double 14 / Enum 12 / Path 6） |
| `--no-*` | 7 | 上述 Bool 的子集 |
| `Options` 里的 bool | 33 | 与 `Kind::Bool` 的 35 不是一个数，别混用 |
| `pushedToCore` | 55 | 表里标记为下发到 core 的 flag |
| `effective_params` 键 | 46 | 报告回显键 |
| `getenv` 调用 | 17（10 个变量名） | **几何行为开关 4 个**：`AR_LEGACY_{EXTRACT,SNAP,MASKED_SOLVE,UV}`；其余 6 个只改日志密度 |
| `std::mutex` | 4 个对象 / 10 处提及 | 对象：CLI sink、logging 队列、`m_progressMutex`、`m_stageTimingMutex` |
| `std::atomic<` | 21 行 / 约 11 个对象 | 多数是同一组计时的声明与指针形参 |
| 报告键 | 320（173 camelCase、66 对 camel+snake 孪生） | 静态字面量计数 |

左半是"用户能调的"，右半是"实现里藏着的"。**一份表 + 三份生成物**成立：`cli_spec.cpp` 是唯一真相，
`docs/cli-help.txt`、`docs/cli-contract.json`、`cli_usage_generated.h` 都是它的生成物，
`gen_cli_spec.py --check` 做四向一致。GUI 另有自己的一张 knobs 表（16 行），见 §4。

### 3.2 每个 FR 的隐式条件

N = 仍然**隐式**（没被告知就会违反）的独立前置条件数；已"计数+告警"或"显式拒绝"的不计。
I = N·log2(1/q)。

| FR | N | 主要条件 | I@0.95 |
|---|---|---|---|
| FR1 | 3 | 单位只是猜；去重口径；非流形可修复上界未声明 | 0.22 |
| FR2 | 5 | 假定产出率与实测不符；容差硬编码；采样上限 4；小岛 target 0→1；产出率随形状 1.047–1.120 | 0.37 |
| FR3 | 3 | 角度单位多处换算；材质边界可丢；覆盖率两向定义 | 0.22 |
| FR4 | 4 | kNN 映射要求 voxelSize>0；密度图尺寸须等于顶点数；skinning 前置；guidance 仅 active 生效 | 0.30 |
| FR5 | 3 | `takeTriangleUvs()` 须非空；半边修复上界；aspect 尽力 | 0.22 |
| FR6 | 5 | 封洞三重条件；孔洞阈值依赖 voxelSize；patch gap 容差；开放边界 0.75×meanEdge；无"封了几个洞"承诺 | 0.37 |
| FR7 | 5 | unwrap 失败回退不报；repair 预算；重叠与 seam 预算冲突；通道完整性；0 面积面兜底 | 0.37 |
| FR8 | 4 | 平面估计阈值 matchPct≥80；tolerance 对 NaN 的处理；镜像搬不搬材质；keepPositive 改面数 | 0.30 |
| FR9 | 4 | 报告键手写；camel+snake 双拼写；阶段计时并发累加；warnings 只在协议/stderr，不在 report 文件 | 0.30 |
| FR10 | 3 | 计划中的 flag 未实现；`EFFECTIVE_ALIAS` 手工维护；默认值三处 | 0.22 |
| 合计 | **39** | | **2.88** |

排序：**FR7 (6) > FR2 = FR6 (5) > 其余六条 (4) > FR1 (3)**。

I 的绝对值不能对外引用：q=0.8 时是 q=0.95 的 4.35 倍，而 q 无法从仓库测得。
能用的只有排序与 N 的差分；N=4 的六条之间不要排先后。

### 3.3 降级的三档

| 档 | 含义 | 现有条目 |
|---|---|---|
| 已计数 + 告警 | 降级发生，报告里有字段，并有一条 warning | UV 双通道丢弃、被拒岛、孔洞四计数、开放边界、QEx 回退、pack 前置、材质通道、输入丢面、`--cover-attempts` 封顶、`extract()` 单次性 |
| 已拒绝 | 越界直接报错退出，不改写 | `--assume-yield`、`--uv-margin`、`--uv-overlap-target`、`--feature-deg` |
| 仍静默 | 降级发生但没有可归因的输出 | 见 §3.4 |

三档的分界是**能不能从 JSON 复述**：只有前两档满足"只看报告就能解释这次运行"。

**FR2 判据说明**：本文按求解预测记。报告的 `budget` 块同时给出两侧——
`predictionError`/`predictionWithinTolerance` 对 `predicted`，
`deliveryError`/`deliveryWithinTolerance` 对 `actual`，
并用 `withinToleranceBasis:"delivery"` 声明既有键按哪一侧解释。
所以换判据只是换读哪个字段，不动代码；若改按交付面数记，矩阵要加 2 格、X 变 30，
而叶子消去仍是 6/10——判据不改变 §2.5 的结论。

### 3.4 仍静默的三条

| # | 属于 | 位置 | 现象 |
|---|---|---|---|
| D1 | 输出 | 0 UV 面积的面 | 改用 planar 投影，无计数 |
| D2 | 输入 | 小岛 target | 从 0 抬到 1，只体现为预算误差变大 |
| D3 | 库 | `clampBudgetEfficiency` | NaN/≤0 静默返回默认产出率；CLI 侧已由 `--assume-yield` 拒绝 |

三条都不在常规运行里静默发生：D1 只在零面积面，D2 只在极小岛，D3 只在嵌入方直接用库入口时。
D4 只在嵌入方直接用库入口时。

### 3.5 门的分工

一道门只有在**它需要的东西确实存在**的作业里才算数。判据是它 `requires` 声明的依赖：

| 作业 | 具备 | 缺 | 跑哪些 |
|---|---|---|---|
| `checks`（ubuntu，不构建） | python、go、numpy | **二进制** | sources、cli-spec、structure、manifest-verify、metrics、docs-consistency、gui |
| `build`（windows，构建后） | 二进制 | — | smoke、contract、glb-quads、bench-build、**anchors**；并再跑一次 docs-consistency |

这条分工由 `ci_runner` 表达：`anchors` 的 `requires` 含 `binary`，所以它是
`ci_runner: "binary"`，由 build 作业的 `--bin` 满足。放在 checks 里它只会 SKIP，
而 `--strict` 把 SKIP 判红——那是环境问题，不是几何回归。

`docs-consistency` 是特例：它的 B 段要二进制取 `--help`，缺失时 `check_docs` 报 **SKIP 而不是 FAIL**，
所以它在 checks 里是绿的、却没验到快照。build 作业因此把它**再跑一次**，那一次才真的比对。
这也是"登记"与"跑到"的区别：登记解决"删掉没人发现"，再跑一次解决"跑了但没测到"。

`gofmt` / `go vet` / `go test` 只在 `gui` 门里跑，不再作为裸 step 重复一遍——
重复的路径会让"这条检查是否被执行"变得不可判定。

---

## 4. 过程域：GUI

### 4.1 分解

GUI 有自己的 12 条 FR 与 12 个 DP，X = 41（28.5%）。列和里三个数字说明它的形状：

| DP | 列和 | 含义 |
|---|---|---|
| DP-G11 外部契约面 | **8** | 8 条 FR 的正确性落在 GUI 管不到的 C++ 上 |
| DP-G6 HTTP 面 | **7** | 路由/守卫/5 个 handler/SSE 挤在一处 |
| DP-G12 目录策略 `paths.go` | **0** | 零生产调用者，只被自己的测试调用 |

其余：DP-G2 knobs 与 DP-G4 作业状态机各 5，DP-G1 工作区与 DP-G7 前端各 4，DP-G3/G5/G9 各 2，
DP-G8/G10 各 1。完整 12×12 见 `audit/axiom/04-gui-domain.md`。

**DP-G11 = 8** 是本层唯一的结构性风险：任何 C++ 侧的契约改动，GUI 的八条承诺都可能同时失效，
而 GUI 侧测试只覆盖"表 ⊆ 契约"，不覆盖"CLI 真的这么行为"。

### 4.2 覆盖面

`Args()` 覆盖 **15** 个 flag，CLI 有 **73** 个（20.5%）。"GUI 是子集"是协议明说的设计，
所以 15/73 不是缺陷；缺陷是没有一条 FR 要求子集跟上，于是 CLI 新增 flag 时 GUI 不跟是
**零成本且不会被发现**的。

### 4.3 事件词汇

| 来源 | 类型 |
|---|---|
| 协议文档 | start、input、warning、progress、report、result、error |
| 真实 CLI | start、input、progress×N、warning、report、result；失败时 error；收到 SIGINT 时 abort |
| GUI `Parser` | 契约里的类型全部原样透传；progress 被节流并钳制到 0..1，result/error 触发 flush；未知类型降级为 log/raw |
| 替身 `fakecli` | 与协议一致 |

`abort` 是第 8 种：CLI 收到 SIGINT 时发它、再以 130 退出，manager 按退出码判终态，所以它只是诊断事件。

两类夹具固定在 `gui/internal/job/testdata/`：`protocol_open_grid.jsonl` 是真实 CLI 的一次完整运行
（start / input / progress×3 / 4 条 warning / report / result），`protocol_missing_input.jsonl` 是失败路径（error）。
`protocol_test.go` 断言"录制里出现的每一种 type 都不得被降级成 log/raw"——**这条断言在旧解析器上是红的**，
它守的正是"门绿了但缺口还在"这件事。

### 4.4 报告面覆盖

`result` 顶层 37 个键，GUI 的数据模型镜像其中 **7** 个（19%）。
`Result` 现在镜像 **10** 个顶层键（原有 6 个 + `budget`/`diagnostics`/`symmetry` 三块 + `deviation`），
三块里共 18 个叶子字段；其余 **27** 个键在 `ignoredResultKeys` 里**逐条带理由**声明不镜像。

这条边界由测试守：`report_coverage_test.go` 读 `testdata/*.jsonl` 里真实录制的 `result` 行，用反射取
`Result` 的 json tag 比对，出现"既没镜像也没声明"的键就失败并报
`result key "X" is neither mirrored by job.Result nor declared in ignoredResultKeys`；
反向也查（声明了但录制里没有、镜像了却没有录制即 tag 拼错、理由为空、重复声明）。
`TestResultKeyProblemsReportsANewBlock` 用一条注入的假录制证明它会报，不会空过。

---

## 5. 治理

### 5.1 门

| 项 | 值 |
|---|---|
| `manifest.json` 登记 | **18** 道（`ci: true` 13、local-only 5） |
| `--check-coverage` | **13/13**（python runner 与 binary runner 两条 live 调用） |
| `gui` 门 | `tools/gates/gochecks.py`：`gofmt -l .` 必须为空 → `go vet ./...` → `go test ./... -race`，全部在 `gui/` 下执行 |
| 仍保留的冗余 | `gates.yml` 里 gofmt/vet/test 三个裸 step 与 `gui` 门并存：删掉裸 step 不会红，删掉门表条目会红 |

一次运行报 pass/fail/skip/known_failure 四个计数；"登记与覆盖"是另一个口径，两者不能写在一行。

### 5.2 当前红

| 门/步骤 | 状态 | 原因 |
|---|---|---|
| sources / cli-spec / structure / manifest-verify | 绿 | — |
| docs-consistency | 绿（含 1 个 SKIP） | C 段有一份草稿文档不参与定位 |
| anchors | 绿 | 7 个用例的计数与面表逐字一致；v/vt/vn 以 1e-6 相对容差比连续量 |
| gui | 绿 | gofmt 空、vet 静、`test -race` 两包通过 |
| metrics | known_failure | 本机无 numpy |
| smoke / contract / glb-quads | 绿 | bench-build 需编译，未跑 |
| **CI 的 checks 作业** | 绿 | 需二进制的门不在这一组（§3.5）；本地因缺 numpy，`--strict` 会把 metrics 判红，CI 装了 numpy |

### 5.3 已知空洞

- `metrics` 需 numpy；4 道 local 门需仓库外 .obj 资产。
- `docs/` 被 `.gitignore` 第 82 行整体忽略，其中 6 个文件是 force-add 的——新文档放进去会静默消失。
- 已解决：`check_v16_contract.py` 的 `texelPerQuad>=16` 断言按 R22 撤销，改成与 `uv_accept.py` 同一条——
  `suggestedTexelRes16 >= requiredRes16Texel` 且落在 1024/1536/2048/4096 那条纹理阶梯上。两边现在说同一句话。
- GUI 域没有任何登记门。`format` 门是整树格式检查（`tools/format_check.py --all`），CI 侧 `development.yml` 跑同一个工具；它以前是 `ci/lint.sh` 的原地重写，改的是工作树而不是判据。

---

## 6. 待办

`P2-REFACTOR-PLAN.md` 的 F1–F12，以及之后补的四项——`format` 门改成真检查、提取器回退判据、
GUI 报告面与其守卫、`texelPerQuad>=16` 冲突——都已落地。F10 是"评估后不拆"，理由与数字在 §2.5。
排队中的架构项已经没有了；剩下的是 §5.3 记的运行环境缺口。

提取器的回退路径有断言：`qex_consistency` 的 fallback 三项要求门**确实触发**（`qexFallbackIslands >= 1`，否则断言是空的），
且这一路输出与强制 `AR_LEGACY_EXTRACT=1` 的那一路**逐字节相同**——回退必须是干净的替换，否则就是多出一种没人设计的网格。

矩阵的耦合与 §3.2 的信息量是结构性质，不是待办项。

---

## 7. 复现

### 7.1 只读

```powershell
python tools/check_boundaries.py .            # 79 files, 0 violation
python tools/gen_sources.py --check           # 36 sources
python tools/gen_cli_spec.py --check          # 73 flags / 55 pushed / 46 keys
python tools/check_docs.py
python tools/gates/run.py --check-coverage    # 18 / 13 / 13-13
python tools/gates/run.py --gate gui          # gofmt + vet + go test -race
python audit/triangulate.py --check           # 矩阵与 §2.3 的表逐格一致
python audit/axiom/probe_matrix_variants.py   # §2.5 的六组变体
cd gui; go vet ./...; go test ./... -race; gofmt -l .
```

### 7.2 会写文件的审计脚本

| 脚本 | 覆盖 |
|---|---|
| `audit/include_graph.py` | `audit/include_edges.json`（无条件写） |
| `audit/ringa_probe.py` | `audit/ringa_matrix.json` |
| `audit/efficiency_spread.py` | 2 个产物 |
| `ci/lint.sh` | **原地重写源码**（`clang-format -i`） |

要只读复跑，把输出重定向到 `build/`（已被 .gitignore 忽略）。

---

## 8. 证据

| 文件 | 内容 |
|---|---|
| `audit/axiom/01-dependent-domain.md` | include 图、文件级 SCC、R1–R8 余量 |
| `audit/axiom/02-functional-matrix.md` | 11×12 的独立重导与逐格证据（含 DP12"导出物化"、FR10 拆分方案） |
| `audit/axiom/03-information.md` | 配置面逐项、降级反例清单（该报告自成编号）、N 与 I |
| `audit/axiom/04-gui-domain.md` | GUI 12×12、5 个接口、参数表复核 |
| `audit/axiom/05-verification.md` | 门禁实跑真值、过期声明登记册、引用行号核验 |
| `audit/axiom/matrix.json` | §2.3 矩阵的单一真相；`triangulate.py --check` 拿它与文档比对 |
| `audit/triangulate.py` | 两个独立性检验；读 matrix.json，不硬编码 |
| `audit/axiom/probe_matrix_variants.py` | §2.5 的变体探针（含对照组） |
| `audit/architecture-audit-v1.md` | 更早一轮审计的原始证据 |
| `P2-REFACTOR-PLAN.md` | §6 的执行计划 |
