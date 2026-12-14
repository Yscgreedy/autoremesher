# CLI 层架构审计（AutoRemesher / task-3）

> 状态：2026-11 快照 / 对应 2026-11-27 工作树 / 历史记录

审计对象：src/cli/{main,cli_args,cli_mesh_io,cli_report}.cpp + cli_internal.h，docs/cli-contract.json、docs/cli-help.txt、presets/scan-shell.json。
框架：Suh 公理化设计（FR→DP 映射、独立公理、信息公理、之字形）。所有行数由 `(Get-Content).Count` 实测，不含空行的旧统计会偏小，故以实测为准。

## 1. 层概览

| 文件 | 行数 | 字节 | 本层职责 | 直接 include 的 core 头 |
|---|---|---|---|---|
| main.cpp | 839 | 46915 | 顺序编排：parse → load → 配置 → remesh/auto-select → 写 OBJ/GLB → 回读 → 组装 result 事件 → 退出码 | 7 门面 + core/base/logging.h（main.cpp:10-17） |
| cli_args.cpp | 934 | 49020 | flag 解析、kUsage 内联帮助（148-551）、preset 表（114-146）、preset-file 扫描器（338-550）、jsonEscape/emitLine（52-100） | 6 门面 + logging.h（cli_args.cpp:1-7） |
| cli_mesh_io.cpp | 1284 | 50694 | OBJ 读/写、GLB 写、GLB 蒙皮读、密度图读、几何量测、单位猜测、原子替换 | 6 门面 + logging.h（cli_mesh_io.cpp:1-7） |
| cli_report.cpp | 1128 | 57682 | JSON 序列化函数簇、人读 warning/suggestion、进度回调与 SIGINT、--report 落盘、版本/可执行体指纹 | 6 门面 + logging.h（cli_report.cpp:1-7） |
| cli_internal.h | 356 | 15647 | Options(73-192) / Preset / GeometryExtent / ProgressSink / Advisory / GlbAccessor + 52 个函数声明（247-352，versionLine 声明两次） | 6 门面 + logging.h（17-23） |

合计 4541 行 / 约 207KB，其中 cli_mesh_io 1284 行 = R8 预算 1500 行的 85.6%（tools/check_boundaries.py:70 `SIZE_WARN = 1500`，tools/boundary_baseline.json 的 `r8_exempt_files` 为空 → 无豁免，再长 216 行必须拆分）。

**硬问题 A（include 面）**：四 TU 一共触碰 8 个 core 头，与 lead 抽到的 8 个一致：
pipeline/autoremesher.h、pipeline/candidateselector.h、pipeline/meshsymmetry.h、geom/meshmetrics.h、param/uvcharts.h、base/vector2.h、base/vector3.h、base/logging.h。
- 其中 **7 个经 include/AutoRemesher/ 门面**（该目录 26 个文件每个只有一句 `#include "../../src/core/..."`，如 include/AutoRemesher/AutoRemesher:1；无任何抽象）。
- **1 个绕过门面**：`core/base/logging.h`，在 cli_args.cpp:7、cli_mesh_io.cpp:7、cli_report.cpp:7、main.cpp:17、cli_internal.h:23 各一次，共 5 处直接 `<core/base/logging.h>`。该 include 被 R2 判为合法（base 秩最低，tools/check_boundaries.py:11-13），所以它不会被门禁拦下，却让 CLI 直接绑定了核心的进程级单例（见 §4 链 6）。
- 结论：门面不是接口，是 8 根直插 core 内部的指针；"只通过公共转发面"这一说法对 7/8 成立，对 logging.h 不成立。

**四个硬问题的答案位置**：A 见上；B、C 见 §5.1/§5.2；D 见 §4 链 5 与 §5.4。

## 2. FR / DP 提取表

### FR（本层必须做什么）
| ID | 描述 | 证据 |
|---|---|---|
| FR-CLI-1 | 把 argv 解析成一次运行的配置，非法输入即失败 | cli_args.cpp:552-930 |
| FR-CLI-2 | 用 preset 名与 preset-file 补全未显式给出的 knob | cli_args.cpp:131-146, 923-928 |
| FR-CLI-3 | 读入 OBJ/密度图/蒙皮图并给出可诊断错误 | cli_mesh_io.cpp:50, 201, 326, 1220 |
| FR-CLI-4 | 编排一次或多次重网格（含 auto-select 候选） | main.cpp:410-425 |
| FR-CLI-5 | 把配置下发到 AutoRemesher 对象（唯一写入核心的通道） | main.cpp:176-230 |
| FR-CLI-6 | 进度上报、SIGINT 取消、临时文件清理 | cli_report.cpp:57-112, main.cpp:78-81 |
| FR-CLI-7 | 写出 OBJ/GLB（原子替换，失败不落半成品） | cli_mesh_io.cpp:491-668, 707-981 |
| FR-CLI-8 | 产出 JSON 事件流/人读行/--report 文件 | cli_report.cpp:114-831, main.cpp:638-837 |
| FR-CLI-9 | 判定"这次运行健康吗"并给建议（阈值、warning 码、suggestions） | cli_report.cpp:236-284, 833-1025 |
| FR-CLI-10 | 声明二进制身份（版本/commit/构建时间/字节数） | cli_report.cpp:316-339, main.cpp:723-726 |
| FR-CLI-11 | 把失败映射成稳定退出码 | main.cpp:106/118/129/394/436/466/492/838, cli_report.cpp:77 |
| FR-CLI-12 | 对外自我描述：--help 与 docs/cli-contract.json | cli_args.cpp:148-551, docs/cli-contract.json:11 |

