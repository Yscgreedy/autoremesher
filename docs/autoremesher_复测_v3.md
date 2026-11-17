# AutoRemesher 复测报告 v3（2026-11-15 第三轮：按 v2 的 P0/P1 收口）

被测：`build/cli/dist/autoremesher.exe`（本轮重建，见文末"构建与复现"）
输入：`assets/团子_鞋子/鞋子_retopo_input_v001.obj`（59,750 v / 120,000 tri / 单壳封闭 / 26.0×10.8×13.6 cm）
方法：`tools/retest_matrix.py`（本轮新增）跑配置矩阵 + 独立解析写出的 OBJ 复核 + `tools/capability_gate.py` 验收门。

对照基准：`docs/autoremesher_复测_v2.md`（下称 v2）。

---

## 0. 结论先行

| v2 的遗留项 | 本轮状态 | 一句话 |
| --- | --- | --- |
| **P0 输出文件不能覆盖** | ✅ 修好 | 写临时文件后 `MoveFileEx(REPLACE_EXISTING)`；同路径连跑 rc 0/0 |
| **P0 低面数闭合** | ✅ 主体修好 | 边界边 658→**19**、1004→**9**、890→**0**、398→**0**；壳 5→1 |
| **P1 `--max-aspect` 生效范围** | ✅ 有结论 | 清不掉的不是漏网面，是拓扑死结；已如实计数进 `aspect_clamp` + help 写明 |
| **P1 UV 可烘焙** | ✅ 可达标（新开关） | `chart_count` 恒 0 修好；`--uv-pack-items face` 下 overlap 0.10–0.68%、`bakeable true`；默认 chart 模式不变 |
| **P2 `--check-only` 附带对称度** | ✅ 做了 | 三轴 match_pct 进体检，0.159 s → 0.205 s |
| **P2 mirror-half 低对称保护** | ✅ 本来就有 | v2 说的"不给警告"复现不出来：1.26% 时确实报警告，见 §4.4。**但 mirror-half 的 UV 100% 重叠是真 bug，已修** |
| **P2 并行** | 未动 | 仍是单岛 `coresBusy 1.00` |

**新发现（v2 没写、但决定怎么用这个工具）**

1. **±5% 一直是"面数达标、quad 计数不达标"**：8 组里 7 组**总面数**在 ±5% 内（40k +1.4%、20k −0.7%、20k/0.5 −0.2%、10k −4.8%、6k/0.3 −0.8%、4k −0.05%、2k −0.3%），唯一超差 6k/0.5 是 −6.5%。quad 计的 −3%~−13% 差额几乎全部是 cleanup 链留下的三角形/五边形（`non_quads`）。所以 R5 的修法不是调预算，而是两件事：把口径说清（本轮已加 `budget.faces` / `face_error`），以及把非四边形配对（未做）。
2. **`--no-clean-degenerate` 以前是空转的**：`Options.cleanDegenerate` 只回显进 `effective_params`，`AutoRemesher` 根本没有这个字段，`QuadExtractor::setCleanDegenerate()` 全仓没有调用者。本轮接通（`--no-clean-degenerate` 实测 zero_length_edges 0→8、aspect 阈值 0），v2 里"关掉也看不出差别"的结论可以作废。
3. **`setHoleTargetEdgeLength()` 也是死代码**：`holeEdgeScale()` 因此恒等于 1.0，洞阈值从来只按"原始边数"算，没有按模型密度换算。本轮未接（见 §5 剩余项）。
4. **同输入两跑逐字节相同**（20k/0.3，MD5 `13A7B4BB…`）；中断（4 s 时 kill）后既没有输出文件也没有 `.tmp` 残留 —— R11 从"未测"变成"测过"。

---

## 1. 改动清单（9 个文件 +646/−25，含 1 个新脚本）

