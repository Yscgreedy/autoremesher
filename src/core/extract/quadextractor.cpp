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

// Entry point of the extractor, plus the graph passes that turn the cover's
// cross points and connections into polygons: edge extraction, short edge and
// triangle collapses, single endpoint removal and the polygon build itself.
//
// The class is one, the passes are many: the rest of the QuadExtractor member
// definitions live in the sibling translation units listed below, split by the
// family of pass they belong to.
//   quadextractor_connections.cpp  isoline tracing and singular line holding
//   quadextractor_holes.cpp        boundary loops and hole capping
//   quadextractor_optimize.cpp     local topology energy climb, patch requad
//   quadextractor_patterns.cpp     valence raising (face splitting)
//   quadextractor_merges.cpp       face merging
//   quadextractor_collapses.cpp    valence lowering (collapses, triangle cleanup)
//   quadextractor_finalize.cpp     weld, manifold repair, validate, aspect clamp
//   quadextractor_surface.cpp      source surface projection and smoothing

#include <core/extract/quadextractor.h>
#include <core/extract/quadextractor_internal.h>
#include <AutoRemesher/PositionKey>
#include <core/extract/qexextractor.h>
#include <core/base/logging.h>
#include <cstdlib>
#include <chrono>
#include <functional>
#include <cstdio>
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

