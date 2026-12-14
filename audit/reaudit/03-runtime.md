# 03 · 运行期分离审计（运行面）

> 状态：2026-11 快照 / 对应 commit `0374d9b` / 历史记录

> 审计对象：`E:/AI/autoremesher` @ `0374d9b`，`build/cli/dist/autoremesher.exe`（2,201,600 B，md5 `544c36ce…`，版本行 `1.3.1+1.3.0-1-g0374d9b`）+ `gui/`（Go，无 cgo）。
> 方法：全仓扫 `getenv`/`static`/`thread_local`/单例，读 `src/cli`、`gui/internal/job|server`、`src/core/{pipeline,extract,cover,numeric,field}`；实跑 14 组同输入/同参数/只改环境的对照，产物在 `audit/reaudit/evidence/runtime-*`。
> 机器可读清单：`audit/reaudit/runtime-state.json`。

## 0. 判定（结论先行）

| 边界 | 判定 | 一句话证据 |
|---|---|---|
| GUI ↔ CLI | **真分离** | 两语言两进程、`gui/go.mod` 零 require、无 cgo/`import "C"`；唯一通道是 argv + stdout JSON-lines + stderr 文本 + 退出码 + 共享临时目录文件（`manager.go:658-722`） |
| core 模块之间 | **弱分离（对象内聚、阶段无边界）** | `AutoRemesher` 单对象 101 个 `m_*`（`autoremesher.h:735-862`）贯穿全流水线；`QuadExtractor` 26 个 `m_*` 被 9 个 TU 共享（`quadextractor.h:333-420`）；岛内 `Parameterizer`/`QuadExtractor` 是每岛新对象（`autoremesher.cpp:482,570`） |
| 库 ↔ 宿主 | **半分离（回调面干净，环境面脏）** | 诊断只经 `Log::setSink`（`logging.h:84-99`），但库内 17 处 `getenv` 由库自己读（`quadextractor.cpp:137` 等），宿主无法通过 API 关掉 |
| 线程之间 | **基本分离（构造保证，非隔离保证）** | `PositionKey::m_tolerance` 是 `thread_local` 且每次 `extract()` 入口重设（`quadextractor.cpp:130`）；4 个 `static thread_local` scratch 只在单线程内复用（`quadextractor_surface.cpp:86,173`）；但回调在库锁内调用（`autoremesher_prepare.cpp:424,463`） |

**核心结论**：为了削编译期耦合约进来的机制（env 开关、`thread_local`、全局 sink、`void* tag` 回调）没有制造出新的**跨模块**运行期链，但制造了 3 条**跨"运行配置"**的隐式链：① 几何由进程环境决定，且 GUI 永不传递/记录它；② 取消能力挂在"是否装了 progress 回调"上，`--auto-select` 因此不可取消；③ 一个 `static const bool` 把 env 在进程内一次性定型（`singularitysimplifier.cpp:145`）。**同一二进制、同一 argv、不同环境 → 不同网格**（§7，已实测，面集 Jaccard 0.000）。

## 1. 进程边界：GUI 如何启动 CLI