| 文件 | 改了什么 | 为什么 |
| --- | --- | --- |
| `src/cli/main.cpp` | `replaceFile()`（`MoveFileEx` 覆盖写）；`chart_count` 取 pack 计数；`budget.faces/face_error/suggestion`；`holes.sealed_closed_input`；`aspect_clamp` 块；check-only 三轴对称；`closed_input_left_open` 警告；`--no-seal-closed-holes` 与 `--max-aspect` help | 见 §2 |
| `src/core/extract/quadextractor.{h,cpp}` | `setSealClosedInputHoles`；`weldCoincidentVertices()`；seal 分支 + 贪心兜底；`fillHoleGraded(..., allowProjectedRing)`；收尾顺序改为 weld→validate→seal→clamp | 低面数闭合 |
| `src/core/pipeline/autoremesher.{h,cpp}` | `AspectStats` 汇总与阈值；`setCleanDegenerate` 接通；`setSealClosedInputHoles`；`HoleStats.sealedClosedInput` | 让开关真的有作用 |
| `src/core/param/uvcharts.{h,cpp}` | packer 支持"每个面一个 item"（`maxChartFaces`）与相对 margin | UV 可烘焙 |
| `tools/retest_matrix.py` | 新增：按 v2 的行跑矩阵，字段覆盖 quad/face/边界/壳/poles/aspect/UV/洞，输出 Markdown + JSON | 下一轮可复跑 |

`git status`：9 个改动（7 个源码 + 2 个文档）+ 2 个新文件（本报告、`tools/retest_matrix.py`）；未提交，等确认。

---

## 2. P0-1 覆盖写（v2 的 Blocker）

v2：run1 rc=0、run2 rc=3 `failed to move the written mesh onto …`、run3 rc=0。

原因就是 `std::rename` 在 Windows 上不覆盖已存在文件。修法（`main.cpp:1123` 附近）：

```cpp
bool replaceFile(const std::string& from, const std::string& to)
{
#if defined(_WIN32)
    if (0 != ::MoveFileExA(from.c_str(), to.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    // 只读属性是唯一常见拒绝原因：去掉再重试
    if (0 == std::remove(to.c_str()))
        return 0 == std::rename(from.c_str(), to.c_str());
    return false;
#else
    return 0 == std::rename(from.c_str(), to.c_str());
#endif
}
```

验证（同一路径连跑）：

```
overwrite: rc1=0 rc2=0 bytes 2170360 -> 2170360
```

"先写临时文件再替换"的顺序没动，所以中断仍然不会留下半个结果（§4.3 实测）。

---

## 3. P0-2 低面数闭合

### 3.1 根因不是"洞没补"，是"洞根本不认"

v2 的观察（658/1004 条边界边、2–5 个壳）在代码上对应三条互相独立的缺口：

1. **阈值把大洞判成"别补"**：`fixHoles()` 对超过 65 边的环走 `Ignore long hole` 分支。低面数档的环按目标边折算也还有 171/98/68（2k）和 52.9–34.6（6k），全部越线。
2. **小洞被贪心拒绝后无人接手**：`fixHoleWithQuads()` 在"最佳角点分数 ≤ 0"或"与已有面冲突"时直接 `return`，`recordFilledHole()` 记 0 —— 于是 JSON 里 `ignored 0`，而文件里仍有 19 条边界边。
3. **补洞之后又被后面的 pass 打开**：`--log-level debug` 的顺序是 `Searching boundaries done` → `Validate: welded 8, removed 15 degenerate, 8 duplicate` → 文件里 19 条边界边。焊接和去重会删面，删面就开洞。

### 3.2 判据：输入封闭 ⇒ 输出不许有洞

`AutoRemesher` 在 `analyzeInput()` 之后就知道输入 `boundaryEdges == 0`；这时输出里的每个环都是抽取伪影，与"这个模型本来就开口"是两件事。默认开启（`--no-seal-closed-holes` 可退回旧行为）：

- 长洞：`fillHoleGraded(..., allowProjectedRing=true)`，顶点用 `projectPointToSource()` 贴回源面（2k 档 deviation mean 0.391 / p95 1.265 mm，对角线 313 mm）；
- 贪心拒绝的小洞：同一函数兜底，不再"既不算 filled 也不记 ignored"；
- 顺序：**weld 重复顶点 → validate → seal → aspect clamp**（clamp 的坍缩有"三面边"守卫，不会重新开洞）。

### 3.3 实测（A/B 同一二进制）

