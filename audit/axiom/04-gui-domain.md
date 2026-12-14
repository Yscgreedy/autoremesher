# 04 · GUI 域：跨进程契约的独立性与变更成本

> 状态：2026-11 快照 / 对应工作树（`b069ba2` + 未提交改动） / 历史记录

> 审计对象：`gui/`（Go 服务 + 嵌入式前端）+ 它与 CLI 之间的跨进程契约。
> **基线 = 工作树**（HEAD `b069ba2` + 21 个已修改文件 + 1 个未跟踪文件，748 插入 / 48 删除）。
> 关键事实：`git status` 里 **`gui/` 零改动**，所以 GUI 源码的结论对 HEAD 与工作树同时成立；
> 但 GUI 测试读取的契约 `docs/cli-contract.json` 在工作树里 **+18 行**（新增两个 flag），
> 所以"GUI 与 CLI 是否一致"的结论只对工作树成立。
> 本报告只读，未改动任何文件（除本文件）。写盘时间见文件 mtime。

---

## 0. 一页结论

1. **GUI 是第二个独立设计分解**：它有自己的 12 条 FR / 12 个 DP（§2），且 **`src/` 对 `gui` 零引用**
   （`grep -i gui src/` 命中 0），依赖严格单向 ⇒ 存在"core 块在前、GUI 块在后"的分块顺序。
2. **它 12 条 FR 里有 8 条的正确性落在进程边界外的契约产物上**（DP-G11）。这就是它不能进主矩阵、而应单列一节的原因（§8）。
3. **knobs 表确实只有一张**（`params.go:59-79`，16 行 = 15 个带 flag 的 knob + 1 个 body-only 的 `inputId`），
   `DefaultParams`/`DecodeParams`/`Validate`/`Args` 全部表驱动、无 per-knob 代码（§4.1）。
4. **但"剩下的两份手写定义"这个说法不成立**（ARCHITECTURE §7）：`docs/cli-contract.json` 是**生成物**，
   真正没被任何测试看守的第二份手写副本是 `app.js:210-213` 的 `PRESETS`（5 旋钮 × 2 preset，复制 `cli_args.cpp:115-121`）（§4.2）。
5. **"双向看守"只在"存在"这一维成立**：页面↔表双向；默认值/控件类型/区间单向（表→页面）；
   契约侧天然单向（GUI ⊆ CLI）。契约 JSON 里的 `range` 字段 **Go 测试从不读**（`params_test.go:17-20` 只解析 Kind/DefaultValue）（§4.3）。
6. **"负例已验证"仓内不可复跑**：`P1-STATUS.md:541-551` 是两次手工变异记录，两个测试的断言内联在函数体里，
   没有可注入坏表的 helper（§4.4）。
7. **新增一个 CLI 参数**：CLI 侧最少 **3 个手写文件**（`cli_internal.h` / `cli_spec.cpp` / `cli_args.cpp`），
   带区间的 Double 再加 2–3 处（`gen_cli_spec.py` 的 metavar 表、`main.cpp` 落地、`cli_report.cpp` 复述）；要让 GUI 也能用再加 **2 个文件**
   （`params.go` / `index.html`）。**不加不会红**（§5）。
8. **反例已存在**：工作树新增 `--assume-yield` 与 `--candidate-budget-gate`，`params.go` 一处未改，
   `go test ./... -race` 全绿 ⇒ P1-7 的"表驱动"只覆盖 GUI→CLI 一个方向（§5.3）。
9. **取消勾选缺陷已修且被钉住**（`offFlag`，`params_test.go:216-236`），实测 exe 加 `--legacy-target-quads`
   让 `start.exactTargetQuads` 变 `false`；但"CLI 默认 true 的 bool 必须带 offFlag"这条**类规则没有门**（§6）。
10. **跨进程接口是 5 个，不是 1 个**：argv / stdout JSON-lines / 产物文件（`.tmp`+rename）/ 退出码 / `--version` 探测。
    §0.1 的图只画了 2 个（§3）。
11. **最贵的未看守点**：真实 CLI 发 **7 种事件**，Parser 只认 5 种；`input` 与 `warning` 被降级成 raw 日志行
    （`stream.go:156-159`），`app.js` 没有这两个分支（`app.js:409-455`）——一次普通运行就会触发（§3.2）。
12. **GUI 不在任何登记门里**：`tools/gates/manifest.json` 16 个 id 无 go 项；`gates.yml:63-77` 的
    gofmt/vet/test 是裸 step，删掉它们 `run.py --check-coverage` 不会红（§7）。
13. **建议**：GUI **单列一节**（process domain），不并入主 10×11 矩阵；主矩阵的 DP9/DP10 加一行脚注即可（§8）。

---

## 1. 取证范围与实跑记录

| 项 | 结论 | 命令/证据 |
|---|---|---|
| Go 工具链 | **可用**：`go version go1.27.0 windows/amd64` | `go version` |
| 模块 | `module autoremesher-gui`，`go 1.27`，**零 require**（纯 stdlib + `embed`） | `gui/go.mod` |
| 静态检查 | `go vet ./...` clean | 实跑 |
| 单测（-race） | **全绿**：`internal/job 19.446s`、`internal/server 12.134s` | `go test ./... -race -count=1` |
| 代码量 | `gui/**/*.go` 4173 行（生产 2560 / 测试 1613）；`web/` 1623 行（app.js 672、index.html 153、viewer.js 403、style.css 395） | ReadAllLines 计数 |
| 已构建 exe | **含 batch-1 特性**：`effective_params` 出现 `assumeYield`/`candidateBudgetGate`（46 键），`budgetSolve` 出现 `extracted/uvArea/qexYield/postGain/holesFacesAdded/mirrorFacesAdded` | 用 `%TEMP%\ar_gui_probe\cube.obj`（8 v / 6 面）实跑 `build/cli/dist/autoremesher.exe --json --quiet` |
| exe 版本 | `start.version = "1.2.0"`，但 `docs/cli-protocol.md:126-149` 把这些 flag 记为 1.3；版本常量是否该 bump 属 CLI 域，登记给 lead | 同上 |
| 工作树 diff | `gui/` **0 文件**；`docs/cli-contract.json` +18 | `git diff --stat` |
| HEAD 消费 | `f2caa27..HEAD` 共 **21 个提交** | `git log --oneline \| Measure-Object -Line` |

