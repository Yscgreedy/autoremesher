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
#include <cmath>
#include <core/base/logging.h>
#include <core/extract/quadcreasesmoother.h>
#include <core/extract/quadextractor_impl.h>
#include <core/extract/quadextractor_internal.h>
#include <core/extract/quadextractor_quadopt_internal.h>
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

namespace {

    // The ridge test the smoothing pass and the tangential pass both use: a crease
    // vertex with exactly two crease edges whose directions are opposed describes a
    // line, not a corner.  One crease edge or three of them is a corner or a kink and
    // stays pinned -- which is also what keeps a cross-band edge from being snapped as
    // a whole: its two ends are the two sides of the crease, and only a vertex with a
    // line through it belongs on the line.
    bool ridgeTangentAt(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& creaseNeighbors,
        size_t vertex,
        Vector3* tangentOut)
    {
        if (vertex >= creaseNeighbors.size())
            return false;
        const auto& ridgeNeighbors = creaseNeighbors[vertex];
        if (2 != ridgeNeighbors.size())
            return false;
        if (ridgeNeighbors[0] >= vertices.size() || ridgeNeighbors[1] >= vertices.size())
            return false;
        const Vector3 d0 = (vertices[ridgeNeighbors[0]] - vertices[vertex]).normalized();
        const Vector3 d1 = (vertices[ridgeNeighbors[1]] - vertices[vertex]).normalized();
        if (Vector3::dotProduct(d0, d1) > -0.70)
            return false;
        *tangentOut = (vertices[ridgeNeighbors[1]] - vertices[ridgeNeighbors[0]]).normalized();
        return !tangentOut->isZero();
    }

    Vector3 closestPointOnSegment(const Vector3& point, const Vector3& a, const Vector3& b)
    {
        const Vector3 ab = b - a;
        const double lengthSquared = ab.lengthSquared();
        if (!(lengthSquared > 1e-24))
            return a;
        double t = Vector3::dotProduct(point - a, ab) / lengthSquared;
        t = std::clamp(t, 0.0, 1.0);
        return a + t * ab;
    }

} // namespace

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

    const auto ridgeAt = [&](size_t i, Vector3* tangentOut) {
        return ridgeTangentAt(output.vertices, creaseNeighbors, i, tangentOut);
    };

    const bool hardPinCorners = ctrl.options.sharpEdgeDegrees <= 48.0;
    const double smoothFactor = 0.5;

    // The folded-quad count at the entry of this pass is the number the #215 fold-guard
    // experiments turned on, and the one a log reader needs to tell the two situations
    // apart: a pass that starts unfolded, where this pass's own smoothing is the only
    // thing that can fold it, and a pass that inherits folds from an earlier stage,
    // where holding this pass back can only clean them up rather than prevent them.
    // Measured and logged only; no later decision reads this number.
    size_t foldedQuadsAtEntry = 0;
    for (const auto& face : output.polygons) {
        if (4 != face.size())
            continue;
        const Vector3 normal = detail::polygonAreaNormal(output.vertices, face).normalized();
        if (normal.isZero())
            continue;
        double minimum = 1.0;
        for (size_t corner = 0; corner < 4; ++corner) {
            const Vector3 first = output.vertices[face[(corner + 1) % 4]] - output.vertices[face[corner]];
            const Vector3 second = output.vertices[face[(corner + 3) % 4]] - output.vertices[face[corner]];
            const double lengthProduct = first.length() * second.length();
            if (!(lengthProduct > 1e-24)) {
                minimum = -1.0;
                break;
            }
            minimum = std::min(minimum,
                Vector3::dotProduct(Vector3::crossProduct(first, second), normal) / lengthProduct);
        }
        if (minimum < 0.0)
            ++foldedQuadsAtEntry;
    }
    Log::write(Log::Debug, "smoothAndProject: " + std::to_string(iterations) + " iteration(s) from " + std::to_string(foldedQuadsAtEntry) + " folded quad(s) at pass entry\n");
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
                        if (ridgeAt(i, &tangent)) {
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
                    const bool isRidgeLine = creaseVertexMask[i] && ridgeAt(i, &tangent);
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
        // Smoothing only moves vertices, so the uv channel keeps its order.
        replaceRemeshedVertices(std::move(smoothedVertices));
    }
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

