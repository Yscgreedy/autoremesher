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
#include <AutoRemesher/FeaturePolicy>
#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/MeshSeparator>
#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/MotionGuidance>
#include <AutoRemesher/Progress>
#include <AutoRemesher/SkinTransfer>
#include <AutoRemesher/Subdivision>
#include <AutoRemesher/TopologyStats>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/Vector3>
#include <array>
#include <core/pipeline/remeshsettings.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace AutoRemesher {

struct SharedPreprocessContext {
    size_t sourceVertexCount = 0;
    size_t sourceTriangleCount = 0;
    double meshArea = 0.0;
    TopologyStats inputStats;
    // Flat (see IslandSet): one copy of the island split, shared by every
    // AutoRemesher built from this context.
    IslandSet islands;
    std::shared_ptr<const SkinTransferIndex> skinIndex;
    // Content identity of the source mesh (vertices + triangles) this context
    // was built from.  Counts alone cannot tell two same-sized meshes apart.
    // Appended last so existing aggregate initialisers stay source compatible.
    unsigned long long inputSignature = 0;

    // O(n) FNV-1a over vertex coordinates (bit patterns) and triangle indices;
    // deterministic and independent of pointer identity, so the same mesh hashes
    // the same across runs and callers.
    static unsigned long long computeInputSignature(
        const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles);

    // Single validity check for every consumer: this context may be reused for
    // exactly the mesh it was built from.  `signature` is the precomputed
    // computeInputSignature(vertices, triangles), so callers can cache it per
    // input state instead of rehashing at every reuse point.
    bool isValidFor(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles,
        unsigned long long signature) const
    {
        return sourceVertexCount == vertices.size()
            && sourceTriangleCount == triangles.size()
            && inputSignature == signature;
    }
};

class IsotropicRemesher;

// What hole filling and patch selection actually did, summed over the islands.
// Both are decisions the extractor makes deep inside a run: a hole longer than
// the graded limit is left open, and every extracted patch but the largest is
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

// Things the pipeline recovers from silently.  None of these makes a run invalid,
// but each one means the deliverable lost something the caller asked for, and
// without these counters the only trace is a seam count in another tool or a
// Debug line nobody turns on.
struct DiagnosticsStats {
    size_t vertexUvsDropped = 0;
    size_t materialFacesDropped = 0;
    size_t uvPackSkipped = 0;
    std::string uvPackSkipReason;
    bool uvVertexChannelIncomplete = false;
    bool uvFaceChannelIncomplete = false;
    size_t islandsRefused = 0;
    size_t islandsParameterizeFailed = 0;
    size_t chartsInferred = 0;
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

// One deviation measurement of a subdivided cage against the reference surface.
// `rms` is a root-mean-square over the refined vertices, `max` is the one number a
// reviewer looks at first; both are in model units.
struct SubdLimitDeviation {
    size_t samples = 0;
    double mean = 0.0;
    double rms = 0.0;
    double p95 = 0.0;
    double max = 0.0;
};

// What the SubD limit fit did, and whether it worked: beforeSubdivision and
// afterSubdivision are the same measurement taken one Catmull-Clark level deep on
// the cage before and after the fit, so "the limit surface now hugs the high-poly"
// is a number in the report instead of a claim.
struct SubdLimitFitStats {
    bool applied = false;
    size_t vertices = 0;
    size_t movedVertices = 0;
    // Vertices the fit refuses to move: open borders and feature edges.  A cage
    // whose creases were eaten shows up here as pinnedVertices near zero.
    size_t pinnedVertices = 0;
    size_t boundaryEdges = 0;
    size_t creaseEdges = 0;
    size_t nonManifoldEdges = 0;
    // Projections refused as out of reach, and corrections the displacement ceiling
    // cut short.  Both are "the fit deliberately did less than asked" counters.
    size_t skippedProjections = 0;
    size_t clampedVertices = 0;
    int iterations = 0;
    double damping = 0.0;
    double featureDegrees = 0.0;
    double diagonal = 0.0;
    double maxDisplacement = 0.0;
    double meanDisplacement = 0.0;
    SubdLimitDeviation beforeSubdivision;
    SubdLimitDeviation afterSubdivision;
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
// Off by default: keeping the caller's openings by count changes what a coarse run
// delivers (see ExtractionOptions::keepOpenBoundaries).
constexpr bool kDefaultKeepOpenBoundaries = false;
constexpr int kDefaultCoverAttempts = 0; // 0 = the budget loop's own policy
// How many crease-aware Loop rounds a low-poly input may receive when the caller
// turned smoothing on without saying how far to go.  Each round is 4x the
// triangles, so the default is the 16x that takes a 200 triangle sphere past the
// 8,000 triangles a 4,000 quad target works from, and no further.
constexpr int kDefaultUpsampleLevels = 2;
// How many inverse-stencil rounds `setSubdLimitFit(true)` runs when the caller did
// not say.  Each round costs one limit-position pass plus one BVH projection per
// unpinned vertex, and the residual drops by roughly half per round, so four is
// where a 20k-quad character stops paying for itself.
constexpr int kDefaultSubdLimitFitIterations = 4;
// Fraction of the per-round offset applied.  1.0 is the natural step (the limit
// mask is a convex combination of the 1-ring, so a smooth correction moves the
// surface about 1:1); 0.8 leaves headroom for the curvature terms.
constexpr double kDefaultSubdLimitFitDamping = 0.8;

// Only the return type of buildExtractionOptions(); the definition lives in
// extract and belongs to the .cpp, so including this header does not pull the
// extraction contract into every translation unit.
struct ExtractionOptions;

namespace detail {
    class AppearanceUv;
    struct DecimationStats;
    struct IslandContext;
    struct ParameterizationThread;
    struct PreMirrorSnapshot;
    struct RemeshTimingSnapshot;
} // namespace detail

class AutoRemesher {
public:
    AutoRemesher(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles);
    ~AutoRemesher();
    AutoRemesher(AutoRemesher&&) noexcept;
    AutoRemesher& operator=(AutoRemesher&&) noexcept;
    AutoRemesher(const AutoRemesher&) = delete;
    AutoRemesher& operator=(const AutoRemesher&) = delete;