**P1-7 的改动量（更正任务书给的"394 行"）**：`params.go` 三次提交合计 **+190 / −218 = 408 行被触及**
（`ca63f6b` +172/−215、`77700a6` +4/−0、`45b140d` +14/−3）；`params_test.go` 合计 **+284/−48 = 332**。
"394" 无法由任何自然子集精确复现（最接近：只算前两次 = 391），改写 ARCHITECTURE 时建议用 408/332。

---

## 2. GUI 自己的 FR / DP（工作树）

### 2.1 这层只有三件事

1. 把浏览器的一次点击翻成一条 CLI 命令行（参数编码 + 进程启动）；
2. 把 CLI 的 stdout 翻成浏览器事件流（解析 + 节流 + SSE + 回放）；
3. 在两者之间存一点点状态（单飞锁、当前作业、结果文件、留存上限）。

它不拥有任何算法语义：几何/质量全部在 `src/core`，GUI 只搬运契约。因此本层的设计缺陷几乎全是
"同一份契约被复刻了几遍"，而不是"算法职责放错层"——这一点在 v1 审计（`audit/findings-gui.md:36-41`）
成立，现在仍成立。

### 2.2 FR（本层必须做什么）

| ID | 功能需求 | 载体（工作树行号） |
|---|---|---|
| FR-G1 | 收进模型、落私有工作区、给出体量摘要 | `handlers.go:47-81`；`workspace.go:55-79,143-167` |
| FR-G2 | 把 knob 编码成 argv，并在服务端拒掉非法值 | `params.go:158-179,195-227,235-258`；`manager.go:534-566` |
| FR-G3 | 定位 CLI 并报可用性/版本 | `discover.go:41-125`；`handlers.go:25-45` |
| FR-G4 | 启动一次作业，同一时刻只允许一个 | `manager.go:534-566`（`ErrBusy` 542-550）；`handlers.go:83-118` |
| FR-G5 | 取消 = 杀进程树，且"接受与否"要如实回 HTTP | `manager.go:296-329`；`handlers.go:154-162` |
| FR-G6 | JSON-lines → 归一事件（进度节流 25/s、未知行降级） | `stream.go:101-168` |
| FR-G7 | 推给浏览器、支持重连回放、终帧恰好一次 | `manager.go:156-189`；`sse.go:13-110` |
| FR-G8 | 取回产物（下载 + 预览） | `handlers.go:164-195`；`viewer.js`（403 行，本次未逐行审） |
| FR-G9 | 留存上限、驱逐、删文件（含 CLI 的 `.tmp` 边车） | `manager.go:447-516,580-598`；`workspace.go:89-114` |
| FR-G10 | 只在本机、以会话 token 为域交付 API 与静态资源 | `main.go:145-155`；`server.go:73-106,117-139` |
| FR-G11 | 面板口径与服务端一致（默认/区间/控件类型） | `params.go:59-79`；`index.html:33-107`；`app.js:116-205` |
| FR-G12 | 把 preset 语义（organic / hard-surface）呈现给用户 | `app.js:210-234`；`cli_args.cpp:115-121`（复制源） |

### 2.3 DP（用什么载体实现）

| ID | 设计参数 | 载体 |
|---|---|---|
| DP-G1 | 工作区（临时目录 + 上传表 + 输出/边车路径 + OBJ 计数） | `workspace.go:27-167` |
| DP-G2 | `knobs` 表 + 解码 + 校验 + argv 编码 | `params.go:40-79,114-258` |
| DP-G3 | CLI 发现 + `--version` 探测（3 s） | `discover.go:41-125` |
| DP-G4 | 作业状态机 + 订阅通道所有权 + 超时预算 | `manager.go:15-360,534-749` |
| DP-G5 | 事件结构 + 解析器 + 节流器 | `stream.go:12-168` |
| DP-G6 | HTTP 面（路由 / token guard / 5 个 handler / SSE） | `server.go:46-139`、`handlers.go`、`sse.go` |
| DP-G7 | 前端表单面（`data-*` 行 + clamp/snap + 终态 UI） | `index.html:33-107`、`app.js:116-240,403-474` |
| DP-G8 | WebGL 预览 | `viewer.js` |
| DP-G9 | 进程级 7 个 flag（`--cli --no-open --port --addr --version --max-jobs --job-timeout`） | `main.go:26-34,51-67` |
| DP-G10 | 内嵌资产树 + `/s/<token>/` 静态服务 | `assets.go`、`server.go:117-139` |
| DP-G11 | **外部契约面**（CLI flag 语法/极性、事件 schema、preset 表、写入协议、`--version` 格式） | `cli_spec.cpp`、`cli_args.cpp`、`cli_report.cpp`、`cli_mesh_io.cpp:522-535,555,723,996`、`docs/cli-protocol.md` |
| DP-G12 | 目录包含策略（**零生产调用者**） | `paths.go:34-82`（只在 `paths_test.go` 被调） |

> DP-G12 与 v1 的结论一致（`findings-gui.md` 把它记为"D8 扇出 0"）：一个没有任何 FR 的 DP，
> 只被自己的测试覆盖。它是公理一意义上的过度抽象，但代价为零（不进任何路径），登记即可。

### 2.4 层内矩阵（12 FR × 12 DP，X = 41，密度 28.5%）

