# P0 重构计划（可执行版）

> 配套报告：`ARCHITECTURE.md`（诊断与论证）
> 基线 commit：`2586725` ｜ 目标：**先破环**（公理一），不回退任何已发布输出
> 完成定义（DoD）：§5 的统一验收清单全部通过，且依赖图上不存在闭路径

---

## 0. 计划总览

| # | 名称 | 消除 | 改动文件数 | 估算 | 可并行性 | 风险 |
|---|---|---|---|---|---|---|
| P0-1 | 预算标定外置 | **环 B**（预算 ↔ 提取产出率） | 5 | 1.5 人日 | 独立 | 中（影响预算精度） |
| P0-2 | 后处理幂等 + 打分回填 | **环 C**（打分 ↔ 交付物） | 3 | 2 人日 | 独立 | 中（影响字节锚点） |
| P0-3 | 参数单真值（FlagSpec） | **环 D**（契约 ↔ 帮助） | 4 + 生成物 | 3 人日 | 独立 | 低（可逐字节比对） |
| P0-4 | 门注册表 + CI 补位 | **环 E**（CI 自守护） | 3 | 1 人日 | 与 P0-3 有依赖 | 低 |
| P0-5 | GUI 崩溃与取消语义 | 并发缺陷（进程级 panic） | 4 | 1.5 人日 | 独立 | 中（并发） |

**执行顺序建议**：P0-1 与 P0-2 先做（都在 core，同一回归基线，可串行提交）；P0-4 依赖 P0-3 的 spec 落地后再接；P0-5 全程可并行（Go 侧，与 C++ 无写冲突）。
**写作用域划分**（多代理并行时用）：P0-1 = `src/core/{cover,param,pipeline}/` + `src/cli/cli_report.cpp`；P0-2 = `src/core/pipeline/{autoremesher.cpp,candidateselector.cpp}`；P0-3 = `src/cli/` + `tools/gen_cli_spec.py` + `docs/`；P0-4 = `tools/gates/` + `.github/`；P0-5 = `gui/`。五者互不重叠。

---

## P0-1 预算标定外置（破环 B）

### 1.1 现状与证据

| 事实 | 位置 |
|---|---|
| 预算预测公式用"提取产出率"常数：`predicted = (uvArea − boundaryLoss) · efficiency` | `quadparameterizer.cpp:1213`、`:1265` |
| 常数 `0.955` 在 3 处声明为默认值，并在**唯一调用点**以字面量重写一次 | `quadparameterizer.h:62/99/123`、`param/parameterizer.cpp:447` |
| 注释自认它是"标定旋钮"而非算法属性 | `quadparameterizer.h:69-71` |
| `setExtractionEfficiency` / `m_extractionEfficiency` **全仓无调用者**（实例路径是死路） | `quadparameterizer.h:71-72,123`；`grep` 仅命中本文件 |
| 4 次采样的诊断结构 `CoverBudgetReport` **被计算、保存、然后丢弃**（`budgetReport()` 消费者 = 0） | `quadparameterizer.h:60-67,80` |
| 因为上一条，只能靠环境变量看采样：`AR_TRACE_EXACT_TARGET` 打印每次 attempt | `quadparameterizer.cpp:1215-1221` |
| 该耦合已产生两次实测账单：+64%（`docs/quad-budget-drift-20261119.md:59-89`）、上一代 +157%（`quadparameterizer.cpp:1160-1163`） | — |
| 用户可见的口径来自另一条路径：`budget_err_pct` 取自 morph 度量，不是 cover 的采样 | `cli_report.cpp:663` |

### 1.2 目标形态（解耦 DP）

```
现在：  DP2(cover) ──内嵌 0.955──▶ 隐含 DP5(提取器) 的行为      ← 环
目标：  DP5 ──实测──▶ BudgetCalibration ──显式输入──▶ DP2       ← 单向
        DP2 ──CoverBudgetReport──▶ RunReport ──▶ CLI/门禁       ← 单向
```

新增两个契约对象（都放在合适的最低层，避免向上依赖）：

```cpp
// src/core/cover/budgetcalibration.h（cover 层，POD，无行为）
struct BudgetCalibration {
    double efficiency = 0.955;      // 从 0.5..1.2，沿用 clampExtractionEfficiency
    double tolerancePct = 5.0;      // 验收容差；超了就是"标定过期"
    enum class Source { Default, Measured, Caller } source = Source::Default;
};
```

### 1.3 改动清单（按顺序）

