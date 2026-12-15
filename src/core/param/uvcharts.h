/*
 *  Copyright (c) 2026 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved.
 *
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:
 *
 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */
#ifndef AUTO_REMESHER_UVCHARTS_H
#define AUTO_REMESHER_UVCHARTS_H
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <cstddef>
#include <string>
#include <vector>

namespace AutoRemesher {

// Resolution the texel budget in UvStats is quoted at.  1024^2 is the size the
// consumer's bake budget is measured at, and quoting one resolution keeps
// texelPerQuad comparable between runs that asked for different budgets.
const double UvTexelBudgetResolution = 1024.0;

// Seams a chart-level layout may cost, per 1000 faces, before the overlap repair
// has to stop cutting.  A seam on every edge removes overlap by construction
// (every face its own chart, 2007 seams per 1000 faces) and is exactly the trade
// --uv-pack-items face exists for; the chart layout is supposed to stay well
// below it, so 800 is the line where "chart packing" would stop meaning anything.
const double UvSeamBudgetPer1kFaces = 800.0;

// One material slot's own atlas.  With --uv-pack-by-material every slot fills
// [0,1]^2 independently, so a whole-layout overlap number would call a legal
// multi-material bake broken; the top-level summary is the worst slot and this
// table is what a baker reads.
struct UvMaterialStats {
    int material = -1;
    size_t faces = 0;
    double area = 0.0;
    double overlapPct = 0.0;
    double texelPerQuad = 0.0;
    bool bakeable = false;
};

// How well the UVs a remesh produced can actually be baked.
//
// "Bakeable" is not "the UVs look fine in the viewport".  A bake samples the map
// per texel, so a layout only works when the charts stay inside the [0,1] cover
// square (area <= 1) and no two triangles fight over the same texel (overlap
// ~ 0).  A layout can be seamless and still fail this: the remesher lays charts
// out as strips and normalises the whole mesh by max(spanU, spanV), which leaves
// charts stacked on top of each other, and corner UVs are per-triangle affine
// extrapolations that do not stitch neighbouring faces of one chart.
//
// Every number here is defined so that an independent measurement of the
// exported OBJ reproduces it - the fan-triangulated face areas and a 512x512
// coverage grid are what tools/capability_gate.py and an actual bake see -
// because a metric the consumer cannot cross-check against Blender is worth
// less than no metric.  Fan triangulation (0,k,k+1) is part of that definition:
// the corner/hybrid/seam modes emit quads whose UVs are computed per triangle,
// so a folded corner has to be measured per triangle on both sides of the table.
struct UvStats {
    // Sum of |det|/2 over the fan triangles of every face, in cover-square UV
    // units.  It is a hard lower bound rather than a heuristic: if the area
    // exceeds 1 the triangles cannot all fit inside [0,1]^2 without covering
    // something twice.
    double area = 0.0;
    // Percentage of covered cells that more than one triangle covers, over the
    // [0,1]^2 square cut into 512x512 cells.  A cell counts as covered when its
    // centre lies inside a triangle; the per-cell count saturates at 2 because
    // the question is only "is this texel claimed twice", and a fifth overlapping
    // chart does not make the bake any more broken than the second one.
    // Cells whose centre falls outside the square are dropped, never clamped to
    // the border: clamping would fold the out-of-range part of an oversized
    // layout back onto an edge and report overlap for geometry that simply is
    // not in the cover.  0 when nothing is covered.  Deterministic - one thread,
    // fixed pixel order, no container iteration order involved.
    double overlapPct = 0.0;
    // Where the overlap that overlapPct counts actually is: inside one UV island
    // (the layout of one chart folded onto itself, which re-packing the islands
    // can never fix) or between two islands (two boxes placed on top of each
    // other, which is a placement problem).  Measured per cell on the same grid:
    // a double-covered cell is intra-island when every claimant belongs to one
    // island, cross-island as soon as a second island reaches it.  The two shares
    // add up to 100 and describe the same cells overlapPct counts, so
    // "overlap 10.3%, 99.6% of it inside islands" is a single sentence and not a
    // guess about which half of the packer to fix.
    double overlapIntraIslandPct = 0.0;
    double overlapCrossIslandPct = 0.0;
    size_t overlapCells = 0;
    size_t overlapIntraIslandCells = 0;
    size_t overlapCrossIslandCells = 0;
    // Islands the attribution was grouped by (the UV-connectivity islands of this
    // layout, i.e. what an outside tool reads back from the file).
    size_t overlapIslands = 0;
    // UV charts measured on the written layout: the same UV-connectivity
    // components as islands below (faces joined across manifold edges whose
    // UVs agree at both ends).  When the caller passes no faceCharts, this is
    // the measured UV-connectivity island count; a non-empty faceCharts list
    // still counts its distinct ids (the historical contract).  Published as
    // uvStats.chart_count for compatibility; the packer's self-reported count
    // is UvPackResult::packedCharts.
    size_t chartCount = 0;
    // UV islands and seams, counted the way an outside tool counts them after it
    // reads the written file back: two faces sharing a manifold edge are in the
    // same island when the UVs at both ends of that edge agree, and the edge is a
    // seam when they do not.  Compared by coordinate, never by vt index - every
    // corner of our own files carries its own vt, so index equality would report
    // one island per face for every layout and make chart packing and face packing
    // indistinguishable, which is exactly the trade-off these fields exist to
    // show.  A non-manifold edge (> 2 faces) joins nothing and is not a seam.
    size_t islands = 0;
    size_t seams = 0;
    // seams / faces * 1000: seams scale with the budget, their density does not,
    // and the density is the number a retopology reviewer quotes.
    double seamsPer1kFaces = 0.0;
    // The texture budget the layout implies at UvTexelBudgetResolution:
    // texelPerQuad = area * res^2 / faces, and requiredRes16Texel the square
    // texture that would give every face 16 texels, sqrt(16 * faces / area).
    // The second one is independent of res by construction, so it compares two
    // layouts of different budgets in one number.  Both come from the analytic
    // area, so they are an upper bound on what a real bake hits (measured 12-49%
    // above the mask count) - the mask is the caller's to bake, the definitions
    // here are the ones both sides can cross-check.
    double texelPerQuad = 0.0;
    double requiredRes16Texel = 0.0;
    // Relative stretch of the worst triangle, in units of the model's own texel
    // density: per triangle, (longest UV edge / longest 3D edge), then the
    // largest of those ratios divided by the median of all of them.  The raw
    // ratio is useless across models because it carries the global UV-to-world
    // scale; dividing by the median cancels it, so 1.0 reads as "no worse than
    // this model's typical triangle" and 4.0 as "squeezed four times harder",
    // whatever unit the mesh is in.  0 when no triangle was measurable, or when
    // the median itself is 0 (then the ratio carries no information).
    double maxStretch = 0.0;
    double medianStretch = 0.0;
    // area > 1e-12 && area <= 1 + 1e-6 && overlapPct < 1.0, and nothing else.
    // Deliberately just these three conditions, so the flag keeps saying exactly
    // one thing - the layout is an injective map into the cover - and stays
    // comparable with hand measurements.  The first one is the empty-layout
    // guard: "no overlap" over no texels is true and useless, and a caller
    // reading bakeable: true would try to bake nothing.  chartCount and the
    // stretch numbers are diagnostics, since a single chart with a huge stretch
    // is still bakeable.
    bool bakeable = false;
    // Fan triangles left out of every metric above: UVs that are not finite, UV
    // area 0 (a collapsed or folded-flat triangle says nothing about stretch),
    // and the fan triangles of faces whose UV corner count does not match their
    // vertex count.  Surfaced because a large count means the numbers above
    // describe only part of the mesh - the usual cause is a bake that silently
    // covers half the model.
    size_t strayTriangles = 0;

