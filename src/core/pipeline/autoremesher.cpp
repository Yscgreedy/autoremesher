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

// remesh() itself: the island loop, the per stage progress reporting and the
// stage timing that the phase report prints.  The preparation passes
// (edge length, voxel size, area, decimation, resampling, progress plumbing) live
// in autoremesher_prepare.cpp.

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/IsotropicRemesher>
#include <AutoRemesher/MeshSeparator>
#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/Parameterizer>
#include <AutoRemesher/QuadExtractor>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/UvTransfer>
#include <AutoRemesher/UvUnwrap>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <core/base/environment.h>
#include <core/base/logging.h>
#include <core/contract/extractionoptions.h>
#include <core/geom/subdivision.h>
#include <core/pipeline/autoremesher_impl.h>
#include <core/pipeline/autoremesher_internal.h>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <queue>
#include <sstream>
// Qt defines `emit` as a macro, which collides with TBB profiling.h's `void emit()`.
// macOS `<mach/mach.h>` also defines `emit`. Undefine before including TBB headers.
#if defined(__APPLE__) || defined(emit)
#undef emit
#endif

#include <cfloat>
#include <meshoptimizer.h>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/parallel_sort.h>
#if defined(_WIN32)
#include <windows.h>
#endif
#include <unordered_map>
#include <unordered_set>

