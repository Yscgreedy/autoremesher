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

// Valence raising.  A face that carries more sides than the target valence
// gets split, and a diagonal that leaves two high valence vertices facing each
// other gets switched; both passes only act when the split keeps the mesh
// manifold and does not duplicate a face.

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

void QuadExtractor::splitSixEdgeFaces()
{
    if (m_remeshedVertices.empty() || m_remeshedPolygons.empty())
        return;

    std::unordered_map<size_t, std::unordered_set<size_t>> vertexNeighbors;
    vertexNeighbors.reserve(m_remeshedVertices.size());
    for (const auto& face : m_remeshedPolygons) {
        for (size_t i = 0; i < face.size(); ++i) {
            size_t j = (i + 1) % face.size();
            vertexNeighbors[face[i]].insert(face[j]);
            vertexNeighbors[face[j]].insert(face[i]);
        }
    }

    auto flowScoreAt = [&](size_t vertex, const Vector3& direction,
                           const std::unordered_set<size_t>& faceNeighbors) {
        double best = -1.0;
        const auto& findNeighbors = vertexNeighbors.find(vertex);
        if (vertexNeighbors.end() == findNeighbors)
            return 0.0;
        bool found = false;
        for (const auto& neighbor : findNeighbors->second) {
            if (faceNeighbors.end() != faceNeighbors.find(neighbor))
                continue;
            auto incoming = (m_remeshedVertices[vertex] - m_remeshedVertices[neighbor]).normalized();
            double score = Vector3::dotProduct(incoming, direction);
            if (score > best)
                best = score;
            found = true;
        }
        return found ? best : 0.0;
    };

    auto cornerScore = [&](const std::vector<size_t>& quad) {
        double total = 0.0;
        for (size_t i = 0; i < quad.size(); ++i) {
            size_t h = (i + quad.size() - 1) % quad.size();
            size_t j = (i + 1) % quad.size();
            auto left = (m_remeshedVertices[quad[h]] - m_remeshedVertices[quad[i]]).normalized();
            auto right = (m_remeshedVertices[quad[j]] - m_remeshedVertices[quad[i]]).normalized();
            total += std::abs(Vector3::dotProduct(left, right));
        }
        return -total / quad.size();
    };

    size_t splitNum = 0;
    std::vector<std::vector<size_t>> polygons;
    polygons.reserve(m_remeshedPolygons.size());
    for (const auto& face : m_remeshedPolygons) {
        if (6 != face.size()) {
            polygons.push_back(face);
            continue;
        }
        std::unordered_set<size_t> uniqueVertices(face.begin(), face.end());
        if (6 != uniqueVertices.size()) {
            polygons.push_back(face);
            continue;
        }

        int bestCorner = -1;
        double bestScore = 0.0;
        for (size_t i = 0; i < 3; ++i) {
            size_t a = face[i];
            size_t b = face[i + 3];
            const auto& findNeighbors = vertexNeighbors.find(a);
            if (vertexNeighbors.end() != findNeighbors
                && findNeighbors->second.end() != findNeighbors->second.find(b)) {
                continue;
            }
            auto direction = (m_remeshedVertices[b] - m_remeshedVertices[a]).normalized();
            std::unordered_set<size_t> aFaceNeighbors = {
                face[(i + 5) % 6], face[(i + 1) % 6], b
            };
            std::unordered_set<size_t> bFaceNeighbors = {
                face[(i + 2) % 6], face[(i + 4) % 6], a
            };
            double score = flowScoreAt(a, direction, aFaceNeighbors)
                + flowScoreAt(b, -direction, bFaceNeighbors);
            score += cornerScore({ face[i], face[(i + 1) % 6], face[(i + 2) % 6], face[i + 3] });
            score += cornerScore({ face[i + 3], face[(i + 4) % 6], face[(i + 5) % 6], face[i] });
            if (-1 == bestCorner || score > bestScore) {
                bestCorner = (int)i;
                bestScore = score;
            }
        }
        if (-1 == bestCorner) {
            Log::write(Log::Debug, "Six edge face kept, no diagonal available");
            polygons.push_back(face);
            continue;
        }

        size_t i = (size_t)bestCorner;
        polygons.push_back({ face[i], face[(i + 1) % 6], face[(i + 2) % 6], face[i + 3] });
        polygons.push_back({ face[i + 3], face[(i + 4) % 6], face[(i + 5) % 6], face[i] });
        ++splitNum;
        vertexNeighbors[face[i]].insert(face[i + 3]);
        vertexNeighbors[face[i + 3]].insert(face[i]);
    }

    if (0 == splitNum)
        return;

    Log::write(Log::Debug, "Split six edge faces:" + std::to_string(splitNum));
    m_remeshedPolygons = std::move(polygons);
    rebuildHalfEdges();
}

