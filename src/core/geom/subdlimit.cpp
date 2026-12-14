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

// Catmull-Clark limit-position fitting.  Two derivations belong here, because both
// were checked against a real subdivision instead of quoted from memory:
//
// 1) The limit stencil.  For a valence-n vertex the 1-ring [V, neighbours, face
//    points] closes under one refinement step, so the limit point is the fixed
//    point of a (2n+1)-state linear map, and its first row is the stencil:
//
//        L = ( n(n-1)*V + 2*sum(n_i) + 4*sum(f_i) ) / ( n(n+5) )
//
//    Cross-check on a closed cube corner (valence 3, subdivided 2x2 per face): the
//    vertex point walks 1, 0.77778, 0.75463, 0.75077, 0.75013, 0.75002 - so the
//    limit is 0.75, and this stencil gives
//    (3*2*1 + 2*(1+1+0) + 4*(1+0.5+0.5)) / (3*8) = 0.75.  The often quoted
//    variant (n^2*V + 4*edge-midpoints + sum(face points)) gives 0.875 there:
//    it is not this scheme's limit position, which is why the fit also measures
//    the result against an actual subdivision (beforeSubdivision/afterSubdivision)
//    rather than trusting the formula.
//
// 2) The step.  The stencil's weights sum to 1 and every one of them sits on the
//    1-ring, so a correction the whole ring shares - which is what "the
//    subdivision shrank me towards my neighbours" is - moves the limit position
//    about 1:1, and the step is V += damping * (T - L).  Dividing by the
//    coefficient on V itself, w0 = (n-1)/(n+5), would be the textbook inverse of
//    a Jacobi step and assumes the neighbours stay put; it was measured to
//    overshoot (see the note at the step itself).  All limit positions are taken
//    from the same cage (Jacobi), because a Gauss-Seidel sweep would pull towards
//    targets computed from a half-updated neighbour ring.

#include <AutoRemesher/Deviation>
#include <core/geom/edgekey.h>
#include <core/geom/subdlimit.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <unordered_map>
#include <vector>

namespace AutoRemesher {

namespace {

    // One pass over the cage's faces produces everything the limit stencil and the
    // subdivision both need: which faces touch a vertex, which vertices are its
    // neighbours, and how many faces share an edge.  Building it once and passing
    // it around is what keeps "valence", "border" and "crease" from meaning
    // slightly different things in the three places that ask.
    struct CageTopology {
        std::vector<std::vector<uint32_t>> vertexFaces;
        // Parallel arrays: neighbour k of a vertex, and the edge that reaches it.
        std::vector<std::vector<uint32_t>> vertexNeighbours;
        std::vector<std::vector<uint32_t>> vertexEdges;
        std::vector<std::array<uint32_t, 2>> edgeVertices;
        std::vector<std::vector<uint32_t>> edgeFaces;
        std::unordered_map<uint64_t, uint32_t> edgeIds;
    };

    uint32_t edgeIndexBetween(const CageTopology& topology, size_t a, size_t b)
    {
        const auto found = topology.edgeIds.find(geom_detail::packUndirectedEdgeKey(a, b));
        return found == topology.edgeIds.end() ? 0u : found->second;
    }