bool QuadExtractor::extract()
{
    // The fractions are the measured share of extraction each step costs.  The
    // topology cleanup passes at the end are over half of it, so they report
    // individually instead of as one long silent block.
    const auto report = [this](float fraction, const char* name) {
        if (m_progressHandler)
            m_progressHandler(fraction, name);
    };
    // Which cleanup pass actually costs the time is not obvious from the outside:
    // they all look like "walk the faces and reconnect a few".  With
    // AR_TRACE_TOPO=1 each pass prints its own wall clock, so the optimisation
    // effort goes where the seconds are instead of where the code is longest.
    const bool traceTopologyCost = nullptr != getenv("AR_TRACE_TOPO");
    const auto timedPass = [traceTopologyCost](const char* name, const std::function<void()>& pass) {
        if (!traceTopologyCost) {
            pass();
            return;
        }
        const auto start = std::chrono::high_resolution_clock::now();
        pass();
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::high_resolution_clock::now() - start)
                                 .count();
        Log::write(Log::Normal, "[topo] " + std::string(name) + ": " + std::to_string(elapsed / 1000.0) + " ms");
    };

    // The weld step is scale sensitive; honour the caller's step before any
    // cross point is created.  Zero restores the historical fixed 1e-5 even when
    // a previous extraction on this thread set a relative step.
    PositionKey::setTolerance(m_positionTolerance > 0.0 ? m_positionTolerance : 1e-5);
    m_extractionStats = ExtractionStats();

    QExResult qex;
    bool qexExtracted = false;
    timedPass("extractQuadMeshQEx", [&]() { qexExtracted = (nullptr == getenv("AR_LEGACY_EXTRACT")) && extractQuadMeshQEx(*m_vertices, *m_triangles, *m_triangleUvs, &qex); });
    if (qexExtracted) {
        m_remeshedVertices = std::move(qex.vertices); m_remeshedVertexUvs = std::move(qex.vertexUvs); m_remeshedPolygons = std::move(qex.polygons); rebuildHalfEdges();
        if (traceTopologyCost) Log::write(Log::Normal, "[qex] v=" + std::to_string(m_remeshedVertices.size()) + " p=" + std::to_string(m_remeshedPolygons.size()) + " unf=" + std::to_string(qex.unfoldedTriangles) + " val=" + std::to_string(qex.validTriangles) + " inv=" + std::to_string(qex.invalidTriangles) + " invTr=" + std::to_string(qex.invalidTransforms) + " he=" + std::to_string(qex.halfEdges) + " dF=" + std::to_string(qex.dropInvalidFace) + " dTr=" + std::to_string(qex.dropInvalidTransform) + " dEx=" + std::to_string(qex.dropNoExit) + " dQ=" + std::to_string(qex.dropNoQEnd) + " skL=" + std::to_string(qex.skippedLoops));
    }
    if (!qexExtracted) {
        report(0.0f, "Extracting connections");
    Log::write(Log::Debug, "Extract connections...");
    std::vector<Vector3> crossPoints;
    std::vector<size_t> crossPointSourceTriangles;
    // The cover uv of every cross point, in the same order; it becomes the uv of
    // the remeshed vertex the point turns into.
    std::vector<Vector2> crossPointUvs;
    std::set<std::pair<size_t, size_t>> connections;
    extractConnections(&crossPoints, &crossPointSourceTriangles, &crossPointUvs, &connections);
    report(0.07f, "Holding singular lines");
    holdSingularLines(&crossPoints, &crossPointSourceTriangles, &crossPointUvs, &connections);
    m_extractedConnections.clear();
    m_extractedConnectionMoved.clear();
    m_extractedConnections.reserve(connections.size());
    std::vector<uint8_t> triangleMoved;
    if (nullptr != m_originalTriangleUvs
        && m_originalTriangleUvs->size() == m_triangleUvs->size()) {
        triangleMoved.assign(m_triangleUvs->size(), 0);
        for (size_t i = 0; i < triangleMoved.size(); ++i) {
            const auto& before = (*m_originalTriangleUvs)[i];
            const auto& after = (*m_triangleUvs)[i];
            for (size_t k = 0; k < 3 && k < before.size() && k < after.size(); ++k) {
                if (before[k].x() != after[k].x() || before[k].y() != after[k].y()) {
                    triangleMoved[i] = 1;
                    break;
                }
            }
        }
    }
    m_extractedConnectionMoved.reserve(connections.size());
    for (const auto& connection : connections) {
        m_extractedConnections.emplace_back(crossPoints[connection.first],
            crossPoints[connection.second]);
        const auto edge = std::make_pair(std::min(connection.first, connection.second),
            std::max(connection.first, connection.second));
        if (m_addedConnections.end() != m_addedConnections.find(edge)) {
            m_extractedConnectionMoved.push_back(2);
        } else if (!triangleMoved.empty()) {
            const size_t firstTriangle = crossPointSourceTriangles[connection.first];
            const size_t secondTriangle = crossPointSourceTriangles[connection.second];
            m_extractedConnectionMoved.push_back(
                (triangleMoved[firstTriangle] || triangleMoved[secondTriangle]) ? 1 : 0);
        } else {
            m_extractedConnectionMoved.push_back(0);
        }
    }
    Log::write(Log::Debug, "Extract connections done");

#if AUTO_REMESHER_DEV
    {
        FILE* fp = fopen("debug-quadextractor-connections.obj", "wb");
        for (size_t i = 0; i < crossPoints.size(); ++i) {
            const auto& vertex = crossPoints[i];
            fprintf(fp, "v %f %f %f\n", vertex.x(), vertex.y(), vertex.z());
        }
        for (const auto& it : connections) {
            fprintf(fp, "l %zu %zu\n", 1 + it.first, 1 + it.second);
        }
        fclose(fp);
    }
#endif

    report(0.21f, "Extracting edges");
    Log::write(Log::Debug, "Extract edges...");
    std::unordered_map<size_t, std::unordered_set<size_t>> edgeConnectMap;
    extractEdges(connections, &edgeConnectMap);
    if (collapseShortEdges(&crossPoints, &crossPointUvs, &edgeConnectMap))
        simplifyGraph(edgeConnectMap);
    collapseTriangles(&crossPoints, &crossPointUvs, &edgeConnectMap);
    if (removeSingleEndpoints(&crossPoints, &edgeConnectMap))
        simplifyGraph(edgeConnectMap);

    Log::write(Log::Debug, "Extract edges done");

#if AUTO_REMESHER_DEV
    {
        std::vector<Vector3> edgeVertices;
        std::unordered_map<size_t, size_t> oldToNewMap;
        auto addEdgeVertex = [&](size_t vertexIndex) {
            auto insertResult = oldToNewMap.insert({ vertexIndex, edgeVertices.size() });
            if (insertResult.second)
                edgeVertices.push_back(crossPoints[vertexIndex]);
            return insertResult.first->second;
        };
        for (const auto& it : edgeConnectMap) {
            addEdgeVertex(it.first);
            for (const auto& it2 : it.second) {
                addEdgeVertex(it2);
            }
        }
        FILE* fp = fopen("debug-quadextractor-edges.obj", "wb");
        for (size_t i = 0; i < edgeVertices.size(); ++i) {
            const auto& vertex = edgeVertices[i];
            fprintf(fp, "v %f %f %f\n", vertex.x(), vertex.y(), vertex.z());
        }
        for (const auto& it : edgeConnectMap) {
            for (const auto& it2 : it.second)
                fprintf(fp, "l %zu %zu\n", 1 + oldToNewMap[it.first], 1 + oldToNewMap[it2]);
        }
        fclose(fp);
    }
#endif

    report(0.25f, "Extracting mesh");
    Log::write(Log::Debug, "Extract mesh...");
    extractMesh(crossPoints, crossPointUvs, crossPointSourceTriangles, edgeConnectMap, &m_remeshedPolygons);
    Log::write(Log::Debug, "Extract mesh done");
    }
    report(0.29f, "Fixing holes");
    fixHoles();