### DP（本层用什么载体）
| ID | 载体 | 证据 |
|---|---|---|
| DP-CLI-1 | Options 结构（67 字段） | cli_internal.h:73-192 |
| DP-CLI-2 | parseArgs 的 if/else 链（71 个 --flag 字面量） | cli_args.cpp:552-930 |
| DP-CLI-3 | kUsage 内联帮助字符串（404 行） | cli_args.cpp:148-551 |
| DP-CLI-4 | kPresets 表 + applyPreset（5 knob） | cli_args.cpp:114-146 |
| DP-CLI-5 | preset-file 手写 JSON 扫描器（27 个 camelCase 键） | cli_args.cpp:338-550 |
| DP-CLI-6 | explicitFlags + namedAny 守卫 | cli_internal.h:125, cli_args.cpp:340-470 |
| DP-CLI-7 | loadObj / loadObjPolygons | cli_mesh_io.cpp:50, 201 |
| DP-CLI-8 | writeObj（含 UV 通道选择启发式） | cli_mesh_io.cpp:491 |
| DP-CLI-9 | writeGlb + loadSkinningFromGlb + 私有 JSON 微解析 | cli_mesh_io.cpp:707, 983-1216 |
| DP-CLI-10 | measureGeometry / guessUnit / resolveUnit | cli_mesh_io.cpp:365, 408, 427 |
| DP-CLI-11 | configureRemesher lambda（42 次 setX 调用，读 38 个 options 字段） | main.cpp:176-230 |
| DP-CLI-12 | main() 线性流程本体 | main.cpp:64-839 |
| DP-CLI-13 | ProgressSink + g_interrupted + reportProgress | cli_internal.h:213-224, cli_report.cpp:57-112 |
| DP-CLI-14 | JSON 序列化函数簇（topology/uvStats/morph/flow/budget/effectiveParams） | cli_report.cpp:142-831 |
| DP-CLI-15 | 健康判定函数簇（6 个 report*Health） | cli_report.cpp:236, 833, 867, 890, 971, 993 |
| DP-CLI-16 | buildAdvisory（3 个阈值、1 段人读理由） | cli_report.cpp:1026-1125 |
| DP-CLI-17 | core Log 单例 sink/level | core/base/logging.h:44-75, main.cpp:87-90, cli_report.cpp:133 |
| DP-CLI-18 | 退出码常量（0/1/2/3/130） | main.cpp:106, 436, 466, 492, 838; cli_report.cpp:77 |
| DP-CLI-19 | docs/cli-contract.json（60 长 flag） | docs/cli-contract.json:11-253 |
| DP-CLI-20 | docs/cli-help.txt 快照（67 长 flag） | docs/cli-help.txt |
| DP-CLI-21 | replaceFile / writeReportFile 原子落盘 | cli_mesh_io.cpp:482, cli_report.cpp:216 |
| DP-CLI-22 | ProgressSink.temporaryOutput（中断清理的路径副本） | cli_internal.h:219, main.cpp:166 |

## 3. 层内设计矩阵

行=FR，列=DP（DP1..DP22 即 DP-CLI-1..22）。X 见表后逐条理由。

