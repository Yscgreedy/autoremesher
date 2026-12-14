# 02 · 编译面审计：编译期分离是否成立

> 状态：2026-11 快照 / 对应 2026-11-30 工作树 / 历史记录

被测仓库 E:/autoremesher @ 2026-11-30（工作树，git 无 tracked 修改）。全部数字本轮自测；旧文档只作线索，冲突见 §9。
实验脚本/日志：`audit/reaudit/compile-probe/`；一次性树：`build/reaudit-consumer`、`build/reaudit-split`、`build/reaudit-split-vs`（未提交）。

## 0. 结论（先给判定）

| 问题 | 判定 | 一句话证据 |
|---|---|---|
| 编译期是否分离？ | **否**。8 个模块 = **1 个 STATIC 库**，编译器看不到任何模块边界 | 只有 3 个 target：core[STATIC] / CLI[EXE] / ar_tbb[IMPORTED]；0 个 INTERFACE/OBJECT 库 |
| 拆成 8 库现在能不能编译？ | **能**（本轮实测两端全绿），**但拆了也不等于隔离** | MinGW 8 库 0 编译错误；VS 生成器 BUILD=0 且 exe 可跑；每个库仍拿同一套 6 个 include 目录 |
| "单一真相表" 是否被编译器校验？ | **否，且它根本不参与编译** | cli_spec.cpp 不在任何 target；二进制里 0 个 kFlags/FlagSpec 符号，表内 6 条独有字面量在 exe 中 0 命中 |
| 公共头是不是接口？ | **不是**，是 `../../src/core/...` 的相对转发壳 + 一个 895 行、98 个内联字段的门面 | 消费者最小集合需 include+src+eigen+`_USE_MATH_DEFINES`；类无 PIMPL |
| 依赖链是否"爆炸"？ | 头级 **未爆炸**（DAG，0 条向上边）；**单点扇入爆炸** | 改 base/vector3.h → **37/40 TU** 重编（92.5%），19.3 s（MinGW -O3，无 PCH） |

## 1. 目标图（CMake）