#if AUTO_REMESHER_DEV
    {
        FILE* fp = fopen("debug-quadextractor-quads-withoutfix.obj", "wb");
        for (size_t i = 0; i < m_remeshedVertices.size(); ++i) {
            const auto& vertex = m_remeshedVertices[i];
            fprintf(fp, "v %f %f %f\n", vertex.x(), vertex.y(), vertex.z());
        }
        for (const auto& it : m_remeshedPolygons) {
            fprintf(fp, "f");
            std::unordered_set<size_t> indices;
            for (const auto& v : it) {
                indices.insert(v);
                fprintf(fp, " %zu", 1 + v);
            }
            if (indices.size() != it.size()) {
                std::string repeated;
                for (const auto& v : it)
                    repeated += " " + std::to_string(v);
                Log::write(Log::Debug, "Found repeated vertices in face:" + repeated);
            }
            fprintf(fp, "\n");
        }
        fclose(fp);
    }
#endif

    report(0.30f, "Removing non-manifold faces");
    bool changed = false;
    if (removeIsolatedFaces())
        changed = true;
    if (m_islandAreaFraction > 0.0 || m_weldPatches)
        weldKeptPatches();
    while (removeNonManifoldFaces()) {
        changed = true;
        removeIsolatedFaces();
    }

    if (changed) {
        rebuildHalfEdges();
        fixHoles();
    }

    {
        std::set<size_t> usedVertices;
        for (const auto& face : m_remeshedPolygons) {
            for (const auto& v : face)
                usedVertices.insert(v);
        }
        if (usedVertices.size() < m_remeshedVertices.size()) {
            std::unordered_map<size_t, size_t> oldToNew;
            compactRemeshedVerticesAscending(usedVertices, &oldToNew);
            for (auto& face : m_remeshedPolygons) {
                for (auto& v : face)
                    v = oldToNew[v];
            }
        }
    }

    report(0.31f, "Smoothing and projecting");
    Log::write(Log::Debug, "Smooth and project...");
    timedPass("smoothAndProject", [&]() { smoothAndProject(5); });
    Log::write(Log::Debug, "Smooth and project done");

    report(0.44f, "Splitting seven edge faces");
    timedPass("splitSevenEdgeFaces", [&]() { splitSevenEdgeFaces(); });
    report(0.45f, "Splitting six edge faces");
    timedPass("splitSixEdgeFaces", [&]() { splitSixEdgeFaces(); });
    // A pentagon is the best place for a triangle to end up, it comes out of the
    // collapse as a quad, so the triangles run first and the merge takes care of
    // whatever pentagons are left over
    report(0.46f, "Cleaning up triangles");
    timedPass("cleanupTriangles", [&]() { cleanupTriangles(); });
    report(0.53f, "Merging shared five edge faces");
    ProgressHandler mergeProgress;
    if (m_progressHandler) {
        mergeProgress = [this](float fraction, const char* name) {
            m_progressHandler(0.53f + (0.85f - 0.53f) * fraction, name);
        };
    }
    mergeSharedFiveEdgeFaces(mergeProgress ? &mergeProgress : nullptr);
    // Runs last, it only reconnects quad pairs, so it wants the triangles and
    // pentagons to have become quads already
    report(0.85f, "Switching high valence edges");
    timedPass("switchHighValenceEdges", [&]() { switchHighValenceEdges(); });
    report(0.89f, "Converting triangle and five edge fans");
    timedPass("convertTriangleAndFiveEdgeFans", [&]() { convertTriangleAndFiveEdgeFans(); });
    report(0.93f, "Collapsing three valence diagonals");
    timedPass("collapseThreeValenceDiagonals", [&]() { collapseThreeValenceDiagonals(); });
    report(0.95f, "Merging double shared edge quads");
    timedPass("mergeDoubleSharedEdgeQuads", [&]() { mergeDoubleSharedEdgeQuads(); });
    report(0.96f, "Merging three and five valence triangles");
    timedPass("mergeThreeAndFiveValenceTriangles", [&]() { mergeThreeAndFiveValenceTriangles(); });
    report(0.97f, "Collapsing three valence corners");
    timedPass("collapseThreeValenceCorners", [&]() { collapseThreeValenceCorners(); });
    report(0.98f, "Splitting high valence triangle fans");
    timedPass("splitHighValenceTriangleFans", [&]() { splitHighValenceTriangleFans(); });
    report(0.99f, "Collapsing three valence edge pairs");
    timedPass("collapseThreeValenceEdgePairs", [&]() { collapseThreeValenceEdgePairs(); });
    if (m_localRemesh) {
        report(0.995f, "Optimising local topology");
        // A sweep over every face is cheap; the budget only has to stop a
        // pathological mesh from turning re-pairing into a global churn
        const size_t applied = optimizeLocalTopology(4000);
        const size_t patches = requadrangulateNonQuadPatches(2000);
        if (applied > 0 || patches > 0)
            Log::write(Log::Debug, "Local topology optimisation applied " + std::to_string(applied) + " operation(s), " + std::to_string(patches) + " patch(es)");
        rebuildHalfEdges();
    }
    // The twelve cleanup passes above reconnect faces one at a time, and their
    // moves can leave a boundary behind: at a 6k budget the mesh still came out
    // with 19 open edges in one loop although every hole the extractor itself
    // created had been sealed.  A closed input gets one last look, after the last
    // pass that can open it, and before the aspect clamp so the caps it adds are
    // clamped like everything else.
    if (m_sealClosedInputHoles) {
        // Duplicate cross points first: a boundary walk that visits one vertex
        // twice cannot be capped, only welded.
        weldCoincidentVertices();
    }
    if (m_cleanDegenerate) {
        validateRemeshedMesh();
    }
    // Seal after validate, not before it: validate merges vertices and drops the
    // faces such a merge degenerates, and at a 6k budget that is exactly what
    // re-opened 19 edges behind a seal that had already closed everything (the
    // debug trace shows "Searching boundaries done", then "welded 8, removed 15
    // degenerate" - and 19 open edges in the file).
    if (m_sealClosedInputHoles) {
        rebuildHalfEdges();
        fixHoles();
        // Deliberately no removeIsolatedFaces() here: it keeps only the largest
        // island, which does clean up the one-face debris a cap can leave behind -
        // but at a 20k budget it also dropped a real patch (patches.dropped 0 -> 1,
        // same shell count), and on a model that is genuinely two parts it would
        // delete half of it.  The debris shows up as an extra shell in the report
        // instead, which is the honest reading.
    }
    // The clamp runs last: its collapses keep the mesh manifold by construction
    // (it rejects any collapse that would give an edge a third face), so it cannot
    // undo the seal above, and it is the pass whose result the caller checks.
    if (m_cleanDegenerate && m_maximumAspect > 0.0)
        clampQuadAspect(m_maximumAspect);
    report(1.0f, "");

    // A uv the passes could not follow is worth less than no uv at all: the
    // transfer downstream would put a seam through the middle of a face.
    Log::write(Log::Debug, "Remeshed vertices:" + std::to_string(m_remeshedVertices.size()) + ", remeshed vertex uvs:" + std::to_string(m_remeshedVertexUvs.size()));
    if (m_remeshedVertexUvs.size() != m_remeshedVertices.size()) {
        Log::write(Log::Debug, "uv bookkeeping lost " + std::to_string(m_remeshedVertices.size()) + " vertex uv(s)");
        m_remeshedVertexUvs.clear();
    }