    bool buildCageTopology(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces,
        CageTopology* topology)
    {
        if (vertices.empty() || faces.empty())
            return false;
        // Edge keys pack two vertex ids into one 64-bit key.
        if (vertices.size() > 0xffffffffull)
            return false;

        topology->vertexFaces.assign(vertices.size(), {});
        topology->vertexNeighbours.assign(vertices.size(), {});
        topology->vertexEdges.assign(vertices.size(), {});
        topology->edgeVertices.clear();
        topology->edgeFaces.clear();
        topology->edgeIds.clear();
        topology->edgeIds.reserve(faces.size() * 2);

        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const std::vector<size_t>& face = faces[faceIndex];
            if (face.size() < 3)
                return false;
            for (size_t corner = 0; corner < face.size(); ++corner) {
                const size_t a = face[corner];
                const size_t b = face[(corner + 1) % face.size()];
                if (a >= vertices.size() || b >= vertices.size() || a == b)
                    return false;
                const uint64_t key = geom_detail::packUndirectedEdgeKey(a, b);
                uint32_t edge = 0;
                const auto found = topology->edgeIds.find(key);
                if (found == topology->edgeIds.end()) {
                    edge = static_cast<uint32_t>(topology->edgeVertices.size());
                    topology->edgeIds.emplace(key, edge);
                    topology->edgeVertices.push_back({ static_cast<uint32_t>(std::min(a, b)),
                        static_cast<uint32_t>(std::max(a, b)) });
                    topology->edgeFaces.emplace_back();
                } else {
                    edge = found->second;
                }
                topology->edgeFaces[edge].push_back(static_cast<uint32_t>(faceIndex));

                // Record the neighbour link in both directions.  The link is
                // undirected because the border rules below walk a vertex's
                // neighbours to find its two border ends, and a one-way link would
                // hide them from the vertex the face's winding points away from.
                // A face that lists the same pair twice (a pinched corner) must not
                // produce a duplicate neighbour: the valence would be right but the
                // mask would weight one direction twice.
                const auto addLink = [&](size_t from, size_t to, uint32_t edgeId) {
                    std::vector<uint32_t>& neighbours = topology->vertexNeighbours[from];
                    if (std::find(neighbours.begin(), neighbours.end(), static_cast<uint32_t>(to)) == neighbours.end()) {
                        neighbours.push_back(static_cast<uint32_t>(to));
                        topology->vertexEdges[from].push_back(edgeId);
                    }
                };
                addLink(a, b, edge);
                addLink(b, a, edge);
            }
            for (const size_t vertex : face) {
                std::vector<uint32_t>& incident = topology->vertexFaces[vertex];
                if (incident.empty() || incident.back() != static_cast<uint32_t>(faceIndex))
                    incident.push_back(static_cast<uint32_t>(faceIndex));
            }
        }
        return true;
    }

    Vector3 faceCentroid(const std::vector<Vector3>& vertices, const std::vector<size_t>& face)
    {
        Vector3 sum;
        for (const size_t vertex : face)
            sum += vertices[vertex];
        return sum * (1.0 / static_cast<double>(face.size()));
    }

    Vector3 faceNormal(const std::vector<Vector3>& vertices, const std::vector<size_t>& face)
    {
        Vector3 normal;
        for (size_t i = 1; i + 1 < face.size(); ++i) {
            normal += Vector3::crossProduct(vertices[face[i]] - vertices[face[0]],
                vertices[face[i + 1]] - vertices[face[0]]);
        }
        const double length = normal.length();
        if (length > 1e-20)
            normal = normal * (1.0 / length);
        return normal;
    }

    double dihedralDegrees(const Vector3& first, const Vector3& second)
    {
        if (first.isZero() || second.isZero())
            return 0.0;
        const double cosine = std::clamp(Vector3::dotProduct(first, second), -1.0, 1.0);
        return std::acos(cosine) * 180.0 / std::numbers::pi;
    }

    double boundingDiagonal(const std::vector<Vector3>& vertices)
    {
        if (vertices.empty())
            return 0.0;
        Vector3 minimum = vertices.front();
        Vector3 maximum = vertices.front();
        for (const Vector3& vertex : vertices) {
            for (int axis = 0; axis < 3; ++axis) {
                minimum[axis] = std::min(minimum[axis], vertex[axis]);
                maximum[axis] = std::max(maximum[axis], vertex[axis]);
            }
        }
        return (maximum - minimum).length();
    }