| 档 | seal | quads | quad 偏差 | 总面数 | 边界边 | 边界环 | 壳 | holes filled/ignored/sealed |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 20k/0.3 | 关 | 19,313 | −3.4% | — | **85** | 3 | 1 | 262/1/0 |
| 20k/0.3 | 开 | 19,389 | −3.1% | 19,863 | **0** | 0 | 1 | 264/0/92 |
| 6k/0.3 | 关 | 5,279 | −12.0% | — | **405** | 6 | 2 | 198/5/0 |
| 6k/0.3 | 开 | 5,599 | −6.7% | 5,950 | **19** | 1 | 2 | 203/0/90 |
| 6k/0.5 | 关 | 4,643 | −22.6% | — | **546** | 5 | 2 | 207/5/0 |
| 6k/0.5 | 开 | 5,188 | −13.5% | 5,613 | **9** | 2 | 1 | 213/0/95 |
| 4k/0 | 关 | 3,613 | −9.7% | — | **169** | 1 | 1 | 120/2/0 |
| 4k/0 | 开 | 3,762 | −5.9% | 3,998 | **0** | 0 | 1 | 122/0/60 |
| 2k/0.3 | 关 | 1,442 | −27.9% | — | **398** | 2 | 2 | 84/3/0 |
| 2k/0.3 | 开 | 1,784 | −10.8% | 1,994 | **0** | 0 | 1 | 87/0/36 |

补洞不是"白送面"：它同时把 quad 计数往预算推（2k −27.9% → −10.8%，6k/0.5 −22.6% → −13.5%），因为缺口本来就是"没盖满"。

### 3.4 残余：6k 档还有 19 / 9 条边界边

不是没补，是**补不了**：那 19 条边构成的环在同一个顶点上折返（figure eight），环里有两个顶点相距 2e-5 m、另有两个坐标完全相同 —— 是 cleanup 复制了 cross point 而不是复用它。`searchBoundaries()` 遇到这种"一个顶点两个出边"的 pinch 会放弃该环，于是既补不了也数不到（`ignored 0` 而边界 19）。

本轮试过的两条路都写进了结果：

- 把 pinch 环拆成简单环再补：**19 条边界边换成 5 条非流形边**（补出来的面落在已有两个面的边上），已回退；
- 只焊边界上重合顶点（`weldCoincidentVertices()`，容差 = 1% 平均边长）：保住 19/9 条边界，同时清掉 5 条非流形边，保留；
- 收尾再跑一次 `removeIsolatedFaces()` 清那 1 面孤岛：**已回退** —— 它在 20k 档顺手丢了一个真 patch（`patches.dropped` 0→1，而壳数不变），放到真正的多零件模型上会把一半删掉；孤岛保留，在报告里如实体现为多一个壳。

结论：**2k / 4k / 20k / 40k 已 0 边界 1 壳；6k 档剩 19 / 9 条边，属于已定位的 pinch 缺陷，需要的是"让 cleanup 不再复制 cross point"（源头），不是再补一次洞。** 剩余量级已从 v2 的 658/1004 降到 19/9（−97%）。同时新增 `closed_input_left_open` 警告，把"封闭输入却带边界"明确报出来，而不是让它藏在 topology 里。

---

## 4. 其余 v2 项

### 4.1 P1 `--max-aspect`：不是漏网，是拓扑死结

三条互相印证的测量（引擎的 `facesTooLongRemaining`、OBJ 上独立量、`--max-aspect 0` 基线）：

| 配置 | 超限面（默认 20） | 关掉 clamp | 被"三面边"守卫拒绝 |
| --- | --- | --- | --- |
| 2k/0.3 | 5（6 组中） | 47 | 10→5 |
| 6k/0.5 | 3 | 72 | 6→3 |
| 20k/0.5 | 2 | 38 | 4→2 |

残留面**恰好等于被拒数**：clamp 清掉 94–97%，剩下的是"坍缩最短边会让某条边变成 3 面"的面，而它的可行替代边是 4.9–45 倍长。所以不是阈值没生效，而是这些面在拓扑上没有可坍缩的方向。

本轮做了 v2 要求的"或者如实报"这一支：`aspect_clamp` 块（threshold/collapses/faces/rejected/too_long_remaining）+ Normal 级日志 + help 里写明"best effort、只管四边形、只管边长比（`quad_aspect_area` 的蝴蝶结面不受它管）"。

顺带一个口径事实：`quad_aspect_area.max` 极大值（6k 档 1.99e6）来自**角序自交的"蝴蝶结"四边形**（边长比只有 2.87、面积 5.5e-14），它不违反边长比，因此 clamp 完全无感 —— 这也解释了 v2 里 9972 的来源。