namespace AutoRemesher {

namespace detail {
    // The island progress bands.  Only this file publishes them, so they live here
    // rather than in the shared header.
    constexpr float islandResampleEnd = 0.17f;
    constexpr float islandParameterizeEnd = 0.50f;
} // namespace detail

ExtractionOptions AutoRemesher::buildExtractionOptions(double voxelSize,
    double sharpEdgeDegrees) const
{
    double positionTolerance = 0.0;
    // Derived rather than copied.  A relative weld step only means something once
    // there is a voxel size to be relative to; sealing loops is only correct when
    // the input had no boundary of its own, because then a hole is what the
    // extraction failed to cover rather than the shape.
    if (m_impl->coreConfig.relativePositionTolerance) {
        if (voxelSize > 0.0) {
            positionTolerance = voxelSize * 1e-3;
        } else {
            Log::write(Log::Normal,
                "buildExtractionOptions: relativePositionTolerance requested with voxelSize <= 0; falling back to 1e-5\n");
        }
    }
    if (m_impl->coreConfig.sealClosedInputHoles && !m_impl->runtime.inputAnalyzed) {
        Log::write(Log::Normal,
            "buildExtractionOptions: sealClosedInputHoles evaluated before analyzeInput(); inputStats may be stale\n");
    }
    const bool sealClosedInputHoles = m_impl->coreConfig.sealClosedInputHoles
        && !m_impl->runtime.preMirrorApplied
        && (0 == m_impl->result.inputStats.boundaryEdges
            || (0 == m_impl->result.inputStats.boundaryLoops && m_impl->result.inputStats.boundaryEdges <= 8))
        && m_impl->result.inputStats.components >= 1;
    // Copied straight across: the extractor's defaults are the same table, so a
    // false here means "off" on both sides instead of "leave the other side alone".
    return ExtractionOptions {
        .positionTolerance = positionTolerance,
        .islandAreaFraction = m_impl->coreConfig.islandAreaFraction,
        .weldPatches = m_impl->coreConfig.weldPatches,
        .gradedHoleFilling = m_impl->coreConfig.gradedHoleFilling,
        .projectedHoleCaps = m_impl->coreConfig.projectedHoleCaps,
        .sealClosedInputHoles = sealClosedInputHoles,
        .keepOpenBoundaries = m_impl->coreConfig.keepOpenBoundaries,
        .localRemesh = m_impl->coreConfig.localRemesh,
        .cleanDegenerate = m_impl->coreConfig.cleanDegenerate,
        .maximumAspect = m_impl->coreConfig.maximumAspect,
        .sharpEdgeDegrees = sharpEdgeDegrees,
        .featurePolicy = m_impl->coreConfig.featurePolicy,
    };
}

bool AutoRemesher::remesh()
{
    // Validate inputs before any sizing math. In particular a zero target
    // triangle count would divide by zero in initializeVoxelSize().
    const char* invalidInputReason = nullptr;
    if (m_impl->input.vertices.empty())
        invalidInputReason = "input mesh has no vertices";
    else if (m_impl->input.triangles.empty())
        invalidInputReason = "input mesh has no triangles";
    else if (0 == m_impl->coreConfig.targetTriangleCount)
        invalidInputReason = "target triangle count must be greater than zero";
    if (nullptr != invalidInputReason) {
        m_impl->result.lastError = invalidInputReason;
        Log::write(Log::Normal, std::string("Invalid remesh input: ") + invalidInputReason + "\n");
        if (nullptr != m_impl->coreConfig.progressHandler)
            m_impl->coreConfig.progressHandler(m_impl->coreConfig.tag, 1.0, invalidInputReason);
        return false;
    }
    auto t_start = std::chrono::high_resolution_clock::now();

    // Legacy [param] preview snapshots are off unless the caller opted in with
    // setCaptureDebugSnapshots(true).  Read once: the value decides whether the
    // island scratch buffers exist at all, both in the isotropic phase and in
    // the parameterize/extract phase.
    const bool captureSnapshots = m_impl->coreConfig.captureDebugSnapshots;

    // Optional lightweight input repair (#103): no-op when all flags are off.
    runInputCleanup();

    // Describe the mesh before touching it.  Boundary edges, non-manifold edges,
    // isolated shells and degenerate faces are exactly what makes a remesh go
    // wrong quietly, so they are counted here and reported by the application
    // instead of being discovered in Blender afterwards.
    analyzeInput();

    // Each label names the step that is about to run, not the one that just
    // finished, so the status line matches what the process is actually doing.
    if (nullptr != m_impl->coreConfig.progressHandler)
        m_impl->coreConfig.progressHandler(m_impl->coreConfig.tag, 0.0f, "Computing voxel size");
    auto t_voxelStart = std::chrono::high_resolution_clock::now();
    initializeVoxelSize();
    auto t_voxelEnd = std::chrono::high_resolution_clock::now();

    struct PreMirrorGuard {
        AutoRemesher* owner = nullptr;
        detail::PreMirrorSnapshot snapshot;
        void restore()
        {
            if (nullptr != owner)
                owner->restorePreMirror(&snapshot);
        }
        ~PreMirrorGuard() { restore(); }
    } preMirrorGuard { this, detail::PreMirrorSnapshot {} };
    preparePreMirror(&preMirrorGuard.snapshot);

    // The input arrays are not read again until post-processing, which runs after
    // the islands have been resampled, parameterized, extracted and merged.  A
    // 1.3M-triangle input costs about 56 B a face as nested vectors; packing the
    // same corners into uint32 offsets+indices for the duration of the parallel
    // phase keeps the geometry available for post-processing at a fraction of
    // the working set, and restores the original nested layout bit for bit
    // before anything (merge, symmetry restore, flow metrics) reads it again.
    struct SuspendedInputGuard {
        std::vector<Vector3>* inputVertices = nullptr;
        std::vector<std::vector<size_t>>* inputTriangles = nullptr;
        std::vector<Vector3> vertices;
        std::vector<uint32_t> triangleOffsets;
        std::vector<uint32_t> triangleIndices;
        bool suspended = false;

        void suspend(std::vector<Vector3>* sourceVertices,
            std::vector<std::vector<size_t>>* sourceTriangles)
        {
            inputVertices = sourceVertices;
            inputTriangles = sourceTriangles;
            if (nullptr == inputTriangles || inputTriangles->empty())
                return;
            size_t totalCorners = 0;
            for (const auto& face : *inputTriangles) {
                totalCorners += face.size();
                if (totalCorners > 0xffffffffu)
                    return;
                for (const size_t vertex : face)
                    if (vertex > 0xffffffffu)
                        return;
            }
            triangleOffsets.reserve(inputTriangles->size() + 1);
            triangleIndices.reserve(totalCorners);
            for (const auto& face : *inputTriangles) {
                triangleOffsets.push_back(static_cast<uint32_t>(triangleIndices.size()));
                for (const size_t vertex : face)
                    triangleIndices.push_back(static_cast<uint32_t>(vertex));
            }
            triangleOffsets.push_back(static_cast<uint32_t>(triangleIndices.size()));
            if (nullptr != inputVertices)
                vertices.swap(*inputVertices);
            std::vector<std::vector<size_t>>().swap(*inputTriangles);
            suspended = true;
        }

        void restore()
        {
            if (!suspended)
                return;
            if (nullptr != inputVertices)
                inputVertices->swap(vertices);
            inputTriangles->resize(triangleOffsets.size() - 1);
            for (size_t f = 0; f < inputTriangles->size(); ++f) {
                auto& face = (*inputTriangles)[f];
                const uint32_t begin = triangleOffsets[f];
                const uint32_t end = triangleOffsets[f + 1];
                face.resize(end - begin);
                for (uint32_t k = begin; k < end; ++k)
                    face[k - begin] = triangleIndices[k];
            }
            std::vector<uint32_t>().swap(triangleOffsets);
            std::vector<uint32_t>().swap(triangleIndices);
            suspended = false;
        }

        ~SuspendedInputGuard() { restore(); }
    } suspendedInput;

    // The pre-resample surface is only read again when the extractor is built,
    // after parameterization has finished.  Keeping it as flattened uint32 face
    // corners instead of a nested vector<size_t> per face avoids holding a second
    // copy of the mesh's per-face allocations through the cover solve; it is
    // expanded back to the exact same face order just before extraction.
    struct CompactProjection {
        bool compacted = false;
        std::vector<Vector3> vertices;
        std::vector<uint32_t> triangleOffsets;
        std::vector<uint32_t> triangleIndices;

        void compact(detail::IslandContext& ctx)
        {
            if (ctx.triangles.empty()
                || ctx.vertices.size() > 0xffffffffu) {
                ctx.projectionVertices = ctx.vertices;
                ctx.projectionTriangles = ctx.triangles;
                return;
            }
            size_t totalCorners = 0;
            bool fits = true;
            for (const auto& face : ctx.triangles) {
                totalCorners += face.size();
                if (totalCorners > 0xffffffffu) {
                    fits = false;
                    break;
                }
                for (const size_t vertex : face)
                    if (vertex > 0xffffffffu) {
                        fits = false;
                        break;
                    }
                if (!fits)
                    break;
            }
            if (!fits) {
                ctx.projectionVertices = ctx.vertices;
                ctx.projectionTriangles = ctx.triangles;
                return;
            }
            vertices = ctx.vertices;
            triangleOffsets.reserve(ctx.triangles.size() + 1);
            triangleIndices.reserve(totalCorners);
            for (const auto& face : ctx.triangles) {
                triangleOffsets.push_back(static_cast<uint32_t>(triangleIndices.size()));
                for (const size_t vertex : face)
                    triangleIndices.push_back(static_cast<uint32_t>(vertex));
            }
            triangleOffsets.push_back(static_cast<uint32_t>(triangleIndices.size()));
            compacted = true;
        }

        void expand(detail::IslandContext& ctx)
        {
            if (!compacted)
                return;
            ctx.projectionVertices = std::move(vertices);
            ctx.projectionTriangles.resize(triangleOffsets.size() - 1);
            for (size_t f = 0; f < ctx.projectionTriangles.size(); ++f) {
                auto& face = ctx.projectionTriangles[f];
                const uint32_t begin = triangleOffsets[f];
                const uint32_t end = triangleOffsets[f + 1];
                face.resize(end - begin);
                for (uint32_t k = begin; k < end; ++k)
                    face[k - begin] = triangleIndices[k];
            }
            std::vector<Vector3>().swap(vertices);
            std::vector<uint32_t>().swap(triangleOffsets);
            std::vector<uint32_t>().swap(triangleIndices);
            compacted = false;
        }
    };
    std::vector<CompactProjection> compactProjections;

    const double clampedEfficiency = clampBudgetEfficiency(m_impl->coreConfig.budgetCalibration.efficiency);
    const size_t budgetEfficiencyClamped = !(m_impl->coreConfig.budgetCalibration.efficiency == clampedEfficiency) ? 1 : 0;

    if (nullptr != m_impl->coreConfig.progressHandler)
        m_impl->coreConfig.progressHandler(m_impl->coreConfig.tag, 0.01f, "Splitting mesh into islands");
    // The split is kept flat.  Handing each island its own vector<size_t> per
    // face is 40-56 B a face across three levels of vector; IslandSet holds the
    // same face order in one uint32_t buffer at 12 B a face.
    IslandSet trianglesIslands;
    bool islandsFlat = true;
    auto t_splitStart = std::chrono::high_resolution_clock::now();
    if (hasValidSharedPreprocess() && !m_impl->input.sharedPreprocess->islands.empty())
        trianglesIslands = m_impl->input.sharedPreprocess->islands;
    else
        islandsFlat = MeshSeparator::splitToIslandsFlat(m_impl->input.triangles, trianglesIslands);
    if (!islandsFlat) {
        // A vertex past 2^32 cannot be held in the flat form; the nested split is
        // the reference implementation and produces the same order.
        std::vector<std::vector<std::vector<size_t>>> nestedIslands;
        MeshSeparator::splitToIslands(m_impl->input.triangles, nestedIslands);
        islandsFlat = detail::flattenIslandSet(nestedIslands, &trianglesIslands);
        if (!islandsFlat) {
            m_impl->result.lastError = "input mesh exceeds the 32-bit island index limit";
            return false;
        }
    }
    auto t_afterSplit = std::chrono::high_resolution_clock::now();

    m_impl->result.islandCount = trianglesIslands.islandCount();

    if (trianglesIslands.empty()) {
        m_impl->result.lastError = "input mesh produced no islands";
        if (nullptr != m_impl->coreConfig.progressHandler)
            m_impl->coreConfig.progressHandler(m_impl->coreConfig.tag, 1.0, "Input mesh is empty");
        return false;
    }

#if AUTO_REMESHER_DEBUG
    Log::write(Log::Debug, "Split to islands: " + std::to_string(trianglesIslands.islandCount()));
#endif

    if (nullptr != m_impl->coreConfig.progressHandler)
        m_impl->coreConfig.progressHandler(m_impl->coreConfig.tag, 0.02f, "Building island contexts");
    const bool hasVertexDensity = m_impl->input.vertexDensityWeights.size() == m_impl->input.vertices.size() && !m_impl->input.vertexDensityWeights.empty();
    const bool hasSkinning = m_impl->input.skinningData.valid(m_impl->input.vertices.size());
    const bool hasFaceMaterials = m_impl->input.faceMaterialIds.size() == m_impl->input.triangles.size() && !m_impl->input.faceMaterialIds.empty();
    const bool hasSkinningFaceMaterials = hasSkinning && m_impl->input.skinningFaceMaterials.size() == m_impl->input.triangles.size() && !m_impl->input.skinningFaceMaterials.empty();
    const bool hasFaceIntents = m_impl->input.faceIntents.size() == m_impl->input.triangles.size() && !m_impl->input.faceIntents.empty();
    const bool wantInputNormals = m_impl->coreConfig.upsampleSmooth && UpsampleMode::Phong == m_impl->coreConfig.upsampleMode;
    const bool hasInputVertexNormals = wantInputNormals && m_impl->input.vertexNormals.size() == m_impl->input.vertices.size() && !m_impl->input.vertexNormals.empty();
    const bool hasInputCornerNormals = wantInputNormals && m_impl->input.faceCornerNormals.size() == m_impl->input.triangles.size() * 3 && !m_impl->input.faceCornerNormals.empty();
    std::vector<std::vector<size_t>> trisAtMinVertex;
    if (hasFaceMaterials || hasSkinningFaceMaterials || hasFaceIntents || hasInputCornerNormals) {
        trisAtMinVertex.resize(m_impl->input.vertices.size());
        for (size_t ti = 0; ti < m_impl->input.triangles.size(); ++ti) {
            const auto& t = m_impl->input.triangles[ti];
            if (t.size() == 3) {
                const size_t minV = std::min(t[0], std::min(t[1], t[2]));
                if (minV < trisAtMinVertex.size())
                    trisAtMinVertex[minV].push_back(ti);
            }
        }
    }
    // Islands are compacted independently of each other, and writing into a
    // pre-sized vector by index keeps them in the original order.
    std::vector<detail::IslandContext> islandContexes(trianglesIslands.islandCount());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, trianglesIslands.islandCount()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t islandIndex = range.begin(); islandIndex != range.end(); ++islandIndex) {
                // One island's faces, three consecutive corner indices per face.
                const std::span<const uint32_t> island = trianglesIslands.islandFaces(islandIndex);
                const size_t islandFaceCount = island.size() / 3;
                auto faceOf = [&island](size_t i) { return island.subspan(3 * i, 3); };
                detail::IslandContext& context = islandContexes[islandIndex];
                context.triangles.reserve(islandFaceCount);
                if (hasFaceMaterials)
                    context.faceMaterialIds.reserve(islandFaceCount);
                if ((hasSkinning && (hasSkinningFaceMaterials || hasFaceMaterials))
                    || (hasFaceIntents && hasFaceMaterials))
                    context.sourceFaceMaterialIds.reserve(islandFaceCount);
                if (hasFaceIntents)
                    context.sourceFaceIntents.reserve(islandFaceCount);
                if (hasInputCornerNormals)
                    context.faceCornerNormals.reserve(islandFaceCount * 3);
                std::unordered_map<size_t, size_t> oldToNewVertexMap;
                oldToNewVertexMap.reserve(islandFaceCount * 2);
                for (size_t faceIndex = 0; faceIndex < islandFaceCount; ++faceIndex) {
                    const std::span<const uint32_t> face = faceOf(faceIndex);
                    if (hasFaceMaterials || hasSkinningFaceMaterials || hasFaceIntents || hasInputCornerNormals) {
                        size_t origTriIndex = (size_t)-1;
                        if (face.size() == 3) {
                            const size_t minV = std::min(face[0], std::min(face[1], face[2]));
                            if (minV < trisAtMinVertex.size()) {
                                for (size_t ti : trisAtMinVertex[minV]) {
                                    const auto& orig = m_impl->input.triangles[ti];
                                    if (orig.size() == 3 && orig[0] == face[0] && orig[1] == face[1]
                                        && orig[2] == face[2]) {
                                        origTriIndex = ti;
                                        break;
                                    }
                                }
                            }
                        }
                        if (hasFaceMaterials)
                            context.faceMaterialIds.push_back((size_t)-1 != origTriIndex ? m_impl->input.faceMaterialIds[origTriIndex] : -1);
                        if ((hasSkinning && (hasSkinningFaceMaterials || hasFaceMaterials))
                            || (hasFaceIntents && hasFaceMaterials)) {
                            const int skinMatId = (size_t)-1 != origTriIndex
                                ? (hasSkinningFaceMaterials ? m_impl->input.skinningFaceMaterials[origTriIndex] : m_impl->input.faceMaterialIds[origTriIndex])
                                : -1;
                            context.sourceFaceMaterialIds.push_back(skinMatId);
                        }
                        if (hasFaceIntents)
                            context.sourceFaceIntents.push_back((size_t)-1 != origTriIndex ? m_impl->input.faceIntents[origTriIndex] : m_impl->coreConfig.usageIntent);
                        if (hasInputCornerNormals) {
                            if ((size_t)-1 != origTriIndex) {
                                context.faceCornerNormals.push_back(m_impl->input.faceCornerNormals[origTriIndex * 3 + 0]);
                                context.faceCornerNormals.push_back(m_impl->input.faceCornerNormals[origTriIndex * 3 + 1]);
                                context.faceCornerNormals.push_back(m_impl->input.faceCornerNormals[origTriIndex * 3 + 2]);
                            } else {
                                context.faceCornerNormals.push_back(Vector3());
                                context.faceCornerNormals.push_back(Vector3());
                                context.faceCornerNormals.push_back(Vector3());
                            }
                        }
                    }
                    std::vector<size_t> triangle;
                    triangle.reserve(3);
                    for (size_t i = 0; i < face.size(); ++i) {
                        auto [insertIt, inserted] = oldToNewVertexMap.insert({ face[i], context.vertices.size() });
                        if (inserted) {
                            context.vertices.push_back(m_impl->input.vertices[face[i]]);
                            if (hasInputVertexNormals)
                                context.vertexNormals.push_back(m_impl->input.vertexNormals[face[i]]);
                            if (hasVertexDensity) {
                                const double w = std::clamp(m_impl->input.vertexDensityWeights[face[i]], 0.25, 4.0);
                                context.vertexDensityWeights.push_back(w);
                            }
                            if (hasSkinning) {
                                context.sourceSkinning.vertexJoints.push_back(m_impl->input.skinningData.vertexJoints[face[i]]);
                                context.sourceSkinning.vertexWeights.push_back(m_impl->input.skinningData.vertexWeights[face[i]]);
                            }
                        }
                        triangle.push_back(insertIt->second);
                    }
                    context.triangles.push_back(std::move(triangle));
                }
                if (hasVertexDensity || hasSkinning || hasFaceIntents)
                    context.sourceVertices = context.vertices;
                if (hasVertexDensity)
                    context.sourceDensityWeights = context.vertexDensityWeights;
                if (hasSkinning || hasFaceIntents)
                    context.sourceTriangles = context.triangles;
                if (hasSkinning) {
                    context.sourceSkinning.boneDirections = m_impl->input.skinningData.boneDirections;
                    context.sourceSkinning.jointNames = m_impl->input.skinningData.jointNames;
                    context.sourceSkinning.jointPositions = m_impl->input.skinningData.jointPositions;
                }

                context.scaling = m_impl->coreConfig.scaling;
                context.voxelSize = m_impl->runtime.voxelSize;
                context.adaptivity = m_impl->coreConfig.adaptivity;
                context.anisotropy = m_impl->coreConfig.anisotropy;
                context.sharpEdgeDegrees = m_impl->coreConfig.sharpEdgeDegrees;
                context.smoothNormalDegrees = m_impl->coreConfig.smoothNormalDegrees;
            }
        });
    auto t_buildEnd = std::chrono::high_resolution_clock::now();
    std::vector<size_t>().swap(trianglesIslands.faceOffsets);
    std::vector<uint32_t>().swap(trianglesIslands.faceIndices);
    std::vector<std::vector<size_t>>().swap(trisAtMinVertex);
    // CPU time the process burns from the first parallel work to the end of the
    // parallel phase.  Sampled here rather than anywhere later so the window
    // matches t_parallelWallUs exactly; the utilisation reported below is this
    // delta over that wall clock, which is a measurement of cores rather than a
    // sum of per-island stopwatches.
    const long long t_parallelCpuStartUs = detail::processCpuTimeUs();
    if (nullptr != m_impl->coreConfig.progressHandler)
        m_impl->coreConfig.progressHandler(m_impl->coreConfig.tag, detail::parallelPhaseBegin, "Remeshing uniformly");

    std::atomic<long long> resampleTime(0);
    std::atomic<long long> adaptiveFieldTime(0);
    detail::DecimationStats decimationStats;

    {
        m_impl->runtime.threadProgressWeights.assign(islandContexes.size(), 1.0f);
        for (size_t i = 0; i < islandContexes.size(); ++i) {
            if (!m_impl->input.triangles.empty())
                m_impl->runtime.threadProgressWeights[i] = (float)(((double)islandContexes[i].triangles.size() / m_impl->input.triangles.size()));
        }
        m_impl->runtime.threadProgress.assign(islandContexes.size(), 0.0f);
        m_impl->runtime.threadStatus.assign(islandContexes.size(), nullptr);
        m_impl->runtime.progressSum = 0.0;
        suspendedInput.suspend(&m_impl->input.vertices, &m_impl->input.triangles);
        compactProjections.resize(islandContexes.size());

        // A 80-200 triangle sphere reaches the isotropic pass as the flat facets it
        // is written with, so everything downstream follows those facets: the cover
        // fits quads to a faceted shell and the result reads as lumpy at any target
        // count.  A crease-aware Loop round before the isotropic pass replaces that
        // shell with a curvature-continuous one while keeping every edge above
        // --feature-deg, every material boundary and every open border locked: the
        // edge points of those edges stay on their midpoints and a vertex where two
        // of them meet follows the 1/8-6/8-1/8 curve rule, so a hard edge keeps
        // both of its faces and its corner.  (A border line is smoothed *along*
        // itself by that curve rule; what does not move is the surface on either
        // side of it.)  Off unless asked for, and an island that is already at
        // least as dense as its own share of the target is left alone: the pass
        // fills a density gap, it does not add detail that was never there.
        m_impl->result.upsampleStats = UpsampleStats();
        m_impl->result.upsampleStats.mode = m_impl->coreConfig.upsampleMode;
        if (m_impl->coreConfig.upsampleSmooth) {
            std::vector<MeshSubdivision::Stats> islandSubdivision(islandContexes.size());
            tbb::parallel_for(tbb::blocked_range<size_t>(0, islandContexes.size()),
                [&](const tbb::blocked_range<size_t>& range) {
                    for (size_t i = range.begin(); i != range.end(); ++i) {
                        detail::IslandContext& context = islandContexes[i];
                        const double islandTargetTriangles = detail::estimateIslandTargetTriangles(
                            context.vertices, context.triangles, context.voxelSize);
                        if (!(islandTargetTriangles >= 1.0))
                            continue;
                        const MeshSubdivision::Options subdivision {
                            .mode = m_impl->coreConfig.upsampleMode,
                            .maximumLevels = m_impl->coreConfig.upsampleLevels,
                            // The same number the flow block and the extractor use, so
                            // "hard" means one thing across the run.
                            .featureDegrees = m_impl->postConfig.featureDegrees,
                            .targetTriangles = static_cast<size_t>(std::llround(islandTargetTriangles)),
                        };
                        const MeshSubdivision::Target target {
                            .vertices = &context.vertices,
                            .triangles = &context.triangles,
                            .faceMaterialIds = context.faceMaterialIds.empty() ? nullptr : &context.faceMaterialIds,
                            .vertexNormals = context.vertexNormals.empty() ? nullptr : &context.vertexNormals,
                            .cornerNormals = context.faceCornerNormals.empty() ? nullptr : &context.faceCornerNormals,
                        };
                        MeshSubdivision::subdivide(target, subdivision, &islandSubdivision[i]);
                    }
                });
            for (const MeshSubdivision::Stats& subdivision : islandSubdivision) {
                // A ceiling that stopped the pass is reported, not swallowed: the
                // island is left as it was, and the run says so at the normal log
                // level (UpsampleStats::islandsCapped carries the count for the
                // report side, see #41).
                m_impl->result.upsampleStats.islandsCapped += subdivision.islandsCapped;
                if (!subdivision.applied())
                    continue;
                m_impl->result.upsampleStats.islandsSubdivided += subdivision.islandsSubdivided;
                m_impl->result.upsampleStats.trianglesBefore += subdivision.trianglesBefore;
                m_impl->result.upsampleStats.trianglesAfter += subdivision.trianglesAfter;
                m_impl->result.upsampleStats.creaseEdges += subdivision.creaseEdges;
                m_impl->result.upsampleStats.filteredTriangles += subdivision.filteredTriangles;
                m_impl->result.upsampleStats.bowtieVertices += subdivision.bowtieVertices;
                m_impl->result.upsampleStats.levels = std::max(m_impl->result.upsampleStats.levels, subdivision.levels);
                m_impl->result.upsampleStats.limitedByBudget = m_impl->result.upsampleStats.limitedByBudget || subdivision.limitedByBudget;
            }
            if (m_impl->result.upsampleStats.applied()) {
                std::ostringstream line;
                line << "Upsampled (" << (UpsampleMode::Phong == m_impl->coreConfig.upsampleMode ? "Phong" : "Loop") << ") "
                     << m_impl->result.upsampleStats.islandsSubdivided << " island(s) from "
                     << m_impl->result.upsampleStats.trianglesBefore << " to " << m_impl->result.upsampleStats.trianglesAfter
                     << " triangles in " << m_impl->result.upsampleStats.levels << " level(s), "
                     << m_impl->result.upsampleStats.creaseEdges << " edge(s) still locked sharp";
                if (m_impl->result.upsampleStats.islandsCapped > 0)
                    line << "; " << m_impl->result.upsampleStats.islandsCapped
                         << " island(s) left unrefined because the triangle ceiling was reached";
                Log::write(Log::Normal, line.str() + "\n");
            } else if (m_impl->result.upsampleStats.islandsCapped > 0) {
                // Nothing was refined and the reason is the ceiling, not the input:
                // saying nothing here is what FR-9 calls an unaccountable run.
                std::ostringstream line;
                line << "upsample_budget_capped: " << m_impl->result.upsampleStats.islandsCapped
                     << " island(s) were below their target but the triangle ceiling left them"
                        " unrefined";
                Log::write(Log::Normal, line.str() + "\n");
            }
        }

        struct IsotropicPhase {
            IsotropicPhase(std::vector<detail::IslandContext>* contexts,
                AutoRemesher* remesher,
                std::atomic<long long>* resampleTime,
                std::atomic<long long>* adaptiveFieldTime,
                detail::DecimationStats* decimationStats,
                std::vector<std::vector<Vector3>>* islandVertices,
                std::vector<std::vector<std::vector<size_t>>>* islandTriangles,
                std::vector<std::vector<Vector3>>* decimatedIslandVertices,
                std::vector<std::vector<std::vector<size_t>>>* decimatedIslandTriangles,
                std::vector<CompactProjection>* compactProjections)
                : m_contexts(contexts)
                , m_remesher(remesher)
                , m_resampleTime(resampleTime)
                , m_adaptiveFieldTime(adaptiveFieldTime)
                , m_decimationStats(decimationStats)
                , m_islandVertices(islandVertices)
                , m_islandTriangles(islandTriangles)
                , m_decimatedIslandVertices(decimatedIslandVertices)
                , m_decimatedIslandTriangles(decimatedIslandTriangles)
                , m_compactProjections(compactProjections)
            {
            }

            void operator()(const tbb::blocked_range<size_t>& range) const
            {
                for (size_t i = range.begin(); i != range.end(); ++i) {
                    auto& ctx = (*m_contexts)[i];

                    m_remesher->updateProgress(i, 0.0f, "Remeshing uniformly");
                    const ProgressHandler isotropicProgress = m_remesher->makeStageProgress(i,
                        0.0f, detail::islandResampleEnd, -1.0f);

                    // The preview snapshots are optional (see
                    // setCaptureDebugSnapshots()): with them off these island
                    // buffers are not allocated at all, so resample() is asked
                    // for nothing and the mesh is not copied a second time.
                    std::vector<Vector3>* decimatedVerticesOut = nullptr;
                    std::vector<std::vector<size_t>>* decimatedTrianglesOut = nullptr;
                    if (nullptr != m_decimatedIslandVertices && nullptr != m_decimatedIslandTriangles) {
                        decimatedVerticesOut = &(*m_decimatedIslandVertices)[i];
                        decimatedTrianglesOut = &(*m_decimatedIslandTriangles)[i];
                    }
                    // Capture the un-decimated (and post-upsample when --upsample-smooth
                    // is enabled) surface as the high-res projection target and feature
                    // skeleton before resample() simplifies/remeshes ctx.vertices.
                    ctx.projectionFaceMaterialIds = ctx.faceMaterialIds;
                    (*m_compactProjections)[i].compact(ctx);
                    const double featureDeg = m_remesher->m_impl->postConfig.featureDegrees;
                    const double featureCreaseDeg = ctx.sharpEdgeDegrees > 0.0 ? ctx.sharpEdgeDegrees : featureDeg;
                    ctx.sourceFeatureGraph = FeatureGraph::extract(
                        ctx.vertices,
                        ctx.triangles,
                        featureCreaseDeg,
                        ctx.projectionFaceMaterialIds.empty() ? nullptr : &ctx.projectionFaceMaterialIds);

                    auto t0 = std::chrono::high_resolution_clock::now();
                    resample(ResampleRequest {
                        .vertices = &ctx.vertices,
                        .triangles = &ctx.triangles,
                        .voxelSize = ctx.voxelSize,
                        .adaptivity = ctx.adaptivity,
                        .sharpEdgeDegrees = ctx.sharpEdgeDegrees,
                        .featurePolicy = m_remesher->m_impl->coreConfig.featurePolicy,
                        .featureDegrees = featureDeg,
                        .smoothNormalDegrees = ctx.smoothNormalDegrees,
                        .islandIndex = i,
                        .decimationStats = m_decimationStats,
                        .adaptiveFieldTimeUs = m_adaptiveFieldTime,
                        .progressHandler = &isotropicProgress,
                        .decimatedVerticesOut = decimatedVerticesOut,
                        .decimatedTrianglesOut = decimatedTrianglesOut,
                        .vertexDensityWeights = ctx.vertexDensityWeights.empty() ? nullptr : &ctx.vertexDensityWeights,
                        .faceMaterialIds = ctx.faceMaterialIds.empty() ? nullptr : &ctx.faceMaterialIds,
                    });
                    auto t1 = std::chrono::high_resolution_clock::now();
                    *m_resampleTime += std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();

                    if (nullptr != m_islandVertices && nullptr != m_islandTriangles) {
                        (*m_islandVertices)[i] = ctx.vertices;
                        (*m_islandTriangles)[i] = ctx.triangles;
                    }

                    m_remesher->updateProgress(i, detail::islandResampleEnd);
                }
            }

        private:
            std::vector<detail::IslandContext>* m_contexts = nullptr;
            AutoRemesher* m_remesher = nullptr;
            std::atomic<long long>* m_resampleTime = nullptr;
            std::atomic<long long>* m_adaptiveFieldTime = nullptr;
            detail::DecimationStats* m_decimationStats = nullptr;
            std::vector<std::vector<Vector3>>* m_islandVertices = nullptr;
            std::vector<std::vector<std::vector<size_t>>>* m_islandTriangles = nullptr;
            std::vector<std::vector<Vector3>>* m_decimatedIslandVertices = nullptr;
            std::vector<std::vector<std::vector<size_t>>>* m_decimatedIslandTriangles = nullptr;
            std::vector<CompactProjection>* m_compactProjections = nullptr;
        };

        auto mergeIslands = [](std::vector<std::vector<Vector3>>& islandVertices,
                                std::vector<std::vector<std::vector<size_t>>>& islandTriangles,
                                std::vector<Vector3>& mergedVertices,
                                std::vector<std::vector<size_t>>& mergedTriangles) {
            for (size_t i = 0; i < islandVertices.size(); ++i) {
                const size_t vertexOffset = mergedVertices.size();
                mergedVertices.insert(mergedVertices.end(),
                    islandVertices[i].begin(), islandVertices[i].end());
                for (const auto& triangle : islandTriangles[i]) {
                    std::vector<size_t> offsetTriangle;
                    offsetTriangle.reserve(triangle.size());
                    for (const size_t index : triangle)
                        offsetTriangle.push_back(index + vertexOffset);
                    mergedTriangles.push_back(std::move(offsetTriangle));
                }
                std::vector<Vector3>().swap(islandVertices[i]);
                std::vector<std::vector<size_t>>().swap(islandTriangles[i]);
            }
        };

        // Legacy [param] preview buffers: empty unless the caller opted in.
        m_impl->result.isotropicVertices.clear();
        m_impl->result.isotropicTriangles.clear();
        m_impl->result.decimatedVertices.clear();
        m_impl->result.decimatedTriangles.clear();
        // The per-island scratch and the merged preview arrays both cost a full
        // copy of the remeshed mesh, and neither is read anywhere in the tree.
        // They are allocated only when the caller asked for the snapshots, and
        // are passed as nullptr otherwise so the worker skips the copies.
        std::vector<std::vector<Vector3>> isotropicIslandVertices;
        std::vector<std::vector<std::vector<size_t>>> isotropicIslandTriangles;
        std::vector<std::vector<Vector3>> decimatedIslandVertices;
        std::vector<std::vector<std::vector<size_t>>> decimatedIslandTriangles;
        if (captureSnapshots) {
            isotropicIslandVertices.resize(islandContexes.size());
            isotropicIslandTriangles.resize(islandContexes.size());
            decimatedIslandVertices.resize(islandContexes.size());
            decimatedIslandTriangles.resize(islandContexes.size());
        }
        tbb::parallel_for(tbb::blocked_range<size_t>(0, islandContexes.size()),
            IsotropicPhase(&islandContexes, this, &resampleTime, &adaptiveFieldTime,
                &decimationStats,
                captureSnapshots ? &isotropicIslandVertices : nullptr,
                captureSnapshots ? &isotropicIslandTriangles : nullptr,
                captureSnapshots ? &decimatedIslandVertices : nullptr,
                captureSnapshots ? &decimatedIslandTriangles : nullptr,
                &compactProjections));
        m_impl->result.decimated = decimationStats.islandsDecimated.load() > 0;
        if (captureSnapshots) {
            if (!m_impl->result.decimated) {
                std::vector<std::vector<Vector3>>().swap(decimatedIslandVertices);
                std::vector<std::vector<std::vector<size_t>>>().swap(decimatedIslandTriangles);
            }
            mergeIslands(isotropicIslandVertices, isotropicIslandTriangles,
                m_impl->result.isotropicVertices, m_impl->result.isotropicTriangles);
            if (m_impl->result.decimated) {
                mergeIslands(decimatedIslandVertices, decimatedIslandTriangles,
                    m_impl->result.decimatedVertices, m_impl->result.decimatedTriangles);
            }
        }
    }
    auto t_isotropicEnd = std::chrono::high_resolution_clock::now();

    size_t islandTargetFloored = 0;
    if (m_impl->coreConfig.exactTargetQuads && m_impl->coreConfig.targetTriangleCount > 0) {
        const size_t totalTargetQuads = std::max<size_t>(1, m_impl->coreConfig.targetTriangleCount / (m_impl->runtime.preMirrorApplied ? 4 : 2));
        std::vector<double> islandAreas(islandContexes.size(), 0.0);
        double totalArea = 0.0;
        for (size_t i = 0; i < islandContexes.size(); ++i) {
            islandAreas[i] = calculateMeshArea(islandContexes[i].vertices, islandContexes[i].triangles);
            totalArea += islandAreas[i];
        }
        if (totalArea > 0.0) {
            for (size_t i = 0; i < islandContexes.size(); ++i) {
                const double share = islandAreas[i] / totalArea;
                size_t target = (size_t)std::llround((double)totalTargetQuads * share);
                // A visible island with a sub-quad share still deserves one
                // quad; without the floor the smallest parts silently vanish.
                if (0 == target && islandAreas[i] > 0.0) {
                    target = 1;
                    ++islandTargetFloored;
                }
                islandContexes[i].targetQuads = target;
            }
        }
    }

    // Match SurfaceParameterizer's participation rule: discarded/empty
    // islands do not enter the solve and must not mask total failure.
    const auto attemptedIslands = std::count_if(islandContexes.begin(), islandContexes.end(),
        [](const auto& island) { return !island.vertices.empty() && !island.triangles.empty(); });

    std::vector<detail::ParameterizationThread> parameterizationThreads(islandContexes.size());
    for (size_t i = 0; i < islandContexes.size(); ++i) {
        auto& thread = parameterizationThreads[i];
        auto& context = islandContexes[i];
        thread.islandIndex = i;
        thread.island = &context;
        thread.autoRemesher = this;
    }

    class SurfaceParameterizer {
    public:
        SurfaceParameterizer(std::vector<detail::ParameterizationThread>* parameterizationThreads,
            std::atomic<long long>* parameterizeTime,
            std::atomic<long long>* extractTime,
            bool captureSnapshots,
            std::vector<CompactProjection>* compactProjections)
            : m_parameterizationThreads(parameterizationThreads)
            , m_parameterizeTime(parameterizeTime)
            , m_extractTime(extractTime)
            , m_captureSnapshots(captureSnapshots)
            , m_compactProjections(compactProjections)
        {
        }

        void operator()(const tbb::blocked_range<size_t>& range) const
        {
            for (size_t i = range.begin(); i != range.end(); ++i) {
                auto& thread = (*m_parameterizationThreads)[i];

                auto t0 = std::chrono::high_resolution_clock::now();

                const auto& vertices = thread.island->vertices;
                const auto& triangles = thread.island->triangles;

                if (vertices.empty() || triangles.empty()) {
                    // Still retire the island, otherwise its share of the bar
                    // is never filled in and the total stalls short of the end.
                    thread.autoRemesher->updateProgress(thread.islandIndex, 1.0f);
                    continue;
                }

                thread.autoRemesher->updateProgress(thread.islandIndex, detail::islandResampleEnd);
                thread.parameterizer = std::make_unique<Parameterizer>(&vertices,
                    &triangles,
                    nullptr);
                thread.parameterizer->setProgressHandler(
                    thread.autoRemesher->makeStageProgress(thread.islandIndex,
                        detail::islandResampleEnd, detail::islandParameterizeEnd, 0.0f));
                if (thread.island->scaling > 0.0)
                    thread.parameterizer->setScaling(thread.island->scaling);
                thread.parameterizer->setGradientAdaptivity(thread.island->adaptivity);
                thread.parameterizer->setAnisotropy(thread.island->anisotropy);
                thread.parameterizer->setSharpEdgeDegrees(thread.island->sharpEdgeDegrees);
                thread.parameterizer->setFeaturePolicy(thread.autoRemesher->m_impl->coreConfig.featurePolicy);
                thread.parameterizer->setTargetQuadCount(thread.island->targetQuads);
                if (!thread.island->sourceDensityWeights.empty()
                    && thread.island->sourceDensityWeights.size() == thread.island->sourceVertices.size()
                    && !triangles.empty()) {
                    std::vector<Vector3> faceCentroids(triangles.size());
                    for (size_t f = 0; f < triangles.size(); ++f) {
                        const auto& tri = triangles[f];
                        faceCentroids[f] = (vertices[tri[0]] + vertices[tri[1]] + vertices[tri[2]]) / 3.0;
                    }
                    thread.parameterizer->setExternalFaceDensity(detail::mapVertexDensityToPoints(
                        thread.island->sourceVertices,
                        thread.island->sourceDensityWeights,
                        faceCentroids,
                        thread.island->voxelSize));
                }
                if (!thread.island->faceMaterialIds.empty()
                    && thread.island->faceMaterialIds.size() == triangles.size()) {
                    thread.parameterizer->setFaceMaterialIds(thread.island->faceMaterialIds);
                }
                thread.parameterizer->setUsageIntent(thread.autoRemesher->m_impl->coreConfig.usageIntent);
                if (!thread.island->sourceFaceIntents.empty()
                    && thread.island->sourceFaceIntents.size() == thread.island->sourceTriangles.size()
                    && !triangles.empty()) {
                    const std::vector<int>* srcMat = (!thread.island->sourceFaceMaterialIds.empty()
                                                         && thread.island->sourceFaceMaterialIds.size() == thread.island->sourceTriangles.size())
                        ? &thread.island->sourceFaceMaterialIds
                        : (thread.island->faceMaterialIds.size() == thread.island->sourceTriangles.size() ? &thread.island->faceMaterialIds : nullptr);
                    const std::vector<int>* dstMat = (!thread.island->faceMaterialIds.empty()
                                                         && thread.island->faceMaterialIds.size() == triangles.size())
                        ? &thread.island->faceMaterialIds
                        : nullptr;
                    thread.parameterizer->setFaceIntents(detail::mapFaceIntentsToResampled(
                        thread.island->sourceVertices,
                        thread.island->sourceTriangles,
                        thread.island->sourceFaceIntents,
                        srcMat,
                        vertices,
                        triangles,
                        dstMat,
                        thread.island->voxelSize,
                        thread.autoRemesher->m_impl->coreConfig.usageIntent));
                }
                if (thread.island->sourceSkinning.valid(thread.island->sourceVertices.size())
                    && !vertices.empty()) {
                    const std::vector<int>* sourceSkinMaterials = (!thread.island->sourceFaceMaterialIds.empty()
                                                                      && thread.island->sourceFaceMaterialIds.size() == thread.island->sourceTriangles.size())
                        ? &thread.island->sourceFaceMaterialIds
                        : nullptr;
                    const std::vector<int>* targetSkinMaterials = (!thread.island->faceMaterialIds.empty()
                                                                      && thread.island->faceMaterialIds.size() == triangles.size())
                        ? &thread.island->faceMaterialIds
                        : nullptr;
                    thread.parameterizer->setSkinningData(detail::mapSkinningToPoints(
                        thread.island->sourceVertices,
                        thread.island->sourceTriangles,
                        thread.island->sourceSkinning,
                        vertices,
                        triangles,
                        sourceSkinMaterials,
                        targetSkinMaterials));
                }
                if (thread.autoRemesher->m_impl->coreConfig.coverAttempts > 0)
                    thread.parameterizer->setMaximumCoverAttempts(thread.autoRemesher->m_impl->coreConfig.coverAttempts);
                if (thread.autoRemesher->m_impl->coreConfig.curlMode > 0)
                    thread.parameterizer->setCurlMode(thread.autoRemesher->m_impl->coreConfig.curlMode);
                // Always forwarded, default included: the value is the contract
                // between the budget promise and what extraction really yields,
                // so it is never left implicit at the call site.
                thread.parameterizer->setBudgetCalibration(thread.autoRemesher->m_impl->coreConfig.budgetCalibration);
                if (!thread.island->sourceFeatureGraph.empty())
                    thread.parameterizer->setFeatureGraph(&thread.island->sourceFeatureGraph);
                thread.island->releaseSourceBuffers();
                bool parameterizeSucceeded = true;
                try {
                    parameterizeSucceeded = thread.parameterizer->parameterize();
                } catch (const std::exception& e) {
                    // A pathological island must not abort the whole remesh,
                    // so log the parameterizer failure and skip its quads.
                    parameterizeSucceeded = false;
                    std::ostringstream message;
                    message << "Island " << (thread.islandIndex + 1)
                            << ": parameterization failed (" << e.what()
                            << "), skipping this island.\n";
                    Log::write(Log::Normal, message.str());
                } catch (...) {
                    parameterizeSucceeded = false;
                    std::ostringstream message;
                    message << "Island " << (thread.islandIndex + 1)
                            << ": parameterization failed (unknown error), skipping this island.\n";
                    Log::write(Log::Normal, message.str());
                }

                // Both readings - "returned false" and "threw" - leave the island
                // with no UV field and therefore no quads at all.  The catch above only
                // writes a log line, so this flag is what makes the loss countable
                // outside a --log-level 2 run.
                if (!parameterizeSucceeded)
                    thread.parameterizeFailed = true;

                auto t1 = std::chrono::high_resolution_clock::now();
                *m_parameterizeTime += std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();

                thread.capturedBudgetSummary = thread.parameterizer->budgetSummary();
                if (parameterizeSucceeded) {
                    thread.autoRemesher->updateProgress(thread.islandIndex, detail::islandParameterizeEnd);
                    std::unique_ptr<std::vector<std::vector<Vector2>>> uvs = thread.parameterizer->takeTriangleUvs();
                    // The extractor needs the singular vertex indices whether or
                    // not anybody wants the preview, so those are always taken.
                    thread.capturedSingularVertexIndices = thread.parameterizer->singularVertexIndices();
                    // The triangle UVs are not only a preview: the UV transfer
                    // fallback in mergeIslandOutputs() reads them when an
                    // island's chart is unusable, so they are kept whenever UVs
                    // are being produced.  Everything else here is preview-only.
                    if (uvs && (m_captureSnapshots || thread.autoRemesher->m_impl->postConfig.exportUvs)) {
                        thread.capturedUvs = *uvs;
                        if (m_captureSnapshots) {
                            thread.capturedOriginalUvs = thread.parameterizer->originalTriangleUvs();
                            // Capture singular vertex positions for the preview.
                            thread.capturedSingularVertices = thread.parameterizer->singularVertexPositions();
                        }
                    }
                    // Parameterizer holds large cover/frame-field/solver state that is
                    // never read again once its UVs, singularities and budget summary
                    // are captured; drop it before QuadExtractor allocates.
                    thread.parameterizer.reset();
                    (*m_compactProjections)[i].expand(*thread.island);
                    thread.remesher = std::make_unique<QuadExtractor>(&vertices,
                        &triangles,
                        uvs.get());
                    thread.remesher->setOriginalTriangleUvs(&thread.capturedOriginalUvs);
                    thread.remesher->setSingularVertices(&thread.capturedSingularVertexIndices);
                    if (!thread.island->projectionVertices.empty() && !thread.island->projectionTriangles.empty()) {
                        thread.remesher->setProjectionSurface(
                            &thread.island->projectionVertices,
                            &thread.island->projectionTriangles,
                            thread.island->projectionFaceMaterialIds.empty() ? nullptr : &thread.island->projectionFaceMaterialIds);
                    }
                    if (!thread.island->sourceFeatureGraph.empty())
                        thread.remesher->setFeatureGraph(&thread.island->sourceFeatureGraph);
                    // Every knob in one call, defaults included: applying only the
                    // switches that are true is correct only while the extractor's own
                    // default is false, and one flipped default would silently win.
                    thread.remesher->setExtractionOptions(
                        thread.autoRemesher->buildExtractionOptions(
                            thread.island->voxelSize, thread.island->sharpEdgeDegrees));
                    // The hole thresholds are edge counts, so the island's voxel
                    // size turns 8/65 into the same perimeter in any unit.
                    // holeEdgeScale() stays 1.0 on a closed input.
                    thread.remesher->setHoleLengthThresholds(8.0, 65.0);
                    thread.remesher->setHoleTargetEdgeLength(thread.island->voxelSize);
                    thread.remesher->setProgressHandler(
                        thread.autoRemesher->makeStageProgress(thread.islandIndex,
                            detail::islandParameterizeEnd, 1.0f, 1.0f));
                    if (!thread.remesher->extract()) {
                        thread.refused = true;
                        thread.remesher.reset();
                    } else if (m_captureSnapshots) {
                        thread.capturedExtractedConnections = thread.remesher->extractedConnections();
                        thread.capturedExtractedConnectionMoved = thread.remesher->extractedConnectionMoved();
                    }
                    thread.island->releaseProjectionBuffers();
                } else {
                    thread.parameterizer.reset();
                    thread.island->releaseProjectionBuffers();
                }
                thread.autoRemesher->updateProgress(thread.islandIndex, 1.0f);
                auto t2 = std::chrono::high_resolution_clock::now();
                *m_extractTime += std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1).count();
            }
        }

    private:
        std::vector<detail::ParameterizationThread>* m_parameterizationThreads = nullptr;
        std::atomic<long long>* m_parameterizeTime = nullptr;
        std::atomic<long long>* m_extractTime = nullptr;
        bool m_captureSnapshots = false;
        std::vector<CompactProjection>* m_compactProjections = nullptr;
    };
    std::atomic<long long> parameterizeTimeAccumulated(0);
    std::atomic<long long> extractTimeAccumulated(0);

    tbb::parallel_for(tbb::blocked_range<size_t>(0, parameterizationThreads.size()),
        SurfaceParameterizer(&parameterizationThreads,
            &parameterizeTimeAccumulated,
            &extractTimeAccumulated,
            captureSnapshots,
            &compactProjections));
    auto t_parallelEnd = std::chrono::high_resolution_clock::now();
    const long long t_parallelCpuEndUs = detail::processCpuTimeUs();

    if (nullptr != m_impl->coreConfig.progressHandler)
        m_impl->coreConfig.progressHandler(m_impl->coreConfig.tag, detail::parallelPhaseEnd, "Merging mesh islands");

    suspendedInput.restore();
    mergeIslandOutputs(parameterizationThreads, hasFaceMaterials, islandTargetFloored, budgetEfficiencyClamped);
    preMirrorGuard.restore();
    // A partial result is still useful, and extraction can deliberately refuse
    // an island. Total parameterization failure, however, is not an empty mesh
    // that the caller can save or treat as a successful remesh.
    if (attemptedIslands > 0
        && m_impl->result.diagnostics.islandsParameterizeFailed == static_cast<size_t>(attemptedIslands)) {
        m_impl->result.lastError = "parameterization failed for all "
            + std::to_string(attemptedIslands) + " attempted island(s)";
        return false;
    }
    runPostProcessAndMetrics();
    refreshBudgetSummary();

    auto t_mergeEnd = std::chrono::high_resolution_clock::now();

    const auto elapsedUs = [](const std::chrono::high_resolution_clock::time_point& from,
                               const std::chrono::high_resolution_clock::time_point& to) {
        return std::chrono::duration_cast<std::chrono::microseconds>(to - from).count();
    };
    const long long t_voxelUs = elapsedUs(t_voxelStart, t_voxelEnd);
    const long long t_splitUs = elapsedUs(t_splitStart, t_afterSplit);
    const long long t_buildUs = elapsedUs(t_afterSplit, t_buildEnd);
    const long long t_isotropicWallUs = elapsedUs(t_buildEnd, t_isotropicEnd);
    const long long t_parameterizeWallUs = elapsedUs(t_isotropicEnd, t_parallelEnd);
    const long long t_parallelWallUs = elapsedUs(t_buildEnd, t_parallelEnd);
    const long long t_mergeUs = elapsedUs(t_parallelEnd, t_mergeEnd);
    const long long t_totalUs = elapsedUs(t_start, t_mergeEnd);
    const long long t_analyzeUs = (long long)(m_impl->runtime.inputAnalysisMilliseconds * 1000.0);

    const long long t_decimateUs = decimationStats.timeUs.load();
    const long long t_adaptiveFieldUs = adaptiveFieldTime.load();
    const size_t decimatedIslands = decimationStats.islandsDecimated.load();

    detail::RemeshTimingSnapshot timing;
    timing.islandCount = islandContexes.size();
    timing.analyzeUs = t_analyzeUs;
    timing.voxelUs = t_voxelUs;
    timing.splitUs = t_splitUs;
    timing.buildUs = t_buildUs;
    timing.isotropicWallUs = t_isotropicWallUs;
    timing.parameterizeWallUs = t_parameterizeWallUs;
    timing.parallelWallUs = t_parallelWallUs;
    timing.mergeUs = t_mergeUs;
    timing.totalUs = t_totalUs;
    timing.decimateUs = t_decimateUs;
    timing.adaptiveFieldUs = t_adaptiveFieldUs;
    timing.decimatedIslands = decimatedIslands;
    timing.islandsConsidered = decimationStats.islandsConsidered.load();
    timing.trianglesBefore = decimationStats.trianglesBefore.load();
    timing.trianglesAfter = decimationStats.trianglesAfter.load();
    timing.resampleTimeUs = resampleTime.load();
    timing.parameterizeTimeUs = parameterizeTimeAccumulated.load();
    timing.extractTimeUs = extractTimeAccumulated.load();
    timing.parallelCpuStartUs = t_parallelCpuStartUs;
    timing.parallelCpuEndUs = t_parallelCpuEndUs;
    buildPhaseReport(timing);

#if AUTO_REMESHER_DEBUG
    Log::write(Log::Debug, "Remesh done\n");
#endif

    if (nullptr != m_impl->coreConfig.progressHandler)
        m_impl->coreConfig.progressHandler(m_impl->coreConfig.tag, 1.0, "Done");

    return true;
}

void AutoRemesher::analyzeInput()
{
    if (m_impl->runtime.inputAnalyzed)
        return;
    if (hasValidSharedPreprocess() && m_impl->input.sharedPreprocess->inputStats.faces == m_impl->input.triangles.size()) {
        m_impl->result.inputStats = m_impl->input.sharedPreprocess->inputStats;
        m_impl->runtime.inputAnalysisMilliseconds = 0.0;
        m_impl->runtime.inputAnalyzed = true;
        return;
    }
    const auto start = std::chrono::high_resolution_clock::now();
    m_impl->result.inputStats = analyzeTopology(m_impl->input.vertices, m_impl->input.triangles);
    const auto end = std::chrono::high_resolution_clock::now();
    m_impl->runtime.inputAnalysisMilliseconds = (double)std::chrono::duration_cast<std::chrono::microseconds>(end - start).count() / 1000.0;
    m_impl->runtime.inputAnalyzed = true;
}

}
