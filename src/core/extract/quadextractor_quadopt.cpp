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

// Phase 4 (#136) quad-mesh topology simplification (valence >= 6 vertex split)
// and SJ > 0 foldover-guarded tangential quality / twist / feature optimizer.

#include <algorithm>
#include <cmath>
#include <core/extract/quadcreasesmoother.h>
#include <core/extract/quadextractor_impl.h>
#include <core/extract/quadextractor_internal.h>
#include <limits>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace AutoRemesher {

namespace {

    double quadMinScaledJacobian(
        const std::vector<Vector3>& vertices,
        const std::vector<size_t>& face,
        const Vector3& fallbackNormal)
    {
        if (4 != face.size())
            return 1.0;
        Vector3 refNormal = detail::polygonAreaNormal(vertices, face).normalized();
        if (refNormal.isZero())
            refNormal = fallbackNormal;
        if (refNormal.isZero())
            return 0.0;

        double minSj = std::numeric_limits<double>::max();
        for (size_t k = 0; k < 4; ++k) {
            const Vector3& pPrev = vertices[face[(k + 3) % 4]];
            const Vector3& pCurr = vertices[face[k]];
            const Vector3& pNext = vertices[face[(k + 1) % 4]];
            const Vector3 e1 = pNext - pCurr;
            const Vector3 e2 = pPrev - pCurr;
            const double len12 = e1.length() * e2.length();
            if (!(len12 > 1e-24))
                return 0.0;
            const double sj = Vector3::dotProduct(Vector3::crossProduct(e1, e2), refNormal) / len12;
            if (sj < minSj)
                minSj = sj;
        }
        return minSj;
    }

    double quadCornerOrthogonalityPenalty(
        const std::vector<Vector3>& vertices,
        const std::vector<size_t>& face)
    {
        if (4 != face.size())
            return 0.0;
        double sum = 0.0;
        for (size_t k = 0; k < 4; ++k) {
            const Vector3& pPrev = vertices[face[(k + 3) % 4]];
            const Vector3& pCurr = vertices[face[k]];
            const Vector3& pNext = vertices[face[(k + 1) % 4]];
            const Vector3 e1 = (pNext - pCurr).normalized();
            const Vector3 e2 = (pPrev - pCurr).normalized();
            if (e1.isZero() || e2.isZero())
                return 4.0;
            const double d = Vector3::dotProduct(e1, e2);
            sum += d * d;
        }
        return sum;
    }

    double quadTwistCosPenalty(
        const std::vector<Vector3>& vertices,
        const std::vector<size_t>& face)
    {
        if (4 != face.size())
            return 0.0;
        const Vector3 n0 = Vector3::normal(vertices[face[0]], vertices[face[1]], vertices[face[2]]);
        const Vector3 n1 = Vector3::normal(vertices[face[0]], vertices[face[2]], vertices[face[3]]);
        if (n0.isZero() || n1.isZero())
            return 0.0;
        return std::max(0.0, 1.0 - std::clamp(Vector3::dotProduct(n0, n1), -1.0, 1.0));
    }

} // namespace