    // Apply a whole sub-domain of settings at once.  Equivalent to calling each
    // setter the struct names, in the order that structure lists them; a field left
    // at its default therefore produces exactly the call the setter would not have
    // received.  See core/pipeline/remeshsettings.h for why the setters stay.
    void configure(const RemeshSettings& settings);

    void setTargetTriangleCount(size_t targetTriangleCount);
    void setScaling(double scaling);
    void setProgressHandler(AutoRemesherProgressHandler progressHandler);
    void setTag(void* tag);
    void setGradientAdaptivity(double adaptivity);
    void setSharpEdgeDegrees(double degrees);
    // #230: what the preset says about feature protection; see RemeshOptions.
    void setFeaturePolicy(FeaturePolicy policy);
    void setAnisotropy(double anisotropy);
    void setSmoothNormalDegrees(double degrees);
    void setVertexDensityWeights(const std::vector<double>& weights);
    void setFaceMaterialIds(const std::vector<int>& materialIds);
    void setFaceGroupIds(const std::vector<int>& groupIds);
    void setUsageIntent(UsageIntent intent);

    static std::shared_ptr<const SharedPreprocessContext> buildSharedPreprocess(
        const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles,
        bool buildSkinIndex = true);
    void setSharedPreprocess(std::shared_ptr<const SharedPreprocessContext> context);

    void setFaceIntents(const std::vector<UsageIntent>& intents);
    void setSkinningData(const SkinningData& skinning);
    void setTransferSkinning(bool enabled);
    // 4 (the historical Top-4 skin) or 8 (JOINTS_0/WEIGHTS_0 plus
    // JOINTS_1/WEIGHTS_1).  Any other value is read as 4 or 8 by the transfer;
    // the CLI rejects it earlier so a typo cannot quietly change the skin.
    void setMaximumBoneInfluences(int influences);
    void setSkinningFaceMaterials(const std::vector<int>& materialIds);

