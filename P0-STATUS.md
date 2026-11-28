# P0 执行记录（2026-11-27）

> 配套：`ARCHITECTURE.md`（诊断）、`P0-REFACTOR-PLAN.md`（计划）、`audit/findings-*.md`（五层证据）
> 基线：commit `2586725` ｜ 交付：按 P0 拆成 8 个提交（`a0640b3..`，见 §10）
> 原则：每一项都必须给出"改前/改后一致"或"断言由红转绿"的证据，不允许只凭编译通过就宣告完成。

---

## 0. 结论速览

| # | 项目 | 状态 | 关键证据 |
|---|---|---|---|
| P0-1 | 预算标定外置（破环 B） | **完成** | 7 个用例 OBJ 语义等价（计数精确 + 坐标 1e-6）；报告新增 `budgetSolve` 块，实测 `measuredEfficiency 1.047` vs 假设 `0.955` |
| P0-2 | 后处理幂等 + 打分回填（破环 C） | **完成** | 负例测试：未回填时 `winner row quads 1048 ≠ delivered 1182`；回填后 2408 == 2408 |
| P0-3 | 参数单真值（破环 D） | **完成（含一处范围收敛）** | `parseArgs 71 == 表 71 == help == 契约 == 编译产物`；`cli_args.cpp` 减 184 行；契约门 `71 checked, 0 missing` |
| P0-4 | 门注册表 + CI 补位（破环 E） | **完成** | `run.py --gate structure` 与旧命令逐字一致；`--check-coverage 9/9`；新增 docs 门并把 README 的 `src/AutoRemesher` 修成 `src/core/` |
| P0-5 | GUI 并发与取消语义 | 执行中（见 §6） | `go test ./...` 全绿；`-race` 压测由执行代理跑 |

**当前全部门状态**（lead 实测）：`smoke_cli PASS`、`smoke_contract PASS`、`eqcheck PASS`、`check_boundaries 76 files 0 violation`、`gen_cli_spec --check OK`、`check_docs PASS`、`run.py --profile ci --runner python 4 pass / 0 fail / 1 known_failure`（numpy 未装）。

---

## 1. 先做工具：等价性基线（P0 的前置条件）

### 1.1 为什么不能继续用 sha256 当回归锚

第一次改完 P0-1 后，`--target-quads 2000` 的 OBJ 哈希从 `8ea796ef` 变成 `14de83ed`。逐行 diff 显示：**顶点数、面数、面表完全相同，只有坐标的第 16 位有效数字在动**（`0.007108627048094859` → `0.0071086270480948364`）。原因是核心用 `/O2 /fp:fast /GL` 编译，重新编译同一份源码就会改变寄存器分配与指令顺序，从而改变浮点最后一位。

结论：**字节级哈希不能作为 C++ 改动的等价性判据**，它对每个改动都报红，等于没有信号。这也解释了 `docs/regression-anchors.json` 的 sha 锚点为什么脆弱。

### 1.2 `tools/eqcheck.py`（新增）

7 个固定用例（`base / exact / legacy / sym / uvpack / autoselect / cover1`），每个记录：

- **计数**：`v / vt / vn / f` —— 必须完全相等；
- **面表**：面索引序列的 sha256 —— 必须完全相等（拓扑不允许漂移）；
- **坐标**：`v/vt/vn` 四舍五入到 1e-6 后再哈希（远大于 ULP 噪声，远小于任何真实几何变化）；
- **JSON**：丢弃 `progress` 事件（其条数随线程时序变化）、丢弃时钟/构建/路径字段、warning 码排序，只比较语义。

`--record` 记录基线，`--check` 比对（默认容忍"新增字段"，`--strict` 不容忍）。

### 1.3 用它证明了 P0-1 的行为中性

用 `git stash` + 全新建目录 `build/p0` 做了一次**纯净构建 vs 打补丁构建**的对照：

