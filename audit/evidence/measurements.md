# 机器可验证证据集（Lead 独立采集）

> 状态：2026-11 快照 / 对应 commit `2586725` / 历史记录

基线：commit `2586725`（docs(anchors): re-pin the regression anchors and record the round）
采集方式：`python audit/include_graph.py`、`python audit/counts.py`、`python tools/check_boundaries.py .`、`python tools/gen_sources.py --check`、`git log`、以及逐文件精读。

## E1 治理门实跑结果（当前树是绿的）

| 门 | 命令 | 输出 | 退出码 |
|---|---|---|---|
| 分层 + 预算棘轮 | `python tools/check_boundaries.py .` | `checked 72 files, 0 violation(s)` | 0 |
| 源清单一致性 | `python tools/gen_sources.py --check` | `up to date: 34 sources` | 0 |

结论：**声明的架构约束当前全部满足**。所以本报告要回答的不是"有没有违规"，而是"约束本身够不够"。

## E2 include 图（模块级，机器抽取）

```
base      -> base
geom      -> base, geom
numeric   -> base, numeric
field     -> base, field, geom, numeric
cover     -> base, cover, geom, numeric
param     -> base, cover, field, geom, numeric, param
extract   -> base, extract, geom
pipeline  -> base, extract, field, geom, param, pipeline
cli       -> base, geom, param, pipeline
```

- **向上 include（R2 违规）数量：0**。
- 全树去重后的 file→file include 边：**185 条**（72 个文件）。
- 层间跳跃值得注意的两处：`extract` 完全不依赖 `field`/`param`/`cover`（它只吃 geom）；`pipeline` 不直接依赖 `cover`（经 param 间接）。说明分层是**真的**，不是摆设。

## E3 内部头 fan-in（同模块跨 TU 共享接口）

> **勘误（pipeline 与 extract 两个审计独立给出）**：这些 `*_internal.h` **不含可变状态**（无 static、无 extern，只有常量、inline 纯函数与 POD）。真正跨 TU 共享的可变状态在**类成员**里：`QuadExtractor` 32 个成员被 10 个 TU 读写（`quadextractor.h` 619 行里约 200 行是状态与记账约定），`AutoRemesher` 95 个成员被 2 个 TU 读写。fan-in 的意义因此改为"**编译期接口面积**"：10 个 TU 共享同一组辅助与同一份 member 契约。我最初的"共享可变状态"表述已按证据修正。

| 头文件 | 行数 | 被几个 TU include | 使用者 |
|---|---|---|---|
| `src/core/extract/quadextractor_internal.h` | 356 | **10** | quadextractor.cpp, _collapses, _connections, _finalize, _holes, _merges, _optimize, _patterns, _surface, quadcreasesmoother.h |
| `src/core/param/uvcharts_internal.h` | 725 | 2 | uvcharts_pack.cpp, uvcharts_stats.cpp |
| `src/core/geom/meshmetrics_internal.h` | 596 | 2 | meshmetrics.cpp, meshmetrics_seams.cpp |
| `src/core/pipeline/autoremesher_internal.h` | 399 | 2 | autoremesher.cpp, autoremesher_prepare.cpp |

真正的耦合枢纽是 `quadextractor.h`（类定义 + 32 个成员）：10 个 TU 通过它操作同一个对象实例，而 R2 只管**跨模块**向上依赖，管不到这一层。

## E4 配置面计量（同一 FR 的 DP 冗余）

| 载体 | 位置 | 数量 |
|---|---|---|
| `AutoRemesher` setter | `src/core/pipeline/autoremesher.h` | **42** |
| `AutoRemesher` 私有成员 `m_*` | 同上 | **95** |
| CLI `Options` 字段 | `src/cli/cli_internal.h:73-...` | **67**（含 6 个 `*Set` 显式赋值哨兵） |
| CLI `--flag` 字面量 | `src/cli/cli_args.cpp` | **71** |
| 契约文件键 | `docs/cli-contract.json` | **72**（含 `plannedFlags`） |
| Go `Params` / `paramsWire` / `DefaultParams` | `gui/internal/job/params.go:29/116/51` | 16 / 16 / 16（三重定义） |
| benchmark 复制的 setter 调用 | `bench/main.cpp` | 14 |

同一个 FR（"一次可参数化的重网格运行"）至少被 **5 个 DP** 重复表达，没有任何一个是权威源。

## E5 单参数端到端触达点（以 `--uv-pack-repairs` 为例）

