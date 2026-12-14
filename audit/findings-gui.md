# GUI 层审计报告（task-4，基线 commit 2586725）

> 状态：2026-11 快照 / 对应 commit `2586725` / 历史记录

范围：`gui/**`（Go 服务 + 嵌入式前端）+ `presets/scan-shell.json`，以及它们依赖的 CLI 契约（`src/cli`、`docs/cli-protocol.md`）。只读审计，未改动任何既有文件。

**一句话结论**：`server → job` 的分层方向是对的（`job` 不 import `server`，grep 无反向依赖），但**同一个参数的真相有 5 份、作业终态有 4 处各自推导、订阅通道有 2 个关闭者**。矩阵重排后仍有 5 条不可消除的环（2 条跨进程），评级 **严重耦合**。已发生 2 处静默失效（`deviation` 无法解码、`exactTargetQuads=false` 无法下发）、1 条 `send on closed channel` 崩溃路径、1 条 `.tmp` 泄漏。

---

## 1. 层概览

| 文件 | 行数 | 职责 |
|---|---|---|
| gui/cmd/autoremesher-gui/main.go | 163 | flag 解析、loopback 校验、workspace/manager/server 装配、浏览器启动、SIGINT 停机 |
| gui/internal/server/server.go | 156 | 路由 `/s/<token>/` + 6 个 `/api/*`、token guard、静态资源、JSON 写回 |
| gui/internal/server/handlers.go | 194 | upload / run / cancel / model / info 五个 handler，错误→HTTP 映射 |
| gui/internal/server/sse.go | 77 | 事件流（15s ping、终帧 `{"type":"end"}`） |
| gui/internal/server/paths.go | 87 | `resolveDir/withinRoots/isWithin`，**无任何调用者**（见第 5、6 节） |
| gui/internal/job/manager.go | 617 | `State/Result/Snapshot/Job/Manager`、进程生命周期、留存驱逐 |
| gui/internal/job/params.go | 287 | `Params/paramsWire/DefaultParams/DecodeParams/Validate/Args` |
| gui/internal/job/stream.go | 168 | JSON-lines → `Event`，25/s 进度节流，`Deviation` 镜像 |
| gui/internal/job/workspace.go | 156 | 临时目录、上传落盘、OBJ 头计数、输出路径、删除 |
| gui/internal/job/discover.go | 125 | CLI 查找顺序、`--version` 探测 |
| gui/internal/job/proc_windows.go / proc_other.go | 33 / 26 | 进程组、`taskkill /T /F` / `SIGKILL(-pid)` |
| gui/web/index.html | 153 | 15 个 `data-param` 行（范围/步长/默认全在属性里） |
| gui/web/app.js | 631 | 表单、预设表、clamp/snap、SSE 消费、终态 UI |
| gui/web/viewer.js | 403 | OBJ 解析（三角化/线框）+ WebGL 渲染 |
| gui/web/style.css | 395 | 纯样式（未逐行审；影响力仅在 FR-gui-11 呈现层） |
| gui/assets.go | 10 | `//go:embed web` |
| gui/internal/testdata/fakecli/main.go | 234 | 协议替身：自带 flag 表、事件 schema、OBJ 计数 |
| gui/internal/testutil/build.go | 57 | 测试期 `go build` 替身（`GOPROXY=off`） |
| gui/internal/job/manager_test.go / stream_test.go | 427 / 131 | 生命周期、留存、参数、节流 |
| gui/internal/server/server_test.go / paths_test.go | 356 / 89 | token/静态/上传→SSE→下载/409/取消 + 路径包含 |
| gui/README.md / gui/docs/e2e-smoke.sh | 196 / 62 | 文档 + 手工 e2e（起 GUI + fakecli + curl） |
| presets/scan-shell.json | 16 | CLI `--preset-file` 的输入，**GUI 完全不知道它存在** |

本层在管什么（三件事，且只有这三件）：
1. **把浏览器的一次点击翻译成一条 CLI 命令行**（参数编码 + 进程启动）；
2. **把 CLI 的 stdout 翻译成浏览器事件流**（解析 + 节流 + SSE + 回放）；
3. **在两者之间保存一点点状态**（单飞锁、当前作业、结果文件、留存上限）。

它不拥有任何算法知识：所有几何/质量语义都在 `src/core`，GUI 只做**契约搬运**。因此本层的设计缺陷几乎全部是"契约被复制了几份"，而不是"算法职责放错了层"。

---

## 2. FR / DP 提取表

### FR（本层必须做什么）

| ID | 描述 | 物理载体（证据） |
|---|---|---|
| FR-gui-1 | 把用户选的模型收进私有工作区，并给出体量摘要（v/tri） | `handlers.go:47-81`（multipart→`Workspace.Save`）、`workspace.go:55-79,131-156` |
| FR-gui-2 | 把 15 个算法旋钮编码成一条 CLI argv | `params.go:252-286`（`Args`）、`manager.go:471` |
| FR-gui-3 | 定位 CLI 并报告可用性/版本 | `discover.go:41-125`、`handlers.go:25-45` |
| FR-gui-4 | 启动一次作业，且同一时刻只允许一个 | `manager.go:452-484`（`ErrBusy` 461-464）、`handlers.go:93-118` |
| FR-gui-5 | 取消作业及其子进程树 | `manager.go:262-276,592-598`、`proc_windows.go:24-33`、`proc_other.go:18-26` |
| FR-gui-6 | 把 CLI 的 JSON-lines 归一为事件（节流、未知行降级） | `stream.go:125-159`、`manager.go:538-551` |
| FR-gui-7 | 向浏览器推送事件、支持重连回放、发出终帧 | `sse.go:13-76`、`manager.go:146-168` |
| FR-gui-8 | 取回产物（下载 / 预览） | `handlers.go:149-180`、`app.js:497-549` |
| FR-gui-9 | 作业留存与清理（上限、驱逐、删文件） | `manager.go:375-434`、`workspace.go:97-102` |
| FR-gui-10 | 只在本机、以会话令牌为域交付 API 与静态资源 | `server.go:36-43,74-139`、`main.go:140-149`、`assets.go:9-10` |
| FR-gui-11 | 前端参数面板与服务端参数口径一致（范围/默认/preset） | `index.html:33-104`、`app.js:115-233`、`params.go:19-25,51-68` |
| FR-gui-12 | 预览结果网格（三角化 + 线框） | `viewer.js:59-109,273-357`、`app.js:497-515` |
| FR-gui-13 | 退出时回收子进程与临时目录 | `main.go:71,125-136`、`manager.go:601-617`、`workspace.go:105-107` |
| FR-gui-14 | CLI 缺失时仍能启动并明确告知 | `main.go:96-104`、`handlers.go:30-37`、`app.js:606-620` |
| FR-gui-15 | 把 preset 语义（organic/hard-surface）呈现给用户 | `index.html:58-64`、`app.js:206-233`、`cli_args.cpp:114-120` |