|      | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 | 12 | 13 | 14 | 15 | 16 | 17 | 18 | 19 | 20 | 21 | 22 |
|------|---|---|---|---|---|---|---|----|---|----|----|----|----|----|----|----|----|----|----|----|----|----|
| FR1  | X | X | X | X | X | X | 0 | 0 | 0 | 0  | 0  | 0  | 0  | 0  | 0  | 0  | 0  | X | X | X | 0 | 0 |
| FR2  | X | X | 0 | X | X | X | 0 | 0 | 0 | 0  | 0  | 0  | 0  | 0  | 0  | 0  | 0  | 0 | 0 | 0 | 0 | 0 |
| FR3  | 0 | 0 | 0 | 0 | 0 | 0 | X | 0 | X | X  | 0  | X  | 0  | 0  | 0  | 0  | 0  | X | 0 | 0 | 0 | 0 |
| FR4  | X | 0 | 0 | X | 0 | 0 | 0 | 0 | 0 | 0  | X  | X  | X  | 0  | 0  | 0  | X | X | 0 | 0 | 0 | X |
| FR5  | X | 0 | 0 | 0 | 0 | X | 0 | 0 | 0 | 0  | X  | X  | X  | 0  | 0  | 0  | X | 0 | 0 | 0 | 0 | 0 |
| FR6  | 0 | 0 | 0 | 0 | 0 | 0 | 0 | X | 0 | 0  | 0  | X  | X  | 0  | 0  | 0  | 0  | X | 0 | 0 | 0 | X |
| FR7  | X | 0 | 0 | 0 | 0 | 0 | 0 | X | X | 0  | 0  | X  | 0  | X  | 0  | 0  | 0  | X | 0 | 0 | X | 0 |
| FR8  | X | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | X  | X  | X  | X  | X  | X  | X  | X | 0 | X | 0 | X | 0 |
| FR9  | X | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0  | 0  | X  | 0  | X  | X  | X  | 0  | 0 | 0 | 0 | 0 | 0 |
| FR10 | 0 | 0 | X | 0 | 0 | 0 | 0 | 0 | 0 | 0  | 0  | X  | 0  | X  | 0  | 0  | 0  | X | X | 0 | 0 | 0 |
| FR11 | 0 | X | 0 | 0 | 0 | 0 | X | X | 0 | 0  | 0  | X  | 0  | X  | 0  | 0  | X | X | 0 | 0 | X | 0 |
| FR12 | 0 | X | X | 0 | 0 | 0 | 0 | 0 | 0 | 0  | 0  | 0  | 0  | 0  | 0  | 0  | 0  | 0 | X | X | 0 | 0 |

### X 的判定理由（只列会传导业务变更的，纯工具调用不记 X）
- FR1×DP1/2/6/18：解析直接写 Options（cli_args.cpp:601 等）、matched 到 explicitFlags（913-914）、失败即置 exitCode（27 处 `*exitCode = 1`）。改 Options 字段即改解析。
- FR1×DP3：--help 在解析器内部退出（579-583），且在缺 input 时把 kUsage 打到 stderr（916-920）→ 帮助文本与解析器同生共死。
- FR1×DP4/DP5：applyPreset(923) 与 applyPresetFile(927) 是 parseArgs 的尾段，属于解析流程而非独立用例。
- FR1×DP19/20：契约声明了"解析器该接受哪些 flag"（docs/cli-contract.json:11-253），改解析集必须同步。
- FR2×DP4/5/6：preset 与 file 三层覆盖顺序（923→927）与 namedAny 守卫共同定义"谁赢"，三者任一改动都会改变最终 knob。
- FR2×DP1：file 的键名就是 Options 字段名（cli_args.cpp:419-527），加字段才能加键。FR2×DP19 记 0：preset-file 的 27 个键**没有任何契约文件声明**（§6 待核实项）。
- FR3×DP7/9/10：三个 reader + 量测都在同两条路径上被 main 调用（98-131, 508）；FR3×DP12：读入顺序被 main 写死。FR3×DP18：任一步失败 return 1（106/118/129）。
- FR4×DP11/12/13/17/18/22：编排点的每一次分支都改这些载体（见 §4 链 5）；auto-select 的候选配置也走同一个 lambda（main.cpp:417-418）。
- FR4×DP1：buildCandidates 直接吃 options.preset 与 options.autoCandidates（415-416）。
- FR5×DP6：uvMarginSet/symmetryPlaneSet 两个"用户是否显式给过"的标记在 lambda 内决定是否调用 setter（207, 220）——下发语义依赖解析期产物。
- FR5×DP17：setReportEnabled（225）把 --quiet/--verbose 翻译成核心的静默开关。
- FR6×DP22/DP8：中断清理删的是 `options.output + ".tmp"`（main.cpp:166），而 writer 自己构造 `path + ".tmp"`（cli_mesh_io.cpp:507）；两个字符串必须永远相等，编译期无约束。
- FR7×DP14：writer 回填 `*uvMode`（cli_mesh_io.cpp:642-651），main 再覆盖成 "seam"（470-471）并原样进报告（680）→ 报告里的 uvMode 由 writer 决定。
- FR7×DP12：glb 路径由 main 手工剥扩展名拼接（477-484），不在 IO TU 内。
- FR8×DP12：result 事件 120 行是在 main 里拼的（638-757），不是 cli_report 的函数；两份 JSON 生成点（main 拼 result、cli_report 拼子块）必须互相同步字段名。
- FR8×DP15/16：suggestions 向量由 report*Health 填充（890-1025），再在 main 序列化（713-719）。
- FR8×DP19：契约逐点校验 result 的字段子集：contract 共列 112 个字段路径（result 18 / build 4 / topology.output 10 / uvStats 50 / morph 17 / flow 13，docs/cli-contract.json:261-386），而 result 事件实际有 36 个顶层键（main.cpp:641-756）——顶层只覆盖一半，uvStats 覆盖最全，这正是契约的取舍而非全覆盖。
- FR9×DP1：阈值判定读的就是 Options（如 853 `options.exactTargetQuads` 决定措辞），改默认值会改判定文案。
- FR10×DP3/DP14/DP19：版本串同时出现在 kUsage 首行（148）、versionLine（333-339）、build 块（723-726）与契约 R20（docs/cli-contract.json 的 roundCoverage.R20）。
- FR11×DP2/DP7/DP8/DP14：错误消息在四个载体里各自构造（cli_args 的 fprintf、loadObj 的 *error、writeObj 的 *error、errorEvent），无统一错误类型。
- FR12×DP2/3/19/20：四份 flag 清单已经从同一源分裂（§5.2 计数）。