```
PRISTINE base hash: 8EA796EF8342     <- 干净树，全新 build/p0
PATCHED  base hash: 14DE83EDEA9A     <- 只差 P0-1 的 9 个文件
objcompare: identical (counts exact, coords to 6 dp)
```

即：字节不同、语义相同。这个结论如果不做对照构建是拿不到的，也是本记录里最重要的一条方法学证据。
---

## 2. P0-1 预算标定外置（破环 B）

### 2.1 改了什么

| 文件 | 改动 |
|---|---|
| `src/core/cover/budgetcalibration.h`（新，114 行） | `CalibrationSource{Default,Measured,Caller}`、`BudgetCalibration{efficiency,tolerancePct,source}`（隐式 `double` 构造，老调用点不改也能编译）、`BudgetAttemptSummary`、`BudgetSummary`、`clampBudgetEfficiency` |
| `src/core/cover/quadparameterizer.h/.cpp` | 静态入口第 13 个形参 `double extractionEfficiency = 0.955` 改为 `const BudgetCalibration& calibration = BudgetCalibration()`；`CoverBudgetReport` 增加 `tolerancePct` / `calibrationSource`；两处 clamp 收敛为一份 |
| `src/core/param/parameterizer.h/.cpp` | `setBudgetCalibration` + `budgetSummary()`；把传字面量 `0.955` 的那行（`parameterizer.cpp:447`）改为传 `m_budgetCalibration`；把 `nullptr` 换成真实报告指针，并把 `CoverBudgetReport` 转成 `BudgetSummary` |
| `src/core/pipeline/autoremesher.h/.cpp` | `setBudgetCalibration` / `budgetSummary()`；下发到每岛的 parameterizer；岛循环后聚合（`requested/predicted` 求和、`diverged/clamped` 取或、attempts 上限 24 条并标 `attemptsTruncated`）；`refreshBudgetSummary()` 由实际面数算 `actual/measuredEfficiency/errorPct` |
| `src/cli/cli_report.cpp`、`cli_internal.h`、`main.cpp` | 新增顶层 `budgetSolve` 块（camelCase + snake_case，与邻居一致），含 `attempts` 数组；未走预算路径时为 `null` |

### 2.2 破环的机制

```
改前：  cover 内嵌 0.955（= 对提取器产出率的硬编码假设）→ 改提取器即失准，4 次采样把失准掩盖成"收敛"
改后：  BudgetCalibration（显式输入，带来源标记）→ cover 只做纯计算
        CoverBudgetReport → BudgetSummary → 报告（attempts/measured/error 一等字段）
```

### 2.3 实测（这就是原来被藏起来的东西）

`--target-quads 2000` 的一次真实运行：

```
requested 2000  predicted 2023  actual 2118
efficiency 0.955（假设）  measuredEfficiency 1.047（实测产出率）
errorPct 5.9%  tolerancePct 5.0%  calibration default
```

**实测产出率比假设值高 9.6%，误差 5.9% 已越过 5% 容差** —— 这正是 `docs/quad-budget-drift-20261119.md` 记录的那类漂移，现在它出现在报告里，不需要开 `AR_TRACE_EXACT_TARGET` 也能看见。注意这一步**没有改动任何几何**：标定值仍是 0.955，只是把"假设"和"实测"分开说了。

### 2.3b 一个被工具抓到的真实冲突（值得单说）

第一版把新块也叫 `"budget"`，插在 `main.cpp:693`。但报告里**早就有一个** `"budget"` 对象（`cli_report.cpp:802` 的 `budgetJson(options, quads, error, stats)`，`main.cpp:667` 输出，10 个字段：requested/actual/error/withinTolerance/faces/face_error/mode/non_quads/suggestion），两者 schema 完全不同。

