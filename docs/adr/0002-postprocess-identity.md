# ADR-0002：拆分后处理设置身份与缓存有效性，并版本化

- 状态：已接受（2026-12-15）
- 关联：`src/core/pipeline/autoremesher_fingerprint.cpp`、`autoremesher_post.cpp`、候选 #02

## 背景

后处理（`runPostProcessAndMetrics`）会移动顶点并重写 UV/蒙皮/分组等结果，`finalizePostProcess()` 依赖一个指纹判断“当前设置和输入已经应用过”，命中则直接返回。旧实现把同一份手工 FNV 哈希同时当作：

1. 报告身份：CLI 的 `runConfig.postProcessFingerprint`（`appliedPostProcessFingerprint()`）；
2. 缓存有效性：与 `postProcessAppliedFingerprint` 比较。

它有两个正确性缺陷：

- 为“不改历史报告值”保留条件混合：`maximumBoneInfluences` 只有 `> 4` 才参与，但蒙皮转移会读取全部取值，4→2/3 时指纹不变；`subdLimitFit` 系列也只在开启时混合。`sharpEdgeDegrees` 之外，后处理还读取 `coreConfig.weldPatches`、`targetTriangleCount`，二者未参与。
- 指纹只覆盖设置。`remesh()` 后调用 `setFaceGroupIds`、`setSkinningData` 等改变输入的 setter 不会使已应用状态失效，`finalizePostProcess()` 会静默复用过期的蒙皮/分组/度量结果。

## 决策

拆成两个独立的、带版本号的指纹，语义写在同一个 TU 中：

- `postProcessFingerprint()`（设置/报告身份，当前版本 2）：无条件混合后处理读取的全部 `postConfig` 字段（包括 `maximumBoneInfluences` 的所有取值、`subdLimitFit` 开关及其迭代/阻尼）、`coreConfig.sharpEdgeDegrees`/`weldPatches`/`targetTriangleCount`，以及影响 mirror/skin 行为的 `preMirrorApplied`/`preMirrorPlane`。它仍作为 `runConfig.postProcessFingerprint` 输出。
- `postProcessInputFingerprint()`（输入身份，当前版本 1）：按内容哈希后处理会读取的输入状态（顶点/三角形、法线、密度、面材质/分组/intent、蒙皮数据、`SharedPreprocessContext` 身份）。

`runPostProcessAndMetrics()` 同时记录两个值；`finalizePostProcess()` 要求两者都与当前值相等才复用已应用结果，否则重新执行。

## 理由与权衡

- 不再为了保住旧报告数值写条件特判：任何遗漏都会重新制造“静默复用旧结果”。有效身份必须覆盖所有真正读取的字段。
- 报告身份与输入身份分离：同一组设置在不同输入上的配置身份相同，输入变化只影响缓存有效性，不污染 `runConfig` 的配置指纹。
- 版本化让报告身份算法变更显式且可追踪：默认配置的 `runConfig.postProcessFingerprint` 数值会变化一次，合并后需要重新记录 `tools/eqcheck_baseline.json`（或由等价门确认），这比保留错误历史值更重要。
- 用内容哈希而非只在部分 setter 置失效标志：`applyInputCleanup()`、未来新增的输入改动路径也会自动纳入；代价是 `finalizePostProcess()` 在检查时对输入数组做一次 O(n) 哈希，相对于后处理本身可忽略。

## 验证

- 新增 `tools/tests/postprocess_identity_test.cpp`（`AR_BUILD_TESTS=ON` 时注册为 ctest `postprocess_identity`）：覆盖 4→2→3 骨影响数、`subdLimitFit` 开关/迭代/阻尼，以及 remesh 后设置 `faceGroupIds`、`skinningData` 触发结果重算。
- 合并后由主代理构建并运行 C++ 测试、CLI smoke 与 `tools/eqcheck.py`，按新设置身份版本重新记录基线。
