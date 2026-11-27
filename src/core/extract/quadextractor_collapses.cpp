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

// Valence lowering: the three-valence collapses (diagonals, corners, edge
// pairs).

#include <core/extract/quadextractor.h>
#include <core/extract/quadextractor_internal.h>
#include <core/extract/quadcreasesmoother.h>
#include <core/base/logging.h>
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
namespace AutoRemesher {

void QuadExtractor::collapseThreeValenceDiagonals()
{
    if (m_remeshedVertices.empty() || m_remeshedPolygons.empty())
        return;

    using Edge = std::pair<size_t, size_t>;
    const auto edgeOf = [](size_t a, size_t b) {
        return std::make_pair(std::min(a, b), std::max(a, b));
    };
    const size_t noVertex = std::numeric_limits<size_t>::max();
    const size_t noFace = std::numeric_limits<size_t>::max();
    Vector3 addedPosition;
    size_t addedVertex = noVertex;
    const auto positionOf = [&](size_t vertex) {
        return vertex == addedVertex ? addedPosition : m_remeshedVertices[vertex];
    };
    // The quad closes up along the diagonal, so the two corners left standing each
    // hand one neighbor over to the point in the middle. Three neighbors is as low
    // as a corner may go before it turns into a doublet, so the sides need four
    const size_t minSideValence = 4;

    // Two three valence points facing each other across a quad are the two halves of
    // a single point which the extraction split apart, the quad between them is the
    // gap. Collapsing the diagonal puts a point back in the middle carrying the four
    // neighbors the pair had between them, and takes the quad away along with both
    // singularities, the sides paying for it with one neighbor each
    std::unordered_set<Edge, detail::CleanupEdgeHash> rejectedDiagonals;
    std::unordered_set<size_t> collapsedVertices;
    size_t collapseCount = 0;

    // The adjacency and the duplicate face index are built once and patched for the
    // faces an operation rewrites.  Rebuilding them for the whole polygon set once
    // per collapse was the dominant cost of this pass.
    std::unordered_map<Edge, std::vector<size_t>, detail::CleanupEdgeHash> edgeFaces;
    edgeFaces.reserve(m_remeshedPolygons.size() * 2);
    std::vector<std::vector<size_t>> vertexFaces;
    std::vector<std::vector<size_t>> vertexNeighborScratch;
    std::vector<size_t> vertexFaceCount;
    std::vector<char> vertexOnBorder;
    std::unordered_map<uint64_t, size_t> faceHashCounts;

    const auto growVertexArrays = [&](size_t vertexCount) {
        if (vertexNeighborScratch.size() >= vertexCount)
            return;
        vertexNeighborScratch.resize(vertexCount);
        vertexFaceCount.resize(vertexCount, 0);
        vertexOnBorder.resize(vertexCount, 0);
    };
    const auto insertFace = [&](size_t faceIndex) {
        const auto& face = m_remeshedPolygons[faceIndex];
        for (size_t i = 0; i < face.size(); ++i)
            edgeFaces[edgeOf(face[i], face[(i + 1) % face.size()])].push_back(faceIndex);
        for (const size_t vertex : face) {
            growVertexArrays(vertex + 1);
            if (vertexFaces.size() <= vertex)
                vertexFaces.resize(vertex + 1);
            vertexFaces[vertex].push_back(faceIndex);
            ++vertexFaceCount[vertex];
        }
        ++faceHashCounts[detail::canonicalFaceHash(face)];
    };
    const auto eraseFace = [&](size_t faceIndex) {
        const auto& face = m_remeshedPolygons[faceIndex];
        for (size_t i = 0; i < face.size(); ++i) {
            const Edge edge = edgeOf(face[i], face[(i + 1) % face.size()]);
            const auto found = edgeFaces.find(edge);
            if (edgeFaces.end() == found)
                continue;
            auto& owners = found->second;
            for (size_t k = 0; k < owners.size(); ++k)
                if (owners[k] == faceIndex) {
                    owners.erase(owners.begin() + k);
                    break;
                }
            if (owners.empty())
                edgeFaces.erase(found);
        }
        for (const size_t vertex : face) {
            if (vertex >= vertexFaces.size())
                continue;
            auto& owners = vertexFaces[vertex];
            for (size_t k = 0; k < owners.size(); ++k)
                if (owners[k] == faceIndex) {
                    owners.erase(owners.begin() + k);
                    break;
                }
            if (vertexFaceCount[vertex] > 0)
                --vertexFaceCount[vertex];
        }
        const auto hashIt = faceHashCounts.find(detail::canonicalFaceHash(face));
        if (faceHashCounts.end() != hashIt && 0 == --hashIt->second)
            faceHashCounts.erase(hashIt);
    };
    // Neighbors and the border flag are derived from the face and edge indices, so
    // only the vertices of a rewritten face need refreshing.
    std::vector<size_t> neighborScratch;
    const auto refreshVertex = [&](size_t vertex) {
        if (vertex >= vertexFaces.size())
            return;
        growVertexArrays(vertex + 1);
        auto& neighbors = vertexNeighborScratch[vertex];
        neighbors.clear();
        bool onBorder = false;
        for (const size_t faceIndex : vertexFaces[vertex]) {
            // Only the two face corners joined to this vertex by an edge count as
            // neighbors, matching what the per-edge adjacency used to record.
            const auto& face = m_remeshedPolygons[faceIndex];
            for (size_t i = 0; i < face.size(); ++i) {
                if (face[i] != vertex)
                    continue;
                const size_t previous = face[(i + face.size() - 1) % face.size()];
                const size_t next = face[(i + 1) % face.size()];
                if (previous != vertex
                    && neighbors.end() == std::find(neighbors.begin(), neighbors.end(), previous))
                    neighbors.push_back(previous);
                if (next != vertex
                    && neighbors.end() == std::find(neighbors.begin(), neighbors.end(), next))
                    neighbors.push_back(next);
            }
        }
        for (const size_t other : neighbors) {
            const auto found = edgeFaces.find(edgeOf(vertex, other));
            if (edgeFaces.end() == found || 2 != found->second.size()) {
                onBorder = true;
                break;
            }
        }
        vertexOnBorder[vertex] = onBorder ? 1 : 0;
    };
    const auto neighborCount = [&](size_t vertex) {
        return vertex < vertexNeighborScratch.size() ? vertexNeighborScratch[vertex].size() : size_t(0);
    };
    const auto hasNeighbor = [&](size_t vertex, size_t other) {
        if (vertex >= vertexNeighborScratch.size())
            return false;
        const auto& neighbors = vertexNeighborScratch[vertex];
        return neighbors.end() != std::find(neighbors.begin(), neighbors.end(), other);
    };

    edgeFaces.reserve(m_remeshedPolygons.size() * 3);
    for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex)
        insertFace(faceIndex);
    for (size_t vertex = 0; vertex < vertexFaces.size(); ++vertex)
        refreshVertex(vertex);

