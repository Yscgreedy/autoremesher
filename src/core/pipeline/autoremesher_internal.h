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
#include <AutoRemesher/FeatureGraph>
#include <AutoRemesher/MeshSeparator>
#include <AutoRemesher/Parameterizer>
#include <AutoRemesher/QuadExtractor>
#include <AutoRemesher/SkinTransfer>
#include <algorithm>
#include <cmath>
#include <core/base/logging.h>
#include <cstdint>
#include <limits>
#include <meshoptimizer.h>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>
#if defined(_WIN32)
#include <windows.h>
#endif
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/parallel_sort.h>

namespace AutoRemesher::detail {

// The nested split is only reachable for meshes whose vertex indices exceed
// 32 bits, and the pipeline still needs the flat form afterwards.  This walks
// the nested result in the order MeshSeparator::splitToIslands produced it.
inline bool flattenIslandSet(const std::vector<std::vector<std::vector<size_t>>>& nested,
    IslandSet* out)
{
    out->faceOffsets.clear();
    out->faceIndices.clear();
    out->faceOffsets.push_back(0);
    for (const auto& island : nested) {
        for (const auto& face : island) {
            for (const size_t vertex : face) {
                if (vertex > 0xffffffffu)
                    return false;
                out->faceIndices.push_back(static_cast<uint32_t>(vertex));
            }
        }
        out->faceOffsets.push_back(out->faceIndices.size());
    }
    return true;
}

} // namespace AutoRemesher::detail

namespace AutoRemesher::detail {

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

inline void markSharpEdgeVertices(std::span<const Vector3> vertices,
    std::span<const unsigned int> indices,
    double sharpEdgeRadians,
    std::vector<unsigned char>& vertexLock,
    const std::vector<int>* faceMaterialIds = nullptr)
{
    const size_t faceCount = indices.size() / 3;
    const bool hasMaterials = nullptr != faceMaterialIds && faceMaterialIds->size() == faceCount;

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

    std::vector<uint16_t> featureDegree(vertices.size(), 0);
    for (size_t i = 0; i < edges.size();) {
        size_t j = i + 1;
        while (j < edges.size() && edges[j].first == edges[i].first)
            ++j;
        const size_t runLen = j - i;
        bool isFeature = false;
        if (runLen == 1 || runLen > 2) {
            isFeature = true;
        } else {
            const unsigned int f0 = edges[i].second;
            const unsigned int f1 = edges[i + 1].second;
            if (hasMaterials && (*faceMaterialIds)[f0] != (*faceMaterialIds)[f1]) {
                isFeature = true;
            } else if (sharpEdgeRadians > 0.0
                && Vector3::angle(faceNormals[f0], faceNormals[f1]) >= sharpEdgeRadians) {
                isFeature = true;
            }
        }
        if (isFeature) {
            const size_t u = static_cast<size_t>(edges[i].first >> 32);
            const size_t v = static_cast<size_t>(edges[i].first & 0xffffffffu);
            if (u < featureDegree.size() && featureDegree[u] < 65535)
                ++featureDegree[u];
            if (v < featureDegree.size() && featureDegree[v] < 65535)
                ++featureDegree[v];
        }
        i = j;
    }

    for (size_t v = 0; v < featureDegree.size() && v < vertexLock.size(); ++v) {
        if (featureDegree[v] > 0)
            vertexLock[v] |= meshopt_SimplifyVertex_Priority;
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
                    result[qi] = std::clamp(sourceWeights[bestIdx], 0.25, 4.0);
            }
        });
    return result;
}

inline std::vector<Vector3> computeAreaWeightedVertexNormals(
    const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces)
{
    std::vector<Vector3> normals(vertices.size(), Vector3(0.0, 0.0, 0.0));
    for (const std::vector<size_t>& face : faces) {
        if (face.size() < 3)
            continue;
        for (size_t i = 1; i + 1 < face.size(); ++i) {
            const size_t a = face[0];
            const size_t b = face[i];
            const size_t c = face[i + 1];
            if (a >= vertices.size() || b >= vertices.size() || c >= vertices.size())
                continue;
            const Vector3 cross = Vector3::crossProduct(vertices[b] - vertices[a], vertices[c] - vertices[a]);
            normals[a] = normals[a] + cross;
            normals[b] = normals[b] + cross;
            normals[c] = normals[c] + cross;
        }
    }
    for (Vector3& normal : normals) {
        if (normal.lengthSquared() > 1e-24)
            normal = normal.normalized();
        else
            normal = Vector3(0.0, 1.0, 0.0);
    }
    return normals;
}

