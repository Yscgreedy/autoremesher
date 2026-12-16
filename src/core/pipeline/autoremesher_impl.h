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
#ifndef AUTO_REMESHER_AUTO_REMESHER_IMPL_H
#define AUTO_REMESHER_AUTO_REMESHER_IMPL_H

#include <AutoRemesher/AutoRemesher>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace AutoRemesher::detail {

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

struct PreMirrorSnapshot {
    std::vector<Vector3> vertices;
    std::vector<std::vector<size_t>> triangles;
    std::vector<Vector3> vertexNormals;
    std::vector<Vector3> faceCornerNormals;
    std::vector<int> faceMaterials;
    std::vector<int> skinFaceMaterials;
    std::vector<UsageIntent> faceIntents;
    std::vector<double> vertexDensity;
    SkinningData skinning;
    bool active = false;
};

struct StageTime {
    std::string name;
    float order = 0.0f;
    long long microseconds = 0;
};

} // namespace AutoRemesher::detail

namespace AutoRemesher {

// A metadata change does not make the already-fitted cage a raw input again.
struct AutoRemesher::PostProcessKeys {
    unsigned long long geometry = 0;
    unsigned long long groups = 0;
    unsigned long long skin = 0;
    unsigned long long metrics = 0;
};

struct AutoRemesher::Impl {
    struct InputData {
        std::vector<Vector3> vertices;
        std::vector<std::vector<size_t>> triangles;
        std::vector<Vector3> vertexNormals;
        std::vector<Vector3> faceCornerNormals;
        std::vector<double> vertexDensityWeights;
        std::vector<int> faceMaterialIds;
        std::vector<int> faceGroupIds;
        std::vector<UsageIntent> faceIntents;
        SkinningData skinningData;
        std::vector<int> skinningFaceMaterials;
        std::shared_ptr<const SharedPreprocessContext> sharedPreprocess;
        // Cached content signature of vertices/triangles; computed at most once
        // per input state and invalidated wherever the input mesh changes.
        bool inputSignatureKnown = false;
        unsigned long long inputSignature = 0;
    };

    struct CoreConfig {
        double scaling = 0.0;
        size_t targetTriangleCount = 0;
        double adaptivity = 1.0;
        double anisotropy = 1.0;
        double sharpEdgeDegrees = AutoRemesher::m_defaultSharpEdgeDegrees;
        FeaturePolicy featurePolicy = FeaturePolicy::Organic;
        double smoothNormalDegrees = 0.0;
        bool exactTargetQuads = false;
        bool relativePositionTolerance = true;
        double islandAreaFraction = 0.0;
        bool weldPatches = false;
        bool gradedHoleFilling = kDefaultGradedHoleFilling;
        bool projectedHoleCaps = false;
        bool sealClosedInputHoles = kDefaultSealClosedInputHoles;
        bool keepOpenBoundaries = kDefaultKeepOpenBoundaries;
        bool localRemesh = false;
        bool cleanDegenerate = true;
        double maximumAspect = 0.0;
        int coverAttempts = kDefaultCoverAttempts;
        int curlMode = 0;
        bool upsampleSmooth = false;
        int upsampleLevels = kDefaultUpsampleLevels;
        UpsampleMode upsampleMode = UpsampleMode::Loop;
        BudgetCalibration budgetCalibration;
        UsageIntent usageIntent = UsageIntent::Default;
        PreprocessCleanupOptions preprocessCleanup;
        bool reportEnabled = true;
        bool captureDebugSnapshots = false;
        AutoRemesherProgressHandler progressHandler = nullptr;
        void* tag = nullptr;
    };

    struct PostProcessConfig {
        int symmetryAxis = 0;
        std::optional<double> symmetryPlane;
        int symmetryMode = 0; // 0 mirror, 1 check, 2 snap, 3 soft-snap, 4 pre-mirror
        bool symmetryKeepPositive = true;
        double symmetryTolerance = 0.002;
        int twistRelaxIterations = 0;
        double twistRelaxFraction = 0.25;
        bool exportUvs = true;
        bool uvPacking = true;
        size_t uvPackItemFaces = 0;
        std::optional<double> uvPackMargin;
        double uvPaddingPixels = 0.0;
        size_t bakeResolution = 2048;
        bool uvPackByMaterial = false;
        int uvRelaxIterations = 0;
        int uvPackRepairAttempts = 3;
        bool uvSplitSelfOverlap = true;
        double uvOverlapTarget = 1.0;
        double featureDegrees = 35.0;
        bool measureFlow = true;
        bool measureDeviation = false;
        bool transferSkinning = false;
        int maximumBoneInfluences = 4;
        // #106: inverse Catmull-Clark on the finished cage.
        bool subdLimitFit = false;
        int subdLimitFitIterations = kDefaultSubdLimitFitIterations;
        double subdLimitFitDamping = kDefaultSubdLimitFitDamping;
    };

