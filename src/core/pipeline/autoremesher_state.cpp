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

// Out-of-line PIMPL lifecycle, setters, and getters for AutoRemesher.

#include <AutoRemesher/AutoRemesher>
#include <core/pipeline/autoremesher_impl.h>

#include <algorithm>
#include <memory>
#include <utility>

namespace AutoRemesher {

AutoRemesher::AutoRemesher(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles)
    : m_impl(std::make_unique<Impl>())
{
    m_impl->input.vertices = vertices;
    m_impl->input.triangles = triangles;
}

void AutoRemesher::configure(const RemeshSettings& settings)
{
    // The order below is the order the CLI's configureRemesher() has always used:
    // shape first, then what may happen to a difficult input, then the output
    // layout, then the measurements. Nothing here reads another setter's state, so
    // the order is a reading aid rather than a dependency.
    setTargetTriangleCount(settings.remesh.targetTriangleCount);
    setScaling(settings.remesh.scaling);
    setGradientAdaptivity(settings.remesh.adaptivity);
    setAnisotropy(settings.remesh.anisotropy);
    setSharpEdgeDegrees(settings.remesh.sharpEdgeDegrees);
    setFeaturePolicy(settings.remesh.featurePolicy);
    setSmoothNormalDegrees(settings.remesh.smoothNormalDegrees);

    setExactTargetQuads(settings.recovery.exactTargetQuads);
    setRelativePositionTolerance(settings.recovery.relativePositionTolerance);
    setIslandAreaFraction(settings.recovery.islandAreaFraction);
    setWeldPatches(settings.recovery.weldPatches);
    setLocalRemesh(settings.recovery.localRemesh);
    setMaximumAspect(settings.recovery.maximumAspect);
    setCleanDegenerate(settings.recovery.cleanDegenerate);
    setCoverAttempts(settings.recovery.coverAttempts);
    setCurlMode(settings.recovery.curlMode);
    if (settings.recovery.gradedHoleFilling)
        setGradedHoleFilling(*settings.recovery.gradedHoleFilling);
    if (settings.recovery.sealClosedInputHoles)
        setSealClosedInputHoles(*settings.recovery.sealClosedInputHoles);
    setProjectedHoleCaps(settings.recovery.projectedHoleCaps);
    setKeepOpenBoundaries(settings.recovery.keepOpenBoundaries);

    setExportUvs(settings.uv.exportUvs);
    setUvPacking(settings.uv.packing);
    setUvPackItemFaces(settings.uv.packItemFaces);
    if (settings.uv.packMargin)
        setUvPackMargin(*settings.uv.packMargin);
    setUvPackByMaterial(settings.uv.packByMaterial);
    setUvPaddingPixels(settings.uv.paddingPixels);
    setBakeResolution(settings.uv.bakeResolution);
    setUvRelaxIterations(settings.uv.relaxIterations);
    setUvPackRepairAttempts(settings.uv.repairAttempts);
    setUvSplitSelfOverlap(settings.uv.splitSelfOverlap);
    setUvOverlapTarget(settings.uv.overlapTarget);
    setFeatureDegrees(settings.uv.featureDegrees);

    setSymmetryAxis(settings.symmetry.axis);
    if (settings.symmetry.plane)
        setSymmetryPlane(*settings.symmetry.plane);
    setSymmetryMode(settings.symmetry.mode);
    setSymmetryKeepPositive(settings.symmetry.keepPositive);
    setSymmetryTolerance(settings.symmetry.tolerance);

    setMeasureFlow(settings.measurement.measureFlow);
    setMeasureDeviation(settings.measurement.measureDeviation);
    setTwistRelaxIterations(settings.measurement.twistRelaxIterations);
    setTwistRelaxStrength(settings.measurement.twistRelaxStrength);
    setSubdLimitFit(settings.measurement.subdLimitFit);
    setSubdLimitFitIterations(settings.measurement.subdLimitFitIterations);
    setSubdLimitFitDamping(settings.measurement.subdLimitFitDamping);
    setReportEnabled(settings.measurement.reportEnabled);
    setCaptureDebugSnapshots(settings.measurement.captureDebugSnapshots);

    setUpsampleSmooth(settings.upsample.smooth);
    setUpsampleLevels(settings.upsample.levels);
    setUpsampleMode(settings.upsample.mode);

    // Only when the caller stated one: an absent calibration already is the
    // library default, and applying it unconditionally would relabel every run's
    // calibration as "caller" (the same reason the CLI guards its setter).
    if (settings.budgetCalibration)
        setBudgetCalibration(*settings.budgetCalibration);

    if (nullptr != settings.progressHandler)
        setProgressHandler(settings.progressHandler);
    setTag(settings.tag);
}

AutoRemesher::~AutoRemesher() = default;
AutoRemesher::AutoRemesher(AutoRemesher&&) noexcept = default;
AutoRemesher& AutoRemesher::operator=(AutoRemesher&&) noexcept = default;

void AutoRemesher::setTargetTriangleCount(size_t targetTriangleCount)
{
    m_impl->coreConfig.targetTriangleCount = targetTriangleCount;
}

void AutoRemesher::setScaling(double scaling)
{
    m_impl->coreConfig.scaling = scaling;
}

void AutoRemesher::setProgressHandler(AutoRemesherProgressHandler progressHandler)
{
    m_impl->coreConfig.progressHandler = progressHandler;
}

void AutoRemesher::setTag(void* tag)
{
    m_impl->coreConfig.tag = tag;
}

void AutoRemesher::setGradientAdaptivity(double adaptivity)
{
    m_impl->coreConfig.adaptivity = adaptivity;
}

void AutoRemesher::setSharpEdgeDegrees(double degrees)
{
    m_impl->coreConfig.sharpEdgeDegrees = degrees;
}

void AutoRemesher::setFeaturePolicy(FeaturePolicy policy)
{
    m_impl->coreConfig.featurePolicy = policy;
}

void AutoRemesher::setAnisotropy(double anisotropy)
{
    m_impl->coreConfig.anisotropy = anisotropy;
}

void AutoRemesher::setSmoothNormalDegrees(double degrees)
{
    m_impl->coreConfig.smoothNormalDegrees = degrees;
}

void AutoRemesher::setVertexDensityWeights(const std::vector<double>& weights)
{
    m_impl->input.vertexDensityWeights = weights;
}

void AutoRemesher::setFaceMaterialIds(const std::vector<int>& materialIds)
{
    m_impl->input.faceMaterialIds = materialIds;
}

void AutoRemesher::setFaceGroupIds(const std::vector<int>& groupIds)
{
    m_impl->input.faceGroupIds = groupIds;
}

void AutoRemesher::setUsageIntent(UsageIntent intent)
{
    m_impl->coreConfig.usageIntent = intent;
}

void AutoRemesher::setSharedPreprocess(std::shared_ptr<const SharedPreprocessContext> context)
{
    m_impl->input.sharedPreprocess = std::move(context);
}

void AutoRemesher::setFaceIntents(const std::vector<UsageIntent>& intents)
{
    m_impl->input.faceIntents = intents;
}

void AutoRemesher::setSkinningData(const SkinningData& skinning)
{
    m_impl->input.skinningData = skinning;
}

void AutoRemesher::setTransferSkinning(bool enabled)
{
    m_impl->postConfig.transferSkinning = enabled;
}

void AutoRemesher::setMaximumBoneInfluences(int influences)
{
    m_impl->postConfig.maximumBoneInfluences = influences;
}

void AutoRemesher::setSkinningFaceMaterials(const std::vector<int>& materialIds)
{
    m_impl->input.skinningFaceMaterials = materialIds;
}

const std::vector<std::array<int, 4>>& AutoRemesher::remeshedVertexJoints() const
{
    return m_impl->result.remeshedVertexJoints;
}

const std::vector<std::array<double, 4>>& AutoRemesher::remeshedVertexWeights() const
{
    return m_impl->result.remeshedVertexWeights;
}

const std::vector<std::array<int, 4>>& AutoRemesher::remeshedVertexJoints2() const
{
    return m_impl->result.remeshedVertexJoints2;
}

const std::vector<std::array<double, 4>>& AutoRemesher::remeshedVertexWeights2() const
{
    return m_impl->result.remeshedVertexWeights2;
}

const SkinTransferStats& AutoRemesher::skinTransferStats() const
{
    return m_impl->result.skinTransferStats;
}

const std::vector<VertexSourceHit>& AutoRemesher::remeshedVertexSourceHits() const
{
    return m_impl->result.remeshedVertexSourceHits;
}

const std::vector<int>& AutoRemesher::remeshedFaceMaterialIds() const
{
    return m_impl->result.remeshedFaceMaterialIds;
}

const std::vector<int>& AutoRemesher::remeshedFaceGroupIds() const
{
    return m_impl->result.remeshedFaceGroupIds;
}

void AutoRemesher::setExactTargetQuads(bool exact)
{
    m_impl->coreConfig.exactTargetQuads = exact;
}

void AutoRemesher::setRelativePositionTolerance(bool relative)
{
    m_impl->coreConfig.relativePositionTolerance = relative;
}

void AutoRemesher::setIslandAreaFraction(double fraction)
{
    m_impl->coreConfig.islandAreaFraction = fraction;
}

void AutoRemesher::setWeldPatches(bool weld)
{
    m_impl->coreConfig.weldPatches = weld;
}

void AutoRemesher::setGradedHoleFilling(bool graded)
{
    m_impl->coreConfig.gradedHoleFilling = graded;
}

void AutoRemesher::setProjectedHoleCaps(bool projected)
{
    m_impl->coreConfig.projectedHoleCaps = projected;
}

void AutoRemesher::setSealClosedInputHoles(bool seal)
{
    m_impl->coreConfig.sealClosedInputHoles = seal;
}

void AutoRemesher::setKeepOpenBoundaries(bool keep)
{
    m_impl->coreConfig.keepOpenBoundaries = keep;
}

void AutoRemesher::setLocalRemesh(bool enabled)
{
    m_impl->coreConfig.localRemesh = enabled;
}

void AutoRemesher::setMaximumAspect(double maximumAspect)
{
    m_impl->coreConfig.maximumAspect = maximumAspect;
}

void AutoRemesher::setCleanDegenerate(bool enabled)
{
    m_impl->coreConfig.cleanDegenerate = enabled;
}

void AutoRemesher::setCoverAttempts(int attempts)
{
    m_impl->coreConfig.coverAttempts = attempts;
}

void AutoRemesher::setCurlMode(int mode)
{
    m_impl->coreConfig.curlMode = mode;
}

void AutoRemesher::setBudgetCalibration(const BudgetCalibration& calibration)
{
    m_impl->coreConfig.budgetCalibration = calibration;
}

const BudgetSummary& AutoRemesher::budgetSummary() const
{
    return m_impl->result.budgetSummary;
}

unsigned long long AutoRemesher::appliedPostProcessFingerprint() const
{
    return m_impl->runtime.postProcessAppliedFingerprint;
}

const std::vector<Vector3>& AutoRemesher::remeshedVertices()
{
    return m_impl->result.remeshedVertices;
}

const std::vector<std::vector<Vector2>>& AutoRemesher::remeshedFaceUvs()
{
    return m_impl->result.remeshedFaceUvs;
}

const std::vector<Vector2>& AutoRemesher::remeshedVertexUvs()
{
    return m_impl->result.remeshedVertexUvs;
}

void AutoRemesher::setExportUvs(bool enabled)
{
    m_impl->postConfig.exportUvs = enabled;
}

void AutoRemesher::setUvPacking(bool enabled)
{
    m_impl->postConfig.uvPacking = enabled;
}

void AutoRemesher::setUvPackItemFaces(size_t faces)
{
    m_impl->postConfig.uvPackItemFaces = faces;
}

void AutoRemesher::setUvPackMargin(double margin)
{
    m_impl->postConfig.uvPackMargin = margin;
}

void AutoRemesher::setUvPackByMaterial(bool enabled)
{
    m_impl->postConfig.uvPackByMaterial = enabled;
}

void AutoRemesher::setUvPaddingPixels(double pixels)
{
    m_impl->postConfig.uvPaddingPixels = pixels > 0.0 ? pixels : 0.0;
}

void AutoRemesher::setBakeResolution(size_t resolution)
{
    m_impl->postConfig.bakeResolution = resolution > 0 ? resolution : 2048;
}

void AutoRemesher::setUvRelaxIterations(int iterations)
{
    m_impl->postConfig.uvRelaxIterations = iterations > 0 ? iterations : 0;
}

void AutoRemesher::setUvPackRepairAttempts(int attempts)
{
    m_impl->postConfig.uvPackRepairAttempts = attempts;
}

void AutoRemesher::setUvSplitSelfOverlap(bool enabled)
{
    m_impl->postConfig.uvSplitSelfOverlap = enabled;
}

void AutoRemesher::setUvOverlapTarget(double percent)
{
    m_impl->postConfig.uvOverlapTarget = percent;
}

void AutoRemesher::setFeatureDegrees(double degrees)
{
    m_impl->postConfig.featureDegrees = degrees;
}

void AutoRemesher::setUpsampleSmooth(bool enabled)
{
    m_impl->coreConfig.upsampleSmooth = enabled;
}

bool AutoRemesher::upsampleSmooth() const
{
    return m_impl->coreConfig.upsampleSmooth;
}

void AutoRemesher::setUpsampleLevels(int levels)
{
    m_impl->coreConfig.upsampleLevels = std::max(0, levels);
}

int AutoRemesher::upsampleLevels() const
{
    return m_impl->coreConfig.upsampleLevels;
}

void AutoRemesher::setUpsampleMode(UpsampleMode mode)
{
    m_impl->coreConfig.upsampleMode = mode;
}

UpsampleMode AutoRemesher::upsampleMode() const
{
    return m_impl->coreConfig.upsampleMode;
}

void AutoRemesher::setInputVertexNormals(const std::vector<Vector3>& normals)
{
    m_impl->input.vertexNormals = normals;
}

void AutoRemesher::setInputFaceCornerNormals(const std::vector<Vector3>& cornerNormals)
{
    m_impl->input.faceCornerNormals = cornerNormals;
}

const UpsampleStats& AutoRemesher::upsampleStats() const
{
    return m_impl->result.upsampleStats;
}

const UvPackResult& AutoRemesher::uvPackResult() const
{
    return m_impl->result.uvPackResult;
}

const std::vector<std::vector<size_t>>& AutoRemesher::remeshedQuads()
{
    return m_impl->result.remeshedQuads;
}

const std::vector<Vector3>& AutoRemesher::decimatedVertices()
{
    return m_impl->result.decimatedVertices;
}

const std::vector<std::vector<size_t>>& AutoRemesher::decimatedTriangles()
{
    return m_impl->result.decimatedTriangles;
}

bool AutoRemesher::decimated()
{
    return m_impl->result.decimated;
}

const std::vector<Vector3>& AutoRemesher::isotropicVertices()
{
    return m_impl->result.isotropicVertices;
}

const std::vector<std::vector<size_t>>& AutoRemesher::isotropicTriangles()
{
    return m_impl->result.isotropicTriangles;
}

const std::vector<uint8_t>& AutoRemesher::isotropicExtractedConnectionMoved()
{
    return m_impl->result.isotropicExtractedConnectionMoved;
}

const std::vector<std::vector<Vector2>>& AutoRemesher::isotropicOriginalTriangleUvs()
{
    return m_impl->result.isotropicOriginalTriangleUvs;
}

const std::vector<std::vector<Vector2>>& AutoRemesher::isotropicTriangleUvs()
{
    return m_impl->result.isotropicTriangleUvs;
}

const std::vector<Vector3>& AutoRemesher::isotropicSingularVertices()
{
    return m_impl->result.isotropicSingularVertices;
}

const std::vector<std::pair<Vector3, Vector3>>& AutoRemesher::isotropicExtractedConnections()
{
    return m_impl->result.isotropicExtractedConnections;
}

const std::vector<std::string>& AutoRemesher::phaseReport()
{
    return m_impl->result.phaseReport;
}

const std::vector<PhaseTiming>& AutoRemesher::phaseTimings() const
{
    return m_impl->result.phaseTimings;
}

const TopologyStats& AutoRemesher::inputStats() const
{
    return m_impl->result.inputStats;
}

const std::vector<Vector3>& AutoRemesher::inputVertices() const
{
    return m_impl->input.vertices;
}

const std::vector<std::vector<size_t>>& AutoRemesher::inputTriangles() const
{
    return m_impl->input.triangles;
}

double AutoRemesher::inputAnalysisMilliseconds() const
{
    return m_impl->runtime.inputAnalysisMilliseconds;
}

const TopologyStats& AutoRemesher::outputStats() const
{
    return m_impl->result.outputStats;
}

size_t AutoRemesher::islandCount() const
{
    return m_impl->result.islandCount;
}

double AutoRemesher::coresBusy() const
{
    return m_impl->result.coresBusy;
}

const HoleStats& AutoRemesher::holeStats() const
{
    return m_impl->result.holeStats;
}

const AspectStats& AutoRemesher::aspectStats() const
{
    return m_impl->result.aspectStats;
}

const PatchStats& AutoRemesher::patchStats() const
{
    return m_impl->result.patchStats;
}

const DiagnosticsStats& AutoRemesher::diagnostics() const
{
    return m_impl->result.diagnostics;
}

const std::string& AutoRemesher::lastError() const
{
    return m_impl->result.lastError;
}

void AutoRemesher::setSymmetryAxis(int axis)
{
    m_impl->postConfig.symmetryAxis = axis;
}

void AutoRemesher::setSymmetryTolerance(double fraction)
{
    m_impl->postConfig.symmetryTolerance = fraction;
}

void AutoRemesher::setSymmetryPlane(double offset)
{
    m_impl->postConfig.symmetryPlane = offset;
}

void AutoRemesher::setSymmetryMode(int mode)
{
    m_impl->postConfig.symmetryMode = mode;
}

void AutoRemesher::setSymmetryKeepPositive(bool keepPositive)
{
    m_impl->postConfig.symmetryKeepPositive = keepPositive;
}

const SymmetryStats& AutoRemesher::symmetryStats() const
{
    return m_impl->result.symmetryStats;
}

const SymmetryCheck& AutoRemesher::symmetryCheck() const
{
    return m_impl->result.symmetryCheck;
}

const SymmetrySnapStats& AutoRemesher::symmetrySnapStats() const
{
    return m_impl->result.symmetrySnapStats;
}

const QualityStats& AutoRemesher::qualityStats() const
{
    return m_impl->result.qualityStats;
}

const MorphStats& AutoRemesher::morphStats() const
{
    return m_impl->result.morphStats;
}

const FlowStats& AutoRemesher::flowStats() const
{
    return m_impl->result.flowStats;
}

void AutoRemesher::setMeasureFlow(bool enabled)
{
    m_impl->postConfig.measureFlow = enabled;
}

void AutoRemesher::setTwistRelaxIterations(int iterations)
{
    m_impl->postConfig.twistRelaxIterations = iterations;
}

void AutoRemesher::setTwistRelaxStrength(double fraction)
{
    m_impl->postConfig.twistRelaxFraction = fraction;
}

void AutoRemesher::setSubdLimitFit(bool enabled)
{
    m_impl->postConfig.subdLimitFit = enabled;
}

void AutoRemesher::setSubdLimitFitIterations(int iterations)
{
    // The library clamps instead of refusing: the CLI validates what it accepts, and
    // a caller embedding the library gets the documented range rather than a mesh
    // that took ten minutes to fit.
    m_impl->postConfig.subdLimitFitIterations = std::clamp(iterations, 1, 16);
}

void AutoRemesher::setSubdLimitFitDamping(double fraction)
{
    // Above 1 the Jacobi iteration overshoots at high valence; at 0 nothing moves.
    m_impl->postConfig.subdLimitFitDamping = std::clamp(fraction, 0.05, 1.0);
}

const SubdLimitFitStats& AutoRemesher::subdLimitFitStats() const
{
    return m_impl->result.subdLimitFitStats;
}

size_t AutoRemesher::twistRelaxMoved() const
{
    return m_impl->result.twistRelaxMoved;
}

void AutoRemesher::setMeasureDeviation(bool enabled)
{
    m_impl->postConfig.measureDeviation = enabled;
}

const DeviationStats& AutoRemesher::deviationStats() const
{
    return m_impl->result.deviation;
}

void AutoRemesher::setReportEnabled(bool enabled)
{
    m_impl->coreConfig.reportEnabled = enabled;
}

void AutoRemesher::setCaptureDebugSnapshots(bool enabled)
{
    m_impl->coreConfig.captureDebugSnapshots = enabled;
}

bool AutoRemesher::captureDebugSnapshots() const
{
    return m_impl->coreConfig.captureDebugSnapshots;
}

void AutoRemesher::setRemoveDebrisRatio(double ratio)
{
    m_impl->coreConfig.preprocessCleanup.removeDebrisRatio = std::clamp(ratio, 0.0, 1.0);
}

void AutoRemesher::setMinIslandFaces(size_t faces)
{
    m_impl->coreConfig.preprocessCleanup.minIslandFaces = faces;
}

void AutoRemesher::setAutoFixWinding(bool enabled)
{
    m_impl->coreConfig.preprocessCleanup.autoFixWinding = enabled;
}

void AutoRemesher::setFillSmallHoles(size_t maxEdges)
{
    m_impl->coreConfig.preprocessCleanup.fillSmallHolesMaxEdges = maxEdges;
}

void AutoRemesher::setStitchCracksTolerance(double fraction)
{
    m_impl->coreConfig.preprocessCleanup.stitchCracksTolerance = std::clamp(fraction, 0.0, 0.5);
}

void AutoRemesher::setRepairNonManifoldEdges(bool enabled)
{
    m_impl->coreConfig.preprocessCleanup.repairNonManifoldEdges = enabled;
}

void AutoRemesher::setSimplifyGenus(bool enabled)
{
    m_impl->coreConfig.preprocessCleanup.tunnelPlug.simplifyGenus = enabled;
}

void AutoRemesher::setGenusVoxelScale(double scale)
{
    // A voxel edge below a quarter of the median triangle edge cannot resolve
    // anything the sealing radius still reaches, and one above four stops being a
    // local edit, so both ends are clamped rather than accepted.
    m_impl->coreConfig.preprocessCleanup.tunnelPlug.voxelScale = std::clamp(scale, 0.25, 4.0);
}

void AutoRemesher::setGenusSealRadius(size_t cells)
{
    m_impl->coreConfig.preprocessCleanup.tunnelPlug.sealRadius = std::clamp<size_t>(cells, 1, 8);
}

const PreprocessCleanupStats& AutoRemesher::preprocessCleanupStats() const
{
    return m_impl->result.preprocessCleanupStats;
}

void AutoRemesher::transformRemeshedVertices(const std::array<double, 16>& m)
{
    for (Vector3& v : m_impl->result.remeshedVertices) {
        const double x = v.x();
        const double y = v.y();
        const double z = v.z();
        v.setX(m[0] * x + m[1] * y + m[2] * z + m[3]);
        v.setY(m[4] * x + m[5] * y + m[6] * z + m[7]);
        v.setZ(m[8] * x + m[9] * y + m[10] * z + m[11]);
    }
}

void AutoRemesher::refreshBudgetSummary()
{
    if (!m_impl->result.budgetSummary.present)
        return;
    // actual/measured/error are a pure function of the current quads, so calling
    // this twice (remesh then finalize) is safe and keeps the numbers describing
    // the mesh that will be delivered rather than the one that came out first.
    m_impl->result.budgetSummary.actual = m_impl->result.remeshedQuads.size();
    m_impl->result.budgetSummary.measuredEfficiency = m_impl->result.budgetSummary.predicted > 0
        ? (double)m_impl->result.budgetSummary.actual / (double)m_impl->result.budgetSummary.predicted
        : 0.0;
    m_impl->result.budgetSummary.errorPct = m_impl->result.budgetSummary.requested > 0
        ? ((double)m_impl->result.budgetSummary.actual - (double)m_impl->result.budgetSummary.requested)
            / (double)m_impl->result.budgetSummary.requested * 100.0
        : 0.0;
    // The two halves measuredEfficiency mixes: extraction yield, then post-work.
    m_impl->result.budgetSummary.qexYield = m_impl->result.budgetSummary.predicted > 0 ? (double)m_impl->result.budgetSummary.extracted / (double)m_impl->result.budgetSummary.predicted : 0.0;
    m_impl->result.budgetSummary.postGain = m_impl->result.budgetSummary.extracted > 0 ? (double)m_impl->result.budgetSummary.actual / (double)m_impl->result.budgetSummary.extracted : 0.0;
    m_impl->result.budgetSummary.holesFacesAdded = m_impl->result.holeStats.facesAdded;
    m_impl->result.budgetSummary.mirrorFacesAdded = m_impl->result.symmetryStats.mirroredFaces;
    m_impl->result.budgetSummary.actualIncludesHoleFaces = m_impl->result.budgetSummary.holesFacesAdded > 0;
    m_impl->result.budgetSummary.actualIncludesMirrorFaces = m_impl->result.budgetSummary.mirrorFacesAdded > 0;
}

} // namespace AutoRemesher
