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
#include <core/extract/qexextractor.h>
#include <core/extract/quadcreasesmoother.h>
#include <AutoRemesher/Double>
#include <AutoRemesher/MeshSeparator>
#include <AutoRemesher/PositionKey>
#include <AutoRemesher/QuadExtractor>
#include <algorithm>
#include <axisalignedboundingbox.h>
#include <axisalignedboundingboxtree.h>
#include <chrono>
#include <cmath>
#include <core/base/logging.h>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <set>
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
#include <unordered_map>
#include <unordered_set>

namespace AutoRemesher {

namespace {

    // The cleanup passes rebuild their edge and face tables once per accepted
    // operation, so those tables are the hot path.  A 64 bit mix of the two vertex
    // indices identifies an edge exactly, and a rotation/reflection invariant hash
    // is enough to spot a duplicate face: a collision can only make a pass reject a
    // candidate it could have taken, never accept one it should not.
    struct CleanupEdgeHash {
        size_t operator()(const std::pair<size_t, size_t>& edge) const
        {
            uint64_t hash = (uint64_t)edge.first * 0x9e3779b97f4a7c15ull
                ^ ((uint64_t)edge.second + 0x165667b19e3779f9ull);
            hash ^= hash >> 31;
            hash *= 0xbf58476d1ce4e5b9ull;
            hash ^= hash >> 27;
            return (size_t)hash;
        }
    };

    inline uint64_t mixVertexIndex(size_t vertex)
    {
        uint64_t value = (uint64_t)vertex + 0x9e3779b97f4a7c15ull;
        value ^= value >> 30;
        value *= 0xbf58476d1ce4e5b9ull;
        value ^= value >> 27;
        value *= 0x94d049bb133111ebull;
        return value ^ (value >> 31);
    }

    uint64_t canonicalFaceHash(const std::vector<size_t>& face)
    {
        const size_t count = face.size();
        if (0 == count)
            return 0;
        uint64_t best = ~(uint64_t)0;
        for (int direction = 0; direction < 2; ++direction) {
            for (size_t start = 0; start < count; ++start) {
                uint64_t hash = 0x100000001b3ull;
                for (size_t i = 0; i < count; ++i) {
                    const size_t offset = 0 == direction ? (start + i) % count
                                                         : (start + count - i) % count;
                    hash = (hash ^ mixVertexIndex(face[offset])) * 0x100000001b3ull;
                    hash ^= hash >> 29;
                }
                if (hash < best)
                    best = hash;
            }
        }
        return best;
    }

