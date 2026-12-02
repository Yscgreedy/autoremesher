/*
 *  Copyright (c) 2020 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved. 
 *
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:

 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.

 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */
#ifndef AUTO_REMESHER_AUTO_REMESHER_H
#define AUTO_REMESHER_AUTO_REMESHER_H
#include <AutoRemesher/BudgetCalibration>
#include <AutoRemesher/Deviation>
#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/MotionGuidance>
#include <AutoRemesher/Progress>
#include <AutoRemesher/SkinTransfer>
#include <AutoRemesher/Subdivision>
#include <AutoRemesher/TopologyStats>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/Vector3>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace AutoRemesher {

struct SharedPreprocessContext {
    size_t sourceVertexCount = 0;
    size_t sourceTriangleCount = 0;
    double meshArea = 0.0;
    TopologyStats inputStats;
    std::vector<std::vector<std::vector<size_t>>> islands;
    std::shared_ptr<const SkinTransferIndex> skinIndex;
};

class IsotropicRemesher;

typedef void (*AutoRemesherProgressHandler)(void* tag, float progress, const char* status);

// What hole filling and patch selection actually did, summed over the islands.
// Both are decisions the extractor used to make silently: a hole longer than the
// graded limit is left open, and every extracted patch but the largest is
// dropped unless the caller asked to keep it.
struct HoleStats {
    size_t filled = 0;
    size_t ignored = 0;
    size_t facesAdded = 0;
    // Loops sealed only because the input was closed, i.e. the ones the length
    // thresholds would have left open.  Split out so "the thresholds ignored 5
    // holes" and "5 holes were sealed anyway" cannot be confused.
    size_t sealedClosedInput = 0;
    // Loops left open on purpose because they lie on the input's own border: on an
    // open mesh that loop is the opening the caller modelled, not a crack.  They
    // are also counted in ignored, which is the "still open" number; this one says
    // why.
    size_t openBoundaryLoopsSkipped = 0;
};

// What the aspect clamp did, summed over the islands.  A face over the threshold
// the caller asked for is a promise the run either kept or could not keep, and the
// counters are what separates "the clamp did nothing" from "the clamp tried and the
// topology refused": rejected counts the faces it had to leave alone because
// collapsing their short side would have given some edge a third face.
struct AspectStats {
    double threshold = 0.0;
    size_t collapses = 0;
    size_t faces = 0;
    size_t rejected = 0;
    size_t tooLongRemaining = 0;
};

struct PatchStats {
    size_t kept = 0;
    size_t dropped = 0;
    // Shells are the number a modelling workflow watches, so the patch stage has
    // to say whether the shell count it produced is by design or a weld that
    // failed.  weldedVertices is what the weld actually merged; remainingShells
    // is the component count of the merged output; reason is empty when nothing
    // went wrong and names the failure otherwise.
    size_t weldedVertices = 0;
    size_t droppedByIsolation = 0;
    size_t remainingShells = 0;
    std::string reason;
};

// One entry of the phase report, machine readable.  accumulated figures are
// summed over islands, so accumulated / wall clock is the parallelism a phase
// actually reached.
// Things the pipeline recovers from silently.  None of these makes a run invalid,
// but each one means the deliverable lost something the caller asked for, and until
// this struct existed the only trace was a seam count in another tool or a Debug
// line nobody turns on.
struct DiagnosticsStats {
    // Times the extractor's vertex-uv bookkeeping fell out of step and healed by
    // dropping the channel (the export then falls back to per-face UVs).
    size_t vertexUvsDropped = 0;
    // Face material ids that could not survive a topological rewrite (the mirror
    // cuts and duplicates faces), so the material channel was dropped.
    size_t materialFacesDropped = 0;
    // 1 when the UV pack returned without packing, and why.
    size_t uvPackSkipped = 0;
    std::string uvPackSkipReason;
    // The two output uv channels, when the run had to drop one at assembly time:
    // the per-vertex channel when some island's uvs could not cover its vertices,
    // and the per-face channel when no chart transfer worked for some island.
    // `vertexUvsDropped` above counts the extractor healing itself island by
    // island; these say what the caller actually received.  Only set when UVs were
    // asked for -- a --no-uv run drops both on purpose and is not a degradation.
    bool uvVertexChannelIncomplete = false;
    bool uvFaceChannelIncomplete = false;
    // Islands whose extract() returned false: they contributed no faces.  The reason
    // is in the log (a refused pass order names both stages), but the count is what
    // tells a report reader the mesh is missing surface.
    size_t islandsRefused = 0;
    // Islands whose parameterize() returned false or threw: they produced no UV
    // field, so extraction never ran for them and no quad of their surface reaches
    // the output.  Counted apart from islandsRefused because the two name different
    // stages - a refusal is a build invariant, this is an input the parameterizer
    // could not describe.
    size_t islandsParameterizeFailed = 0;
    // Islands that had quads but no usable chart partition: the per-face chart ids
    // had to be dropped for the whole run, so the UV layout falls back to one flat
    // chart (nothing overlaps, nothing tiles).  The count is how many islands came
    // back without a chart.
    size_t chartsInferred = 0;
    // The QEx acceptance gate falling back to the legacy extraction, and the lowest
    // coverage (polygons / cover cells) among the islands.  A non-zero fallback
    // count is not a failure - the pipeline recovered - but it says the fast path
    // could not describe this cover, which is what the next investigation reads.
    size_t qexFallbackIslands = 0;
    double qexCoverageMin = 1.0;
    // D1: faces whose transferred UV polygon had zero area and fell back to planar projection.
    size_t uvPlanarFallbackFaces = 0;
    // D2: visible islands whose rounded quad share hit 0 and was floored up to 1.
    size_t islandTargetFloored = 0;
    // D3: caller-supplied budget calibration efficiency was NaN, <= 0, or outside [0.5, 1.2] and got clamped.
    size_t budgetEfficiencyClamped = 0;