| 步 | 文件 | 改动 |
|---|---|---|
| 1 | `src/core/cover/budgetcalibration.h`（新） | 上述 POD + `clamp` 校验；仅 `#include <cstddef>` |
| 2 | `src/core/cover/quadparameterizer.h` | 静态入口的 `extractionEfficiency` 形参改为 `const BudgetCalibration&`（**保留同名默认实参重载**以兼容）；`CoverBudgetReport` 增加 `measuredEfficiency` 与 `tolerancePct` |
| 3 | `src/core/param/parameterizer.h` | 新增 `setBudgetCalibration(const BudgetCalibration&)` + 成员（默认值 = 现在的 0.955，保证零行为变化） |
| 4 | `src/core/param/parameterizer.cpp:442-447` | 把字面量 `0.955` 换成 `m_budgetCalibration` |
| 5 | `src/core/param/parameterizer.h`（getter） | 新增 `const CoverBudgetReport& budgetReport() const` 透传（现在只到 cover 内部） |
| 6 | `src/core/pipeline/autoremesher.h/.cpp` | 新增 `setBudgetCalibration`；在 relay 段（`:487-554` 附近）下发；在 island 循环后聚合 `m_budgetReport` |
| 7 | `src/cli/cli_report.cpp` | 新增 `"budget":{ "requested", "predicted", "actual", "err_pct", "calibrated_efficiency", "tolerance_pct", "attempts":[…], "diverged", "clamped" }`；新增建议码 `budget_calibrated` |
| 8 | `src/cli/cli_args.cpp` | 可选新增 `--assume-yield F`（不写则维持 default，零行为变化） |

### 1.4 MVP 边界

- **必须不动**：`AutoRemesher` 的 42 个 setter 签名、`remesh()/finalizePostProcess()`、`docs/cli-contract.json` 里已有的 60 个 flag、`CoverBudgetReport` 已有字段名（只增不改）。
- **可以改**：`quadparameterizer.h` 的 16 参静态入口——但**必须留一个接收 `double` 的重载**，否则 `bench` 与第三方调用会断。
- **不做**：不引入真正的两遍法（内存/时间翻倍）；不把预算承诺移到 selector（那是 P1-4）。

### 1.5 回归与验收

```powershell
# 1) 等价性：默认路径必须逐字节相同
python tools/smoke_cli.py
python tools/smoke_contract.py --check-help
# 2) 锚点（三组 sha）
#    docs/regression-anchors.json 的 head_clean / body_vox / body_quad_15k
# 3) 新增断言
#    a. 未传 --assume-yield 时：JSON 的 budget.calibrated_efficiency == 0.955
#    b. 传 --assume-yield 0.90 时：predicted 变化，而 topology.faces 的变化幅度 <= tolerance
#    c. 关闭 AR_TRACE_EXACT_TARGET 时，budget.attempts 长度仍 == 实际采样次数（诊断不再依赖环境变量）
```

**通过标准**：1) 全部绿；2) 三组 sha 不变；3) a/b/c 三条断言成立；4) `grep 0.955 src/core` 只剩 `budgetcalibration.h` 一处。

### 1.6 风险与回退

- 风险：把 `budgetReport` 接出会改变 `Parameterizer` 的对象尺寸与生命周期（它在 island 线程里构造）。缓解：只加一个成员 + const 引用 getter，不涉及所有权。
- 回退：单 commit 可回退；新增字段全为附加，旧消费者无感。

---

## P0-2 后处理幂等 + 打分回填（破环 C）

### 2.1 现状与证据

| 事实 | 位置 |
|---|---|
| `remesh()` 内已调用 `runPostProcessAndMetrics()` | `autoremesher.cpp:914` |
| `finalizePostProcess()` 再调用一次（无"已应用"标记） | `:1241-1242` |
| 镜像会破坏性覆盖四个数组（`m_remeshedVertices/Quads/FaceUvs/VertexUvs`） | `:1138-1146` |
| `mirrorHalf` 签名缺 `materialIds` → 镜像后材质数组与面数组不等长 | `meshsymmetry.h:78-82`、`cli_mesh_io.cpp:598-599` |
| 候选分数是**值拷贝**，冻结在 finalize 之前 | `candidateselector.h:65-69`、`candidateselector.cpp:249-250` |
| CLI 因此输出两套口径：快照（`auto_select.candidates[].quads`）与实测（`budget_err_pct`） | `main.cpp:731-751`、`cli_report.cpp:662` |
| 搜索期关掉对称与 UV；胜者重配后 finalize | `main.cpp:204,219` |

### 2.2 目标形态

