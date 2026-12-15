/*
 *  Copyright (c) 2026 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved.
 *
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:
 *
 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */

// Island output merging, UV channel consolidation, budget/diagnostics rollup,
// and phase timing report generation, split from autoremesher.cpp to keep
// translation units well under the R8 file size budget.

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/UvTransfer>
#include <AutoRemesher/UvUnwrap>
#include <core/base/environment.h>
#include <core/base/logging.h>
#include <core/pipeline/autoremesher_impl.h>
#include <core/pipeline/autoremesher_internal.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <sstream>
#include <utility>

namespace AutoRemesher {

void AutoRemesher::mergeIslandOutputs(std::vector<detail::ParameterizationThread>& parameterizationThreads,
    bool hasFaceMaterials,
    size_t islandTargetFloored,
    size_t budgetEfficiencyClamped)
{
    // Merge the legacy [param] preview buffers.  They are an entire second copy
    // of the mesh and nothing in the tree reads them, so they are only filled
    // when the caller asked for them with setCaptureDebugSnapshots(true); the
    // per-thread scratch is released either way.
    m_impl->result.isotropicTriangleUvs.clear();
    m_impl->result.isotropicOriginalTriangleUvs.clear();
    if (m_impl->coreConfig.captureDebugSnapshots) {
        // Island UVs, singular positions and the raw extraction connections.
        for (size_t i = 0; i < parameterizationThreads.size(); ++i) {
            auto& thread = parameterizationThreads[i];
            if (thread.capturedUvs.empty())
                continue;
            m_impl->result.isotropicTriangleUvs.insert(m_impl->result.isotropicTriangleUvs.end(),
                thread.capturedUvs.begin(), thread.capturedUvs.end());
            m_impl->result.isotropicOriginalTriangleUvs.insert(m_impl->result.isotropicOriginalTriangleUvs.end(),
                thread.capturedOriginalUvs.begin(), thread.capturedOriginalUvs.end());
        }

        m_impl->result.isotropicSingularVertices.clear();
        for (size_t i = 0; i < parameterizationThreads.size(); ++i) {
            auto& thread = parameterizationThreads[i];
            if (thread.capturedSingularVertices.empty())
                continue;
            m_impl->result.isotropicSingularVertices.insert(m_impl->result.isotropicSingularVertices.end(),
                thread.capturedSingularVertices.begin(), thread.capturedSingularVertices.end());
        }

        m_impl->result.isotropicExtractedConnections.clear();
        m_impl->result.isotropicExtractedConnectionMoved.clear();
        for (auto& thread : parameterizationThreads) {
            m_impl->result.isotropicExtractedConnections.insert(m_impl->result.isotropicExtractedConnections.end(),
                thread.capturedExtractedConnections.begin(), thread.capturedExtractedConnections.end());
            m_impl->result.isotropicExtractedConnectionMoved.resize(m_impl->result.isotropicExtractedConnections.size()
                    - thread.capturedExtractedConnections.size(),
                0);
            m_impl->result.isotropicExtractedConnectionMoved.insert(m_impl->result.isotropicExtractedConnectionMoved.end(),
                thread.capturedExtractedConnectionMoved.begin(),
                thread.capturedExtractedConnectionMoved.end());
            m_impl->result.isotropicExtractedConnectionMoved.resize(m_impl->result.isotropicExtractedConnections.size(), 0);
        }
    }
    // Per-thread blocks whose last reader is above are released here;
    // capturedSingularVertexIndices and capturedUvs stay for the island loop
    // below - the extractor still holds the first, the UV transfer fallback
    // reads the second.
    for (auto& thread : parameterizationThreads) {
        std::vector<std::vector<Vector2>>().swap(thread.capturedOriginalUvs);
        std::vector<Vector3>().swap(thread.capturedSingularVertices);
        // Extraction already ran, so the extractor's view of these is done.
        std::vector<size_t>().swap(thread.capturedSingularVertexIndices);
        std::vector<std::pair<Vector3, Vector3>>().swap(thread.capturedExtractedConnections);
        std::vector<uint8_t>().swap(thread.capturedExtractedConnectionMoved);
    }
    // Signed area of a face in UV space; also the guard that keeps a degenerate
    // chart from collapsing a face.
    const auto polygonUvArea = [](const std::vector<Vector2>& faceUvs) {
        double area = 0.0;
        for (size_t i = 0; i < faceUvs.size(); ++i) {
            const Vector2& current = faceUvs[i];
            const Vector2& next = faceUvs[(i + 1) % faceUvs.size()];
            area += current.x() * next.y() - next.x() * current.y();
        }
        return 0.5 * area;
    };
    size_t uvPlanarFallbackFaces = 0;
    // Safety net for a face whose chart is unusable: project it onto its own
    // tangent plane.  Scale is local to the face, so such faces do not tile with
    // the chart, but they are usable instead of zero-area.
    const auto planarFaceUvs = [](const std::vector<Vector3>& vertices, const std::vector<size_t>& face) -> std::vector<Vector2> {
        std::vector<Vector2> result;
        if (face.size() < 3)
            return result;
        Vector3 origin = vertices[face[0]];
        Vector3 normal;
        for (size_t i = 0; i < face.size(); ++i) {
            const Vector3& current = vertices[face[i]];
            const Vector3& following = vertices[face[(i + 1) % face.size()]];
            normal = normal + Vector3((current.y() - following.y()) * (current.z() + following.z()), (current.z() - following.z()) * (current.x() + following.x()), (current.x() - following.x()) * (current.y() + following.y()));
        }
        if (!(normal.lengthSquared() > 0.0))
            return result;
        normal = normal.normalized();
        Vector3 axisU = vertices[face[1]] - origin;
        if (!(axisU.lengthSquared() > 0.0))
            return result;
        axisU = axisU.normalized();
        const Vector3 axisV = Vector3::crossProduct(normal, axisU);
        result.reserve(face.size());
        for (const size_t corner : face) {
            const Vector3 relative = vertices[corner] - origin;
            result.push_back(Vector2(Vector3::dotProduct(relative, axisU),
                Vector3::dotProduct(relative, axisV)));
        }
        return result;
    };

    m_impl->result.remeshedFaceUvs.clear();
    m_impl->result.remeshedVertexUvs.clear();
    m_impl->result.remeshedFaceMaterialIds.clear();
    m_impl->result.remeshedFaceCharts.clear();
    // Chart ids are per island, so they are rebased as the islands are appended.
    // One island without a partition (the transfer fallback) makes the whole array
    // useless, which is why completeness is tracked rather than patched up.
    size_t chartOffset = 0;
    bool chartsComplete = true;
    // Islands that produced quads but no chart id for them.  One of them makes the
    // whole array unusable (a face would have to borrow its neighbour's chart), so
    // the array is dropped below and this is the count of what the layout lost.
    size_t islandsWithoutCharts = 0;
    double uvCursor = 0.0;
    bool uvsComplete = m_impl->postConfig.exportUvs;

    // Both UV channels are produced: the extractor's per-vertex UVs (continuous
    // across any face that shares a vertex) and the per-face chart transfer
    // (correct where corners come from different charts of the cover).  The writer
    // picks per face, so a seam only exists where the cover really has one.
    bool vertexUvsPossible = m_impl->postConfig.exportUvs;
    if (vertexUvsPossible) {
        for (const auto& thread : parameterizationThreads) {
            if (nullptr == thread.remesher || thread.remesher->remeshedQuads().empty())
                continue;
            const std::vector<Vector2>& vertexUvs = thread.remesher->remeshedVertexUvs();
            if (vertexUvs.empty() || vertexUvs.size() != thread.remesher->remeshedVertices().size()) {
                vertexUvsPossible = false;
                break;
            }
        }
    }
    bool vertexUvsComplete = vertexUvsPossible;

    for (size_t i = 0; i < parameterizationThreads.size(); ++i) {
        auto& thread = parameterizationThreads[i];
        if (nullptr == thread.remesher)
            continue;
        const auto& quads = thread.remesher->remeshedQuads();
        if (quads.empty())
            continue;
        const auto& vertices = thread.remesher->remeshedVertices();

        std::vector<Vector2> islandVertexUvs;
        if (vertexUvsPossible) {
            islandVertexUvs = thread.remesher->remeshedVertexUvs();
            if (islandVertexUvs.size() != vertices.size())
                vertexUvsComplete = false;
        }

        std::vector<int> islandQuadMaterialIds;
        if (!thread.island->faceMaterialIds.empty()
            && thread.island->faceMaterialIds.size() == thread.island->triangles.size()) {
            islandQuadMaterialIds = detail::mapFaceMaterialsToCentroids(
                thread.island->vertices, thread.island->triangles, thread.island->faceMaterialIds,
                vertices, quads, thread.island->voxelSize);
        }

        std::vector<std::vector<Vector2>> islandFaceUvs;
        bool islandUvsOk = false;
        // The partition the unwrapper used, when this island went through it.  The
        // fallback below (transfer from the cover's own uvs) has no charts to report,
        // which is why a partial partition is thrown away rather than passed on.
        std::vector<int> islandCharts;
        if (m_impl->postConfig.exportUvs && !environmentPresent(EnvironmentVariable::LegacyUv)) {
            std::vector<Vector2> decoupledVertexUvs;
            if (unwrapAppearanceUvs(vertices, quads, m_impl->coreConfig.sharpEdgeDegrees,
                    &islandFaceUvs, &decoupledVertexUvs,
                    islandQuadMaterialIds.size() == quads.size() ? &islandQuadMaterialIds : nullptr,
                    &islandCharts, m_impl->postConfig.uvRelaxIterations)
                && islandFaceUvs.size() == quads.size()
                && islandCharts.size() == quads.size()) {
                islandUvsOk = true;
                if (m_impl->postConfig.uvPacking && decoupledVertexUvs.size() == vertices.size()) {
                    islandVertexUvs = std::move(decoupledVertexUvs);
                    vertexUvsPossible = true;
                }
            }
        }
        if (m_impl->postConfig.exportUvs && !islandUvsOk && !thread.capturedUvs.empty()
            && thread.capturedUvs.size() == thread.island->triangles.size()
            && !thread.island->vertices.empty()) {
            UvTransfer transfer(thread.island->vertices, thread.island->triangles, thread.capturedUvs);
            if (transfer.valid()) {
                islandUvsOk = true;
                islandFaceUvs.reserve(quads.size());
                for (const auto& quad : quads) {
                    if (quad.size() < 3) {
                        islandUvsOk = false;
                        break;
                    }
                    Vector3 centroid;
                    for (const size_t corner : quad)
                        centroid = centroid + vertices[corner];
                    centroid = centroid * (1.0 / (double)quad.size());
                    size_t triangleIndex = 0;
                    if (!transfer.locateTriangle(centroid, &triangleIndex)) {
                        islandUvsOk = false;
                        break;
                    }
                    std::vector<Vector2> cornerUvs;
                    cornerUvs.reserve(quad.size());
                    for (const size_t corner : quad) {
                        Vector2 uv;
                        if (!transfer.evaluate(vertices[corner], triangleIndex, &uv)) {
                            islandUvsOk = false;
                            break;
                        }
                        cornerUvs.push_back(uv);
                    }
                    if (!islandUvsOk)
                        break;
                    if (!(std::fabs(polygonUvArea(cornerUvs)) > 0.0)) {
                        const std::vector<Vector2> planar = planarFaceUvs(vertices, quad);
                        if (!planar.empty()) {
                            cornerUvs = planar;
                            ++uvPlanarFallbackFaces;
                        }
                    }
                    islandFaceUvs.push_back(cornerUvs);
                }
            }
        }

        // The charts are not cut here.  Cutting the mesh along a chart seam is not
        // a UV operation: it changed the topology of the output (558 shells and
        // 6,222 boundary edges where the corner layout had 3 and 12), so the seams
        // are written into the vt channel instead - one vt per face corner, which
        // is where a baker reads them.  The geometry below is therefore always the
        // extractor's own mesh.

        // One stripe per island in UV space: their cover solves are independent.
        double minU = 0.0;
        double maxU = 0.0;
        double minV = 0.0;
        double maxV = 0.0;
        bool haveUv = false;
        const auto consider = [&](const Vector2& uv) {
            minU = haveUv ? std::min(minU, uv.x()) : uv.x();
            maxU = haveUv ? std::max(maxU, uv.x()) : uv.x();
            minV = haveUv ? std::min(minV, uv.y()) : uv.y();
            maxV = haveUv ? std::max(maxV, uv.y()) : uv.y();
            haveUv = true;
        };
        if (vertexUvsComplete) {
            for (const auto& uv : islandVertexUvs)
                consider(uv);
        }
        if (islandUvsOk) {
            for (const auto& faceUvs : islandFaceUvs)
                for (const auto& uv : faceUvs)
                    consider(uv);
        }
        double shiftU = 0.0;
        double shiftV = 0.0;
        if (haveUv) {
            shiftU = uvCursor - minU;
            shiftV = -minV;
            uvCursor += (maxU - minU) * 1.1 + 1e-6;
        }
        if (vertexUvsComplete) {
            for (auto& uv : islandVertexUvs) {
                uv.setX(uv.x() + shiftU);
                uv.setY(uv.y() + shiftV);
            }
        }
        if (islandUvsOk) {
            for (auto& faceUvs : islandFaceUvs) {
                for (auto& uv : faceUvs) {
                    uv.setX(uv.x() + shiftU);
                    uv.setY(uv.y() + shiftV);
                }
            }
        }

        size_t vertexStartIndex = m_impl->result.remeshedVertices.size();
        m_impl->result.remeshedVertices.reserve(m_impl->result.remeshedVertices.size() + vertices.size());
        for (const auto& it : vertices) {
            m_impl->result.remeshedVertices.push_back(it);
        }
        for (const auto& it : quads) {
            std::vector<size_t> quad;
            quad.reserve(it.size());
            for (const auto& v : it)
                quad.push_back(vertexStartIndex + v);
            m_impl->result.remeshedQuads.push_back(quad);
        }
        if (islandQuadMaterialIds.size() == quads.size()) {
            m_impl->result.remeshedFaceMaterialIds.insert(m_impl->result.remeshedFaceMaterialIds.end(),
                islandQuadMaterialIds.begin(), islandQuadMaterialIds.end());
        } else if (hasFaceMaterials) {
            m_impl->result.remeshedFaceMaterialIds.resize(m_impl->result.remeshedQuads.size(), -1);
        }
        if (vertexUvsComplete && islandVertexUvs.size() == vertices.size()) {
            m_impl->result.remeshedVertexUvs.insert(m_impl->result.remeshedVertexUvs.end(),
                islandVertexUvs.begin(), islandVertexUvs.end());
        }
        if (islandUvsOk && islandFaceUvs.size() == quads.size()) {
            for (const auto& faceUvs : islandFaceUvs)
                m_impl->result.remeshedFaceUvs.push_back(faceUvs);
        }
        {
            int largestChart = -1;
            bool usable = islandCharts.size() == quads.size();
            for (const int chart : islandCharts) {
                if (chart < 0)
                    usable = false;
                largestChart = std::max(largestChart, chart);
            }
            if (usable && !quads.empty()) {
                for (const int chart : islandCharts)
                    m_impl->result.remeshedFaceCharts.push_back((int)(chartOffset + (size_t)chart));
                chartOffset += (size_t)largestChart + 1;
            } else if (!quads.empty()) {
                chartsComplete = false;
                ++islandsWithoutCharts;
            }
        }
        if (m_impl->postConfig.exportUvs && !islandUvsOk)
            uvsComplete = false;

        thread.capturedStats = thread.remesher->extractionStats();
        thread.hasCapturedStats = true;
        thread.remesher.reset();
        std::vector<std::vector<Vector2>>().swap(thread.capturedUvs);
        if (nullptr != thread.island)
            thread.island->releaseGeometryBuffers();
    }

    // Dropping a channel is the right call (a uv attached to the wrong vertex cuts a
    // seam through the middle of a face), but it is a loss the caller paid for by
    // asking for UVs, so it is counted instead of being left to be noticed in the
    // file.  A --no-uv run never gets here with postConfig.exportUvs set, which is
    // what keeps "turned off on purpose" out of the counter.
    bool chartsDropped = false;
    if (!chartsComplete || m_impl->result.remeshedFaceCharts.size() != m_impl->result.remeshedQuads.size()) {
        // A --no-uv run leaves the array empty on purpose, so only a run that asked
        // for UVs can lose the partition here.
        chartsDropped = m_impl->postConfig.exportUvs && !m_impl->result.remeshedQuads.empty();
        m_impl->result.remeshedFaceCharts.clear();
    }

    if (!vertexUvsComplete || m_impl->result.remeshedVertexUvs.size() != m_impl->result.remeshedVertices.size()) {
        m_impl->result.diagnostics.uvVertexChannelIncomplete = m_impl->postConfig.exportUvs;
        m_impl->result.remeshedVertexUvs.clear();
    }

    if (!uvsComplete || (m_impl->postConfig.exportUvs && m_impl->result.remeshedFaceUvs.size() != m_impl->result.remeshedQuads.size())) {
        if (m_impl->postConfig.exportUvs) {
            m_impl->result.diagnostics.uvVertexChannelIncomplete = true;
            m_impl->result.diagnostics.uvFaceChannelIncomplete = true;
        }
        m_impl->result.remeshedVertexUvs.clear();
        m_impl->result.remeshedFaceUvs.clear();
    } else {
        // One normalization for both channels, so a face that falls back to the
        // per-corner chart still lands on the same UV scale as its neighbours.
        bool haveUv = false;
        double minU = 0.0;
        double maxU = 0.0;
        double minV = 0.0;
        double maxV = 0.0;
        const auto consider = [&](const Vector2& uv) {
            minU = haveUv ? std::min(minU, uv.x()) : uv.x();
            maxU = haveUv ? std::max(maxU, uv.x()) : uv.x();
            minV = haveUv ? std::min(minV, uv.y()) : uv.y();
            maxV = haveUv ? std::max(maxV, uv.y()) : uv.y();
            haveUv = true;
        };
        for (const auto& uv : m_impl->result.remeshedVertexUvs)
            consider(uv);
        for (const auto& faceUvs : m_impl->result.remeshedFaceUvs)
            for (const auto& uv : faceUvs)
                consider(uv);
        const double extent = haveUv ? std::max(maxU - minU, maxV - minV) : 0.0;
        if (extent > 0.0) {
            const auto normalize = [&](Vector2* uv) {
                uv->setX((uv->x() - minU) / extent);
                uv->setY((uv->y() - minV) / extent);
            };
            for (auto& uv : m_impl->result.remeshedVertexUvs)
                normalize(&uv);
            for (auto& faceUvs : m_impl->result.remeshedFaceUvs)
                for (auto& uv : faceUvs)
                    normalize(&uv);
        }
    }

    // The global normalise above only guarantees "everything fits"; it does not
    // stop two charts from occupying the same square, which is exactly what makes
    // a bake smear.  Pack chart by chart afterwards, and keep the numbers so the
    // report can say what happened.
    packRemeshedUvs();
    if (!m_impl->result.uvPackResult.skipReason.empty()) {
        m_impl->result.diagnostics.uvPackSkipped = 1;
        m_impl->result.diagnostics.uvPackSkipReason = m_impl->result.uvPackResult.skipReason;
    }

    // Hole filling and patch selection are silent decisions made deep in the
    // extractor.  Sum what each island actually did so the caller can say
    // "3 holes filled, 1 left open, 2 patches dropped" instead of leaving the
    // user to count boundary edges in another tool.
    m_impl->result.holeStats = HoleStats();
    m_impl->result.aspectStats = AspectStats();
    m_impl->result.aspectStats.threshold = (m_impl->coreConfig.cleanDegenerate && m_impl->coreConfig.maximumAspect > 0.0) ? m_impl->coreConfig.maximumAspect : 0.0;
    m_impl->result.patchStats = PatchStats();
    m_impl->result.diagnostics = DiagnosticsStats();
    m_impl->result.diagnostics.uvPlanarFallbackFaces = uvPlanarFallbackFaces;
    m_impl->result.diagnostics.islandTargetFloored = islandTargetFloored;
    m_impl->result.diagnostics.budgetEfficiencyClamped = budgetEfficiencyClamped;
    for (const auto& thread : parameterizationThreads) {
        // Counted before the null check: a refused island is exactly the one with no
        // remesher left to read statistics from, and without this an island that
        // produced no faces shows up only as a total that came out short.
        if (thread.refused)
            ++m_impl->result.diagnostics.islandsRefused;
        if (thread.parameterizeFailed)
            ++m_impl->result.diagnostics.islandsParameterizeFailed;
        if (!thread.hasCapturedStats && nullptr == thread.remesher)
            continue;
        const QuadExtractor::ExtractionStats& stats = thread.hasCapturedStats
            ? thread.capturedStats
            : thread.remesher->extractionStats();
        m_impl->result.holeStats.filled += stats.holesFilled;
        m_impl->result.holeStats.ignored += stats.holesIgnored;
        m_impl->result.holeStats.facesAdded += stats.holeFacesAdded;
        m_impl->result.holeStats.sealedClosedInput += stats.holesSealedClosedInput;
        m_impl->result.holeStats.openBoundaryLoopsSkipped += stats.openBoundaryLoopsSkipped;
        m_impl->result.aspectStats.collapses += stats.aspectClampedEdges;
        m_impl->result.aspectStats.faces += stats.aspectClampedFaces;
        m_impl->result.aspectStats.rejected += stats.aspectRejectedFaces;
        m_impl->result.aspectStats.tooLongRemaining += stats.facesTooLongRemaining;
        m_impl->result.patchStats.kept += stats.patchesKept;
        m_impl->result.patchStats.dropped += stats.patchesDropped;
        m_impl->result.patchStats.weldedVertices += stats.weldedVertices;
        m_impl->result.diagnostics.vertexUvsDropped += stats.vertexUvsDropped;
        m_impl->result.diagnostics.qexFallbackIslands += stats.qexFallback ? 1 : 0;
        m_impl->result.diagnostics.qexCoverageMin = stats.qexCoverage > 0.0 ? std::min(m_impl->result.diagnostics.qexCoverageMin, stats.qexCoverage) : m_impl->result.diagnostics.qexCoverageMin;
    }

    // A dropped array is a real loss only when it had something in it; the island
    // count says how many islands reached the clear with no chart to give.
    if (chartsDropped)
        m_impl->result.diagnostics.chartsInferred = islandsWithoutCharts > 0 ? islandsWithoutCharts : 1;

    // The cover's budget-search samples are collected instead of thrown away:
    // requested vs predicted vs actual is the only evidence a caller (or a
    // regression gate) has that the target quads promise was reachable, and the
    // measured yield is what the next run should be told.
    m_impl->result.budgetSummary = BudgetSummary();
    {
        size_t requestedTotal = 0;
        size_t predictedTotal = 0;
        size_t extractedTotal = 0;
        double uvAreaTotal = 0.0;
        bool anyBudget = false;
        for (const auto& thread : parameterizationThreads) {
            const BudgetSummary& island = thread.parameterizer
                ? thread.parameterizer->budgetSummary()
                : thread.capturedBudgetSummary;
            if (!island.present)
                continue;
            anyBudget = true;
            // facesBeforeHoles is before fixHoles(), so the yield excludes caps.
            if (thread.hasCapturedStats)
                extractedTotal += thread.capturedStats.facesBeforeHoles;
            else if (nullptr != thread.remesher)
                extractedTotal += thread.remesher->extractionStats().facesBeforeHoles;
            uvAreaTotal += island.uvArea;
            m_impl->result.budgetSummary.efficiency = island.efficiency;
            m_impl->result.budgetSummary.tolerancePct = island.tolerancePct;
            m_impl->result.budgetSummary.source = island.source;
            m_impl->result.budgetSummary.diverged = m_impl->result.budgetSummary.diverged || island.diverged;
            m_impl->result.budgetSummary.clamped = m_impl->result.budgetSummary.clamped || island.clamped;
            // The cap is a property of the run, not of an island: every island gets
            // the same one, so the largest is the answer.
            m_impl->result.budgetSummary.attemptsRequested = std::max(m_impl->result.budgetSummary.attemptsRequested,
                island.attemptsRequested);
            m_impl->result.budgetSummary.attemptsAllowed = std::max(m_impl->result.budgetSummary.attemptsAllowed,
                island.attemptsAllowed);
            // #220 stage 1 diagnostics, summed over the islands.  The residual is a
            // maximum because one island with a bad seam is the run's answer, and
            // the one-line state comes from the island that spent the most rounds,
            // which is the one a reader is asking about.
            {
                BarrierPolishDiagnostics& polish = m_impl->result.budgetSummary.polish;
                polish.roundsRequested += island.polish.roundsRequested;
                polish.roundsSolved += island.polish.roundsSolved;
                polish.roundsNotConverged += island.polish.roundsNotConverged;
                polish.roundsEnergyUnchanged += island.polish.roundsEnergyUnchanged;
                polish.roundsSolveFailed += island.polish.roundsSolveFailed;
                polish.roundsRejected += island.polish.roundsRejected;
                polish.rejectedFoldsIncreased += island.polish.rejectedFoldsIncreased;
                polish.rejectedMinJacBelowThreshold += island.polish.rejectedMinJacBelowThreshold;
                polish.pinnedCutVertices += island.polish.pinnedCutVertices;
                polish.foldedFacesPinned += island.polish.foldedFacesPinned;
                polish.foldedFacesFree += island.polish.foldedFacesFree;
                polish.foldedFacesTotal += island.polish.foldedFacesTotal;
                if (island.polish.roundsRequested >= polish.lastStateRounds) {
                    polish.lastStateRounds = island.polish.roundsRequested;
                    polish.lastState = island.polish.lastState;
                    polish.lastReason = island.polish.lastReason;
                    polish.unfixedIntegerJumps = island.polish.unfixedIntegerJumps;
                    // The refused round is described by the same island as the
                    // state line: both answer "what happened in the island that
                    // spent the most rounds", and taking them from different
                    // islands would let the report describe two runs at once.
                    polish.lastRejectNegBefore = island.polish.lastRejectNegBefore;
                    polish.lastRejectNegAfter = island.polish.lastRejectNegAfter;
                    polish.lastRejectMinJacBefore = island.polish.lastRejectMinJacBefore;
                    polish.lastRejectMinJacAfter = island.polish.lastRejectMinJacAfter;
                    polish.lastRejectStiffenedBefore = island.polish.lastRejectStiffenedBefore;
                    polish.lastRejectStiffenedAfter = island.polish.lastRejectStiffenedAfter;
                    polish.lastRejectMaxStiffnessBefore = island.polish.lastRejectMaxStiffnessBefore;
                    polish.lastRejectMaxStiffnessAfter = island.polish.lastRejectMaxStiffnessAfter;
                }
                SeamDifferentialDiagnostics& seam = m_impl->result.budgetSummary.seam;
                seam.seamEdges += island.seam.seamEdges;
                seam.seamArcs += island.seam.seamArcs;
                seam.rotatedSeamEdges += island.seam.rotatedSeamEdges;
                seam.edgesOffLattice += island.seam.edgesOffLattice;
                seam.alignedEdgesOffLattice += island.seam.alignedEdgesOffLattice;
                seam.rotatedEdgesOffLattice += island.seam.rotatedEdgesOffLattice;
                seam.arcsInconsistent += island.seam.arcsInconsistent;
                seam.offLatticeVertices += island.seam.offLatticeVertices;
                seam.maxArcSpread = std::max(seam.maxArcSpread, island.seam.maxArcSpread);
                seam.maxFractionalResidual = std::max(seam.maxFractionalResidual,
                    island.seam.maxFractionalResidual);
                seam.maxRotatedFractionalResidual = std::max(seam.maxRotatedFractionalResidual,
                    island.seam.maxRotatedFractionalResidual);
            }
            requestedTotal += island.requested;
            predictedTotal += island.predicted;
            for (const auto& sample : island.attempts) {
                if (m_impl->result.budgetSummary.attempts.size() >= 24) {
                    m_impl->result.budgetSummary.attemptsTruncated = true;
                    break;
                }
                m_impl->result.budgetSummary.attempts.push_back(sample);
            }
        }
        m_impl->result.budgetSummary.present = anyBudget;
        m_impl->result.budgetSummary.requested = requestedTotal;
        m_impl->result.budgetSummary.predicted = predictedTotal;
        m_impl->result.budgetSummary.extracted = extractedTotal;
        m_impl->result.budgetSummary.uvArea = uvAreaTotal;
    }
}

void AutoRemesher::buildPhaseReport(const detail::RemeshTimingSnapshot& snapshot)
{
    m_impl->result.phaseReport.clear();
    m_impl->result.phaseTimings.clear();
    {
        std::ostringstream line;
        // Whole milliseconds hide the per-island steps on a mesh split into many
        // small islands, so keep one decimal place.
        const auto milliseconds = [](long long microseconds) {
            std::ostringstream value;
            value.setf(std::ios::fixed);
            value.precision(1);
            value << (double)microseconds / 1000.0 << " ms";
            return value.str();
        };
        // Every phase lands in two places at once: the line a human reads and the
        // record a script reads.  Keeping them in step here is the only way they
        // cannot drift apart.
        auto phase = [&](const char* name, long long microseconds, bool accumulated = false) {
            line.str(std::string());
            line << name << ": " << milliseconds(microseconds);
            m_impl->result.phaseReport.push_back(line.str());
            PhaseTiming timing;
            timing.name = name;
            timing.milliseconds = (double)microseconds / 1000.0;
            timing.accumulated = accumulated;
            m_impl->result.phaseTimings.push_back(timing);
        };

        line.str(std::string());
        line << "Islands: " << snapshot.islandCount
             << ", input triangles: " << m_impl->input.triangles.size();
        m_impl->result.phaseReport.push_back(line.str());

        phase("Analyze input topology", snapshot.analyzeUs);
        phase("Compute voxel size", snapshot.voxelUs);
        phase("Split into islands", snapshot.splitUs);
        phase("Build island contexts", snapshot.buildUs);

        line.str(std::string());
        if (snapshot.decimatedIslands > 0) {
            line << "Mesh simplifier: RAN on " << snapshot.decimatedIslands << " of "
                 << snapshot.islandsConsidered << " islands, "
                 << snapshot.trianglesBefore << " -> "
                 << snapshot.trianglesAfter << " triangles, "
                 << milliseconds(snapshot.decimateUs);
        } else {
            line << "Mesh simplifier: SKIPPED (no island above "
                 << (long long)detail::decimateTriggerRatio << "x target triangle count), "
                 << milliseconds(snapshot.decimateUs);
        }
        m_impl->result.phaseReport.push_back(line.str());
        {
            PhaseTiming timing;
            timing.name = "Mesh simplifier";
            timing.milliseconds = (double)snapshot.decimateUs / 1000.0;
            timing.accumulated = true;
            m_impl->result.phaseTimings.push_back(timing);
        }

        // The accumulated figures sum the islands, so on a multi-island mesh they
        // add up to more than the wall clock next to them.  That gap is the point:
        // accumulated / wall is how many cores the phase actually kept busy.
        phase("Adaptive target length field (accumulated)", snapshot.adaptiveFieldUs, true);
        phase("Isotropic remesh (accumulated)",
            snapshot.resampleTimeUs - snapshot.decimateUs - snapshot.adaptiveFieldUs, true);
        phase("Parameterize (accumulated)", snapshot.parameterizeTimeUs, true);
        phase("Quad extract (accumulated)", snapshot.extractTimeUs, true);

        {
            std::scoped_lock lock(m_impl->runtime.stageTimingMutex);
            std::sort(m_impl->runtime.stageTimes.begin(), m_impl->runtime.stageTimes.end(),
                [](const detail::StageTime& first, const detail::StageTime& second) {
                    return first.order < second.order;
                });
            for (const auto& it : m_impl->runtime.stageTimes) {
                line.str(std::string());
                line << "    " << it.name << ": " << milliseconds(it.microseconds);
                m_impl->result.phaseReport.push_back(line.str());
                PhaseTiming timing;
                timing.name = it.name;
                timing.milliseconds = (double)it.microseconds / 1000.0;
                timing.accumulated = true;
                m_impl->result.phaseTimings.push_back(timing);
            }
        }

        phase("Isotropic phase wall clock", snapshot.isotropicWallUs);
        phase("Parameterize phase wall clock", snapshot.parameterizeWallUs);
        phase("Parallel phase wall clock", snapshot.parallelWallUs);

        {
            const long long accumulated = snapshot.resampleTimeUs
                + snapshot.parameterizeTimeUs + snapshot.extractTimeUs;
            // The utilisation comes from the process CPU clock, not from the
            // per-island timers: those sum work that one island did on one
            // thread, so a single-shell input reads exactly 1.00 no matter how
            // many cores the run held, and a caller cannot use it as a gate.
            // CPU time over the same window is the same question asked of the
            // OS, so the number rises on its own once the phases spread their
            // work across threads; it reads about 1.0 today because one island
            // is one unit of parallelism, which is a fact about the schedule
            // and not about the measurement.
            long long cpuUs = 0;
            if (snapshot.parallelCpuStartUs > 0 && snapshot.parallelCpuEndUs > snapshot.parallelCpuStartUs)
                cpuUs = snapshot.parallelCpuEndUs - snapshot.parallelCpuStartUs;
            line.str(std::string());
            line.setf(std::ios::fixed);
            line.precision(2);
            if (cpuUs > 0 && snapshot.parallelWallUs > 0) {
                m_impl->result.coresBusy = (double)cpuUs / (double)snapshot.parallelWallUs;
                line << "Cores kept busy across the parallel phase: "
                     << m_impl->result.coresBusy
                     << " (CPU time " << milliseconds(cpuUs) << " / wall clock "
                     << milliseconds(snapshot.parallelWallUs) << ")";
            } else {
                // No process CPU clock on this platform: keep the old island-sum
                // figure and say which one this is, so the number is never read
                // as a measurement it is not.
                m_impl->result.coresBusy = (snapshot.parallelWallUs > 0)
                    ? (double)accumulated / (double)snapshot.parallelWallUs
                    : 0.0;
                line << "Cores kept busy across the parallel phase: "
                     << m_impl->result.coresBusy
                     << " (island time sum " << milliseconds(accumulated)
                     << "; process CPU time is unreadable on this platform)";
            }
            m_impl->result.phaseReport.push_back(line.str());
            PhaseTiming timing;
            timing.name = "Cores kept busy";
            timing.milliseconds = m_impl->result.coresBusy;
            m_impl->result.phaseTimings.push_back(timing);
        }

        phase("Merge islands", snapshot.mergeUs);
        phase("Total", snapshot.totalUs);
    }

    if (m_impl->coreConfig.reportEnabled) {
        for (const auto& line : m_impl->result.phaseReport)
            Log::write(Log::Normal, line + "\n");
    }
}

} // namespace AutoRemesher
