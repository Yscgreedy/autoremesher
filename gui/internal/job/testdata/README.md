# Recorded CLI output (GUI event-parser fixtures)

These files are verbatim stdout of the real headless binary, captured so
`protocol_test.go` parses output nobody hand-wrote.

## Files

| file | what it holds |
|---|---|
| `protocol_open_grid.jsonl` | `--json --quiet --verbose` on an open 4x4-quad grid: `start`, six `warning` lines (`input_open_boundary`, `holes_left_open`, `target_quads_off`, `budget_overshoot`, `budget_calibration_stale`, `ring_closure_low`), one `input`, three `progress`, one `report`, one `result` |
| `protocol_missing_input.jsonl` | the same binary on a path that does not exist: one `error` line, exit 1 |
| `protocol_runconfig.jsonl` | `--json --verbose --target-quads 400` on a closed 8-vertex cube: `start`, one `input`, three `progress`, one `report`, one `result`. It is the capture that carries `runConfig` (environment reads + post-process fingerprint), added when the binary started emitting it. |
| `protocol_symmetry_box.jsonl` | `--json --verbose --symmetry x` on a closed box, 200-quad target: `start`, one `input`, two `progress`, one `report`, five `warning` (`target_quads_off`, `budget_overshoot`, `budget_calibration_stale`, `symmetry_mismatch`, `symmetry_clip_heavy`), one `result` |
| `protocol_peak_memory_cube.jsonl` | `--json --verbose` on a closed 8-vertex cube spanning x = 1..2, y,z = 0..1, 200-quad target (AutoRemesher 1.4.0): one `deprecated_flag` warning (`--verbose`), `start`, one `input`, two `progress`, one `report`, one `result`. It is the capture that carries `peakMemoryMb`, the resident-set high-water mark the result screen shows as a `peak mem` chip. The number itself is not pinned by any test: it moves with the machine. |

| `protocol_subd_collision.jsonl` | `--json --verbose --subd-limit-fit --export-collision hull` on a closed 8-vertex box, 200-quad target: the capture that carries the 1.4.0 `subdLimitFit` and `collision` / `collisionFile` / `creaseFile` result keys added for #106. |

Together they cover every type `docs/cli-protocol.md` names
(`start input warning progress report result error`), which is what
`TestRecordedCLIOutputHasNoDowngrade` asserts: no recorded line may come back from
`job.Parser` as `{"type":"log","level":"raw"}`.

## How they were produced

Binary: `build/cli/dist/autoremesher.exe`, which reports

```
AutoRemesher 1.2.0+v1.2.0-r6r10-51-gb069ba2-dirty Nov 27 2026 16:52:45 2200064 B
```

The input OBJ was written **outside the repository** (`%TEMP%\ar-p2-f8\grid.obj`):
a 5x5 vertex grid, 16 quads, `z = 0.12*sin(pi*x)*cos(pi*y)`. The patch is open on
purpose - that boundary is what produces the `input_open_boundary` warning.

```powershell
# open grid, 400 quads requested (overshoots at this size, which is why the
# budget warnings appear): stdout -> protocol_open_grid.jsonl, exit 0
autoremesher.exe --input grid.obj --output grid_out.obj --target-quads 400 --json --quiet --verbose
    1> protocol_open_grid.jsonl

# failure path: stdout -> protocol_missing_input.jsonl, exit 1
autoremesher.exe --input nope.obj --output nope_out.obj --json --quiet
    1> protocol_missing_input.jsonl
```

The box capture is the second binary, and the one that carries the blocks the 1.2.0
grid run predates:

```
AutoRemesher 1.3.0
```

`protocol_symmetry_box.jsonl` is `build/ci-bin/autoremesher.exe` on a closed 8-vertex
box spanning x = 1..3 (written to `%TEMP%\ar-gui-report\sym_box.obj`, outside the
repository: a symmetric mesh whose plane has to be *estimated*, and a 200-quad request
small enough to overshoot). It is the only recording with the 1.3.0 result keys -
`budget.predictionError` / `deliveryError` / `withinToleranceBasis`, the
`diagnostics` counters and the snake_case `plane_estimate` / `plane_explicit` /
`match_pct` - which is why `TestRecordedResultBlocksAreDecoded` reads it rather than the
grid run. The coverage guard unions every file, so a key that only one capture has
still counts as recorded.

```powershell
autoremesher.exe --input sym_box.obj --output sym_box_out.obj `
    --target-quads 200 --symmetry x --json --verbose 1> protocol_symmetry_box.jsonl
```

## Before you regenerate

- The absolute paths inside the fixtures are the capture machine's temp
  directory; nothing in the tests depends on them.
- Line endings were normalised to LF (PowerShell redirection had written CRLF;
  the CLI itself writes LF). The parser trims ``, the fixtures do not rely on it.
- `TestRecordedInputAndWarningFields` pins the numbers of the open-grid run
  (25 vertices / 32 faces / 16 boundary edges / 1 loop / 1 component). A new capture
  of a different mesh needs that test updated in the same commit, otherwise the
  fixture and the assertion disagree silently.
- The box capture's numbers are pinned by `TestRecordedResultBlocksAreDecoded`: 200
  requested / 209 predicted / 240 delivered, error 28.0 vs delivery 20.0, `qexCoverageMin`
  1, and `plane_estimate` 2.140895635 with `plane_explicit` false. A re-capture of a
  different box moves them, so update that test in the same commit. `match_pct` is 0
  even on a symmetric box - the remeshed quad mesh is not vertex-symmetric - which is
  exactly why the plane estimate and its `plane_explicit` flag are separate evidence.
- `--quiet` does not silence `report` when `--verbose` is also given, which is why one
  `report` line survives in the quiet capture. The GUI passes `--json --verbose`
  (no `--quiet`), so this is the same event the browser sees.