### DP（用什么载体实现）

| ID | 描述 | 物理载体（证据） |
|---|---|---|
| DP-gui-1 | 工作区（临时目录 + 上传表 + 输出路径 + OBJ 计数） | `workspace.go:27-156` |
| DP-gui-2 | 参数三重定义（Params / paramsWire / DefaultParams）+ 校验 + argv 编码 | `params.go:29-48,116-132,51-68,211-245,252-286` |
| DP-gui-3 | CLI 发现 + 版本探测 | `discover.go:14-125` |
| DP-gui-4 | 作业状态机（Job/Manager/State/Snapshot/订阅） | `manager.go:14-253,301-617` |
| DP-gui-5 | 事件类型 + 解析器 + 节流器 | `stream.go:12-159` |
| DP-gui-6 | 进程组/杀树的两个平台实现 | `proc_windows.go` / `proc_other.go` |
| DP-gui-7 | HTTP 边界（路由、token、6 handler、SSE） | `server.go:46-156`、`handlers.go:1-194`、`sse.go:1-77` |
| DP-gui-8 | 目录包含策略（**无调用者**） | `paths.go:24-87` |
| DP-gui-9 | 前端（表单真相 + 预设副本 + clamp + 终态 UI + WebGL） | `index.html:33-107`、`app.js:115-233,398-442`、`viewer.js:59-109` |
| DP-gui-10 | 进程级配置（6 个 flag、监听、浏览器、信号） | `main.go:26-32,49-136` |
| DP-gui-11 | 内嵌资产树 | `assets.go:9-10`、`server.go:118-139` |
| DP-gui-12 | CLI 侧契约（flag 语法/默认值/事件 schema/`--version` 格式） | `src/cli/cli_internal.h:73-103`、`src/cli/cli_args.cpp:114-146,584-588,899-901`、`src/cli/main.cpp:149-160,636-731`、`src/cli/cli_report.cpp:104,116,130,333-339`、`docs/cli-protocol.md:13-17,111-131` |
| DP-gui-13 | preset 语义（名字→四旋钮）与 preset 文件 | `src/cli/cli_args.cpp:114-120,131-146,927`、`presets/scan-shell.json:1-16`、副本 `app.js:209-212` |
| DP-gui-14 | 协议替身（自带 flag 表与 result schema） | `fakecli/main.go:17-56,125-179` |
| DP-gui-15 | 测试期构建器 | `testutil/build.go:31-57` |

---

## 3. 层内设计矩阵

A_ij = X 表示"改 DP_j 会破坏 FR_i 的正确性或契约"；0 表示无功能影响（纯语法/纯只读依赖不计 X）。

| FR \ DP | 1 ws | 2 params | 3 disc | 4 mgr | 5 stream | 6 proc | 7 server | 8 paths | 9 web | 10 main | 11 embed | 12 CLI契约 | 13 preset | 14 fakecli | 15 build |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| FR1 upload | X | X | 0 | 0 | 0 | 0 | X | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| FR2 argv | 0 | X | 0 | 0 | 0 | 0 | 0 | 0 | X | 0 | 0 | X | X | X | 0 |
| FR3 discover | 0 | 0 | X | 0 | 0 | 0 | X | 0 | 0 | X | 0 | X | 0 | 0 | 0 |
| FR4 start | X | X | X | X | 0 | X | X | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| FR5 cancel | 0 | 0 | 0 | X | 0 | X | X | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| FR6 parse | 0 | 0 | 0 | 0 | X | 0 | 0 | 0 | 0 | 0 | 0 | X | 0 | X | 0 |
| FR7 sse | 0 | 0 | 0 | X | X | 0 | X | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| FR8 取产物 | X | 0 | 0 | X | 0 | 0 | X | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| FR9 留存 | X | 0 | 0 | X | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| FR10 令牌 | 0 | 0 | 0 | 0 | 0 | 0 | X | 0 | X | X | X | 0 | 0 | 0 | 0 |
| FR11 面板口径 | 0 | X | 0 | 0 | 0 | 0 | 0 | 0 | X | 0 | 0 | X | X | 0 | 0 |
| FR12 预览 | 0 | 0 | 0 | 0 | 0 | 0 | X | 0 | X | 0 | 0 | 0 | 0 | 0 | 0 |
| FR13 停机回收 | X | 0 | 0 | X | 0 | X | 0 | 0 | 0 | X | 0 | 0 | 0 | 0 | 0 |
| FR14 CLI 缺失 | 0 | 0 | X | 0 | 0 | 0 | X | 0 | X | 0 | 0 | 0 | 0 | 0 | 0 |
| FR15 preset | 0 | X | 0 | 0 | 0 | 0 | 0 | 0 | X | 0 | 0 | X | X | 0 | 0 |

列合计（= 该 DP 的扇出）：D7 **9**、D4 **6**、D1 5、D9 6、D2 5、D12 5、D3 3、D6 3、D10 3、D5 2、D13 3、D14 2、D11 1、**D8 0**、D15 0。
行合计（= 该 FR 的依赖广度）：FR4 **6**、FR2 5、FR3 4、FR10 4、FR11 4、FR13 4、FR1 3、FR5 3、FR6 3、FR7 3、FR8 3、FR14 3、FR15 4、FR9 2、FR12 2。
X 总数 53 / 225 = 23.6%。

### 逐条 X 的判定理由（按 FR 行）