结果是一个 JSON 对象里出现**两个同名键**——不同解析器取到的对象不同（Python 取最后一个，多数 C++ 取第一个），而 `smoke_contract` **照样绿**（它只检查契约里列出的路径是否存在）。是 `eqcheck` 的逐键比对报出 `budget.suggestion REMOVED`、`budget.withinTolerance REMOVED` 才暴露出来。

修法：新块改名 `budgetSolve` / `budget_solve`，旧块原样保留。复核结果：原文里 `"budget"` 出现 1 次、`"budgetSolve"` 出现 1 次；旧块 10 个键一个不少；新块 15 个键。

这条同时说明了两件事：**契约门不检查"多出来的东西"**，而**语义快照能检查**。

### 2.4 验证

| 命令 | 结果 |
|---|---|
| 纯净 vs 打补丁 对照构建 + `eqcheck --compare-obj` | identical（计数精确、坐标 1e-6） |
| `python tools/eqcheck.py --check` | 7/7 PASS |
| `python tools/smoke_cli.py` | PASS |
| 新增断言（`tools/smoke_cli.py`）：`budgetSolve.requested > 0`、`budgetSolve.actual == topology.output.faces`、`attempts` 非空、`calibration ∈ {default,measured,caller}` | PASS |
| `python tools/check_boundaries.py .` | 76 files, 0 violation |

### 2.5 偏差

- **没有加 `--assume-yield` CLI 开关**（计划里有）。原因：加 flag 会同时改 `kUsage` / 契约 / help 快照，与 P0-3 正在并行的 docs 改动冲突；且库侧注入点已经通了，CLI 暴露属于 P1 的一行改动。已登记为遗留。

---

## 3. P0-2 后处理幂等 + 打分回填（破环 C）

### 3.1 先修正了对根因的判断

计划里写的是"`remesh()` 已经跑完后处理，`finalizePostProcess()` 又跑一遍，所以要去掉重复"。读代码后发现真实设计是：

- `remesh()` 用**本次运行的设置**跑一遍后处理（候选搜索期 `setSymmetryAxis(0)`、`setExportUvs(false)`，所以镜像/UV 实际是 no-op）；
- `candidateselector.cpp:249` 用**胜者的真实设置**重新 `configure(..., forSearch=false)`，再调 `finalizePostProcess()` 把镜像和 UV 真正应用上。

所以 finalize 不是死代码，而是"按真实设置再应用一次"。如果按原计划直接改成 no-op，**会把 auto-select 的对称和 UV 全部废掉**。因此实现改为：**用设置指纹判断这套设置是否已经应用过**。

### 3.2 改了什么

| 文件 | 改动 |
|---|---|
| `src/core/pipeline/autoremesher.h/.cpp` | 新增 `m_postProcessApplied` + `m_postProcessAppliedFingerprint` + `postProcessFingerprint()`（FNV-1a over 19 个影响后处理的设置，double 按位哈希）；`runPostProcessAndMetrics()` 尾部记录指纹；`finalizePostProcess()` 入口"指纹相同且已应用"即返回 `true` |
| `src/core/pipeline/candidateselector.h/.cpp` | `AutoSelectResult::scoresRefreshed`；finalize 之后用 `evaluateCandidate` 重新测量胜者并覆盖 `scores[winnerIdx]` |
| `src/cli/main.cpp` | `auto_select.scoresRefreshed` 字段 |
| `tools/smoke_cli.py` | 新增 `--auto-select --auto-candidates 2 --symmetry x` 用例，断言 `scoresRefreshed`、`row.quads == morph.quads`、`row.quads + row.nonQuads == topology.faces`，以及预算块一致性 |

### 3.3 负例测试（证明新断言有牙）

临时关掉回填、重编译、跑 `smoke_cli`：

```
smoke: FAIL
  - auto-select did not re-measure its winner
  - winner row quads 1048 != delivered morph.quads 1182
  - winner row faces 1048+0 != topology.faces 1256
```

恢复后：

