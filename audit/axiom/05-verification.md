# 05 · 独立核验：门禁实跑真值与过期声明登记册

> 状态：2026-11 快照 / 对应工作树（`b069ba2` + 未提交改动） / 历史记录

> 核验员：verifier（task-5）。原则：**不相信其他 agent，也不相信现有文档**；只登记本机在本次会话中真实执行过的命令、退出码与输出行。
> 所有命令在 `E:\AI\autoremesher` 下以 PowerShell（`pwsh`）执行；未触发任何编译（cmake/msbuild 一次都没跑），未改动工作树。

---

## 0. 基线更正：被核验的对象是**工作树**，不是 HEAD

这一点必须先钉死，否则下面所有数字都会被读错。

| 事实 | 实测命令 | 输出 |
|---|---|---|
| HEAD | `git rev-parse HEAD` | `b069ba2deee1289f901a642caad72e6195b12b96`，exit 0 |
| HEAD 提交时间/标题 | `git log -1 --format="%h %ad %s" --date=iso` | `b069ba2 2026-11-27 13:17:09 +0800 docs(batch-b): four knobs that disagreed with themselves, one of them a real defect` |
| 距基线 f2caa27 的提交数 | `git rev-list --count f2caa27..HEAD` | `21` |
| 工作树脏度 | `git status --porcelain=v1` | **22 个 ` M` + 1 个 `??` = 23 行**（`?? tools/batch1_checks.py`） |
| 被测二进制 | 文件时间 | `build/cli/dist/autoremesher.exe` 2026-11-27 16:52，晚于 HEAD 提交 13:17 |
| 二进制自述版本 | `eqcheck --check` 输出 | `v1.2.0-r6r10-51-gb069ba2-dirty`——**带 `-dirty` 后缀，即由脏工作树构建** |

22 个已修改文件（lead 简报写的是 21 个，我实测多一个；差异不影响结论，登记以备核对）：`audit/include_edges.json`、`docs/cli-contract.json`、`docs/cli-help.txt`、`docs/cli-protocol.md`、`src/cli/{cli_args.cpp,cli_internal.h,cli_mesh_io.cpp,cli_report.cpp,cli_spec.cpp,cli_usage_generated.h,main.cpp}`、`src/core/cover/budgetcalibration.h`、`src/core/extract/{quadextractor.cpp,quadextractor.h,quadextractor_finalize.cpp,quadextractor_holes.cpp}`、`src/core/param/parameterizer.cpp`、`src/core/pipeline/{autoremesher.cpp,autoremesher.h,candidateselector.cpp,candidateselector.h}`、`tools/gen_cli_spec.py`。

**后果一（对全文）**：ARCHITECTURE.md 第 7 行写"基线提交 `f2caa27`｜数字全部可用 §8 的命令复跑｜引用行号取自同一提交"。实测：被复跑的树是 `b069ba2 + 22 个未提交改动`，既不是 f2caa27，也不是 HEAD。所有"HEAD 实跑"的表述应改写为"工作树实跑（HEAD b069ba2 + 22 个未提交文件）"，并说明二进制是 `-dirty` 构建。

**后果二（对 §0.3）**：文档 §0.3 的标题是"当前验证（HEAD 实跑，全绿）"。在本文基线上，这一行**至少有两处不成立**（`anchors` 门 FAIL；`gofmt` 8 个文件未格式化，会让 CI 的 checks 作业变红，见 §1-E9/E12）。

---

## 1. 实跑真值表（本会话真实执行）

> 说明：`tools/gates/run.py` 的子进程 stdout/stderr 是原样继承的，所以下面"关键输出行"就是门脚本自己的输出。

