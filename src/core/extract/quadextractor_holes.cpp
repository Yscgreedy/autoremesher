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

// Boundary handling: the loop search, the greedy quad cap, the graded ear
// clipping fallback and the projected two-ring cap for loops too long for
// either.  All of it works on the extracted polygons and on the source surface
// the extractor was built over.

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

bool QuadExtractor::testPointInTriangle(const std::vector<Vector3>& points,
    const std::vector<size_t>& triangle,
    const std::vector<size_t>& testPoints)
{
    Vector3 triangleNormal = Vector3::normal(points[triangle[0]],
        points[triangle[1]], points[triangle[2]]);
    std::vector<Vector3> pointsIn3d;
    for (const auto& it : triangle)
        pointsIn3d.push_back(points[it]);
    for (const auto& it : testPoints)
        pointsIn3d.push_back(points[it]);
    std::vector<Vector2> pointsIn2d;
    Vector3 origin = (points[triangle[0]] + points[triangle[1]] + points[triangle[2]]) / 3;
    Vector3 axis = (points[triangle[0]] - origin).normalized();
    Vector3::project(pointsIn3d, &pointsIn2d, triangleNormal, axis, origin);
    const Vector2& a = pointsIn2d[0];
    const Vector2& b = pointsIn2d[1];
    const Vector2& c = pointsIn2d[2];
    for (size_t i = 3; i < pointsIn2d.size(); ++i) {
        if (Vector2::isInTriangle(a, b, c, pointsIn2d[i]))
            return true;
    }
    return false;
}

void QuadExtractor::rebuildHalfEdges()
{
    m_halfEdges.clear();
    for (const auto& it : m_remeshedPolygons) {
        for (size_t i = 0; i < it.size(); ++i) {
            size_t j = (i + 1) % it.size();
            m_halfEdges.insert({ it[i], it[j] });
        }
    }
}

void QuadExtractor::fixHoles()
{
    // searchBoundaries walks the half edges in sorted order so that loop
    // discovery stays deterministic, so it gets its own ordered copy.
    std::set<std::pair<size_t, size_t>> orderedHalfEdges(m_halfEdges.begin(), m_halfEdges.end());
    std::vector<std::vector<size_t>> loops;
    size_t gradedFaces = 0;
    m_extractionStats.holesIgnored = 0; // this pass sees the holes still open
    searchBoundaries(orderedHalfEdges, &loops);
    // The thresholds count target edges, not output edges: a hole is "long" when
    // its perimeter is, so a mesh whose edges came out shorter than planned has to
    // allow proportionally more of them before the same hole counts as long.  With
    // no target stated the scale is exactly 1.0 and these stay the historical 8/65.
    const double edgeScale = holeEdgeScale();
    const double smallEdges = m_holeSmallEdges * edgeScale;
    const double largeEdges = m_holeLargeEdges * edgeScale;
    for (auto& loop : loops) {
        // A closed input cannot have a legitimate hole.  Every loop here is then
        // what the cover left uncovered - at a 6k budget that is 8 loops of 82
        // edges each, all above the 65 edge threshold, so all of them used to be
        // ignored and the caller got 658 boundary edges and two shells back.
        // Sealing them costs about half their perimeter in faces, which also moves
        // the quad count towards the budget instead of away from it.
        if (m_sealClosedInputHoles && (double)loop.size() > smallEdges) {
            Log::write(Log::Debug, "Sealing hole of closed input at length:" + std::to_string(loop.size()));
            const size_t added = fillHoleGraded(loop, largeEdges, true);
            gradedFaces += added;
            recordFilledHole(added);
            ++m_extractionStats.holesSealedClosedInput;
            continue;
        }
        if (m_gradedHoleFilling && (double)loop.size() > smallEdges
            && ((double)loop.size() <= largeEdges || m_projectedHoleCaps)) {
            // The greedy quad pass gives up as soon as its best corner score is
            // non-positive, which is exactly what the large holes hit.  Seal them
            // by ear clipping instead; the triangle cleanup passes that run
            // afterwards pair the triangles into quads where they can.
            Log::write(Log::Debug, "Fixing hole (graded) at length:" + std::to_string(loop.size()));
            const size_t added = fillHoleGraded(loop, largeEdges);
            gradedFaces += added;
            recordFilledHole(added);
            continue;
        }
        if ((double)loop.size() > largeEdges) {
            Log::write(Log::Debug, "Ignore long hole at length:" + std::to_string(loop.size()));
            ++m_extractionStats.holesIgnored;
            continue;
        }
        Log::write(Log::Debug, "Fixing hole at length:" + std::to_string(loop.size()));
        if (loop.size() <= 4) {
            std::vector<size_t> loopKey(loop.begin(), loop.end());
            std::sort(loopKey.begin(), loopKey.end());
            bool duplicateExistingFace = false;
            for (const auto& existing : m_remeshedPolygons) {
                if (existing.size() != loopKey.size())
                    continue;
                std::vector<size_t> existingKey(existing.begin(), existing.end());
                std::sort(existingKey.begin(), existingKey.end());
                if (existingKey == loopKey) {
                    duplicateExistingFace = true;
                    break;
                }
            }
            if (duplicateExistingFace) {
                ++m_extractionStats.holesIgnored;
                continue;
            }
        }
        // fixHoleWithQuads() consumes the loop it is given, so the fallback below
        // needs its own copy to offer the cap a loop it has not been trimmed down.
        const std::vector<size_t> loopBeforeGreedy(loop);
        const size_t facesBeforeHole = m_remeshedPolygons.size();
        fixHoleWithQuads(loop, true);
        if (loop.size() >= 4)
            fixHoleWithQuads(loop, false);
        const size_t greedyAdded = m_remeshedPolygons.size() - facesBeforeHole;
        if (0 == greedyAdded && m_sealClosedInputHoles && loopBeforeGreedy.size() > 2) {
            // The greedy cap gives up when its best corner scores non-positive or
            // when the quad it wants would land on an existing face, and it says so
            // by adding nothing.  On a closed input that hole is still an artifact,
            // so it gets the same cap the long ones get; without this the mesh kept
            // 19 open edges in a loop the report counted as neither filled nor
            // ignored (holesIgnored 0, boundary 19).
            const size_t added = fillHoleGraded(loopBeforeGreedy, largeEdges, true);
            gradedFaces += added;
            recordFilledHole(added);
            ++m_extractionStats.holesSealedClosedInput;
            continue;
        }
        recordFilledHole(greedyAdded);
    }
    if (m_gradedHoleFilling && gradedFaces > 0) {
        Log::write(Log::Debug, "Graded hole filling added " + std::to_string(gradedFaces) + " face(s)");
        rebuildHalfEdges();
    }
}