| 项 | 实测 |
|---|---|
| target 总数 | **3**：`autoremesher_core`(STATIC) / `autoremesher`(EXE) / `ar_tbb`(IMPORTED STATIC，缺失时回落 `TBB::tbb`) |
| core 编译单元 | **41** ClCompile = 36 模块 .cpp + isotropicremesher 3 + meshoptimizer 2（vcxproj 实测计数） |
| CLI 编译单元 | **4** ClCompile（main / cli_args / cli_mesh_io / cli_report），目录里另有 2 个 .cpp 未被编译（见 §2） |
| core 源列表来源 | `cmake/core_sources.cmake`，由 `tools/gen_sources.py` 生成；`--check` 实测 `up to date: 36 sources` |
| 第三方源列表 | `file(GLOB CONFIGURE_DEPENDS)`：isotropicremesher/*.cpp、meshoptimizer/src/*.cpp（与生成列表口径不一致） |
| CLI 源列表 | **手写** 4 行（CMakeLists.txt:101-105），无生成器、无 --check |
| INTERFACE / OBJECT / ALIAS | **0** / **0** / 0（无 `add_library(... INTERFACE)`、无 `$<TARGET_OBJECTS>`） |
| install | 仅 `install(TARGETS autoremesher RUNTIME DESTINATION bin)`（:128）：不装头、不装 core、**无 install(EXPORT)** |
| 版本/可见性 | 库无 VERSION/SOVERSION、无 `*_EXPORT` 宏、无 `VISIBILITY_PRESET`、无 version script；MSVC 静态库下不可见性问题被"静态链接"掩盖 |

## 2. 幽灵源：src/cli/cli_spec.cpp（73 行 flag 表）

| 检查 | 结果 |
|---|---|
| CMakeLists / autoremesher.vcxproj / autoremesher_core.vcxproj 里出现 `cli_spec` | **0 / 0 / 0** |
| build/cli 下 `*cli_spec*` 产物（.obj/.tlog） | **0 个** |
| dumpbin 扫 build/cli 下全部 57 个 .obj（含 dist 残留）+ autoremesher_core.lib + exe 的 `kFlags\|FlagSpec\|kFlagCount` | **0 命中** |
| exe 内表独有字面量（`2..6 (refused outside)`、`check\|snap\|mirror\|mirror-half`、`0.5..1.2 (refused)` 等 6 条） | **0 命中** |
| 对照：kUsage 字面量（`do not write vt lines`、`input OBJ (polygons are triangulated)`） | **1 命中**（证明 grep 方法有效） |
| `#include "cli_spec.h"` 的消费者 | **只有 cli_spec.cpp 自己**（cli_args.cpp 并不 include 它，与其头注释"两个读者之一是 cli_args.cpp"不符） |

**实际链路**：`cli_spec.cpp` →(Python 文本解析)→ `src/cli/cli_usage_generated.h`（224 行 `static const char kUsageText[]`）→ `cli_args.cpp:1` 编译进二进制。
即：**表的 help 列间接被编译，range / defaultValue / kind / pushedToCore 四列从不进编译器**。

漂移实验（`gen_cli_spec.py --check` 是唯一自动门）：

| 谎报内容 | 门是否红 | 说明 |
|---|---|---|
| 表内 range 写 `2..9 (refused outside)`，parseArgs 实际只收 2..6，并 `--write` 重生成 | **绿（exit 0）** | 门只做"表 == 自己生成物"；不比对 parseArgs 的 guard |
| 表里删/加一个 parseArgs 不接受的 flag 拼写 | 红 | `validate()` 比对 parseArgs 的 `arg == "--x"` 集合 |
| 把 `--no-uv` 的 pushedToCore 改成 false | 红（**偶然**） | 被 EFFECTIVE_ALIAS 的交叉检查撞到，不是专门规则 |

谁会发现表与 parseArgs 漂移：**只有 `tools/gen_cli_spec.py --check`（且只覆盖拼写集合）**。编译器不校验；`--help` 由生成头提供，因此"改表不改码"在二进制层完全静默。

## 3. 公共头：转发壳 + 门面

- `include/AutoRemesher/*` 共 **26** 个无扩展名转发壳：**24** 个 `#include "../../src/core/..."`，**2** 个 `#include <core/...>`（CandidateSelector、MotionGuidance）。
- 仓库外消费者（`build/reaudit-consumer/consumer.cpp`，只 `#include <AutoRemesher/AutoRemesher>`，g++ 16.2 / -std=c++14 / -fsyntax-only）：

| 提供的 -I / -D | 结果 | 第一处错误 |
|---|---|---|
| 仅 `-Iinclude` | 失败 | `src/core/base/vector2.h:25: Eigen/Dense: No such file or directory` |
| `-Iinclude -Isrc` | 失败 | 同上（Eigen 才是第一道墙） |
| +`thirdparty/eigen` | 失败 | `vector3.h:179: 'M_PI' was not declared`（缺 PUBLIC 宏） |
| +`thirdparty/meshoptimizer/src` +`isotropicremesher` +`tbb/include` +`NOMINMAX` +`_USE_MATH_DEFINES` +`__TBB_NO_IMPLICIT_LINKAGE=1` | **通过** | — |
| 逐项剔除 | **最小必需集** = include + src + thirdparty/eigen + `-D_USE_MATH_DEFINES`；meshopt/iso/tbb 头目录、`NOMINMAX`、`__TBB_NO_IMPLICIT_LINKAGE` 对"编译这个消费者"均非必需 | — |
| 去掉 `-Isrc` | 失败 | `MotionGuidance: core/field/motionguidance.h: No such file` |
| **core 源文件去掉 `-Iinclude`** | 失败 | `quadparameterizer.cpp:22: AutoRemesher/ConstrainedLeastSquares: No such file` → **src 反向依赖 include 层** |

- `src/core/pipeline/autoremesher.h`：**895 行**；直接 include **11** 个项目头 = 8 个转发壳 + **3 条 internal 路径**（`<core/cover/budgetcalibration.h>`、`<core/extract/extractionoptions.h>`、`<core/geom/topologystats.h>`）。
- `class AutoRemesher`：public 方法 **89**；private 数据成员 **98**（`m_` 前缀，另有 8 条嵌套 struct 成员）；`unique_ptr<Impl>/pImpl/d_ptr` 命中 **0** → **无 PIMPL**，4 个跨模块值对象（BudgetCalibration/BudgetSummary/TopologyStats×2 等）按值内联。
- 一个只 `#include <AutoRemesher/AutoRemesher>` 的 TU 展开 **456 个头**：Eigen **218（48%）**、系统 213、项目 **25**（11 个壳 + 14 个 core 头）；TBB / meshoptimizer / isotropicremesher **0**。（`src/cli/main.cpp` 是 480，因为它自己 include 了 `<tbb/task_scheduler_init.h>`，那 3 个 tbb 头不是公共头链带来的。）

## 4. 第三方与宏泄漏（PUBLIC 面）

| 项 | 现状 | 是否真的泄漏到消费者 |
|---|---|---|
| include 目录 PUBLIC | include、src、thirdparty/eigen、meshoptimizer/src、isotropicremesher、TBB include（6 条） | **是**：base/vector2.h 头内 `#include <Eigen/Dense>`，消费者必给 eigen |
| 编译定义 PUBLIC | `NOMINMAX`、`_USE_MATH_DEFINES`、`__TBB_NO_IMPLICIT_LINKAGE=1` | `_USE_MATH_DEFINES` **是**（删掉即 `M_PI` 报错）；`NOMINMAX` 是"防 windows.h 的 min/max"护栏；`__TBB_NO_IMPLICIT_LINKAGE` 对消费者空转 |
| 编译选项 PUBLIC | `/bigobj /utf-8`；链接 `/LTCG` | **是**：CLI 的 vcxproj 也带 `/utf-8 /bigobj` 与 `LinkTimeCodeGeneration=UseLinkTimeCodeGeneration` |
| 私有选项 | `/O2 /fp:fast /GL`（PRIVATE）+ `INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE` | 否（但 /GL 与 PUBLIC /LTCG 组合决定了全程序重链接） |
| 公共头里的第三方 | base/vector2.h → `#include <Eigen/Dense>`（唯一一条头级第三方边）；`<tbb/...>`、`<meshoptimizer.h>` 只在 .cpp 或 pipeline 的 **internal.h** 里 | 公共**入口头**闭包实测：Eigen 218（必给）、meshoptimizer 0、isotropicremesher 0、TBB **0** |

## 5. 变更放大（实测，非估算）

`ninja -n` 增量探针（`build/reaudit-split/out`，每次改前先构建干净；`fanin.log`）：

| 被改的头 | 重编 TU | 重编墙钟 |
|---|---|---|
| src/core/base/vector3.h | **37 / 40**（92.5%） | 19.3 s |
| include/AutoRemesher/Vector3（转发壳） | 37 / 40 | 18.4 s |
| src/core/geom/topologystats.h | 10 | 11.3 s |
| src/core/extract/quadextractor_internal.h | 10 | 10.1 s |
| src/core/pipeline/autoremesher.h | 9 | 13.6 s |
| src/core/pipeline/autoremesher_internal.h | 2 | 9.4 s |
| src/core/base/positionkey.h | 4 | 6.7 s |

- **"改 base/vector3.h 的最少重编 TU 数" = 37**（40 个 CXX TU 的全集里）。这不是上限而是下限：任何形态的构建都至少重编这 37 个。
- 无 PCH、无 unity build、无 ccache（CMakeCache 无 `COMPILER_LAUNCHER`，CMakeLists 无 `target_precompile_headers`/`UNITY_BUILD`）。
- 单库 + LTCG：`autoremesher_core.lib` **198 MB**（/GL 对象），任何 core 改动都要全程序 LTCG 重链接并重跑整个 exe（2.2 MB）；即使只改 4 个 CLI TU 之一，也要等这次重链接。拆库后这段成本才会按层摊销。

## 6. 拆分可行性实验（8 个 STATIC，20 分钟时间盒）

做法：`build/reaudit-split/CMakeLists.txt`（副本 `compile-probe/split-CMakeLists.txt`）按 base→geom→numeric→field→cover→param→extract→pipeline 建 8 个 STATIC，逐层 link，第三方单独一库，CLI 单独 exe。

| 实验 | 结果 |
|---|---|
| MinGW 16 / Ninja：编译+归档 | **8 库 + thirdparty + 4 CLI TU 全部成功，0 编译错误** |
| MinGW：最终链接 | 失败，但 13 条唯一未定义符号**全部是 `tbb::`**（vendor 的 tbb_static.lib 是 MSVC 产物）→ 工具链问题，非架构问题 |
| VS 18 / x64：configure+build | **BUILD=0**；`ar_cli.exe --version` → `AutoRemesher 1.3.1+split`，可运行 |
| 跨层符号洞 | **0 条**（除 TBB 外无"上层符号由下层提供"的反向引用） |
| 头级层序 | 85 条跨模块 include 边，**向上边 0 条**（`module_matrix.py`） |
| 严格按模块可见性编译（每个模块只看得见自己 + 更低层） | 8 个模块、36 个 TU，**0 失败**（`isolate.sh/isolate.log`） |

**判定**：*按目录/头文件* 已经可以按模块编译；*按 target* 现在也能拆出来，但拆出来的全是"同一个 include 世界的 8 份拷贝"，隔离收益只在链接粒度。卡点排序（按修复代价）：

| # | 卡点 | 证据 | 影响 |
|---|---|---|---|
| a | `<core/...>` 私有布局由单一 `-Isrc` 解析，8 个 target 必须共享它 | 任一模块都能 include 任何模块；跨层违规编译器 0 反馈 | 拆了也不防回归 |
| c | 公共头聚合：autoremesher.h 直连 cover/extract/geom 的 3 个内部头 | 11 条项目 include，其中 3 条是 `core/...` 而非 `AutoRemesher/...` | 接口层 = 实现层 |
| b | 符号跨层：**未发现**（本轮 0 条），原假设不成立 | 8 库链接仅 TBB 报错 | 可先拆，不必先改签名 |
| d | 第三方/宏 PUBLIC：eigen 路径 + `_USE_MATH_DEFINES` 是硬依赖 | 消费者最小集合实验 | 接口 target 必须继续转发它们 |
| e | 其他：src→include 反向依赖（core 头 include 公共壳） | 去 `-Iinclude` 即失败 | 拆 target 时形成 include 目录环 |

**最小改造清单**（不改源码也能先做 1，2–4 需动头）：① 新增 `ar_interface`(INTERFACE)：只导出 `include/` + 必需的 eigen 路径与 2 个宏，删掉 PUBLIC 的 `src/`；② 把 3 个跨模块契约头（budgetcalibration.h / extractionoptions.h / topologystats.h）提到契约层，autoremesher.h 改走公共拼写；③ core 头停止 include `<AutoRemesher/...>` 壳（改同目录相对包含），打断 src↔include 环；④ `AutoRemesher` 上 PIMPL（98 字段 → 1 指针），或在 autoremesher.h 里只留前置声明 + 独立 diagnostics 头。

## 7. Windows 平台耦合

| 项 | 实测 |
|---|---|
| `<windows.h>` 出现处 | **2 处**，均在 pipeline：`autoremesher.cpp:87`、`autoremesher_internal.h:43`，都被 `#if defined(_WIN32)` 包住 |
| 平台 API | 仅 `GetProcessTimes`（coresBusy 计量），同函数有 `clock_gettime(CLOCK_PROCESS_CPUTIME_ID)` 分支与 `return 0` 兜底 |
| core 其他平台依赖 | 无（`_WIN32/_MSC_VER` 全仓仅这 3 处守卫） |
| CLI | 0 个平台头、0 个 Win32 调用；文件 IO 走 std::ifstream/ofstream → CLI 可移植性优于 core |
| 结论 | core 可移植（代价仅 coresBusy 在非 Windows 读 0）；Windows 耦合被正确收口在 2 个文件的 1 个函数里——这是全仓做得最干净的一处 |

## 8. 编译期分离评分（4 档：L1 接口隔离 / L2 仅目录隔离 / L3 单库内隔离 / L4 无隔离）

| 模块 | 档 | 证据 |
|---|---|---|
| base | **L2** | 7 头 1 cpp，DAG 底；但 vector2.h 头内 Eigen、vector3.h 依赖 `_USE_MATH_DEFINES`，37/40 TU 扇入 |
| geom | **L2** | 只依赖 base（6 边），6 cpp 独立可编；无 target 边界 |
| numeric | **L2** | 只依赖 base（1 边），Eigen 只在 .cpp |
| field | **L2** | 依赖 base/geom/numeric；MotionGuidance 壳用 `<core/...>` 与其余 24 壳拼写不一致 |
| cover | **L3** | 契约类型 BudgetCalibration 放在本层却被 param/pipeline 消费（跨层契约），且仅 1 个 cpp 承载 1421 行 |
| param | **L2** | 依赖 5 层（10+1+1+3+2 边），5 cpp 可独立编；头体量最大（1511 行） |
| extract | **L2** | 11 cpp / 7976 行，只依赖 base+geom；但 ExtractionOptions 契约反向被 pipeline 消费 |
| pipeline | **L3** | 公共门面聚合 cover/extract/geom 的内部头；98 内联字段、无 PIMPL；改其头 9 TU 重编 |
| cli | **L4** | 无 target 边界（单 exe）、手写源列表漏 1 个 .cpp、直连 7 个转发壳（5 个是具体类）+ `<core/base/logging.h>`；编译器对它零约束 |

## 9. 与旧文档冲突 / 过期

| 旧文档 | 旧说法 | 本轮实测 | 判定 |
|---|---|---|---|
| ARCHITECTURE.md:3 | "C++17 …（分层静态库 + CLI）" | `CMAKE_CXX_STANDARD 14`，vcxproj `stdcpp14`；**只有一个**静态库 | **两处都错**：标准错、"分层"不成立 |
| ARCHITECTURE.md:105 / 01-dependent-domain.md:268 | 无 per-module target，单库 | 与实测一致（1 库 / 3 target） | 成立（本轮补了符号级证据：0 跨层符号洞） |
| ARCHITECTURE.md:73 | 项目内 include 边 **192** | 实测 **193**（同口径：src+include 的去重 file→file 边） | 差 1，量级一致；口径需注明 |
| ARCHITECTURE.md:110 | 被 ≥2 模块 include 的头 **27** 个 | 实测 **14**（剥掉转发壳后按真实头归并；含壳路径则 24+） | **数字过期/口径不同**，需重算 |
| axiom 01:166 | CLI 直连 **8 个具体类头** | 实测 **7 个转发壳 + 1 条 `<core/base/logging.h>`**（main.cpp 8 条、其余 CLI TU 7 条）；壳中 pipeline 具体类 3 个（AutoRemesher/CandidateSelector/MeshSymmetry）——这 3 个对得上，"8" 不对 | 数字过期 |
| axiom 04:25 等 | "1 份表 + 3 份生成物"，表是唯一真相 | 表不参与编译；help 列经 `cli_usage_generated.h` 才进二进制；range/default/kind/pushedToCore 列无编译器校验、无 parseArgs 比对 | **"单一真相"只在 Python 里成立** |
| 各文档 | 未提 `cli_spec.cpp` 未被编译 | 本轮符号级确认：0 符号、0 .obj、两个 vcxproj 0 引用 | 新发现 |

## 10. 复算命令与证据

```
python tools/gen_sources.py --check                     # up to date: 36 sources
python tools/gen_cli_spec.py --check                    # 73 flags; 全绿
grep -c '<ClCompile Include=' build/cli/autoremesher_core.vcxproj   # 41
grep -c 'cli_spec' build/cli/*.vcxproj                  # 0 / 0
dumpbin -symbols <每个 obj/lib/exe> | grep -c kFlags     # 0
python audit/reaudit/compile-probe/module_matrix.py      # 85 跨模块边 / 0 向上边
bash   audit/reaudit/compile-probe/isolate.sh            # 8 模块 36 TU 全过
bash   audit/reaudit/compile-probe/fanin.sh              # 37/40 TU（改 vector3.h）
cmake -S build/reaudit-split-vs -B build/reaudit-split-vs/out -G "Visual Studio 18 2026" -A x64
cmake --build build/reaudit-split-vs/out --target ar_cli --config Release
```

证据文件：`compile-probe/{module_matrix.py,edges.py,sizes.py,pimpl_check.py,closure_census.py,isolate.sh,isolate.log,fanin.sh,fanin.log,split-CMakeLists.txt,cli_spec_range_only.cpp,drift-check.log,range-only-check.log}`；
日志：`build/reaudit-split/build.log`（MinGW）、`build/reaudit-split-vs/{configure,build}.log`（VS）、`build/reaudit-consumer/deps/*.d`（40 个 TU 的真实 include 闭包）。
说明：探针为制造增量信号 touch 过 6 个头文件的 mtime（内容未改，git 无 tracked 修改）；实验树均未提交。