| FR \ DP | G1 ws | G2 params | G3 disc | G4 mgr | G5 stream | G6 http | G7 web | G8 gl | G9 flag | G10 embed | G11 契约 | G12 paths |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| FR-G1 上传 | X | X | 0 | 0 | 0 | X | 0 | 0 | 0 | 0 | 0 | 0 |
| FR-G2 argv | 0 | **X** | 0 | 0 | 0 | 0 | X | 0 | 0 | 0 | **X** | 0 |
| FR-G3 发现 | 0 | 0 | **X** | 0 | 0 | X | 0 | 0 | X | 0 | **X** | 0 |
| FR-G4 单飞启动 | X | X | X | **X** | 0 | X | 0 | 0 | 0 | 0 | 0 | 0 |
| FR-G5 取消 | 0 | 0 | 0 | **X** | 0 | X | 0 | 0 | 0 | 0 | X | 0 |
| FR-G6 解析 | 0 | 0 | 0 | 0 | **X** | 0 | 0 | 0 | 0 | 0 | **X** | 0 |
| FR-G7 SSE | 0 | 0 | 0 | X | X | **X** | 0 | 0 | 0 | 0 | 0 | 0 |
| FR-G8 产物/预览 | X | 0 | 0 | X | 0 | X | 0 | **X** | 0 | 0 | **X** | 0 |
| FR-G9 留存 | X | 0 | 0 | X | 0 | 0 | 0 | 0 | 0 | 0 | **X** | 0 |
| FR-G10 token | 0 | 0 | 0 | 0 | 0 | **X** | X | 0 | X | X | 0 | 0 |
| FR-G11 面板口径 | 0 | **X** | 0 | 0 | 0 | 0 | X | 0 | 0 | 0 | **X** | 0 |
| FR-G12 preset | 0 | X | 0 | 0 | 0 | 0 | X | 0 | 0 | 0 | **X** | 0 |

列和：**DP-G6 = 7、DP-G11 = 8**、DP-G2 5、DP-G4 5、DP-G1 4、DP-G7 4、DP-G3 2、DP-G5 2、DP-G9 2、DP-G8 1、DP-G10 1、**DP-G12 = 0**。

读法：
- 7 与 8 是同一个病灶的两半：HTTP 面单点承载 7 条 FR（v1 说这是"扇出失衡"），
  而**DP-G11 的 8 全在进程边界上**——GUI 有 8 条 FR 的正确性由它管不到的 C++ 决定。
- DP-G12 = 0 是唯一的过度抽象；DP-G8/G10 各 1 是正常的内聚。
- 与 v1 的 15×15 / X=53 / 23.6% 相比，这里的 41 不是"解耦了"，差别来自口径：
  v1 的 D6(proc) 并入 DP-G4（`killTree` 是状态机的执行臂）、D12(CLI 契约)+D13(preset) 合成 DP-G11、
  viewer 从 D9 拆出成 DP-G8、D14(fakecli)/D15(build) 视为测试基础设施不计入、D2 的 `paramsWire` 已删。
  换口径前后都指向同一个结论：**扇出集中在 HTTP 面与契约面**。

### 2.5 独立性判定

| 判据 | 结论 | 证据 |
|---|---|---|
| 反向依赖 | **没有**：`src/` 下 grep `gui` 命中 0；`check_boundaries.py` 只覆盖 `src/core` | grep；`tools/check_boundaries.py` 层序常量 |
| 编译期耦合 | 无：两进程、两语言，无共享头/无 cgo | `gui/go.mod` 零 require；`release.yml:10` "stdlib only, no cgo" |
| 运行期耦合 | 5 个接口（§3），全部单向：GUI→CLI 只经 argv 与文件；CLI→GUI 只经 stdout/exit code | §3 |
| 依赖方向 | GUI 的 FR 依赖 DP-G11，DP-G11 依赖 core 的 DP1/DP9/DP10；**反向 0 条** | §3 表 |
| 分块可三角化 | **是**：把 core 当块 A、GUI 当块 B，则 B→A 有边、A→B 无边 ⇒ 存在 A→B 的块序 | 由上一行直接得 |

推论（回答第 5 问的伏笔）：把 GUI 的 12 条 FR 加进主 10×11 矩阵，只会得到"一列几乎全 0、DP10 一列几乎全 X"，
密度从 21.8% 掉到噪声区，而信息量不增——因为 GUI 的 FR 与 core 的 FR **共享** DP9/DP10 这一个接口面，
不是共享实现。

---

## 3. 跨进程接口：5 个，而不是 1 个

| # | 接口 | 生产者 → 消费者 | 载体证据 | 看守者 | 强度 |
|---|---|---|---|---|---|
| I1 | **argv** | GUI → CLI | `params.go:235-258`；`cli_spec.cpp`（73 行表） | `params_test.go:72-112`（存在/kind/默认）+ `:216-236`（极性） | **中**：类型与默认值对齐，但"CLI 真的接受这条 argv"没有实测门 |
| I2 | **stdout JSON-lines** | CLI → GUI | `stream.go:12-41,101-160`；`docs/cli-protocol.md:57-102` | 无 schema 测试；只有手写替身 `fakecli` | **弱**（见 3.2） |
| I3 | **产物文件**（`<out>.obj` + `.tmp` 后 rename） | CLI → GUI | `workspace.go:89-102`；`cli_mesh_io.cpp:522-535,555,723,996` | `TestCancelRemovesTempSidecar`（行为）+ 注释里的行号 | **中**：行为有测试，命名只靠注释且行号已漂 |
| I4 | **退出码** | CLI → GUI | `manager.go:698-709` | `TestManagerErrorPath`（`manager_test.go:194`） | **中**：只有"没有 result 时"才用退出码，cancel 场景明确忽略 |
| I5 | **`--version` 首行** | CLI → GUI | `discover.go:110-125` | 无：`Version` 只显示，不比较 | **弱**：无最低版本门槛（v1 的 C7 仍在） |

