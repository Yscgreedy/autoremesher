# P2 修复计划（并行）

> 依据：[`ARCHITECTURE.md`](ARCHITECTURE.md) §8 的剩余路线 + 2026-11-28 公理化重审。
> 基线：工作树 `b069ba2` + batch-1（21 个已改文件 + `tools/batch1_checks.py`）。
> 编号 F1–F12；三条并行工作流 A/B/C，**写作用域互不重叠**。

## 0. 编排原则

1. **一个写作用域只有一个 owner**。A 独占 C++ 与生成物，B 独占 `gui/`，C 独占 `tools/`+`ci/`+`audit/`。
2. **生成物只有一个写入者**：`docs/cli-help.txt`、`docs/cli-contract.json`、
   `src/cli/cli_usage_generated.h`、`cmake/core_sources.cmake` 由 A 用
   `python tools/gen_cli_spec.py --write` 与 `python tools/gen_sources.py` 生成，其他人不得手改。
3. **不新增公开 API 变更**：`--help` 的 73 个拼写、43 个 setter、CLI 已消费的 JSON 块是冻结面。
   新增字段只能**追加**，不得改名或改语义。
4. 每个工作流收口必须贴出它跑过的命令与 exit code，没跑的写"未跑 + 原因"。

## 1. 修复项

| # | 问题（证据） | 做什么 | 改动面 | 验证 |
|---|---|---|---|---|
| **F1** | `autoremesher.cpp` **1499/1500**，R8 余量 1 行（`check_boundaries.py:283`） | 把 `postProcessFingerprint()` 这一段自包含代码抽到新 TU `autoremesher_fingerprint.cpp`，腾出 ~30 行 | `src/core/pipeline/autoremesher.cpp`、新 TU、`cmake/core_sources.cmake`（生成） | `check_boundaries` 绿；新文件行数 < 1500 |
| **F2** | `anchors` 门提交钉死：`VOLATILE` 漏 `describe`，基线存了 `v1.2.0-r6r10-11-g2586725`（`eqcheck.py:35-40`、`eqcheck_baseline.json:119` 等 7 处） | `VOLATILE` 加 `"describe"` | `tools/eqcheck.py` | `python tools/eqcheck.py --check` **exit 0** |
| **F3** | `gofmt -l .` 列 8 个文件；gofmt/vet/test 是裸 step，删掉不红（`gates.yml:63-77`；manifest 无 go 项） | 新增 `tools/gates/gochecks.py` + manifest 条目 `gui` | `tools/gates/gochecks.py`、`tools/gates/manifest.json`；**格式化在 B 做** | `run.py --gate gui` 绿；`--check-coverage` 仍 OK |
| **F4** | **D1**：chart 分区整轮清空无计数无告警（`autoremesher.cpp:698/886/898-899`） | 加 `chartsInferred` 计数 + `chart_partition_dropped` 告警 | `autoremesher.{h,cpp}`、`cli_report.cpp`、`main.cpp` | `AR_LEGACY_UV=1` 运行后 JSON 出现该计数与告警 |
| **F5** | **D2**：参数化失败的岛整体消失（`:548` 无 else；`refused` 只由 `extract()` 置位 `:580`） | 加 `islandsParameterizeFailed` 计数 + `island_parameterize_failed` 告警 | 同上 | 同路径可观测；无法造病态岛时以单测/纸面证明并注明 |
| **F6** | `--target-quads 0`→1、`--auto-candidates 99`→6、`--feature-deg` 护栏比核心宽（`cli_args.cpp:242,496,625`） | 越界即拒绝（exit 1 + stderr），与 `--assume-yield` 同策略；或回写 requested/allowed | `cli_args.cpp`、`cli_spec.cpp` 的 range 文案 | 三个越界值各 exit 1；合法值不受影响 |
| **F7** | `budget.withinTolerance` 算在**交付面数**上，与 ARCHITECTURE §1.2-3 选定的**求解预测**定义不一致（`cli_report.cpp:942-980`） | 追加 `predictionError` / `deliveryError` 两族字段，`withinTolerance` 注明基于哪一侧 | `cli_report.cpp`、`main.cpp`、（生成）`docs/cli-contract.json` | JSON 同时出现两侧误差；契约 `--check` 绿 |
| **F8** | GUI `Parser` 只认 5 种事件，`input`/`warning` 降级为 raw（`stream.go:141-160`）；`app.js:409-455` 无分支；替身 `fakecli` 测不到 | 补两个分支 + 用真实 CLI 输出做 testdata + 断言"每种协议类型都产生非 raw 事件" | `gui/internal/job/stream.go`、`gui/web/app.js`、`gui/internal/job/*_test.go`、testdata | `go test ./... -race` 绿；新断言在旧代码上应红（需说明如何验证） |
| **F9** | `audit/triangulate.py:12-23` 把矩阵写成字面量，检验在自证 | 矩阵移到 `audit/axiom/matrix.json`，脚本读它；加"json == ARCHITECTURE §3.2 表"的一致性检查 | `audit/triangulate.py`、`audit/axiom/matrix.json`、新检查脚本 | `triangulate.py` 输出与今日一致（V0 24 格 / T1 1/10 / T2 10/10） |
| **F10** | FR10 把"契约"与"选优"压在一行，是环 C 的根因（ARCHITECTURE §3.7） | 文档层拆成 FR10/FR11 | `ARCHITECTURE.md`（lead 做） | 与 02 号报告的 2/5 分配一致 |
| **F11** | DP5 名下两套实现（`QExExtractor` 1387 行 vs `QuadExtractor`），无一致性门 | 新工具 `tools/qex_consistency.py` + manifest 条目 | `tools/`（第三批） | 同输入两路径的面表差异被量化 |
| **F12** | CI 的 `go test` 无 `-race`（`gates.yml:77`） | 加 `-race` | `ci/gates.yml` | 与 F3 同一个 `gui` 门覆盖 |