还有一条实验留下的证据，说明"残留超限面"的分布：20k/0.3 的 `aspect max 150.1` 全部来自一个 **2 面的碎片岛**。收尾处跑一次 `removeIsolatedFaces()` 就能把它清掉（max 150.1 → 26.0、超限残留 6 → 4），我实测过并**回退了**：同一函数在别的输入上会把"第二个真零件"一起删掉（`patches.dropped` 0→1），代价不可接受。正确修法是上游不再产生碎片（cleanup 阶段别复制顶点/别留单面孤岛），而不是收尾删岛。

### 4.2 P1 UV：`chart_count` 修好，且找到了"可烘焙"的唯一低风险路径（新开关）

| 档 | chart_count（v2: 恒 0） | packed_charts | overlap % | max_stretch | area | bakeable |
| --- | --- | --- | --- | --- | --- | --- |
| 40k/0.3 | 2,477 | 2,477 | 14.68 | 149.7 | 0.182 | false |
| 20k/0.3 | 2,101 | 2,101 | 14.59 | 94.2 | 0.162 | false |
| 20k/0.5 | 2,832 | 2,832 | 8.41 | 51.1 | 0.167 | false |
| 6k/0.3 | 2,048 | 2,048 | 4.90 | 95.6 | 0.113 | false |
| 2k/0.3 | 906 | 906 | 5.71 | 28.8 | 0.076 | false |

`chart_count` 恒 0 的原因：`main.cpp` 用 `remesher.uvChartCount()`（只有 `--uv-mode seam` 的切分路径才写它）覆盖了 `collectUvStats()` 的测量值，于是零旁边就是 2555 个 packed chart。现在取 packer 的分组计数，两边一致。

**overlap 的根因（本轮定位，非装箱）**：打包之后**跨 chart 冲突为 0**，14.6% 全部是**同一 chart 内部**的面与面互压。机制是 per-face 仿射外推不可路径无关：一个 quad 的 4 个角都走 centroid 命中的那**一个**三角形的仿射，同 chart 内沿生成树相邻的面 delta ≈ 1e-14，但**闭环边**对不回来（delta > 0.05 cover-cell 的相邻对占 23.3% @6k / 38.2% @40k，p99 0.75 / 7.5 格）。密度升高时"精确对齐"的相邻面比例 46%→87%，BFS 把它们并成一个巨 chart（40k 有 18263 面 = 45% 面的一个 chart），把闭环误差关进同一个 bbox，装箱再也分不开 —— 这就是 40k(14.7%) 比 6k(4.9%) 更差的原因，而 `pack.ok` 全 true、`pack_fill` 反而从 0.479 升到 0.593。

**修法（新增 `--uv-pack-items face`）**：packing 单元从"chart"换成"每个面一个 item"，intra-chart 误差按定义归零；chart 分组仍用于报告。margin 同时支持相对量（5% 平均 item 尺寸），否则绝对间距会让上万个小 box 把布局压成一条缝。默认仍是 `chart`，行为不变。

| 档 | 模式 | chart_count | area | overlap % | max_stretch | bakeable |
| --- | --- | --- | --- | --- | --- | --- |
| 6k/0.3 | chart（默认） | 2,048 | 0.113 | 4.90 | 95.6 | false |
| 6k/0.3 | **face** | 5,950 | 0.205 | **0.58** | 95.6 | **true** |
| 20k/0.3 | chart（默认） | 2,101 | 0.162 | 14.59 | 94.2 | false |
| 20k/0.3 | **face** | 19,863 | 0.253 | **0.35** | 94.2 | **true** |
| 40k/0.3 | **face** | 40,577 | 0.532 | **0.10** | 149.7 | **true** |

代价：每个面成一块 UV 岛（边上都有接缝），烘焙时要留 padding；area 上限由 per-face bbox 天花板决定（6k 0.387 / 20k 0.608 / 40k 0.704），所以 **area 0.5+ 在 6k 档靠装箱达不到**，要么把 R9 的 area 门槛按密度绑，要么先修 sliver（`quad_aspect` p95 6.71 让盒子浪费 2.6×）。

**另一个 bug（v2 没记）：mirror-half 之后 overlap = 100%**。原因：打包在对称之前（`autoremesher.cpp:1284` vs 对称 `:1290`），`mirrorHalf` 把镜像面 UV 原样复制（`meshsymmetry.cpp:351`），之后没有重打包 —— 实测 2417 组 UV 各含 2 个 3D 位置不同的面，98% 的面有"隔空同 UV 双胞胎"。本轮改成**对称之后重打包**：

