# reaudit — 2026-11-30 重审、修复与落地记录

> 状态：2026-11 快照 / 对应 commit `0374d9b` 前后的重审与修复栈 / 历史记录（目录索引，架构现状以 `ARCHITECTURE.md` 为准）

这一目录是**时间点记录**：审计当时看到的形状、修复前后对照、以及每一阶段的证据。
当前架构只以 [ARCHITECTURE.md](../../ARCHITECTURE.md) 为准；两者冲突时，以现状文档为准。

## 报告

| 文件 | 内容 |
|---|---|
| `01-dependency-chains.md` | 依赖图、闭包、深度、放大、合并基线 |
| `02-compile.md` | 目标图、公共头、幽灵源、拆分实验（审计时快照） |
| `03-runtime.md` | 进程边界、全局态、env、取消（审计时快照） |
| `04-code.md` | 头契约、IWYU、共享状态、重复真相 |
| `05-ad.md` | 12×12 重导、独立性、信息量、分离机制矩阵 |
| `06-fix-verification.md` | 第一轮修复（D1/D3/D7 + D6 部分）的独立核验 |
| `07-d2b-d4b-d6.md` | 链接包、模块编译视图、`runConfig` 归因 |

## 数据

| 文件 | 内容 |
|---|---|
| `chains.json` / `chain_metrics.json` | 依赖边与闭包指标 |
| `separation-matrix.json` | 分离机制矩阵（L0–L4） |
| `ad_matrix.json` | 12×12 AD 重导与检验结果 |
| `runtime-state.json` / `code-facts.json` | 运行期与代码面的抽取结果 |

## 脚本与探针

| 路径 | 用途 |
|---|---|
| `chain_graph_metrics.py` / `chain_metrics.py` | 依赖图指标（需要时重跑） |
| `ad_matrix.py` | 独立性与叶子消去检验 |
| `chain-probe/` / `compile-probe/` | 编译探针的日志与一次性脚本 |
| `evidence/` | 运行期 hash、report、stderr；`.obj` 产物不入库，用对应命令重跑即可 |

`.obj` 是被测输出，不是证据本身：每条 `*.report.json` / `*.jsonl` 都带着当时的 argv 与二进制标识，重跑可以逐项复算。
