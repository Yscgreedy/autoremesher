# 06 · 并行修复的独立核验（只读源码；只写本文件）

> 状态：2026-11 快照 / 对应 2026-11-30 重建的 `autoremesher.exe` 与工作树 / 历史记录

> 对象：2026-11-30 09:25:58 重建的 `autoremesher.exe`（2,221,056 B）与工作树。数字均为本机现跑；`ARCHITECTURE.md §7.6` 只当被检对象。

## 0. 结论
| 项 | 判定 | 一句话 |
|---|---|---|
| **D1** Eigen 出 base | **通过** | base 下 `Eigen`/`isInCircle` 0 命中；重 TU Eigen 事件 0；公共入口 268/0；`<AutoRemesher/Vector2>` 仅 `-Iinclude` 通过 |
| **D3** cli_spec 进 target | **通过，一处不实** | `cli_spec.obj` 带 `?kFlags@cli@@…`；`static_assert` 真会红（删行 → `72 == 73`）；**exe 里 0 符号**、`flagTable()` 0 调用者 |
| **D7** 门说真话 | **通过** | 105 文件 / 0 违规；R10 41/41；26/26 相对；unresolved 0；两个自造负例全红 |
| **D6**（部分） | **口径内通过** | `--log-level 2 --version` exit 0、`nope` exit 1；两分支都装 handler（代码核验，未发真 SIGINT） |
| **残留** | D2/D4 未做；D5 剩 2 条类型边；D6 剩 4 项 | 见 §5 |

## 1. D1 — Eigen 出 base（通过）
```
$ grep -rn 'Eigen\|isInCircle' src/core/base/              → 0 命中
$ git show HEAD:src/core/base/vector2.h | grep -nE 'Eigen\|isInCircle'
  25:#include <Eigen/Dense>   123:bool isInCircle(...) { Eigen::Matrix4d m; ... }   ← 修复前
$ g++ -std=c++14 -fsyntax-only -Iinclude /tmp/pub_vec2.cpp  → VEC2_ONLY_INCLUDE_EXIT=0
$ g++ … -H src/core/pipeline/autoremesher.cpp | 计数
  852 events / 552 unique / 0 eigen / depth 20   （文档 1096→852、773→552、237→0、23→20，逐项吻合）
$ 同法：parameterizer.cpp 786/0（修复前 1030）；meshmetrics_seams.cpp 232/0（修复前 514）
$ constrainedleastsquares.cpp 521/249   ← 唯一自带 Eigen 的 TU，属其职责，不算泄漏
$ 公共入口（#include <AutoRemesher/AutoRemesher>）268 events / 0 eigen（文档 456→268）
```
修复前对照值来自我 08:52 的 `chain_metrics.json`（同一探针：autoremesher 1096、parameterizer 1030、seams 514、umbrella **547**，不是文档的 456）。

## 2. D3 — cli_spec 真的被编译（通过；一处不实）
```
$ grep -n 'cli_spec.cpp' CMakeLists.txt        → 第 5 个 ClCompile
$ objdump -t …/cli_spec.obj | grep -iE 'kFlags|flagTable'
  [8] ?kFlags@cli@@3QBUFlagSpec@1@B     [621] ?flagTable@cli@@YAPEBUFlagSpec@1@XZ   (obj 53,970 B；文档 53,946)
$ objdump -t …/dist/autoremesher.exe | grep -icE 'kFlags|flagTable'   → 0
$ g++ -fsyntax-only /tmp/spec_neg/cli_spec.cpp                → BASELINE_EXIT=0
$ 删 --input 行 → '(72 == 73)' DROP_EXIT=1；kExpectedFlagCount 73→74 → '(73 == 74)' COUNT_EXIT=1
$ python tools/gen_cli_spec.py --check                        → OK（73/55/46；help、contract、usage 三份一致）
```
**不实**：§7.6「`dumpbin` 可见 `kFlags`」——obj 可见，exe 不可见；`kFlags[]` 只被 `flagTable()` 引用，而它 0 调用者，`/OPT:REF` 会丢掉数组。应写成「表被编译并被断言钉住」。`range` 仍不与 parseArgs 对拍（只原样搬运，文档自认）。

