# AutoRemesher CLI protocol (v1)

The headless executable is `autoremesher.exe` (no Qt). It is the only component that
runs the remeshing core. The Go GUI is a separate executable that spawns this one and
talks the contract below.

## Command line

```
autoremesher --input MODEL.obj --output OUT.obj --target-quads 20000 [options]
```

| flag | default | meaning |
|---|---|---|
| `-i, --input PATH` | required | input OBJ (triangles and/or quads; polygons are triangulated) |
| `-o, --output PATH` | `<input-stem>_remeshed.obj` | output OBJ: quad faces with `vt` per corner and `vn` per vertex |
| `--deviation` | off | measure how far the output sits from the input surface |
| `--uv-mode corner\|vertex\|hybrid\|seam` | corner | which UV channel to write (see below); seam cuts the mesh at chart boundaries |
| `--no-uv` | off | skip the `vt` lines |
| `--no-normals` | off | skip the `vn` lines |
| `--normal-mode smooth\|hard-edge\|face-weighted` | smooth | output shading normals. `smooth` is the historical area-weighted Newell `vn` per vertex and leaves the output bytes unchanged; `hard-edge` splits corner normals on output edges whose dihedral is at least `--feature-deg`, emits one `vn` per face corner, writes OBJ `s <group>` lines for connected smooth regions, and uses the same split normals for the normal-map bake so the TBN matches the exported NORMAL; `face-weighted` computes per-vertex normals from unit face normals weighted by face area and writes the same connected-region `s` groups. The `s` partition is computed independently of the `vn` channel: `--no-normals` suppresses `vn` but still writes `s` in both non-smooth modes. These are recomputed output shading normals: authored OBJ `s` groups and split `vn`, and glTF `NORMAL` seams, are not inherited as output shading boundaries. This does not change how source normals can be used for baking or Phong upsampling |
| `--symmetry x\|y\|z` | off | cut at that plane, weld the seam, mirror the positive half |
| `--symmetry-plane F` | 0 | coordinate of the mirror plane along the axis |
| `--symmetry-tolerance F` | 0.002 | seam tolerance as a fraction of the bbox diagonal |
| `-q, --target-quads N` | 20000 | requested quad count (the core receives 2*N triangles). The cover scale is solved from this budget, so the result lands within about **±5%**; `--legacy-target-quads` restores the old average-edge-length path, which lands around **0.7N..1.05N** |
| `--adaptivity F` | 0.5 | gradient adaptivity 0..1 |
| `--anisotropy F` | 0.0 | anisotropy 0..1 |
| `--sharp-edge DEG` | 60 | sharp edge angle threshold. Detection only: it does not choose the feature policy; that comes from `--preset` (see `docs/features.md` §2.4) |
| `--smooth-normal DEG` | 0 | smooth normal angle threshold |
| `--edge-scaling F` | 1.0 | edge scale multiplier |
| `--preset organic\|hard-surface` | organic | fills every remeshing knob the command line did not name **and** selects the run's feature policy (`Organic` / `HardSurface`). The policy is independent of `--sharp-edge`, so `--preset organic --sharp-edge 40` stays organic while `--preset hard-surface --sharp-edge 55` stays hard-surface |
| `--model-type organic\|hard-surface` | organic | alias of `--preset`, kept for old scripts |
| `--exact-target-quads` | **on** | solve every island's cover scale from the quad budget; accepted for compatibility |
| `--legacy-target-quads` | off | take the scale from the average edge length instead (−30%..+5%) |
| `--relative-tolerance` / `--absolute-tolerance` | relative | cross point weld tolerance mode |
| `--keep-island-fraction F` | 0 | keep patches above this area fraction |
| `--keep-all-islands` | off | keep every extracted island |
| `--weld-patches` | off | weld coincident patch vertices |
| `--graded-holes` / `--legacy-holes` | graded | hole filling strategy |
| `--projected-caps` | off | seal large holes with projected caps |
| `--local-remesh` | off | energy guided topology pass |
| `--threads N` | 0 (all) | pin the TBB worker count |
| `--twist-relax N` | 0 | N post-passes that slide the corners of a twisted quad inside its own tangent plane; `--twist-relax-strength F` (default 0.25) is the per-pass step as a fraction of the quad size, and the motion is clamped to it |
| `--min-remesh-faces N` | 0 | multi-mesh only: a mesh node with fewer than N input triangles passes through untouched instead of being remeshed (0 remeshes every node). A `.glb` input with two or more mesh nodes and a `--output *.glb` is remeshed node by node automatically: `--target-quads` is split by input triangle share, each node keeps its transform/skin/material slots, and nodes below the threshold are untouched. |
| `--output-format F` | obj | `obj` \| `glb` \| `both`: `glb` also writes a binary glTF 2.0 next to the OBJ (see "GLB output"). An `--output` that itself ends in `.glb` is the GLB: the OBJ is skipped unless the format is `both`, in which case the OBJ takes the same stem with a `.obj` suffix |
| `--auto-groups off\|crease` | off | on the single selected mesh, give an otherwise ungrouped result deterministic `crease_0`, `crease_1`, … face groups. Faces join across manifold edges below the resolved `--sharp-edge` angle; this affects output group metadata, not mesh geometry, materials or normal smoothing. Existing named OBJ groups take precedence. With crease grouping enabled, input GLB that already carries selected-mesh `AR_faceGroups` is rejected rather than reusing stale face indices. All-node multi-mesh GLB export and GLB LOD export are unsupported. The selected-node path (OBJ output, GLB sidecar, or `--auto-select`) can still group the selected node of a multi-mesh input. OBJ writes `g`; GLB writes `extras.AR_faceGroups`. The opt-in `result.autoGroups` block reports `mode`, `applied` and `generatedGroups`; it is absent when off. |
| `--auto-groups uv-chart` | off | Groups faces in the primary OBJ or plain GLB exported from OBJ input, or in the primary GLB remeshed from a binary GLB containing one static node, one mesh and one primitive, with corner or seam UVs; use a `.glb` output path for GLB-only export. The two corresponding corner UVs on a manifold mesh edge must match within `1e-6` per U/V component, without tile wrapping. Disconnected or non-manifold matches do not join. For GLB, UVs are the serialized FLOAT `TEXCOORD_0` values after vertex welding; IDs follow `AR_quads` face order across material primitives of the single exported mesh. This is not an internal chart or source-seam ID. Authored named OBJ groups take precedence and bypass chart-data validation. GLB input with existing `AR_faceGroups` is rejected instead of reusing stale face indices; text glTF input, multi-node/mesh/primitive GLB input, skin/morph/animation, GLB-to-OBJ, and GLB input with check-only or auto-select are unsupported. No dual OBJ+GLB output, GLB LOD, GLB baking, quantization, compression, or vertex/hybrid UVs. Incomplete or degenerate corner UVs fail without writing the primary output. Generated names are `chart_0`, `chart_1`, … by first exported face. |
| `--no-flow-metrics` | off | skip the flow block's reference pass (crease coverage, false creases, edge flow); ring closure needs no reference and is still measured |
| `--report PATH` | | also write the result event to a dedicated file as one JSON object, including for `--check-only` and multi-mesh GLB runs |
| `--report-handles` | off | append `handles[]`: per shell a box, the handle count and the tree-cotree generators |
| `--json` | off | JSON-lines protocol on **stdout** (see below) |
| `--progress` | off | human readable progress on **stderr** |
| `--verbose` | off | per-phase report |
| `--log-level quiet\|normal\|debug` | normal | `debug` adds the per-step and per-hole traces the core keeps for diagnosis |
| `--help-all` | | every switch this build parses, including the advanced, legacy and deprecated ones (see "Two help surfaces") |
| `--version`, `--help` | | `--help` prints the core subset of this table |

Exit codes: `0` success, `1` usage/input error, `2` remeshing failed, `3` output
or requested report write failed. Use a separate `--report` path in an existing
directory. It can replace an empty file or an earlier CLI report, not unrelated data. If
report writing fails, a `--json` stream ends with an `error` instead of a
`result`. Mesh outputs already written are left in place. Treat the exit code
as authoritative; an old report left in place is not a receipt for a failed run.
If every island in a remesh fails parameterization, the run fails without writing
an empty mesh. A partial result can still succeed with an island warning.

This table covers the everyday surface, not every row the build parses: the full
surface is 123 flags, listed by `autoremesher --help-all` and snapshotted in
`docs/cli-help-all.txt`, with per-flag `kind`/`range`/`defaultValue` in
`docs/cli-contract.json`.

**Remeshing a grouped GLB.** When a mesh to be remeshed carries `extras.AR_faceGroups`,
GLB output is rejected before writing, even with grouping off or an unchanged target
face count. The IDs follow the old polygon order; they are not surface attributes.
Read-only preflight and unmodified sibling meshes do not require transferring IDs.
To generate groups again, start from the original ungrouped geometry.

**Material variants.** GLB output refuses to remesh a mesh with per-primitive
`KHR_materials_variants` mappings: recreating primitives from default material
slots cannot preserve all variant assignments. A global variants list alone
does not block export. Read-only preflight and unchanged sibling meshes remain
available; the latter keep their original primitive mappings. Selective all-node
baking keeps a sibling’s original variant material and gives the rebaked mesh
a separate material slot. The single-target writer cannot isolate these slots,
so it rejects a bake sharing a material with an untouched variant.

**Blender 5.3.0 GLB handoff.** Stock Blender imported triangles, UVs and
materials in the UV-chart test. It kept `AR_faceGroups` names and accessor
numbers as mesh custom properties, including after reopening the `.blend`,
but did not create per-face chart membership. Re-exporting with custom
properties copied the numbers without preserving the referenced arrays, so
those properties can point to unrelated or missing accessors. Keep the
original AutoRemesher GLB and record its hash. If chart identity matters, use
a consumer that verifies the file and validates and decodes `AR_faceGroups`
against its accessors and `AR_quads` face order. Material slots, UV appearance
and copied properties do not verify that binding. To check structural integrity,
run `python tools/asset_preservation_gate.py --output original.glb`: it checks one
unsigned group ID per `AR_quads` face in the embedded GLB buffer, referencing
a name or the ungrouped sentinel. This alone cannot detect a valid-looking
permutation of IDs or prove
the author intended a particular face assignment.

## Two help surfaces: `--help` and `--help-all` (M15)

`autoremesher --help` prints the **core** surface: the switches a normal run needs.
`autoremesher --help-all` prints every switch this build parses, and marks a
deprecated one with the spelling to use instead.

The split rides on the row itself: `kFlags` in `src/cli/cli_spec.cpp` is one
123-row table, and a trailing field on the row says what the flag is.  A row
without a tier field is **core**, `Tier::Advanced` keeps it for `--help-all`, and
`Tier::Deprecated` also names its replacement.  A new switch is therefore visible
in `--help` until somebody hides it on purpose.

`docs/cli-contract.json` carries the same decision: every flag entry has
`"tier": "core" | "advanced" | "deprecated"`, and a deprecated one also carries
`"replacement"`.  Both keys are **additive** - a consumer that predates M15 keeps
working by reading `flag`/`kind`/`defaultValue` as it did and ignoring the two new
fields.  The batch switches (`--report`, `--report-handles`, `--progress`,
`--check-only`, `--preset-file`, `--unit-hint`, ...) are Advanced on purpose: they
are workflow plumbing rather than remeshing knobs, and a batch runner that wants
them reads `--help-all`.