    // The limit position of one vertex, given the topology and the face centroids
    // of the *current* cage.  See note 1 at the top of this file.
    Vector3 limitPositionWith(const std::vector<Vector3>& vertices,
        const std::vector<Vector3>& centroids,
        const CageTopology& topology,
        size_t vertexIndex)
    {
        const std::vector<uint32_t>& incident = topology.vertexFaces[vertexIndex];
        const std::vector<uint32_t>& neighbours = topology.vertexNeighbours[vertexIndex];
        const std::vector<uint32_t>& incidentEdges = topology.vertexEdges[vertexIndex];
        const double valence = static_cast<double>(incident.size());
        if (valence < 3.0)
            return vertices[vertexIndex];

        // An edge owned by exactly one face is a border, one owned by more than two
        // is non-manifold.  A closed interior vertex has neither, and only then do
        // the two ring sums below mean what the stencil assumes they mean.
        bool onBorder = false;
        bool nonManifold = false;
        std::vector<uint32_t> borderNeighbours;
        borderNeighbours.reserve(2);
        const size_t linkCount = std::min(neighbours.size(), incidentEdges.size());
        for (size_t link = 0; link < linkCount; ++link) {
            const size_t edgeFaceCount = topology.edgeFaces[incidentEdges[link]].size();
            if (edgeFaceCount > 2) {
                nonManifold = true;
                continue;
            }
            if (edgeFaceCount != 2)
                onBorder = true;
            if (edgeFaceCount == 1)
                borderNeighbours.push_back(neighbours[link]);
        }
        // Next to a non-manifold edge the ring is not a disc, so there is no limit
        // position to speak of; leaving the vertex alone is the only safe answer.
        if (nonManifold)
            return vertices[vertexIndex];
        // Along a border the surface is a cubic B-spline curve, whose limit stencil
        // is (p0 + 4*p1 + p2) / 6.  A border corner (any other number of border
        // neighbours) is a corner of the opening the caller modelled: it stays put.
        if (onBorder) {
            if (borderNeighbours.size() == 2)
                return (vertices[borderNeighbours[0]] + vertices[vertexIndex] * 4.0
                           + vertices[borderNeighbours[1]])
                    * (1.0 / 6.0);
            return vertices[vertexIndex];
        }
        // The stencil's weights sum to one over a complete ring.  A locally flipped
        // or repeated face breaks that, and summing whatever is left would pull the
        // limit position towards the origin instead of leaving the vertex in place.
        if (neighbours.size() != incident.size())
            return vertices[vertexIndex];

        Vector3 neighbourSum;
        for (const uint32_t neighbour : neighbours)
            neighbourSum += vertices[neighbour];
        Vector3 centroidSum;
        for (const uint32_t face : incident)
            centroidSum += centroids[face];

        const double weight = valence * (valence + 5.0);
        return (vertices[vertexIndex] * (valence * (valence - 1.0))
                   + neighbourSum * 2.0
                   + centroidSum * 4.0)
            * (1.0 / weight);
    }

    // What the fit must not move, and why: an open border is the opening the caller
    // modelled and a feature edge is the chamfer they asked for.  Both would be
    // eaten by a fit that only knows "make the limit surface touch the high-poly".
    struct PinSet {
        std::vector<uint8_t> pinned;
        std::size_t boundaryEdges = 0;
        std::size_t creaseEdges = 0;
        std::size_t nonManifoldEdges = 0;
    };

    PinSet buildPinSet(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces,
        const CageTopology& topology,
        double featureDegrees)
    {
        PinSet pins;
        pins.pinned.assign(vertices.size(), 0);

        std::vector<Vector3> normals(faces.size());
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex)
            normals[faceIndex] = faceNormal(vertices, faces[faceIndex]);

        const auto pin = [&pins](size_t vertex) {
            if (vertex < pins.pinned.size())
                pins.pinned[vertex] = 1;
        };
        for (size_t edgeIndex = 0; edgeIndex < topology.edgeVertices.size(); ++edgeIndex) {
            const auto& ends = topology.edgeVertices[edgeIndex];
            const std::vector<uint32_t>& edgeFaces = topology.edgeFaces[edgeIndex];
            if (edgeFaces.size() > 2) {
                ++pins.nonManifoldEdges;
                pin(ends[0]);
                pin(ends[1]);
                continue;
            }
            if (edgeFaces.size() < 2) {
                ++pins.boundaryEdges;
                pin(ends[0]);
                pin(ends[1]);
                continue;
            }
            if (dihedralDegrees(normals[edgeFaces[0]], normals[edgeFaces[1]]) >= featureDegrees) {
                ++pins.creaseEdges;
                pin(ends[0]);
                pin(ends[1]);
            }
        }
        return pins;
    }

    bool measureOneSubdivision(const std::vector<Vector3>& cage,
        const std::vector<std::vector<size_t>>& faces,
        const std::vector<Vector3>& referenceVertices,
        const std::vector<std::vector<size_t>>& referenceTriangles,
        SubdLimitMeasurement* measurement)
    {
        if (nullptr == measurement)
            return false;
        std::vector<Vector3> subdividedVertices;
        std::vector<std::vector<size_t>> subdividedFaces;
        if (!subdivideCatmullClarkOnce(cage, faces, &subdividedVertices, &subdividedFaces))
            return false;
        const DeviationStats stats = measureDeviation(subdividedVertices, referenceVertices, referenceTriangles);
        measurement->samples = stats.samples;
        measurement->mean = stats.mean;
        measurement->rms = stats.rms;
        measurement->p95 = stats.p95;
        measurement->max = stats.max;
        return stats.samples > 0;
    }

}

