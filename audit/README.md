# audit/ — 证据快照索引

> 状态：2026-12 索引 / 对应 commit `3826df23` 的工作树 / 当前有效（只描述本目录各文档的时间与效力，不改写任何结论）

本目录是**时间点证据**，不是现状说明。现状只以三处为准：`ARCHITECTURE.md`、
`audit/axiom/matrix.json`（FR×DP 单一真相）与 `audit/axiom/verify/`（每格凭什么这么填）。
下表回答「哪份文档还能当依据」。每份文档开头的 `> 状态：` 行给出该文档自己的时间与效力，
比本表更细。

| 文档路径 | 主题 | 时间 | 状态 | 现在还能不能当依据 |
|---|---|---|---|---|
| `architecture-audit-v1.md` | 全仓公理化诊断：分层、独立性、信息量、P0 计划 | 2026-11（`2586725`） | 历史记录 | 不能当现状；结论已被 `reaudit/` 与现行 `ARCHITECTURE.md` 取代，只作问题线索 |
| `findings-cli.md` | CLI 层 FR/DP 审计 | 2026-11 | 历史记录 | 不能；flag 名与 TU 划分都已变（如 `--no-graded-holes` → `--legacy-holes`） |
| `findings-extract.md` | extract / cover / param 三层审计 | 2026-11 | 历史记录 | 不能当现状；分层结论可当背景 |
| `findings-gov.md` | 治理门、构建路径、文档声明审计 | 2026-11 | 历史记录（FR-1..FR-10 图例仍被引用） | 半能：**FR-1..FR-10 定义**仍是 `tools/gates/manifest.json` 的图例来源；门清单与行号已过时 |
| `findings-gui.md` | GUI 层审计（参数多真相、终态推导） | 2026-11（`2586725`） | 历史记录 | 不能；GUI 已按 knob 表重构，`internal/job/params.go` 是唯一清单 |
| `findings-pipeline.md` | pipeline 门面与编排层审计 | 2026-11 | 历史记录 | 不能当现状 |
| `evidence/measurements.md` | Lead 独立采集的门实跑与计数 | 2026-11（`2586725`） | 历史记录 | 不能；门输出与会话数已变 |
| `axiom/01-dependent-domain.md` | include 图、分层、文件级耦合环 | 2026-11（`b069ba2` 工作树） | 历史记录 | 不能当现状数字；方法可复用 |
| `axiom/02-functional-matrix.md` | FR×DP 重导与独立公理 | 2026-11（`b069ba2` 工作树） | 已被 `audit/axiom/matrix.json` 取代 | 不能；矩阵以 `matrix.json` + `ARCHITECTURE.md` §4.3 为准 |
| `axiom/03-information.md` | 信息量、自由度、静默降级扫查 | 2026-11（`b069ba2` 工作树） | 历史记录 | 不能当现状；降级清单可当检查项 |
| `axiom/04-gui-domain.md` | GUI 跨进程契约的独立性与变更成本 | 2026-11（`b069ba2` 工作树） | 历史记录 | 不能；GUI 契约已重构（knob 表 + 覆盖测试） |
| `axiom/05-verification.md` | 门禁实跑真值与过期声明登记册 | 2026-11（`b069ba2` 工作树） | 历史记录 | 不能当现状；「过期声明登记册」一节可当线索 |
| `axiom/verify/README.md` | 矩阵每格的证据口径与配对规则 | 2026-12 | 当前有效（该目录的索引） | **能**：配对规则仍生效；文中的计数与 `repo_head` 以 JSON 实际值为准 |
| `reaudit/README.md` | reaudit 目录索引 | 2026-11（`0374d9b`） | 历史记录 | 目录导航可用，结论不能当现状 |
| `reaudit/01-dependency-chains.md` | 依赖链闭包、深度、放大 | 2026-11（`0374d9b`） | 历史记录 | 不能当现状数字；脚本可重跑 |
| `reaudit/02-compile.md` | 编译期分离、公共头、幽灵源 | 2026-11 | 历史记录 | 不能当现状 |
| `reaudit/03-runtime.md` | 进程边界、全局态、env、取消 | 2026-11（`0374d9b`） | 历史记录 | 不能当现状 |
| `reaudit/04-code.md` | 头契约、IWYU、共享状态 | 2026-11（`0374d9b`） | 历史记录 | 不能当现状（文中 `server/paths.go` 等文件已不存在） |
| `reaudit/05-ad.md` | 12×12 AD 重导、分离机制矩阵 | 2026-11（`0374d9b`） | 历史记录 | 不能；与 `axiom/matrix.json` 是两套读法，引用时要说明是哪一套 |
| `reaudit/06-fix-verification.md` | D1/D3/D7 + D6 修复的独立核验 | 2026-11 | 历史记录 | 不能当现状；可当修复验收方法 |
| `reaudit/07-d2b-d4b-d6.md` | 链接包、模块编译视图、runConfig 归因 | 2026-11 | 历史记录 | 不能当现状 |
| `reaudit/evidence/README-ad-runs.md` | AD 审计的运行对照表（E0–E14） | 2026-11（`0374d9b`） | 历史记录 | 不能；夹具与二进制都已不在树里，数字无法直接复算 |
| `review/00-synthesis-and-plan.md` | #13–#22 审查汇总与执行计划 | 2026-11 | 历史记录（自带进度状态行） | 不能当交付现状；决策表 D1–D10 仍是设计意图记录 |
| `review/01-delivery-status.md` | #13–#22 交付状态矩阵 | 2026-12 | 历史记录 | 不能当现状；可当逐 issue 实现线索 |
| `review/02-code-tour.md` | PR #23–#30 提交栈导读 | 2026-12 | 历史记录 | 不能当现状 |
| `review/03-review-findings.md` | PR #23–#30 评审意见与复核 | 2026-11 | 历史记录 | 不能当现状 |
| `review/m8-gltf-scene.md` | #13/#14 场景导入与 GLB 导出审查 | 2026-11 | 历史记录 | 不能当现状 |
| `review/m9-skin-transfer.md` | #15/#16 蒙皮迁移与镜像审查 | 2026-11 | 历史记录 | 不能当现状 |
| `review/m10-uv-tangent.md` | #17/#18 UV 打包与切线审查 | 2026-11 | 历史记录 | 不能当现状 |
| `review/m11-texture-bake.md` | #19/#20 烘焙与材质回写审查 | 2026-11 | 历史记录 | 不能当现状（文中提案文件名与最终落地不同，见 `src/cli/cli_gltf_textures.*`） |
| `review/m12-contract-gui.md` | #21/#22 多 mesh、契约与 GUI 审查 | 2026-11 | 历史记录 | 不能当现状 |

## 不在本索引范围内

- `audit/axiom/matrix.json`：FR×DP 的**单一真相**，不是快照。
- `audit/axiom/verify/*.json`：矩阵格子的证据来源；`verify/README.md` 已承担该组的索引职责，本文件不重复。
- `audit/tmp/`：一次性草稿区，不作证据。
- `audit/*.py`、`audit/*.json`：可重跑的度量脚本与机器可读证据，不是文档。