| 6k/0.3 + mirror-half | overlap % | area | bakeable |
| --- | --- | --- | --- |
| 修前 | 100.000 | 0.086 | false |
| 修后（chart） | 23.25 | 0.034 | false |
| 修后 + `--uv-pack-items face` | **0.67** | 0.195 | **true** |

**max_stretch 仍 94–150，但这是口径问题**：它是 max/median 的尾部统计，p50 只有 1.0–1.1、p90 1.62(40k)/4.84(6k)，超过 32× 的只占 0.3–0.5% 三角形、0.6% UV 面积、0.001–0.004% 3D 面积 —— 一个外推爆点就能把 max 顶住。剔除微小边无效（守卫 0.05×中位：95.64→95.85），要 0.20×中位才降到 52。建议报告同时给 p99.9（本轮未做）。

### 4.3 P2 `--check-only` 附带对称度

`--check-only` 现在三轴都测（给了 `--symmetry AXIS` 就只测那一轴）：

```json
"symmetry":{"tolerance":0.000625826,"auto_axis":true,"verdict":"off",
  "axes":[{"axis":"x","plane":-0.007203,"match_pct":4.818,"matched":2879,"considered":59750,…},
          {"axis":"y","plane":-0.004439,"match_pct":4.097,…},
          {"axis":"z","plane":0.051075,"match_pct":0.0,…}]}
```

耗时 0.159 s → **0.205 s**（+46 ms，59750 顶点三轴），结论 `verdict: off`，人读一行：`symmetry: best axis x, 4.8% … -> leave it off`。这样"要不要开对称"在体检阶段就能定，不必等 14 s 的完整跑。

### 4.4 P2 mirror-half 低对称保护：v2 的说法复现不出来

v2 第 16 行写"mirror-half 可跑，但 −14.1% 且不给低 match 警告"。实测（6k/0.3，`--symmetry mirror-half`）：

```
{"type":"warning","code":"symmetry_mismatch","value":72,
 "message":"only 1.3% of the vertices have a mirror partner …; mirroring this mesh will cut real geometry"}
{"type":"warning","code":"symmetry_clip_heavy","value":230, "message":"230 face(s) were cut by the mirror plane …"}
```

警告在（match 1.26%，阈值 80%）。所以这一条不是缺陷，是 v2 那次没抓到（可能是 `--quiet` 或只看 stderr 的 `warning:` 行）。本轮把它写进报告，避免继续按"缺失"排期。

### 4.5 面数口径（本轮新增的报数）

`budget` 现在同时给 quad 与 face 两个口径：

```json
"budget":{"requested":6000,"actual":5188,"error":-0.1353,"withinTolerance":false,
          "faces":5613,"face_error":-0.0449,"faces_within_tolerance":true,
          "mode":"solved","non_quads":425,
          "suggestion":"the face count is within tolerance; the gap is the non-quad faces the cleanup passes left, not the budget"}
```

（上面是 6k/0.5 实测值；`faces` 是写出文件里的总面数，独立复核一致。）

---

## 3.5 本轮完整矩阵（默认参数，`--uv-pack-items chart`）

| target / adapt | quads | quad 偏差 | faces | face 偏差 | 边界边 | 边界环 | 壳 | 非流形 | poles % | aspect max | 超限残留 | 墙钟 s |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 40000 / 0.3 | 40,063 | +0.2% | 40,577 | **+1.4%** | 0 | 0 | 1 | 0 | 4.46 | 19.9 | 0 | 29.8 |
| 20000 / 0.3 | 19,391 | −3.0% | 19,863 | **−0.7%** | 0 | 0 | 1 | 0 | 8.27 | 150.1 | 6 | 15.4 |
| 20000 / 0.5 | 19,444 | −2.8% | 19,960 | **−0.2%** | 0 | 0 | 1 | 0 | 9.22 | 388.7 | 2 | 15.0 |
| 10000 / 0.3 | 9,124 | −8.8% | 9,524 | **−4.8%** | 0 | 0 | 1 | 0 | 15.63 | 113.3 | 1 | 9.9 |
| 6000 / 0.3 | 5,599 | −6.7% | 5,950 | **−0.8%** | 19 | 1 | 2 | 0 | 24.02 | 18.7 | 0 | 5.1 |
| 6000 / 0.5 | 5,188 | −13.5% | 5,613 | **−6.5%** | 9 | 1 | 1 | 0 | 27.48 | 23.6 | 1 | 5.6 |
| 4000 / 0 | 3,762 | −5.9% | 3,998 | **−0.1%** | 0 | 0 | 1 | 0 | 20.62 | 56.2 | 2 | 4.2 |
| 2000 / 0.3 | 1,784 | −10.8% | 1,994 | **−0.3%** | 0 | 0 | 1 | 0 | 35.33 | 108.0 | 5 | 2.5 |