- **FR1 × D1**：上传路径与 `Input.ID` 都由 workspace 生成，`Params.InputID` 只是它的字符串投影（`workspace.go:74-78` ↔ `manager.go:456`）。
- **FR1 × D2**：`InputID` 字段（`params.go:30`）是 upload→run 的唯一握手，改名即断（JSON 键 `inputId`，`params.go:30` ↔ `app.js:236`）。
- **FR1 × D7**：multipart 字段名 `file`/`model` 与 512MB 上限只在这里（`handlers.go:15,62-69`）。
- **FR2 × D2**：唯一编码点（`params.go:252-286`）。
- **FR2 × D9**：前端决定发什么、以什么类型发（`app.js:235-239`），服务端只做宽容解析（`params.go:72-114`）。
- **FR2 × D12**：flag 拼写/极性完全由 CLI 决定（`cli_args.cpp:597-645`）；`--legacy-target-quads` 存在但 GUI 不发（见第 4 节 C2、第 5b 节 Q2）。
- **FR2 × D13**：四个旋钮的含义受 preset 影响（`cli_args.cpp:136-145`），而 GUI 无条件发送这四个值（`params.go:259-263`）→ preset 填充对 GUI 永远失效。
- **FR2 × D14**：替身的 flag 白名单（`fakecli:17-23`）决定了"哪个参数被测试覆盖"；它不校验数值、不校验范围（`fakecli:44-53` 把未知 `--x` 当 value flag 吞掉）。
- **FR3 × D3/D7/D10/D12**：`--cli`（`main.go:26`）→ `Discover`（`discover.go:67-100`）→ `/api/info` 复探（`handlers.go:30-37`）；`--version` 输出格式由 CLI 决定（`cli_args.cpp:588` + `cli_report.cpp:333-339`），GUI 只取首行（`discover.go:120-123`）。
- **FR4 × D1/D2/D3/D4/D6/D7**：启动要同时满足"输入已存在"（`manager.go:456`）、"参数合法"（`manager.go:453`）、"CLI 已找到"（`manager.go:465`）、"无在跑作业"（`manager.go:461`）、"进程组就位"（`proc_windows.go:15-20`）、"HTTP 映射"（`handlers.go:93-113`）。
- **FR5 × D4/D6/D7**：取消要先判态再杀（`handlers.go:137-146`）、杀树两平台两实现（`proc_windows.go:24-33`）、`cancelling` 粘性标志决定终态（`manager.go:268,555-558`）。
- **FR6 × D5/D12/D14**：事件类型表在 `stream.go:141-159`，字面量来自 `cli_report.cpp:104,116,130` 与 `main.cpp:149-160,641`，替身再抄一遍（`fakecli:125-179`）。
- **FR7 × D4/D5/D7**：回放靠 `Job.history`（`manager.go:146-168`）、限速后的 `Event`（`stream.go:50-99`）、终帧读 `Snapshot().State`（`sse.go:62`）。
- **FR8 × D1/D4/D7**：下载名由 `Snapshot().Input` 派生（`handlers.go:171`），路径由 `OutputPath`（`workspace.go:90-92`）决定，交付由 handler 直接 `os.Open`（`handlers.go:159-163`）。
- **FR9 × D1/D4**：驱逐在 manager（`manager.go:391-434`），删文件在 workspace（`workspace.go:97-102`），两者必须对"一个作业产生几个文件"达成一致（见第 4 节 C6）。
- **FR10 × D7/D9/D10/D11**：token 生成（`server.go:36-43`）、三种携带方式（`server.go:74-92`）、前端把它拼进 URL（`app.js:5-13`）、`/s/<token>/` 与 embed 根（`server.go:56,118-139`、`assets.go:9`）、loopback 约束（`main.go:140-149`）。
- **FR11 × D2/D9/D12/D13**：范围与默认值在 `index.html:33-104` 的属性里、`params.go:19-25,51-68`、`README.md:98-111`、`cli_internal.h:77-103` 各存一份；preset 数值在 `app.js:209-212` 与 `cli_args.cpp:114-120` 各一份。
- **FR12 × D7/D9**：OBJ 文本由 `/api/model` 取（`app.js:499-503`，契约面在 D7），网格化唯一实现在 `viewer.js:59-109`；它与 D1 的 `scanOBJ` 是**平行实现**而非依赖（计数口径已不一致，见第 5.6 节）。
- **FR13 × D1/D4/D6/D10**：`Close` 先杀后删（`manager.go:601-617`），只等 5s，错误在 `main.go:71` 被丢弃。
- **FR14 × D3/D7/D9**：`Found=false` 是唯一降级信号（`discover.go:99`），`/api/run` 直接 503（`handlers.go:99-101`），前端只改 chip（`app.js:614-620`）。
- **FR15 × D2/D9/D12/D13**：preset 的数值语义在 `app.js:209-212`（前端副本）、CLI 在 `cli_args.cpp:114-146`，而 `Params.ModelType`（`params.go:36`）只是名字转发。

### 行列重排

按"到进程边界的距离"重排 DP：`D5, D1, D2, D3, D4, D6 | D7, D10, D11 | D9 | D12, D13, D14, D15`；行序 `FR2, FR15, FR11, FR1, FR4, FR5, FR8, FR9, FR13, FR6, FR7, FR10, FR3, FR14, FR12`。

重排后**仍有 5 条回边**（矩阵无法三角化）：

1. `D2 → FR11 → D9 → FR2 → D2`（参数真相环，跨进程 + 跨语言）
2. `D4 → FR7 → D7 → FR4 → D4`（作业状态环：状态机 → SSE → HTTP 启动）
3. `D12 → FR2 → D2 → FR4 → D7 → FR3 → D12`（契约环：flag 语法决定编码，发现逻辑又探测同一个二进制）
4. `D13 → FR15 → D9 → FR2 → D13`（preset 表环）
5. `D1 → FR8 → D7 → FR1 → D1`（路径环：上传命名与下载命名必须联合约定）

**评级：严重耦合（含环）。** 维度检查：15 FR vs 15 DP 恰好 1:1，说明问题不是"职责过度集中"或"冗余抽象"的总量失衡，而是**扇出失衡 + 零冗余度**：`D7`（HTTP 面）单点承载 8 条 FR，`D4`（状态机）6 条；同时 `D8`（paths.go）扇出 0，是**没有任何 FR 的 DP**（过度抽象），`D15` 的 0 属测试基础设施，正常。
注意：不能为了消灭环而把 `D7/D4` 拆成"每 FR 一个 handler"——那会把信息量推到调用方（见第 7 节）。

---

## 4. 耦合链

### C1 `DP-2 paramsWire` → `FR-2 参数传达` → `DP-9 index.html`
- **位置**：`params.go:116-132`（`paramsWire` 只有 15 个字段）vs `params.go:29-48`（`Params` 有 16 个）vs `index.html:104`（`data-param="deviation"`）。
- **机制**：**契约重复** —— JSON 字段白名单手工维护，`Deviation` 在 `paramsWire` 里不存在，`DecodeParams`（`params.go:143-187`）没有对应分支；全仓 grep `Deviation` 只出现在 `params.go:45-47,66,268`（字段/默认/发射）与 `stream.go`/`manager.go` 的结果镜像里 —— **没有任何写入路径**。
- **维护风险**：前端复选框（`index.html:104`）永远是死的，`Params.Deviation` 恒为 `DefaultParams` 的 `true`（`params.go:66`），`Args` 恒发 `--deviation`（`params.go:268-270`）。真实改动场景：有人为了省 10% 时间加"关闭偏差测量"开关 → 开关早就有了（`index.html:104`），点了没用，然后去查 CLI 的 `--deviation` 实现，白查一天。

### C2 `DP-2 Args()` → `FR-15 preset 语义` → `DP-13 kPresets`
- **位置**：`params.go:259-263` 无条件发 `--adaptivity/--anisotropy/--sharp-edge/--smooth-normal/--edge-scaling`；`cli_args.cpp:614-616` 收到即置 `edgeScalingSet=true`；`cli_args.cpp:136-145` 的 `applyPreset` 五个分支因此**全部为假**，`applyPreset`（调用点 `cli_args.cpp:923`）在 GUI 路径上是空操作。
- **机制**：**契约重复 + 隐式语义**（"preset = 默认值填充器"被 GUI 的显式发送废掉），于是 `app.js:209-212` 必须复制 `cli_args.cpp:114-120` 的数值。
- **维护风险**：把 organic 的 `sharpEdge` 从 60 调到 50（`cli_args.cpp:115`）→ 命令行用户和 e2e 脚本立刻生效，GUI 用户**永远还是 60**（argv 显式覆盖）。同时 `README.md:105` 声称 "picking a preset moves the four knobs to the CLI preset table"，与实现不符。