inline std::vector<int> computeVertexMaterialsFromFaces(
    size_t vertexCount,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<int>* faceMaterials)
{
    std::vector<int> vertexMaterials;
    if (nullptr == faceMaterials || faceMaterials->size() != faces.size() || faces.empty())
        return vertexMaterials;
    vertexMaterials.assign(vertexCount, -1);
    for (size_t f = 0; f < faces.size(); ++f) {
        const int mat = (*faceMaterials)[f];
        if (mat < 0)
            continue;
        for (const size_t v : faces[f]) {
            if (v < vertexMaterials.size() && vertexMaterials[v] < 0)
                vertexMaterials[v] = mat;
        }
    }
    return vertexMaterials;
}

inline bool blendTriangleSkinWeights(
    const SkinningData& sourceSkin,
    const std::vector<size_t>& triangle,
    const double barycentric[3],
    std::array<int, 4>* jointsOut,
    std::array<double, 4>* weightsOut)
{
    if (triangle.size() < 3)
        return false;
    const size_t jointCount = sourceSkin.boneDirections.size();
    struct Influence {
        int joint = -1;
        double weight = 0.0;
    };
    std::vector<Influence> influences;
    influences.reserve(12);
    for (size_t corner = 0; corner < 3; ++corner) {
        const size_t vertex = triangle[corner];
        if (vertex >= sourceSkin.vertexJoints.size() || vertex >= sourceSkin.vertexWeights.size())
            continue;
        for (int slot = 0; slot < 4; ++slot) {
            const int joint = sourceSkin.vertexJoints[vertex][static_cast<size_t>(slot)];
            const double weight = sourceSkin.vertexWeights[vertex][static_cast<size_t>(slot)];
            if (joint < 0 || static_cast<size_t>(joint) >= jointCount
                || !(weight > 0.0) || !std::isfinite(weight))
                continue;
            const double scaled = barycentric[corner] * weight;
            if (!(scaled > 0.0))
                continue;
            bool merged = false;
            for (Influence& influence : influences) {
                if (influence.joint == joint) {
                    influence.weight += scaled;
                    merged = true;
                    break;
                }
            }
            if (!merged)
                influences.push_back(Influence { joint, scaled });
        }
    }
    if (influences.empty())
        return false;
    std::sort(influences.begin(), influences.end(), [](const Influence& first, const Influence& second) {
        if (first.weight != second.weight)
            return first.weight > second.weight;
        return first.joint < second.joint;
    });
    if (influences.size() > 4)
        influences.resize(4);
    double sum = 0.0;
    for (const Influence& influence : influences)
        sum += influence.weight;
    if (!(sum > 1e-15) || !std::isfinite(sum))
        return false;
    *jointsOut = { { -1, -1, -1, -1 } };
    *weightsOut = { { 0.0, 0.0, 0.0, 0.0 } };
    for (size_t i = 0; i < influences.size(); ++i) {
        (*jointsOut)[i] = influences[i].joint;
        (*weightsOut)[i] = influences[i].weight / sum;
    }
    return true;
}