    bool any() const
    {
        return vertexUvsDropped > 0 || materialFacesDropped > 0 || uvPackSkipped > 0
            || uvVertexChannelIncomplete || uvFaceChannelIncomplete || islandsRefused > 0
            || qexFallbackIslands > 0 || islandsParameterizeFailed > 0 || chartsInferred > 0
            || uvPlanarFallbackFaces > 0 || islandTargetFloored > 0 || budgetEfficiencyClamped > 0;
    }
};

struct PhaseTiming {
    std::string name;
    double milliseconds = 0.0;
    bool accumulated = false;
};

// What "no flag" means for the hole policy and the cover attempts.  These live in
// the library, not in the CLI: the flag table only restates them, and
// tools/gen_cli_spec.py fails when the two disagree, so editing the contract
// cannot change the geometry by accident.
constexpr bool kDefaultGradedHoleFilling = true;
constexpr bool kDefaultSealClosedInputHoles = true;
constexpr int kDefaultCoverAttempts = 0; // 0 = the budget loop's own policy
// How many crease-aware Loop rounds a low-poly input may receive when the caller
// turned smoothing on without saying how far to go.  Each round is 4x the
// triangles, so the default is the 16x that takes a 200 triangle sphere past the
// 8,000 triangles a 4,000 quad target works from, and no further.
constexpr int kDefaultUpsampleLevels = 2;

// Only the return type of buildExtractionOptions(); the definition lives in
// extract and belongs to the .cpp, so including this header does not pull the
// extraction contract into every translation unit.
struct ExtractionOptions;

namespace detail {
    struct IslandContext;
    struct ParameterizationThread;
    struct RemeshTimingSnapshot;
} // namespace detail

class AutoRemesher {
public:
    AutoRemesher(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles)
        : m_vertices(vertices)
        , m_triangles(triangles)
    {
    }

    void setTargetTriangleCount(size_t targetTriangleCount)
    {
        m_targetTriangleCount = targetTriangleCount;
    }

    void setScaling(double scaling)
    {
        m_scaling = scaling;
    }

    void setProgressHandler(AutoRemesherProgressHandler progressHandler)
    {
        m_progressHandler = progressHandler;
    }

    void setTag(void* tag)
    {
        m_tag = tag;
    }

    void setGradientAdaptivity(double adaptivity)
    {
        m_adaptivity = adaptivity;
    }

    void setSharpEdgeDegrees(double degrees)
    {
        m_sharpEdgeDegrees = degrees;
    }

    void setAnisotropy(double anisotropy)
    {
        m_anisotropy = anisotropy;
    }

    void setSmoothNormalDegrees(double degrees)
    {
        m_smoothNormalDegrees = degrees;
    }

    void setVertexDensityWeights(const std::vector<double>& weights)
    {
        m_vertexDensityWeights = weights;
    }

    void setFaceMaterialIds(const std::vector<int>& materialIds)
    {
        m_faceMaterialIds = materialIds;
    }

    void setUsageIntent(UsageIntent intent)
    {
        m_usageIntent = intent;
    }

    static std::shared_ptr<const SharedPreprocessContext> buildSharedPreprocess(
        const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles,
        bool buildSkinIndex = true);

    void setSharedPreprocess(std::shared_ptr<const SharedPreprocessContext> context)
    {
        m_sharedPreprocess = std::move(context);
    }

    void setFaceIntents(const std::vector<UsageIntent>& intents)
    {
        m_faceIntents = intents;
    }

    void setSkinningData(const SkinningData& skinning)
    {
        m_skinningData = skinning;
    }

    // Run SkinTransfer after the topology is final.  It is opt-in because the
    // transfer costs one grid build plus a nearest-face query per output vertex,
    // and an OBJ-only caller has nowhere to put the weights.
    void setTransferSkinning(bool enabled)
    {
        m_transferSkinning = enabled;
    }

