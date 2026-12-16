# ADR-0001：Remesh 流水线只保留一份实现

- 状态：已接受（2026-12-15）
- 关联：`75a6c67b`（拆分）、`315b2275`（rebase 后 reintroduce）、`4e2484c1`（后续只改产品路径）

## 背景

`75a6c67b` 把 `AutoRemesher::remesh()` 按 phase report 的 phase 拆成了成员函数，放进 `autoremesher_stages.cpp`。
`315b2275` 在 rebase 时又把旧的 `remesh()` 主体重新加回 `autoremesher.cpp`，但 stage 文件、头文件和 `autoremesher.h` 里的私有声明仍留在树里并被编译；全仓没有任何外部调用（只有 stages 内部互调）。
之后 `4e2484c1` 等提交只改了产品路径：例如 `keepOpenBoundaries` 只在 `autoremesher.cpp` 里被读取，stages 副本没有。两份实现已经分叉。
删除 stage 副本后运行行为不变（deletion test 通过）：删掉的是重复实现与过时注释，不是 module。

## 决策

删除 `src/core/pipeline/autoremesher_stages.{h,cpp}`、`autoremesher.h` 中对应的 13 个 stage 私有声明与 `detail::RemeshRun` 前置声明；`AutoRemesher::remesh()` 作为唯一实现保留。

不把 `remesh()` 改接到 `stages.cpp`：那份副本已落后于产品路径，接线等于引入行为变化；等确实需要阶段 seam 时，从产品路径按数据依赖重新提取 stage module，并让调用方与测试随行。

## 后果

- 阶段顺序、进度点、计时边界只有一处定义；修一个阶段 bug 不需要记得改第二份。
- 少一份被编译、被维护、无人调用的 890 行实现；phase report 仍由 `remesh()` 内的 `buildPhaseReport` 产生。
- 如果以后拆分阶段：边界由数据依赖决定，phase 只是报告契约，不是 module 边界。

## 备选

- 保留两份：持续分叉的风险，且 `autoremesher_stages.cpp` 的自述注释会让读者误以为它是权威实现。
- 把 `remesh()` 改接 `stages.cpp`：需要用当前产品路径回填缺失修复并证明等价，收益只是 `autoremesher.cpp` 的行数，成本大于删除。