Vector3 subdLimitPosition(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    std::size_t vertexIndex)
{
    if (vertexIndex >= vertices.size())
        return Vector3();
    CageTopology topology;
    if (!buildCageTopology(vertices, faces, &topology))
        return vertices[vertexIndex];
    std::vector<Vector3> centroids(faces.size());
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex)
        centroids[faceIndex] = faceCentroid(vertices, faces[faceIndex]);
    return limitPositionWith(vertices, centroids, topology, vertexIndex);
}

std::vector<SubdCreaseEdge> collectSubdCreaseEdges(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    double featureDegrees)
{
    std::vector<SubdCreaseEdge> result;
    CageTopology topology;
    if (!buildCageTopology(vertices, faces, &topology))
        return result;

    std::vector<Vector3> normals(faces.size());
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex)
        normals[faceIndex] = faceNormal(vertices, faces[faceIndex]);

    for (size_t edgeIndex = 0; edgeIndex < topology.edgeVertices.size(); ++edgeIndex) {
        const auto& ends = topology.edgeVertices[edgeIndex];
        const std::vector<uint32_t>& edgeFaces = topology.edgeFaces[edgeIndex];
        SubdCreaseEdge edge;
        edge.a = ends[0];
        edge.b = ends[1];
        if (edgeFaces.size() < 2) {
            // A border edge is a crease a DCC honours by default; the weight it
            // needs is "keep this border", which is what boundary=true says.
            edge.boundary = true;
            edge.degrees = 0.0;
            result.push_back(edge);
            continue;
        }
        if (edgeFaces.size() > 2) {
            // Non-manifold: no dihedral exists.  It is pinned in the fit, so it is
            // reported as a full crease rather than dropped from the list.
            edge.degrees = 180.0;
            result.push_back(edge);
            continue;
        }
        edge.degrees = dihedralDegrees(normals[edgeFaces[0]], normals[edgeFaces[1]]);
        if (edge.degrees >= featureDegrees)
            result.push_back(edge);
    }
    return result;
}

bool subdivideCatmullClarkOnce(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    std::vector<Vector3>* outVertices,
    std::vector<std::vector<size_t>>* outFaces)
{
    if (nullptr == outVertices || nullptr == outFaces)
        return false;
    outVertices->clear();
    outFaces->clear();

    CageTopology topology;
    if (!buildCageTopology(vertices, faces, &topology))
        return false;

    const size_t vertexCount = vertices.size();
    const size_t edgeCount = topology.edgeVertices.size();
    const size_t faceCount = faces.size();
    outVertices->assign(vertexCount + edgeCount + faceCount, Vector3());

    std::vector<Vector3> centroids(faceCount);
    for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
        centroids[faceIndex] = faceCentroid(vertices, faces[faceIndex]);
        (*outVertices)[vertexCount + edgeCount + faceIndex] = centroids[faceIndex];
    }

    // Edge points: the average of the four corners of the two faces an interior
    // edge separates, the midpoint on a border (a border edge belongs to one face,
    // so the four-point average would pull it inwards and shrink the opening).
    for (size_t edgeIndex = 0; edgeIndex < edgeCount; ++edgeIndex) {
        const auto& ends = topology.edgeVertices[edgeIndex];
        const std::vector<uint32_t>& edgeFaces = topology.edgeFaces[edgeIndex];
        if (edgeFaces.size() == 2) {
            (*outVertices)[vertexCount + edgeIndex] = (vertices[ends[0]] + vertices[ends[1]]
                                                          + centroids[edgeFaces[0]] + centroids[edgeFaces[1]])
                * 0.25;
        } else {
            (*outVertices)[vertexCount + edgeIndex] = (vertices[ends[0]] + vertices[ends[1]]) * 0.5;
        }
    }

    // Vertex points: the Catmull-Clark interior rule, the cubic B-spline curve rule
    // along a border, and no movement for a border corner.  This rule is what the
    // limit stencil above is the fixed point of - the two have to stay in step.
    for (size_t vertexIndex = 0; vertexIndex < vertexCount; ++vertexIndex) {
        const std::vector<uint32_t>& incident = topology.vertexFaces[vertexIndex];
        const std::vector<uint32_t>& neighbours = topology.vertexNeighbours[vertexIndex];
        if (incident.empty()) {
            (*outVertices)[vertexIndex] = vertices[vertexIndex];
            continue;
        }
        const std::vector<uint32_t>& incidentEdges = topology.vertexEdges[vertexIndex];
        bool hasNonManifold = false;
        std::vector<uint32_t> borderNeighbours;
        borderNeighbours.reserve(2);
        const size_t linkCount = std::min(neighbours.size(), incidentEdges.size());
        for (size_t link = 0; link < linkCount; ++link) {
            const size_t edgeFaceCount = topology.edgeFaces[incidentEdges[link]].size();
            if (edgeFaceCount > 2)
                hasNonManifold = true;
            else if (edgeFaceCount == 1)
                borderNeighbours.push_back(neighbours[link]);
        }
        if (hasNonManifold) {
            (*outVertices)[vertexIndex] = vertices[vertexIndex];
            continue;
        }
        if (!borderNeighbours.empty()) {
            if (borderNeighbours.size() == 2) {
                (*outVertices)[vertexIndex] = (vertices[borderNeighbours[0]]
                                                  + vertices[vertexIndex] * 6.0
                                                  + vertices[borderNeighbours[1]])
                    * 0.125;
            } else {
                (*outVertices)[vertexIndex] = vertices[vertexIndex];
            }
            continue;
        }
        // As in the limit stencil: the mask divides by the valence, so it may only
        // run when the ring really has one neighbour per incident face.
        if (incident.size() < 3 || neighbours.size() != incident.size()) {
            (*outVertices)[vertexIndex] = vertices[vertexIndex];
            continue;
        }
        const double valence = static_cast<double>(incident.size());
        Vector3 faceAverage;
        for (const uint32_t face : incident)
            faceAverage += centroids[face];
        faceAverage = faceAverage * (1.0 / valence);
        Vector3 edgeAverage;
        for (const uint32_t neighbour : neighbours)
            edgeAverage += (vertices[vertexIndex] + vertices[neighbour]) * 0.5;
        edgeAverage = edgeAverage * (1.0 / valence);
        (*outVertices)[vertexIndex] = (faceAverage + edgeAverage * 2.0
                                          + vertices[vertexIndex] * (valence - 3.0))
            * (1.0 / valence);
    }

    outFaces->reserve(faceCount * 4);
    for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        const size_t cornerCount = face.size();
        const size_t center = vertexCount + edgeCount + faceIndex;
        for (size_t corner = 0; corner < cornerCount; ++corner) {
            const size_t previous = face[(corner + cornerCount - 1) % cornerCount];
            const size_t current = face[corner];
            const size_t next = face[(corner + 1) % cornerCount];
            const size_t edgeIn = vertexCount + edgeIndexBetween(topology, previous, current);
            const size_t edgeOut = vertexCount + edgeIndexBetween(topology, current, next);
            outFaces->push_back({ current, edgeOut, center, edgeIn });
        }
    }
    return true;
}