    // Per-input-triangle material slots used only by the skin gate.  Deliberately
    // separate from setFaceMaterialIds: that one changes the topology, this one
    // must not.
    void setSkinningFaceMaterials(const std::vector<int>& materialIds)
    {
        m_skinningFaceMaterials = materialIds;
    }

    // One entry per remeshed vertex; empty unless setTransferSkinning(true) and
    // the transfer produced a legal skin for every vertex.
    const std::vector<std::array<int, 4>>& remeshedVertexJoints() const
    {
        return m_remeshedVertexJoints;
    }
    const std::vector<std::array<double, 4>>& remeshedVertexWeights() const
    {
        return m_remeshedVertexWeights;
    }
    const SkinTransferStats& skinTransferStats() const
    {
        return m_skinTransferStats;
    }
    const std::vector<VertexSourceHit>& remeshedVertexSourceHits() const
    {
        return m_remeshedVertexSourceHits;
    }

    const std::vector<int>& remeshedFaceMaterialIds() const
    {
        return m_remeshedFaceMaterialIds;
    }

    // When enabled, each island's quad cover scale is solved from the requested
    // quad budget instead of being taken from the average edge length.  The
    // adaptive scaling field can leave the requested count off by 2x, so the
    // closed loop is what makes "target quads" an actual promise.
    void setExactTargetQuads(bool exact)
    {
        m_exactTargetQuads = exact;
    }

    // The cross point weld step follows the island voxel size (1e-3 of it) when
    // enabled, so models authored in any unit weld at the same rate.  Disabling
    // it restores the historical fixed 1e-5, which collapses sub-millimetre
    // models and over-merges very large ones.
    void setRelativePositionTolerance(bool relative)
    {
        m_relativePositionTolerance = relative;
    }

    // 0 keeps only the largest extracted patch per island (historical).  A
    // positive fraction keeps every patch above that share of the island area
    // and welds their coincident vertices, so small parts are not thrown away.
    void setIslandAreaFraction(double fraction)
    {
        m_islandAreaFraction = fraction;
    }

    void setWeldPatches(bool weld)
    {
        m_weldPatches = weld;
    }

    void setGradedHoleFilling(bool graded)
    {
        m_gradedHoleFilling = graded;
    }

    void setProjectedHoleCaps(bool projected)
    {
        m_projectedHoleCaps = projected;
    }

    // Seal every hole when the input had no boundary at all: the loops are then
    // extraction artifacts, and a low quad budget used to return them to the
    // caller as 658 boundary edges and two shells.  On (the default) for a closed
    // input, no effect on an open one.
    void setSealClosedInputHoles(bool seal)
    {
        m_sealClosedInputHoles = seal;
    }

    void setLocalRemesh(bool enabled)
    {
        m_localRemesh = enabled;
    }

    // Longest-edge collapse for quads whose max/min edge ratio is above this.
    // 0 keeps every sliver the cleanup passes produced; the measured output had a
    // ratio of 158..5313 on the shoe, which is below "can be modelled on".
    void setMaximumAspect(double maximumAspect)
    {
        m_maximumAspect = maximumAspect;
    }

    // The end-of-extraction cleanup: weld zero length edges, drop degenerate and
    // duplicate faces, remove the faces around a non-manifold edge.  It was on the
    // extractor with no way to reach it from here, so --no-clean-degenerate was a
    // no-op flag that only echoed itself in effective_params.
    void setCleanDegenerate(bool enabled)
    {
        m_cleanDegenerate = enabled;
    }

    // 0 keeps the budget loop's own policy.  1 is the speed switch: one cover
    // solve per island instead of the correction pass, at the price of a few
    // percent of count accuracy.
    void setCoverAttempts(int attempts)
    {
        m_coverAttempts = attempts;
    }

    // 0 keeps the full 3F curl correction, 1 pins one scale unknown so the solve
    // is 2F: about three times faster on a 20k quad target, at the price of a worse
    // worst-case deviation.  See QuadParameterizer::applyCurlCorrection.
    void setCurlMode(int mode)
    {
        m_curlMode = mode;
    }

    // The budget promise is solved against an assumed "how much of the cover
    // survives extraction" yield.  That assumption is a property of the
    // extractor, not of the solver, so it is an input here: pass what the last
    // run measured and the promise follows the code instead of a constant that
    // nobody updates.  Default == 1.0, the measured yield of the current
    // extractor on the ico/body fixtures.
    void setBudgetCalibration(const BudgetCalibration& calibration)
    {
        m_budgetCalibration = calibration;
    }

    // What the quad budget loop actually did, summed over the islands: the
    // samples it took, whether the target was reachable, and the yield the run
    // measured (actual quads / the winning sample's prediction).  A
    // measuredEfficiency far from efficiency is the signal that the calibration
    // is stale - the failure mode that produced +64% and +157% in the past.
    const BudgetSummary& budgetSummary() const
    {
        return m_budgetSummary;
    }

