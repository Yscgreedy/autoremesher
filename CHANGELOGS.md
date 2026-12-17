# Change log

## 1.4.0

Release archives include the CLI, web GUI, and oneTBB runtime: Windows ZIP,
Linux tar.gz, and macOS Intel (x86-64) tar.gz. Apple Silicon Macs can run the
macOS archive using Rosetta 2.

- Asset preservation & glTF/GLB pipeline:
  - Compacted BIN chunk on GLB export to garbage-collect replaced mesh buffers (`#32`).
  - Transferred `COLOR_0` vertex colors and `Morph Targets` via `SkinTransfer` barycentric hits (`#31`).
  - Enabled PBR texture baking on multi-mesh GLB scenes with per-node material slot isolation (`#33`).
  - Added sRGB<->Linear LUTs, packed ORM texture (`--bake-orm`), Height (`--bake-height`) and Material/ID (`--bake-id`) channels for both GLB and OBJ/`.mtl` (`#34`, `#40`).
  - Unified `AutoRemesher` configuration through `cli_configure.cpp` across single-mesh, multi-mesh, and LOD paths (`#59`, `#61`).
- Geometry, symmetry & semantic guidance:
  - Added crease-aware Loop upsampling (`--upsample-smooth`, `--upsample-levels`) with JSON `result.upsample` telemetry (`#35`, `#41`, `#46`).
  - Fixed pre-skinning transfer crosstalk with normal+material dual gating and improved branching/leaf bone axis estimation (`#54`).
  - Enhanced cloth topology semantics for closed thickened shells (`usedProxyBoundary`) and panel structural seam separation (`#55`).
  - Added `pre-mirror` half-mesh clipping/remeshing, non-destructive `soft-snap` alignment, and multi-mesh `--symmetry-min-match` filtering (`#56`).
  - Added per-material/per-node `--intent-map` overrides with smooth cross-intent field transitions (`#52`).
  - Fixed `SingularitySimplifier::relocateSingularity()` scratch-buffer initialization on meshes without prior `cancelPair()` calls.
- LODs & CLI contract:
  - Added `--lods` multi-level LOD chain generation with `meshoptimizer` vertex cache/fetch reordering (`#36`), extended to multi-mesh rigged GLB scenes, `--lod-bake` per-level texture baking, and `SharedPreprocessContext`/`SkinTransferIndex` reuse (`#58`).
  - Added tiered `--help` / `--help-all` and structured `deprecated_flag` warnings (`#37`).