```
现在：  remesh ──后处理──▶ 交付物
                    finalize ──后处理（再跑一次）──▶ 交付物'   ≠ 交付物
        打分基于 remesh 后状态，报告混合两个网格

目标：  PostProcessPolicy（值对象，声明要做什么）
        PostProcessApplied（记录已做什么，幂等）
        finalize = "补齐未应用的步骤"
        AutoSelectResult.scores[winner] 在 finalize 后**回填**
```

### 2.3 改动清单

| 步 | 文件 | 改动 |
|---|---|---|
| 1 | `src/core/pipeline/postprocess.h`（新） | `struct PostProcessPolicy { bool symmetry, uvPack, twistRelax, metrics; };` + `struct PostProcessApplied { uint32_t mask; }` + `enum class PostStep { Mirror, UvPack, TwistRelax, Metrics }` |
| 2 | `src/core/pipeline/autoremesher.h` | 新增 `const PostProcessApplied& postProcessApplied() const`；私有成员 `m_postProcessApplied` |
| 3 | `autoremesher.cpp:1099-1146` | `runPostProcessAndMetrics()` 入口改为"对未应用的步骤执行并置位"；镜像前判 `Applied::Mirror` |
| 4 | `autoremesher.cpp:1198-1244` | `finalizePostProcess()` 改为调用同一函数（幂等）；保留原返回值语义 |
| 5 | `autoremesher.h`（对称段） | `mirrorHalf` 增加 `const std::vector<int>* materialIds` 形参（默认 `nullptr` = 现行为）；镜像后同步重排 `m_remeshedFaceMaterialIds` |
| 6 | `candidateselector.cpp:246-250` | finalize 之后重新 `evaluateCandidate` 并**覆盖** `scores[winner]`；在 `AutoSelectResult` 增加 `bool scoresRefreshed` |
| 7 | `src/cli/main.cpp:731-751` | 输出 `candidates[winner]` 时加 `"scores_refreshed": true`；缺字段时消费者可判断口径 |

### 2.4 MVP 边界

- **必须不动**：`remesh()`/`finalizePostProcess()` 的签名与返回类型；`AutoSelectResult` 已有字段；`--symmetry` 的三个模式语义。
- **可以改**：`mirrorHalf` 的形参（加可选尾参）；`CandidateScore` 只增字段。
- **不做**：不把 `remesh()`（989 行）拆成多段服务（P2）；不改搜索期的 `setSymmetryAxis(0)` 策略（那是产品决策，不是架构债）。

### 2.5 回归与验收

```powershell
# 等价性
python tools/smoke_cli.py ; python tools/smoke_contract.py --check-help
# 锚点三组 sha 不变；且新增 --symmetry x 用例
# 新增断言
#   a. auto_select.candidates[winner].quads == topology.faces        （现在会红）
#   b. remesh(); remesh.finalizePostProcess(); finalizePostProcess() 字节相同（幂等）
#   c. --symmetry x --material-boundaries：写出文件的 usemtl 组数 > 0 且 == remeshedFaceMaterialIds 的去重数
```

**通过标准**：a 由红转绿；b 成立；c 成立；锚点 sha 不变。

---

## P0-3 参数单真值：FlagSpec（破环 D）

### 3.1 现状与证据

- 5 份 flag 清单：解析器 71 / `kUsage` 69 / `cli-help.txt` 67 / `cli-contract.json` 60 / Go 12（`audit/findings-cli.md` §5.2）。
- "代码有、契约无"= **11 个**；其中 2 个连 `--help` 都没有（`--feature-deg`、`--flow-metrics`）。
- "下发 42 个 setter、回显 34 个键"，已漏 7 个真实下发过的 knob。
- 同一个映射写两遍：`cli_args.cpp:602-616`（flag→字段）与 `:422-436`（preset-file 键→字段）。

### 3.2 目标形态

```cpp
// src/cli/cli_spec.h —— 唯一真相，无行为
struct FlagSpec {
    const char* longName;      // "--sharp-edge"
    const char* shortName;     // "-s" 或 nullptr
    Kind kind;                 // Bool / Int / Double / String / Enum / Path
    const char* range;         // "0..180" 或 nullptr
    const char* defaultValue;  // "60"
    const char* help;          // 单行
    const char* contractGroup; // "geometry" / "uv" / "output" ...
    bool pushedToCore;         // 是否下发到 AutoRemesher（用于 P1-5 断言）
};
extern const FlagSpec kFlags[];
extern const size_t kFlagCount;
```

生成物：`--help`（替换 `kUsage`）、`docs/cli-help.txt`、`docs/cli-contract.json` 的 `flags` 段。

### 3.3 改动清单

