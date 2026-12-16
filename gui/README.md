# autoremesher-gui

The Qt-free desktop GUI for AutoRemesher. A single pure-stdlib Go binary that
serves a local web UI on loopback and drives the headless `autoremesher.exe`
through the JSON-lines protocol documented in `docs/cli-protocol.md`.

```
autoremesher.exe      headless CLI (C++, no Qt)  — owns the remeshing core
autoremesher-gui.exe  this program (Go)          — spawns the CLI per job
```

## Build

Go 1.27, standard library only (no modules to download, builds offline):

```bash
cd gui
go build -o dist/autoremesher-gui.exe ./cmd/autoremesher-gui   # Windows
go build -o dist/autoremesher-gui     ./cmd/autoremesher-gui   # Linux/macOS
```

Quality gates:

```bash
gofmt -l .              # must print nothing
node --check web/*.js   # syntax-check the browser scripts (see Web UI style)
go vet ./...            # must be clean
go test ./...           # unit + manager + HTTP smoke tests
```

## Run

```bash
autoremesher-gui.exe --cli ..\dist\autoremesher.exe
```

| flag | default | meaning |
|---|---|---|
| `--cli PATH` | discovery | path to the headless `autoremesher` executable |
| `--port N` | `0` | listen port, `0` picks a free one |
| `--addr IP` | `127.0.0.1` | bind address; loopback only, anything else is rejected |
| `--no-open` | off | do not open the browser |
| `--max-jobs N` | `32` | finished jobs kept in memory; beyond that the oldest finished job is dropped, together with its result file. A running job is never dropped, so the live count can briefly exceed N |
| `--job-timeout DUR` | `4h` | wall-clock budget of one CLI run; on expiry the process tree is killed and the job ends as failed |
| `--version` | | print the GUI version and exit |

The console prints the session URL, which contains a random token:

```
url   http://127.0.0.1:18080/s/1f3c.../
```

## CLI discovery order

1. `--cli PATH`
2. next to the GUI executable (`autoremesher.exe`)
3. `<exe dir>/dist`, `<exe dir>/..`, `<exe dir>/../dist`, `<exe dir>/../..`
4. the current working directory and `<cwd>/dist`
5. `PATH` lookup for `autoremesher`

If nothing is found the UI still starts and shows "CLI not found"; `/api/info`
re-probes on every call, so dropping the CLI next to the GUI fixes it without a
restart.

## Session token

16 random bytes, hex encoded, generated at start. The UI is served under
`/s/<token>/`; every `/api/*` call must carry the token as

* `X-AR-Token: <token>` header, or
* `?token=<token>` (used by `EventSource`, which cannot set headers), or
* the `ar_token` cookie.

Missing or wrong token → `401`. A wrong token in the static path → `404`.

## HTTP API

| method | path | body / query | response |
|---|---|---|---|
| GET | `/s/<token>/` | | embedded UI |
| GET | `/api/info` | | `{cli:{path,found,version,source}, version, platform, cpus}` |
| POST | `/api/upload` | multipart `file` (also accepts `model`) | `{id,name,path,size,vertices,faces,triangles}` |
| POST | `/api/run` | JSON params | `{jobId, command}`; `409` if a job is running |
| GET | `/api/events?job=ID` | | SSE stream, `data: {json}\n\n` |
| POST | `/api/cancel` | `{jobId}` | `{cancelled:true,jobId}`; a job that already finished answers `{cancelled:false,state}` |
| GET | `/api/model?job=ID` | | result OBJ, `application/octet-stream` |
| GET | `/api/diagnostic?job=ID` | | heatmap sidecar `<stem>_diag.json` as `application/json`; `404` when the run passed `--export-diagnostic none` or the file is gone |

A `result` frame carries the counts plus the three blocks the summary needs:
`budget` (requested / predicted / delivered, both errors and the `withinToleranceBasis`
that says which one the run was judged on), `diagnostics` (fallback islands, inferred
charts, refused islands, the lowest cover coverage) and `symmetry`
(`planeEstimate`, `planeExplicit`, `matchPct`). `web/app.js` renders only the ones
with something to say; everything under `ignoredResultKeys` in
`internal/job/report_coverage_test.go` is deliberately not mirrored, with the reason.

SSE frames are plain `data:` lines whose JSON always has a `type`:
`start`, `progress`, `log`, `report`, `result`, `error`, and a final
`{"type":"end","state":"done|failed|cancelled"}` before the stream closes.
Reconnecting replays the retained tail (last 2000 events), so a refreshed tab
still shows the run.