inline SkinningData mapSkinningToPoints(
    const std::vector<Vector3>& sourceVertices,
    const std::vector<std::vector<size_t>>& sourceTriangles,
    const SkinningData& sourceSkinning,
    const std::vector<Vector3>& targetVertices,
    const std::vector<std::vector<size_t>>& targetTriangles,
    const std::vector<int>* sourceFaceMaterials = nullptr,
    const std::vector<int>* targetFaceMaterials = nullptr,
    double normalCosine = 0.25881904510252074)
{
    SkinningData result;
    if (!sourceSkinning.valid(sourceVertices.size()) || targetVertices.empty())
        return result;

    result.boneDirections = sourceSkinning.boneDirections;
    result.jointNames = sourceSkinning.jointNames;
    result.jointPositions = sourceSkinning.jointPositions;
    result.vertexJoints.assign(targetVertices.size(), std::array<int, 4> { { -1, -1, -1, -1 } });
    result.vertexWeights.assign(targetVertices.size(), std::array<double, 4> { { 0.0, 0.0, 0.0, 0.0 } });

    if (sourceTriangles.empty() || targetTriangles.empty())
        return result;

    const std::vector<Vector3> targetNormals = computeAreaWeightedVertexNormals(targetVertices, targetTriangles);
    const std::vector<int> targetVertexMaterials = computeVertexMaterialsFromFaces(
        targetVertices.size(), targetTriangles, targetFaceMaterials);
    const std::vector<int>* sourceMaterialsPtr = (nullptr != sourceFaceMaterials
                                                     && sourceFaceMaterials->size() == sourceTriangles.size())
        ? sourceFaceMaterials
        : nullptr;
    const std::vector<int>* targetMaterialsPtr = targetVertexMaterials.empty() ? nullptr : &targetVertexMaterials;

    SkinTransferOptions options;
    options.normalCosine = normalCosine;
    options.requireSameMaterial = true;
    const std::vector<VertexSourceHit> hits = SkinTransfer::mapVertices(
        sourceVertices, sourceTriangles, sourceMaterialsPtr,
        targetVertices, targetNormals, targetMaterialsPtr, options);

    tbb::parallel_for(tbb::blocked_range<size_t>(0, targetVertices.size()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t vi = range.begin(); vi != range.end(); ++vi) {
                const VertexSourceHit& hit = hits[vi];
                if (hit.triangle >= sourceTriangles.size())
                    continue;
                std::array<int, 4> joints;
                std::array<double, 4> weights;
                if (blendTriangleSkinWeights(sourceSkinning, sourceTriangles[hit.triangle], hit.barycentric, &joints, &weights)) {
                    result.vertexJoints[vi] = joints;
                    result.vertexWeights[vi] = weights;
                }
            }
        });
    return result;
}