    struct CleanupAdjacency {
        struct Entry { uint64_t key; size_t face; };
        std::vector<Entry> edgeEntries;
        std::vector<size_t> interiorRuns;
        std::vector<std::vector<size_t>> vertexNeighbors;
        std::vector<std::vector<size_t>> vertexFaces;
        std::vector<uint8_t> isBorder, touched;
        void rebuild(size_t vCount, const std::vector<std::vector<size_t>>& polys, bool needFaces) {
            edgeEntries.clear(); edgeEntries.reserve(polys.size() * 4);
            vertexNeighbors.resize(vCount); for (auto& v : vertexNeighbors) v.clear();
            if (needFaces) { vertexFaces.resize(vCount); for (auto& v : vertexFaces) v.clear(); }
            isBorder.assign(vCount, 0); touched.assign(vCount, 0);
            for (size_t fi = 0; fi < polys.size(); ++fi) {
                const auto& f = polys[fi];
                for (size_t i = 0; i < f.size(); ++i) {
                    const size_t a = f[i], b = f[(i + 1) % f.size()];
                    edgeEntries.push_back({ (static_cast<uint64_t>(std::min(a, b)) << 32) | static_cast<uint64_t>(std::max(a, b)), fi });
                    if (std::find(vertexNeighbors[a].begin(), vertexNeighbors[a].end(), b) == vertexNeighbors[a].end()) vertexNeighbors[a].push_back(b);
                    if (std::find(vertexNeighbors[b].begin(), vertexNeighbors[b].end(), a) == vertexNeighbors[b].end()) vertexNeighbors[b].push_back(a);
                    if (needFaces) vertexFaces[a].push_back(fi);
                }
            }
            std::sort(edgeEntries.begin(), edgeEntries.end(), [](const Entry& x, const Entry& y) { return x.key < y.key; });
            interiorRuns.clear(); interiorRuns.reserve(edgeEntries.size() / 2);
            for (size_t idx = 0; idx < edgeEntries.size();) {
                size_t end = idx + 1; while (end < edgeEntries.size() && edgeEntries[end].key == edgeEntries[idx].key) ++end;
                if (2 == end - idx) interiorRuns.push_back(idx);
                else { isBorder[edgeEntries[idx].key >> 32] = 1; isBorder[edgeEntries[idx].key & 0xffffffffu] = 1; }
                idx = end;
            }
        }
    };

} // namespace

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
    // five ring is a pentagon in the output.  AR_SIDE_DOT lets the threshold be
    // A/B tested without a rebuild of the hypothesis.
    static const double sideDotThreshold = []() {
        const char* value = getenv("AR_SIDE_DOT");
        return nullptr != value ? atof(value) : 0.259;
    }();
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

void QuadExtractor::extractConnections(std::vector<Vector3>* crossPoints,
    std::vector<size_t>* sourceTriangles,
    std::vector<Vector2>* crossPointUvs,
    std::set<std::pair<size_t, size_t>>* connections)
{
    std::unordered_map<PositionKey, size_t, PositionKeyHash> crossPointMap;

    m_connectionInfos.clear();
    m_addedConnections.clear();

    auto addCrossPoint = [&](const Vector3& position3, const Vector2& position2,
                             size_t triangleIndex) {
        // The weld keeps the first point inserted for a quantised position, so the
        // uv pushed here is the one belonging to the position that is kept.
        auto insertResult = crossPointMap.insert({ position3, crossPoints->size() });
        if (insertResult.second) {
            crossPoints->push_back(position3);
            sourceTriangles->push_back(triangleIndex);
            crossPointUvs->push_back(position2);
        }
        return insertResult.first->second;
    };
    auto addConnection = [&](size_t fromPointIndex, size_t toPointIndex,
                             size_t triangleIndex, int coordIndex, int integer) {
        if (fromPointIndex == toPointIndex)
            return;
        const auto edge = std::make_pair(std::min(fromPointIndex, toPointIndex),
            std::max(fromPointIndex, toPointIndex));
        connections->insert(edge);
        m_connectionInfos.insert({ edge,
            ConnectionInfo { triangleIndex, coordIndex, integer } });
    };

    struct CrossPoint {
        Vector3 position3;
        Vector2 position2;
        int integer;
    };

    auto snapIsoCoord = [](double value) {
        constexpr double kIsoSnapEps = 1e-9;
        const double rounded = std::round(value);
        return std::abs(value - rounded) <= kIsoSnapEps ? rounded : value;
    };

    for (size_t triangleIndex = 0; triangleIndex < m_triangles->size(); ++triangleIndex) {
        const auto& cornerUvs = (*m_triangleUvs)[triangleIndex];
        const auto& cornerIndices = (*m_triangles)[triangleIndex];

        // Extract intersections of isolines with edges using floor/ceil and canonical
        // endpoint pairing so negative UVs and exact integer vertices never misalign.
        std::map<int, std::vector<std::vector<CrossPoint>>> lines[2];
        for (size_t i = 0; i < 2; ++i) {
            double u[3] = {
                snapIsoCoord(cornerUvs[0][i]),
                snapIsoCoord(cornerUvs[1][i]),
                snapIsoCoord(cornerUvs[2][i])
            };
            if (!std::isfinite(u[0]) || !std::isfinite(u[1]) || !std::isfinite(u[2]))
                continue;
            const double minU = std::min({ u[0], u[1], u[2] });
            const double maxU = std::max({ u[0], u[1], u[2] });
            if (maxU - minU > 1e6 || std::abs(minU) > 1e8 || std::abs(maxU) > 1e8)
                continue;

            bool edgeCollapsed[3] = { false, false, false };
            for (size_t j = 0; j < 3; ++j) {
                const size_t k = (j + 1) % 3;
                const double rounded = std::round(u[j]);
                if (u[j] == rounded && u[j] == u[k]) {
                    const int integer = static_cast<int>(std::llround(rounded));
                    edgeCollapsed[j] = true;
                    CrossPoint fromPoint { (*m_vertices)[cornerIndices[j]], cornerUvs[j], integer };
                    CrossPoint toPoint { (*m_vertices)[cornerIndices[k]], cornerUvs[k], integer };
                    lines[i][integer].push_back({ fromPoint, toPoint });
                }
            }

            const int lowInteger = static_cast<int>(std::llround(std::ceil(minU)));
            const int highInteger = static_cast<int>(std::llround(std::floor(maxU)));
            for (int integer = lowInteger; integer <= highInteger; ++integer) {
                const double iso = static_cast<double>(integer);
                bool handledByCollapsedEdge = false;
                for (size_t j = 0; j < 3; ++j) {
                    if (edgeCollapsed[j] && u[j] == iso) {
                        handledByCollapsedEdge = true;
                        break;
                    }
                }
                if (handledByCollapsedEdge)
                    continue;
                std::vector<CrossPoint> crossings;
                crossings.reserve(2);
                for (size_t j = 0; j < 3; ++j) {
                    if (u[j] == iso) {
                        crossings.push_back(CrossPoint {
                            (*m_vertices)[cornerIndices[j]], cornerUvs[j], integer });
                        continue;
                    }
                    const size_t k = (j + 1) % 3;
                    if ((u[j] < iso && u[k] > iso) || (u[j] > iso && u[k] < iso)) {
                        const double ratio = std::max(0.0, std::min(1.0, (iso - u[j]) / (u[k] - u[j])));
                        crossings.push_back(CrossPoint {
                            (*m_vertices)[cornerIndices[j]] * (1.0 - ratio) + (*m_vertices)[cornerIndices[k]] * ratio,
                            cornerUvs[j] * (1.0 - ratio) + cornerUvs[k] * ratio,
                            integer });
                    }
                }
                if (2 == crossings.size())
                    lines[i][integer].push_back({ crossings[0], crossings[1] });
            }
        }

        //std::cerr << "Segment lines by isolines for triangle:" << triangleIndex << "..." << std::endl;

        // Segment lines by isolines
        for (size_t i = 0; i < 2; ++i) {
            size_t j = (i + 1) % 2;
            for (const auto& targetIt : lines[i]) {
                for (const auto& target : targetIt.second) {
                    std::vector<std::vector<CrossPoint>> segments = { target };
                    for (const auto& splitIt : lines[j]) {
                        const auto& split = splitIt.second.begin();
                        const auto& coordIndex = j;
                        double segmentPosition = split[0][0].position2[coordIndex];
                        for (int segmentIndex = (int)segments.size() - 1; segmentIndex >= 0; --segmentIndex) {
                            auto& segment = segments[segmentIndex];
                            double fromPosition;
                            double toPosition;
                            size_t fromIndex;
                            size_t toIndex;
                            const auto& uv0 = segment[0].position2;
                            const auto& uv1 = segment[1].position2;
                            double distance = std::abs(uv0[coordIndex] - uv1[coordIndex]);
                            if (Double::isZero(distance))
                                continue;
                            if (uv0[coordIndex] < uv1[coordIndex]) {
                                fromPosition = uv0[coordIndex];
                                toPosition = uv1[coordIndex];
                                fromIndex = 0;
                                toIndex = 1;
                            } else {
                                fromPosition = uv1[coordIndex];
                                toPosition = uv0[coordIndex];
                                fromIndex = 1;
                                toIndex = 0;
                            }
                            if (segmentPosition < fromPosition || segmentPosition > toPosition)
                                continue;
                            double ratio = (segmentPosition - fromPosition) / distance;
                            //std::cerr << "Split at ratio:" << ratio << std::endl;
                            Vector3 position3 = segment[fromIndex].position3 * (1 - ratio) + segment[toIndex].position3 * ratio;
                            Vector2 position2 = segment[fromIndex].position2 * (1 - ratio) + segment[toIndex].position2 * ratio;
                            int integer = segment[toIndex].integer;
                            CrossPoint newFromPoint;
                            newFromPoint.position3 = position3;
                            newFromPoint.position2 = position2;
                            newFromPoint.integer = integer;
                            CrossPoint newToPoint = segment[toIndex];
                            segment[toIndex] = newFromPoint;
                            segments.push_back({ newFromPoint, newToPoint });
                        }
                    }
                    for (const auto& segment : segments) {
                        addConnection(addCrossPoint(segment[0].position3, segment[0].position2, triangleIndex),
                            addCrossPoint(segment[1].position3, segment[1].position2, triangleIndex),
                            triangleIndex, (int)i, targetIt.first);
                    }
                }
            }
        }
    }
}

void QuadExtractor::holdSingularLines(std::vector<Vector3>* crossPoints,
    std::vector<size_t>* sourceTriangles,
    std::vector<Vector2>* crossPointUvs,
    std::set<std::pair<size_t, size_t>>* connections)
{
    if (nullptr == m_singularVertices || m_singularVertices->empty())
        return;

    const size_t ringCount = 10;
    const size_t maxWalkSteps = 32;
    const double aheadCosineThreshold = std::cos(M_PI * 30.0 / 180.0);
    const double parallelCosineThreshold = 0.9;

    auto makeEdge = [](size_t first, size_t second) {
        return std::make_pair(std::min(first, second), std::max(first, second));
    };

    std::unordered_map<PositionKey, size_t, PositionKeyHash> crossPointMap;
    for (size_t i = 0; i < crossPoints->size(); ++i)
        crossPointMap.insert({ (*crossPoints)[i], i });

    std::unordered_map<size_t, std::unordered_set<size_t>> branchesOfPoint;
    for (const auto& connection : *connections) {
        branchesOfPoint[connection.first].insert(connection.second);
        branchesOfPoint[connection.second].insert(connection.first);
    }

    std::unordered_map<size_t, std::vector<size_t>> trianglesAroundVertex;
    for (size_t triangleIndex = 0; triangleIndex < m_triangles->size(); ++triangleIndex) {
        for (const auto& vertexIndex : (*m_triangles)[triangleIndex])
            trianglesAroundVertex[vertexIndex].push_back(triangleIndex);
    }
    // Which connections live on which triangle.  The cone walk below used to
    // scan every connection of the whole mesh to find the handful around one
    // singular point, which made this pass quadratic in the connection count.
    std::unordered_map<size_t, std::vector<std::pair<size_t, size_t>>> connectionsOfTriangle;
    for (const auto& connection : *connections) {
        const auto findInfo = m_connectionInfos.find(makeEdge(connection.first, connection.second));
        if (m_connectionInfos.end() == findInfo)
            continue;
        connectionsOfTriangle[findInfo->second.triangleIndex].push_back(connection);
    }

    struct Crossing {
        Vector3 position;
        std::pair<size_t, size_t> edge;
        size_t triangleIndex;
    };

    size_t addedConnections = 0;

    auto splitAt = [&](const Crossing& crossing) {
        auto findInfo = m_connectionInfos.find(crossing.edge);
        if (findInfo == m_connectionInfos.end())
            return std::numeric_limits<size_t>::max();
        const auto info = findInfo->second;
        auto insertResult = crossPointMap.insert({ PositionKey(crossing.position), crossPoints->size() });
        if (!insertResult.second)
            return insertResult.first->second;
        const size_t newPointIndex = crossPoints->size();
        crossPoints->push_back(crossing.position);
        sourceTriangles->push_back(info.triangleIndex);
        // The crossing sits on the edge it was found on, so its uv is the uv of
        // that edge taken at the same ratio the position was.
        crossPointUvs->push_back(uvOnSegment(*crossPoints, *crossPointUvs,
            crossing.edge.first, crossing.edge.second, crossing.position));
        connections->erase({ crossing.edge.first, crossing.edge.second });
        connections->erase({ crossing.edge.second, crossing.edge.first });
        m_connectionInfos.erase(crossing.edge);
        {
            auto& owners = connectionsOfTriangle[info.triangleIndex];
            owners.erase(std::remove(owners.begin(), owners.end(),
                             std::make_pair(crossing.edge.first, crossing.edge.second)),
                owners.end());
            owners.erase(std::remove(owners.begin(), owners.end(),
                             std::make_pair(crossing.edge.second, crossing.edge.first)),
                owners.end());
        }
        branchesOfPoint[crossing.edge.first].erase(crossing.edge.second);
        branchesOfPoint[crossing.edge.second].erase(crossing.edge.first);
        for (const auto& endpoint : { crossing.edge.first, crossing.edge.second }) {
            connections->insert({ endpoint, newPointIndex });
            m_connectionInfos.insert({ makeEdge(endpoint, newPointIndex), info });
            connectionsOfTriangle[info.triangleIndex].push_back({ endpoint, newPointIndex });
            branchesOfPoint[endpoint].insert(newPointIndex);
            branchesOfPoint[newPointIndex].insert(endpoint);
        }
        return newPointIndex;
    };

    auto addWalkConnection = [&](size_t fromPointIndex, size_t toPointIndex) {
        if (fromPointIndex == toPointIndex)
            return;
        auto edge = makeEdge(fromPointIndex, toPointIndex);
        if (m_connectionInfos.end() != m_connectionInfos.find(edge))
            return;
        connections->insert({ fromPointIndex, toPointIndex });
        ConnectionInfo info;
        info.triangleIndex = (*sourceTriangles)[toPointIndex];
        info.coordIndex = -1;
        info.integer = 0;
        m_connectionInfos.insert({ edge, info });
        connectionsOfTriangle[info.triangleIndex].push_back({ fromPointIndex, toPointIndex });
        m_addedConnections.insert(edge);
        branchesOfPoint[fromPointIndex].insert(toPointIndex);
        branchesOfPoint[toPointIndex].insert(fromPointIndex);
        ++addedConnections;
    };

    size_t starvedCones = 0;
    size_t walkedCones = 0;
    for (const auto& singularVertexIndex : *m_singularVertices) {
        if (singularVertexIndex >= m_vertices->size())
            continue;
        const auto& singularPosition = (*m_vertices)[singularVertexIndex];

        size_t singularPointIndex = std::numeric_limits<size_t>::max();
        {
            auto findCrossPoint = crossPointMap.find(PositionKey(singularPosition));
            if (findCrossPoint == crossPointMap.end())
                continue;
            singularPointIndex = findCrossPoint->second;
        }
        auto findBranches = branchesOfPoint.find(singularPointIndex);
        if (findBranches == branchesOfPoint.end() || 1 != findBranches->second.size())
            continue;
        const size_t comingFromPointIndex = *findBranches->second.begin();
        ++starvedCones;

        std::unordered_set<size_t> neighborTriangles;
        {
            std::unordered_set<size_t> ringVertices = { singularVertexIndex };
            for (size_t ring = 0; ring < ringCount; ++ring) {
                std::unordered_set<size_t> nextRingVertices;
                for (const auto& vertexIndex : ringVertices) {
                    auto findTriangles = trianglesAroundVertex.find(vertexIndex);
                    if (findTriangles == trianglesAroundVertex.end())
                        continue;
                    for (const auto& triangleIndex : findTriangles->second) {
                        neighborTriangles.insert(triangleIndex);
                        for (const auto& corner : (*m_triangles)[triangleIndex])
                            nextRingVertices.insert(corner);
                    }
                }
                ringVertices = std::move(nextRingVertices);
            }
        }
        if (neighborTriangles.empty())
            continue;

        std::unordered_map<std::pair<size_t, size_t>, ConnectionInfo, EdgePairHash> localEdges;
        double totalEdgeLength = 0.0;
        // Only the connections living on triangles of this cone's neighborhood can
        // take part, so the scan is limited to them instead of the whole mesh.
        for (const size_t triangleIndex : neighborTriangles) {
            const auto findConnections = connectionsOfTriangle.find(triangleIndex);
            if (connectionsOfTriangle.end() == findConnections)
                continue;
            for (const auto& connection : findConnections->second) {
                const auto edge = makeEdge(connection.first, connection.second);
                const auto findInfo = m_connectionInfos.find(edge);
                if (m_connectionInfos.end() == findInfo)
                    continue;
                if (!localEdges.insert({ edge, findInfo->second }).second)
                    continue;
                totalEdgeLength += ((*crossPoints)[edge.first] - (*crossPoints)[edge.second]).length();
            }
        }
        if (localEdges.size() < 3)
            continue;
        const double averageEdgeLength = totalEdgeLength / localEdges.size();
        if (Double::isZero(averageEdgeLength))
            continue;
        const double tolerance = 0.5 * averageEdgeLength;
        const double nearbyRadius = 12.0 * averageEdgeLength;

        Vector3 coneNormal;
        {
            auto findTriangles = trianglesAroundVertex.find(singularVertexIndex);
            if (findTriangles == trianglesAroundVertex.end())
                continue;
            for (const auto& triangleIndex : findTriangles->second) {
                const auto& triangle = (*m_triangles)[triangleIndex];
                coneNormal += Vector3::normal((*m_vertices)[triangle[0]],
                    (*m_vertices)[triangle[1]], (*m_vertices)[triangle[2]]);
            }
            coneNormal = coneNormal.normalized();
            if (coneNormal.isZero())
                continue;
        }
        Vector3 seedTail = (*crossPoints)[comingFromPointIndex];
        {
            int coordIndex = -1;
            int integer = 0;
            auto findInfo = m_connectionInfos.find(makeEdge(singularPointIndex, comingFromPointIndex));
            if (findInfo != m_connectionInfos.end()) {
                coordIndex = findInfo->second.coordIndex;
                integer = findInfo->second.integer;
            }
            size_t previous = singularPointIndex;
            size_t current = comingFromPointIndex;
            for (size_t back = 0; back < maxWalkSteps; ++back) {
                auto findBranches = branchesOfPoint.find(current);
                if (findBranches == branchesOfPoint.end())
                    break;
                if (findBranches->second.size() > 2)
                    break;
                size_t next = std::numeric_limits<size_t>::max();
                for (const auto& neighbor : findBranches->second) {
                    if (neighbor == previous)
                        continue;
                    auto findNextInfo = m_connectionInfos.find(makeEdge(current, neighbor));
                    if (findNextInfo == m_connectionInfos.end())
                        continue;
                    if (coordIndex >= 0
                        && (findNextInfo->second.coordIndex != coordIndex
                            || findNextInfo->second.integer != integer))
                        continue;
                    next = neighbor;
                    break;
                }
                if (std::numeric_limits<size_t>::max() == next)
                    break;
                previous = current;
                current = next;
            }
            seedTail = (*crossPoints)[current];
        }
        Vector3 seedDirection = singularPosition - seedTail;
        seedDirection = (seedDirection - coneNormal * Vector3::dotProduct(seedDirection, coneNormal)).normalized();
        if (seedDirection.isZero())
            continue;

        const std::unordered_set<size_t> behindPoints = { singularPointIndex, comingFromPointIndex };

        auto findNodeAhead = [&](const Vector3& position, const Vector3& direction) {
            size_t nearest = std::numeric_limits<size_t>::max();
            double nearestDistance = nearbyRadius;
            for (const auto& it : localEdges) {
                for (const auto& endpoint : { it.first.first, it.first.second }) {
                    if (behindPoints.end() != behindPoints.find(endpoint))
                        continue;
                    auto findBranches = branchesOfPoint.find(endpoint);
                    if (findBranches == branchesOfPoint.end() || findBranches->second.size() <= 2)
                        continue;
                    Vector3 offset = (*crossPoints)[endpoint] - position;
                    double distance = offset.length();
                    if (Double::isZero(distance) || distance >= nearestDistance)
                        continue;
                    if (Vector3::dotProduct(offset / distance, direction) < aheadCosineThreshold)
                        continue;
                    nearest = endpoint;
                    nearestDistance = distance;
                }
            }
            return nearest;
        };

        auto findCrossing = [&](const Vector3& position, const Vector3& direction,
                                double limitDistance, size_t alsoBlockedPoint,
                                Crossing* crossing) {
            bool found = false;
            double nearestDistance = limitDistance;
            for (const auto& it : localEdges) {
                bool blocked = false;
                for (const auto& endpoint : { it.first.first, it.first.second }) {
                    if (endpoint == alsoBlockedPoint
                        || behindPoints.end() != behindPoints.find(endpoint)) {
                        blocked = true;
                        break;
                    }
                }
                if (blocked)
                    continue;
                const auto& from = (*crossPoints)[it.first.first];
                const auto& to = (*crossPoints)[it.first.second];
                Vector3 edgeVector = to - from;
                if (std::abs(Vector3::dotProduct(direction, edgeVector.normalized())) > parallelCosineThreshold)
                    continue;
                Vector3 offset = from - position;
                double a = Vector3::dotProduct(edgeVector, edgeVector);
                double b = Vector3::dotProduct(direction, edgeVector);
                double c = Vector3::dotProduct(direction, offset);
                double d = Vector3::dotProduct(edgeVector, offset);
                double denominator = a - b * b;
                double edgeRatio = Double::isZero(denominator) ? 0.0 : (b * c - d) / denominator;
                if (edgeRatio < 0.0)
                    edgeRatio = 0.0;
                else if (edgeRatio > 1.0)
                    edgeRatio = 1.0;
                Vector3 pointOnEdge = from + edgeVector * edgeRatio;
                double distance = Vector3::dotProduct(pointOnEdge - position, direction);
                if (distance <= tolerance || distance >= nearestDistance)
                    continue;
                Vector3 pointOnRay = position + direction * distance;
                Vector3 miss = pointOnEdge - pointOnRay;
                const auto& missTriangle = (*m_triangles)[it.second.triangleIndex];
                Vector3 missNormal = Vector3::normal((*m_vertices)[missTriangle[0]],
                    (*m_vertices)[missTriangle[1]], (*m_vertices)[missTriangle[2]]);
                if ((miss - missNormal * Vector3::dotProduct(miss, missNormal)).length() > tolerance)
                    continue;
                *crossing = Crossing { pointOnEdge, it.first, it.second.triangleIndex };
                nearestDistance = distance;
                found = true;
            }
            return found;
        };

        std::vector<Crossing> path;
        size_t nodePointIndex = std::numeric_limits<size_t>::max();
        {
            Vector3 walkPosition = singularPosition;
            Vector3 walkDirection = seedDirection;
            for (size_t step = 0; step < maxWalkSteps; ++step) {
                double limitDistance = std::numeric_limits<double>::max();
                if (std::numeric_limits<size_t>::max() == nodePointIndex)
                    nodePointIndex = findNodeAhead(walkPosition, walkDirection);
                if (std::numeric_limits<size_t>::max() != nodePointIndex) {
                    Vector3 offset = (*crossPoints)[nodePointIndex] - walkPosition;
                    limitDistance = offset.length();
                    walkDirection = offset.normalized();
                }
                Crossing crossing {};
                if (!findCrossing(walkPosition, walkDirection, limitDistance, nodePointIndex,
                        &crossing)) {
                    break;
                }
                path.push_back(crossing);
                walkPosition = crossing.position;
                const auto& triangle = (*m_triangles)[crossing.triangleIndex];
                Vector3 triangleNormal = Vector3::normal((*m_vertices)[triangle[0]],
                    (*m_vertices)[triangle[1]], (*m_vertices)[triangle[2]]);
                Vector3 flattened = walkDirection - triangleNormal * Vector3::dotProduct(walkDirection, triangleNormal);
                if (!flattened.isZero())
                    walkDirection = flattened.normalized();
            }
        }
        if (std::numeric_limits<size_t>::max() == nodePointIndex)
            continue;

        size_t previousPointIndex = singularPointIndex;
        for (const auto& crossing : path) {
            size_t pointIndex = splitAt(crossing);
            if (std::numeric_limits<size_t>::max() == pointIndex)
                continue;
            addWalkConnection(previousPointIndex, pointIndex);
            previousPointIndex = pointIndex;
        }
        addWalkConnection(previousPointIndex, nodePointIndex);
        ++walkedCones;
    }

    Log::write(Log::Debug, "Hold singular lines walked " + std::to_string(walkedCones) + " of " + std::to_string(starvedCones) + " starved cone(s), added " + std::to_string(addedConnections) + " connection(s)");
}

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

size_t QuadExtractor::optimizeLocalTopology(size_t maximumOperations)
{
    // The twelve cleanup passes before this one each repair a single defect: a
    // triangle pair becomes a quad, a six edge face is cut in two.  None of them
    // can re-pair two faces whose *union* is worth changing, because the state
    // halfway through such a move - a pentagon next to a triangle becomes a
    // hexagon - scores worse than where it started, and a hill climb on one
    // energy never walks uphill to get there.  That is exactly why the earlier
    // prototype of this pass removed 0-3% of the leftovers: 85% of them are
    // pentagons, and every pentagon fix of this shape is such a two step move.
    //
    // So this pass scores the end state only.  For two faces sharing an edge the
    // union polygon is either kept as a single face or cut along any diagonal
    // that is not already an edge.  Moves that become reachable:
    //   pentagon + triangle -> two quads (a diagonal through the hexagon union)
    //   pentagon + pentagon -> two quads (a four + four cut of the octagon union)
    //   quad + quad -> quad + quad with the diagonals swapped, which only pays
    //                  off when it annihilates a valence five vertex against a
    //                  valence three one
    // Every result is checked for convexity, folding and planarity, so the
    // projection pass afterwards is not asked to undo a fold.

    if (m_remeshedPolygons.empty() || m_remeshedVertices.empty())
        return 0;

    const double valenceWeight = 0.25;
    const bool trace = nullptr != getenv("AR_TOPO_STATS");
    using Edge = std::pair<size_t, size_t>;
    const auto edgeOf = [](size_t a, size_t b) {
        return std::make_pair(std::min(a, b), std::max(a, b));
    };
    const auto faceEnergy = [](size_t size) {
        const double delta = (double)size - 4.0;
        return delta * delta;
    };
    // Corners around a vertex stand in for its valence: the two differ by a
    // constant on the boundary and only the change enters the energy.
    const auto valenceEnergy = [valenceWeight](size_t valence) {
        const double delta = (double)valence - 4.0;
        return valenceWeight * delta * delta;
    };

    std::unordered_map<Edge, std::vector<size_t>, CleanupEdgeHash> edgeFaces;
    edgeFaces.reserve(m_remeshedPolygons.size() * 2);
    std::vector<size_t> vertexValence;
    const auto buildIndex = [&]() {
        edgeFaces.clear();
        edgeFaces.reserve(m_remeshedPolygons.size() * 2);
        vertexValence.assign(m_remeshedVertices.size(), 0);
        for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
            const auto& face = m_remeshedPolygons[faceIndex];
            for (size_t i = 0; i < face.size(); ++i) {
                edgeFaces[edgeOf(face[i], face[(i + 1) % face.size()])].push_back(faceIndex);
                ++vertexValence[face[i]];
            }
        }
    };
    const auto dropFace = [&](size_t faceIndex) {
        const auto& face = m_remeshedPolygons[faceIndex];
        for (size_t i = 0; i < face.size(); ++i) {
            const auto found = edgeFaces.find(edgeOf(face[i], face[(i + 1) % face.size()]));
            if (edgeFaces.end() == found)
                continue;
            auto& owners = found->second;
            for (size_t k = 0; k < owners.size(); ++k) {
                if (owners[k] != faceIndex)
                    continue;
                owners.erase(owners.begin() + k);
                break;
            }
            if (owners.empty())
                edgeFaces.erase(found);
        }
        for (const size_t vertex : face) {
            if (vertex < vertexValence.size() && vertexValence[vertex] > 0)
                --vertexValence[vertex];
        }
    };
    const auto addFace = [&](size_t faceIndex) {
        const auto& face = m_remeshedPolygons[faceIndex];
        for (size_t i = 0; i < face.size(); ++i) {
            edgeFaces[edgeOf(face[i], face[(i + 1) % face.size()])].push_back(faceIndex);
            ++vertexValence[face[i]];
        }
    };