    // Per-material atlases, when the caller passed face material ids.  The
    // top-level area/overlapPct/texelPerQuad/bakeable above are then the worst
    // tile, not a measurement of the union of overlapping atlases.
    std::vector<UvMaterialStats> byMaterial;
    bool byMaterialSummary = false;

    // The shape of the distortion, not just its worst case: maxStretch says how
    // bad the worst triangle is, these say how the mesh is spread around it, which
    // is what decides whether a bake looks even.  The first three are aligned
    // field by field with quad_metrics.py (R17), which is why their definitions
    // are spelled out at the precision they are; the second field of each pair is
    // the naive variant, kept so both read the same on the same layout.
    // - areaDistP99: per face r = (UV area / 3D area), divided by the *median* of
    //   r over the mesh, then p99 over faces - the face that got 30x its share.
    //   1.0 reads as "this face got the median texel density", and dividing by the
    //   median makes it scale free, so it does not move with the global scale the
    //   packer chose.  areaDistP99AreaWeighted divides by the area-weighted mean
    //   instead, which reads 8-33% off on a layout whose big faces are the
    //   stretched ones.
    // - angleDistP99Deg: every corner of every face contributes one |3D angle - UV
    //   angle|, and the p99 is taken over *corner angles*, not over faces.  A
    //   rotation and a uniform scale leave it at 0, so it only moves when the
    //   parameterisation shears - the number a "does this need SLIM" decision reads
    //   (measured 76-110 on the consumer's assets, which is the cover's own limit).
    //   angleDistP99WorstCornerDeg takes the worst corner per face first and then
    //   the p99 of those, which reports the 99th percentile face instead of the
    //   99th percentile corner and so reads 10-17% higher (107.4 against 95.2 deg
    //   on the consumer's tsingle).
    // - texelCv: per face td = sqrt(UV area) / sqrt(3D area), then the population
    //   std / mean of td.  texelCvArea is the CV of the *areas*, i.e. the same
    //   number squared: it read 1.006 where quad_metrics read 0.5301, exactly the
    //   same layout measured in the wrong power.
    // - itemsPer1kFaces: packed items per 1000 faces, the seam-density counterpart
    //   of seamsPer1kFaces: 4000 charts on a 20k mesh means the layout was cut into
    //   more pieces than a modeller would keep.
    double areaDistP99 = 0.0;
    double areaDistP99AreaWeighted = 0.0;
    double angleDistP99Deg = 0.0;
    double angleDistP99WorstCornerDeg = 0.0;
    double texelCv = 0.0;
    double texelCvArea = 0.0;
    double itemsPer1kFaces = 0.0;