- **发现**：`--cli` → exe 同目录 → `dist`/`..` → cwd → PATH（`discover.go:41-63`）；`--version` 探测 3 s 超时、只取首行（`discover.go:110-124`）。风险：cwd 里放一个旧 `autoremesher.exe` 会静默胜出（顺序写死在 `discoveryOrder`）。
- **argv**：`[cli.Path] + Params.Args(...)`，固定 `--input/--output/--json/--verbose`，数字/枚举恒发、bool 只在开时发（`params.go:235-259`，拼接点 `manager.go:603`）。GUI 面板 16 行 knob，**不含** UV/对称/材质/auto-select（`params.go:59-79`）→ 这些路径在 GUI 侧永远走默认。
- **cwd**：`exec.CommandContext` 不设 `cmd.Dir`（`manager.go:658`）→ 子进程继承 GUI 的 cwd；输入/输出都是 workspace 绝对路径（`workspace.go:58,95`），所以 cwd 不被依赖，但也没被钉住。
- **env**：`cmd.Env = m.envSnapshot()`，默认 `os.Environ()`（`manager.go:618-625,659`）。GUI 不读、不查、不清洗任何 `AR_*`（`grep 'AR_' gui/` = 0 命中），也不把 env 写进 `command` 事件（只发 argv，`manager.go:688`）→ **子进程实际生效的环境对使用者不可见**。
- **stdout 解析**：JSON-lines，`scanBuffer = 1 MiB`（`manager.go:36,706-715`），逐行 `Parser.Line`；stderr 另起 goroutine 当 `log` 事件（`manager.go:693-704`）。终态判定不看退出码优先权：先 `cancelled && 无 result`，再 `result != nil && scanErr == nil`（`manager.go:735-739`）。
- **退出码**：CLI 面 0 成功 / 1 参数或 IO / 2 重网格失败 / 3 写出失败 / 130 SIGINT（`main.cpp:116,503,538,564`、`cli_report.cpp:76`）；GUI 只在失败文案里用它（`manager.go:748-759`）。
- **取消**：Windows 走 `taskkill /T /F`（`proc_windows.go:24-32`），超时走 `context` + 同一 `killTree`（`manager.go:663`）。**因此 CLI 的 SIGINT 清理分支（`cli_report.cpp:69-77`）在 GUI 下不可达**：`/F` 是强杀，`abort` 事件与 `_Exit(130)` 都不会发生；`.tmp` 由 GUI 侧删（`manager.go:630-638` → `workspace.go:107-114`）。
- **临时文件与清理**：workspace = `os.MkdirTemp`（`workspace.go:34-40`），输出 `out-<id>.obj` + `.tmp`（`workspace.go:92-102`，与 CLI `cli_mesh_io.cpp:554,722-724` 的命名靠注释对齐）；取消/失败即删，`Manager.Close` 删整棵树（`manager.go:782-799`）。GUI 硬崩 → 临时目录泄漏。
- **并发作业数**：**1**。`Manager.current.isRunning()` → `ErrBusy`（`manager.go:592-596`），HTTP 409（`handlers.go:96-98`）；保留 32 个历史作业（`manager.go:52`），逐出连带删产物（`manager.go:559-566`）。
- **隔离结论**：地址空间、静态态、TBB 调度器、`thread_local` 全部各自一份；泄漏只有 6 条：继承 env、继承 cwd、stdout/stderr 文本协议、退出码、共享 temp 文件、墙钟 kill。**GUI 不 import 任何 C++ 符号**（无 cgo、`gui/go.mod` 无 require、前端 `embed` 在 `assets.go:8-10`）。

## 2. 全局 / 静态态清单（排除 constexpr / 常量表）

| # | 符号 | 位置 | 作用域 | 谁设置 | 何时重置 | 残留风险 |
|---|---|---|---|---|---|---|
| G1 | `Log::sink()` | `logging.h:59-63` | 进程，函数内 static，**非原子** | `Log::setSink`（`main.cpp:87`） | 无 | 多线程改 sink 是数据竞争；库被两个宿主共用时互相覆盖 |
| G2 | `Log::level()` | `logging.h:65-69` | 进程 | `setLevel`（`main.cpp:88-90`） | 无 | `--quiet` 与 `AUTO_REMESH_PROFILE` 抢同一个全局；后设者生效 |
| G3 | `Log::detail::pending()` | `logging.h:57,77-82,111-126` | 进程，上限 **16** 行 | `write()` 自动入队 | `setSink` 一次性 swap | 晚装 sink 只补最近 16 行；无 sink 则永久丢弃（库"安静"是靠这个） |
| G4 | `PositionKey::m_tolerance` | `positionkey.cpp:26`，声明 `positionkey.h:58` | **thread_local**，默认 1e-5 | 仅 `quadextractor.cpp:130`（每岛每 `extract()`） | 下一次 `extract()` 入口 | 跨任务残留：任何不在 `extract()` 栈内的 `PositionKey` 用法会继承"上一个岛"的体素相对步长；当前无此调用者（`grep PositionKey` 仅 3 个 extract TU），属**未来代码陷阱** |
| G5 | `candidates` ×2 | `quadextractor_surface.cpp:86,173` | static thread_local `vector<size_t>` | `clear()` 复用 | 不复原容量 | TBB 线程常驻 → 每线程保留峰值容量；宿主进程内多次运行不释放 |
| G6 | `localTriangles`/`sourceNormals` | `quadcreasesmoother.cpp:69-70` | static thread_local | 同上 | 同上 | 同上 |
| G7 | `verifyCharges` | `singularitysimplifier.cpp:145` | `static const bool`，**首次调用定型** | `getenv("AR_VERIFY_CHARGES")` | 永不 | 进程内改 env 无效；同一进程第二次运行读到的是第一次的值 |
| G8 | `g_interrupted` | `cli_report.cpp:57`（声明 `cli_internal.h:259`） | CLI 进程 | 信号处理器 `store` | 进程结束 | 只有 `reportProgress` 读（`cli_report.cpp:69`）→ 见 §6-P5 |
| G9 | TBB `global_control`/`task_scheduler_init` | `main.cpp:464-474` | 进程/线程池 | `--threads > 0` 才建 | `main` 作用域结束 | 库无 API 能设线程数；host 想控只能自己建 control |
| G10 | `QuadExtractor::stageNames` | `quadextractor.cpp:65` | const 表 | — | — | 无（初始化顺序无关） |