    detail::CleanupAdjacency creaseAdj;
    creaseAdj.rebuild(m_remeshedVertices.size(), m_remeshedPolygons, false);
    const detail::RemeshedCreaseData creaseData = buildSourceCreaseData(
        m_remeshedVertices, m_remeshedPolygons, creaseAdj,
        m_vertices, m_triangles, projectionTree(), 0.0, m_options.sharpEdgeDegrees, false);

    std::vector<size_t> changedFaces;
    std::vector<std::vector<size_t>> replacements;
    for (;;) {
        size_t collapsingFace = noFace;
        size_t first = noVertex;
        size_t second = noVertex;
        size_t left = noVertex;
        size_t right = noVertex;
        for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size()
             && noFace == collapsingFace;
             ++faceIndex) {
            const auto& face = m_remeshedPolygons[faceIndex];
            if (4 != face.size() || detail::hasRepeatedVertices(face))
                continue;
            bool onBorder = false;
            for (const auto& vertex : face) {
                if (vertex < vertexOnBorder.size() && vertexOnBorder[vertex]) {
                    onBorder = true;
                    break;
                }
            }
            if (onBorder)
                continue;
            for (size_t i = 0; i < 2; ++i) {
                const size_t diagonalFirst = face[i];
                const size_t diagonalSecond = face[i + 2];
                if (rejectedDiagonals.end() != rejectedDiagonals.find(edgeOf(diagonalFirst, diagonalSecond)))
                    continue;
                if (3 != neighborCount(diagonalFirst) || 3 != neighborCount(diagonalSecond))
                    continue;
                // A closed fan of three faces is the only shape a three valence point
                // may have here, anything else is not the pair this is looking for
                if (diagonalFirst >= vertexFaceCount.size() || diagonalSecond >= vertexFaceCount.size())
                    continue;
                if (3 != vertexFaceCount[diagonalFirst] || 3 != vertexFaceCount[diagonalSecond])
                    continue;
                if (creaseData.isCreaseVertex(diagonalFirst) || creaseData.isCreaseVertex(diagonalSecond))
                    continue;
                const size_t diagonalLeft = face[(i + 1) % 4];
                const size_t diagonalRight = face[(i + 3) % 4];
                if (neighborCount(diagonalLeft) < minSideValence
                    || neighborCount(diagonalRight) < minSideValence)
                    continue;
                // The two fans are only allowed to meet at the sides of the quad, any
                // other point shared between them, an edge included, would fold the
                // faces of the merged point over each other
                if (hasNeighbor(diagonalFirst, diagonalSecond))
                    continue;
                size_t sharedNum = 0;
                for (const size_t neighbor : vertexNeighborScratch[diagonalFirst]) {
                    if (hasNeighbor(diagonalSecond, neighbor))
                        ++sharedNum;
                }
                if (2 != sharedNum)
                    continue;
                collapsingFace = faceIndex;
                first = diagonalFirst;
                second = diagonalSecond;
                left = diagonalLeft;
                right = diagonalRight;
                break;
            }
        }
        if (noFace == collapsingFace)
            break;