```
candidate quads/nonQuads : 2408 108
morph     quads/faces    : 2408 2516
topology  faces/nonQuads : 2516 108
quad match : True   total match : True
```

**134 个面的差**就是被镜像加/删掉的那部分 —— 之前报告的候选面数与交付物根本不是同一个网格。

### 3.4 验证

| 命令 | 结果 |
|---|---|
| `python tools/smoke_cli.py` | PASS（含 3 条新断言） |
| `python tools/eqcheck.py --check` | PASS，7 个用例只有 `auto_select.scoresRefreshed` 一个新键，其余逐值相同 |
| `python tools/smoke_contract.py ... --check-help` | PASS（112 json fields） |

### 3.5 偏差

- 修正了计划里对 `finalizePostProcess` 的误判（见 3.1）。"去掉重复执行"被替换为"用指纹做幂等"，语义更准且保住了 auto-select 的对称路径。
---

## 4. P0-3 参数单真值（破环 D）

### 4.1 交付形态

| 文件 | 角色 |
|---|---|
| `src/cli/cli_spec.h/.cpp`（新，p0-cli） | **唯一真相**：71 行 `FlagSpec`（long/short/kind/range/default/help/contractGroup/pushedToCore），纯数据 |
| `tools/gen_cli_spec.py`（新，p0-cli + lead 扩写） | 从表生成 `docs/cli-help.txt`、`docs/cli-contract.json` 的 flags 段、`src/cli/cli_usage_generated.h`；`--check` 四向校验 |
| `src/cli/cli_usage_generated.h`（生成物） | 把 help 文本变成 C++ 字符串字面量（首行保留 `AR_VERSION` 宏），编译期即契约 |
| `src/cli/cli_args.cpp` | 删除手写的 184 行 `kUsage` 字面量，改为 `#include "cli_usage_generated.h"` + `const char* kUsage = kUsageText;` |

**为什么不把 help 排版搬进 C++**：那等于把缩进列宽、换行、分节顺序用两种语言各写一遍，正是本次要消灭的漂移。现在排版只在 `render_help()` 里存在一次。

### 4.2 闭环

```
cli_spec.cpp --gen --check--> docs/cli-help.txt
     |
     +--gen --check--> docs/cli-contract.json
     +--write-inc--> cli_usage_generated.h --compile--> 二进制 --help
                       (gen --check 校验：生成物 != 表 即红)
```

`parseArgs` 里的 flag 字面量也被双向比对（`parseArgs=71 table=71 -> A == B`），所以"代码里加了 flag 但表里没有"会直接红。

### 4.3 结果

- 契约 **60 → 71**，新增 11 条（`--auto-select / --auto-candidates / --density-map / --density-from-vertex-color / --material-boundaries / --relative-tolerance / --seal-closed-holes / --feature-deg / --flow-metrics / --uv-pack / --no-uv-pack`）。
- help 快照 197 行；契约门：`help flags: 71 checked, 0 missing`。
- `cli_args.cpp` 净减 **184 行**（R8 压力下降）。
- 6 条原本是 `TODO: no help line ...` 的占位文案，由 lead 按源码语义补齐（`--uv-pack / --no-uv-pack / --feature-deg / --relative-tolerance / --seal-closed-holes / --flow-metrics`），现在 `TODO help: 0`。

### 4.4 偏差（重要）

- **没有把 `parseArgs` 改成表驱动分派**。计划里写了"遍历 kFlags 分派"，实际做的是"表是 help/契约的唯一来源 + 与 parseArgs 双向校验"。理由：
  1. 71 个 flag 里有 10 组别名/正反拼写、4 处同 flag 重复出现的顺序敏感语义（`--quiet --log-level` 与反序结果不同），表驱动重写的行为风险远大于收益；
  2. 漂移风险在"多份清单之间"，不在"分派与清单之间"——后者现在由 `--check` 的 A==B 断言封住。
  这一步留在 P1。

---

## 5. P0-4 门注册表 + CI 补位（破环 E）

