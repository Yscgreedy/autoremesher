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

// Preparation passes of the pipeline: the measurements the cover depends on
// (average edge length, mesh area, voxel size), the decimation that keeps a dense
// input affordable, the resampling that brings it to the target density, and the
// progress plumbing the stages report through.

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/IsotropicRemesher>
#include <AutoRemesher/MeshSeparator>
#include <AutoRemesher/MeshSymmetry>
#include <algorithm>
#include <bit>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <core/base/logging.h>
#include <core/pipeline/autoremesher_impl.h>
#include <core/pipeline/autoremesher_internal.h>
#include <cstdint>
#include <limits>
#include <meshoptimizer.h>
#include <numbers>
#include <numeric>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <sstream>
#include <type_traits>
#include <utility>
#include <vector>

namespace AutoRemesher {

namespace {
    // Simpler-than-voxel islands are decimated by this factor before resampling.
    constexpr double decimateTargetRatio = 4.0;

    void mixSignatureWord(unsigned long long& hash, unsigned long long value)
    {
        for (int byte = 0; byte < 8; ++byte) {
            hash ^= (value >> (byte * 8)) & 0xffull;
            hash *= 1099511628211ull;
        }
    }
} // namespace

unsigned long long SharedPreprocessContext::computeInputSignature(
    const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles)
{
    unsigned long long hash = 1469598103934665603ull;
    mixSignatureWord(hash, static_cast<unsigned long long>(vertices.size()));
    for (const Vector3& vertex : vertices) {
        const double components[3] = { vertex.x(), vertex.y(), vertex.z() };
        for (const double component : components) {
            static_assert(sizeof(unsigned long long) == sizeof(component));
            static_assert(std::is_trivially_copyable_v<double>);
            mixSignatureWord(hash, std::bit_cast<unsigned long long>(component));
        }
    }
    mixSignatureWord(hash, static_cast<unsigned long long>(triangles.size()));
    for (const std::vector<size_t>& triangle : triangles) {
        mixSignatureWord(hash, static_cast<unsigned long long>(triangle.size()));
        for (const size_t index : triangle)
            mixSignatureWord(hash, static_cast<unsigned long long>(index));
    }
    return hash;
}

double AutoRemesher::calculateAverageEdgeLength(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces)
{
    double sumOfLength = 0.0;
    size_t edgeCount = 0;
    for (const auto& face : faces) {
        for (size_t i = 0; i < face.size(); ++i) {
            size_t j = (i + 1) % face.size();
            sumOfLength += (vertices[face[i]] - vertices[face[j]]).length();
            ++edgeCount;
        }
    }
    if (0 == edgeCount)
        return 0.0;
    return sumOfLength / edgeCount;
}

std::shared_ptr<const SharedPreprocessContext> AutoRemesher::buildSharedPreprocess(
    const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles,
    bool buildSkinIndex)
{
    if (vertices.empty() || triangles.empty())
        return nullptr;
    auto context = std::make_shared<SharedPreprocessContext>();
    context->sourceVertexCount = vertices.size();
    context->sourceTriangleCount = triangles.size();
    context->inputSignature = SharedPreprocessContext::computeInputSignature(vertices, triangles);
    context->meshArea = detail::meshArea(vertices, triangles);
    context->inputStats = analyzeTopology(vertices, triangles);
    if (!MeshSeparator::splitToIslandsFlat(triangles, context->islands)) {
        // Beyond 2^32 vertices the flat form cannot hold the indices; the nested
        // split is the reference and flattenIslandSet converts it back.
        std::vector<std::vector<std::vector<size_t>>> nestedIslands;
        MeshSeparator::splitToIslands(triangles, nestedIslands);
        if (!detail::flattenIslandSet(nestedIslands, &context->islands))
            return nullptr;
    }
    if (buildSkinIndex)
        context->skinIndex = SkinTransfer::buildIndex(vertices, triangles);
    return context;
}

bool AutoRemesher::hasValidSharedPreprocess() const
{
    auto& input = m_impl->input;
    if (!input.sharedPreprocess || m_impl->runtime.preMirrorApplied)
        return false;
    if (!input.inputSignatureKnown) {
        input.inputSignature = SharedPreprocessContext::computeInputSignature(input.vertices, input.triangles);
        input.inputSignatureKnown = true;
    }
    return input.sharedPreprocess->isValidFor(input.vertices, input.triangles, input.inputSignature);
}

void AutoRemesher::runInputCleanup()
{
    // Idempotent: --check-only asks the CLI to apply the cleanup before it reports
    // the repaired topology, and remesh() then runs it again as its first stage.
    // The second call must be a no-op, not a second pass over the already cleaned
    // mesh that would blank the stats the report prints.
    if (m_impl->runtime.inputCleanupApplied)
        return;
    m_impl->result.preprocessCleanupStats = PreprocessCleanupStats {};
    if (!m_impl->coreConfig.preprocessCleanup.active())
        return;
    const size_t origTriCount = m_impl->input.triangles.size();
    const size_t origVertexCount = m_impl->input.vertices.size();
    std::vector<size_t> sourceFaces;
    std::vector<size_t> sourceVertices;
    const PreprocessCleanupStats stats = MeshSeparator::cleanupTriangles(
        m_impl->input.vertices, m_impl->input.triangles,
        m_impl->coreConfig.preprocessCleanup, &sourceFaces, &sourceVertices);
    m_impl->result.preprocessCleanupStats = stats;
    m_impl->runtime.inputCleanupApplied = true;
    // cleanupTriangles may rewrite the mesh even when it reports no stats.
    m_impl->input.inputSignatureKnown = false;
    if (!stats.any())
        return;

    const auto remapFaceAttr = [&](auto& vec, auto defaultVal) {
        if (vec.size() != origTriCount)
            return;
        using T = typename std::decay_t<decltype(vec)>::value_type;
        std::vector<T> remapped;
        remapped.reserve(sourceFaces.size());
        for (const size_t src : sourceFaces)
            remapped.push_back(src < vec.size() ? vec[src] : defaultVal);
        vec = std::move(remapped);
    };
    remapFaceAttr(m_impl->input.faceMaterialIds, -1);
    remapFaceAttr(m_impl->input.faceGroupIds, -1);
    remapFaceAttr(m_impl->input.skinningFaceMaterials, -1);
    remapFaceAttr(m_impl->input.faceIntents, UsageIntent::Default);
    if (m_impl->input.faceCornerNormals.size() == origTriCount * 3)
        m_impl->input.faceCornerNormals.clear();
    // The stitch compacts the vertex list, so the per-vertex channels follow it.
    // A block that does not cover the source list is cleared rather than silently
    // misaligned: a stale normal on the wrong vertex is worse than none.
    if (sourceVertices.size() != origVertexCount) {
        const auto remapVertexAttr = [&](auto& vec) {
            if (vec.size() != origVertexCount) {
                if (!vec.empty())
                    vec.clear();
                return;
            }
            using T = typename std::decay_t<decltype(vec)>::value_type;
            std::vector<T> remapped;
            remapped.reserve(sourceVertices.size());
            for (const size_t src : sourceVertices)
                remapped.push_back(src < vec.size() ? vec[src] : T {});
            vec = std::move(remapped);
        };
        remapVertexAttr(m_impl->input.vertexNormals);
        remapVertexAttr(m_impl->input.vertexDensityWeights);
        if (m_impl->input.skinningData.valid(origVertexCount)) {
            // Joints are array<int,4> and weights are array<double,4>, so the two
            // blocks are compacted by their own element type rather than through a
            // common one that would not convert.
            const auto compactBlock = [&](auto* block) {
                if (nullptr == block || block->size() != origVertexCount) {
                    if (nullptr != block)
                        block->clear();
                    return;
                }
                using Block = typename std::decay_t<decltype(*block)>;
                using Entry = typename Block::value_type;
                Block compacted;
                compacted.reserve(sourceVertices.size());
                for (const size_t src : sourceVertices)
                    compacted.push_back(src < block->size() ? (*block)[src] : Entry {});
                *block = std::move(compacted);
            };
            compactBlock(&m_impl->input.skinningData.vertexJoints);
            compactBlock(&m_impl->input.skinningData.vertexWeights);
            compactBlock(&m_impl->input.skinningData.vertexJoints2);
            compactBlock(&m_impl->input.skinningData.vertexWeights2);
        }
    }
    m_impl->input.sharedPreprocess.reset();
    m_impl->runtime.inputAnalyzed = false;
}

void AutoRemesher::applyInputCleanup()
{
    runInputCleanup();
}

void AutoRemesher::preparePreMirror(detail::PreMirrorSnapshot* snapshot)
{
    m_impl->runtime.preMirrorApplied = false;
    m_impl->runtime.preMirrorPlane = m_impl->postConfig.symmetryPlane.value_or(0.0);
    if (nullptr == snapshot || 4 != m_impl->postConfig.symmetryMode || m_impl->postConfig.symmetryAxis < 1 || m_impl->postConfig.symmetryAxis > 3 || m_impl->input.vertices.empty())
        return;

    double prePlane = m_impl->postConfig.symmetryPlane.value_or(0.0);
    if (!m_impl->postConfig.symmetryPlane.has_value()) {
        Vector3 mn = m_impl->input.vertices[0];
        Vector3 mx = m_impl->input.vertices[0];
        for (const auto& v : m_impl->input.vertices) {
            for (int k = 0; k < 3; ++k) {
                mn[k] = std::min(mn[k], v[k]);
                mx[k] = std::max(mx[k], v[k]);
            }
        }
        const double diag = (mx - mn).length();
        const double tol = std::max(1e-12, m_impl->postConfig.symmetryTolerance * (diag > 0.0 ? diag : 1.0));
        const SymmetryCheck est = evaluateSymmetry(m_impl->input.vertices, m_impl->input.triangles, m_impl->postConfig.symmetryAxis, 0.0, true, tol);
        if (est.consideredVertices > 0 && est.planeEstimated) {
            const SymmetryCheck chk = evaluateSymmetry(m_impl->input.vertices, m_impl->input.triangles, m_impl->postConfig.symmetryAxis, est.plane, false, tol);
            if (chk.matchPct >= 80.0) {
                prePlane = est.plane;
                if (std::fabs(prePlane) <= 1e-12 * std::max(1.0, diag))
                    prePlane = 0.0;
            }
        }
    }
    HalfMeshClipResult half = clipTrianglesToHalf(
        m_impl->input.vertices,
        m_impl->input.triangles,
        m_impl->postConfig.symmetryAxis,
        prePlane,
        m_impl->postConfig.symmetryTolerance,
        m_impl->postConfig.symmetryKeepPositive,
        m_impl->input.faceMaterialIds.size() == m_impl->input.triangles.size() ? &m_impl->input.faceMaterialIds : nullptr,
        m_impl->input.skinningFaceMaterials.size() == m_impl->input.triangles.size() ? &m_impl->input.skinningFaceMaterials : nullptr,
        m_impl->input.vertexDensityWeights.size() == m_impl->input.vertices.size() ? &m_impl->input.vertexDensityWeights : nullptr,
        m_impl->input.skinningData.valid(m_impl->input.vertices.size()) ? &m_impl->input.skinningData : nullptr,
        m_impl->input.faceIntents.size() == m_impl->input.triangles.size() ? &m_impl->input.faceIntents : nullptr);
    if (half.valid) {
        snapshot->vertices.swap(m_impl->input.vertices);
        snapshot->triangles.swap(m_impl->input.triangles);
        snapshot->vertexNormals.swap(m_impl->input.vertexNormals);
        snapshot->faceCornerNormals.swap(m_impl->input.faceCornerNormals);
        snapshot->faceMaterials.swap(m_impl->input.faceMaterialIds);
        snapshot->skinFaceMaterials.swap(m_impl->input.skinningFaceMaterials);
        snapshot->faceIntents.swap(m_impl->input.faceIntents);
        snapshot->vertexDensity.swap(m_impl->input.vertexDensityWeights);
        std::swap(snapshot->skinning, m_impl->input.skinningData);
        m_impl->input.vertices = std::move(half.vertices);
        m_impl->input.triangles = std::move(half.triangles);
        m_impl->input.vertexNormals.clear();
        m_impl->input.faceCornerNormals.clear();
        m_impl->input.faceMaterialIds = std::move(half.faceMaterials);
        m_impl->input.skinningFaceMaterials = std::move(half.skinningFaceMaterials);
        m_impl->input.faceIntents = std::move(half.faceIntents);
        m_impl->input.vertexDensityWeights = std::move(half.vertexDensityWeights);
        m_impl->input.skinningData = std::move(half.skinning);
        snapshot->active = true;
        m_impl->runtime.preMirrorApplied = true;
        m_impl->runtime.preMirrorPlane = prePlane;
        m_impl->input.inputSignatureKnown = false;
    }
}

void AutoRemesher::restorePreMirror(detail::PreMirrorSnapshot* snapshot)
{
    if (nullptr == snapshot || !snapshot->active)
        return;
    m_impl->input.vertices.swap(snapshot->vertices);
    m_impl->input.triangles.swap(snapshot->triangles);
    m_impl->input.vertexNormals.swap(snapshot->vertexNormals);
    m_impl->input.faceCornerNormals.swap(snapshot->faceCornerNormals);
    m_impl->input.faceMaterialIds.swap(snapshot->faceMaterials);
    m_impl->input.skinningFaceMaterials.swap(snapshot->skinFaceMaterials);
    m_impl->input.faceIntents.swap(snapshot->faceIntents);
    m_impl->input.vertexDensityWeights.swap(snapshot->vertexDensity);
    std::swap(m_impl->input.skinningData, snapshot->skinning);
    snapshot->active = false;
    m_impl->input.inputSignatureKnown = false;
}

void AutoRemesher::initializeVoxelSize()
{
    double area = (hasValidSharedPreprocess() && m_impl->input.sharedPreprocess->meshArea > 0.0)
        ? m_impl->input.sharedPreprocess->meshArea
        : calculateMeshArea(m_impl->input.vertices, m_impl->input.triangles);
    double triangleArea = area / m_impl->coreConfig.targetTriangleCount;
    m_impl->runtime.voxelSize = std::sqrt(triangleArea / detail::kEquilateralTriangleAreaFactor);
#if AUTO_REMESHER_DEBUG
    {
        std::ostringstream message;
        message << "Area: " << area << " voxelSize: " << m_impl->runtime.voxelSize;
        Log::write(Log::Debug, message.str());
    }
#endif
}

double AutoRemesher::calculateMeshArea(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles)
{
    return detail::meshArea(vertices, triangles);
}

bool AutoRemesher::decimateIfTooDense(std::vector<Vector3>& vertices,
    std::vector<std::vector<size_t>>& triangles,
    double voxelSize,
    double sharpEdgeDegrees,
    [[maybe_unused]] size_t islandIndex,
    detail::DecimationStats* stats,
    const std::vector<int>* faceMaterialIds,
    double featureDegrees,
    FeaturePolicy featurePolicy)
{
    if (nullptr != stats)
        ++stats->islandsConsidered;

    if (vertices.empty() || triangles.empty() || voxelSize <= 0.0)
        return false;

    if (vertices.size() > (size_t)std::numeric_limits<unsigned int>::max())
        return false;

    const double islandTargetTriangleCount = detail::estimateIslandTargetTriangles(
        vertices, triangles, voxelSize);
    if (islandTargetTriangleCount < 1.0)
        return false;

    if ((double)triangles.size() < islandTargetTriangleCount * detail::decimateTriggerRatio)
        return false;

    const size_t decimateTriangleCount = (size_t)(islandTargetTriangleCount * decimateTargetRatio);

    std::vector<unsigned int> indices;
    indices.reserve(triangles.size() * 3);
    for (const auto& triangle : triangles) {
        if (3 != triangle.size())
            return false;
        for (size_t i = 0; i < 3; ++i)
            indices.push_back((unsigned int)triangle[i]);
    }

    Vector3 lowerBound = vertices.front();
    Vector3 upperBound = vertices.front();
    for (const auto& position : vertices) {
        for (size_t i = 0; i < 3; ++i) {
            lowerBound[i] = std::min(lowerBound[i], position[i]);
            upperBound[i] = std::max(upperBound[i], position[i]);
        }
    }
    const Vector3 center = (lowerBound + upperBound) * 0.5;

    std::vector<float> positions;
    positions.reserve(vertices.size() * 3);
    for (const auto& position : vertices) {
        positions.push_back((float)(position.x() - center.x()));
        positions.push_back((float)(position.y() - center.y()));
        positions.push_back((float)(position.z() - center.z()));
    }

    std::vector<unsigned int> remap(vertices.size());
    const size_t weldedVertexCount = meshopt_generateVertexRemap(remap.data(),
        indices.data(), indices.size(),
        positions.data(), vertices.size(), sizeof(float) * 3);
    std::vector<Vector3> weldedVertices(weldedVertexCount);
    std::vector<float> weldedPositions(weldedVertexCount * 3);
    meshopt_remapIndexBuffer(indices.data(), indices.data(), indices.size(), remap.data());
    meshopt_remapVertexBuffer(weldedPositions.data(), positions.data(),
        vertices.size(), sizeof(float) * 3, remap.data());
    std::vector<float>().swap(positions);
    for (size_t i = 0; i < vertices.size(); ++i) {
        if (~0u != remap[i])
            weldedVertices[remap[i]] = vertices[i];
    }
    std::vector<unsigned int>().swap(remap);

    std::vector<unsigned char> vertexLock(weldedVertexCount, 0);
    const double effectiveSharpDegrees = sharpEdgeDegrees > 0.0 ? sharpEdgeDegrees : 0.0;
    const double effectiveFeatureDegrees = featureDegrees > 0.0 ? featureDegrees : 0.0;
    const bool hardSurfaceMode = effectiveSharpDegrees > 0.0 && isHardSurface(featurePolicy);
    const double mediumCreaseRadians = (hardSurfaceMode || effectiveSharpDegrees <= 0.0)
        ? effectiveFeatureDegrees * (std::numbers::pi / 180.0)
        : 0.0;
    detail::markSharpEdgeVertices(weldedVertices, indices,
        effectiveSharpDegrees * (std::numbers::pi / 180.0), vertexLock, faceMaterialIds,
        mediumCreaseRadians, hardSurfaceMode);

    const double maxExtent = std::max({ upperBound.x() - lowerBound.x(),
        upperBound.y() - lowerBound.y(),
        upperBound.z() - lowerBound.z() });
    const float targetError = static_cast<float>(
        std::clamp(0.25 * voxelSize / std::max(1e-9, maxExtent), 1e-4, 0.02));

    const size_t inputIndexCount = indices.size();
    std::vector<unsigned int> decimated(inputIndexCount);
    [[maybe_unused]] float resultError = 0.0f;
    const unsigned int simplifyOptions = hardSurfaceMode
        ? (meshopt_SimplifyRegularize | meshopt_SimplifyLockBorder)
        : meshopt_SimplifyRegularize;
    decimated.resize(meshopt_simplifyWithAttributes(decimated.data(),
        indices.data(), inputIndexCount,
        weldedPositions.data(), weldedVertexCount, sizeof(float) * 3,
        nullptr, 0, nullptr, 0,
        vertexLock.empty() ? nullptr : vertexLock.data(),
        decimateTriangleCount * 3, targetError, simplifyOptions, &resultError));
    std::vector<unsigned int>().swap(indices);
    std::vector<float>().swap(weldedPositions);
    std::vector<unsigned char>().swap(vertexLock);

    if (decimated.size() < 3 || decimated.size() >= inputIndexCount)
        return false;

    std::vector<size_t> outputIndexOfWelded(weldedVertexCount, std::numeric_limits<size_t>::max());
    std::vector<Vector3> decimatedVertices;
    std::vector<std::vector<size_t>> decimatedTriangles;
    decimatedTriangles.reserve(decimated.size() / 3);
    for (size_t i = 0; i + 2 < decimated.size(); i += 3) {
        std::vector<size_t> triangle(3);
        for (size_t j = 0; j < 3; ++j) {
            const unsigned int weldedIndex = decimated[i + j];
            if (std::numeric_limits<size_t>::max() == outputIndexOfWelded[weldedIndex]) {
                outputIndexOfWelded[weldedIndex] = decimatedVertices.size();
                decimatedVertices.push_back(weldedVertices[weldedIndex]);
            }
            triangle[j] = outputIndexOfWelded[weldedIndex];
        }
        decimatedTriangles.push_back(triangle);
    }

    if (nullptr != stats) {
        ++stats->islandsDecimated;
        stats->trianglesBefore += triangles.size();
        stats->trianglesAfter += decimatedTriangles.size();
    }

#if AUTO_REMESHER_DEBUG
    {
        std::ostringstream message;
        message << "Island[" << islandIndex << "]: Decimated " << triangles.size()
                << " triangles to " << decimatedTriangles.size()
                << " (target " << decimateTriangleCount
                << ", island target " << (size_t)islandTargetTriangleCount
                << "), normalized error: " << resultError;
        Log::write(Log::Debug, message.str());
    }
#endif

    vertices = std::move(decimatedVertices);
    triangles = std::move(decimatedTriangles);
    return true;
}

void AutoRemesher::resample(const ResampleRequest& request)
{
    // The request is unpacked once here so the body below can keep working with
    // parameter names instead of field accesses.
    if (nullptr == request.vertices || nullptr == request.triangles)
        return;
    std::vector<Vector3>& vertices = *request.vertices;
    std::vector<std::vector<size_t>>& triangles = *request.triangles;
    const double voxelSize = request.voxelSize;
    const double adaptivity = request.adaptivity;
    const double sharpEdgeDegrees = request.sharpEdgeDegrees;
    const FeaturePolicy featurePolicy = request.featurePolicy;
    const double featureDegrees = request.featureDegrees;
    const double smoothNormalDegrees = request.smoothNormalDegrees;
    const size_t islandIndex = request.islandIndex;
    detail::DecimationStats* const decimationStats = request.decimationStats;
    std::atomic<long long>* const adaptiveFieldTimeUs = request.adaptiveFieldTimeUs;
    const ProgressHandler* const progressHandler = request.progressHandler;
    std::vector<Vector3>* const decimatedVerticesOut = request.decimatedVerticesOut;
    std::vector<std::vector<size_t>>* const decimatedTrianglesOut = request.decimatedTrianglesOut;
    const std::vector<double>* const vertexDensityWeights = request.vertexDensityWeights;
    std::vector<int>* const faceMaterialIds = request.faceMaterialIds;

    const bool hasExternalDensity = nullptr != vertexDensityWeights
        && vertexDensityWeights->size() == vertices.size()
        && !vertexDensityWeights->empty();
    const bool hasFaceMaterials = nullptr != faceMaterialIds
        && faceMaterialIds->size() == triangles.size()
        && !faceMaterialIds->empty();
    std::vector<Vector3> preDecimateVertices;
    std::vector<std::vector<size_t>> preDecimateTriangles;
    if (hasExternalDensity || hasFaceMaterials)
        preDecimateVertices = vertices;
    if (hasFaceMaterials)
        preDecimateTriangles = triangles;

    auto t_decimateStart = std::chrono::high_resolution_clock::now();
    const bool didDecimate = decimateIfTooDense(vertices, triangles, voxelSize, sharpEdgeDegrees,
        islandIndex, decimationStats, hasFaceMaterials ? faceMaterialIds : nullptr, featureDegrees, featurePolicy);
    if (nullptr != decimationStats) {
        decimationStats->timeUs += std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::high_resolution_clock::now() - t_decimateStart)
                                       .count();
    }

