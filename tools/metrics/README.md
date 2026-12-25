# tools/metrics — 网格质量度量与前后对比

AutoRemesher 质量与回归门禁的**验收仪表**。纯 numpy 实现（不依赖 scipy），用于在改动前后对
remesh 产物做可复现的量化对比，并为回归门禁提供指标依据。

- 工具：`tools/metrics/mesh_metrics.py`
- 自检：`tools/metrics/test_metrics.py`（75 条断言，合成网格已知答案）
- 样本输出：`tools/metrics/selfcheck/*.json`
- 工程帕累托门：`tools/metrics/engineering_bench.py`（CI 门 id `engineering-pareto`，跑 `--check-baseline docs/engineering-pareto-baseline.json`；`--compare A B` 可单独比较两份报告）

## 1. 依赖与环境

| 项 | 值 |
|---|---|
| Python | 3.12+ |
| numpy | 2.3.5（`pip install "numpy==2.3.5"`） |
| scipy | 不存在（本工具刻意不依赖；连通分量、KD 网格哈希均自实现） |

在 PowerShell 中设置 `$env:PYTHONIOENCODING='utf-8'` 可避免中文/特殊字符在 cp936 控制台乱码。本机 DSH 自带 Python 3.12.14 + numpy 2.3.5，`test_metrics.py` 全绿（75/75）。

```bash
PY="C:/Users/yschan/.dsh/dsh-runtimes/dsh-primary-runtime/dependencies/python/python.exe"
PYTHONUTF8=1 "$PY" tools/metrics/test_metrics.py     # 期望：passed 75 / 75
```

Windows 控制台（cp936）下中文帮助会乱码，**必须**带 `PYTHONUTF8=1`（或 `PYTHONIOENCODING=utf-8`）：

```text
$ python mesh_metrics.py --help                 # 乱码：中文变成 ????
AutoRemesher ??????????????numpy-only...
$ PYTHONUTF8=1 python mesh_metrics.py --help    # 正常
AutoRemesher 网格质量度量（numpy-only）：拓扑/几何指标 + 参考网格偏差与覆盖率 + 基线对比。
```

**在仓库内调用不要假设 `artifacts/` 存在** —— 本仓库当前没有这个目录，也不需要它：

- `mesh_metrics.py measure` 只吃「一个目标 OBJ（+ 可选 `--ref` 输入 OBJ）」，输出写到 `--json` 指定的任意路径（`/tmp`、`build/`、任何临时目录都行），**没有任何隐含的仓库路径依赖**。
- `metrics_meta.json` **不是 `measure` 写的**（工具只写 `--json` 那一份）；它是基线采集批处理脚本的产物，只有做 `artifacts/` 全套 A/B 时才需要。
- `emit_comparison.py` 需要 `<root>/artifacts/{baseline,after}/<case>/` 整批数据；缺数据时按设计 `exit 2`（前置不可生成）。**没有 artifacts 批次时不必调用它**，`mesh_metrics.py compare` 已经足够做两两判定。

## 2. 用法

### 2.1 单网格度量

```bash
python tools/metrics/mesh_metrics.py TARGET.obj
python tools/metrics/mesh_metrics.py TARGET.obj --json out.json
python tools/metrics/mesh_metrics.py TARGET.obj --ref INPUT.obj --json out.json
python tools/metrics/mesh_metrics.py TARGET.obj --ref INPUT.obj --samples 50000   # 大参考网格限采样
```

| 选项 | 说明 |
|---|---|
| `--ref REF.obj` | 参考（输入）网格，计算偏差与覆盖率 |
| `--json [PATH]` | 输出 JSON；只写 `--json` 时落到 `<target>.metrics.json` |
| `--samples N` | 输出顶点采样上限（默认全部）；确定性等距采样 |
| `--ref-samples N` | 参考顶点采样上限（默认同 `--samples`） |
| `--max-ring N` | 网格哈希扩环上限（默认 8），极端离散点可调大 |
| `--quiet` | 静默：不打印报告，只写 JSON / 只用退出码 |

### 2.2 基线 vs 候选对比

```bash
python tools/metrics/mesh_metrics.py compare baseline.json candidate.json
python tools/metrics/mesh_metrics.py compare baseline.json candidate.json --json cmp.json
python tools/metrics/mesh_metrics.py            # 无参：比较当前目录 baseline.json 与 candidate.json
```

输出并排表 + 回归/告警清单；**退出码 0 = 无回归，1 = 检出回归**，可直接用于 CI 门禁。

| 选项 | 默认 | 说明 |
|---|---|---|
| `--quad-tol PP` | 1.0 | 四边面占比允许下降的**百分点**（绝对值） |
| `--dev-tol R` | 0.02 | `deviation_p95` 允许的**相对**增长 |
| `--shell-tol R` | 0.02 | `components_largest_face_ratio` 允许的下降（绝对值，即 2 pp） |

## 3. 指标定义

输入：OBJ 的 `v` / `f`。支持 n 边形、1 基与负（相对）索引、同文件多对象（`o`/`g`）、
`f v/vt/vn` 与 `f v//vn`（只取顶点号）、「首尾重复顶点」写法（`v1 v2 v3 v4 v1`）。
面以 CSR（`face_starts` + `face_idx`）存储，全流程向量化。

| 指标 (JSON 键) | 定义 |
|---|---|
| `vertices` / `faces` | 顶点行数 / 面数 |
| `quads` / `quad_ratio_pct` | 4 顶点面数与占比 = quads / faces |
| `tri_faces` / `ngon_faces` | 三角面数 / 顶点数 > 4 的面数 |
| `face_size_histogram` | 面顶点数直方图（如 `{"3":99,"4":4810,"5":233}`） |
| `edges_unique` | 无向唯一边数（按 `min,max` 顶点号归一） |
| `edges_interior` | 恰被 2 个面共享的边（流形内部边） |
| `edges_boundary` | 只被 1 个面使用的边 |
| `edges_non_manifold` | 被 **> 2** 个面共享的边；`edge_multiplicity_max` 给出最大重数 |
| `boundary_loops` | 边界边图（顶点为节点）的连通分量数，即边界环数；`boundary_vertices` 为边界顶点数 |
| `components` | **面经共享边**相连得到的连通分量数（顶点只共点不算连通，即 shell 数） |
| `components_largest_face_ratio` | 最大分量的面数 / 总面数（主壳占比，1.0 = 单一壳；0.95 表示最大壳只占 95% 的面）。**仅适用于单部件输入** |
| `components_top2_face_ratio` | 前 2 大分量面数之和 / 总面数。**多部件输入的 G4 主判据** |
| `components_top3_face_ratio` | 前 3 大分量面数之和 / 总面数（比 top2 稳健：第三个大块也能兜住） |
| `components_face_histogram` | 各分量面数**降序**取前 10，如 `[4899, 15, 11, 10, …]`；第二个数开始即碎片规模 |
| `components_small_face_count` | 面数 **≤ 3** 的分量个数（三角/四边级的漂浮碎片计数） |
| `degenerate_faces` | 面积 ≤ 1e-12·diag² 的面，或面内出现重复顶点下标的面 |
| `valence_histogram` | 顶点价（入射唯一边数）直方图；四边网格最关键的局部质量指标 |
| `valence4_ratio` / `irregular_vertices` | 价 4 顶点占比 / 非价 4 顶点数 |
| `pole_expected_valence` | 期望价：四边为主取 4，三角为主取 6 |
| `pole_count` / `interior_vertices` | **内部**（非边界）顶点中价 ≠ 期望价的个数 / 内部顶点数；边界顶点按设计就低价，不计入 |
| `pole_ratio` / `pole_per_1000_faces` | pole 占内部顶点比例 / 每千面 pole 数 |
| `poles_touching_boundary` | 与边界顶点相邻的 pole 数（贴边的 pole 往往是补洞/裁剪造成） |
| `pole_clusters` / `pole_cluster_max` / `pole_isolated_ratio` | 以 2 倍中位边长为半径把 pole 聚成簇：簇数 / 最大簇 / 孤立（簇内只有自己）比例 |
| `pole_nearest_p50_edges` / `p95_edges` | 每个 pole 到最近另一个 pole 的距离（p50/p95，单位=中位边长） |
| `edge_loops` / `edge_loop_open_bands` | 连通闭合的 edge loop 数 / 在 pole 或边界处断开的链数 |
| `edge_loop_closed_ratio` | 闭合占全部链的比例 |
| `edge_loop_length_p50` / `_max` | 链长（边数）p50 / 最大 |
| `edge_loop_turn_mean_deg` / `p95` / `max` | 沿链每步的转向角（相邻两条边方向夹角）；顺曲面的环小而稳，横切曲率的环大 |
| `normal_inconsistent_edges` | 相邻面法向夹角 > 90° 的**面邻接对**数（流形网格即边数）。用于抓翻面/折叠；对非四边输入，> 90° 也可能是真实锐折（如耳廓、鼻孔） |
| `max_dihedral_deg` | 观测到的最大相邻面法向夹角（180° = 完全翻转） |
| `bbox` | 包围盒 min/max/size 与对角线 `diagonal`（仅统计被面引用的顶点） |
| `area_total` | 表面积（每面用 Newell 公式求和，n 边形一次算完，非三角化近似） |
| `area_by_diag2` | 面积 / diag²，无量纲，便于跨尺度比较 |
| `edge_length` | 唯一边的 min / p05 / median / mean / p95 / max / std |
| `triangles_after_fan` | 扇形三角化后的三角面数（参考对比用同一口径） |
| `unreferenced_vertices` | 未被任何面引用的顶点数（悬空点，通常应为 0） |
| `parse_seconds` / `compute_seconds` / `total_seconds` | 解析 / 指标 / 全流程耗时 |