    // The digest of the post-process settings the last remesh() applied.  Two
    // runs whose argv matches but whose applied state differs (a new knob that
    // never made it into the fingerprint) otherwise leave identical reports.
    unsigned long long appliedPostProcessFingerprint() const
    {
        return m_postProcessAppliedFingerprint;
    }

    const std::vector<Vector3>& remeshedVertices()
    {
        return m_remeshedVertices;
    }

    // One UV pair per corner of every remeshed quad, in the same order as
    // remeshedQuads(); empty when the transfer could not cover every island.
    // A face takes its chart from its own centroid, so a cover seam falls between
    // faces instead of through them; islands are laid out side by side, so the
    // UV space does not overlap itself.
    const std::vector<std::vector<Vector2>>& remeshedFaceUvs()
    {
        return m_remeshedFaceUvs;
    }

    // One UV per remeshed vertex (same order), carried out of the extractor when it
    // could keep the bookkeeping; empty when it could not and the per-face path is
    // used instead.  Per-vertex UVs are continuous across every face that shares a
    // vertex, which is what removes the seam the per-face fallback leaves.
    const std::vector<Vector2>& remeshedVertexUvs()
    {
        return m_remeshedVertexUvs;
    }

    // UV transfer costs one grid build per island; turn it off for a run that
    // only needs the geometry.
    void setExportUvs(bool enabled)
    {
        m_exportUvs = enabled;
    }

    // Pack the finished layout into [0,1]^2 chart by chart.  The historical
    // layout gives every island a strip and normalises by the largest span, which
    // leaves the charts stacked on top of each other: measured on a shoe, every
    // mode overlapped, so a bake smeared faces into each other.
    void setUvPacking(bool enabled)
    {
        m_uvPacking = enabled;
    }

    // How many faces one packed UV item may hold.  0 keeps the natural chart
    // grouping (the historical layout); 1 packs every face on its own.  The
    // per-face UVs a cover writes agree only up to its own extrapolation error, so
    // one big chart hides that error inside a box the packer can no longer split -
    // measured 14.7% of the covered cells overlapping at a 40k budget, all of it
    // inside charts.  Packing per face removes the intra-chart term entirely, at
    // the cost of a seam on every edge.
    void setUvPackItemFaces(size_t faces)
    {
        m_uvPackItemFaces = faces;
    }

    // Gap between packed items.  A negative value is the packer's relative form
    // (5% of the average item size), which is the default because an absolute 1%
    // gap between thousands of chart boxes eats half of the cover.
    void setUvPackMargin(double margin)
    {
        m_uvPackMargin = margin;
        m_uvPackMarginSet = true;
    }

    // How many repacks the overlap repair may spend.  1 disables the repair.
    // Pixel-level padding for a bake at setBakeResolution: the packer keeps a
    // border of pixels / resolution and solves the shelf gap so islands end up
    // at least 2 * pixels apart.  0 keeps the historical --uv-margin behaviour.
    // Pack every material slot into its own [0,1]^2 atlas.  Requires the
    // remeshed face material ids (setFaceMaterialIds); without them it is a
    // no-op so a single-slot mesh cannot lose its layout to a switch.
    void setUvPackByMaterial(bool enabled)
    {
        m_uvPackByMaterial = enabled;
    }

    void setUvPaddingPixels(double pixels)
    {
        m_uvPaddingPixels = pixels > 0.0 ? pixels : 0.0;
    }
    void setBakeResolution(size_t resolution)
    {
        m_bakeResolution = resolution > 0 ? resolution : 2048;
    }

    // Extra per-island ARAP iterations after flattening (0 = historical 4).
    void setUvRelaxIterations(int iterations)
    {
        m_uvRelaxIterations = iterations > 0 ? iterations : 0;
    }

    void setUvPackRepairAttempts(int attempts)
    {
        m_uvPackRepairAttempts = attempts;
    }

    // Cut the charts that overlap themselves into conflict-free pieces before the
    // per-face repair runs.  On by default: without it a 20k chart layout stops at
    // 10% overlap after five attempts (the residual is one chart fighting itself,
    // which no packing can move), with it the same layout packs to a few tenths of
    // a percent and pays 4-14% more seams instead of a seam on every edge.
    void setUvSplitSelfOverlap(bool enabled)
    {
        m_uvSplitSelfOverlap = enabled;
    }

    // The overlap percentage the repair loop aims at, and reports against.
    void setUvOverlapTarget(double percent)
    {
        m_uvOverlapTarget = percent;
    }

    // Dihedral a reference edge needs to count as a feature in the flow block.
    void setFeatureDegrees(double degrees)
    {
        m_featureDegrees = degrees;
    }

