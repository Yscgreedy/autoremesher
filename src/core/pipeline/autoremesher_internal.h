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

// Pipeline helpers shared by the AutoRemesher stages.
//
// The progress phase constants, the process CPU clock and the sharp edge vertex
// mask are used by both the preparation passes (autoremesher_prepare.cpp) and
// remesh() itself, so they are inline here rather than anonymous functions of
// the one file the class used to be implemented in.
#ifndef AUTO_REMESHER_PIPELINE_INTERNAL_H
#define AUTO_REMESHER_PIPELINE_INTERNAL_H

#include <AutoRemesher/AutoRemesher>
#include <algorithm>
#include <cmath>
#include <core/base/logging.h>
#include <cstdint>
#include <limits>
#include <meshoptimizer.h>
#include <unordered_map>
#include <utility>
#include <vector>
#if defined(_WIN32)
#include <windows.h>
#endif
#if defined(__has_include)
#if __has_include(<oneapi/tbb/blocked_range.h>)
#include <oneapi/tbb/blocked_range.h>
#else
#include <tbb/blocked_range.h>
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
#include <tbb/parallel_for.h>
#include <tbb/parallel_sort.h>
#endif

namespace AutoRemesher {
namespace detail {

    const float parallelPhaseBegin = 0.03f;
    const float parallelPhaseEnd = 0.95f;

    // CPU time of the whole process, in microseconds, or 0 where the platform
    // cannot say.  std::clock() is not an option: on Windows it returns wall clock,
    // so a utilisation computed from it would always read 1.00 - exactly the
    // number this exists to disbelieve.
    inline long long processCpuTimeUs()
    {
#if defined(_WIN32)
        FILETIME creationTime, exitTime, kernelTime, userTime;
        if (!GetProcessTimes(GetCurrentProcess(), &creationTime, &exitTime, &kernelTime, &userTime))
            return 0;
        ULARGE_INTEGER kernel, user;
        kernel.LowPart = kernelTime.dwLowDateTime;
        kernel.HighPart = kernelTime.dwHighDateTime;
        user.LowPart = userTime.dwLowDateTime;
        user.HighPart = userTime.dwHighDateTime;
        // FILETIME counts 100 ns units, sum first so a > 4 s user time cannot wrap.
        return (long long)((kernel.QuadPart + user.QuadPart) / 10);
#elif defined(CLOCK_PROCESS_CPUTIME_ID)
        struct timespec now;
        if (0 != clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &now))
            return 0;
        return (long long)now.tv_sec * 1000000LL + (long long)now.tv_nsec / 1000;
#else
        return 0;
#endif
    }

    // How an island's own 0..1 progress splits across its three stages, from the
    // measured cost of each on a typical model.  The phase report prints the
    // real accumulated times, so these can be re-checked against a run.
    const float islandResampleEnd = 0.17f;
    const float islandParameterizeEnd = 0.50f;
    // Quad extraction runs from islandParameterizeEnd to 1.0.

    const double decimateTriggerRatio = 8.0;
    const double decimateTargetRatio = 4.0;

