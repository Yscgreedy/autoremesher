# AutoRemesher

AutoRemesher 是一个跨平台全自动四边面（Quad）重拓扑引擎与资产管线工具，将高面数三角/多边形网格转换为拓扑规整的四边面网格，并完整保留 glTF/GLB 资产层级、骨骼蒙皮、顶点色、Morph Targets 与 PBR 贴图。底层基于 [Eigen](https://eigen.tuxfamily.org/)、[TBB](https://github.com/oneapi-src/oneTBB)、[isotropicremesher](https://github.com/huxingyi/isotropicremesher) 与 [meshoptimizer](https://github.com/zeux/meshoptimizer)，完整致谢见 [ACKNOWLEDGEMENTS.html](ACKNOWLEDGEMENTS.html)。

> **无 Qt 依赖**：重拓扑核心是纯 C++20 静态库，主程序是无头 CLI（`autoremesher`），图形界面是独立进程运行的纯 Go Web GUI（`autoremesher-gui`），两者通过标准 JSON-lines 协议解耦。

## 核心功能亮点

- **高质量四边面重拓扑**：4-RoSy 交叉场 + MIQ 覆盖参数化 + QEx 精确提取，默认精确预算求解（`--target-quads`），支持 `organic` / `hard-surface` 预设与 `--auto-select` 多候选自动寻优。
- **低面折痕感知升采样**：`--upsample-smooth` 在等距化前执行折痕感知 Loop 细分，避免低面有机体或硬表面粗模直接重拓扑产生棱角与塌陷。
- **glTF/GLB 资产全保真与多 Mesh 支持**：原地修补 `.glb`/`.gltf` 容器（保留节点树、骨骼、动画、材质与贴图，`extras.AR_quads` 保存四边面），支持多 Mesh 场景自动分预算、BIN 垃圾回收、meshopt 缓存重排、`COLOR_0` 与 Morph Targets 迁移。
- **蒙皮权重防串扰迁移**：法线夹角 + 材质槽双重门控防止薄片与指节权重串扰，支持分叉/末端骨骼主轴估算与对称关节自动配对（`--skin-map`、`--export-skin`）。
- **语义与运动引导拓扑**：内置 `default` / `static-detail` / `rigged-deform` / `cloth-sim` 四种意图（含闭合加厚布料等效边缘与裁片结构缝分离），并支持 `--intent-map` 按材质槽或节点名混排覆盖。
- **非破坏性与前置对称**：提供 `check` / `snap` / `soft-snap` / `mirror` / `pre-mirror` 五种模式与 `--symmetry-min-match` 多 Mesh 节点过滤；`pre-mirror` 先切半提取再镜像焊接，中线保持 100% 规整四边面。
- **UV 打包与 PBR 多通道烘焙**：自交切分修复、按材质打包、每角切线空间，以及 BaseColor / Normal / ORM（`--bake-orm`）/ Height / ID 通道烘焙（支持嵌入 GLB 与写入 OBJ/`.mtl`）。
- **多级 LOD 链与跨档复用**：`--lods` 支持单 Mesh 与多 Mesh 骨骼 GLB，`--lod-bake` 支持 LOD1+ 独立降分辨率重烘焙，跨档复用 `SharedPreprocessContext` 与 `SkinTransferIndex`。

完整功能细节与核心模块映射请参阅 **[已实现功能全景说明](docs/features.md)**。

## 架构概览

| 组件 | 路径 | 构建方式 | 职责 |
|---|---|---|---|
| 核心库 | `src/core/` | CMake（9 个模块） | 纯 C++20 重拓扑管线：基础类型、契约、几何、数值、引导场、覆盖、参数化、提取与流水线编排 |
| 命令行 | `src/cli/` | CMake（`autoremesher`） | 主可执行程序：OBJ/GLB 读写、多 Mesh、LOD 链、贴图烘焙、JSON-lines 进度与报告 |
| Web GUI | `gui/` | Go（`autoremesher-gui`） | 纯标准库 Go 桌面服务：本地 Web UI + SSE 实时日志/进度 + WebGL 四边面预览 |
| 基准测试 | `bench/` | CMake（`arbench`） | 无头性能与确定性基准测试工具 |
| 质量门禁 | `tools/gates/` | Python / Go | 门禁清单与 CI 分组以 `tools/gates/manifest.json` 为准（当前 28 道，21 道在 CI），覆盖契约、分层、文档、回归锚点与资产保真 |

```text
gui/autoremesher-gui --spawn--> autoremesher --json--> src/core/
        ^                            |
        +---- JSON lines / OBJ/GLB <-+
```

## 快速构建

### 依赖项
- C++20 编译器（MSVC 2022 17.0+、GCC 11+ 或 Clang 14+ / Apple Clang 14+）
- CMake 3.20+
- TBB（oneTBB 动态库：Windows 使用 `scripts/build_tbb.bat` 编译并安装 `thirdparty/tbb` 至 `build/tbb/install`，Linux/macOS 可通过 `thirdparty/tbb` 构建或安装系统包 `tbb` / `libtbb-dev`）
- Go 1.27+（仅构建 GUI 时需要；以 `gui/go.mod` 的 `go` 指令为准）

### Windows (Visual Studio)

```cmd
build.bat
```

构建产物位于 `build/cli/dist/autoremesher.exe` 与 `gui/dist/autoremesher-gui.exe`。仅构建 CLI 可运行：

```cmd
scripts\build_cli.bat
```

### Linux / macOS

```bash
cmake -S . -B build/cli -DCMAKE_BUILD_TYPE=Release
cmake --build build/cli -j

# 可选：构建 Go Web GUI
cd gui && go build -o dist/autoremesher-gui ./cmd/autoremesher-gui
```

### 可选：PGO（Profile-Guided Optimization）构建

默认 `AR_PGO_MODE=OFF`，标准 Release 行为不变。需要额外性能探索时，可用一键脚本完成 `GENERATE → 训练 → USE` 闭环：

```bash
python3 scripts/pgo_train.py --build-dir build/pgo --parallel 6
# Windows: python scripts\pgo_train.py --build-dir build\pgo --parallel 6
# 对比标准 Release：python3 scripts/pgo_bench.py --baseline ... --pgo ...
```

训练负载由 `scripts/pgo_workloads.py` 确定性生成，覆盖硬表面、有机体、多岛、icosphere 基准与带贴图 GLB 的 UV/烘焙路径。CMake 开关为 `AR_PGO_MODE=OFF|GENERATE|USE` 与 `AR_PGO_PROFILE_DIR`；MSVC（`/GL` + `/LTCG:PGInstrument` → `pgomgr` → `/LTCG:PGOptimize`）、GCC（`-fprofile-generate` → `-fprofile-use`）与 Clang（`llvm-profdata merge` → `-fprofile-use`）均在 `cmake/ar_pgo.cmake` 中实现。实测收益与发版工作流未默认启用的依据见 [docs/PGO.md](docs/PGO.md)。

## 常用命令行示例

### 1. 基础四边面重拓扑

```bash
autoremesher --input model.obj --output model_quads.obj --target-quads 20000
```

### 2. 带骨骼/材质 GLB 资产保真 + ORM 贴图烘焙

```bash
autoremesher -i character.glb -o character_remeshed.glb -q 15000 \
  --intent rigged-deform --bake-textures --bake-normal --bake-orm --bake-res 2048
```

### 3. 角色人体与服装混排（按材质槽/节点覆盖意图）

```bash
autoremesher -i avatar.glb -o avatar_remeshed.glb -q 20000 \
  --material-boundaries --intent-map "skin=rigged-deform,cloth=cloth-sim,armor=static-detail"
```

### 4. 前置半模对称（100% 规整中线）与软对称拉齐

```bash
# 前置裁剪镜像（无中线裁剪三角）
autoremesher -i sym_model.obj -o sym_quads.obj -q 10000 --symmetry x --symmetry-mode pre-mirror

# 非破坏性软对称拉齐
autoremesher -i scan.obj -o scan_aligned.obj -q 10000 --symmetry x --symmetry-mode soft-snap
```

### 5. 低面输入折痕感知升采样

```bash
autoremesher -i lowpoly.glb -o smooth_quads.glb -q 8000 --upsample-smooth --upsample-levels 2
```

### 6. 多级 LOD 链生成与分档独立烘焙（支持多 Mesh 骨骼 GLB）

```bash
autoremesher -i hero.glb -o hero_quads.glb -q 20000 \
  --lods 100%,50%,25% --bake-textures --lod-bake --bake-res 2048
```

### 7. 输入预检与分级帮助

```bash
autoremesher --input model.glb --check-only --json
autoremesher --help       # 核心常用参数（36 项）
autoremesher --help-all   # 全量参数（123 项，含高级与兼容告警项）
```

CLI 退出码：`0` 成功，`1` 参数或输入错误，`2` 重拓扑失败，`3` 写出失败。完整机器协议见 [docs/cli-protocol.md](docs/cli-protocol.md)，参数契约快照见 [docs/cli-contract.json](docs/cli-contract.json)。

## 图形界面（Go Web GUI）

![AutoRemesher GUI](docs/gui-screenshot.png)

```bash
gui/dist/autoremesher-gui --cli build/cli/dist/autoremesher
```

纯 Go 标准库本地服务（绑定 `127.0.0.1` 随机端口与会话 Token），支持拖拽模型、实时进度与阶段日志、WebGL 四边面线框预览与结果导出。详见 [gui/README.md](gui/README.md)。

## 文档导航

| 文档 | 说明 |
|---|---|
| [docs/features.md](docs/features.md) | 已实现功能全景说明与模块源码映射 |
| [ARCHITECTURE.md](ARCHITECTURE.md) | 核心架构分层、依赖规则、设计矩阵与质量门体系 |
| [docs/cli-protocol.md](docs/cli-protocol.md) | CLI 参数语义与 `--json` 事件流协议 |
| [docs/cli-help.txt](docs/cli-help.txt) / [docs/cli-help-all.txt](docs/cli-help-all.txt) | `--help` 与 `--help-all` 承诺输出快照 |
| [gui/README.md](gui/README.md) | Go Web GUI 构建、运行与 HTTP/SSE 接口 |
| [bench/README.md](bench/README.md) | 核心基准测试与局部拓扑优化说明 |
| [tools/gates/README.md](tools/gates/README.md) | 注册门禁与 CI/本地校验说明 |
| [CHANGELOGS.md](CHANGELOGS.md) | 版本变更记录 |

## License

AutoRemesher is licensed under the MIT License — see [LICENSE](LICENSE).
