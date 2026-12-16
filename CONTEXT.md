# CONTEXT

AutoRemesher 的领域词汇表。只收讨论与诊断时用的术语；实现决策见 `docs/adr/`。

## Remesh run（重网格运行）
一次把输入三角网格变成输出四边形网格的完整运行，对应一次 `remesh()` 调用。run 有起点、终态和一份 report。

## Island（岛）
输入网格中彼此连通、可独立处理的一块表面。

## Phase（阶段）
一次 remesh run 的报告里列出的一段具名进度/计时区间。phase 是报告的 interface（名字、顺序、时间边界、进度值），不是代码结构单位；不要用 phase 边界来定义 module 的 seam。

## Phase report（阶段报告）
一次 remesh run 结束时汇总的 phase 列表与耗时。

## Post-process（后处理）
remesh 产出四边形网格之后、交付结果之前的处理：对称、UV、蒙皮迁移、偏差与质量指标。就同一输入与同一组设置而言，post-process 是幂等的：重复调用不产生第二次副作用。

## Stage（阶段函数 / 流水线 stage）
流水线中一段可被独立调用、有明确输入输出的处理单位。stage 的边界由数据依赖决定，与 phase 分开命名：一个 phase 可以覆盖多个 stage，一个 stage 也可以跨多个 phase。