    const std::vector<std::array<int, 4>>& remeshedVertexJoints() const;
    const std::vector<std::array<double, 4>>& remeshedVertexWeights() const;
    // Influences five to eight, empty unless setMaximumBoneInfluences(8) asked
    // for them.  Kept as their own pair so a caller that only knows the first
    // set (the .skin sidecar, a LOD level, an older test) cannot be handed an
    // array of the wrong length.
    const std::vector<std::array<int, 4>>& remeshedVertexJoints2() const;
    const std::vector<std::array<double, 4>>& remeshedVertexWeights2() const;
    const SkinTransferStats& skinTransferStats() const;
    const std::vector<VertexSourceHit>& remeshedVertexSourceHits() const;
    const std::vector<int>& remeshedFaceMaterialIds() const;
    const std::vector<int>& remeshedFaceGroupIds() const;

    void setExactTargetQuads(bool exact);
    void setRelativePositionTolerance(bool relative);
    void setIslandAreaFraction(double fraction);
    void setWeldPatches(bool weld);
    void setGradedHoleFilling(bool graded);
    void setProjectedHoleCaps(bool projected);
    void setSealClosedInputHoles(bool seal);
    // Keep the caller's open boundaries open by count rather than by proximity.
    void setKeepOpenBoundaries(bool keep);
    void setLocalRemesh(bool enabled);
    void setMaximumAspect(double maximumAspect);
    void setCleanDegenerate(bool enabled);
    void setCoverAttempts(int attempts);
    void setCurlMode(int mode);

    void setBudgetCalibration(const BudgetCalibration& calibration);
    const BudgetSummary& budgetSummary() const;
    unsigned long long appliedPostProcessFingerprint() const;

    const std::vector<Vector3>& remeshedVertices();
    const std::vector<std::vector<Vector2>>& remeshedFaceUvs();
    const std::vector<Vector2>& remeshedVertexUvs();

    void setExportUvs(bool enabled);
    void setUvPacking(bool enabled);
    void setUvPackItemFaces(size_t faces);
    void setUvPackMargin(double margin);
    void setUvPackByMaterial(bool enabled);
    void setUvPaddingPixels(double pixels);
    void setBakeResolution(size_t resolution);
    void setUvRelaxIterations(int iterations);
    void setUvPackRepairAttempts(int attempts);
    void setUvSplitSelfOverlap(bool enabled);
    void setUvOverlapTarget(double percent);
    void setFeatureDegrees(double degrees);

    void setUpsampleSmooth(bool enabled);
    bool upsampleSmooth() const;
    void setUpsampleLevels(int levels);
    int upsampleLevels() const;
    void setUpsampleMode(UpsampleMode mode);
    UpsampleMode upsampleMode() const;
    void setInputVertexNormals(const std::vector<Vector3>& normals);
    void setInputFaceCornerNormals(const std::vector<Vector3>& cornerNormals);
    const UpsampleStats& upsampleStats() const;
    const UvPackResult& uvPackResult() const;

    const std::vector<std::vector<size_t>>& remeshedQuads();
    const std::vector<Vector3>& decimatedVertices();
    const std::vector<std::vector<size_t>>& decimatedTriangles();
    bool decimated();
    const std::vector<Vector3>& isotropicVertices();
    const std::vector<std::vector<size_t>>& isotropicTriangles();
    const std::vector<uint8_t>& isotropicExtractedConnectionMoved();
    const std::vector<std::vector<Vector2>>& isotropicOriginalTriangleUvs();
    const std::vector<std::vector<Vector2>>& isotropicTriangleUvs();
    const std::vector<Vector3>& isotropicSingularVertices();
    const std::vector<std::pair<Vector3, Vector3>>& isotropicExtractedConnections();

    [[nodiscard("remesh failure must be checked via return value and lastError()")]] bool remesh();
    [[nodiscard("post-process failure must be checked")]] bool finalizePostProcess();

    void updateProgress(size_t threadIndex, float progress, const char* status = nullptr);
    void accumulateStageTime(const char* name, float order, long long microseconds);
    ProgressHandler makeStageProgress(size_t islandIndex, float begin, float end, float stageOrder);
    const std::vector<std::string>& phaseReport();
    const std::vector<PhaseTiming>& phaseTimings() const;