void QuadExtractor::splitSevenEdgeFaces()
{
    if (m_remeshedVertices.empty() || m_remeshedPolygons.empty())
        return;

    std::unordered_map<size_t, std::unordered_set<size_t>> vertexNeighbors;
    vertexNeighbors.reserve(m_remeshedVertices.size());
    for (const auto& face : m_remeshedPolygons) {
        for (size_t i = 0; i < face.size(); ++i) {
            size_t j = (i + 1) % face.size();
            vertexNeighbors[face[i]].insert(face[j]);
            vertexNeighbors[face[j]].insert(face[i]);
        }
    }

    auto flowScoreAt = [&](size_t vertex, const Vector3& direction,
                           const std::unordered_set<size_t>& faceNeighbors) {
        double best = -1.0;
        const auto& findNeighbors = vertexNeighbors.find(vertex);
        if (vertexNeighbors.end() == findNeighbors)
            return 0.0;
        bool found = false;
        for (const auto& neighbor : findNeighbors->second) {
            if (faceNeighbors.end() != faceNeighbors.find(neighbor))
                continue;
            auto incoming = (m_remeshedVertices[vertex] - m_remeshedVertices[neighbor]).normalized();
            double score = Vector3::dotProduct(incoming, direction);
            if (score > best)
                best = score;
            found = true;
        }
        return found ? best : 0.0;
    };

    auto cornerScore = [&](const std::vector<size_t>& polygon) {
        double total = 0.0;
        for (size_t i = 0; i < polygon.size(); ++i) {
            size_t h = (i + polygon.size() - 1) % polygon.size();
            size_t j = (i + 1) % polygon.size();
            auto left = (m_remeshedVertices[polygon[h]] - m_remeshedVertices[polygon[i]]).normalized();
            auto right = (m_remeshedVertices[polygon[j]] - m_remeshedVertices[polygon[i]]).normalized();
            total += std::abs(Vector3::dotProduct(left, right));
        }
        return -total / polygon.size();
    };

    size_t splitNum = 0;
    std::vector<std::vector<size_t>> polygons;
    polygons.reserve(m_remeshedPolygons.size());
    for (const auto& face : m_remeshedPolygons) {
        if (7 != face.size()) {
            polygons.push_back(face);
            continue;
        }
        std::unordered_set<size_t> uniqueVertices(face.begin(), face.end());
        if (7 != uniqueVertices.size()) {
            polygons.push_back(face);
            continue;
        }

        int bestCorner = -1;
        double bestScore = 0.0;
        for (size_t i = 0; i < 7; ++i) {
            size_t a = face[i];
            size_t b = face[(i + 3) % 7];
            const auto& findNeighbors = vertexNeighbors.find(a);
            if (vertexNeighbors.end() != findNeighbors
                && findNeighbors->second.end() != findNeighbors->second.find(b)) {
                continue;
            }
            auto direction = (m_remeshedVertices[b] - m_remeshedVertices[a]).normalized();
            std::unordered_set<size_t> aFaceNeighbors = {
                face[(i + 6) % 7], face[(i + 1) % 7], b
            };
            std::unordered_set<size_t> bFaceNeighbors = {
                face[(i + 2) % 7], face[(i + 4) % 7], a
            };
            double score = flowScoreAt(a, direction, aFaceNeighbors)
                + flowScoreAt(b, -direction, bFaceNeighbors);
            score += cornerScore({ face[i], face[(i + 1) % 7], face[(i + 2) % 7], face[(i + 3) % 7] });
            score += cornerScore({ face[(i + 3) % 7], face[(i + 4) % 7], face[(i + 5) % 7], face[(i + 6) % 7], face[i] });
            if (-1 == bestCorner || score > bestScore) {
                bestCorner = (int)i;
                bestScore = score;
            }
        }
        if (-1 == bestCorner) {
            Log::write(Log::Debug, "Seven edge face kept, no diagonal available");
            polygons.push_back(face);
            continue;
        }

        size_t i = (size_t)bestCorner;
        polygons.push_back({ face[i], face[(i + 1) % 7], face[(i + 2) % 7], face[(i + 3) % 7] });
        polygons.push_back({ face[(i + 3) % 7], face[(i + 4) % 7], face[(i + 5) % 7], face[(i + 6) % 7], face[i] });
        ++splitNum;
        vertexNeighbors[face[i]].insert(face[(i + 3) % 7]);
        vertexNeighbors[face[(i + 3) % 7]].insert(face[i]);
    }

    if (0 == splitNum)
        return;

    Log::write(Log::Debug, "Split seven edge faces:" + std::to_string(splitNum));
    m_remeshedPolygons = std::move(polygons);
    rebuildHalfEdges();
}

