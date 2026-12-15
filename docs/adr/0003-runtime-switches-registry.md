# ADR-0003：运行期环境开关单一登记表与统一读取

- 状态：已接受（2026-12-15）
- 关联：`src/core/base/environment.h`、`src/cli/cli_gltf_weld.cpp`、候选 #03

## 背景

环境变量是 AutoRemesher 的调试/兼容/对照入口，但此前只有名称散落在各调用点：

- `cli_gltf_weld.cpp` 用裸 `std::getenv` 读取 `AUTO_REMESH_NO_VERTEX_CACHE` / `AUTO_REMESH_NO_VERTEX_FETCH`，绕过了 `getEnvironment()` 的记录，`runConfig.env` 看不到它们。
- `AR_BAKE_TEXEL_BUDGET`、`AR_VERIFY_CHARGES`、`AR_LEGACY_SNAP`、`AR_REDUCED_MASKED_SOLVE`、`AR_FIXED_MASKED_SOLVE` 等分散在 core/CLI 各处；没有一处能回答“有哪些开关、类型/默认值是什么、哪些只供测试或对照”。
- 文档声称所有开关经 `getEnvironment()` 并进入 `runConfig.env`，但缺少机制阻止新增开关再次绕过。

## 决策

`src/core/base/environment.h` 中的 X-macro `AUTOREMESHER_ENVIRONMENT_VARIABLES` 是唯一真相：

- 每个开关一行，登记 enum id、变量名、值类型（`Presence`/`Integer`/`Decimal`）、默认值、说明、`testOnly`；同一行展开为 `EnvironmentVariable` 枚举和 `kEnvironmentVariables` 元数据表，`static_assert` 保证一一对应。
- 新增开关只需在这一处加一行，再在调用点使用 `EnvironmentVariable::<id>`；拼错会编译失败，不会再凭空读出一个未登记的变量名。
- 读取统一走 `getEnvironment(EnvironmentVariable)` / `environmentPresent(EnvironmentVariable)`，内部仍汇入原有的 `getEnvironment(const char*)` 记录器（进程级 map + mutex），所以已读取的开关会进入 `environmentReads()` 和 `runConfig.env`。
- `Presence` 保持既有契约：只要变量已定义（包括空串）即为开；`getEnvironment(const char*)` 保留以兼容已有调用方。
- `testOnly=true` 标记只用于回归验证/对照的钩子：`AR_BAKE_TEXEL_BUDGET`、`AR_VERIFY_CHARGES`、`AR_LEGACY_SNAP`、`AR_REDUCED_MASKED_SOLVE`、`AR_FIXED_MASKED_SOLVE`、`AUTO_REMESH_NO_VERTEX_CACHE`、`AUTO_REMESH_NO_VERTEX_FETCH`。兼容开关 `AR_LEGACY_EXTRACT` / `AR_LEGACY_UV` 与诊断/调优开关不标为 test-only。
- 全部 23 个登记变量的既有读取点都切换到枚举接口；`src/` 中 `environment.h` 之外不再有直接 `getenv`。

## 理由与权衡

- 单行 X-macro 同时生成枚举和元数据，避免“枚举、表、文档”三处漂移；代价是宏展开对不熟悉 X-macro 的读者略跳，但表就在同一个头文件顶部，定位成本低。
- 保留字符串重载不破坏已有嵌入方/测试，新代码由静态检查和枚举接口约束；`tools/tests/test_environment_hygiene.py` 同时禁止 `environment.h` 外的裸 `getenv`、字面量 `getEnvironment("...")` 调用、重复/未排序/未使用的登记行。
- 行为保持：只改读取入口和登记元数据，默认值、解析逻辑、presence 语义、静态缓存时机均未改动；`AUTO_REMESH_NO_VERTEX_CACHE/FETCH` 仍按“是否定义”判定，只是现在会记录进 `runConfig.env`。
- 不新增 `.cpp`，保持 `base` 层 header-only，不改变分层 DAG，也不需要重新生成核心源列表。

## 验证

- `tools/tests/environment_test.cpp`（`AR_BUILD_TESTS=ON` 时 ctest `environment`）：登记表唯一/有序/元数据非空、test-only 标记、通过登记接口读取并写入 `environmentReads()`（含缺省记录为 null）、字符串重载兼容。
- `python3 -m unittest discover -s tools/tests -p "test_environment_hygiene.py" -v`：4 项静态守卫通过；`python3 tools/check_boundaries.py .` 与 `python3 tools/gen_sources.py --check` 通过。
- 改动文件 `g++ -std=c++20 -fsyntax-only` 语法核对通过；主代理合并后做完整构建、ctest 与 `runConfig.env` 二进制回归。
