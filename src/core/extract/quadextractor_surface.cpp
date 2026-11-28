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

#include <core/extract/quadextractor.h>
#include <core/extract/quadextractor_internal.h>
#if defined(__has_include)
#if __has_include(<oneapi/tbb/blocked_range.h>)
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#else
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#endif
#else
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#endif
#include <algorithm>
#include <cmath>
#include <core/extract/quadcreasesmoother.h>
#include <limits>
#include <map>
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
    if (nullptr == m_vertices || nullptr == m_triangles || m_triangles->empty())
        return nullptr;

    m_projectionBoxes.assign(m_triangles->size(), AxisAlignedBoudingBox());
    m_projectionIndices.resize(m_triangles->size());
    AxisAlignedBoudingBox groupBox;
    for (size_t i = 0; i < m_triangles->size(); ++i) {
        const auto& triangle = (*m_triangles)[i];
        for (size_t k = 0; k < 3; ++k) {
            const ::Vector3 corner((*m_vertices)[triangle[k]].x(),
                (*m_vertices)[triangle[k]].y(),
                (*m_vertices)[triangle[k]].z());
            m_projectionBoxes[i].update(corner);
            groupBox.update(corner);
        }
        m_projectionBoxes[i].updateCenter();
        m_projectionIndices[i] = i;
    }
    groupBox.updateCenter();
    m_projectionTree.reset(new AxisAlignedBoudingBoxTree(&m_projectionBoxes,
        m_projectionIndices, groupBox));
    return m_projectionTree.get();
}

bool QuadExtractor::projectPointToSource(const Vector3& position, double radius, Vector3* projected)
{
    AxisAlignedBoudingBoxTree* tree = projectionTree();
    if (nullptr == tree || radius <= 0.0)
        return false;
    static thread_local std::vector<size_t> candidates;
    for (double current = radius; current <= radius * 8.0; current *= 2.0) {
        AxisAlignedBoudingBox queryBox;
        queryBox.update(::Vector3(position.x() - current, position.y() - current, position.z() - current));
        queryBox.update(::Vector3(position.x() + current, position.y() + current, position.z() + current));
        queryBox.updateCenter();
        candidates.clear();
        tree->query(queryBox, &candidates);
        double bestDistance2 = std::numeric_limits<double>::max();
        bool found = false;
        for (const size_t triangleIndex : candidates) {
            const auto& triangle = (*m_triangles)[triangleIndex];
            const Vector3 candidate = detail::closestPointOnTriangle(position,
                (*m_vertices)[triangle[0]], (*m_vertices)[triangle[1]], (*m_vertices)[triangle[2]]);
            const double distance2 = (candidate - position).lengthSquared();
            if (distance2 < bestDistance2) {
                bestDistance2 = distance2;
                *projected = candidate;
                found = true;
            }
        }
        if (found)
            return true;
    }
    return false;
}

void QuadExtractor::smoothAndProject(size_t iterations,
    const std::unordered_set<size_t>* movableVertices)
{
    if (0 == iterations
        || m_remeshedVertices.empty()
        || m_remeshedPolygons.empty()
        || nullptr == m_vertices
        || nullptr == m_triangles
        || m_triangles->empty())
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
    for (const auto& it : edges) {
        totalEdgeLength += (m_remeshedVertices[it.first.first] - m_remeshedVertices[it.first.second]).length();
        if (1 == it.second.count) {
            locked[it.first.first] = true;
            locked[it.first.second] = true;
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
        *m_vertices, *m_triangles, tree, averageEdgeLength, m_options.sharpEdgeDegrees,
        &creaseVertexMask, &creaseNeighbors);

    auto projectToTargetMesh = [&](const Vector3& position, Vector3* projected) {
        static thread_local std::vector<size_t> candidates;
        for (double radius = averageEdgeLength; radius <= averageEdgeLength * 8.0; radius *= 2.0) {
            AxisAlignedBoudingBox queryBox;
            queryBox.update(::Vector3(position.x() - radius, position.y() - radius, position.z() - radius));
            queryBox.update(::Vector3(position.x() + radius, position.y() + radius, position.z() + radius));
            queryBox.updateCenter();
            candidates.clear();
            tree.query(queryBox, &candidates);
            double minDistance2 = std::numeric_limits<double>::max();
            for (const size_t it : candidates) {
                const auto& triangle = (*m_triangles)[it];
                const auto candidate = detail::closestPointOnTriangle(position,
                    (*m_vertices)[triangle[0]], (*m_vertices)[triangle[1]], (*m_vertices)[triangle[2]]);
                double distance2 = (candidate - position).lengthSquared();
                if (distance2 < minDistance2) {
                    minDistance2 = distance2;
                    *projected = candidate;
                }
            }
            if (minDistance2 < std::numeric_limits<double>::max())
                return true;
        }
        return false;
    };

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
                    Vector3 projected;
                    if (projectToTargetMesh(smoothedVertices[i], &projected)) {
                        if (isRidgeLine) {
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

    // Refill the reusable index instead of allocating it per call.
    size_t vertexBound = 0;
    for (const auto& face : m_remeshedPolygons)
        for (const auto& vertex : face)
            if (vertex + 1 > vertexBound)
                vertexBound = vertex + 1;
    if (m_vertexFaceScratch.size() < vertexBound)
        m_vertexFaceScratch.resize(vertexBound);
    for (size_t i = 0; i < vertexBound; ++i)
        m_vertexFaceScratch[i].clear();
    for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
        for (const auto& vertex : m_remeshedPolygons[faceIndex])
            m_vertexFaceScratch[vertex].push_back(faceIndex);
    }
    const auto& vertexFaces = m_vertexFaceScratch;

    // Rings of faces grown from the seed points, the vertices sitting on the outer
    // border of the patch anchor the smoothing
    std::unordered_set<size_t> patchFaces;
    std::unordered_set<size_t> frontier;
    for (const auto& vertex : seedVertices) {
        if (vertex >= vertexFaces.size() || vertexFaces[vertex].empty())
            continue;
        frontier.insert(vertex);
    }
    for (size_t ring = 0; ring < rings && !frontier.empty(); ++ring) {
        std::unordered_set<size_t> nextFrontier;
        for (const auto& vertex : frontier) {
            for (const auto& faceIndex : vertexFaces[vertex]) {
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
        for (const auto& faceIndex : vertexFaces[*it]) {
            if (patchFaces.end() == patchFaces.find(faceIndex)) {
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
