# tools/gates — the gate registry

One manifest, one entry point.  The registry exists because the same three
questions kept having different answers in threads, scripts and CI:

* which gates exist, and what does each one protect?
* which of them does CI actually run?
* when one is removed from CI, what fails?

`tools/gates/manifest.json` answers the first, `tools/gates/run.py --check-coverage` the
last two.  Run `python tools/gates/run.py --list --verbose` for the current state.

## Adding or moving a gate

1. Add an entry to `manifest.json` (schema below).  If it can run on a clean
   clone, give it `"ci": true` and a `ci_runner`; if it cannot, `"ci": false`
   plus a `why_not_ci` that says what would have to change.  A false entry
   without a reason is a manifest error, not a comment.
2. If `ci` is true, add (or extend) the `run.py --profile ci` step in
   `.github/workflows/gates.yml` so that step's runner selects it.  Forgetting this
   is what `--check-coverage` reports.
3. `python tools/gates/run.py --check-coverage` — it must print
   `coverage: OK`.

Never edit a gate script to make the registry look good: `run.py` is orchestration
only, and a gate's stdout and exit code must reach the caller unchanged.

## Schema (one entry per gate)

    {
      "id":         "structure",                       // unique, [a-z0-9-]
      "cmd":        ["python", "tools/check_boundaries.py", "."],
      "requires":   ["python"],                        // checked before running
      "protects":   ["FR-1", "FR-2", "FR-3"],          // from fr_legend
      "negative":   [".agents/gate_negative.sh"],      // optional fixtures
      "after":      ["sources"],                       // optional ordering
      "env":        {"PYTHONUTF8": "1"},               // optional
      "ci":         true,
      "ci_runner":  "python",                          // "python" | "binary"
      "profile":    ["ci", "local"],
      "known_missing": ["numpy"],                      // optional: reported as known_failure
      "known_conflict": "…",                           // optional: a real, unresolved conflict
      "note":       "…"
    }

* `cmd` is one argv, or an array of argv arrays when a gate has build steps
  (see `bench-build`).  Placeholders: `{bin}` `{asset}` `{out}` `{root}`
  `{python}`.  Defaults: `build/cli/dist/autoremesher.exe`, no asset
  (`--asset PATH` or `AR_ASSET`), `build/gates-tmp`.
* `requires` tokens: `python`, `go`, `binary`, `asset`, `numpy`, `cmake`,
  `tbb-install`, `bash`, `clang-format`, `file:PATH`.  A missing
  requirement is `SKIP` (input not provided) or `KNOWN_FAILURE` (the gate declares
  it in `known_missing`); neither is ever reported as a pass, and `--strict`
  turns both red.
* `protects` uses the FR-1..FR-10 governance requirements; the matrix is
  `audit/axiom/matrix.json`, and the method and gate×FR coverage are in
  `audit/README.md`.
  `fr_legend` in the manifest repeats the one-line meaning of each.
* `negative` fixtures are local-only by design: `.agents/` is in
  `.gitignore`, so no checkout has them.  `run.py --negative` runs them
  when they are there (and reports `SKIP` when they are not); CI cannot.

## run.py

    python tools/gates/run.py --list [--verbose]      # 26 rows: id, profile, ci, runner, protects, cmd
    python tools/gates/run.py --gate structure        # one gate, stdout byte-identical to the script
    python tools/gates/run.py --profile ci --runner python --strict
    python tools/gates/run.py --profile local --asset MODEL.obj
    python tools/gates/run.py --check-coverage        # manifest vs. .github/workflows
    python tools/gates/run.py --profile ci --dry-run   # print the command lines, run nothing
    python tools/gates/run.py --json build/gates.json # report for an artifact

Exit codes: `0` every selected gate passed, `1` a gate failed (its own exit
code is forwarded) or coverage is missing, `2` usage/manifest error.  Execution
stops at the first failure unless `--keep-going` is given (diagnostics only).

## Coverage, and why it parses the workflow

`--check-coverage` reads every `.github/workflows/*.yml`, drops comments,
finds each `tools/gates/run.py` invocation and resolves the gates that
invocation selects (`--profile`/`--runner`/`--gate`, with the same rules
`run.py` uses).  A `ci: true` gate that no live invocation selects is a
coverage failure — deleting the step, narrowing it to `--gate structure`, or
commenting it out all fail here instead of silently dropping a gate.