    // The union of the two faces, walked with the winding of the first one.  The
    // shared edge has to run a->b in f and b->a in g, otherwise the two faces are
    // wound the same way and there is no consistent union.
    std::vector<size_t> unionPolygon;
    const auto buildUnion = [&](size_t f, size_t g) {
        const auto& faceF = m_remeshedPolygons[f];
        const auto& faceG = m_remeshedPolygons[g];
        const size_t nf = faceF.size();
        const size_t ng = faceG.size();
        if (nf < 3 || ng < 3)
            return false;
        for (size_t i = 0; i < nf; ++i) {
            const size_t a = faceF[i];
            const size_t b = faceF[(i + 1) % nf];
            size_t gIndex = ng;
            for (size_t k = 0; k < ng; ++k) {
                if (faceG[k] == b && faceG[(k + 1) % ng] == a) {
                    gIndex = k;
                    break;
                }
            }
            if (gIndex == ng)
                continue;
            unionPolygon.clear();
            unionPolygon.reserve(nf + ng - 2);
            for (size_t k = 0; k < nf; ++k)
                unionPolygon.push_back(faceF[(i + 1 + k) % nf]);
            for (size_t k = 2; k < ng; ++k)
                unionPolygon.push_back(faceG[(gIndex + k) % ng]);
            if (unionPolygon.size() != nf + ng - 2)
                continue;
            return true;
        }
        return false;
    };

    // A face that is convex, not folded and close to planar.  A near straight
    // corner is refused: the projection turns such a sliver into a fold.
    const auto isValidFace = [&](const std::vector<size_t>& face) {
        const size_t count = face.size();
        if (count < 3)
            return false;
        {
            std::vector<size_t> sorted(face);
            std::sort(sorted.begin(), sorted.end());
            if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end())
                return false;
        }
        const Vector3 origin = m_remeshedVertices[face[0]];
        Vector3 normal;
        Vector3 center;
        double perimeter = 0.0;
        for (size_t i = 0; i < count; ++i) {
            const Vector3& current = m_remeshedVertices[face[i]];
            const Vector3& next = m_remeshedVertices[face[(i + 1) % count]];
            normal += Vector3::crossProduct(current - origin, next - origin);
            perimeter += (next - current).length();
            center += current;
        }
        center /= (double)count;
        const double normalLength = normal.length();
        const double averageEdge = perimeter / (double)count;
        if (!(normalLength > 1e-30) || !(averageEdge > 1e-30))
            return false;
        const Vector3 unitNormal = normal / normalLength;
        double minimumSine = 1.0;
        for (size_t i = 0; i < count; ++i) {
            const Vector3& previous = m_remeshedVertices[face[(i + count - 1) % count]];
            const Vector3& current = m_remeshedVertices[face[i]];
            const Vector3& next = m_remeshedVertices[face[(i + 1) % count]];
            const Vector3 incoming = current - previous;
            const Vector3 outgoing = next - current;
            const double scale = incoming.length() * outgoing.length();
            const Vector3 corner = Vector3::crossProduct(incoming, outgoing);
            if (Vector3::dotProduct(corner, unitNormal) <= 0.0)
                return false;
            if (scale > 0.0)
                minimumSine = std::min(minimumSine, corner.length() / scale);
        }
        if (minimumSine < 0.10)
            return false;
        double planarity = 0.0;
        for (size_t i = 0; i < count; ++i)
            planarity = std::max(planarity,
                std::fabs(Vector3::dotProduct(m_remeshedVertices[face[i]] - center, unitNormal)));
        return planarity <= averageEdge * 0.5;
    };

    // The pass never leaves the mesh with more non-quad faces than it found, and
    // when it cannot remove one it only reorganises quads: a diagonal swap that
    // trades a valence five vertex against a valence three one for two valence
    // fours.  Without that rule a pentagon next to a quad can be re-paired into
    // another pentagon and a quad over and over, which is churn, not progress.
    const auto acceptsMove = [](size_t nonQuadBefore, size_t nonQuadAfter, double delta) {
        if (delta >= -1e-9)
            return false;
        if (nonQuadAfter > nonQuadBefore)
            return false;
        if (nonQuadAfter == nonQuadBefore && nonQuadAfter > 0)
            return false;
        return true;
    };

    struct Move {
        double delta = 0.0;
        size_t kind = 0; // 0 keeps the union as one face, 1 cuts it in two
        size_t pairFace = 0;
        size_t first = 0;
        size_t second = 0;
    };
    std::vector<Move> candidates;
    std::vector<size_t> firstFace;
    std::vector<size_t> secondFace;
    std::vector<std::pair<size_t, int>> valenceDeltas;
    std::unordered_set<size_t> touchedVertices;

    buildIndex();

    if (trace) {
        std::map<size_t, size_t> sizeHistogram;
        for (const auto& face : m_remeshedPolygons)
            ++sizeHistogram[face.size()];
        std::string sizes;
        for (const auto& it : sizeHistogram)
            sizes += " " + std::to_string(it.first) + ":" + std::to_string(it.second);
        Log::write(Log::Debug, "[topo] before, faces by size:" + sizes);
        // Which re-pairings are even available: edge adjacent pairs where at
        // least one side is not a quad, keyed by the two face sizes.
        std::map<std::pair<size_t, size_t>, size_t> pairCensus;
        for (const auto& it : edgeFaces) {
            if (2 != it.second.size())
                continue;
            const size_t firstSize = m_remeshedPolygons[it.second[0]].size();
            const size_t secondSize = m_remeshedPolygons[it.second[1]].size();
            if (4 == firstSize && 4 == secondSize)
                continue;
            ++pairCensus[std::make_pair(std::min(firstSize, secondSize),
                std::max(firstSize, secondSize))];
        }
        std::string pairs;
        for (const auto& it : pairCensus)
            pairs += " " + std::to_string(it.first.first) + ":" + std::to_string(it.first.second) + "=" + std::to_string(it.second);
        Log::write(Log::Debug, "[topo] candidate pairs (small:large):" + pairs);
    }

    size_t mergeCount = 0;
    size_t splitCount = 0;
    size_t applied = 0;

    const auto addValenceDelta = [&](size_t vertex, int delta) {
        for (auto& it : valenceDeltas) {
            if (it.first != vertex)
                continue;
            it.second += delta;
            return;
        }
        valenceDeltas.emplace_back(vertex, delta);
    };
    const auto valenceDeltaEnergy = [&]() {
        double total = 0.0;
        for (const auto& it : valenceDeltas) {
            if (0 == it.second || it.first >= vertexValence.size())
                continue;
            const long long value = (long long)vertexValence[it.first] + it.second;
            if (value < 0)
                continue;
            total += valenceEnergy((size_t)value) - valenceEnergy(vertexValence[it.first]);
        }
        return total;
    };

    // One improvement for face f, if any of its edges has one.  Returns true when
    // an operation was applied, in which case the adjacency is already patched.
    const auto tryImprove = [&](size_t f) {
        const size_t faceSize = m_remeshedPolygons[f].size();
        if (faceSize < 3)
            return false;
        candidates.clear();
        const auto& faceF = m_remeshedPolygons[f];
        for (size_t i = 0; i < faceSize; ++i) {
            const auto ownersIt = edgeFaces.find(edgeOf(faceF[i], faceF[(i + 1) % faceSize]));
            if (edgeFaces.end() == ownersIt || 2 != ownersIt->second.size())
                continue;
            const size_t g = ownersIt->second[0] == f ? ownersIt->second[1] : ownersIt->second[0];
            if (g == f || g < f)
                continue;
            if (!buildUnion(f, g))
                continue;
            const size_t n = unionPolygon.size();
            if (n < 4 || n > 10)
                continue;
            {
                std::vector<size_t> sorted(unionPolygon);
                std::sort(sorted.begin(), sorted.end());
                if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end())
                    continue;
            }
            const size_t sharedFirst = unionPolygon[0];
            const size_t sharedSecond = unionPolygon[faceSize - 1];
            const size_t otherSize = m_remeshedPolygons[g].size();
            const double before = faceEnergy(faceSize) + faceEnergy(otherSize);
            const size_t nonQuadBefore = (4 == faceSize ? 0 : 1) + (4 == otherSize ? 0 : 1);

            if (n <= 8) {
                valenceDeltas.clear();
                addValenceDelta(sharedFirst, -1);
                addValenceDelta(sharedSecond, -1);
                Move move;
                move.kind = 0;
                move.pairFace = g;
                move.delta = faceEnergy(n) - before + valenceDeltaEnergy();
                if (acceptsMove(nonQuadBefore, 4 == n ? 0 : 1, move.delta))
                    candidates.push_back(move);
            }
            for (size_t p = 0; p + 2 < n; ++p) {
                for (size_t q = p + 2; q < n; ++q) {
                    const size_t firstSize = q - p + 1;
                    const size_t secondSize = n - firstSize + 2;
                    if (firstSize < 3 || secondSize < 3)
                        continue;
                    // Re-adding the edge the two faces already share is not a move
                    if (edgeFaces.end() != edgeFaces.find(edgeOf(unionPolygon[p], unionPolygon[q])))
                        continue;
                    valenceDeltas.clear();
                    addValenceDelta(sharedFirst, -1);
                    addValenceDelta(sharedSecond, -1);
                    addValenceDelta(unionPolygon[p], 1);
                    addValenceDelta(unionPolygon[q], 1);
                    Move move;
                    move.kind = 1;
                    move.pairFace = g;
                    move.first = p;
                    move.second = q;
                    move.delta = faceEnergy(firstSize) + faceEnergy(secondSize) - before
                        + valenceDeltaEnergy();
                    if (acceptsMove(nonQuadBefore, (4 == firstSize ? 0 : 1) + (4 == secondSize ? 0 : 1),
                            move.delta))
                        candidates.push_back(move);
                }
            }
        }
        if (candidates.empty())
            return false;
        std::sort(candidates.begin(), candidates.end(), [](const Move& left, const Move& right) {
            if (left.delta != right.delta)
                return left.delta < right.delta;
            if (left.kind != right.kind)
                return left.kind < right.kind;
            if (left.pairFace != right.pairFace)
                return left.pairFace < right.pairFace;
            return left.first < right.first;
        });

        // The cheapest move whose result is geometrically sound wins; a rejected
        // candidate means the next one down the list is tried
        for (size_t k = 0; k < candidates.size() && k < 8; ++k) {
            const Move move = candidates[k];
            const size_t g = move.pairFace;
            if (g >= m_remeshedPolygons.size() || m_remeshedPolygons[g].size() < 3)
                continue;
            if (!buildUnion(f, g))
                continue;
            if (0 == move.kind) {
                if (!isValidFace(unionPolygon))
                    continue;
                const std::vector<size_t> merged = unionPolygon;
                const size_t mergedFrom = m_remeshedPolygons[f].size() + m_remeshedPolygons[g].size();
                dropFace(f);
                dropFace(g);
                m_remeshedPolygons[f] = merged;
                m_remeshedPolygons[g].clear();
                addFace(f);
                for (const size_t vertex : merged)
                    touchedVertices.insert(vertex);
                ++mergeCount;
                if (trace)
                    Log::write(Log::Debug, "[topo] merge " + std::to_string(mergedFrom) + " -> " + std::to_string(merged.size()));
                return true;
            }
            const size_t n = unionPolygon.size();
            firstFace.assign(unionPolygon.begin() + move.first,
                unionPolygon.begin() + move.second + 1);
            secondFace.clear();
            for (size_t m = move.second; m < n; ++m)
                secondFace.push_back(unionPolygon[m]);
            for (size_t m = 0; m <= move.first; ++m)
                secondFace.push_back(unionPolygon[m]);
            if (!isValidFace(firstFace) || !isValidFace(secondFace))
                continue;
            dropFace(f);
            dropFace(g);
            m_remeshedPolygons[f] = firstFace;
            m_remeshedPolygons[g] = secondFace;
            addFace(f);
            addFace(g);
            for (const size_t vertex : firstFace)
                touchedVertices.insert(vertex);
            for (const size_t vertex : secondFace)
                touchedVertices.insert(vertex);
            ++splitCount;
            if (trace)
                Log::write(Log::Debug, "[topo] split " + std::to_string(n) + " -> " + std::to_string(firstFace.size()) + "+" + std::to_string(secondFace.size()));
            return true;
        }
        return false;
    };

    for (size_t round = 0; round < 8 && applied < maximumOperations; ++round) {
        bool changed = false;
        for (size_t f = 0; f < m_remeshedPolygons.size() && applied < maximumOperations; ++f) {
            for (size_t attempt = 0; attempt < 4; ++attempt) {
                if (!tryImprove(f))
                    break;
                ++applied;
                changed = true;
            }
        }
        if (!changed)
            break;
    }

    m_remeshedPolygons.erase(std::remove_if(m_remeshedPolygons.begin(),
                                 m_remeshedPolygons.end(),
                                 [](const std::vector<size_t>& face) { return face.empty(); }),
        m_remeshedPolygons.end());

    if (trace) {
        std::map<size_t, size_t> sizeHistogram;
        for (const auto& face : m_remeshedPolygons)
            ++sizeHistogram[face.size()];
        std::string sizes;
        for (const auto& it : sizeHistogram)
            sizes += " " + std::to_string(it.first) + ":" + std::to_string(it.second);
        Log::write(Log::Debug, "[topo] applied merges:" + std::to_string(mergeCount) + " splits:" + std::to_string(splitCount) + ", faces by size now:" + sizes);
    }

    // Pull the rewired patches back onto the source surface, the way every other
    // cleanup pass ends
    if (!touchedVertices.empty())
        smoothAroundVertices(touchedVertices, 3, 5);

    return applied;
}