#if AUTO_REMESHER_DEV
    {
        FILE* fp = fopen("debug-quadextractor-quads.obj", "wb");
        for (size_t i = 0; i < m_remeshedVertices.size(); ++i) {
            const auto& vertex = m_remeshedVertices[i];
            fprintf(fp, "v %f %f %f\n", vertex.x(), vertex.y(), vertex.z());
        }
        for (const auto& it : m_remeshedPolygons) {
            fprintf(fp, "f");
            for (const auto& v : it)
                fprintf(fp, " %zu", 1 + v);
            fprintf(fp, "\n");
        }
        fclose(fp);
    }
#endif

    return true;
}

void QuadExtractor::extractEdges(const std::set<std::pair<size_t, size_t>>& connections,
    std::unordered_map<size_t, std::unordered_set<size_t>>* edgeConnectMap)
{
    auto& graph = *edgeConnectMap;
    for (const auto& it : connections) {
        graph[it.first].insert(it.second);
        graph[it.second].insert(it.first);
    }
    simplifyGraph(graph);
}

void QuadExtractor::simplifyGraph(std::unordered_map<size_t, std::unordered_set<size_t>>& graph)
{
    for (;;) {
        std::unordered_map<size_t, std::pair<size_t, size_t>> delayPairs;
        for (auto it = graph.begin(); it != graph.end();) {
            if (it->second.size() != 2) {
                ++it;
                continue;
            }
            size_t firstNeighbor, secondNeighbor;
            auto neighborIt = it->second.begin();
            firstNeighbor = *neighborIt++;
            secondNeighbor = *neighborIt++;
            if (delayPairs.end() != delayPairs.find(firstNeighbor) || delayPairs.end() != delayPairs.find(secondNeighbor)) {
                ++it;
                continue;
            }
            delayPairs.insert({ it->first, { firstNeighbor, secondNeighbor } });
            it = graph.erase(it);
        }
        if (delayPairs.empty())
            break;
        for (const auto& it : delayPairs) {
            graph[it.second.first].erase(it.first);
            graph[it.second.first].insert(it.second.second);
            graph[it.second.second].erase(it.first);
            graph[it.second.second].insert(it.second.first);
        }
    }
}