void QuadExtractor::splitHighValenceTriangleFans()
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
    const auto valenceScore = [](size_t valence) {
        return valence > 4 ? (int)(valence - 4) : (int)(4 - valence);
    };
    const size_t minValence = 3;
    const size_t minFanValence = 5;
    const int trianglePayment = 2;

    size_t splitNum = 0;
    std::unordered_set<size_t> splitVertices;
    for (;;) {
        std::unordered_map<Edge, std::vector<size_t>, detail::CleanupEdgeHash> edgeFaces;
        edgeFaces.reserve(m_remeshedPolygons.size() * 2);
        std::unordered_map<size_t, std::unordered_set<size_t>> vertexNeighbors;
        vertexNeighbors.reserve(m_remeshedVertices.size());
        std::unordered_map<size_t, std::vector<size_t>> vertexFaces;
        for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
            const auto& face = m_remeshedPolygons[faceIndex];
            for (size_t i = 0; i < face.size(); ++i) {
                const size_t j = (i + 1) % face.size();
                edgeFaces[edgeOf(face[i], face[j])].push_back(faceIndex);
                vertexNeighbors[face[i]].insert(face[j]);
                vertexNeighbors[face[j]].insert(face[i]);
            }
            for (const auto& vertex : face)
                vertexFaces[vertex].push_back(faceIndex);
        }

        std::unordered_set<size_t> borderVertices;
        borderVertices.reserve(64);
        for (const auto& it : edgeFaces) {
            if (2 == it.second.size())
                continue;
            borderVertices.insert(it.first.first);
            borderVertices.insert(it.first.second);
        }

        const auto fanAround = [&](size_t vertex, std::vector<size_t>* fan) {
            fan->clear();
            const auto& findFaces = vertexFaces.find(vertex);
            if (vertexFaces.end() == findFaces || findFaces->second.empty())
                return false;
            const size_t startFace = findFaces->second.front();
            size_t currentFace = startFace;
            for (;;) {
                fan->push_back(currentFace);
                if (fan->size() > findFaces->second.size())
                    return false;
                const auto& face = m_remeshedPolygons[currentFace];
                size_t at = face.size();
                for (size_t i = 0; i < face.size(); ++i) {
                    if (vertex == face[i]) {
                        at = i;
                        break;
                    }
                }
                if (at >= face.size())
                    return false;
                const auto& incident = edgeFaces[edgeOf(vertex, face[(at + 1) % face.size()])];
                if (2 != incident.size())
                    return false;
                currentFace = incident[0] == currentFace ? incident[1] : incident[0];
                if (currentFace == startFace)
                    break;
            }
            return fan->size() == findFaces->second.size();
        };

        std::unordered_set<size_t> touchedVertices;
        size_t roundSplitNum = 0;
        std::set<size_t> fanVertices;
        for (const auto& it : vertexNeighbors) {
            if (it.second.size() >= minFanValence)
                fanVertices.insert(it.first);
        }
        for (const auto& vertex : fanVertices) {
            if (touchedVertices.end() != touchedVertices.find(vertex)
                || borderVertices.end() != borderVertices.find(vertex))
                continue;
            std::vector<size_t> fan;
            if (!fanAround(vertex, &fan) || fan.size() != vertexNeighbors[vertex].size())
                continue;

            int bestScore = 0;
            std::vector<std::vector<size_t>> bestQuads;
            std::vector<size_t> bestRun;
            std::vector<size_t> bestOctagon;
            Vector3 bestPosition;
            for (size_t runStart = 0; runStart < fan.size(); ++runStart) {
                const size_t oddSize = m_remeshedPolygons[fan[runStart]].size();
                if (3 != oddSize && 4 != oddSize)
                    continue;
                const size_t evenSize = 3 == oddSize ? 4 : 3;
                std::vector<size_t> run;
                run.reserve(4);
                for (size_t i = 0; i < 4; ++i) {
                    const size_t faceIndex = fan[(runStart + i) % fan.size()];
                    const auto& face = m_remeshedPolygons[faceIndex];
                    if (face.size() != (0 == i % 2 ? oddSize : evenSize)
                        || hasRepeatedVertex(face))
                        break;
                    run.push_back(faceIndex);
                }
                if (4 != run.size())
                    continue;

                std::set<std::pair<size_t, size_t>> directedEdges;
                for (const auto& faceIndex : run) {
                    const auto& face = m_remeshedPolygons[faceIndex];
                    for (size_t i = 0; i < face.size(); ++i)
                        directedEdges.insert({ face[i], face[(i + 1) % face.size()] });
                }
                std::unordered_map<size_t, size_t> boundaryNext;
                std::vector<Edge> buriedEdges;
                bool simpleBoundary = true;
                for (const auto& directedEdge : directedEdges) {
                    if (directedEdges.end() != directedEdges.find({ directedEdge.second, directedEdge.first })) {
                        if (directedEdge.first < directedEdge.second)
                            buriedEdges.push_back(edgeOf(directedEdge.first, directedEdge.second));
                        continue;
                    }
                    if (!boundaryNext.insert({ directedEdge.first, directedEdge.second }).second) {
                        simpleBoundary = false;
                        break;
                    }
                }
                if (!simpleBoundary || 8 != boundaryNext.size() || 3 != buriedEdges.size())
                    continue;
                bool buriedAtFanVertex = true;
                std::unordered_map<size_t, size_t> buriedCounts;
                for (const auto& buried : buriedEdges) {
                    if (vertex != buried.first && vertex != buried.second) {
                        buriedAtFanVertex = false;
                        break;
                    }
                    ++buriedCounts[buried.first];
                    ++buriedCounts[buried.second];
                }
                if (!buriedAtFanVertex)
                    continue;

                std::vector<size_t> octagon;
                octagon.reserve(8);
                size_t walk = vertex;
                for (size_t i = 0; i < 8; ++i) {
                    octagon.push_back(walk);
                    const auto& findNext = boundaryNext.find(walk);
                    if (boundaryNext.end() == findNext)
                        break;
                    walk = findNext->second;
                }
                if (8 != octagon.size() || walk != vertex || hasRepeatedVertex(octagon))
                    continue;
                const size_t brokenAt = octagon[4];
                if (buriedEdges.end() == std::find(buriedEdges.begin(), buriedEdges.end(), edgeOf(vertex, brokenAt)))
                    continue;
                bool touched = false;
                for (const auto& corner : octagon) {
                    if (touchedVertices.end() != touchedVertices.find(corner)) {
                        touched = true;
                        break;
                    }
                }
                if (touched)
                    continue;

                int newScore = 0;
                bool lopsided = false;
                for (size_t i = 0; i < 8 && !lopsided; ++i) {
                    const size_t valence = vertexNeighbors[octagon[i]].size()
                        - buriedCounts[octagon[i]] + (0 == i % 2 ? 1 : 0);
                    if (valence < minValence)
                        lopsided = true;
                    newScore += valenceScore(valence);
                }
                if (lopsided)
                    continue;
                int oldScore = trianglePayment;
                for (const auto& corner : octagon)
                    oldScore += valenceScore(vertexNeighbors[corner].size());
                if (newScore > oldScore)
                    continue;
                if (!bestQuads.empty() && newScore >= bestScore)
                    continue;

                addedVertex = m_remeshedVertices.size();
                addedPosition = (m_remeshedVertices[vertex] + m_remeshedVertices[brokenAt]) * 0.5;

                std::vector<std::vector<size_t>> quads;
                quads.reserve(4);
                for (size_t i = 0; i < 8; i += 2) {
                    quads.push_back({ octagon[i], octagon[(i + 1) % 8],
                        octagon[(i + 2) % 8], addedVertex });
                }

                Vector3 oldNormal;
                for (const auto& faceIndex : run)
                    oldNormal += faceNormal(m_remeshedPolygons[faceIndex]);
                bool shaped = true;
                for (const auto& quad : quads) {
                    if (Vector3::dotProduct(oldNormal, faceNormal(quad)) <= 0.0) {
                        shaped = false;
                        break;
                    }
                }
                addedVertex = noVertex;
                if (!shaped)
                    continue;

                bestScore = newScore;
                bestQuads = std::move(quads);
                bestRun = std::move(run);
                bestOctagon = std::move(octagon);
                bestPosition = addedPosition;
            }
            if (bestQuads.empty())
                continue;

            splitVertices.insert(m_remeshedVertices.size());
            m_remeshedVertices.push_back(bestPosition);
            // The new point is the midpoint of the fan centre (octagon[0]) and the
            // vertex across the buried edge (octagon[4]), the same pair that gave
            // bestPosition
            pushRemeshedVertexUv((remeshedVertexUv(bestOctagon[0])
                                     + remeshedVertexUv(bestOctagon[4]))
                * 0.5);
            for (size_t i = 0; i < bestRun.size(); ++i)
                m_remeshedPolygons[bestRun[i]] = bestQuads[i];
            touchedVertices.insert(bestOctagon.begin(), bestOctagon.end());
            splitVertices.insert(bestOctagon.begin(), bestOctagon.end());
            ++roundSplitNum;
        }

        if (0 == roundSplitNum)
            break;
        splitNum += roundSplitNum;
    }

    if (0 == splitNum)
        return;

    Log::write(Log::Debug, "Split high valence triangle fans:" + std::to_string(splitNum));
    rebuildHalfEdges();

    smoothAroundVertices(splitVertices, 3, 5);
}