    void analyzeInput();
    const TopologyStats& inputStats() const;
    // The input as it stands now: after applyInputCleanup(), these are the cleaned
    // arrays the pipeline will actually remesh, which is what --check-only needs.
    const std::vector<Vector3>& inputVertices() const;
    const std::vector<std::vector<size_t>>& inputTriangles() const;
    double inputAnalysisMilliseconds() const;
    const TopologyStats& outputStats() const;
    size_t islandCount() const;
    double coresBusy() const;
    const HoleStats& holeStats() const;
    const AspectStats& aspectStats() const;
    const PatchStats& patchStats() const;
    const DiagnosticsStats& diagnostics() const;
    [[nodiscard]] const std::string& lastError() const;

    void setSymmetryAxis(int axis);
    void setSymmetryTolerance(double fraction);
    void setSymmetryPlane(double offset);
    void setSymmetryMode(int mode);
    void setSymmetryKeepPositive(bool keepPositive);
    const SymmetryStats& symmetryStats() const;
    const SymmetryCheck& symmetryCheck() const;
    const SymmetrySnapStats& symmetrySnapStats() const;

    const QualityStats& qualityStats() const;
    const MorphStats& morphStats() const;
    const FlowStats& flowStats() const;
    void setMeasureFlow(bool enabled);

    void setTwistRelaxIterations(int iterations);
    void setTwistRelaxStrength(double fraction);
    size_t twistRelaxMoved() const;

    void setMeasureDeviation(bool enabled);
    const DeviationStats& deviationStats() const;

    // #106: inverse Catmull-Clark.  A quad cage's limit surface sits inside the
    // cage, so a DCC subdivision level pulls the model away from the high-poly it
    // was remeshed from.  With this on, every unpinned control vertex is moved so
    // its own limit position lands on the input surface; creases and open borders
    // are pinned.  Off by default: it changes the output geometry.
    void setSubdLimitFit(bool enabled);
    // 0 keeps the library default; the CLI does not expose this, the report echoes
    // what ran.
    void setSubdLimitFitIterations(int iterations);
    void setSubdLimitFitDamping(double fraction);
    const SubdLimitFitStats& subdLimitFitStats() const;
    void setReportEnabled(bool enabled);

    // The six legacy [param] preview buffers (decimated/isotropic vertices and
    // triangles, isotropic uvs, singular vertices and extraction connections)
    // are a full second copy of the mesh kept alive through the parameterize and
    // extract peak.  Nothing in the tree reads them, so they are off unless a
    // caller asks; the accessors keep returning empty arrays in that case.
    void setCaptureDebugSnapshots(bool enabled);
    bool captureDebugSnapshots() const;

    // Optional lightweight input repair (#103): all off by default.
    void setRemoveDebrisRatio(double ratio);
    void setMinIslandFaces(size_t faces);
    void setAutoFixWinding(bool enabled);
    void setFillSmallHoles(size_t maxEdges);
    // #190 Stage 1 item 2: stitch coincident boundary vertices within this fraction
    // of the bounding-box diagonal (0 = off), and resolve edges shared by more than
    // two faces by dropping the deterministically chosen excess faces.
    void setStitchCracksTolerance(double fraction);
    void setRepairNonManifoldEdges(bool enabled);
    // #190 Stage 1 item 3: plug the passages narrower than the mesh's own noise
    // scale, which is where the genus of an AI-generated input comes from.  Off by
    // default; the voxel edge is a multiple of the median triangle edge and the
    // seal radius is the morphological closing radius in voxels.
    void setSimplifyGenus(bool enabled);
    void setGenusVoxelScale(double scale);
    void setGenusSealRadius(size_t cells);
    const PreprocessCleanupStats& preprocessCleanupStats() const;
    // Apply the configured cleanup now, outside remesh().  --check-only calls it
    // before analyzeInput() so the report describes the repaired mesh instead of
    // the file; the call is idempotent and remesh() will not repeat it.  The
    // setters must have been called first: this method does not take options.
    void applyInputCleanup();
    void transformRemeshedVertices(const std::array<double, 16>& matrix4x4);