    if (nullptr != decimatedVerticesOut)
        *decimatedVerticesOut = vertices;
    if (nullptr != decimatedTrianglesOut)
        *decimatedTrianglesOut = triangles;

    if (hasFaceMaterials && didDecimate) {
        *faceMaterialIds = detail::mapFaceMaterialsToCentroids(
            preDecimateVertices, preDecimateTriangles, *faceMaterialIds,
            vertices, triangles, voxelSize);
    }

    std::vector<double> activeExternalDensity;
    if (hasExternalDensity) {
        if (didDecimate)
            activeExternalDensity = detail::mapVertexDensityToPoints(preDecimateVertices, *vertexDensityWeights, vertices, voxelSize);
        else
            activeExternalDensity = *vertexDensityWeights;
    }
    std::vector<Vector3>().swap(preDecimateVertices);
    std::vector<std::vector<size_t>>().swap(preDecimateTriangles);

    auto t_fieldStart = std::chrono::high_resolution_clock::now();
    std::vector<double> vertexTargetLengths;
    if ((adaptivity > 0.0 || hasExternalDensity) && !vertices.empty()) {
        // Keep Stage 1 isotropic conditioning mild so triangle quality and matrix
        // conditioning remain healthy; Stage 3's smoothed scaling drives stronger
        // adaptive density variation.
        const double minRatio = hasExternalDensity ? 0.5 : 0.6;
        const double maxRatio = hasExternalDensity ? 2.0 : 1.5;
        const double epsilon = 1e-12;

        // Do not add face normals directly from parallel workers: adjacent
        // faces write to the same vertex.  Compute faces in parallel, then do
        // the small accumulation pass serially.
        std::vector<Vector3> faceNormals(triangles.size());
        std::vector<double> faceAreas(triangles.size(), 0.0);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, triangles.size()),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t i = range.begin(); i != range.end(); ++i) {
                    const auto& tri = triangles[i];
                    faceAreas[i] = Vector3::area(
                        vertices[tri[0]], vertices[tri[1]], vertices[tri[2]]);
                    if (faceAreas[i] > epsilon)
                        faceNormals[i] = Vector3::normal(
                            vertices[tri[0]], vertices[tri[1]], vertices[tri[2]]);
                }
            });

        std::vector<double> importance(vertices.size(), 1.0);
        bool haveImportanceSignal = hasExternalDensity;
        if (adaptivity > 0.0) {
            std::vector<Vector3> normals(vertices.size());
            std::vector<std::vector<size_t>> neighbors(vertices.size());
            for (size_t i = 0; i < triangles.size(); ++i) {
                const auto& tri = triangles[i];
                if (faceAreas[i] <= epsilon)
                    continue;
                const Vector3 weightedNormal = faceNormals[i] * faceAreas[i];
                for (size_t j = 0; j < 3; ++j) {
                    normals[tri[j]] += weightedNormal;
                    neighbors[tri[j]].push_back(tri[(j + 1) % 3]);
                    neighbors[tri[j]].push_back(tri[(j + 2) % 3]);
                }
            }
            tbb::parallel_for(tbb::blocked_range<size_t>(0, normals.size()),
                [&](const tbb::blocked_range<size_t>& range) {
                    for (size_t i = range.begin(); i != range.end(); ++i) {
                        normals[i].normalize();
                        auto& ring = neighbors[i];
                        std::sort(ring.begin(), ring.end());
                        ring.erase(std::unique(ring.begin(), ring.end()), ring.end());
                    }
                });

            // Mean normal variation per unit length is less sensitive to a single
            // bad triangle than a maximum-one-ring estimate would be.
            std::vector<double> vertexCurvature(vertices.size(), 0.0);
            tbb::parallel_for(tbb::blocked_range<size_t>(0, vertices.size()),
                [&](const tbb::blocked_range<size_t>& range) {
                    for (size_t v = range.begin(); v != range.end(); ++v) {
                        const auto& ring = neighbors[v];
                        if (ring.empty() || normals[v].lengthSquared() <= epsilon)
                            continue;
                        double weightedCurvature = 0.0;
                        double totalWeight = 0.0;
                        for (const auto& u : ring) {
                            const double length = (vertices[u] - vertices[v]).length();
                            if (length <= epsilon || normals[u].lengthSquared() <= epsilon)
                                continue;
                            double cosine = Vector3::dotProduct(normals[v], normals[u]);
                            cosine = std::clamp(cosine, -1.0, 1.0);
                            weightedCurvature += std::acos(cosine);
                            totalWeight += length;
                        }
                        if (totalWeight > epsilon)
                            vertexCurvature[v] = weightedCurvature / totalWeight;
                    }
                });
            std::vector<Vector3>().swap(normals);
            std::vector<std::vector<size_t>>().swap(neighbors);

            // A percentile reference prevents a few very sharp/noisy vertices from
            // making the rest of the surface appear flat.
            std::vector<double> nonZeroCurvatures;
            nonZeroCurvatures.reserve(vertexCurvature.size());
            for (double curvature : vertexCurvature) {
                if (curvature > epsilon)
                    nonZeroCurvatures.push_back(curvature);
            }
            if (!nonZeroCurvatures.empty()) {
                const size_t referenceIndex = (nonZeroCurvatures.size() - 1) * 3 / 4;
                std::nth_element(nonZeroCurvatures.begin(),
                    nonZeroCurvatures.begin() + referenceIndex, nonZeroCurvatures.end());
                const double curvatureReference = nonZeroCurvatures[referenceIndex];
                haveImportanceSignal = true;
                const double strength = std::min(adaptivity, 2.0) * 7.0;
                tbb::parallel_for(tbb::blocked_range<size_t>(0, vertices.size()),
                    [&](const tbb::blocked_range<size_t>& range) {
                        for (size_t v = range.begin(); v != range.end(); ++v) {
                            const double normalized = std::min(4.0,
                                vertexCurvature[v] / std::max(curvatureReference, epsilon));
                            importance[v] += strength * normalized * normalized;
                        }
                    });
            }
        }
        if (hasExternalDensity) {
            for (size_t v = 0; v < vertices.size(); ++v)
                importance[v] *= std::clamp(activeExternalDensity[v], 0.25, 4.0);
        }
        if (haveImportanceSignal) {
            double totalArea = 0.0;
            double weightedImportance = 0.0;
            for (size_t i = 0; i < triangles.size(); ++i) {
                const auto& tri = triangles[i];
                totalArea += faceAreas[i];
                weightedImportance += faceAreas[i] * (importance[tri[0]] + importance[tri[1]] + importance[tri[2]]) / 3.0;
            }
            if (totalArea > epsilon) {
                vertexTargetLengths.resize(vertices.size());
                const double averageImportance = weightedImportance / totalArea;
                for (size_t v = 0; v < vertices.size(); ++v) {
                    double multiplier = std::sqrt(averageImportance / importance[v]);
                    multiplier = std::clamp(multiplier, minRatio, maxRatio);
                    vertexTargetLengths[v] = voxelSize * multiplier;
                }
            }
        }
        std::vector<Vector3>().swap(faceNormals);
        std::vector<double>().swap(faceAreas);
        std::vector<double>().swap(importance);
    }
    std::vector<double>().swap(activeExternalDensity);
    if (nullptr != adaptiveFieldTimeUs) {
        *adaptiveFieldTimeUs += std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::high_resolution_clock::now() - t_fieldStart)
                                    .count();
    }