size_t QuadExtractor::requadrangulateNonQuadPatches(size_t maximumPatches)
{
    // The two face re-pairing above is provably unable to remove a pentagon that
    // is surrounded by quads: re-pairing the union of k faces keeps the sum of
    // their corner counts, so pentagon + quad (nine corners) can only become
    // 4+5 or 3+6, and the only pairs that reach two quads are 3+5 and 3+3.  A
    // census of the extraction output shows that is exactly the rare case
    // (head_clean: 1718 pentagon/quad adjacencies against 8 pentagon/triangle
    // ones), which is why the earlier passes and the re-pairing measured 0-3%.
    //
    // The freedom a patch has and a pair does not is that the *interior* vertices
    // of the patch may be dropped.  Cut out a small disk around a non-quad, keep
    // its boundary loop, and the loop can be quadrangulated by diagonals alone as
    // long as it has an even number of corners; the corner deficit that made the
    // pentagon a pentagon disappears with the interior vertex.  A ten corner ring
    // around a pentagon becomes four quads, and the projection pass afterwards
    // pulls those quads back onto the source surface.

    if (m_remeshedPolygons.empty() || m_remeshedVertices.empty())
        return 0;

    const bool trace = nullptr != getenv("AR_TOPO_STATS");
    using Edge = std::pair<size_t, size_t>;
    const auto edgeOf = [](size_t a, size_t b) {
        return std::make_pair(std::min(a, b), std::max(a, b));
    };
    const double invalidCost = 1e18;
    // Edges the patch boundary owns.  A quadrangulation may use those, and it may
    // introduce new diagonals, but it must never reuse an edge that already exists
    // somewhere else: that edge would gain a third owner and turn non-manifold.
    std::unordered_set<Edge, CleanupEdgeHash> patchBoundaryEdges;
    // Edges that live entirely inside the patch.  They disappear with the patch
    // faces, so a quadrangulation may recreate them freely
    std::unordered_set<Edge, CleanupEdgeHash> patchInteriorEdges;
    // Every edge of the patch faces, used to tell whether a boundary vertex keeps
    // enough of its edges to stay a proper mesh vertex
    std::unordered_set<Edge, CleanupEdgeHash> patchEdgeSet;
    // Edge to owning face index; rebuilt after every applied patch
    std::unordered_map<Edge, std::vector<size_t>, CleanupEdgeHash> edgeFaces;
    edgeFaces.reserve(m_remeshedPolygons.size() * 2);
    // How far a patch quad may lean before it is refused.  The projection pass
    // that follows pulls the new quads onto the source surface, so a patch quad
    // may be less flat than a face the extractor created from scratch.
    static const double planarityLimit = []() {
        const char* value = getenv("AR_PATCH_PLANARITY");
        return nullptr != value ? atof(value) : 0.5;
    }();
    static const double sineLimit = []() {
        const char* value = getenv("AR_PATCH_SINE");
        return nullptr != value ? atof(value) : 0.05;
    }();
    // Interior-vertex-assisted quadrangulation: put a new point in the middle of a
    // patch polygon and fan len/2 quads around it, instead of spanning the polygon
    // with chords.  Chords are what made the boundary-only version fail: they have
    // to cross the curved middle of the patch (poor planarity) and they can coincide
    // with an edge that survives outside the patch (non-manifold).
    static const bool fanEnabled = []() {
        const char* value = getenv("AR_PATCH_FAN");
        return nullptr != value ? 0 != atoi(value) : true;
    }();
    // A fan centre of valence four costs nothing, valence three or five is a new
    // singularity: (len/2 - 4)^2 is what the re-pairing energy uses as well
    // A centre fan with more than six corners makes a valence 6+ centre, which is a
    // worse defect than the pentagon it removed, so large polygons have to be split
    // by a chord first
    static const size_t fanMaxCorners = []() {
        const char* value = getenv("AR_PATCH_FAN_MAX");
        return nullptr != value ? (size_t)atoi(value) : (size_t)12;
    }();
    static const double fanValenceWeight = []() {
        const char* value = getenv("AR_PATCH_VALENCE");
        return nullptr != value ? atof(value) : 0.5;
    }();
    // How much reflex a patch quad may have.  Patch boundaries follow the mesh
    // structure, not a nice curve, so demanding strict convexity of every resulting
    // quad rejects most patches.  The projection pass relaxes a mild reflex corner
    // afterwards; a deep fold stays refused.
    static const double reflexAllowance = []() {
        const char* value = getenv("AR_PATCH_REFLEX");
        return nullptr != value ? atof(value) : 0.8;
    }();
    // A patch replacement must not leave a boundary vertex with fewer edges than
    // this; zero disables the check
    // Keeps the old behaviour of rebuilding the whole edge index after every
    // applied patch.  The incremental path is exact by construction, but this
    // switch exists so the two can be compared bit for bit
    static const bool rebuildIndexPerPatch = []() {
        const char* value = getenv("AR_PATCH_REBUILD");
        return nullptr != value && 0 != atoi(value);
    }();
    static const size_t minimumVertexValence = []() {
        const char* value = getenv("AR_PATCH_VALENCE_FLOOR");
        return nullptr != value ? (size_t)atoi(value) : (size_t)3;
    }();

    // The same geometric test the re-pairing uses: convex, not folded, close to
    // planar.  Its result doubles as the quality term, so a patch that could be
    // quadrangulated in several ways prefers the rounder one.
    // Which geometric test refuses a candidate quad, counted for the report
    size_t rejectDuplicate = 0;
    size_t rejectEdge = 0;
    size_t rejectNormal = 0;
    size_t rejectReflex = 0;
    size_t rejectSine = 0;
    size_t rejectPlanarity = 0;
    const auto quadCost = [&](size_t a, size_t b, size_t c, size_t d) {
        const std::vector<size_t> face { a, b, c, d };
        for (size_t i = 0; i < 4; ++i)
            for (size_t j = i + 1; j < 4; ++j)
                if (face[i] == face[j]) {
                    ++rejectDuplicate;
                    return invalidCost;
                }
        // Every edge the new quad would own has to be either new, on the patch
        // boundary, or an edge the patch is about to delete.  Reusing an edge
        // that survives outside the patch would give it a third owner
        const auto reusable = [&](size_t u, size_t v) {
            const Edge key = edgeOf(u, v);
            if (edgeFaces.end() == edgeFaces.find(key))
                return true;
            return patchBoundaryEdges.end() != patchBoundaryEdges.find(key)
                || patchInteriorEdges.end() != patchInteriorEdges.find(key);
        };
        const size_t ring[4] { a, b, c, d };
        for (size_t i = 0; i < 4; ++i)
            if (!reusable(ring[i], ring[(i + 1) % 4])) {
                ++rejectEdge;
                return invalidCost;
            }
        if (!reusable(a, c) || !reusable(b, d)) {
            ++rejectEdge;
            return invalidCost;
        }
        const Vector3& p0 = m_remeshedVertices[a];
        const Vector3& p1 = m_remeshedVertices[b];
        const Vector3& p2 = m_remeshedVertices[c];
        const Vector3& p3 = m_remeshedVertices[d];
        Vector3 normal;
        normal += Vector3::crossProduct(p1 - p0, p2 - p0);
        normal += Vector3::crossProduct(p2 - p0, p3 - p0);
        const double normalLength = normal.length();
        if (!(normalLength > 1e-30)) {
            ++rejectNormal;
            return invalidCost;
        }
        const Vector3 unitNormal = normal / normalLength;
        const Vector3 corners[4] { p0, p1, p2, p3 };
        double minimumSine = 1.0;
        double perimeter = 0.0;
        double reflexCost = 0.0;
        for (size_t i = 0; i < 4; ++i) {
            const Vector3& previous = corners[(i + 3) % 4];
            const Vector3& current = corners[i];
            const Vector3& next = corners[(i + 1) % 4];
            const Vector3 incoming = current - previous;
            const Vector3 outgoing = next - current;
            perimeter += outgoing.length();
            const double scale = incoming.length() * outgoing.length();
            const Vector3 corner = Vector3::crossProduct(incoming, outgoing);
            const double cornerLength = corner.length();
            const double reflex = cornerLength > 0.0
                ? -Vector3::dotProduct(corner, unitNormal) / cornerLength
                : 0.0;
            if (reflex > reflexAllowance) {
                ++rejectReflex;
                return invalidCost;
            }
            if (reflex > 0.0)
                reflexCost += reflex;
            if (scale > 0.0)
                minimumSine = std::min(minimumSine, cornerLength / scale);
        }
        const double averageEdge = perimeter * 0.25;
        if (!(averageEdge > 1e-30) || minimumSine < sineLimit) {
            ++rejectSine;
            return invalidCost;
        }
        // A quad whose area is a hundredth of its own edge square is a sliver: it
        // passes the corner test but shows up as a degenerate face downstream
        if (0.5 * normalLength < 0.01 * averageEdge * averageEdge) {
            ++rejectSine;
            return invalidCost;
        }
        const Vector3 center = (p0 + p1 + p2 + p3) * 0.25;
        double planarity = 0.0;
        for (size_t i = 0; i < 4; ++i)
            planarity = std::max(planarity,
                std::fabs(Vector3::dotProduct(corners[i] - center, unitNormal)));
        if (planarity > averageEdge * planarityLimit) {
            ++rejectPlanarity;
            return invalidCost;
        }
        // Round, near square quads cost less than slivers, and a reflex corner is
        // paid for on top so a straight version of the same patch still wins
        return (1.0 - minimumSine) + planarity / averageEdge + 4.0 * reflexCost;
    };

    std::vector<size_t> vertexValence;
    const auto buildIndex = [&]() {
        edgeFaces.clear();
        edgeFaces.reserve(m_remeshedPolygons.size() * 2);
        for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
            const auto& face = m_remeshedPolygons[faceIndex];
            for (size_t i = 0; i < face.size(); ++i)
                edgeFaces[edgeOf(face[i], face[(i + 1) % face.size()])].push_back(faceIndex);
        }
        vertexValence.assign(m_remeshedVertices.size(), 0);
        for (const auto& it : edgeFaces) {
            ++vertexValence[it.first.first];
            ++vertexValence[it.first.second];
        }
    };
    // Patching a face set only touches the edges of those faces and of the quads
    // that replace them, so the index is patched in place.  Rebuilding it once per
    // applied patch was a full sweep of the mesh per patch (161 patches on a 100k
    // target meant 64 million edge insertions).
    // Valence counts *distinct* incident edges, so an edge only counts when it
    // appears in the mesh and stops counting only when its last owner is gone.
    // Counting per face would double count every interior edge.
    const auto indexDropFace = [&](size_t faceIndex) {
        const auto& face = m_remeshedPolygons[faceIndex];
        for (size_t i = 0; i < face.size(); ++i) {
            const auto found = edgeFaces.find(edgeOf(face[i], face[(i + 1) % face.size()]));
            if (edgeFaces.end() == found)
                continue;
            auto& owners = found->second;
            for (size_t k = 0; k < owners.size(); ++k) {
                if (owners[k] != faceIndex)
                    continue;
                owners.erase(owners.begin() + k);
                break;
            }
            if (!owners.empty())
                continue;
            const std::pair<size_t, size_t> key = found->first;
            edgeFaces.erase(found);
            for (const size_t vertex : { key.first, key.second }) {
                if (vertex < vertexValence.size() && vertexValence[vertex] > 0)
                    --vertexValence[vertex];
            }
        }
    };
    const auto indexAddFace = [&](size_t faceIndex) {
        const auto& face = m_remeshedPolygons[faceIndex];
        for (size_t i = 0; i < face.size(); ++i) {
            const std::pair<size_t, size_t> key = edgeOf(face[i], face[(i + 1) % face.size()]);
            const bool isNewEdge = edgeFaces.end() == edgeFaces.find(key);
            edgeFaces[key].push_back(faceIndex);
            if (!isNewEdge)
                continue;
            for (const size_t vertex : { key.first, key.second }) {
                if (vertex >= vertexValence.size())
                    vertexValence.resize(vertex + 1, 0);
                ++vertexValence[vertex];
            }
        }
    };

    static const size_t maximumPatchFaces = []() {
        const char* value = getenv("AR_PATCH_FACES");
        return nullptr != value ? (size_t)atoi(value) : (size_t)20;
    }();
    static const size_t maximumBoundaryCorners = []() {
        const char* value = getenv("AR_PATCH_CORNERS");
        return nullptr != value ? (size_t)atoi(value) : (size_t)22;
    }();
    std::vector<size_t> patchFaces;
    std::vector<size_t> grownFaces;
    std::vector<char> inPatch;
    std::vector<size_t> boundaryLoop;
    std::vector<size_t> touchedVertices;
    size_t applied = 0;
    size_t attempts = 0;
    size_t oddBoundary = 0;
    size_t geometryRejected = 0;
    size_t valenceRejected = 0;
    size_t convexLoops = 0;
    size_t concaveGrowth = 0;

    // Concave corners of the projected boundary, worst first.  Every quad has to
    // cover the boundary edges at a concave corner and such a quad is concave
    // itself, which is what the geometry test refuses: 88% of all quad refusals
    // are reflex ones.  Growing the patch *at those corners* is the way to hand
    // the quadrangulation a boundary it can satisfy.
    std::vector<std::pair<double, size_t>> reflexCorners;
    const auto collectReflexCorners = [&]() {
        const size_t count = boundaryLoop.size();
        if (count < 4)
            return;
        const Vector3 origin = m_remeshedVertices[boundaryLoop[0]];
        Vector3 normal;
        Vector3 center;
        for (size_t i = 0; i < count; ++i) {
            const Vector3& current = m_remeshedVertices[boundaryLoop[i]];
            const Vector3& next = m_remeshedVertices[boundaryLoop[(i + 1) % count]];
            normal += Vector3::crossProduct(current - origin, next - origin);
            center += current;
        }
        center /= (double)count;
        const double normalLength = normal.length();
        if (!(normalLength > 1e-30))
            return;
        const Vector3 unitNormal = normal / normalLength;
        const Vector3 reference = m_remeshedVertices[boundaryLoop[1]] - origin;
        if (!(reference.length() > 1e-30))
            return;
        const Vector3 tangent = reference.normalized();
        const Vector3 bitangent = Vector3::crossProduct(unitNormal, tangent);
        std::vector<Vector2> flat(count);
        for (size_t i = 0; i < count; ++i) {
            const Vector3 offset = m_remeshedVertices[boundaryLoop[i]] - center;
            flat[i] = Vector2(Vector3::dotProduct(offset, tangent),
                Vector3::dotProduct(offset, bitangent));
        }
        double twiceArea = 0.0;
        for (size_t i = 0; i < count; ++i) {
            const Vector2& current = flat[i];
            const Vector2& next = flat[(i + 1) % count];
            twiceArea += current.x() * next.y() - next.x() * current.y();
        }
        const double orientation = twiceArea >= 0.0 ? 1.0 : -1.0;
        for (size_t i = 0; i < count; ++i) {
            const Vector2& previous = flat[(i + count - 1) % count];
            const Vector2& current = flat[i];
            const Vector2& next = flat[(i + 1) % count];
            const Vector2 incoming = current - previous;
            const Vector2 outgoing = next - current;
            const double scale = incoming.length() * outgoing.length();
            if (!(scale > 1e-30))
                continue;
            const double turn = incoming.x() * outgoing.y() - incoming.y() * outgoing.x();
            const double sine = orientation * turn / scale;
            if (sine < -1e-6)
                reflexCorners.emplace_back(-sine, i);
        }
        std::sort(reflexCorners.begin(), reflexCorners.end(),
            [](const std::pair<double, size_t>& left, const std::pair<double, size_t>& right) {
                return left.first > right.first;
            });
    };

    // Corners that make the patch fail, worst first: concave corners (the quads
    // covering them are concave, which the geometry test refuses) and boundary
    // vertices already at valence three, because replacing a patch costs every
    // boundary corner one valence and those would drop to two.
    std::vector<std::pair<double, size_t>> problemCorners;
    const auto collectProblemCorners = [&]() {
        problemCorners = reflexCorners;
        for (size_t i = 0; i < boundaryLoop.size(); ++i) {
            const size_t vertex = boundaryLoop[i];
            const size_t valence = vertex < vertexValence.size() ? vertexValence[vertex] : 4;
            if (valence > 3)
                continue;
            problemCorners.emplace_back(10.0 + (3.0 - (double)valence), i);
        }
        std::sort(problemCorners.begin(), problemCorners.end(),
            [](const std::pair<double, size_t>& left, const std::pair<double, size_t>& right) {
                return left.first > right.first;
            });
    };

    buildIndex();
    inPatch.assign(m_remeshedPolygons.size(), 0);

    for (size_t seed = 0; seed < m_remeshedPolygons.size() && applied < maximumPatches; ++seed) {
        if (4 == m_remeshedPolygons[seed].size() || m_remeshedPolygons[seed].empty())
            continue;
        patchFaces.assign(1, seed);
        inPatch[seed] = 1;
        bool solved = false;
        for (size_t grow = 0; grow < 8 && !solved; ++grow) {
            if (patchFaces.size() > maximumPatchFaces)
                break;
            // Boundary of the patch: directed corners whose opposite is missing
            // inside the patch.  A single closed loop is required, otherwise the
            // patch is not a disk and cannot be quadrangulated as one.
            std::unordered_map<size_t, size_t> next;
            bool loopValid = true;
            for (const size_t faceIndex : patchFaces) {
                if (!loopValid)
                    break;
                const auto& face = m_remeshedPolygons[faceIndex];
                for (size_t i = 0; i < face.size(); ++i) {
                    const size_t a = face[i];
                    const size_t b = face[(i + 1) % face.size()];
                    const auto ownersIt = edgeFaces.find(edgeOf(a, b));
                    if (edgeFaces.end() == ownersIt || 2 != ownersIt->second.size()) {
                        // A non-manifold edge or an open boundary edge would leave a
                        // crack when the patch faces are replaced
                        loopValid = false;
                        break;
                    }
                    size_t insideCount = 0;
                    for (const size_t owner : ownersIt->second)
                        if (inPatch[owner])
                            ++insideCount;
                    if (2 == insideCount) {
                        patchInteriorEdges.insert(edgeOf(a, b));
                        continue; // interior edge of the patch
                    }
                    if (1 != insideCount) {
                        loopValid = false;
                        break;
                    }
                    if (next.end() != next.find(a)) {
                        // The boundary touches itself here; quadrangulating it would
                        // produce a non-manifold corner
                        loopValid = false;
                        break;
                    }
                    next[a] = b;
                }
            }
            patchBoundaryEdges.clear();
            patchInteriorEdges.clear();
            patchEdgeSet.clear();
            for (const size_t faceIndex : patchFaces) {
                const auto& face = m_remeshedPolygons[faceIndex];
                for (size_t i = 0; i < face.size(); ++i)
                    patchEdgeSet.insert(edgeOf(face[i], face[(i + 1) % face.size()]));
            }
            if (loopValid && !next.empty()) {
                for (const auto& it : next)
                    patchBoundaryEdges.insert(edgeOf(it.first, it.second));
                boundaryLoop.clear();
                const size_t start = next.begin()->first;
                size_t current = start;
                for (size_t step = 0; step <= next.size(); ++step) {
                    boundaryLoop.push_back(current);
                    const auto found = next.find(current);
                    if (next.end() == found) {
                        loopValid = false;
                        break;
                    }
                    current = found->second;
                    if (current == start)
                        break;
                }
                // The walk has to close exactly once, visit every boundary vertex
                // and leave no boundary corner behind
                if (loopValid
                    && (boundaryLoop.size() != next.size() || current != start))
                    loopValid = false;
            } else {
                loopValid = false;
            }

            // Concave corners of the projected boundary.  Every quad has to cover
            // the boundary edges at a concave corner, and such a quad is concave
            // itself, which is what the geometry test refuses: 88% of all refusals
            // are reflex ones.  Growing the patch *at those corners* is the only way
            // to give the quadrangulation a boundary it can actually satisfy.
            reflexCorners.clear();
            problemCorners.clear();
            if (loopValid) {
                collectReflexCorners();
                collectProblemCorners();
            }
            if (loopValid) {
                const size_t corners = boundaryLoop.size();
                ++attempts;
                if (reflexCorners.empty())
                    ++convexLoops;
                if (0 != corners % 2 || corners > maximumBoundaryCorners)
                    ++oddBoundary;
                if (corners >= 4 && corners <= maximumBoundaryCorners && 0 == corners % 2) {
                    // A chord splits an even cycle of length L into two even cycles
                    // of length d+1 and L-d+1, and a cycle of four corners is one
                    // quad.  The sub-polygons are carried as corner lists instead of
                    // (start, length) offsets: once a chord's second side wraps past
                    // the original start, the offsets no longer describe a
                    // contiguous arc of the global loop, which silently produced
                    // quads that reused corners the sub-polygon did not own and left
                    // the patch boundary partly uncovered.
                    std::vector<std::vector<size_t>> bestQuads;
                    double bestTotal = invalidCost;
                    // Sub-polygons are contiguous arcs of the boundary loop, so the
                    // same arc is reached through many different split orders.  Without
                    // this memo the search is exponential in the corner count (28
                    // corners took 58 s); with it every arc is solved once.
                    std::unordered_map<uint64_t,
                        std::pair<double, std::vector<std::vector<size_t>>>>
                        polygonMemo;
                    const auto polygonKey = [](const std::vector<size_t>& polygon) {
                        uint64_t hash = 1469598103934665603ull;
                        for (const size_t vertex : polygon) {
                            hash ^= (uint64_t)vertex + 0x9e3779b97f4a7c15ull;
                            hash *= 1099511628211ull;
                            hash ^= hash >> 29;
                        }
                        hash ^= (uint64_t)polygon.size();
                        return hash;
                    };
                    std::function<double(const std::vector<size_t>&,
                        std::vector<std::vector<size_t>>&)>
                        solvePolygon
                        = [&](const std::vector<size_t>& polygon,
                              std::vector<std::vector<size_t>>& out) -> double {
                        const size_t length = polygon.size();
                        const uint64_t key = polygonKey(polygon);
                        const auto memoIt = polygonMemo.find(key);
                        if (polygonMemo.end() != memoIt) {
                            out.insert(out.end(), memoIt->second.second.begin(),
                                memoIt->second.second.end());
                            return memoIt->second.first;
                        }
                        if (4 == length) {
                            const double cost = quadCost(polygon[0], polygon[1], polygon[2],
                                polygon[3]);
                            if (cost < invalidCost)
                                out.push_back(polygon);
                            return cost;
                        }
                        double best = invalidCost;
                        std::vector<std::vector<size_t>> bestHere;
                        for (size_t split = 3; split + 3 <= length; split += 2) {
                            std::vector<size_t> first(polygon.begin(),
                                polygon.begin() + (std::ptrdiff_t)split + 1);
                            std::vector<size_t> second(
                                polygon.begin() + (std::ptrdiff_t)split, polygon.end());
                            second.push_back(polygon[0]);
                            std::vector<std::vector<size_t>> firstQuads;
                            std::vector<std::vector<size_t>> secondQuads;
                            const double firstCost = solvePolygon(first, firstQuads);
                            if (firstCost >= invalidCost)
                                continue;
                            const double secondCost = solvePolygon(second, secondQuads);
                            if (secondCost >= invalidCost)
                                continue;
                            if (firstCost + secondCost < best) {
                                best = firstCost + secondCost;
                                bestHere = firstQuads;
                                bestHere.insert(bestHere.end(), secondQuads.begin(),
                                    secondQuads.end());
                            }
                        }
                        // Interior-vertex option: one new point in the middle of this
                        // polygon and len/2 quads fanned around it.  Every quad then
                        // spans two boundary edges and one radial edge, so nothing has
                        // to cut across the patch and no chord can hit an edge that
                        // survives outside it.  A centre of valence four is free,
                        // valence three or five is a new singularity and is paid for.
                        if (fanEnabled && length >= 6 && length <= fanMaxCorners && 0 == length % 2) {
                            Vector3 center;
                            Vector2 centerUv;
                            for (const size_t vertex : polygon) {
                                center += m_remeshedVertices[vertex];
                                centerUv = centerUv + remeshedVertexUv(vertex);
                            }
                            center /= (double)length;
                            centerUv = centerUv * (1.0 / (double)length);
                            double radius = 0.0;
                            for (size_t i = 0; i < length; ++i) {
                                const Vector3 edge
                                    = m_remeshedVertices[polygon[(i + 1) % length]]
                                    - m_remeshedVertices[polygon[i]];
                                radius = std::max(radius, edge.length());
                            }
                            Vector3 projected;
                            if (radius > 0.0
                                && projectPointToSource(center, radius * 2.0, &projected))
                                center = projected;
                            m_remeshedVertices.push_back(center);
                            // A fan centre is the average of the polygon it fans
                            pushRemeshedVertexUv(centerUv);
                            const size_t centerVertex = m_remeshedVertices.size() - 1;
                            const double centerValence = (double)(length / 2);
                            double fanCost = fanValenceWeight
                                * (centerValence - 4.0) * (centerValence - 4.0);
                            std::vector<std::vector<size_t>> fanQuads;
                            fanQuads.reserve(length / 2);
                            for (size_t i = 0; i < length; i += 2) {
                                const double cost = quadCost(centerVertex, polygon[i],
                                    polygon[(i + 1) % length], polygon[(i + 2) % length]);
                                if (cost >= invalidCost) {
                                    fanCost = invalidCost;
                                    break;
                                }
                                fanCost += cost;
                                fanQuads.push_back({ centerVertex, polygon[i],
                                    polygon[(i + 1) % length], polygon[(i + 2) % length] });
                            }
                            if (fanCost < invalidCost && fanCost < best
                                && fanQuads.size() * 4 == length * 2) {
                                best = fanCost;
                                bestHere = std::move(fanQuads);
                            } else {
                                m_remeshedVertices.pop_back();
                                dropRemeshedVertexUv();
                            }
                        }
                        if (best < invalidCost)
                            out.insert(out.end(), bestHere.begin(), bestHere.end());
                        polygonMemo.emplace(key, std::make_pair(best, bestHere));
                        return best;
                    };
                    const size_t vertexCountBefore = m_remeshedVertices.size();
                    {
                        std::vector<std::vector<size_t>> quads;
                        bestTotal = solvePolygon(boundaryLoop, quads);
                        bestQuads = std::move(quads);
                        if (bestTotal >= invalidCost) {
                            // Fan centres allocated by the rejected search are not
                            // referenced by anything
                            m_remeshedVertices.resize(vertexCountBefore);
                            truncateRemeshedVertexUvs(vertexCountBefore);
                        }
                    }

                    if (bestTotal < invalidCost) {
                        // Replacing the patch drops every patch edge that the new
                        // quads do not recreate.  A boundary vertex that loses all
                        // but its two loop edges ends up valence two, a degenerate
                        // corner, so such a solution is refused here instead of
                        // being handed to the later passes to undo.
                        bool valenceKept = true;
                        if (minimumVertexValence > 0) {
                            std::unordered_map<size_t, size_t> patchDegree;
                            for (const auto& edge : patchEdgeSet) {
                                ++patchDegree[edge.first];
                                ++patchDegree[edge.second];
                            }
                            std::unordered_map<size_t, std::unordered_set<size_t>> keptNeighbors;
                            for (const auto& face : bestQuads) {
                                for (size_t i = 0; i < face.size(); ++i) {
                                    const size_t a = face[i];
                                    const size_t b = face[(i + 1) % face.size()];
                                    keptNeighbors[a].insert(b);
                                    keptNeighbors[b].insert(a);
                                }
                            }
                            for (const size_t vertex : boundaryLoop) {
                                const size_t before = vertex < vertexValence.size()
                                    ? vertexValence[vertex]
                                    : patchDegree[vertex];
                                const size_t lost = patchDegree[vertex];
                                const size_t kept = keptNeighbors[vertex].size();
                                const long long after = (long long)before - (long long)lost
                                    + (long long)kept;
                                if (after < (long long)minimumVertexValence) {
                                    valenceKept = false;
                                    break;
                                }
                            }
                        }
                        if (valenceKept) {
                            for (const size_t faceIndex : patchFaces)
                                indexDropFace(faceIndex);
                            for (const size_t faceIndex : patchFaces)
                                m_remeshedPolygons[faceIndex].clear();
                            const size_t firstNewFace = m_remeshedPolygons.size();
                            for (auto& face : bestQuads)
                                m_remeshedPolygons.push_back(std::move(face));
                            for (size_t faceIndex = firstNewFace; faceIndex < m_remeshedPolygons.size();
                                 ++faceIndex)
                                indexAddFace(faceIndex);
                            for (const size_t vertex : boundaryLoop)
                                touchedVertices.push_back(vertex);
                            for (const auto& face : bestQuads)
                                for (const size_t vertex : face)
                                    touchedVertices.push_back(vertex);
                            if (trace) {
                                size_t openEdges = 0;
                                size_t badEdges = 0;
                                for (const auto& it : edgeFaces) {
                                    if (1 == it.second.size())
                                        ++openEdges;
                                    else if (it.second.size() > 2)
                                        ++badEdges;
                                }
                                Log::write(Log::Debug, "[patch] " + std::to_string(patchFaces.size()) + " faces, " + std::to_string(corners) + " corners -> " + std::to_string(bestQuads.size()) + " quads, open edges " + std::to_string(openEdges) + ", non-manifold " + std::to_string(badEdges));
                            }
                            ++applied;
                            solved = true;
                            if (rebuildIndexPerPatch)
                                buildIndex();
                            inPatch.resize(m_remeshedPolygons.size(), 0);
                            break;
                        }
                        // A solution refused here would leave its fan centres behind
                        m_remeshedVertices.resize(vertexCountBefore);
                        truncateRemeshedVertexUvs(vertexCountBefore);
                        ++valenceRejected;
                    }
                    if (bestTotal >= invalidCost)
                        ++geometryRejected;
                }
            }

            // Grow across the boundary edges at the worst concave corners first.
            // Adding a whole ring instead changes the loop everywhere and usually
            // keeps the same concavity, which is why it kept failing.
            grownFaces.clear();
            if (loopValid && !problemCorners.empty()) {
                const size_t loopSize = boundaryLoop.size();
                const size_t wanted = std::min<size_t>(2, problemCorners.size());
                for (size_t k = 0; k < wanted; ++k) {
                    const size_t cornerIndex = problemCorners[k].second % loopSize;
                    for (size_t side = 0; side < 2; ++side) {
                        const size_t edgeIndex = (cornerIndex + loopSize - 1 + side) % loopSize;
                        const auto ownersIt = edgeFaces.find(edgeOf(boundaryLoop[edgeIndex],
                            boundaryLoop[(edgeIndex + 1) % loopSize]));
                        if (edgeFaces.end() == ownersIt)
                            continue;
                        for (const size_t owner : ownersIt->second) {
                            if (owner >= inPatch.size() || inPatch[owner])
                                continue;
                            if (patchFaces.size() + grownFaces.size() >= maximumPatchFaces)
                                break;
                            inPatch[owner] = 1;
                            grownFaces.push_back(owner);
                        }
                    }
                }
                if (!grownFaces.empty())
                    ++concaveGrowth;
            }
            // The fallback ring growth, used when the loop is convex yet nothing
            // could be quadrangulated on it
            if (grownFaces.empty()) {
                for (const size_t faceIndex : patchFaces) {
                    if (patchFaces.size() + grownFaces.size() >= maximumPatchFaces)
                        break;
                    const auto& face = m_remeshedPolygons[faceIndex];
                    for (size_t i = 0; i < face.size(); ++i) {
                        if (patchFaces.size() + grownFaces.size() >= maximumPatchFaces)
                            break;
                        const auto ownersIt = edgeFaces.find(edgeOf(face[i], face[(i + 1) % face.size()]));
                        if (edgeFaces.end() == ownersIt)
                            continue;
                        for (const size_t owner : ownersIt->second) {
                            if (owner >= inPatch.size() || inPatch[owner])
                                continue;
                            inPatch[owner] = 1;
                            grownFaces.push_back(owner);
                            if (patchFaces.size() + grownFaces.size() >= maximumPatchFaces)
                                break;
                        }
                    }
                }
            }
            if (grownFaces.empty())
                break;
            patchFaces.insert(patchFaces.end(), grownFaces.begin(), grownFaces.end());
        }
        if (!solved) {
            for (const size_t faceIndex : patchFaces)
                inPatch[faceIndex] = 0;
        }
    }

    m_remeshedPolygons.erase(std::remove_if(m_remeshedPolygons.begin(),
                                 m_remeshedPolygons.end(),
                                 [](const std::vector<size_t>& face) { return face.empty(); }),
        m_remeshedPolygons.end());

    if (applied > 0) {
        // Dropping the patch interiors leaves vertices nobody refers to any more
        std::vector<char> used(m_remeshedVertices.size(), 0);
        for (const auto& face : m_remeshedPolygons)
            for (const size_t vertex : face)
                used[vertex] = 1;
        std::vector<size_t> remap(m_remeshedVertices.size(), 0);
        std::vector<Vector3> compactedVertices;
        compactedVertices.reserve(m_remeshedVertices.size());
        for (size_t vertex = 0; vertex < m_remeshedVertices.size(); ++vertex) {
            if (!used[vertex])
                continue;
            remap[vertex] = compactedVertices.size();
            compactedVertices.push_back(m_remeshedVertices[vertex]);
        }
        for (auto& face : m_remeshedPolygons)
            for (auto& vertex : face)
                vertex = remap[vertex];
        m_remeshedVertices = std::move(compactedVertices);
        remapRemeshedVertexUvs(used, remap);
        for (auto& vertex : touchedVertices)
            vertex = remap[vertex];
        std::sort(touchedVertices.begin(), touchedVertices.end());
        touchedVertices.erase(std::unique(touchedVertices.begin(), touchedVertices.end()),
            touchedVertices.end());
        const std::unordered_set<size_t> seeds(touchedVertices.begin(), touchedVertices.end());
        smoothAroundVertices(seeds, 3, 5);
    }

    if (trace)
        Log::write(Log::Debug, "[patch] applied " + std::to_string(applied) + ", even boundaries " + std::to_string(attempts) + " (no valid quadrangulation " + std::to_string(geometryRejected) + ", valence floor " + std::to_string(valenceRejected) + "), odd or oversized " + std::to_string(oddBoundary) + ", convex loops " + std::to_string(convexLoops) + ", concave-targeted growths " + std::to_string(concaveGrowth));
    if (trace)
        Log::write(Log::Debug, "[patch] quad refusals: edge " + std::to_string(rejectEdge) + ", reflex " + std::to_string(rejectReflex) + ", sine " + std::to_string(rejectSine) + ", planarity " + std::to_string(rejectPlanarity) + ", normal " + std::to_string(rejectNormal) + ", duplicate " + std::to_string(rejectDuplicate));

    return applied;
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

