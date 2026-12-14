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
//   quadextractor_optimize.cpp     local topology energy climb, patch requad driver
//   quadextractor_requadloop.cpp   patch bookkeeping, boundary loop, corner ranks
//   quadextractor_requadsolve.cpp  quadrangulation search, commit, patch growth
//   quadextractor_patterns.cpp     valence balancing (edge switching)
//   quadextractor_merges.cpp       doublet quad merging
//   quadextractor_collapses.cpp    valence lowering (three-valence collapses)
//   quadextractor_finalize.cpp     weld, manifold repair, validate, aspect clamp
//   quadextractor_surface.cpp      source surface projection and smoothing
//   quadextractor_quadopt.cpp      high valence splits, tangential quality

#include <AutoRemesher/PositionKey>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <core/base/environment.h>
#include <core/base/logging.h>
#include <core/extract/qexextractor.h>
#include <core/extract/quadextractor_impl.h>
#include <core/extract/quadextractor_internal.h>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
namespace AutoRemesher {

QuadExtractor::QuadExtractor(const std::vector<Vector3>* vertices,
    const std::vector<std::vector<size_t>>* triangles,
    const std::vector<std::vector<Vector2>>* triangleUvs)
    : m_impl(std::make_unique<Impl>())
{
    m_impl->input.vertices = vertices;
    m_impl->input.triangles = triangles;
    m_impl->input.triangleUvs = triangleUvs;
}

QuadExtractor::~QuadExtractor() = default;
QuadExtractor::QuadExtractor(QuadExtractor&&) noexcept = default;
QuadExtractor& QuadExtractor::operator=(QuadExtractor&&) noexcept = default;

const std::vector<Vector3>& QuadExtractor::remeshedVertices() const
{
    return m_impl->output.vertices;
}

const std::vector<Vector2>& QuadExtractor::remeshedVertexUvs() const
{
    return m_impl->output.vertexUvs;
}

const std::vector<std::vector<size_t>>& QuadExtractor::remeshedQuads() const
{
    return m_impl->output.polygons;
}

const QuadExtractor::ExtractionStats& QuadExtractor::extractionStats() const
{
    return m_impl->ctrl.stats;
}

const std::vector<std::pair<Vector3, Vector3>>& QuadExtractor::extractedConnections() const
{
    return m_impl->output.extractedConnections;
}

const std::vector<uint8_t>& QuadExtractor::extractedConnectionMoved() const
{
    return m_impl->output.extractedConnectionMoved;
}

void QuadExtractor::setOriginalTriangleUvs(const std::vector<std::vector<Vector2>>* originalTriangleUvs)
{
    m_impl->input.originalTriangleUvs = originalTriangleUvs;
}

void QuadExtractor::setSingularVertices(const std::vector<size_t>* singularVertices)
{
    m_impl->input.singularVertices = singularVertices;
}

void QuadExtractor::setProjectionSurface(const std::vector<Vector3>* vertices,
    const std::vector<std::vector<size_t>>* triangles,
    const std::vector<int>* faceMaterialIds)
{
    m_impl->proj.vertices = vertices;
    m_impl->proj.triangles = triangles;
    m_impl->proj.faceMaterialIds = faceMaterialIds;
    m_impl->proj.tree.reset();
    m_impl->proj.faceNormals.clear();
}

void QuadExtractor::setFeatureGraph(const FeatureGraph* featureGraph)
{
    m_impl->input.featureGraph = featureGraph;
}

void QuadExtractor::setProgressHandler(ProgressHandler progressHandler)
{
    m_impl->ctrl.progressHandler = std::move(progressHandler);
}

void QuadExtractor::setExtractionOptions(const ExtractionOptions& options)
{
    m_impl->ctrl.options = options;
}

void QuadExtractor::setPositionTolerance(double tolerance)
{
    m_impl->ctrl.options.positionTolerance = tolerance;
}

void QuadExtractor::setIslandAreaFraction(double fraction)
{
    m_impl->ctrl.options.islandAreaFraction = fraction;
}

void QuadExtractor::setWeldPatches(bool weld)
{
    m_impl->ctrl.options.weldPatches = weld;
}

void QuadExtractor::setGradedHoleFilling(bool graded)
{
    m_impl->ctrl.options.gradedHoleFilling = graded;
}

void QuadExtractor::setProjectedHoleCaps(bool projected)
{
    m_impl->ctrl.options.projectedHoleCaps = projected;
}

void QuadExtractor::setSealClosedInputHoles(bool seal)
{
    m_impl->ctrl.options.sealClosedInputHoles = seal;
}

void QuadExtractor::setHoleLengthThresholds(double smallEdges, double largeEdges)
{
    m_impl->ctrl.holeSmallEdges = smallEdges > 0.0 ? smallEdges : 0.0;
    m_impl->ctrl.holeLargeEdges = largeEdges > 0.0 ? largeEdges : 0.0;
}

void QuadExtractor::setHoleTargetEdgeLength(double targetEdgeLength)
{
    m_impl->ctrl.holeTargetEdgeLength = targetEdgeLength > 0.0 ? targetEdgeLength : 0.0;
}

void QuadExtractor::setCleanDegenerate(bool enabled)
{
    m_impl->ctrl.options.cleanDegenerate = enabled;
}

void QuadExtractor::setMaximumAspect(double maximumAspect)
{
    m_impl->ctrl.options.maximumAspect = maximumAspect;
}

void QuadExtractor::setSharpEdgeDegrees(double degrees)
{
    m_impl->ctrl.options.sharpEdgeDegrees = degrees;
}

void QuadExtractor::setLocalRemesh(bool enabled)
{
    m_impl->ctrl.options.localRemesh = enabled;
}

bool QuadExtractor::extract()
{
    return m_impl->extract();
}

// The pass order as a declaration.  A stage may run twice (fixHoles does), but it
// may not run before a stage it is declared after.  Returning false here fails the
// island instead of shipping the different mesh a silent reorder would produce.
bool QuadExtractor::Impl::enterStage(ExtractStage stage)
{
    static const char* const stageNames[StageCount] = {
        "extract",
        "fixHoles",
        "topologyCleanup",
        "compact",
        "smooth",
        "relax",
        "weldCoincident",
        "validate",
        "seal",
        "clampAspect",
        "localRemesh",
    };
    if ((int)stage < ctrl.lastStage) {
        ctrl.stageOrderBroken = true;
        Log::write(Log::Normal,
            std::string("QuadExtractor: stage \"") + stageNames[stage]
                + "\" ran after \"" + stageNames[ctrl.lastStage]
                + "\"; the passes are ordered because each one leaves the mesh in a"
                  " state the next expects, so this island is refused instead of"
                  " returning a different mesh");
        return false;
    }
    ctrl.lastStage = (int)stage;
    return true;
}

bool QuadExtractor::Impl::extract()
{
    if (ctrl.extractEntered) {
        Log::write(Log::Normal,
            "QuadExtractor::Impl::extract() is single-shot: the half-edge set and the output "
            "arrays carry the previous run, so a second call would drop most faces. "
            "Construct a new instance per extraction.\n");
        return false;
    }
    ctrl.extractEntered = true;
    // The fractions are the measured share of extraction each step costs.  The
    // topology cleanup passes at the end are over half of it, so they report
    // individually instead of as one long silent block.
    const auto report = [this](float fraction, const char* name) {
        if (ctrl.progressHandler)
            ctrl.progressHandler(fraction, name);
    };
    // Which cleanup pass actually costs the time is not obvious from the outside:
    // they all look like "walk the faces and reconnect a few".  With
    // AR_TRACE_TOPO=1 each pass prints its own wall clock, so the optimisation
    // effort goes where the seconds are instead of where the code is longest.
    const bool traceTopologyCost = nullptr != getEnvironment("AR_TRACE_TOPO");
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
    PositionKey::setTolerance(ctrl.options.positionTolerance > 0.0 ? ctrl.options.positionTolerance : 1e-5);
    ctrl.stats = ExtractionStats();
    ctrl.lastStage = -1;
    ctrl.stageOrderBroken = false;

    QExResult qex;
    bool qexExtracted = false;
    timedPass("extractQuadMeshQEx", [&]() { qexExtracted = (nullptr == getEnvironment("AR_LEGACY_EXTRACT")) && extractQuadMeshQEx(*input.vertices, *input.triangles, *input.triangleUvs, &qex); });

    // QEx acceptance gate.  The lattice walk can come back with a nearly empty
    // polygon set on a cover it could not trace (a pathological transform, a chart
    // that folds); shipping that would answer a twenty-thousand-face promise with
    // a thousand faces.  Judge it by coverage - one unit cell per quad, so a
    // healthy run lands near 1.0 - and by how many of the polygons it did return
    // have area.  Both thresholds sit far below any normal run: this catches
    // "nothing came out", it does not second-guess an extractor whose count is a
    // little off.
    if (qexExtracted) {
        double coverUvArea = 0.0;
        if (nullptr != input.triangleUvs) {
            for (const auto& uv : *input.triangleUvs) {
                if (uv.size() < 3)
                    continue;
                double area2 = 0.0;
                for (size_t i = 0; i < uv.size(); ++i) {
                    const Vector2& a = uv[i];
                    const Vector2& b = uv[(i + 1) % uv.size()];
                    area2 += a.x() * b.y() - b.x() * a.y();
                }
                coverUvArea += std::fabs(area2) * 0.5;
            }
        }
        size_t nonDegenerate = 0;
        for (const auto& polygon : qex.polygons) {
            if (polygon.size() < 3)
                continue;
            bool inRange = true;
            for (const size_t vertex : polygon) {
                if (vertex >= qex.vertices.size()) {
                    inRange = false;
                    break;
                }
            }
            if (!inRange)
                continue;
            const Vector3& origin = qex.vertices[polygon[0]];
            double area2 = 0.0;
            for (size_t i = 1; i + 1 < polygon.size(); ++i) {
                area2 += Vector3::crossProduct(qex.vertices[polygon[i]] - origin,
                    qex.vertices[polygon[i + 1]] - origin)
                             .length();
            }
            if (area2 > 0.0)
                ++nonDegenerate;
        }
        ctrl.stats.qexCoverage = coverUvArea > 0.0
            ? static_cast<double>(qex.polygons.size()) / coverUvArea
            : 0.0;
        const bool emptyResult = qex.polygons.empty() || 0 == nonDegenerate;
        const bool lowCoverage = coverUvArea >= 64.0
            && static_cast<double>(qex.polygons.size()) < 0.20 * coverUvArea;
        const bool degenerateHeavy = qex.polygons.size() >= 16
            && nonDegenerate * 2 < qex.polygons.size();
        if (emptyResult || lowCoverage || degenerateHeavy) {
            ctrl.stats.qexFallback = true;
            std::ostringstream message;
            message << "QEx coverage gate: " << qex.polygons.size() << " polygon(s), "
                    << nonDegenerate << " non-degenerate, over " << coverUvArea
                    << " cover cell(s) (coverage " << ctrl.stats.qexCoverage
                    << ", " << qex.skippedLoops
                    << " loop(s) skipped); the result is not a mesh, falling back to "
                       "the legacy extraction\n";
            Log::write(Log::Normal, message.str());
            qexExtracted = false;
        }
    }

    if (qexExtracted) {
        replaceRemeshedVertices(std::move(qex.vertices), std::move(qex.vertexUvs));
        output.polygons = std::move(qex.polygons);
        rebuildHalfEdges();
        if (traceTopologyCost)
            Log::write(Log::Normal, "[qex] v=" + std::to_string(output.vertices.size()) + " p=" + std::to_string(output.polygons.size()) + " unf=" + std::to_string(qex.unfoldedTriangles) + " val=" + std::to_string(qex.validTriangles) + " inv=" + std::to_string(qex.invalidTriangles) + " invTr=" + std::to_string(qex.invalidTransforms) + " he=" + std::to_string(qex.halfEdges) + " dF=" + std::to_string(qex.dropInvalidFace) + " dTr=" + std::to_string(qex.dropInvalidTransform) + " dEx=" + std::to_string(qex.dropNoExit) + " dQ=" + std::to_string(qex.dropNoQEnd) + " skL=" + std::to_string(qex.skippedLoops));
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
        output.extractedConnections.clear();
        output.extractedConnectionMoved.clear();
        output.extractedConnections.reserve(connections.size());
        std::vector<uint8_t> triangleMoved;
        if (nullptr != input.originalTriangleUvs
            && input.originalTriangleUvs->size() == input.triangleUvs->size()) {
            triangleMoved.assign(input.triangleUvs->size(), 0);
            for (size_t i = 0; i < triangleMoved.size(); ++i) {
                const auto& before = (*input.originalTriangleUvs)[i];
                const auto& after = (*input.triangleUvs)[i];
                for (size_t k = 0; k < 3 && k < before.size() && k < after.size(); ++k) {
                    if (before[k].x() != after[k].x() || before[k].y() != after[k].y()) {
                        triangleMoved[i] = 1;
                        break;
                    }
                }
            }
        }
        output.extractedConnectionMoved.reserve(connections.size());
        for (const auto& [firstPt, secondPt] : connections) {
            output.extractedConnections.emplace_back(crossPoints[firstPt],
                crossPoints[secondPt]);
            const auto edge = std::make_pair(std::min(firstPt, secondPt),
                std::max(firstPt, secondPt));
            if (graph.addedConnections.contains(edge)) {
                output.extractedConnectionMoved.push_back(2);
            } else if (!triangleMoved.empty()) {
                const size_t firstTriangle = crossPointSourceTriangles[firstPt];
                const size_t secondTriangle = crossPointSourceTriangles[secondPt];
                output.extractedConnectionMoved.push_back(
                    (triangleMoved[firstTriangle] || triangleMoved[secondTriangle]) ? 1 : 0);
            } else {
                output.extractedConnectionMoved.push_back(0);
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
            for (const auto& [firstIdx, secondIdx] : connections) {
                fprintf(fp, "l %zu %zu\n", 1 + firstIdx, 1 + secondIdx);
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
                auto [insertIt, inserted] = oldToNewMap.insert({ vertexIndex, edgeVertices.size() });
                if (inserted)
                    edgeVertices.push_back(crossPoints[vertexIndex]);
                return insertIt->second;
            };
            for (const auto& [vertexIdx, neighbors] : edgeConnectMap) {
                addEdgeVertex(vertexIdx);
                for (const auto& it2 : neighbors) {
                    addEdgeVertex(it2);
                }
            }
            FILE* fp = fopen("debug-quadextractor-edges.obj", "wb");
            for (size_t i = 0; i < edgeVertices.size(); ++i) {
                const auto& vertex = edgeVertices[i];
                fprintf(fp, "v %f %f %f\n", vertex.x(), vertex.y(), vertex.z());
            }
            for (const auto& [vertexIdx, neighbors] : edgeConnectMap) {
                for (const auto& it2 : neighbors)
                    fprintf(fp, "l %zu %zu\n", 1 + oldToNewMap[vertexIdx], 1 + oldToNewMap[it2]);
            }
            fclose(fp);
        }
#endif

        report(0.25f, "Extracting mesh");
        Log::write(Log::Debug, "Extract mesh...");
        extractMesh(crossPoints, crossPointUvs, crossPointSourceTriangles, edgeConnectMap, &output.polygons);
        Log::write(Log::Debug, "Extract mesh done");
    }
    if (!enterStage(StageExtract))
        return false;
    // The count the cover's prediction is about: everything fixHoles() adds from
    // here on is post-processing, and qexYield/postGain are measured across it.
    ctrl.stats.facesBeforeHoles = output.polygons.size();
    report(0.29f, "Fixing holes");
    fixHoles();
    if (!enterStage(StageFixHoles))
        return false;

#if AUTO_REMESHER_DEV
    {
        FILE* fp = fopen("debug-quadextractor-quads-withoutfix.obj", "wb");
        for (size_t i = 0; i < output.vertices.size(); ++i) {
            const auto& vertex = output.vertices[i];
            fprintf(fp, "v %f %f %f\n", vertex.x(), vertex.y(), vertex.z());
        }
        for (const auto& it : output.polygons) {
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
    if (ctrl.options.islandAreaFraction > 0.0 || ctrl.options.weldPatches)
        weldKeptPatches();
    while (removeNonManifoldFaces()) {
        changed = true;
        removeIsolatedFaces();
    }

    if (changed) {
        rebuildHalfEdges();
        fixHoles();
    }
    if (!enterStage(StageTopologyCleanup))
        return false;

    {
        std::set<size_t> usedVertices;
        for (const auto& face : output.polygons) {
            for (const auto& v : face)
                usedVertices.insert(v);
        }
        if (usedVertices.size() < output.vertices.size()) {
            std::unordered_map<size_t, size_t> oldToNew;
            compactRemeshedVerticesAscending(usedVertices, &oldToNew);
            for (auto& face : output.polygons) {
                for (auto& v : face)
                    v = oldToNew[v];
            }
        }
    }
    if (!enterStage(StageCompact))
        return false;

    report(0.31f, "Smoothing and projecting");
    Log::write(Log::Debug, "Smooth and project...");
    timedPass("smoothAndProject", [&]() { smoothAndProject(5); });
    Log::write(Log::Debug, "Smooth and project done");
    if (!enterStage(StageSmooth))
        return false;

    report(0.45f, "Switching high valence edges");
    timedPass("switchHighValenceEdges", [&]() { switchHighValenceEdges(); });
    report(0.58f, "Collapsing three valence diagonals");
    timedPass("collapseThreeValenceDiagonals", [&]() { collapseThreeValenceDiagonals(); });
    report(0.70f, "Merging double shared edge quads");
    timedPass("mergeDoubleSharedEdgeQuads", [&]() { mergeDoubleSharedEdgeQuads(); });
    report(0.82f, "Collapsing three valence corners");
    timedPass("collapseThreeValenceCorners", [&]() { collapseThreeValenceCorners(); });
    report(0.92f, "Collapsing three valence edge pairs");
    timedPass("collapseThreeValenceEdgePairs", [&]() { collapseThreeValenceEdgePairs(); });
    if (!enterStage(StageRelax))
        return false;
    // Closed inputs get one last look after the active cleanup passes, then the
    // aspect clamp runs geometric relaxation first and short-edge collapse fallback.
    // --local-remesh runs after the clamp on whatever non-quads are left, so a pure
    // quad ring keeps its faces and any fallback triangles can still be re-paired;
    // the quad quality passes close the run.
    report(0.94f, "Validating and sealing mesh");
    if (ctrl.options.sealClosedInputHoles) {
        // Duplicate cross points first: a boundary walk that visits one vertex
        // twice cannot be capped, only welded.
        timedPass("weldCoincidentVertices", [&]() { weldCoincidentVertices(); });
        if (!enterStage(StageWeldCoincident))
            return false;
    }
    if (ctrl.options.cleanDegenerate) {
        timedPass("validateRemeshedMesh", [&]() { validateRemeshedMesh(); });
        if (!enterStage(StageValidate))
            return false;
    }

    // Seal after validate, not before it: validate merges vertices and drops the
    // faces such a merge degenerates, which re-opens edges behind a seal that had
    // already closed everything.
    if (ctrl.options.sealClosedInputHoles) {
        timedPass("sealClosedInputHoles", [&]() {
            rebuildHalfEdges();
            fixHoles();
        });
        // Deliberately no removeIsolatedFaces() here: it keeps only the largest
        // island, which does clean up the one-face debris a cap can leave behind,
        // but on a model that is genuinely two parts it would delete half of it.
        // The debris shows up as an extra shell in the report instead, which is the
        // honest reading.
    }
    if (!enterStage(StageSeal))
        return false;
    if (ctrl.options.cleanDegenerate && ctrl.options.maximumAspect > 0.0) {
        report(0.96f, "Clamping quad aspect");
        timedPass("clampQuadAspect", [&]() { clampQuadAspect(ctrl.options.maximumAspect); });
        if (!enterStage(StageClampAspect))
            return false;
    }
    if (ctrl.options.localRemesh) {
        report(0.98f, "Optimising local topology");
        const size_t applied = optimizeLocalTopology(4000);
        const size_t patches = requadrangulateNonQuadPatches(2000);
        if (applied > 0 || patches > 0) {
            Log::write(Log::Debug, "Local topology optimisation applied " + std::to_string(applied) + " operation(s), " + std::to_string(patches) + " patch(es)");
            rebuildHalfEdges();
            if (ctrl.options.cleanDegenerate) {
                validateRemeshedMesh();
                if (ctrl.options.maximumAspect > 0.0)
                    clampQuadAspect(ctrl.options.maximumAspect);
            }
        }
    }
    report(0.995f, "Optimising quad quality");
    const size_t splits = [&]() {
        size_t count = 0;
        timedPass("splitHighValenceQuadVertices", [&]() { count = splitHighValenceQuadVertices(500); });
        return count;
    }();
    const size_t dipoleCollapses = [&]() {
        size_t count = 0;
        timedPass("collapseQuadValenceDipoles", [&]() { count = collapseQuadValenceDipoles(500); });
        return count;
    }();
    if (dipoleCollapses > 0)
        compactRemeshedVerticesIndexed();
    if (splits > 0 || dipoleCollapses > 0) {
        Log::write(Log::Debug, "Quad valence cleanup applied " + std::to_string(splits) + " split(s), " + std::to_string(dipoleCollapses) + " dipole collapse(s)");
        rebuildHalfEdges();
    }
    timedPass("optimizeTangentialQualityAndUntangle", [&]() { optimizeTangentialQualityAndUntangle(4); });
    // The crease row is the last thing the projection leaves loose, and every pass
    // above this line can move it again, so the ridge snap runs here: after the
    // final topology and the final projection, with its own fold guard standing in
    // for the validate pass that will not run again.
    timedPass("snapRidgeVerticesToSourceCreasePolylines", [&]() { snapRidgeVerticesToSourceCreasePolylines(); });
    if (!enterStage(StageLocalRemesh))
        return false;
    proj.tree.reset();
    std::vector<AxisAlignedBoudingBox>().swap(proj.boxes);
    std::vector<size_t>().swap(proj.indices);
    std::vector<Vector3>().swap(proj.faceNormals);
    detail::VertexFaceCsr().offsets.swap(graph.vertexFaceScratch.offsets);
    std::vector<uint32_t>().swap(graph.vertexFaceScratch.faces);
    graph.connectionInfos.clear();
    graph.addedConnections.clear();
    graph.halfEdges.clear();
    report(1.0f, "");

    // A uv the passes could not follow is worth less than no uv at all: the
    // transfer downstream would put a seam through the middle of a face.
    Log::write(Log::Debug, "Remeshed vertices:" + std::to_string(output.vertices.size()) + ", remeshed vertex uvs:" + std::to_string(output.vertexUvs.size()));
    if (output.vertexUvs.size() != output.vertices.size()) {
        Log::write(Log::Debug, "uv bookkeeping lost " + std::to_string(output.vertices.size()) + " vertex uv(s)");
        ++ctrl.stats.vertexUvsDropped;
        output.vertexUvs.clear();
    }

#if AUTO_REMESHER_DEV
    {
        FILE* fp = fopen("debug-quadextractor-quads.obj", "wb");
        for (size_t i = 0; i < output.vertices.size(); ++i) {
            const auto& vertex = output.vertices[i];
            fprintf(fp, "v %f %f %f\n", vertex.x(), vertex.y(), vertex.z());
        }
        for (const auto& it : output.polygons) {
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

void QuadExtractor::Impl::extractEdges(const std::set<std::pair<size_t, size_t>>& connections,
    std::unordered_map<size_t, std::unordered_set<size_t>>* edgeConnectMap)
{
    auto& graph = *edgeConnectMap;
    for (const auto& [firstPt, secondPt] : connections) {
        graph[firstPt].insert(secondPt);
        graph[secondPt].insert(firstPt);
    }
    simplifyGraph(graph);
}

void QuadExtractor::Impl::simplifyGraph(std::unordered_map<size_t, std::unordered_set<size_t>>& graph)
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
            if (delayPairs.contains(firstNeighbor) || delayPairs.contains(secondNeighbor)) {
                ++it;
                continue;
            }
            delayPairs.insert({ it->first, { firstNeighbor, secondNeighbor } });
            it = graph.erase(it);
        }
        if (delayPairs.empty())
            break;
        for (const auto& [vertex, neighbors] : delayPairs) {
            const auto& [firstNeighbor, secondNeighbor] = neighbors;
            graph[firstNeighbor].erase(vertex);
            graph[firstNeighbor].insert(secondNeighbor);
            graph[secondNeighbor].erase(vertex);
            graph[secondNeighbor].insert(firstNeighbor);
        }
    }
}

bool QuadExtractor::Impl::removeSingleEndpoints(std::vector<Vector3>* crossPoints,
    std::unordered_map<size_t, std::unordered_set<size_t>>* edgeConnectMap)
{
    bool removed = false;
    std::unordered_map<size_t, std::unordered_set<size_t>>& graph = *edgeConnectMap;
    std::vector<size_t> endpoints;
    for (const auto& [vertex, neighbors] : graph) {
        if (neighbors.size() != 1)
            continue;
        endpoints.push_back(vertex);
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
            if (auto findNeighbor = graph.find(neighbor); findNeighbor != graph.end()) {
                findNeighbor->second.erase(loopIndex);
                loopIndex = neighbor;
            } else {
                break;
            }
        }
    }
    return removed;
}

bool QuadExtractor::Impl::collapseTriangles(std::vector<Vector3>* crossPoints,
    std::vector<Vector2>* crossPointUvs,
    std::unordered_map<size_t, std::unordered_set<size_t>>* edgeConnectMap)
{
    auto& graph = *edgeConnectMap;

    std::set<std::tuple<size_t, size_t, size_t>> triangles;
    for (const auto& [level0, level1Set] : graph) {
        for (const auto& level1 : level1Set) {
            auto findLevel2 = graph.find(level1);
            if (findLevel2 == graph.end())
                continue;
            for (const auto& level2 : findLevel2->second) {
                if (level0 == level2)
                    continue;
                if (auto findLevel3 = graph.find(level2);
                    findLevel3 == graph.end() || !findLevel3->second.contains(level0))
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
            if (findCorner == graph.end() || !findCorner->second.contains(corners[j])) {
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

bool QuadExtractor::Impl::collapseShortEdges(std::vector<Vector3>* crossPoints,
    std::vector<Vector2>* crossPointUvs,
    std::unordered_map<size_t, std::unordered_set<size_t>>* edgeConnectMap)
{
    double totalLength = 0.0;
    size_t edgeCount = 0;
    std::map<std::pair<size_t, size_t>, double> edgeLengths;
    for (const auto& [vertex, neighbors] : *edgeConnectMap) {
        for (const auto& neighbor : neighbors) {
            if (edgeLengths.contains({ neighbor, vertex }))
                continue;
            double edgeLength = ((*crossPoints)[vertex] - (*crossPoints)[neighbor]).length();
            totalLength += edgeLength;
            edgeLengths.insert({ { vertex, neighbor }, edgeLength });
            ++edgeCount;
        }
    }
    if (0 == edgeCount)
        return false;
    double averageEdgeLength = totalLength / edgeCount;
    double collapsedLength = averageEdgeLength * 0.01;
    bool collapsed = false;
    for (const auto& [edge, length] : edgeLengths) {
        if (length > collapsedLength)
            continue;
        collapseEdge(crossPoints, crossPointUvs, edgeConnectMap, edge);
        collapsed = true;
    }
    return collapsed;
}

void QuadExtractor::Impl::collapseEdge(std::vector<Vector3>* crossPoints,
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
    if (!findSecondNeighbors->second.contains(edge.first))
        return;
    if (!findFirstNeighbors->second.contains(edge.second))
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

void QuadExtractor::Impl::extractMesh(std::vector<Vector3>& points,
    const std::vector<Vector2>& pointUvs,
    const std::vector<size_t>& pointSourceTriangles,
    std::unordered_map<size_t, std::unordered_set<size_t>>& edgeConnectMap,
    std::vector<std::vector<size_t>>* quads)
{
    std::unordered_map<size_t, Vector3> triangleNormals;
    for (size_t pointIndex = 0; pointIndex < pointSourceTriangles.size(); ++pointIndex) {
        const auto& it = pointSourceTriangles[pointIndex];
        const auto& triangleVertices = (*input.triangles)[it];
        auto triangleNormal = Vector3::normal((*input.vertices)[triangleVertices[0]],
            (*input.vertices)[triangleVertices[1]],
            (*input.vertices)[triangleVertices[2]]);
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
    // five ring is a pentagon in the output.  0.259 is cos(75 degrees), settled by
    // an A/B sweep, so it stays a constant rather than a knob.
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
    auto& halfEdges = graph.halfEdges;
    auto isConerUsed = [&](size_t previous, size_t current, size_t next) {
        if (corners.contains(std::make_tuple(previous, current, next)))
            return true;
        if (corners.contains(std::make_tuple(next, current, previous)))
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
            if (halfEdges.contains({ vertices[i], vertices[j] }))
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
        for (const auto& [level0, level0Neighbors] : edgeConnectMap) {
            (void)level0Neighbors;
            auto findLevel1 = edgeConnectMap.find(level0);
            if (findLevel1 == edgeConnectMap.end())
                continue;
            const auto& triangleVertices = (*input.triangles)[pointSourceTriangles[level0]];
            auto triangleNormal = Vector3::normal((*input.vertices)[triangleVertices[0]],
                (*input.vertices)[triangleVertices[1]],
                (*input.vertices)[triangleVertices[2]]);
            for (const auto& level1 : findLevel1->second) {
                auto findLevel2 = edgeConnectMap.find(level1);
                if (findLevel2 == edgeConnectMap.end())
                    continue;
                if (halfEdges.contains({ level0, level1 }) && halfEdges.contains({ level1, level0 }))
                    continue;
                for (const auto& level2 : findLevel2->second) {
                    if (level0 == level2)
                        continue;
                    auto findLevel3 = edgeConnectMap.find(level2);
                    if (findLevel3 == edgeConnectMap.end())
                        continue;
                    if (halfEdges.contains({ level1, level2 }) && halfEdges.contains({ level2, level1 }))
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
                        if (halfEdges.contains({ level2, level3 }) && halfEdges.contains({ level3, level2 }))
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
                                if (halfEdges.contains({ level3, level4 }) && halfEdges.contains({ level4, level3 }))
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
                                        if (halfEdges.contains({ level4, level5 }) && halfEdges.contains({ level5, level4 }))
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
                                                if (halfEdges.contains({ level5, level6 }) && halfEdges.contains({ level6, level5 }))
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

    // The quads above index the cross points, so the cover uvs come across in the
    // same order and the whole cleanup chain below only ever has to follow the
    // vertex array.  points belongs to the caller, which is why this copies.
    replaceRemeshedVertices(std::vector<Vector3>(points), std::vector<Vector2>(pointUvs));
}

std::map<size_t, size_t> QuadExtractor::Impl::compactRemeshedVertices()
{
    std::map<size_t, size_t> oldToNew;
    std::vector<Vector3> compactedVertices;
    std::vector<Vector2> compactedUvs;
    const bool uvsInStep = output.vertexUvs.size() == output.vertices.size();
    compactedVertices.reserve(output.vertices.size());
    if (uvsInStep)
        compactedUvs.reserve(output.vertices.size());
    for (const auto& face : output.polygons) {
        for (const auto vertex : face) {
            if (oldToNew.contains(vertex))
                continue;
            oldToNew[vertex] = compactedVertices.size();
            compactedVertices.push_back(output.vertices[vertex]);
            if (uvsInStep)
                compactedUvs.push_back(output.vertexUvs[vertex]);
        }
    }
    for (auto& face : output.polygons) {
        for (auto& vertex : face)
            vertex = oldToNew.at(vertex);
    }
    if (uvsInStep)
        replaceRemeshedVertices(std::move(compactedVertices), std::move(compactedUvs));
    else
        replaceRemeshedVertices(std::move(compactedVertices));
    return oldToNew;
}

std::vector<size_t> QuadExtractor::Impl::compactRemeshedVerticesIndexed()
{
    const size_t absent = std::numeric_limits<size_t>::max();
    std::vector<size_t> oldToNew(output.vertices.size(), absent);
    std::vector<Vector3> compactedVertices;
    std::vector<Vector2> compactedUvs;
    const bool uvsInStep = output.vertexUvs.size() == output.vertices.size();
    compactedVertices.reserve(output.vertices.size());
    if (uvsInStep)
        compactedUvs.reserve(output.vertices.size());
    for (const auto& face : output.polygons) {
        for (const auto vertex : face) {
            if (absent != oldToNew[vertex])
                continue;
            oldToNew[vertex] = compactedVertices.size();
            compactedVertices.push_back(output.vertices[vertex]);
            if (uvsInStep)
                compactedUvs.push_back(output.vertexUvs[vertex]);
        }
    }
    for (auto& face : output.polygons)
        for (auto& vertex : face)
            vertex = oldToNew[vertex];
    if (uvsInStep)
        replaceRemeshedVertices(std::move(compactedVertices), std::move(compactedUvs));
    else
        replaceRemeshedVertices(std::move(compactedVertices));
    return oldToNew;
}

}
