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

// Quad-mesh topology simplification (valence >= 6 vertex split) and SJ > 0
// foldover-guarded tangential quality / twist / feature optimizer.

#include <algorithm>
#include <array>
#include <cmath>
#include <core/base/environment.h>
#include <core/base/logging.h>
#include <core/extract/quadcreasesmoother.h>
#include <core/extract/quadextractor_impl.h>
#include <core/extract/quadextractor_internal.h>
#include <core/extract/quadextractor_quadopt_internal.h>
#include <core/geom/trianglequery.h>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace AutoRemesher {

using detail::LocalTriGrid;
using detail::quadCornerOrthogonalityPenalty;
using detail::quadMinScaledJacobian;
using detail::quadTwistCosPenalty;

size_t QuadExtractor::Impl::optimizeTangentialQualityAndUntangle(size_t iterations)
{
    const std::vector<Vector3>* projVerts = projectionVertices();
    const std::vector<std::vector<size_t>>* projTris = projectionTriangles();
    if (0 == iterations
        || output.vertices.empty()
        || output.polygons.empty()
        || nullptr == projVerts
        || nullptr == projTris
        || projTris->empty())
        return 0;

    AxisAlignedBoudingBoxTree* treePointer = projectionTree();
    if (nullptr == treePointer)
        return 0;

    std::vector<std::unordered_set<size_t>> neighbors(output.vertices.size());
    std::map<std::pair<size_t, size_t>, SmoothEdgeAdjacency> edges;
    for (size_t f = 0; f < output.polygons.size(); ++f) {
        const auto& face = output.polygons[f];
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
    if (edges.empty())
        return 0;

    std::vector<bool> locked(output.vertices.size(), false);
    double totalEdgeLength = 0.0;
    for (const auto& [edgeKey, edgeInfo] : edges) {
        totalEdgeLength += (output.vertices[edgeKey.first] - output.vertices[edgeKey.second]).length();
        if (1 == edgeInfo.count) {
            locked[edgeKey.first] = true;
            locked[edgeKey.second] = true;
        }
    }
    const double averageEdgeLength = totalEdgeLength / (double)edges.size();
    if (!(averageEdgeLength > 0.0))
        return 0;

    std::vector<char> creaseVertexMask;
    std::vector<std::vector<size_t>> creaseNeighbors;
    buildCreaseMask(output.vertices, output.polygons, edges,
        *projVerts, *projTris, *treePointer, averageEdgeLength, ctrl.options.sharpEdgeDegrees,
        ctrl.options.featurePolicy, &creaseVertexMask, &creaseNeighbors);

    detail::buildVertexFaceCsr(output.vertices.size(), output.polygons.size(),
        output.polygons, &graph.vertexFaceScratch);
    const detail::VertexFaceCsr& vertexFaces = graph.vertexFaceScratch;

    const auto ridgeTangentAt = [&](size_t i, Vector3* tangentOut) {
        const auto& ridgeNeighbors = creaseNeighbors[i];
        if (2 != ridgeNeighbors.size())
            return false;
        const Vector3 d0 = (output.vertices[ridgeNeighbors[0]] - output.vertices[i]).normalized();
        const Vector3 d1 = (output.vertices[ridgeNeighbors[1]] - output.vertices[i]).normalized();
        if (Vector3::dotProduct(d0, d1) > -0.70)
            return false;
        *tangentOut = (output.vertices[ridgeNeighbors[1]] - output.vertices[ridgeNeighbors[0]]).normalized();
        return !tangentOut->isZero();
    };

    const bool hardPinCorners = isHardSurface(ctrl.options.featurePolicy);
    LocalTriGrid triGrid;
    triGrid.build(output.vertices, output.polygons, 1.5 * averageEdgeLength);
    size_t movedCount = 0;

    if (nullptr != input.featureGraph && !input.featureGraph->empty()) {
        const double cornerSnapRadius = 0.35 * averageEdgeLength;
        for (size_t i = 0; i < output.vertices.size(); ++i) {
            if (locked[i] || !creaseVertexMask[i] || neighbors[i].empty())
                continue;
            Vector3 dummyTangent;
            if (ridgeTangentAt(i, &dummyTangent))
                continue;
            const auto incidentFaces = vertexFaces.facesAround(i);
            if (incidentFaces.empty())
                continue;
            Vector3 cornerPos;
            if (!input.featureGraph->queryNearestCorner(output.vertices[i], cornerSnapRadius, &cornerPos))
                continue;
            const Vector3 oldPos = output.vertices[i];
            if ((cornerPos - oldPos).lengthSquared() <= 1e-18)
                continue;

            Vector3 vertexNormal;
            for (const size_t f : incidentFaces)
                vertexNormal += detail::polygonAreaNormal(output.vertices, output.polygons[f]);
            vertexNormal.normalize();

            double sjBefore = std::numeric_limits<double>::max();
            for (const size_t f : incidentFaces)
                sjBefore = std::min(sjBefore, quadMinScaledJacobian(output.vertices, output.polygons[f], vertexNormal));
            const size_t siBefore = triGrid.countFaceSetSelfIntersections(incidentFaces);

            output.vertices[i] = cornerPos;
            double sjAfter = std::numeric_limits<double>::max();
            for (const size_t f : incidentFaces)
                sjAfter = std::min(sjAfter, quadMinScaledJacobian(output.vertices, output.polygons[f], vertexNormal));

            bool ok = (sjBefore <= 0.0) ? (sjAfter > sjBefore + 1e-4) : (sjAfter > 0.05);
            if (ok) {
                for (const size_t f : incidentFaces) {
                    triGrid.removeFace(f);
                    triGrid.insertFace(f);
                }
                const size_t siAfter = triGrid.countFaceSetSelfIntersections(incidentFaces);
                if (siAfter > siBefore)
                    ok = false;
            }
            if (ok) {
                ++movedCount;
                locked[i] = true;
            } else {
                output.vertices[i] = oldPos;
                for (const size_t f : incidentFaces) {
                    triGrid.removeFace(f);
                    triGrid.insertFace(f);
                }
            }
        }
    }

    for (size_t iter = 0; iter < iterations; ++iter) {
        for (size_t i = 0; i < output.vertices.size(); ++i) {
            if (locked[i] || neighbors[i].empty())
                continue;
            const auto incidentFaces = vertexFaces.facesAround(i);
            if (incidentFaces.empty())
                continue;

            Vector3 tangent;
            const bool isRidgeLine = creaseVertexMask[i] && ridgeTangentAt(i, &tangent);
            if (creaseVertexMask[i] && !isRidgeLine && hardPinCorners)
                continue;

            Vector3 vertexNormal;
            for (const size_t f : incidentFaces)
                vertexNormal += detail::polygonAreaNormal(output.vertices, output.polygons[f]);
            vertexNormal.normalize();

            const Vector3 oldPos = output.vertices[i];
            double sjBefore = std::numeric_limits<double>::max();
            double penaltyBefore = 0.0;
            for (const size_t f : incidentFaces) {
                const auto& face = output.polygons[f];
                sjBefore = std::min(sjBefore, quadMinScaledJacobian(output.vertices, face, vertexNormal));
                penaltyBefore += quadCornerOrthogonalityPenalty(output.vertices, face)
                    + 0.5 * quadTwistCosPenalty(output.vertices, face);
            }

            Vector3 targetPos;
            if (isRidgeLine) {
                const auto& rn = creaseNeighbors[i];
                const Vector3 mid = 0.5 * (output.vertices[rn[0]] + output.vertices[rn[1]]);
                const Vector3 offset = mid - oldPos;
                targetPos = oldPos + 0.35 * Vector3::dotProduct(offset, tangent) * tangent;
            } else {
                // Combine 1-ring centroid with quad-diagonal midpoint relaxation (untangles
                // flipped/twisted quads and pulls interior angles toward 90 deg), then
                // project the displacement onto the local tangent plane.
                Vector3 centroid;
                for (const size_t nb : neighbors[i])
                    centroid += output.vertices[nb];
                centroid /= (double)neighbors[i].size();

                Vector3 quadTarget;
                size_t quadCount = 0;
                for (const size_t f : incidentFaces) {
                    const auto& face = output.polygons[f];
                    if (4 != face.size())
                        continue;
                    for (size_t k = 0; k < 4; ++k) {
                        if (face[k] == i) {
                            const Vector3& pNext = output.vertices[face[(k + 1) % 4]];
                            const Vector3& pOpp = output.vertices[face[(k + 2) % 4]];
                            const Vector3& pPrev = output.vertices[face[(k + 3) % 4]];
                            quadTarget += (pNext + pPrev - pOpp);
                            ++quadCount;
                            break;
                        }
                    }
                }
                Vector3 rawTarget = centroid;
                if (quadCount > 0) {
                    quadTarget /= (double)quadCount;
                    rawTarget = 0.65 * centroid + 0.35 * quadTarget;
                }
                Vector3 delta = rawTarget - oldPos;
                if (!vertexNormal.isZero())
                    delta = delta - Vector3::dotProduct(delta, vertexNormal) * vertexNormal;
                targetPos = oldPos + 0.5 * delta;
            }

            const Vector3* prefNorm = vertexNormal.isZero() ? nullptr : &vertexNormal;
            const size_t siBefore = triGrid.countFaceSetSelfIntersections(incidentFaces);
            static constexpr double kAlphas[3] = { 1.0, 0.5, 0.25 };
            bool accepted = false;
            for (const double alpha : kAlphas) {
                Vector3 cand = oldPos + alpha * (targetPos - oldPos);
                Vector3 projected;
                if (!projectPointToSource(cand, averageEdgeLength, &projected, prefNorm))
                    continue;
                if (isRidgeLine) {
                    if (nullptr != input.featureGraph && !input.featureGraph->empty()) {
                        FeatureQueryHit hit;
                        const double snapRadius = 0.35 * averageEdgeLength;
                        if (input.featureGraph->queryNearestSegment(cand, snapRadius, &hit)
                            && hit.valid
                            && hit.distanceSquared < (projected - cand).lengthSquared()) {
                            projected = hit.point;
                        }
                    }
                    const Vector3 move = projected - cand;
                    const Vector3 normalDrift = move - Vector3::dotProduct(move, tangent) * tangent;
                    if (normalDrift.lengthSquared() > 0.04 * averageEdgeLength * averageEdgeLength)
                        continue;
                }
                if ((projected - oldPos).lengthSquared() <= 1e-18)
                    continue;

                output.vertices[i] = projected;
                double sjAfter = std::numeric_limits<double>::max();
                double penaltyAfter = 0.0;
                for (const size_t f : incidentFaces) {
                    const auto& face = output.polygons[f];
                    sjAfter = std::min(sjAfter, quadMinScaledJacobian(output.vertices, face, vertexNormal));
                    penaltyAfter += quadCornerOrthogonalityPenalty(output.vertices, face)
                        + 0.5 * quadTwistCosPenalty(output.vertices, face);
                }

                bool ok = false;
                if (sjBefore <= 0.0) {
                    ok = (sjAfter > sjBefore + 1e-4);
                } else if (sjAfter > 0.05) {
                    ok = (sjAfter >= sjBefore - 0.015)
                        || (sjAfter >= 0.30 && penaltyAfter + 1e-4 < penaltyBefore);
                }

                if (ok) {
                    for (const size_t f : incidentFaces) {
                        triGrid.removeFace(f);
                        triGrid.insertFace(f);
                    }
                    const size_t siAfter = triGrid.countFaceSetSelfIntersections(incidentFaces);
                    bool siOk = false;
                    if (siBefore == 0) {
                        siOk = (siAfter == 0);
                    } else {
                        siOk = (siAfter < siBefore)
                            || (siAfter == siBefore && sjBefore <= 0.0 && sjAfter > sjBefore + 1e-4);
                    }
                    if (siOk) {
                        accepted = true;
                        ++movedCount;
                        break;
                    }
                }
                output.vertices[i] = oldPos;
                for (const size_t f : incidentFaces) {
                    triGrid.removeFace(f);
                    triGrid.insertFace(f);
                }
            }
            if (!accepted)
                output.vertices[i] = oldPos;
        }
    }
    return movedCount;
}

} // namespace AutoRemesher