inline SkinningData mapSkinningToPoints(
    const std::vector<Vector3>& sourceVertices,
    const SkinningData& sourceSkinning,
    const std::vector<Vector3>& queryPoints,
    double voxelSize,
    const std::vector<Vector3>* sourceNormals = nullptr,
    const std::vector<Vector3>* queryNormals = nullptr,
    const std::vector<int>* sourceMaterials = nullptr,
    const std::vector<int>* queryMaterials = nullptr,
    double normalCosine = 0.25881904510252074)
{
    SkinningData result;
    if (!sourceSkinning.valid(sourceVertices.size()) || queryPoints.empty())
        return result;

    result.boneDirections = sourceSkinning.boneDirections;
    result.jointNames = sourceSkinning.jointNames;
    result.jointPositions = sourceSkinning.jointPositions;
    result.vertexJoints.assign(queryPoints.size(), std::array<int, 4> { { -1, -1, -1, -1 } });
    result.vertexWeights.assign(queryPoints.size(), std::array<double, 4> { { 0.0, 0.0, 0.0, 0.0 } });

    const bool hasNormals = nullptr != sourceNormals && nullptr != queryNormals
        && sourceNormals->size() == sourceVertices.size()
        && queryNormals->size() == queryPoints.size();
    const bool hasMaterials = nullptr != sourceMaterials && nullptr != queryMaterials
        && sourceMaterials->size() == sourceVertices.size()
        && queryMaterials->size() == queryPoints.size();
    const bool useGating = hasNormals || hasMaterials;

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
                Vector3 qn(0.0, 1.0, 0.0);
                if (hasNormals) {
                    const double qLen = (*queryNormals)[qi].length();
                    if (qLen > 1e-15)
                        qn = (*queryNormals)[qi] / qLen;
                }
                const int qMat = hasMaterials ? (*queryMaterials)[qi] : -1;
                const DensityCellKey center = cellOf(q);
                double bestGatedDist2 = std::numeric_limits<double>::max();
                size_t bestGatedIdx = (size_t)-1;
                double bestAnyDist2 = std::numeric_limits<double>::max();
                size_t bestAnyIdx = (size_t)-1;
                for (int ring = 0; ring <= maxRing; ++ring) {
                    if (ring > 0) {
                        const double lower = (ring - 1) * cellSize;
                        const double lower2 = lower * lower;
                        const bool anySettled = (size_t)-1 != bestAnyIdx && bestAnyDist2 <= lower2;
                        const bool gatedSettled = !useGating
                            || ((size_t)-1 != bestGatedIdx && bestGatedDist2 <= lower2);
                        if (anySettled && gatedSettled)
                            break;
                    }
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
                                    const bool betterAny = (size_t)-1 == bestAnyIdx
                                        || d2 < bestAnyDist2 - 1e-18
                                        || (std::fabs(d2 - bestAnyDist2) <= 1e-18 && vi < bestAnyIdx);
                                    if (betterAny) {
                                        bestAnyDist2 = d2;
                                        bestAnyIdx = vi;
                                    }
                                    if (!useGating)
                                        continue;
                                    bool normalPass = true;
                                    if (hasNormals) {
                                        const double sLen = (*sourceNormals)[vi].length();
                                        normalPass = sLen > 1e-15
                                            && Vector3::dotProduct((*sourceNormals)[vi] / sLen, qn) >= normalCosine;
                                    }
                                    bool materialPass = true;
                                    if (hasMaterials && qMat >= 0) {
                                        const int sMat = (*sourceMaterials)[vi];
                                        materialPass = sMat < 0 || sMat == qMat;
                                    }
                                    if (normalPass && materialPass) {
                                        const bool betterGated = (size_t)-1 == bestGatedIdx
                                            || d2 < bestGatedDist2 - 1e-18
                                            || (std::fabs(d2 - bestGatedDist2) <= 1e-18 && vi < bestGatedIdx);
                                        if (betterGated) {
                                            bestGatedDist2 = d2;
                                            bestGatedIdx = vi;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                const size_t chosen = ((size_t)-1 != bestGatedIdx) ? bestGatedIdx : bestAnyIdx;
                if ((size_t)-1 != chosen) {
                    result.vertexJoints[qi] = sourceSkinning.vertexJoints[chosen];
                    result.vertexWeights[qi] = sourceSkinning.vertexWeights[chosen];
                }
            }
        });
    return result;
}