### 3.0 pole 与 edge loop 的口径

**pole**：内部顶点里价数不等于期望价的那些。四边网格期望 4、三角网格期望 6（按
`quads >= 非四边面` 判定主导类型）。边界顶点一律不计：开放模型的边界价本来就低，
算进去会让每个开口模型看起来满是 pole。簇与最近距离都以**中位边长**为单位，所以 26 cm
的鞋和 2 m 的角色可以直接比。

**edge loop**：从一条边出发，若两端顶点都是内部价 4 顶点，就沿"穿过顶点、不与来边共面"
的那条边继续；遇到 pole、边界或已走过的边即终止。这是建模者说的"环在这里断了"。
每步转向角 = 相邻两条边方向的夹角：贴着曲面的环每步几度，横切曲率的环每步几十度。
只统计长度 ≥ 2 的链（价 3 顶点会让每条边都变成长度 1 的"伪环"）。

### 3.1 参考网格对比（`--ref`）

```
ref 平均边长 avg_e（唯一边均值） → cell = 2 · avg_e
三角形按包围盒登记到覆盖的所有 cell（均匀网格哈希）
点在 cell 内查候选三角形；未命中按 Chebyshev 环 r = 1,2,… 向外扩环
首个命中环 r 之后继续扫 r + 1 环（margin，防大三角形跨 cell 误判）
```

| 指标 | 定义 |
|---|---|
| `ref.deviation.mean/p95/max` | **输出顶点 → 参考表面**最近距离（点到三角形精确距离：平面投影 + 三段边兜底）的 mean / p95 / max |
| `ref.deviation.mean_rel/p95_rel/max_rel` | 同上除以**目标包围盒对角线**，无量纲 |
| `ref.coverage.covered_ratio` | **参考顶点被输出覆盖**的比例：ref 顶点到输出表面最近距离 ≤ 阈值（阈值 = ref 平均边长） |
| `ref.coverage.ref_dev_mean/p95/max` | 参考顶点 → 输出表面的最近距离统计（即反向偏差） |
| `ref.deviation.unresolved` / `coverage.unresolved` | 扩环到上限仍未找到候选的点数（正常应为 0） |

采样：默认全量；`--samples` / `--ref-samples` 用 `np.linspace` 等距取样，结果确定可复现。

### 3.2 回归判定（compare）

| 级别 | 条件 |
|---|---|
| **回归** | `quad_ratio_pct` 下降 > `--quad-tol`（默认 1 pp） |
| **回归** | `edges_non_manifold` 增加 |
| **回归** | `ref.deviation.p95` 相对增长 > `--dev-tol`（默认 2%） |
| **回归** | `components` **增加**（壳裂开） |
| 告警 | `components` 减少（壳合并，通常是有意的，但仍需确认） |
| 告警 | `components_largest_face_ratio` 下降 > `--shell-tol`（默认 2 pp，主壳被碎片吃掉） |
| 告警 | `components_small_face_count` 增加 |
| 告警 | `boundary_loops` / `degenerate_faces` / `ngon_faces` / `normal_inconsistent_edges` 增加 |
| 告警 | `area_total` 相对变化 > 1% |
| 告警 | 候选缺 `ref.deviation.p95`（未带 `--ref` 运行） |

## 4. 自检结果

命令（DUT 为历史产物，只读，未修改源素材）：

```powershell
$py='C:\Users\<user>\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe'
$out='E:\ComfyUI-aki-v3\zcode_work\char3d\out'; $rem='E:\ComfyUI-aki-v3\zcode_work\char3d\remesh'
& $py tools\metrics\mesh_metrics.py "$out\head_quad_10k.obj"  --json tools\metrics\selfcheck\head_quad_10k.json --quiet
& $py tools\metrics\mesh_metrics.py "$out\head_quad_20k.obj"  --json tools\metrics\selfcheck\head_quad_20k.json --quiet
& $py tools\metrics\mesh_metrics.py "$out\body_quad_15k.obj"  --json tools\metrics\selfcheck\body_quad_15k.json --quiet
& $py tools\metrics\mesh_metrics.py "$out\head_quad_10k.obj" --ref "$rem\head_clean.obj" --json tools\metrics\selfcheck\head_quad_10k_ref_head_clean.json --quiet
& $py tools\metrics\mesh_metrics.py "$out\head_quad_20k.obj" --ref "$rem\head_clean.obj" --json tools\metrics\selfcheck\head_quad_20k_ref_head_clean.json --quiet
& $py tools\metrics\mesh_metrics.py "$out\head_quad_10k.obj" --ref "$rem\head_clean.obj" --samples 50000 --json tools\metrics\selfcheck\head_quad_10k_ref_s50k.json --quiet
```

### 4.1 三个产物的关键指标

| 指标 | head_quad_10k | head_quad_20k | body_quad_15k |
|---|---:|---:|---:|
| 顶点 | 5357 | 14788 | 8272 |
| 面 | 5142 | 14730 | 8214 |
| 四边面 | 4810 | 14303 | 8129 |
| **四边面占比** | **93.54%** | **97.10%** | **98.97%** |
| 三角面 / n>4 面 | 99 / 233 | 85 / 342 | 17 / 68 |
| 非流形边 (>2 面) | 124 | 188 | 12 |
| 边界边 / 边界环 | 178 / 5 | 95 / 3 | 77 / 1 |
| **连通分量** | **70** | **1** | **1** |
| 退化面 | 22 | 2 | 0 |
| 价 4 顶点占比 | 69.12% | 86.48% | 94.96% |
| 最大价 | 10 | 9 | 7 |
| 表面积 / 对角线 | 1.911416 / 1.336342 | 2.108098 / 1.336563 | 0.538798 / 1.056276 |
| 边长 median / p95 | 0.017164 / 0.035202 | 0.011722 / 0.020478 | 0.007932 / 0.013289 |
| 法向不一致边 | 1049 | 1163 | 139 |
| 耗时（无 ref） | 0.033 s | 0.075 s | 0.037 s |

与既有 `report_*.txt` 交叉核对一致：`report_head_10k` 记 Quads 4810 / Non-quads 332 / Vertices 5357；
`report_head_20k` 记 14303 / 427 / 14788；`report_body_15k` 记 8129 / 85 / 8272 —— 本工具分别得到
4810+332=5142、14303+427=14730、8129+85=8214 面，完全对齐。

> **顺带发现（历史产物缺陷，供改造验收参考）**：`head_quad_10k.obj` 是 **70 个边连通壳**
> （主壳 4899 面 + 69 个 2–15 面的漂浮小块）、22 个退化面、124 条非流形边、5 个边界环；
> `head_quad_20k.obj` 已收敛为 1 个壳（2 退化面），但非流形边反而更多（188）。
> 交叉验证：用独立 Python BFS/并查集重算 `head_quad_10k` 的连通分量同样得到 70，
> 边重数直方图 `{1:178, 2:10076, 3:124}` 与本工具一致。

### 4.2 `--ref` 对比（ref = `head_clean.obj`，199731 顶点 / 399708 三角面，平均边长 0.004122，cell 0.008244）

| 指标 | head_quad_10k | head_quad_20k |
|---|---:|---:|
| dev mean（输出→参考） | 0.001077 | 0.000778 |
| dev p95 | 0.002950 | 0.001920 |
| dev max | 0.011938 | 0.005469 |
| dev mean / 目标对角线 | 0.000806 | 0.000582 |
| dev p95 / 目标对角线 | 0.002207 | 0.001437 |
| **覆盖率**（thr 0.004122） | **60.97%** (n=199670) | **84.96%** (n=199731) |
| ref→out mean / p95 / max | 0.005369 / 0.019095 / 0.077391 | 0.002968 / 0.011306 / 0.058399 |
| 耗时：偏差 / 覆盖率 / 合计 | 2.34 s / 21.02 s / **23.67 s** | 7.21 s / 23.54 s / **31.03 s** |
| `--samples 50000` 合计 | **7.09 s**（覆盖率 60.94%，与全量偏差 0.03 pp） | — |

