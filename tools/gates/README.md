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
  (`--asset PATH` or `AR_ASSET`), `build/gates-tmp`. A standalone `{bin_args}`
  forwards `--bin PATH` only when supplied. This lets `docs-consistency` skip
  missing build output on a clean clone but fail for an explicit missing path.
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

    python tools/gates/run.py --list [--verbose]      # id, profile, ci, runner, protects, cmd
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

## Source rim preservation acceptance

The local gate's top-level PASS still means the run and baseline comparison
succeeded. The legacy "Boundary conservation" section keeps its file-index
counts and proximity votes for existing readers. It is not proof of a match.
The independent "Source rim fidelity" section is evaluated by
--acceptance only for explicitly nominated preserve-rim cases: the public
Horse welded OBJ at 2K, and Stanford Bunny OBJ at 2K and 6K. A local fixture
in the clean or open suite can declare "boundary_intent": "preserve" in
its asset manifest. That intent is invalid in other suites, including
AI stress, rigged, textured, and multimesh. Cases without a preserve
intent are not silently required to stay open or stay closed.
For deliberately repaired geometry declare "boundary_intent": "repair"
and a nonempty "boundary_reason"; measurements still print but preservation
does not affect that case's verdict. --report-only does not enforce the
quality verdict; --no-diagnostics does not disable the rim gate.

The source-relative comparison uses exact positional weld in both files
so separate exported UV/normal indices are not themselves openings. It
does not use a distance-based vertex weld. For each rim it measures
length-weighted coverage and distances to continuous segments in both
directions, with four midpoint samples per segment and vertices included
in the sampled maximum. Association searches up to 5% of the source
surface bounding-box diagonal (face-referenced vertices only; loose vertices
cannot relax the budgets). A competing equally plausible rim is not resolved
by ordering. A unique reciprocal match and unchanged boundary components
are required. The initial displacement budgets for the nominated fixtures
are 0.25% of source diagonal for weighted P95 and 0.5% for sampled max.
They do not grow with output edge lengths or coarser resolutions. Close
bidirectional evidence is required to classify a merge or fragment.
The values are sampled, not a continuous Hausdorff bound.

In JSON see each case's boundary_conservation.source_fidelity: inspect
pairs and the two directional displacement fields, missing/extra rim IDs,
and uncertain IDs. Ambiguous, malformed, empty, or unavailable evidence
cannot pass a preserve case; collinear reference polygons are unmeasured.
Start with coverage and rim IDs if a loop
vanished or changed connectivity; check the directional displacement
and preserve fixture provenance if counts stayed the same. No change
to geometry, default gate exit codes, or stored Pareto baselines.


## Read-only diagnostics in `local-real-assets`

`tools/gates/local_real_assets.py` attaches one `readonly_diagnostics` block to
every case row (and prints a separate section) with compact summaries from the
merged quality rulers of #261/#262/#263:

* `topology_invariants` (#263, `--weld exact`): duplicate excess, degenerate
  faces, non-manifold edges/vertices, boundary walks/components/pinch/bowtie,
  pole ratio and spacing.
* `face_budget` (#262): exclusive region face/area ratios and the sampling
  verdict (under/over-sampled ratios).
* `downstream_proxies` (#261): lightweight fixed-setting `downstream_subd`
  (level 1, 512 samples, limit depth 1, reference = input), `downstream_deform`
  (bend 30 deg, synthetic weights) and `downstream_uvbake` (resolution 256).

Every block is marked `gating: false` and failures are captured as
`status: skipped|error` without touching `ok`, Pareto comparison, floors or the
exit code. Like `boundary_conservation`, the block is excluded from baselines.
`--no-diagnostics` skips the summaries; a missing numpy marks the affected
blocks `skipped` (`missing_dependency`). No threshold is added or tightened, and
Tier A/B semantics are unchanged.

### Exact public self-intersection reproductions (#215)

The opt-in `--si-severity` section reports the CLI's native `morph` diagnostics
on clean cases: distinct face pairs, transversally penetrating versus coplanar
overlaps, contacts, same-shell versus cross-shell counts, and maximum penetration
as a percentage of the mesh diagonal. These are distinct from the historical
`self_intersections` face count used by the Tier A floor and Pareto comparisons.
A binary lacking the severity fields reports `status: unavailable`, not zero;
depth `null` on a successful measurement means there are no penetrating pairs.
Neither this section nor input provenance is written into the baseline.

For a focused run, fetch public assets with `python tools/fetch_local_assets.py`
and require the exact cases (PowerShell):

```powershell
$cases = @('--case','horse_statue_01_welded@2000','--case','fandisk@2000','--case','armadillo@2000')
python tools/gates/local_real_assets.py --bin build/cli/dist/autoremesher.exe --suite clean @cases `
    --threads 1 --si-severity --no-diagnostics --report-only --out build/si-215.json
```

A missing, empty, or ambiguous required case exits 2 before starting the run;
an incomplete delivery exits 1 even with `--report-only`. Check the output JSON
has all three rows, each with `rc: 0`, `measurement_complete: true`, and
`si_severity.status: ok` (`measurement.unavailable_si_cases` must be empty).
`--report-only` is for collecting measurements, not time, quality, or Pareto
acceptance. Without an exact case selection a broad clean run warns when the
public subset is incomplete, but still measures unrelated available cases.

For Windows A/B, use this same script for both binaries and build each
`Release` with `-DAR_STRICT_FP=ON` and the same toolchain, flags, and dependencies.
Run A as above, then compare B against its full report:

```powershell
python tools/gates/local_real_assets.py --bin build/ab-b/dist/autoremesher.exe --suite clean @cases `
    --threads 1 --no-diagnostics --check-baseline build/si-215.json --check-si-severity --out build/si-215-b.json
```

`--check-si-severity` implies `--si-severity`. It requires the same unique
`--case` set, input SHA-256, preset, pinned `--threads`, solver settings and
reported environment on both sides. Each row must have integer `rc: 0`, report
a complete measurement and pass robustness. Ordinary Pareto metrics must be
present and finite. Native SI counts must be nonnegative integers: the
distinct pair count must equal both penetrating plus coplanar pairs and
same-shell plus cross-shell pairs. Depth must be positive and finite for
penetrating pairs, or `null` when no pairs penetrate. Other mesh face counts
are not part of this comparison. Verify the toolchain and FP contract
separately: the CLI does not report them.

In addition to ordinary Pareto checks, any increase in distinct, penetrating,
coplanar, same-shell or cross-shell pairs, or maximum penetration depth, fails.
A measured `null` depth (no penetrating pairs) ranks below any positive depth.
Contact counts stay informational. This is a relative check, not a new floor.

Without the flag, `--check-baseline` still accepts ordinary reports and the
stripped `--update-baseline` format and ignores severity. Add `--acceptance`
separately to check unchanged Tier A floors (including zero legacy SI); known
floor misses can still make acceptance red. These three @2000 cases are a
public reproducer, not the entire Tier A suite. No #137 assets are needed.

## Cross-build measurement protocol (A/B, noise, baselines)

A build is a measuring instrument only once its FP contract is fixed.  Two
builds of the same source can disagree in the last bits for two independent
reasons: they were compiled with different FP semantics, or the compiler's
choice of association/contraction within the same semantics changed because the
code it saw changed.  The configure step prints the contract that actually
reached the compiler:

    -- AutoRemesher FP contract: /fp:fast except MILS /fp:precise (AR_STRICT_FP=OFF, Release)      # ships
    -- AutoRemesher FP contract: /fp:precise (AR_STRICT_FP=ON, every configuration)

`AR_STRICT_FP=ON` is a measurement knob, not a quality knob: MSVC gets
`/fp:precise` in place of the default `/fp:fast` (an AVX2/NATIVE build already
chose precise). Both root and standalone benchmark builds keep
`mixedintegerleastsquares.cpp` precise on MSVC even in the fast lane so that
compensated sums and finiteness checks survive optimisation.
GCC/Clang get `-ffp-contract=off` in place of
`-ffp-contract=fast` and still no `-ffast-math`, so the NaN/Inf guards stay.
It defaults to OFF and does not change what a default build compiles to.

The contract is a property of the measurement, not of the optimisation level:
`AR_STRICT_FP=ON` selects it in **every** configuration, so a
`RelWithDebInfo` or `Debug` measurement build is a strict build too.  (Only the
shipped build's `/fp:fast` / `-ffp-contract=fast` and the `/O2`-class flags stay
Release-only, which is what keeps a default build unchanged.)  A single-config
generator takes its configuration from `CMAKE_BUILD_TYPE`, so an experiment that
leaves it at the default still gets the contract the log claims.

### 1. A change that needs a causal verdict: strict on both sides

    cmake -S . -B build/ab-a -G "Visual Studio 18 2026" -A x64 \
          -DTBB_DIR=... -DAR_STRICT_FP=ON
    cmake --build build/ab-a --config Release -j
    # apply the patch, then build the other side the same way, in a fresh dir
    cmake -S . -B build/ab-b ... -DAR_STRICT_FP=ON
    cmake --build build/ab-b --config Release -j

Both sides must match on everything that is not the patch: generator, toolset,
`AR_SIMD_ARCH`, `AR_ENABLE_LTCG`/`AR_ENABLE_LTO`, TBB/MKL prefix, and above
all the contract.  Use fresh build directories on both sides: an incremental
LTCG link is not the same artifact as a clean link, so mixing the two turns the
experiment into a build-layout comparison.

Compare the artifact, not a rounded metric: the exported OBJ byte for byte, and
the `--json` result event with the volatile keys removed (wall clock, phase
timings, peak memory, build stamp, output path).  A case that survives both is
bit-identical; anything else is a real difference in that asset.

Two independent clean builds of the same source with the same contract are
bit-identical on all 13 cases in our measurements (factory and strict alike, and
a clean build also matched its incremental rebuild), so the rule above is not
"builds drift": a same-contract difference means the patch changed something,
and only the contract (or a patch that changes the compiler's association
choice) can move the bits without changing the arithmetic.

### 2. Same binary, runtime switch: cheaper and equally valid

If the question is "what does this switch do", keep one binary and flip the
environment variable / CLI flag / preset.  The contract is identical by
construction, so the difference is causal, and it costs one build instead of
two.  That is the right instrument for `AR_*` knobs, presets, thread counts and
the `--preset`/`--target-quads` axes.  It cannot evaluate a change that only
exists at compile time (a new code path, an inlined helper, a different loop).

### 3. What is not evidence

* **Two builds with different contracts.**  Measured on this repository (the 13
  obj cases: the 8 `clean` and the 5 `ai_stress` targets of the local asset
  manifest, same source, nothing changed but the contract): all 13 exported
  meshes differ.  Worst per metric:

  | metric | max abs delta, factory -> strict | case |
  |---|---|---|
  | `sj_neg_pct` | 5.34 (3.559 -> 8.901) | `rp_prep_solid@2000` |
  | `self_intersections` | 242 (763 -> 1005) | `rp_prep_solid@2000` |
  | `ring_closed_pct` | 86.55 (100.0 -> 13.45) | `body_clean@2000` |
  | `quads` | 336 (1574 -> 1910) | `hard_surface_shoe@2000` |

  There is no threshold that makes such a difference meaningful: it is not
  noise around a value, it is a different value.
* **Two builds to accept a change whose effect is below the cross-build
  spread.**  A fast contract lets the compiler reassociate an FP reduction when
  the code it sees changes, and the downstream decisions are discontinuous: a
  budget-staircase sample that flips changes the whole mesh, so the effect of an
  edit is not bounded by anything measured before it.  Instrumented probes (an
  unexecuted `cond ? max(...) : ...` branch, and an identity call the optimiser
  cannot see through, both inside the cover budget solve) moved 0 of the 13
  cases under *either* contract, so "any edit moves the numbers" is not the rule.
  The rule is that under a fast contract you cannot know whether it did without
  rebuilding the whole comparison at the strict contract - which is the same
  work as doing it right the first time.
* **Assuming the contract is the whole instrument.**  The 13-case contrast above
  was measured on the shipped configuration (Release with LTCG): that is where the
  contract shows.  In `RelWithDebInfo`, where this build does not enable LTCG and
  compiles at `/Ob1`, `AR_STRICT_FP=ON` and `OFF` produced bit-identical output
  on the same 13 cases.  So the contract is part of the instrument, and so are the
  LTO and optimisation settings - which is why section 1 pins them as well.
* **A baseline recorded under a different contract than the run.**  A stored
  metric is only comparable to a run compiled the same way.  The committed
  `tools/gates/baselines/local-real-assets.json` is a factory-build baseline;
  refreshing it from a strict build turns every later factory comparison red,
  and refreshing it from a factory build after measuring in strict mode hides
  the contract change in the diff.

### 4. The shipped build stays fast

`AR_STRICT_FP=OFF` is the default and the factory build keeps `/fp:fast` outside
MILS on baseline MSVC and `-ffp-contract=fast` on GCC/Clang. Record the
contract with every measurement:

* a PR or commit that records or refreshes a baseline says which contract it came
  from (paste the `AutoRemesher FP contract:` line);
* an A/B verdict says so too, because a strict run and a factory run are two
  different instruments;
* the strict build is for comparisons and for diagnosing a suspected
  FP-sensitive change, not for shipping.

An ON build is strict in every configuration (see above), so the configure line
is enough to tell which instrument a `RelWithDebInfo` build is; there is no
configuration in which the log says "strict" while the compiler still receives a
fast contract.

### 5. Recipe

    for b in build/ab-a build/ab-b; do
      python tools/gates/local_real_assets.py --bin $b/dist/autoremesher.exe \
             --suite clean --report-only --out $b-clean.json
      python tools/gates/local_real_assets.py --bin $b/dist/autoremesher.exe \
             --suite ai_stress --report-only --out $b-ai.json
    done

`--report-only` measures without failing, so it is the right mode for both
sides.  The JSON is the metric view; the bitwise verdict comes from diffing the
exported OBJ of each case (the suite writes one per case when `--out` is not
the only thing you keep).  Note that the contract is *not* in those JSON files:
paste the `AutoRemesher FP contract:` line from each configure next to the
result, which is why it is printed at configure time.

## Baked artifact acceptance

Measure the output a DCC receives, not whether a PNG was emitted:

```sh
python tools/bake_artifact_gate.py path/to/baked.glb --opaque-source
python tools/bake_artifact_gate.py path/to/baked.obj --opaque-source
```

Use `--opaque-source` only for a verified opaque source and an AutoRemesher RGBA8 bake.
The default checks the bound base-color and normal atlases; repeat `--channel` to
nominate a different subset. Factor-only slots are marked `not_bound`; a nominated
channel absent on every used material, missing UVs, or no measurable samples does
not pass. An out-of-range or degenerate UV triangle is counted and never sampled.
External/compressed/transformed GLB storage and declared transparency do not get
a coverage verdict from this gate.

Each result reports seven nearest texel samples per measurable triangle. An alpha-zero
sample of an opaque bake means the emitted UV missed written pixels, including any
dilation already applied. It does **not** measure projection-hit rate, filtering,
source-surface loss, or visual color/normal error. The CI `asset-preservation` gate
also uses asymmetric opaque color sentinels across a two-material seam: correct
corner and vertex exports pass, and changing only the OBJ/GLB atlas binding or reversing V
must be rejected. That negative test does not require any product bug to remain.

The local check is an absolute verdict: a misbound texture fails instead of
granting a vertex-mode exception. The stock [#318](https://github.com/Yscgreedy/autoremesher/issues/318)
fixture is a useful control for the historical disagreement between vertex-mode
UVs and baked output.

## Two-part mechanical fit acceptance (#349)

This local-only gate regenerates both parts and the probe specification; no
downloaded geometry is required. It requires the CLI and Blender (tested with
4.3.2). Set `BLENDER` or pass the executable explicitly:

```sh
python tools/gates/mechanical_fit_gate.py --self-test --blender /path/to/blender
python tools/gates/run.py --gate mechanical-fit-acceptance --bin build/cli/dist/autoremesher --strict
python tools/gates/mechanical_fit_gate.py --exe build/cli/dist/autoremesher \
  --mode weld --keep build/mechanical-fit-weld --json build/mechanical-fit-weld.json
```

The 76 mm source has separate, indexed closed deck and cover meshes, three
through-bores, asymmetric side guides and an anti-lift lip. Both parts are
imported in their written world transforms. Each bore has 24 clear rays and 20
solid-wall controls, tested against **both** parts so one part cannot hide a
missing wall on its partner. At six positions spanning a 5 mm slide, the
triangulated surfaces must not intersect and eight deck-gap samples per
position must be in the 0.10–0.40 mm band around the nominal 0.25 mm. A 180°
reversal and a 0.60 mm lift at the seated position must intersect. The JSON
also reports per-part bounds/dimension changes, measured written
`AR_quads` face-size counts, and individual pose overlap counts. Those counts
are triangulation-dependent; only zero/nonzero determines overlap. Bounds
or quad count alone never determine fit.

The original and six deliberately bad controls are evaluated with the exact
same Blender import/measurement path, including an open-but-missing wall and
a too-small gap without overlap. The default CLI matrix then tests default,
explicit input weld of 0.000001, and weld with the hard-surface preset. Product
exit status is 1 if any requested result violates a fit invariant, 2 if the
fixture, oracle, binary or invocation cannot be evaluated. A known-red sample
does not become a passing baseline. `--self-test` needs no AutoRemesher.
`--keep` records the exact GLBs, probe JSON and logs in a new directory.

This is a diagnostic assembly, not the earlier hand-modeled asset in #349.
It verifies sampled surface intersection and directional clearances, not
continuous collision detection, volumetric containment, strength, lateral
clearance measurements, or manufacturability. It does not change remesher
defaults or justify global welding.