| # | 命令 | exit | 关键输出行（原文） | 结论 |
|---|---|---|---|---|
| E1 | `python tools/gen_sources.py --check` | **0** | `up to date: 34 sources` | pass |
| E2 | `python tools/gen_cli_spec.py --check` | **0** | `spec: 73 flags in 3 help sections (version 1.2.0)` / `kinds: Bool=35, Int=6, Double=14, String=0, Enum=12, Path=6, Counter=0` / `pushedToCore: 55 of 73` / `TODO help ...: 0` / `completeness: parseArgs=73 table=73 -> A == B` / `help: generated == docs/cli-help.txt (211 line(s), 15110 byte(s))` / `effective_params: 55 pushed flag(s) covered by 46 echoed key(s)` / `usage-include: generated == src/cli/cli_usage_generated.h (220 line(s))` / `contract: flags == docs/cli-contract.json (73 entries)` / `gen_cli_spec: OK` | pass |
| E3 | `python tools/check_boundaries.py .` | **0** | `checked 77 files, 0 violation(s)` | pass |
| E4 | `python tools/build_manifest.py --verify` | **0** | `manifest: 2 snapshot(s), 0 problem(s)` | pass |
| E5 | `python tools/check_docs.py` | **0** | `A: 5 deleted, 17 ok` / `B: 1 ok` / `C: 1 SKIP, 4 ok` / `check_docs: 0 failure(s), 1 skip(s) -- PASS` | pass（含 1 skip） |
| E6 | `python tools/eqcheck.py --check` | **1** | `eqcheck: FAIL`；7 个用例全部只报同一条差异：`base.json[1].build.describe 'v1.2.0-r6r10-11-g2586725' -> 'v1.2.0-r6r10-51-gb069ba2-dirty'`（exact/legacy/sym/uvpack/autoselect/cover1 同）；每个用例的 `v= f= uv=` 计数行全部一致 | **fail** |
| E7 | `python tools/gates/run.py --profile ci --runner python` | **1** | `7 gate(s) selected`：sources PASS 0.3s / cli-spec PASS 0.4s / structure PASS 1.0s / manifest-verify PASS 0.6s / **metrics KNOWN_FAILURE `numpy is not installed`** / docs-consistency PASS 0.7s / **anchors FAIL 8.2s** → `stopped at anchors (fail fast)`，因此**没有打印汇总行** | fail（5 pass / 1 known_failure / 1 fail） |
| E8 | `python tools/gates/run.py --gate smoke --gate contract --gate glb-quads --bin build/cli/dist/autoremesher.exe` | **0** | `smoke: PASS` / `contract: 73 checked, 0 missing / 23 round(s) declared / help snapshot: docs/cli-help.txt matches / json fields: 112 checked / contract: PASS` / `glb-fixture: PASS (AR_quads reproduces the OBJ face list)`，`delta : 0.0000 pp`，`face list identical: yes`，faces 2118 quads 2118 / `3 pass, 0 fail, 0 skip, 0 known_failure` | pass |
| E9 | `python tools/gates/run.py --check-coverage` | **0** | `manifest: 16 gate(s), 11 ci=true, 5 local-only` / 2 条 live invocation：`gates.yml:62`（`--profile ci --runner python`）、`gates.yml:109`（`--profile ci --runner binary`）/ `coverage: OK (11/11 ci gate(s) referenced by a workflow)` | pass |
| E10 | `python tools/gates/run.py --profile ci --runner binary` 中的 **bench-build** | — | **未执行（skipped）**：该门 `requires: [cmake, tbb-static-lib]`，两者在本机都存在（`cmake.exe` 在 PATH、`build/tbb/tbb_static.lib` 存在），一旦选择就会真的执行 `cmake -S bench -B build/gates-tmp/bench` + `cmake --build`。按本次审查"严禁重编译"的规则**主动不选它** | skipped（理由：禁止重编译） |
| E11 | `cd gui; gofmt -l .` | **0**（go fmt 自身退出码恒 0） | **列出 8 个未格式化文件**：`cmd\autoremesher-gui\main.go`、`internal\job\{manager.go,manager_test.go,stream.go,workspace.go}`、`internal\server\{handlers.go,server_test.go,sse.go}` | **CI 会红**（`gates.yml:63-71` 判断输出非空即 `exit 1`） |
| E12 | `cd gui; go vet ./...` / `go test ./...` / `go test ./... -race` | **0 / 0 / 0** | `go version go1.27.0 windows/amd64`；`ok autoremesher-gui/internal/job 16.863s`、`ok autoremesher-gui/internal/server 15.796s`；`-race`：`job 20.168s`、`server 12.259s` | pass |
| E13 | `python tools/batch1_checks.py build\cli\dist\autoremesher.exe`（lead 追加要求） | **0** | `batch1: PASS`，逐块实测值见 §6.1 | pass |
| E14 | `python audit/include_graph.py`（**以补丁方式把输出改到 `os.devnull` 后执行**，见 §7 说明） | **0** | `upward edges (R2 violations) 0` / `total distinct file edges: 190` / `edges between non-base modules: 17` / fan-in：`quadextractor_internal.h 10`、`meshmetrics_internal.h 2`、`uvcharts_internal.h 2`、`autoremesher_internal.h 2` | pass（数字与文档不符，见 §3） |
| E15 | `python audit/triangulate.py` | **0** | `placed 1/10, triangularisable = False` / `eliminated 10/10 rows` / `remaining rows: none` / `verdict: acyclic unique-owner order exists (decoupled, not strictly lower triangular)` | pass（与 §3.3 引文逐字一致） |
| E16 | `python audit/counts.py` | **0** | `autoremesher.h: setters=43, unique m_ members=101` / `cli Options fields: 70` / `cli_args.cpp distinct --flag string literals: 73` / `cli-contract.json ... total keys: 77` | pass（数字与文档不符，见 §3） |

### 1.1 E6 的性质：eqcheck 是一个**绑定提交号**的门，任何新提交都会红

`tools/eqcheck.py:35-40` 的 `VOLATILE` 集合剔除了 `commit`/`version`/`built`/`build_time` 等，但**没有剔除 `describe`**；`scrub()`（`:88-93`）按 key 名递归剔除，于是结果事件里的 `build.describe` 参与比较。而基线文件里记录的正是记录时刻的 `git describe`：

- `tools/eqcheck_baseline.json:119`（另有 737/1349/1969/2552/3172 等 7 处）：`"describe": "v1.2.0-r6r10-11-g2586725"`
- 当前二进制：`v1.2.0-r6r10-51-gb069ba2-dirty`

这不是"几何回归"：7 个用例的 `v/f/uv` 计数与面表全部逐字相同，唯一差异是版本串。**结论**：`anchors` 门目前只能在一个提交（2586725）上是绿的；它是**提交钉死**的，不是**语义等价**的。要么把 `describe` 加进 `VOLATILE`，要么文档不能再把它当作随提交演进的回归门（§6.1 称它"7 用例语义等价"，与实测不符）。

---

## 2. §0.3「当前验证（HEAD 实跑，全绿）」逐行对照