无单例、无 `std::call_once`/`once_flag`（全仓 0 命中）；`extern` 全局只有 `g_interrupted`。

## 3. 环境变量面：17 站点 / 10 个变量名（实扫，非引用旧文档）

| 变量 | 站点 | 类别 | 设置后的行为差异 | 证据/风险 |
|---|---|---|---|---|
| `AR_LEGACY_EXTRACT` | `quadextractor.cpp:137` | **几何** | 关闭 QEx 格点行走，退回 legacy 图通路 | 实测：面集 Jaccard **0.000**、|Δv|max **1.019**、vt 全变（§7） |
| `AR_LEGACY_SNAP` | `quadparameterizer.cpp:860` | **几何** | cover 取整 eps `1e-6 → 0.01` | 实测：面集 Jaccard **0.022**、|Δv|max **1.019**；与 EXTRACT 组合后又是第三种网格（`runtime-extract_snap`） |
| `AR_LEGACY_MASKED_SOLVE` | `constrainedleastsquares.cpp:473` | **数值** | 走整矩阵消元而非掩码子矩阵 | 实测：面集完全相同、|Δv|max **4.0e-15** → 只污染字节与 UV；对病态 cover 是真实风险，不是噪声级 |
| `AR_LEGACY_UV` | `autoremesher.cpp:765` | **UV/拓扑无关** | 跳过 `unwrapAppearanceUvs`，退回 cover UV 转移 | 实测：v/f 全同、vt 不同，并新增 `chartsInferred=2` 告警（`runtime-legac_uv.stderr:6`） |
| `AR_VERIFY_CHARGES` | `singularitysimplifier.cpp:145` | 只读诊断（**latched**） | 每次 `vertexCharges()` 重算参考并比对 | 实测字节不变；见 G7 |
| `AR_TRACE_TOPO` | `quadextractor.cpp:113` | 只读诊断 | 每清理 pass 计时 | 实测字节不变；**日志未加换行**，实测出现 `…10.596000 ms[qex] v=…` 粘连（`runtime-trace_topo.stderr:5`） |
| `AR_TOPO_STATS` | `quadextractor_optimize.cpp:71,506` | 只读诊断 | 局部拓扑搜索 trace | 实测字节不变（本 fixture 未进入该分支） |
| `AR_DIAG_CHARTS` | `quadparameterizer.cpp:1075` | 只读诊断（**Debug 级**） | 打印 seam/chart 统计 | 需 `--log-level debug` 才可见（实测 `[charts] faces=3286 seamEdges=254 charts=1`） |
| `AR_TRACE_EXACT_TARGET` | `quadparameterizer.cpp:1059,1224,1374,1384` | 只读诊断（Normal 级） | 预算求解 trace | 实测 stderr 7→17 行，字节不变 |
| `AUTO_REMESH_PROFILE` | `main.cpp:86`；`constrainedleastsquares.cpp:313,338,540` | 日志密度（**库内读**） | ① CLI 强制 Debug 级 ② CLS 计时行 | 实测 stderr 7→37 行，字节不变。"CLI 专用"是错的：库自己读 3 处 |

**归类结论**：4 个改几何/UV、5 个只改日志（其中 1 个还顺手改日志级别）、1 个 latched。**没有任何一处把"我改过几何"写进 stdout/stderr**：除 `AR_LEGACY_UV` 间接触发 `chartsInferred` 告警外，其余三个几何开关全程静默；`effective_params`（`cli_report.cpp`）只回显 argv，不含 env。GUI 不传 env → 默认路径对用户不可见；而 GUI 继承的 shell 环境一旦导出这些变量，**同一个按钮会产出不同网格且无任何提示**。