### 行列重排与评级
把列按"被多少 FR 触及"排序：DP12(9) > DP14(7) > DP1(7) > DP17(5) > DP13(5) > X；行按首次非零列排序。重排后**无法化为下三角**，存在 4 个闭环：
1. FR1→DP2→FR5→DP11→FR8→DP14→FR9→DP15→FR8（报告与判定互喂）
2. FR4→DP13→FR6→DP22→FR7→DP8（进度/中断/写出）
3. FR1→DP19→FR12→DP3→FR1（契约与帮助互为真相）
4. FR2→DP5→FR6→DP1→FR2（explicitFlags 先写入、file 后读，顺序即契约）

**评级：严重耦合（含环），局部解耦。** 维度检查：DP=22 > FR=12。不是"职责过度集中"（DP 不少），而是**冗余载体**——同一个 FR 有 2~4 个平行实现：FR12 有 4 份 flag 清单，FR1 有解析链+explicitFlags+exitCode 三个半独立载体，FR8 有 main 内联 payload 与 cli_report 子块两套生成器。且 DP12+DP14 实际承担 12 个 FR 中的 9 个（839+1128 行），在"功能集中度"上是事实上的两个上帝 TU。

## 4. 耦合链

**链 1｜DP-CLI-2 → FR-CLI-5 → DP-CLI-11（契约重复：flag→字段映射写两遍）**
源码：cli_args.cpp:602-616（flag→字段）与 cli_args.cpp:422-436（preset-file 键→字段，用 `namedAny({"−−sharp-edge"})` 反查）。传导机制：契约重复（同一映射的两个文本副本）。风险场景：把 `--sharp-edge` 改名为 `--crease-angle`，须同时改 6 处（parseArgs、applyPresetFile 的 namedAny 表、kUsage、docs/cli-help.txt、docs/cli-contract.json、gui/internal/job/params.go:261）。漏掉 applyPresetFile 的后果是**静默**的：preset-file 里的 sharpEdgeDegrees 会覆盖命令行显式值，而 smoke_contract 只查 "contract→help"（tools/smoke_contract.py 第 1 项检查），查不出。

**链 2｜DP-CLI-11 → FR-CLI-8 → DP-CLI-14（下发维度 ≠ 回显维度）**
源码：lambda 读 38 个 options 字段、调 42 个 setter（main.cpp:176-230）；effectiveParamsJson 只回显 34 个键（cli_report.cpp:791-831）。传导机制：共享可变状态（同一个 Options 被两个 TU 以不同子集读取）。风险场景：新增 `setCoverAttempts`(202) 这类 knob 后，effective_params 不会自动带上；现在已漏 7 个真正下发过核心的 knob：coverAttempts(202)、curlMode(203)、uvSplitSelfOverlap(212)、uvOverlapTarget(213)、featureDegrees(218)、intent(189)、measureDeviation(214)。批处理侧拿 effective_params 复现一次运行，会得到一个**不同**的配置。

**链 3｜DP-CLI-13 → FR-CLI-6 → DP-CLI-22/8（临时文件路径双写）**
源码：main.cpp:166 `sink.temporaryOutput = options.output + ".tmp"`；cli_mesh_io.cpp:507 `const std::string temporaryPath = path + ".tmp"`。传导机制：契约重复（同一命名规则两处实现）。风险场景：writer 改成 `path + ".part"` 或加 pid 后缀以防止并发写同一目标，SIGINT 时 reportProgress 删的是旧名（cli_report.cpp:75-76），用户会在输出目录看到一个看起来像结果的半成品——正是这条清理逻辑存在的理由。