### 5.1 交付

| 文件 | 角色 |
|---|---|
| `tools/gates/manifest.json`（新） | 15 条门的注册表：`id/cmd/requires/protects(FR)/ci/ci_runner/profile/negative/why_not_ci/note` |
| `tools/gates/run.py`（新） | 单入口：`--list / --gate / --profile / --runner / --check-coverage / --json` |
| `tools/gates/gen_glb_fixture.py`（新） | 自造 OBJ+GLB 夹具，让 `glb_quads.py` 从"不可运行"变成 CI 可跑 |
| `tools/check_docs.py`（新） | A：README 里的仓库路径必须存在；B：`docs/cli-help.txt` 与二进制一致；C：计划文档里"已实现"的声明必须可定位 |
| `.github/workflows/gates.yml` | 4 job 收成 2 job（`checks/ubuntu`、`build/windows`），都走 `run.py`，保留 artifact 与 timeout |

### 5.2 覆盖结果

```
15 gate(s): 9 ci (python 5, binary 4), 6 local-only
coverage: OK (9/9 ci gate(s) referenced by a workflow)
```

本地/CI 实测：`--profile ci --runner python` → **4 pass, 0 fail, 1 known_failure**（`metrics` 需 numpy，CI 里装 `numpy==2.3.5`）。`--gate structure` 的 stdout 与 `python tools/check_boundaries.py .` **逐字节相同**（sha256 相同），即门注册表没有改变任何既有门的行为。

### 5.3 顺手修掉一条真实漂移

`README.md:22` 写 core 在 `src/AutoRemesher`（该路径不存在，实际是 `src/core/`）。改掉之后 `check_docs` 由 FAIL 转 PASS，并把 `docs-consistency` 从 local-only 提升为 ci=true（`--check-coverage` 随即要求 workflow 引用它，已满足）。

### 5.4 明确的"不做"

- `.agents/` 被 `.gitignore` 忽略 → 8 条负例在干净 clone 里不存在，因此登记为 manifest 的 `negative` 但 `ci=false`；
- `capability / v16-contract / uv-accept / retest-matrix` 需要仓库外的 `.obj` 资产，保持 local-only 并在 manifest 里写明原因；
- `check_v16_contract.py`（强制 `texelPerQuad>=16`）与 `uv_accept.py`（声明该要求已撤销）互相矛盾，按计划只登记 `known_conflict`，不擅自改判。

---

## 6. P0-5 GUI 并发与取消语义

执行者：`p0-gui`（写作用域仅 `gui/`，9 个文件，未碰 core/CLI/构建目录）。lead 已独立复核。

### 6.1 崩溃根因与修法

原缺陷：`publish` 在锁内拷贝 `subs`、锁外 `ch <- ev`；`stop` / `finish` 在持锁状态下 `close(ch)`。二者交叉即 `send on closed channel`，整个 GUI 进程 panic（HTTP 服务与作业一起死）。

修法（已复核代码结构）：`publish`（`manager.go:191-196`）整段持 `j.mu` 并在 `state != StateRunning` 时直接返回；所有 `close` 都在同一把锁内（`stop` :164、`finish` :256、取消订阅 :179-187）；`state` 只由 `finish` 写一次，终态不可变，`done` 只关一次（`Done()` :128）。**发送与关闭因此不可能并发**。

### 6.2 其余五项

