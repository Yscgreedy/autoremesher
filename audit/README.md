# audit/ — 审计方法（唯一保留的审计文档）

> 状态：2026-12 / 与当前 `master` 工作树同步 / 当前有效

本目录只保留**审计方法**与**矩阵证据数据**。2026-11 至 2026-12 的逐轮审计报告（`architecture-audit-v1.md`、`findings-*.md`、`axiom/0*.md`、`reaudit/`、`review/`）已清理：它们引用的是旧文件名、旧 flag 与旧计数，继续保留只会被当成现状。需要原文时从历史提交取：

```bash
git log --oneline --before=2026-12-14 -- audit/reaudit audit/review
git show <commit>:audit/reaudit/05-ad.md
```

## 1. 还剩什么

| 路径 | 是什么 | 谁能改 |
| --- | --- | --- |
| `axiom/matrix.json` | FR × DP 设计矩阵的**单一真相**（94 格，14 FR × 16 DP） | 与 `ARCHITECTURE.md` §4.3 同一次提交里改 |
| `axiom/verify/*.json` | 每一格的 `evidence` / `falsifier` / `gate`（六份，按 FR 分组） | 改矩阵格时同步改对应条目 |
| `triangulate.py` | `matrix.json` 与 §4.3 表格逐格比对 + 独立性检验 | 方法本身变了才改 |
| `axiom/probe_matrix_variants.py` | 同一批格子在不同读法下的前缀/叶子判定 | 同上 |
| `include_graph.py` | include 图导出（默认写 `build/include_edges.json`） | 只读工具 |
| `fixtures/` | 其他脚本引用的固定输入 | 由生成脚本写 |

## 2. 矩阵怎么来的

**FR** 是治理/交付承诺（1–10 见 `tools/gates/manifest.json` 的 `fr_legend`；11–14 是资产管线：glTF 保真、蒙皮迁移、PBR 烘焙、LOD）。**DP** 是被改动的实现面（16 列，见 `matrix.json` 的 `dp`）。

填一格的四步：

1. **写机制**：从 DP 的实现点走到 FR 的交付物/判据/契约面，路径要能在当前树上打开。
2. **写注入**：改哪一行、改成什么，会让这一格的结论翻；写不出注入的格子还没被验证过。
3. **写门**：改这一格时 `tools/gates/manifest.json` 里哪道门会红；`none` 表示没有门能看见它（射程缺口，不是不重要）。
4. **定符号**：`X` = 改该 DP 会破坏该 FR；`D` = 弱依赖/只在附加前提下成立；`C` = 约束关系而非依赖；`·` = 无依赖（不进 `cells`）。

`verdict` 三档：`confirmed`（注入后结论翻）、`partial`（只有一条腿成立，`mechanism` 里写清哪条不成立）、`refuted`（不该在矩阵里，从 §4.3 与 `matrix.json` 一起删并留说明）。

## 3. 证据 JSON 的字段

`cells` 每条：`fr` / `dp` / `marked`（写这份文件时矩阵的符号）/ `verdict` / `mechanism`（为什么这条依赖必须存在，带行号）/ `evidence`（`path:line` 列表）/ `falsifier`（具体注入与预期翻转）/ `gate`（哪道门能看见）。

`extras` 每条：`fr` / `dp` / `reason` / `evidence` —— 回答「矩阵标 `·`，但代码里确实有一条路径」。判成格子时才升进 `cells` 并补齐其余字段。每份文件带 `repo_head`（短 SHA）：`cells` 和 `extras` 的 `evidence` 与 `falsifier` 行号与该提交绑定。

这里的 `repo_head` 标记源码引用的校对版本，不是重新执行历史实验的声明。`notes` 保留原始审计记录，其中的行号、计数和实测结果属于当时版本。历史 `marked` 和 `extras` 反映记录当时的分类，最新符号以 `matrix.json` 为准。更新时使用**会保留在目标分支历史中的提交**；不能用 squash 后消失的功能分支提交。CI 使用 `fetch-depth: 0`；浅克隆缺少证据祖先时先运行 `git fetch --unshallow`。

## 4. 怎么验

```bash
python3 audit/triangulate.py --check                 # matrix.json vs ARCHITECTURE §4.3
python3 audit/axiom/probe_matrix_variants.py --check # 三种符号集 + FR2 换读法
python3 tools/gates/run.py --gate matrix --gate matrix-variants
```

`matrix` 门逐格比对 `matrix.json` 与 §4.3，同时对 `axiom/verify/*.json` 做证据完整性校验：`repo_head` 必须能被 `git` 解析为 commit 且是当前 HEAD 的祖先（`git merge-base --is-ancestor`）；`cells`/`extras` 的 `evidence` 与 `falsifier` 中的 `path:line` 引用（含 `path:line-line`、逗号/斜杠分隔的多个行号等写法）必须指向存在的文件，且每个行号在 `1..文件行数` 内；缺失文件、越界引用会列出文件/条目位置并使门失败。`matrix.json` 与 §4.3 的逐格比对保持不变；「每格都有 `falsifier`」仍是评审规则。`matrix-variants` 守的是读法：XC / XDC / 只认 X 三种符号集各读一遍，FR2 换成交付面数再读一遍，前缀序在每种读法下都必须失败，且减掉 FR5×DP6 也换不回叶子消去。引用「94 格」时必须说清是哪种读法。

## 5. 什么时候算过期

一份审计算过期，只要出现任一条：

- 它引用的文件名、flag、环境变量、门 id 在当前树上已经找不到（这是本次清理的直接原因：`--no-graded-holes`、`cover/budgetcalibration.h`、`quad_metrics.py`、`paths_test.go` 都已不存在）；
- 它写的计数（门数、flag 数、源文件数、模块数、矩阵格数）与当前树不一致；
- `repo_head` 不是当前 HEAD 的祖先，或 `evidence` / `falsifier` 中的行号在当前树越界（`matrix` 门直接报错并列出位置）。

过期后的处理不是“再写一份报告”，而是：按第 2 节重填受影响的格子，改 `matrix.json` + §4.3 + `verify/*.json`，跑第 4 节两条命令。**本目录不再追加叙述性报告。**