| 步 | 文件 | 改动 |
|---|---|---|
| 1 | `src/cli/cli_spec.h/.cpp`（新） | 71 条 `FlagSpec`，逐条对照 `parseArgs` 抄写（这是纯搬移，不加新 flag） |
| 2 | `tools/gen_cli_spec.py`（新） | 从 `cli_spec.cpp` 生成 help 文本 + contract `flags` 段；`--write` / `--check` 两模式 |
| 3 | `src/cli/cli_args.cpp` | `parseArgs` 改为遍历 `kFlags` 分派；`kUsage` 改为运行时生成（保持逐字节一致）；preset-file 键反查复用 `kFlags` |
| 4 | `CMakeLists.txt:101-105` | 加 `cli_spec.cpp` 到 `autoremesher` 目标 |
| 5 | `tools/smoke_contract.py` | 新增反向断言：`parseArgs ⊆ spec`、`spec ⊆ contract`、`pushedToCore ⊆ effective_params` |

### 3.4 MVP 边界

- **必须不动**：71 个拼写（含 7 个 `--no-*` 与别名的语义）、退出码、所有既有 flag 的解析行为。
- **不做**：不顺手统一大小写、不改默认值、不删别名（那会让下游脚本断）。
- 对 11 个"代码有契约无"的处理：**先登记进 spec**（同一 commit），不改变行为；是否保留它们的"隐形"属性由产品定。

### 3.5 回归与验收

```powershell
python tools/gen_cli_spec.py --check     # 生成物与仓库内文件一致
git diff --exit-code docs/cli-help.txt   # 空 diff（逐字节）
python tools/smoke_contract.py --check-help
# 新增断言（当前会红 → 修完后绿）
python -c "..."  # parseArgs ⊆ spec ⊆ contract
```

**通过标准**：help 空 diff；71 个拼写全部可由 spec 解析；三条子集断言成立。

---

## P0-4 门注册表 + CI 补位（破环 E）

### 4.1 现状与证据

- 9 道门不在 CI；4 道能力验收门（`capability_gate`、`check_v16_contract`、`uv_accept`、`retest_matrix`）在 `.github/workflows` 里 **0 命中**。
- `gates.yml:36` 一行可关掉 R1–R8 全部守护，无任何自检会报警。
- 文档一致性 **0 道门**；18/25 行的"已实现"声明已漂移。
- 两道门互相矛盾（`check_v16_contract.py:194` 强制 `texelPerQuad>=16`，`uv_accept.py:10-15` 声明该要求已撤销）。

### 4.2 目标形态

```json
// tools/gates/manifest.json
[{"id":"structure","cmd":["python","tools/check_boundaries.py","."],
  "requires":["python"],"protects":["FR-1","FR-2","FR-3"],
  "negative":".agents/gate_negative.sh","ci":true,"profile":["ci","local"]}]
```

`tools/gates/run.py` 单入口：`--profile ci|local|all`、`--gate ID`、`--list`、校验"manifest 有但 CI 未引用"。

### 4.3 改动清单

| 步 | 文件 | 改动 |
|---|---|---|
| 1 | `tools/gates/manifest.json`（新） | 14 条门（9 个现存的 + 4 个能力门 + 1 个新增 `docs-consistency`） |
| 2 | `tools/gates/run.py`（新） | 单入口、依赖检查、负例执行、覆盖自检 |
| 3 | `.github/workflows/gates.yml` | 两个 job 合并为 `run.py --profile ci`；保留 artifact 上传 |
| 4 | `tools/check_docs.py`（新） | 断言：README 里的路径存在、`cli-help.txt` 与生成物一致、4 份计划文档的"已实现"条目在代码中可定位 |

### 4.4 MVP 边界

- **必须不动**：任何门脚本的内部逻辑与退出码（只做编排）。
- **不做**：不修 `check_v16_contract` 与 `uv_accept` 的矛盾（那是产品决策，登记为 manifest 的 `known_conflict` 字段并让 `run.py` 明确报告）。

### 4.5 回归与验收

```powershell
python tools/gates/run.py --gate structure   # exit 0，输出与 check_boundaries.py 逐字一致
python tools/gates/run.py --list             # 14 条，标注 ci/local 与 protects
python tools/gates/run.py --check-coverage   # "manifest 有但 CI 未引用" → 非零退出
```

**通过标准**：上述三条成立；`gates.yml` 删除任一条目会被 `--check-coverage` 拦下。

---

## P0-5 GUI 崩溃与取消语义

### 5.1 现状与证据