| # | 位置 | 作用 |
|---|---|---|
| 1 | `src/core/pipeline/autoremesher.h:325` | setter |
| 2 | `src/core/pipeline/autoremesher.h:692` | 成员，**默认 3** |
| 3 | `src/core/pipeline/autoremesher.cpp:1094` | 中继进 packer 调用 |
| 4 | `src/cli/cli_internal.h:153` | Options 字段，**默认 12**（注释写明"historical 3 passes 不够"） |
| 5 | `src/cli/cli_args.cpp:183` | help 文本 |
| 6 | `src/cli/cli_args.cpp:792-793` | 解析 |
| 7 | `src/cli/main.cpp:211` | 施加：`options.uvPackRepairs > 0 ? options.uvPackRepairs : 1`（**0→1 的语义改写**） |
| 8 | `src/cli/cli_report.cpp:824` | effective_params 回显 |
| 9 | `src/cli/cli_report.cpp:941` | 建议串 |
| 10 | `src/cli/cli_report.cpp:958` | 建议串 |
| 11 | `src/cli/cli_args.cpp:168` | 建议串 |
| 12 | `docs/cli-contract.json:157,257` | 契约 |
| 13 | `docs/cli-protocol.md:249,297` + `docs/cli-help.txt:36` | 文档 |

**同一开关 3 个不同默认值**（core 3 / CLI 12 / 文档"默认 12"）+ 一处语义改写（CLI 把 0 变成 1，而 core 里 0 是"沿用自身默认"）。**GUI 侧 0 处引用**：`grep -r uv-pack-repairs gui/` 无匹配 → GUI 用户永远拿不到这个能力，契约在 GUI 处已经漂移。

## E6 参数透传链（同一维度在 4 层重复声明）

`UsageIntent` 定义在 `src/core/field/motionguidance.h:34`，但被复制到：

- `src/core/param/parameterizer.h:101`（setter）/ `:158`（成员）
- `src/core/pipeline/autoremesher.h:158`（setter）/ `:738`（成员）
- `src/core/pipeline/autoremesher.cpp:478`（pipeline → parameterizer 逐个线程复制）
- `src/core/param/parameterizer.cpp:371-372`（转手给 `MotionGuidance::compute`）
- `src/cli/` 侧 `--intent` 解析后再 `setUsageIntent`

`faceMaterialIds` 同样在 geom(`surfacemesh.h:52`)、pipeline(`isotropicremesher.h:67`、`autoremesher.h:155`)、param(`parameterizer.h:98`) 四处各有一套 setter/成员；`skinningData` 在 pipeline 与 param 各存一份。

## E7 单个 pipeline 中转块（配置中继）

`src/core/pipeline/autoremesher.cpp:487-554` 是一段连续的 `if (thread.autoRemesher->m_X) thread.Y->setX(...)` 中继：**12 个开关**在这里手工搬运到 `Parameterizer` / `QuadExtractor`，其中 `m_sealClosedInputHoles` 还带 3 个 `m_inputStats` 的条件（L540-543）。任何新增开关都要在这里追加一行。

## E8 变更热点（git churn，含改名前的历史路径）

```
 25  src/AutoRemesher/quadextractor.cpp   -> 现 src/core/extract/quadextractor.cpp
 23  src/AutoRemesher/quadextractor.h
 22  src/cli/main.cpp
 21  src/core/pipeline/autoremesher.cpp
 19  src/AutoRemesher/autoremesher.cpp
 18  src/core/pipeline/autoremesher.h
 16  src/core/extract/quadextractor.cpp
 12  src/core/cover/quadparameterizer.cpp
```

热点与 E3/E4 指认的耦合枢纽完全重合：`quadextractor.*`、`autoremesher.*`、`cli/main.cpp`。

## E9 文档与代码的已知不一致

- `README.md` 架构表第一行写 core 在 `src/AutoRemesher`，实际是 `src/core/`（`src/AutoRemesher` 不存在）。
- `docs/cli-contract.json` 含 `plannedFlags` 键：契约里存在尚未实现的 flag 分区。

## E10 已完成的解耦动作（本轮审计的起点，不是结论）

`git log` 显示团队已经做过三轮：
- `113f155 refactor(core,cli): split the five giant files by pass family and drop the expired parameters`
- `1f631bd refactor(extract): retire six duplicate cleanup passes and verify creases against the source`
- `e293bd2 feat(field,param): globally optimal 4-RoSy cross field and a decoupled appearance UV unwrap`

这些是**按文件切分**的解耦，解决了 R8（文件行数）与可读性，但 E3/E5/E6/E7 证明**功能耦合面没有被触碰**。