## 3. D7 — 门说真话（通过）
```
$ python tools/check_boundaries.py .   → 105 files, 0 violation(s)                       EXIT=0
  26 forwarding headers (26 relative, 0 <core/...>)；R8 largest autoremesher.cpp 1480/1500；R10 41/41/0 ghost
$ python tools/check_targets.py .      → 41 registered / 41 on disk / 0 violation(s)      EXIT=0
$ python audit/include_graph.py --no-write → 741 directives, 198 edges, alias 132, bare 7, upward 0, unresolved 0   EXIT=0
$ python audit/include_graph.py        → 写 build/include_edges.json (31,548 B 09:29)；audit/include_edges.json 仍 08:43
$ python tools/check_boundaries.py /tmp/bndfix → 2 violation(s)                          EXIT=1
  src/core/base/a.cpp:1 R2 … upward into pipeline (<core/pipeline/p.h>)；extra.cpp R10 not in any CMake list
$ python tools/check_targets.py /tmp/bndfix    → 1 violation(s)（ghost extra.cpp）        EXIT=1
```

## 4. D6（部分）— 取消与日志级别
```
$ autoremesher.exe --log-level 2 --version → 版本行，LOGLEVEL_EXIT=0；--log-level 0 同；--log-level nope → NOPE_EXIT=1
$ grep -n reportCancelOnly src/cli/* → cli_report.cpp:94 定义、main.cpp:276 安装；main.cpp:273-276 两分支各一个 handler
```
按任务要求未发真 SIGINT；「取消退出 130」只核到代码路径，没有运行证据。
## 5. 修复前 vs 修复后（同一探针）与残留
| 量 | 修复前 | 修复后 | 变化 |
|---|---|---|---|
| autoremesher.cpp include 事件 | 1096 | **852** | −22.3% |
| 唯一头 / Eigen 事件 / 深度 | 773 / 237 / 23 | **552 / 0 / 20** | −28.6% / −100% / −3 |
| 公共入口（umbrella）事件 / Eigen | 547（我的）/456（文档） / 218 | **268 / 0** | −51%（按我的基线） |
| `<AutoRemesher/Vector2>` 仅 `-Iinclude` | 不可编译 | **EXIT=0** | 通过 |
| CLI TU 数 / R8 最大文件 | 4 / 1479 | **5 / 1480**（预算 1500） | +1 / +1 |

| 残留项 | 状态 | 证据 |
|---|---|---|
| **D2** 公共头真边界 | **未做** | CMakeLists:56-63 仍 PUBLIC 暴露 `include/ src/ eigen meshoptimizer isotropicremesher TBB`（6 条）；无 install(DIRECTORY)/package config |
| **D4** 每模块 target | **未做** | `add_library`/`add_executable` 合计 = **2**（core STATIC + exe）；per-module target 0 |
| **D5** 契约归位 | **部分** | `struct ExtractionOptions;` 已在 autoremesher.h:167；余 2 条类型边：`<core/cover/budgetcalibration.h>`(:34) 与经别名的 `TopologyStats`（按值成员） |
| **D6** 运行配置 | **部分** | `getenv` 16 处 / 9 个 `AR_*`（4 个改几何）；`logging.h` 仍是进程级 sink；`thread_local` 6 处（含 `PositionKey::m_tolerance`）；`postProcessFingerprint` 2 处 |
| 冒烟 | 通过 | `-q 400 --report /tmp/smoke.json` → exit 0、279 面（−30.2%：旧资产产出率失准，属 FR2 已知项） |

## 6. 与 §7.6 / C9 不一致的地方
1. **「二进制里有 `kFlags` 符号」不成立**：obj 有、exe 无；`flagTable()` 0 调用者 → 数组大概率被 `/OPT:REF` 丢弃。可验收的说法只能是「表被编译 + 断言钉住」。
2. **「公共入口 456→268」终点对、基线不可复现**：同一 umbrella 探针我修复前量到 547（−51%），文档基线 456（−41%）。两者都降，百分比不可混用。
3. **「8 个临时负例全红」只复现 2 个**（R2 向上、R10 幽灵），其余 6 个无夹具留痕；**`cli_spec.obj` 53,946 vs 现在 53,970 B**（+24 B，重建差异）。
4. **C9「仍剩 2 次层次反转」**：按 include 数只有 1 条 `<core/...>` 直连；按「公共 API 按值暴露的内部类型」才是 2（+TopologyStats）。措辞需限定口径。
5. 其余可核项吻合：exe 2,221,056 B（§7.5 同值）、852/552/0/20、105/0、41/41、26/26、`--log-level` 三条、两分支 handler。

---

**范围说明（2026-11-30 10:20 追加）**：本报告只核验第一轮修复（D1/D3/D7/D6 部分）。其后的 D5 contract 层、D4 8 个模块 STATIC + INTERFACE、D2a headers-only 安装与 Log atomic 不在本报告范围内；那批的构建/安装/门结果见 ARCHITECTURE.md 第 7.6 节，数字以本机重建为准。