        addedVertex = m_remeshedVertices.size();
        addedPosition = (m_remeshedVertices[first] + m_remeshedVertices[second]) * 0.5;

        // Only the quad and the faces around the collapsed pair change.
        changedFaces.clear();
        changedFaces.push_back(collapsingFace);
        if (first < vertexFaces.size())
            changedFaces.insert(changedFaces.end(), vertexFaces[first].begin(), vertexFaces[first].end());
        if (second < vertexFaces.size())
            changedFaces.insert(changedFaces.end(), vertexFaces[second].begin(), vertexFaces[second].end());
        std::sort(changedFaces.begin(), changedFaces.end());
        changedFaces.erase(std::unique(changedFaces.begin(), changedFaces.end()), changedFaces.end());

        replacements.clear();
        replacements.reserve(changedFaces.size());
        bool valid = true;
        size_t dissolvedCount = 0;
        for (const size_t faceIndex : changedFaces) {
            if (collapsingFace == faceIndex) {
                replacements.push_back(std::vector<size_t>());
                ++dissolvedCount;
                continue;
            }
            const auto& face = m_remeshedPolygons[faceIndex];
            std::vector<size_t> candidate;
            candidate.reserve(face.size());
            for (const auto& vertex : face) {
                const size_t rewrittenVertex = first == vertex || second == vertex
                    ? addedVertex
                    : vertex;
                if (candidate.empty() || candidate.back() != rewrittenVertex)
                    candidate.push_back(rewrittenVertex);
            }
            if (candidate.size() > 1 && candidate.front() == candidate.back())
                candidate.pop_back();
            // The quad is the only face allowed to disappear, the fans around the pair
            // keep every side they came in with
            if (candidate.size() != face.size() || detail::hasRepeatedVertices(candidate)) {
                valid = false;
                break;
            }
            if (Vector3::dotProduct(detail::polygonAreaNormal(m_remeshedVertices, face),
                    detail::polygonAreaNormalAt(positionOf, candidate))
                <= 0.0) {
                valid = false;
                break;
            }
            if (m_options.maximumAspect > 0.0) {
                const double oldAspect = detail::polygonAspectRatio(m_remeshedVertices, face);
                if (detail::polygonAspectRatioAt(positionOf, candidate) > std::max(2.5 * m_options.maximumAspect, oldAspect)) {
                    valid = false;
                    break;
                }
            }
            replacements.push_back(std::move(candidate));
        }
        if (1 != dissolvedCount)
            valid = false;

        // The duplicate index is checked against every face, so the faces this
        // operation rewrites step out of it for the duration of the test.
        std::vector<uint64_t> insertedHashes;
        if (valid) {
            for (const size_t faceIndex : changedFaces) {
                const auto hashIt = faceHashCounts.find(detail::canonicalFaceHash(m_remeshedPolygons[faceIndex]));
                if (faceHashCounts.end() != hashIt && 0 == --hashIt->second)
                    faceHashCounts.erase(hashIt);
            }
            for (const auto& replacement : replacements) {
                if (replacement.empty())
                    continue;
                const uint64_t hash = detail::canonicalFaceHash(replacement);
                if (faceHashCounts.end() != faceHashCounts.find(hash)) {
                    valid = false;
                    break;
                }
                faceHashCounts[hash] = 1;
                insertedHashes.push_back(hash);
            }
        }
        if (valid) {
            std::unordered_map<Edge, size_t, detail::CleanupEdgeHash> addedEdgeCounts;
            for (const auto& replacement : replacements) {
                if (replacement.empty())
                    continue;
                for (size_t i = 0; i < replacement.size(); ++i) {
                    const Edge edge = edgeOf(replacement[i], replacement[(i + 1) % replacement.size()]);
                    if (addedVertex != edge.first && addedVertex != edge.second)
                        continue;
                    if (++addedEdgeCounts[edge] > 2) {
                        valid = false;
                        break;
                    }
                }
                if (!valid)
                    break;
            }
        }
        if (!valid) {
            // Undo the duplicate index edits and put the changed faces back in it.
            for (const uint64_t hash : insertedHashes) {
                const auto hashIt = faceHashCounts.find(hash);
                if (faceHashCounts.end() != hashIt && 0 == --hashIt->second)
                    faceHashCounts.erase(hashIt);
            }
            for (const size_t faceIndex : changedFaces)
                ++faceHashCounts[detail::canonicalFaceHash(m_remeshedPolygons[faceIndex])];
            rejectedDiagonals.insert(edgeOf(first, second));
            addedVertex = noVertex;
            continue;
        }