§0.1 的系统边界图只画了 I1 与 I2（外加 OBJ/GLB），漏了 I3 的边车协议、I4 与 I5。
改写时这 5 行比一张 ASCII 图更值钱。

### 3.1 I1：argv 的看守强度（细节见 §4.3）
Go 侧把"表 ⊆ 契约"钉死了，但**没有任何测试用真实二进制验证 argv 被接受**：
全部 integration 测试跑 `fakecli`（`testutil/build.go:31-57`）。
`fakecli` 自带一份 bool flag 白名单（`fakecli/main.go:17-23`），**已与真实 flag 集不同**：
它没有 `legacy-target-quads`、没有 `deviation`——两者靠"下一个 token 以 `-` 开头就退回当开关"
（`fakecli/main.go:48-53`）侥幸解析正确。这是第 4 份手写 flag 清单，位置在测试替身里。

### 3.2 I2：事件词汇表对不齐（本次最值得写进文档的一条）

实测一次普通运行（`--json --quiet`，无 `--verbose`）产生的类型序列：

```
start · input · progress×6 · warning · result
```

`docs/cli-protocol.md:57-73` 记录的是 7 种：`start / input / warning / progress / report / result / error`。
GUI 的 `Parser`（`stream.go:141-160`）显式处理 `progress / result / error / log / report / start`，
**`input` 与 `warning` 落进 `default` 分支**，被改写成 `{type:"log", level:"raw", message:<原始 JSON 行>}`；
`app.js` 的 `handleEvent`（`app.js:409-455`）也没有这两个分支（`default: break`）。

后果：
- 协议文档说 `input` "在运行前到达，调用方可以据此在付费前拒掉一个几千条边界边的壳体"（`cli-protocol.md:81-82`）——
  GUI 做不到，它只是把这一行原样印在日志里。
- `warning` 带 `code/value/suggestion`（`cli-protocol.md:83-85`），GUI 丢掉了结构化字段，
  面板上无法按 code 呈现（例如 `target_quads_off` 本该直接变成一条红色提示）。
- "未知类型降级为 raw"（`stream.go:157-159`）让这个缺口**静默**：不会有红，只是信息丢了。

替身侧的反向证据：`fakecli` 发 `start/log/report/progress/result/error`——**没有 input/warning**，
却多发一个真实 CLI 从不发的 `log` 类型（`fakecli/main.go:125-179`；我实跑的真实事件里没有 `log`）。
所以"GUI 的解析器是否覆盖协议"这件事，靠现有测试**结构性测不到**。
建议：一个 10 行的测试，喂一段真实 CLI 输出（把本次探针的 5 行 JSON 存成 testdata），断言
`Parser` 对每种 `type` 都产生非 `raw` 的事件。

### 3.3 I2 的第二个缺口：`result` 只读了 37 键里的 7 个键

真实 `result` 顶层 **37 个键**；GUI 的 `Result`（`manager.go:55-64`）镜像 **7 个**
（output/seconds/vertices/quads/nonQuads/triangles/deviation）。
batch-1 的三块新证据（`budgetSolve.extracted/uvArea/qexYield/postGain/holesFacesAdded/mirrorFacesAdded`、
`diagnostics.qexFallbackIslands/qexCoverageMin`、`symmetry.planeEstimated`）**一个都没有**进 GUI 的数据模型。
`grep -n 'budget\|qexYield\|diagnostics\|symmetry\|openBoundary' gui/` 只命中超时用的变量名 `budget`。
这不是缺陷（GUI 是给"点一下"用的），但改写 ARCHITECTURE 时应当明说：
**GUI 的报告面是 CLI 报告面的 19%（7/37），且没有任何机制会因 CLI 加块而提醒 GUI。**

---

## 4. P1-7 复核

### 4.1 表是不是一张

`params.go:59-79` 是唯一列表：16 行，其中 15 行带 `flag`，`inputId` 是 body-only（`kind: kindEnum`，无 `values`）。
四个消费点全部按表循环，没有 per-knob 分支：

- `DefaultParams`（`params.go:89-95`）
- `knobText`（`114-153`）：类型解码 + 整型截断（旧 int 字段的隐式行为挪到这里一次）
- `DecodeParams`（`158-179`）：未知键忽略（页面可能先于服务端加字段）
- `Validate`（`195-227`）：区间 + 枚举，服务端执行
- `Args`（`235-258`）：数值/枚举先、开关后，开关按 `offFlag` 选正/负

**结论：一张表，成立。** 唯一"表外代码"是 `inputId` 的特例（在 `Validate:196-198` 要求非空），
它靠 `flag == ""` 的跳过规则活着，可接受。

### 4.2 还剩几份定义：手写 vs 生成

| 载体 | 性质 | 谁看守 |
|---|---|---|
| `params.go:59-79`（16 行） | **手写**（权威） | — |
| `index.html` 15 个 `data-param` 行（`33-107`） | **手写** | `TestKnobDefaultsMatchThePage` |
| `app.js:210-213` `PRESETS`（5 旋钮 × 2 preset） | **手写** | **无人**（见 4.5） |
| `docs/cli-contract.json` | **生成物**（`gen_cli_spec.py` 从 `cli_spec.cpp` 产出） | `TestKnobsExistInTheCliContract` |
| `manager_test.go:227-261` 区间字面量（99/2000001/1.01/−0.1/181/257/256/0） | 手写（第二把尺） | 它自己（改表未改它即红） |
| `fakecli/main.go:17-23` bool 白名单 | 手写 | 无 |

