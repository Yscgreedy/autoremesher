# `audit/axiom/verify/` 证据说明

一句话：**这五份 JSON 是 `audit/axiom/matrix.json` 那 43 格的证据来源；改格子必须同时改这里。**

`ARCHITECTURE.md` §2.3 的表格与 `audit/axiom/matrix.json` 是同一张矩阵的两份拷贝，本目录回答第三个问题：**每一格凭什么这么填**。矩阵说「FR5 依赖 DP6」，本目录要说的是代码里哪条路径、怎么注入才能把它推翻、有没有门会看见它。

## 1. 五份文件的覆盖

按 FR 分组（不是按 DP），一份文件覆盖一到四行：

| 文件 | 覆盖的 FR 行 | `cells` | `extras` | `notes` | 逐格清单 |
| --- | --- | --- | --- | --- | --- |
| `fr1-fr2-fr3.json` | FR1 / FR2 / FR3 | 5 | 4 | 7 | FR1×DP1、FR2×DP2、FR2×DP11（`partial`）、FR3×DP3、FR3×DP5 |
| `fr4-fr6-fr7-fr8.json` | FR4 / FR6 / FR7 / FR8 | 9 | 3 | 6 | FR4×DP2、FR4×DP4、FR6×DP1、FR6×DP5、FR6×DP6、FR7×DP5、FR7×DP7、FR8×DP5、FR8×DP8 |
| `fr5.json` | FR5 | 4 | 4 | 8 | FR5×DP2、FR5×DP4、FR5×DP5、FR5×DP6 |
| `fr9.json` | FR9 | 5 | 3 | 7 | FR9×DP1、FR9×DP5、FR9×DP6、FR9×DP9、FR9×DP11 |
| `fr10.json` | FR10 | 5 | 3 | 7 | FR10×DP2、FR10×DP5、FR10×DP9、FR10×DP10、FR10×DP11 |
| **合计** | 10 行全覆盖 | **28** | **17** | 35 | 27 `confirmed` + 1 `partial` |

`cells` 合计 28 格，而矩阵有 43 格：**43 = 28 + 15**。差的 15 格先在 `extras` 里被实测出来，「文档标 ·、实际有依赖」，随后进了矩阵——它们列在第 3 节。

## 2. 一条 `cells` 记录的字段

| 字段 | 含义 |
| --- | --- |
| `fr` / `dp` | 这一格的行与列（`FR1`..`FR10` × `DP1`..`DP11`） |
| `marked` | 写这份文件时矩阵给它的符号：`X` / `D` / `C`（`·` 的格子不进 `cells`，进 `extras`） |
| `verdict` | 三档，见第 4 节 |
| `mechanism` | **为什么这条依赖必须存在**：从 DP 的实现走到 FR 的交付物/判据/契约面的代码路径，带行号 |
| `evidence` | `path:line` 列表，逐条可在该提交上打开 |
| `falsifier` | **怎么把它改坏**：改哪一行、改成什么、哪条判据会翻、实测会掉到多少。不是「可能受影响」，是一个具体注入 |
| `gate` | 这个格子被改动时，`tools/gates/manifest.json` 里哪个已登记门会变红；`none` = 没有门能看见它（门的射程缺口，不是这一格不重要） |

`notes` 是本组的口径分歧、实测数字与门的射程复盘：哪几格读法有争议（例如 FR2×DP11 记 `partial` 的两种读法）、哪些数字来自哪个 fixture、哪条判据其实没有门。

## 3. `extras`：文档标 · 但实测存在

每条 `extras` 回答的是「**矩阵说没有依赖，可我在代码里找到一条**」。字段只有 `fr`、`dp`、`reason`、`evidence`：`reason` 写清路径与实测数字，`evidence` 给行号；没有 `falsifier` 和 `gate`，因为它们还不是矩阵格子——按 §2.3 的 rule 判成格子时，才会升进 `cells`，同时补 `marked` / `verdict` / `falsifier` / `gate`。

`extras` 共 17 条，现状两类：

**已进矩阵（15 条，正好补上 43 − 28 那 15 格）**

| 文件 | 格子 | 矩阵现在的符号 |
| --- | --- | --- |
| `fr1-fr2-fr3.json` | FR2×DP9、FR2×DP10 | `D`、`X` |
| `fr4-fr6-fr7-fr8.json` | FR4×DP1、FR7×DP6、FR8×DP1 | `X` ×3 |
| `fr5.json` | FR5×DP1、FR5×DP3、FR5×DP9、FR5×DP10 | `X`、`X`、`D`、`X` |
| `fr9.json` | FR9×DP7、FR9×DP8、FR9×DP10 | `C` ×3 |
| `fr10.json` | FR10×DP1、FR10×DP6、FR10×DP8 | `X` ×2、`C` |