## 4. 线程与回调

- **TBB 分布**：岛级 `parallel_for` 两处（`autoremesher.cpp:216` 建上下文、`autoremesher.cpp:464` 参数化+提取）；`candidateselector.cpp:224` 把**整个 `AutoRemesher` 实例**并行跑（≤4 岛时 count 个并发），因此存在 `parallel_for` 嵌套；几何内层：`framefield.cpp:125,203,228,267,361`、`quadparameterizer.cpp:133,154,197,226,285`、`quadextractor_surface.cpp:215,240`、`deviation.cpp:186`、`meshmetrics.cpp`。
- **progress 回调是多线程调用**：`progress.h:28-31` 明写 "islands are remeshed on TBB worker threads, so a handler must be safe to call from several threads at once"。库侧确实做了串行化：`updateProgress` 持 `m_progressMutex` 并在锁内调 handler（`autoremesher_prepare.cpp:419-464`，回调点 463）；`accumulateStageTime` 另持 `m_stageTimingMutex`（:484-496），排序/汇总在 `:1172-1187`。
- **重入风险（结构性）**：`m_progressMutex`/`m_stageTimingMutex` 是非递归 `std::mutex`（`autoremesher.h:771-772`），而 handler 在锁内被调用 → 任何在回调里查询/再入 `updateProgress`、`makeStageProgress`（都取同一把锁）的宿主会**自死锁**；当前 CLI 的 `reportProgress` 只做 `emitLine`/`std::remove`（`cli_report.cpp:64-111`），不重入，所以只为"能跑"而非"契约安全"。
- **CLI sink 线程安全**：一半。进度侧有锁（`cli_report.cpp:78`），但 `emitLine` 本身是裸 `fputs+fputc+fflush`（`cli_args.cpp:87-92`），不走那把锁；今天靠"remesh 期间只有进度线程写 stdout"的约定成立，加一个从 TBB 线程发 warning 就会切行。`stderrLogSink` 无锁、无换行（`cli_report.cpp:132-139`）→ 与 §7 的粘连日志同源。
- **`--threads`**：只在 `main.cpp:464-474` 建 `global_control(max_allowed_parallelism)`，且**晚于** `analyzeInput()`（`:296`）；GUI 恒发 `--threads 0`（`params.go:70`）→ 从不钉住，永远用 TBB 默认。实测 1/2/4/8 线程产物 md5 全同（`coresBusy` 1.00/1.85/2.01/1.97），本资产上并行度不进结果，但这条只对本 fixture 成立。

## 5. 对象级共享状态：5 条最危险的"成员隐式传值"

| # | 成员 | 谁写 | 谁读 | 危险点 |
|---|---|---|---|---|
| S1 | `m_voxelSize` | `autoremesher_prepare.cpp:66` | `autoremesher.cpp:115`（算 `positionTolerance`）、`:270`、`:586`（洞长度） | 若为 0：容差静默退回 1e-5、洞阈值静默变"按裸边数" → 不同网格，无告警 |
| S2 | `m_inputStats` | `autoremesher.cpp:1473`，被 `m_inputAnalyzed`（:1470）一次定型 | `autoremesher.cpp:116-119` → `sealClosedInputHoles` 决策 | 统计一旦为空/陈旧，闭合输入不补洞 → 面数缺失，只体现为"洞没补" |
| S3 | `m_threadProgress`/`m_threadProgressWeights`/`m_progressSum` | `autoremesher.cpp:292-299`（只在并行相开始处分配） | `autoremesher_prepare.cpp:425-433`（静默 `return` 越界） | 分配前任何 `updateProgress` 被丢；权重换了而 `m_progressSum` 未清零则进度条错位 |
| S4 | `m_remeshedFaceCharts` | `autoremesher.cpp:910`，失效清除 `:927-931,1424` | `:1260-1266`（`packUvCharts`）、`:1428` | 部分分区被整体丢弃 → 打包退回"推断单图"，只有 `chartsInferred` 计数；且 `AR_LEGACY_UV` 只拦 `:765` 那条路，`finalizePostProcess` 的 `:1422-1428` 不认这个开关 |
| S5 | `m_postProcessApplied` + `Fingerprint` | `autoremesher.cpp:1404-1405` | `:1419`（命中即跳过整块后处理） | 指纹只覆盖 20 个设置（`autoremesher_fingerprint.cpp:51-70`）；新加一个被后处理读取的 knob 而不入指纹 → 重新配置后**静默沿用旧结果**（auto-select 的 winner 走的就是这条幂等捷径） |