Only one job runs at a time; a second `/api/run` gets `409`. Cancel kills the
whole process tree (`taskkill /T /F` on Windows, process group `SIGKILL`
elsewhere). Closing the browser or losing the SSE connection never kills a job.

## Parameters (server side validation)

`internal/job/params.go`'s `knobs` table is the only list: each row carries the
body key, the CLI flag it becomes, the decode kind, the server default and the
range.  This table mirrors it; `params_test.go` and `params_form_test.go` fail
when the page, the table or `docs/cli-contract.json` drift apart.

| name | flag | range | default |
|---|---|---|---|
| `inputId` | — | id returned by `/api/upload` (body only) | — |
| `targetQuads` | `--target-quads` | 100 … 2,000,000 | 20000 |
| `adaptivity` | `--adaptivity` | 0 … 1 | 0.5 |
| `anisotropy` | `--anisotropy` | 0 … 1 | 0 |
| `sharpEdge` | `--sharp-edge` | 0 … 180 | 60 |
| `smoothNormal` | `--smooth-normal` | 0 … 180 | 0 |
| `edgeScaling` | `--edge-scaling` | 0.01 … 100 | 1 |
| `keepIslandFraction` | `--keep-island-fraction` | 0 … 1 | 0 |
| `modelType` | `--preset` | `organic` / `hard-surface` | organic |
| `symmetry` | `--symmetry` | `off` / `x` / `y` / `z` | off |
| `symmetryMode` | `--symmetry-mode` | `mirror` / `check` / `snap` / `soft-snap` / `pre-mirror` | mirror |
| `symmetryPlane` | `--symmetry-plane` | −1e6 … 1e6 | 0 |
| `symmetryTolerance` | `--symmetry-tolerance` | 0 … 1 | 0.002 |
| `threads` | `--threads` | 0 … 256 (0 = all) | 0 |
| `deviation` | `--deviation` | bool | **on** (the CLI measures output-to-input distance; the stats panel shows mean/p95/max) |
| `exactTargetQuads` | `--exact-target-quads` | bool (off sends `--legacy-target-quads`) | **on** (a target slider that lands 30% low reads as a bug) |
| `weldPatches` | `--weld-patches` | bool | off |
| `legacyHoles` | `--legacy-holes` | bool | off |
| `projectedCaps` | `--projected-caps` | bool | off |
| `localRemesh` | `--local-remesh` | bool | off |
| `upsampleSmooth` | `--upsample-smooth` | bool | off |
| `upsampleLevels` | `--upsample-levels` | 1 … 4 | 2 |
| `upsampleMode` | `--upsample-mode` | `loop` / `phong` | loop |
| `transferSkin` | `--transfer-skin` | bool (off sends `--no-transfer-skin`) | **on** |
| `uvPackByMaterial` | `--uv-pack-by-material` | bool | off |
| `uvPaddingPx` | `--uv-padding-px` | 0 … 64 | 0 |
| `uvRelax` | `--uv-relax` | 0 … 64 | 0 |
| `bakeRes` | `--bake-res` | `512` / `1024` / `1536` / `2048` / `4096` | 2048 |
| `bakeTextures` | `--bake-textures` | bool | off |
| `bakeNormal` | `--bake-normal` | bool | off |
| `bakeOrm` | `--bake-orm` | bool | off |
| `bakeHeight` | `--bake-height` | bool | off |
| `bakeId` | `--bake-id` | bool | off |
| `exportDiagnostic` | `--export-diagnostic` | `none` / `deviation` / `uv-stretch` / `valence` / `all` | none |
| `diagnosticPalette` | `--diagnostic-palette` | `viridis` / `turbo` | viridis |
| `lods` | `--lods` | budget list, e.g. `50%,25%` or `2000,1000` | empty (no LODs) |
| `minRemeshFaces` | `--min-remesh-faces` | 0 … 100,000,000 | 0 |

`symmetryMode` / `symmetryPlane` / `symmetryTolerance` are only sent when
`symmetry` is not `off`; `upsampleLevels` / `upsampleMode` need
`upsampleSmooth`; `diagnosticPalette` needs `exportDiagnostic`.  Out-of-range
values are rejected with `400` and a message that names the field.

## Keybindings

| key | action |
|---|---|
| `Ctrl+Enter` | run |
| `Esc` | cancel the running job |
| `W` | cycle shaded / shaded+wire / wire |
| `O` | open the file picker |
| `D` | save the result OBJ |
| `L` | collapse / expand the log |
| `F` | re-fit the camera |
| drag | orbit |
| wheel | zoom |
| double click | reset the view |