所以 ARCHITECTURE §7 的"5 份手写 → 1 张表；**剩下的两份**（`index.html`、`docs/cli-contract.json`）用测试对比"
应改为：**1 张表 + 1 份手写页面（有测试）+ 1 份手写 preset 副本（无测试）+ 2 份生成物/替身清单**。
把 `cli-contract.json` 算成"手写副本"是低估了生成链，把 `app.js PRESETS` 漏掉是高估了闭合度。

### 4.3 两个测试的断言清单（强度）

**TestKnobsExistInTheCliContract**（`params_test.go:72-112`），方向：表 → 契约

| 断言 | 强度 |
|---|---|
| 带 flag 的 knob 必须在契约里出现（`78-82`） | 存在性，**单向**（契约里多出的 58 个 flag 不查——这是"GUI 是子集"的定义） |
| `kind` 必须一致：Int/Double/Bool/Enum（`49-61,83-86`） | 类型，单向 |
| `offFlag` 若存在，必须是契约里的 Bool（`87-94`） | 存在性 + 类型 |
| 默认值必须相等：数值按 `ParseFloat` 等值（`sameNumber`），其余按字符串精确（`95-103`） | 值，单向 |
| `cliDiffers` 与"默认值是否相等"互斥（`104-110`） | **唯一真正双向的断言**：CLI 侧把默认改成与 GUI 相同 → 报"借口还在但差异没了" |

**不查**：契约的 `range`（`contractFlag` 只解析 Kind/DefaultValue，`17-20`）、`since`、`pushedToCore`、
`contractGroup`；也不查"GUI 的 flag 集合是否落后于 CLI"。

**TestKnobDefaultsMatchThePage**（`116-184`），方向：表 ↔ 页面

| 断言 | 强度 |
|---|---|
| 每个带 flag 的 knob 在页面有行（`144-148`） | 存在性，正向 |
| `data-default` 与表 `def` **字符串精确相等**（`149-151`） | 值，强（但 CLI 侧 "20000" vs "20000.0" 这类拼写差异会误报，目前没触发） |
| 控件类型能表达该值：bool→`data-type="bool"`、enum→`select`、numeric→`int/range/log`（`155-168`） | 类型，强（这条比"键存在"值钱：它拦住"bool 画成滑块"） |
| `data-min`/`data-max` 与表 `min/max` 相等——**仅当页面声明了它们**（`172-177`） | 区间，**条件式**：页面删掉 `data-min` 就变成不检查（当前 8 个数值行都声明了，所以实际全覆盖） |
| 反向：页面每一行都必须在表里（`179-183`） | 存在性，反向 |

**不查**：`data-step`（`app.js:161` 用它做 snap，是 load-bearing）；行内 `<input type="number" min/max/step>`
（`index.html:36,41,46,51,56,72,77,82` 各写了一遍，与同行的 `data-*` 是两份手写；
例如 `targetQuads` 行 `data-step="1"` 而 `input step="100"`，无人管）；`select` 的 `<option>` 值集合与表 `values` 相等。

**区间一栏的实话**（P1-STATUS:559-560 已承认，但 ARCHITECTURE §7 没写）：契约 JSON 里 `range` 是散文，
所以 GUI 的区间是**自创策略**，只与页面互校。实测两处不一致：

| knob | GUI（`params.go`） | 契约（`docs/cli-contract.json` / `cli_spec.cpp:171`） |
|---|---|---|
| `targetQuads` | 100 .. 2000000（`params.go:61`） | `">=1 (clamped)"`（`cli_spec.cpp:171`）——CLI 不拒，只夹 |
| `modelType` | 2 个成员（`params.go:68-69`） | 4 个拼写（`cli_spec.cpp:210`：organic/hard-surface/hardsurface/hard） |

前者意味着 **GUI 用户永远用不到 100 quads 以下的网格**（CLI 支持），后者意味着 GUI 比 CLI 更严。
两者都不是 bug，但都是"同一个语义两处声明、无门对齐"的实例。

### 4.4 "负例已验证"的可复跑性

`P1-STATUS.md:541-551` 记录两次手工变异：

```
sharpEdge 60 -> 61                    → 两条 FAIL（契约默认、页面默认）
--local-remesh -> --local-remesh-typo → FAIL（契约里没有）
```

这两条我都读得懂、也相信（断言确实会红）。但**仓内没有可复跑的负例**：
两个测试的断言全部内联在函数体里，没有抽成"输入一张坏表 → 返回错误列表"的纯函数，
所以负例只能靠人改 `params.go` 再跑一次。改写时建议措辞为
"负例经手工变异验证（记录在 P1-STATUS §13.3），未落成可复跑的测试"，或者补一个把
断言逻辑抽成 `checkKnobs(knobs []knob, contract, page) []error` 的小重构。

### 4.5 与 §7 措辞的第二处出入：preset 副本

`app.js:207-213`：

```
// The preset dropdown is the front door to the four remeshing knobs: picking
// one moves the sliders to that preset's values, exactly the table the CLI
// applies when a flag is left out.
var PRESETS = { organic: {...60,0,0.5,0,1}, 'hard-surface': {...40,30,0.2,0,1} };
```

`cli_args.cpp:115-121` 的 `kPresets` 是同样的两行数字。这份副本**没有任何测试**，
而注释里的前提（"CLI 在 flag 缺省时应用的表"）在 GUI 路径上已经不成立：
`Args()` 永远显式发送这 5 个数值（`params.go:242-247`），而 `applyPreset` 只在 `*Set == false` 时才填
（`cli_args.cpp:137-139`）⇒ **GUI 运行中 `applyPreset` 是空操作**，页面必须自带这份副本才不会显示错。
把 organic 的 `sharpEdge` 从 60 改成 55：命令行用户立刻变，GUI 用户永远是 60——而且**没有一道门会红**。
（v1 的耦合链 C2 记的就是这件事，工作树未变。）

---

## 5. 新增一个参数要改几处（实测步骤）

样本来自工作树的真实提交内容（`git diff`），不是推断。