耗时结论：**参考侧开销 = 一次 40 万三角形网格构建（约 2–3 s）+ 参考顶点数 × 扩环查询**，
与目标网格大小关系不大。日常对比用 `--samples 50000`（≈7 s，覆盖率误差 < 0.05 pp）；
M0 冷基线或发布验收用全量（20–30 s）。

### 4.3 大输入 / 非四边输入

| 输入 | 顶点 / 面 | 指标 | 说明 |
|---|---|---|---|
| `head_in.obj` | 229282 / 399710（全三角） | 1.219 s（parse 0.69 + compute 0.51） | 8979 个壳、54014 条边界边、14520 个边界环 —— 未清理的原始生成网格 |
| `head_clean.obj` | 199731 / 399708（全三角） | 1.262 s | 1 个壳、4 条边界边、2 个边界环、3 条非流形边 |
| `body_vox.obj` | 39144 / 39146（全四边，体素提取） | 0.155 s | 1 个壳、四边面 100%、价 4 占比 89.65% |

`head_in.obj` 的 8979 个壳正是 `head_clean.obj` 清洗掉的东西 —— 这组数字可直接用作
改造计划里「输入清理」环节的验收基线。

### 4.4 单元自检

```bash
python tools/metrics/test_metrics.py     # 75/75 通过，退出码 0
```

覆盖：OBJ 解析特性（n 边形/负索引/`v//vn`/首尾重复/多对象/1 基转换）、
立方体（12 边、面积 6、价 3、闭合）、n×n 四边网格（E=2n(n+1)、边界 4n、内部 2n(n−1)、1 个边界环）、
两个孤岛（2 分量 / 2 边界环）、非流形（1 条三重边）、退化面、翻面（180°）、
偏差（自比 ≈0、平面平移 h 精确等于 h）、覆盖率（自比 100%）、compare 三档阈值、CLI 与退出码。

### 4.5 G4 判据：分量面数分布（artifacts/ 8 份实测，同 `--ref`、`--samples 20000`）

```powershell
# baseline 与 after 的 ref 一一对应；scaled10k 的 ref 是 1e-3 缩放的同一张头
#   head10k   -> remesh\head_in.obj
#   body15k   -> remesh\body_clean.obj
#   multi12k  -> artifacts\inputs\multi_part.obj
#   scaled10k -> artifacts\inputs\head_scaled_1e-3.obj
& $py tools\metrics\mesh_metrics.py measure artifacts\baseline\<case>\out.obj --ref <REF> --json artifacts\baseline\<case>\metrics.json --samples 20000 --quiet
```

| 用例 | 轮次 | faces | components | largest | **top2** | **top3** | small(≤3) | area | 覆盖率 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| head10k | baseline | 5080 | 70 | 0.9522 | 0.9551 | 0.9573 | 48 | 1.92374 | 0.6111 |
| head10k | after | 5080 | 70 | 0.9522 | 0.9551 | 0.9573 | 48 | 1.92374 | 0.6111 |
| body15k | baseline | 10045 | 1 | 1.0000 | 1.0000 | 1.0000 | 0 | 0.547933 | 0.9552 |
| body15k | after | 10045 | 1 | 1.0000 | 1.0000 | 1.0000 | 0 | 0.547933 | 0.9552 |
| multi12k | baseline | 7225 | 142 | 0.4779 | 0.9334 | 0.9355 | 100 | 3.51790 | 0.4703 |
| multi12k | after | 7683 | 186 | 0.4592 | 0.8978 | 0.8999 | 110 | 3.53404 | 0.4680 |
| scaled10k | baseline | 2193 | 6 | 0.9922 | 0.9950 | 0.9973 | 2 | 1.07737e-06 | 0.2819 |
| scaled10k | after | 5204 | 70 | 0.9533 | 0.9562 | 0.9583 | 48 | 1.93362e-06 | 0.6080 |

前 10 分量面数：head10k `[4837, 15, 11, 10, 8, 8, 7, 7, 7, 7]`；
multi12k baseline `[3453, 3291, 15, 15, 11, 11, 10, 10, 8, 8]` / after `[3528, 3370, 16, 16, 12, 12, 11, 10, 10, 10]`；
scaled10k baseline `[2176, 6, 5, 4, 1, 1]` / after `[4961, 15, 11, 10, 8, 8, 7, 7, 7, 7]`。

参考输入自身拓扑（同一工具、无 `--ref`）：

| 输入 | faces | components | largest_face_ratio | small(≤3) |
|---|---:|---:|---:|---:|
| `head_in.obj`（= 1e-3 缩放同源） | 399710 | 8979 | 0.9656 | 8608 |
| `body_clean.obj` | 149710 | 1 | 1.0000 | 0 |
| `multi_part.obj` | 799420 | 17958 | 0.4828 | 17216 |

判读：

* **scaled10k 是最灵敏的用例**。1e-3 缩放下 baseline 只剩 **6 个分量 / largest 0.9922 / 2193 面 / 面积 1.077e-6 / 覆盖率 0.2819 / bbox diag 1.172e-3**，
  而该头的真值是面积 1.9237e-6、diag 1.33175e-3（正常尺度 head10k 逐项一致）——
  即 baseline 在 1e-3 尺度下**丢掉了 44% 的表面、bbox 缩了 12%**。after 恢复成
  **70 分量 / 0.9533 / 5204 面 / 面积 1.9336e-6（100.5%）/ 覆盖率 0.6080 / diag 1.33052e-3（99.9%）**，
  与正常尺度逐项对齐 → 尺度不变性回归被修好。
* **multi12k 不能只看 largest_face_ratio**：输入本身就是**两个几乎等大的部件**（`multi_part.obj` 前二 385976 / 385976，各占 0.4828），
  所以最大分量天然只有 ~0.48，largest 在这两轮里都动不了（0.4779 / 0.4592）。改用 top-k 才看得见差异：
  top2 0.9334 → 0.8978（−3.56 pp）、top3 0.9355 → 0.8999（−3.56 pp）、small 100 → 110、分量 142 → 186。
  结论：multi12k 上 after 的碎片化确实比 baseline 略多，且这个结论**只能由 top-k 给出**。

`compare` 自检（baseline vs after，`--json` 写临时目录）：head10k / body15k → `OK`（两轮逐字段相同，
退出码 0）；multi12k / scaled10k → `REGRESSION`（非流形边、分量数增加）。注意 scaled10k 的
`REGRESSION` 是**机械判定**：那里的「分量 6 → 70」正是修好的结果，判 G4 时必须和**正常尺度用例**比，
而不是只看 baseline→after 的方向。另：head10k / body15k 两轮**逐字段完全一致**
（largest / top2 / top3 / small / area / 覆盖率 / deviation 全部相同），说明改造在常规尺度下行为不变。

### 4.6 G4 推荐判据（实测校准）

三条，按输入形态选，不要混用：

1. **单部件 / 常规尺度**：`components_small_face_count ≤ 基线` **且** `components_top3_face_ratio ≥ 基线 − 2pp`。
   实测：head10k small 48→48、top3 0.9573→0.9573（Δ 0）；body15k 1 壳，top3 1.0000→1.0000（Δ 0）→ 两条都稳过。
2. **多部件输入**：**只用 top-k（k = 2/3），不要用 largest**。
   `multi_part.obj` 本身就是两个等大部件（各 0.4828），largest 上限就是 0.483，对碎片完全不敏感
   （142→186 分量只让 largest 动 1.87pp，却让 top2 动 3.56pp）。
   实测门槛：`top3 ≥ 基线 − 2pp` → multi12k 为 0.8999 vs 基线 0.9355，**差 3.56pp，不通过**（如实记录）。
3. **尺度不变性新用例**：`|largest(1e-3) − largest(1.0)| ≤ 0.02`（用同一张头在 1.0 与 1e-3 两档各跑一遍）。
   实测：baseline `|0.9922 − 0.9522| = 4.02pp`（**不合规**），after `|0.9533 − 0.9522| = 0.11pp`（**合规**）。
   这是三条里最灵敏的一条：另外两档配套证据也一致（面积 56% → 100.5%、覆盖率 0.2819 → 0.6080，
   正常尺度分别是 100% 与 0.6111）。

