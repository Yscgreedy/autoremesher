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

// Face merging: two quads fused across a shared edge, a triangle fan converted
// into quads, a three and a five valence pair turned into one quad, and the
// shared five edge faces merged one edge at a time.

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

void QuadExtractor::convertTriangleAndFiveEdgeFans()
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
    const size_t maxValence = 6;
    const size_t minFanValence = 4;
    const size_t maxFanValence = 6;

    size_t convertNum = 0;
    std::unordered_set<size_t> convertedVertices;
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
        size_t roundConvertNum = 0;
        std::set<size_t> fanVertices;
        for (const auto& it : vertexNeighbors) {
            if (it.second.size() >= minFanValence && it.second.size() <= maxFanValence)
                fanVertices.insert(it.first);
        }
        for (const auto& vertex : fanVertices) {
            if (touchedVertices.end() != touchedVertices.find(vertex)
                || borderVertices.end() != borderVertices.find(vertex))
                continue;
            std::vector<size_t> fan;
            if (!fanAround(vertex, &fan) || fan.size() != vertexNeighbors[vertex].size())
                continue;

            size_t trianglePosition = fan.size();
            size_t pentagonPosition = fan.size();
            bool wellFormed = true;
            for (size_t i = 0; i < fan.size() && wellFormed; ++i) {
                const auto& face = m_remeshedPolygons[fan[i]];
                if (hasRepeatedVertex(face)) {
                    wellFormed = false;
                } else if (3 == face.size()) {
                    if (trianglePosition < fan.size())
                        wellFormed = false;
                    trianglePosition = i;
                } else if (5 == face.size()) {
                    if (pentagonPosition < fan.size())
                        wellFormed = false;
                    pentagonPosition = i;
                } else if (4 != face.size()) {
                    wellFormed = false;
                }
            }
            if (!wellFormed || trianglePosition >= fan.size() || pentagonPosition >= fan.size())
                continue;

            const size_t forwardGap = (pentagonPosition + fan.size() - trianglePosition) % fan.size();
            const size_t backwardGap = fan.size() - forwardGap;
            if (2 != std::min(forwardGap, backwardGap))
                continue;
            const size_t runStart = forwardGap <= backwardGap ? trianglePosition : pentagonPosition;
            std::vector<size_t> run;
            run.reserve(3);
            for (size_t i = 0; i < 3; ++i)
                run.push_back(fan[(runStart + i) % fan.size()]);

            std::set<std::pair<size_t, size_t>> directedEdges;
            for (const auto& faceIndex : run) {
                const auto& face = m_remeshedPolygons[faceIndex];
                for (size_t i = 0; i < face.size(); ++i)
                    directedEdges.insert({ face[i], face[(i + 1) % face.size()] });
            }
            std::unordered_map<size_t, size_t> boundaryNext;
            std::vector<Edge> buriedEdges;
            bool simpleBoundary = true;
            for (const auto& it : directedEdges) {
                if (directedEdges.end() != directedEdges.find({ it.second, it.first })) {
                    if (it.first < it.second)
                        buriedEdges.push_back(edgeOf(it.first, it.second));
                    continue;
                }
                if (!boundaryNext.insert({ it.first, it.second }).second) {
                    simpleBoundary = false;
                    break;
                }
            }
            if (!simpleBoundary || 8 != boundaryNext.size() || 2 != buriedEdges.size())
                continue;
            bool buriedAtFanVertex = true;
            for (const auto& edge : buriedEdges) {
                if (vertex != edge.first && vertex != edge.second) {
                    buriedAtFanVertex = false;
                    break;
                }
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
            bool touched = false;
            for (const auto& corner : octagon) {
                if (touchedVertices.end() != touchedVertices.find(corner)) {
                    touched = true;
                    break;
                }
            }
            if (touched)
                continue;

            bool lopsided = false;
            for (size_t i = 0; i < 8 && !lopsided; i += 2) {
                size_t valence = vertexNeighbors[octagon[i]].size();
                for (const auto& edge : buriedEdges) {
                    if (octagon[i] == edge.first || octagon[i] == edge.second)
                        --valence;
                }
                if (++valence > maxValence)
                    lopsided = true;
            }
            if (lopsided)
                continue;

            addedVertex = m_remeshedVertices.size();
            addedPosition = Vector3();
            for (size_t i = 0; i < 8; i += 2)
                addedPosition += m_remeshedVertices[octagon[i]];
            addedPosition /= 4.0;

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
            if (!shaped) {
                addedVertex = noVertex;
                continue;
            }

            m_remeshedVertices.push_back(addedPosition);
            // A fan centre is the average of the four alternate ring corners
            pushRemeshedVertexUv((remeshedVertexUv(octagon[0]) + remeshedVertexUv(octagon[2])
                                     + remeshedVertexUv(octagon[4]) + remeshedVertexUv(octagon[6]))
                * 0.25);
            for (size_t i = 0; i < quads.size(); ++i) {
                if (i < run.size())
                    m_remeshedPolygons[run[i]] = quads[i];
                else
                    m_remeshedPolygons.push_back(quads[i]);
            }
            touchedVertices.insert(octagon.begin(), octagon.end());
            convertedVertices.insert(octagon.begin(), octagon.end());
            convertedVertices.insert(addedVertex);
            addedVertex = noVertex;
            ++roundConvertNum;
        }

        if (0 == roundConvertNum)
            break;
        convertNum += roundConvertNum;
    }

    if (0 == convertNum)
        return;

    Log::write(Log::Debug, "Convert triangle and five edge fans:" + std::to_string(convertNum));
    rebuildHalfEdges();

    smoothAroundVertices(convertedVertices, 3, 5);
}