其余：`QuadExtractor::extract()` 单次性已显式拒绝（`quadextractor.cpp:94-101`，日志 + `false`）；`QuadExtractor` 还持有指向`ParameterizationThread` 成员的裸指针（`autoremesher.cpp:573-574`），寿命靠调用点约定；`extract()` 用 `thread.autoRemesher->m_usageIntent/m_coverAttempts/m_curlMode/m_budgetCalibration` 直接读宿主私有成员（`autoremesher.cpp:512,521-528`）——"私有"在同一个类里不构成边界。

## 6. 运行期隐式前置条件偏序（违反后果）

| # | 必须发生在 | 谁负责 | 违反后 | 证据 |
|---|---|---|---|---|
| P1 | 任何库日志之前：装 sink | `main.cpp:87` | **静默**：前 16 行缓存、之后丢弃；宿主不装则全静默 | `logging.h:57,111-126` |
| P2 | 任何并行阶段前：`--threads` 定 TBB | `main.cpp:464-474` | 静默降级为默认并行度（不崩）；`analyzeInput` 已先跑完 | 同上 |
| P3 | 任何 `PositionKey` 构造前：`setTolerance` | `quadextractor.cpp:130` | 静默：用 1e-5 或上一岛步长焊接 → 不同拓扑 | `positionkey.cpp:26`、§7 |
| P4 | 提取前：几何 env 已定型 | 库自己 `getenv`（4 处） | 静默改变网格；仅 `AR_LEGACY_UV` 有间接告警 | §3、§7 |
| P5 | 取消前：progress handler 已安装 | `main.cpp:268-271` 只在 `--json/--progress` 且**非** auto-select 时安装 | **SIGINT 被完全忽略**：`g_interrupted` 只被 `reportProgress` 读（`cli_report.cpp:69`），而 `--auto-select` 的搜索实例 `m_progressHandler=nullptr`（`main.cpp:268-271` 的 `!forSearch` 分支）→ 信号已被 `main.cpp:78` 接管（默认终止被抑制），却没人消费，进程继续跑完、无提示 | 代码可证；GUI 走强杀路径绕过 |
| P6 | `extract()` 前：阶段顺序单调 | `enterStage`（`quadextractor.cpp:63-90`） | 拒绝该岛并 `Log::Normal`（有告警）；岛被丢（`autoremesher.cpp:590-592`） | ✅ 唯一"有序断言"范例 |
| P7 | `extract()` 前：同一实例未跑过 | `quadextractor.cpp:94-101` | 返回 false + 日志 → 岛消失 | 同上 |
| P8 | 打包 UV 前：`m_exportUvs && m_uvPacking && faceUvs 非空 && charts 尺寸匹配` | `autoremesher.cpp:1258-1266` | 静默跳过打包（`uvPackSkipped` 仅在报告侧） | 实测 `uv_pack_skipped` 字段 |
| P9 | 写 vt 前：unwrap 或 UvTransfer 成功 | `autoremesher.cpp:765-819` | 逐级回退，最终无 UV；计数 `vertexUvsDropped`，无异常 | `runtime-legac_uv` 告警 |
| P10 | `finalizePostProcess` 前：指纹已写 | `autoremesher.cpp:1404-1419` | 命中即跳过 → 新设置静默不生效 | S5 |
| P11 | GUI 判"done"前：CLI 必须发 `result` | `manager.go:738,762-765` | 无 result 即 failed（有明确错误文案，**不静默**） | ✅ |

## 7. 实跑取证（时间盒 ≈40 s，单输入 `build/req20261117/two_shells.obj`，`-q 3000`）

基线可复现：同参数两次 md5 全等 `bd9054b5a2ec`（另加 1/2/4/8 线程亦同）。`--version`/`--help` 均 exit 0。