    // Crease-aware Loop subdivision of a low-poly input, run before the isotropic
    // pass.  Off by default: the historical run never subdivided, and a default
    // run has to stay byte for byte what it was.  Only islands whose triangle
    // count is below their own share of the target are refined, and levels above
    // kDefaultUpsampleLevels cost 4x the triangles each.
    void setUpsampleSmooth(bool enabled)
    {
        m_upsampleSmooth = enabled;
    }

    bool upsampleSmooth() const
    {
        return m_upsampleSmooth;
    }

    void setUpsampleLevels(int levels)
    {
        m_upsampleLevels = std::max(0, levels);
    }

    int upsampleLevels() const
    {
        return m_upsampleLevels;
    }

    // What the pass did on the last run; all zeroes when it was off.
    const UpsampleStats& upsampleStats() const
    {
        return m_upsampleStats;
    }

    const UvPackResult& uvPackResult() const
    {
        return m_uvPackResult;
    }

    const std::vector<std::vector<size_t>>& remeshedQuads()
    {
        return m_remeshedQuads;
    }

    const std::vector<Vector3>& decimatedVertices()
    {
        return m_decimatedVertices;
    }

    const std::vector<std::vector<size_t>>& decimatedTriangles()
    {
        return m_decimatedTriangles;
    }

    bool decimated()
    {
        return m_decimated;
    }

    const std::vector<Vector3>& isotropicVertices()
    {
        return m_isotropicVertices;
    }

    const std::vector<std::vector<size_t>>& isotropicTriangles()
    {
        return m_isotropicTriangles;
    }

    const std::vector<uint8_t>& isotropicExtractedConnectionMoved()
    {
        return m_isotropicExtractedConnectionMoved;
    }

    const std::vector<std::vector<Vector2>>& isotropicOriginalTriangleUvs()
    {
        return m_isotropicOriginalTriangleUvs;
    }

    const std::vector<std::vector<Vector2>>& isotropicTriangleUvs()
    {
        return m_isotropicTriangleUvs;
    }

    const std::vector<Vector3>& isotropicSingularVertices()
    {
        return m_isotropicSingularVertices;
    }

    const std::vector<std::pair<Vector3, Vector3>>& isotropicExtractedConnections()
    {
        return m_isotropicExtractedConnections;
    }

    bool remesh();
    bool finalizePostProcess();

    // `progress` is how far island `threadIndex` has got, 0..1.  `status` names
    // the step it is on, or nullptr to keep the island's current one.  Called
    // from the island worker threads.
    void updateProgress(size_t threadIndex, float progress, const char* status = nullptr);

    // Records how long a named pipeline step took, summed over the islands that
    // ran it.  `order` places the step in the phase report; it is the step's
    // position along the pipeline, so the report reads in execution order no
    // matter which island happened to reach the step first.
    void accumulateStageTime(const char* name, float order, long long microseconds);

    // A handler for one stage of one island: maps the stage's own 0..1 fraction
    // onto [begin, end] of that island's progress, and times each named step on
    // the way through for the phase report.  `stageOrder` is where the stage sits
    // along the pipeline, so the report reads in execution order.  Only the
    // island's own worker thread calls the result.
    ProgressHandler makeStageProgress(size_t islandIndex, float begin, float end, float stageOrder);

    const std::vector<std::string>& phaseReport()
    {
        return m_phaseReport;
    }

    // Machine readable twin of phaseReport().  Same steps, same order, but with
    // the number already parsed out of the string.
    const std::vector<PhaseTiming>& phaseTimings() const
    {
        return m_phaseTimings;
    }

    // Topology of the mesh the caller handed in and of the quads that came out.
    // The input side is what tells a caller "this shell has 5950 boundary edges
    // and 1 hole", which the pipeline used to know nothing about.
    // Count the input topology up front, so an application can warn before a run
    // that takes minutes.  remesh() reuses the result instead of counting twice.
    void analyzeInput();

    const TopologyStats& inputStats() const
    {
        return m_inputStats;
    }

    // Wall clock of the input analysis, whether the application ran it early
    // (analyzeInput) or remesh() had to do it.  The phase report quotes this, so
    // a caller that checks health up front does not see a fake 0.0 ms step.
    double inputAnalysisMilliseconds() const
    {
        return m_inputAnalysisMilliseconds;
    }

    const TopologyStats& outputStats() const
    {
        return m_outputStats;
    }

    size_t islandCount() const
    {
        return m_islandCount;
    }

    // Average cores the parallel phase kept busy: process CPU time consumed
    // between the start and the end of that phase, divided by its wall clock.
    // Measured by the OS, not summed from per-island timers, so a single-shell
    // input reads about 1.0 (one island is one unit of parallelism) and the
    // value can only pass 1.0 when the work itself is spread across threads.
    double coresBusy() const
    {
        return m_coresBusy;
    }

    const HoleStats& holeStats() const
    {
        return m_holeStats;
    }