| §0.3 原文（行号 = ARCHITECTURE.md） | 实测 | 结论 |
|---|---|---|
| L45 `check_boundaries 76 files, 0 violation` | `checked 77 files, 0 violation(s)`（E3） | **数字过期**（76→77）；判定 pass |
| L46 `gen_sources --check 34 sources up to date` | `up to date: 34 sources`（E1） | pass |
| L47 `gen_cli_spec --check ... effective_params 54/44` | `pushedToCore: 55 of 73`、`55 pushed flag(s) covered by 46 echoed key(s)`（E2） | **数字过期**（54/44 → 55/46）；判定 pass |
| L48 `smoke_cli PASS（…预算块、winner 一致性、effective_params、diagnostics、材质）` | `smoke: PASS`（E8）。断言确实存在：`smoke_cli.py:249-292`（winner 重测 / budgetSolve 的 requested/actual/attempts/calibration）、`:292-304`（effective_params 键）、`:318-335`（diagnostics）、`:354-384`（材质组） | pass |
| L49 `smoke_contract PASS 71 flags / 0 missing / 112 json fields` | `73 checked, 0 missing` / `json fields: 112 checked` / `23 round(s) declared`（E8） | **flag 数过期**（71→73）；112 ✓；判定 pass |
| L50 `eqcheck --check PASS 7 个用例（计数精确 + 面表精确 + 坐标 1e-6）` | `eqcheck: FAIL`，exit 1；7 个用例的计数/面表确实精确一致，唯一差异是 `build.describe`（E6） | **fail**（"全绿"不成立） |
| L51 `check_docs PASS` | `check_docs: 0 failure(s), 1 skip(s) -- PASS`（E5） | pass（**但含 1 个 skip**，原文未提） |
| L52 `gates --profile ci 7 pass / 0 fail / 1 known_failure（metrics 需 numpy）` | 没有任何一种选择能复现这一行：`--profile ci` 选 11 道，`--profile ci --runner python` 选 7 道。python runner 实测 5 pass / 1 fail / 1 known_failure（E7）。7+0+1=8 既不是 11 也不是 7 | **fail + 口径错误**（详见 §4.1） |
| L53 `gates --check-coverage 11/11` | `coverage: OK (11/11 ci gate(s) referenced by a workflow)`，exit 0（E9） | pass |
| L54 `go test -race job / server 全绿` | `go test ./... -race` exit 0，job/server 均 ok（E12） | pass |

**§0.3 总判定：9 行里 2 行不成立（L50 fail、L52 fail 且口径错），4 行数字过期，1 行漏记 skip。标题"全绿"必须撤下。**

---

## 3. 过期声明登记册

> 判定口径：**过期** = 数字/事实在本次基线上可复现地不同；**口径错** = 不是数字漂移而是表述本身不成立；**待定义** = 文档没给统计口径，无法判定真伪。

### 3.1 §0.2 四行指标表（任务点名要求覆盖）

| 位置 | 原断言 | 实测 | 判定 |
|---|---|---|---|
| L27 | 模块依赖：**76 个文件**、0 条向上边、**188 条去重文件边**、17 条非 base 模块边 | `check_boundaries`：**77 files**；`include_graph`：向上边 **0** ✓、去重文件边 **190**、非 base 模块边 **17** ✓（E3/E14） | 过期（76→77、188→190） |
| L28 | 功能矩阵：叶子消去法 **10/10** 全通；前缀三角化不可行 | `triangulate.py`：`eliminated 10/10 rows`、`placed 1/10, triangularisable = False`（E15） | pass |
| L29 | 信息公理：**"5 处已定位"**，最贵的只剩 4 项 | 无法复现"5"的来源：§5.1 的自述是"7 条最贵的里 6 条已处理"，§5.3 是"0 处静默"，§7 的路线表里 6 项已全部划掉。三处口径互相打架（见 §4.2） | **口径错/待定义** |
| L36 | 参数清单：5 份手写（71/69/67/60/12）→ **1 份表 + 3 份生成物** | 1 份表 = `cli_spec.cpp`；3 份生成物 = `docs/cli-help.txt` + `docs/cli-contract.json` + `src/cli/cli_usage_generated.h`，`gen_cli_spec --check` 四向一致 ✓（E2） | "1+3" pass（前半"5 份手写"是历史，不可复跑） |
| L37 | 静默降级：9 处 → **1 处** | §5.1 L263 写 **0 处静默**（"9 → 1 → 0"），§5.3 L282 也写 **0 处** | **文档内自相矛盾**（1 vs 0） |
| L38 | 治理门：8 道（9 道不在 CI）→ **16 道，11 道进 CI**，覆盖自检 **11/11** | `manifest: 16 gate(s), 11 ci=true, 5 local-only`、`coverage: OK (11/11)`（E9） | pass（16/11/11 全中） |
| L39 | 报告复述：34/42 knob → **44 个键，覆盖全部 54 个 pushedToCore flag** | `effective_params: 55 pushed flag(s) covered by 46 echoed key(s)`；`pushedToCore: 55 of 73`（E2） | 过期（44→46、54→55） |
| L40 | 预算漂移：每次运行报 `budgetSolve`（产出率/采样/误差）+ 过期告警 | `src/cli/cli_report.cpp:791-846` 有 `budgetSolveJson`（requested/attemptsRequested/attemptsAllowed/predicted/actual/extracted/qexYield/postGain/uvArea/holesFacesAdded/mirrorFacesAdded/actualScope/efficiency/measuredEfficiency/tolerancePct/errorPct/calibration/diverged/clamped），`src/cli/main.cpp:678` 发 `budget_calibration_stale`，`:809` 序列化 | pass（**但字段集已被 batch1 拆细，见 §6.2**） |

### 3.2 §1.4 行数表（同模块共享面）

| 位置 | 原断言 | 实测（行数 / fan-in） | 判定 |
|---|---|---|---|
| L105 | `quadextractor_internal.h` **356** 行 / **10** 个 TU | **361** 行 / **10** | 过期（356→361）；fan-in ✓ |
| L106 | `uvcharts_internal.h` **725** 行 / 2 | **763** 行 / **2** | 过期（725→763）；fan-in ✓ |
| L107 | `meshmetrics_internal.h` **596** 行 / 2 | **596** 行 / **2** | pass |
| L108 | `autoremesher_internal.h` **399** 行 / 2 | **399** 行 / **2** | pass |
| L105 说明 | "**10**（quadextractor.cpp 与 **9 个 pass 文件**）" | 实测 10 个 includer = `quadextractor.cpp` + **8 个** `quadextractor_*.cpp`（collapses/connections/finalize/holes/merges/optimize/patterns/surface）+ `quadcreasesmoother.h` | **口径错**：不存在"9 个 pass 文件"，第 10 个来源是另一个子系统（creasesmoother）的头文件 |
| L110 | "真正跨 TU 共享的状态在 `QuadExtractor` 的 **32 个成员**里" | `quadextractor.h` 类体内 `m_*` 数据成员 **26** 个（唯一标识符 26，全文出现 101 次；两种正则统计都得到 26） | **过期**（32→26）；若按 `ExtractionStats` 展开则远超 32，口径未定义 |

