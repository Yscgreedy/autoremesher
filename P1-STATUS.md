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