    const AspectStats& aspectStats() const
    {
        return m_aspectStats;
    }

    const PatchStats& patchStats() const
    {
        return m_patchStats;
    }

    // Failures the pipeline absorbed.  Zero on a clean run; see DiagnosticsStats.
    const DiagnosticsStats& diagnostics() const
    {
        return m_diagnostics;
    }

    const std::string& lastError() const
    {
        return m_lastError;
    }

    // Mirror symmetry across a plane: 0 = off, 1 = x, 2 = y, 3 = z.  The output is
    // cut at the plane and mirrored, so it is symmetric by construction; see
    // AutoRemesher/MeshSymmetry for what the pass does.
    void setSymmetryAxis(int axis)
    {
        m_symmetryAxis = axis;
    }

    void setSymmetryTolerance(double fraction)
    {
        m_symmetryTolerance = fraction;
    }

    // Where the mirror plane sits along the chosen axis (default 0, i.e. the
    // coordinate plane).  Matching a model that is not centred on the origin is
    // the normal case, so this is a first-class setting rather than a convention.
    void setSymmetryPlane(double offset)
    {
        m_symmetryPlane = offset;
        m_symmetryPlaneKnown = true;
    }

    // 0 = mirror (cut, weld, mirror the kept half), 1 = check only, 2 = snap the
    // near-plane vertices without cutting.  A single-view reconstruction is not
    // symmetric and the mirror pass is destructive on one: measured on a shoe it
    // cut 520 faces, left visible holes and pushed the deviation from 0.10 mm to
    // 2.5 mm.  Measuring and snapping are safe there, mirroring is the caller's
    // explicit choice.
    void setSymmetryMode(int mode)
    {
        m_symmetryMode = mode;
    }

    void setSymmetryKeepPositive(bool keepPositive)
    {
        m_symmetryKeepPositive = keepPositive;
    }

    const SymmetryStats& symmetryStats() const
    {
        return m_symmetryStats;
    }

    const SymmetryCheck& symmetryCheck() const
    {
        return m_symmetryCheck;
    }

    const SymmetrySnapStats& symmetrySnapStats() const
    {
        return m_symmetrySnapStats;
    }

    // Quality of the output quads in the terms a retopology reviewer uses; filled
    // by remesh() next to the topology counts.
    const QualityStats& qualityStats() const
    {
        return m_qualityStats;
    }

    // The morph and flow blocks of the consumer's own gate, measured on the
    // exported quads against the input surface.  They exist so "is this a quad
    // mesh a modeller can work on" no longer needs a second application: the
    // fields are named and defined exactly as scripts/pipeline/quad_metrics.py
    // defines them, so the two can be compared field by field.
    const MorphStats& morphStats() const
    {
        return m_morphStats;
    }

    const FlowStats& flowStats() const
    {
        return m_flowStats;
    }

    // Measure the flow block (crease coverage, false creases, edge flow against
    // the input's curvature) as well as the ring block.  On by default: the
    // consumer's gate reads it.  It costs one pass over the input triangles, so
    // a caller that only wants the geometry can turn it off.
    void setMeasureFlow(bool enabled)
    {
        m_measureFlow = enabled;
    }

    // How many twist relaxation passes to run on the finished quads, and how far
    // a vertex may move per pass as a fraction of the mean edge length.  0 (the
    // default) leaves the mesh exactly as the extraction produced it.
    void setTwistRelaxIterations(int iterations)
    {
        m_twistRelaxIterations = iterations;
    }

    void setTwistRelaxStrength(double fraction)
    {
        m_twistRelaxFraction = fraction;
    }

    // Vertices the relaxation actually moved in the last remesh(); 0 when the
    // pass did not run or found nothing above the twist threshold.
    size_t twistRelaxMoved() const
    {
        return m_twistRelaxMoved;
    }

    // Distance from the output vertices to the input surface.  Off by default: it
    // builds a grid over every input triangle, which is real work on a dense mesh.
    void setMeasureDeviation(bool enabled)
    {
        m_measureDeviation = enabled;
    }

    const DeviationStats& deviationStats() const
    {
        return m_deviation;
    }

    // The phase report used to go straight to stderr from inside the library.
    // The application owns that decision now: a silent run turns it off, and a
    // caller that wants the report reads phaseReport()/phaseTimings() instead.
    void setReportEnabled(bool enabled)
    {
        m_reportEnabled = enabled;
    }

    static const double m_defaultSharpEdgeDegrees;