bool QuadExtractor::removeIsolatedFaces()
{
    std::vector<std::vector<std::vector<size_t>>> quadsIslands;
    MeshSeparator::splitToIslands(m_remeshedPolygons, quadsIslands);
    if (quadsIslands.empty())
        return false;
    if (m_islandAreaFraction <= 0.0) {
        m_remeshedPolygons = *std::max_element(quadsIslands.begin(), quadsIslands.end(), [&](const std::vector<std::vector<size_t>>& first, const std::vector<std::vector<size_t>>& second) {
            return first.size() < second.size();
        });
        m_extractionStats.patchesKept = 1;
        m_extractionStats.patchesDropped = quadsIslands.size() - 1;
        return true;
    }
    const auto patchArea = [this](const std::vector<std::vector<size_t>>& patch) {
        double area = 0.0;
        for (const auto& face : patch)
            for (size_t i = 2; i < face.size(); ++i)
                area += Vector3::area(m_remeshedVertices[face[0]],
                    m_remeshedVertices[face[i - 1]], m_remeshedVertices[face[i]]);
        return area;
    };
    std::vector<double> areas(quadsIslands.size());
    double totalArea = 0.0;
    for (size_t i = 0; i < quadsIslands.size(); ++i) {
        areas[i] = patchArea(quadsIslands[i]);
        totalArea += areas[i];
    }
    if (!(totalArea > 0.0))
        return false;
    std::vector<std::vector<size_t>> kept;
    size_t keptPatches = 0;
    for (size_t i = 0; i < quadsIslands.size(); ++i) {
        if (areas[i] < m_islandAreaFraction * totalArea)
            continue;
        ++keptPatches;
        for (const auto& face : quadsIslands[i])
            kept.push_back(face);
    }
    if (kept.empty())
        return false;
    m_remeshedPolygons = std::move(kept);
    m_extractionStats.patchesKept = keptPatches;
    m_extractionStats.patchesDropped = quadsIslands.size() - keptPatches;
    return true;
}