#if AUTO_REMESHER_DEBUG
    {
        std::ostringstream message;
        message << "Island[" << islandIndex << "]: Uniformly remeshing on target edge length: " << voxelSize;
        Log::write(Log::Debug, message.str());
    }
#endif
    // Borrowed: the island's own arrays outlive the remesher, and a second copy
    // of a million-triangle table would sit on the peak for the whole remesh.
    IsotropicRemesher isotropicRemesher(&vertices, &triangles);
    if (nullptr != progressHandler && *progressHandler)
        isotropicRemesher.setProgressHandler(*progressHandler);
    isotropicRemesher.setTargetEdgeLength(voxelSize);
    if (!vertexTargetLengths.empty())
        isotropicRemesher.setVertexTargetEdgeLengths(&vertexTargetLengths);
    isotropicRemesher.setSharpEdgeDegrees(sharpEdgeDegrees);
    isotropicRemesher.setSmoothNormalDegrees(smoothNormalDegrees);
    if (hasFaceMaterials)
        isotropicRemesher.setFaceMaterialIds(faceMaterialIds);
    isotropicRemesher.remesh();
    vertices = isotropicRemesher.remeshedVertices();
    triangles = isotropicRemesher.remeshedTriangles();
    if (hasFaceMaterials && isotropicRemesher.remeshedTriangleMaterialIds().size() == triangles.size())
        *faceMaterialIds = isotropicRemesher.remeshedTriangleMaterialIds();