## 2. 并行编排

| 流 | 项 | 写作用域 | 依赖 |
|---|---|---|---|
| **A**（C++ 与生成物） | F1, F4, F5, F6, F7 + 生成物重生成 + 构建 | `src/core/pipeline/`、`src/cli/`、`cmake/`、`docs/cli-*` | 无（唯一 C++ 构建者） |
| **B**（GUI） | F8 + `gofmt -w`（F3 的一半） | `gui/` | 无 |
| **C**（工具与门禁） | F2, F3（manifest+gochecks）, F9, F12 | `tools/`、`ci/`、`audit/` | F3 的绿灯依赖 B 的 gofmt |
| **lead** | F10 + 文档同步 + 终检 + 集成 | `ARCHITECTURE.md`、`P2-*` | 收 A/B/C |

**顺序约束**（唯一的硬依赖）：C 的 `gui` 门在 B 完成 `gofmt` 前会红。允许先登记、后变绿；
终检由 lead 在 B 收口后跑一次 `run.py --gate gui` 确认。

## 3. 验收（lead 在三条流收口后统一跑）

```powershell
python tools/check_boundaries.py .            # 77+1 文件，0 violation，autoremesher.cpp < 1500
python tools/gen_sources.py --check           # 新 TU 已登记
python tools/gen_cli_spec.py --check          # 73 flags（或 F7/F6 后的新数）四向一致
python tools/eqcheck.py --check               # 现在必须 exit 0（F2）
python tools/gates/run.py --gate gui          # gofmt/vet/test 绿（F3）
python tools/gates/run.py --profile ci --runner python
python tools/gates/run.py --check-coverage    # 17/12 或新的分母
python tools/smoke_cli.py; python tools/smoke_contract.py build/cli/dist/autoremesher.exe --check-help docs/cli-help.txt
python tools/batch1_checks.py build/cli/dist/autoremesher.exe
cd gui; go vet ./...; go test ./... -race; gofmt -l .
python audit/axiom/probe_matrix_variants.py   # 矩阵未变则输出应与本文表一致
```

## 4. 回滚

- 每条流独立提交面：A 只改 `src/`+`docs/`+`cmake/`，B 只改 `gui/`，C 只改 `tools/`+`ci/`+`audit/`。
- 任何一项验证失败且 30 分钟内修不好 → **撤销该项**（`git checkout -- <files>`），保留其余，
  并在 `P2-STATUS.md` 记"未完成 + 原因"。不允许多项带伤收工。
- F1 若抽 TU 导致构建失败，退路是按 `check_boundaries.py` docstring 的设计抬高棘轮：
  `tools/boundary_baseline.json` 的 `r8_exempt_files` 加 `pipeline/autoremesher.cpp`（显式、可复审的一行 diff），
  并在此记明这是权宜。

## 5. 不做的事

- 不追求矩阵三角化（§3.4 六变体一致失败，结构性质）。
- 不动 FR2 的判据（已定；换判据只影响 §3.3-a 的 2 格）。
- 不合并 `QExExtractor` 与 `QuadExtractor`（F11 只做可观测，不做替换）。
- 不改 `--help` 拼写、不改 setter 签名。