### 3.3 §2.3 维度检查

| 位置 | 原断言 | 实测 | 判定 |
|---|---|---|---|
| L148 | `AutoRemesher`：**43 个 setter** / **100 个 `m_*` 成员**（审计时 42/95） | `audit/counts.py`：`setters=43, unique m_ members=101` | setter ✓；**成员数与仓库自带的复跑脚本都不一致**（脚本说 101，文档说 100）——最应修的一行 |
| L149 | `Options`：**67 字段（59 knob + 8 簿记）**；**71 个 `--flag` 字面量**；**契约 71 条**；`effective_params` **44 键** | `counts.py`：`cli Options fields: 70`；`cli_args.cpp distinct --flag string literals: 73`；`gen_cli_spec`：契约 73 entries、effective_params 46 键 | 全部过期（67→70、71→73、71→73、44→46）；差值恰为 batch1 新增的 `--assume-yield`/`--assume-yield-set`/`--candidate-budget-gate`（Options +3、flag +2） |
| L156 | §3.1 矩阵：**X=24，密度 21.8%**（10 FR × 11 DP） | 逐格点算：FR1..FR10 = 1/2/2/2/3/2/2/2/5/3，合计 **24** ✓；24/110 = **21.8%** ✓ | pass（表格内部自洽） |
| L171 | 列和：DP5=**7**，DP2=3，DP1/DP4/DP6/DP9/DP11=2，DP3/DP7/DP8/DP10=1 | 逐列点算完全一致 | pass |
| L260（§5.1） | **43** setter / **100** `m_*`；**67** Options 字段；**71** flag；**31 个布尔**；**7 个 `--no-*`**；**18 处 getenv，其中 5 个是行为开关** | 43 ✓；101；70；73；`--no-*` **7** ✓；`rg getenv src` = **17 处调用**、**10 个不同环境变量**；CLI bool 类 flag = **35**（`kinds: Bool=35`），`struct Options` 的 `bool` 字段 **33** | 过期（布尔 31→33/35；getenv 18→17）；"5 个行为开关"无定义不可判 |
| L260（§5.1） | 配置自由度里"setter +1（标定入口），getenv +1（从 `AR_LEGACY_EXTRACT` 拆出 `AR_LEGACY_SNAP`）" | `AR_LEGACY_SNAP`（`quadparameterizer.cpp:860`）与 `AR_LEGACY_EXTRACT`（`quadextractor.cpp:137`）确实并存 | pass |

### 3.4 §4.2 第 5 条：报告字段形状

| 位置 | 原断言 | 实测 | 判定 |
|---|---|---|---|
| L228 | `cli_report.cpp` 的 **291 个键**里 **157 camelCase**，其中 **51 个**另发一份 snake_case 同名副本（cited 的 **420–660** 区间里 **32 对**） | 同一文件、同一识别方式（`\"key\":` 字面量）：**320 个 distinct 键**、**173 个 camelCase**、**66 对 camel/snake 孪生**；两端都落在 **420–660** 的 **31 对**（任一端落在该区间 **34 对**） | **四项全部过期**（291→320、157→173、51→66、32→31）——batch1 又给 `budgetSolve`/`diagnostics` 加了一批孪生键 |

### 3.5 §5.1 六维量化表（全部行）

| 维度 | 原断言要点 | 实测 | 判定 |
|---|---|---|---|
| 隐含前置条件（L258） | `extract()` 单次**已显式拒绝**、`remesh→finalize` 窗口**已幂等**、pack 前置**已报**、材质映射**已报**、uv 对齐**已收口到 3 入口**、日志 sink**已兜底**，只剩 `m_threadStatus` 裸指针 | 逐项有码：`quadextractor.cpp:63` `enterStage` + 阶段守卫；`autoremesher.cpp:1433-1440` "Idempotent:" + `m_postProcessAppliedFingerprint`；`uvcharts.h:263` `skipReason`；`cli_report.cpp:681-690` 通道/材质/islands 计数 | pass（**引用行号错，见 §5**） |
| 隐式调用顺序（L259） | **extract 11 个阶段**非递减 + `enterStage()` 强制；pack 4 阶段 | `quadextractor.h:352-365` `enum ExtractStage`：StageExtract/FixHoles/TopologyCleanup/Compact/Smooth/Relax/WeldCoincident/Validate/Seal/ClampAspect/LocalRemesh = **11** ✓（`StageCount` 为哨兵）；`enterStage` 调用点 11 处 ✓ | pass（"pack 4 阶段"未逐阶段核，见 §7） |
| 配置自由度（L260） | 见 §3.3 | 见 §3.3 | 过期 |
| 跨模块隐式同步（L261） | **1 份 flag 表 + 3 份生成物**；**44 键覆盖 54 个 pushedToCore**；chart 3→1；仍有 2 份重叠度量、**6 处角度单位** | 1 表 + 3 生成物 ✓（E2 四向一致）；**46 覆盖 55**；"6 处角度单位"未核（见 §7） | 部分过期 |
| 异步/并行边界（L262） | **14 个并行点、2 mutex、9 atomic** | `rg` 全 `src`：`std::atomic<` 行首声明 **20** 处；`std::mutex` 对象声明 **4** 个；`lock_guard/unique_lock<std::mutex>` 使用 **6** 处；`std::thread` 0（用别的并行机制） | **过期**（mutex 2→4、atomic 9→20）；"14 个并行点"无定义不可判 |
| 边界异常负担（L263） | **0 处静默**；`uvVertexChannelIncomplete`/`uvFaceChannelIncomplete`/`islandsRefused` + `island_extraction_refused`；"9 → 1 → 0" | 全部有码：`autoremesher.h:120-121,125,136-137`、`cli_report.cpp:681-690,735-757`；batch1 又新增 `qexFallbackIslands`/`qexCoverageMin`（`autoremesher.h:130-131`） | pass（**但与 §0.2 的"1 处"矛盾**） |