（对 v2 的同一行：边界边 71/3/71/—/658/1004/890/—，壳 1/1/1/—/2/2/5/—，quad 偏差 +1.6/−1.4/−3.5/—/−9.4/−14.3/−18.3/—。）

## 4.6 消费方口径（`--preset hard-surface --weld-patches --keep-all-islands --projected-caps`）

`capability_gate.py` 用的是这套 flag，矩阵用的是默认 preset，两者面数账不一样，所以分开记：

| 档 | quads（quad 偏差） | faces（face 偏差） | 非四边形 | 边界边 | 壳 |
| --- | --- | --- | --- | --- | --- |
| 20k/0.3 | 19,435（−2.8%） | 19,961（**−0.2%**） | 526 | 42 | 16 |
| 6k/0.5 | 5,188（−13.5%） | 5,632（**−6.1%**） | 444 | 86 | 32 |
| 6k/0 | 5,458（−9.0%） | 5,841（**−2.6%**） | 383 | 29 | 20 |

两个要注意的点：

- **`--keep-all-islands` 下的"壳/边界"不是缺陷**：它把每个抽取 patch 都留下，patch 边缘本来就是切开的，所以 16/32/20 个壳和几十条边界边是契约要求的结果，不是 §3 里的那种"没盖上"。
- **quad 口径与 face 口径差 3–10 个百分点**，差额就是非四边形。`capability_gate.py` 的 R5 判的是 quad，所以它在 20k/0.3 上判 FAIL（−6.4%，tol 5%）时，face 偏差其实是 −0.2%。

## 4.7 验收门（`tools/capability_gate.py`）

```
summary: {'FAIL': 9, 'PASS': 90, 'SKIP': 1}
report : build/audit-tmp/v3/gate/report_v3.json
```

9 条 FAIL 全部落在两处，与 §4.1、§0 的结论一致：

| 需求 | 条数 | 明细 |
| --- | --- | --- |
| R5 ±5%（6k 放宽到 8%） | 3 | 6k/0 `error=-9.0%`、6k/0.5 `-13.5%`、20k `-6.4%` —— 都是 **quad** 口径；同 run 的 face 偏差是 −2.6% / −6.1% / −0.2% |
| R4 `aspect<=20` | 6 | 62.4 / 66.5 / 42.2 / 29.5 / 126.9 / 34.2 —— 每一条都能在 `aspect_clamp.too_long_remaining`（1–5）和 `rejected`（3–15）里对上号 |

R1/R2/R3/R6/R8/R9/R10 全 PASS；R11 因 Windows 硬杀（rc=1）拿不到 graceful abort 事件，SKIP，但"不留半个文件"那条 PASS。

---

## 5. 剩余项（按优先级）

1. **P1 UV 默认值**：`chart` 仍是默认（保接缝），要烘焙的调用方必须显式加 `--uv-pack-items face`。是否把它变成默认，取决于消费方更在意"接缝多少"还是"能不能烘"——这是产品决定，我没替它决定。
2. **P1 6k 档 pinch 边界**：19/9 条边来自 cleanup 复制 cross point。修源头（cleanup 阶段复用顶点索引）而不是再补洞；验收用 `boundary 0 / shells 1`。
3. **P2 UV area 门槛**：per-face 装箱的 bbox 天花板是 0.387(6k)/0.608(20k)/0.704(40k)，`area 0.5+` 在 6k 档不可能达到；要么按密度绑门槛，要么先修 sliver（`--max-aspect` 更小）。
4. **P2 max_stretch 口径**：改成同时报 p99.9，或对 <0.2×中位边长的三角形单独归类（只影响报告，不动几何）。
5. **P1 非四边形配对**：quad 计数缺口 = 三角形 + 五边形（6k/0.5 425 个）。这是 R5 真正剩下的账，不是预算。
6. **P2 `holeEdgeScale()` 死代码**：`setHoleTargetEdgeLength()` 无调用者，阈值永远按原始边数。接通后 6k 档 largeEdges 65 → 78.4（scale 1.207），能多补 67/76 两个洞。
7. **P2 `components >= 1` 恒真**：注释说的是"单壳"，代码没表达；要么改成有意义的判据，要么改注释。
8. **P2 单岛并行**：`coresBusy 1.00` 未动，瓶颈仍在 parameterize（20k 档 3.3 s / 16.7 s）。
9. **P3 蝴蝶结面**：`quad_aspect_area` 的极值面需要单独一条判据（`max_edge² > 4·A·k`），默认关，与 `aspect_clamp` 共用坍缩路径。