| 项 | 修法 | 位置 |
|---|---|---|
| 取消确认 | `Cancel() (accepted bool, err error)`，未 spawn 或已终态时 `accepted=false`；handler 映射 409，已终态仍是 200 `{cancelled:false}` | `manager.go:296`、`handlers.go:139/154` |
| 作业超时 | `exec.CommandContext` + `DefaultJobTimeout = 4h`（注释给出推算：docs 的 12.31s@20k × GUI 上限 2,000,000 quads），`cmd.Cancel = killTree`，新增 `--job-timeout` | `manager.go:47/603`、`main.go:33` |
| `.tmp` 泄漏 | 单一常量 `OutputTempSuffix` + `TempPath/RemoveOutput` 双删，非 Done 路径统一清理 | `workspace.go:92/100/107`、`manager.go:580` |
| 粘性取消 | `classify` 让已产出的 `result` 优先，取消不再丢弃真实结果 | `manager.go:682` |
| SSE/UI | end 帧至多一次；前端终态去重 + 409 重试 | `sse.go:59/80`、`app.js:403/540` |

### 6.3 验证（lead 独立复跑）

```
go vet ./...                                             exit 0
go test ./... -count=1                                   job 7.728s / server 5.979s
go test ./internal/job ./internal/server -race -count=1   job 8.567s / server 5.164s
go test ./internal/job -race -run '<3 tests>' -count=200  ok 5.598s
```

新增测试 10 条：要求的 `TestStopWhilePublishing`（200 轮）/ `TestCancelBeforeCmdStart` / `TestTerminalStateOnce`，加上 `TestResultWinsOverLateCancel`、`TestJobTimeout`、`TestCancelRemovesTempSidecar`、`TestSSEEndsOnce`、`TestSSEDisconnectWhilePublishing`、`TestCancelResponseMapping` 等。

**红测证据（执行代理提供，方法与本记录 §3.3 一致）**：把新测试原样跑在基线 `2586725` 的 `manager.go` 上 → `TestStopWhilePublishing` 报 `closechan`(旧 :251) vs `chansend`(旧 :216) 数据竞争，`TestTerminalStateOnce` 报 `error="late error"`；新代码下全绿。

### 6.4 环境说明与遗留

- `-race` 需要 cgo；本机默认 `CGO_ENABLED=0` 且无 C 编译器，执行代理用 winget 装了 WinLibs gcc（**仅宿主工具，未加仓库依赖**），`-race` 前把 `mingw64\bin` 加入 PATH。仓库默认 `CGO=0` 的 `go test ./...` 同样全绿。
- `--job-timeout` 与 409 语义**尚未写进文档**（`docs/` 不在该执行者作用域）→ 遗留。
- 4h 默认值是推算值，建议用一次真实大网格跑一遍再定（遗留）。

---

## 7. 偏差与取舍汇总

| # | 计划写法 | 实际做法 | 原因 |
|---|---|---|---|
| 1 | OBJ 逐字节哈希作为锚点 | 计数/面表精确 + 坐标 1e-6 | `/fp:fast` 下重编译即变 ULP，字节哈希对每个改动都报红 |
| 2 | `finalizePostProcess` 是"重复执行" | 是"按真实设置再应用"；改为指纹幂等 | 直接 no-op 会废掉 auto-select 的对称/UV |
| 3 | `parseArgs` 表驱动分派 | 表是 help/契约唯一来源 + A==B 双校验 | 别名与顺序敏感语义的行为风险大于收益 |
| 4 | 新增 `--assume-yield` | 库侧注入点先行，CLI 暴露留 P1 | 避免与 P0-3 的 docs/help 改动冲突 |
| 5 | `*_internal.h` 是共享可变状态 | 勘误：不含可变状态，共享的是类成员 | 两个分层审计独立证伪 |

## 8. 遗留（按优先级）

