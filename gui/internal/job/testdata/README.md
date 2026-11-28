# Recorded CLI output (GUI event-parser fixtures)

These files are verbatim stdout of the real headless binary, captured so
`protocol_test.go` parses output nobody hand-wrote.

## Files

| file | what it holds |
|---|---|
| `protocol_open_grid.jsonl` | `--json --quiet --verbose` on an open 4x4-quad grid: `start`, six `warning` lines (`input_open_boundary`, `holes_left_open`, `target_quads_off`, `budget_overshoot`, `budget_calibration_stale`, `ring_closure_low`), one `input`, three `progress`, one `report`, one `result` |
| `protocol_missing_input.jsonl` | the same binary on a path that does not exist: one `error` line, exit 1 |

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

## Before you regenerate

- The absolute paths inside the fixtures are the capture machine's temp
  directory; nothing in the tests depends on them.
- Line endings were normalised to LF (PowerShell redirection had written CRLF;
  the CLI itself writes LF). The parser trims ``, the fixtures do not rely on it.
- `TestRecordedInputAndWarningFields` pins the numbers of the open-grid run
  (25 vertices / 32 faces / 16 boundary edges / 1 loop / 1 component). A new capture
  of a different mesh needs that test updated in the same commit, otherwise the
  fixture and the assertion disagree silently.
- `--quiet` does not silence `report` when `--verbose` is also given, which is why one
  `report` line survives in the quiet capture. The GUI passes `--json --verbose`
  (no `--quiet`), so this is the same event the browser sees.