        // The point in the middle of the collapsed diagonal is the midpoint of the
        // pair, so its uv is the midpoint of theirs
        addedVertex = appendRemeshedVertex(addedPosition,
            (remeshedVertexUv(first) + remeshedVertexUv(second)) * 0.5);
        growVertexArrays(addedVertex + 1);
        if (vertexFaces.size() <= addedVertex)
            vertexFaces.resize(addedVertex + 1);
        for (size_t i = 0; i < changedFaces.size(); ++i) {
            const size_t faceIndex = changedFaces[i];
            eraseFace(faceIndex);
            m_remeshedPolygons[faceIndex] = std::move(replacements[i]);
            if (!m_remeshedPolygons[faceIndex].empty())
                insertFace(faceIndex);
        }
        // Refresh the cached neighborhoods that the rewrite could have touched.
        std::vector<size_t> refreshedVertices;
        refreshedVertices.reserve(32);
        refreshedVertices.push_back(addedVertex);
        refreshedVertices.push_back(first);
        refreshedVertices.push_back(second);
        for (const size_t faceIndex : changedFaces) {
            for (const size_t vertex : m_remeshedPolygons[faceIndex])
                refreshedVertices.push_back(vertex);
        }
        std::sort(refreshedVertices.begin(), refreshedVertices.end());
        refreshedVertices.erase(std::unique(refreshedVertices.begin(), refreshedVertices.end()),
            refreshedVertices.end());
        for (const size_t vertex : refreshedVertices)
            refreshVertex(vertex);
        collapsedVertices.insert(addedVertex);
        collapsedVertices.insert(left);
        collapsedVertices.insert(right);
        addedVertex = noVertex;
        ++collapseCount;
    }

    if (0 == collapseCount)
        return;

    {
        std::vector<std::vector<size_t>> keptFaces;
        keptFaces.reserve(m_remeshedPolygons.size());
        for (auto& face : m_remeshedPolygons)
            if (!face.empty())
                keptFaces.push_back(std::move(face));
        m_remeshedPolygons = std::move(keptFaces);
    }
    // The two collapsed points are left with no face of their own
    // Drops what the pass left unreferenced; the uv array follows the same table.
    const auto oldToNew = compactRemeshedVerticesIndexed();
    std::unordered_set<size_t> compactedCollapsedVertices;
    for (const auto& vertex : collapsedVertices) {
        if (vertex >= oldToNew.size())
            continue;
        const size_t newVertex = oldToNew[vertex];
        if (std::numeric_limits<size_t>::max() != newVertex)
            compactedCollapsedVertices.insert(newVertex);
    }

    Log::write(Log::Debug, "Collapse three valence diagonals:" + std::to_string(collapseCount));
    rebuildHalfEdges();

    // The point in the middle came from the diagonal, not from the source mesh, pull
    // the patch which closed up around it back onto the surface
    smoothAroundVertices(compactedCollapsedVertices, 3, 5);
}

