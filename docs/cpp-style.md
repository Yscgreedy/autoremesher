# AutoRemesher 代码风格指南

> 本文记录仓库当前的编码与文档约定，约束新代码和改动；存量代码不因纯风格重写。可执行规则以仓库根的 `.clang-format`、`tools/check_boundaries.py`、`tools/format_check.py` 与 `tools/gates/manifest.json` 为准。

## C++20

### 格式化

- `.clang-format` 以 WebKit 为基础：4 空格缩进、`ColumnLimit: 0`（不按列宽硬换行）；`#include` 的排序交给 clang-format（`SortIncludes: true`）。
- 固定使用 **clang-format 18.1.8**。检查用 `python3 tools/format_check.py --all`（非改写）；不带 `--all` 时只检查相对 base 有改动的受跟踪 C++ 源文件和头文件；`--all` 覆盖整个 `src/`、`bench/` 和 `tools/` 范围（排除生成的 CLI usage 头）。`ci/lint.sh` 是本地原地改写脚本，不是门禁。CI 在 `.github/workflows/development.yml` 安装 18.1.8 后以同一配置执行。

### 命名与头文件

- 类型使用 UpperCamel，函数使用 lowerCamel，文件名使用 snake_case；成员变量加 `m_` 前缀，常量使用 `kCamelCase`。
- 头文件保护使用 `#ifndef` / `#define` / `#endif`；新头文件不添加 `#pragma once`。头文件不写 `using namespace`。
- 空指针使用 `nullptr`。
- 新代码按需使用 `enum class`、`explicit`、`[[nodiscard]]`、`override`、`noexcept`。
- `size_t` 沿用裸写法，并显式包含所需的 `<cstddef>`；存量不批量改成 `std::size_t`。
- 新代码可使用语义等价的 C++20 设施（`std::span`、`std::string_view`、ranges、容器 `contains` 等）；不做全仓现代化重写。

### 结构与数值

- `tools/check_boundaries.py` 的 R8 对 `src/core` 各模块目录与 `src/cli` 的 `.cpp` / `.h` 设单文件 **1500 行**上限；当前最大文件与余量以 `python3 tools/check_boundaries.py .` 的输出为准（本次核对：`src/cli/cli_mesh_io.cpp` 1402/1500）。
- 单个函数建议 ≤200 行、≤7 个参数；超出时优先拆分职责清晰的辅助函数或类型。
- 注释解释“为什么”和约束条件，不复述代码。
- 涉及数值或浮点（FP）行为、求值顺序或并行度的改动必须过 `anchors` 门禁（`python3 tools/eqcheck.py --check <binary>`）；纯风格整理不更换算法、累加顺序或 FP 不等价的写法。

## 跨语言约定

### Python

- 函数、变量与文件名使用 snake_case（类名使用 UpperCamel）。
- 新增或修改的 public 函数写类型注解与 docstring；新代码行宽 ≤120，存量超长行由 `python-style` gate 的基线棘轮管理。
- 禁用 bare `except`，捕获具体异常；错误信息写 `sys.stderr`，并以进程退出码表达失败。
- 已有 `python-style` gate 兜底（语法解析、bare `except`、通配符导入、tab 缩进与 120 列基线）。

### Go

- `gui/` 下保持 `gofmt -l .` 无输出、`go vet ./...` 与 `go test ./... -race` 通过；`gui` gate 还对每个 `web/*.js` 文件做语法检查。
- 错误显式检查并返回；包装时用 `fmt.Errorf("...: %w", err)` 保留错误链（`errors.Is` / `errors.As` 可用）。

### JavaScript

- `gui/web/` 保持手写 ES5，不引入 bundler 或包构建链。
- 每个文件用 IIFE 包裹并启用 `'use strict'`。
- 可测试的纯逻辑拆成独立文件，并做浏览器/Node 双模式导出：浏览器挂到 `window`（或传入的 root），Node 走 `module.exports`。`gui/internal/job/*_test.go` 通过 `node` 直接执行这些文件；DOM/WebGL 胶水留在 `app.js` / `viewer.js`。

### 文档语言

- 根设计与组件说明文档用中文（如 `README.md`、`ARCHITECTURE.md`、`docs/features.md`、`audit/README.md`）。
- 组件操作手册与协议参考用英文（如 `gui/README.md`、`bench/README.md`、`tools/gates/README.md`、`docs/cli-protocol.md`）。
- 修改文档时延续所在文件的现有语言。