### 3.6 §6.1 门数量与 §7.1 文件长度

| 位置 | 原断言 | 实测 | 判定 |
|---|---|---|---|
| L288/L306 | **16 道门，11 进 CI**；`--check-coverage` 当前 **11/11** | `16 gate(s), 11 ci=true, 5 local-only`；`coverage: OK (11/11)`（E9） | pass |
| L292-304 各门 protects | 逐门 FR 标注 | 与 `manifest.json` 逐条比对：全部一致，**唯一偏差**——`retest-matrix` 在 manifest 里 `protects: [FR-5, FR-7, FR-8]`，文档 L303 只写 `FR-5/8` | 轻微过期 |
| L303 | `capability / v16-contract / uv-accept / retest-matrix` 四门"需要仓库外的 `.obj` 资产" | `--check-coverage` 输出的 5 条 local-only 理由与文档一致 ✓ | pass |
| L304 | `format` 门"`ci/lint.sh` 是原地重写" | `manifest.json:450` `why_not_ci` 原文一致 ✓ | pass |
| L331 | "当前最大是 `cover/quadparameterizer.cpp` **1414/1500**，其次 `pipeline/autoremesher.cpp` **1395**、`extract/qexextractor.cpp` **1387**。`src/cli/cli_mesh_io.cpp` **1297** 行" | 实测：`autoremesher.cpp` **1499**（最大，距 R8 上限仅 1 行）、`quadparameterizer.cpp` **1421**、`qexextractor.cpp` **1387** ✓、`cli_mesh_io.cpp` **1347**；另有 `quadextractor_optimize.cpp` **1347**、`cli_report.cpp` **1380** | **排序与数值都过期**：真正的最大值是 autoremesher.cpp 1499，头寸从"86 行"变成"**1 行**" |
| L134（§2.2 DP1） | `cli_mesh_io.cpp` **1297** 行（R8 预算 1500 的 **86%**，"再长 **203** 行必须拆"） | **1347** 行 = 89.8%，头寸 **153** 行 | 过期 |
| L135/L137/L139/L140/L141/L142（§2.2 体积） | quadparameterizer 70KB；motionguidance 25KB、autoremesher_prepare 22KB；_holes **20KB**、_merges 7KB、_finalize 56KB；uvunwrap 46KB、uvcharts_pack 57KB；meshSymmetry 30KB；`cli_report.cpp` **57KB** | 69.6 / 24.1 / 21.8 / **27.2** / 7.1 / 56.6 / 46.0 / 56.8 / 31.3 / **71.8** KB | 多数 ✓；**_holes 20→27.2KB、cli_report 57→71.8KB 过期** |
| L97/L143/L333（§1.3/§2.2/§7.1） | `FlagSpec` = **71 个 flag** 的单一真相；`cli_spec.{h,cpp}` **71 行表**；`--help` 的 **71 个拼写** | 73（三处同一口径） | 过期（71→73） |
| L120（§2.1 FR3） | `autoremesher.h` 的 **5 个角度旋钮** | 命名含 `Degrees` 的成员 3 个（`m_sharpEdgeDegrees`/`m_smoothNormalDegrees`/`m_featureDegrees`），加 `m_maximumAspect` 为 4；文中未定义"角度旋钮" | 待定义（数不上 5） |
| L312（§6.2） | `docs/` 被 `.gitignore:82` 整体忽略，`cli-help.txt`/`cli-contract.json`/`regression-anchors.json` 是 force-add 跟踪 | `.gitignore` 第 **82** 行确为 `docs` ✓；`git ls-files docs/` 有 **6** 个跟踪文件（上述 3 个 + `cli-protocol.md`、`gui-screenshot.png`、一份中文计划文档） | pass（清单不完整） |
| L313（§6.2） | `check_v16_contract.py`（强制 `texelPerQuad>=16`）与 `uv_accept.py`（声明已撤销）矛盾，登记 `known_conflict` | `check_v16_contract.py:194` 确为 `report.check("texelPerQuad >= 16", ...)`；`uv_accept.py:10-15` 确写" withdrew ..."；`manifest.json` 两侧 `known_conflict` 文本与文档一致 | pass |
| L310（§6.2） | `metrics` 需 numpy，本地未装 → `known_failure`，装 `numpy==2.3.5` 即绿 | 本机 `import numpy` → `ModuleNotFoundError`，门报 `KNOWN_FAILURE` ✓；`gates.yml:52-57` pin 了 `numpy==2.3.5` ✓。"装了即绿"未验证（见 §7） | pass（后半未验证） |
| L349-368（§8.2） | 复跑命令清单 | `scripts/build_cli.bat` ✓、`scripts/build_tbb.bat` ✓ 存在；`audit/counts.py`、`include_graph.py`、`triangulate.py`、`ringa_probe.py`、`ringa_adaptivity.py` 全部存在 ✓。但 `ringa_probe.py` 会 **写 `audit/ringa_matrix.json`**、`include_graph.py` 会 **写 `audit/include_edges.json`**、`efficiency_spread.py` 写 2 个文件——"复跑"不是只读操作 | 需在文档里补一句"这些脚本会覆盖已跟踪文件" |

### 3.7 §1.2 模块边（数字唯一几乎全对的一张表）