`python tools/gen_cli_spec.py --check` re-renders
`docs/cli-help.txt`, `docs/cli-help-all.txt`, `src/cli/cli_usage_generated.h` and the
contract's flags array from that one table, and fails when

* `--help` would list more than 41 flags (`CORE_FLAG_BUDGET`) or more than 120
  lines (`HELP_LINE_BUDGET`), or
* `--help` is not at least 50% smaller than `--help-all` (the M15 acceptance
  criterion, in `HELP_SHRINK_MIN`), or
* a `Deprecated` row names no replacement, or replaces something that is not
  deprecated, or
* a flag in the table has no `"since"` round in the contract.

`tools/smoke_contract.py` asserts the same thing on the built binary: every contract
flag appears in `--help-all`, `--help` lists exactly the `"tier": "core"` entries,
`--help` is at most half the lines of `--help-all`, and a run with a deprecated
spelling exits 0 while warning.

### Deprecated flags

A deprecated spelling is still parsed and still produces the same mesh.  The run
emits one structured warning per spelling, after the whole command line is known
(so `--json` and `--log-level` decide how it is delivered):

```json
{"type":"warning","code":"deprecated_flag","value":0,
 "message":"--verbose is deprecated; it is still parsed, and it will be removed in a later release. Instead: --log-level debug",
 "suggestion":"--log-level debug"}
```

The deprecation notice is **exempt from the log level**: `--quiet` (and
`--log-level quiet`) silence the narration, not the one line that says the command
line will stop working, so it always reaches stderr; with `--json` it is
additionally one line on stdout, so a batch runner can count it.  One run emits each
spelling once, whatever its position on the command line.

The third column is the `replacement` the contract carries, verbatim: it is what
the warning's `suggestion` says and what `--help-all` prints in brackets.

| deprecated flag | replacement | why |
|---|---|---|
| `--model-type T` | `--preset` | alias kept for scripts written before `--preset` existed |
| `--exact-target-quads` | omit it (default on), or `--legacy-target-quads` to turn it off | asserts the default; the legacy spelling is the switch that changes behaviour |
| `--relative-tolerance` | omit it (default), or `--absolute-tolerance` for the other weld mode | asserts the default |
| `--graded-holes` | omit it (default), or `--legacy-holes` for the legacy pass | asserts the default |
| `--seal-closed-holes` | omit it (default), or `--no-seal-closed-holes` to turn it off | asserts the default |
| `--clean-degenerate` | omit it (default), or `--no-clean-degenerate` to turn it off | asserts the default |
| `--uv-split-self-overlap` | omit it (default), or `--no-uv-split-self-overlap` to turn it off | asserts the default |
| `--transfer-skin` | omit it (default on), or `--no-transfer-skin` to turn it off | asserts the default |
| `--keep-all-islands` | `--keep-island-fraction 0` | the same thing, spelled as a fraction |
| `--verbose` | `--log-level debug` | one switch for the level instead of two |
| `--quiet` | `--log-level quiet` | one switch for the level instead of two |

**Retirement.**  These stay for the whole 1.4.x line and go away no earlier than
1.5.0.  The two that change only how a run reports itself (`--verbose`, `--quiet`)
may instead move to the `AR_*` environment-variable pattern the legacy algorithms
use (`AR_LEGACY_EXTRACT`, `AR_LEGACY_UV`) rather than disappearing from the command
line.  The same schedule covers the deprecated **values**, which are documented here
but not (yet) warned about:

| deprecated value | use instead | removal |
|---|---|---|
| `--uv-mode seam` | `--uv-mode corner` | 1.5.0 (it already warns `uv_mode_seam_is_corner`) |
| `--symmetry-mode mirror-half` | `--symmetry mirror` | 1.5.0 |
| `--log-level 0` / `1` / `2` | `--log-level quiet` / `normal` / `debug` | 1.5.0 |
| `--log-level silent` | `--log-level quiet` | 1.5.0 |
| `--log-level verbose` | `--log-level debug` | 1.5.0 |

## JSON lines on stdout (`--json`)

One JSON object per line, flushed as it happens. The GUI reads stdout line by line.

```json
{"type":"start","version":"1.2.0","input":"C:/m/a.obj","output":"C:/m/a_remeshed.obj","targetQuads":20000,"vertices":51234,"triangles":102400,"preset":"organic","exactTargetQuads":true}
{"type":"input","topology":{"vertices":51234,"faces":102400,"quads":0,"nonQuads":102400,"triangles":102400,"boundaryEdges":5950,"boundaryLoops":412,"nonManifoldEdges":3,"components":7,"degenerateFaces":0}}
{"type":"warning","code":"input_open_boundary","value":5950,"message":"input has 5950 boundary edge(s) in 412 loop(s); remeshing does not stitch input boundaries, so the output keeps a boundary there"}
{"type":"progress","value":0.42,"status":"Quad extraction"}
{"type":"report","lines":["Analyze input topology: 12.1 ms","Islands: 7, input triangles: 102400","..."]}
{"type":"result","output":"C:/m/a_remeshed.obj","seconds":12.31,"vertices":18422,"quads":19977,"nonQuads":23,"triangles":102400,
 "requestedQuads":20000,"quadsError":-0.0011,"exactTargetQuads":true,"preset":"organic","islands":7,"coresBusy":6.8,"peakMemoryMb":2175.8,
 "topology":{"input":{"...":"same fields as the input event"},"output":{"boundaryEdges":0,"boundaryLoops":0,"nonManifoldEdges":0,"components":7,"degenerateFaces":0}},
 "holes":{"filled":3,"ignored":1,"facesAdded":42},"patches":{"kept":7,"dropped":2},
 "uvs":true,"uvCorners":79840,"normals":true,
 "deviation":{"samples":18422,"unresolved":0,"mean":0.000119,"p50":0.000081,"p95":0.000375,"max":0.000856},
 "symmetry":{"axis":"x","seamVertices":168,"clippedFaces":176,"mirroredFaces":3227,"verticesBefore":6278,"verticesAfter":6446,"plane":0,"tolerance":0.0069},
 "phases":[{"name":"Analyze input topology","ms":12.1,"accumulated":false},{"name":"Solve frame field","ms":267.8,"accumulated":true}]}
{"type":"error","message":"failed to load input.obj"}
```

An OBJ or GLB mesh export filesystem error (exit `3`) can add `fileError`
to the terminal event without changing its `type` or `message`:

```json
{"type":"error","message":"failed to write missing/out.obj","fileError":{"stage":"open-temp","errno":2,"osMessage":"No such file or directory"}}
```

The stage is `open-temp`, `write-temp`, `flush-temp` (closing the stdio stream),
or `replace-output`. The last stage includes the final remeshed multi-mesh
publication; its error is from the operation that failed after any existing
replacement fallback, not necessarily the first rename. `flush-temp` is not
an fsync or a durability promise. `errno` and `osMessage` are present only
when the C runtime provides an error number; they can vary by platform.
The all-passthrough scene copy, sidecars and report writer are outside this
contract. No `fileError` is added to successful runs or non-export errors.

Rules:
- `progress.value` is 0..1 and never decreases; `status` is the current pipeline step name.
- Progress events are throttled to at most ~25 per second.
- Exactly one `result` or one `error` terminates the stream, then the process exits.
- `report` is emitted only when `--verbose` is also given.
- `input` arrives once, before the run: the topology of the mesh as handed in, so a
  caller can refuse a shell with thousands of boundary edges before paying for it.
- `warning` events may appear anywhere between `start` and the terminating event.
  Every code the binary can emit is in the table below; the input and target ones
  (`input_open_boundary`, `input_non_manifold`, `input_multiple_components`,
  `input_degenerate_faces`, `holes_left_open`, `target_quads_off`) are the ones a
  caller sees most.

`warning` `value`/`message` are decided at the emit site: `code` is the stable handle, `message` is
prose for a human, `value` is whatever number made it fire. Every code `src/cli/` can emit:

| code | when it is emitted |
|---|---|
| `bake_channels_require_bake` | `--bake-orm`/`--bake-height`/`--bake-id` given without `--bake-textures`; nothing baked |
| `bake_geom_no_high_poly` | geometric bake requested but the input's high-poly geometry is empty |
| `bake_material_failed` | one material baked to no valid texels, so it is skipped |
| `bake_mirrored_uv_overlap` | `--bake-textures` produced a material with mirrored UVs left unpacked by `--no-uv-pack` or `--uv-mode vertex`. Baked channels can lose differences between the two sides; use `--uv-mode corner` and omit `--no-uv-pack` to pack them separately. The bake is not rejected. |
| `bake_no_source_uvs` | the input scene carries no high-poly UVs to resample |
| `bake_normal_failed` | one material produced no normal texels under `--bake-normal` |
| `bake_pixel_budget_exceeded` | run-wide texel budget hit; the mesh keeps its input materials |
| `bake_textures_requires_glb` | `--bake-textures` without a `.glb` input and `.glb`/`.obj` output |
| `budget_calibration_stale` | measured extraction yield explains the count miss; the constant is stale |
| `budget_efficiency_clamped` | caller calibration efficiency was NaN, <=0 or outside [0.5,1.2]; clamped |
| `collision_empty` | no island produced a collision body (all degenerate); visual mesh unaffected |
| `collision_not_enclosing` | the collision proxy leaves remeshed vertices outside it; `hull` would enclose |
| `cover_attempts_capped` | `--cover-attempts` asked for more solves than the library cap allows |
| `glb_skin_reference_detached` | skinned GLB output with no transferred weights: `node.skin` detached, `skins`/`animations` kept |
| `input_corners_dropped` | OBJ face corners named vertices past the vertex count and were dropped |
| `input_faces_skipped` | faces with fewer than three usable vertices, or invalid or degenerate n-gons, were skipped |
| `input_gltf_possible_attribute_seams` | In glTF `--check-only`, all indexed boundary edges have exact opposite pairs at UV, normal or material changes in the selected mesh. Comparing positions gives one closed shell with appreciable enclosed volume at the mesh scale; `value` is the unchanged raw boundary count. Compare with explicit `--weld-input-tolerance 0.000001` and verify the joins before remeshing. No default welding. The bounded check skips meshes above 50,000 vertices or triangles or with more than 256 face corners at an exact position; silence does not prove an open surface. |
| `island_extraction_refused` | extractor refused islands: a pass-order/build invariant, not an input problem |
| `island_target_floored` | small island's rounded quad budget was 0; floored up to 1 |
| `lod_budget_clamped` | level budget above `--target-quads`; capped at the base budget |
| `lod_budget_off` | level landed outside 0.75x..1.33x of its budget; file still written |
| `lods_bake_not_shared` | `--bake-textures` with `--lods` but neither `--lod-bake per-level` nor `shared` |
| `lods_requires_glb` | `--lods` was given but the run writes no `.glb` |
| `material_boundaries_dropped` | `--symmetry` mirror rewrote faces; material ids dropped, no groups exported |
| `multi_mesh_node_failed` | one mesh node failed to remesh and passes through unchanged |
| `multi_mesh_symmetry_skipped` | node symmetry match below `--symmetry-min-match`; symmetry skipped for it |
| `normalize_skipped_skinned` | `--pivot`/`--up-axis`/`--normalize-scale` skipped on skinned output to keep bind matrices |
| `ring_closure_low` | under 60% of quads sit in a closed edge ring |
| `seam_budget_exceeded` | seam edges per 1000 faces exceed the UV seam budget |
| `skin_sidecar_without_transfer` | `--export-skin` asked for but no skin transferred; no sidecar written |
| `skin_transfer_failed` | transfer left some vertex without a legal skin; no weights written |
| `uv_face_channel_incomplete` | no UV channel survived: per-face chart transfer failed for an island |
| `uv_pack_skipped` | layout not packed; charts keep cover placement and may overlap |
| `uv_planar_fallback` | faces with zero transferred UV area fell back to local planar projection |
| `uv_vertex_channel_dropped` | vertex-UV bookkeeping lost the topology link; per-face UVs are written |
| `uv_vertex_channel_incomplete` | an island could not UV every vertex; per-face UVs are written |