// The crease row of the output is where the projection is only half applied:
// buildCreaseMask decides which vertices belong to a source crease, and the
// smoothing pass lets each of them keep up to a face width of distance to the
// crease, because it can only pull them onto the source *surface*.  The plane
// constraint is hard and the crease constraint is soft in the same mesh.
//
// This pass makes the crease one hard as well.  The mask decides *which* vertices
// are crease vertices; this pass decides where their crease is: a crease vertex
// with one or two crease edges whose own edges resolve to a single source polyline
// is moved onto that polyline's nearest point.  A junction (three or more crease
// edges), a vertex whose crease edges straddle two polylines, and a vertex whose
// own polyline point is farther than half an output edge keep the projected
// position.
//
// Snapping both ends of an edge that crosses the band would pull the two sides of
// the crease onto one line and fold the quad between them, so vertex selection is
// not what protects this pass: the acceptance is.  The move is accepted only if
// every incident quad keeps a positive scaled Jacobian (or improves, when it was
// already folded) and no self-intersection is added -- the acceptance the
// tangential pass uses -- and a rejected vertex keeps the projected position.  uv
// is one per vertex and is indexed by the vertex id, so the moved vertex keeps its
// uv without a retarget.
void QuadExtractor::Impl::snapCreaseVerticesToOwnSourcePolylines()
{
    if (ctrl.options.sharpEdgeDegrees <= 0.0
        || output.vertices.empty()
        || output.polygons.empty())
        return;
    const FeatureGraph* featureGraph = input.featureGraph;
    if (nullptr == featureGraph || featureGraph->empty())
        return;
    const std::vector<Vector3>* projVerts = projectionVertices();
    const std::vector<std::vector<size_t>>* projTris = projectionTriangles();
    AxisAlignedBoudingBoxTree* tree = projectionTree();
    if (nullptr == projVerts || nullptr == projTris || projTris->empty() || nullptr == tree)
        return;

    // The same edge table smoothAndProject builds, so the crease mask below is the
    // answer to the same question the smoothing pass asked of this mesh.
    std::map<std::pair<size_t, size_t>, SmoothEdgeAdjacency> edges;
    for (size_t f = 0; f < output.polygons.size(); ++f) {
        const auto& face = output.polygons[f];
        for (size_t i = 0; i < face.size(); ++i) {
            const size_t j = (i + 1) % face.size();
            if (face[i] >= output.vertices.size() || face[j] >= output.vertices.size())
                continue;
            auto& info = edges[{ std::min(face[i], face[j]), std::max(face[i], face[j]) }];
            if (0 == info.count)
                info.f0 = f;
            else if (1 == info.count)
                info.f1 = f;
            ++info.count;
        }
    }
    if (edges.empty())
        return;

    std::vector<char> boundaryVertex(output.vertices.size(), 0);
    double totalEdgeLength = 0.0;
    for (const auto& [edgeKey, edgeInfo] : edges) {
        totalEdgeLength += (output.vertices[edgeKey.first] - output.vertices[edgeKey.second]).length();
        if (1 == edgeInfo.count) {
            boundaryVertex[edgeKey.first] = 1;
            boundaryVertex[edgeKey.second] = 1;
        }
    }
    const double averageEdgeLength = totalEdgeLength / (double)edges.size();
    if (!(averageEdgeLength > 0.0))
        return;

    std::vector<char> creaseVertexMask;
    std::vector<std::vector<size_t>> creaseNeighbors;
    buildCreaseMask(output.vertices, output.polygons, edges,
        *projVerts, *projTris, *tree, averageEdgeLength, ctrl.options.sharpEdgeDegrees,
        &creaseVertexMask, &creaseNeighbors);

    constexpr uint8_t creaseKindMask = static_cast<uint8_t>(FeatureEdgeKind::Crease);
    constexpr size_t noPolyline = std::numeric_limits<size_t>::max();
    // The same probe the mask verified the edge with; here it names the polyline
    // instead of answering yes/no, so "the nearest crease" cannot mean a boundary
    // segment or another patch's ridge.
    const double probeRadius = 0.35 * averageEdgeLength;
    std::map<std::pair<size_t, size_t>, size_t> edgePolyline;
    for (size_t i = 0; i < output.vertices.size(); ++i) {
        if (0 == creaseVertexMask[i])
            continue;
        for (const size_t j : creaseNeighbors[i]) {
            if (j >= output.vertices.size() || j < i)
                continue;
            const auto key = std::make_pair(i, j);
            if (edgePolyline.end() != edgePolyline.find(key))
                continue;
            FeatureQueryHit hit;
            const Vector3 middle = 0.5 * (output.vertices[i] + output.vertices[j]);
            size_t owner = noPolyline;
            if (featureGraph->queryNearestSegment(middle, probeRadius, &hit)
                && hit.valid
                && 0 != (hit.kindMask & creaseKindMask))
                owner = hit.polylineId;
            edgePolyline[key] = owner;
        }
    }

    detail::buildVertexFaceCsr(output.vertices.size(), output.polygons.size(),
        output.polygons, &graph.vertexFaceScratch);
    const detail::VertexFaceCsr& vertexFaces = graph.vertexFaceScratch;

    detail::LocalTriGrid triGrid;
    triGrid.build(output.vertices, output.polygons, 1.5 * averageEdgeLength);

    // Half an output edge, normalised by the output itself: past it the nearest
    // polyline point is not this vertex being nailed down, it is a re-placement.
    // This is the only length in the pass.
    const double maximumSnapDistance = 0.5 * averageEdgeLength;
    const double maximumSnapDistanceSquared = maximumSnapDistance * maximumSnapDistance;
    const auto& polylines = featureGraph->polylines();

    size_t creaseVertices = 0;
    size_t skippedJunction = 0;
    size_t boundarySkipped = 0;
    size_t skippedNoPolyline = 0;
    size_t skippedByCap = 0;
    size_t rejectedByGuard = 0;
    size_t moved = 0;
    for (size_t i = 0; i < output.vertices.size(); ++i) {
        if (0 == creaseVertexMask[i])
            continue;
        ++creaseVertices;
        // A junction is the one shape this rule refuses outright: with three or
        // more crease edges the vertex is the meeting point of several source
        // creases and "its" polyline is not defined.  One or two edges are fine as
        // long as they agree on the polyline.
        const auto& vertexCreaseEdges = creaseNeighbors[i];
        if (vertexCreaseEdges.empty() || vertexCreaseEdges.size() > 2) {
            ++skippedJunction;
            continue;
        }
        if (boundaryVertex[i]) {
            ++boundarySkipped;
            continue;
        }
        size_t owner = noPolyline;
        bool consistent = true;
        for (const size_t j : vertexCreaseEdges) {
            const auto key = i < j ? std::make_pair(i, j) : std::make_pair(j, i);
            const auto it = edgePolyline.find(key);
            const size_t edgeOwner = (edgePolyline.end() == it) ? noPolyline : it->second;
            if (noPolyline == edgeOwner) {
                consistent = false;
                break;
            }
            if (noPolyline == owner)
                owner = edgeOwner;
            else if (owner != edgeOwner) {
                consistent = false;
                break;
            }
        }
        if (!consistent || noPolyline == owner || owner >= polylines.size()) {
            ++skippedNoPolyline;
            continue;
        }
        const auto& points = polylines[owner].points;
        if (points.size() < 2) {
            ++skippedNoPolyline;
            continue;
        }

        const Vector3 oldPos = output.vertices[i];
        double bestDistanceSquared = maximumSnapDistanceSquared;
        Vector3 target;
        bool found = false;
        const size_t segmentCount = polylines[owner].closed ? points.size() : points.size() - 1;
        for (size_t s = 0; s < segmentCount; ++s) {
            const Vector3& a = points[s];
            const Vector3& b = points[(s + 1) % points.size()];
            const Vector3 candidate = closestPointOnSegment(oldPos, a, b);
            const double distanceSquared = (candidate - oldPos).lengthSquared();
            if (distanceSquared < bestDistanceSquared) {
                bestDistanceSquared = distanceSquared;
                target = candidate;
                found = true;
            }
        }
        if (!found) {
            ++skippedByCap;
            continue;
        }

        const auto incidentFaces = vertexFaces.facesAround(i);
        if (incidentFaces.empty()) {
            ++skippedNoPolyline;
            continue;
        }
        Vector3 vertexNormal;
        for (const size_t f : incidentFaces)
            vertexNormal += detail::polygonAreaNormal(output.vertices, output.polygons[f]);
        vertexNormal.normalize();

        double sjBefore = std::numeric_limits<double>::max();
        for (const size_t f : incidentFaces)
            sjBefore = std::min(sjBefore, detail::quadMinScaledJacobian(output.vertices, output.polygons[f], vertexNormal));
        const size_t siBefore = triGrid.countFaceSetSelfIntersections(incidentFaces);

        output.vertices[i] = target;
        double sjAfter = std::numeric_limits<double>::max();
        for (const size_t f : incidentFaces)
            sjAfter = std::min(sjAfter, detail::quadMinScaledJacobian(output.vertices, output.polygons[f], vertexNormal));

        bool accepted = (sjBefore <= 0.0) ? (sjAfter > sjBefore + 1e-4) : (sjAfter > 0.05);
        if (accepted) {
            for (const size_t f : incidentFaces) {
                triGrid.removeFace(f);
                triGrid.insertFace(f);
            }
            if (triGrid.countFaceSetSelfIntersections(incidentFaces) > siBefore)
                accepted = false;
        }
        if (accepted) {
            ++moved;
            continue;
        }
        output.vertices[i] = oldPos;
        for (const size_t f : incidentFaces) {
            triGrid.removeFace(f);
            triGrid.insertFace(f);
        }
        ++rejectedByGuard;
    }

    if (0 == creaseVertices)
        return;
    Log::write(Log::Debug, "Crease snap: " + std::to_string(moved) + " of " + std::to_string(creaseVertices) + " crease vertex/vertices moved onto their own source crease polyline, " + std::to_string(skippedByCap) + " left out by the half-edge cap, " + std::to_string(rejectedByGuard) + " rejected by the fold guard, " + std::to_string(skippedJunction) + " at a junction or without a single polyline owner, " + std::to_string(boundarySkipped) + " boundary vertex/vertices skipped\n");
}

}