**仍是 `·`（2 条）**：FR2×DP6 与 FR2×DP8。它们只在「交付面数」读法下成立（封盖加面、镜像加面都进 `m_remeshedQuads`），而 §2.3 现行读法是求解预测 `|predicted − requested| ≤ tolerance`，所以矩阵按 rule 记 `·`；两条 `reason` 的第一句就是这么写的。按 `probe_matrix_variants.py` 的 (d) 读法（FR2 换成交付面数）时它们才是格子。

把 `cells` 的并集和 15 条已升级的 `extras` 合起来，与 `matrix.json` 里所有非 `·` 的格子**逐格相等**（28 + 15 − 2 = 41，无一重叠、无一遗漏）。减掉的两条是 `FR2×DP10` 与 `FR5×DP10`：它们的 `status` 是 `closed`，因为默认值已搬进核心常量，改契约表不再改行为（`gen_cli_spec.py` 的 `DEFAULT_TIES` 钉住这件事）。

## 4. `verdict` 三档

| 值 | 含义 | 对矩阵的动作 |
| --- | --- | --- |
| `confirmed` | 依赖成立：把 `falsifier` 描述的改动注进去，这一格的结论会翻 | 保留 |
| `partial` | 只在附加前提下成立，或只有一条腿通——`mechanism` 里必须写清哪一条腿不成立、哪一条成立 | 符号保留，但不能当强依赖引用；引用前先读 `mechanism` |
| `refuted` | 不成立，这一格不该在矩阵里 | 从 §2.3 与 `matrix.json` 同时删掉，并在这里留一条说明为什么删 |

现状：**27 `confirmed`、1 `partial`（FR2×DP11）、0 `refuted`**。`partial` 那一格的分歧点是「DP11 指 predicted 的口径，还是指标定参数 efficiency/tolerance」：前者确实成立，后者里 `tolerancePct` 没有路径、`efficiency` 只有二阶作用，故记 `partial`（详见该格 `mechanism`）。

## 5. `repo_head`

`repo_head` 是**这份文件里的数字与判读在哪个 commit 上测得**（短 SHA）。它不是「最后修改时间」，也不是「适用版本区间」，只说明一件事：`evidence` 里的 `file:line`、`falsifier` 里引用的常量、`notes` 里的实测数，都是相对这个提交成立的。

五份文件现在都记 `80a6e28`。HEAD 一旦离开这个提交，行号会漂、行为可能变：

- 引用 `evidence` 前，先确认该行在这个提交上确实是你以为的那句；
- 复核一格时，先在 `repo_head` 上跑一遍，再看它在 HEAD 上是否还成立；
- `repo_head` 不同的两份文件之间的格不能直接合并结论。

## 6. 这些文件与那 43 格的关系

**矩阵动一格，这里必须同一次提交里动**：

- 该格已在 `cells` 里 → 改 `mechanism` / `evidence` / `falsifier` 中至少一项，让它描述新的依赖强度（`X`→`D`、`X`→`C`、`→`·` 都是改强度，不是改笔误）；
- 该格原本是 `·` → 降级要留一条 `extras` 写清为什么现在判 `·`（找到的反例路径被哪次改动切断，或读法换了）；
- 新加的格子 → 补 `cells` 条目，必填 `falsifier`：写不出注入方法的格子，还没被验证过。

**没有门会自动检查这件事。** `matrix` 门（`python tools/gates/run.py --gate matrix`）只比 `matrix.json` 与 §2.3 这两份拷贝（逐格符号、三行列和、`filled_total` 与 `by_symbol`）；两份一起改错，它照样绿。本目录的配对是评审规则，不是自动断言——所以矩阵的每个符号都得能在这里找到一行 `falsifier`，否则它只是一个声称。

同族的另一道门 `matrix-variants`（`python audit/axiom/probe_matrix_variants.py --check`）守的是**口径**：同一批格子按 XC（41 格）/ X（33 格）/ XDC（43 格）三种符号集各读一遍、FR2 换成交付面数再读一遍、最后减掉 FR5×DP6 读一遍，前缀序在五种读法下都必须失败（a 1/10、b 2/10、c 1/10、d 1/10），并且减掉 FR5×DP6 也换不回叶子消去（e 0/10）。结论是：轴线上的判断不随符号集和 FR2 判据漂移；而 43 这个数不唯一——XDC 读法是 43 格，按交付面数读 FR2 也是 43 格（41 + DP6/DP8），但两批格子并不相同，所以引用「43」时必须说清是哪一种读法。格子由 `matrix` 钉住，读法由它钉住；`extras` 里那两条 FR2 行正是这两道门之间的接缝。