> 判据 2/3 存在张力：multi12k 的 top3 掉了 3.56pp，如果直接当硬门，after 会被判不合格；
> 而 scaled10k 的分量暴涨恰恰是修复。所以 G4 的「回归」必须绑定**对照用例**（正常尺度 vs 极端尺度、
> 单部件 vs 多部件），不要对 baseline→after 的方向一刀切。

## 5. 已知限制

1. `components` 用「面经共享边连通」定义；仅共用一个顶点的两组面会被判为 2 个分量（这是 shell 的正确口径）。
2. `boundary_loops` 是边界边图的顶点连通分量数；两环在单一顶点相切（pinch）会合并计为 1 环。
3. `normal_inconsistent_edges` 对非四边/高曲率输入（如耳廓、鼻孔、体素台阶边）会自然出现
   > 90° 的折角，这属于几何事实而非错误 —— 用它做前后对比（同输入同参数）才有效。
4. 点到曲面距离按扇形三角化口径计算；n 边形非平面时与「真曲面」有微小差异（远小于格距）。
5. 网格哈希的扩环策略是启发式（首个命中环 + 1 环）；`unresolved` 非 0 时调 `--max-ring`。
6. 只读 OBJ；不解析材质/纹理，`vt`/`vn` 仅计数。

## 6. 与前后对比任务（task-4）的对接

```bash
# 基线（改造前）
python tools/metrics/mesh_metrics.py ARTIFACT.obj --ref INPUT.obj --json artifacts/baseline/ARTIFACT.json
# 改造后（同输入、同参数）
python tools/metrics/mesh_metrics.py ARTIFACT.obj --ref INPUT.obj --json artifacts/after/ARTIFACT.json
# 判定（退出码 1 = 有回归，可直接卡 CI）
python tools/metrics/mesh_metrics.py compare artifacts/baseline/ARTIFACT.json artifacts/after/ARTIFACT.json --json artifacts/after/cmp-ARTIFACT.json
```

注意：基线/候选 JSON 必须来自**同一 `--ref`、同一 `--samples`**，否则覆盖率不可比。
`metadata`（ref 路径、采样上限）都在 JSON 的 `ref` 段里，可直接核对。

## 7. 合入后的落地状态（2026-11-13）

本目录自 `arch-refactor` 原样搬迁，**四个可执行文件与 10 份自检样本均与 arch 侧逐字节一致**（`mesh_metrics.py` sha256 = `9456ba7b…d0b`），以此保证 `metrics_meta.json` 里记录的 `mesh_metrics_sha256` 判据继续有效；换工具版本会让既有 JSON 全部不可比 —— **改这个工具就必须整批重测基线**。

| 检查 | 命令 | 结果 |
|---|---|---|
| 自检 | `PYTHONUTF8=1 "$PY" tools/metrics/test_metrics.py` | `passed 75 / 75` |
| remesh 冒烟 | `autoremesher.exe --input body_vox.obj --output out_15k.obj --target-quads 15000 --sharp-edge 60 --adaptivity 0.3` | `quads 7961 / nonQuads 92 / vertices 8073 / 3.656 s` |
| 度量冒烟 | `measure out_15k.obj --ref body_vox.obj --samples 20000 --json out_15k.metrics.json` | `quads=7961, non_quad_faces=92, components=1, largest=1.0, edges_non_manifold=4` |
| 对比：有回归 | `compare out_15k.metrics.json out_3k.metrics.json` | `Verdict: REGRESSION`，退出码 **1**（`quad ratio drop 1.48 pp`、`deviation p95 +220.81%`） |
| 对比：无回归 | `compare out_3k.metrics.json out_15k.metrics.json` | `Verdict: OK`，退出码 **0** |
| 自比对 | `compare out_15k.metrics.json out_15k_copy.metrics.json` | `Verdict: OK`（`No regression detected.`），退出码 0 |

两个口径提醒：

1. **"non-quads" 在指标 JSON 里的键名是 `non_quad_faces`**（不是 `non_quads`）；CLI 的 `--json` 事件里叫 `nonQuads`。两者数值一致（本次均为 92），但键名不同，脚本里别混用。
2. `compare` 的退出码就是判据（1 = 有回归），可直接卡 CI；但**基线与候选必须同 `--ref`、同 `--samples`**，否则覆盖率那几列不可比。

## 8. 输入约定（OBJ / metrics.json / run.json）

三个层次的输入，**只有第 1、2 层是必需的**；第 3 层只有在你想复刻 `artifacts/` 那套 A/B 汇总件时才需要。

### 8.1 OBJ（必须）

- 任意路径的 Wavefront OBJ：支持 n 边形、1 基与负（相对）索引、同文件多对象（`o` / `g`）、`f v/vt/vn` 与 `f v//vn`（只取顶点号）、「首尾重复顶点」写法。只读几何；`vt`/`vn` 仅计数。
- 仓库里**没有**内置样例模型，也没有 `artifacts/inputs/`；把 OBJ 放哪儿都行，命令里给绝对路径最省事（Windows 路径用正斜杠或转义反斜杠）。
- 参考网格（`--ref`）必须是**同一模型的输入网格**，且与候选同 `--samples`；`ref` 段会记录 `ref.file`、`ref.ref_stats`、`deviation`、`coverage`，可事后核对口径。

### 8.2 metrics.json（必须，由 `measure` 产生）

- 结构：顶层是单网格指标（`vertices`/`faces`/`quads`/`non_quad_faces`/`face_size_histogram`/`edges_*`/`valence_histogram`/`components*`/`boundary_loops`/`degenerate_faces`/`bbox`/`area_total` …），带 `--ref` 时多一个 `ref` 段（`ref_stats` / `deviation` / `coverage`）。完整键表见 §3。
- `compare` 只依赖这份 JSON；**退出码即判据**（1 = 有回归，0 = 通过），因此可以直接当 CI 门。
- 唯一性：同一 OBJ + 同一参数 → 同一 JSON（`--samples` 的等距采样是确定性的），所以 JSON 可以入库当基线。

### 8.3 run.json / metrics_meta.json（可选，仅 artifacts 批次）

这两个文件**没有任何工具在本仓库里生成**，它们是采集脚本的落盘约定，`emit_comparison.py` 读取它们来生成三份汇总件。要做整套 A/B 时按下列键写：

| 文件 | 键 | 用途（`emit_comparison.py` 读法） |
|---|---|---|
| `run.json` | `input` | 输入 OBJ 路径（`:365`），用于「输入碎片化」列与短名 |
| `run.json` | `wall_seconds` | 进程墙钟（`:30`、`:437`） |
| `run.json` | `sha256_out` | 输出 OBJ 的记录值（`:32`、`:244`）；生成器会**自己 hash `out.obj` 再比**，不一致 → exit 3 |
| `run.json` | `run2.sha256_out` / `reproducible_sha256` | 两次运行是否逐字节一致（`:246-251`） |
| `run.json` | `captured_at` | 采集时点（`:596`） |
| `metrics_meta.json` | `mesh_metrics_sha256` | 度量工具版本指纹（`:140`）；必须等于当前 `mesh_metrics.py` 的 sha256，否则整批不可比（D7） |
| `metrics_meta.json` | `samples` | 采样口径（`:270`）；各 case 必须一致 |
| `report.txt` | `Total time:` | 程序内计时（`:31`、`:297-301`）；与 `wall_seconds` **不同源**，不可互相印证 |

目录形状（`emit_comparison.py:408-412`）：

```text
artifacts/baseline/<case>/{out.obj,report.txt,stdout.txt,stderr.txt,run.json,run2/,metrics.json,metrics_meta.json}
artifacts/after/<case>/{out.obj,report.txt,stdout.txt,stderr.txt,run.json,metrics.json,metrics_meta.json}
artifacts/baseline/SUMMARY.md   artifacts/after/SUMMARY.md   artifacts/COMPARISON.md
```

缺任何一件 → `emit_comparison.py --check` 按设计 `exit 2`（前置不可生成），不是 bug。

## 9. 第二波/第三波质量标尺（#261 / #262 / #263 / #215 / #235 / #236，只读基线）

这一组工具独立于 QuadriFlow 参照，以输入真值、解析夹具或自身基线为口径。
当前全部只输出 JSON/诊断读数（`downstream_report.py` 另可输出 Markdown/纯文本表格），尚未作为独立门禁接入 `tools/gates/manifest.json` 或任何 CI 门禁；`tools/gates/local_real_assets.py` 仅在每个 case 的 `readonly_diagnostics` 与报告尾部附带 #263 拓扑不变量、#262 面预算与 #261 轻量下游代理的只读摘要（`gating: false`，不参与 ok/退出码，`--no-diagnostics` 可跳过）；
每个工具都只用 Python 标准库 + numpy；测试的合成夹具在测试内生成到临时目录，真实资产/rigged 集成测试按需读取 tracked 夹具或本地资产（缺失时显式 skip，见 §9.4）。