// Deterministic normal-aware nearest-face group projection (#104).
// Prefers source triangles whose face normal aligns with the target face normal
// (dot >= 0.25) so thin double-sided shells (cloth/panels) do not bleed groups
// across front/back faces; falls back to the closest source centroid otherwise.
inline std::vector<int> mapFaceGroupsToQuads(
    const std::vector<Vector3>& sourceVertices,
    const std::vector<std::vector<size_t>>& sourceFaces,
    const std::vector<int>& sourceGroups,
    const std::vector<Vector3>& targetVertices,
    const std::vector<std::vector<size_t>>& targetFaces)
{
    std::vector<int> result(targetFaces.size(), -1);
    if (sourceVertices.empty() || sourceFaces.empty() || sourceGroups.size() != sourceFaces.size()
        || targetVertices.empty() || targetFaces.empty())
        return result;

    Vector3 bboxMin = sourceVertices[0];
    Vector3 bboxMax = sourceVertices[0];
    for (const Vector3& v : sourceVertices) {
        for (int axis = 0; axis < 3; ++axis) {
            bboxMin[axis] = std::min(bboxMin[axis], v[axis]);
            bboxMax[axis] = std::max(bboxMax[axis], v[axis]);
        }
    }
    const double diagonal = (bboxMax - bboxMin).length();
    const double cellSize = std::max(1e-9,
        (diagonal > 0.0 ? diagonal : 1.0) / std::max(1.0, std::cbrt(static_cast<double>(sourceFaces.size()))));

    std::vector<Vector3> srcCentroids(sourceFaces.size());
    std::vector<Vector3> srcNormals(sourceFaces.size());
    std::vector<unsigned char> srcValid(sourceFaces.size(), 0);
    for (size_t f = 0; f < sourceFaces.size(); ++f) {
        const auto& face = sourceFaces[f];
        if (face.size() < 3)
            continue;
        bool ok = true;
        Vector3 c;
        for (const size_t v : face) {
            if (v >= sourceVertices.size()) {
                ok = false;
                break;
            }
            c = c + sourceVertices[v];
        }
        if (!ok)
            continue;
        srcCentroids[f] = c / static_cast<double>(face.size());
        const Vector3 n = Vector3::crossProduct(
            sourceVertices[face[1]] - sourceVertices[face[0]],
            sourceVertices[face[2]] - sourceVertices[face[0]]);
        if (n.lengthSquared() > 1e-24)
            srcNormals[f] = n.normalized();
        srcValid[f] = 1;
    }

    auto cellOf = [cellSize](const Vector3& p) -> DensityCellKey {
        return {
            static_cast<int>(std::floor(p.x() / cellSize)),
            static_cast<int>(std::floor(p.y() / cellSize)),
            static_cast<int>(std::floor(p.z() / cellSize))
        };
    };

    std::unordered_map<DensityCellKey, std::vector<size_t>, DensityCellHash> grid;
    grid.reserve(srcCentroids.size() * 2);
    for (size_t f = 0; f < srcCentroids.size(); ++f) {
        if (srcValid[f])
            grid[cellOf(srcCentroids[f])].push_back(f);
    }
    if (grid.empty())
        return result;

    const int maxRing = 6;
    const auto isBetter = [](double d2, size_t idx, double bestD2, size_t bestIdx) -> bool {
        if (bestIdx == static_cast<size_t>(-1))
            return true;
        if (d2 < bestD2 - 1e-18)
            return true;
        if (d2 > bestD2 + 1e-18)
            return false;
        return idx < bestIdx;
    };

    tbb::parallel_for(tbb::blocked_range<size_t>(0, targetFaces.size()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t tf = range.begin(); tf != range.end(); ++tf) {
                const auto& face = targetFaces[tf];
                if (face.size() < 3)
                    continue;
                bool ok = true;
                Vector3 q;
                for (const size_t v : face) {
                    if (v >= targetVertices.size()) {
                        ok = false;
                        break;
                    }
                    q = q + targetVertices[v];
                }
                if (!ok)
                    continue;
                q = q / static_cast<double>(face.size());
                Vector3 qNormal;
                const Vector3 rawN = Vector3::crossProduct(
                    targetVertices[face[1]] - targetVertices[face[0]],
                    targetVertices[face[2]] - targetVertices[face[0]]);
                const bool haveQNormal = rawN.lengthSquared() > 1e-24;
                if (haveQNormal)
                    qNormal = rawN.normalized();

                const DensityCellKey center = cellOf(q);
                double bestAlignedD2 = std::numeric_limits<double>::max();
                size_t bestAlignedFace = static_cast<size_t>(-1);
                double bestAnyD2 = std::numeric_limits<double>::max();
                size_t bestAnyFace = static_cast<size_t>(-1);

                for (int ring = 0; ring <= maxRing; ++ring) {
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
                                for (const size_t sf : it->second) {
                                    const double d2 = (srcCentroids[sf] - q).lengthSquared();
                                    if (isBetter(d2, sf, bestAnyD2, bestAnyFace)) {
                                        bestAnyD2 = d2;
                                        bestAnyFace = sf;
                                    }
                                    const bool aligned = !haveQNormal || srcNormals[sf].lengthSquared() < 1e-24
                                        || Vector3::dotProduct(srcNormals[sf], qNormal) >= 0.25;
                                    if (aligned && isBetter(d2, sf, bestAlignedD2, bestAlignedFace)) {
                                        bestAlignedD2 = d2;
                                        bestAlignedFace = sf;
                                    }
                                }
                            }
                        }
                    }
                    const double lower = std::max(0.0, static_cast<double>(ring - 1) * cellSize);
                    if (ring > 0 && bestAlignedFace != static_cast<size_t>(-1) && bestAlignedD2 <= lower * lower)
                        break;
                }

                size_t chosen = bestAlignedFace != static_cast<size_t>(-1) ? bestAlignedFace : bestAnyFace;
                if (chosen == static_cast<size_t>(-1)) {
                    for (size_t sf = 0; sf < srcCentroids.size(); ++sf) {
                        if (!srcValid[sf])
                            continue;
                        const double d2 = (srcCentroids[sf] - q).lengthSquared();
                        if (isBetter(d2, sf, bestAnyD2, bestAnyFace)) {
                            bestAnyD2 = d2;
                            bestAnyFace = sf;
                        }
                    }
                    chosen = bestAnyFace;
                }
                if (chosen != static_cast<size_t>(-1))
                    result[tf] = sourceGroups[chosen];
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