void QuadExtractor::collapseThreeValenceCorners()
{
    if (m_remeshedVertices.empty() || m_remeshedPolygons.empty())
        return;

    using Edge = std::pair<size_t, size_t>;
    const auto edgeOf = [](size_t a, size_t b) {
        return std::make_pair(std::min(a, b), std::max(a, b));
    };
    const size_t noVertex = std::numeric_limits<size_t>::max();
    Vector3 addedPosition;
    size_t addedVertex = noVertex;
    const auto positionOf = [&](size_t vertex) {
        return vertex == addedVertex ? addedPosition : m_remeshedVertices[vertex];
    };
    const size_t minSideValence = 5;

    size_t collapseCount = 0;
    std::unordered_set<size_t> collapsedVertices;
    auto hasNbr = [](const std::vector<size_t>& vec, size_t val) { return std::find(vec.begin(), vec.end(), val) != vec.end(); };
    detail::CleanupAdjacency adj;
    adj.rebuild(m_remeshedVertices.size(), m_remeshedPolygons, true);
    detail::RemeshedCreaseData creaseData = buildSourceCreaseData(
        m_remeshedVertices, m_remeshedPolygons, adj,
        m_vertices, m_triangles, projectionTree(), 0.0, m_options.sharpEdgeDegrees, false);
    for (size_t round = 0;; ++round) {
        if (round > 0)
            adj.rebuild(m_remeshedVertices.size(), m_remeshedPolygons, true);
        const auto& vertexNeighbors = adj.vertexNeighbors;
        const auto& vertexFaces = adj.vertexFaces;

        std::unordered_map<size_t, std::vector<size_t>> replacedFaces;
        std::vector<uint8_t> removedFace(m_remeshedPolygons.size(), 0);
        size_t roundCollapseCount = 0;
        for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
            const auto& quad = m_remeshedPolygons[faceIndex];
            if (4 != quad.size() || detail::hasRepeatedVertices(quad))
                continue;
            bool onBorder = false;
            for (const auto& vertex : quad) {
                if (adj.isBorder[vertex]) {
                    onBorder = true;
                    break;
                }
            }
            if (onBorder)
                continue;
            for (size_t i = 0; i < 4; ++i) {
                const size_t corner = quad[i];
                const size_t leftSide = quad[(i + 1) % 4];
                const size_t opposite = quad[(i + 2) % 4];
                const size_t rightSide = quad[(i + 3) % 4];
                if (3 != vertexNeighbors[corner].size())
                    continue;
                if (3 != vertexFaces[corner].size())
                    continue;
                if (creaseData.isCreaseVertex(corner))
                    continue;
                const bool oppositeOnCrease = creaseData.isCreaseVertex(opposite);
                if (vertexNeighbors[leftSide].size() < minSideValence
                    || vertexNeighbors[rightSide].size() < minSideValence)
                    continue;
                if (hasNbr(vertexNeighbors[corner], opposite))
                    continue;
                size_t sharedNum = 0;
                for (const auto& neighbor : vertexNeighbors[corner]) {
                    if (hasNbr(vertexNeighbors[opposite], neighbor))
                        ++sharedNum;
                }
                if (2 != sharedNum)
                    continue;

                std::vector<size_t> affectedFaces(vertexFaces[corner]);
                affectedFaces.insert(affectedFaces.end(),
                    vertexFaces[opposite].begin(), vertexFaces[opposite].end());
                std::sort(affectedFaces.begin(), affectedFaces.end());
                affectedFaces.erase(std::unique(affectedFaces.begin(), affectedFaces.end()),
                    affectedFaces.end());
                bool touched = false;
                for (const auto& affected : affectedFaces) {
                    for (const auto& vertex : m_remeshedPolygons[affected]) {
                        if (adj.touched[vertex]) {
                            touched = true;
                            break;
                        }
                    }
                    if (touched)
                        break;
                }
                if (touched)
                    continue;

                addedVertex = m_remeshedVertices.size();
                addedPosition = oppositeOnCrease
                    ? m_remeshedVertices[opposite]
                    : (m_remeshedVertices[corner] + m_remeshedVertices[opposite]) * 0.5;

                std::vector<std::vector<size_t>> rewritten;
                rewritten.reserve(affectedFaces.size());
                bool valid = true;
                for (const auto& affected : affectedFaces) {
                    if (faceIndex == affected)
                        continue;
                    const auto& face = m_remeshedPolygons[affected];
                    std::vector<size_t> candidate;
                    candidate.reserve(face.size());
                    for (const auto& vertex : face) {
                        const size_t rewrittenVertex = corner == vertex || opposite == vertex
                            ? addedVertex
                            : vertex;
                        if (candidate.empty() || candidate.back() != rewrittenVertex)
                            candidate.push_back(rewrittenVertex);
                    }
                    if (candidate.size() > 1 && candidate.front() == candidate.back())
                        candidate.pop_back();
                    if (candidate.size() != face.size() || detail::hasRepeatedVertices(candidate)) {
                        valid = false;
                        break;
                    }
                    if (Vector3::dotProduct(detail::polygonAreaNormal(m_remeshedVertices, face),
                            detail::polygonAreaNormalAt(positionOf, candidate))
                        <= 0.0) {
                        valid = false;
                        break;
                    }
                    if (m_options.maximumAspect > 0.0) {
                        const double oldAspect = detail::polygonAspectRatio(m_remeshedVertices, face);
                        if (detail::polygonAspectRatioAt(positionOf, candidate) > std::max(2.5 * m_options.maximumAspect, oldAspect)) {
                            valid = false;
                            break;
                        }
                    }
                    rewritten.push_back(std::move(candidate));
                }
                if (valid) {
                    std::unordered_set<uint64_t> uniqueFaces;
                    std::unordered_map<Edge, size_t, detail::CleanupEdgeHash> addedEdgeCounts;
                    for (const auto& face : rewritten) {
                        if (!uniqueFaces.insert(detail::canonicalFaceHash(face)).second) {
                            valid = false;
                            break;
                        }
                        for (size_t j = 0; j < face.size() && valid; ++j) {
                            const Edge edge = edgeOf(face[j], face[(j + 1) % face.size()]);
                            if (addedVertex != edge.first && addedVertex != edge.second)
                                continue;
                            if (++addedEdgeCounts[edge] > 2)
                                valid = false;
                        }
                        if (!valid)
                            break;
                    }
                }
                if (!valid) {
                    addedVertex = noVertex;
                    continue;
                }

                // The corner and opposite meet in the middle, or stay anchored on a crease vertex
                addedVertex = appendRemeshedVertex(addedPosition, oppositeOnCrease
                        ? remeshedVertexUv(opposite)
                        : (remeshedVertexUv(corner) + remeshedVertexUv(opposite)) * 0.5);
                if (oppositeOnCrease) {
                    if (creaseData.vertexIsCrease.size() <= addedVertex)
                        creaseData.vertexIsCrease.resize(addedVertex + 1, 0);
                    creaseData.vertexIsCrease[addedVertex] = 1;
                }
                removedFace[faceIndex] = 1;
                size_t rewrittenIndex = 0;
                for (const auto& affected : affectedFaces) {
                    if (faceIndex == affected)
                        continue;
                    for (const auto& vertex : m_remeshedPolygons[affected])
                        adj.touched[vertex] = 1;
                    replacedFaces.insert({ affected, std::move(rewritten[rewrittenIndex++]) });
                }
                for (const auto& vertex : quad)
                    adj.touched[vertex] = 1;
                if (!oppositeOnCrease)
                    collapsedVertices.insert(addedVertex);
                collapsedVertices.insert(leftSide);
                collapsedVertices.insert(rightSide);
                addedVertex = noVertex;
                ++roundCollapseCount;
                break;
            }
        }

        if (0 == roundCollapseCount)
            break;

        std::vector<std::vector<size_t>> rewritten;
        rewritten.reserve(m_remeshedPolygons.size() - roundCollapseCount);
        for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
            if (removedFace[faceIndex])
                continue;
            const auto& findReplaced = replacedFaces.find(faceIndex);
            if (replacedFaces.end() != findReplaced) {
                rewritten.push_back(std::move(findReplaced->second));
                continue;
            }
            rewritten.push_back(std::move(m_remeshedPolygons[faceIndex]));
        }
        m_remeshedPolygons = std::move(rewritten);
        collapseCount += roundCollapseCount;
    }

    if (0 == collapseCount)
        return;

    // Drops what the pass left unreferenced; the uv array follows the same table.
    const auto oldToNew = compactRemeshedVertices();
    std::unordered_set<size_t> compactedCollapsedVertices;
    for (const auto& vertex : collapsedVertices) {
        const auto& findNew = oldToNew.find(vertex);
        if (oldToNew.end() != findNew)
            compactedCollapsedVertices.insert(findNew->second);
    }

    Log::write(Log::Debug, "Collapse three valence corners:" + std::to_string(collapseCount));
    rebuildHalfEdges();

    smoothAroundVertices(compactedCollapsedVertices, 3, 5);
}