### 5.1 只加 CLI（不进 GUI）

| 步 | 文件:行号 | 手写/生成 | 说明 |
|---|---|---|---|
| 1 | `src/cli/cli_internal.h:136-141` | 手写 | `Options` 加字段（`assumeYield` + `assumeYieldSet` 两行、`candidateBudgetGate` 一行） |
| 2 | `src/cli/cli_spec.cpp:290-302`、`:343-350` | 手写 | `kFlags` 加一条：flag/短名/Kind/range(散文)/默认/帮助文本/分组/pushedToCore |
| 3 | `src/cli/cli_args.cpp:662-676`、`:677-679` | 手写 | 解析分支；带区间的 Double 还要写**拒绝**分支（`assume-yield` 8 行） |
| 4 | `src/cli/main.cpp:237-238`、`:483` | 手写 | 落到 core（`setBudgetCalibration` / selector） |
| 5 | `src/cli/cli_report.cpp:1056-1057` | 手写 | 进 `effective_params`（否则"报告能复述一次运行"这条 FR 出现空洞） |
| 6 | `tools/gen_cli_spec.py:80` | 手写（可选） | `PLACEHOLDERS` 加 `"--assume-yield": "F"`；缺了不会红（生成器自洽），但 `--help` 的 metavar 会退化成默认拼写 |
| — | `src/cli/cli_usage_generated.h:133,162` | 生成 | `gen_cli_spec.py` |
| — | `docs/cli-contract.json:400,472` | 生成 | 同上 |
| — | `docs/cli-help.txt:126,155` | 生成 | 同上 |

**计数：Bool = 3 个手写文件**（h / spec / args）+ 视需要 main.cpp 落地；
**带区间的 Double = 6 处手写**（h / spec / args / gen_cli_spec.py / main / report），其中 main 与 report 属"特性落地"而非脚手架。

### 5.2 让 GUI 也能用

| 步 | 文件:行号 | 说明 |
|---|---|---|
| 8 | `gui/internal/job/params.go:59-79` | 加 1 行 `knob`（name/flag/kind/def/min/max；若是 CLI 默认 true 的 bool，还要 `offFlag`） |
| 9 | `gui/web/index.html:33-107` | 加 1 个 `.row` 行：`data-param/data-type/data-default/data-min/data-max/data-step` + 控件 |
| — | 测试 | **不用改**：两个循环都是通用的（`params_test.go:74,140`） |

**计数：GUI 侧 2 个手写文件、2 处编辑。** 这也解释了为什么 P1-7 是"低成本的表驱动"——
它把 GUI 侧的新增成本压到了 2 行。

### 5.3 反例：两个新 flag 都没进 knobs（明确结论）

| flag | CLI 侧位置 | 契约 | GUI `params.go` |
|---|---|---|---|
| `--assume-yield` | `cli_args.cpp:662-676`、`cli_spec.cpp:290`、`internal.h:136-137`、`main.cpp:237-238`、`report.cpp:1056` | `docs/cli-contract.json:400` | **无** |
| `--candidate-budget-gate` | `cli_args.cpp:677-679`、`cli_spec.cpp:343`、`internal.h:141`、`main.cpp:483`、`report.cpp:1057` | `docs/cli-contract.json:472` | **无** |

`gui/internal/job/params.go:59-79` 的 16 行里没有这两个名字（`grep assume-yield\|candidate-budget-gate gui/` = 0 命中），
而 `go vet` / `go test -race` **全绿**（实测）。CLI 的 flag 数因此从 71 涨到 **73**，GUI 仍只暴露 **15**（20.5%）。

**结论（写给 lead）**：P1-7 的"表驱动"成立，但它保证的是 **GUI ⊆ CLI**；
"CLI 加 flag 时 GUI 要不要跟上"这件事**既不在表里，也没有门**。两个方向的成本不对称：

- GUI 想加一个 knob：2 处编辑，测试自动覆盖，**便宜**；
- CLI 加一个 flag：GUI 侧不动的成本是 **0**，也没人会发现，**更便宜**——
  于是默认结局就是"GUI 慢慢落伍"。这不是缺陷，是**没有 FR 承载的能力**：
  没有一条 FR 说"GUI 必须能设置 CLI 的全部几何旋钮"（协议文档也只说"GUI 是子集"）。

### 5.4 哪些改动会红，哪些静默

| 改动 | 后果 |
|---|---|
| GUI 用到某 flag，契约里被删/改 kind/改默认 | **红**（`params_test.go:78-103`） |
| CLI 把某 flag 的默认改成与 GUI 相同（且 `cliDiffers` 还在） | **红**（`104-110`） |
| 页面删行 / 改 `data-default` / 改 `data-type` / 改 `data-min\|max` | **红**（`144-177`） |
| **CLI 新增 flag（GUI 不跟）** | **绿**（反例见 5.3） |
| **CLI 改 `--deviation` 之外的 bool 极性** | **绿**（没有极性测试） |
| **`app.js PRESETS` 与 `kPresets` 漂移** | **绿** |
| **CLI 改事件词汇（加 `input`/`warning` 之类）** | **绿**（替身不跟着改就测不到） |
| **CLI 改 `.tmp` 命名** | **绿**（只有注释与一条取消清理测试） |

---

## 6. 极性缺陷（只发正向 flag）复核