size_t QuadExtractor::fillHoleGraded(const std::vector<size_t>& hole, double largeHoleEdges,
    bool allowProjectedRing)
{
    if (hole.size() < 3)
        return 0;
    // The boundary walk lists the loop opposite to the face winding, so emit the
    // polygon reversed; that is the same convention the greedy pass uses.
    std::vector<size_t> polygon(hole.rbegin(), hole.rend());
    const size_t count = polygon.size();

    // Two cap strategies, both manifold by construction and both avoiding the
    // self-overlap ear clipping suffers on a non-planar loop:
    //  - medium loops: one centroid vertex, fan triangles paired into quads;
    //  - large loops (when projected caps are enabled): an extra projected ring
    //    halfway to the centroid, so the cap can follow a curved hole instead of
    //    cutting straight across it.
    std::vector<std::vector<size_t>> newFaces;
    const auto addFace = [&](std::vector<size_t> face) {
        std::vector<size_t> sorted(face);
        std::sort(sorted.begin(), sorted.end());
        if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end())
            return;
        newFaces.push_back(std::move(face));
    };
    Vector3 center(0, 0, 0);
    Vector2 centerUv;
    for (const size_t vertex : polygon) {
        center += m_remeshedVertices[vertex];
        centerUv = centerUv + remeshedVertexUv(vertex);
    }
    center = center / (double)count;
    centerUv = centerUv * (1.0 / (double)count);

    double perimeter = 0.0;
    for (size_t i = 0; i < count; ++i)
        perimeter += (m_remeshedVertices[polygon[i]] - m_remeshedVertices[polygon[(i + 1) % count]]).length();
    const double averageEdge = perimeter / (double)count;

    const bool useProjectedRing = (m_projectedHoleCaps || allowProjectedRing)
        && (double)count > largeHoleEdges;
    const size_t firstNewVertex = m_remeshedVertices.size();
    if (useProjectedRing) {
        // Snap the apex and the mid ring onto the source surface: the input is
        // complete where the output has the hole, so the nearest point is the
        // surface the cap is supposed to recreate.
        Vector3 projectedCenter;
        if (projectPointToSource(center, averageEdge * 2.0, &projectedCenter))
            center = projectedCenter;
        const size_t centerIndex = m_remeshedVertices.size();
        m_remeshedVertices.push_back(center);
        // The cap centre is the average of the ring, so its uv is too.
        pushRemeshedVertexUv(centerUv);
        std::vector<size_t> ring(count);
        for (size_t i = 0; i < count; ++i) {
            Vector3 midpoint = (m_remeshedVertices[polygon[i]] + center) * 0.5;
            Vector3 projectedMidpoint;
            if (projectPointToSource(midpoint, averageEdge * 2.0, &projectedMidpoint))
                midpoint = projectedMidpoint;
            ring[i] = m_remeshedVertices.size();
            m_remeshedVertices.push_back(midpoint);
            pushRemeshedVertexUv((remeshedVertexUv(polygon[i]) + centerUv) * 0.5);
        }
        for (size_t i = 0; i < count; ++i)
            addFace({ polygon[i], polygon[(i + 1) % count],
                ring[(i + 1) % count], ring[i] });
        if (0 == count % 2) {
            for (size_t k = 0; k < count / 2; ++k)
                addFace({ ring[2 * k], ring[(2 * k + 1) % count],
                    ring[(2 * k + 2) % count], centerIndex });
        } else {
            for (size_t k = 0; k < (count - 1) / 2; ++k)
                addFace({ ring[2 * k], ring[2 * k + 1], ring[2 * k + 2], centerIndex });
            addFace({ ring[count - 1], ring[0], centerIndex });
        }
    } else {
        const size_t centerIndex = m_remeshedVertices.size();
        m_remeshedVertices.push_back(center);
        // The cap centre is the average of the ring, so its uv is too.
        pushRemeshedVertexUv(centerUv);
        if (0 == count % 2) {
            for (size_t k = 0; k < count / 2; ++k)
                addFace({ polygon[2 * k], polygon[(2 * k + 1) % count],
                    polygon[(2 * k + 2) % count], centerIndex });
        } else {
            for (size_t k = 0; k < (count - 1) / 2; ++k)
                addFace({ polygon[2 * k], polygon[2 * k + 1], polygon[2 * k + 2], centerIndex });
            addFace({ polygon[count - 1], polygon[0], centerIndex });
        }
    }
    if (newFaces.empty()) {
        m_remeshedVertices.resize(firstNewVertex);
        truncateRemeshedVertexUvs(firstNewVertex);
        return 0;
    }
    for (auto& face : newFaces)
        m_remeshedPolygons.push_back(std::move(face));
    return newFaces.size();
}