inline std::vector<UsageIntent> mapFaceIntentsToResampled(
    const std::vector<Vector3>& sourceVertices,
    const std::vector<std::vector<size_t>>& sourceFaces,
    const std::vector<UsageIntent>& sourceIntents,
    const std::vector<int>* sourceMaterials,
    const std::vector<Vector3>& targetVertices,
    const std::vector<std::vector<size_t>>& targetFaces,
    const std::vector<int>* targetMaterials,
    double voxelSize,
    UsageIntent fallbackIntent)
{
    std::vector<UsageIntent> result(targetFaces.size(), fallbackIntent);
    if (sourceFaces.empty() || sourceIntents.size() != sourceFaces.size() || targetFaces.empty())
        return result;

    // Exact path: when both source and target carry face material IDs and every
    // source face of a given material shares the same UsageIntent, map directly
    // by material ID so material seams remain exact even on thin shells.
    if (nullptr != sourceMaterials && sourceMaterials->size() == sourceFaces.size()
        && nullptr != targetMaterials && targetMaterials->size() == targetFaces.size()) {
        std::unordered_map<int, UsageIntent> matToIntent;
        bool consistent = true;
        for (size_t f = 0; f < sourceFaces.size(); ++f) {
            const int m = (*sourceMaterials)[f];
            if (m < 0)
                continue;
            if (const auto it = matToIntent.find(m); it == matToIntent.end())
                matToIntent.emplace(m, sourceIntents[f]);
            else if (it->second != sourceIntents[f]) {
                consistent = false;
                break;
            }
        }
        if (consistent && !matToIntent.empty()) {
            bool allMapped = true;
            for (size_t tf = 0; tf < targetFaces.size(); ++tf) {
                if (const auto it = matToIntent.find((*targetMaterials)[tf]); it != matToIntent.end())
                    result[tf] = it->second;
                else {
                    allMapped = false;
                    break;
                }
            }
            if (allMapped)
                return result;
        }
    }

    std::vector<int> encoded(sourceIntents.size(), 0);
    for (size_t f = 0; f < sourceIntents.size(); ++f)
        encoded[f] = static_cast<int>(sourceIntents[f]);
    const std::vector<int> mapped = mapFaceMaterialsToCentroids(
        sourceVertices, sourceFaces, encoded, targetVertices, targetFaces, voxelSize);
    for (size_t tf = 0; tf < targetFaces.size(); ++tf) {
        if (mapped[tf] >= 0 && mapped[tf] <= static_cast<int>(UsageIntent::ClothSim))
            result[tf] = static_cast<UsageIntent>(mapped[tf]);
        else
            result[tf] = fallbackIntent;
    }
    return result;
}

// Area of an isotropic target triangle of side `voxelSize`: sqrt(3)/4 * s^2.
constexpr double kEquilateralTriangleAreaFactor = 0.86602540378 * 0.5;

inline double meshArea(std::span<const Vector3> vertices,
    std::span<const std::vector<size_t>> triangles)
{
    double area = 0.0;
    for (const auto& it : triangles)
        area += Vector3::area(vertices[it[0]], vertices[it[1]], vertices[it[2]]);
    return area;
}