| 问题 | 现状 | 证据 |
|---|---|---|
| `--exact-target-quads` 只能开、不能关 | **已修**：`offFlag: "--legacy-target-quads"`，值为 `false` 时发否定 flag | `params.go:48-53,73-74,248-257` |
| 有测试吗 | **有，且是双向的**：取消 → 不发正向 + 必须发否定；默认 → 必须发正向 | `params_test.go:216-236` |
| 端到端成立吗 | **成立**：实测 `--legacy-target-quads` 让 `start.exactTargetQuads` 变 `false`（`{"type":"start",...,"exactTargetQuads":false}`） | 我跑的 exe：`--target-quads 500 --legacy-target-quads` |
| `deviation` 为什么不需要 offFlag | 因为 CLI 的默认就是 `false`，`Args()` 在值为 false 时**什么都不发**（`params.go:252-253`），CLI 保持 false ⇒ 语义正确。这同时是唯一一条 `cliDiffers` | 契约 `--deviation` `defaultValue: "false"`；`params_test.go:188-210` |
| **缺陷类封口了吗** | **没有**：没有任何断言要求"CLI 默认 true 的 bool knob 必须带 `offFlag`"，也没有"每个 bool knob 在 false 时 argv 必须改变"的通用断言。下一个人加 `--xxx`（CLI 默认 true）+ 页面勾选框，**两个测试全绿**，取消勾选又变哑 | `params_test.go:87-94` 只校验"有 offFlag 时它是 Bool" |

建议补的断言（5 行，写在 `params_test.go` 里即可，不需要改实现）：

```go
for _, k := range knobs {
    if k.kind != kindBool || k.flag == "" || k.def != "true" { continue }
    p := DefaultParams(); p[k.name] = "false"
    if !changed(p.Args("i", "o")) { // 与 DefaultParams 的 argv 相比必须不同
        t.Errorf("%s: false must reach argv (needs offFlag)", k.name)
    }
}
```

---

## 7. 治理：GUI 域没有任何登记门

| 事实 | 证据 |
|---|---|
| `tools/gates/manifest.json` 共 16 个 id（sources/cli-spec/structure/manifest-verify/metrics/smoke/contract/glb-quads/bench-build/docs-consistency/capability/v16-contract/uv-accept/retest-matrix/anchors/format），**没有 go 项** | 解析 manifest 实跑输出 |
| `gates.yml:63-77` 的 gofmt / `go vet ./...` / `go test ./...` 是**裸 step**，不经 `run.py` | 读 workflow |
| `run.py --check-coverage` 只校验"manifest 标了 ci 的 gate 是否仍被某行 run.py 选中" | `gates.yml:22-26` 的注释自述 |
| 后果 | **删掉这三个 step，16 道门全绿、coverage 仍 11/11** |
| CI 跑的是 `go test ./...`，**没有 `-race`** | `gates.yml:77`（本地 `-race` 我实测通过，19.4s+12.1s） |

所以 ARCHITECTURE §0.3 的"`go test -race` 全绿"是一句**人工验证**（我复跑确认成立），
不是门；§6.1 的"16 道门，11 进 CI"对 GUI 域是空的。改写时建议在 §6.2"已知空洞"里加一条，
或者把 go 三步登记成 manifest 的一个 `gui` gate（runner=shell），让 coverage 能看见它。

---

## 8. 结论：GUI 进主矩阵，还是单列一节？

**单列一节（process domain）。** 四条理由，按证据强度排序：

1. **依赖单向且已被实测证实**：`src/` 对 `gui` 零引用，`gui/go.mod` 零 require，两进程两语言。
   把 GUI 的 FR 当行加进主矩阵，得到的是"DP10 一列全 X、其余几乎全 0"——按 §8.1 的判定规则
   （"X 当且仅当修改 DP_j 影响 FR_i 的正确性或契约"），这些 X 全都落在**同一个**契约面上，
   信息量与一行"GUI 是 DP10 的第二消费者"等价，却把列和（DP10 从 1 变成 13）和密度（21.8% → 噪声）毁掉。
2. **GUI 的 FR 与 core 的 FR 不共享实现，只共享契约**：core 的 10 条 FR 由 11 个 DP 的实现交付；
   GUI 的 12 条 FR 由 12 个 DP 交付，其中只有 DP-G11 指向 core。这是"分块"而不是"耦合"。
3. **独立公理在 GUI 域内可以独立检验**：§2.4 的 12×12 里，列和 `DP-G6 = 7`、`DP-G11 = 8`、
   `DP-G12 = 0` 是三条可执行结论（扇出失衡、契约单点、过度抽象），与 core 域的结论互不干扰。
   塞进主矩阵就测不出来了。
4. **v1 已经先例**：`architecture-audit-v1.md:83,234` 把 GUI 当独立域（15 FR × 15 DP，5 条回边）审过，
   而现在的 ARCHITECTURE 把它整个删掉了——不是因为它不重要，是因为它不再是"债"。
   正确的做法是保留一节，写清"当前状态 + 剩余 3 条"，而不是消失。

**建议的落点**（给 lead 直接可用）：

- §0.1 的图旁加一张 **5 行接口表**（§3），替换"三条产物、两个进程边界"这句话。
- 新增 **§5.x 或 §2.4「GUI 域（process domain）」**：12 FR × 12 DP 小矩阵（§2.4），
  结论三句话：扇出失衡（HTTP 面 7、契约面 8）、`paths.go` 零扇出、GUI 的报告面是 CLI 的 19%。
- 主矩阵 §3.1 的 DP9/DP10 单元格下加一行脚注："GUI 是这两个 DP 的第二消费者，其 12 条 FR 见 §2.4，不计入 24 个 X"。
- §7 的 P1-7 行按 §4.2/§4.3/§4.4 改写（去掉"两份手写"与"双向"，补 `app.js PRESETS` 与不可复跑的负例）。
- §6.2 加一条空洞："GUI 的三步 go 检查不在 gates 登记表内"。
- §5.1 的"跨模块隐式同步"一行改成 **2 份手写表（cli_spec 73 flag、gui knobs 16）+ 2 份手写副本（index.html、app.js PRESETS）+ 3 份生成物**。

---

## 9. 与现文档的直接矛盾清单

