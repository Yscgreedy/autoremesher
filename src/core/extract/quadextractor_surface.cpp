/*
 *  Copyright (c) 2026 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved. 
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

// The source surface the extractor was built over: one bounding volume tree
// reused by every projection, the point projection itself, and the smoothing
// passes that pull a patch back onto that surface.

#include <algorithm>
#include <cmath>
#include <core/extract/quadcreasesmoother.h>
#include <core/extract/quadextractor.h>
#include <core/extract/quadextractor_internal.h>
#include <limits>
#include <map>
#include <memory>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
namespace AutoRemesher {

// Builds the source mesh bounding volume tree once and hands the same tree to
// every later projection; the mesh it indexes is const for the object's life.
AxisAlignedBoudingBoxTree* QuadExtractor::projectionTree()
{
    if (nullptr != m_projectionTree)
        return m_projectionTree.get();
    const std::vector<Vector3>* projVerts = projectionVertices();
    const std::vector<std::vector<size_t>>* projTris = projectionTriangles();
    if (nullptr == projVerts || nullptr == projTris || projTris->empty())
        return nullptr;

    m_projectionBoxes.assign(projTris->size(), AxisAlignedBoudingBox());
    m_projectionIndices.resize(projTris->size());
    m_projectionFaceNormals.resize(projTris->size());
    AxisAlignedBoudingBox groupBox;
    for (size_t i = 0; i < projTris->size(); ++i) {
        const auto& triangle = (*projTris)[i];
        for (size_t k = 0; k < 3; ++k) {
            const ::Vector3 corner((*projVerts)[triangle[k]].x(),
                (*projVerts)[triangle[k]].y(),
                (*projVerts)[triangle[k]].z());
            m_projectionBoxes[i].update(corner);
            groupBox.update(corner);
        }
        m_projectionFaceNormals[i] = Vector3::normal(
            (*projVerts)[triangle[0]], (*projVerts)[triangle[1]], (*projVerts)[triangle[2]]);
        m_projectionBoxes[i].updateCenter();
        m_projectionIndices[i] = i;
    }
    groupBox.updateCenter();
    m_projectionTree = std::make_unique<AxisAlignedBoudingBoxTree>(&m_projectionBoxes,
        m_projectionIndices, groupBox);
    return m_projectionTree.get();
}

bool QuadExtractor::projectPointToSource(const Vector3& position, double radius, Vector3* projected,
    const Vector3* preferredNormal, int preferredMaterial)
{
    AxisAlignedBoudingBoxTree* tree = projectionTree();
    const std::vector<Vector3>* projVerts = projectionVertices();
    const std::vector<std::vector<size_t>>* projTris = projectionTriangles();
    if (nullptr == tree || nullptr == projVerts || nullptr == projTris || radius <= 0.0)
        return false;

    constexpr double kNormalGateCos = 0.25881904510252074; // cos(75 deg)
    const bool useNormalGate = (nullptr != preferredNormal && !preferredNormal->isZero());
    const bool useMaterialGate = (preferredMaterial >= 0
        && nullptr != m_projFaceMaterialIds
        && m_projFaceMaterialIds->size() == projTris->size());

    static thread_local std::vector<size_t> candidates;
    detail::ScratchTrimGuard<size_t> candidatesGuard { candidates };

    double fallbackDist2 = std::numeric_limits<double>::max();
    Vector3 fallbackPoint;
    bool hasFallback = false;

    for (double current = radius; current <= radius * 8.0; current *= 2.0) {
        AxisAlignedBoudingBox queryBox;
        queryBox.update(::Vector3(position.x() - current, position.y() - current, position.z() - current));
        queryBox.update(::Vector3(position.x() + current, position.y() + current, position.z() + current));
        queryBox.updateCenter();
        candidates.clear();
        tree->query(queryBox, &candidates);

        double gatedDist2 = std::numeric_limits<double>::max();
        Vector3 gatedPoint;
        bool hasGated = false;

        for (const size_t triangleIndex : candidates) {
            const auto& triangle = (*projTris)[triangleIndex];
            const Vector3 candidate = detail::closestPointOnTriangle(position,
                (*projVerts)[triangle[0]], (*projVerts)[triangle[1]], (*projVerts)[triangle[2]]);
            const double distance2 = (candidate - position).lengthSquared();
            if (distance2 < fallbackDist2) {
                fallbackDist2 = distance2;
                fallbackPoint = candidate;
                hasFallback = true;
            }
            if (useNormalGate) {
                const Vector3& tn = m_projectionFaceNormals[triangleIndex];
                if (!tn.isZero() && Vector3::dotProduct(tn, *preferredNormal) < kNormalGateCos)
                    continue;
            }
            if (useMaterialGate && (*m_projFaceMaterialIds)[triangleIndex] != preferredMaterial)
                continue;
            if (distance2 < gatedDist2) {
                gatedDist2 = distance2;
                gatedPoint = candidate;
                hasGated = true;
            }
        }
        if (hasGated) {
            *projected = gatedPoint;
            return true;
        }
        if (!useNormalGate && !useMaterialGate && hasFallback) {
            *projected = fallbackPoint;
            return true;
        }
    }
    if (hasFallback) {
        *projected = fallbackPoint;
        return true;
    }
    return false;
}

void QuadExtractor::smoothAndProject(size_t iterations,
    const std::unordered_set<size_t>* movableVertices)
{
    const std::vector<Vector3>* projVerts = projectionVertices();
    const std::vector<std::vector<size_t>>* projTris = projectionTriangles();
    if (0 == iterations
        || m_remeshedVertices.empty()
        || m_remeshedPolygons.empty()
        || nullptr == projVerts
        || nullptr == projTris
        || projTris->empty())
        return;

    std::vector<std::unordered_set<size_t>> neighbors(m_remeshedVertices.size());
    std::map<std::pair<size_t, size_t>, SmoothEdgeAdjacency> edges;
    for (size_t f = 0; f < m_remeshedPolygons.size(); ++f) {
        const auto& face = m_remeshedPolygons[f];
        for (size_t i = 0; i < face.size(); ++i) {
            const size_t j = (i + 1) % face.size();
            if (face[i] >= neighbors.size() || face[j] >= neighbors.size())
                continue;
            neighbors[face[i]].insert(face[j]);
            neighbors[face[j]].insert(face[i]);
            auto& info = edges[{ std::min(face[i], face[j]), std::max(face[i], face[j]) }];
            if (0 == info.count)
                info.f0 = f;
            else if (1 == info.count)
                info.f1 = f;
            ++info.count;
        }
    }
    std::vector<bool> locked(m_remeshedVertices.size(), false);
    if (nullptr != movableVertices) {
        for (size_t i = 0; i < locked.size(); ++i)
            locked[i] = movableVertices->end() == movableVertices->find(i);
    }
    double totalEdgeLength = 0.0;
    for (const auto& [edgeKey, edgeInfo] : edges) {
        totalEdgeLength += (m_remeshedVertices[edgeKey.first] - m_remeshedVertices[edgeKey.second]).length();
        if (1 == edgeInfo.count) {
            locked[edgeKey.first] = true;
            locked[edgeKey.second] = true;
        }
    }
    if (edges.empty())
        return;
    const double averageEdgeLength = totalEdgeLength / edges.size();
    if (averageEdgeLength <= 0.0)
        return;

    AxisAlignedBoudingBoxTree* treePointer = projectionTree();
    if (nullptr == treePointer)
        return;
    AxisAlignedBoudingBoxTree& tree = *treePointer;

    std::vector<char> creaseVertexMask;
    std::vector<std::vector<size_t>> creaseNeighbors;
    buildCreaseMask(m_remeshedVertices, m_remeshedPolygons, edges,
        *projVerts, *projTris, tree, averageEdgeLength, m_options.sharpEdgeDegrees,
        &creaseVertexMask, &creaseNeighbors);

    std::vector<Vector3> remeshedVertexNormals(m_remeshedVertices.size());
    for (const auto& face : m_remeshedPolygons) {
        const Vector3 fn = detail::polygonAreaNormal(m_remeshedVertices, face);
        for (const size_t vi : face) {
            if (vi < remeshedVertexNormals.size())
                remeshedVertexNormals[vi] += fn;
        }
    }
    for (Vector3& vn : remeshedVertexNormals)
        vn.normalize();

    const auto ridgeTangentAt = [&](size_t i, Vector3* tangentOut) {
        const auto& ridgeNeighbors = creaseNeighbors[i];
        if (2 != ridgeNeighbors.size())
            return false;
        const Vector3 d0 = (m_remeshedVertices[ridgeNeighbors[0]] - m_remeshedVertices[i]).normalized();
        const Vector3 d1 = (m_remeshedVertices[ridgeNeighbors[1]] - m_remeshedVertices[i]).normalized();
        // Straight or gently curved ridges have opposing edge vectors; corners stay pinned.
        if (Vector3::dotProduct(d0, d1) > -0.70)
            return false;
        *tangentOut = (m_remeshedVertices[ridgeNeighbors[1]] - m_remeshedVertices[ridgeNeighbors[0]]).normalized();
        return !tangentOut->isZero();
    };

    const bool hardPinCorners = m_options.sharpEdgeDegrees <= 48.0;
    const double smoothFactor = 0.5;
    for (size_t iteration = 0; iteration < iterations; ++iteration) {
        std::vector<Vector3> smoothedVertices(m_remeshedVertices);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, m_remeshedVertices.size()),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t i = range.begin(); i != range.end(); ++i) {
                    if (locked[i] || neighbors[i].empty())
                        continue;
                    Vector3 center;
                    for (const auto& neighbor : neighbors[i])
                        center += m_remeshedVertices[neighbor];
                    center /= (double)neighbors[i].size();
                    if (creaseVertexMask[i]) {
                        Vector3 tangent;
                        if (ridgeTangentAt(i, &tangent)) {
                            const Vector3 offset = center - m_remeshedVertices[i];
                            smoothedVertices[i] = m_remeshedVertices[i]
                                + 0.25 * Vector3::dotProduct(offset, tangent) * tangent;
                            continue;
                        }
                        if (hardPinCorners)
                            continue;
                        smoothedVertices[i] = m_remeshedVertices[i] + 0.1 * (center - m_remeshedVertices[i]);
                        continue;
                    }
                    smoothedVertices[i] = m_remeshedVertices[i] + smoothFactor * (center - m_remeshedVertices[i]);
                }
            });
        tbb::parallel_for(tbb::blocked_range<size_t>(0, smoothedVertices.size()),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t i = range.begin(); i != range.end(); ++i) {
                    if (locked[i] || neighbors[i].empty())
                        continue;
                    Vector3 tangent;
                    const bool isRidgeLine = creaseVertexMask[i] && ridgeTangentAt(i, &tangent);
                    if (creaseVertexMask[i] && !isRidgeLine && hardPinCorners)
                        continue;
                    const Vector3* prefNorm = remeshedVertexNormals[i].isZero() ? nullptr : &remeshedVertexNormals[i];
                    Vector3 projected;
                    if (projectPointToSource(smoothedVertices[i], averageEdgeLength, &projected, prefNorm)) {
                        if (isRidgeLine) {
                            if (nullptr != m_featureGraph && !m_featureGraph->empty()) {
                                FeatureQueryHit hit;
                                const double snapRadius = 0.35 * averageEdgeLength;
                                if (m_featureGraph->queryNearestSegment(smoothedVertices[i], snapRadius, &hit)
                                    && hit.valid
                                    && hit.distanceSquared < (projected - smoothedVertices[i]).lengthSquared()) {
                                    projected = hit.point;
                                }
                            }
                            const Vector3 move = projected - smoothedVertices[i];
                            const Vector3 normalDrift = move - Vector3::dotProduct(move, tangent) * tangent;
                            if (normalDrift.lengthSquared() > 0.04 * averageEdgeLength * averageEdgeLength)
                                continue;
                        }
                        smoothedVertices[i] = projected;
                    }
                }
            });
        // Smoothing only moves vertices, so the uv channel keeps its order.
        replaceRemeshedVertices(std::move(smoothedVertices));
    }
}

void QuadExtractor::smoothAroundVertices(const std::unordered_set<size_t>& seedVertices,
    size_t rings, size_t iterations)
{
    if (seedVertices.empty() || m_remeshedPolygons.empty())
        return;

    // Refill the reusable index instead of allocating it per call.  It is a
    // compressed sparse row now: the rebuild is two count-sort passes and the
    // rows live in one contiguous array, so a thousand refills do not leave a
    // thousand small blocks behind for the allocator to track.
    size_t vertexBound = 0;
    for (const auto& face : m_remeshedPolygons)
        for (const auto& vertex : face)
            if (vertex + 1 > vertexBound)
                vertexBound = vertex + 1;
    detail::buildVertexFaceCsr(vertexBound, m_remeshedPolygons.size(),
        m_remeshedPolygons, &m_vertexFaceScratch);
    const detail::VertexFaceCsr& vertexFaces = m_vertexFaceScratch;

    // Rings of faces grown from the seed points, the vertices sitting on the outer
    // border of the patch anchor the smoothing
    std::unordered_set<size_t> patchFaces;
    std::unordered_set<size_t> frontier;
    for (const auto& vertex : seedVertices) {
        if (vertexFaces.facesAround(vertex).empty())
            continue;
        frontier.insert(vertex);
    }
    for (size_t ring = 0; ring < rings && !frontier.empty(); ++ring) {
        std::unordered_set<size_t> nextFrontier;
        for (const auto& vertex : frontier) {
            for (const auto& faceIndex : vertexFaces.facesAround(vertex)) {
                if (!patchFaces.insert(faceIndex).second)
                    continue;
                for (const auto& neighborVertex : m_remeshedPolygons[faceIndex])
                    nextFrontier.insert(neighborVertex);
            }
        }
        frontier = std::move(nextFrontier);
    }

    std::unordered_set<size_t> movableVertices;
    for (const auto& faceIndex : patchFaces) {
        for (const auto& vertex : m_remeshedPolygons[faceIndex])
            movableVertices.insert(vertex);
    }
    for (auto it = movableVertices.begin(); it != movableVertices.end();) {
        bool onPatchBorder = false;
        for (const auto& faceIndex : vertexFaces.facesAround(*it)) {
            if (!patchFaces.contains(faceIndex)) {
                onPatchBorder = true;
                break;
            }
        }
        if (onPatchBorder)
            it = movableVertices.erase(it);
        else
            ++it;
    }

    if (movableVertices.empty())
        return;

    smoothAndProject(iterations, &movableVertices);
}

}
