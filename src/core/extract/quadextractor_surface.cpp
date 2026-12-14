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

// The source surface the extractor was built over: one bounding volume tree
// reused by every projection, the point projection itself, and the smoothing
// passes that pull a patch back onto that surface.

#include <algorithm>
#include <array>
#include <cmath>
#include <core/base/logging.h>
#include <core/extract/quadcreasesmoother.h>
#include <core/extract/quadextractor_impl.h>
#include <core/extract/quadextractor_internal.h>
#include <core/geom/trianglequery.h>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
namespace AutoRemesher {

// Builds the source mesh bounding volume tree once and hands the same tree to
// every later projection; the mesh it indexes is const for the object's life.
AxisAlignedBoudingBoxTree* QuadExtractor::Impl::projectionTree()
{
    if (nullptr != proj.tree)
        return proj.tree.get();
    const std::vector<Vector3>* projVerts = projectionVertices();
    const std::vector<std::vector<size_t>>* projTris = projectionTriangles();
    if (nullptr == projVerts || nullptr == projTris || projTris->empty())
        return nullptr;

    proj.boxes.assign(projTris->size(), AxisAlignedBoudingBox());
    proj.indices.resize(projTris->size());
    proj.faceNormals.resize(projTris->size());
    AxisAlignedBoudingBox groupBox;
    for (size_t i = 0; i < projTris->size(); ++i) {
        const auto& triangle = (*projTris)[i];
        for (size_t k = 0; k < 3; ++k) {
            const ::Vector3 corner((*projVerts)[triangle[k]].x(),
                (*projVerts)[triangle[k]].y(),
                (*projVerts)[triangle[k]].z());
            proj.boxes[i].update(corner);
            groupBox.update(corner);
        }
        proj.faceNormals[i] = Vector3::normal(
            (*projVerts)[triangle[0]], (*projVerts)[triangle[1]], (*projVerts)[triangle[2]]);
        proj.boxes[i].updateCenter();
        proj.indices[i] = i;
    }
    groupBox.updateCenter();
    proj.tree = std::make_unique<AxisAlignedBoudingBoxTree>(&proj.boxes,
        proj.indices, groupBox);
    return proj.tree.get();
}

bool QuadExtractor::Impl::projectPointToSource(const Vector3& position, double radius, Vector3* projected,
    const Vector3* preferredNormal, int preferredMaterial)
{
    AxisAlignedBoudingBoxTree* tree = projectionTree();
    const std::vector<Vector3>* projVerts = projectionVertices();
    const std::vector<std::vector<size_t>>* projTris = projectionTriangles();
    if (nullptr == tree || nullptr == projVerts || nullptr == projTris || radius <= 0.0)
        return false;

    constexpr double kNormalGateCos = 0.25881904510252074; // cos(75 deg)
    const bool useNormalGate = (nullptr != preferredNormal && !preferredNormal->isZero());
    const bool useMaterialGate = (preferredMaterial >= 0
        && nullptr != proj.faceMaterialIds
        && proj.faceMaterialIds->size() == projTris->size());

    const ::Vector3 queryPoint(position.x(), position.y(), position.z());
    double fallbackDist2 = std::numeric_limits<double>::max();
    Vector3 fallbackPoint;
    bool hasFallback = false;

    for (double current = radius; current <= radius * 8.0; current *= 2.0) {
        double bestDist2 = current * current;
        double gatedDist2 = std::numeric_limits<double>::max();
        Vector3 gatedPoint;
        bool hasGated = false;

        tree->visitNearest(queryPoint, bestDist2, [&](size_t triangleIndex, double& limitDist2) {
            bool passesGate = true;
            if (useNormalGate) {
                const Vector3& tn = proj.faceNormals[triangleIndex];
                if (!tn.isZero() && Vector3::dotProduct(tn, *preferredNormal) < kNormalGateCos)
                    passesGate = false;
            }
            if (passesGate && useMaterialGate && (*proj.faceMaterialIds)[triangleIndex] != preferredMaterial)
                passesGate = false;
            if (hasGated && !passesGate)
                return;

            const auto& triangle = (*projTris)[triangleIndex];
            const Vector3 candidate = detail::closestPointOnTriangle(position,
                (*projVerts)[triangle[0]], (*projVerts)[triangle[1]], (*projVerts)[triangle[2]]);
            const double distance2 = (candidate - position).lengthSquared();
            if (distance2 < fallbackDist2) {
                fallbackDist2 = distance2;
                fallbackPoint = candidate;
                hasFallback = true;
            }
            if (!useNormalGate && !useMaterialGate) {
                limitDist2 = std::min(limitDist2, distance2);
            } else if (passesGate && distance2 < gatedDist2) {
                gatedDist2 = distance2;
                gatedPoint = candidate;
                hasGated = true;
                limitDist2 = std::min(limitDist2, distance2);
            }
        });
        if (hasGated) {
            *projected = gatedPoint;
            return true;
        }
        if (!useNormalGate && !useMaterialGate && hasFallback) {
            *projected = fallbackPoint;
            return true;
        }
    }
    if (hasFallback) {
        *projected = fallbackPoint;
        return true;
    }
    return false;
}

void QuadExtractor::Impl::smoothAndProject(size_t iterations,
    const std::unordered_set<size_t>* movableVertices)
{
    const std::vector<Vector3>* projVerts = projectionVertices();
    const std::vector<std::vector<size_t>>* projTris = projectionTriangles();
    if (0 == iterations
        || output.vertices.empty()
        || output.polygons.empty()
        || nullptr == projVerts
        || nullptr == projTris
        || projTris->empty())
        return;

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
    std::vector<bool> locked(output.vertices.size(), false);
    if (nullptr != movableVertices) {
        for (size_t i = 0; i < locked.size(); ++i)
            locked[i] = movableVertices->end() == movableVertices->find(i);
    }
    double totalEdgeLength = 0.0;
    for (const auto& [edgeKey, edgeInfo] : edges) {
        totalEdgeLength += (output.vertices[edgeKey.first] - output.vertices[edgeKey.second]).length();
        if (1 == edgeInfo.count) {
            locked[edgeKey.first] = true;
            locked[edgeKey.second] = true;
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
    std::vector<std::vector<size_t>> creaseNeighbors;
    buildCreaseMask(output.vertices, output.polygons, edges,
        *projVerts, *projTris, tree, averageEdgeLength, ctrl.options.sharpEdgeDegrees,
        &creaseVertexMask, &creaseNeighbors);

    std::vector<Vector3> remeshedVertexNormals(output.vertices.size());
    for (const auto& face : output.polygons) {
        const Vector3 fn = detail::polygonAreaNormal(output.vertices, face);
        for (const size_t vi : face) {
            if (vi < remeshedVertexNormals.size())
                remeshedVertexNormals[vi] += fn;
        }
    }
    for (Vector3& vn : remeshedVertexNormals)
        vn.normalize();

    const auto ridgeTangentAt = [&](size_t i, Vector3* tangentOut) {
        const auto& ridgeNeighbors = creaseNeighbors[i];
        if (2 != ridgeNeighbors.size())
            return false;
        const Vector3 d0 = (output.vertices[ridgeNeighbors[0]] - output.vertices[i]).normalized();
        const Vector3 d1 = (output.vertices[ridgeNeighbors[1]] - output.vertices[i]).normalized();
        // Straight or gently curved ridges have opposing edge vectors; corners stay pinned.
        if (Vector3::dotProduct(d0, d1) > -0.70)
            return false;
        *tangentOut = (output.vertices[ridgeNeighbors[1]] - output.vertices[ridgeNeighbors[0]]).normalized();
        return !tangentOut->isZero();
    };

    const bool hardPinCorners = ctrl.options.sharpEdgeDegrees <= 48.0;
    const double smoothFactor = 0.5;

    // --- fold guard ----------------------------------------------------------
    // A smoothing step that folds the cage is a regression this pass had no way to
    // see before: it moved every vertex first and measured later, so a few quads next
    // to a sub-cell rim could end up folded and stay folded for the rest of the run.
    // A move is now accepted only when it adds no self-intersecting fan among the faces
    // around the vertex that moved, and a step that fails is retried at half and then a
    // quarter of its length before it is given up - the same shortening ladder the
    // tangential pass uses.  An iteration keeps its guarded result only when the whole
    // mesh comes out with strictly fewer crossings than the plain one; breaking even
    // means the guard stopped nothing, and adopting its geometry anyway would move the
    // face count that the later, unguarded passes decide.
    //
    // The check is exact rather than sampled.  A move rewrites only its own incident
    // faces, and the two metrics never pair triangles that share a vertex, so the only
    // crossings and folds that can change are the ones involving an incident face.
    // Comparing that set before and after the move is therefore the global delta.
    //
    // The grid below is a self-contained copy of the one the tangential pass uses
    // (extract/quadextractor_quadopt.cpp).  That class sits in a file edited by another
    // change, so this pass keeps its own small copy; lifting it into a shared header is
    // a follow-up rather than something to bundle here.
    struct GuardTri {
        std::array<uint32_t, 3> corners { 0, 0, 0 };
        uint32_t face = 0;
        Vector3 lower;
        Vector3 upper;
    };
    std::vector<GuardTri> guardTris;
    std::vector<char> guardTriLive;
    std::vector<std::vector<uint32_t>> guardFaceTris(output.polygons.size());
    std::unordered_map<uint64_t, std::vector<uint32_t>> guardCells;
    const double guardCellSize = std::max(1.5 * averageEdgeLength, 1e-12);

    // Mixing the three cell indices into one key can only merge two cells into the
    // same bucket: an insert and a probe that agree on the cell always agree on the
    // key, so a merge costs a few extra distance tests and never hides a pair.
    const auto guardPackCell = [](long long x, long long y, long long z) {
        uint64_t key = static_cast<uint32_t>(x);
        key = key * 0x9e3779b97f4a7c15ull ^ static_cast<uint32_t>(y);
        key = key * 0x9e3779b97f4a7c15ull ^ static_cast<uint32_t>(z);
        key ^= key >> 29;
        return key;
    };

    const auto guardForEachCell = [&](const Vector3& lower, const Vector3& upper,
                                      const auto& visit) {
        const long long x0 = static_cast<long long>(std::floor(lower.x() / guardCellSize));
        const long long x1 = static_cast<long long>(std::floor(upper.x() / guardCellSize));
        const long long y0 = static_cast<long long>(std::floor(lower.y() / guardCellSize));
        const long long y1 = static_cast<long long>(std::floor(upper.y() / guardCellSize));
        const long long z0 = static_cast<long long>(std::floor(lower.z() / guardCellSize));
        const long long z1 = static_cast<long long>(std::floor(upper.z() / guardCellSize));
        for (long long z = z0; z <= z1; ++z)
            for (long long y = y0; y <= y1; ++y)
                for (long long x = x0; x <= x1; ++x)
                    visit(guardPackCell(x, y, z));
    };

    const auto guardTriBounds = [&](GuardTri& tri) {
        const Vector3& a = output.vertices[tri.corners[0]];
        const Vector3& b = output.vertices[tri.corners[1]];
        const Vector3& c = output.vertices[tri.corners[2]];
        for (int axis = 0; axis < 3; ++axis) {
            tri.lower[axis] = std::min({ a[axis], b[axis], c[axis] });
            tri.upper[axis] = std::max({ a[axis], b[axis], c[axis] });
        }
    };

    const auto guardInsertFace = [&](size_t f) {
        auto& slots = guardFaceTris[f];
        slots.clear();
        const auto& face = output.polygons[f];
        for (size_t i = 1; i + 1 < face.size(); ++i) {
            GuardTri tri;
            tri.corners[0] = static_cast<uint32_t>(face[0]);
            tri.corners[1] = static_cast<uint32_t>(face[i]);
            tri.corners[2] = static_cast<uint32_t>(face[i + 1]);
            tri.face = static_cast<uint32_t>(f);
            guardTriBounds(tri);
            const uint32_t slot = static_cast<uint32_t>(guardTris.size());
            guardTris.push_back(tri);
            guardTriLive.push_back(1);
            slots.push_back(slot);
            guardForEachCell(tri.lower, tri.upper, [&](uint64_t key) {
                guardCells[key].push_back(slot);
            });
        }
    };

    const auto guardRemoveFace = [&](size_t f) {
        for (const uint32_t slot : guardFaceTris[f])
            guardTriLive[slot] = 0;
        guardFaceTris[f].clear();
    };

    // The same quad measure the morph block reports: one normal for the whole face and
    // each corner expressed as the sine of its own angle against it.  It only decides
    // whether this pass starts from a folded cage, which is the condition the guard is
    // armed on - it is never part of the keep/fall-back decision.
    const auto guardQuadMinScaledJacobian = [&](const std::vector<size_t>& face) {
        if (4 != face.size())
            return 1.0;
        const Vector3& p0 = output.vertices[face[0]];
        const Vector3& p1 = output.vertices[face[1]];
        const Vector3& p2 = output.vertices[face[2]];
        const Vector3& p3 = output.vertices[face[3]];
        const Vector3 normal = (Vector3::crossProduct(p1 - p0, p2 - p0)
            + Vector3::crossProduct(p2 - p0, p3 - p0))
                                   .normalized();
        if (normal.isZero())
            return 0.0;
        double minimum = std::numeric_limits<double>::max();
        for (size_t corner = 0; corner < 4; ++corner) {
            const Vector3 first = output.vertices[face[(corner + 1) % 4]] - output.vertices[face[corner]];
            const Vector3 second = output.vertices[face[(corner + 3) % 4]] - output.vertices[face[corner]];
            const double lengthProduct = first.length() * second.length();
            if (!(lengthProduct > 1e-24))
                return 0.0;
            minimum = std::min(minimum,
                Vector3::dotProduct(Vector3::crossProduct(first, second), normal) / lengthProduct);
        }
        return minimum;
    };

    const auto guardCountFoldedQuads = [&](const std::vector<uint32_t>& faces) {
        size_t folded = 0;
        for (const uint32_t f : faces)
            if (guardQuadMinScaledJacobian(output.polygons[f]) < 0.0)
                ++folded;
        return folded;
    };

    // Faces in the set with at least one fan triangle that properly crosses a triangle
    // of another face, counted exactly like the self-intersection metric does.
    const auto guardCountSelfIntersections = [&](const std::vector<uint32_t>& faces) {
        size_t hits = 0;
        for (const uint32_t f : faces) {
            bool faceHit = false;
            for (const uint32_t probeSlot : guardFaceTris[f]) {
                const GuardTri& probe = guardTris[probeSlot];
                guardForEachCell(probe.lower, probe.upper, [&](uint64_t key) {
                    if (faceHit)
                        return;
                    const auto found = guardCells.find(key);
                    if (guardCells.end() == found)
                        return;
                    for (const uint32_t otherSlot : found->second) {
                        if (faceHit || !guardTriLive[otherSlot])
                            continue;
                        const GuardTri& other = guardTris[otherSlot];
                        if (other.face == probe.face)
                            continue;
                        bool sharesVertex = false;
                        for (int i = 0; i < 3 && !sharesVertex; ++i)
                            for (int j = 0; j < 3; ++j)
                                if (probe.corners[i] == other.corners[j]) {
                                    sharesVertex = true;
                                    break;
                                }
                        if (sharesVertex)
                            continue;
                        bool boxesOverlap = true;
                        for (int axis = 0; axis < 3 && boxesOverlap; ++axis)
                            boxesOverlap = probe.lower[axis] <= other.upper[axis]
                                && probe.upper[axis] >= other.lower[axis];
                        if (!boxesOverlap)
                            continue;
                        if (geom_detail::trianglesProperlyIntersect(
                                output.vertices[probe.corners[0]],
                                output.vertices[probe.corners[1]],
                                output.vertices[probe.corners[2]],
                                output.vertices[other.corners[0]],
                                output.vertices[other.corners[1]],
                                output.vertices[other.corners[2]]))
                            faceHit = true;
                    }
                });
            }
            if (faceHit)
                ++hits;
        }
        return hits;
    };

    std::vector<std::vector<uint32_t>> guardVertexFaces(output.vertices.size());
    for (size_t f = 0; f < output.polygons.size(); ++f)
        for (const size_t vertex : output.polygons[f])
            if (vertex < guardVertexFaces.size())
                guardVertexFaces[vertex].push_back(static_cast<uint32_t>(f));
    guardTris.reserve(2 * output.polygons.size());

    std::vector<uint32_t> guardAllFaces;
    guardAllFaces.reserve(output.polygons.size());
    for (size_t f = 0; f < output.polygons.size(); ++f)
        guardAllFaces.push_back(static_cast<uint32_t>(f));

    const auto guardRebuildGrid = [&]() {
        guardTris.clear();
        guardTriLive.clear();
        guardCells.clear();
        for (auto& slots : guardFaceTris)
            slots.clear();
        for (size_t f = 0; f < output.polygons.size(); ++f)
            guardInsertFace(f);
    };
    const auto guardRefreshFace = [&](size_t f) {
        guardRemoveFace(f);
        guardInsertFace(f);
    };
    // The guard only makes sense for a pass that inherits an unfolded cage: if this pass
    // already starts with folded quads (damage an earlier stage left behind), holding its
    // own moves back cannot undo that, it only changes what the later, unguarded hole and
    // weld passes decide.  Sub-passes that re-smooth one patch are left as they were.
    guardRebuildGrid();
    const size_t guardInputFolds = guardCountFoldedQuads(guardAllFaces);
    const bool guardActive = (nullptr == movableVertices) && 0 == guardInputFolds;
    Log::write(Log::Debug, "smoothAndProject: " + std::to_string(iterations) + " iteration(s) from " + std::to_string(guardInputFolds) + " folded quad(s) at pass entry, fold guard " + (guardActive ? "armed" : "skipped") + "\n");
    // The pass is run twice and judged as a whole rather than iteration by iteration: one
    // iteration that breaks even can still be part of a path the later passes resolve, so
    // adopting its geometry for a break-even moves the face count those unguarded passes
    // decide.  Only a pass that ends with strictly fewer crossings than the plain one is
    // kept; everything else hands the plain result back untouched.
    const auto runPass = [&](bool guarded) {
        for (size_t iteration = 0; iteration < iterations; ++iteration) {
            std::vector<Vector3> smoothedVertices(output.vertices);
            tbb::parallel_for(tbb::blocked_range<size_t>(0, output.vertices.size()),
                [&](const tbb::blocked_range<size_t>& range) {
                    for (size_t i = range.begin(); i != range.end(); ++i) {
                        if (locked[i] || neighbors[i].empty())
                            continue;
                        Vector3 center;
                        for (const auto& neighbor : neighbors[i])
                            center += output.vertices[neighbor];
                        center /= (double)neighbors[i].size();
                        if (creaseVertexMask[i]) {
                            Vector3 tangent;
                            if (ridgeTangentAt(i, &tangent)) {
                                const Vector3 offset = center - output.vertices[i];
                                smoothedVertices[i] = output.vertices[i]
                                    + 0.25 * Vector3::dotProduct(offset, tangent) * tangent;
                                continue;
                            }
                            if (hardPinCorners)
                                continue;
                            smoothedVertices[i] = output.vertices[i] + 0.1 * (center - output.vertices[i]);
                            continue;
                        }
                        smoothedVertices[i] = output.vertices[i] + smoothFactor * (center - output.vertices[i]);
                    }
                });
            tbb::parallel_for(tbb::blocked_range<size_t>(0, smoothedVertices.size()),
                [&](const tbb::blocked_range<size_t>& range) {
                    for (size_t i = range.begin(); i != range.end(); ++i) {
                        if (locked[i] || neighbors[i].empty())
                            continue;
                        Vector3 tangent;
                        const bool isRidgeLine = creaseVertexMask[i] && ridgeTangentAt(i, &tangent);
                        if (creaseVertexMask[i] && !isRidgeLine && hardPinCorners)
                            continue;
                        const Vector3* prefNorm = remeshedVertexNormals[i].isZero() ? nullptr : &remeshedVertexNormals[i];
                        Vector3 projected;
                        if (projectPointToSource(smoothedVertices[i], averageEdgeLength, &projected, prefNorm)) {
                            if (isRidgeLine) {
                                if (nullptr != input.featureGraph && !input.featureGraph->empty()) {
                                    FeatureQueryHit hit;
                                    const double snapRadius = 0.35 * averageEdgeLength;
                                    if (input.featureGraph->queryNearestSegment(smoothedVertices[i], snapRadius, &hit)
                                        && hit.valid
                                        && hit.distanceSquared < (projected - smoothedVertices[i]).lengthSquared()) {
                                        projected = hit.point;
                                    }
                                }
                                const Vector3 move = projected - smoothedVertices[i];
                                const Vector3 normalDrift = move - Vector3::dotProduct(move, tangent) * tangent;
                                if (normalDrift.lengthSquared() > 0.04 * averageEdgeLength * averageEdgeLength)
                                    continue;
                            }
                            smoothedVertices[i] = projected;
                        }
                    }
                });
            if (!guarded) {
                replaceRemeshedVertices(std::move(smoothedVertices));
                continue;
            }
            guardRebuildGrid();
            std::vector<std::pair<uint32_t, Vector3>> rejectedVertices;
            for (size_t i = 0; i < output.vertices.size(); ++i) {
                if (locked[i] || guardVertexFaces[i].empty())
                    continue;
                if ((smoothedVertices[i] - output.vertices[i]).lengthSquared() <= 1e-24)
                    continue;
                const std::vector<uint32_t>& incidentFaces = guardVertexFaces[i];
                const Vector3 previousPosition = output.vertices[i];
                const size_t crossingsBefore = guardCountSelfIntersections(incidentFaces);
                // Halve the step before giving up on it: a move that is too long to stay
                // unfolded is often fine at half length, and the shorter step keeps the cage
                // closer to where the historical pass put it.
                bool accepted = false;
                for (const double alpha : { 1.0, 0.5, 0.25 }) {
                    output.vertices[i] = previousPosition + alpha * (smoothedVertices[i] - previousPosition);
                    for (const uint32_t f : incidentFaces)
                        guardRefreshFace(f);
                    if (guardCountSelfIntersections(incidentFaces) <= crossingsBefore) {
                        accepted = true;
                        break;
                    }
                }
                if (accepted)
                    continue;
                output.vertices[i] = previousPosition;
                for (const uint32_t f : incidentFaces)
                    guardRefreshFace(f);
                rejectedVertices.emplace_back(static_cast<uint32_t>(i), previousPosition);
            }
            // Smoothing only moves vertices, so the uv channel keeps its order.
            replaceRemeshedVertices(std::vector<Vector3>(output.vertices));
        }
        guardRebuildGrid();
        return guardCountSelfIntersections(guardAllFaces);
    };

    const std::vector<Vector3> callStartPositions(output.vertices);
    if (!guardActive) {
        runPass(false);
        return;
    }
    const size_t plainCrossings = runPass(false);
    const std::vector<Vector3> plainPositions(output.vertices);
    output.vertices = callStartPositions;
    const size_t guardedCrossings = runPass(true);
    if (!(guardedCrossings < plainCrossings))
        output.vertices = plainPositions;
    // Only vertices moved, so the uv channel keeps its order.
    replaceRemeshedVertices(std::vector<Vector3>(output.vertices));
}

void QuadExtractor::Impl::smoothAroundVertices(const std::unordered_set<size_t>& seedVertices,
    size_t rings, size_t iterations)
{
    if (seedVertices.empty() || output.polygons.empty())
        return;

    // Refill the reusable index instead of allocating it per call.  It is a
    // compressed sparse row: the rebuild is two count-sort passes and the rows live
    // in one contiguous array, so a thousand refills do not leave a thousand small
    // blocks behind for the allocator to track.
    size_t vertexBound = 0;
    for (const auto& face : output.polygons)
        for (const auto& vertex : face)
            if (vertex + 1 > vertexBound)
                vertexBound = vertex + 1;
    detail::buildVertexFaceCsr(vertexBound, output.polygons.size(),
        output.polygons, &graph.vertexFaceScratch);
    const detail::VertexFaceCsr& vertexFaces = graph.vertexFaceScratch;

    // Rings of faces grown from the seed points, the vertices sitting on the outer
    // border of the patch anchor the smoothing
    std::unordered_set<size_t> patchFaces;
    std::unordered_set<size_t> frontier;
    for (const auto& vertex : seedVertices) {
        if (vertexFaces.facesAround(vertex).empty())
            continue;
        frontier.insert(vertex);
    }
    for (size_t ring = 0; ring < rings && !frontier.empty(); ++ring) {
        std::unordered_set<size_t> nextFrontier;
        for (const auto& vertex : frontier) {
            for (const auto& faceIndex : vertexFaces.facesAround(vertex)) {
                if (!patchFaces.insert(faceIndex).second)
                    continue;
                for (const auto& neighborVertex : output.polygons[faceIndex])
                    nextFrontier.insert(neighborVertex);
            }
        }
        frontier = std::move(nextFrontier);
    }

    std::unordered_set<size_t> movableVertices;
    for (const auto& faceIndex : patchFaces) {
        for (const auto& vertex : output.polygons[faceIndex])
            movableVertices.insert(vertex);
    }
    for (auto it = movableVertices.begin(); it != movableVertices.end();) {
        bool onPatchBorder = false;
        for (const auto& faceIndex : vertexFaces.facesAround(*it)) {
            if (!patchFaces.contains(faceIndex)) {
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

}