**链 4｜DP-CLI-9 → FR-CLI-3 → DP-CLI-7（两个 reader、两套容错）**
源码：loadObj 对越界索引直接 `continue`（cli_mesh_io.cpp:168, 172），只在"整体没有三角形"时才把 skippedFaces 说出来（186-192）；loadObjPolygons（201）是第二套 OBJ 解析，专供回读校验。传导机制：契约重复 + 异常处理负担外移。风险场景：输入有 30% 坏面时，run 照常成功并输出一个"少了三成表面"的四边形网格，报告里 topology.input 只反映被接受的部分，没有任何字段说明丢了什么；改 loadObj 的容错策略必须同步 loadObjPolygons，否则回读比对（main.cpp:508-513）与首读会给出不同的面集。

**链 5｜DP-CLI-11 → FR-CLI-4 → DP-CLI-12（无类型契约：42 次调用 vs 5 维搜索）**
源码：main.cpp:176 `const auto configureRemesher = [&](AutoRemesher::AutoRemesher* target, const AutoRemesher::CandidateParams& params, bool forSearch)`，体内 **42 个 setter 调用**（179-228），其中 8 处按 `forSearch` 硬改写（204/205/214/215/217/219/225/226）；`CandidateParams` 只有 6 个字段（candidateselector.h:34-41：label + sharpEdgeDegrees/adaptivity/anisotropy/smoothNormalDegrees/edgeScaling）。传导机制：回调倒置 + 隐式参数（lambda 以 `[&]` 捕获 38 个 options 字段 + 7 个外部变量）。风险场景：候选搜索把 5 个 knob 当搜索空间，实际输出由 42 维配置决定；新增一个 knob（例如 uvOverlapTarget）后想"让候选也搜它"，只能改 CandidateParams + buildCandidates + forSearch 分支三处，且编译期不会提示漏改——搜索空间的**声明**与**实现**之间没有类型连接。这是本层最贵的一条：它使 auto-select 的评分不可解释（两个候选"参数相同"却产出不同质量）。

**链 6｜DP-CLI-17 → FR-CLI-4 → DP-CLI-12（进程级单例 + 顺序即契约）**
源码：core/base/logging.h:44-54（`Log::sink()`/`level()` 是函数内 static，全进程一份）；main.cpp:87-90 安装 sink/level，main.cpp:232 才构造 remesher。传导机制：共享可变状态 + 隐式调用顺序。风险场景：任何在 87 行之前构造 AutoRemesher（或提前调用 remesh）的改动都会让核心诊断**永久静默**且不报错——Log::write 在无 sink 时直接返回（logging.h:66-75）。并且 stderrLogSink 丢弃 level 参数（cli_report.cpp:135 `(void)level;`），级别过滤只发生在核心侧；若将来有人把 --quiet 改成只设 logLevel 不设 quiet，报告层仍会打印（因为它判的是 `options.quiet`，如 205、366、761）。

**链 7｜DP-CLI-3/19/20 → FR-CLI-12 → DP-CLI-2（四份清单已分裂）**
源码见 §5.2。传导机制：契约重复（4 个文本副本，无单一真相）。风险场景：用户按 `docs/cli-contract.json` 写流水线（它是最"正式"的那份），会不知道 `--auto-select`、`--material-boundaries`、`--density-map`、`--no-uv-pack` 等 11 个能力存在；反过来按 --help 写的人会以为 `--seal-closed-holes`（cli_args.cpp:665）可用，而快照 docs/cli-help.txt 里没有它——两份公开文档互相矛盾。

## 5. 信息公理坏味道

### 5.1 配置开关数（硬问题 B）
- Options 共 **67** 字段（cli_internal.h:73-192），其中 **59** 是可设 knob，**8** 是簿记字段且**无对应 flag**：
  `adaptivitySet`(86)、`anisotropySet`(87)、`sharpEdgeSet`(88)、`smoothNormalSet`(89)、`edgeScalingSet`(90)、`symmetryPlaneSet`(114)、`uvMarginSet`(149)、`explicitFlags`(125)。
- **flag 但无 Options 字段**：`-h/--help`（cli_args.cpp:579-583）与 `-v/--version`（584-590），4 个拼写，控制流直线退出。除此之外无空档。
- 71 个长 flag 中，69 个映射到 59 个字段（余下 2 个是 help/version）= 靠 10 类别名/正反拼写：`--model-type→preset`、`--legacy-target-quads→exactTargetQuads`、`--absolute-tolerance` / `--relative-tolerance`、`--keep-all-islands→keepIslandFraction=1e-9`（643）、`--legacy-holes/--graded-holes`、`--seal-closed-holes/--no-`、`--symmetry/--symmetry-mode`（两个 flag 共享 symmetryMode+symmetryAxis）、`--flow-metrics/--no-`、`--uv-pack/--no-`、`--clean-degenerate/--no-`、`--uv-split-self-overlap/--no-`。
- 布尔开关 **31** 个（67 字段中 bool 计数）；"负向拼写" **7** 个 `--no-*`（--no-uv、--no-normals、--no-uv-pack、--no-clean-degenerate、--no-seal-closed-holes、--no-flow-metrics、--no-uv-split-self-overlap），另有 4 组隐式正反（--uv-pack、--clean-degenerate、--seal-closed-holes、--flow-metrics、--uv-split-self-overlap 各带 `--no-` 兄弟）。
- 顺序敏感度：**4 处**同 flag 多次出现语义不同（--quiet 置 logLevel=0 于 879-881；--log-level normal 又把 quiet 清回 false 于 887-889）→ `--quiet --log-level normal` 与反序结果不同。
- 失效组合：`--uv-mode vertex` 使 `--uv-pack-items` 无效（main.cpp:205，报告侧 uvPackItemsName 复述，cli_report.cpp:384）→ 2 个 flag 的 3×2 组合里 1/3 静默无效。