### 9.1 统一下游 JSON 契约（`autoremesher.downstream.v1`）

四个 #261 下游工具（subd/deform/uvbake/decal）的成功与错误路径输出同一信封（公共实现见
`tools/metrics/downstream_common.py`），同时保留各自历史顶层键以兼容旧脚本：

```json
{
  "schema": "autoremesher.downstream.v1",
  "tool": "downstream_subd | downstream_deform | downstream_uvbake | downstream_decal",
  "version": 1,
  "ok": true,
  "input": {}, "parameters": {}, "metrics": {},
  "definitions": {}, "limitations": [], "directions": {}, "warnings": []
}
```

- 成功：`ok=true`；subd 的旧 `schema=autoremesher.subd_bench.v1` 另存为 `legacy_schema`，旧顶层
  `control/reference/settings/levels/limit/cli_alignment`（subd）、`input/pose/mesh/metrics`（deform）、
  `file/stretch/texel_density/seams/bake_proxy`（uvbake）、`summary/decal_drift/normal_fluctuation`（decal）均保留。
- 信封顶层的 `version` 是各工具自身的输出/指标版本（当前 subd=1、deform=1、decal=1、uvbake=2，
  其中 uvbake=2 对应新增 `bake_proxy.seam_continuity`），不是信封 schema 版本；信封 `schema` 恒为
  `autoremesher.downstream.v1`。示例中的 `"version": 1` 仅示意。
- 错误：`ok=false`，`error={code,message}`，CLI 仍以退出码 2 退出，stderr 保留原错误文本，stdout（及
  支持 `--json` 的工具的 JSON 文件）输出错误信封。
- 方向元数据：`directions` 以指标 id 为键，每项含 `path`（指向信封内值的点路径，列表用 `[*]`）、
  `direction`（`lower` 越小越好 / `higher` 越大越好 / `ideal` 越接近 `ideal` 越好）、`ideal`（数值或 null）、
  `unit`、`group`、`description`，供门禁/比对直接消费。subd 的 `levels[].*` 与 `limit.*` 指标按层展开，
  deform 用 `ideal=1` 表示体积/面积/边长保持，uvbake 的 texel density 与缝对齐/覆盖率用 `higher`，
  其余误差/漂移类指标用 `lower`（理想 0）。

### 9.2 汇总器 `downstream_report.py`

`tools/metrics/downstream_report.py` 读取多个工具信封 JSON（`--input`）或按参数直接调用工具
（`--call`/`--calls-file`），输出统一 JSON（`autoremesher.downstream_report.v1`，逐指标值/方向/单位/基线/状态）
以及 Markdown 表格与纯文本表格；无时间戳，输出确定可复现。基线可传工具 JSON 或先前生成的 report JSON。

```bash
# 读取多个工具 JSON，生成统一 JSON + 表格（基线状态：improved/degraded/unchanged/no_baseline/not_applicable）
python tools/metrics/downstream_report.py \
  --input cand=tools/metrics/out_deform.json \
  --baseline tools/metrics/baseline_deform.json \
  --json build/report.json --markdown build/report.md --text build/report.txt

# 按参数直接调用工具（tool = subd|deform|uvbake|decal，args 为各工具 CLI 参数）
python tools/metrics/downstream_report.py \
  --call '{"tool":"deform","label":"beam","args":["--mode","twist","--angle-deg","30"]}' \
  --json build/report.json --markdown build/report.md
```

### 9.3 方向与基线状态口径

- `lower`：值相对基线下降判 `improved`、上升判 `degraded`；`higher` 反之；`ideal`：`|value-ideal|` 更小判
  `improved`、更大判 `degraded`。容差 `tol = max(abs_tol, rel_tol * max(|value|, |baseline|))`，
  默认 `--abs-tol 1e-12`、`--rel-tol 1e-9`；容差内为 `unchanged`。
- 无基线或基线缺少该指标为 `no_baseline`；指标或基线为 null/非有限值为 `not_applicable`；
  `ideal` 方向缺少 `ideal` 数为 `unknown`。
- 基线匹配优先 `(tool,label,metric)`，再回退按唯一的 `(tool,metric)`；工具失败（`ok=false`）的输入仍
  出现在 report 中并标记 `failed`/`FAILED`，不伪造指标行。

| 工具 | Issue | 口径 |
|---|---|---|
| `downstream_subd.py` | #261 | Catmull-Clark `subd1/subd2` 与 `limit` 极限近似层相对参考/解析曲面偏差（归一化 RMS/p95/max）、法线连续性/偏差、闭合体积漂移、折痕保形、CLI `subd1RmsPctDiag` 离线对齐 |
| `downstream_deform.py` | #261 | 确定性 LBS 弯曲/扭转/关节姿态：体积/面积变化、边长拉伸 p95、四边形畸变、关节塌陷；支持 OBJ + `.skin`/CLI 导出侧车，另有 rigged 夹具真实 CLI 链路 |
| `downstream_uvbake.py` | #261 | UV 拉伸/共形畸变、texel density 分布、UV 缝及锐边对齐、固定分辨率法线/程序色烘焙代理与 `bake_proxy.seam_continuity` 跨缝跳变 |
| `downstream_decal.py` | #261 | 解析 plane/cylinder/crease 夹具上的 decal 位移/旋转/尺度漂移与法线波动/高光波纹代理；与 #235 `hard_surface_metrics.py` 交叉校验 |
| `face_budget.py` | #262 | 平面核心 / 折痕 junction / 边界 / 曲率区的面占比、面积与边长分布、有效分辨率、欠/过采样诊断 |
| `topology_invariants.py` | #263 | 焊接口径下重复位置点、零长边、退化面、非流形边/顶点、走环 vs 连通分量、bowtie/pinch、极点统计与间距 |
| `si_severity.py` | #215 | 非邻接面自交：面对/面计数、穿透深度（% 对角线）、same/cross-shell、开放边界邻接；区分接触与穿透 |
| `hard_surface_metrics.py` | #235 | 平面度分位/峰谷、平面与圆柱法线波动/高光波纹、折痕 E↔P p50/p95/max、折痕带对称性、deg3+ junction QEF 角点误差 |

- subd 的 `cli_alignment` 是离线复算 CLI `subd1Rms/subd1RmsPctDiag` 的补充读数（`conclusion=supplement`）：
  采样点集、折痕规则与归一化分母（参考 OBJ bbox 对角线 vs 控制网格）不同，不替换 CLI 指标或既有
  `engineering_bench.subd1_rms_pct_diag` 门限。
- #261 四工具的统一 JSON/信封与汇总表契约由 `test_downstream_contract.py`（11 项）覆盖；decal 与 #235
  硬表面指标的一致性由 `test_downstream_crosscheck.py`（110 项，理想恒等 + 扰动单调 + 方向一致）覆盖。

常用入口（`PYTHONUTF8=1` 在 Windows 控制台下可避免中文乱码；路径按仓库根）：

```bash
python tools/metrics/downstream_subd.py QUAD.obj --reference REF.obj --max-level 2 --json out.json
python tools/metrics/downstream_deform.py --mode twist --angle-deg 45 --json out.json
python tools/metrics/downstream_uvbake.py MESH.obj --resolution 512 --json out.json
python tools/metrics/downstream_decal.py evaluate --primitive plane --mesh MESH.obj --json out.json
python tools/metrics/downstream_report.py --input out.json --json report.json --markdown report.md --text report.txt
python tools/metrics/face_budget.py MESH.obj --json out.json
python tools/metrics/topology_invariants.py MESH.obj --weld exact --json out.json
python tools/metrics/si_severity.py MESH.obj --json out.json
python tools/metrics/hard_surface_metrics.py evaluate --primitive crease --mesh MESH.obj --json out.json
python tools/metrics/hard_surface_metrics.py evaluate --reference SOURCE.obj --mesh MESH.obj --crease-arclength --json out.json
```

### 贴花图表边带诊断（#256 / #241）

```bash
python tools/metrics/downstream_decal.py evaluate --primitive plane --mesh MESH.obj \
  --edge-band-max-distance-rel 0.012 --json out.json
```

显式传入有限正数才会增加 `decal_edge_bands`，不改变中心锚点、`summary`、评分或门禁。
对每张解析图表的四条坐标边，按垂直于该边的图表坐标距边占比 2.5%、5%、7.5%、10%，沿边均匀采样
15%–85%（九点），每边 36 个锚点；图表角落不采样。这里测的是**解析图表矩形**，
不是输出网格的拓扑边、遮挡、UV 接缝或纹理覆盖。