- Correctness fixes:
  - Triangulate concave OBJ polygons, correct glTF UV row addressing, and preserve signed normals (PRs #292, #295, #298).
  - Improve self-intersection reporting for scaled coplanar faces and add read-only severity diagnostics for a fixed Tier A public-asset subset (PRs #294, #304). These diagnostics do not eliminate the remaining self-intersections.
  - Use the nearest normal-compatible triangle for bake projection, including the cached path (PR #306).
  - Bake tangent-space normals in the same corner frame used by glTF export (PR #309).
- Reporting and validation:
  - Report boundary contact separately from the deprecated ring-closure percentage; that legacy percentage no longer affects candidate selection (PR #258).
  - Add optional arc-length crease-alignment diagnostics and make the documentation gate compare both help snapshots when an explicit binary is supplied (PRs #305, #307).

## 1.3.1

- CLI surface cleanup: 73 -> 71 flags.  `--uv-pack` and `--flow-metrics` were pure
  restatements of a default (the `--no-uv-pack` / `--no-flow-metrics` forms remain, and
  no preset-file key or caller used the positive form).  The help and contract now list
  one canonical spelling per enum (60 -> 36 advertised values); the parser still accepts
  the historical aliases.  `--uv-mode seam` is accepted as a deprecated synonym of
  `corner` (and warns), and `--model-type` is documented as the GUI's synonym of
  `--preset` rather than a legacy alias.
- The design matrix in `ARCHITECTURE.md` §2.3 was re-verified against the code, cell by
  cell (`audit/axiom/verify/`, five reports, one per group).  All 28 cells held, but the
  table was missing 15 dependencies and folded three different kinds of coupling into one
  symbol.  A cell now carries `X` (implementation: the delivered artefact changes), `D`
  (definitional: the artefact is the same but its verdict changes) or `C` (contract: only
  replayability changes) - 43 cells, 33/2/8.  The independence tests run on `X`+`C`:
  prefix triangularisation is 1/10 under every reading, which is the verdict; leaf
  elimination is 0/10, which is why the irreducible core is no longer quoted - it needs a
  column with one owner, and on a table this dense no column has one.  Two gates (`matrix`,
  `matrix-variants`) pin the cells and the reading they are counted under.
- `27 warning codes` was 30: 29 `emitWarning` literals plus the one hand-written line in
  `main.cpp`.  The GUI table claimed one entry per code and was missing two of them
  (`chart_partition_dropped`, `island_parameterize_failed`); both are in it now.
- §2.4 attributed the odd-ring fan to `fixHoleWithQuads`.  That loop is in
  `fillHoleGraded`, which only runs when the greedy cap adds nothing.  The primary path
  closes an odd ring through the `3 == hole.size()` branch, which is a stronger statement
  than the one it replaces.
- The four defaults that decided geometry used to live on the contract surface:
  `--assume-yield`, `--graded-holes`, `--seal-closed-holes` and `--cover-attempts` each had
  a second copy in `cli_internal.h`, so editing the flag table (or that struct) moved the
  mesh.  They are core constants now (`BudgetCalibration::kDefaultEfficiency`,
  `kDefaultGradedHoleFilling`, `kDefaultSealClosedInputHoles`, `kDefaultCoverAttempts`), the
  CLI forwards a hole flag only when the caller named it, and `gen_cli_spec.py` fails when
  the table states a different default.  Two matrix cells (`FR2×DP10`, `FR5×DP10`) closed
  with it: 43 cells -> 41, and the distance to a triangular table is three cells.
- `--cover-attempts 1` drops the solve prediction from +1.9% to -26.6% on a closed sphere,
  so FR2 depends on that flag's default as much as on the budget ring: the cell is in the
  matrix now, measured rather than argued.
## 1.3.0

- Axiomatic re-review of the tree (`ARCHITECTURE.md`, evidence in `audit/axiom/`)
  and the twelve fixes it named (`P2-REFACTOR-PLAN.md`).  The review measured the
  structure instead of inheriting the previous write-up: the module graph is a
  strict DAG at file level too (78 files, 191 includes, 0 upward), while the
  functional domain is coupled in Suh's sense - the 10x11 design matrix cannot be
  triangularised (prefix order 1/10) and has no unique-owner change order either
  (leaf elimination 6/10, irreducible core FR1/FR4/FR5/FR6).  One cell decides
  that: capping an odd-length hole ring necessarily emits a triangle, so quad
  ratio depends on hole policy.
  * **R8 headroom was one line.** `pipeline/autoremesher.cpp` sat at 1499/1500.
    `postProcessFingerprint()` moved to its own TU; the file is 1487 now and the
    source list regenerated (35 sources).
  * **Two structural silences closed.** A dropped chart partition used to clear
    the whole run's chart array with no counter and no warning; a parameterisation
    failure used to make an island vanish (it never reached `islandsRefused`, which
    only counts extraction refusals). Both now have diagnostics fields and warning
    codes, and the budget block reports the extraction yield and the post-work gain
    separately instead of one blended number.
  * **Three silent clamps became refusals.** `--target-quads 0` was adjusted to 1
    and `--auto-candidates 99` clamped to 6; both are usage errors now, with the same
    strategy `--assume-yield` already used. `--feature-deg` still accepts (0,180) while
    the core narrows to [1,179] - the remaining item of that class.
  * **The GUI stopped dropping two event kinds.** `input` and `warning` fell into the
    parser's default and reached the browser as `{"type":"log","level":"raw"}`, so the
    input topology and every warning code were unreachable; `abort` (the SIGINT line)
    had no branch either. All three pass through now, guarded by fixtures recorded
    from the real binary rather than a hand-written stand-in.
  * **Gates that could not say anything.** `eqcheck` pinned `git describe` in its
    baseline, so every build but one was red for a reason unrelated to geometry; the
    key is out of the comparison now. `gofmt`/vet/test were bare workflow steps that
    could be deleted without turning anything red - they are a registered `gui` gate
    (17 registered, 12 in CI, 12/12 referenced).  The `gofmt` failure itself was a
    checkout artefact: the eight files were already clean, a `core.autocrlf` checkout
    handed them to gofmt as CRLF, and `gui/.gitattributes` pins them to LF.
  * **Known, deliberately not papered over:** the CI `checks` job cannot pass on a
    clean runner - `anchors` requires the binary and that job never builds it, so the
    gate is skipped and `--strict` turns the skip red.  Wiring it needs a build or an
    artifact download in that job, which is a separate change.

- Topology guidance and CPU scaling round (2026-11-26), two internal plans
  carried through to measured snapshots: M1-M4 on CPU scaling and workflow
  knobs (masked solve, candidate selection, painted density, material
  boundaries), M5-M7 on motion and usage-intent guided topology.  The planning
  documents themselves are local working notes - `docs/` is ignored by
  `.gitignore` - so what this entry records is the delta and the numbers it was
  accepted on, with the binary-anchors that pin it in
  `docs/regression-anchors.json`.
  * **M1, the masked solve stopped paying for zeros.** `trySolveSingleVariableFixings`
    used to copy the full normal-matrix pattern and write explicit `0.0` for every
    fixed row/column, which left `SimplicialLDLT` filling in columns that hold no
    value. It now builds the free-variable principal minor `H_FF` by scanning
    `unconstrainedNormal` once (`startVec` + `insertBackByOuterInner`), so the
    factorisation sees only real entries. `head_clean` @20k: Rounding 3345.8 ->
    2670-2713 ms (-25%), end to end 11.274 -> 10.05-10.21 s; `body_clean` @15k:
    4.785 -> 4.15-4.27 s. The Schur / dense-LLT route was implemented, measured
    (Rounding 620 -> 1255 ms on body @15k, `k > 1536` refusing on head @20k) and
    removed; `AR_LEGACY_MASKED_SOLVE=1` keeps the old path for an A/B run.
    Merge islands, deviation, flow coverage and UV packing now run under TBB:
    "Merge islands" 1830 -> 1572 ms on head, and two runs of each asset come out
    with one sha256.
  * **M2, `--auto-select` / `--auto-candidates N`.** `CandidateSelector` runs
    2..6 parameter sets concurrently (one batch up to four input islands, two at
    a time above that), gates them on a hard penalty (non-manifold edges, quad
    bowties, boundary edges a closed input did not have, budget overshoot, quad
    share) and only then ranks them by ring closure / poles / valence / shape /
    crease alignment / budget. `head_clean` @20k: 18.1 s for three candidates
    against 10.05 s for one, winner `smooth-rings` 20341/0 quads with 100.00%
    ring closure (C0: 20130/2, 4.62%); `body_clean` @15k: 6.39 s, 15290/0,
    poles 1.46% against C0's 1.78%. Result carries an `auto_select` block; with
    the flag off the output is byte-identical to before.
  * **M3, hand-painted density.** `--density-from-vertex-color` (`4^clamp(r -
    (g+b)/2)`, red 4x / white 1x / cyan 0.25x) and `--density-map PATH` feed
    `AutoRemesher::setVertexDensityWeights`, which carries the multipliers
    through resampling (including the neighbour transfer after decimation), the
    target edge lengths, the cover's per-face density and the Poisson-scaled
    scale field. A red/cyan hemisphere pair at `--target-quads 2000` returns
    2106 faces (+5.3%) split 1413 vs 693 (2.04x contrast), and the vertex-colour
    and map inputs produce one sha256.
  * **M4, `--material-boundaries`.** `loadObj` records the `usemtl` of every
    face and `writeObj` writes the groups back. `IsotropicHalfedgeMesh::Face`
    gained `materialId` (inherited by `breakFace`) plus
    `featureMaterialBoundaries()`, `SurfaceMesh::isMaterialBoundary()` joins
    them to the existing hard-feature constraints in `FrameField::create`,
    `QuadParameterizer` and `unwrapAppearanceUvs` (no chart merge across a
    material seam), and the ids are carried back onto the final quads. A
    two-material sphere comes out 2082/0 quads, 100.00% ring closure, 0 boundary
    and 0 non-manifold edges, with `usemtl mat_pos` 1156 / `mat_neg` 926.
  * **M5-M7, `--intent` and `--skin-map`.** `MotionGuidance` fuses the intrinsic
    signals (multi-scale wrinkle residual, free-boundary geodesic gradient),
    the optional skin prior (1-ring smoothed weight entropy and gradient, bone
    axes with a geometric-consistency decay) and the three usage intents into
    per-face guide directions, anchor weights, density multipliers and a
    per-vertex singularity penalty; `FrameField` takes an external direction
    field with per-face weights, `SingularitySimplifier` takes the penalty and
    relocates poles locally, `Parameterizer` takes the density. `static-detail`
    vs `cloth-sim` on a wrinkled open cylinder: 1624/0 and 100.00% rings with
    deviation `mean 0.000755 / p95 0.001722` against 1678/2, 99.76% and
    `0.000761 / 0.001754`. `rigged-deform --skin-map` on a two-bone linkage
    takes the knee bend-zone density ratio from 1.08x to 1.19x (1.27x with a
    deliberately noisy skeleton) with 0 poles inside the zone and no manifold
    degradation. `UsageIntent::Default` without skin data keeps the old path
    byte for byte.
  * **Extraction, six passes retired.** `splitSevenEdgeFaces`,
    `splitSixEdgeFaces`, `cleanupTriangles`, `mergeSharedFiveEdgeFaces`,
    `mergeThreeAndFiveValenceTriangles` and `splitHighValenceTriangleFans` are
    gone: what they were there for is now covered by the five passes that remain
    (edge switching, three-valence collapses, doublet merging) plus the new
    `relaxOverAspectQuads` geometric relaxation, which runs before the
    `clampQuadAspect` collapse fallback. Helpers the passes had each grown on
    their own (polygon normals, aspect ratios, corner orthogonality, the
    remeshed crease lookup) live once in `detail::` in
    `quadextractor_internal.h`, which is where the ~1400 deleted lines went.
    `--local-remesh` now runs after the clamp and re-validates whatever it
    patches, so pure-quad rings suffer no churn at all.
  * **Crease mask, verified against the source.** `buildSourceCreaseData` /
    `isSourceVerifiedCreaseEdge` decide a crease edge by probing the source
    surface's AABB tree (dihedral plus proximity), not by trusting the remeshed
    dihedral alone, and `buildCreaseMask` can hand its neighbour sets back so
    the smoother and the extractor agree on the same crease graph.
  * **Contract and docs:** `--auto-select`, `--auto-candidates`,
    `--density-from-vertex-color`, `--density-map`, `--material-boundaries`,
    `--intent` and `--skin-map` are in `--help` (60 flags),
    `docs/cli-contract.json` and `docs/cli-protocol.md` (the `auto_select`
    block with its penalty/score definition).
  * **Regression anchors regenerated** on this binary, five runs per case,
    `distinct_sha = 1 of 5`: `body_vox` 15714/0 `8dfd8c0e…`, `body_clean`
    15348/0 `d713b891…`, `head_in` 10997/110 `54c6661d…` (the previous
    anchors predate the round).
  * **Gates:** `gen_sources.py --check` 34 sources, `check_boundaries.py`
    72 files 0 violations, `smoke_cli.py` PASS, `smoke_contract.py` 60 flags /
    23 rounds / 112 JSON fields, `test_metrics.py` 75/75, `uv_accept.py` PASS.
- Structure round (2026-11-25, file split + expired parameter cleanup; no behaviour
  change: the three regression anchors come out byte for byte identical, sha256
  included):
  * `quadextractor.cpp` 7276 -> 864 lines, split by the family of pass it holds:
    `quadextractor` (entry, graph build), `_connections` (isoline tracing and
    singular line holding), `_holes`, `_optimize` (energy climb + patch requad),
    `_patterns` (splitting), `_merges`, `_collapses`, `_finalize` (weld,
    manifold repair, validate, aspect clamp), `_surface` (projection and
    smoothing).  The anonymous-namespace helpers they share are inline in
    `quadextractor_internal.h`.
  * `uvcharts.cpp` 2327 -> `uvcharts_pack` 1113 + `uvcharts_stats` 370, sharing
    `uvcharts_internal.h`.
  * `meshmetrics.cpp` 1668 -> `meshmetrics` 911 + `meshmetrics_seams` 246,
    sharing `meshmetrics_internal.h`.
  * `autoremesher.cpp` 1670 -> `autoremesher` 1147 (remesh, analyse) +
    `autoremesher_prepare` 461 (edge length, voxel size, decimation, resample,
    progress plumbing), sharing `autoremesher_internal.h`.
  * `src/cli/main.cpp` 3535 -> `main` 759 (the run itself), `cli_args` 893
    (`Options`, presets, usage text, `parseArgs`), `cli_mesh_io` 859 (OBJ + GLB
    writers), `cli_report` 1126 (progress sink and the JSON report emitters),
    sharing `cli_internal.h`.  `CMakeLists.txt` lists the four units.
  * `tools/boundary_baseline.json` no longer needs a single R8 exemption: every
    file under `src/core` is now <= 1500 lines (largest: `quadparameterizer.cpp`
    1405).  R3 grew one narrow allowance - a `src/cli` unit may include a header
    that sits next to it - because the CLI is one program over four files and its
    private header is not part of the core forwarding scheme.
- Expired parameters removed in the same round:
  * The `--uv-mode seam` mesh-cutting path is gone end to end:
    `AutoRemesher::setUvSeamSplitting`/`uvChartCount`, the `m_uvSeamSplitting`
    branch that called the chart splitter, `ChartSplit` and
    `splitAtChartSeams` (~340 lines that could never run: the CLI has passed
    `false` since the cut was retired).  `--uv-mode seam` stays as the documented
    compatibility alias for the corner layout, with the same warning text, so the
    `--help` snapshot and every JSON field are unchanged.
  * Eleven experiment-era environment knobs became constants at their documented
    defaults: `AR_PATCH_{PLANARITY,SINE,FAN,FAN_MAX,VALENCE,REFLEX,REBUILD,\
    VALENCE_FLOOR,FACES,CORNERS}` and `AR_SIDE_DOT`.  They existed so the
    requadrangulation and the four-ring veto could be swept without a rebuild; the
    sweeps are recorded in the plan doc and nothing reads the knobs any more.
  * `AR_LEGACY_EXTRACT`, `AR_LEGACY_UV` and `AUTO_REMESH_PROFILE` stay: they are
    the A/B fallbacks and the profiling switch the two rounds above still use.
- Remeshing quality / speed (2026-11-25, the Phase A-D engine round; no CLI flag or
  `--json` field changed, so the contract rounds R1-R22 keep their names):
  * **Cut-Graph compact MIQ** replaces the full `4 * corners` cover system: the continuous
    unknowns are the cut-seam vertices and the periodic integers are the seam arcs, which
    removes the hand-written 4-pass elimination and cuts the matrix by ~3x.  With fixed-int
    continuous stiffening polishing, gentle stage-one resampling, Poisson log-scale
    smoothing and crease damping this put `body_clean`@15k at 5.9 s (was 7.7 s) and
    `head_clean`@20k watertight (0 boundary edges, `64/1 -> 0/0`).
  * **QEx exact extraction** (`src/core/extract/qexextractor*`): triangles are classified
    against integer lattice points and grid edges in parameter space and quads are walked
    along half-edge adjacency, which retires the spatial-tolerance stitching, most of the
    heuristic cleanup passes and ~86% of the hole filling (`head` 329 -> 196) while taking
    `quadextractor.cpp` from the 7285-line ceiling down to 7276.
  * **Globally optimal 4-RoSy cross field**: the per-face curvature tensor is projected into
    the facet's 2x2 tangent frame (4*theta = 2*atan2(2*T01, T00-T11)), the transport energy
    is weighted by the dual edge length (1.0 on an equilateral triangle, clamped 0.2..4), and
    a unit-mass shift plus a curvature-guided anchor (5 iterations) replace the hand-written
    covariance smoothing with 6-hop cancellation.  Faces with several creases now accumulate
    their 4-RoSy phasors by edge length x dihedral overshoot instead of overwriting each
    other; a coherence >= 0.85 keeps the hard lock, anything softer becomes an energy row
    (`quadparameterizer` alpha seeding follows).  Measured `head_clean` closed-ring coverage
    5.8% -> 23.8%, `valence_max` 26 -> 14, body twist P95 23.5 -> 22.7 deg, ring closure on
    `body_clean` stays at 100%.
  * **Appearance UV decoupled from the cover UV** (new `src/core/param/uvunwrap.*`): the
    output mesh is segmented into strict single-boundary disk charts over a crease/boundary
    aware dual graph, each chart is flattened with LSCM + guarded ARAP (foldover fallback to
    the face plane) and handed to the existing packer instead of inheriting the cover's
    cut-and-integer-jump UVs.  Islands 1180 -> 133 (`body`) and 2481 -> 345 (`head`),
    `areaDistP99` 17.9 -> 1.05 and 7.6 -> 1.25, `angleDistP99Deg` 85.9 -> 7.2 and 85.4 ->
    46.2, `splitFacesPct` 47.6 -> 0.0 and 23.3 -> 6.1, texel per quad 14.4 -> 17.9 and
    10.3 -> 17.4, with `tools/uv_accept.py` passing on both assets.  `AR_LEGACY_UV=1`
    restores the previous path for a side-by-side.
  * Cost: `head_clean`@20k goes 10.7 -> 11.7 s, all of it in `Rounding cover to integers`
    (+804 ms) - the sharper field needs more MILS batches; `body_clean` gets 6% faster.
  * The layering gate is green again for the whole tree (R3 platform-header allowance for
    `<windows.h>`, the CLS profiling probes moved to `Log::Debug`, and the R8/R4 ratchet
    refreshed: `quadextractor.cpp` 7285 -> 7276, `meshmetrics.cpp`, `uvcharts.cpp` and
    `autoremesher.cpp` registered).
- R17: the four fields the consumer could not make agree with `quad_metrics.py` are now
  the consumer's own definitions, field by field (2026-11-17, second alignment round):
  * `morph.poleOnFeaturePct` read 60.98 against 97.87 on tsingle because the point grid
    behind it broke its own contract: when the cell table exceeded its 8M cap it halved the
    cell *counts* and kept the old cell size, so every point past the cap was clamped into
    the last cell and the ring-termination bound stopped the search before it reached them.
    The grid now grows the cell instead, and the field reads 98.111 against 98.1106.
  * `uvStats.texelCv` was the CV of per-face texel *areas*; the consumer's is the CV of
    `sqrt(UV area)/sqrt(3D area)`, i.e. the same layout in the other power (1.006 vs 0.5301).
    The aligned number is under the shipped name, the old one stays as `texelCvArea`.
  * `uvStats.areaDistP99` normalised by the area-weighted mean instead of the median of the
    per-face density ratios (8-33% apart on a layout whose big faces are the stretched ones).
    The aligned number is under the shipped name; `areaDistP99AreaWeighted` is the old one.
  * `uvStats.angleDistP99Deg` took the worst corner per face and then the p99 of those faces
    (107.4 deg); the consumer takes the p99 over *corner* angles (95.2).  Aligned, with
    `angleDistP99WorstCornerDeg` kept for readers of the old number.
  Measured on the same three assets, tool vs `quad_metrics.py`: pole 98.111/98.1106,
  0.5380/0.5383, 10.5624/10.5636, 95.4837/95.6006 (tsingle) - every field inside 0.3%,
  against 30-90% before.
- R17-b/`uvStats` seam regions: `seamsPer1kFeature`, `seamsPer1kSmooth` and
  `seamFeatureRatioChartOnly` split the layout's seams by the region of the *input* face
  (a reference triangle is a feature triangle when one of its edges is a boundary edge or a
  >=30 degree fold; an output face is a feature face when at least half of its samples land
  on one).  tsingle 672.54 / 290.35 / 2.316 against the consumer's 672.5357 / 290.3532 /
  2.3163 - the same three numbers to four digits, which is what makes them usable as a gate.
- R21: `seamBudgetPer1kFaces` (800) is a hard constraint of the UV pack, not a note added
  afterwards.  The repair loop ranks candidate layouts by (in budget, then overlap) instead
  of refusing to update a best layout, and the fold repair - which used to push rp20 from
  779.8 to 831.4 seams per 1000 faces *after* the loop had reported the budget as met - now
  spends the remaining budget in face order and counts the faces it skipped
  (`foldedFacesDeferred`).  `--json` carries `seamBudgetExceeded`,
  `seamBudgetOvershootPct`, `seamBudgetDecision` (`both_met` / `seam_budget_wins` /
  `overlap_target_wins` / `chart_cut_over_budget` / `neither_met`), the per-attempt trace
  and `firstAttemptSeamsPer1k`, and an exceeded budget emits a warning naming which side
  gave way.  rp20 (1.28M-triangle input, 20k quads): 842.0 -> 791.7 seams per 1000 faces with
  overlap 0.492% (was 0.364%), so both bars hold; a run that cannot hold the budget reports
  it instead of printing `overlapTargetReached: true` next to 842.
- R22: `uvStats.suggestedTexelRes16` - the smallest ladder entry (1024/1536/2048/4096, then
  doubling) that is not below `requiredRes16Texel`, so a consumer picks a texture size
  instead of reading a number a bake cannot be.  shoe 1315 -> 1536, drill 1188 -> 1536,
  tsingle 1028 -> 1536; `requiredRes16Texel` and `coverageAnalytic` are unchanged and still
  exact.
- R20 (delivery governance): `docs/cli-help.txt` is the committed `--help` snapshot and
  `docs/cli-contract.json` lists every flag with the round that introduced it plus every
  JSON field path the consumer's gates read; `tools/smoke_contract.py` now also asserts the
  R1-R22 round coverage (a round that ships no flag has to declare why, once, in the
  contract), CI runs it next to `tools/smoke_cli.py`, and `tools/build_manifest.py` records
  each delivered binary as `dist/<sha256>.exe` (now tracked) with git describe, build time,
  byte count and SHA256 in `dist/manifest.jsonl`.
- UV layout statistics (consumer request 2026-11-17, `需求_20261117_消费方_UV口径与验收字段_v1.md`，该请求文档不在本仓库):
  `uvStats` now carries `packItems`, `islands`, `seams`, `seamsPer1kFaces`, `overlapPct`,
  `coverageAnalytic`, `texelPerQuad` and `requiredRes16Texel`, measured on the file that was written
  (islands by UV coordinate, never by `vt` index) so an outside measurement reproduces them exactly: on a
  20,113-face remesh the consumer's own `quad_metrics.py` reports seams 509.4715 / islands 2,815 /
  texel-per-quad 10.5991 against our 509.47 / 2,815 / 10.60 (0.000% difference), and 2006.7618 vs 2006.76 for
  `--uv-pack-items face`. `--help` now spells the trade-off out as four measured columns per layout
  instead of the word "bakeable"
- New warnings, each naming the switch that fixes it: `seam_on_every_edge` (face packing above 10k faces: a
  texture painted across the surface shows a border on every face), `chart_overlap_high` (chart packing above
  10% overlap: raise `--uv-pack-repairs`), `budget_overshoot` (a target under 12000 that comes back more
  than 8% high: ask for 20000 and decimate) and `shell_split` (more than one shell: retry
  `--anisotropy 0.5`, measured 2 shells / 3 boundary loops -> 1 shell / 0 boundaries, crease 69.8% ->
  76.0%, 13% faster). `result.suggestions[]` collects the same text for machine readers
- `--version` is identifiable: `1.2.0+83-g8a1dccb-dirty Nov 17 2026 11:27:21 1794048 B` (version, git
  describe taken at configure time, `__DATE__ __TIME__`, size of the running binary), and the same identity
  rides in `result.build` - two builds of "1.2.0" that differ by a commit and a kilobyte no longer look like
  one binary in a report
- Regression (2026-11-15): geometry is unchanged against the pre-UV-v2 anchors -
  body_vox and body_clean byte-identical in the v/f channels, head_in within
  4.4e-16 - while the full-file sha moved because the UV channel changed.  The
  anchors now record a geometry sha (the real regression criterion) next to the
  full sha, and the docs carry the structural baseline measured with
  tools/metrics: body_vox 99.39% quads / 96.89% valence-4 / dev p95 8.9e-4,
  body_clean 99.59% / 97.83%, head_in 95.82% / 81.61%
- Diagnose the input: the core counts boundary edges/loops, non-manifold edges,
  components and degenerate faces before the run, and the CLI surfaces them as
  warnings (JSON `warning` events and stderr lines) instead of starting a run that
  was always going to keep a boundary
- Report what the pipeline decided: `--json` now carries an `input` event and a
  `result` with output topology, holes filled/left open, patches kept/dropped,
  island count, cores kept busy and the phase report as structured timings
- Stop the library from writing to stderr on its own: core diagnostics go through
  `AutoRemesher::Log` with a sink the application installs, so `--quiet` is quiet
  and `--verbose` prints the phase report exactly once (it used to print it twice)
- `--log-level quiet|normal|debug`; the per-step and per-hole traces that used to
  spray stderr on every run are now debug-only. The same treatment went to the
  remaining unconditional writers: parameterizer failures, the cross-field
  singularity summary, the chart/exact-target traces in quadparameterizer (still
  behind their env switches), the charge verifier, and the vendored
  isotropicremesher's "Found repeated halfedge" (now behind `AR_DEBUG_HALFEDGE`).
  `--quiet` prints nothing but real errors
- `--preset organic|hard-surface` actually changes the four knobs; `--model-type`
  is an alias. `ModelType`/`setModelType` are gone from the core API: the switch
  was stored and never read, so "hard surface" produced bit-identical output to
  "organic" while looking like it did something. The GUI preset now moves the
  sliders to the same table
- **Behaviour change:** `--target-quads` is now exact by default - the cover scale
  is solved from the budget, so the count lands within about ±5%. The old
  average-edge-length path (0.7N..1.05N) is still there as `--legacy-target-quads`;
  `--exact-target-quads` stays accepted so existing command lines keep parsing.
  The phase report says which path ran, and the CLI warns when the result misses
  the request by more than 10%
- The GUI passes `--exact-target-quads` by default, so a target slider in the UI
  lands where it says
- UV v2: the extractor keeps the cover's own UV per cross point and carries it through
  every cleanup pass, so QuadExtractor exposes `remeshedVertexUvs()`. `--uv-mode
  corner|vertex|hybrid` picks the channel: corner (default, unchanged), vertex
  (continuous across faces that share a vertex), hybrid (vertex + per-corner fallback
  where the two channels disagree on area). Measured: sphere 12k corner 0 degenerate
  UV faces / p99 3.7, vertex 9 / 62, hybrid 2 / 3.4; multi_part corner 38 degenerate,
  vertex 2577 - which is why corner stays the default
- The cover now reports its own chart ids: `QuadParameterizer::Result::triangleCharts`
  (and `Parameterizer::triangleCharts()`) unions triangles whose solved cover UVs
  agree on the shared edge.  The seam split still infers charts from the per-face
  UVs, because the extractor's isoline branches do not follow these ids: on the
  12k sphere the solver sees one chart while the extraction needs 22 seams.  The
  ids are exposed for the extractor change that will tag each cross point with
  them, and are computed in one pass over the triangles.
- The Go GUI passes `--deviation` by default (a checkbox under Advanced turns it
  off) and shows mean / p95 / max in the result stats panel and the log
- `--deviation`: the CLI reports how far the output sits from the input surface
  (exact point-triangle distance, uniform grid over the input triangles):
  mean/p50/p95/max in `result.deviation` and one human line.  Sphere 12k: mean
  1.2e-4, p95 3.8e-4, max 8.6e-4; multi_part 6k: mean 1.7e-3, p95 6.1e-3.
- Progress reporting on many-island models: finding the slowest island scanned
  every island on every report, which made `--json` take 63 s on the 17,958-shell
  input while the same run took 5.5 s without it.  The scan is rate limited to
  20 ms; the percentage stays exact and only the step label can lag a frame
- UV seam splitting (`--uv-mode seam`): src/core/param/uvcharts.* unions faces into
  charts by comparing the per-face chart UVs on their shared edges (1% of the UV
  extent: inside a chart the independent evaluations agree to ~0.1%, across a seam the
  values are a whole cell apart) and duplicates the vertices on chart boundaries. One
  vertex cannot carry two UVs, so this is what lets per-vertex UVs describe a seam.
  Sphere 12k: 22 duplicated vertices, 0 degenerate UV faces, p99/p50 1.41 (corner 3.7);
  multi_part: 97 degenerate (corner 38).  Symmetry turns it off with a warning because
  the cut row would be re-welded into open edges.  Default stays corner
- Export UVs and normals: the output OBJ now carries `vt` (one per face corner) and
  `vn` (smooth, area weighted). The UVs are the island's own parameterization carried
  onto the quads through the chart under each face's centroid (`UvTransfer`, uniform
  grid point location), with islands laid out side by side and the set normalized into
  the unit square; a degenerate chart falls back to the face's planar frame.
  `--no-uv` / `--no-normals` skip either. Measured on the sphere fixture: 0 degenerate
  UV faces, UV-area p99/p50 = 3.7
- Move the topology analyzer to `src/core/geom/topologystats.cpp`, the UV transfer to
  `src/core/param/uvtransfer.cpp` and the symmetry pass to
  `src/core/pipeline/meshsymmetry.cpp`; the pipeline file is back to 1251 lines and its
  R8 exemption is gone
- Symmetry: `--symmetry x|y|z` cuts the output at the plane, welds the seam and
  mirrors the positive half, so the result is symmetric by construction.  Face
  clipping carries the face's own UVs; the cut row loses a corner (98.6% quads on
  the sphere fixture, 0 unmatched vertices, 3 seam edge(s) left open by the weld).
  `--symmetry-plane` moves the mirror plane off the coordinate plane (models that
  are not centred on the origin), `--symmetry-tolerance` sets what counts as the
  seam (0.002 of the bbox diagonal).  The seam weld now searches neighbouring grid
  cells, which closes the last sliver faces: the sphere fixture comes out with zero
  open edges and zero non-manifold edges
- Add `tools/smoke_cli.py`, wired into the gates workflow: it asserts the JSON
  envelope (input event, warning for an open shell, result topology/holes/patches/
  phases), that `--quiet` is silent, that vt/vn are written (and skipped on demand),
  and that the target count lands within 15%
- Regenerate `docs/regression-anchors.json` on the exact-by-default binary; the
  previous hashes are reproducible with `--legacy-target-quads`
- Remove the Qt dependency: UI, OpenGL preview, QtAwesome and QtWaitingSpinner are gone
- The main executable autoremesher is now a headless CLI and never starts a GUI
- Add a Qt-free CMake build (autoremesher_core + autoremesher) and build.bat
- Add the Go GUI in gui/: a separate process that drives the CLI over JSON lines
- Document the CLI/JSON contract in docs/cli-protocol.md

## 1.2.0

- Reduce triangles and irregular vertices in quad extraction
- Support touch pad pinch and scroll zooming