## Layout

```
gui/
  go.mod
  assets.go                     go:embed of web/
  cmd/autoremesher-gui/main.go  flags, listener, browser launch
  internal/job/                 discovery, params, stream parser, manager, workspace
  internal/server/              HTTP handlers, SSE, token guard, static embed host
  internal/testutil/            builds the fake CLI for tests
  internal/testdata/fakecli/    protocol stub (progress / result / error paths)
  web/                          index.html, style.css, app.js, viewer.js
  dist/autoremesher-gui.exe     built binary
```

## Web UI style

The files under `web/` are served straight from the embedded filesystem, with no
build step, bundler, or package manager in front of them:

* Hand-written ES5 only: `var` and `function`, no `let`/`const`, arrow functions,
  template literals, classes, or `import`/`export`.
* Wrap each file in an IIFE plus `'use strict'`.
* Shared logic stays dual-mode: attach the API to a browser global (for example
  `window.Params`) and also assign `module.exports` when Node loads the file, so Go
  tests can exercise pure logic with `node -e`.
* Keep DOM-free maths and formatting in pure functions and move them into their own
  file (see `params.js`, `stats.js`, `heatmap.js`) so `go test` can pin them down.
* `node --check web/*.js` is part of the registered `gui` gate. The CI checks job
  installs Node with `actions/setup-node`; locally a missing `node` prints a SKIP
  notice for that step, while under CI (`CI`/`GITHUB_ACTIONS`) it fails the gate
  instead of passing without checking.

## Tests

```bash
cd gui
go test ./...            # all packages
go test ./internal/job -run TestThrottle -v
go test ./internal/server -run TestConflictAndCancel -v
```

`internal/job` covers the JSON-lines parser and the 25/s progress throttle
(`stream_test.go`) and the full manager lifecycle against the fake CLI
(`manager_test.go`: happy path, busy rejection, cancel, error path, validation,
argv construction, and the retention cap — the oldest finished job is evicted
with its events and its result file, while a running job is never dropped).
`report_coverage_test.go` is the contract guard for the result screen: every top-level
key of every recorded `result` line in `testdata/*.jsonl` must be either mirrored by
`job.Result` or declared in `ignoredResultKeys` with a reason, so a CLI release that
adds a block fails the suite instead of leaving an unrendered number behind. It also
pins the budget/diagnostics/symmetry blocks against the 1.3.0 capture and checks that
the SSE frame carries the exact names `app.js` reads.
`internal/server` covers token rejection, static page delivery, upload → run →
SSE → model, 409 on a concurrent run, cancel and validation errors, the
`/api/diagnostic` sidecar route (`404` without the export), and the traversal
guard on the embedded tree (`server.go`).

## End-to-end smoke test (no Qt, no C++ needed)

```bash
cd gui
go build -o dist/autoremesher-gui.exe ./cmd/autoremesher-gui
go build -o $TEMP/fakecli.exe ./internal/testdata/fakecli
dist/autoremesher-gui.exe --no-open --port 18080 --cli $TEMP/fakecli.exe
```

then in another shell (TOKEN from the printed URL):

```bash
curl -s "http://127.0.0.1:18080/api/info?token=$TOKEN"
curl -s -F "file=@cube.obj" "http://127.0.0.1:18080/api/upload?token=$TOKEN"
curl -s -X POST -H "Content-Type: application/json" \
     -d '{"inputId":"<id>","targetQuads":500}' \
     "http://127.0.0.1:18080/api/run?token=$TOKEN"
curl -sN "http://127.0.0.1:18080/api/events?job=<jobId>&token=$TOKEN"
curl -s -o out.obj "http://127.0.0.1:18080/api/model?job=<jobId>&token=$TOKEN"
curl -s "http://127.0.0.1:18080/s/$TOKEN/" | head -5
```

## Contract notes

* The GUI always passes `--json --log-level debug`: `--json` is required for the
  stream, `--log-level debug` is required for `report` events (contract rule).
* `--output` is always set explicitly to a workspace path, so the GUI never
  depends on the `<stem>_remeshed.obj` default.
* `--graded-holes` is never passed (it is the default); `--legacy-holes` is
  passed only when the user enables it.
* `--relative-tolerance` is never passed (default mode).
* Kernel/exit-code mapping: exit `0` + `result` → done, exit `1/2/3` or an
  `error` event → failed, killed by `/api/cancel` → cancelled.