### C3 `DP-4 Job.state` → `FR-7 SSE` → `DP-9 app.js 终态`
- **位置**：`manager.go:560-588`（六路 switch 定终态）→ `sse.go:62`（`end.state` 读 `Snapshot`）→ `app.js:424-438`（第三次判终态，含自造的 `finished without a result`）。
- **机制**：**状态机分裂 + 隐式顺序**。`manager.go:566` 的 `case snap.Result != nil` 排在 `waitErr != nil`（568）之前。
- **维护风险**：CLI 打印完 `result`、在收尾（写 report、UV 统计）时失败并以非零码退出 → GUI 判 `StateDone`，SSE 发 `end done`，前端放开 Save 并显示 "done in x.xs"，退出码被彻底吞掉。改终态规则必须同时改 manager 的 switch、`sse.go:62` 的终帧、`app.js:424-438` 三处，漏一处就出现"面板说 done、日志说 failed"。

### C4 `DP-4 publish/stop` → `FR-7 SSE` → `DP-4（跨 goroutine 自环）`
- **位置**：`manager.go:209-219`（锁内拷贝 `subs` 列表，**锁外**逐个 `ch <- ev`，满则丢弃）vs `manager.go:159-166`（`stop()` 在锁内 `delete` + `close(ch)`）vs `manager.go:243-252`（`finish` 在锁内清空 `subs` 并 `close`）。`sse.go:35-36` 是唯一 `stop()` 调用点（`defer`）。
- **机制**：**共享可变状态 + 通道所有权倒置** —— 通道的关闭权同时属于发布者（`finish`）与订阅者（`stop`），互锁只有"map 里还在不在"，而发布者的"发送"发生在锁外，map 检查已经过期。
- **维护风险**：作业运行中用户关闭标签页 → `sse.go` 返回 → `defer stop()` 关掉通道；同瞬间 `publish` 正拿着锁外拷贝发一条 `progress` → `send on closed channel`，**整个 GUI 进程 panic 退出**（HTTP 服务与作业一起死）。现有测试抓不到：`server_test.go:312+ readSSE` 总是读到终帧才返回，`manager_test.go:53-72 collect` 的 `defer stop()` 在通道早已关闭后执行。

### C5 `DP-2 Validate` → `FR-4 启动` → `DP-12 CLI 范围`
- **位置**：`params.go:215-238`（`targetQuads 100..2000000`、`edgeScaling 0.01..100` 等 8 条）vs `cli_args.cpp:597-601`（`targetQuads = max(1.0, parsed)`，**无上界**）、`cli_args.cpp:640-641`（`keepIslandFraction` 无校验）；CLI 只对 `--uv-margin/--uv-overlap-target/--feature-deg` 做范围拒绝（`cli_args.cpp:783-805`）。
- **机制**：**单向契约**（GUI 是唯一防线）+ 自创边界。
- **维护风险**：有人把 GUI 上限抬到 5,000,000，以为 CLI 会二次校验 → CLI 照单全收，`src/core` 在 2M 以上耗时/内存失控；反过来若把上限降到 500,000，用户会以为"CLI 不支持大网格"。改这个数字要同步 `params.go:20-21`、`index.html:33`（`data-max`）、`README.md:100`、`manager_test.go:215-216` 四处。

### C6 `DP-1 Workspace 布局` → `FR-9 清理` → `DP-12 CLI 写入协议`
- **位置**：`workspace.go:90-102`（`OutputPath = dir/out-<id>.obj`，`RemoveOutput` 只删这一个名字）vs `src/cli/cli_mesh_io.cpp:504-512`（先写 `path + ".tmp"` 再 rename，见 `cli_mesh_io.cpp:660`；GLB 同款 `933-938`）、`src/cli/main.cpp:165-166`（把 tmp 路径交给 `ProgressSink` 以便异常时 `remove`，`cli_report.cpp:75-77`）。
- **机制**：**跨进程隐式共享目录布局** —— GUI 假设"一个作业一个文件"，CLI 合同是"两个名字"。
- **维护风险**：取消走 `taskkill /T /F`（`proc_windows.go:29`）是强杀，C++ 的栈展开清理（`cli_report.cpp:75-77`）不会执行 → 每个被取消的作业在 `%TEMP%/autoremesher-gui-*/` 里永久留一个 `out-<id>.obj.tmp`；`RemoveOutput`（`workspace.go:97`）与 `Workspace.Close`（105-107，`RemoveAll`）都只在正常退出时兜底。长会话 + 大量取消 = 临时目录缓慢膨胀。

### C7 `DP-3 Discover` → `FR-4 启动` → `DP-12 能力/版本`
- **位置**：`discover.go:102-108`（`isExecutable` 只判"存在且不是目录"，Unix 不查执行位）、`discover.go:111-125`（`--version` 3s 超时、首行即版本、失败只返回空串）、`manager.go:465-468`（只用 `Found` 把门）、`handlers.go:99-101`（`ErrNoCLI` → 503）。
- **机制**：**契约缺失**（没有版本门槛、没有 `--json` 能力探测）。
- **维护风险**：`--cli` 指到任意 exe（或未置执行位的脚本）→ `Found=true, Version=""`，UI 显示 "CLI found"；点 Run 后失败于 `manager.go:514-519`，报 "failed to start …: permission denied"；版本过旧的 CLI 不认 `--exact-target-quads` 时 CLI 侧 `unknown option`（`cli_args.cpp:899-901`）→ 退出码 1，GUI 归因为 "CLI exited with status 1"（`manager.go:568-577`）。**降级只覆盖"完全找不到"**，不覆盖"找错/太旧"。

### C8 `DP-7 handleCancel` → `FR-5 取消` → `DP-4 cancelling 标志`
- **位置**：`handlers.go:137-146`（先 `Snapshot().State` 判态，再 `Cancel`，然后无脑回 `{"cancelled":true}`）vs `manager.go:262-276`（`cmd == nil` 时**静默 return nil**：此时 `cancelling` 已置 true，进程却还没起）vs `manager.go:544-559`（`cancelling` 一旦为真，收尾强制 `StateCancelled`）。
- **机制**：**隐式顺序 + 共享可变状态** + 两处对"取消成功"的定义不同。
- **维护风险**：用户点 Cancel 的瞬间正好落在 `Start` 返回与 `cmd.Start()` 之间（`manager.go:482` 起 goroutine，`514` 才 Start）→ handler 回 "cancelled:true"，前端显示 "cancel requested"，作业**照跑到底**。反向场景：`taskkill` 不存在、`Process.Kill` 也失败 → 500，但 `cancelling` 已置位；CLI 随后成功产出 `result`，`run` 仍在 555-558 判 `cancelled` 并丢弃 `Result`（`publish` 已把它写进 `j.result`，`manager.go:193-204`），前端 Save 灰掉，产物躺在磁盘上却点不到。