`nearest_distance_rel` 对所有有限的最近点距离作统计，以解析基元包围盒对角线归一。
仅距离不超过给定上限且输出法线有限、非零的锚点计入 `matched_count`。法线沿用中心诊断的
几何平滑法线；既有近点查询在插值法线退化时回退到三角面法线。
`matched_fraction` 的分母始终是该边的全部采样锚点。仅对匹配锚点报告
`matched_normal_drift_deg`：没有匹配时为零样本、读数为 null，不能当作零漂移。
距离条件仅为局部近邻资格，不保证表面身份或完整性。示例中的 0.012 不是统一阈值；
对照须固定采样和距离口径，法线差异要与覆盖率一起读，不能把边带用于跨资产排序。

自检命令：

```bash
python tools/metrics/test_downstream_subd.py
python tools/metrics/test_downstream_deform.py
python tools/metrics/test_downstream_uvbake.py
python tools/metrics/test_downstream_decal.py
python tools/metrics/test_downstream_crosscheck.py
python tools/metrics/test_downstream_contract.py
python tools/metrics/test_downstream_baseline.py
AUTOREMESHER_BIN=build/cli/dist/autoremesher.exe python tools/metrics/test_downstream_baseline.py
python tools/metrics/test_face_budget.py
python tools/metrics/test_topology_invariants.py
python tools/metrics/test_si_severity.py
python tools/metrics/test_hard_surface_metrics.py
python tools/metrics/test_boundary_conservation.py
python tools/metrics/test_metrics.py
```

已知边界（详见各模块 docstring 与输出中的 `definitions`/`limitations`）：

- 细分偏差是确定性采样点到参考的距离，不是极限曲面 Hausdorff；`limit` 层是面预算受限的离散极限近似（Catmull-Clark 极限顶点模板 + 双线性面片），不是解析 bicubic 极限曲面；折痕仅做全锐保持，不含半锐权重。
- 变形代理使用 LBS 与合成权重；`.glb` skin 输入不在此工具内，自动权重不是真实绑定。
- UV/烘焙工具中的 bake 是固定分辨率法线/程序色代理，不是高模光栅化或切线空间贴图传递；UV 超出单位方会降低覆盖读数。
- decal/法线工具是几何表面代理，不模拟渲染器、BRDF、normal map 或纯面内重参数化。
- 面预算的曲率半径是离散弦估计；采样诊断阈值显式通过 CLI 参数暴露，当前只是诊断。
- 拓扑走环沿用 `boundary_fidelity.py` 的 `loops_of` 语义（受 pinch 顶点编号顺序影响），同时报告连通分量。
- SI 工具不按位置焊接、扇形三角化面，穿透深度是平面侧贯穿幅度而不是精确 MTV；接近容差的微穿透归入 contact。
- `hard_surface_metrics.py` 的 reference 模式使用分块向量化最近三角形查询（fandisk@2000 约 17 秒）；共线/退化平面块跳过并计入 `skipped_block_count`。
- `--crease-arclength` 是只读、可选的补充诊断，不改现有 E→P/P→E 读数，也不接门禁。旧 E→P 量整条输出边的最近点（相交一次即为零），旧 P→E 各源线段取相同数量的等距样本，两者都不按长度加权。
  新 `crease_alignment.arclength_sampled` 从每条线段的等分区间中点测到对侧折痕集合的最近距离，按区间长度加权，两个方向各有均值与经验分位。固定采样是弧长分布的近似；分段改变时样本位置和采样极值仍可能变化，不保证精确细分不变，也不是 Hausdorff 距离。
  百分比使用参考网格对角线（解析模式使用输出网格）；无有效线段、超过 25 万采样点或 1600 万点段距离对时报告不可用及原因，不当作误差为零。可用 `--samples-per-segment` 提高精度或减小开销。
- `boundary_conservation.py` 的逐环归属按 on-border 投票，`new_loops`/`merged_rims` 是诊断字段；`local_real_assets.py` 仅附带只读摘要，不参与 ok/退出码。
- `local_real_assets.py` 的 `readonly_diagnostics` 汇总 `topology_invariants`、`face_budget` 与轻量下游代理（subd level1/512 samples、deform bend 30、uvbake resolution 256）；这些字段仅为只读诊断，不新增阈值，也不写入 Pareto 基线。
- 下游 envelope 只统一结构与方向元数据，不改变各工具既有指标数学口径；`downstream_report.py` 只做汇总/
  基线方向判定，不替代 `tools/gates/run.py`；失败工具的错误信封保留 `error.code/message` 并计入 failed。

### 9.4 #261 真实资产主干基线与可复算报告

`tools/metrics/downstream_baseline.py` 把 tracked 的 Poly Haven CC0 清单（`tools/metrics/polyhaven_bench_manifest.json`，19 个资产 / 30 个目标 case）串成一条可复算主干链路：GLB 资产 → 标准库轻量 GLB→OBJ 参考转换（保留 POSITION、三角面与节点变换；UV/法线/材质不入参考）→ 真实 CLI 重拓扑（`--threads 1 --intent default --log-level quiet`，目标取自 manifest）→ 三个下游工具（`downstream_subd.py` 控制网格 vs 参考 OBJ、`--max-level 2 --non-quad-policy skip`；`downstream_uvbake.py` 固定 `--resolution 512`；`downstream_deform.py --mode bend --angle-deg 30` 仅静态合成权重、无 skin）→ 经统一信封 `autoremesher.downstream.v1` 校验与 `downstream_report.py` 生成指标行。另用 `tools/metrics/rigged_fixture.py` 对 tracked rigged 夹具（`audit/fixtures/skinned_multi_material.glb`）跑真实 CLI `--intent rigged-deform --export-skin` → OBJ+.skin → deform 链路，覆盖真实蒙皮绑定（twist/bend/joint @ 30°），与静态道具的合成 bend 明确区分。

当前基线（tracked 文件：`tools/metrics/baselines/polyhaven_real_baseline.json`、`tools/metrics/baselines/polyhaven_real_baseline.md`）：

- CLI：`AutoRemesher 1.4.0+1.3.0-166-g90e931b4-dirty Dec 15 2026 10:20:04 3778560 B`，sha256 `6ffb35bf1b1e265cdfbb34fbf5aa375823a4006affc21766578ecc2536ccb9bf`。
- 工具版本：cli=1.4.0+1.3.0-166-g90e931b4-dirty, downstream_deform=1, downstream_subd=1, downstream_uvbake=2；所有信封 schema 均为 `autoremesher.downstream.v1`。
- 固定参数：threads=1、intent=default、subd max-level=2 / non-quad-policy=skip（参考几何不含 UV）、subd `--reference-cache-dir <workdir>/subd-ref-cache`（参考网格/空间索引缓存，按参考文件内容 sha256 + 缓存版本 + keep_degenerate 策略复用，位于未跟踪 workdir）、uvbake resolution=512、deform bend=30°（静态无 skin）、rigged fixture target=200。
- 覆盖：19/19 资产、30/30 case（2000/6000 两档按 manifest）、90/90 工具运行 ok、0 跳过、rigged 链路 ok（3 姿态）；30 个 subd 信封 unresolved 合计 0（旧基线按 task-9 记录有 4318 个 cli_alignment unresolved）。tracked 基线不存时间戳/耗时/大 OBJ（`_strip_runtime` 递归剥离任意层级的 `runtime`/`elapsed*`/耗时键，`--check` 的 `no_timing_fields` 检查存在即 fail）；大产物与缓存都在未跟踪的 `build/downstream-baseline/`。
- 本机实测（2026-12-15，默认 full，`--jobs 8`，冷缓存首跑含建缓存）：总墙钟 104.2 s（旧基线约 697 s）；累计 CLI 30.8 s、subd 306.8 s、uvbake 28.4 s、deform 12.2 s、rigged 1.1 s。工具级调度让 subd/uvbake/deform 独立并行，同一资产 subd 按资产串行以复用参考缓存；累计耗时仍大于墙钟。quick `--profile quick --jobs 8`（冷缓存）墙钟 15.8 s（累计 subd 30.9 s）。
- 新旧基线数值对比：仅 `subd` 指标有变化（184 项，跨 30 case；`uvbake`/`deform_bend`、行集合、方向、remesh 输出全部不变）。原因是 task-9 精确最近点查询修复：旧实现环搜近似/遗留 unresolved，新实现精确 BVH 停止条件且 unresolved 全 0。最大变化为 `fire_hydrant` 的 `cli_alignment.rms_pct_diag`（2000: 9.877→12.218；6000: 9.926→12.040，旧基线 4318 unresolved 被排除，新全部纳入）与 `fire_hydrant` normal deviation（约 +1.0–1.2%）、`chemistry_set`/`marble_bust_01` 等（约 0.1–0.4%）；其余多为 1e-6 量级或更小，纯浮点抖动在 1e-15 量级。所有变化均归因于最近点/法线选择的精确性修复，不存在 uv/deform 或 remesh 变化。