void QuadExtractor::fixHoleWithQuads(std::vector<size_t>& hole, bool checkScore)
{
    auto recordHalfEdgesOfLastPolygon = [&]() {
        const auto& it = m_remeshedPolygons[m_remeshedPolygons.size() - 1];
        for (size_t i = 0; i < it.size(); ++i) {
            size_t j = (i + 1) % it.size();
            m_halfEdges.insert({ it[i], it[j] });
        }
    };

    for (;;) {
        if (hole.size() <= 2) {
            Log::write(Log::Debug, "fixHoleWithQuads cancel on edge length:" + std::to_string(hole.size()));
            return;
        }

        if (3 == hole.size()) {
            const std::pair<size_t, size_t> e0 { hole[2], hole[1] };
            const std::pair<size_t, size_t> e1 { hole[1], hole[0] };
            const std::pair<size_t, size_t> e2 { hole[0], hole[2] };
            if (m_halfEdges.end() == m_halfEdges.find(e0)
                && m_halfEdges.end() == m_halfEdges.find(e1)
                && m_halfEdges.end() == m_halfEdges.find(e2)) {
                m_remeshedPolygons.push_back({ (size_t)hole[2], (size_t)hole[1], (size_t)hole[0] });
                recordHalfEdgesOfLastPolygon();
            }
            hole.clear();
            return;
        }

        if (4 == hole.size()) {
            const std::pair<size_t, size_t> e0 { hole[3], hole[2] };
            const std::pair<size_t, size_t> e1 { hole[2], hole[1] };
            const std::pair<size_t, size_t> e2 { hole[1], hole[0] };
            const std::pair<size_t, size_t> e3 { hole[0], hole[3] };
            if (m_halfEdges.end() == m_halfEdges.find(e0)
                && m_halfEdges.end() == m_halfEdges.find(e1)
                && m_halfEdges.end() == m_halfEdges.find(e2)
                && m_halfEdges.end() == m_halfEdges.find(e3)) {
                m_remeshedPolygons.push_back({ (size_t)hole[3], (size_t)hole[2], (size_t)hole[1], (size_t)hole[0] });
                recordHalfEdgesOfLastPolygon();
            }
            hole.clear();
            return;
        }

        std::vector<std::pair<int, double>> edgeScores;
        edgeScores.reserve(hole.size());
        for (int i = 0; i < hole.size(); ++i) {
            int h = (i + hole.size() - 1) % hole.size();
            int j = (i + 1) % hole.size();
            int k = (j + 1) % hole.size();
            auto left = (m_remeshedVertices[hole[h]] - m_remeshedVertices[hole[i]]).normalized();
            auto right = (m_remeshedVertices[hole[k]] - m_remeshedVertices[hole[j]]).normalized();
            edgeScores.push_back({ i, Vector3::dotProduct(left, right) });
        }
        std::sort(edgeScores.begin(), edgeScores.end(), [](const std::pair<int, double>& first, const std::pair<int, double>& second) {
            return first.second < second.second;
        });
        bool holeChanged = false;
        for (int edgeIndex = edgeScores.size() - 1; edgeIndex >= 0; --edgeIndex) {
            const auto& score = edgeScores[edgeIndex];
            if (checkScore) {
                if (score.second <= 0) {
                    Log::write(Log::Debug, "fixHoleWithQuads failed, highest score(dot):" + std::to_string(score.second));
                    return;
                }
            }
            int i = score.first;
            int h = (i + hole.size() - 1) % hole.size();
            int j = (i + 1) % hole.size();
            int k = (j + 1) % hole.size();
            std::vector<size_t> candidate = { (size_t)hole[k], (size_t)hole[j], (size_t)hole[i], (size_t)hole[h] };
            if (m_halfEdges.end() != m_halfEdges.find({ candidate[0], candidate[1] }) || m_halfEdges.end() != m_halfEdges.find({ candidate[1], candidate[2] }) || m_halfEdges.end() != m_halfEdges.find({ candidate[2], candidate[3] }) || m_halfEdges.end() != m_halfEdges.find({ candidate[3], candidate[0] })) {
                Log::write(Log::Debug, "fixHoleWithQuads ignore score:" + std::to_string(score.second) + " because conflicts with existed quads");
                continue;
            }
            std::vector<size_t> remainPoints;
            for (int w = 0; w < hole.size(); ++w) {
                if (w == i || w == j || w == h || w == k)
                    continue;
                remainPoints.push_back(hole[w]);
            }
            if (testPointInTriangle(m_remeshedVertices, { candidate[0], candidate[1], candidate[2] }, remainPoints) || testPointInTriangle(m_remeshedVertices, { candidate[2], candidate[3], candidate[0] }, remainPoints)) {
                Log::write(Log::Debug, "fixHoleWithQuads ignore score:" + std::to_string(score.second) + " because other point in the same loop fall into quad plane");
                continue;
            }
            m_remeshedPolygons.push_back(candidate);
            recordHalfEdgesOfLastPolygon();

            std::vector<size_t> newHole;
            for (int w = 0; w < hole.size(); ++w) {
                if (w == i || w == j)
                    continue;
                newHole.push_back(hole[w]);
            }
            hole = newHole;
            holeChanged = true;
            break;
        }
        if (!holeChanged)
            break;
    }
}