---

## 5. 信息公理坏味道

### 5.1 隐含前置条件（6 条）
1. `inputId` 必须已由**同一进程内**的 `Workspace.Save` 写入 `inputs`（`workspace.go:75-78` ↔ `manager.go:456-459`）——重启 GUI 后旧 id 一律 `ErrUnknownInput`。
2. `Start` 前必须 `Found`（`manager.go:465`），否则 `ErrNoCLI` 与参数错误共用一条 400/503 通道（`handlers.go:93-113`）。
3. 下载前必须让 CLI 的 rename 完成（`cli_mesh_io.cpp:660`）——`handleModel` 不查作业状态，只 `os.Open`（`handlers.go:159-163`），靠"文件不存在"兜底。
4. `EventSource` 不能带 header，令牌必须走 query（`README.md:69`、`app.js:13`、`server.go:81-85`）。
5. 静态资源要求 embed 树里存在 `web` 目录（`server.go:119`，`fs.Sub` 失败直接 `panic`）。
6. `--version` 必须能"不带 `--input` 单独运行并退出 0"（`cli_args.cpp:584-588` 早于 `options->input.empty()` 的强制检查 `916-919`），否则探测拿到的是 usage 首行。

### 5.2 隐式调用顺序（5 条）
1. `initParams()` 必须在 `boot()` 的 `fetch('/api/info')` 之前（`app.js:597-600`），否则 `params` 表为空、`collectParams` 只发 `inputId`（`app.js:235-239`）。
2. `attach(jobId)` 必须在 `/api/run` 返回之后（`app.js:364-367`）；作业后端的 `history` 负责补回放（`manager.go:146-153`），顺序错了就静默丢事件。
3. `setCmd` 必须先于任何 `Cancel` 才有意义（`manager.go:284-288,272-274`）——见 C8。
4. `evict()` 必须在 `m.mu` 解锁之后（`manager.go:476-482`，注释 424-426 自己承认"会碰文件系统"）。
5. `finish` 必须晚于终态事件的 `publish`（`manager.go:541-551`），因为 `publish` 是唯一写 `j.result` 的地方，而 `finish` 的 switch 依赖它（`manager.go:566`）。

### 5.3 配置开关数（实测计数）
- GUI 进程级 flag：**6**（`main.go:26-32`：`-cli -no-open -port -addr -version -max-jobs`）。
- `Args()` 每次固定发 **13** 个 flag，另加最多 **6** 个布尔开关（`params.go:253-285`）。
- Web 面板可调：**15**（`index.html:33-104` 的 15 个 `data-param` 行）。
- CLI 侧 `arg == "--…"` 分支：**70** 处（`cli_args.cpp` 全文 grep）。GUI 覆盖 15/70 ≈ **21%**。
- preset 机制的条件分支：**5**（`cli_args.cpp:136-145`），在 GUI 路径上全部恒假 → 2 个 preset × 5 个 knob = **10** 个数值由 `app.js:209-212` 承担（其中 4 个在 GUI 里还有自己的默认值，`params.go:53-60`）。
- 环境变量：**2**（`fakecli:75,112`：`FAKE_DELAY_MS`、`FAKE_MODE`，仅测试）。
- 能表达但语义无效的参数：**1**（`deviation`，见 C1）；能表达但无法下发的取值：**1**（`exactTargetQuads=false`，见第 5b 节 Q2）。

### 5.4 共享可变状态（按锁清算）
- `Job.mu` 一把锁保护 **18** 个字段（`manager.go:72-90`：id/params/inputPath/outputPath/command/cmd/state/progress/status/errMsg/result/started/finished/history/subs/cancelling/done/clock）——god-lock：`Snapshot()` 与 `Cancel()` 争同一把锁，测试注入的 `clock` 与生产状态混在一起（`manager.go:172` 在锁外读 `j.clock()`）。
- `Manager.mu` 保护 **8** 个字段（`manager.go:302-310`），其中 `jobs`（map）与 `order`（切片）是双结构，必须成对维护（`manager.go:409-419`）。
- `Workspace.mu` 保护 1 个 map（`workspace.go:30`）。
- **跨进程**共享状态：同一个平铺临时目录里有 3 个命名空间 —— 上传 `<id>-<name>`（`workspace.go:58`）、输出 `out-<id>.obj`（`workspace.go:90-92`）、CLI 暂存 `out-<id>.obj.tmp`（`cli_mesh_io.cpp:507`）。GUI 只知道前两个。
- 同一份数据的两处写入：`j.result`（`manager.go:193-204`）与 `j.errMsg/status`（`manager.go:205-208,228-242`）都可被 `publish` 与 `finish` 分别改写；`finish` 里 `233-235` 的分支与 `230-232` 重复（死代码）。

### 5.5 异步/并行边界
- goroutine：`manager.run`（`manager.go:482`）、stderr 扫描（`manager.go:525-536`）、`httpSrv.Serve`（`main.go:114`）、浏览器拉起（`main.go:117-123`）、每条 SSE 连接一个 handler goroutine（`sse.go:13`）。共 **4 个常驻 + N 个按连接**。
- 通道关闭者 **2** 个（`manager.go:164`、`manager.go:251`）→ C4 的 panic 路径；发布者在锁外发送（`manager.go:214-219`）。
- 订阅缓冲满即静默丢弃（`manager.go:215-218` 的 `default:`），没有计数器/日志，慢客户端会"看起来卡住"。
- **作业超时：0 处**。GUI 内只有 2 个时限：发现探测 3s（`discover.go:112`）、停机等待 5s（`manager.go:610`）。`exec.Command`（`manager.go:496`）不带 context ⇒ 一个卡死的 CLI 会让 `ErrBusy`（`manager.go:461-464`）永久成立。
- 进程树语义两平台两实现（`proc_windows.go:24-33` vs `proc_other.go:18-26`），Windows 路径依赖外部 `taskkill` 存在。