    // Seams by reference region.
    // Filled by collectSeamRegions (MeshMetrics), not by the UV measurement: it
    // needs the *input* surface to know which region a face is in.  Same
    // definitions as quad_metrics.py uv_seams_per_1k_* / seam_feature_ratio_chart_only,
    // including the 30 degree feature threshold that differs from the crease
    // block's 35.  haveSeamRegion false means no reference was available.
    bool haveSeamRegion = false;
    size_t featureFaces = 0;
    size_t smoothFaces = 0;
    double featureFacePct = 0.0;
    size_t seamsFeature = 0;
    size_t seamsSmooth = 0;
    size_t seamsMixed = 0;
    double seamsPer1kFeature = 0.0;
    double seamsPer1kSmooth = 0.0;
    // >1 means the cuts sit on the folds.  The field keeps the consumer's name:
    // it was defined on the chart pack, and renaming it would break the exact
    // name-to-name comparison the whole block exists for.
    double seamFeatureRatioChartOnly = 0.0;
};

// The texture size a consumer should actually pick to reach 16 texels per face:
// the smallest entry of the ladder 1024 / 1536 / 2048 / 4096 that is not below
// requiredRes16Texel, doubling past 4096.  requiredRes16Texel is exact and a bake
// cannot be 1266 px, so the ladder exists to turn "you need 1266" into one number a
// caller can set.  1024 is the floor because a smaller texture would give fewer
// texels per face than the run already achieves at UvTexelBudgetResolution.
double suggestedTexelRes16(double requiredRes16Texel);

// What packUvCharts returns: the layout's own numbers, the residual overlap
// attributed to the charts that own it, and what the repair pass spent.
struct UvPackResult {
    size_t chartCount = 0;
    size_t packedCharts = 0;
    double scale = 1.0;
    double fillRatio = 0.0; // chart box area / used pack box area
    // How many packing passes the repair loop needed (1 = it passed on the first
    // layout), how many one-face charts it had to introduce, and the overlap of the
    // layout it returned, measured on the same 512x512 cover grid the exported file
    // is measured on.  Without these three the caller cannot tell "packed, clean"
    // from "packed, gave up".
    int attempts = 1;
    size_t splitCharts = 0;
    double overlapPct = 0.0;
    size_t weldedVertices = 0;
    bool ok = false;
    // Empty when the pack ran.  Otherwise why it returned the default result, so a
    // caller can tell "the layout was already fine" (ok) from "there was nothing to
    // pack" (this) instead of inferring it from chartCount == 0.
    std::string skipReason;