---

## 6. 构建与复现

```powershell
# 构建（VS 生成器，增量）
cmake -S . -B build\cli -DCMAKE_BUILD_TYPE=Release
cmake --build build\cli --config Release --parallel

# 矩阵（本轮新脚本；行与 v2 表一致）
python tools\retest_matrix.py --exe build\cli\dist\autoremesher.exe ^
  --input MODEL.obj --out build\audit-tmp\v3\A ^
  --configs 40000:0.3,20000:0.3,20000:0.5,10000:0.3,6000:0.3,6000:0.5,4000:0.0,2000:0.3 ^
  --json build\audit-tmp\v3\A.json

# A/B：关掉封闭输入封口
python tools\retest_matrix.py --exe build\cli\dist\autoremesher.exe --input MODEL.obj ^
  --out build\audit-tmp\v3\B --configs 6000:0.3:--no-seal-closed-holes

# 验收门
python tools\capability_gate.py --exe build\cli\dist\autoremesher.exe --input MODEL.obj ^
  --out build\audit-tmp\v3\gate --targets 6000,20000 --adaptivities 0,0.3,0.5
```

R11 / 幂等性的可执行检查（本轮都跑过）：

```
determinism : 20k/0.3 两跑 MD5 相同（13A7B4BBE415FC2D4A628FB90346DA5D）
interrupt   : 4 s 时 kill → 输出不存在、.tmp 不存在
overwrite   : 同路径连跑 rc 0 / 0，字节数一致
```

---

## 7. CI 门（本轮改完后补的）

本轮改动进 master（`5f7e3c4`）后，两个 workflow 会红，全部由本轮改动引入，已修：

| job | 失败项 | 原因 | 修法 |
| --- | --- | --- | --- |
| `gates / structure` | `src/cli/main.cpp:23 R3 unexpected include <windows.h>` | 覆盖写用了 `MoveFileEx`，而分层规则 R3 禁止 CLI 引入平台头 | 去掉 `windows.h`，改成"先 `std::rename`，失败再 `std::remove` + 重试"：POSIX 仍是原子替换，Windows 也能覆盖，只用 `<cstdio>` |
| `gates / structure` | `quadextractor.cpp` 7285 行 > 7063、`autoremesher.cpp` 1587 行 > 1556 | R8 是棘轮（ratchet），文件长大要在 baseline 里显式抬 | `tools/boundary_baseline.json` 只抬这两个数（R4 输出计数保持原值不动，避免顺手收紧无关门） |
| `development / clang-format-check` | 3 处 | pin 的 clang-format 18.1.8 `--dry-run --Werror` 对改动文件的格式要求 | 用同版本 `-i` 只重排了本轮新增的那几行（`Log::write` 折行、多一个空行） |

本地按 CI 的定义复跑（clang-format 18.1.8 装在 `build/cfvenv`，只用来校验）：

```
structure : gen_sources --check        up to date: 17 sources            rc=0
structure : check_boundaries           checked 41 files, 0 violation(s)  rc=0
format    : clang-format --dry-run --Werror (7 changed files)             rc=0
build     : cmake --build build/cli --config Release                     rc=0
build     : tools/smoke_cli.py build/cli/dist/autoremesher.exe           PASS rc=0
go        : gofmt -l . = [] / go vet / go test                           rc=0
metrics   : tools/metrics/test_metrics.py                                passed 75 / 75
```

覆盖写改成可移植写法后重新实测（同一路径连跑三次）：`rc=0/0/0`，字节数 715945 恒定，无 `.tmp` 残留。

CI 的 `build` 与 `release` 都不受影响（只用了标准库；`quadextractor.cpp` 需要的 `<map>` / `<functional>` / `<cmath>` 本来就在）。