### 5.6 契约重复份数
| 契约 | 份数 | 位置 |
|---|---|---|
| 参数默认值 | **5** | `params.go:51-68`、`index.html:33-104`（`data-default`）、`README.md:98-111`、`src/cli/cli_internal.h:73-103`、`docs/cli-protocol.md:13-45` |
| 取值范围 | **4** | `params.go:19-25`、`index.html:33-104`（`data-min/max/step`）、`README.md:100-111`、`manager_test.go:207-241` |
| 事件 schema | **5** | `cli_report.cpp:104,116,130` + `main.cpp:149-160,641-731`、`stream.go:12-41`、`fakecli:125-179`、`docs/cli-protocol.md:60-70`、`app.js:398-442` |
| preset 数值表 | **2** | `cli_args.cpp:114-120`、`app.js:209-212` |
| 进度节流率 | **2** | CLI 侧 40ms（`cli_report.cpp:92-94`）、GUI 侧 25/s（`stream.go:61`） |
| 终态判定 | **4** | `manager.go:560-588`、`sse.go:62`、`app.js:424-438`、CLI 退出码（`cli_args.cpp:899-901` 等） |
| OBJ 解析/计数 | **4** | `workspace.go:131-156`、`viewer.js:59-109`、`fakecli:182-198`、`src/cli/cli_mesh_io.cpp`。口径已不一致：五边形面在 `workspace.go:147-152` 记 3 个三角形，在 `viewer.js:89` 里 `quads` 不增；于是上传卡片显示 "tri"、预览日志显示 "faces/quads"（`app.js:297-298` vs `app.js:511-512`）两套数字并排出现。 |

---

## 5b. 七个定向问题的直答

**Q1 参数个数 / 新增一个参数要改几处。**
`Params` = **16** 字段（`params.go:30-47`，含 `InputID`，算法旋钮 15 个）；`paramsWire` = **15**（`params.go:117-131`，**缺 `Deviation`**）；`DefaultParams` 显式赋值 **10** 个字段（`params.go:52-67`），其余 6 个靠零值（`InputID=""`、`KeepIslandFraction=0`、`WeldPatches/LegacyHoles/ProjectedCaps/LocalRemesh=false`）——零值恰好等于 CLI 默认，属"运气正确"。
新增一个参数（以 CLI 已有、GUI 未暴露的 `--max-aspect` 为例）的完整触点：
1. `params.go` 的 `Params` 字段（+json tag）；2. `paramsWire` 字段；3. `DecodeParams` 分支；4. `DefaultParams` 默认值；5. `Validate` 范围；6. `Args` 发射；7. `index.html` 一行（`data-min/max/step/default`）；8. `app.js:209-212`（若属 preset 四旋钮）；9. `README.md:98-111` 表；10. `docs/cli-protocol.md` GUI 章节；11. `manager_test.go:243-267` 的 argv 断言（事实上是门槛）。
CLI 侧若 flag 已存在 = 0 处；否则再加 5 处：`cli_internal.h` 字段、`cli_args.cpp` 解析分支、usage 文本、`main.cpp` 接线、`result` JSON 回显。
**结论：10 处（跨 Go / HTML / C++ / Markdown 四种载体），加 1 处测试断言共 11 处；CLI 未支持时 15 处。** 三重定义已实际导致 1 次漏改（`Deviation`）。

**Q2 `Args()` 的无类型边界把哪些失败推到运行期。**
边界是 `[]string`（`params.go:252`），值一律 `formatFloat('g',-1)`（`params.go:247-249`），CLI 侧用 `number()` 重新解析（如 `cli_args.cpp:614-616`）。被推后的失败模式：
(a) **取值越界** —— GUI 是唯一防线（C5），CLI 对 8 个数值不做范围拒绝；
(b) **取值组合** —— `--legacy-holes` 在 CLI 里映射到 `gradedHoles=false`（`cli_args.cpp:648-649`），名字与语义错位，GUI 无从校验；
(c) **无法表达的取值** —— `exactTargetQuads=false` 无 flag 可发；
(d) **未知 flag** —— CLI 直接 `unknown option` + exit 1（`cli_args.cpp:899-901`），GUI 归因为通用失败（`manager.go:568-577`）；
(e) **默认值语义漂移** —— GUI 用"零值 + 不发 flag"表达默认，CLI 默认在 `cli_internal.h:73-103`，二者无机械绑定。
三处交叉核对：
- **edge-scaling**：GUI 1.0（`params.go:60`）= CLI 1.0（`cli_internal.h:82`）一致；但 GUI 无条件发送（`params.go:263`）⇒ `edgeScalingSet=true`（`cli_args.cpp:616`）⇒ `applyPreset` 该分支永不生效（`cli_args.cpp:144-145`）。
- **exactTargetQuads**：GUI 默认 true（`params.go:65`）= CLI 默认 true（`cli_internal.h:93`）一致；但 `Args` 只在 true 时 append（`params.go:271-273`），CLI 的 `--legacy-target-quads`（`cli_args.cpp:634-635`）GUI 从不发 ⇒ **取消勾选（`index.html:84`）是 no-op**；`docs/cli-protocol.md:120-122` 也只说"两边都不带 flag 时一致"，没说 GUI 能关。
- **deviation**：GUI 默认 true（`params.go:66`）≠ CLI 默认 false（`cli_internal.h:103`、`docs/cli-protocol.md:17`）方向相反；叠加 C1 无法解码 ⇒ **恒为 true、恒发 flag、无法关闭**。另外 `manager.go:51-52` 的注释"Deviation is present when the run asked for it"与 CLI 行为不符：`main.cpp:710` 无条件输出 deviation 块，`--deviation` 只控制 printf 那行（`main.cpp:775`）。

**Q3 作业生命周期 / 取消 / 清理与 SSE 的状态共享。**
子进程由 `Job` 持有（`manager.go:78,284-288`），`Manager` 只持有 `jobs/current`（`301-311`）；锁序固定 `Manager.mu → Job.mu`（`manager.go:461`、`592-597`），无死锁。
取消：`handlers.go:137-146` → `manager.go:592-598` → `Job.Cancel`（`262-276`）→ `killTree`。**没有超时**（第 5.5 节），**没有取消确认**（回 200 即算成功，C8）。
清理：`Close` = Cancel + 等 ≤5s + `RemoveAll`（`manager.go:601-617`），错误被 `main.go:71` 丢弃；`.obj.tmp` 不在清理集合（C6）。
SSE 与作业共享可变状态：`sse.go:35` 订阅 `Job` 的通道，`sse.go:62` 读 `Snapshot`；状态机本身是 `Job.state` 单点（`manager.go:228`），但**终态被四处各自推导**（C3），handler 另外产出第二个断言 `"cancelled":true`（`handlers.go:146`）。**是**：一个作业的"看起来完成"需要 `Job.finish`（状态）与 SSE 终帧（`sse.go:62`）同时正确，二者读同一份 Snapshot 但时序不同（终帧在流结束时才算），再加前端第三次判态。

**Q4 discover.go 如何发现/校验/降级。**
顺序：`--cli` → 可执行文件同级 → `exe/dist`、`exe/..`、`exe/../dist`、`exe/../..` → `cwd`、`cwd/dist` → `PATH`（`discover.go:41-63,76-95`）。校验只有两条：文件存在且非目录（`102-108`）、`--version` 3s 内能跑（`111-125`）。二进制契约（版本门槛、`--json` 支持、事件 schema 版本）**一条都没校验**。降级：`Found=false`（`99`）→ 控制台提示（`main.go:102-104`）→ `/api/info` 每次调用复探（`handlers.go:30-37`，`Rediscover` 失败时保留旧值，`manager.go:343-349`）→ `/api/run` 503（`handlers.go:99-101`）。"找到了但不对"没有降级路径（C7）。