// Estimated target triangle count for one island at `voxelSize`, shared by
// the pre-isotropic upsample and decimate gates so both compare against the
// exact same density target.
inline double estimateIslandTargetTriangles(std::span<const Vector3> vertices,
    std::span<const std::vector<size_t>> triangles,
    double voxelSize)
{
    if (triangles.empty() || !(voxelSize > 0.0))
        return 0.0;
    const double targetTriangleArea = voxelSize * voxelSize * kEquilateralTriangleAreaFactor;
    if (!(targetTriangleArea > 0.0))
        return 0.0;
    return meshArea(vertices, triangles) / targetTriangleArea;
}

struct IslandContext {
    std::vector<Vector3> vertices;
    std::vector<std::vector<size_t>> triangles;
    std::vector<Vector3> vertexNormals;
    std::vector<Vector3> faceCornerNormals;
    std::vector<double> vertexDensityWeights;
    std::vector<Vector3> sourceVertices;
    std::vector<std::vector<size_t>> sourceTriangles;
    std::vector<double> sourceDensityWeights;
    SkinningData sourceSkinning;
    std::vector<int> sourceFaceMaterialIds;
    std::vector<int> faceMaterialIds;
    std::vector<UsageIntent> sourceFaceIntents;
    std::vector<Vector3> projectionVertices;
    std::vector<std::vector<size_t>> projectionTriangles;
    std::vector<int> projectionFaceMaterialIds;
    FeatureGraph sourceFeatureGraph;
    double voxelSize = 0.0;
    double scaling = 0.0;
    double adaptivity = 0.0;
    double anisotropy = 0.0;
    double sharpEdgeDegrees = 0.0;
    double smoothNormalDegrees = 0.0;
    // Share of the requested quad budget, filled in once every island has
    // been resampled; 0 means "keep the legacy scale".
    size_t targetQuads = 0;

    void releaseSourceBuffers()
    {
        std::vector<Vector3>().swap(vertexNormals);
        std::vector<Vector3>().swap(faceCornerNormals);
        std::vector<double>().swap(vertexDensityWeights);
        std::vector<Vector3>().swap(sourceVertices);
        std::vector<std::vector<size_t>>().swap(sourceTriangles);
        std::vector<double>().swap(sourceDensityWeights);
        std::vector<int>().swap(sourceFaceMaterialIds);
        std::vector<UsageIntent>().swap(sourceFaceIntents);
        sourceSkinning = SkinningData();
    }

    void releaseProjectionBuffers()
    {
        std::vector<Vector3>().swap(projectionVertices);
        std::vector<std::vector<size_t>>().swap(projectionTriangles);
        std::vector<int>().swap(projectionFaceMaterialIds);
        sourceFeatureGraph = FeatureGraph();
    }

    void releaseGeometryBuffers()
    {
        releaseSourceBuffers();
        releaseProjectionBuffers();
        std::vector<Vector3>().swap(vertices);
        std::vector<std::vector<size_t>>().swap(triangles);
        std::vector<int>().swap(faceMaterialIds);
    }
};

struct ParameterizationThread {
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
    BudgetSummary capturedBudgetSummary;
    QuadExtractor::ExtractionStats capturedStats;
    bool hasCapturedStats = false;
    // extract() returned false: the island produced no mesh.  Per thread and read
    // after the join, so counting it needs no lock.
    bool refused = false;
    // parameterize() returned false or threw: no UV field, so the extractor never
    // ran and the island contributed nothing.  Counted apart from refused
    // because the two name different stages.
    bool parameterizeFailed = false;
};

struct RemeshTimingSnapshot {
    size_t islandCount = 0;
    long long analyzeUs = 0;
    long long voxelUs = 0;
    long long splitUs = 0;
    long long buildUs = 0;
    long long isotropicWallUs = 0;
    long long parameterizeWallUs = 0;
    long long parallelWallUs = 0;
    long long mergeUs = 0;
    long long totalUs = 0;
    long long decimateUs = 0;
    long long adaptiveFieldUs = 0;
    size_t decimatedIslands = 0;
    size_t islandsConsidered = 0;
    size_t trianglesBefore = 0;
    size_t trianglesAfter = 0;
    long long resampleTimeUs = 0;
    long long parameterizeTimeUs = 0;
    long long extractTimeUs = 0;
    long long parallelCpuStartUs = 0;
    long long parallelCpuEndUs = 0;
};

} // namespace AutoRemesher::detail

#endif