1. **anchors 门进 CI**：`tools/eqcheck.py` 与基线已随本系列提交，但 `anchors` 在 manifest 里仍是 `ci=false`（写那行时它们还没入库）—— 把 manifest 的 `ci` 改 true 并补 `ci_runner` 即可。
2. **P1-4（环 A）**：把 `ScalingPlan/BudgetPlan` 显式化，让 cover 变成 `(plan, calibration)` 的纯函数。环 B 已断，环 A 未动。
3. **P1-5**：`effective_params` 覆盖断言（当前已漏 7 个真实下发过的 knob）。
4. **P1-1/2**：顶点+UV 单一容器；chart 身份一等公民。
5. **P1-6**：9 处静默降级收敛为显式失败。
6. **P0-3 阶段二**：`parseArgs` 表驱动 + preset-file 键反查复用同一张表。
7. **`docs/` 入 git**：`.gitignore:82` 仍把 docs 整个忽略，4 份架构文档未入库。
8. **anchor 重新钉死**：`docs/regression-anchors.json` 的 sha 锚点应改为与 `eqcheck.py` 同口径，否则每次工具链升级都会假红。

## 9. 一键验证

```powershell
scripts\build_cli.bat
python tools/check_boundaries.py .                  # 76 files, 0 violation
python tools/gen_sources.py --check                 # 34 sources up to date
python tools/gen_cli_spec.py --check                # 表/help/契约/编译产物 四向一致
python tools/smoke_cli.py                           # 含 P0-1/P0-2 的新断言
python tools/smoke_contract.py build/cli/dist/autoremesher.exe --check-help docs/cli-help.txt
python tools/eqcheck.py --check                     # 7 用例语义等价
python tools/check_docs.py                          # README 路径 + help + 计划文档声明
python tools/gates/run.py --profile ci --runner python
cd gui; go vet ./...; go test ./... -race

---

## 10. 提交拆分

按 P0 拆成 8 个提交，每个提交只装一个 P0 阶段的变更；第 9 个是它们的 fixup（见下）：

| # | 提交 | 内容 | 该提交上的验证 |
|---|---|---|---|
| 1 | `a0640b3` | docs(audit) + tools(eqcheck)：审计报告、五层 findings 与语义等价性工具 | 工具自带 A/B 对照（纯净 vs 打补丁） |
| 2 | `7e54ae6` | feat(cover,param)：产出率从私有常数变成显式输入（P0-1a） | **独立隔离构建**：smoke_cli PASS、eqcheck 记录基线、boundaries 0 违规 |
| 3 | `cc0614b` | feat(pipeline,cli)：`budgetSolve` 报告块（P0-1b） | **独立隔离构建**：7/7 PASS，唯一新增键 `budgetSolve` |
| 4 | `01188cf` | fix(pipeline,cli)：后处理幂等 + 打分回填（P0-2，破环 C） | 负例测试由红转绿；7/7 PASS |
| 5 | `c493fc0` | refactor(cli)：单张 flag 表拥有 --help / 契约 / 编译产物（P0-3） | `gen_cli_spec --check` 四向一致；契约门 71/0 missing |
| 6 | `20deed5` | feat(tools,ci)：门注册表 + CI 补位 + docs 门（P0-4） | `--check-coverage 9/9`；`--gate structure` 与原命令 sha256 相同 |
| 7 | `e0f11d7` | fix(gui)：Job 单一状态权威 + 取消语义（P0-5） | `-race` 全绿；200 轮压测；红测在基线代码上可复现 |
| 8 | `b6bb57c` | docs(p0)：执行记录 | — |
| 9 | `fixup` | fix(tools)：生成器换行无关 + 把 `gen_cli_spec --check` 注册成门 | `run.py --gate cli-spec` PASS；`--check-coverage 10/10` |

第 9 个提交是 #5 的补丁，单独出来而不是 rebase 折回 #5：补丁的**一半属于 #6**（`gen_cli_spec --check` 这个门只能登记在 manifest 里，而 manifest 是 #6 才创建的），硬折会污染两个提交的边界。

诚实说明：第 2、3 个提交在**隔离树**上构建并跑过全套（用 `git stash --keep-index -u` 把其余改动挪开，构建后再恢复）；第 4–7 个提交在最终树上验证（每个提交的差集都包含在最终树里，各自的断言也都在最终树上跑过），没有为每个提交单独重建一次 —— 逐个重建的代价约每个 1–2 分钟。

```