size_t QuadExtractor::weldKeptPatches()
{
    // Patches of one island share their parameterization, so coincident boundary
    // vertices land on the same quantised position.  Re-index through a hash of
    // that key, then drop whatever the weld collapsed or duplicated: without
    // this, keeping the extra patches shows up as edges shared by three faces.
    std::unordered_map<PositionKey, size_t, PositionKeyHash> canonical;
    canonical.reserve(m_remeshedVertices.size() * 2);
    std::vector<Vector3> weldedVertices;
    weldedVertices.reserve(m_remeshedVertices.size());
    std::vector<size_t> remap(m_remeshedVertices.size(), 0);
    for (size_t i = 0; i < m_remeshedVertices.size(); ++i) {
        const PositionKey key(m_remeshedVertices[i]);
        auto found = canonical.find(key);
        if (found != canonical.end()) {
            remap[i] = found->second;
            continue;
        }
        const size_t index = weldedVertices.size();
        weldedVertices.push_back(m_remeshedVertices[i]);
        canonical.emplace(key, index);
        remap[i] = index;
    }
    std::vector<std::vector<size_t>> weldedFaces;
    weldedFaces.reserve(m_remeshedPolygons.size());
    std::set<std::vector<size_t>> seen;
    for (const auto& face : m_remeshedPolygons) {
        std::vector<size_t> mapped;
        mapped.reserve(face.size());
        for (const size_t vertex : face)
            mapped.push_back(remap[vertex]);
        std::vector<size_t> sorted(mapped);
        std::sort(sorted.begin(), sorted.end());
        if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end())
            continue; // the weld collapsed this face
        if (!seen.insert(sorted).second)
            continue; // the other patch already contributed this face
        weldedFaces.push_back(std::move(mapped));
    }
    m_remeshedVertices.swap(weldedVertices);
    // The weld keeps the vertex that already owned the quantised position, and
    // remap sends every duplicate to it, so that vertex's uv is what survives.
    remapRemeshedVertexUvs(remap);
    m_remeshedPolygons = std::move(weldedFaces);
    return m_remeshedPolygons.size();
}

bool QuadExtractor::removeNonManifoldFaces()
{
    bool changed = false;
    std::map<std::pair<size_t, size_t>, size_t> edgeToFaceMap;
    MeshSeparator::buildEdgeToFaceMap(m_remeshedPolygons, edgeToFaceMap);
    std::unordered_map<size_t, size_t> vertexOpenBoundaryCountMap;
    for (const auto& it : edgeToFaceMap) {
        if (edgeToFaceMap.end() != edgeToFaceMap.find({ it.first.second, it.first.first }))
            continue;
        vertexOpenBoundaryCountMap[it.first.first]++;
        vertexOpenBoundaryCountMap[it.first.second]++;
    }
    std::vector<std::vector<size_t>> manifoldFaces;
    for (const auto& it : m_remeshedPolygons) {
        bool isNonManifold = false;
        for (size_t i = 0; i < it.size(); ++i) {
            auto findCount = vertexOpenBoundaryCountMap.find(it[i]);
            if (findCount == vertexOpenBoundaryCountMap.end())
                continue;
            if (findCount->second > 2) {
                isNonManifold = true;
                break;
            }
        }
        if (isNonManifold) {
            changed = true;
            continue;
        }
        manifoldFaces.push_back(it);
    }
    m_remeshedPolygons = manifoldFaces;
    return changed;
}

void QuadExtractor::validateRemeshedMesh()
{
    // Every pass above reconnects faces one defect at a time, and a merge can
    // land on a face that already exists: pairing a pentagon with a triangle
    // reads the same quad out of two neighbours, so the merged quad is appended
    // twice.  Nothing checked the result afterwards, and the duplicate is not
    // cosmetic - a face and its copy make every edge they share look shared by
    // three faces, which is what the report used to call "non-manifold output",
    // while those same edges are plain hole boundaries once the copy is gone.
    // Measured on the shoe case: 26 duplicated quads produced the 104
    // non-manifold edges in the JSON, and removing them left the 37 boundary
    // edges Blender reports for the same file.  Validate once, here, so the file
    // that is written and the file that is described are the same mesh.
    if (m_remeshedVertices.empty() || m_remeshedPolygons.empty())
        return;

    Vector3 minimum = m_remeshedVertices[0];
    Vector3 maximum = minimum;
    for (const auto& vertex : m_remeshedVertices) {
        for (int i = 0; i < 3; ++i) {
            minimum[i] = std::min(minimum[i], vertex[i]);
            maximum[i] = std::max(maximum[i], vertex[i]);
        }
    }
    double diagonal = (maximum - minimum).length();
    if (!(diagonal > 0.0))
        diagonal = 1.0;
    // One part in ten million is far below any feature a quad mesh resolves and
    // far above the last-bit noise two intersection computations leave behind.
    const double weldDistance = 1e-7 * diagonal;
    const double minimumArea = 1e-14 * diagonal * diagonal;

    // Zero length edges poison every downstream number (the length percentiles
    // and the aspect ratios the caller measures), and they are cheap to remove:
    // weld the pair and let the face keep its other corners.
    std::vector<size_t> parent(m_remeshedVertices.size());
    for (size_t i = 0; i < parent.size(); ++i)
        parent[i] = i;
    const auto findRoot = [&parent](size_t index) {
        size_t root = index;
        while (parent[root] != root)
            root = parent[root];
        while (parent[index] != root) {
            const size_t next = parent[index];
            parent[index] = root;
            index = next;
        }
        return root;
    };
    for (const auto& face : m_remeshedPolygons) {
        const size_t count = face.size();
        for (size_t i = 0; i < count; ++i) {
            const size_t first = face[i];
            const size_t second = face[(i + 1) % count];
            if (first >= parent.size() || second >= parent.size())
                continue;
            if ((m_remeshedVertices[first] - m_remeshedVertices[second]).length() > weldDistance)
                continue;
            const size_t firstRoot = findRoot(first);
            const size_t secondRoot = findRoot(second);
            if (firstRoot == secondRoot)
                continue;
            parent[secondRoot] = firstRoot;
            ++m_extractionStats.weldedVertices;
        }
    }
    if (m_extractionStats.weldedVertices > 0) {
        for (auto& face : m_remeshedPolygons) {
            for (auto& index : face) {
                if (index < parent.size())
                    index = findRoot(index);
            }
        }
    }

    const auto faceArea = [this](const std::vector<size_t>& face) {
        if (face.size() < 3)
            return 0.0;
        for (const auto& index : face) {
            if (index >= m_remeshedVertices.size())
                return 0.0;
        }
        const Vector3& origin = m_remeshedVertices[face[0]];
        Vector3 sum;
        for (size_t i = 1; i + 1 < face.size(); ++i) {
            sum = sum + Vector3::crossProduct(m_remeshedVertices[face[i]] - origin, m_remeshedVertices[face[i + 1]] - origin);
        }
        return 0.5 * sum.length();
    };

    // A face set is what a caller duplicates by accident, so the de-duplication
    // key is the sorted vertex list: it catches the plain repeat and the copy
    // written with the opposite winding, which is the shipping failure mode.
    std::vector<std::vector<size_t>> keptFaces;
    keptFaces.reserve(m_remeshedPolygons.size());
    std::set<std::vector<size_t>> uniqueFaces;
    std::vector<size_t> key;
    for (auto& face : m_remeshedPolygons) {
        if (face.size() < 3) {
            ++m_extractionStats.degenerateFacesRemoved;
            continue;
        }
        bool usable = true;
        key.assign(face.begin(), face.end());
        std::sort(key.begin(), key.end());
        for (size_t i = 1; i < key.size(); ++i) {
            if (key[i] == key[i - 1]) {
                usable = false;
                break;
            }
        }
        if (!usable || key.back() >= m_remeshedVertices.size()) {
            ++m_extractionStats.degenerateFacesRemoved;
            continue;
        }
        if (faceArea(face) <= minimumArea) {
            ++m_extractionStats.degenerateFacesRemoved;
            continue;
        }
        if (!uniqueFaces.insert(key).second) {
            ++m_extractionStats.duplicateFacesRemoved;
            continue;
        }
        keptFaces.push_back(std::move(face));
    }
    // Always take the kept list, not only when the count changed: the kept faces
    // were *moved* out of m_remeshedPolygons above, so skipping the assignment
    // leaves the vector full of moved-from (empty) polygons.  On the shoe case
    // something is always dropped, which is exactly why the conditional version
    // passed there and emptied every face of a clean mesh.
    const bool facesChanged = keptFaces.size() != m_remeshedPolygons.size();
    m_remeshedPolygons = std::move(keptFaces);

    // Counting faces per undirected edge needs its own map: buildEdgeToFaceMap
    // stores one face index per directed edge, which answers a different
    // question.
    std::map<std::pair<size_t, size_t>, size_t> edgeUseCount;
    for (const auto& face : m_remeshedPolygons) {
        const size_t count = face.size();
        for (size_t i = 0; i < count; ++i) {
            const size_t first = face[i];
            const size_t second = face[(i + 1) % count];
            const auto edge = first < second ? std::make_pair(first, second)
                                             : std::make_pair(second, first);
            ++edgeUseCount[edge];
        }
    }
    size_t overSharedEdges = 0;
    for (const auto& it : edgeUseCount) {
        if (it.second > 2)
            ++overSharedEdges;
    }
    // Anything left is not a duplication but a merge that overlapped a
    // neighbour, and no single-face rule can undo it: drop the faces around it.
    // Bounded, because removeNonManifoldFaces judges vertices, not edges, and
    // cannot be trusted to converge on its own.
    for (size_t pass = 0; pass < 3 && overSharedEdges > 0; ++pass) {
        const size_t before = m_remeshedPolygons.size();
        if (!removeNonManifoldFaces())
            break;
        removeIsolatedFaces();
        if (m_remeshedPolygons.size() >= before)
            break;
        m_extractionStats.nonManifoldFacesRemoved += before - m_remeshedPolygons.size();
        edgeUseCount.clear();
        for (const auto& face : m_remeshedPolygons) {
            const size_t count = face.size();
            for (size_t i = 0; i < count; ++i) {
                const size_t first = face[i];
                const size_t second = face[(i + 1) % count];
                const auto edge = first < second ? std::make_pair(first, second)
                                                 : std::make_pair(second, first);
                ++edgeUseCount[edge];
            }
        }
        overSharedEdges = 0;
        for (const auto& it : edgeUseCount) {
            if (it.second > 2)
                ++overSharedEdges;
        }
    }

    if (facesChanged || m_extractionStats.weldedVertices > 0
        || m_extractionStats.nonManifoldFacesRemoved > 0) {
        std::set<size_t> usedVertices;
        for (const auto& face : m_remeshedPolygons) {
            for (const auto& index : face)
                usedVertices.insert(index);
        }
        if (usedVertices.size() < m_remeshedVertices.size()) {
            std::unordered_map<size_t, size_t> oldToNew;
            compactRemeshedVerticesAscending(usedVertices, &oldToNew);
            for (auto& face : m_remeshedPolygons) {
                for (auto& index : face) {
                    auto found = oldToNew.find(index);
                    if (oldToNew.end() != found)
                        index = found->second;
                }
            }
        }
        rebuildHalfEdges();
    }

    size_t openEdges = 0;
    size_t nonManifoldEdges = 0;
    for (const auto& it : edgeUseCount) {
        if (1 == it.second)
            ++openEdges;
        else if (it.second > 2)
            ++nonManifoldEdges;
    }
    m_extractionStats.openEdges = openEdges;
    m_extractionStats.nonManifoldEdges = nonManifoldEdges;
    if (m_extractionStats.duplicateFacesRemoved > 0
        || m_extractionStats.degenerateFacesRemoved > 0
        || m_extractionStats.weldedVertices > 0) {
        Log::write(Log::Debug, "Validate: welded " + std::to_string(m_extractionStats.weldedVertices) + " vertex/vertices, removed " + std::to_string(m_extractionStats.degenerateFacesRemoved) + " degenerate and " + std::to_string(m_extractionStats.duplicateFacesRemoved) + " duplicate face(s)");
    }
}