### 5.2 契约重复份数 = 5 份 flag 清单 + 2 份 camelCase schema（硬问题 C）
| 载体 | 长 flag 数 | 与解析器的差 |
|---|---|---|
| cli_args.cpp parseArgs（真相） | 71（含 --help/--version） | — |
| cli_args.cpp kUsage 内联（148-551） | 69 | 缺 `--feature-deg`(802)、`--flow-metrics`(760) |
| docs/cli-help.txt 快照 | 67 | 再缺 `--relative-tolerance`(638)、`--seal-closed-holes`(665) |
| docs/cli-contract.json | 60 | 再缺 11 个（下表） |
| gui/internal/job/params.go:252-287 | 12 | Go 侧独立 argv 构造，从不发 --preset |

**「契约有但代码无」：空**（contract 的 60 个长 flag 全部在 parseArgs 中出现，含 `-i/-o/-q/-h/-v` 五个短拼写）。
**「代码有但契约无」：11 个**
`--auto-select`(671)、`--auto-candidates`(673)、`--density-from-vertex-color`(676)、`--density-map`(678)、`--material-boundaries`(680)、`--feature-deg`(802)、`--flow-metrics`(760)、`--no-uv-pack`(869)、`--uv-pack`(867)、`--relative-tolerance`(638)、`--seal-closed-holes`(665)。
（`--relative-tolerance` 与 `--seal-closed-holes` 同时缺席 help.txt，属"双重未声明"；`--feature-deg`、`--flow-metrics` 连 --help 都没有，是**隐形 flag**。）
`plannedFlags` 内容：`[]` 空数组（docs/cli-contract.json:253）。
门禁为什么没发现：tools/smoke_contract.py 只做单向断言——"contract 里的 flag 必须出现在 --help"（第 1 项检查）与"contract 里的 JSON 字段必须出现在 result"，从不做 help/代码 → contract 的反向检查；`--check-help` 是可选参数（argparse 定义，默认 None），且 2 个新 flag 未进快照即说明该门在其他流程里没带 `--check-help` 跑。
camelCase 两份：preset-file 接受 **27** 键（cli_args.cpp:419-527），effective_params 输出 **34** 键（cli_report.cpp:795-829）。后者有 6 个 preset-file 根本不认的键（uvPackItems/flowMetrics/uvPackRepairs/twistRelax/twistRelaxStrength/outputFormat），前者有 0 个专属键 → **能读到的 knob 无法写回，能写的 knob 未必读得到**。

### 5.3 共享可变状态（4 处）
1. `g_interrupted`：定义于 cli_report.cpp:57，声明于 cli_internal.h:245，由信号处理器写（59-62）、由 core 的进度回调读并 `std::_Exit(130)`（70-78）。
2. `Log::sink()/level()`：core/base/logging.h:44-54 的函数内 static，全进程一份（见链 6）。
3. `ProgressSink`：以裸指针经 setTag 交给核心（main.cpp:228），含 mutex/lastValue/lastEmit/temporaryOutput 五个可变字段（cli_internal.h:213-224）。
4. `Options`：以指针穿行 4 个 TU 的 52 个函数声明（cli_internal.h:247-352），无 const 保护，parse 阶段与 report 阶段都可写。

### 5.4 隐式前置条件（5 条顺序契约，全部靠注释维持）
1. applyPreset 必须在 parseArgs 末尾、applyPresetFile 之前（cli_args.cpp:923→927）。
2. explicitFlags 必须在 applyPresetFile 之前填好（913-914 在 for 循环内，file 在循环外）。
3. Log::setSink 必须在构造 AutoRemesher 之前（main.cpp:87 vs 232）。
4. `sink.temporaryOutput` 必须在 writeObj 之前按同一命名规则设好（166 vs cli_mesh_io.cpp:507）。
5. progress handler 只在 `--json||--progress` 时挂载（main.cpp:226-229），因此 check-only 路径（265-395）永远没有进度；core 的 report 输出被 `!quiet && !verbose` 关掉（225）后，只能靠 CLI 自己再打一遍 phaseReport（562-569）——verbose 语义分居两处。