bool QuadExtractor::removeSingleEndpoints(std::vector<Vector3>* crossPoints,
    std::unordered_map<size_t, std::unordered_set<size_t>>* edgeConnectMap)
{
    bool removed = false;
    std::unordered_map<size_t, std::unordered_set<size_t>>& graph = *edgeConnectMap;
    std::vector<size_t> endpoints;
    for (auto it = graph.begin(); it != graph.end(); ++it) {
        if (it->second.size() != 1)
            continue;
        endpoints.push_back(it->first);
    }
    for (const auto& endpoint : endpoints) {
        size_t loopIndex = endpoint;
        for (;;) {
            auto findEndpoint = graph.find(loopIndex);
            if (findEndpoint == graph.end())
                break;
            if (findEndpoint->second.size() != 1)
                break;
            size_t neighbor = *findEndpoint->second.begin();
            graph.erase(loopIndex);
            removed = true;
            auto findNeighbor = graph.find(neighbor);
            if (findNeighbor == graph.end())
                break;
            findNeighbor->second.erase(loopIndex);
            loopIndex = neighbor;
        }
    }
    return removed;
}

bool QuadExtractor::collapseTriangles(std::vector<Vector3>* crossPoints,
    std::vector<Vector2>* crossPointUvs,
    std::unordered_map<size_t, std::unordered_set<size_t>>* edgeConnectMap)
{
    auto& graph = *edgeConnectMap;

    std::set<std::tuple<size_t, size_t, size_t>> triangles;
    for (const auto& level0It : graph) {
        const auto& level0 = level0It.first;
        for (const auto& level1 : level0It.second) {
            auto findLevel2 = graph.find(level1);
            if (findLevel2 == graph.end())
                continue;
            for (const auto& level2 : findLevel2->second) {
                if (level0 == level2)
                    continue;
                auto findLevel3 = graph.find(level2);
                if (findLevel3 == graph.end())
                    continue;
                if (findLevel3->second.end() == findLevel3->second.find(level0))
                    continue;
                std::vector<size_t> sorted = { level0, level1, level2 };
                std::sort(sorted.begin(), sorted.end());
                triangles.insert(std::make_tuple(sorted[0], sorted[1], sorted[2]));
            }
        }
    }

    if (triangles.empty())
        return false;

    // Collapse one edge per triangle, the shortest one. Merging every connected
    // triangle into a single point instead would drag all of their neighbors onto
    // that point and leave a star of slivers behind it
    bool collapsed = false;
    for (const auto& triangle : triangles) {
        const size_t corners[3] = { std::get<0>(triangle), std::get<1>(triangle), std::get<2>(triangle) };
        std::pair<size_t, size_t> shortestEdge;
        double shortestLength = std::numeric_limits<double>::max();
        bool stillATriangle = true;
        for (size_t i = 0; i < 3; ++i) {
            size_t j = (i + 1) % 3;
            auto findCorner = graph.find(corners[i]);
            if (findCorner == graph.end() || findCorner->second.end() == findCorner->second.find(corners[j])) {
                stillATriangle = false;
                break;
            }
            double length = ((*crossPoints)[corners[i]] - (*crossPoints)[corners[j]]).length();
            if (length < shortestLength) {
                shortestLength = length;
                shortestEdge = { corners[i], corners[j] };
            }
        }
        // An earlier collapse may have already taken this one apart
        if (!stillATriangle)
            continue;
        collapseEdge(crossPoints, crossPointUvs, edgeConnectMap, shortestEdge);
        collapsed = true;
    }

    return collapsed;
}

bool QuadExtractor::collapseShortEdges(std::vector<Vector3>* crossPoints,
    std::vector<Vector2>* crossPointUvs,
    std::unordered_map<size_t, std::unordered_set<size_t>>* edgeConnectMap)
{
    double totalLength = 0.0;
    size_t edgeCount = 0;
    std::map<std::pair<size_t, size_t>, double> edgeLengths;
    for (const auto& it : *edgeConnectMap) {
        for (const auto& neighbor : it.second) {
            if (edgeLengths.end() != edgeLengths.find({ neighbor, it.first }))
                continue;
            double edgeLength = ((*crossPoints)[it.first] - (*crossPoints)[neighbor]).length();
            totalLength += edgeLength;
            edgeLengths.insert({ { it.first, neighbor }, edgeLength });
            ++edgeCount;
        }
    }
    if (0 == edgeCount)
        return false;
    double averageEdgeLength = totalLength / edgeCount;
    double collapsedLength = averageEdgeLength * 0.01;
    bool collapsed = false;
    for (const auto& it : edgeLengths) {
        if (it.second > collapsedLength)
            continue;
        collapseEdge(crossPoints, crossPointUvs, edgeConnectMap, it.first);
        collapsed = true;
    }
    return collapsed;
}