// Vertices that sit on the same point but never share a face: the validate pass
// welds along face edges only, so a cleanup pass that copies a cross point instead
// of reusing it leaves a pair behind that it cannot see.  On a 6k budget that was
// 19 open edges in three boundary walks, with vertices 2e-5 apart and two of them
// on exactly the same position - and a loop that walks through the same vertex
// twice is a figure eight, which fillHoleGraded() cannot cap without folding.
size_t QuadExtractor::weldCoincidentVertices()
{
    if (m_remeshedVertices.size() < 2 || m_remeshedPolygons.empty())
        return 0;
    const double meanEdge = remeshedMeanEdgeLength();
    if (!(meanEdge > 0.0))
        return 0;
    // One hundredth of an output edge.  Far below the shortest feature a quad mesh
    // can resolve, far above the gap the passes leave between a copy and its
    // original (measured 2e-5 against a 4.8e-3 edge on the shoe).
    const double tolerance = 0.01 * meanEdge;
    if (!(tolerance > 0.0))
        return 0;

    // Only vertices on an open edge are candidates.  A merge anywhere else buys
    // nothing - the interior is already closed - and it is not free: two vertices
    // that each carry two faces can end up sharing three faces on one edge, which
    // is a non-manifold edge in exchange for a hole that was not there.
    std::map<std::pair<size_t, size_t>, size_t> edgeUse;
    for (const auto& face : m_remeshedPolygons) {
        const size_t count = face.size();
        for (size_t i = 0; i < count; ++i) {
            const size_t first = face[i];
            const size_t second = face[(i + 1) % count];
            if (first == second)
                continue;
            ++edgeUse[first < second ? std::make_pair(first, second) : std::make_pair(second, first)];
        }
    }
    std::vector<unsigned char> onOpenEdge(m_remeshedVertices.size(), 0);
    size_t openEdgeCount = 0;
    for (const auto& it : edgeUse) {
        if (it.second != 1)
            continue;
        ++openEdgeCount;
        onOpenEdge[it.first.first] = 1;
        onOpenEdge[it.first.second] = 1;
    }
    if (0 == openEdgeCount)
        return 0;

    // Which faces each vertex belongs to, so two vertices used by one face are
    // never merged: that would collapse the face into a degenerate one and open a
    // hole in exchange for the one being closed.
    std::vector<std::vector<size_t>> facesOfVertex(m_remeshedVertices.size());
    for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
        for (const size_t vertex : m_remeshedPolygons[faceIndex]) {
            if (vertex < facesOfVertex.size())
                facesOfVertex[vertex].push_back(faceIndex);
        }
    }
    const auto shareFace = [&facesOfVertex](size_t first, size_t second) {
        const auto& a = facesOfVertex[first];
        const auto& b = facesOfVertex[second];
        if (a.empty() || b.empty())
            return false;
        size_t i = 0;
        size_t j = 0;
        while (i < a.size() && j < b.size()) {
            if (a[i] == b[j])
                return true;
            if (a[i] < b[j])
                ++i;
            else
                ++j;
        }
        return false;
    };

    // A hash grid at the tolerance: every candidate pair is inside one cell or in
    // the 26 around it, so this stays linear in the vertex count.
    std::unordered_map<long long, std::vector<size_t>> grid;
    grid.reserve(m_remeshedVertices.size() * 2);
    const auto cellCoordinate = [tolerance](double value) {
        return (long long)std::floor(value / tolerance);
    };
    // A mixed hash, not a packed index: a collision only costs one extra distance
    // test, while a pack overflow would silently alias two far apart cells.
    const auto cellKey = [](long long x, long long y, long long z) {
        return (x * 73856093ll) ^ (y * 19349663ll) ^ (z * 83492791ll);
    };
    std::vector<size_t> parent(m_remeshedVertices.size());
    for (size_t i = 0; i < parent.size(); ++i)
        parent[i] = i;
    std::function<size_t(size_t)> findRoot;
    findRoot = [&parent, &findRoot](size_t index) {
        size_t root = index;
        while (parent[root] != root)
            root = parent[root];
        while (parent[index] != root) {
            const size_t next = parent[index];
            parent[index] = root;
            index = next;
        }
        return root;
    };
    size_t merged = 0;
    for (size_t i = 0; i < m_remeshedVertices.size(); ++i) {
        if (!onOpenEdge[i])
            continue;
        const Vector3& vertex = m_remeshedVertices[i];
        const long long x = cellCoordinate(vertex.x());
        const long long y = cellCoordinate(vertex.y());
        const long long z = cellCoordinate(vertex.z());
        // The 27 cells around it: a pair just under the tolerance apart can still
        // straddle a cell boundary, and missing it is the difference between a
        // sealed mesh and the same 19 open edges.
        for (long long dx = -1; dx <= 1; ++dx) {
            for (long long dy = -1; dy <= 1; ++dy) {
                for (long long dz = -1; dz <= 1; ++dz) {
                    const auto bucket = grid.find(cellKey(x + dx, y + dy, z + dz));
                    if (grid.end() == bucket)
                        continue;
                    for (const size_t other : bucket->second) {
                        if ((m_remeshedVertices[other] - vertex).length() > tolerance)
                            continue;
                        if (shareFace(other, i))
                            continue;
                        const size_t firstRoot = findRoot(other);
                        const size_t secondRoot = findRoot(i);
                        if (firstRoot == secondRoot)
                            continue;
                        parent[secondRoot] = firstRoot;
                        ++merged;
                    }
                }
            }
        }
        grid[cellKey(x, y, z)].push_back(i);
    }
    if (0 == merged)
        return 0;
    for (auto& face : m_remeshedPolygons) {
        for (auto& index : face) {
            if (index < parent.size())
                index = findRoot(index);
        }
    }
    m_extractionStats.weldedVertices += merged;
    Log::write(Log::Debug, "Welded " + std::to_string(merged) + " coincident vertex/vertices");
    return merged;
}

double QuadExtractor::remeshedMeanEdgeLength() const
{
    // Mean edge length rather than the bounding box diagonal: the hole thresholds
    // count edges, so the unit they have to be expressed in is the length an edge of
    // this output actually has.  A diagonal folds shape into the number (a long thin
    // island would read as coarse) and gains nothing, because a uniformly scaled
    // model scales this along with the target and the ratio cancels anyway.
    std::unordered_set<std::pair<size_t, size_t>, EdgePairHash> seen;
    double total = 0.0;
    size_t edges = 0;
    for (const auto& face : m_remeshedPolygons) {
        const size_t count = face.size();
        for (size_t i = 0; i < count; ++i) {
            const size_t first = face[i];
            const size_t second = face[(i + 1) % count];
            if (first >= m_remeshedVertices.size() || second >= m_remeshedVertices.size())
                continue;
            const auto edge = first < second ? std::make_pair(first, second)
                                             : std::make_pair(second, first);
            if (!seen.insert(edge).second)
                continue;
            total += (m_remeshedVertices[first] - m_remeshedVertices[second]).length();
            ++edges;
        }
    }
    if (0 == edges)
        return 0.0;
    return total / (double)edges;
}

double QuadExtractor::holeEdgeScale() const
{
    if (!(m_holeTargetEdgeLength > 0.0))
        return 1.0;
    const double measured = remeshedMeanEdgeLength();
    if (!(measured > 0.0))
        return 1.0;
    // Output edges twice as long as planned make the same hole half as many of
    // them, so the count threshold has to shrink by the same factor to keep meaning
    // the same perimeter.
    return m_holeTargetEdgeLength / measured;
}

void QuadExtractor::clampQuadAspect(double maximumAspect)
{
    if (!(maximumAspect > 0.0))
        return;
    if (m_remeshedVertices.empty() || m_remeshedPolygons.empty())
        return;

    double diagonal = 0.0;
    {
        Vector3 minimum = m_remeshedVertices[0];
        Vector3 maximum = minimum;
        for (const auto& vertex : m_remeshedVertices) {
            for (int i = 0; i < 3; ++i) {
                minimum[i] = std::min(minimum[i], vertex[i]);
                maximum[i] = std::max(maximum[i], vertex[i]);
            }
        }
        diagonal = (maximum - minimum).length();
    }
    if (!(diagonal > 0.0))
        diagonal = 1.0;
    // The same floor validateRemeshedMesh() accepted this mesh against: a collapse
    // that flattens a face has to drop it, because a flat polygon is what the next
    // measurement reads as a zero length edge.
    const double minimumArea = 1e-14 * diagonal * diagonal;
    const double infiniteAspect = std::numeric_limits<double>::max();

    // A side of zero length is an aspect this pass exists to fix, not a ratio to
    // divide by, so it reports the worst possible aspect instead.
    const auto measureAspect = [this, infiniteAspect](const std::vector<size_t>& face,
                                   double* longestSide, size_t* longestSideIndex) {
        double shortestSide = infiniteAspect;
        *longestSide = 0.0;
        *longestSideIndex = 0;
        const size_t count = face.size();
        for (size_t i = 0; i < count; ++i) {
            const double length = (m_remeshedVertices[face[i]] - m_remeshedVertices[face[(i + 1) % count]]).length();
            if (length > *longestSide) {
                *longestSide = length;
                *longestSideIndex = i;
            }
            if (length < shortestSide)
                shortestSide = length;
        }
        if (count < 3 || !(shortestSide > 0.0) || !(*longestSide > 0.0))
            return infiniteAspect;
        return *longestSide / shortestSide;
    };

    const auto faceArea = [this](const std::vector<size_t>& face) {
        if (face.size() < 3)
            return 0.0;
        for (const auto index : face) {
            if (index >= m_remeshedVertices.size())
                return 0.0;
        }
        const Vector3& origin = m_remeshedVertices[face[0]];
        Vector3 sum;
        for (size_t i = 1; i + 1 < face.size(); ++i) {
            sum = sum + Vector3::crossProduct(m_remeshedVertices[face[i]] - origin, m_remeshedVertices[face[i + 1]] - origin);
        }
        return 0.5 * sum.length();
    };

    // A quad collapsed along one side is a triangle, so the renumbering keeps the
    // face and only the corners that became each other go.  distinct is the count of
    // different indices left: below three there is no face, and a repeated non
    // neighbouring corner is not a polygon either, so both are judged here.
    const auto collapseFace = [](const std::vector<size_t>& source, size_t gone, size_t survivor,
                                  std::vector<size_t>* mapped, size_t* distinct) {
        mapped->clear();
        mapped->reserve(source.size());
        for (const auto vertex : source) {
            const size_t renamed = vertex == gone ? survivor : vertex;
            if (!mapped->empty() && mapped->back() == renamed)
                continue;
            mapped->push_back(renamed);
        }
        if (mapped->size() > 1 && mapped->front() == mapped->back())
            mapped->pop_back();
        std::vector<size_t> sorted(*mapped);
        std::sort(sorted.begin(), sorted.end());
        *distinct = (size_t)(std::unique(sorted.begin(), sorted.end()) - sorted.begin());
    };

    const auto keepsFace = [](size_t distinct, const std::vector<size_t>& mapped) {
        return distinct >= 3 && distinct == mapped.size();
    };

    // Signed change per undirected edge, in edge *occurrences*: a face whose two
    // corners collapse onto the same pair contributes twice, which is exactly what
    // the count downstream will see.
    const auto accumulateEdges = [](const std::vector<size_t>& polygon, long long amount,
                                     std::map<std::pair<size_t, size_t>, long long>* delta) {
        const size_t count = polygon.size();
        if (count < 3)
            return;
        for (size_t i = 0; i < count; ++i) {
            const size_t first = polygon[i];
            const size_t second = polygon[(i + 1) % count];
            if (first == second)
                continue;
            (*delta)[first < second ? std::make_pair(first, second)
                                    : std::make_pair(second, first)]
                += amount;
        }
    };

    const auto compactVertices = [this]() {
        std::set<size_t> usedVertices;
        for (const auto& face : m_remeshedPolygons) {
            for (const auto index : face)
                usedVertices.insert(index);
        }
        if (usedVertices.size() >= m_remeshedVertices.size())
            return;
        std::unordered_map<size_t, size_t> oldToNew;
        compactRemeshedVerticesAscending(usedVertices, &oldToNew);
        for (auto& face : m_remeshedPolygons) {
            for (auto& index : face) {
                auto found = oldToNew.find(index);
                if (oldToNew.end() != found)
                    index = found->second;
            }
        }
    };

    // Four rounds because one collapse fixes one side of one face and a quad only
    // needs merging again when a neighbour's collapse just made it long: past the
    // second round the mesh is already under the threshold or a face is a triangle
    // the loop no longer looks at.
    for (size_t round = 0; round < 4; ++round) {
        // Undirected use per edge, and the faces around every vertex: a collapse
        // renumbers one vertex in every face that named it, so the change set of a
        // candidate is exactly facesAroundVertex[gone] and nothing else moves.
        std::unordered_map<std::pair<size_t, size_t>, size_t, EdgePairHash> edgeUse;
        edgeUse.reserve(m_remeshedPolygons.size() * 2);
        std::vector<std::vector<size_t>> facesAroundVertex(m_remeshedVertices.size());
        std::vector<char> dropped(m_remeshedPolygons.size(), 0);
        for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
            const auto& face = m_remeshedPolygons[faceIndex];
            const size_t count = face.size();
            bool usable = count >= 3;
            for (const auto vertex : face) {
                if (vertex >= m_remeshedVertices.size()) {
                    usable = false;
                    break;
                }
            }
            if (!usable) {
                dropped[faceIndex] = 1;
                ++m_extractionStats.degenerateFacesRemoved;
                continue;
            }
            for (size_t i = 0; i < count; ++i) {
                const size_t first = face[i];
                const size_t second = face[(i + 1) % count];
                ++edgeUse[first < second ? std::make_pair(first, second)
                                         : std::make_pair(second, first)];
                facesAroundVertex[first].push_back(faceIndex);
            }
        }

        const auto attachFace = [&facesAroundVertex](size_t vertex, size_t faceIndex) {
            auto& bucket = facesAroundVertex[vertex];
            if (bucket.end() == std::find(bucket.begin(), bucket.end(), faceIndex))
                bucket.push_back(faceIndex);
        };

        std::vector<size_t> listed(m_remeshedPolygons.size(), 0);
        size_t listStamp = 0;
        std::vector<size_t> affected;
        std::map<std::pair<size_t, size_t>, long long> delta;
        size_t merged = 0;
        for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
            if (dropped[faceIndex])
                continue;
            const std::vector<size_t> face = m_remeshedPolygons[faceIndex];
            if (4 != face.size())
                continue;
            // A face that already names a corner twice has no side to merge along:
            // validate leaves none of those behind, and guessing at one here would
            // delete a face the caller never asked about.
            {
                std::vector<size_t> corners(face);
                std::sort(corners.begin(), corners.end());
                if (std::adjacent_find(corners.begin(), corners.end()) != corners.end())
                    continue;
            }
            double longestSide = 0.0;
            size_t longestSideIndex = 0;
            if (!(measureAspect(face, &longestSide, &longestSideIndex) > maximumAspect))
                continue;

            // Merge along the *shortest* side.  A needle is two long sides and two
            // nearly zero ones: collapsing the long side leaves the needle (and its
            // aspect), while collapsing a zero side turns it into a triangle and
            // removes the defect.  For a quad that is merely long and thin, the
            // short side is still the one whose loss shortens the ratio.
            double shortestSide = std::numeric_limits<double>::max();
            size_t shortestSideIndex = longestSideIndex;
            for (size_t i = 0; i < 4; ++i) {
                const double length = (m_remeshedVertices[face[i]] - m_remeshedVertices[face[(i + 1) % 4]]).length();
                if (length < shortestSide) {
                    shortestSide = length;
                    shortestSideIndex = i;
                }
            }

            const size_t first = face[shortestSideIndex];
            const size_t second = face[(shortestSideIndex + 1) % 4];
            const size_t survivor = first < second ? first : second;
            const size_t gone = first < second ? second : first;
            if (survivor == gone)
                continue;

            ++listStamp;
            affected.clear();
            for (const size_t other : facesAroundVertex[gone]) {
                // A face an earlier collapse of this round dropped is still listed
                // here and its edges are already out of the count, so letting it in
                // would subtract them twice.
                if (dropped[other] || listed[other] == listStamp)
                    continue;
                listed[other] = listStamp;
                affected.push_back(other);
            }
            // The table is rebuilt once per round and a previous merge in this round
            // moved faces onto the survivor, so the candidate itself has to be
            // present even if the table lost it.
            if (listed[faceIndex] != listStamp) {
                listed[faceIndex] = listStamp;
                affected.push_back(faceIndex);
            }

            delta.clear();
            for (const size_t other : affected) {
                std::vector<size_t> mapped;
                size_t distinct = 0;
                collapseFace(m_remeshedPolygons[other], gone, survivor, &mapped, &distinct);
                accumulateEdges(m_remeshedPolygons[other], -1, &delta);
                if (keepsFace(distinct, mapped))
                    accumulateEdges(mapped, 1, &delta);
            }
            bool rejected = false;
            for (const auto& it : delta) {
                if (it.second <= 0)
                    continue;
                auto found = edgeUse.find(it.first);
                const long long total = it.second
                    + (long long)(edgeUse.end() == found ? 0 : found->second);
                if (total > 2) {
                    rejected = true;
                    break;
                }
            }
            // Leaving this face long is the cheaper failure: an edge with three
            // faces is exactly what the caller's own measurement reports as
            // non-manifold output, and that is the defect this pass must not create.
            if (rejected) {
                ++m_extractionStats.aspectRejectedFaces;
                continue;
            }

            // The midpoint is on the surface between the two ends, so the survivor
            // stays on it instead of dragging its neighbourhood to one side.
            m_remeshedVertices[survivor] = (m_remeshedVertices[survivor] + m_remeshedVertices[gone]) * 0.5;
            setRemeshedVertexUv(survivor, (remeshedVertexUv(survivor) + remeshedVertexUv(gone)) * 0.5);
            ++m_extractionStats.aspectClampedEdges;
            ++merged;

            for (const size_t other : affected) {
                const std::vector<size_t> before = m_remeshedPolygons[other];
                std::vector<size_t> mapped;
                size_t distinct = 0;
                collapseFace(before, gone, survivor, &mapped, &distinct);
                const size_t count = before.size();
                for (size_t i = 0; i < count; ++i) {
                    const size_t a = before[i];
                    const size_t b = before[(i + 1) % count];
                    auto found = edgeUse.find(a < b ? std::make_pair(a, b) : std::make_pair(b, a));
                    if (edgeUse.end() != found && found->second > 0)
                        --found->second;
                }
                if (keepsFace(distinct, mapped) && faceArea(mapped) > minimumArea) {
                    const size_t mappedCount = mapped.size();
                    for (size_t i = 0; i < mappedCount; ++i) {
                        const size_t a = mapped[i];
                        const size_t b = mapped[(i + 1) % mappedCount];
                        ++edgeUse[a < b ? std::make_pair(a, b) : std::make_pair(b, a)];
                        attachFace(a, other);
                    }
                    m_remeshedPolygons[other] = std::move(mapped);
                } else {
                    dropped[other] = 1;
                    ++m_extractionStats.degenerateFacesRemoved;
                }
                if (other == faceIndex)
                    ++m_extractionStats.aspectClampedFaces;
            }
        }

        bool removedAny = false;
        for (const char flag : dropped) {
            if (!flag)
                continue;
            removedAny = true;
            break;
        }
        if (removedAny) {
            std::vector<std::vector<size_t>> kept;
            kept.reserve(m_remeshedPolygons.size());
            for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
                if (dropped[faceIndex])
                    continue;
                kept.push_back(std::move(m_remeshedPolygons[faceIndex]));
            }
            m_remeshedPolygons = std::move(kept);
        }
        if (0 == merged && !removedAny)
            break;
        // The absorbed vertices are unreferenced now; compacting per round keeps the
        // position and uv arrays from carrying them into the next round's tables.
        compactVertices();
        rebuildHalfEdges();
    }

    // A collapse can leave two faces reading the same corner list: the pair still
    // counts as two faces per shared edge, but a caller comparing faces sees a
    // duplicate, and the validate pass already decided a duplicate is worth removing.
    if (m_extractionStats.aspectClampedEdges > 0) {
        std::set<std::vector<size_t>> keptFaces;
        std::vector<std::vector<size_t>> kept;
        kept.reserve(m_remeshedPolygons.size());
        for (auto& face : m_remeshedPolygons) {
            std::vector<size_t> key(face);
            std::sort(key.begin(), key.end());
            if (!keptFaces.insert(key).second) {
                ++m_extractionStats.duplicateFacesRemoved;
                continue;
            }
            kept.push_back(std::move(face));
        }
        m_remeshedPolygons = std::move(kept);
        compactVertices();
        rebuildHalfEdges();
    }

    size_t tooLong = 0;
    for (const auto& face : m_remeshedPolygons) {
        if (4 != face.size())
            continue;
        double longestSide = 0.0;
        size_t longestSideIndex = 0;
        if (measureAspect(face, &longestSide, &longestSideIndex) > maximumAspect)
            ++tooLong;
    }
    m_extractionStats.facesTooLongRemaining = tooLong;
    if (m_extractionStats.aspectClampedEdges > 0 || tooLong > 0) {
        Log::write(Log::Debug, "Aspect clamp: " + std::to_string(m_extractionStats.aspectClampedEdges) + " collapse(s) on " + std::to_string(m_extractionStats.aspectClampedFaces) + " face(s), " + std::to_string(m_extractionStats.aspectRejectedFaces) + " rejected, " + std::to_string(tooLong) + " quad(s) still over " + std::to_string(maximumAspect));
    }
    // Not a debug line: a face over the threshold the caller stated is a promise
    // kept or broken, and it used to be visible only with --log-level debug.  The
    // residual is structural - collapsing the short side would give some edge a
    // third face - so saying "the clamp is best effort" is the honest report.
    if (tooLong > 0) {
        Log::write(Log::Normal, "Aspect clamp: " + std::to_string(tooLong) + " quad(s) still over " + std::to_string(maximumAspect) + " - their short side cannot be collapsed without giving an edge a third face");
    }
}