### 5.5 阈值/策略常数住在格式化 TU（cli_report.cpp，6 个）
`|error|<=0.05`（765）、`>=12000` 小预算分界（870）、`overshoot>0.08`（873）、`|error|>0.10`（847）、`overlapPct<1.0`（393）、`longestBoundaryLoop>65`（1107）。这些是"这次运行合格吗"的业务判据，却与 JSON 序列化共处一文件；改其中一个阈值不需要改任何接口，也没有单测锚点（[待核实]：src/ 下是否有覆盖这些阈值的测试）。

### 5.6 异步/并行边界（1 处）
reportProgress 是唯一的并发点：mutex（79）、单调化（86-87）、40ms 节流（92-94）；正确性前提是"核心只从一个线程回调进度"，该前提**没有任何断言保护**（cli_report.cpp:65-112）。TBB 线程数用 `__has_include` 两套 API 二选一（main.cpp:42-54, 398-408），legacy 分支只 `new task_scheduler_init` 不显式销毁以外的生命周期管理。

### 5.7 静默降级（可诊断性被压平，硬问题 6）
- loadObj 丢坏面不报告（cli_mesh_io.cpp:161/168/172），成功路径零字段说明（186-192 只在彻底失败时提 skippedFaces）。
- 回读失败只发一个 warning `output_reload_failed`（main.cpp:512），result 里 `topology.exported=null` 与 `same=false` 无法区分"没读到"与"读到了但不一致"（658-659）。
- 全层 **0 个 try/catch**（4 个 TU 实测），核心异常直接终止进程；core 侧只有 bool 返回 + `lastError()`（main.cpp:431-437），空消息退化为 "remeshing failed"。
- 退出码 1/2/3/130 覆盖"参数或 IO"/"重网格失败"/"写出失败"/"中断"（106/436/466/77），**没有**区分"核心内部崩溃"与"写出失败"（[待核实] 未捕获异常在本平台的实际退出码）。

## 6. 反证与待核实

**试图证伪但失败的假设**
1. "CLI 只通过公共门面访问核心"——证伪成功（core/base/logging.h 直连，§1）。
2. "contract 只是 help 的超集，方向单一"——证伪：contract(60) 严格小于 help.txt(67) 与解析器(71)，且 help.txt 又小于 kUsage(69)。
3. "preset-file 里的 preset 键等价于 --preset"——证伪：applyPreset 已在 923 执行完，file 的 preset 键只写 `options->preset`（cli_args.cpp:459-460），不再重跑 5 个 knob。presets/scan-shell.json:2 声明 `"preset":"hard-surface"`，但其 sharpEdgeDegrees/smoothNormalDegrees 从未被设置，最终取 organic 的 60/0（kPresets:115 vs 119）→ **报告里的 preset 名与实际 knob 不符**。
4. "effective_params 是完整回显"——证伪（§5.1/链 2，34/67）。
5. "JSON 报告有消费者驱动"——部分证伪：gui/internal/job/stream.go 只解析 22 个键（type/value/status/level/message/lines/output/seconds/vertices/quads/nonQuads/triangles/version/input/targetQuads/deviation/at/samples/unresolved/mean/p50/p95/max），**不读** effective_params/uvStats/morph/flow/topology/suggestions。result 的 36 个顶层键（main.cpp:641-756）里契约只列 18 个，其余键的唯一消费者是 tools/smoke_contract.py 的存在性检查（只查在不在，不查值）。