void QuadExtractor::collapseEdge(std::vector<Vector3>* crossPoints,
    std::vector<Vector2>* crossPointUvs,
    std::unordered_map<size_t, std::unordered_set<size_t>>* edgeConnectMap,
    const std::pair<size_t, size_t>& edge)
{
    auto findSecondNeighbors = edgeConnectMap->find(edge.second);
    if (findSecondNeighbors == edgeConnectMap->end())
        return;
    auto findFirstNeighbors = edgeConnectMap->find(edge.first);
    if (findFirstNeighbors == edgeConnectMap->end())
        return;
    if (findSecondNeighbors->second.end() == findSecondNeighbors->second.find(edge.first))
        return;
    if (findFirstNeighbors->second.end() == findFirstNeighbors->second.find(edge.second))
        return;
    auto firstNeighbors = findFirstNeighbors->second;
    (*crossPoints)[edge.second] = ((*crossPoints)[edge.first] + (*crossPoints)[edge.second]) * 0.5;
    // The surviving point moved to the midpoint of the pair, so its uv does too.
    (*crossPointUvs)[edge.second] = ((*crossPointUvs)[edge.first] + (*crossPointUvs)[edge.second]) * 0.5;
    for (const auto& neighbor : firstNeighbors) {
        if (neighbor == edge.second)
            continue;
        (*edgeConnectMap)[edge.second].insert(neighbor);
        (*edgeConnectMap)[neighbor].insert(edge.second);
        (*edgeConnectMap)[neighbor].erase(edge.first);
    }
    (*edgeConnectMap).erase(edge.first);
    (*edgeConnectMap)[edge.second].erase(edge.first);
    if ((*edgeConnectMap)[edge.second].empty())
        (*edgeConnectMap).erase(edge.second);
}