void QuadExtractor::searchBoundaries(const std::set<std::pair<size_t, size_t>>& halfEdges,
    std::vector<std::vector<size_t>>* loops)
{
    Log::write(Log::Debug, "Searching boundaries...");

    std::unordered_map<size_t, std::unordered_set<size_t>> nextMap;
    for (const auto& it : halfEdges) {
        if (halfEdges.end() != halfEdges.find({ it.second, it.first }))
            continue;
        nextMap[it.first].insert(it.second);
    }

    // A vertex with more than one outgoing boundary edge is a pinch: two loops
    // touching at one point, which is what the cleanup passes leave when a
    // duplicated cross point makes a vertex carry four open edges.  Such a loop is
    // skipped rather than capped - measured on the shoe, capping it added faces
    // onto edges that already had two, i.e. it traded 19 open edges for 5
    // non-manifold ones.  The residual is reported instead of hidden: the file
    // keeps its open edges and the report says how many.
    while (!nextMap.empty()) {
        auto it = nextMap.begin();
        std::vector<size_t> loop;
        size_t startVertex = it->first;
        bool validate = false;
        Log::write(Log::Debug, "Searching loop from:" + std::to_string(startVertex));
        while (it != nextMap.end()) {
            if (startVertex == it->first && loop.size() >= 3) {
                Log::write(Log::Debug, "Found valid loop, size:" + std::to_string(loop.size()));
                validate = true;
                break;
            }
            Log::write(Log::Debug, "Loop add vertex:" + std::to_string(it->first));
            loop.push_back(it->first);
            if (it->second.size() != 1) {
                Log::write(Log::Debug, "Break loop, because of next size:" + std::to_string(it->second.size()));
                break;
            }
            it = nextMap.find(*it->second.begin());
        }
        for (const auto& v : loop)
            nextMap.erase(v);
        if (validate)
            loops->push_back(loop);
    }

    Log::write(Log::Debug, "Searching boundaries done");
}

}