    // What the repair pass spent, in the terms the caller asks with.
    // The three numbers above say what came out; these say what it cost and where
    // what is left actually is.  "overlap 7.5%, 3 attempts spent" is a report a
    // caller cannot act on: repairsSpent and the before/after pair say whether
    // more attempts would have helped at all, and overlapCharts names the charts
    // that still fight over texels so one can be split further by hand.
    int repairsSpent = 0; // extra repack+split passes run: attempts - 1
    double overlapBefore = 0.0; // percent, the first layout, before any repair
    double overlapAfter = 0.0; // percent, the layout this call returns
    // Charts that still claim a texel someone else claimed, worst first, with the
    // share of all double-covered cells they account for.  Empty means the layout
    // the packer returned has no overlap left to attribute.
    struct OverlapChart {
        size_t chart = 0;
        size_t faces = 0;
        size_t cells = 0;
        double sharePct = 0.0;
        // This chart's own overlap: cells one of its faces claimed on top of
        // somebody, over the cells it covers (first claims + double claims).  It is
        // the number that says "cut this one", where sharePct only says "this one
        // accounts for 31% of the residual".
        double overlapPctOfChart = 0.0;
    };
    std::vector<OverlapChart> overlapCharts;
    bool overlapChartsTruncated = false;
    // Seams the returned layout costs, counted the way the exported file is
    // counted (UV equality on manifold edges), and whether the repair stopped
    // because splitting further would have crossed the seam budget instead of
    // because the overlap reached the bar.  Without the second flag "gave up" and
    // "arrived" look the same from outside.
    size_t seams = 0;
    double seamsPer1kFaces = 0.0;
    bool budgetStopped = false;
    // The seam budget is a *hard* constraint of the repair loop, not a note added
    // after the fact: the loop ranks candidate layouts by (in budget, then
    // overlap) and never spends the overlap goal past the budget unless the budget
    // was already broken by the chart cut itself - in which case no repair can
    // satisfy it and the run says so instead of reporting overlapTargetReached and
    // leaving 842 seams per 1000 faces unexplained.
    bool seamBudgetExceeded = false;
    double seamBudgetOvershootPct = 0.0; // (seamsPer1kFaces / budget - 1) * 100
    // Which side gave way, in one of:
    //   "both_met"             - inside the budget and at or below the overlap target
    //   "seam_budget_wins"     - the repair stopped cutting to stay in budget; overlap
    //                            is above target and is reported as such
    //   "overlap_target_wins"  - the budget was in reach but the loop spent it to
    //                            reach the overlap target
    //   "chart_cut_over_budget"- the first (uncut) layout was already over budget:
    //                            the cover's own chart seams cost more than the
    //                            budget, so repairs cannot bring it back down
    //   "neither_met"          - out of budget and out of attempts without reaching
    //                            the overlap target either
    // A caller reading only the two numbers cannot tell the last three apart, which
    // is the whole reason this string exists.
    std::string seamBudgetDecision = "both_met";
    // Seams per 1000 faces of the first layout the loop measured, i.e. what the
    // chart cut costs before any repair: the number that decides whether the budget
    // is reachable at all.
    double firstAttemptSeamsPer1k = 0.0;
    bool haveFirstAttemptSeams = false;
    // Attempt-by-attempt trace (seams per 1000 faces, overlap percent), so a run
    // that misses either bar can show where it missed it instead of only the last
    // number.  Reported in --verbose and in the report JSON.
    std::vector<double> seamTracePer1k;
    std::vector<double> overlapTracePct;
    // Faces whose UV quad was folded (its two fan triangles on opposite sides, so
    // the face claimed the same texel twice by itself) and were rebuilt from their
    // 3D shape inside their own box.  The repair loop cannot fix these by splitting:
    // the overlap is inside one face, not between two charts.
    size_t foldedFacesRepaired = 0;
    // Folded faces the repair skipped because repairing them would have crossed
    // UvSeamBudgetPer1kFaces.  They are still folded, so their overlap is still in
    // the intra-island share: this count is the reason it is there.
    size_t foldedFacesDeferred = 0;

