# Metric coverage and acceptance policy

Use [coverage_inventory.json](coverage_inventory.json) to see which asset types really have evidence, not to rank
remeshers with one score. The matrix crosses seven metric groups with seven export/workload profiles. Each cell
states applicability, scoped providers, and what remains unmeasured. It inventories the checked-in engineering
and local-real baseline cases/fields; it is **not** an exhaustive list of every debug key emitted by the CLI.

| Priority | Meaning |
|---|---|
| P0 | Veto when an applicable case has a confirmed contract violation: invalid final output, unintended loss of rims/parts, incorrect exported payload, or failure to finish within an agreed envelope. Not all such checks exist today. |
| P1 | Qualify task-specific fitness: meaningful directional shape/crease/normal fidelity, mesh use/budget, or UV quality. Upgrade a requirement to a veto only when the task contract calls for it. |
| P2 | Report optional cost and comparative measures, such as same-host time/peak memory or texture footprint at a fixed resolution. |
| Diagnostic | Explain a failure or tradeoff. Solver retries, QEx/cover signals, and the legacy ring-closure proxy cannot vote for acceptance. |

A producer can report no regression while missing an absolute floor. Keep those judgments separate.
`declared_status` records producer-reported or comparator outcomes, never first-hand acceptance or a vote for
the whole cell. The policy only imports data; no declaration can count as firsthand `pass` or `fail`.
`not_measured` includes missing data, not zero or a pass. `not_applicable` excludes a decision from its scope,
such as texture cost on an untextured fixture or acceptance for a diagnostic. Unscored values are `observed`.
A listed gap remains open even when a provider reports a pass.


## Verify the inventory

From the repository root:

```sh
python tools/metrics/coverage_policy.py --check
python tools/metrics/test_coverage_policy.py
python tools/metrics/coverage_policy.py
```

The check fails if a profile omits a group, a case becomes unclassified, a baseline adds or removes an
unclassified field, or a referenced producer/gate goes away. It does not run mesh tools, pull assets, enforce
new thresholds, edit baselines, or promise acceptance. The text view works without receipts; use `--json` for
a structured report. Python 3.12+ on Linux/macOS/Windows, standard library only for this report/check.
It does not require a C++ build unless producing fresh mesh receipts. Use `$bin` and paths for your shell; on
Windows point at the built `autoremesher.exe`. Prefer an uncommitted output directory, such as `build/coverage`.

## Pair actual synthetic and public real receipts

These example invocations use the standard 1k synthetic fixtures and Fandisk from the existing public asset
manifest, never private AI stress assets. Confirm the public input path/hash in your fixture manifest before using it. The audited Linux reference input
SHA-256 for `clean/fandisk.obj` was
`ea5bab2fbf545b1915f0d9faf6cc61ff8c18e0d8174ad61f8e35de15d8f6e3f8`.

```sh
mkdir -p build/coverage
python tools/gates/local_real_assets.py --bin "$bin" --assets-dir build/local-assets \
  --suite clean --case fandisk@2000 --threads 1 --si-severity --report-only --no-baseline \
  --out build/coverage/fandisk.json
python tools/metrics/engineering_bench.py --bin "$bin" --targets 1000 \
  --out build/coverage/engineering.json --check-baseline docs/engineering-pareto-baseline.json
python tools/metrics/coverage_policy.py --real-report build/coverage/fandisk.json \
  --engineering-report build/coverage/engineering.json --json > build/coverage/policy.json
```

The producer commands run separately. The policy never spawns a process, executes an input, or downloads assets.

- `--gate-receipt` attaches declared runner statuses as context, matched to the registry by SHA-256. Some
  runners can emit dry-run PASS-shaped rows. No external gate receipt can make a policy cell pass.
- `--engineering-report` and `--real-report` attach externally produced JSON as unverified readouts, even
  if they contain proposed input hashes. Load ordinary `--out` JSON, not the tracked baselines, and use
  explicit `--case` selection for the local report. A failed producer retains its failure even when it
  emitted an artifact. It cannot turn into success or imply unrelated checks passed.
- The synthetic comparison interprets existing Pareto comparator inputs, not final-artifact validity. Its
  producer can substitute zero for missing native metrics; a comparator declaration never serves as a P0
  topology or final-export verdict. The same synthetic gate still compares the historical
  `ring_closed_pct`; this report keeps that readout diagnostic, never evidence of good flow.
- The real report presents existing clean Tier A floors independently of its producer case outcome.
  It does not infer real A/B from one receipt or historical values without matched run provenance.
  Use the existing matched-case comparison workflow for that.

The policy exits 2 for invalid inputs and 0 for a well-formed report even if a producer declared a failure.
Keep the original producer/registered-gate exit status when deciding workflow success.

On the checked Linux strict Release source revision `dfbd9bf`, the synthetic beveled box comparator reported
no regression, while real `fandisk@2000` values missed its topology absolute floors (13 self-intersecting
faces and 0.662% negative scaled Jacobian). Its exported artifact was measurable. It had **no real** A/B
verdict in this example. Other real cases and rigged pose fidelity remain unmeasured in this pair of receipts;
a passing structural GLB skin round trip does not substitute for posing, and an open-shell total cannot
substitute for identities of preserved rims.

The inventory and attachment-only report took under 0.2 seconds on Linux. Fresh producer runs require the compiled
binary and available fixtures; time depends on the host, target and diagnostics. The example ran four synthetic
cases and one public real case in about 12 seconds, not including the separate binary build.