void QuadExtractor::extractMesh(std::vector<Vector3>& points,
    const std::vector<Vector2>& pointUvs,
    const std::vector<size_t>& pointSourceTriangles,
    std::unordered_map<size_t, std::unordered_set<size_t>>& edgeConnectMap,
    std::vector<std::vector<size_t>>* quads)
{
    std::unordered_map<size_t, Vector3> triangleNormals;
    for (size_t pointIndex = 0; pointIndex < pointSourceTriangles.size(); ++pointIndex) {
        const auto& it = pointSourceTriangles[pointIndex];
        const auto& triangleVertices = (*m_triangles)[it];
        auto triangleNormal = Vector3::normal((*m_vertices)[triangleVertices[0]],
            (*m_vertices)[triangleVertices[1]],
            (*m_vertices)[triangleVertices[2]]);
        triangleNormals.insert({ pointIndex, triangleNormal });
    }

    auto calculateFaceNormal = [&](const std::vector<size_t>& corners) {
        Vector3 center;
        for (size_t i = 0; i < corners.size(); ++i) {
            center += points[corners[i]];
        }
        center /= corners.size();
        Vector3 normals;
        for (size_t i = 0; i < corners.size(); ++i) {
            normals += Vector3::normal(points[corners[(i + 0) % corners.size()]],
                points[corners[(i + 1) % corners.size()]],
                center);
        }
        return normals.normalized();
    };

    // The 75 degree veto is what turns a failed four ring into a five ring, and a
    // five ring is a pentagon in the output.  0.259 is cos(75 degrees); the value
    // was settled by an A/B sweep, so it is a constant now rather than an
    // environment knob nobody is going to turn again.
    const double sideDotThreshold = 0.259;
    auto calculateSide = [&](const std::vector<size_t>& corners) {
        auto ringNormal = calculateFaceNormal(corners);
        Vector3 originalNormal;
        for (const auto& it : corners)
            originalNormal += triangleNormals[it];
        auto dot = Vector3::dotProduct(ringNormal, originalNormal.normalized());
        const double dotThreshold = sideDotThreshold; // 0.259 means > 75 or < 105 degrees
        if (dot > dotThreshold)
            return (int)1;
        else if (dot < -dotThreshold)
            return (int)-1;
        return (int)0;
    };

    std::set<std::tuple<size_t, size_t, size_t>> corners;
    auto& halfEdges = m_halfEdges;
    auto isConerUsed = [&](size_t previous, size_t current, size_t next) {
        if (corners.end() != corners.find(std::make_tuple(previous, current, next)))
            return true;
        if (corners.end() != corners.find(std::make_tuple(next, current, previous)))
            return true;
        return false;
    };
    auto isFaceCornerExist = [&](const std::vector<size_t>& vertices) {
        for (size_t i = 0; i < vertices.size(); ++i) {
            size_t j = (i + 1) % vertices.size();
            size_t k = (i + 2) % vertices.size();
            if (isConerUsed(vertices[i], vertices[j], vertices[k]))
                return true;
        }
        return false;
    };
    auto addFaceCorners = [&](const std::vector<size_t>& vertices) {
        for (size_t i = 0; i < vertices.size(); ++i) {
            size_t j = (i + 1) % vertices.size();
            size_t k = (i + 2) % vertices.size();
            corners.insert(std::make_tuple(vertices[i], vertices[j], vertices[k]));
            corners.insert(std::make_tuple(vertices[k], vertices[j], vertices[i]));
        }
    };
    auto isFaceHalfEdgeExist = [&](const std::vector<size_t>& vertices) {
        for (size_t i = 0; i < vertices.size(); ++i) {
            size_t j = (i + 1) % vertices.size();
            if (halfEdges.end() != halfEdges.find({ vertices[i], vertices[j] }))
                return true;
        }
        return false;
    };
    auto addFaceHalfEdges = [&](const std::vector<size_t>& vertices) {
        for (size_t i = 0; i < vertices.size(); ++i) {
            size_t j = (i + 1) % vertices.size();
            halfEdges.insert({ vertices[i], vertices[j] });
        }
    };

    size_t triangleRound = 4;
    for (size_t round = 0; round < 5; ++round) {
        for (const auto& level0It : edgeConnectMap) {
            const auto& level0 = level0It.first;
            auto findLevel1 = edgeConnectMap.find(level0);
            if (findLevel1 == edgeConnectMap.end())
                continue;
            const auto& triangleVertices = (*m_triangles)[pointSourceTriangles[level0]];
            auto triangleNormal = Vector3::normal((*m_vertices)[triangleVertices[0]],
                (*m_vertices)[triangleVertices[1]],
                (*m_vertices)[triangleVertices[2]]);
            for (const auto& level1 : findLevel1->second) {
                auto findLevel2 = edgeConnectMap.find(level1);
                if (findLevel2 == edgeConnectMap.end())
                    continue;
                if (halfEdges.find({ level0, level1 }) != halfEdges.end() && halfEdges.find({ level1, level0 }) != halfEdges.end())
                    continue;
                for (const auto& level2 : findLevel2->second) {
                    if (level0 == level2)
                        continue;
                    auto findLevel3 = edgeConnectMap.find(level2);
                    if (findLevel3 == edgeConnectMap.end())
                        continue;
                    if (halfEdges.find({ level1, level2 }) != halfEdges.end() && halfEdges.find({ level2, level1 }) != halfEdges.end())
                        continue;
                    for (const auto& level3 : findLevel3->second) {
                        if (level0 == level3) {
                            if (triangleRound == round) {
                                if (!isFaceCornerExist({ level0, level1, level2 })) {
                                    auto side = calculateSide({ level0, level1, level2 });
                                    if (side > 0) {
                                        if (!isFaceHalfEdgeExist({ level0, level1, level2 })) {
                                            quads->push_back({ level0, level1, level2 });
                                            addFaceCorners({ level0, level1, level2 });
                                            addFaceHalfEdges({ level0, level1, level2 });
                                        }
                                    } else if (side < 0) {
                                        if (!isFaceHalfEdgeExist({ level2, level1, level0 })) {
                                            quads->push_back({ level2, level1, level0 });
                                            addFaceCorners({ level2, level1, level0 });
                                            addFaceHalfEdges({ level2, level1, level0 });
                                        }
                                    }
                                }
                                break;
                            }
                        } else {
                            if (triangleRound == round)
                                break;
                        }
                        if (level1 == level3 || level0 == level3)
                            continue;
                        auto findLevel4 = edgeConnectMap.find(level3);
                        if (findLevel4 == edgeConnectMap.end())
                            continue;
                        if (halfEdges.find({ level2, level3 }) != halfEdges.end() && halfEdges.find({ level3, level2 }) != halfEdges.end())
                            continue;
                        for (const auto& level4 : findLevel4->second) {
                            if (level0 != level4) {
                                if (level2 == level4 || level1 == level4)
                                    continue;
                                if (round < 1)
                                    continue;
                                auto findLevel5 = edgeConnectMap.find(level4);
                                if (findLevel5 == edgeConnectMap.end())
                                    continue;
                                if (halfEdges.find({ level3, level4 }) != halfEdges.end() && halfEdges.find({ level4, level3 }) != halfEdges.end())
                                    continue;
                                for (const auto& level5 : findLevel5->second) {
                                    if (level0 != level5) {
                                        if (level3 == level5 || level2 == level5 || level1 == level5)
                                            continue;
                                        if (round < 2)
                                            continue;
                                        auto findLevel6 = edgeConnectMap.find(level5);
                                        if (findLevel6 == edgeConnectMap.end())
                                            continue;
                                        if (halfEdges.find({ level4, level5 }) != halfEdges.end() && halfEdges.find({ level5, level4 }) != halfEdges.end())
                                            continue;
                                        for (const auto& level6 : findLevel6->second) {
                                            if (level0 != level6) {
                                                if (level4 == level6 || level3 == level6 || level2 == level6 || level1 == level6)
                                                    continue;
                                                if (round < 3)
                                                    continue;
                                                auto findLevel7 = edgeConnectMap.find(level6);
                                                if (findLevel7 == edgeConnectMap.end())
                                                    continue;
                                                if (halfEdges.find({ level5, level6 }) != halfEdges.end() && halfEdges.find({ level6, level5 }) != halfEdges.end())
                                                    continue;
                                                for (const auto& level7 : findLevel7->second) {
                                                    if (level0 != level7)
                                                        continue;
                                                    if (3 != round)
                                                        break;
                                                    if (!isFaceCornerExist({ level0, level1, level2, level3, level4, level5, level6 })) {
                                                        auto side = calculateSide({ level0, level1, level2, level3, level4, level5, level6 });
                                                        if (side > 0) {
                                                            if (!isFaceHalfEdgeExist({ level0, level1, level2, level3, level4, level5, level6 })) {
                                                                quads->push_back({ level0, level1, level2, level3, level4, level5, level6 });
                                                                addFaceCorners({ level0, level1, level2, level3, level4, level5, level6 });
                                                                addFaceHalfEdges({ level0, level1, level2, level3, level4, level5, level6 });
                                                            }
                                                        } else if (side < 0) {
                                                            if (!isFaceHalfEdgeExist({ level6, level5, level4, level3, level2, level1, level0 })) {
                                                                quads->push_back({ level6, level5, level4, level3, level2, level1, level0 });
                                                                addFaceCorners({ level6, level5, level4, level3, level2, level1, level0 });
                                                                addFaceHalfEdges({ level6, level5, level4, level3, level2, level1, level0 });
                                                            }
                                                        }
                                                    }
                                                    break;
                                                }
                                                continue;
                                            }
                                            if (2 != round)
                                                break;
                                            if (!isFaceCornerExist({ level0, level1, level2, level3, level4, level5 })) {
                                                auto side = calculateSide({ level0, level1, level2, level3, level4, level5 });
                                                if (side > 0) {
                                                    if (!isFaceHalfEdgeExist({ level0, level1, level2, level3, level4, level5 })) {
                                                        quads->push_back({ level0, level1, level2, level3, level4, level5 });
                                                        addFaceCorners({ level0, level1, level2, level3, level4, level5 });
                                                        addFaceHalfEdges({ level0, level1, level2, level3, level4, level5 });
                                                    }
                                                } else if (side < 0) {
                                                    if (!isFaceHalfEdgeExist({ level5, level4, level3, level2, level1, level0 })) {
                                                        quads->push_back({ level5, level4, level3, level2, level1, level0 });
                                                        addFaceCorners({ level5, level4, level3, level2, level1, level0 });
                                                        addFaceHalfEdges({ level5, level4, level3, level2, level1, level0 });
                                                    }
                                                }
                                            }
                                            break;
                                        }
                                        continue;
                                    }
                                    if (1 != round)
                                        break;
                                    if (!isFaceCornerExist({ level0, level1, level2, level3, level4 })) {
                                        auto side = calculateSide({ level0, level1, level2, level3, level4 });
                                        if (side > 0) {
                                            if (!isFaceHalfEdgeExist({ level0, level1, level2, level3, level4 })) {
                                                quads->push_back({ level0, level1, level2, level3, level4 });
                                                addFaceCorners({ level0, level1, level2, level3, level4 });
                                                addFaceHalfEdges({ level0, level1, level2, level3, level4 });
                                            }
                                        } else if (side < 0) {
                                            if (!isFaceHalfEdgeExist({ level4, level3, level2, level1, level0 })) {
                                                quads->push_back({ level4, level3, level2, level1, level0 });
                                                addFaceCorners({ level4, level3, level2, level1, level0 });
                                                addFaceHalfEdges({ level4, level3, level2, level1, level0 });
                                            }
                                        }
                                    }
                                    break;
                                }
                                continue;
                            }
                            if (0 != round)
                                break;
                            if (!isFaceCornerExist({ level0, level1, level2, level3 })) {
                                auto side = calculateSide({ level0, level1, level2, level3 });
                                if (side > 0) {
                                    if (!isFaceHalfEdgeExist({ level0, level1, level2, level3 })) {
                                        quads->push_back({ level0, level1, level2, level3 });
                                        addFaceCorners({ level0, level1, level2, level3 });
                                        addFaceHalfEdges({ level0, level1, level2, level3 });
                                    }
                                } else if (side < 0) {
                                    if (!isFaceHalfEdgeExist({ level3, level2, level1, level0 })) {
                                        quads->push_back({ level3, level2, level1, level0 });
                                        addFaceCorners({ level3, level2, level1, level0 });
                                        addFaceHalfEdges({ level3, level2, level1, level0 });
                                    }
                                }
                            }
                            break;
                        }
                    }
                }
            }
        }
    }

    m_remeshedVertices = points;
    // The quads above index the cross points, so the cover uvs come across in the
    // same order and the whole cleanup chain below only ever has to follow the
    // vertex array.
    m_remeshedVertexUvs = pointUvs;
}

}