| 位置 | 原断言 | 实测 | 判定 |
|---|---|---|---|
| L75-83 | 9 行模块边清单 | 与 `include_graph.py` 输出**逐字一致**（含 `param -> base, cover, field, geom, numeric, param` 这种长行） | pass |
| L86 | 向上边 **0**；17 条非 base 边里语义接口 **6 条**；其余指向 `geom` 与 `base` | 向上边 0 ✓；非 base 边 17 ✓；6 条语义接口 ✓。但"其余 11 条指向 geom 与 base"**不成立**：实测 11 条里只有 6 条指向 geom、2 条指向 numeric，另有 `cli→param`、`cli→pipeline`、`pipeline→field` 三条既不指向 geom 也不指向 base | 数字 pass，**定性描述错** |

---

## 4. 内部自洽问题（不是数字漂移，是表述本身站不住）

### 4.1 §0.3 的"7 pass / 0 fail / 1 known_failure"与 §6.1 的"16 道 11 进 CI"是两个维度，混在一起了

- `run.py` 的汇总行有**四个**计数器：`[gates] N pass, N fail, N skip, N known_failure`（`run.py:397-398`）。文档只写了三个，**丢掉了 skip**。
- 选择范围也不同：
  - `--profile ci` → **11 道**（python 7 + binary 4）；
  - `--profile ci --runner python` → **7 道**（sources/cli-spec/structure/manifest-verify/metrics/docs-consistency/anchors）；
  - `--profile ci --runner binary` → **4 道**（smoke/contract/glb-quads/bench-build）。
- 实测（E7/E8）：python runner = 5 pass + 1 known_failure + **1 fail**；binary runner 的 3 道 = 3 pass（`bench-build` 未执行）。**没有任何一次运行能产出"7 pass / 0 fail / 1 known_failure"**（7+0+1=8，既不是 11 也不是 7）。
- 且 `--profile ci` 在**本机**会真的去编译 bench（cmake 与 `build/tbb/tbb_static.lib` 都在），也就是说"跑一遍完整 ci profile"必然触发构建——CI 里就是这么做的（`gates.yml:86-109` 先 build 再跑 binary 门）。

**正确表述（建议直接采用）**：

> `manifest.json` 注册 16 道门，其中 `ci: true` 11 道、local-only 5 道；`run.py --check-coverage` 实测 11/11（workflow 里两条 live 调用：`gates.yml:62` python runner、`gates.yml:109` binary runner）。
> 本次工作树实跑：`--profile ci --runner python` 选 7 道 → **5 pass / 1 known_failure（metrics，缺 numpy）/ 1 fail（anchors，`build.describe` 与基线不一致）**，exit 1；binary runner 的 smoke / contract / glb-quads 三道 **3 pass**，`bench-build` 需编译、按审查规则未执行。

（"16 道 / 11 进 CI / 11/11"是**注册与覆盖**口径；"pass/fail/skip/known_failure"是**某一次运行**口径。两者不能写在同一行。）

### 4.2 §0.2 与 §5.1/§5.3 对"静默降级"给出两个不同的当前值

- L37（§0.2 表）：`9 处 → **1 处**（其余计数+告警、或复查后属设计意图）`
- L263（§5.1）：`**0 处静默** … 9 → 1 → 0`
- L282（§5.3）：`**0 处静默**：计数 + 告警 + 显式拒绝 + 复查定性各就其位；其中 2 条告警分支在本仓库没有可触发资产`

同一份文档里"现在是 1"和"现在是 0"并存。§0.2 是"一页纸"，最容易被引用，必须与正文统一（建议统一为 0，并把"2 条防御性告警分支"作为脚注留在 §5.3）。

### 4.3 §0.2 第 3 行与 §5.1 第 1 行对"信息公理"的收敛程度说法不一致

L29 写"收敛到 **5 处已定位**"，L258 写"**7 条**最贵的里 **6 条**已处理"，§7 的路线表又把 6 项全部标成已完成。三个计数（5/7/6）没有共同的分类法。**建议**：先用一张带编号的清单固定"贵前置条件"的集合（谁进、谁出、为什么），再引用计数；否则每轮改动都会让这三个数字各自漂移。

### 4.4 §3.4 的顺序标签把 DP2 叫成"引导/预算求解"

L202 写 `DP2(引导/预算求解)`，但按 §2.2 自己的定义，DP2 = cover 预算求解、**DP4** = 引导场。顺序本身是对的（`triangulate.py` 的消去序列反向逐字等于 §3.4 的十项），只是标签把两个 DP 混成了一个。

### 4.5 §0.3 没有记录的两个"非绿"事实（都不在其他 agent 的分析里）

1. **`anchors` 门 FAIL**（E6）。根因是 `eqcheck.py:35-40` 的 `VOLATILE` 未含 `describe`，基线文件把记录时刻的 `git describe` 也存了进去（`eqcheck_baseline.json:119` 等 7 处）。→ 该门对提交号敏感，不是语义门。
2. **`gofmt -l .` 列出 8 个文件**（E11）。`gates.yml:63-71` 的 gofmt 步骤在输出非空时 `exit 1`，因此 CI 的 `checks` 作业在当前基线上会红——即使 `go vet`/`go test`/`-race` 全绿。文档 §0.3 只写了 `go test -race`，漏了这一条；§6.1 的门表里也没有 gofmt（它不在 `manifest.json` 里，是 workflow 内联步骤，属于"未注册的门"——恰好是 §4.1 环 E 想消灭的形态）。

---

## 5. 引用行号核验（文档自称"引用行号取自同一提交"）

逐个 `file:line` 解析到工作树（`meshSymmetry.h` 实际文件名是全小写 `meshsymmetry.h`，在 Windows 上能解析、在 Linux 上不能）：