namespace {

    Vector3 closestPointOnTriangle(const Vector3& p,
        const Vector3& a, const Vector3& b, const Vector3& c)
    {
        const auto ab = b - a;
        const auto ac = c - a;
        const auto ap = p - a;
        double d1 = Vector3::dotProduct(ab, ap);
        double d2 = Vector3::dotProduct(ac, ap);
        if (d1 <= 0.0 && d2 <= 0.0)
            return a;

        const auto bp = p - b;
        double d3 = Vector3::dotProduct(ab, bp);
        double d4 = Vector3::dotProduct(ac, bp);
        if (d3 >= 0.0 && d4 <= d3)
            return b;

        double vc = d1 * d4 - d3 * d2;
        if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) {
            double denom = d1 - d3;
            double v = 0.0 != denom ? d1 / denom : 0.0;
            return a + v * ab;
        }

        const auto cp = p - c;
        double d5 = Vector3::dotProduct(ab, cp);
        double d6 = Vector3::dotProduct(ac, cp);
        if (d6 >= 0.0 && d5 <= d6)
            return c;

        double vb = d5 * d2 - d1 * d6;
        if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) {
            double denom = d2 - d6;
            double w = 0.0 != denom ? d2 / denom : 0.0;
            return a + w * ac;
        }

        double va = d3 * d6 - d5 * d4;
        if (va <= 0.0 && (d4 - d3) >= 0.0 && (d5 - d6) >= 0.0) {
            double denom = (d4 - d3) + (d5 - d6);
            double w = 0.0 != denom ? (d4 - d3) / denom : 0.0;
            return b + w * (c - b);
        }

        double denom = va + vb + vc;
        if (0.0 == denom)
            return a;
        double v = vb / denom;
        double w = vc / denom;
        return a + ab * v + ac * w;
    }

}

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
            const Vector3 candidate = closestPointOnTriangle(position,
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
    buildCreaseMask(m_remeshedVertices, m_remeshedPolygons, edges,
        *m_vertices, *m_triangles, tree, averageEdgeLength, m_sharpEdgeDegrees,
        &creaseVertexMask);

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
                const auto candidate = closestPointOnTriangle(position,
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
                    const double factor = creaseVertexMask[i] ? 0.1 : smoothFactor;
                    smoothedVertices[i] = m_remeshedVertices[i] + factor * (center - m_remeshedVertices[i]);
                }
            });
        tbb::parallel_for(tbb::blocked_range<size_t>(0, smoothedVertices.size()),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t i = range.begin(); i != range.end(); ++i) {
                    if (locked[i] || neighbors[i].empty())
                        continue;
                    Vector3 projected;
                    if (projectToTargetMesh(smoothedVertices[i], &projected))
                        smoothedVertices[i] = projected;
                }
            });
        m_remeshedVertices = std::move(smoothedVertices);
    }
}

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
        std::unordered_map<Edge, std::vector<size_t>, CleanupEdgeHash> edgeFaces;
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
    std::unordered_set<Edge, CleanupEdgeHash> rejectedDiagonals;
    std::unordered_set<size_t> collapsedVertices;
    size_t collapseCount = 0;

    // The adjacency and the duplicate face index are built once and patched for the
    // faces an operation rewrites.  Rebuilding them for the whole polygon set once
    // per collapse was the dominant cost of this pass.
    std::unordered_map<Edge, std::vector<size_t>, CleanupEdgeHash> edgeFaces;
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
        ++faceHashCounts[canonicalFaceHash(face)];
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
        const auto hashIt = faceHashCounts.find(canonicalFaceHash(face));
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
                const auto hashIt = faceHashCounts.find(canonicalFaceHash(m_remeshedPolygons[faceIndex]));
                if (faceHashCounts.end() != hashIt && 0 == --hashIt->second)
                    faceHashCounts.erase(hashIt);
            }
            for (const auto& replacement : replacements) {
                if (replacement.empty())
                    continue;
                const uint64_t hash = canonicalFaceHash(replacement);
                if (faceHashCounts.end() != faceHashCounts.find(hash)) {
                    valid = false;
                    break;
                }
                faceHashCounts[hash] = 1;
                insertedHashes.push_back(hash);
            }
        }
        if (valid) {
            std::unordered_map<Edge, size_t, CleanupEdgeHash> addedEdgeCounts;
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
                ++faceHashCounts[canonicalFaceHash(m_remeshedPolygons[faceIndex])];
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
    CleanupAdjacency adj;
    std::unordered_set<uint64_t> existingFaces;
    existingFaces.reserve(m_remeshedPolygons.size());
    for (const auto& face : m_remeshedPolygons)
        existingFaces.insert(canonicalFaceHash(face));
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
            if (existingFaces.end() != existingFaces.find(canonicalFaceHash(merged)))
                continue;
            if (Vector3::dotProduct(faceNormal(firstFace) + faceNormal(secondFace),
                    faceNormal(merged))
                <= 0.0)
                continue;

            existingFaces.erase(canonicalFaceHash(firstFace));
            existingFaces.erase(canonicalFaceHash(secondFace));
            existingFaces.insert(canonicalFaceHash(merged));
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
        std::unordered_map<Edge, std::vector<size_t>, CleanupEdgeHash> edgeFaces;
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
            existingFaces.insert(canonicalFaceHash(face));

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
                        || existingFaces.end() != existingFaces.find(canonicalFaceHash(quad))) {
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
                existingFaces.insert(canonicalFaceHash(quad));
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
    CleanupAdjacency adj;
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
                    std::unordered_map<Edge, size_t, CleanupEdgeHash> addedEdgeCounts;
                    for (const auto& face : rewritten) {
                        if (!uniqueFaces.insert(canonicalFaceHash(face)).second) {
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
        std::unordered_map<Edge, std::vector<size_t>, CleanupEdgeHash> edgeFaces;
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
    CleanupAdjacency adj;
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
    CleanupAdjacency adj;
    std::unordered_set<uint64_t> existingFaces;
    existingFaces.reserve(m_remeshedPolygons.size());
    for (const auto& face : m_remeshedPolygons)
        existingFaces.insert(canonicalFaceHash(face));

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
                if (existingFaces.end() != existingFaces.find(canonicalFaceHash(face1))
                    || existingFaces.end() != existingFaces.find(canonicalFaceHash(face2)))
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

            existingFaces.erase(canonicalFaceHash(firstFace));
            existingFaces.erase(canonicalFaceHash(secondFace));
            existingFaces.insert(canonicalFaceHash(bestFace1));
            existingFaces.insert(canonicalFaceHash(bestFace2));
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

    std::unordered_set<Edge, CleanupEdgeHash> rejectedEdges;
    std::unordered_set<size_t> collapsedVertices;
    size_t collapseCount = 0;

    // The edge and vertex adjacency used to be rebuilt from the whole polygon set
    // once per accepted collapse, which made this pass quadratic in the number of
    // collapses.  Both indices are now built once and patched for the handful of
    // faces an operation actually rewrites; dissolved faces are left empty in place
    // so face indices stay stable.
    std::unordered_map<Edge, std::vector<size_t>, CleanupEdgeHash> edgeFaces;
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
        std::unordered_map<Edge, size_t, CleanupEdgeHash> touchedEdgeCounts;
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
                if (!touchedFaces.insert(canonicalFaceHash(candidate)).second) {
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

    std::unordered_set<Edge, CleanupEdgeHash> rejectedEdges;
    std::unordered_set<size_t> mergedVertices;
    size_t mergeCount = 0;

    // The adjacency and the duplicate face index are built once and patched for
    // the faces a merge rewrites; rebuilding them for the whole polygon set once
    // per merge was the bulk of this pass.
    std::unordered_map<Edge, std::vector<size_t>, CleanupEdgeHash> edgeFaces;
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
        ++faceHashCounts[canonicalFaceHash(face)];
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
        const auto hashIt = faceHashCounts.find(canonicalFaceHash(face));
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
                const auto hashIt = faceHashCounts.find(canonicalFaceHash(m_remeshedPolygons[faceIndex]));
                if (faceHashCounts.end() != hashIt && 0 == --hashIt->second)
                    faceHashCounts.erase(hashIt);
            }
            for (const auto& replacement : replacements) {
                const uint64_t hash = canonicalFaceHash(replacement);
                if (faceHashCounts.end() != faceHashCounts.find(hash)) {
                    valid = false;
                    break;
                }
                faceHashCounts[hash] = 1;
                insertedHashes.push_back(hash);
            }
        }
        if (valid) {
            std::unordered_map<Edge, size_t, CleanupEdgeHash> keepEdgeCounts;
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
                ++faceHashCounts[canonicalFaceHash(m_remeshedPolygons[faceIndex])];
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