- `result` always carries the flat v1 keys (`output`, `seconds`, `vertices`, `quads`,
  `nonQuads`, `triangles`), so an existing reader keeps working; the nested blocks are
  additive. `holes.ignored` counts boundary loops longer than 65 edges that graded
  filling refuses to close without `--projected-caps`.
- `uvs` is true only when every face got a UV; `uvMode` says which channel was used
  (`corner` = one vt per face corner, `vertex` = one per vertex, `hybrid` = vertex
  plus corners for the faces the vertex UVs would stretch); `uvCorners` is the number
  of `vt` lines written. `normals` reports the `vn` lines.
- `phases[].accumulated` marks per-island sums: `accumulated / wall clock` is the
  parallelism that phase reached. `coresBusy` is measured, not summed: it is the
  process CPU time (`GetProcessTimes` on Windows, `CLOCK_PROCESS_CPUTIME_ID`
  elsewhere) burned between the start and the end of the parallel phase, divided by
  the wall clock of that same window, so it is a real core count and can be used as
  a gate. It reads about 1.0 on a single-shell input because one island is one unit
  of parallelism, not because the measurement is capped; on a platform with no
  process CPU clock it falls back to the island sums and the phase line says so.
- `peakMemoryMb` is the high-water mark of the process's resident set for the
  whole run, in mebibytes: `PeakWorkingSetSize` on Windows (`GetProcessMemoryInfo`),
  `ru_maxrss` from `getrusage` on Linux and macOS. The Windows counter is the one
  `arbench` prints, so a report and a benchmark of the same job can be compared
  without a conversion. It is read after the export because that is the only
  moment the mark is final. It is a number for sizing a machine and for comparing
  two runs of the same job, not a property of the mesh: it moves with the thread
  count and the allocator, it is `0` on a platform that reports neither counter,
  and it must not be compared against a fixed threshold.
- Human diagnostics never go to stdout when `--json` is set (stderr only).

## Solver path, and what may be compared byte for byte

The normal equations are solved one of two ways (`src/core/numeric/constrainedleastsquares.cpp`).
Which one ran is a property of the run, not of the input only, so it is reported in
`runConfig.solver`, and every tool that compares two outputs has to read it first:

| field | meaning |
|---|---|
| `name` | the compiled backend (`eigen-simplicial-ldlt`, or the vendor LLT when MKL / Accelerate is in the build) |
| `threads` | the solver backend's own thread count; the CLI's `--threads` is `effective_params.threads`, a different number |
| `minSize` | below this many variables the simplicial solver beats PARDISO (default 50000; `AR_PARDISO_MIN_SIZE` overrides it, there is no CLI flag). Only an MKL build has a PARDISO to choose between, so the field reads `0` otherwise |
| `pcgThreshold` | the non-zero count above which the iterative path takes over; `-1` means off, `0` means "every system" |
| `pcgFactorizations` | how many factorizations this process ran on the iterative path; `0` proves the direct path |

If constrained IC-PCG fails, the solver can retry with a direct factorization
for systems of at most 4,096 unknowns. Above that limit it reports the failure
rather than allocating a potentially large direct factor. This is a limit on
the fallback matrix size, not on total process memory.

**The direct path is bit-for-bit reproducible.** The same input, the same flags and the
same build produce the same bytes across thread counts (ARCHITECTURE.md §3.3), and the
direct solver is a fixed LLT over a deterministic assembly order, so a SHA-256 of its
output is a legitimate golden baseline — that is what `tools/eqcheck.py` and the
`anchors` gate hash.

**The IC-PCG path is reproducible to a tolerance, not to a hash.** It stops when the
residual is small enough (`AR_SOLVER_PCG_TOLERANCE`, default `1e-10`), so its
coordinates land a few ULPs away from the direct ones — on the gate's 2000-quad sphere,
2.1e-09 — and that difference is not a defect. The contract it is held to, and the one
`tools/gates/pcg_determinism_gate.py` (registry id `pcg-determinism`) enforces on every
CI run, is:

* `v` / `vt` / `f` counts exactly equal to the direct run's;
* the face table (the OBJ `f` lines, corner for corner) exactly equal, line by line;
* every coordinate within `1e-6`, absolute and relative: `|a - b| <= 1e-6 + 1e-6 * |a|`
  (the `numpy.allclose` form — a closed mesh crosses the coordinate planes, and a bare
  `|a - b| / |a|` on a component near zero reports 2e-05 for a 2e-09 agreement).

A PCG run is therefore **not** a SHA-256 golden baseline: hash the direct path, and compare
a PCG run with the three statements above. Anything looser than that is caught, not waved
through — the gate also runs the same comparison at `AR_SOLVER_PCG_TOLERANCE=1e-2` and
requires it to FAIL (1994 differing face lines and a 1.99-unit coordinate shift on the
same fixture), so a green gate is evidence and not an empty one.

Switches, all read through `getEnvironment()` and therefore echoed in `runConfig.env`:
`AR_SOLVER_PCG_ALWAYS=1` (iterative at every size), `AR_SOLVER_PCG_THRESHOLD=<nnz>` /
`-1` / `off`, `AR_SOLVER_PCG_TOLERANCE`, `AR_SOLVER_PCG_ITERATIONS`;
`AR_SOLVER_TRACE=1` prints `[solver] <path> rows= nnz=` per factorization.

## Go GUI side

The GUI (`gui/`, module `autoremesher-gui`) is a single pure-stdlib binary:
local HTTP server + embedded web UI, opens the browser on start. It never links Qt.
It locates the CLI as: `--cli` flag, else next to its own executable, else `.`, else PATH.
## GUI behaviour worth knowing (as implemented in `gui/`)

- The GUI always passes `--json --verbose` and always sets `--output` to a path in
  its temp workspace, so it never depends on the `<stem>_remeshed.obj` default.
- It probes the CLI with `--version` (3 s timeout); the first stdout line becomes the
  version shown in the UI. A CLI that prints nothing there reports an empty version.
- Cancellation is a GUI concept only: the CLI process tree is killed and the SSE
  stream ends with `{"type":"end","state":"cancelled"}`. Exit codes are ignored for
  a cancelled job.
- `--graded-holes` and `--relative-tolerance` are defaults and are never passed;
  only `--legacy-holes` is passed when the user opts into legacy hole filling.
- The GUI sends `--exact-target-quads` explicitly and its checkbox starts checked; the
  CLI now defaults to the same path, so the two agree without the flag. Scripts that
  pinned the old output should pass `--legacy-target-quads`.
- Static assets are served under `/s/<token>/`; every `/api/*` call needs the token
  as `?token=`, `X-AR-Token` header or cookie. The page HTML never contains it.

### Flags added in 1.3 (additive; every old flag keeps its meaning)

| flag | default | meaning |
|---|---|---|
| `--check-only` | off | analyse the input and exit: area, volume, bbox, unit guess, shell and boundary counts, degenerate edges, plus a parameter `advice` block. Writes no mesh; `result` carries `"checkOnly": true` and `"output": null`. |
| `--preset-file PATH` | — | flat JSON object of knobs, applied **after** `--preset` and **before** the command line: a flag the caller passed always wins. An unknown or malformed key warns instead of being ignored silently. |
| `--symmetry check\|snap\|mirror` | mirror | what the pass does: `check` only measures, `snap` moves the near-plane vertices without cutting, `mirror` is the historical cut-weld-mirror. `mirror-half` is accepted as a deprecated synonym. |
| `--symmetry-mode M` | mirror | the same choice spelled out, for scripts that pass the axis separately. |
| `--symmetry-keep positive\|negative` | positive | which side `mirror` keeps. |
| `--clean-degenerate` / `--no-clean-degenerate` | on | weld zero length edges and drop degenerate / duplicate faces at the end of extraction. Off restores the pre-1.3 file, for an A/B run. |
| `--max-aspect F` | 0 | reserved for the aspect clamp; 0 removes only the degenerate cells. |
| `--unit-hint mm\|cm\|m` | guess | only changes the unit `unit_guess` reports, never a threshold. |

### `result` blocks added in 1.3 (all additive)

```json
{"type":"result","quads":19697,"quadsError":-0.0152,
 "topology":{
   "input":{ "…":"unchanged" },
   "internal":{ "vertices":20170,"faces":20169,"quads":19662,"boundaryEdges":37,
                "edgesWithMoreThanTwoFaces":0,"nonManifoldEdgesBlender":37,
                "components":15,"degenerateFaces":0 },
   "exported":{ "…":"the same fields, measured by re-reading the written OBJ" },
   "same":true,
   "output":{ "…":"alias of internal, kept for v1 readers; removed in v2" } },
 "quality":{"poles_pct":9.87,"pole_count":1991,"interior_vertices":20168,
            "valence_max":14,"valence_hist":{"3":819,"4":18180,"5":902,"gt5":144},
            "edge_len":{"min":0.0,"p50":0.0027,"p95":0.00393,"max":0.00832},
            "quad_aspect":{"p50":1.34,"p95":3.57,"max":268.4},
            "quad_aspect_area":{"max":128.4},
            "zero_length_edges":0,"degenerate_faces":0},
 "budget":{"requested":20000,"actual":19697,"error":-0.0152,
           "withinTolerance":true,"mode":"solved","non_quads":507},
 "unit_guess":"m","unit_scale_to_mm":1000,
 "patches":{"kept":16,"dropped":0,"welded_vertices":812,"remaining_shells":15,
            "reason":"gap_exceeds_tolerance"},
 "uvStats":{"mode":"corner","area":1.2255,"overlap_pct":67.5,"chart_count":0,
            "max_stretch":4.1,"median_stretch":1.8,"stray_triangles":0,"bakeable":false},
 "symmetry":{"axis":"x","mode":"check","keep_positive":true,"match_pct":1.8,
             "max_deviation":0.00062,"mean_deviation":0.0002,"plane_estimate":-0.0091,
             "matched_vertices":136,"considered_vertices":7487,
             "snapped_verts":0,"max_snap":0.0,"snap_tolerance":0.0},
 "effective_params":{"targetQuads":20000,"adaptivity":0.3,"…":"every knob, after preset and preset-file"}}
```

Conventions worth knowing:

- **`topology.internal` vs `topology.exported`**: the first is the mesh the core
  measured, the second is what the written file contains, re-read and re-analysed
  with the same rules; `same` is true when every field agrees. They differed in
  1.2: the cleanup passes left duplicated faces in the file, which turned boundary
  edges into three-face edges, and an outside tool that drops duplicate polygons
  (Blender's importer does) then described a different mesh than the JSON did.
- **Non-manifold means two things.** `nonManifoldEdges` (historical) counts edges
  used by more than two faces; `nonManifoldEdgesBlender` also counts boundary
  edges, which is what Blender's Non Manifold select picks up.
- **`quality.poles_pct`** counts vertices away from the border whose valence is
  not 4, over the interior vertex count. `valence_hist` is over interior vertices,
  `valence_max` over all of them. `valence_max_interior` / `valence_max_boundary`
  split that maximum by population, and `valence_above_six` counts the interior
  vertices above 6: a six-valent fan where quads meet an opening is how a border
  closes, while the same fan one ring inside is a pole defect, and a cap written
  on `valence_max` alone cannot tell them apart.
- **`quad_aspect`** is `max_edge / min_edge`; `quad_aspect_area` is
  `max_edge^2 / (4*area)`, the area-relative convention Blender-based tooling uses.
- **`uvStats.area`** is the summed UV area of the layout as written; above 1 the
  layout overlaps itself and a bake smears two faces onto the same texels.
  `bakeable` is true only when `area` is in (0,1] and `overlap_pct < 1`.
- **`uvs` stays a boolean** in v1; `uvStats` is the measured object beside it.
- **`patches.reason`** is empty when the shell count is the design and names the
  cause otherwise: `no_weld_requested`, `open_holes`, `gap_exceeds_tolerance`.
- Warning codes added: `output_reload_failed`, `symmetry_mismatch`,
  `symmetry_clip_heavy`.

### `result` / flags added in 1.4 (all additive)

| flag | default | meaning |
|---|---|---|
| `--uv-pack-items chart\|face` | chart | how the UV layout is packed. `chart` keeps the cover's charts whole (a seam only where the cover changes chart, but intra-chart extrapolation error shows up as overlap: 4.9-14.7% of the covered cells). `face` gives every face its own box: overlap 0.10-0.68% and `bakeable: true`, at the price of a seam on every edge and a lower `area` ceiling. |
| `--no-seal-closed-holes` | off (sealing is on) | keep the historical 8/65 edge hole thresholds even when the input had no boundary at all. On a closed input every loop is an extraction artifact, so by default they are all capped; this switch restores the old behaviour for an A/B run. |
| `--max-aspect F` | 20 | **best effort**, and now documented as such: quads only (triangles and n-gons are untouched), one pass at the end of extraction, and a quad whose short side cannot be collapsed without giving some edge a third face is left as it is. |

New `result` fields:

```json
"aspect_clamp":{"threshold":20.0,"collapses":34,"faces":34,"rejected":0,"too_long_remaining":0},
"budget":{"requested":6000,"actual":5188,"error":-0.1353,"withinTolerance":false,
          "faces":5613,"face_error":-0.0645,"faces_within_tolerance":false,
          "mode":"solved","non_quads":425,
          "suggestion":"the face count is within tolerance; the gap is the non-quad faces ..."},
"holes":{"filled":213,"ignored":0,"facesAdded":1723,"sealed_closed_input":95},
"uvStats":{"mode":"corner","area":0.205,"overlap_pct":0.579,"chart_count":5950,
           "max_stretch":95.6,"median_stretch":1.03,"stray_triangles":0,"bakeable":true,
           "packed":true,"packed_charts":5950,"pack_fill":0.41}
```

- **`budget.faces` / `face_error` / `faces_within_tolerance`**: a target of 20000 is a **face** budget, and a run can hit it while the quad count is 6-13% below, because the cleanup passes leave triangles and pentagons. `actual` / `error` / `withinTolerance` keep their v1 quad meaning; the face fields sit beside them and `suggestion` says which of the two missed.
- **`aspect_clamp`**: `rejected` counts faces the clamp had to leave alone, `too_long_remaining` counts quads still over the threshold when it gave up. `threshold: 0` means the clamp never ran (`--max-aspect 0` or `--no-clean-degenerate`).
- **`holes.sealed_closed_input`**: loops sealed only because the input was closed. They are also counted in `filled`; this field separates "the thresholds capped it" from "the closed-input rule capped it anyway".
- **`uvStats.chart_count`** is measured from the written file: it is the number of UV charts in the written layout, i.e. the same UV-connectivity measurement as `islands` (`uvIslands`), and is kept as a compatibility alias of that field. The packer's self-reported count stays in `packed_charts` and is never folded back into `chart_count`.
- **`--check-only`** now also reports symmetry: `symmetry.axes[]` with `match_pct` per axis (all three unless `--symmetry AXIS` names one), plus `verdict`: `mirror-half` at >=80% matched, `snap` at >=50%, `off` below. Measured cost: +46 ms on a 59,750-vertex mesh.
- Warning codes added: `closed_input_left_open` (a closed input still has boundary edges after sealing - a pinched loop that cannot be capped); `holes_left_open` now also mentions the closed-input rule.

### `result` / flags added in 1.5 (all additive)

The downstream consumer (whose requirements are maintained outside this repository)
measures a baked mask in Blender to learn what the packing cost it. The fields
below make that measurement unnecessary for the three numbers a packing decision
actually turns on, and are defined so *their* script reproduces them exactly on the
same file (verified: seams 509.4715 vs 509.47, islands 2,815 vs 2,815, texel/quad
10.5991 vs 10.60, required res 1258.13 vs 1258 on a 20,113-face remesh).

```json
"uvStats":{"mode":"corner",
           "packItems":"chart","pack_items":"chart",
           "islands":2815,"uvIslands":2815,
           "seams":10247,"uvSeams":10247,
           "seamsPer1kFaces":509.47,"seams_per_1k_faces":509.47,
           "coverageAnalytic":0.203304,"coverage_analytic":0.203304,
           "texelPerQuad":10.6,"texel_per_quad":10.6,"texelRes":1024,
           "requiredRes16Texel":1258,"required_res_16_texel":1258,
           "area":0.203304,"overlapPct":11.099,"overlap_pct":11.099,
           "chart_count":2815,"max_stretch":165.2,"median_stretch":0.57,
           "stray_triangles":58,"bakeable":false,"packed":true,
           "packed_charts":2807,"pack_fill":0.6174,"pack_attempts":3,
           "pack_split_charts":667,"pack_overlap_pct":11.099,
           "pack_welded_vertices":19614},
"suggestions":["raise --uv-pack-repairs (each extra pass splits the faces that overlapped and repacks) or use --uv-pack-items face"],
"build":{"version":"1.2.0","describe":"1.2.0-83-g8a1dccb-dirty",
         "built":"Nov 17 2026 11:27:21","executable_bytes":1794048}
```

- **`packItems`** (`pack_items`): which layout the numbers describe - `chart`,
  `face`, or `none` when the packer never ran (`--no-uv-pack`, or a
  `--uv-mode vertex|seam` per-vertex channel, which keeps the strip layout).
- **`islands`** (`uvIslands`): groups of faces joined across every manifold edge
  whose two faces agree on the UVs at **both** ends (coordinate equality within
  1e-6, never `vt` index equality - every corner of our files carries its own
  `vt`, so index equality would call every chart-packed face its own island).
  Face packing therefore reports one island per face by construction.
- **`seams`** (`uvSeams`) / **`seamsPer1kFaces`** (`seams_per_1k_faces`): the
  manifold edges whose two faces disagree, and that count per 1000 faces. A
  non-manifold edge (> 2 faces) neither joins nor counts: it is not a seam a baker
  can cut on.
- **`coverageAnalytic`** (`coverage_analytic`): alias of `area` - the summed
  fan-triangle UV area of the written layout. It is an **upper bound** on what a
  bake hits; a 1024² mask of the same layout measured 1.5-1.8x more, because every
  thin sliver still claims a whole texel.
- **`texelPerQuad`** (`texel_per_quad`, at `texelRes` = 1024²) and
  **`requiredRes16Texel`** (`required_res_16_texel`): `area * res² / faces` and
  `sqrt(16 * faces / area)` rounded to the nearest texel. The second one does not
  depend on `res`, so two budgets compare in one number.
- **`overlapPct`** (`overlap_pct`): unchanged measurement - percentage of covered
  cells of the 512² cover grid claimed by more than one triangle. The consumer's
  own 512² rasteriser reports 10.54% where ours says 11.10% on the same file; both
  are above the 10% bar that means "a bake smears texels", and ours is the more
  conservative of the two.
- **`suggestions[]`**: the switches this run thinks are worth trying, in the
  run's own words. Every entry is also emitted as a `warning` event with the same
  text in `suggestion`, so a log reader sees it once, in order.
- **`build`**: `version`, `describe` (git describe at configure time),
  `built` (`__DATE__ __TIME__` of the translation unit) and the size of the
  binary that wrote this line. Two builds of "1.2.0" differ by a commit and by a
  kilobyte; a report that cites only the version cannot be reproduced.

`--version` prints the same identity:
```
AutoRemesher 1.2.0+83-g8a1dccb-dirty Nov 17 2026 11:27:21 1794048 B
```

Warning codes added:

| code | when | what it tells the caller |
|---|---|---|
| `seam_on_every_edge` | `--uv-pack-items face` on a mesh above 10,000 faces | one island per face: a texture painted across the surface shows a border on every face (measured 2,007 seams per 1k faces) |
| `chart_overlap_high` | chart packing and `overlap_pct > 10` | raise `--uv-pack-repairs` or drop to face packing; those texels smear |
| `budget_overshoot` | `--target-quads < 12000` and the face count overshoots by more than 8% | request a 20000 target and decimate; small budgets overshoot by design |
| `shell_split` | the output has more than one shell | retry `--anisotropy 0.5` (measured 2 shells / 3 boundary loops -> 1 shell / 0 boundaries, crease 69.8% -> 76.0%, 13% faster) |
## morph and flow: the two blocks that used to need a second application

`result.morph` and `result.flow` are measured on the arrays that get written, and
every field is defined the way `quad_metrics.py` (the consumer's own 38-check gate)
defines it - same unique-edge population, same linear-interpolated percentile,
same epsilons - so the two numbers agree on the same file instead of describing
two different meshes.  Each value is emitted twice, camelCase and snake_case, with
the same number.

```json
"morph":{"quadRatioPct":97.683,"irregularVertexPct":8.946,"valenceMax":27,
         "valenceEntropyBits":0.5871,"polePer1kFaces":89.146,"edgeLenCv":0.4324,
         "edgeLenP90P10":4.7954,"quadAspectP95":3.6503,"quadAspectBadPct":4.1788,
         "quadAreaCv":0.6164,"quadNonplanarPct":15.6003,"quadTwistP95Deg":56.6588,
         "quadTwistBadPct":24.9097,"quadBowtieCount":0,"foldedEdgePct":0.3642,
         "budgetErrPct":1.765,"faces":20113,"quads":19647,...}
"flow":{"ringClosedFacePct":4.128,"ringComponents":1039,"closedRings":35,
        "openSteps":1940,"quadFaces":19647,"facesInClosedRings":811,
        "ringLenP50":21,"ringLenMax":300,"creaseCoveragePct":27.111,
        "falseCreaseCount":11,"outputCreaseEdges":3958,"referenceCreaseEdges":24514,
        "edgeFlowAlignP50Deg":17.973,"edgeFlowWithin15Pct":42.862,
        "edgeFlowEvaluatedEdges":22206}
```

Before painting a single remeshed mesh, save its `--report` with the source
and delivered mesh hashes, model units, target budget, and AutoRemesher build.
Use `result.morph.quadNonplanarPct` as a review cue when comparing revisions
of that source, with comparable units, budget, and polygon representation.
Require `result.morph.quads > 0`: a missing block (`--check-only` or automatic
multi-mesh GLB) or zero quads means not applicable, not a pass. These metrics
describe the remesher's quad array, not a fresh measurement of a Blender
reimport, re-triangulation, or post-export edits. Ratios and angles are
normally scale independent; absolute degeneracy tolerances can dominate at
very small coordinate scales. Curved surfaces can legitimately have nonplanar
quads. This is not a delivery gate or a test of flatness across an intended
planar patch in the source ([#235](https://github.com/Yscgreedy/autoremesher/issues/235)).

Definitions that are easy to get wrong, stated once:

- **populations**: unique undirected edges for every edge statistic; quads only for
  the per-face ones; interior vertices (no boundary edge touches them) for poles,
  irregularVertexPct and the valence entropy.
- **percentiles** are numpy's linear interpolation, not nearest rank.
- **`morph.quadNonplanarPct`** is the share of quads whose farthest corner is
  more than 5% of the longest edge away from that quad's own best-fit plane.
  It does not depend on the first corner or a triangulation diagonal.
- **`morph.quadTwistP95Deg`** is the p95 angle between the normals of triangles
  (0, 1, 2) and (0, 2, 3) in face order. **`morph.quadTwistBadPct`** is the share
  above 15 degrees; a degenerate triangle contributes 180 degrees. Cycling
  the corners of an unchanged skew quad switched the measured diagonal and
  gave 6.2 vs 41.5 degrees in a synthetic control. This is not an angle between
  neighboring faces or necessarily the angle a downstream importer will draw.
- **foldedEdgePct** counts boundary edges as folded (a surface that stops has no
  dihedral), which is what the consumer's script does.
- **rings** are connected components of a quad's two opposite-edge pairs joined
  across shared edges; a ring closes only when every step in it has both edges
  shared with another step.  A single non-quad face anywhere on a loop that wraps
  the shell opens it, so this percentage is not linear in the defect count.
- **legacy ring closure (#241)**. `ringClosedFacePct`
  (`ring_closed_face_pct`) is **deprecated**. It is
  `100 * facesInClosedRings / quadFaces`: each quad in at least one closed
  ring is counted once. With no quads, the field is 0. It typically reaches 100% on closed, manifold
  all-quad outputs. A boundary or a neighboring non-quad can interrupt a
  ring; this is not a measure of edge flow, spiral quality, or the percentage
  of rings touched by a boundary. The report marks the field with
  `ringClosedFacePctDeprecated: true` (and
  `ring_closed_face_pct_deprecated: true`).
- **boundaryPiercedRingPct** (`boundary_pierced_ring_pct`) measures boundary
  contact directly: the percentage of ring components (all `ringComponents`, closed or
  not) that own at least one **output boundary edge** - a unique undirected edge
  used by exactly one output face.  It is emitted together with
  **boundaryEdgeCount** (`boundary_edge_count`) and **boundaryLoopCount**
  (`boundary_loop_count`), which repeat `topology.exported.boundaryEdges` and
  `topology.exported.boundaryLoops`, so the number is never read without the
  mesh's open-boundary context.  On a closed output (`boundaryEdgeCount == 0`)
  the metric is not applicable and is reported as JSON `null` (no fake 0 or
  100); consumers print it as `N/A (closed)`.  The count and the loop count are
  always numbers.  `boundaryPiercedRings` (`boundary_pierced_rings`) is the
  numerator, and
  `boundaryPiercedRings / ringComponents * 100` is the percentage, rounded to 3
  decimals like the other percentages in `flow`. With no quad ring components,
  the percentage is also `null`.
- **crease coverage, false creases and edge flow** need the input surface and are
  `null` with `--no-flow-metrics`.

## Input face winding

Topology reports include `inconsistentWindingEdges` (two different faces
traverse the same manifold edge in the same direction) and
`nonOrientableComponents` (face reversals alone cannot orient the surface).
`input_inconsistent_winding` warns that a connected shell can be split into
remeshing islands; opt in to `--auto-fix-winding` to repair it.
`input_non_orientable` asks for a connectivity repair instead. The default
does not flip faces.

## self-intersection severity (#215)

`morph.selfIntersectingFaces` / `self_intersecting_faces` keeps its original
definition (faces involved in a non-adjacent triangle pair that
`trianglesProperlyIntersect` accepts).  The additive `si*` fields classify the
same non-adjacent face pairs the way `tools/metrics/si_severity.py` does, so a
report and the standalone severity tool agree on one file:

- **SI face pair** - a non-adjacent source face pair (fan-triangulated, pairs
  sharing any vertex index excluded, no positional welding) with at least one
  triangle pair that either **penetrates** transversally (both triangles strictly
  straddle the other's plane by more than `eps`, and their chords overlap on the
  plane-pair intersection line by more than `eps`) or **overlaps coplanarly**
  (positive intersection area above `eps * diag`, or `1e-7 * diag^2`).  `eps = 1e-7 * diag`, where
  `diag` is the bounding-box diagonal of the vertices referenced by faces.
- **contact** - touching within `eps` without positive penetration or overlap
  (vertex/edge touch, zero-length chord, coplanar boundary touch).  Contact is
  never counted as SI; `siContactFacePairCount` counts contact-only face pairs
  (face pairs already counted as SI are excluded).
- **penetration depth** - for a penetrating triangle pair (A, B), with signed
  vertex distances `dA` of A to plane(B) and `dB` of B to plane(A):
  `h_A = min(max(dA), -min(dA))`, `h_B = min(max(dB), -min(dB))`,
  `depth = min(h_A, h_B)`.  A face pair takes the maximum over its penetrating
  triangle pairs; `siMaxPenetrationDepthPct` (`si_max_penetration_depth_pct`) is
  the maximum over all penetrating SI face pairs, as `100 * depth / diag`.  It
  is the plane-side straddle amplitude, not an exact minimum translation vector.
  Coplanar overlaps carry no depth.  When there is no penetrating SI face pair
  the field is JSON `null` (with `siPenetratingFacePairCount == 0`), never a fake 0.
- **shells** - faces are in one shell when connected through shared edges (the
  Python tool's component definition).  `siSameShellFacePairCount` /
  `siCrossShellFacePairCount` split SI face pairs; `siSameShellFaceCount` /
  `siCrossShellFaceCount` are the unique SI faces in each class (a face touching
  SI faces in both its own and another shell appears in both face counts).
- **counts** - `siFacePairCount` is penetrating + coplanar-overlap SI face
  pairs, `siFaceCount` the unique faces in them, and
  `siPenetratingFacePairCount` / `siCoplanarOverlapFacePairCount` split SI face
  pairs by whether any triangle pair penetrates (a pair with both kinds counts
  as penetrating, matching the Python tool).

All count fields are emitted twice, camelCase and snake_case, with the same
value.  The fields are additive: existing consumers of
`selfIntersectingFaces` keep the same number.

## crease coverage: two directions, two names (1.6)

The consumer's gate (`quad_metrics.py`, `crease_coverage_pct`) measures the
**output to source** direction: how much of the output's edge set sits on a feature
of the input.  A remesh needs the other question as well - did every input feature
get an edge - and the two answers differ by 3-10x on the same file, so they cannot
share a name.  Since 2026-11-17:

- **`creaseCoverageSourceToOutputPct`** (`crease_coverage_source_to_output_pct`) is
  the recall direction, and it is the number **`creaseCoveragePct`** /
  `crease_coverage_pct` now carries - the name the consumer's gate reads, defined
  the way that gate defines it.
- **`creaseCoverageOutputToSourcePct`** (`crease_coverage_output_to_source_pct`) is
  the precision direction: the number this tool reported as `creaseCoveragePct`
  before 2026-11-17.  It is kept so a report that cites the old field keeps its
  meaning (an invented edge beside a crease is not a missed crease); it is never
  the field a gate compares.

Both are measured on the arrays that get written, with:

- **feature set `F`** - every unique edge of the *input* whose dihedral angle is
  `>= --feature-deg` (default 35), plus every input boundary edge (a surface that
  stops is a feature).  The dihedral is taken on the input's own triangulation,
  with the input's face normals.
- **sample set `S`** - for every unique edge of the *output*, the three points at
  t = 0.17, 0.5 and 0.83 along it.
- **tolerance** - 0.5 x the mean length of the output's unique edges.

```
creaseCoverageSourceToOutputPct = 100 * |{e in F : midpoint(e) within tol of some s in S}| / |F|
creaseCoverageOutputToSourcePct = 100 * |{s in S : s within tol of some midpoint(e), e in F}| / |S|
```

`--no-flow-metrics` leaves both `null`: the reference pass is what needs the input.
`--feature-deg` moves `F`; the consumer runs their gate at 35, so a run that needs
the two numbers to line up should keep the default.

Two fields ride on the same pass and are defined beside it:

- **`poleOnFeaturePct`** (`morph` and `flow`, same value) - of the interior poles
  (valence != 4, and no boundary or non-manifold edge touching them), the share
  within **1.5** mean output edges of a feature midpoint.  1.5, not the 0.5 the
  coverage uses: a pole is where an edge loop stops, and a loop may stop one face
  away from the crease.  `quad_metrics.py` (`pole_on_feature_pct`) uses the same
  band.
- **`falseCreaseCount`** - output edges whose own dihedral is above 45 degrees and
  whose midpoint is farther than **2** mean output edges from every feature
  midpoint: a fold the reference surface does not explain.

## `--uv-margin`, `--uv-mode seam`, `--uv-split-self-overlap` (1.6)

| flag | accepted | meaning |
|---|---|---|
| `--bake-textures` | off | re-bake each material's base colour from the high-poly source onto the remeshed UV atlas. A `.glb` output embeds the PNGs (`images`/`textures`/`materials[*].baseColorTexture`); a material that carries metallicRoughness/emissive/occlusion textures gets them re-baked too and bound as `pbrMetallicRoughness.metallicRoughnessTexture`, `emissiveTexture` and `occlusionTexture`; an `.obj` output writes `<out>_mat<N>_basecolor.png` plus `<out>.mtl` (`map_Kd`, and `map_Bump` with `--bake-normal`) and a `mtllib` line. Needs a textured `.glb` input; the projection is nearest-triangle with a 60° normal gate and the same material slot, and uncovered texels are dilated 16 px by nearest-source copy. Per-material atlases are expected (`--uv-pack-by-material`). |
| `--bake-normal` | off | also bake a tangent-space normal map (glTF +Y, OpenGL convention) from the high-poly vertex normals onto the low-poly frame, and bind it as `material.normalTexture`. Needs `--bake-textures`, a `.glb` output and the high-poly `NORMAL` attribute; a flat surface bakes to (127,127,255). |
| `--uv-pack-by-material` | on / off | pack every material slot into its own `[0,1]^2` atlas. The GLB writer already emits one primitive per slot, so overlapping atlases across materials are legal; the per-material table in the report (`uvByMaterial`) is what a baker checks. Needs remeshed material slots (`--material-boundaries` for OBJ, automatic for a GLB input). |
| `--uv-padding-px N` | `N >= 0` | pixel border around every island for a bake at `--bake-res`. The packer keeps `N / res` as the border and solves the shelf gap so the scaled gap is at least `2N` pixels; `0` keeps the historical `--uv-margin` layout. |
| `--uv-relax N` | 0 | extra guarded ARAP iterations per UV island after the initial flatten (0 keeps the historical 4). A pass that would flip a triangle is rejected, so a larger value trades time for lower angle distortion, never correctness. |
| `--bake-res R` | 512 / 1024 / 1536 / 2048 / 4096 | target texture resolution used to turn `--uv-padding-px` into UV units (default 2048). |
| `--uv-margin F` | `0 <= F <= 0.5`, or `-40 <= F < 0` | a gap between packed items, in layout units when `F >= 0`, and `|F|/100` of the average item size when `F < 0` (`-1` = 5%, `-40` = 200%). Out of range is a **hard error** (`rc=1`, message on stderr), because `+6` shrinks the usable square until every chart is scaled to nothing and the layout then measures `coverage 0, overlap 0` on an empty set - a collapsed file that reads as a clean one. |
| `--uv-mode seam` | synonym of `corner` | packing no longer cuts the mesh: `seam` writes the packed per-corner layout of `corner`, so `shells`, boundary edges and non-manifold edges are identical to a `corner` run, and a `uv_mode_seam_is_corner` warning says so. Cutting the surface is a separate operation (the consumer does it in Blender when it needs one), never a side effect of a layout. |
| `--uv-split-self-overlap` / `--no-uv-split-self-overlap` | on / off | after a layout is measured, each chart that claims its own texels is cut into pieces that do not, and every piece is packed in its own box inside the same bin. This is the pass that takes a chart layout from ~10% overlap to under 1%; the residual is *intra-chart*, so re-packing the chart's box cannot move it. It writes **only** the per-corner UV channel: `v`, `vn` and the face order are byte-identical to a run with `--no-uv-split-self-overlap`. |
| `--uv-overlap-target F` | `0 <= F <= 50` | the overlap percentage the repair loop aims at (default 1). The loop stops on the value, or when the attempt budget (`--uv-pack-repairs`) or the seam budget (800 per 1k faces) runs out; `overlapTargetReached` says which of the two happened, and `overlapCharts[]` names what is left. |

For glTF texture bakes, the source image is sampled using glTF's top-origin UVs and each texture's S/T address modes (repeat when unspecified). This applies to each baked slot separately, including the channels packed into ORM. Sampling uses the source `TEXCOORD_0`; selecting another UV set and applying `KHR_texture_transform` for the bake are not supported. The source filter remains bilinear. Baked GLB images and OBJ sidecars use the row order required by their respective exported UV conventions.

New `result.uvStats` fields:

| field | meaning |
|---|---|
| `splitCharts` / `splitFacesPct` | charts the self-overlap pass had to cut, and the share of faces that moved into a piece |
| `overlapIntraIslandPct` / `overlapCrossIslandPct` | of the double-covered cells of the 512x512 cover grid, the share claimed by one item against itself and the share claimed by two different items. The two add up to `overlapPct`; they settle "whose overlap is it" without a second rasteriser. Also as `...Cells`. |
| `overlapTarget` / `overlapTargetReached` | the bar this run worked towards, and whether it got there |
| `areaDistP99` (`area_dist_p99`) | per-face `uvArea / triArea`, divided by the mesh's median of that ratio, 99th percentile: how far the worst-stretched faces are from the typical one (a uniform layout is 1.0) |
| `angleDistP99Deg` (`angle_dist_p99_deg`) | per face corner, the absolute change between the 3D corner angle and the UV corner angle, 99th percentile over corners, in degrees |
| `texelCv` (`texel_cv`) | coefficient of variation of the per-face texel count at `texelRes`: the spread of texel density across faces |
| `itemsPer1kFaces` (`items_per_1k_faces`) | packed items per 1000 faces - the seam-density counterpart of `seamsPer1kFaces`, counted on UV equality (never on `vt` index: every corner carries its own `vt`) |

## uv packing telemetry

`result.uvStats` keeps the layout fields it had and adds what the repair spent:

| field | meaning |
| --- | --- |
| `repairsSpent` | repack+split passes actually run (0 = the first layout already met the bar) |
| `overlapBefore` / `overlapAfter` | overlap of the first layout and of the layout returned, percent on the 512x512 cover grid |
| `splitCharts` | faces cut out of their chart to stop them overlapping someone else |
| `overlapCharts[]` | the charts that still claim a texel twice: `{id, faces, cells, sharePct}`, worst first, at most 16 (`overlapChartsTruncated`) |
| `pack_seams`, `pack_seams_per_1k_faces` | seams the returned layout costs, counted on the same UV equality the file is measured with |
| `seamBudgetPer1kFaces` | the budget the repair refuses to cross (800) |
| `budgetStopped` | true when the repair stopped on that budget rather than on reaching the bar |

## topology guidance: `--auto-select`, `--density-*`, `--material-boundaries`, `--intent`, `--skin-map`

| flag | default | meaning |
|---|---|---|
| `--auto-select` | off | run several parameter candidates concurrently and keep the highest scoring one. Off is the historical single run, byte for byte: the `auto_select` block is then absent from `result`. |
| `--auto-candidates N` | 3 | how many candidates (`2..6`). The labels are `base`, `crease-tight`, `smooth-rings`, `balanced`, `medium-sharp`, `flow-soft`, plus `organic-fallback` for hard-surface when `N >= 4`; a candidate only moves `sharpEdgeDegrees` / `adaptivity` / `anisotropy` away from the values the run was given, so the mesh is never re-scaled behind the caller's back. `base`, `crease-tight` and the other parameter slots inherit the preset's feature policy; a candidate's own `sharpEdgeDegrees` only changes the detection angle, and `crease-tight` takes its direction (+15° / +0.15 adaptivity on hard-surface, −15° / −0.15 otherwise) from that policy, not from the preset name or a numeric threshold. The hard-surface `organic-fallback` is an explicit cross-policy safety candidate: it keeps the base parameters untouched and only declares `FeaturePolicy::Organic` (reported per candidate as `featurePolicy`). It starts at candidate 4 because replacing `smooth-rings` at candidate 3 regressed `rp_prep_solid@2000` SI 430→973; `base`/`crease-tight` are never silently changed to Organic. |
| `--density-from-vertex-color` | off | read the `r g b` tail of the OBJ `v` lines as a per-vertex density: `4^clamp(r - (g+b)/2)`, i.e. red `4x`, white `1x`, cyan `0.25x`. |
| `--density-map PATH` | none | one multiplier per line (`#` comments and blank lines skipped), clamped to `[0.25, 4.0]`. The count must equal the input vertex count, otherwise the run fails with `rc=1` instead of guessing. |
| `--material-boundaries` | off | OBJ `usemtl` boundaries become hard features: field alignment, quad loops and UV seams follow them, and the written OBJ keeps its `usemtl` groups. |
| `--intent M` | `default` | what the mesh is for: `static-detail` keeps wrinkles and allows anisotropy, `rigged-deform` suppresses static wrinkles, forces near-isotropic quads, aligns to bone axes and pushes poles out of bend zones, `cloth-sim` ignores static wrinkles and aligns free boundaries. `default` is the historical path. |
| `--skin-map PATH` | none | skeleton and skin weights for `--intent`: a `.skin` text sidecar or a rigged `.glb` (`JOINTS_0` / `WEIGHTS_0`; a bone axis comes from the first child's `translation` of each joint node). |

New `result` block (`--auto-select` only):

```json
"auto_select":{"winner":2,
  "candidates":[{"id":0,"label":"base","featurePolicy":"hard-surface",
                 "succeeded":true,"seconds":4.24,
                 "surfacePenalty":0.0,"hardPenalty":0.0,"score":81.42,
                 "quads":15290,"nonQuads":2,
                 "ringClosedPct":4.62,"polesPct":2.03,"valenceMax":7,
                 "selfIntersectingFaces":0,"scaledJacobianNegativePct":0.0,
                 "symRmsPctDiag":0.0,"creaseCoveragePct":95.2,
                 "params":{"sharpEdgeDegrees":60.0,"adaptivity":0.30,"anisotropy":1.00}},
                {"...":"one object per candidate, same fields, plus its own params"}]}
```

- **Selection order:** `succeeded`, then `surfacePenalty`, then `hardPenalty`, then
  `score` (ties within `1e-6` fall through to the next term).
- **`surfacePenalty` is the highest-priority hard term (#255), aligned with the
  #189 downstream-visible metrics:** `500 * selfIntersectingFaces +
  1000 * scaledJacobianNegativePct`.  A candidate with significantly dirtier SI
  or inverted-quad share cannot win on a topology proxy or on the quality score.
  `ringClosedPct` is still reported but carries no selection weight (#241).
- **`hardPenalty` is the next gate, not a weight:**
  `1000` per non-manifold edge, `500` per quad bowtie, `200 + 5*n` per boundary
  edge the closed input did not have, `100` per budget point above 8%, `50` per
  point of quad share below 98.5%, plus the Hausdorff and optional budget-gate
  terms.  A clean 60.0 has to beat a beautiful 84 that opened a hole, which is
  what makes the result safe to hand to a baker.
- **`score`** = the remaining historical ratios after `ringClosedPct` was removed
  as a selection weight (#241; it is reported, never scored).  Without deviation
  the weights are poles 0.20 + max valence 0.10 + shape (P95 aspect and twist)
  0.22 + crease / edge-flow alignment 0.15 + budget 0.05, divided by 0.72; with a
  deviation sample the weights are poles 0.16 + max valence 0.08 + shape 0.20 +
  crease / edge-flow 0.12 + deviation 0.15 + budget 0.05, divided by 0.76.  The
  division keeps both branches on the same 0..100 scale.
- **Scheduling:** candidates run in one batch when the input has at most four
  islands and two at a time above that, so a multi-shell asset does not double
  its peak memory. Only the winner pays for UV packing and the full report; the
  losers are released as soon as they are scored.
- **Density** is not just a resampling hint: the multipliers reach the target edge
  lengths, the per-face density of the cover and the scale field, clamped to
  `[0.25, 4.0]` overall and `[0.5, 2.0]` in the first stage. The global face
  budget still holds: a red/cyan hemisphere pair at `--target-quads 2000` lands
  2106 faces (+5.3%) with 1413 vs 693 faces, a 2.04x contrast.
- **`--skin-map`** text format, one record per line, at most four influences per
  vertex:

```
b <joint> <dx> <dy> <dz>          # bone axis of a joint
w <vertex> <joint> <weight> ...   # up to four joint/weight pairs
```

- **Skin transfer.**  A rigged `.glb` input (or an OBJ plus `--skin-map`) can
  carry its weights onto the remeshed mesh.  The transfer uses the output
  vertex normal and, when material slots are available, the source face
  material to reject a nearest face on the other side of a thin sheet; a vertex
  with no accepted candidate falls back to the plain nearest face, and the
  report's `skin.fallback` counts those.  Weights are merged per joint, cut to
  four influences, and renormalised to 1.  `--transfer-skin` is the explicit on
  form (the default); `--no-transfer-skin` skips the pass;
  `--export-skin PATH` also writes a text sidecar for the *output* mesh (it is
  not a `--skin-map` input, whose vertex count must match the input mesh).
  When the output is a `.glb` and the transfer succeeded, the primitives carry
  `JOINTS_0`/`WEIGHTS_0` and the original `node.skin` binding is kept; if no
  weights were produced, the binding is detached and the run says so.
- **Eight influences (#105).**  `--max-bone-influences 8` keeps the five to eight
  heaviest influences instead of cutting at four: the first four go to
  `JOINTS_0`/`WEIGHTS_0`, the rest to `JOINTS_1`/`WEIGHTS_1`, and the sum over
  *both* sets is 1.  The input side is read the same way, so a rigged `.glb` that
  already stores its fingers or face bindings in `JOINTS_1` transfers all eight.
  Any other value is refused rather than rounded.  Four is the default and is
  what every run before #105 wrote.
- **Second UV channel and morph tangents (#105).**  An input `TEXCOORD_1`
  (Lightmap/Detail) is interpolated with the same barycentric map as `COLOR_0`
  and written back as the output's `TEXCOORD_1`; `--no-transfer-texcoord1` leaves
  it behind on every rewritten mesh, not on passthrough siblings. For GLB output,
  the CLI refuses this opt-out before writing if a selected source primitive's
  material references UV1, either in the texture info or in its
  `KHR_texture_transform` override. It does not silently switch a material to
  UV0; keep UV1 or reauthor the binding before the run. A morph target's `NORMAL` and `TANGENT` deltas are migrated with
  it; the `TANGENT` delta keeps xyz only (glTF requires `VEC3` there) and the
  base `TANGENT` keeps its handedness.  Float `_`-prefixed attributes
  (`_MASK`, `_AO`, …) pass through the same map and are written with their
  original type.
- **Report.**  A run that asked for eight influences (or migrated `TEXCOORD_1`,
  or had to truncate a source rig) adds `skin.max_influences`, `skin.second_set`,
  `skin.truncated` and `skin.texcoord1` to the result event; the four-influence
  default adds nothing, so an existing report's bytes do not move.

## GLB input and output

A `.glb` input is read as a whole scene, not as a triangle soup: `scenes`,
`nodes` (TRS or `matrix`), `skins` with `inverseBindMatrices`, `animations`,
`materials`, `textures`, `images` and every mesh the pipeline does not touch are
preserved.  The remeshed mesh is written back into the same document, so an
`.glb` input given `--output out.glb` keeps its hierarchy.  Without `--output`,
a `.glb` input defaults to `<stem>_remeshed.glb` (an OBJ input keeps
`<stem>_remeshed.obj`).  With several mesh nodes, the largest one is remeshed;
the others pass through unchanged.  A node whose skin index survives but whose
mesh carries no `JOINTS_0`/`WEIGHTS_0` would be invalid glTF, so the target
node's `skin` is detached until skin transfer lands; the `skins[]` and
`animations[]` blocks themselves stay verbatim.

For an OBJ input, `--output-format glb` writes `<output>.glb` beside the OBJ,
and `--output out.glb` writes only the GLB.  glTF 2.0 has no quad primitive, so
the file carries the surface as `TRIANGLES` for every loader **and** the exact
polygon list in `meshes[*].extras.AR_quads`:

```json
"extras":{"AR_quads":{"faces":20113,"quads":19647,
                      "faceSizesAccessor":4,"faceCornersAccessor":5,
                      "triangles":40226}}
```

`faceSizesAccessor` is one `UNSIGNED_INT SCALAR` accessor of per-face corner
counts, `faceCornersAccessor` the concatenated corner indices over the same
welded vertex list as `POSITION` (corners that share position, normal, UV,
material and tangent handedness share one vertex, so the list is not 4x the face
count).  Rebuilding the faces is a split:

```python
import json, struct
def glb_faces(path):
    data = open(path, 'rb').read()
    length = struct.unpack_from('<I', data, 8)[0]
    offset, doc, binary = 12, None, None
    while offset < length:
        size, kind = struct.unpack_from('<I4s', data, offset)
        chunk = data[offset + 8:offset + 8 + size]
        if kind == b'JSON': doc = json.loads(chunk.decode('utf-8'))
        elif kind == b'BIN\x00': binary = chunk
        offset += 8 + size
    block = doc['meshes'][0]['extras']['AR_quads']
    def values(index):
        accessor = doc['accessors'][index]
        view = doc['bufferViews'][accessor['bufferView']]
        start = view.get('byteOffset', 0) + accessor.get('byteOffset', 0)
        return struct.unpack_from('<%dI' % accessor['count'], binary, start)
    sizes, corners = values(block['faceSizesAccessor']), values(block['faceCornersAccessor'])
    faces, cursor = [], 0
    for size in sizes:
        faces.append(corners[cursor:cursor + size]); cursor += size
    return faces
```

`tools/glb_quads.py` does the same thing and compares the result with the OBJ:

```
python tools/glb_quads.py out.glb --compare out.obj
```

A stock Blender import shows the triangles (the format has nothing else); the quad
share has to be read from `AR_quads`, which is why the block exists.

When the mesh carries UVs, each primitive also carries `TANGENT` (`VEC4 FLOAT`,
`w = +/-1`).  The frame is computed per face corner from the UV gradient and
accumulated over corners that share both the vertex and the UV, so a seam keeps
two frames instead of forcing one; degenerate UV triangles fall back to an edge
projected into the tangent plane.  `tools/asset_preservation_gate.py` checks the
invariants a DCC would notice later: unit length, orthogonality to `NORMAL`,
`w` in +/-1, `WEIGHTS_0` sums, `JOINTS_0` range, `AR_quads` consistency, and
node/skin/animation/material preservation against the source:

```
python tools/asset_preservation_gate.py --input rigged.glb --output out.glb --require-skin --require-tangent
```

### `result` / flags added in Batch 1 (all additive)

| flag | default | meaning |
|---|---|---|
| `--assume-yield F` | 1.0 | the extraction yield the quad budget is solved against, restricted to the same 0.5..1.2 the core clamps to (out of range is a usage error). A lower value asks the cover for more area and therefore delivers more faces; the run reports the measured yield beside it. Absent, the library default 1.0 is used and `budgetSolve.calibration` stays `default`. |
| `--candidate-budget-gate` | off | `--auto-select` only: a candidate whose delivered count misses the request by more than 5% gets a penalty that grows with the miss, so the budget is not traded for ring closure. Off by default because it can pick a different winner than the historical scores; `auto_select.budgetGate` says which policy produced the winner. |

New `result` fields (the count split and the input's group channels):

```json
"budget":{"requested":2000,"actual":2000,"error":0.0,"faces":2000,
          "extracted":2011,"qex_yield":0.9305,"post_gain":0.9945,
          "actual_scope":"extracted+cleanup"},
"budgetSolve":{"requested":2000,"predicted":2161,"extracted":2011,"actual":2000,
               "qexYield":0.9305,"postGain":0.9945,"uvArea":2231.7,
               "holesFacesAdded":0,"mirrorFacesAdded":0,
               "actualIncludesHoleFaces":false,"actualIncludesMirrorFaces":false,
               "actualScope":"extracted+cleanup"},
"holes":{"filled":0,"ignored":3,"facesAdded":0,"sealed_closed_input":0,
         "open_boundary_skipped":3},
"diagnostics":{"qexFallbackIslands":0,"qexCoverageMin":0.9821}
```

- **`budgetSolve.extracted`** is the face count right after the extraction stage,
  before `fixHoles()` appends a single cap. `qexYield = extracted / predicted` is
  the extraction's own yield; `postGain = actual / extracted` is what hole filling,
  the mirror and the cleanup passes did to it. `measuredEfficiency` keeps its old
  definition (`actual / predicted`) for callers that already read it.
- **`budget.actual` includes hole caps and mirrored faces** whenever they happened.
  `actualIncludesHoleFaces` / `actualIncludesMirrorFaces` (and the human-readable
  `actualScope`, e.g. `extracted+hole-fill+cleanup`) say so on the same object, so
  `actual` is never silently compared with a prediction it cannot match.
- **`holes.open_boundary_skipped`** counts loops left open because they follow the
  input's own border. They are also in `holes.ignored`; this field says why, and on
  an open mesh it is the expected answer rather than a missed hole.
- **`--check-only`** now reports `groups.material` (distinct `usemtl` names) and
  `groups.objects` (distinct `g`/`o` names), and warns with
  `material_groups_ignored` when the file carries materials but
  `--material-boundaries` is off. The two channels are separate: `g`/`o` never
  becomes a material id. The remeshed output has no group partition, so it carries
  no `g` lines; only a caller that passes a face-aligned group array to `writeObj`
  gets them.
- **`symmetry.plane`** is the plane the mirror actually used. Without
  `--symmetry-plane` it comes from the *input* mesh's estimate (`evaluateSymmetry`
  on the input), and only when the input really is symmetric about it (>=80% of its
  vertices matched); otherwise the historical coordinate plane stands.
  `symmetry.plane_estimate` keeps its old meaning - the estimate measured on the
  *output* quad mesh - and `plane_explicit` says whether the caller named the
  plane (an explicit `0` is not "unset").

### Diagnostics and budget fields added in 1.3.0 (all additive)

```json
"diagnostics":{"chartsInferred":0,"charts_inferred":0,
               "islandsParameterizeFailed":0,"islands_parameterize_failed":0},
"budget":{"withinTolerance":true,"withinToleranceBasis":"delivery",
          "predictionError":0.02,"predictionWithinTolerance":true,
          "deliveryError":0.0675,"deliveryWithinTolerance":false}
```

- **`diagnostics.chartsInferred`** counts a run where the unwrapper's chart partition
  was dropped for the whole model and the packer fell back to inferring charts. It is only
  reachable when UVs are evaluated (`--no-uv` is not a loss). The run also warns with
  `chart_partition_dropped`.
- **`diagnostics.islandsParameterizeFailed`** counts islands whose parameterisation
  returned false or raised; they contribute no quads. It is separate from
  `islandsRefused`, which counts islands the *extractor* refused. The run also warns
  with `island_parameterize_failed`.
- **`budget.predictionError` / `budget.deliveryError`** are the two readings of
  "did the budget hold": `(predicted - requested) / requested` and
  `(actual - requested) / requested`. `delivery` (`budget.withinTolerance` /
  `deliveryWithinTolerance`, `withinToleranceBasis: "delivery"`) is the
  canonical FR2 pass/fail criterion for the delivered mesh, while
  `predictionError` / `predictionWithinTolerance` provides solver-stage
  attribution before extraction, hole-filling, and symmetry post-processing.
- **`budgetSolve.polish`** reports the injectivity polishing pass as three states instead of
  a boolean: `roundsRequested / roundsSolved / roundsRejected / roundsNotConverged /
  roundsSolveFailed / roundsEnergyUnchanged`, plus `lastState` / `lastReason` and
  `unfixedIntegerJumps`. `converged / none` means the pass ran and was accepted;
  `not-converged` means it ran and did not reach the barrier tolerance; a rejected round
  is one where the folded-face count did not drop and the previous UVs were kept.
  `foldedFacesTotal / foldedFacesPinned / foldedFacesFree` split the remaining folded
  triangles by whether all three corners are pinned (`pinnedCutVertices` counts the
  blocked cut vertices). A pinned triangle is one the barrier's active set cannot move,
  so it is a measurement of reach, not of convergence.
- **`budgetSolve.seam`** measures the lattice differential across chart seams:
  `seamEdges / seamArcs / rotatedSeamEdges`, `edgesOffLattice` with its split
  `alignedEdgesOffLattice / rotatedEdgesOffLattice`, `offLatticeVertices`,
  `arcsInconsistent`, and `maxFractionalResidual / maxRotatedFractionalResidual /
  `maxArcSpread`. **Every** seam edge is read now. A quarter-turn chart pair pairs one
  side's `u` with the other side's `v`, so its jump has to be reconstructed with the
  same four-case table the cover writes its seam constraints from, with the corner pair
  ordered the way those constraints are (`corner → nextCorner(opposite)`, and
  `nextCorner(corner) → opposite`). Subtracting the two sides as if the charts shared
  axes folds the edge's own in-chart increment into the jump and reads a half cell
  everywhere - that was the stage-1 reading of `0.4997`, a property of the measurement
  rather than of the layout. A clean run is `edgesOffLattice = 0`, which says the jump
  stayed a whole number of cells; it does **not** say the jump is the right size.
- **`budgetSolve.polish` refusal attribution.** A solved round is refused either because
  it folded more faces than it started with (`rejectedFoldsIncreased` - the stiffness the
  previous round handed it overshot) or because it changed nothing measurable
  (`rejectedMinJacBelowThreshold` - same fold count, min-jacobian gain at or under the
  `1e-4` gate). `lastRejectNegBefore/After`, `lastRejectMinJacBefore/After`,
  `lastRejectStiffenedBefore/After` and `lastRejectMaxStiffnessBefore/After` describe that
  round: fold count and min-jacobian on both sides, plus how much of the mesh already
  carried an inflated weight when it was asked. Fold count rising while hundreds of
  faces sit at the stiffness cap is the overshoot signature; a flat count on an
  untouched weight set is the gate. The two counters are summed over islands; the
  `lastReject*` values come from the single island that spent the most rounds, the same
  island the `lastState` line describes, so one report never mixes two runs.
- **Usage errors instead of clamps.** `--target-quads` below 1 and
  `--auto-candidates` outside 2..6 are refused with a message and exit code 1, like
  `--assume-yield`. Both used to be silently adjusted. `--feature-deg` still
  accepts the wider (0,180) range that the core narrows to [1,179].

### Diagnostic heatmaps added in 1.4.0 (#107, all additive)

| flag | default | meaning |
|---|---|---|
| `--export-diagnostic MODE` | `none` | `none\|deviation\|uv-stretch\|valence\|all`. Writes per-vertex quality heatmaps **beside** the result; the delivered OBJ/GLB is byte-identical with the switch on and off. |
| `--diagnostic-palette M` | `viridis` | `viridis\|turbo`. Colour ramp only: the measured values, the window and every percentile are the same either way. |

A run with `--export-diagnostic` writes two sidecars per layer group, named after
the result file (so `out.obj` produces `out_diag.json` and
`out_diag_<layer>.glb`):

```text
out_diag_deviation.glb    the remeshed mesh with the ramp baked into COLOR_0 (VEC4 float)
out_diag_uv-stretch.glb   same mesh, UV stretch colours
out_diag_valence.glb      same mesh, valence colours
out_diag.json             per-vertex values, the window, the stops and the hotspots
```

Normalisation, stated once because two runs are only comparable through it:

- the window is `[p05, p95]` of the measured values, not `[min, max]`; values
  outside it clamp to the end stops. One collapsed face at 40x the median sets a
  max and would paint 95% of the mesh a single colour;
- the percentiles are order statistics (nearest rank), the same convention
  `quality`/`deviation` already use;
- `uv-stretch` is divided by the median of its own faces, exactly as
  `uvStats.maxStretch` is, because the raw UV/3D ratio carries the layout's global
  scale and means nothing across meshes;
- `valence` is the exception: a fixed `[3, 5]` window, so the quad value sits
  mid-ramp and a 3 and a 5 are both visible. A percentile window would put the
  healthy grid at the bottom stop. Values above 5 clamp to the top; the exact
  count is in `hotspots`;
- `valence` measures **interior** vertices only (no boundary edge), the same
  population `morph.poleCount` counts - a boundary vertex is valence 2-3 by
  construction. An unmeasured vertex is `null` in the JSON and drawn grey, never as
  the bottom of the ramp.

```json
"diagnostic":{"palette":"viridis","json":"out_diag.json",
              "layers":[{"name":"deviation","units":"model","measured":489,"skipped":0,
                         "p50":0.004254,"p95":0.02046,"max":0.037797,"uniform":false,
                         "glb":"out_diag_deviation.glb"}]}
```

The block is `null` (and the key is still present) when the switch is off, so a
consumer that gates on it sees the flag rather than a missing field. The
per-vertex array is in the sidecar, not in the event: 20k doubles per layer would
be a few hundred kilobytes on a line every log reader parses.

The JSON sidecar:

```json
{"type":"diagnostic","palette":"viridis","vertices":489,
 "stops":[[0.267,0.0049,0.3294], ... 33 entries ...],
 "layers":[{"name":"deviation","units":"model","count":489,"measured":489,"skipped":0,
            "window":{"low":0.0,"high":0.02046,"p05":0.0,"p50":0.004254,"p95":0.02046,
                      "max":0.037797,"uniform":false},
            "glb":"out_diag_deviation.glb",
            "values":[0.006191, ...],"hotspots":[{"vertex":12,"value":0.0378,"position":[...]}]}]}
```

`hotspots` is the top 32 entries above p95 (512 for valence, and a valence-4
vertex is not a hotspot): the list a caller without a viewer can act on. Rows are
worst first, ties broken by vertex index so the file is stable.

Warning codes added: `diagnostic_export_empty` (the switch was set but produced no
layer) and `diagnostic_sidecar_failed` (the result was written, the sidecar was
not - not a failed run).

### Flags and `result` blocks added in 1.4.0 (all additive)

- **Low-poly upsampling (`--upsample-smooth`, `--upsample-levels N`, `--upsample-mode M`)**:
  when enabled, runs crease-aware Loop (`loop`, default) or normal-driven Phong
  Tessellation (`phong`, consuming `vn`/`NORMAL` or synthesized crease-aware smooth
  normals) before isotropic remeshing on low-poly inputs, filters degenerate/duplicate
  triangles, locks bowtie non-manifold vertices, and reports `result.upsample`
  (`applied`, `mode`, `levels`, `islandsSubdivided`, `islandsCapped`, `trianglesBefore`,
  `trianglesAfter`, `creaseEdges`, `filteredTriangles`, `bowtieVertices`, `limitedByBudget`).
- **Extended PBR baking (`--bake-orm`, `--bake-height`, `--bake-id`)**: packs
  Occlusion(R)/Roughness(G)/Metallic(B) into one ORM texture and binds glTF
  `occlusionTexture` / `metallicRoughnessTexture` (or writes `map_Ka`/`map_Pr`/`map_Pm`
  to `.mtl` alongside Height/ID PNG sidecars).
- **LOD chain & per-level bake (`--lods LIST`, `--lod-bake`)**: generates `<stem>_LOD<i>.glb`
  for both single-mesh and multi-mesh rigged GLB scenes, reusing `SharedPreprocessContext`
  and `SkinTransferIndex`. With `--lod-bake` and `--bake-textures`, LOD1+ independently
  re-bake PBR maps onto their own UV layouts at halved resolution (floored at 128).
- **Enhanced symmetry (`--symmetry-mode soft-snap|pre-mirror`, `--symmetry-min-match PCT`)**:
  `soft-snap` pulls matched vertex pairs toward mirrored midpoints without changing
  topology; `pre-mirror` clips the input half-mesh first for 100% quad centerline seams;
  `--symmetry-min-match` skips mirroring asymmetric nodes in multi-mesh scenes.
- **Per-material / per-node intent (`--intent-map KEY=INTENT[,...]`)**: overrides `--intent`
  by material slot (`mat:`) or node/mesh name (`node:`) with smooth cross-intent field
  transitions, echoed in `effective_params.intentMap`.
- **Bone color-ID sidecar**: with `--bake-textures --bake-id`, a skinned mesh
  that has source UVs and no assigned material writes `<stem>_skin_id.png`.
  The color encodes the skin-local joint with the strongest input triangle-corner
  influence, including the second four weights; numeric ties choose the lower
  joint index. An unused material table does not count as a material assignment.
  A multi-mesh run uses `_node<i>_skin_id.png`; separately rebaked LODs use their
  own output stem and resolution. No material is created or attached for this
  image. `result.bake.boneIdImages` lists the filename and resolution of each
  new sidecar actually written, including separately baked LODs; it is omitted
  when none were produced. An existing skin-ID path is never replaced. Choose
  a fresh output stem for another run. Each image is published individually;
  a later failure does not roll back earlier completed files. This is a
  look-development ID map, not polygon face-group metadata.
- **Multi-mesh `result` envelope**: when a GLB with multiple mesh nodes runs through
  `runMultiMesh()`, the final `result` event sets `"multiMesh":true` and reports
  `meshes`, `passedThrough`, `skippedByMinimum`, `quads`, `requestedQuads`, `asset`,
  and `bake` (same `asset` and `bake` schemas as single-mesh runs).
- **SubD limit fit (`--subd-limit-fit`, `--no-subd-limit-fit`)**: moves every unpinned
  control vertex so its own Catmull-Clark limit position lands on the input high-poly,
  so one Subdivision Surface level in a DCC hugs the model instead of shrinking inside
  it. Creases (dihedral >= `--sharp-edge`, 60 by default) and open borders are pinned.
  Reports `result.subdLimitFit` (`applied`, `iterations`, `damping`, `featureDegrees`,
  `vertices`, `movedVertices`, `pinnedVertices`, `boundaryEdges`, `creaseEdges`,
  `nonManifoldEdges`, `skippedProjections`, `clampedVertices`, `diagonal`,
  `maxDisplacement`, `meanDisplacement`, `before`, `after`, and when both measurements
  exist `rms_before_pct_diag` / `rms_after_pct_diag` / `improvement_pct`). `before` and
  `after` are the same measurement - the cage subdivided one Catmull-Clark level, every
  refined vertex to the nearest place on the input - so `after < before` is the feature
  working. Also writes `<output stem>.crease` (edges the fit pinned, `e a b weight`,
  weight 1 for a feature edge and 0.5 for an open border; 0-based) and echoes the path
  as `result.creaseFile` (empty when the fit did not run).
- **Collision proxy (`--export-collision none|hull|simplified`, `--collision-target-faces N`)**:
  writes `<output stem>_collision.obj` with one body per connected island, named
  `UCX_<mesh>_<island>` (the Unreal import convention). `hull` is a convex body grown
  until it contains the island and stops at the corner budget (`--collision-target-faces`,
  0 = 64 faces); `simplified` is the island simplified by meshoptimizer to that budget and
  expanded until it contains the island again, which keeps concavities a hull fills in.
  Reports `result.collision` (`mode`, `islands`, `failed_islands`, `source_faces`,
  `proxy_faces`, `proxy_vertices`, `watertight_islands`, `checked_points`,
  `outside_points`, `max_outside`, `largest_face_ratio`, `target_faces`) and the path as
  `result.collisionFile`. Both blocks are always present; `mode:"none"` / `applied:false`
  with zeroed counters is the default run, whose written OBJ/GLB is unchanged.