| 位置 | 文档引用 | 该行实际内容 | 判定 |
|---|---|---|---|
| L94 | `quadparameterizer.h:108` "parameterize 以 `const BudgetCalibration&` 接收" | 108 是注释；真正的形参 `const BudgetCalibration& calibration` 在 **113** | 近似（偏 5 行） |
| L120 | `main.cpp:618` "过期告警" | 618 是 `uvStats.seamsSmooth = regions.seamsSmooth;`；真正的 `budget_calibration_stale` 在 **678** | **错**（偏 60 行） |
| L126 | `meshSymmetry.h:55` "镜像现在搬运材质" | `std::vector<int> faceMaterials;` | **对**（文件名大小写不同） |
| L138 | `quadextractor.h:318` "extract() 单次性已显式" | 318 是 `const std::vector<std::vector<size_t>>* m_triangles = nullptr;`；真正的 `bool extract();` 在 **291** | **错**（偏 27 行，方向相反） |
| L140 | `uvcharts.h:263` `skipReason` | `std::string skipReason;` | **对** |
| L141 | `meshSymmetry.h:86` `SymmetryResult::faceMaterials` | 86 是注释；成员在 **55**（与 L126 引用同一处却给了两个行号） | **错**（且自相重复） |
| L218 | `autoremesher.h:781-783` "设置指纹幂等" | 781-783 = `m_symmetryMode` / `m_symmetryKeepPositive` / `m_symmetryTolerance`（对称旋钮，与幂等无关）。真正的指纹幂等在 `autoremesher.cpp:1439`（`m_postProcessAppliedFingerprint == postProcessFingerprint()`） | **错** |
| L218 | `candidateselector.cpp:256-259` "finalize 后重测胜者" | 258-259 只是 `return false` 守卫；`finalizePostProcess()` 在 **262**、重测在 **268-269** | 近似（偏 6–10 行） |

**规律**：batch1 在 `autoremesher.h:780` 插入了 `m_symmetryPlaneKnown`、并给 `cli_report.cpp`/`main.cpp` 加了几十行字段输出，**该文件之后的行号整体下移**。这不是"作者随手写错"，而是"行号会随任何插行失效"——文档若继续把行号当证据，就必须把行号换成符号名（函数/枚举/字段名），否则每轮改动都要重编一遍。

---

## 6. batch1 这批未提交改动改变了什么（文档完全没覆盖）

### 6.1 `tools/batch1_checks.py` 实跑（E13，exit 0，全 PASS）

| 特性 | 实测值（原文） |
|---|---|
| (1) 预算可观测性 | `budget: {"actual": 1040, "actualScope": "extracted+cleanup", "extracted": 1040, "holesFacesAdded": 0, "mirrorFacesAdded": 0, "postGain": 1.0, "predicted": 987, "qexCoverageMin": 0.9982, "qexYield": 1.0537, "requested": 1000, "uvArea": 1041.86}` |
| (1b) 新 knob `--assume-yield` | `assumeYield: {"calibration": "caller", "callerPredicted": 961, "defaultPredicted": 987, "efficiency": 0.9}` |
| (2) 开放边界 | `openBoundary: {"openBoundarySkipped": 2, "outputBoundaryEdges": 68, "outputFaces": 808}` |
| (3) 对称面估计 | `symmetryEstimated: {"clippedFaces": 59, "mirroredFaces": 347, "plane": 1.5, "planeEstimate": 1.549237647, "planeExplicit": false}`；`symmetryExplicitZero: {"plane": 0.0, "planeExplicit": true}` |
| (4) OBJ group 通道 | `objGroups: {"material": 2, "objects": 2}` |
| (5) `--candidate-budget-gate` | `candidateGate: {"budgetGate": true, "errorPctWithGate": 6.5, "errorPctWithoutGate": 7.5, "penalties": [1250.0, 1150.0], "penaltiesWithoutGate": [0.0, 0.0], "quadsWithGate": 426, "quadsWithoutGate": 430, "winner": 1, "winnerWithoutGate": 0}` |

### 6.2 文档需要改写的结构点（有码可指）

1. **`budgetSolve` 块已从"预算环"变成"预算核算表"**。L120（§2.1 FR2）列的 `requested/predicted/actual/measured/error/tolerance/attempts` 只是其中一半；`cli_report.cpp:791-846` 现在还有 `extracted` / `qexYield` / `postGain` / `uvArea` / `holesFacesAdded` / `mirrorFacesAdded` / `actualScope`（`extracted+cleanup`，可带 `+hole-fill`/`+mirror`）。**"产出率"被拆成"提取产出率"与"后处理增益"两个数**——这正是把 §4.1 环 B 的"常数"进一步降级为"可归因的两段"。
2. **`DiagnosticsStats` 新增两条**：`qexFallbackIslands`、`qexCoverageMin`（`autoremesher.h:130-131`，报告键在 `cli_report.cpp:700-703`）。§1.3 把 `DiagnosticsStats` 描述为"流水线吞掉的降级（uv 记账、材质、UV 打包）"，现在还应包含"提取回退"。
3. **孔洞统计多出一个维度**：`openBoundaryLoopsSkipped`（`quadextractor.h:90`、`autoremesher.h:67`、`quadextractor_holes.cpp:251`），把"调用者自己开的边界"与"裂缝"分开；配合 `setHoleLengthThresholds(8,65)`（`quadextractor.h:334-335`）与 `setHoleTargetEdgeLength`（:336）做单位归一。§2.1 FR6 / §2.2 DP6 的"孔洞治理"描述仍然只有 `HoleStats`/`PatchStats`，少了这一维。
4. **对称多了一个状态位**：`m_symmetryPlaneKnown`（`autoremesher.h:780`），输入对称时从输入估平面（`planeEstimated`/`matchPct`）。§2.1 FR8 / §2.2 DP8 只写了"检测/吸附/镜像"与 `faceMaterials`。
5. **`--cover-attempts` 类"说谎的旋钮"清单要加两个新成员的口径**：`--assume-yield` 越界是**拒绝**（不静默 clamp），`--candidate-budget-gate` 默认 false。§5.2 的表可以顺势补一条"新旋钮一开始就带拒绝/默认关闭语义"。