void QuadExtractor::mergeDoubleSharedEdgeQuads()
{
    if (m_remeshedVertices.empty() || m_remeshedPolygons.empty())
        return;

    const auto hasRepeatedVertex = [](const std::vector<size_t>& face) {
        std::unordered_set<size_t> vertices(face.begin(), face.end());
        return vertices.size() != face.size();
    };
    const auto indexOfVertex = [](const std::vector<size_t>& face, size_t vertex) {
        for (size_t i = 0; i < face.size(); ++i) {
            if (vertex == face[i])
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

    size_t mergeNum = 0;
    std::unordered_set<size_t> mergedVertices;
    detail::CleanupAdjacency adj;
    std::unordered_set<uint64_t> existingFaces;
    existingFaces.reserve(m_remeshedPolygons.size());
    for (const auto& face : m_remeshedPolygons)
        existingFaces.insert(detail::canonicalFaceHash(face));
    for (;;) {
        adj.rebuild(m_remeshedVertices.size(), m_remeshedPolygons, true);
        const auto& vertexNeighbors = adj.vertexNeighbors;
        const auto& vertexFaces = adj.vertexFaces;

        std::vector<size_t> middleVertices;
        for (size_t v = 0; v < vertexNeighbors.size(); ++v) {
            if (2 == vertexNeighbors[v].size() && 2 == vertexFaces[v].size())
                middleVertices.push_back(v);
        }

        std::unordered_map<size_t, std::vector<size_t>> replacedFaces;
        std::vector<uint8_t> removedFace(m_remeshedPolygons.size(), 0);
        size_t roundMergeNum = 0;
        for (const auto& middle : middleVertices) {
            const auto& faces = vertexFaces[middle];
            const size_t firstFaceIndex = faces[0];
            const size_t secondFaceIndex = faces[1];
            if (firstFaceIndex == secondFaceIndex)
                continue;
            const auto& firstFace = m_remeshedPolygons[firstFaceIndex];
            const auto& secondFace = m_remeshedPolygons[secondFaceIndex];
            if (4 != firstFace.size() || 4 != secondFace.size())
                continue;
            if (hasRepeatedVertex(firstFace) || hasRepeatedVertex(secondFace))
                continue;
            const size_t firstAt = indexOfVertex(firstFace, middle);
            const size_t secondAt = indexOfVertex(secondFace, middle);
            if (firstAt >= firstFace.size() || secondAt >= secondFace.size())
                continue;
            const size_t previous = firstFace[(firstAt + 3) % 4];
            const size_t next = firstFace[(firstAt + 1) % 4];
            if (previous != secondFace[(secondAt + 1) % 4]
                || next != secondFace[(secondAt + 3) % 4])
                continue;
            const size_t firstApex = firstFace[(firstAt + 2) % 4];
            const size_t secondApex = secondFace[(secondAt + 2) % 4];
            if (firstApex == secondApex)
                continue;
            bool touched = false;
            for (const auto& vertex : { middle, previous, next, firstApex, secondApex }) {
                if (adj.touched[vertex]) {
                    touched = true;
                    break;
                }
            }
            if (touched)
                continue;

            std::vector<size_t> merged { firstApex, previous, secondApex, next };
            if (hasRepeatedVertex(merged))
                continue;
            if (existingFaces.end() != existingFaces.find(detail::canonicalFaceHash(merged)))
                continue;
            if (Vector3::dotProduct(faceNormal(firstFace) + faceNormal(secondFace),
                    faceNormal(merged))
                <= 0.0)
                continue;

            existingFaces.erase(detail::canonicalFaceHash(firstFace));
            existingFaces.erase(detail::canonicalFaceHash(secondFace));
            existingFaces.insert(detail::canonicalFaceHash(merged));
            replacedFaces.insert({ firstFaceIndex, merged });
            removedFace[secondFaceIndex] = 1;
            for (const auto& mv : merged) adj.touched[mv] = 1;
            adj.touched[middle] = 1;
            mergedVertices.insert(merged.begin(), merged.end());
            ++roundMergeNum;
        }

        if (0 == roundMergeNum)
            break;

        std::vector<std::vector<size_t>> rewritten;
        rewritten.reserve(m_remeshedPolygons.size() - roundMergeNum);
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
        mergeNum += roundMergeNum;
    }

    if (0 == mergeNum)
        return;

    // Drops what the pass left unreferenced; the uv array follows the same table.
    const auto oldToNew = compactRemeshedVertices();
    std::unordered_set<size_t> compactedMergedVertices;
    for (const auto& vertex : mergedVertices) {
        const auto& findNew = oldToNew.find(vertex);
        if (oldToNew.end() != findNew)
            compactedMergedVertices.insert(findNew->second);
    }

    Log::write(Log::Debug, "Merge double shared edge quads:" + std::to_string(mergeNum));
    rebuildHalfEdges();

    smoothAroundVertices(compactedMergedVertices, 3, 5);
}

void QuadExtractor::mergeThreeAndFiveValenceTriangles()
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

    size_t mergeNum = 0;
    std::unordered_set<size_t> mergedVertices;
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

        const auto countTriangles = [&](const std::vector<size_t>& fan, size_t* triangleNum) {
            *triangleNum = 0;
            for (const auto& faceIndex : fan) {
                const auto& face = m_remeshedPolygons[faceIndex];
                if (hasRepeatedVertex(face))
                    return false;
                if (3 == face.size())
                    ++(*triangleNum);
                else if (4 != face.size())
                    return false;
            }
            return true;
        };

        std::unordered_set<uint64_t> existingFaces;
        existingFaces.reserve(m_remeshedPolygons.size());
        for (const auto& face : m_remeshedPolygons)
            existingFaces.insert(detail::canonicalFaceHash(face));

        std::unordered_set<size_t> touchedVertices;
        std::unordered_map<size_t, std::vector<size_t>> replacedFaces;
        std::unordered_set<size_t> removedFaces;
        size_t roundMergeNum = 0;
        for (const auto& it : edgeFaces) {
            if (2 != it.second.size())
                continue;

            size_t three = it.first.first;
            size_t five = it.first.second;
            if (3 != vertexNeighbors[three].size())
                std::swap(three, five);
            if (3 != vertexNeighbors[three].size()
                || 5 != vertexNeighbors[five].size())
                continue;
            if (borderVertices.end() != borderVertices.find(three)
                || borderVertices.end() != borderVertices.find(five))
                continue;

            std::vector<size_t> threeFan;
            std::vector<size_t> fiveFan;
            if (!fanAround(three, &threeFan) || 3 != threeFan.size())
                continue;
            if (!fanAround(five, &fiveFan) || 5 != fiveFan.size())
                continue;
            size_t threeTriangleNum = 0;
            size_t fiveTriangleNum = 0;
            if (!countTriangles(threeFan, &threeTriangleNum)
                || !countTriangles(fiveFan, &fiveTriangleNum))
                continue;
            if (1 != threeTriangleNum || 1 != fiveTriangleNum)
                continue;

            const std::unordered_set<size_t> sharedFaces(it.second.begin(), it.second.end());
            size_t sharedAt = fiveFan.size();
            for (size_t i = 0; i < fiveFan.size(); ++i) {
                if (sharedFaces.end() != sharedFaces.find(fiveFan[i])
                    && sharedFaces.end() != sharedFaces.find(fiveFan[(i + 1) % fiveFan.size()])) {
                    sharedAt = i;
                    break;
                }
            }
            if (sharedAt >= fiveFan.size())
                continue;
            const size_t triangleFace = fiveFan[(sharedAt + 3) % fiveFan.size()];
            if (3 != m_remeshedPolygons[triangleFace].size())
                continue;

            int bestScore = 0;
            std::vector<std::vector<size_t>> bestQuads;
            std::vector<size_t> bestRun;
            std::vector<size_t> bestOctagon;
            Vector3 bestPosition;
            for (size_t direction = 0; direction < 2; ++direction) {
                const size_t middleFace = fiveFan[(sharedAt + (0 == direction ? 2 : 4)) % fiveFan.size()];
                if (4 != m_remeshedPolygons[middleFace].size())
                    continue;
                std::vector<size_t> run(threeFan);
                run.push_back(middleFace);
                run.push_back(triangleFace);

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
                if (!simpleBoundary || 8 != boundaryNext.size() || 5 != buriedEdges.size())
                    continue;
                bool buriedAtDefect = true;
                std::unordered_map<size_t, size_t> buriedCounts;
                for (const auto& buried : buriedEdges) {
                    if (three != buried.first && three != buried.second
                        && five != buried.first && five != buried.second) {
                        buriedAtDefect = false;
                        break;
                    }
                    ++buriedCounts[buried.first];
                    ++buriedCounts[buried.second];
                }
                if (!buriedAtDefect || 3 != buriedCounts[three])
                    continue;

                std::vector<size_t> octagon;
                octagon.reserve(8);
                size_t walk = five;
                for (size_t i = 0; i < 8; ++i) {
                    octagon.push_back(walk);
                    const auto& findNext = boundaryNext.find(walk);
                    if (boundaryNext.end() == findNext)
                        break;
                    walk = findNext->second;
                }
                if (8 != octagon.size() || walk != five || hasRepeatedVertex(octagon))
                    continue;
                bool touched = false;
                for (const auto& corner : octagon) {
                    if (touchedVertices.end() != touchedVertices.find(corner)) {
                        touched = true;
                        break;
                    }
                }
                if (touched || touchedVertices.end() != touchedVertices.find(three))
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
                int oldScore = valenceScore(vertexNeighbors[three].size());
                for (const auto& corner : octagon)
                    oldScore += valenceScore(vertexNeighbors[corner].size());
                if (newScore > oldScore)
                    continue;
                if (!bestQuads.empty() && newScore >= bestScore)
                    continue;

                addedVertex = m_remeshedVertices.size();
                addedPosition = Vector3();
                for (size_t i = 0; i < 8; i += 2)
                    addedPosition += m_remeshedVertices[octagon[i]];
                addedPosition /= 4.0;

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
                    if (Vector3::dotProduct(oldNormal, faceNormal(quad)) <= 0.0
                        || existingFaces.end() != existingFaces.find(detail::canonicalFaceHash(quad))) {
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

            addedVertex = m_remeshedVertices.size();
            m_remeshedVertices.push_back(bestPosition);
            pushRemeshedVertexUv((remeshedVertexUv(bestOctagon[0]) + remeshedVertexUv(bestOctagon[2])
                                     + remeshedVertexUv(bestOctagon[4]) + remeshedVertexUv(bestOctagon[6]))
                * 0.25);
            for (const auto& quad : bestQuads)
                existingFaces.insert(detail::canonicalFaceHash(quad));
            for (size_t i = 0; i < bestRun.size(); ++i) {
                if (i < bestQuads.size())
                    replacedFaces.insert({ bestRun[i], bestQuads[i] });
                else
                    removedFaces.insert(bestRun[i]);
            }
            touchedVertices.insert(bestOctagon.begin(), bestOctagon.end());
            touchedVertices.insert(three);
            mergedVertices.insert(bestOctagon.begin(), bestOctagon.end());
            mergedVertices.insert(addedVertex);
            addedVertex = noVertex;
            ++roundMergeNum;
        }

        if (0 == roundMergeNum)
            break;

        std::vector<std::vector<size_t>> rewritten;
        rewritten.reserve(m_remeshedPolygons.size() - removedFaces.size());
        for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
            if (removedFaces.end() != removedFaces.find(faceIndex))
                continue;
            const auto& findReplaced = replacedFaces.find(faceIndex);
            if (replacedFaces.end() != findReplaced) {
                rewritten.push_back(findReplaced->second);
                continue;
            }
            rewritten.push_back(m_remeshedPolygons[faceIndex]);
        }
        m_remeshedPolygons = std::move(rewritten);
        mergeNum += roundMergeNum;
    }

    if (0 == mergeNum)
        return;

    // Drops what the pass left unreferenced; the uv array follows the same table.
    const auto oldToNew = compactRemeshedVertices();
    std::unordered_set<size_t> compactedMergedVertices;
    for (const auto& vertex : mergedVertices) {
        const auto& findNew = oldToNew.find(vertex);
        if (oldToNew.end() != findNew)
            compactedMergedVertices.insert(findNew->second);
    }

    Log::write(Log::Debug, "Merge three and five valence triangles:" + std::to_string(mergeNum));
    rebuildHalfEdges();

    smoothAroundVertices(compactedMergedVertices, 3, 5);
}

void QuadExtractor::mergeSharedFiveEdgeFaces(const ProgressHandler* progressHandler)
{
    if (m_remeshedVertices.empty() || m_remeshedPolygons.empty())
        return;

    // Every merge consumes a pair of pentagons, so half the pentagon count is a
    // real ceiling on how many rounds can succeed and makes an honest
    // denominator for the fraction reported below.
    size_t pentagonCount = 0;
    for (const auto& face : m_remeshedPolygons) {
        if (5 == face.size())
            ++pentagonCount;
    }
    const size_t mergeCeiling = std::max<size_t>(1, pentagonCount / 2);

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
    const auto positionOf = [&](size_t vertex, size_t movedVertex, const Vector3& movedPosition) {
        return vertex == movedVertex ? movedPosition : m_remeshedVertices[vertex];
    };
    const auto faceNormal = [&](const std::vector<size_t>& face, size_t movedVertex,
                                const Vector3& movedPosition) {
        Vector3 normal;
        const auto origin = positionOf(face[0], movedVertex, movedPosition);
        for (size_t i = 1; i + 1 < face.size(); ++i) {
            normal += Vector3::crossProduct(
                positionOf(face[i], movedVertex, movedPosition) - origin,
                positionOf(face[i + 1], movedVertex, movedPosition) - origin);
        }
        return normal;
    };

    // The merged point inherits the neighbors of both ends of the collapsed edge.
    // The pair of pentagons is worth trading for a six valence point, past that
    // the singularity left behind is a worse defect than the faces it replaces
    const size_t maxMergedValence = 6;

    std::unordered_set<Edge, detail::CleanupEdgeHash> rejectedEdges;
    std::unordered_set<size_t> mergedVertices;
    size_t mergeCount = 0;

    // The adjacency and the duplicate face index are built once and patched for
    // the faces a merge rewrites; rebuilding them for the whole polygon set once
    // per merge was the bulk of this pass.
    std::unordered_map<Edge, std::vector<size_t>, detail::CleanupEdgeHash> edgeFaces;
    edgeFaces.reserve(m_remeshedPolygons.size() * 2);
    std::vector<std::vector<size_t>> vertexFaces;
    std::vector<std::vector<size_t>> vertexNeighborScratch;
    std::unordered_map<uint64_t, size_t> faceHashCounts;
    const auto growVertexArrays = [&](size_t vertexCount) {
        if (vertexNeighborScratch.size() >= vertexCount)
            return;
        vertexNeighborScratch.resize(vertexCount);
    };
    const auto insertFace = [&](size_t faceIndex) {
        const auto& face = m_remeshedPolygons[faceIndex];
        for (size_t i = 0; i < face.size(); ++i)
            edgeFaces[edgeOf(face[i], face[(i + 1) % face.size()])].push_back(faceIndex);
        for (const size_t vertex : face) {
            if (vertexFaces.size() <= vertex)
                vertexFaces.resize(vertex + 1);
            vertexFaces[vertex].push_back(faceIndex);
            growVertexArrays(vertex + 1);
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
        }
        const auto hashIt = faceHashCounts.find(detail::canonicalFaceHash(face));
        if (faceHashCounts.end() != hashIt && 0 == --hashIt->second)
            faceHashCounts.erase(hashIt);
    };
    const auto refreshVertex = [&](size_t vertex) {
        if (vertex >= vertexFaces.size())
            return;
        growVertexArrays(vertex + 1);
        auto& neighbors = vertexNeighborScratch[vertex];
        neighbors.clear();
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
        if (nullptr != progressHandler && *progressHandler) {
            (*progressHandler)(std::min(0.99f, (float)mergeCount / mergeCeiling),
                "Merging shared five edge faces");
        }

        // How many distinct neighbors the merged point would have, without
        // building the union set: the two endpoint sets overlap, and the endpoints
        // themselves do not count.
        const auto mergedValence = [&](const Edge& edge) {
            const auto& first = vertexNeighborScratch[edge.first];
            const auto& second = vertexNeighborScratch[edge.second];
            const auto& smaller = first.size() <= second.size() ? first : second;
            const auto& larger = first.size() <= second.size() ? second : first;
            size_t shared = 0;
            for (const size_t neighbor : smaller)
                if (larger.end() != std::find(larger.begin(), larger.end(), neighbor))
                    ++shared;
            size_t total = first.size() + second.size() - shared;
            if (first.end() != std::find(first.begin(), first.end(), edge.second))
                --total;
            if (second.end() != std::find(second.begin(), second.end(), edge.first))
                --total;
            return total;
        };

        Edge sharedEdge { 0, 0 };
        bool foundShared = false;
        for (const auto& it : edgeFaces) {
            if (2 != it.second.size())
                continue;
            if (rejectedEdges.end() != rejectedEdges.find(it.first))
                continue;
            bool bothFiveEdges = true;
            for (const auto& faceIndex : it.second) {
                const auto& face = m_remeshedPolygons[faceIndex];
                if (5 != face.size() || faceHasRepeatedVertex(face)) {
                    bothFiveEdges = false;
                    break;
                }
            }
            if (!bothFiveEdges)
                continue;
            if (mergedValence(it.first) > maxMergedValence)
                continue;
            sharedEdge = it.first;
            foundShared = true;
            break;
        }
        if (!foundShared)
            break;

        const size_t keep = sharedEdge.first;
        const size_t remove = sharedEdge.second;
        const size_t unmovedVertex = m_remeshedVertices.size();
        const Vector3 keepPosition = (m_remeshedVertices[keep]
                                         + m_remeshedVertices[remove])
            * 0.5;

        // Only the faces around the two ends of the shared edge change.
        changedFaces.clear();
        if (keep < vertexFaces.size())
            changedFaces.insert(changedFaces.end(), vertexFaces[keep].begin(), vertexFaces[keep].end());
        if (remove < vertexFaces.size())
            changedFaces.insert(changedFaces.end(), vertexFaces[remove].begin(), vertexFaces[remove].end());
        std::sort(changedFaces.begin(), changedFaces.end());
        changedFaces.erase(std::unique(changedFaces.begin(), changedFaces.end()), changedFaces.end());

        replacements.clear();
        replacements.reserve(changedFaces.size());
        bool valid = true;
        for (const size_t faceIndex : changedFaces) {
            const auto& face = m_remeshedPolygons[faceIndex];
            std::vector<size_t> candidate;
            candidate.reserve(face.size());
            for (const auto vertex : face) {
                const size_t rewrittenVertex = vertex == remove ? keep : vertex;
                if (candidate.empty() || candidate.back() != rewrittenVertex)
                    candidate.push_back(rewrittenVertex);
            }
            if (candidate.size() > 1 && candidate.front() == candidate.back())
                candidate.pop_back();
            // The two five edge faces become quads, no other face is allowed to
            // degrade, otherwise the merge is trading one defect for another
            if (candidate.size() < 3
                || (face.size() >= 4 && candidate.size() < 4)) {
                valid = false;
                break;
            }
            if (faceHasRepeatedVertex(candidate)) {
                valid = false;
                break;
            }
            const auto oldNormal = faceNormal(face, unmovedVertex, Vector3());
            const auto newNormal = faceNormal(candidate, keep, keepPosition);
            if (Vector3::dotProduct(oldNormal, newNormal) <= 0.0) {
                valid = false;
                break;
            }
            replacements.push_back(std::move(candidate));
        }

        // The duplicate index covers every face, so the rewritten ones step out
        // of it while the candidates are tested against the rest.
        std::vector<uint64_t> insertedHashes;
        if (valid) {
            for (const size_t faceIndex : changedFaces) {
                const auto hashIt = faceHashCounts.find(detail::canonicalFaceHash(m_remeshedPolygons[faceIndex]));
                if (faceHashCounts.end() != hashIt && 0 == --hashIt->second)
                    faceHashCounts.erase(hashIt);
            }
            for (const auto& replacement : replacements) {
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
            std::unordered_map<Edge, size_t, detail::CleanupEdgeHash> keepEdgeCounts;
            for (const auto& replacement : replacements) {
                for (size_t i = 0; i < replacement.size(); ++i) {
                    const Edge edge = edgeOf(replacement[i], replacement[(i + 1) % replacement.size()]);
                    if (keep != edge.first && keep != edge.second)
                        continue;
                    if (++keepEdgeCounts[edge] > 2) {
                        valid = false;
                        break;
                    }
                }
                if (!valid)
                    break;
            }
        }
        if (!valid) {
            for (const uint64_t hash : insertedHashes) {
                const auto hashIt = faceHashCounts.find(hash);
                if (faceHashCounts.end() != hashIt && 0 == --hashIt->second)
                    faceHashCounts.erase(hashIt);
            }
            for (const size_t faceIndex : changedFaces)
                ++faceHashCounts[detail::canonicalFaceHash(m_remeshedPolygons[faceIndex])];
            rejectedEdges.insert(sharedEdge);
            continue;
        }

        m_remeshedVertices[keep] = keepPosition;
        // The kept vertex takes the midpoint of the collapsed edge, uv included
        setRemeshedVertexUv(keep, (remeshedVertexUv(keep) + remeshedVertexUv(remove)) * 0.5);
        for (size_t i = 0; i < changedFaces.size(); ++i) {
            const size_t faceIndex = changedFaces[i];
            eraseFace(faceIndex);
            m_remeshedPolygons[faceIndex] = std::move(replacements[i]);
            insertFace(faceIndex);
        }
        std::vector<size_t> refreshedVertices;
        refreshedVertices.reserve(32);
        refreshedVertices.push_back(keep);
        refreshedVertices.push_back(remove);
        for (const size_t faceIndex : changedFaces)
            for (const size_t vertex : m_remeshedPolygons[faceIndex])
                refreshedVertices.push_back(vertex);
        std::sort(refreshedVertices.begin(), refreshedVertices.end());
        refreshedVertices.erase(std::unique(refreshedVertices.begin(), refreshedVertices.end()),
            refreshedVertices.end());
        for (const size_t vertex : refreshedVertices)
            refreshVertex(vertex);
        mergedVertices.insert(keep);
        ++mergeCount;
    }

    if (0 == mergeCount)
        return;

    // Drops what the pass left unreferenced; the uv array follows the same table.
    const auto oldToNew = compactRemeshedVerticesIndexed();
    std::unordered_set<size_t> compactedMergedVertices;
    for (const auto& vertex : mergedVertices) {
        if (vertex >= oldToNew.size())
            continue;
        const size_t newVertex = oldToNew[vertex];
        if (std::numeric_limits<size_t>::max() != newVertex)
            compactedMergedVertices.insert(newVertex);
    }

    Log::write(Log::Debug, "Merge shared five edge faces:" + std::to_string(mergeCount));
    rebuildHalfEdges();

    // The two pentagons closed up around the merged point, pull the patch back
    // onto the source mesh
    smoothAroundVertices(compactedMergedVertices, 3, 5);
}

}