    // Where the residual overlap actually lives.
    // Measured on the same 512x512 cover grid as overlapPct, split by the pair of
    // charts that fight over each cell.  "Overlap 9.4%" is a number to argue
    // about; "0.2% between charts, 9.2% inside one chart" is a work item, and the
    // work item is not "repack harder" - no arrangement of charts can move a
    // chart out of its own way.  The intra-chart share is what the
    // --uv-split-self-overlap pass exists to cut, and the cross-chart share is
    // what the packing itself is for.
    double overlapIntraIslandPct = 0.0; // share of double-covered cells claimed by one chart
    double overlapCrossIslandPct = 0.0; // share claimed by two charts
    // Charts that were cut into pieces because one piece of them overlapped
    // another, and the faces that had to move into a new piece to make that true.
    // The count is charts, not pieces: "88 charts were split into 342" reads as a
    // layout decision, "342 charts" alone does not.
    size_t selfOverlapSplitCharts = 0;
    size_t selfOverlapSplitPieces = 0;
    size_t selfOverlapSplitFaces = 0;
    // The bar the repair loop ran against, and whether it got there.  A caller that
    // asked for 1% and got 3% needs to be told, not left to compare two numbers.
    double overlapTarget = 1.0;
    bool overlapTargetReached = false;
};

// Packs a UV layout so it can actually be baked into one texture.
//
// The remesher's own layout gives every island a horizontal strip and normalises
// the whole mesh by its largest span, which leaves the charts of one mesh stacked
// on top of each other - measured on a shoe, every mode overlapped (corner 55%,
// vertex 100%, hybrid 62%, seam 58% of the covered cells).  A baker cannot use
// that: two faces fighting over one texel smear each other.
//
// This pass groups faces into charts by their own UVs (two faces belong to one
// chart when their UVs agree along the edge they share), then gives each chart
// one rigid scale+translate, shelf-packs the chart boxes by decreasing height and
// scales the result into [0,1]^2 with a margin.  Charts never overlap, so the
// measurement after this call reports area <= 1 and overlap ~ 0 for the corner
// channel.
//
// Constraints that matter:
// - Only faceUvs is transformed.  A vertex shared by two charts cannot carry two
//   UVs, so the per-vertex channel (vertex mode) stays overlapping by
//   construction - that is what --uv-mode seam exists for.  vertexUvs, when
//   given, is re-derived from the packed corners only where every corner of that
//   vertex agrees, which is exactly the interior of a chart.
// - Deterministic: charts are numbered in face order and sorted by height with the
//   chart id as tie break, so the same mesh always packs the same way.
//
// maxChartFaces caps how many faces one packed item may hold.  0 keeps the
// natural chart grouping; 1 packs every face on its own, which is the only layout
// whose intra-chart error is zero by construction - the per-face UVs a cover writes
// agree only up to its own extrapolation error, and inside a big chart that error
// shows up as faces fighting over the same texels (measured 14.7% of the covered
// cells at a 40k budget, none of it between charts).
// margin is the shelf gap between chart boxes.  A negative margin means
// "relative": the gap becomes 5% of the average item size per unit of margin
// (-1 is the historical 5%) instead of the absolute value, because an absolute
// gap that suits one chart size collapses the layout when there are thousands of
// small items.
// repairAttempts is how many times the packer may repack after splitting the
// faces that overlapped someone else.  Each extra pass costs one overlap
// measurement (a 512x512 rasterisation of the layout, not another unwrap) plus
// one seam count, so a dozen passes are still cheap next to the unwrap; 1 turns
// the repair off and leaves the first layout as it is, which is what a caller
// racing a deadline wants.  The repair also stops on its own when a further split
// would push the layout past UvSeamBudgetPer1kFaces, and says so in
// budgetStopped: a layout that reaches 1% overlap by cutting a seam on every edge
// is a per-face layout in disguise, and that trade is the caller's to make.
// splitSelfOverlap turns on the intra-chart pass: after a layout is measured, each
// chart whose own faces claim each other's texels is cut into connected pieces
// that do not, and the pieces are packed again (measured on a 20k chart layout:
// overlap 10.3% -> 0.2-0.5%, seams +4-14%, geometry untouched - only the corner
// UVs move).  A face-by-face split cannot do this: it pays a seam on every edge of
// every face it isolates and stops at the seam budget while 98% of the overlap is
// still there.  Everything else stays as it was, so the switch is safe to leave on
// and a caller that has its own downstream repair can turn it off.
//
// overlapTarget is the percentage the loop aims at, and it is reported next to
// what it achieved: the loop stops when the layout meets it, when the attempt
// budget runs out, or when the seam budget would be crossed, and which of those
// happened is part of the result rather than a number to be inferred.
// chartOfFace, when given and one entry per face, is the partition the packer must
// respect: two faces in different charts are never treated as neighbours, so the
// grouping comes from the caller instead of being inferred from the UVs.  It is the
// same partition unwrapAppearanceUvs built to unwrap in the first place, which is
// why passing it is not extra work for anyone.  Null keeps the inference, which is
// what the paths without an unwrap step (the cover's own layout, UvTransfer) use.
UvPackResult packUvCharts(const std::vector<std::vector<size_t>>& faces,
    std::vector<std::vector<Vector2>>* faceUvs,
    std::vector<Vector2>* vertexUvs,
    double margin, size_t maxChartFaces = 0, int repairAttempts = 3,
    bool splitSelfOverlap = true, double overlapTarget = 1.0,
    const std::vector<int>* inputChartOfFace = nullptr,
    // Pixel-level padding for a bake at bakeResolution: the layout keeps a
    // border of paddingPixels / bakeResolution around the square (capped at 0.24,
    // past which the cover would be mostly border) and solves the shelf gap in up
    // to three fixed-point passes so two islands are still at least
    // 2 * paddingPixels apart after the final scale.  0 keeps the historical
    // margin semantics.
    double paddingPixels = 0.0, size_t bakeResolution = 2048,
    // Per-face material slots: when packByMaterial is true each slot is packed
    // into its own [0,1]^2 atlas (the GLB writer emits one primitive per slot,
    // so each primitive may reuse the whole square).
    const std::vector<int>* faceMaterialIds = nullptr, bool packByMaterial = false);

// Measures the UVs the way a bake would see them.  vertices/faces describe the
// 3D mesh (only its edge lengths are used, for the stretch ratios); faceUvs
// holds one UV per face corner, in faces order; faceCharts is optional and only
// feeds chartCount (a non-empty list counts its distinct ids; an empty list
// makes chartCount the measured UV-connectivity island count).  Faces without
// a matching UV list are counted in strayTriangles (one per fan triangle) and
// otherwise ignored, so a partially unwrapped mesh still yields usable numbers
// for the part that is unwrapped.
UvStats collectUvStats(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<int>& faceCharts,
    const std::vector<int>* faceMaterialIds = nullptr);

}

#endif