    static inline constexpr double m_defaultSharpEdgeDegrees = 90.0;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;

    struct PostProcessKeys;
    unsigned long long postProcessFingerprint(bool geometryOnly = false) const;
    PostProcessKeys postProcessKeys() const;
    ExtractionOptions buildExtractionOptions(double voxelSize, double sharpEdgeDegrees) const;
    void refreshBudgetSummary();
    bool hasValidSharedPreprocess() const;
    void runInputCleanup();
    void preparePreMirror(detail::PreMirrorSnapshot* snapshot);
    void restorePreMirror(detail::PreMirrorSnapshot* snapshot);

    static double calculateAverageEdgeLength(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces);
    void initializeVoxelSize();
    static bool decimateIfTooDense(std::vector<Vector3>& vertices,
        std::vector<std::vector<size_t>>& triangles,
        double voxelSize,
        double sharpEdgeDegrees,
        size_t islandIndex,
        detail::DecimationStats* stats,
        const std::vector<int>* faceMaterialIds = nullptr,
        double featureDegrees = 0.0,
        FeaturePolicy featurePolicy = FeaturePolicy::Organic);
    // One island's resampling pass, named instead of positional.  The mesh is
    // edited in place, the two preview buffers and the material slots are
    // optional, and the counters the caller accumulates are required -- a
    // designated initialiser makes which is which explicit at the call site.
    struct ResampleRequest {
        // Decimated and remeshed in place, so both are required.
        std::vector<Vector3>* vertices = nullptr;
        std::vector<std::vector<size_t>>* triangles = nullptr;
        // Target edge length of the uniform remesh.
        double voxelSize = 0.0;
        // 0 keeps the density uniform; a positive value drives per-vertex target
        // lengths from the curvature field.
        double adaptivity = 0.0;
        // Dihedral angle above which an edge is kept as a crease.
        double sharpEdgeDegrees = 0.0;
        // #230: the preset's feature policy.  sharpEdgeDegrees above only decides
        // which edges are detected; this decides how they are protected.
        FeaturePolicy featurePolicy = FeaturePolicy::Organic;
        // Feature-evaluation crease threshold (--feature-deg); medium creases
        // in [featureDegrees, sharpEdgeDegrees) receive decimation priority.
        double featureDegrees = 0.0;
        // Angle above which adjacent face normals are averaged for smoothing.
        double smoothNormalDegrees = 0.0;
        // Island number, only used to label the debug log lines.
        size_t islandIndex = 0;
        // Accumulated decimation counters; required.
        detail::DecimationStats* decimationStats = nullptr;
        // Accumulated field-build microseconds; required.
        std::atomic<long long>* adaptiveFieldTimeUs = nullptr;
        // Progress across the isotropic remesh, if the run reports progress.
        const ProgressHandler* progressHandler = nullptr;
        // Optional preview snapshots of the mesh before the isotropic remesh.
        std::vector<Vector3>* decimatedVerticesOut = nullptr;
        std::vector<std::vector<size_t>>* decimatedTrianglesOut = nullptr;
        // Optional per-vertex density multiplier from the caller (a painted or
        // imported density field); empty means "no external signal".
        const std::vector<double>* vertexDensityWeights = nullptr;
        // Optional per-triangle material slots, carried through both the
        // decimation and the remesh.
        std::vector<int>* faceMaterialIds = nullptr;
    };

    // The single implementation; the mesh fields and the two required counters
    // are checked in the definition.
    static void resample(const ResampleRequest& request);
    static double calculateMeshArea(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles);
    void packRemeshedUvs();
    detail::AppearanceUv makeAppearanceUv();
    size_t separateCrossingShells();
    void runPostProcessAndMetrics();
    void applySkinTransfer();
    void refreshPostProcessMetrics();
    void refreshFaceGroups();
    void mergeIslandOutputs(std::vector<detail::ParameterizationThread>& parameterizationThreads,
        bool hasFaceMaterials,
        size_t islandTargetFloored,
        size_t budgetEfficiencyClamped);
    void buildPhaseReport(const detail::RemeshTimingSnapshot& timing);
};

} // namespace AutoRemesher

#endif