    struct RuntimeState {
        double voxelSize = 0.0;
        bool preMirrorApplied = false;
        double preMirrorPlane = 0.0;
        bool postProcessApplied = false;
        unsigned long long postProcessAppliedFingerprint = 0;
        PostProcessKeys postProcessAppliedKeys;
        bool inputAnalyzed = false;
        // #190: the input cleanup is applied at most once.  --check-only applies
        // it before reporting the repaired topology, and remesh() runs the same
        // function as its first stage, so the flag is what keeps the second call
        // from cleaning an already cleaned mesh and reporting zero.
        bool inputCleanupApplied = false;
        // Appearance-UV layout custody: the fingerprint of the last packed layout,
        // owned by the AppearanceUv module so a repeat finish() is a no-op.
        unsigned long long appearanceUvPackFingerprint = 0;
        bool appearanceUvPackFingerprintValid = false;
        double inputAnalysisMilliseconds = 0.0;
        std::vector<float> threadProgress;
        std::vector<float> threadProgressWeights;
        std::vector<const char*> threadStatus;
        double progressSum = 0.0;
        int reportedPermille = -1;
        std::chrono::steady_clock::time_point lastSlowestScan;
        size_t slowestIsland = (size_t)-1;
        const char* reportedStatus = nullptr;
        mutable std::mutex progressMutex;
        std::mutex stageTimingMutex;
        std::vector<detail::StageTime> stageTimes;
    };

    struct ResultData {
        std::vector<int> remeshedFaceMaterialIds;
        std::vector<int> remeshedFaceGroupIds;
        std::vector<int> remeshedFaceCharts;
        std::vector<Vector3> remeshedVertices;
        std::vector<std::vector<Vector2>> remeshedFaceUvs;
        std::vector<Vector2> remeshedVertexUvs;
        std::vector<std::vector<size_t>> remeshedQuads;
        std::vector<std::array<int, 4>> remeshedVertexJoints;
        std::vector<std::array<double, 4>> remeshedVertexWeights;
        std::vector<std::array<int, 4>> remeshedVertexJoints2;
        std::vector<std::array<double, 4>> remeshedVertexWeights2;
        std::vector<VertexSourceHit> remeshedVertexSourceHits;
        SkinTransferStats skinTransferStats;
        std::vector<Vector3> decimatedVertices;
        std::vector<std::vector<size_t>> decimatedTriangles;
        bool decimated = false;
        std::vector<Vector3> isotropicVertices;
        std::vector<std::vector<size_t>> isotropicTriangles;
        std::vector<std::vector<Vector2>> isotropicTriangleUvs;
        std::vector<std::vector<Vector2>> isotropicOriginalTriangleUvs;
        std::vector<uint8_t> isotropicExtractedConnectionMoved;
        std::vector<Vector3> isotropicSingularVertices;
        std::vector<std::pair<Vector3, Vector3>> isotropicExtractedConnections;
        std::vector<std::string> phaseReport;
        std::vector<PhaseTiming> phaseTimings;
        size_t islandCount = 0;
        double coresBusy = 0.0;
        std::string lastError;
        size_t twistRelaxMoved = 0;
        TopologyStats inputStats;
        TopologyStats outputStats;
        HoleStats holeStats;
        AspectStats aspectStats;
        PatchStats patchStats;
        DiagnosticsStats diagnostics;
        BudgetSummary budgetSummary;
        UpsampleStats upsampleStats;
        UvPackResult uvPackResult;
        SymmetryStats symmetryStats;
        SymmetryCheck symmetryCheck;
        SymmetrySnapStats symmetrySnapStats;
        QualityStats qualityStats;
        MorphStats morphStats;
        FlowStats flowStats;
        DeviationStats deviation;
        PreprocessCleanupStats preprocessCleanupStats;
        SubdLimitFitStats subdLimitFitStats;
    };

    InputData input;
    CoreConfig coreConfig;
    PostProcessConfig postConfig;
    RuntimeState runtime;
    ResultData result;
};

} // namespace AutoRemesher

#endif