void QuadExtractor::switchHighValenceEdges()
{
    if (m_remeshedVertices.empty() || m_remeshedPolygons.empty())
        return;

    using Edge = std::pair<size_t, size_t>;
    const auto edgeOf = [](size_t a, size_t b) {
        return std::make_pair(std::min(a, b), std::max(a, b));
    };
    const auto findDirectedEdge = [](const std::vector<size_t>& face, size_t from, size_t to) {
        for (size_t i = 0; i < face.size(); ++i) {
            if (from == face[i] && to == face[(i + 1) % face.size()])
                return i;
        }
        return face.size();
    };
    const auto faceNormal = [&](const std::vector<size_t>& face) {
        Vector3 normal;
        for (size_t i = 1; i + 1 < face.size(); ++i) {
            normal += Vector3::crossProduct(
                m_remeshedVertices[face[i]] - m_remeshedVertices[face[0]],
                m_remeshedVertices[face[i + 1]] - m_remeshedVertices[face[0]]);
        }
        return normal;
    };
    const auto cornerScore = [&](const std::vector<size_t>& quad) {
        double total = 0.0;
        for (size_t i = 0; i < quad.size(); ++i) {
            size_t h = (i + quad.size() - 1) % quad.size();
            size_t j = (i + 1) % quad.size();
            auto left = (m_remeshedVertices[quad[h]] - m_remeshedVertices[quad[i]]).normalized();
            auto right = (m_remeshedVertices[quad[j]] - m_remeshedVertices[quad[i]]).normalized();
            total += std::abs(Vector3::dotProduct(left, right));
        }
        return -total / quad.size();
    };
    // How far a point is from the four neighbors a quad point wants
    const auto valenceScore = [](size_t valence) {
        return valence > 4 ? (int)(valence - 4) : (int)(4 - valence);
    };

    // Two quads sharing an edge make a hexagon with three diagonals, the shared
    // edge being one of them. Switching to another diagonal takes one neighbor
    // away from each end of the shared edge and hands one to each end of the new
    // diagonal, no point is added, removed or moved
    size_t switchNum = 0;
    std::unordered_set<size_t> switchedVertices;
    const size_t vertexCount = m_remeshedVertices.size();
    auto hasNbr = [](const std::vector<size_t>& vec, size_t val) { return std::find(vec.begin(), vec.end(), val) != vec.end(); };
    detail::CleanupAdjacency adj;
    std::unordered_set<uint64_t> existingFaces;
    existingFaces.reserve(m_remeshedPolygons.size());
    for (const auto& face : m_remeshedPolygons)
        existingFaces.insert(detail::canonicalFaceHash(face));

    for (;;) {
        adj.rebuild(vertexCount, m_remeshedPolygons, false);
        const auto& vertexNeighbors = adj.vertexNeighbors;

        // A second switch reaching into the same hexagon would work off the face
        // indices and the valences the first one left behind
        size_t roundSwitchNum = 0;
        for (const size_t runIdx : adj.interiorRuns) {
            const uint64_t key = adj.edgeEntries[runIdx].key;
            const size_t a = static_cast<size_t>(key >> 32);
            const size_t b = static_cast<size_t>(key & 0xffffffffu);
            const size_t aValence = vertexNeighbors[a].size();
            const size_t bValence = vertexNeighbors[b].size();
            if (aValence <= 4 || bValence <= 4)
                continue;
            if (adj.isBorder[a] || adj.isBorder[b])
                continue;

            size_t first = adj.edgeEntries[runIdx].face;
            size_t second = adj.edgeEntries[runIdx + 1].face;
            if (4 != m_remeshedPolygons[first].size()
                || 4 != m_remeshedPolygons[second].size())
                continue;
            size_t firstEntry = findDirectedEdge(m_remeshedPolygons[first], a, b);
            if (firstEntry >= m_remeshedPolygons[first].size()) {
                std::swap(first, second);
                firstEntry = findDirectedEdge(m_remeshedPolygons[first], a, b);
            }
            const size_t secondEntry = findDirectedEdge(m_remeshedPolygons[second], b, a);
            if (firstEntry >= m_remeshedPolygons[first].size()
                || secondEntry >= m_remeshedPolygons[second].size())
                continue;

            // The hexagon runs b, c, d, a, e, f, keeping the winding of both quads
            const auto& firstFace = m_remeshedPolygons[first];
            const auto& secondFace = m_remeshedPolygons[second];
            const size_t c = firstFace[(firstEntry + 2) % 4];
            const size_t d = firstFace[(firstEntry + 3) % 4];
            const size_t e = secondFace[(secondEntry + 2) % 4];
            const size_t f = secondFace[(secondEntry + 3) % 4];
            const std::unordered_set<size_t> hexagon = { a, b, c, d, e, f };
            if (6 != hexagon.size())
                continue;
            bool anyTouched = false;
            for (const auto& vertex : hexagon) {
                if (adj.touched[vertex]) {
                    anyTouched = true;
                    break;
                }
            }
            if (anyTouched)
                continue;

            const Vector3 oldNormal = faceNormal(firstFace) + faceNormal(secondFace);
            const int oldValenceScore = valenceScore(aValence) + valenceScore(bValence);

            int bestGain = 0;
            double bestShape = 0.0;
            std::vector<size_t> bestFace1;
            std::vector<size_t> bestFace2;
            for (size_t candidate = 0; candidate < 2; ++candidate) {
                const size_t x = 0 == candidate ? c : d;
                const size_t y = 0 == candidate ? e : f;
                if (adj.isBorder[x] || adj.isBorder[y])
                    continue;
                // The new diagonal would land on an edge which is already there
                if (hasNbr(vertexNeighbors[x], y))
                    continue;
                const size_t xValence = vertexNeighbors[x].size();
                const size_t yValence = vertexNeighbors[y].size();
                const int gain = oldValenceScore + valenceScore(xValence) + valenceScore(yValence)
                    - (valenceScore(aValence - 1) + valenceScore(bValence - 1)
                        + valenceScore(xValence + 1) + valenceScore(yValence + 1));
                if (gain <= 0)
                    continue;
                std::vector<size_t> face1 = 0 == candidate
                    ? std::vector<size_t> { c, d, a, e }
                    : std::vector<size_t> { d, a, e, f };
                std::vector<size_t> face2 = 0 == candidate
                    ? std::vector<size_t> { e, f, b, c }
                    : std::vector<size_t> { f, b, c, d };
                if (Vector3::dotProduct(oldNormal, faceNormal(face1)) <= 0.0
                    || Vector3::dotProduct(oldNormal, faceNormal(face2)) <= 0.0)
                    continue;
                if (existingFaces.end() != existingFaces.find(detail::canonicalFaceHash(face1))
                    || existingFaces.end() != existingFaces.find(detail::canonicalFaceHash(face2)))
                    continue;
                const double shape = cornerScore(face1) + cornerScore(face2);
                if (gain < bestGain || (gain == bestGain && shape <= bestShape))
                    continue;
                bestGain = gain;
                bestShape = shape;
                bestFace1 = std::move(face1);
                bestFace2 = std::move(face2);
            }
            if (bestFace1.empty())
                continue;

            existingFaces.erase(detail::canonicalFaceHash(firstFace));
            existingFaces.erase(detail::canonicalFaceHash(secondFace));
            existingFaces.insert(detail::canonicalFaceHash(bestFace1));
            existingFaces.insert(detail::canonicalFaceHash(bestFace2));
            m_remeshedPolygons[first] = std::move(bestFace1);
            m_remeshedPolygons[second] = std::move(bestFace2);
            for (const auto& hv : hexagon) adj.touched[hv] = 1;
            switchedVertices.insert(hexagon.begin(), hexagon.end());
            ++roundSwitchNum;
        }

        if (0 == roundSwitchNum)
            break;
        switchNum += roundSwitchNum;
    }

    if (0 == switchNum)
        return;

    Log::write(Log::Debug, "Switch high valence edges:" + std::to_string(switchNum));
    rebuildHalfEdges();

    // The switched quads kept their points, pull the reconnected patches back
    // into shape
    smoothAroundVertices(switchedVertices, 3, 5);
}

}