| 变体 | 面数 | `f` 集 md5 | `vt` 集 md5 | 排序后 v 集 | |Δv|max | 面集 Jaccard | stderr 行 |
|---|---|---|---|---|---|---|---|
| base（×2） | 3200 | `11ac348b` | `f5ce6dc5` | `8f859f13` | — | 1.000 | 7 |
| `AR_LEGACY_EXTRACT=1` | 3200 | `a01040f7` | `f2ab39b9` | `70ced479` | **1.019** | **0.000** | 7 |
| `AR_LEGACY_SNAP=1` | 3200 | `22d09751` | `ba0defad` | `a06820a5` | **1.019** | **0.022** | 7 |
| `AR_LEGACY_MASKED_SOLVE=1` | 3200 | `11ac348b`(同) | `d696ff9e` | `e5fc6384` | 4.0e-15 | 1.000 | 7 |
| `AR_LEGACY_UV=1` | 3200 | `11ac348b`(同) | `ca89ee22` | `8f859f13`(同) | 0 | 1.000 | 8 |
| `EXTRACT+SNAP` | 3200 | `ecb736df` | `ea491d36` | `87c63c3c` | — | — | 7 |
| `AR_VERIFY_CHARGES/TRACE_TOPO/TOPO_STATS/DIAG_CHARTS` | 3200 | 同 base | 同 base | 同 base | 0 | 1.000 | 7 |
| `AR_TRACE_EXACT_TARGET=1` / `AUTO_REMESH_PROFILE=1` | 3200 | 同 base | 同 base | 同 base | 0 | 1.000 | 17 / 37 |

结论：**同一二进制、同一 argv、只改环境 → 顶点坐标差到 1.019（模型尺度 ~1）、面集 100% 不同**；4 个几何开关里 3 个真的改网格、1 个只改字节（1e-15 级）。附带实测缺陷：

1. `--log-level 2` 直接 exit 1（`unknown log level '2'`，`cli_args.cpp:777-780`），而 CLI 自己的告警在 `runtime-legac_uv.stderr:6` 建议 "run with `--log-level 2`"——**文档化的自救命令是坏的**（`--log-level debug` 才对）。
2. `AR_TRACE_TOPO` 的日志行没换行，实测把 `[topo] … ms` 和 `[qex] v=…` 粘成一行（`quadextractor.cpp:124` vs `212`），GUI 的 stderr 扫描器会把它当一行日志。

## 8. 与旧文档冲突 / 过期

| 旧文档 | 旧说法 | 本次结论 |
|---|---|---|
| `ARCHITECTURE.md:442` | "CLI 收到 SIGINT 发 abort 并以 130 退出，**manager 按退出码判终态**" | 过期：终态由 `cancelled` 标志与 `result` 事件决定（`manager.go:735-739`），退出码只进错误文案（`:744-754`）；GUI 用 `taskkill /F`，130 与 abort 事件在 GUI 下永不出现 |
| `ARCHITECTURE.md:26`/`audit/axiom/04-gui-domain.md:380` | "GUI 负责清理边车"（隐含 SIGINT 清理也覆盖） | 需补：CLI 的 SIGINT 清理（`cli_report.cpp:74-76`）在 GUI 下**不可达**，清理实际只有 GUI 一条路；两条实现共用同一个 `.tmp` 命名（`workspace.go:92` vs `cli_mesh_io.cpp:554`） |
| `ARCHITECTURE.md:324` | "17 `getenv` / 10 名；6 个只改日志密度" | 计数正确；"只改日志"需修正：`AUTO_REMESH_PROFILE` 同时改 CLI 日志**级别**且被库内读 3 处，"CLI 专用"不成立 |
| `audit/axiom/03-information.md:79` | "`getenv` 站点 18" | 过期：实扫 **17**（`05-verification.md:118` 已自陈 17，两份文档互相矛盾） |
| `ARCHITECTURE.md:325` | "`std::mutex` 4 个" | 需补：`Log::sink()`/`level()` 两个静态**无同步**，不在那 4 个里；`emitLine` 也不在锁内 |
| `audit/axiom/05-verification.md:131` | "隐含前置条件：extract 单次/幂等/pack/材质/uv 对齐/日志 sink **已兜底**，只剩 `m_threadStatus` 裸指针" | 低估：新增 P5（取消依赖 handler 安装，auto-select 不可取消）、G7（env 进程内定型）、`finalizePostProcess:1422-1428` 不认 `AR_LEGACY_UV`、日志无换行帧 |
| `audit/axiom/04-gui-domain.md:16,144` | "无编译期耦合、无 cgo、两进程" | ✅ 本次复核成立（`gui/go.mod` 零 require、无 `import "C"`）；补一条它没列的泄漏面：**env 继承**与 **cwd 继承** |