| # | 现文档位置 | 现文档怎么说 | 实测（工作树） | 建议 |
|---|---|---|---|---|
| 1 | §7 P1-7 | "剩下的两份（`index.html`、`docs/cli-contract.json`）用测试对比" | `cli-contract.json` 是 `gen_cli_spec` 的**生成物**；真正无看守的手写副本是 `app.js:210-213` | 改成 "1 份手写页面（有测试）+ 1 份手写 preset 副本（无测试）" |
| 2 | §7 P1-7 | "`TestKnobsExistInTheCliContract` / `TestKnobDefaultsMatchThePage` **双向**看守" | 双向只在"存在"维；默认值/类型/区间单向；契约侧单向 | 改成"存在性双向、取值单向，另有 `cliDiffers` 互斥这一条双向断言" |
| 3 | §7 P1-7 | "负例已验证" | 两次手工变异记录（`P1-STATUS.md:541-551`），仓内不可复跑 | 加"手工验证，未落成测试" |
| 4 | §0.2 / §5.1 | 参数清单 "1 份表 + 3 份生成物"、"5 份手写（…/12）→ 1 份表" | 2 份手写表（`cli_spec` 73、`gui knobs` 16）+ 2 份手写副本（index.html、PRESETS）+ 3 份生成物 | 按 §8 最后一条改 |
| 5 | §0.3 / §5.1 / §2.2 | "44 个键"、"`effective_params` 44 键" | 实测 **46**（batch-1 加 `assumeYield`/`candidateBudgetGate`） | 改成 46（或注明"44 是 HEAD 值，工作树 46"） |
| 6 | §2.2 / §5.1 | "71 个 flag / 71 条契约" | 工作树 `kFlags` = **73**（`cli_spec.cpp` 逐行计数；HEAD 上 71） | 改成 73，或标注基线 |
| 7 | §0.1 | 系统边界画 2 个接口（argv、JSON-lines+OBJ/GLB） | 实际 **5 个**（+ `.tmp` 边车协议、退出码、`--version` 探测） | 用 §3 的 5 行表 |
| 8 | §6.1 | "16 道门，11 进 CI" | GUI 的 gofmt/vet/test 不在 manifest 内，删掉不红 | §6.2 加空洞 |
| 9 | §2.1 | FR1–FR10 里没有 GUI | GUI 有 12 条自己的 FR，且 §0.1 把它算进系统边界 | 加 §2.4（§8） |
| 10 | §8.2 | 复现命令里有 `cd gui; go vet ./...; go test ./... -race` | **成立**（实测 19.4s / 12.1s 全绿） | 保留，但注明"非登记门" |

补充（不算矛盾，但改写时容易踩）：`docs/cli-protocol.md:104-124` 有一节描述 GUI 行为，
其中"GUI 只发 `--legacy-holes`、不发 `--graded-holes`/`--relative-tolerance`"与
`params.go` 一致；但该节没有提 `--legacy-target-quads`（`offFlag`）——一个 reader 会以为 GUI 只会开关。

---

## 10. 没验证到的部分

1. **没有跑真实 e2e**（起 `autoremesher-gui` + 真 CLI + 浏览器点页面）。页面结论来自源码阅读
   + 对真实 CLI 输出的事件清单核对；`app.js` 的渲染路径（`viewer.js`）未逐行审。
2. **没有复现负例**（不能在树里改 `params.go` 制造坏表）。第 4.4 节的判断基于读 `P1-STATUS` 的记录与断言代码。
3. **没有验证 `window > 2,000,000 quads` 的实际后果**（v1 的 C5 推断"内核耗时/内存失控"）；
   GUI 的上限与 CLI 的 `>=1 (clamped)` 的差异只是静态事实。
4. **没有在 unix 上跑 `killTree` 分支**（`proc_other.go`）；CI 的 ubuntu job 会编译它，
   `manager_test` 的取消用例会覆盖，但我本地只跑了 windows。
5. **没有验证 CLI 的 GLB 写出与 GUI 清理的交互**（GUI 从不下发 `--output-format`，所以理论上不产生 GLB）。
6. **没有验证 `fakecli` 与真实 CLI 的 `result` 字段集差异**（只看了事件类型与 `result` 顶层键数）；
   替身的 `result` 只发少量字段，所以"GUI 能解析真实 result"这件事**没有测试背书**。
7. **没有审计 `style.css`**（纯样式，影响力只在呈现层）。
8. **`--assume-yield 1.5` 的拒绝分支**只验证了 stderr 文案与 exit 1（实跑），没有验证"不写输出文件"
   （batch1 的断言在 `tools/batch1_checks.py:239-245`，属 CLI 域）。

---

## 11. 复现命令

```powershell
# 静态与单测（不触发任何 C++ 构建）
cd gui; go vet ./...; go test ./... -race -count=1

# GUI ↔ 契约 / 页面 两条看守，单独看输出
cd gui; go test ./internal/job -run 'TestKnob|TestExact|TestDecode' -v

# knobs 表 vs 真实 CLI 的 flag 总数
(Select-String -Path src/cli/cli_spec.cpp -Pattern '^\s*\{ "--').Count     # 73
(Select-String -Path gui/web/index.html -Pattern 'data-param=').Count        # 15

# 真实 CLI 的事件词汇（需要先有任意 OBJ）
& build/cli/dist/autoremesher.exe --input cube.obj --output out.obj --json --quiet --target-quads 500 --deviation

# 极性缺陷的端到端证据
& build/cli/dist/autoremesher.exe --input cube.obj --output out2.obj --json --quiet --target-quads 500 --legacy-target-quads
#   → start 事件里 "exactTargetQuads":false

# 两个新 flag 是否进了 GUI
Select-String -Path gui/internal/job/params.go -Pattern 'assume-yield|candidate-budget-gate'   # 无命中

# GUI 是否在登记门里
python -c "import json;print([g[0] for g in json.load(open('tools/gates/manifest.json',encoding='utf-8'))])"
```