| 事实 | 位置 |
|---|---|
| `stop()` 在持锁状态下 `close(ch)` | `manager.go:159-166` |
| `publish()` 在锁内拷贝 `subs`、锁外 `ch <- ev` | `:209-219` |
| 上述两者交叉即 `send on closed channel` → 整个进程 panic | 推导自上一行；现有测试抓不到（`server_test.go:312`、`manager_test.go:53`） |
| 取消无确认：`cmd==nil` 时静默成功 | `:272-274` |
| `cancelling` 粘性标志会把已产出的 result 判成 cancelled | `:555-558` |
| 无作业超时；`exec.Command` 无 `context` | `:496` |
| 取消后漏 `.tmp`（CLI 先写 `.tmp` 再 rename） | `workspace.go:97-102`、`cli_mesh_io.cpp:504-512` |

### 5.2 目标形态

- `Job` 是唯一状态权威（`state` 只由 `finish()` 写一次，终态不可变）；
- 订阅通道由 **Job 单方关闭**，发送方用 `select { case ch <- ev: case <-j.done: }`，永不 panic；
- `Cancel() (accepted bool, err error)`：无进程可取消时返回 `accepted=false`；
- `exec.CommandContext` + 可配置超时。

### 5.3 改动清单

| 步 | 文件 | 改动 |
|---|---|---|
| 1 | `gui/internal/job/manager.go` | 引入 `done chan struct{}`；`publish` 改用 `select`；`stop` 先 `close(done)` 再清理；`Cancel` 返回 `accepted` |
| 2 | `gui/internal/job/stream.go` | 订阅者 `select` on `done` |
| 3 | `gui/internal/server/handlers.go:120-147` | 根据 `accepted` 返回 409/202，而不是无条件 200 |
| 4 | `gui/internal/server/sse.go:35-76` | 终态事件只发一次（由 `finish` 触发） |
| 5 | `gui/web/app.js:424-438` | 处理 409；终态去重 |
| 6 | `gui/internal/job/manager_test.go` | 新增 `TestStopWhilePublishing`（`-race` ×200）、`TestCancelBeforeCmdStart`、`TestTerminalStateOnce` |

### 5.4 MVP 边界

- **必须不动**：`Snapshot` / `Event` 的 JSON 字段名、HTTP 状态码语义（除取消的新增 409）、现有 15 个测试。
- **不做**：不引入消息总线；不改 CLI 侧的 `.tmp` 协议（P1）。

### 5.5 回归与验收

```powershell
cd gui; go vet ./...; go test ./... -race -count=1
# 新增
go test ./internal/job -race -run 'TestStopWhilePublishing|TestCancelBeforeCmdStart|TestTerminalStateOnce' -count=200
```

**通过标准**：全绿且 `-race` 200 次无 panic；取消一个未启动的作业返回 409。

---

## 5. 统一完成定义（DoD）

全部满足才算 P0 完成：

1. **环**：依赖图检查（可用 §4.2 的脚本模式）显示 P0 三条环（B / C / D/E）消失；环 A 明确登记为 P1-4 的遗留项并写进 `docs/`。
2. **等价性**：`docs/regression-anchors.json` 三组 sha 不变；`smoke_cli`、`smoke_contract`、`go test` 全绿。
3. **新增断言由红转绿**：`candidates[winner].quads == topology.faces`、`parseArgs ⊆ spec ⊆ contract`、`budget.attempts` 不依赖环境变量、`-race` 200 次无 panic。
4. **信息量指标**：新增 knob 触达点 13 → 3；flag 清单 5 → 1；行为型环境变量 4 → 3（P1 再降到 1）。
5. **可回退**：5 个 P0 各自可独立 revert，无跨项强耦合。

## 6. 提交粒度建议

| commit | 内容 | 验证 |
|---|---|---|
| 1 | `cover/budgetcalibration.h` + `quadparameterizer` 接收策略对象（行为不变） | 全绿 |
| 2 | `param/parameterizer` 接入 + pipeline 中继 + 报告字段 | 全绿 + 新断言 a/b |
| 3 | `postprocess.h` + 幂等化（行为不变） | 全绿 + 幂等断言 |
| 4 | 镜像材质参数 + 打分回填 | 全绿 + 断言 a/b/c |
| 5 | `cli_spec` 搬移（行为不变） | help 空 diff |
| 6 | 生成器 + 契约重生成 + 三条子集断言 | 全绿 + 新断言 |
| 7 | 门注册表 + CI 合并 + docs 门 | `run.py` 三条命令 |
| 8 | GUI 并发修复 | `-race` ×200 |

每个 commit 都要求"行为不变"或"断言从红转绿"，不允许混合。