size_t QuadExtractor::Impl::splitHighValenceQuadVertices(size_t maximumSplits)
{
    if (0 == maximumSplits || output.polygons.empty() || output.vertices.empty())
        return 0;

    size_t totalSplits = 0;
    const double creaseCos = detail::creaseCosThreshold(ctrl.options.sharpEdgeDegrees);
    const double meanEdge = remeshedMeanEdgeLength();
    if (!(meanEdge > 0.0))
        return 0;

    for (size_t round = 0; round < 3 && totalSplits < maximumSplits; ++round) {
        const size_t vertexCount = output.vertices.size();
        std::vector<std::vector<size_t>> vertexFaces(vertexCount);
        std::unordered_map<std::pair<size_t, size_t>, std::vector<size_t>, detail::CleanupEdgeHash> edgeFaces;
        edgeFaces.reserve(output.polygons.size() * 2);

        for (size_t f = 0; f < output.polygons.size(); ++f) {
            const auto& face = output.polygons[f];
            for (size_t k = 0; k < face.size(); ++k) {
                const size_t u = face[k];
                const size_t v = face[(k + 1) % face.size()];
                if (u < vertexCount)
                    vertexFaces[u].push_back(f);
                edgeFaces[{ std::min(u, v), std::max(u, v) }].push_back(f);
            }
        }

        std::vector<uint8_t> vertexBlocked(vertexCount, 0);
        for (const auto& [edge, owners] : edgeFaces) {
            if (owners.size() != 2) {
                if (edge.first < vertexCount)
                    vertexBlocked[edge.first] = 1;
                if (edge.second < vertexCount)
                    vertexBlocked[edge.second] = 1;
                continue;
            }
            if (creaseCos > -1.5) {
                const Vector3 n0 = detail::polygonAreaNormal(output.vertices, output.polygons[owners[0]]).normalized();
                const Vector3 n1 = detail::polygonAreaNormal(output.vertices, output.polygons[owners[1]]).normalized();
                if (!n0.isZero() && !n1.isZero() && Vector3::dotProduct(n0, n1) < creaseCos) {
                    if (edge.first < vertexCount)
                        vertexBlocked[edge.first] = 1;
                    if (edge.second < vertexCount)
                        vertexBlocked[edge.second] = 1;
                }
            }
        }

        size_t roundSplits = 0;
        std::vector<uint8_t> vertexDirty(vertexCount, 0);
        for (size_t v = 0; v < vertexCount && totalSplits < maximumSplits; ++v) {
            if (vertexBlocked[v] || vertexDirty[v])
                continue;
            const auto& vf = vertexFaces[v];
            const size_t d = vf.size();
            if (d < 6)
                continue;
            bool allQuads = true;
            for (size_t f : vf) {
                if (4 != output.polygons[f].size()) {
                    allQuads = false;
                    break;
                }
            }
            if (!allQuads)
                continue;

            // Order incident quads cyclically around v:
            // each quad has (..., ringVerts[m], v, nextRadial, ...).
            std::vector<size_t> ringFaces;
            std::vector<size_t> ringVerts;
            ringFaces.reserve(d);
            ringVerts.reserve(d);

            auto findCornersAroundV = [&](size_t faceIdx, size_t* prevOut, size_t* nextOut) -> bool {
                const auto& face = output.polygons[faceIdx];
                for (size_t k = 0; k < 4; ++k) {
                    if (face[k] == v) {
                        *prevOut = face[(k + 3) % 4];
                        *nextOut = face[(k + 1) % 4];
                        return true;
                    }
                }
                return false;
            };

            std::vector<uint8_t> usedFace(d, 0);
            size_t prev0 = 0, next0 = 0;
            if (!findCornersAroundV(vf[0], &prev0, &next0))
                continue;
            ringFaces.push_back(vf[0]);
            ringVerts.push_back(prev0);
            usedFace[0] = 1;
            size_t curNext = next0;
            bool cycleOk = true;
            for (size_t step = 1; step < d; ++step) {
                size_t foundIdx = d;
                size_t fp = 0, fn = 0;
                for (size_t cand = 0; cand < d; ++cand) {
                    if (usedFace[cand])
                        continue;
                    if (findCornersAroundV(vf[cand], &fp, &fn) && fp == curNext) {
                        foundIdx = cand;
                        break;
                    }
                }
                if (foundIdx == d) {
                    cycleOk = false;
                    break;
                }
                usedFace[foundIdx] = 1;
                ringFaces.push_back(vf[foundIdx]);
                ringVerts.push_back(fp);
                curNext = fn;
            }
            if (!cycleOk || curNext != prev0 || ringFaces.size() != d)
                continue;

            bool neighborDirtyOrBlocked = false;
            for (size_t rv : ringVerts) {
                if (rv >= vertexCount || vertexDirty[rv]) {
                    neighborDirtyOrBlocked = true;
                    break;
                }
            }
            if (neighborDirtyOrBlocked)
                continue;

            // Choose split pair (k0, k1 = (k0 + d/2) % d) whose radial endpoints have
            // valence <= 4 (so neither becomes >= 6) and point in opposite directions.
            size_t bestK0 = d;
            size_t bestK1 = d;
            double bestScore = std::numeric_limits<double>::max();
            const size_t half = d / 2;
            const Vector3& pv = output.vertices[v];
            for (size_t k0 = 0; k0 < d; ++k0) {
                const size_t k1 = (k0 + half) % d;
                const size_t u0 = ringVerts[k0];
                const size_t u1 = ringVerts[k1];
                if (u0 == u1)
                    continue;
                if (vertexFaces[u0].size() > 4 || vertexFaces[u1].size() > 4)
                    continue;
                if (edgeFaces.contains({ std::min(u0, u1), std::max(u0, u1) }))
                    continue;
                const Vector3 dir0 = (output.vertices[u0] - pv).normalized();
                const Vector3 dir1 = (output.vertices[u1] - pv).normalized();
                const double opp = Vector3::dotProduct(dir0, dir1);
                if (opp > -0.20)
                    continue;
                const double score = (double)(vertexFaces[u0].size() + vertexFaces[u1].size()) + opp;
                if (score < bestScore) {
                    bestScore = score;
                    bestK0 = k0;
                    bestK1 = k1;
                }
            }
            if (bestK0 == d)
                continue;

            // Compute average normal around v and half-fan centroids for v and vNew.
            Vector3 avgNormal;
            for (size_t f : ringFaces)
                avgNormal += detail::polygonAreaNormal(output.vertices, output.polygons[f]);
            avgNormal.normalize();
            if (avgNormal.isZero())
                continue;

            Vector3 cKeep, cNew;
            size_t cntKeep = 0, cntNew = 0;
            // Keep sectors [bestK0 .. bestK1) on v; move [bestK1 .. bestK0) to vNew.
            std::vector<size_t> newFanFaces;
            for (size_t step = 0; step < d; ++step) {
                const size_t idx = (bestK0 + step) % d;
                const auto& f = output.polygons[ringFaces[idx]];
                Vector3 fc;
                for (size_t vi : f)
                    fc += output.vertices[vi];
                fc /= 4.0;
                if (idx == bestK1) {
                    // start of moved fan
                }
                if (step < half) {
                    cKeep += fc;
                    ++cntKeep;
                } else {
                    cNew += fc;
                    ++cntNew;
                    newFanFaces.push_back(ringFaces[idx]);
                }
            }
            if (cntKeep == 0 || cntNew == 0)
                continue;
            cKeep /= (double)cntKeep;
            cNew /= (double)cntNew;

            Vector3 dirKeep = cKeep - pv;
            dirKeep = dirKeep - Vector3::dotProduct(dirKeep, avgNormal) * avgNormal;
            dirKeep.normalize();
            Vector3 dirNew = cNew - pv;
            dirNew = dirNew - Vector3::dotProduct(dirNew, avgNormal) * avgNormal;
            dirNew.normalize();

            Vector3 posKeep = pv + 0.18 * meanEdge * dirKeep;
            Vector3 posNew = pv + 0.18 * meanEdge * dirNew;
            Vector3 projKeep, projNew;
            if (projectPointToSource(posKeep, meanEdge, &projKeep, &avgNormal))
                posKeep = projKeep;
            if (projectPointToSource(posNew, meanEdge, &projNew, &avgNormal))
                posNew = projNew;
            if ((posKeep - posNew).lengthSquared() <= 1e-6 * meanEdge * meanEdge)
                continue;

            const Vector2 vUv = (v < output.vertexUvs.size()) ? output.vertexUvs[v] : Vector2();
            const size_t vNew = appendRemeshedVertex(posNew, vUv);
            const Vector3 oldPosV = output.vertices[v];
            output.vertices[v] = posKeep;

            for (size_t f : newFanFaces) {
                for (size_t& vi : output.polygons[f]) {
                    if (vi == v)
                        vi = vNew;
                }
            }
            const size_t u0 = ringVerts[bestK0];
            const size_t u1 = ringVerts[bestK1];
            output.polygons.push_back({ v, u0, vNew, u1 });

            bool splitValid = true;
            auto checkFace = [&](size_t fIdx) {
                const auto& face = output.polygons[fIdx];
                const double sj = quadMinScaledJacobian(output.vertices, face, avgNormal);
                const Vector3 fn = detail::polygonAreaNormal(output.vertices, face).normalized();
                if (sj <= 0.05 || fn.isZero() || Vector3::dotProduct(fn, avgNormal) <= 0.25)
                    splitValid = false;
            };
            for (size_t f : ringFaces) {
                checkFace(f);
                if (!splitValid)
                    break;
            }
            if (splitValid)
                checkFace(output.polygons.size() - 1);

            if (!splitValid) {
                // Roll back cleanly.
                output.polygons.pop_back();
                for (size_t f : newFanFaces) {
                    for (size_t& vi : output.polygons[f]) {
                        if (vi == vNew)
                            vi = v;
                    }
                }
                output.vertices[v] = oldPosV;
                truncateRemeshedVertices(vNew);
                continue;
            }

            vertexDirty[v] = 1;
            for (size_t rv : ringVerts) {
                if (rv < vertexCount)
                    vertexDirty[rv] = 1;
            }
            ++roundSplits;
            ++totalSplits;
        }
        if (0 == roundSplits)
            break;
    }
    return totalSplits;
}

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
        &creaseVertexMask, &creaseNeighbors);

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

    const bool hardPinCorners = ctrl.options.sharpEdgeDegrees <= 48.0;
    size_t movedCount = 0;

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
                    accepted = true;
                    ++movedCount;
                    break;
                }
                output.vertices[i] = oldPos;
            }
            if (!accepted)
                output.vertices[i] = oldPos;
        }
    }
    return movedCount;
}

} // namespace AutoRemesher