**Q5 paths.go + 路径隔离 / 共享工作目录假设。**
`paths.go` 是**死代码**：全仓 grep `resolveDir|withinRoots|isWithin` 只命中 `paths.go` 与 `paths_test.go`；没有 `/api/fs` 路由（`server.go:54-62` 只有 6 条），也没有 `roots` 的来源（注释 `paths.go:11-23` 自称 "future file browser"）。真实隔离只有一条：`os.MkdirTemp("", "autoremesher-gui-")`（`workspace.go:35`），上传与输出**同目录**（`workspace.go:58,90-92`）。**存在** GUI 与 CLI 共同假设的布局：①输出名 `out-<id>.obj`；②CLI 会在同目录多写一个 `.tmp`（C6）；③GUI 从不清理 uploads（`workspace.go:97` 只删输出，`Close` 靠 `RemoveAll`）。另外 `sanitizeName` 保留任意扩展名（`workspace.go:109-128`），`handlers.go:62-69` 也不校验扩展名 ⇒ 非 OBJ 直到 CLI 侧才失败；`scanOBJ` 不检查 `sc.Err()`（`workspace.go:139-156`），超长行的计数是静默截断的。

**Q6 HTTP 边界与 job 层的分层。**
方向正确：`server → job` 单向，`job` 不 import `server`；错误语义用 sentinel 传（`manager.go:24-29` ↔ `handlers.go:96-104`）。不清晰之处：
(a) `handleCancel` 自己实现了一段状态机（判态 → 取消 → 断言 `cancelled:true`，`handlers.go:137-146`），与 `Job.finish` 的终态定义并行；
(b) `handleModel` 直接 `os.Open` 作业输出路径、不查状态（`handlers.go:159-163`），文件系统就绪性外包给 CLI 的 rename；
(c) `handleRun` 回显 `j.Snapshot().Command`（`handlers.go:116`）——把 job 的内部表示当响应契约；
(d) `handlers.go:105-112` 的 `default` 分支与 `RangeError` 分支都写 400，区分无意义（死分支）；
(e) `handleUpload` 绕过 Manager 直接 `s.mgr.Workspace().Save`（`handlers.go:75`），上传配额/类型策略无处安放。
没有"反向依赖"，但有"层间透传"：作业状态、命令数组、输入文件名三样内部表示都直接出现在 HTTP 响应里。

**Q7 前端是否第三份参数真相。**
**是**，而且是第三、第四、第五份：①`index.html:33-104` 的 `data-min/max/step/default`（15 行）；②`app.js:158-201` 的 clamp/snap 逻辑（`data-type="log"` 的对数滑块换算只存在于前端，`app.js:161-170`，服务端不知道 `targetQuads` 是对数刻度）；③`app.js:209-212` 的 PRESETS 表（= CLI `kPresets` 的副本）；④`README.md:98-111`；⑤`src/cli/cli_internal.h:73-103`。
进度**不是**重复真相：前端只镜像（`app.js:248-252`），真值在 `Job.progress`（`manager.go:183-185`，且 `publish` 只允许单调递增）。但**终态**是重复的（C3）；校验责任事实上被劈成两半：clamp 只在 blur 时生效（`app.js:190-201`），输入框里留 `5` 且不 blur 会把 5 发给服务端 → 400 "targetQuads must be between 100 and 2000000"（`params.go:215-217`）。

---

## 6. 反证与待核实

### 我试图证伪但失败的假设
1. **"`Deviation` 只是文档没同步，前端其实能关"** —— 失败。`paramsWire`（`params.go:116-132`）无字段、`DecodeParams`（143-187）无分支，全仓 `Deviation` 无写入点。是功能缺失。
2. **"`exactTargetQuads=false` 会发 `--legacy-target-quads`"** —— 失败。`Args` 只有正向 append（`params.go:271-273`）；该 flag 在 CLI 存在（`cli_args.cpp:634`）但 GUI 从不发。
3. **"preset 由 CLI 生效，前端只是移动滑块（`README.md:105` 的说法）"** —— 部分失败。`applyPreset` 的 5 个 `!…Set` 条件（`cli_args.cpp:136-145`）在 GUI 路径上恒假，语义实际由 `app.js:209-212` 承担。
4. **"paths.go 被某个隐藏路由使用"** —— 失败。grep 只命中 `paths.go` / `paths_test.go`；`server.go:54-62` 无 `/api/fs`。
5. **"死参数/双状态机会被测试抓到"** —— 失败。`go vet ./...` 干净、`go test ./...` 全绿（internal/job 12.07s、internal/server 5.32s，go1.27.0/windows-amd64）。原因：fakecli **无条件**输出 deviation（`fakecli:172-179`），恰好把 C1 钉成"正常"；`manager_test.go:116-118` 反而断言 deviation 必须存在；`TestParamsArgs`（243-267）只断言 `--deviation` 出现，从不断言它能缺席。
6. **"作业有超时"** —— 失败。`gui/` 内无任何作业 deadline；`exec.Command`（`manager.go:496`）不带 context。
7. **"e2e-smoke.sh 会覆盖参数通路"** —— 失败。它只发 `{"inputId":…,"targetQuads":500}`（`e2e-smoke.sh:46`），其余全靠默认值，且只 grep `result|end`（53），不看 argv、不看 deviation。

### [待核实] 的矩阵单元
- **FR13 × D1**：`Workspace.Close` 在 Windows 上遇到仍被 CLI 占用的文件会失败（`workspace.go:105-107`），而 `main.go:71` 丢错。**要看**：`manager.go:606-614` 的 5s 是否覆盖 `taskkill` 的实际返回时机；需在 Windows 上实测"运行中 Ctrl+C"（本次只读代码，未实测）。
- **FR8 × D12**：`.tmp` → 正式文件的 rename 在 Windows 上是否重试（`cli_mesh_io.cpp:476-488` 的注释提到同名覆盖失败），强杀瞬间是否可能留下半个正式文件。**要看**：`cli_mesh_io.cpp:470-495` 全文 + `640-670` 的收尾。
- **FR6 × D14**：`fakecli:44-53` 把未知 `--x` 当 value flag 吞掉，可能掩盖 flag 拼写错误或造成 argv 错位。**要看**：是否值得给替身加"未知 flag 即 fatal"（当前不影响结论）。
- **FR11 × D9**：`style.css`（395 行）未逐行审；若其中含 `[data-param]` 相关状态（禁用态/隐藏态），会再多一份口径。**要看**：`style.css` 里 `data-param` / `input[type=` 选择器（本次只读了 1-12 行的变量表）。

