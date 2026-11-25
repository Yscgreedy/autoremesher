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
// pairs) and the triangle cleanup sweep that removes what the collapses leave
// behind.

#include <core/extract/quadextractor.h>
#include <core/extract/quadextractor_internal.h>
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
    const auto hasRepeatedVertex = [](const std::vector<size_t>& face) {
        for (size_t i = 0; i < face.size(); ++i)
            for (size_t j = i + 1; j < face.size(); ++j)
                if (face[i] == face[j])
                    return true;
        return false;
    };
    const size_t noVertex = std::numeric_limits<size_t>::max();
    const size_t noFace = std::numeric_limits<size_t>::max();
    Vector3 addedPosition;
    size_t addedVertex = noVertex;
    const auto positionOf = [&](size_t vertex) {
        return vertex == addedVertex ? addedPosition : m_remeshedVertices[vertex];
    };
    const auto faceNormal = [&](const std::vector<size_t>& face) {
        Vector3 normal;
        const auto origin = positionOf(face[0]);
        for (size_t i = 1; i + 1 < face.size(); ++i) {
            normal += Vector3::crossProduct(positionOf(face[i]) - origin,
                positionOf(face[i + 1]) - origin);
        }
        return normal;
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
            if (4 != face.size() || hasRepeatedVertex(face))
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
            if (candidate.size() != face.size() || hasRepeatedVertex(candidate)) {
                valid = false;
                break;
            }
            if (Vector3::dotProduct(faceNormal(face), faceNormal(candidate)) <= 0.0) {
                valid = false;
                break;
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

        m_remeshedVertices.push_back(addedPosition);
        // The point in the middle of the collapsed diagonal is the midpoint of the
        // pair, so its uv is the midpoint of theirs
        pushRemeshedVertexUv((remeshedVertexUv(first) + remeshedVertexUv(second)) * 0.5);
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
    const auto hasRepeatedVertex = [](const std::vector<size_t>& face) {
        std::unordered_set<size_t> vertices(face.begin(), face.end());
        return vertices.size() != face.size();
    };
    const size_t noVertex = std::numeric_limits<size_t>::max();
    Vector3 addedPosition;
    size_t addedVertex = noVertex;
    const auto positionOf = [&](size_t vertex) {
        return vertex == addedVertex ? addedPosition : m_remeshedVertices[vertex];
    };
    const auto faceNormal = [&](const std::vector<size_t>& face) {
        Vector3 normal;
        const auto origin = positionOf(face[0]);
        for (size_t i = 1; i + 1 < face.size(); ++i) {
            normal += Vector3::crossProduct(positionOf(face[i]) - origin,
                positionOf(face[i + 1]) - origin);
        }
        return normal;
    };
    const size_t minSideValence = 5;

    size_t collapseCount = 0;
    std::unordered_set<size_t> collapsedVertices;
    auto hasNbr = [](const std::vector<size_t>& vec, size_t val) { return std::find(vec.begin(), vec.end(), val) != vec.end(); };
    detail::CleanupAdjacency adj;
    for (;;) {
        adj.rebuild(m_remeshedVertices.size(), m_remeshedPolygons, true);
        const auto& vertexNeighbors = adj.vertexNeighbors;
        const auto& vertexFaces = adj.vertexFaces;

        std::unordered_map<size_t, std::vector<size_t>> replacedFaces;
        std::vector<uint8_t> removedFace(m_remeshedPolygons.size(), 0);
        size_t roundCollapseCount = 0;
        for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
            const auto& quad = m_remeshedPolygons[faceIndex];
            if (4 != quad.size() || hasRepeatedVertex(quad))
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
                addedPosition = (m_remeshedVertices[corner] + m_remeshedVertices[opposite]) * 0.5;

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
                    if (candidate.size() != face.size() || hasRepeatedVertex(candidate)) {
                        valid = false;
                        break;
                    }
                    if (Vector3::dotProduct(faceNormal(face), faceNormal(candidate)) <= 0.0) {
                        valid = false;
                        break;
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

                m_remeshedVertices.push_back(addedPosition);
                // The corner and the opposite corner meet in the middle
                pushRemeshedVertexUv((remeshedVertexUv(corner) + remeshedVertexUv(opposite)) * 0.5);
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
    const auto hasRepeatedVertex = [](const std::vector<size_t>& face) {
        std::unordered_set<size_t> vertices(face.begin(), face.end());
        return vertices.size() != face.size();
    };
    const auto faceNormal = [this](const std::vector<size_t>& face) {
        Vector3 normal;
        const auto origin = m_remeshedVertices[face[0]];
        for (size_t i = 1; i + 1 < face.size(); ++i) {
            normal += Vector3::crossProduct(m_remeshedVertices[face[i]] - origin,
                m_remeshedVertices[face[i + 1]] - origin);
        }
        return normal;
    };
    const auto valenceScore = [](size_t valence) {
        return valence > 4 ? (int)(valence - 4) : (int)(4 - valence);
    };
    const auto cornerScore = [this](const std::vector<size_t>& quad) {
        double total = 0.0;
        for (size_t i = 0; i < quad.size(); ++i) {
            const size_t h = (i + quad.size() - 1) % quad.size();
            const size_t j = (i + 1) % quad.size();
            const auto left = (m_remeshedVertices[quad[h]] - m_remeshedVertices[quad[i]]).normalized();
            const auto right = (m_remeshedVertices[quad[j]] - m_remeshedVertices[quad[i]]).normalized();
            total += std::abs(Vector3::dotProduct(left, right));
        }
        return -total / quad.size();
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
    for (;;) {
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
                if (4 != face.size() || hasRepeatedVertex(face)) {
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
            if (hexagonSize != hexagon.size() || walk != start || hasRepeatedVertex(hexagon))
                continue;

            int oldScore = valenceScore(vertexNeighbors[first].size())
                + valenceScore(vertexNeighbors[second].size());
            for (const auto& corner : hexagon)
                oldScore += valenceScore(vertexNeighbors[corner].size());
            Vector3 oldNormal;
            for (const auto& faceIndex : patchFaces)
                oldNormal += faceNormal(m_remeshedPolygons[faceIndex]);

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
                for (const auto& quad : quads) {
                    if (Vector3::dotProduct(oldNormal, faceNormal(quad)) <= 0.0) {
                        folded = true;
                        break;
                    }
                }
                if (folded)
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
                    newFlow += cornerScore(quad);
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

void QuadExtractor::cleanupTriangles()
{
    if (m_remeshedVertices.empty() || m_remeshedPolygons.empty())
        return;

    using Edge = std::pair<size_t, size_t>;
    const auto edgeOf = [](size_t a, size_t b) {
        return std::make_pair(std::min(a, b), std::max(a, b));
    };
    const auto faceHasRepeatedVertex = [](const std::vector<size_t>& face) {
        for (size_t i = 0; i < face.size(); ++i)
            for (size_t j = i + 1; j < face.size(); ++j)
                if (face[i] == face[j])
                    return true;
        return false;
    };
    const auto polygonNormal = [](const std::vector<Vector3>& positions) {
        Vector3 normal;
        for (size_t i = 1; i + 1 < positions.size(); ++i) {
            normal += Vector3::crossProduct(positions[i] - positions[0],
                positions[i + 1] - positions[0]);
        }
        return normal;
    };

    // The route of a triangle is the ladder of edges crossing the quad strip that
    // leads to the nearest sink, a border or another non quad face. Every rung of
    // the ladder collapses in the same step: the strip closes up, the sink loses
    // one side, and the valence of the vertices along the way is left untouched
    // because each pair of side edges merges together with its rung.
    // Collapsing one rung at a time instead lets the surviving vertex take part in
    // the next collapse as well, which grows a fan of slivers around a single point
    const size_t maxRouteLength = 20;
    const size_t noFace = std::numeric_limits<size_t>::max();

    std::unordered_set<Edge, detail::CleanupEdgeHash> rejectedEdges;
    std::unordered_set<size_t> collapsedVertices;
    size_t collapseCount = 0;

    // The edge and vertex adjacency used to be rebuilt from the whole polygon set
    // once per accepted collapse, which made this pass quadratic in the number of
    // collapses.  Both indices are now built once and patched for the handful of
    // faces an operation actually rewrites; dissolved faces are left empty in place
    // so face indices stay stable.
    std::unordered_map<Edge, std::vector<size_t>, detail::CleanupEdgeHash> edgeFaces;
    edgeFaces.reserve(m_remeshedPolygons.size() * 2);
    std::vector<std::vector<size_t>> vertexFaces;
    const auto addFaceToIndices = [&](size_t faceIndex) {
        const auto& face = m_remeshedPolygons[faceIndex];
        for (size_t i = 0; i < face.size(); ++i)
            edgeFaces[edgeOf(face[i], face[(i + 1) % face.size()])].push_back(faceIndex);
        for (const size_t vertex : face) {
            if (vertex >= vertexFaces.size())
                vertexFaces.resize(vertex + 1);
            vertexFaces[vertex].push_back(faceIndex);
        }
    };
    const auto removeFaceFromIndices = [&](size_t faceIndex) {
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
        }
    };
    edgeFaces.reserve(m_remeshedPolygons.size() * 3);
    for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex)
        addFaceToIndices(faceIndex);

    auto walkRoute = [&](size_t startFace, const Edge& startEdge,
                         std::vector<Edge>* rungs,
                         std::vector<size_t>* dissolvedFaces,
                         size_t* sinkFace) {
        rungs->clear();
        dissolvedFaces->clear();
        dissolvedFaces->push_back(startFace);
        *sinkFace = noFace;
        // Both bookkeeping sets are at most maxRouteLength long, so plain
        // arrays keep the candidate walk allocation free.
        size_t rungVertices[40]; // two vertices per rung, at most 20 rungs
        size_t rungVertexCount = 0;
        size_t currentFace = startFace;
        Edge rung = startEdge;
        for (;;) {
            if (rungs->size() >= maxRouteLength)
                return false;
            // Two rungs sharing a vertex would collapse into each other
            for (size_t i = 0; i < rungVertexCount; ++i)
                if (rungVertices[i] == rung.first || rungVertices[i] == rung.second)
                    return false;
            rungVertices[rungVertexCount++] = rung.first;
            rungVertices[rungVertexCount++] = rung.second;
            rungs->push_back(rung);
            const auto findIncident = edgeFaces.find(rung);
            if (edgeFaces.end() == findIncident)
                return false;
            const auto& incident = findIncident->second;
            if (1 == incident.size())
                return true;
            if (2 != incident.size())
                return false;
            const size_t neighbor = incident[0] == currentFace
                ? incident[1]
                : incident[0];
            bool alreadyDissolved = false;
            for (const size_t face : *dissolvedFaces)
                if (face == neighbor) {
                    alreadyDissolved = true;
                    break;
                }
            if (alreadyDissolved)
                return false;
            const auto& neighborFace = m_remeshedPolygons[neighbor];
            if (4 != neighborFace.size()) {
                *sinkFace = neighbor;
                return true;
            }
            size_t entry = neighborFace.size();
            for (size_t i = 0; i < neighborFace.size(); ++i) {
                if (edgeOf(neighborFace[i], neighborFace[(i + 1) % neighborFace.size()]) == rung) {
                    entry = i;
                    break;
                }
            }
            if (entry >= neighborFace.size())
                return false;
            dissolvedFaces->push_back(neighbor);
            currentFace = neighbor;
            rung = edgeOf(neighborFace[(entry + 2) % 4], neighborFace[(entry + 3) % 4]);
        }
    };

    std::vector<Edge> route;
    std::vector<size_t> routeFaces;
    size_t routeSink = noFace;
    std::vector<Edge> candidateRoute;
    std::vector<size_t> candidateFaces;
    std::vector<size_t> changedFaces;
    std::vector<size_t> changedVertices;
    std::vector<size_t> previousFaces;
    for (;;) {
        route.clear();
        routeFaces.clear();
        routeSink = noFace;
        for (size_t startFace = 0; startFace < m_remeshedPolygons.size(); ++startFace) {
            const auto& triangle = m_remeshedPolygons[startFace];
            if (3 != triangle.size() || faceHasRepeatedVertex(triangle))
                continue;
            for (size_t i = 0; i < 3; ++i) {
                const Edge startEdge = edgeOf(triangle[i], triangle[(i + 1) % 3]);
                if (rejectedEdges.end() != rejectedEdges.find(startEdge))
                    continue;
                size_t candidateSink = noFace;
                if (!walkRoute(startFace, startEdge, &candidateRoute, &candidateFaces, &candidateSink))
                    continue;
                // The shorter the ladder, the less of the surrounding mesh it takes with it
                if (route.empty() || candidateRoute.size() < route.size()) {
                    route = candidateRoute;
                    routeFaces = candidateFaces;
                    routeSink = candidateSink;
                }
            }
        }
        if (route.empty())
            break;

        std::unordered_map<size_t, size_t> mergedInto;
        std::unordered_map<size_t, Vector3> mergedPositions;
        std::unordered_map<size_t, Vector2> mergedUvs;
        for (const auto& rung : route) {
            mergedInto.insert({ rung.second, rung.first });
            mergedPositions.insert({ rung.first,
                (m_remeshedVertices[rung.first] + m_remeshedVertices[rung.second]) * 0.5 });
            mergedUvs.insert({ rung.first,
                (remeshedVertexUv(rung.first) + remeshedVertexUv(rung.second)) * 0.5 });
        }
        const auto rewriteVertex = [&](size_t vertex) {
            const auto& findMerged = mergedInto.find(vertex);
            return mergedInto.end() == findMerged ? vertex : findMerged->second;
        };
        const auto rewritePosition = [&](size_t vertex) {
            const auto& findPosition = mergedPositions.find(vertex);
            return mergedPositions.end() == findPosition
                ? m_remeshedVertices[vertex]
                : findPosition->second;
        };

        // Only the faces around the merged vertices can change, so only those are
        // rewritten and revalidated; everything else keeps the shape it had.
        changedVertices.clear();
        for (const auto& it : mergedPositions)
            changedVertices.push_back(it.first);
        for (const auto& it : mergedInto)
            changedVertices.push_back(it.first);
        changedFaces.clear();
        for (const size_t vertex : changedVertices) {
            if (vertex >= vertexFaces.size())
                continue;
            for (const size_t faceIndex : vertexFaces[vertex])
                changedFaces.push_back(faceIndex);
        }
        for (const size_t faceIndex : routeFaces)
            changedFaces.push_back(faceIndex);
        if (noFace != routeSink)
            changedFaces.push_back(routeSink);
        std::sort(changedFaces.begin(), changedFaces.end());
        changedFaces.erase(std::unique(changedFaces.begin(), changedFaces.end()), changedFaces.end());

        std::vector<std::vector<size_t>> replacements;
        replacements.reserve(changedFaces.size());
        std::unordered_set<uint64_t> touchedFaces;
        std::unordered_map<Edge, size_t, detail::CleanupEdgeHash> touchedEdgeCounts;
        bool valid = true;
        for (const size_t faceIndex : changedFaces) {
            const auto& face = m_remeshedPolygons[faceIndex];
            std::vector<size_t> candidate;
            candidate.reserve(face.size());
            for (const auto& vertex : face) {
                const size_t rewrittenVertex = rewriteVertex(vertex);
                if (candidate.empty() || candidate.back() != rewrittenVertex)
                    candidate.push_back(rewrittenVertex);
            }
            if (candidate.size() > 1 && candidate.front() == candidate.back())
                candidate.pop_back();
            // The strip faces and a triangle sink are meant to disappear, everything
            // else has to come out of the collapse with the shape it went in with,
            // apart from the sink which gives up exactly one side
            const bool dissolving = routeFaces.end() != std::find(routeFaces.begin(), routeFaces.end(), faceIndex)
                || (faceIndex == routeSink && 3 == face.size());
            if (dissolving) {
                if (candidate.size() >= 3) {
                    valid = false;
                    break;
                }
                replacements.push_back(std::vector<size_t>());
                continue;
            }
            const size_t expectedSize = faceIndex == routeSink ? face.size() - 1 : face.size();
            if (candidate.size() != expectedSize || faceHasRepeatedVertex(candidate)) {
                valid = false;
                break;
            }
            {
                std::vector<Vector3> before;
                before.reserve(face.size());
                for (const auto& vertex : face)
                    before.push_back(m_remeshedVertices[vertex]);
                std::vector<Vector3> after;
                after.reserve(candidate.size());
                for (const auto& vertex : candidate)
                    after.push_back(rewritePosition(vertex));
                if (Vector3::dotProduct(polygonNormal(before), polygonNormal(after)) <= 0.0) {
                    valid = false;
                    break;
                }
                // A face that duplicates another one must share every vertex with it,
                // so both of them are among the faces touched by the collapse
                if (!touchedFaces.insert(detail::canonicalFaceHash(candidate)).second) {
                    valid = false;
                    break;
                }
                for (size_t i = 0; i < candidate.size(); ++i) {
                    const Edge edge = edgeOf(candidate[i], candidate[(i + 1) % candidate.size()]);
                    if (mergedPositions.end() == mergedPositions.find(edge.first)
                        && mergedPositions.end() == mergedPositions.find(edge.second))
                        continue;
                    if (++touchedEdgeCounts[edge] > 2) {
                        valid = false;
                        break;
                    }
                }
                if (!valid)
                    break;
            }
            replacements.push_back(std::move(candidate));
        }
        if (!valid) {
            rejectedEdges.insert(route.front());
            continue;
        }

        for (const auto& it : mergedPositions) {
            m_remeshedVertices[it.first] = it.second;
            // The survivor moved to the average of the pair it absorbed
            setRemeshedVertexUv(it.first, mergedUvs[it.first]);
            collapsedVertices.insert(it.first);
        }
        for (size_t i = 0; i < changedFaces.size(); ++i) {
            const size_t faceIndex = changedFaces[i];
            removeFaceFromIndices(faceIndex);
            m_remeshedPolygons[faceIndex] = std::move(replacements[i]);
            if (!m_remeshedPolygons[faceIndex].empty())
                addFaceToIndices(faceIndex);
        }
        ++collapseCount;
    }

    if (0 == collapseCount)
        return;

    // Drop the dissolved faces, then compact the vertices they left behind.
    {
        std::vector<std::vector<size_t>> keptFaces;
        keptFaces.reserve(m_remeshedPolygons.size());
        for (auto& face : m_remeshedPolygons)
            if (!face.empty())
                keptFaces.push_back(std::move(face));
        m_remeshedPolygons = std::move(keptFaces);
    }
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

    Log::write(Log::Debug, "Cleanup triangle faces:" + std::to_string(collapseCount));
    rebuildHalfEdges();

    // The rungs met halfway, pull the closed up strips back onto the source mesh
    smoothAroundVertices(compactedCollapsedVertices, 3, 5);
}

}
