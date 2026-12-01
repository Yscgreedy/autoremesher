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

// oneAPI TBB (2021+) moved headers under <oneapi/tbb/>. Use __has_include where
// available (clang + GCC) to pick the right path, falling back to the legacy path.
#if defined(__has_include)
#if __has_include(<oneapi/tbb/blocked_range.h>)
#include <oneapi/tbb/blocked_range.h>
#else
#include <tbb/blocked_range.h>
#endif
#if __has_include(<oneapi/tbb/mutex.h>)
#include <oneapi/tbb/mutex.h>
#else
#include <tbb/mutex.h>
#endif
#if __has_include(<oneapi/tbb/parallel_for.h>)
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/parallel_sort.h>
#else
#include <tbb/parallel_for.h>
#include <tbb/parallel_sort.h>
#endif
#else
#include <tbb/blocked_range.h>
#include <tbb/mutex.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_sort.h>
#endif
#include <cfloat>
#include <meshoptimizer.h>
#if defined(_WIN32)
#include <windows.h>
#endif
#include <unordered_map>
#include <unordered_set>

namespace AutoRemesher {

const double AutoRemesher::m_defaultSharpEdgeDegrees = 90;

ExtractionOptions AutoRemesher::buildExtractionOptions(double voxelSize,
    double sharpEdgeDegrees) const
{
    ExtractionOptions options;
    // Copied straight across: the extractor's defaults are the same table, so a
    // false here means "off" on both sides instead of "leave the other side alone".
    options.islandAreaFraction = m_islandAreaFraction;
    options.weldPatches = m_weldPatches;
    options.gradedHoleFilling = m_gradedHoleFilling;
    options.projectedHoleCaps = m_projectedHoleCaps;
    options.localRemesh = m_localRemesh;
    options.cleanDegenerate = m_cleanDegenerate;
    options.maximumAspect = m_maximumAspect;
    options.sharpEdgeDegrees = sharpEdgeDegrees;
    // Derived rather than copied.  A relative weld step only means something once
    // there is a voxel size to be relative to; sealing loops is only correct when
    // the input had no boundary of its own, because then a hole is what the
    // extraction failed to cover rather than the shape.
    if (m_relativePositionTolerance && voxelSize > 0.0)
        options.positionTolerance = voxelSize * 1e-3;
    options.sealClosedInputHoles = m_sealClosedInputHoles
        && !m_preMirrorApplied
        && (0 == m_inputStats.boundaryEdges
            || (0 == m_inputStats.boundaryLoops && m_inputStats.boundaryEdges <= 8))
        && m_inputStats.components >= 1;
    return options;
}

bool AutoRemesher::remesh()
{
    // Validate inputs before any sizing math. In particular a zero target
    // triangle count would divide by zero in initializeVoxelSize().
    const char* invalidInputReason = nullptr;
    if (m_vertices.empty())
        invalidInputReason = "input mesh has no vertices";
    else if (m_triangles.empty())
        invalidInputReason = "input mesh has no triangles";
    else if (0 == m_targetTriangleCount)
        invalidInputReason = "target triangle count must be greater than zero";
    if (nullptr != invalidInputReason) {
        m_lastError = invalidInputReason;
        Log::write(Log::Normal, std::string("Invalid remesh input: ") + invalidInputReason + "\n");
        if (nullptr != m_progressHandler)
            m_progressHandler(m_tag, 1.0, invalidInputReason);
        return false;
    }
    auto t_start = std::chrono::high_resolution_clock::now();

    // Describe the mesh before touching it.  Boundary edges, non-manifold edges,
    // isolated shells and degenerate faces are exactly what makes a remesh go
    // wrong quietly, so they are counted here and reported by the application
    // instead of being discovered in Blender afterwards.
    analyzeInput();

    // Each label names the step that is about to run, not the one that just
    // finished, so the status line matches what the process is actually doing.
    if (nullptr != m_progressHandler)
        m_progressHandler(m_tag, 0.0f, "Computing voxel size");
    auto t_voxelStart = std::chrono::high_resolution_clock::now();
    initializeVoxelSize();
    auto t_voxelEnd = std::chrono::high_resolution_clock::now();

    struct PreMirrorGuard {
        AutoRemesher* owner = nullptr;
        std::vector<Vector3> vertices;
        std::vector<std::vector<size_t>> triangles;
        std::vector<int> faceMaterials;
        std::vector<int> skinFaceMaterials;
        std::vector<UsageIntent> faceIntents;
        std::vector<double> vertexDensity;
        SkinningData skinning;
        bool active = false;

        void restore()
        {
            if (!active || nullptr == owner)
                return;
            owner->m_vertices.swap(vertices);
            owner->m_triangles.swap(triangles);
            owner->m_faceMaterialIds.swap(faceMaterials);
            owner->m_skinningFaceMaterials.swap(skinFaceMaterials);
            owner->m_faceIntents.swap(faceIntents);
            owner->m_vertexDensityWeights.swap(vertexDensity);
            std::swap(owner->m_skinningData, skinning);
            active = false;
        }
        ~PreMirrorGuard() { restore(); }
    } preMirrorGuard;

    m_preMirrorApplied = false;
    m_preMirrorPlane = m_symmetryPlane;
    if (4 == m_symmetryMode && m_symmetryAxis >= 1 && m_symmetryAxis <= 3) {
        double prePlane = m_symmetryPlane;
        if (!m_symmetryPlaneKnown) {
            Vector3 mn = m_vertices[0];
            Vector3 mx = m_vertices[0];
            for (const auto& v : m_vertices) {
                for (int k = 0; k < 3; ++k) {
                    mn[k] = std::min(mn[k], v[k]);
                    mx[k] = std::max(mx[k], v[k]);
                }
            }
            const double diag = (mx - mn).length();
            const double tol = std::max(1e-12, m_symmetryTolerance * (diag > 0.0 ? diag : 1.0));
            const SymmetryCheck est = evaluateSymmetry(m_vertices, m_triangles, m_symmetryAxis, m_symmetryPlane, true, tol);
            if (est.consideredVertices > 0 && est.planeEstimated) {
                const SymmetryCheck chk = evaluateSymmetry(m_vertices, m_triangles, m_symmetryAxis, est.plane, false, tol);
                if (chk.matchPct >= 80.0) {
                    prePlane = est.plane;
                    if (std::fabs(prePlane) <= 1e-12 * std::max(1.0, diag))
                        prePlane = 0.0;
                }
            }
        }
        HalfMeshClipResult half = clipTrianglesToHalf(
            m_vertices,
            m_triangles,
            m_symmetryAxis,
            prePlane,
            m_symmetryTolerance,
            m_symmetryKeepPositive,
            m_faceMaterialIds.size() == m_triangles.size() ? &m_faceMaterialIds : nullptr,
            m_skinningFaceMaterials.size() == m_triangles.size() ? &m_skinningFaceMaterials : nullptr,
            m_vertexDensityWeights.size() == m_vertices.size() ? &m_vertexDensityWeights : nullptr,
            m_skinningData.valid(m_vertices.size()) ? &m_skinningData : nullptr,
            m_faceIntents.size() == m_triangles.size() ? &m_faceIntents : nullptr);
        if (half.valid) {
            preMirrorGuard.owner = this;
            preMirrorGuard.vertices.swap(m_vertices);
            preMirrorGuard.triangles.swap(m_triangles);
            preMirrorGuard.faceMaterials.swap(m_faceMaterialIds);
            preMirrorGuard.skinFaceMaterials.swap(m_skinningFaceMaterials);
            preMirrorGuard.faceIntents.swap(m_faceIntents);
            preMirrorGuard.vertexDensity.swap(m_vertexDensityWeights);
            std::swap(preMirrorGuard.skinning, m_skinningData);
            m_vertices = std::move(half.vertices);
            m_triangles = std::move(half.triangles);
            m_faceMaterialIds = std::move(half.faceMaterials);
            m_skinningFaceMaterials = std::move(half.skinningFaceMaterials);
            m_faceIntents = std::move(half.faceIntents);
            m_vertexDensityWeights = std::move(half.vertexDensityWeights);
            m_skinningData = std::move(half.skinning);
            preMirrorGuard.active = true;
            m_preMirrorApplied = true;
            m_preMirrorPlane = prePlane;
        }
    }

    if (nullptr != m_progressHandler)
        m_progressHandler(m_tag, 0.01f, "Splitting mesh into islands");
    std::vector<std::vector<std::vector<size_t>>> trianglesIslands;
    auto t_splitStart = std::chrono::high_resolution_clock::now();
    MeshSeparator::splitToIslands(m_triangles, trianglesIslands);
    auto t_afterSplit = std::chrono::high_resolution_clock::now();

    m_islandCount = trianglesIslands.size();

    if (trianglesIslands.empty()) {
        m_lastError = "input mesh produced no islands";
        if (nullptr != m_progressHandler)
            m_progressHandler(m_tag, 1.0, "Input mesh is empty");
        return false;
    }

#if AUTO_REMESHER_DEBUG
    std::cerr << "Split to islands: " << trianglesIslands.size() << std::endl;
#endif

    struct IslandContext {
        std::vector<Vector3> vertices;
        std::vector<std::vector<size_t>> triangles;
        std::vector<double> vertexDensityWeights;
        std::vector<Vector3> sourceVertices;
        std::vector<std::vector<size_t>> sourceTriangles;
        std::vector<double> sourceDensityWeights;
        SkinningData sourceSkinning;
        std::vector<int> sourceFaceMaterialIds;
        std::vector<int> faceMaterialIds;
        std::vector<UsageIntent> sourceFaceIntents;
        double voxelSize;
        double scaling;
        double adaptivity;
        double anisotropy;
        double sharpEdgeDegrees;
        double smoothNormalDegrees;
        // Share of the requested quad budget, filled in once every island has
        // been resampled; 0 means "keep the legacy scale".
        size_t targetQuads = 0;
    };

    if (nullptr != m_progressHandler)
        m_progressHandler(m_tag, 0.02f, "Building island contexts");
    const bool hasVertexDensity = m_vertexDensityWeights.size() == m_vertices.size() && !m_vertexDensityWeights.empty();
    const bool hasSkinning = m_skinningData.valid(m_vertices.size());
    const bool hasFaceMaterials = m_faceMaterialIds.size() == m_triangles.size() && !m_faceMaterialIds.empty();
    const bool hasSkinningFaceMaterials = hasSkinning && m_skinningFaceMaterials.size() == m_triangles.size() && !m_skinningFaceMaterials.empty();
    const bool hasFaceIntents = m_faceIntents.size() == m_triangles.size() && !m_faceIntents.empty();
    std::vector<std::vector<size_t>> trisAtMinVertex;
    if (hasFaceMaterials || hasSkinningFaceMaterials || hasFaceIntents) {
        trisAtMinVertex.resize(m_vertices.size());
        for (size_t ti = 0; ti < m_triangles.size(); ++ti) {
            const auto& t = m_triangles[ti];
            if (t.size() == 3) {
                const size_t minV = std::min(t[0], std::min(t[1], t[2]));
                if (minV < trisAtMinVertex.size())
                    trisAtMinVertex[minV].push_back(ti);
            }
        }
    }
    // Islands are compacted independently of each other, and writing into a
    // pre-sized vector by index keeps them in the original order.
    std::vector<IslandContext> islandContexes(trianglesIslands.size());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, trianglesIslands.size()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t islandIndex = range.begin(); islandIndex != range.end(); ++islandIndex) {
                const auto& island = trianglesIslands[islandIndex];
                IslandContext& context = islandContexes[islandIndex];
                context.triangles.reserve(island.size());
                if (hasFaceMaterials)
                    context.faceMaterialIds.reserve(island.size());
                if ((hasSkinning && (hasSkinningFaceMaterials || hasFaceMaterials))
                    || (hasFaceIntents && hasFaceMaterials))
                    context.sourceFaceMaterialIds.reserve(island.size());
                if (hasFaceIntents)
                    context.sourceFaceIntents.reserve(island.size());
                std::unordered_map<size_t, size_t> oldToNewVertexMap;
                oldToNewVertexMap.reserve(island.size() * 2);
                for (const auto& face : island) {
                    if (hasFaceMaterials || hasSkinningFaceMaterials || hasFaceIntents) {
                        size_t origTriIndex = (size_t)-1;
                        if (face.size() == 3) {
                            const size_t minV = std::min(face[0], std::min(face[1], face[2]));
                            if (minV < trisAtMinVertex.size()) {
                                for (size_t ti : trisAtMinVertex[minV]) {
                                    const auto& orig = m_triangles[ti];
                                    if (orig[0] == face[0] && orig[1] == face[1] && orig[2] == face[2]) {
                                        origTriIndex = ti;
                                        break;
                                    }
                                }
                            }
                        }
                        if (hasFaceMaterials)
                            context.faceMaterialIds.push_back((size_t)-1 != origTriIndex ? m_faceMaterialIds[origTriIndex] : -1);
                        if ((hasSkinning && (hasSkinningFaceMaterials || hasFaceMaterials))
                            || (hasFaceIntents && hasFaceMaterials)) {
                            const int skinMatId = (size_t)-1 != origTriIndex
                                ? (hasSkinningFaceMaterials ? m_skinningFaceMaterials[origTriIndex] : m_faceMaterialIds[origTriIndex])
                                : -1;
                            context.sourceFaceMaterialIds.push_back(skinMatId);
                        }
                        if (hasFaceIntents)
                            context.sourceFaceIntents.push_back((size_t)-1 != origTriIndex ? m_faceIntents[origTriIndex] : m_usageIntent);
                    }
                    std::vector<size_t> triangle;
                    triangle.reserve(3);
                    for (size_t i = 0; i < 3; ++i) {
                        auto insertResult = oldToNewVertexMap.insert({ face[i], context.vertices.size() });
                        if (insertResult.second) {
                            context.vertices.push_back(m_vertices[face[i]]);
                            if (hasVertexDensity) {
                                const double w = std::max(0.25, std::min(4.0, m_vertexDensityWeights[face[i]]));
                                context.vertexDensityWeights.push_back(w);
                            }
                            if (hasSkinning) {
                                context.sourceSkinning.vertexJoints.push_back(m_skinningData.vertexJoints[face[i]]);
                                context.sourceSkinning.vertexWeights.push_back(m_skinningData.vertexWeights[face[i]]);
                            }
                        }
                        triangle.push_back(insertResult.first->second);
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
                    context.sourceSkinning.boneDirections = m_skinningData.boneDirections;
                    context.sourceSkinning.jointNames = m_skinningData.jointNames;
                    context.sourceSkinning.jointPositions = m_skinningData.jointPositions;
                }

                context.scaling = m_scaling;
                context.voxelSize = m_voxelSize;
                context.adaptivity = m_adaptivity;
                context.anisotropy = m_anisotropy;
                context.sharpEdgeDegrees = m_sharpEdgeDegrees;
                context.smoothNormalDegrees = m_smoothNormalDegrees;
            }
        });
    auto t_buildEnd = std::chrono::high_resolution_clock::now();
    // CPU time the process burns from the first parallel work to the end of the
    // parallel phase.  Sampled here rather than anywhere later so the window
    // matches t_parallelWallUs exactly; the utilisation reported below is this
    // delta over that wall clock, which is a measurement of cores rather than a
    // sum of per-island stopwatches.
    const long long t_parallelCpuStartUs = detail::processCpuTimeUs();
    if (nullptr != m_progressHandler)
        m_progressHandler(m_tag, detail::parallelPhaseBegin, "Remeshing uniformly");

    std::atomic<long long> resampleTime(0);
    std::atomic<long long> adaptiveFieldTime(0);
    DecimationStats decimationStats;

    {
        m_threadProgressWeights.assign(islandContexes.size(), 1.0f);
        for (size_t i = 0; i < islandContexes.size(); ++i) {
            if (!m_triangles.empty())
                m_threadProgressWeights[i] = (float)(((double)islandContexes[i].triangles.size() / m_triangles.size()));
        }
        m_threadProgress.assign(islandContexes.size(), 0.0f);
        m_threadStatus.assign(islandContexes.size(), nullptr);
        m_progressSum = 0.0;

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
        m_upsampleStats = UpsampleStats();
        if (m_upsampleSmooth) {
            std::vector<MeshSubdivision::Stats> islandSubdivision(islandContexes.size());
            tbb::parallel_for(tbb::blocked_range<size_t>(0, islandContexes.size()),
                [&](const tbb::blocked_range<size_t>& range) {
                    for (size_t i = range.begin(); i != range.end(); ++i) {
                        IslandContext& context = islandContexes[i];
                        const double islandTargetTriangles = detail::estimateIslandTargetTriangles(
                            context.vertices, context.triangles, context.voxelSize);
                        if (!(islandTargetTriangles >= 1.0))
                            continue;
                        MeshSubdivision::Options subdivision;
                        subdivision.maximumLevels = m_upsampleLevels;
                        // The same number the flow block and the extractor use, so
                        // "hard" means one thing across the run.
                        subdivision.featureDegrees = m_featureDegrees;
                        subdivision.targetTriangles = (size_t)std::llround(islandTargetTriangles);
                        const MeshSubdivision::Target target {
                            &context.vertices,
                            &context.triangles,
                            context.faceMaterialIds.empty() ? nullptr : &context.faceMaterialIds,
                        };
                        MeshSubdivision::subdivide(target, subdivision, &islandSubdivision[i]);
                    }
                });
            for (const MeshSubdivision::Stats& subdivision : islandSubdivision) {
                // A ceiling that stopped the pass is reported, not swallowed: the
                // island is left as it was, and the run says so at the normal log
                // level (UpsampleStats::islandsCapped carries the count for the
                // report side, see #41).
                m_upsampleStats.islandsCapped += subdivision.islandsCapped;
                if (!subdivision.applied())
                    continue;
                m_upsampleStats.islandsSubdivided += subdivision.islandsSubdivided;
                m_upsampleStats.trianglesBefore += subdivision.trianglesBefore;
                m_upsampleStats.trianglesAfter += subdivision.trianglesAfter;
                m_upsampleStats.creaseEdges += subdivision.creaseEdges;
                m_upsampleStats.levels = std::max(m_upsampleStats.levels, subdivision.levels);
                m_upsampleStats.limitedByBudget = m_upsampleStats.limitedByBudget || subdivision.limitedByBudget;
            }
            if (m_upsampleStats.applied()) {
                std::ostringstream line;
                line << "Upsampled " << m_upsampleStats.islandsSubdivided << " island(s) from "
                     << m_upsampleStats.trianglesBefore << " to " << m_upsampleStats.trianglesAfter
                     << " triangles in " << m_upsampleStats.levels << " level(s), "
                     << m_upsampleStats.creaseEdges << " edge(s) still locked sharp";
                if (m_upsampleStats.islandsCapped > 0)
                    line << "; " << m_upsampleStats.islandsCapped
                         << " island(s) left unrefined because the triangle ceiling was reached";
                Log::write(Log::Normal, line.str() + "\n");
            } else if (m_upsampleStats.islandsCapped > 0) {
                // Nothing was refined and the reason is the ceiling, not the input:
                // saying nothing here is what FR-9 calls an unaccountable run.
                std::ostringstream line;
                line << "upsample_budget_capped: " << m_upsampleStats.islandsCapped
                     << " island(s) were below their target but the triangle ceiling left them"
                        " unrefined";
                Log::write(Log::Normal, line.str() + "\n");
            }
        }

        struct IsotropicPhase {
            IsotropicPhase(std::vector<IslandContext>* contexts,
                AutoRemesher* remesher,
                std::atomic<long long>* resampleTime,
                std::atomic<long long>* adaptiveFieldTime,
                DecimationStats* decimationStats,
                std::vector<std::vector<Vector3>>* islandVertices,
                std::vector<std::vector<std::vector<size_t>>>* islandTriangles,
                std::vector<std::vector<Vector3>>* decimatedIslandVertices,
                std::vector<std::vector<std::vector<size_t>>>* decimatedIslandTriangles)
                : m_contexts(contexts)
                , m_remesher(remesher)
                , m_resampleTime(resampleTime)
                , m_adaptiveFieldTime(adaptiveFieldTime)
                , m_decimationStats(decimationStats)
                , m_islandVertices(islandVertices)
                , m_islandTriangles(islandTriangles)
                , m_decimatedIslandVertices(decimatedIslandVertices)
                , m_decimatedIslandTriangles(decimatedIslandTriangles)
            {
            }

            void operator()(const tbb::blocked_range<size_t>& range) const
            {
                for (size_t i = range.begin(); i != range.end(); ++i) {
                    auto& ctx = (*m_contexts)[i];

                    m_remesher->updateProgress(i, 0.0f, "Remeshing uniformly");
                    const ProgressHandler isotropicProgress = m_remesher->makeStageProgress(i,
                        0.0f, detail::islandResampleEnd, -1.0f);

                    auto t0 = std::chrono::high_resolution_clock::now();
                    resample(ctx.vertices, ctx.triangles, ctx.voxelSize, ctx.adaptivity, ctx.sharpEdgeDegrees, ctx.smoothNormalDegrees, i, m_decimationStats,
                        m_adaptiveFieldTime, &isotropicProgress,
                        &(*m_decimatedIslandVertices)[i], &(*m_decimatedIslandTriangles)[i],
                        ctx.vertexDensityWeights.empty() ? nullptr : &ctx.vertexDensityWeights,
                        ctx.faceMaterialIds.empty() ? nullptr : &ctx.faceMaterialIds);
                    auto t1 = std::chrono::high_resolution_clock::now();
                    *m_resampleTime += std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();

                    (*m_islandVertices)[i] = ctx.vertices;
                    (*m_islandTriangles)[i] = ctx.triangles;

                    m_remesher->updateProgress(i, detail::islandResampleEnd);
                }
            }

        private:
            std::vector<IslandContext>* m_contexts = nullptr;
            AutoRemesher* m_remesher = nullptr;
            std::atomic<long long>* m_resampleTime = nullptr;
            std::atomic<long long>* m_adaptiveFieldTime = nullptr;
            DecimationStats* m_decimationStats = nullptr;
            std::vector<std::vector<Vector3>>* m_islandVertices = nullptr;
            std::vector<std::vector<std::vector<size_t>>>* m_islandTriangles = nullptr;
            std::vector<std::vector<Vector3>>* m_decimatedIslandVertices = nullptr;
            std::vector<std::vector<std::vector<size_t>>>* m_decimatedIslandTriangles = nullptr;
        };

        auto mergeIslands = [](const std::vector<std::vector<Vector3>>& islandVertices,
                                const std::vector<std::vector<std::vector<size_t>>>& islandTriangles,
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
            }
        };

        m_isotropicVertices.clear();
        m_isotropicTriangles.clear();
        m_decimatedVertices.clear();
        m_decimatedTriangles.clear();
        std::vector<std::vector<Vector3>> isotropicIslandVertices(islandContexes.size());
        std::vector<std::vector<std::vector<size_t>>> isotropicIslandTriangles(islandContexes.size());
        std::vector<std::vector<Vector3>> decimatedIslandVertices(islandContexes.size());
        std::vector<std::vector<std::vector<size_t>>> decimatedIslandTriangles(islandContexes.size());
        tbb::parallel_for(tbb::blocked_range<size_t>(0, islandContexes.size()),
            IsotropicPhase(&islandContexes, this, &resampleTime, &adaptiveFieldTime,
                &decimationStats,
                &isotropicIslandVertices, &isotropicIslandTriangles,
                &decimatedIslandVertices, &decimatedIslandTriangles));
        mergeIslands(isotropicIslandVertices, isotropicIslandTriangles,
            m_isotropicVertices, m_isotropicTriangles);
        m_decimated = decimationStats.islandsDecimated.load() > 0;
        if (m_decimated) {
            mergeIslands(decimatedIslandVertices, decimatedIslandTriangles,
                m_decimatedVertices, m_decimatedTriangles);
        }
    }
    auto t_isotropicEnd = std::chrono::high_resolution_clock::now();

    class ParameterizationThread {
    public:
        size_t islandIndex = 0;
        IslandContext* island = nullptr;
        std::unique_ptr<Parameterizer> parameterizer;
        std::unique_ptr<QuadExtractor> remesher;
        AutoRemesher* autoRemesher = nullptr;
        std::vector<std::vector<Vector2>> capturedUvs;
        std::vector<std::vector<Vector2>> capturedOriginalUvs;
        std::vector<uint8_t> capturedExtractedConnectionMoved;
        std::vector<Vector3> capturedSingularVertices;
        std::vector<size_t> capturedSingularVertexIndices;
        std::vector<std::pair<Vector3, Vector3>> capturedExtractedConnections;
        // extract() returned false: the island produced no mesh.  Per thread and read
        // after the join, so counting it needs no lock.
        bool refused = false;
        // parameterize() returned false or threw: no UV field, so the extractor never
        // ran and the island contributed nothing.  Counted apart from refused
        // because the two name different stages.
        bool parameterizeFailed = false;
    };

    if (m_exactTargetQuads && m_targetTriangleCount > 0) {
        const size_t totalTargetQuads = std::max<size_t>(1, m_targetTriangleCount / (m_preMirrorApplied ? 4 : 2));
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
                if (0 == target && islandAreas[i] > 0.0)
                    target = 1;
                islandContexes[i].targetQuads = target;
            }
        }
    }

    std::vector<ParameterizationThread> parameterizationThreads(islandContexes.size());
    for (size_t i = 0; i < islandContexes.size(); ++i) {
        auto& thread = parameterizationThreads[i];
        auto& context = islandContexes[i];
        thread.islandIndex = i;
        thread.island = &context;
        thread.autoRemesher = this;
    }

    class SurfaceParameterizer {
    public:
        SurfaceParameterizer(std::vector<ParameterizationThread>* parameterizationThreads,
            std::atomic<long long>* parameterizeTime,
            std::atomic<long long>* extractTime)
            : m_parameterizationThreads(parameterizationThreads)
            , m_parameterizeTime(parameterizeTime)
            , m_extractTime(extractTime)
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
                thread.parameterizer->setUsageIntent(thread.autoRemesher->m_usageIntent);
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
                        thread.autoRemesher->m_usageIntent));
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
                if (thread.autoRemesher->m_coverAttempts > 0)
                    thread.parameterizer->setMaximumCoverAttempts(thread.autoRemesher->m_coverAttempts);
                if (thread.autoRemesher->m_curlMode > 0)
                    thread.parameterizer->setCurlMode(thread.autoRemesher->m_curlMode);
                // Always forwarded, default included: the value is the contract
                // between the budget promise and what extraction really yields,
                // so it is never left implicit at the call site.
                thread.parameterizer->setBudgetCalibration(thread.autoRemesher->m_budgetCalibration);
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

                if (parameterizeSucceeded) {
                    thread.autoRemesher->updateProgress(thread.islandIndex, detail::islandParameterizeEnd);
                    std::unique_ptr<std::vector<std::vector<Vector2>>> uvs = thread.parameterizer->takeTriangleUvs();
                    if (uvs) {
                        // Save a copy of UVs for the [param] preview overlay
                        thread.capturedUvs = *uvs;
                        thread.capturedOriginalUvs = thread.parameterizer->originalTriangleUvs();
                    }
                    // Capture singular vertex positions for the [param] preview
                    thread.capturedSingularVertices = thread.parameterizer->singularVertexPositions();
                    thread.capturedSingularVertexIndices = thread.parameterizer->singularVertexIndices();
                    thread.remesher = std::make_unique<QuadExtractor>(&vertices,
                        &triangles,
                        uvs.get());
                    thread.remesher->setOriginalTriangleUvs(&thread.capturedOriginalUvs);
                    thread.remesher->setSingularVertices(&thread.capturedSingularVertexIndices);
                    // Every knob in one call.  The twelve lines this replaces applied
                    // only the switches that were true, which is correct only while the
                    // extractor's own default is false: one flipped default and
                    // --no-graded-holes would have quietly kept filling holes.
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
                    } else {
                        thread.capturedExtractedConnections = thread.remesher->extractedConnections();
                        thread.capturedExtractedConnectionMoved = thread.remesher->extractedConnectionMoved();
                    }
                }
                thread.autoRemesher->updateProgress(thread.islandIndex, 1.0f);
                auto t2 = std::chrono::high_resolution_clock::now();
                *m_extractTime += std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1).count();
            }
        }

    private:
        std::vector<ParameterizationThread>* m_parameterizationThreads = nullptr;
        std::atomic<long long>* m_parameterizeTime = nullptr;
        std::atomic<long long>* m_extractTime = nullptr;
    };
    std::atomic<long long> parameterizeTimeAccumulated(0);
    std::atomic<long long> extractTimeAccumulated(0);

    tbb::parallel_for(tbb::blocked_range<size_t>(0, parameterizationThreads.size()),
        SurfaceParameterizer(&parameterizationThreads,
            &parameterizeTimeAccumulated,
            &extractTimeAccumulated));
    auto t_parallelEnd = std::chrono::high_resolution_clock::now();
    const long long t_parallelCpuEndUs = detail::processCpuTimeUs();

    if (nullptr != m_progressHandler)
        m_progressHandler(m_tag, detail::parallelPhaseEnd, "Merging mesh islands");

    // Merge isotropic UVs from all islands (for [param] preview)
    m_isotropicTriangleUvs.clear();
    m_isotropicOriginalTriangleUvs.clear();
    for (size_t i = 0; i < parameterizationThreads.size(); ++i) {
        auto& thread = parameterizationThreads[i];
        if (thread.capturedUvs.empty())
            continue;
        m_isotropicTriangleUvs.insert(m_isotropicTriangleUvs.end(),
            thread.capturedUvs.begin(), thread.capturedUvs.end());
        m_isotropicOriginalTriangleUvs.insert(m_isotropicOriginalTriangleUvs.end(),
            thread.capturedOriginalUvs.begin(), thread.capturedOriginalUvs.end());
    }

    // Merge singular vertex positions from all islands (for [param] preview)
    m_isotropicSingularVertices.clear();
    for (size_t i = 0; i < parameterizationThreads.size(); ++i) {
        auto& thread = parameterizationThreads[i];
        if (thread.capturedSingularVertices.empty())
            continue;
        m_isotropicSingularVertices.insert(m_isotropicSingularVertices.end(),
            thread.capturedSingularVertices.begin(), thread.capturedSingularVertices.end());
    }

    // Merge the raw quad-extraction connections for the [param] preview.
    m_isotropicExtractedConnections.clear();
    m_isotropicExtractedConnectionMoved.clear();
    for (const auto& thread : parameterizationThreads) {
        m_isotropicExtractedConnections.insert(m_isotropicExtractedConnections.end(),
            thread.capturedExtractedConnections.begin(), thread.capturedExtractedConnections.end());
        m_isotropicExtractedConnectionMoved.resize(m_isotropicExtractedConnections.size()
                - thread.capturedExtractedConnections.size(),
            0);
        m_isotropicExtractedConnectionMoved.insert(m_isotropicExtractedConnectionMoved.end(),
            thread.capturedExtractedConnectionMoved.begin(),
            thread.capturedExtractedConnectionMoved.end());
        m_isotropicExtractedConnectionMoved.resize(m_isotropicExtractedConnections.size(), 0);
    }
    // Signed area of a face in UV space; also the guard that keeps a degenerate
    // chart from collapsing a face.
    const auto polygonUvArea = [](const std::vector<Vector2>& faceUvs) {
        double area = 0.0;
        for (size_t i = 0; i < faceUvs.size(); ++i) {
            const Vector2& current = faceUvs[i];
            const Vector2& next = faceUvs[(i + 1) % faceUvs.size()];
            area += current.x() * next.y() - next.x() * current.y();
        }
        return 0.5 * area;
    };
    // Safety net for a face whose chart is unusable: project it onto its own
    // tangent plane.  Scale is local to the face, so such faces do not tile with
    // the chart, but they are usable instead of zero-area.
    const auto planarFaceUvs = [](const std::vector<Vector3>& vertices, const std::vector<size_t>& face) -> std::vector<Vector2> {
        std::vector<Vector2> result;
        if (face.size() < 3)
            return result;
        Vector3 origin = vertices[face[0]];
        Vector3 normal;
        for (size_t i = 0; i < face.size(); ++i) {
            const Vector3& current = vertices[face[i]];
            const Vector3& following = vertices[face[(i + 1) % face.size()]];
            normal = normal + Vector3((current.y() - following.y()) * (current.z() + following.z()), (current.z() - following.z()) * (current.x() + following.x()), (current.x() - following.x()) * (current.y() + following.y()));
        }
        if (!(normal.lengthSquared() > 0.0))
            return result;
        normal = normal.normalized();
        Vector3 axisU = vertices[face[1]] - origin;
        if (!(axisU.lengthSquared() > 0.0))
            return result;
        axisU = axisU.normalized();
        const Vector3 axisV = Vector3::crossProduct(normal, axisU);
        result.reserve(face.size());
        for (const size_t corner : face) {
            const Vector3 relative = vertices[corner] - origin;
            result.push_back(Vector2(Vector3::dotProduct(relative, axisU),
                Vector3::dotProduct(relative, axisV)));
        }
        return result;
    };

    m_remeshedFaceUvs.clear();
    m_remeshedVertexUvs.clear();
    m_remeshedFaceMaterialIds.clear();
    m_remeshedFaceCharts.clear();
    // Chart ids are per island, so they are rebased as the islands are appended.
    // One island without a partition (the transfer fallback) makes the whole array
    // useless, which is why completeness is tracked rather than patched up.
    size_t chartOffset = 0;
    bool chartsComplete = true;
    // Islands that produced quads but no chart id for them.  One of them makes the
    // whole array unusable (a face would have to borrow its neighbour's chart), so
    // the array is dropped below and this is the count of what the layout lost.
    size_t islandsWithoutCharts = 0;
    double uvCursor = 0.0;
    bool uvsComplete = m_exportUvs;

    // Both UV channels are produced: the extractor's per-vertex UVs (continuous
    // across any face that shares a vertex) and the per-face chart transfer
    // (correct where corners come from different charts of the cover).  The writer
    // picks per face, so a seam only exists where the cover really has one.
    bool vertexUvsPossible = m_exportUvs;
    if (vertexUvsPossible) {
        for (const auto& thread : parameterizationThreads) {
            if (nullptr == thread.remesher || thread.remesher->remeshedQuads().empty())
                continue;
            const std::vector<Vector2>& vertexUvs = thread.remesher->remeshedVertexUvs();
            if (vertexUvs.empty() || vertexUvs.size() != thread.remesher->remeshedVertices().size()) {
                vertexUvsPossible = false;
                break;
            }
        }
    }
    bool vertexUvsComplete = vertexUvsPossible;

    for (size_t i = 0; i < parameterizationThreads.size(); ++i) {
        auto& thread = parameterizationThreads[i];
        if (nullptr == thread.remesher)
            continue;
        const auto& quads = thread.remesher->remeshedQuads();
        if (quads.empty())
            continue;
        const auto& vertices = thread.remesher->remeshedVertices();

        std::vector<Vector2> islandVertexUvs;
        if (vertexUvsPossible) {
            islandVertexUvs = thread.remesher->remeshedVertexUvs();
            if (islandVertexUvs.size() != vertices.size())
                vertexUvsComplete = false;
        }

        std::vector<int> islandQuadMaterialIds;
        if (!thread.island->faceMaterialIds.empty()
            && thread.island->faceMaterialIds.size() == thread.island->triangles.size()) {
            islandQuadMaterialIds = detail::mapFaceMaterialsToCentroids(
                thread.island->vertices, thread.island->triangles, thread.island->faceMaterialIds,
                vertices, quads, thread.island->voxelSize);
        }

        std::vector<std::vector<Vector2>> islandFaceUvs;
        bool islandUvsOk = false;
        // The partition the unwrapper used, when this island went through it.  The
        // fallback below (transfer from the cover's own uvs) has no charts to report,
        // which is why a partial partition is thrown away rather than passed on.
        std::vector<int> islandCharts;
        if (m_exportUvs && nullptr == getEnvironment("AR_LEGACY_UV")) {
            std::vector<Vector2> decoupledVertexUvs;
            if (unwrapAppearanceUvs(vertices, quads, m_sharpEdgeDegrees,
                    &islandFaceUvs, &decoupledVertexUvs,
                    islandQuadMaterialIds.size() == quads.size() ? &islandQuadMaterialIds : nullptr,
                    &islandCharts, m_uvRelaxIterations)
                && islandFaceUvs.size() == quads.size()
                && islandCharts.size() == quads.size()) {
                islandUvsOk = true;
                if (m_uvPacking && decoupledVertexUvs.size() == vertices.size()) {
                    islandVertexUvs = std::move(decoupledVertexUvs);
                    vertexUvsPossible = true;
                }
            }
        }
        if (m_exportUvs && !islandUvsOk && !thread.capturedUvs.empty()
            && thread.capturedUvs.size() == thread.island->triangles.size()
            && !thread.island->vertices.empty()) {
            UvTransfer transfer(thread.island->vertices, thread.island->triangles, thread.capturedUvs);
            if (transfer.valid()) {
                islandUvsOk = true;
                islandFaceUvs.reserve(quads.size());
                for (const auto& quad : quads) {
                    if (quad.size() < 3) {
                        islandUvsOk = false;
                        break;
                    }
                    Vector3 centroid;
                    for (const size_t corner : quad)
                        centroid = centroid + vertices[corner];
                    centroid = centroid * (1.0 / (double)quad.size());
                    size_t triangleIndex = 0;
                    if (!transfer.locateTriangle(centroid, &triangleIndex)) {
                        islandUvsOk = false;
                        break;
                    }
                    std::vector<Vector2> cornerUvs;
                    cornerUvs.reserve(quad.size());
                    for (const size_t corner : quad) {
                        Vector2 uv;
                        if (!transfer.evaluate(vertices[corner], triangleIndex, &uv)) {
                            islandUvsOk = false;
                            break;
                        }
                        cornerUvs.push_back(uv);
                    }
                    if (!islandUvsOk)
                        break;
                    if (!(std::fabs(polygonUvArea(cornerUvs)) > 0.0)) {
                        const std::vector<Vector2> planar = planarFaceUvs(vertices, quad);
                        if (!planar.empty())
                            cornerUvs = planar;
                    }
                    islandFaceUvs.push_back(cornerUvs);
                }
            }
        }

        // The charts are not cut here.  Cutting the mesh along a chart seam is not
        // a UV operation: it changed the topology of the output (558 shells and
        // 6,222 boundary edges where the corner layout had 3 and 12), so the seams
        // are written into the vt channel instead - one vt per face corner, which
        // is where a baker reads them.  The geometry below is therefore always the
        // extractor's own mesh.

        // One stripe per island in UV space: their cover solves are independent.
        double minU = 0.0;
        double maxU = 0.0;
        double minV = 0.0;
        double maxV = 0.0;
        bool haveUv = false;
        const auto consider = [&](const Vector2& uv) {
            minU = haveUv ? std::min(minU, uv.x()) : uv.x();
            maxU = haveUv ? std::max(maxU, uv.x()) : uv.x();
            minV = haveUv ? std::min(minV, uv.y()) : uv.y();
            maxV = haveUv ? std::max(maxV, uv.y()) : uv.y();
            haveUv = true;
        };
        if (vertexUvsComplete) {
            for (const auto& uv : islandVertexUvs)
                consider(uv);
        }
        if (islandUvsOk) {
            for (const auto& faceUvs : islandFaceUvs)
                for (const auto& uv : faceUvs)
                    consider(uv);
        }
        double shiftU = 0.0;
        double shiftV = 0.0;
        if (haveUv) {
            shiftU = uvCursor - minU;
            shiftV = -minV;
            uvCursor += (maxU - minU) * 1.1 + 1e-6;
        }
        if (vertexUvsComplete) {
            for (auto& uv : islandVertexUvs) {
                uv.setX(uv.x() + shiftU);
                uv.setY(uv.y() + shiftV);
            }
        }
        if (islandUvsOk) {
            for (auto& faceUvs : islandFaceUvs) {
                for (auto& uv : faceUvs) {
                    uv.setX(uv.x() + shiftU);
                    uv.setY(uv.y() + shiftV);
                }
            }
        }

        size_t vertexStartIndex = m_remeshedVertices.size();
        m_remeshedVertices.reserve(m_remeshedVertices.size() + vertices.size());
        for (const auto& it : vertices) {
            m_remeshedVertices.push_back(it);
        }
        for (const auto& it : quads) {
            std::vector<size_t> quad;
            quad.reserve(it.size());
            for (const auto& v : it)
                quad.push_back(vertexStartIndex + v);
            m_remeshedQuads.push_back(quad);
        }
        if (islandQuadMaterialIds.size() == quads.size()) {
            m_remeshedFaceMaterialIds.insert(m_remeshedFaceMaterialIds.end(),
                islandQuadMaterialIds.begin(), islandQuadMaterialIds.end());
        } else if (hasFaceMaterials) {
            m_remeshedFaceMaterialIds.resize(m_remeshedQuads.size(), -1);
        }
        if (vertexUvsComplete && islandVertexUvs.size() == vertices.size()) {
            m_remeshedVertexUvs.insert(m_remeshedVertexUvs.end(),
                islandVertexUvs.begin(), islandVertexUvs.end());
        }
        if (islandUvsOk && islandFaceUvs.size() == quads.size()) {
            for (const auto& faceUvs : islandFaceUvs)
                m_remeshedFaceUvs.push_back(faceUvs);
        }
        {
            int largestChart = -1;
            bool usable = islandCharts.size() == quads.size();
            for (const int chart : islandCharts) {
                if (chart < 0)
                    usable = false;
                largestChart = std::max(largestChart, chart);
            }
            if (usable && !quads.empty()) {
                for (const int chart : islandCharts)
                    m_remeshedFaceCharts.push_back((int)(chartOffset + (size_t)chart));
                chartOffset += (size_t)largestChart + 1;
            } else if (!quads.empty()) {
                chartsComplete = false;
                ++islandsWithoutCharts;
            }
        }
        if (m_exportUvs && !islandUvsOk)
            uvsComplete = false;
    }

    // Dropping a channel is the right call (a uv attached to the wrong vertex cuts a
    // seam through the middle of a face), but it is a loss the caller paid for with
    // --uv, so it is counted instead of being left to be noticed in the file.  A
    // --no-uv run never gets here with m_exportUvs set, which is what keeps "turned
    // off on purpose" out of the counter.
    bool chartsDropped = false;
    if (!chartsComplete || m_remeshedFaceCharts.size() != m_remeshedQuads.size()) {
        // A --no-uv run leaves the array empty on purpose, so only a run that asked
        // for UVs can lose the partition here.
        chartsDropped = m_exportUvs && !m_remeshedQuads.empty();
        m_remeshedFaceCharts.clear();
    }

    if (!vertexUvsComplete || m_remeshedVertexUvs.size() != m_remeshedVertices.size()) {
        m_diagnostics.uvVertexChannelIncomplete = m_exportUvs;
        m_remeshedVertexUvs.clear();
    }

    if (!uvsComplete || (m_exportUvs && m_remeshedFaceUvs.size() != m_remeshedQuads.size())) {
        if (m_exportUvs) {
            m_diagnostics.uvVertexChannelIncomplete = true;
            m_diagnostics.uvFaceChannelIncomplete = true;
        }
        m_remeshedVertexUvs.clear();
        m_remeshedFaceUvs.clear();
    } else {
        // One normalization for both channels, so a face that falls back to the
        // per-corner chart still lands on the same UV scale as its neighbours.
        bool haveUv = false;
        double minU = 0.0;
        double maxU = 0.0;
        double minV = 0.0;
        double maxV = 0.0;
        const auto consider = [&](const Vector2& uv) {
            minU = haveUv ? std::min(minU, uv.x()) : uv.x();
            maxU = haveUv ? std::max(maxU, uv.x()) : uv.x();
            minV = haveUv ? std::min(minV, uv.y()) : uv.y();
            maxV = haveUv ? std::max(maxV, uv.y()) : uv.y();
            haveUv = true;
        };
        for (const auto& uv : m_remeshedVertexUvs)
            consider(uv);
        for (const auto& faceUvs : m_remeshedFaceUvs)
            for (const auto& uv : faceUvs)
                consider(uv);
        const double extent = haveUv ? std::max(maxU - minU, maxV - minV) : 0.0;
        if (extent > 0.0) {
            const auto normalize = [&](Vector2* uv) {
                uv->setX((uv->x() - minU) / extent);
                uv->setY((uv->y() - minV) / extent);
            };
            for (auto& uv : m_remeshedVertexUvs)
                normalize(&uv);
            for (auto& faceUvs : m_remeshedFaceUvs)
                for (auto& uv : faceUvs)
                    normalize(&uv);
        }
    }

    // The global normalise above only guarantees "everything fits"; it does not
    // stop two charts from occupying the same square, which is exactly what makes
    // a bake smear.  Pack chart by chart afterwards, and keep the numbers so the
    // report can say what happened.
    packRemeshedUvs();
    if (!m_uvPackResult.skipReason.empty()) {
        m_diagnostics.uvPackSkipped = 1;
        m_diagnostics.uvPackSkipReason = m_uvPackResult.skipReason;
    }

    // Hole filling and patch selection used to be silent decisions made deep in
    // the extractor.  Sum what each island actually did so the caller can say
    // "3 holes filled, 1 left open, 2 patches dropped" instead of leaving the
    // user to count boundary edges in another tool.
    m_holeStats = HoleStats();
    m_aspectStats = AspectStats();
    m_aspectStats.threshold = (m_cleanDegenerate && m_maximumAspect > 0.0) ? m_maximumAspect : 0.0;
    m_patchStats = PatchStats();
    m_diagnostics = DiagnosticsStats();
    for (const auto& thread : parameterizationThreads) {
        // Counted before the null check: a refused island is exactly the one that has
        // no remesher left to read statistics from, and an island that produced no
        // faces used to be visible only as a count that came out short.
        if (thread.refused)
            ++m_diagnostics.islandsRefused;
        if (thread.parameterizeFailed)
            ++m_diagnostics.islandsParameterizeFailed;
        if (nullptr == thread.remesher)
            continue;
        const QuadExtractor::ExtractionStats& stats = thread.remesher->extractionStats();
        m_holeStats.filled += stats.holesFilled;
        m_holeStats.ignored += stats.holesIgnored;
        m_holeStats.facesAdded += stats.holeFacesAdded;
        m_holeStats.sealedClosedInput += stats.holesSealedClosedInput;
        m_holeStats.openBoundaryLoopsSkipped += stats.openBoundaryLoopsSkipped;
        m_aspectStats.collapses += stats.aspectClampedEdges;
        m_aspectStats.faces += stats.aspectClampedFaces;
        m_aspectStats.rejected += stats.aspectRejectedFaces;
        m_aspectStats.tooLongRemaining += stats.facesTooLongRemaining;
        m_patchStats.kept += stats.patchesKept;
        m_patchStats.dropped += stats.patchesDropped;
        m_patchStats.weldedVertices += stats.weldedVertices;
        m_diagnostics.vertexUvsDropped += stats.vertexUvsDropped;
        m_diagnostics.qexFallbackIslands += stats.qexFallback ? 1 : 0;
        m_diagnostics.qexCoverageMin = stats.qexCoverage > 0.0 ? std::min(m_diagnostics.qexCoverageMin, stats.qexCoverage) : m_diagnostics.qexCoverageMin;
    }

    // A dropped array is a real loss only when it had something in it; the island
    // count says how many islands reached the clear with no chart to give.
    if (chartsDropped)
        m_diagnostics.chartsInferred = islandsWithoutCharts > 0 ? islandsWithoutCharts : 1;

    // The budget search used to keep its samples inside the cover and throw them
    // away.  Collect them here: requested vs predicted vs actual is the only
    // evidence a caller (or a regression gate) has that the target quads promise
    // was reachable, and the measured yield is what the next run should be told.
    m_budgetSummary = BudgetSummary();
    {
        size_t requestedTotal = 0;
        size_t predictedTotal = 0;
        size_t extractedTotal = 0;
        double uvAreaTotal = 0.0;
        bool anyBudget = false;
        for (const auto& thread : parameterizationThreads) {
            if (nullptr == thread.parameterizer)
                continue;
            const BudgetSummary& island = thread.parameterizer->budgetSummary();
            if (!island.present)
                continue;
            anyBudget = true;
            // facesBeforeHoles is before fixHoles(), so the yield excludes caps.
            if (nullptr != thread.remesher)
                extractedTotal += thread.remesher->extractionStats().facesBeforeHoles;
            uvAreaTotal += island.uvArea;
            m_budgetSummary.efficiency = island.efficiency;
            m_budgetSummary.tolerancePct = island.tolerancePct;
            m_budgetSummary.source = island.source;
            m_budgetSummary.diverged = m_budgetSummary.diverged || island.diverged;
            m_budgetSummary.clamped = m_budgetSummary.clamped || island.clamped;
            // The cap is a property of the run, not of an island: every island gets
            // the same one, so the largest is the answer.
            m_budgetSummary.attemptsRequested = std::max(m_budgetSummary.attemptsRequested,
                island.attemptsRequested);
            m_budgetSummary.attemptsAllowed = std::max(m_budgetSummary.attemptsAllowed,
                island.attemptsAllowed);
            requestedTotal += island.requested;
            predictedTotal += island.predicted;
            for (const auto& sample : island.attempts) {
                if (m_budgetSummary.attempts.size() >= 24) {
                    m_budgetSummary.attemptsTruncated = true;
                    break;
                }
                m_budgetSummary.attempts.push_back(sample);
            }
        }
        m_budgetSummary.present = anyBudget;
        m_budgetSummary.requested = requestedTotal;
        m_budgetSummary.predicted = predictedTotal;
        m_budgetSummary.extracted = extractedTotal;
        m_budgetSummary.uvArea = uvAreaTotal;
    }
    preMirrorGuard.restore();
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
    const long long t_analyzeUs = (long long)(m_inputAnalysisMilliseconds * 1000.0);

    const long long t_decimateUs = decimationStats.timeUs.load();
    const long long t_adaptiveFieldUs = adaptiveFieldTime.load();
    const size_t decimatedIslands = decimationStats.islandsDecimated.load();

    m_phaseReport.clear();
    m_phaseTimings.clear();
    {
        std::ostringstream line;
        // Whole milliseconds hide the per-island steps on a mesh split into many
        // small islands, so keep one decimal place.
        const auto milliseconds = [](long long microseconds) {
            std::ostringstream value;
            value.setf(std::ios::fixed);
            value.precision(1);
            value << (double)microseconds / 1000.0 << " ms";
            return value.str();
        };
        // Every phase lands in two places at once: the line a human reads and the
        // record a script reads.  Keeping them in step here is the only way they
        // cannot drift apart.
        auto phase = [&](const char* name, long long microseconds, bool accumulated = false) {
            line.str(std::string());
            line << name << ": " << milliseconds(microseconds);
            m_phaseReport.push_back(line.str());
            PhaseTiming timing;
            timing.name = name;
            timing.milliseconds = (double)microseconds / 1000.0;
            timing.accumulated = accumulated;
            m_phaseTimings.push_back(timing);
        };

        line.str(std::string());
        line << "Islands: " << islandContexes.size()
             << ", input triangles: " << m_triangles.size();
        m_phaseReport.push_back(line.str());

        phase("Analyze input topology", t_analyzeUs);
        phase("Compute voxel size", t_voxelUs);
        phase("Split into islands", t_splitUs);
        phase("Build island contexts", t_buildUs);

        line.str(std::string());
        if (decimatedIslands > 0) {
            line << "Mesh simplifier: RAN on " << decimatedIslands << " of "
                 << decimationStats.islandsConsidered.load() << " islands, "
                 << decimationStats.trianglesBefore.load() << " -> "
                 << decimationStats.trianglesAfter.load() << " triangles, "
                 << milliseconds(t_decimateUs);
        } else {
            line << "Mesh simplifier: SKIPPED (no island above "
                 << (long long)detail::decimateTriggerRatio << "x target triangle count), "
                 << milliseconds(t_decimateUs);
        }
        m_phaseReport.push_back(line.str());
        {
            PhaseTiming timing;
            timing.name = "Mesh simplifier";
            timing.milliseconds = (double)t_decimateUs / 1000.0;
            timing.accumulated = true;
            m_phaseTimings.push_back(timing);
        }

        // The accumulated figures sum the islands, so on a multi-island mesh they
        // add up to more than the wall clock next to them.  That gap is the point:
        // accumulated / wall is how many cores the phase actually kept busy.
        phase("Adaptive target length field (accumulated)", t_adaptiveFieldUs, true);
        phase("Isotropic remesh (accumulated)",
            resampleTime.load() - t_decimateUs - t_adaptiveFieldUs, true);
        phase("Parameterize (accumulated)", parameterizeTimeAccumulated.load(), true);
        phase("Quad extract (accumulated)", extractTimeAccumulated.load(), true);

        {
            std::lock_guard<std::mutex> lock(m_stageTimingMutex);
            std::sort(m_stageTimes.begin(), m_stageTimes.end(),
                [](const StageTime& first, const StageTime& second) {
                    return first.order < second.order;
                });
            for (const auto& it : m_stageTimes) {
                line.str(std::string());
                line << "    " << it.name << ": " << milliseconds(it.microseconds);
                m_phaseReport.push_back(line.str());
                PhaseTiming timing;
                timing.name = it.name;
                timing.milliseconds = (double)it.microseconds / 1000.0;
                timing.accumulated = true;
                m_phaseTimings.push_back(timing);
            }
        }

        phase("Isotropic phase wall clock", t_isotropicWallUs);
        phase("Parameterize phase wall clock", t_parameterizeWallUs);
        phase("Parallel phase wall clock", t_parallelWallUs);

        {
            const long long accumulated = resampleTime.load()
                + parameterizeTimeAccumulated.load() + extractTimeAccumulated.load();
            // The utilisation comes from the process CPU clock, not from the
            // per-island timers: those sum work that one island did on one
            // thread, so a single-shell input reads exactly 1.00 no matter how
            // many cores the run held, and a caller cannot use it as a gate.
            // CPU time over the same window is the same question asked of the
            // OS, so the number rises on its own once the phases spread their
            // work across threads; it reads about 1.0 today because one island
            // is one unit of parallelism, which is a fact about the schedule
            // and not about the measurement.
            long long cpuUs = 0;
            if (t_parallelCpuStartUs > 0 && t_parallelCpuEndUs > t_parallelCpuStartUs)
                cpuUs = t_parallelCpuEndUs - t_parallelCpuStartUs;
            line.str(std::string());
            line.setf(std::ios::fixed);
            line.precision(2);
            if (cpuUs > 0 && t_parallelWallUs > 0) {
                m_coresBusy = (double)cpuUs / (double)t_parallelWallUs;
                line << "Cores kept busy across the parallel phase: "
                     << m_coresBusy
                     << " (CPU time " << milliseconds(cpuUs) << " / wall clock "
                     << milliseconds(t_parallelWallUs) << ")";
            } else {
                // No process CPU clock on this platform: keep the old island-sum
                // figure and say which one this is, so the number is never read
                // as a measurement it is not.
                m_coresBusy = (t_parallelWallUs > 0)
                    ? (double)accumulated / (double)t_parallelWallUs
                    : 0.0;
                line << "Cores kept busy across the parallel phase: "
                     << m_coresBusy
                     << " (island time sum " << milliseconds(accumulated)
                     << "; process CPU time is unreadable on this platform)";
            }
            m_phaseReport.push_back(line.str());
            PhaseTiming timing;
            timing.name = "Cores kept busy";
            timing.milliseconds = m_coresBusy;
            m_phaseTimings.push_back(timing);
        }

        phase("Merge islands", t_mergeUs);
        phase("Total", t_totalUs);
    }

    if (m_reportEnabled) {
        for (const auto& line : m_phaseReport)
            Log::write(Log::Normal, line + "\n");
    }

#if AUTO_REMESHER_DEBUG
    Log::write(Log::Debug, "Remesh done\n");
#endif

    if (nullptr != m_progressHandler)
        m_progressHandler(m_tag, 1.0, "Done");

    return true;
}

void AutoRemesher::analyzeInput()
{
    if (m_inputAnalyzed)
        return;
    const auto start = std::chrono::high_resolution_clock::now();
    m_inputStats = analyzeTopology(m_vertices, m_triangles);
    const auto end = std::chrono::high_resolution_clock::now();
    m_inputAnalysisMilliseconds = (double)std::chrono::duration_cast<std::chrono::microseconds>(end - start).count() / 1000.0;
    m_inputAnalyzed = true;
}

}