void QuadExtractor::collapseThreeValenceEdgePairs()
{
    if (m_remeshedVertices.empty() || m_remeshedPolygons.empty())
        return;

    using Edge = std::pair<size_t, size_t>;
    const auto edgeOf = [](size_t a, size_t b) {
        return std::make_pair(std::min(a, b), std::max(a, b));
    };
    const auto valenceScore = [](size_t valence) {
        return valence > 4 ? (int)(valence - 4) : (int)(4 - valence);
    };
    const size_t minValence = 3;
    const size_t hexagonSize = 6;
    const size_t patchFaceNum = 4;
    const size_t patchBuriedEdgeNum = 5;

    size_t collapseCount = 0;
    std::unordered_set<size_t> collapsedVertices;
    const size_t vertexCount = m_remeshedVertices.size();
    auto hasNbr = [](const std::vector<size_t>& vec, size_t val) { return std::find(vec.begin(), vec.end(), val) != vec.end(); };
    detail::CleanupAdjacency adj;
    adj.rebuild(vertexCount, m_remeshedPolygons, true);
    const detail::RemeshedCreaseData creaseData = buildSourceCreaseData(
        m_remeshedVertices, m_remeshedPolygons, adj,
        m_vertices, m_triangles, projectionTree(), 0.0, m_options.sharpEdgeDegrees, false);
    for (size_t round = 0;; ++round) {
        if (round > 0)
            adj.rebuild(vertexCount, m_remeshedPolygons, true);
        const auto& vertexNeighbors = adj.vertexNeighbors;
        const auto& vertexFaces = adj.vertexFaces;

        const auto flowScoreAt = [&](size_t vertex, const Vector3& direction,
                                     const std::unordered_set<size_t>& skipNeighbors) {
            double best = -1.0;
            bool found = false;
            for (const auto& neighbor : vertexNeighbors[vertex]) {
                if (skipNeighbors.end() != skipNeighbors.find(neighbor))
                    continue;
                const auto incoming = (m_remeshedVertices[vertex] - m_remeshedVertices[neighbor]).normalized();
                const double score = Vector3::dotProduct(incoming, direction);
                if (score > best)
                    best = score;
                found = true;
            }
            return found ? best : 0.0;
        };

        std::vector<uint8_t> removedFace(m_remeshedPolygons.size(), 0);
        std::vector<std::vector<size_t>> addedFaces;
        size_t roundCollapseCount = 0;
        for (const size_t runIdx : adj.interiorRuns) {
            const uint64_t key = adj.edgeEntries[runIdx].key;
            const size_t first = static_cast<size_t>(key >> 32);
            const size_t second = static_cast<size_t>(key & 0xffffffffu);
            if (3 != vertexNeighbors[first].size() || 3 != vertexNeighbors[second].size())
                continue;
            if (3 != vertexFaces[first].size() || 3 != vertexFaces[second].size())
                continue;
            if (creaseData.isCreaseVertex(first) || creaseData.isCreaseVertex(second))
                continue;

            std::vector<size_t> patchFaces(vertexFaces[first]);
            patchFaces.insert(patchFaces.end(),
                vertexFaces[second].begin(), vertexFaces[second].end());
            std::sort(patchFaces.begin(), patchFaces.end());
            patchFaces.erase(std::unique(patchFaces.begin(), patchFaces.end()), patchFaces.end());
            if (patchFaceNum != patchFaces.size())
                continue;
            bool usable = true;
            for (const auto& faceIndex : patchFaces) {
                const auto& face = m_remeshedPolygons[faceIndex];
                if (4 != face.size() || detail::hasRepeatedVertices(face)) {
                    usable = false;
                    break;
                }
                for (const auto& vertex : face) {
                    if (adj.isBorder[vertex] || adj.touched[vertex]) {
                        usable = false;
                        break;
                    }
                }
                if (!usable)
                    break;
            }
            if (!usable)
                continue;

            std::set<std::pair<size_t, size_t>> directedEdges;
            for (const auto& faceIndex : patchFaces) {
                const auto& face = m_remeshedPolygons[faceIndex];
                for (size_t i = 0; i < face.size(); ++i)
                    directedEdges.insert({ face[i], face[(i + 1) % face.size()] });
            }
            std::map<size_t, size_t> boundaryNext;
            std::unordered_map<size_t, size_t> buriedCounts;
            size_t buriedEdgeNum = 0;
            bool simpleBoundary = true;
            for (const auto& directedEdge : directedEdges) {
                if (directedEdges.end() != directedEdges.find({ directedEdge.second, directedEdge.first })) {
                    if (directedEdge.first < directedEdge.second) {
                        ++buriedEdgeNum;
                        ++buriedCounts[directedEdge.first];
                        ++buriedCounts[directedEdge.second];
                    }
                    continue;
                }
                if (!boundaryNext.insert({ directedEdge.first, directedEdge.second }).second) {
                    simpleBoundary = false;
                    break;
                }
            }
            if (!simpleBoundary || hexagonSize != boundaryNext.size()
                || patchBuriedEdgeNum != buriedEdgeNum)
                continue;

            std::vector<size_t> hexagon;
            hexagon.reserve(hexagonSize);
            const size_t start = boundaryNext.begin()->first;
            size_t walk = start;
            for (size_t i = 0; i < hexagonSize; ++i) {
                hexagon.push_back(walk);
                const auto& findNext = boundaryNext.find(walk);
                if (boundaryNext.end() == findNext)
                    break;
                walk = findNext->second;
            }
            if (hexagonSize != hexagon.size() || walk != start || detail::hasRepeatedVertices(hexagon))
                continue;

            int oldScore = valenceScore(vertexNeighbors[first].size())
                + valenceScore(vertexNeighbors[second].size());
            for (const auto& corner : hexagon)
                oldScore += valenceScore(vertexNeighbors[corner].size());
            Vector3 oldNormal;
            double oldMaxAspect = 0.0;
            for (const auto& faceIndex : patchFaces) {
                oldNormal += detail::polygonAreaNormal(m_remeshedVertices, m_remeshedPolygons[faceIndex]);
                if (m_options.maximumAspect > 0.0) {
                    oldMaxAspect = std::max(oldMaxAspect,
                        detail::polygonAspectRatio(m_remeshedVertices, m_remeshedPolygons[faceIndex]));
                }
            }

            int bestScore = 0;
            double bestFlow = 0.0;
            std::vector<std::vector<size_t>> bestQuads;
            for (size_t i = 0; i < hexagonSize / 2; ++i) {
                const size_t across = i + hexagonSize / 2;
                const size_t corner = hexagon[i];
                const size_t opposite = hexagon[across];
                if (hasNbr(vertexNeighbors[corner], opposite))
                    continue;

                int newScore = 0;
                bool lopsided = false;
                for (size_t j = 0; j < hexagonSize && !lopsided; ++j) {
                    const size_t valence = vertexNeighbors[hexagon[j]].size()
                        - buriedCounts[hexagon[j]] + (i == j || across == j ? 1 : 0);
                    if (valence < minValence)
                        lopsided = true;
                    newScore += valenceScore(valence);
                }
                if (lopsided || newScore > oldScore)
                    continue;

                std::vector<std::vector<size_t>> quads = {
                    { corner, hexagon[(i + 1) % hexagonSize],
                        hexagon[(i + 2) % hexagonSize], opposite },
                    { opposite, hexagon[(across + 1) % hexagonSize],
                        hexagon[(across + 2) % hexagonSize], corner }
                };
                bool folded = false;
                double newMaxAspect = 0.0;
                for (const auto& quad : quads) {
                    if (Vector3::dotProduct(oldNormal, detail::polygonAreaNormal(m_remeshedVertices, quad)) <= 0.0) {
                        folded = true;
                        break;
                    }
                    if (m_options.maximumAspect > 0.0)
                        newMaxAspect = std::max(newMaxAspect, detail::polygonAspectRatio(m_remeshedVertices, quad));
                }
                if (folded)
                    continue;
                if (m_options.maximumAspect > 0.0 && newMaxAspect > std::max(2.5 * m_options.maximumAspect, oldMaxAspect))
                    continue;

                const auto span = m_remeshedVertices[opposite] - m_remeshedVertices[corner];
                const auto direction = span.normalized();
                const std::unordered_set<size_t> cornerSkip = {
                    hexagon[(i + 1) % hexagonSize],
                    hexagon[(i + hexagonSize - 1) % hexagonSize], first, second
                };
                const std::unordered_set<size_t> oppositeSkip = {
                    hexagon[(across + 1) % hexagonSize],
                    hexagon[(across + hexagonSize - 1) % hexagonSize], first, second
                };
                double newFlow = flowScoreAt(corner, direction, cornerSkip)
                    + flowScoreAt(opposite, -direction, oppositeSkip);
                for (const auto& quad : quads)
                    newFlow += detail::quadCornerOrthogonalityScore(m_remeshedVertices, quad);
                if (!bestQuads.empty()
                    && (newScore > bestScore
                        || (newScore == bestScore && newFlow <= bestFlow)))
                    continue;

                bestScore = newScore;
                bestFlow = newFlow;
                bestQuads = std::move(quads);
            }
            if (bestQuads.empty())
                continue;

            for (const auto& faceIndex : patchFaces) {
                removedFace[faceIndex] = 1;
                for (const auto& vertex : m_remeshedPolygons[faceIndex])
                    adj.touched[vertex] = 1;
            }
            for (auto& quad : bestQuads)
                addedFaces.push_back(std::move(quad));
            collapsedVertices.insert(hexagon.begin(), hexagon.end());
            ++roundCollapseCount;
        }

        if (0 == roundCollapseCount)
            break;

        std::vector<std::vector<size_t>> rewritten;
        rewritten.reserve(m_remeshedPolygons.size() + addedFaces.size());
        for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
            if (removedFace[faceIndex])
                continue;
            rewritten.push_back(std::move(m_remeshedPolygons[faceIndex]));
        }
        for (auto& face : addedFaces)
            rewritten.push_back(std::move(face));
        m_remeshedPolygons = std::move(rewritten);
        collapseCount += roundCollapseCount;
    }

    if (0 == collapseCount)
        return;

    // Drops what the pass left unreferenced; the uv array follows the same table.
    const auto oldToNew = compactRemeshedVertices();
    std::unordered_set<size_t> compactedCollapsedVertices;
    for (const auto& vertex : collapsedVertices) {
        const auto& findNew = oldToNew.find(vertex);
        if (oldToNew.end() != findNew)
            compactedCollapsedVertices.insert(findNew->second);
    }

    Log::write(Log::Debug, "Collapse three valence edge pairs:" + std::to_string(collapseCount));
    rebuildHalfEdges();

    smoothAroundVertices(compactedCollapsedVertices, 3, 5);
}

}