---

## 7. 本层 Top-3 重构候选

### R1（Top-1）把"作业状态与订阅通道"收敛为单一所有者
- **消除的耦合链**：C4（panic）、C3（四处终态）、C8（取消的两种定义）——即 `DP-4` 六条扇出里最危险的 3 条。
- **引入什么解耦 DP**：`Job` 成为唯一状态权威，对外只暴露两样东西：①不可变 `Snapshot`；②单向下发的 `<-chan Event`，**通道只由 `Job` 的收尾路径关闭**（取消订阅改为向 Job 发一个 close 请求、由 Job 在锁内 delete+close；或每订阅者一个 `done` 通道 + `select`，永不 close 客户端可见的通道）。取消改为 `Cancel() (accepted bool)`，把"是否真的在跑"变成返回值；`cancelling` 粘性标志换成 `context` + `sync.Once` 收尾，终态只由 `finish` 一次写定；前端删掉第三处判态（`app.js:424-438` 只渲染 `e.state`）。
- **MVP 边界**：只改 `gui/internal/job/manager.go`（`Subscribe/stop/publish/finish/Cancel`）、`gui/internal/server/handlers.go:120-147`、`gui/internal/server/sse.go:35-36,58-76`、`gui/web/app.js:424-438`。**必须不动**：`Snapshot/Result/Event` 的 JSON 字段名（`manager.go:44-68`、`stream.go:12-41`）、HTTP 状态码语义（`handlers.go:96-111`）、`Params/Args`。
- **回归怎么验**：①现有 `go test ./internal/job ./internal/server` 仍全绿（含 `TestManagerSecondJobRejectedAndCancelled`、`TestConflictAndCancel`）；②新增 `TestSubscribeWhileRunningThenStop`：起 `FAKE_DELAY_MS=500` 的作业，`Subscribe` 后立刻 `stop()`，循环 200 次，`go test -race` 不得 panic/报 race；③新增 `TestCancelBeforeCmdStart`：断言 `Cancel` 在 `cmd==nil` 时返回 `accepted=false`，或作业终态与 `/api/cancel` 的答复一致；④`bash docs/e2e-smoke.sh` 仍打印 `end state`。

### R2 参数单一真相（表驱动 + 生成/断言）
- **消除的耦合链**：C1（`Deviation` 死参数）、C2（preset 表副本）、C5（范围自创）——`DP-2` 的全部 5 条扇出。
- **引入什么解耦 DP**：一个 `ParamSpec` 表（name / json 键 / CLI flag / 类型 / 默认 / 范围 / 是否开关 / 是否 preset 旋钮），从它派生 `paramsWire` 字段集合、`DecodeParams`、`Validate`、`Args`，以及一个由测试强制对齐的 HTML `data-*` 契约。preset 数值**不再复制**：GUI 只发 `--model-type` 与"用户改过的旋钮"，其余不发送，让 `applyPreset`（`cli_args.cpp:131-146`）恢复生效——把 C2 从"副本同步"改成"让 CLI 独占"。
- **MVP 边界**：新增 `gui/internal/job/paramspec.go`，重写 `params.go` 内部；改 `app.js:209-212`（删表，或改为从 `/api/info` 取 preset 表）与 `index.html` 的 `data-*`（由测试守护而非手改）。**必须不动**：`Params` 的导出字段名与 json tag、`/api/run` 报文形状、`Validate` 的错误文案（`server_test.go:301-303` 断言错误里含字段名）。
- **回归怎么验**：①新增 `TestEveryParamJSONRoundTrip`：对每个 spec 构造最小 JSON → `DecodeParams` → 断言 `Args` 含对应 flag 且值可回读；②新增 `TestHTMLParamsMatchSpec`：读 `web/index.html` 断言 `data-param` 集合 = spec 集合、`data-min/max/default` 与 spec 一致（这条就是 C1/C5 的永久防线）；③`TestDeviationCanBeDisabled`：`{"deviation":false}` → argv **不含** `--deviation`；④`TestPresetNotOverridden`：只发 `--model-type hard-surface` 时 argv 不含四个旋钮。

### R3 跨进程契约的防腐层（CLI 描述对象 + 写入契约）
- **消除的耦合链**：C6（`.tmp` 泄漏）、C7（找到错/旧二进制无降级），以及 `DP-12/DP-13` 对 GUI 的隐式渗透（GUI 完全不知道 `presets/scan-shell.json` 这类 `--preset-file` 的存在：`grep -r preset gui/` 只命中 README 与 `app.js`）。
- **引入什么解耦 DP**：把 `CLIInfo` 扩成"CLI 描述"：`Path/Version/SchemaVersion/Capabilities{json,verbose,presetFile,glb}/Artifacts(out, out.tmp)`；`Discover` 用一次 `--version` + 一次 `--help`（或 `--check-only` 的 `advice` 块，`docs/cli-protocol.md:130`）填充它；`Workspace` 增加 `Artifacts(jobID)` 返回**全部**候选文件名（含 `.tmp`），`RemoveOutput` 与驱逐改用它；版本低于下限时 `/api/info` 报 `found=true, usable=false, reason=…`，`/api/run` 在启动前拒绝，而不是等 exit 1。
- **MVP 边界**：`discover.go`（新增能力字段与探测）、`workspace.go:90-102`、`manager.go:427-434`、`handlers.go:25-45`。**必须不动**：`CLIInfo` 已有字段 `path/found/version/source`（`discover.go:14-19`，`README.md:79` 与 `app.js:608-613` 依赖）；`Args()` 不新增未知 flag（老 CLI 会 `unknown option` 退出，`cli_args.cpp:899-901`）。
- **回归怎么验**：①`TestDiscoverReportsCapabilities`（对 fakecli：`--version` 首行 = `autoremesher 1.9.0-fake (fakecli)`，`fakecli:89`）；②`TestEvictRemovesStagingFile`：手工放一个 `out-<id>.obj.tmp`，驱逐后必须消失；③`TestRunRejectsUnusableCLI`：`CLIInfo.Path` 指向一个非 exe 文件时 `/api/run` 必须 503 且文案点名"不可用"而非 "exited with status 1"；④现有 `TestInfoAndStaticPage`（`server_test.go:144-185`）断言 info 字段仍在。

---

### 附：可复现命令
```powershell
cd E:/AI/autoremesher/gui; go vet ./...; go test ./...   # 全绿：job 12.07s / server 5.32s（go1.27.0 windows/amd64）
cd E:/AI/autoremesher; git rev-parse --short HEAD           # 2586725
```
关键 grep：`arg == "--`（70 处）、`resolveDir|withinRoots|isWithin`（仅 paths.go/paths_test.go）、`Deviation`（无写入点）、`type.{1,8}(result|start|report|error)`（CLI 事件字面量 4 处）。