    // Per-island durations are accumulated in microseconds: a mesh split into
    // hundreds of islands spends well under a millisecond on most of them, and
    // truncating each one to whole milliseconds loses the bulk of the total.
    struct DecimationStats {
        std::atomic<long long> timeUs { 0 };
        std::atomic<size_t> islandsDecimated { 0 };
        std::atomic<size_t> islandsConsidered { 0 };
        std::atomic<size_t> trianglesBefore { 0 };
        std::atomic<size_t> trianglesAfter { 0 };
    };

private:
    std::vector<Vector3> m_vertices;
    std::vector<std::vector<size_t>> m_triangles;
    std::vector<double> m_vertexDensityWeights;
    std::vector<int> m_faceMaterialIds;
    std::vector<int> m_remeshedFaceMaterialIds;
    // Chart id per output face, as the unwrapper partitioned them.  Kept alongside
    // the four output arrays so packUvCharts can group by the partition the unwrap
    // already had to build, instead of inferring the same grouping from the UVs.
    // Empty means "no complete partition" (a fallback path ran): the packer then
    // infers, which is exactly the old behaviour.
    std::vector<int> m_remeshedFaceCharts;
    std::vector<Vector3> m_remeshedVertices;
    std::vector<std::vector<Vector2>> m_remeshedFaceUvs;
    std::vector<Vector2> m_remeshedVertexUvs;
    std::vector<std::vector<size_t>> m_remeshedQuads;
    std::vector<Vector3> m_decimatedVertices;
    std::vector<std::vector<size_t>> m_decimatedTriangles;
    bool m_decimated = false;
    std::vector<Vector3> m_isotropicVertices;
    std::vector<std::vector<size_t>> m_isotropicTriangles;
    std::vector<std::vector<Vector2>> m_isotropicTriangleUvs;
    std::vector<std::vector<Vector2>> m_isotropicOriginalTriangleUvs;
    std::vector<uint8_t> m_isotropicExtractedConnectionMoved;
    std::vector<Vector3> m_isotropicSingularVertices;
    std::vector<std::pair<Vector3, Vector3>> m_isotropicExtractedConnections;
    std::vector<float> m_threadProgress;
    std::vector<float> m_threadProgressWeights;
    std::vector<const char*> m_threadStatus;
    // The weighted sum of m_threadProgress, kept incrementally so that a
    // fine-grained update stays O(1) rather than a scan of every island.
    double m_progressSum = 0.0;
    int m_reportedPermille = -1;
    std::chrono::steady_clock::time_point m_lastSlowestScan;
    size_t m_slowestIsland = (size_t)-1;
    const char* m_reportedStatus = nullptr;
    std::vector<std::string> m_phaseReport;
    mutable std::mutex m_progressMutex;
    std::mutex m_stageTimingMutex;
    struct StageTime {
        std::string name;
        float order = 0.0f;
        long long microseconds = 0;
    };
    std::vector<StageTime> m_stageTimes;
    double m_scaling = 0.0;
    size_t m_targetTriangleCount = 0;
    double m_voxelSize = 0.0;
    double m_adaptivity = 1.0;
    double m_anisotropy = 1.0;
    double m_sharpEdgeDegrees = m_defaultSharpEdgeDegrees;
    double m_smoothNormalDegrees = 0.0;
    bool m_exactTargetQuads = false;
    bool m_exportUvs = true;
    bool m_uvPacking = true;
    size_t m_uvPackItemFaces = 0;
    bool m_uvPackMarginSet = false;
    double m_uvPackMargin = -1.0;
    double m_uvPaddingPixels = 0.0;
    size_t m_bakeResolution = 2048;
    bool m_uvPackByMaterial = false;
    int m_uvRelaxIterations = 0;
    int m_uvPackRepairAttempts = 3;
    bool m_uvSplitSelfOverlap = true;
    double m_uvOverlapTarget = 1.0;
    double m_featureDegrees = 35.0;
    UvPackResult m_uvPackResult;
    int m_symmetryAxis = 0;
    double m_symmetryPlane = 0.0;
    bool m_symmetryPlaneKnown = false;
    int m_symmetryMode = 0; // 0 mirror, 1 check, 2 snap, 3 soft-snap, 4 pre-mirror
    bool m_symmetryKeepPositive = true;
    double m_symmetryTolerance = 0.002;
    bool m_preMirrorApplied = false;
    double m_preMirrorPlane = 0.0;
    SymmetryStats m_symmetryStats;
    SymmetryCheck m_symmetryCheck;
    SymmetrySnapStats m_symmetrySnapStats;
    QualityStats m_qualityStats;
    MorphStats m_morphStats;
    FlowStats m_flowStats;
    bool m_measureFlow = true;
    int m_twistRelaxIterations = 0;
    double m_twistRelaxFraction = 0.25;
    size_t m_twistRelaxMoved = 0;
    bool m_measureDeviation = false;
    DeviationStats m_deviation;
    bool m_relativePositionTolerance = true;
    double m_islandAreaFraction = 0.0;
    bool m_weldPatches = false;
    bool m_gradedHoleFilling = kDefaultGradedHoleFilling;
    bool m_projectedHoleCaps = false;
    bool m_sealClosedInputHoles = kDefaultSealClosedInputHoles;
    bool m_localRemesh = false;
    bool m_cleanDegenerate = true;
    double m_maximumAspect = 0.0;
    int m_coverAttempts = kDefaultCoverAttempts;
    int m_curlMode = 0;
    // Low-poly conditioning before the isotropic pass; see MeshSubdivision.
    bool m_upsampleSmooth = false;
    int m_upsampleLevels = kDefaultUpsampleLevels;
    UpsampleStats m_upsampleStats;
    BudgetCalibration m_budgetCalibration;
    BudgetSummary m_budgetSummary;
    // Post-process is destructive (the mirror rewrites the four output arrays),
    // so it must not run twice for the same settings.  remesh() runs it once;
    // finalizePostProcess() only runs it again when the caller reconfigured the
    // object in between (the auto-select path does exactly that).
    bool m_postProcessApplied = false;
    unsigned long long m_postProcessAppliedFingerprint = 0;
    unsigned long long postProcessFingerprint() const;
    // Resolves every knob the extractor reads into one value object, so the
    // pipeline states what it means instead of only the switches that happen to be
    // true.  The two derived fields are the relative weld step (needs a voxel size
    // to be relative to) and hole sealing (only correct on an input that had no
    // boundary of its own).
    ExtractionOptions buildExtractionOptions(double voxelSize, double sharpEdgeDegrees) const;
    // Fills m_budgetSummary.actual / measuredEfficiency / errorPct from the quads
    // that actually came out; the per-island part comes from the parameterizers
    // during the island loop.
    void refreshBudgetSummary();
    TopologyStats m_inputStats;
    TopologyStats m_outputStats;
    bool m_inputAnalyzed = false;
    double m_inputAnalysisMilliseconds = 0.0;
    HoleStats m_holeStats;
    AspectStats m_aspectStats;
    PatchStats m_patchStats;
    DiagnosticsStats m_diagnostics;
    std::vector<PhaseTiming> m_phaseTimings;
    size_t m_islandCount = 0;
    // Process CPU time / parallel-phase wall clock; see coresBusy().
    double m_coresBusy = 0.0;
    std::string m_lastError;
    UsageIntent m_usageIntent = UsageIntent::Default;
    std::vector<UsageIntent> m_faceIntents;
    SkinningData m_skinningData;
    std::vector<int> m_skinningFaceMaterials;
    bool m_transferSkinning = false;
    std::vector<std::array<int, 4>> m_remeshedVertexJoints;
    std::vector<std::array<double, 4>> m_remeshedVertexWeights;
    SkinTransferStats m_skinTransferStats;
    std::vector<VertexSourceHit> m_remeshedVertexSourceHits;
    bool m_reportEnabled = true;
    AutoRemesherProgressHandler m_progressHandler = nullptr;
    void* m_tag = nullptr;
    std::shared_ptr<const SharedPreprocessContext> m_sharedPreprocess;