bool fitSubdLimitSurface(std::vector<Vector3>* vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<Vector3>& referenceVertices,
    const std::vector<std::vector<size_t>>& referenceTriangles,
    const SubdLimitFitOptions& options,
    SubdLimitFitReport* report)
{
    SubdLimitFitReport scratch;
    SubdLimitFitReport& stats = nullptr != report ? *report : scratch;
    stats = SubdLimitFitReport();
    stats.iterations = 0;
    stats.damping = options.damping;
    stats.featureDegrees = options.featureDegrees;

    if (nullptr == vertices || faces.empty())
        return false;
    if (referenceVertices.empty() || referenceTriangles.empty())
        return false;
    if (options.iterations <= 0)
        return false;

    CageTopology topology;
    if (!buildCageTopology(*vertices, faces, &topology))
        return false;

    const PinSet pins = buildPinSet(*vertices, faces, topology, options.featureDegrees);
    const double diagonal = boundingDiagonal(*vertices);
    if (!(diagonal > 0.0))
        return false;

    stats.vertices = vertices->size();
    stats.boundaryEdges = pins.boundaryEdges;
    stats.creaseEdges = pins.creaseEdges;
    stats.nonManifoldEdges = pins.nonManifoldEdges;
    stats.diagonal = diagonal;
    std::size_t pinnedCount = 0;
    for (const uint8_t flag : pins.pinned) {
        if (flag)
            ++pinnedCount;
    }
    stats.pinnedVertices = pinnedCount;

    // Vertices the stencil has no opinion about (valence < 3) are left alone as
    // well, so the movable set is "unpinned and valence >= 3".
    std::vector<size_t> movable;
    movable.reserve(vertices->size());
    for (std::size_t vertexIndex = 0; vertexIndex < vertices->size(); ++vertexIndex) {
        if (pins.pinned[vertexIndex])
            continue;
        if (topology.vertexFaces[vertexIndex].size() < 3)
            continue;
        movable.push_back(vertexIndex);
    }
    if (movable.empty())
        return false;

    if (options.measureSubdivision)
        measureOneSubdivision(*vertices, faces, referenceVertices, referenceTriangles, &stats.beforeSubdivision);

    const std::vector<Vector3> original = *vertices;
    std::vector<uint8_t> moved(vertices->size(), 0);
    std::vector<Vector3> centroids(faces.size());
    std::vector<Vector3> limits(movable.size());
    std::vector<Vector3> targets;
    std::vector<double> distances;

    for (int iteration = 0; iteration < options.iterations; ++iteration) {
        for (std::size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex)
            centroids[faceIndex] = faceCentroid(*vertices, faces[faceIndex]);

        for (std::size_t slot = 0; slot < movable.size(); ++slot)
            limits[slot] = limitPositionWith(*vertices, centroids, topology, movable[slot]);

        // One BVH pass for the whole ring set: the projection is the expensive
        // half of an iteration, and doing it per vertex would rebuild nothing but
        // would still walk the tree once per vertex.
        if (!projectToSurface(limits, referenceVertices, referenceTriangles, &targets, &distances))
            break;

        const double reach = options.maximumProjectionFraction * diagonal;
        const double displacementCap = options.totalDisplacementFraction * diagonal;
        bool movedThisRound = false;
        for (std::size_t slot = 0; slot < movable.size(); ++slot) {
            const size_t vertexIndex = movable[slot];
            const double valence = static_cast<double>(topology.vertexFaces[vertexIndex].size());
            const double selfWeight = (valence - 1.0) / (valence + 5.0);
            if (!(selfWeight > 1e-6))
                continue;
            if (!std::isfinite(distances[slot]) || distances[slot] > reach) {
                ++stats.skippedProjections;
                continue;
            }
            // The step is the offset itself, times the damping.  Dividing by the
            // stencil's own coefficient w0 = (n-1)/(n+5) - the textbook inverse of a
            // Jacobi step - is wrong here and was measured wrong: it assumes the
            // neighbours stay put, but the correction this pass applies ("the
            // subdivision shrank me towards my neighbours") is smooth, so the whole
            // 1-ring moves with the vertex and a uniform translation of that ring
            // moves the limit position 1:1 (the stencil's weights sum to 1 and every
            // weight sits on a ring vertex).  With /w0 (a factor of ~3 on a valence-4
            // cage) every vertex overshoots, the displacement ceiling clamps it and
            // the iteration stalls: measured on the sphere fixture the 2%-of-diagonal
            // ceiling was reached by 145 of 337 vertices and the one-level rms
            // improved by 4.5%, against the ~25% the same rounds reach with a unit
            // response.
            const Vector3 ideal = (targets[slot] - limits[slot]) * options.damping;
            Vector3 proposed = (*vertices)[vertexIndex] + ideal;
            const Vector3 travelled = proposed - original[vertexIndex];
            const double travelledLength = travelled.length();
            if (travelledLength > displacementCap) {
                proposed = original[vertexIndex] + travelled * (displacementCap / travelledLength);
                ++stats.clampedVertices;
            }
            const Vector3 step = proposed - (*vertices)[vertexIndex];
            if (!(step.lengthSquared() > 0.0))
                continue;
            (*vertices)[vertexIndex] = proposed;
            moved[vertexIndex] = 1;
            movedThisRound = true;
        }
        stats.iterations = iteration + 1;
        if (!movedThisRound)
            break;
    }

    double displacementSum = 0.0;
    double displacementMax = 0.0;
    std::size_t movedCount = 0;
    for (std::size_t vertexIndex = 0; vertexIndex < vertices->size(); ++vertexIndex) {
        if (!moved[vertexIndex])
            continue;
        const double displacement = ((*vertices)[vertexIndex] - original[vertexIndex]).length();
        ++movedCount;
        displacementSum += displacement;
        displacementMax = std::max(displacementMax, displacement);
    }
    if (0 == movedCount) {
        // Nothing could be corrected: the projections were all out of reach or the
        // cage is entirely pinned.  The caller must see applied=false rather than a
        // fit that silently did nothing.
        if (options.measureSubdivision)
            stats.afterSubdivision = stats.beforeSubdivision;
        return false;
    }

    stats.movedVertices = movedCount;
    stats.maxDisplacement = displacementMax;
    stats.meanDisplacement = displacementSum / static_cast<double>(movedCount);
    if (options.measureSubdivision)
        measureOneSubdivision(*vertices, faces, referenceVertices, referenceTriangles, &stats.afterSubdivision);
    stats.applied = true;
    return true;
}

}