#### 真实资产清单（Poly Haven CC0，manifest sha256 `c4334dc2cdef76b4faa964af840d000fd92734bc2c0a33528018e42f5a7fddb4`）

| Asset | Category | Triangles | Targets | Origin | SHA-256（前 12 位，完整值见基线 JSON/MD） |
|---|---|---:|---|---|---|
| Camera_01 | multi-mesh | 26987 | 2000,6000 | existing | `b311bda2fa70…` |
| brass_vase_03 | hard-surface | 2616 | 2000 | existing | `fc1d0b15f32a…` |
| fire_hydrant | multi-mesh | 86316 | 2000,6000 | existing | `ffa2804ec5cc…` |
| horse_statue_01 | organic | 22388 | 2000,6000 | existing | `3937ea3cf4c5…` |
| marble_bust_01 | organic | 17456 | 2000,6000 | existing | `c59d7a02f1c6…` |
| plastic_monobloc_chair_01 | hard-surface | 3356 | 2000 | existing | `e4254fe5d61b…` |
| bronze_shark_statue | organic | 7334 | 2000,6000 | download | `61e16005898e…` |
| carved_wooden_elephant | organic | 2752 | 2000 | download | `fef587a94f1c…` |
| concrete_cat_statue | organic | 11950 | 2000,6000 | download | `d1638e4a6384…` |
| horse_head | organic | 12068 | 2000,6000 | download | `0274913b9f7d…` |
| ArmChair_01 | hard-surface | 5626 | 2000 | download | `f9bd3c1f4073…` |
| Drill_01 | hard-surface | 2926 | 2000 | download | `8633a3b643b8…` |
| SchoolChair_01 | hard-surface | 5072 | 2000 | download | `76f0edb00f12…` |
| bench_vice_01 | multi-mesh | 2864 | 2000 | download | `581fe98aa499…` |
| GothicCommode_01 | multi-mesh | 3897 | 2000 | download | `8cccac1af261…` |
| fern_02 | open-shell | 6232 | 2000,6000 | download | `c0a6306f5d62…` |
| compost_bag_02 | open-shell | 12096 | 2000,6000 | download | `bbfa84a882b5…` |
| covered_car | open-shell | 12592 | 2000,6000 | download | `8453874b5478…` |
| chemistry_set | multi-mesh | 41958 | 2000,6000 | download | `044297f8af2a…` |

#### 基线表摘要（每 case 关键指标；方向见列名，完整逐指标行/ideal/unit/限制见基线 JSON 与基线 Markdown）

| Case | status | remesh quads | subd limit.deviation.rms_norm (lower) | subd limit.normal.deviation.rms_deg (lower) | uvbake conformal.p95 (ideal 1) | uvbake atlas_coverage (higher) | deform edge_stretch.p95 (ideal 1) | deform distortion_p95_deg (lower) |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| Camera_01@2000 | ok | 2331 | 0.003301 | 70.29 | 4.263 | 0.5104 | 1.189 | 113 |
| Camera_01@6000 | ok | 6517 | 0.001619 | 52.69 | 1.321 | 0.4558 | 1.168 | 19.84 |
| brass_vase_03@2000 | ok | 2077 | 0.001427 | 50.4 | 1.455 | 0.4843 | 1.127 | 31.32 |
| fire_hydrant@2000 | ok | 1976 | 0.1672 | 110.1 | 1.657 | 0.3924 | 1.068 | 47.64 |
| fire_hydrant@6000 | ok | 6080 | 0.1655 | 108.5 | 1.194 | 0.4006 | 1.074 | 28.22 |
| horse_statue_01@2000 | ok | 2018 | 0.001604 | 24.9 | 1.209 | 0.3266 | 1.055 | 42.01 |
| horse_statue_01@6000 | ok | 6083 | 0.0008641 | 17.77 | 1.157 | 0.297 | 1.07 | 28.79 |
| marble_bust_01@2000 | ok | 2153 | 0.02247 | 53.07 | 1.159 | 0.3455 | 1.068 | 22.74 |
| marble_bust_01@6000 | ok | 6330 | 0.02211 | 54.86 | 1.151 | 0.3147 | 1.069 | 24.52 |
| plastic_monobloc_chair_01@2000 | ok | 2322 | 0.0009177 | 47.28 | 1.303 | 0.2116 | 1.218 | 27.72 |
| bronze_shark_statue@2000 | ok | 2025 | 0.001072 | 31.25 | 1.29 | 0.4082 | 1.125 | 34.48 |
| bronze_shark_statue@6000 | ok | 6297 | 0.0005216 | 22.17 | 1.199 | 0.4082 | 1.113 | 30.77 |
| carved_wooden_elephant@2000 | ok | 2105 | 0.001754 | 14.3 | 1.22 | 0.3659 | 1.098 | 33.84 |
| concrete_cat_statue@2000 | ok | 2058 | 0.001405 | 7.899 | 1.128 | 0.3494 | 1.075 | 23 |
| concrete_cat_statue@6000 | ok | 6309 | 0.0006953 | 6.451 | 1.166 | 0.3372 | 1.083 | 26.65 |
| horse_head@2000 | ok | 2053 | 0.001359 | 15.13 | 1.119 | 0.455 | 1.049 | 25.71 |
| horse_head@6000 | ok | 6140 | 0.000727 | 12.04 | 1.099 | 0.431 | 1.052 | 24.98 |
| ArmChair_01@2000 | ok | 1977 | 0.0017 | 18.38 | 1.155 | 0.446 | 1.378 | 27.04 |
| Drill_01@2000 | ok | 2132 | 0.001675 | 18.55 | 1.545 | 0.4448 | 1.025 | 28.52 |
| SchoolChair_01@2000 | ok | 2084 | 0.00214 | 37.26 | 1.15 | 0.2408 | 1.143 | 28.46 |
| bench_vice_01@2000 | ok | 2061 | 0.00148 | 18.39 | 1.19 | 0.5331 | 1.167 | 23.44 |
| GothicCommode_01@2000 | ok | 2306 | 0.0006707 | 16.13 | 1.398 | 0.6624 | 1.528 | 25 |
| fern_02@2000 | ok | 2201 | 0.001222 | 25.44 | 1.915 | 0.2956 | 1.07 | 42.97 |
| fern_02@6000 | ok | 6405 | 0.0007743 | 23.49 | 1.998 | 0.2674 | 1.069 | 41.1 |
| compost_bag_02@2000 | ok | 2161 | 0.002532 | 26.06 | 2.166 | 0.3347 | 1.375 | 50.22 |
| compost_bag_02@6000 | ok | 6041 | 0.00112 | 20.03 | 1.308 | 0.3248 | 1.368 | 30.37 |
| covered_car@2000 | ok | 2353 | 0.004905 | 72.28 | 1.407 | 0.4946 | 1.094 | 32.95 |
| covered_car@6000 | ok | 6445 | 0.00462 | 70.49 | 1.435 | 0.4502 | 1.099 | 30.92 |
| chemistry_set@2000 | ok | 2063 | 0.09914 | 99.32 | 1.063 | 0.4135 | 1.016 | 14.27 |
| chemistry_set@6000 | ok | 6606 | 0.129 | 99 | 1.074 | 0.3009 | 1.016 | 6.247 |

#### 用法与校验

```bash
# 重新生成全量基线（默认写 tools/metrics/baselines/；--jobs 只影响并行墙钟，输出顺序/JSON 字节保持确定）
python tools/metrics/downstream_baseline.py --threads 1 --intent default --jobs 8

# 局部验证子集（--only / --category / --targets；--assets 仍保留为旧别名）
# 注意：full profile 下子集运行默认仍会写 --out-json/--out-md 默认路径；局部验证请显式指定独立输出路径
python tools/metrics/downstream_baseline.py --only brass_vase_03,Camera_01 \
    --out-json build/downstream-subset/baseline.json --out-md build/downstream-subset/baseline.md
python tools/metrics/downstream_baseline.py --category open-shell --targets 2000 \
    --out-json build/downstream-subset/open_shell_2000.json --out-md build/downstream-subset/open_shell_2000.md

# quick 冒烟 profile（默认输出到 build/downstream-baseline-quick/baseline_quick.{json,md}）
python tools/metrics/downstream_baseline.py --profile quick --jobs 8

# 离线校验：基线结构、schema、工具版本/方向元数据、manifest 与资产 sha256、可复算元数据；
# 本地缺失的大资产/网络文件以 skip 明确报告（不失败）
python tools/metrics/downstream_baseline.py --check

# 真实复算对比：重跑指定（默认最小）资产并逐指标比对（缺失 CLI/资产则 skip）
python tools/metrics/downstream_baseline.py --check --recompute --assets brass_vase_03

# 测试：默认合成夹具、无网络、不依赖 build 资产；真实 CLI 集成由 env 或 --bin 显式启用
PYTHONUTF8=1 python tools/metrics/test_downstream_baseline.py
PYTHONUTF8=1 AUTOREMESHER_BIN=build/cli/dist/autoremesher.exe python tools/metrics/test_downstream_baseline.py
```