    struct PreMirrorSnapshot {
        std::vector<Vector3> vertices;
        std::vector<std::vector<size_t>> triangles;
        std::vector<int> faceMaterials;
        std::vector<int> skinFaceMaterials;
        std::vector<UsageIntent> faceIntents;
        std::vector<double> vertexDensity;
        SkinningData skinning;
        bool active = false;
    };

    bool hasValidSharedPreprocess() const;
    void preparePreMirror(PreMirrorSnapshot* snapshot);
    void restorePreMirror(PreMirrorSnapshot* snapshot);

    static double calculateAverageEdgeLength(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces);
    void initializeVoxelSize();
    static bool decimateIfTooDense(std::vector<Vector3>& vertices,
        std::vector<std::vector<size_t>>& triangles,
        double voxelSize,
        double sharpEdgeDegrees,
        size_t islandIndex,
        DecimationStats* stats);
    static void resample(std::vector<Vector3>& vertices,
        std::vector<std::vector<size_t>>& triangles,
        double voxelSize,
        double adaptivity,
        double sharpEdgeDegrees,
        double smoothNormalDegrees,
        size_t islandIndex,
        DecimationStats* decimationStats,
        std::atomic<long long>* adaptiveFieldTimeUs,
        const ProgressHandler* progressHandler,
        std::vector<Vector3>* decimatedVerticesOut,
        std::vector<std::vector<size_t>>* decimatedTrianglesOut,
        const std::vector<double>* vertexDensityWeights = nullptr,
        std::vector<int>* faceMaterialIds = nullptr);
    static double calculateMeshArea(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles);
    void packRemeshedUvs();
    void runPostProcessAndMetrics();
    void applySkinTransfer();
    void mergeIslandOutputs(std::vector<detail::ParameterizationThread>& parameterizationThreads,
        bool hasFaceMaterials,
        size_t islandTargetFloored,
        size_t budgetEfficiencyClamped);
    void buildPhaseReport(const detail::RemeshTimingSnapshot& timing);
};

}

#endif