**[待核实]**（矩阵中标注为 X 但仅由注释/命名一致性支撑的单元）
1. FR8×DP11 的 `measureDeviation` 是否真在非 forSearch 路径下生效（main.cpp:214）→ 需读 src/core/pipeline/autoremesher.cpp 的 setMeasureDeviation 实现。
2. MSVC 下未捕获异常的退出码是否与"写出失败=3"（main.cpp:466/492）冲突 → 需看 CMakeLists.txt 有无 `/EHsc`（实测无 EHsc 字样）与 src/cli 是否编进同一 DllMain/SEH 包装。
3. preset-file 的 27 键除 smoke_contract 外是否有第二处校验 → tools/check_boundaries.py、tools/smoke_cli.py 未见（需通读 tools/*.py）。
4. `--auto-select` 在 GUI 侧是否可用 → gui/internal/job/params.go:252-287 未发送，需看 gui/internal/job/manager.go 是否另有分支。
5. §5.5 的 6 个阈值是否有测试锚点 → 需看 tests/ 或 tools/retest_matrix.py。
6. cli_mesh_io.cpp 的 GLB writer 是否与 core 侧存在重复实现 → 实测 src/core 下无 "glTF/glb" 字样，倾向"无重复"，但需确认 thirdparty 是否带入 glTF 代码。

## 7. 本层 Top-3 重构候选

### T1｜用一张参数表替换 4 份 flag 清单（消除链 1、链 7）
- 消除的耦合链：DP-CLI-2/3/19/20 ↔ FR-CLI-1/12 的闭环（§3 环 3）。
- 解耦 DP：新增 `src/cli/cli_spec.{h,cpp}`——一个 `struct FlagSpec { const char* longName; const char* shortName; const char* alias; const char* kind; const char* help; int Options::*intField; double Options::*dblField; ... }` 的静态数组；parseArgs 变为查表循环，kUsage/--help 由表生成，docs/cli-contract.json 由 `--emit-contract` 从同一表导出（contract 变成生成物而非手写真相）。`applyPresetFile` 的 `namedAny` 列表同样由表推导（键 → 该键对应的 longName 集合）。
- MVP 边界：改 cli_args.cpp（解析与帮助生成）、新增 cli_spec.{h,cpp}；**必须保持不动**：所有 71 个 flag 的拼写与别名、kUsage 的逐字节输出（否则 docs/cli-help.txt 门禁红）、Options 字段布局、cli_internal.h 的对外函数签名。CMake 需在 CMakeLists.txt:101-105 的 \`add_executable(autoremesher ...)\` 里增列新源（cli 源是显式列表，不经 core_sources.cmake 生成）。
- 回归：tools/smoke_contract.py（contract→help 与 JSON 字段检查）+ 生成后 `--write-help` 与 docs/cli-help.txt 做 diff，diff 必须为空；再补一条**新增的反向断言**：parseArgs 接受的 flag 集合 ⊆ contract.flags，这条一加，§5.2 的 11 个缺口立刻变红。

### T2｜把"配置下发"从 lambda 提为带类型的参数对象（消除链 2、链 5）
- 消除的耦合链：DP-CLI-11 → FR-CLI-4/5 → DP-CLI-14（环 1 的一段）。
- 解耦 DP：新增 `cli_config.h` 里的 `struct RunConfig`（59 个 knob 的扁平结构，字段名 = Options 字段名），由 `RunConfig fromOptions(const Options&)` 一次生成；`applyConfig(AutoRemesher*, const RunConfig&, RunMode)` 成为唯一 setter 出口；`CandidateParams` 扩为 `{ RunConfig base; std::vector<Knob> searchSpace; }`（把"搜索哪几维"显式化，替掉 8 处 forSearch 硬改写）；`effectiveParamsJson(const RunConfig&)` 改为按字段全量回显（编译期用 `static_assert(sizeof...)` 或一张 X-macro 表保证不漏）。
- MVP 边界：改 main.cpp 的 176-230 与 cli_report.cpp:791-831；**必须保持不动**：AutoRemesher 的 setter 名称与语义、CandidateParams 的 5 个 knob 默认值（candidateselector.h:36-40）、result.effective_params 的现有 34 个键名（新增键只能追加）。core 侧只增不改：Candidateselector 需要接受新的搜索空间描述，属 pipeline 层变更，须与 task-1/task-2 的 owner 对齐。
- 回归：现有 tools/smoke_contract.py 的 result 字段检查 + 新增断言"effective_params 的键集 == RunConfig 的 knob 集"；再跑 tools/retest_matrix.py 对比 auto-select 的 winner 与评分是否在容差内一致（无则先用 3 个固定模型 + `--auto-select` 生成基线 JSON 落盘）。

### T3｜把"健康判定"从格式化 TU 剥离为独立策略层（消除 §5.5 与链 2 的语义侧）
- 消除的耦合链：DP-CLI-15/16 ↔ FR-CLI-8/9（环 1 的另一段）。
- 解耦 DP：新增 `src/cli/cli_health.{h,cpp}`：`struct Thresholds`（6 个常数集中一处，可被 preset-file 或环境变量覆盖）+ `struct Finding { code, value, message, suggestion, severity }`；report*Health 改为"返回 `std::vector<Finding>`"，输出（JSON 事件 / stderr 行 / suggestions 数组）降级为纯渲染。
- MVP 边界：改 cli_report.cpp 的 833-1025（6 个函数签名）与 main.cpp 的 559-618 调用点；**必须保持不动**：warning 的 `code` 字符串（消费者按码过滤，如 `closed_input_left_open`、`symmetry_mismatch`）、`value`/`message`/`suggestion` 字段名、warning 的**发出顺序**（main.cpp:571-574 的 4 次调用顺序即日志顺序）。
- 回归：现有 fixtures 上抓 stderr 与 JSON 事件做 golden diff（顺序敏感），断言 code 集合与顺序不变；新增单测直接喂 `Finding` 的边界值（如 requested=11999/12000、overshoot=0.079/0.081），把这 6 个阈值从"只能靠集成测试"变成"可断言"。