#if AUTO_REMESHER_DEBUG
    {
        std::ostringstream message;
        message << "Island[" << islandIndex << "]: Uniformly remesh done, vertex count: " << vertices.size() << " triangle count: " << triangles.size();
        Log::write(Log::Debug, message.str());
    }
#endif
}

void AutoRemesher::updateProgress(size_t threadIndex, float progress, const char* status)
{
    AutoRemesherProgressHandler handler = nullptr;
    void* tag = nullptr;
    double overall = 0.0;
    const char* name = nullptr;
    {
        std::unique_lock lock(m_impl->runtime.progressMutex);
        handler = m_impl->coreConfig.progressHandler;
        tag = m_impl->coreConfig.tag;
        if (nullptr == handler)
            return;
        if (threadIndex >= m_impl->runtime.threadProgress.size())
            return;
        if (nullptr != status && '\0' != status[0])
            m_impl->runtime.threadStatus[threadIndex] = status;
        if (progress > m_impl->runtime.threadProgress[threadIndex]) {
            m_impl->runtime.progressSum += (double)(progress - m_impl->runtime.threadProgress[threadIndex])
                * m_impl->runtime.threadProgressWeights[threadIndex];
            m_impl->runtime.threadProgress[threadIndex] = progress;
        }

        overall = detail::parallelPhaseBegin
            + (detail::parallelPhaseEnd - detail::parallelPhaseBegin) * std::clamp(m_impl->runtime.progressSum, 0.0, 1.0);

        // Steps now report many times per island, so only wake the UI when the bar
        // would actually move or the status line would change.
        const int permille = (int)(overall * 1000.0);
        const char* islandStatus = m_impl->runtime.threadStatus[threadIndex];
        if (permille == m_impl->runtime.reportedPermille && islandStatus == m_impl->runtime.reportedStatus)
            return;
        m_impl->runtime.reportedPermille = permille;
        m_impl->runtime.reportedStatus = islandStatus;

        // With several islands in flight, the run as a whole is only as far along as
        // its slowest island, so that is the step worth naming.  Finding it costs a
        // scan over every island, and a 17,958 island model reports hundreds of
        // thousands of times, so the scan is rate limited: the percentage is always
        // exact, only the label can lag by a frame.
        const auto now = std::chrono::steady_clock::now();
        if (m_impl->runtime.slowestIsland == m_impl->runtime.threadProgress.size()
            || now - m_impl->runtime.lastSlowestScan >= std::chrono::milliseconds(20)) {
            m_impl->runtime.lastSlowestScan = now;
            m_impl->runtime.slowestIsland = threadIndex;
            for (size_t i = 0; i < m_impl->runtime.threadProgress.size(); ++i) {
                if (m_impl->runtime.threadProgress[i] < m_impl->runtime.threadProgress[m_impl->runtime.slowestIsland])
                    m_impl->runtime.slowestIsland = i;
            }
        }
        name = m_impl->runtime.threadStatus[m_impl->runtime.slowestIsland];
        lock.unlock();
    }
    handler(tag, (float)overall, nullptr != name ? name : "");
}

ProgressHandler AutoRemesher::makeStageProgress(size_t islandIndex, float begin, float end, float stageOrder)
{
    return [this, islandIndex, begin, end, stageOrder,
               lastTime = std::chrono::high_resolution_clock::now(),
               lastName = (const char*)nullptr,
               lastOrder = 0.0f](float fraction, const char* name) mutable {
        const auto now = std::chrono::high_resolution_clock::now();
        if (nullptr != lastName) {
            accumulateStageTime(lastName, lastOrder,
                std::chrono::duration_cast<std::chrono::microseconds>(now - lastTime).count());
        }
        lastTime = now;
        lastName = name;
        lastOrder = stageOrder + fraction;
        updateProgress(islandIndex, begin + (end - begin) * fraction, name);
    };
}

void AutoRemesher::accumulateStageTime(const char* name, float order, long long microseconds)
{
    if (nullptr == name || '\0' == name[0])
        return;
    std::scoped_lock lock(m_impl->runtime.stageTimingMutex);
    for (auto& it : m_impl->runtime.stageTimes) {
        if (it.name == name) {
            it.microseconds += microseconds;
            return;
        }
    }
    m_impl->runtime.stageTimes.push_back({ name, order, microseconds });
}

}