### 6.3 结构性观察：`extract/` 里有**两个**提取器，文档只描述了一个

- `src/core/extract/` 有 **11 个 .cpp**：`quadextractor.cpp` + 8 个 `quadextractor_*.cpp` + `qexextractor.cpp` + `quadcreasesmoother.cpp`。
- `qexextractor.{h,cpp}`（**1387 行**，`QExResult` 带 `unfoldedTriangles`/`invalidTransforms`/`dropNoExit` 等 12 个计数器）是一个独立实现，由 `quadextractor.cpp:135` 的 `QExResult qex;` 与 `:137` 的 `AR_LEGACY_EXTRACT` 开关调用。
- §2.1 FR5 说"extract/ **10 个 TU**"，§2.2 DP5 说"**10 个 TU** 操作 1 个 32 成员对象"。实测：`quadextractor` 自身的 TU 是 9 个（1 + 8），`quadcreasesmoother.cpp` 是特征平滑的独立子系统，`qexextractor.cpp` 是**第二条提取路径**。文档从未说明这两条路径的关系与默认选择——这是 DP5 描述里最实质的缺口。

---

## 7. 没验证到的部分（明确登记，不含糊）

| 项 | 为什么没跑 | 现状 |
|---|---|---|
| `bench-build` 门 | 会执行 `cmake -S bench -B build/gates-tmp/bench` + `cmake --build`，违反"严禁重编译"。本机 `cmake` 在 PATH、`build/tbb/tbb_static.lib` 存在，选中即编译 | skipped（规则性跳过，不是 pass） |
| `metrics` 门真实通过 | 本机 python 3.14.8 无 numpy；装包属于改动环境，不在本次范围 | known_failure（`import numpy` → ModuleNotFoundError） |
| `capability` / `v16-contract` / `uv-accept` / `retest-matrix` | `profile: local` 且 `requires: asset`，仓库 `git ls-files '*.obj' = 0` | 未跑（缺资产，与 §6.1 自述一致） |
| `format` 门 | 需要 `bash` + `clang-format`，且 `ci/lint.sh` 是 **原地重写**（会改工作树） | 未跑（会破坏工作树） |
| `python audit/ringa_probe.py` / `efficiency_spread.py` | 两者会 **覆盖已跟踪文件**（`audit/ringa_matrix.json`、效率分布报告），超出"只写一个 md"的写入范围 | 未跑（§4.4/§0.2 的 adaptivity 与产出率分布数字因此**未被独立复核**） |
| `python audit/include_graph.py` 原样执行 | 会覆盖 `audit/include_edges.json`（本身就是未提交改动之一） | 以"把写目标换成 `os.devnull`"的方式执行，输出与原脚本逐字相同（E14） |
| §5.1 "pack 4 阶段" / "6 处角度单位" / "chart 定义 3→1" | 需要读 `uvcharts_pack.cpp` 与角度换算点，本轮优先保证了"跑过的记准" | 未核 |
| §2.2 "10 个 TU 操作 1 个 32 成员对象"的"32" | 无论哪种统计方式都得到 **26**；若作者是按 `ExtractionStats` 展开计数，则口径未写 | 未复现（见 §3.2） |
| §0.2 "34/42 个 knob"、§0.3 "审计时 42/95"、"5 份手写 71/69/67/60/12"、"9 处静默" | 全部是基线 f2caa27 的历史值，当前树无法复跑 | 不可验证（历史值） |
| GUI 行为（除 `go test`） | 本次只跑静态测试，未启动 GUI、未做端到端 | 未核 |

---

## 8. 给 lead 的修订清单（按优先级，全部有本节证据支撑）

1. **改标题与基线声明**：§0.3 的"HEAD 实跑，全绿"→ 事实是"工作树（HEAD b069ba2 + 22 个未提交文件）+ `-dirty` 构建的二进制"，且 `anchors` 红、`gofmt` 红。（§0、E6、E11）
2. **重写 §0.3 的 gates 行**，按 §4.1 的两段式表述，补上 skip 计数器，并把 `anchors` 的失败原因写清（提交钉死，不是几何回归）。
3. **撤回或改写 §4.1 环 D/C 的引用行号**（§5 表）；把"file:line"这类引用整体降级为"符号名 + 文件"，否则每次插行都会失效。
4. **刷新全部配置面数字**：73 flag / 55 pushed / 46 effective key / 70 Options 字段 / 33–35 布尔 / 17 getenv / 26 QuadExtractor 成员 / 190 文件边 / 77 files。（§3.1–§3.3、E2、E14、E16）
5. **刷新 §4.2 第 5 条的四个数**（320/173/66/31）——这一条是"字段形状没有门"的论据，数字变了但结论仍成立。
6. **§7.1 的 R8 头寸必须改**：最大值是 `autoremesher.cpp` 1499/1500，不是 `quadparameterizer.cpp` 1414；"最长的文件还差 86 行"这个安全垫已经不存在（还差 **1** 行）。
7. **统一"静默降级"的当前值**（§0.2 的 1 vs §5.1/§5.3 的 0）。
8. **补一节 batch1 四特性 + 两个新 knob 的结构影响**（§6.1–§6.3），特别是 `budgetSolve` 的产出率拆分、`openBoundaryLoopsSkipped` 这一维、`m_symmetryPlaneKnown` 状态位、以及 `extract/` 里 `QExExtractor` 这条**文档未提的第二提取路径**。
9. **§6.1 的门表补 `gofmt`/`go vet`/`go test` 三件 workflow 内联步骤**：它们不在 `manifest.json` 里，是"未注册的门"，而它们现在会红。
10. **§8.2 加一句警告**：`include_graph.py`、`ringa_probe.py`、`efficiency_spread.py` 会覆盖已跟踪文件，"复跑"不是只读。