#### 调度、过滤与 quick profile（`--jobs` / `--only` / `--category` / `--targets` / `--profile`）

- **工具级并行调度（`--jobs N`）**：`--jobs` 是并发子进程上限，而不是“每 case 一个 worker”。执行分两阶段：先并行提交全部 CLI remesh 任务；所有 remesh 结束后，再把每个 case 的 `subd`、`uvbake`、`deform_bend` 作为独立子任务提交到同一个有界线程池（慢工具不再阻塞同 case 的其他工具）。同一资产的多个目标档（如 2000/6000）的 `subd` 子任务按资产串行，保证第一档构建参考缓存后后续档命中复用；不同资产之间以及 `uvbake`/`deform_bend` 仍并行。结果始终按 manifest 顺序、再按 `subd → uvbake → deform_bend` 声明顺序装配，`tools.available` 元数据收集也在装配阶段按同一顺序完成；因此 `--jobs 1` 与 `--jobs 8` 的 JSON 字节一致（耗时只进 stdout，`runtime` 在写出前剥离）。单个子进程的 `--timeout` 语义、失败记录（case `status=partial/failed`、`skipped` 条目、`--strict`）与 remesh 失败时不派发工具子任务的行为保持不变。
- **subd 参考缓存**：每个 `subd` 子任务都传入 `--reference-cache-dir <workdir>/subd-ref-cache`（实际路径为解析后的 workdir 下 `subd-ref-cache/`；quick 使用自己的 `build/downstream-baseline-quick/subd-ref-cache/`，与 full 隔离）。缓存由 `downstream_subd.py` 按参考文件内容 sha256 + `reference_cache_version` + keep_degenerate 变体持久化参考网格与 TriGrid 空间索引；同一资产两档目标共用同一 `reference.obj`，首档未命中时重建并原子写入、后档命中复用，跨 run 也复用（删除缓存目录即可冷启动重建）。缓存文件只留在未跟踪 workdir；tracked JSON 的 `runs.*.subd.argv` 与 `reproduce.tool_invocation.subd` 只记录稳定占位符 `<workdir>/subd-ref-cache`，不写临时绝对路径，因此不同 workdir/临时目录运行仍保持字节可比且可复现。full 的顶层/`parameters` 结构不变，仅调用模板补充缓存参数。
- **子集筛选**：`--only`（资产 id，逗号分隔或可重复）、`--category`（manifest category，逗号分隔或可重复）、`--targets`（如 `2000` / `2000,6000`）可组合，`--assets` 保留为旧别名。未知资产 id、未知 category、或过滤后没有任何选中资产/case 时明确报错并 **exit 2**（不写输出文件）。过滤生效时，JSON 顶层新增 `filter` 字段记录请求条件、加载的 profile、`selected_assets` 与 `selected_cases`；Markdown 增加 `## Profile and selection` 段。未过滤的 full 运行不添加该字段，保持与既有 tracked 基线相同的结构/字节口径。
- **quick profile**：`--profile quick` 是确定性快速冒烟，固定精选 6 个资产（覆盖全部 4 个 category：`brass_vase_03`、`Drill_01`（hard-surface），`bench_vice_01`（multi-mesh），`carved_wooden_elephant`、`bronze_shark_statue`（organic），`fern_02`（open-shell）），按 manifest 目标展开为 8 个 case（均含 `2000` 档，`bronze_shark_statue`/`fern_02` 另含 `6000` 档），并把 `downstream_subd.py --samples 1024` 传给 subd（full 不传 `--samples`，沿用 subd 默认）。输出在 JSON 顶层与 `parameters` 中明确写 `profile: "quick"`，`parameters.subd.samples=1024`，`limitations`/Markdown 标明“不是全量基线通过条件”。quick 默认 workdir 为 `build/downstream-baseline-quick/`，默认输出为其中的 `baseline_quick.json` / `baseline_quick.md`；**默认不覆盖 tracked 全量基线路径**，若显式把 `--out-json`/`--out-md` 指向 `tools/metrics/baselines/polyhaven_real_baseline.{json,md}` 会拒绝并 exit 2。quick 仍可与 `--only`/`--category`/`--targets` 叠加（在当前 profile 选中的资产内再过滤），同样可用 `--subd-samples` 覆盖采样上限。
- **`--check` 与 quick**：`--check` 对 quick 基线照常校验结构/schema/资产 sha256/行方向等，但会输出 `profile=quick`、`full_baseline=False` 与 `[pass] profile: quick smoke profile ... not a full baseline pass condition`；它不构成全量基线通过证据。`--check --recompute` 会按基线里记录的 `parameters.subd.samples` 重算并比对。缺省/无 `profile` 字段的既有 tracked 基线按 full 处理，原有检查项与结果不变。
- **耗时分项**：生成结束打印 `[baseline] elapsed: total=<墙钟> cli=<CLI 累计> subd=<subd 累计> uvbake=<uvbake 累计> deform=<deform 累计> rigged=<rigged 累计>`。`total` 是实际墙钟（`timing["wall"]`），各工具为所有子进程耗时之和（累计值可大于墙钟，因为工具级并行）。这些时间不进入 tracked JSON：`_strip_runtime` 递归删除 `cases[].runs.*.elapsed_s`、rigged 及任意层级的 `elapsed*`/`runtime`/耗时键，`serialize_baseline` 再对副本兜底剥离；`--jobs` 仅用于 stdout 进度日志。`--check` 新增 `no_timing_fields` 检查（递归发现任何耗时字段即 fail）；测试使用非固定/变化的 elapsed 与 `--jobs 1/4` 断言剥离后序列化字节一致。
- **本机实测与验证（2026-12-15，`--jobs 8`，真实 CLI/资产）**：默认 full 全量重跑（冷缓存）墙钟 104.2 s（累计 CLI 30.8 s、subd 306.8 s、uvbake 28.4 s、deform 12.2 s、rigged 1.1 s；19 资产 / 30 case / 90 run 全 ok、0 skipped、rigged ok，30 个 subd 信封 unresolved 合计 0）；剥离 `elapsed_s` 后的全量重生成墙钟 103.9 s，指标/哈希/结构与剥离前逐项一致（JSON 仅移除 90 个 `elapsed_s`，MD 字节不变，无 `runtime`/`elapsed_s`）。`--profile quick`（冷缓存）墙钟 15.8 s（累计 CLI 6.1 s、subd 30.9 s、uvbake 6.5 s、deform 3.0 s、rigged 1.1 s；6 资产 / 8 case / 24 run 全 ok，缓存目录 7 个文件=6 个参考资产+bench_vice_01 的 keepdeg 变体，quick `--check` ok=True pass=23 fail=0 skip=0 cases=8 assets=6 profile=quick full_baseline=False）。测试：`test_downstream_baseline.py` **33 tests OK**、`test_downstream_subd.py` **24 tests OK**；全量 `--check`：**ok=True pass=49 fail=0 skip=0 cases=30 assets=19 profile=full full_baseline=True**；`check_boundaries.py` 226 files / 0 violation，`check_docs.py` 0 failure / 0 skip。

限制与不可适用项（同样记录在基线 JSON/MD）：
- 参考 OBJ 是 GLB 的世界空间三角几何提取（POSITION+索引+节点变换），不含 UV/法线/材质；subd 偏差是几何参考对比。
- subd 使用 `--non-quad-policy skip`：若 CLI 输出出现非四边面会被跳过并记录 warning，不伪造四边面。
- 静态资产没有 skin：`deform_bend` 使用确定性合成权重，只测下游变形响应，不作为绑定质量结论；真实绑定证据仅来自 rigged 夹具链路。
- uvbake 是固定分辨率烘焙/UV 诊断代理，不是高模贴图烘焙；指标只带方向，不设 QF 目标、不接入 gate。
- `--check` 纯离线：缺失资产文件/网络依赖跳过并报告；`--recompute` 需要本地 CLI 与资产，默认只重跑最小资产以控制耗时。