    inline void markSharpEdgeVertices(const std::vector<Vector3>& vertices,
        const std::vector<unsigned int>& indices,
        double sharpEdgeRadians,
        std::vector<unsigned char>& vertexLock)
    {
        const size_t faceCount = indices.size() / 3;

        std::vector<Vector3> faceNormals(faceCount);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, faceCount),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t i = range.begin(); i != range.end(); ++i) {
                    faceNormals[i] = Vector3::normal(vertices[indices[i * 3 + 0]],
                        vertices[indices[i * 3 + 1]],
                        vertices[indices[i * 3 + 2]]);
                }
            });

        std::vector<std::pair<uint64_t, unsigned int>> edges(faceCount * 3);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, faceCount),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t i = range.begin(); i != range.end(); ++i) {
                    for (size_t j = 0; j < 3; ++j) {
                        unsigned int first = indices[i * 3 + j];
                        unsigned int second = indices[i * 3 + (j + 1) % 3];
                        if (first > second)
                            std::swap(first, second);
                        edges[i * 3 + j] = { ((uint64_t)first << 32) | second, (unsigned int)i };
                    }
                }
            });
        // Every (edge, face) pair is distinct, so the parallel sort produces the
        // same order the serial one did.
        tbb::parallel_sort(edges.begin(), edges.end());

        for (size_t i = 0; i + 1 < edges.size(); ++i) {
            if (edges[i].first != edges[i + 1].first)
                continue;
            if (Vector3::angle(faceNormals[edges[i].second],
                    faceNormals[edges[i + 1].second])
                < sharpEdgeRadians)
                continue;
            vertexLock[(size_t)(edges[i].first >> 32)] |= meshopt_SimplifyVertex_Priority;
            vertexLock[(size_t)(edges[i].first & 0xffffffffu)] |= meshopt_SimplifyVertex_Priority;
        }
    }

    struct DensityCellKey {
        int x = 0;
        int y = 0;
        int z = 0;
        bool operator==(const DensityCellKey& other) const
        {
            return x == other.x && y == other.y && z == other.z;
        }
    };

    struct DensityCellHash {
        size_t operator()(const DensityCellKey& key) const
        {
            return ((size_t)(key.x * 73856093) ^ (size_t)(key.y * 19349663) ^ (size_t)(key.z * 83492791));
        }
    };

    inline std::vector<double> mapVertexDensityToPoints(
        const std::vector<Vector3>& sourceVertices,
        const std::vector<double>& sourceWeights,
        const std::vector<Vector3>& queryPoints,
        double voxelSize)
    {
        std::vector<double> result(queryPoints.size(), 1.0);
        if (sourceVertices.empty() || sourceWeights.size() != sourceVertices.size() || queryPoints.empty())
            return result;

        const double cellSize = std::max(1e-9, voxelSize * 2.0);
        auto cellOf = [cellSize](const Vector3& p) -> DensityCellKey {
            return {
                (int)std::floor(p.x() / cellSize),
                (int)std::floor(p.y() / cellSize),
                (int)std::floor(p.z() / cellSize)
            };
        };

        std::unordered_map<DensityCellKey, std::vector<size_t>, DensityCellHash> grid;
        grid.reserve(sourceVertices.size() * 2);
        for (size_t i = 0; i < sourceVertices.size(); ++i)
            grid[cellOf(sourceVertices[i])].push_back(i);

        const int maxRing = 4;
        tbb::parallel_for(tbb::blocked_range<size_t>(0, queryPoints.size()),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t qi = range.begin(); qi != range.end(); ++qi) {
                    const Vector3& q = queryPoints[qi];
                    const DensityCellKey center = cellOf(q);
                    double bestDist2 = std::numeric_limits<double>::max();
                    size_t bestIdx = (size_t)-1;
                    int bestRing = maxRing + 1;
                    for (int ring = 0; ring <= maxRing && ring <= bestRing; ++ring) {
                        for (int x = center.x - ring; x <= center.x + ring; ++x) {
                            for (int y = center.y - ring; y <= center.y + ring; ++y) {
                                for (int z = center.z - ring; z <= center.z + ring; ++z) {
                                    if (ring > 0) {
                                        const bool onShell = std::abs(x - center.x) == ring
                                            || std::abs(y - center.y) == ring
                                            || std::abs(z - center.z) == ring;
                                        if (!onShell)
                                            continue;
                                    }
                                    const auto it = grid.find({ x, y, z });
                                    if (it == grid.end())
                                        continue;
                                    for (size_t vi : it->second) {
                                        const double d2 = (sourceVertices[vi] - q).lengthSquared();
                                        if (d2 < bestDist2) {
                                            bestDist2 = d2;
                                            bestIdx = vi;
                                            bestRing = std::max(std::abs(x - center.x),
                                                std::max(std::abs(y - center.y), std::abs(z - center.z)));
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if ((size_t)-1 != bestIdx)
                        result[qi] = std::max(0.25, std::min(4.0, sourceWeights[bestIdx]));
                }
            });
        return result;
    }

    inline SkinningData mapSkinningToPoints(
        const std::vector<Vector3>& sourceVertices,
        const SkinningData& sourceSkinning,
        const std::vector<Vector3>& queryPoints,
        double voxelSize)
    {
        SkinningData result;
        if (!sourceSkinning.valid(sourceVertices.size()) || queryPoints.empty())
            return result;

        result.boneDirections = sourceSkinning.boneDirections;
        result.vertexJoints.assign(queryPoints.size(), std::array<int, 4> { -1, -1, -1, -1 });
        result.vertexWeights.assign(queryPoints.size(), std::array<double, 4> { 0.0, 0.0, 0.0, 0.0 });

        const double cellSize = std::max(1e-9, voxelSize * 2.0);
        auto cellOf = [cellSize](const Vector3& p) -> DensityCellKey {
            return {
                (int)std::floor(p.x() / cellSize),
                (int)std::floor(p.y() / cellSize),
                (int)std::floor(p.z() / cellSize)
            };
        };

        std::unordered_map<DensityCellKey, std::vector<size_t>, DensityCellHash> grid;
        grid.reserve(sourceVertices.size() * 2);
        for (size_t i = 0; i < sourceVertices.size(); ++i)
            grid[cellOf(sourceVertices[i])].push_back(i);

        const int maxRing = 4;
        tbb::parallel_for(tbb::blocked_range<size_t>(0, queryPoints.size()),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t qi = range.begin(); qi != range.end(); ++qi) {
                    const Vector3& q = queryPoints[qi];
                    const DensityCellKey center = cellOf(q);
                    double bestDist2 = std::numeric_limits<double>::max();
                    size_t bestIdx = (size_t)-1;
                    int bestRing = maxRing + 1;
                    for (int ring = 0; ring <= maxRing && ring <= bestRing; ++ring) {
                        for (int x = center.x - ring; x <= center.x + ring; ++x) {
                            for (int y = center.y - ring; y <= center.y + ring; ++y) {
                                for (int z = center.z - ring; z <= center.z + ring; ++z) {
                                    if (ring > 0) {
                                        const bool onShell = std::abs(x - center.x) == ring
                                            || std::abs(y - center.y) == ring
                                            || std::abs(z - center.z) == ring;
                                        if (!onShell)
                                            continue;
                                    }
                                    const auto it = grid.find({ x, y, z });
                                    if (it == grid.end())
                                        continue;
                                    for (size_t vi : it->second) {
                                        const double d2 = (sourceVertices[vi] - q).lengthSquared();
                                        if (d2 < bestDist2) {
                                            bestDist2 = d2;
                                            bestIdx = vi;
                                            bestRing = std::max(std::abs(x - center.x),
                                                std::max(std::abs(y - center.y), std::abs(z - center.z)));
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if ((size_t)-1 != bestIdx) {
                        result.vertexJoints[qi] = sourceSkinning.vertexJoints[bestIdx];
                        result.vertexWeights[qi] = sourceSkinning.vertexWeights[bestIdx];
                    }
                }
            });
        return result;
    }

    inline std::vector<int> mapFaceMaterialsToCentroids(
        const std::vector<Vector3>& sourceVertices,
        const std::vector<std::vector<size_t>>& sourceFaces,
        const std::vector<int>& sourceMaterials,
        const std::vector<Vector3>& targetVertices,
        const std::vector<std::vector<size_t>>& targetFaces,
        double voxelSize)
    {
        std::vector<int> result(targetFaces.size(), -1);
        if (sourceFaces.empty() || sourceMaterials.size() != sourceFaces.size() || targetFaces.empty())
            return result;

        std::vector<Vector3> srcCentroids(sourceFaces.size());
        for (size_t f = 0; f < sourceFaces.size(); ++f) {
            const auto& face = sourceFaces[f];
            if (face.empty())
                continue;
            Vector3 c;
            for (size_t v : face)
                c = c + sourceVertices[v];
            srcCentroids[f] = c / (double)face.size();
        }

        const double cellSize = std::max(1e-9, voxelSize * 2.0);
        auto cellOf = [cellSize](const Vector3& p) -> DensityCellKey {
            return {
                (int)std::floor(p.x() / cellSize),
                (int)std::floor(p.y() / cellSize),
                (int)std::floor(p.z() / cellSize)
            };
        };

        std::unordered_map<DensityCellKey, std::vector<size_t>, DensityCellHash> grid;
        grid.reserve(srcCentroids.size() * 2);
        for (size_t f = 0; f < srcCentroids.size(); ++f)
            grid[cellOf(srcCentroids[f])].push_back(f);

        const int maxRing = 6;
        tbb::parallel_for(tbb::blocked_range<size_t>(0, targetFaces.size()),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t tf = range.begin(); tf != range.end(); ++tf) {
                    const auto& face = targetFaces[tf];
                    if (face.empty())
                        continue;
                    Vector3 q;
                    for (size_t v : face)
                        q = q + targetVertices[v];
                    q = q / (double)face.size();
                    const DensityCellKey center = cellOf(q);
                    double bestDist2 = std::numeric_limits<double>::max();
                    size_t bestFace = (size_t)-1;
                    int bestRing = maxRing + 1;
                    for (int ring = 0; ring <= maxRing && ring <= bestRing; ++ring) {
                        for (int x = center.x - ring; x <= center.x + ring; ++x) {
                            for (int y = center.y - ring; y <= center.y + ring; ++y) {
                                for (int z = center.z - ring; z <= center.z + ring; ++z) {
                                    if (ring > 0) {
                                        const bool onShell = std::abs(x - center.x) == ring
                                            || std::abs(y - center.y) == ring
                                            || std::abs(z - center.z) == ring;
                                        if (!onShell)
                                            continue;
                                    }
                                    const auto it = grid.find({ x, y, z });
                                    if (it == grid.end())
                                        continue;
                                    for (size_t sf : it->second) {
                                        const double d2 = (srcCentroids[sf] - q).lengthSquared();
                                        if (d2 < bestDist2) {
                                            bestDist2 = d2;
                                            bestFace = sf;
                                            bestRing = std::max(std::abs(x - center.x),
                                                std::max(std::abs(y - center.y), std::abs(z - center.z)));
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if ((size_t)-1 != bestFace)
                        result[tf] = sourceMaterials[bestFace];
                }
            });
        return result;
    }

    // Area of an isotropic target triangle of side `voxelSize`: sqrt(3)/4 * s^2.
    constexpr double kEquilateralTriangleAreaFactor = 0.86602540378 * 0.5;

    inline double meshArea(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles)
    {
        double area = 0.0;
        for (const auto& it : triangles)
            area += Vector3::area(vertices[it[0]], vertices[it[1]], vertices[it[2]]);
        return area;
    }

    // Estimated target triangle count for one island at `voxelSize`, shared by
    // the pre-isotropic upsample and decimate gates so both compare against the
    // exact same density target.
    inline double estimateIslandTargetTriangles(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles,
        double voxelSize)
    {
        if (triangles.empty() || !(voxelSize > 0.0))
            return 0.0;
        const double targetTriangleArea = voxelSize * voxelSize * kEquilateralTriangleAreaFactor;
        if (!(targetTriangleArea > 0.0))
            return 0.0;
        return meshArea(vertices, triangles) / targetTriangleArea;
    }

} // namespace detail
} // namespace AutoRemesher

#endif
