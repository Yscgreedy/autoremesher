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

#include <algorithm>
#include <cmath>
#include <core/base/logging.h>
#include <core/extract/quadextractor_impl.h>
#include <core/extract/quadextractor_internal.h>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
namespace AutoRemesher {

namespace {

    // The source island's open border, indexed so a boundary loop of the output can
    // ask "do I lie on the input's opening" in constant time.  Only an edge used by
    // exactly one triangle is a boundary edge: two uses are interior, three or more
    // are non-manifold and not an opening the caller modelled.
    //
    // The grid cell is the average boundary edge length, so a query touches a handful
    // of cells whatever the model's unit is, and a segment is registered in every cell
    // its bounding box covers (a boundary edge is at most a few cells long).
    struct InputBoundarySegments {
        std::vector<std::pair<size_t, size_t>> segments;
        double cellSize = 0.0;

        struct Cell {
            long long x = 0;
            long long y = 0;
            long long z = 0;
            bool operator==(const Cell& other) const
            {
                return x == other.x && y == other.y && z == other.z;
            }
        };
        struct CellHash {
            size_t operator()(const Cell& cell) const
            {
                uint64_t hash = (uint64_t)(cell.x + 0x1f123bb5) * 0x9e3779b97f4a7c15ull;
                hash ^= (uint64_t)(cell.y + 0x165667b1) * 0xbf58476d1ce4e5b9ull;
                hash ^= (uint64_t)(cell.z + 0x27d4eb2f) * 0x94d049bb133111ebull;
                hash ^= hash >> 29;
                return (size_t)hash;
            }
        };
        std::unordered_map<Cell, std::vector<size_t>, CellHash> cells;

        Cell cellOf(const Vector3& point) const
        {
            return Cell { (long long)std::floor(point.x() / cellSize),
                (long long)std::floor(point.y() / cellSize),
                (long long)std::floor(point.z() / cellSize) };
        }

        static double distanceToSegment(const Vector3& point, const Vector3& first,
            const Vector3& second)
        {
            const Vector3 span = second - first;
            const double spanSquared = Vector3::dotProduct(span, span);
            if (!(spanSquared > 0.0))
                return (point - first).length();
            double ratio = Vector3::dotProduct(point - first, span) / spanSquared;
            ratio = std::clamp(ratio, 0.0, 1.0);
            return (point - (first + span * ratio)).length();
        }

        bool build(const std::vector<Vector3>& vertices,
            const std::vector<std::vector<size_t>>& triangles)
        {
            segments.clear();
            cells.clear();
            if (vertices.empty() || triangles.empty())
                return false;
            std::map<std::pair<size_t, size_t>, size_t> edgeUse;
            for (const auto& triangle : triangles) {
                for (size_t i = 0; i < triangle.size(); ++i) {
                    const size_t first = triangle[i];
                    const size_t second = triangle[(i + 1) % triangle.size()];
                    if (first == second || first >= vertices.size() || second >= vertices.size())
                        continue;
                    const auto edge = first < second ? std::make_pair(first, second)
                                                     : std::make_pair(second, first);
                    ++edgeUse[edge];
                }
            }
            for (const auto& [edgeKey, useCount] : edgeUse) {
                if (1 == useCount)
                    segments.push_back(edgeKey);
            }
            if (segments.empty())
                return false;
            double perimeter = 0.0;
            for (const auto& [firstIdx, secondIdx] : segments)
                perimeter += (vertices[firstIdx] - vertices[secondIdx]).length();
            cellSize = perimeter / (double)segments.size();
            if (!(cellSize > 0.0))
                cellSize = 1.0;
            for (size_t index = 0; index < segments.size(); ++index) {
                const Vector3& first = vertices[segments[index].first];
                const Vector3& second = vertices[segments[index].second];
                const Cell low = cellOf(Vector3(std::min(first.x(), second.x()),
                    std::min(first.y(), second.y()), std::min(first.z(), second.z())));
                const Cell high = cellOf(Vector3(std::max(first.x(), second.x()),
                    std::max(first.y(), second.y()), std::max(first.z(), second.z())));
                for (long long x = low.x; x <= high.x; ++x)
                    for (long long y = low.y; y <= high.y; ++y)
                        for (long long z = low.z; z <= high.z; ++z)
                            cells[Cell { x, y, z }].push_back(index);
            }
            return true;
        }

        bool anyWithin(const std::vector<Vector3>& vertices, const Vector3& point,
            double tolerance) const
        {
            if (segments.empty() || !(cellSize > 0.0))
                return false;
            const double reachExact = std::ceil(tolerance / cellSize);
            const int reach = reachExact <= 0.0 ? 0 : (reachExact >= 4.0 ? 4 : (int)reachExact);
            const Cell centre = cellOf(point);
            for (int dx = -reach; dx <= reach; ++dx)
                for (int dy = -reach; dy <= reach; ++dy)
                    for (int dz = -reach; dz <= reach; ++dz) {
                        const auto found = cells.find(Cell { centre.x + dx, centre.y + dy,
                            centre.z + dz });
                        if (cells.end() == found)
                            continue;
                        for (const size_t index : found->second) {
                            const auto& segment = segments[index];
                            if (distanceToSegment(point, vertices[segment.first],
                                    vertices[segment.second])
                                <= tolerance)
                                return true;
                        }
                    }
            return false;
        }

        // Distance from a point to the nearest input border edge.  Only an ordering
        // is asked of this, so the query is allowed to give up: the grid is walked
        // first and a point that found nothing inside it falls back to the full
        // segment list, which keeps the far half of the ranking exact instead of
        // lumping every distant loop into one tie.
        double nearestDistance(const std::vector<Vector3>& vertices, const Vector3& point) const
        {
            if (segments.empty() || !(cellSize > 0.0))
                return std::numeric_limits<double>::max();
            double best = std::numeric_limits<double>::max();
            const int reach = 4;
            const Cell centre = cellOf(point);
            for (int dx = -reach; dx <= reach; ++dx)
                for (int dy = -reach; dy <= reach; ++dy)
                    for (int dz = -reach; dz <= reach; ++dz) {
                        const auto found = cells.find(Cell { centre.x + dx, centre.y + dy,
                            centre.z + dz });
                        if (cells.end() == found)
                            continue;
                        for (const size_t index : found->second) {
                            const auto& segment = segments[index];
                            best = std::min(best, distanceToSegment(point, vertices[segment.first], vertices[segment.second]));
                        }
                    }
            if (std::numeric_limits<double>::max() == best) {
                for (const auto& segment : segments)
                    best = std::min(best, distanceToSegment(point, vertices[segment.first], vertices[segment.second]));
            }
            return best;
        }
    };

    // The island's own opening count, as *walks* rather than as connected
    // components: two openings can share one vertex (their rims touch), and a
    // component then reads as a single loop.  The walk that keeps a pinch apart
    // reads two, and two is what fixHoles() can actually keep, because each of them
    // gets its own ring once that vertex is split.  Inside a vertex the walk leaves
    // through the same fan of faces it arrived on - exactly the pairing
    // splitBoundaryBowties() realises geometrically - so this count and the split
    // cannot disagree about how many openings there are.
    size_t countBoundaryLoops(const std::vector<std::vector<size_t>>& faces)
    {
        std::map<std::pair<size_t, size_t>, size_t> edgeUse;
        for (const auto& face : faces) {
            if (face.size() < 3)
                continue;
            for (size_t i = 0; i < face.size(); ++i) {
                const size_t first = face[i];
                const size_t second = face[(i + 1) % face.size()];
                if (first == second)
                    continue;
                ++edgeUse[first < second ? std::make_pair(first, second)
                                         : std::make_pair(second, first)];
            }
        }
        // Open half-edges, directed as their owning face runs them.
        std::vector<std::pair<size_t, size_t>> boundary;
        std::vector<size_t> ownsFace;
        std::map<size_t, std::vector<size_t>> facesOfVertex;
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const auto& face = faces[faceIndex];
            if (face.size() < 3)
                continue;
            for (size_t i = 0; i < face.size(); ++i) {
                const size_t first = face[i];
                const size_t second = face[(i + 1) % face.size()];
                if (first == second)
                    continue;
                const auto edge = first < second ? std::make_pair(first, second)
                                                 : std::make_pair(second, first);
                const auto found = edgeUse.find(edge);
                if (edgeUse.end() == found || 1 != found->second)
                    continue;
                boundary.push_back({ first, second });
                ownsFace.push_back(faceIndex);
                facesOfVertex.try_emplace(first);
                facesOfVertex.try_emplace(second);
            }
        }
        if (boundary.empty())
            return 0;
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            for (const size_t vertex : faces[faceIndex]) {
                const auto found = facesOfVertex.find(vertex);
                if (facesOfVertex.end() != found)
                    found->second.push_back(faceIndex);
            }
        }
        // The fan of faces each open half-edge belongs to, per vertex: two faces are
        // on the same side of a vertex when the edge they share there is interior.
        std::map<std::pair<size_t, size_t>, size_t> fanOfFace;
        for (auto& [vertex, incident] : facesOfVertex) {
            std::sort(incident.begin(), incident.end());
            incident.erase(std::unique(incident.begin(), incident.end()), incident.end());
            std::vector<size_t> parent(incident.size());
            for (size_t i = 0; i < parent.size(); ++i)
                parent[i] = i;
            const auto findRoot = [&parent](size_t index) {
                while (parent[index] != index) {
                    parent[index] = parent[parent[index]];
                    index = parent[index];
                }
                return index;
            };
            std::map<size_t, std::vector<size_t>> byNeighbour;
            for (size_t local = 0; local < incident.size(); ++local) {
                const auto& face = faces[incident[local]];
                for (size_t i = 0; i < face.size(); ++i) {
                    if (face[i] != vertex)
                        continue;
                    byNeighbour[face[(i + face.size() - 1) % face.size()]].push_back(local);
                    byNeighbour[face[(i + 1) % face.size()]].push_back(local);
                }
            }
            for (const auto& [neighbour, localFaces] : byNeighbour) {
                if (2 != localFaces.size())
                    continue;
                const auto edge = vertex < neighbour ? std::make_pair(vertex, neighbour)
                                                     : std::make_pair(neighbour, vertex);
                const auto found = edgeUse.find(edge);
                if (edgeUse.end() == found || 2 != found->second)
                    continue;
                const size_t firstRoot = findRoot(localFaces[0]);
                const size_t secondRoot = findRoot(localFaces[1]);
                if (firstRoot != secondRoot)
                    parent[secondRoot] = firstRoot;
            }
            for (size_t local = 0; local < incident.size(); ++local)
                fanOfFace[{ vertex, incident[local] }] = findRoot(local);
        }
        // The two open edge-ends that belong to one fan of one vertex are the pair
        // the walk continues through.  It is deliberately direction-free: an input
        // whose faces do not all wind the same way still has the same openings, and
        // a directed walk on such a border either stalls or double-counts them.
        std::map<std::pair<size_t, size_t>, std::vector<size_t>> edgesAtFan;
        for (size_t index = 0; index < boundary.size(); ++index) {
            const auto firstFan = fanOfFace.find({ boundary[index].first, ownsFace[index] });
            if (fanOfFace.end() != firstFan)
                edgesAtFan[std::make_pair(boundary[index].first, firstFan->second)].push_back(index);
            const auto secondFan = fanOfFace.find({ boundary[index].second, ownsFace[index] });
            if (fanOfFace.end() != secondFan)
                edgesAtFan[std::make_pair(boundary[index].second, secondFan->second)].push_back(index);
        }
        std::map<std::pair<size_t, size_t>, std::pair<size_t, size_t>> partner;
        for (const auto& [fanKey, edges] : edgesAtFan) {
            if (2 != edges.size())
                continue;
            const size_t vertex = fanKey.first;
            const size_t firstOther = boundary[edges[0]].first == vertex
                ? boundary[edges[0]].second
                : boundary[edges[0]].first;
            const size_t secondOther = boundary[edges[1]].first == vertex
                ? boundary[edges[1]].second
                : boundary[edges[1]].first;
            partner[std::make_pair(edges[0], vertex)] = std::make_pair(edges[1], secondOther);
            partner[std::make_pair(edges[1], vertex)] = std::make_pair(edges[0], firstOther);
        }
        std::set<std::pair<size_t, size_t>> visited;
        size_t walks = 0;
        for (size_t index = 0; index < boundary.size(); ++index) {
            for (size_t side = 0; side < 2; ++side) {
                const size_t startVertex = 0 == side ? boundary[index].first : boundary[index].second;
                const auto start = std::make_pair(index, startVertex);
                if (visited.contains(start))
                    continue;
                std::pair<size_t, size_t> current = start;
                size_t steps = 0;
                bool closed = false;
                for (;;) {
                    visited.insert(current);
                    ++steps;
                    const auto next = partner.find(current);
                    if (partner.end() == next)
                        break;
                    current = next->second;
                    if (current == start) {
                        closed = true;
                        break;
                    }
                    if (visited.contains(current))
                        break;
                }
                // Three open edges is the shortest closed ring; anything shorter is a
                // spur or a pair walked twice, not an opening.
                if (closed && steps >= 3)
                    ++walks;
            }
        }
        // A ring is walkable in both directions, and this walk does not distinguish
        // them, so every opening is counted once per direction.
        return walks / 2;
    }

    // searchBoundaries abandons a walk the moment a boundary vertex offers anything
    // other than exactly one way out, so this - not the loop count - is the
    // condition that says the walk is losing loops.  A residual crack can make
    // loops.size() look large enough while a pinch still collapses two openings into
    // none, which is why the split is decided here and not by comparing counts.
    bool boundaryWalkBreaks(const std::set<std::pair<size_t, size_t>>& halfEdges)
    {
        std::map<size_t, size_t> outgoing;
        for (const auto& [from, to] : halfEdges) {
            if (halfEdges.contains({ to, from }))
                continue;
            ++outgoing[from];
        }
        for (const auto& [vertex, count] : outgoing) {
            if (1 != count)
                return true;
        }
        return false;
    }

}

bool QuadExtractor::Impl::testPointInTriangle(const std::vector<Vector3>& points,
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

void QuadExtractor::Impl::rebuildHalfEdges()
{
    graph.halfEdges.clear();
    for (const auto& it : output.polygons) {
        for (size_t i = 0; i < it.size(); ++i) {
            size_t j = (i + 1) % it.size();
            graph.halfEdges.insert({ it[i], it[j] });
        }
    }
}

size_t QuadExtractor::Impl::splitBoundaryBowties()
{
    if (output.vertices.empty() || output.polygons.empty())
        return 0;
    // A boundary vertex carrying more than two open edges is where two loops meet:
    // the boundary walk has two ways out of it and takes neither, so both loops
    // vanish from the pass that would have kept them.  The count is made on the
    // polygons rather than on graph.halfEdges because the half-edge set holds
    // directed pairs and cannot say how many open edges touch a vertex.
    std::map<std::pair<size_t, size_t>, size_t> edgeUse;
    for (const auto& face : output.polygons) {
        const size_t count = face.size();
        for (size_t i = 0; i < count; ++i) {
            const size_t first = face[i];
            const size_t second = face[(i + 1) % count];
            if (first == second || first >= output.vertices.size() || second >= output.vertices.size())
                continue;
            ++edgeUse[first < second ? std::make_pair(first, second)
                                     : std::make_pair(second, first)];
        }
    }
    std::vector<size_t> boundaryDegree(output.vertices.size(), 0);
    for (const auto& [edge, useCount] : edgeUse) {
        if (1 != useCount)
            continue;
        ++boundaryDegree[edge.first];
        ++boundaryDegree[edge.second];
    }
    // A vertex strands the walk in two different ways: more than two open edges meet
    // there (two rims touching at a point), or two open edges both leave it (the two
    // rims run the same way round, so the walk has two ways out and no way in).
    // Both are one vertex with two sides and both are repaired by the same split, so
    // the selection has to look at the directed degree as well as the undirected one.
    std::vector<size_t> outwardDegree(output.vertices.size(), 0);
    for (const auto& face : output.polygons) {
        const size_t count = face.size();
        for (size_t i = 0; i < count; ++i) {
            const size_t first = face[i];
            const size_t second = face[(i + 1) % count];
            if (first == second || first >= output.vertices.size() || second >= output.vertices.size())
                continue;
            const auto edge = first < second ? std::make_pair(first, second)
                                             : std::make_pair(second, first);
            const auto found = edgeUse.find(edge);
            if (edgeUse.end() == found || 1 != found->second)
                continue;
            ++outwardDegree[first];
        }
    }
    std::vector<char> isBowtie(output.vertices.size(), 0);
    std::vector<size_t> bowties;
    for (size_t vertex = 0; vertex < boundaryDegree.size(); ++vertex) {
        if (boundaryDegree[vertex] > 2 || outwardDegree[vertex] > 1) {
            isBowtie[vertex] = 1;
            bowties.push_back(vertex);
        }
    }
    if (bowties.empty())
        return 0;

    std::unordered_map<size_t, std::vector<size_t>> facesOfVertex;
    for (size_t faceIndex = 0; faceIndex < output.polygons.size(); ++faceIndex) {
        std::vector<size_t> touched;
        for (const size_t vertex : output.polygons[faceIndex]) {
            if (vertex < isBowtie.size() && isBowtie[vertex])
                touched.push_back(vertex);
        }
        std::sort(touched.begin(), touched.end());
        touched.erase(std::unique(touched.begin(), touched.end()), touched.end());
        for (const size_t vertex : touched)
            facesOfVertex[vertex].push_back(faceIndex);
    }

    size_t splits = 0;
    for (const size_t vertex : bowties) {
        const auto found = facesOfVertex.find(vertex);
        if (facesOfVertex.end() == found)
            continue;
        // A face that lists the vertex twice cannot be handed to one side of the
        // split without degenerating, so it stays on the original.
        std::vector<size_t> usable;
        for (const size_t faceIndex : found->second) {
            const auto& face = output.polygons[faceIndex];
            if (std::count(face.begin(), face.end(), vertex) > 1)
                continue;
            usable.push_back(faceIndex);
        }
        if (usable.size() < 2)
            continue;
        // Faces that share an edge ending at this vertex are on the same side of
        // it; the neighbours seen once are the open edges, which are exactly the
        // seams between the sides.
        std::vector<size_t> parent(usable.size());
        for (size_t i = 0; i < parent.size(); ++i)
            parent[i] = i;
        const auto findRoot = [&parent](size_t index) {
            while (parent[index] != index) {
                parent[index] = parent[parent[index]];
                index = parent[index];
            }
            return index;
        };
        std::map<size_t, std::vector<size_t>> facesByNeighbour;
        for (size_t localIndex = 0; localIndex < usable.size(); ++localIndex) {
            const auto& face = output.polygons[usable[localIndex]];
            const size_t count = face.size();
            for (size_t i = 0; i < count; ++i) {
                if (face[i] != vertex)
                    continue;
                facesByNeighbour[face[(i + count - 1) % count]].push_back(localIndex);
                facesByNeighbour[face[(i + 1) % count]].push_back(localIndex);
            }
        }
        for (const auto& [neighbour, localFaces] : facesByNeighbour) {
            if (2 != localFaces.size())
                continue;
            const size_t firstRoot = findRoot(localFaces[0]);
            const size_t secondRoot = findRoot(localFaces[1]);
            if (firstRoot != secondRoot)
                parent[secondRoot] = firstRoot;
        }
        std::map<size_t, std::vector<size_t>> fans;
        for (size_t localIndex = 0; localIndex < usable.size(); ++localIndex)
            fans[findRoot(localIndex)].push_back(localIndex);
        if (fans.size() < 2)
            continue;
        // The first fan keeps the vertex; every other one gets its own copy at the
        // same position and uv, so the two loops stop sharing a walk.
        bool firstFan = true;
        for (const auto& [root, members] : fans) {
            if (firstFan) {
                firstFan = false;
                continue;
            }
            const Vector3 position = output.vertices[vertex];
            const Vector2 uv = remeshedVertexUv(vertex);
            const size_t copy = appendRemeshedVertex(position, uv);
            for (const size_t localIndex : members) {
                for (auto& index : output.polygons[usable[localIndex]]) {
                    if (index == vertex)
                        index = copy;
                }
            }
            ++splits;
        }
    }
    if (splits > 0)
        Log::write(Log::Debug, "Split " + std::to_string(splits) + " open boundary bowtie(s)");
    return splits;
}

void QuadExtractor::Impl::fixHoles()
{
    // searchBoundaries walks the half edges in sorted order so that loop
    // discovery stays deterministic, so it gets its own ordered copy.
    std::set<std::pair<size_t, size_t>> orderedHalfEdges(graph.halfEdges.begin(), graph.halfEdges.end());
    std::vector<std::vector<size_t>> loops;
    size_t gradedFaces = 0;
    ctrl.stats.holesIgnored = 0; // this pass sees the holes still open
    ctrl.stats.openBoundaryLoopsSkipped = 0;
    searchBoundaries(orderedHalfEdges, &loops);
    // On an open input the model's border is not a defect: a boundary loop of the
    // output that follows it is the shape arriving intact, and capping it puts a lid
    // over the opening the caller modelled (a scanned cloth, a half body, an open
    // cylinder).  Which loops those are is decided by counting the island's own
    // openings, not by a distance threshold: the border the caller drew is a
    // semantic fact, while the distance a coarse quad ring keeps from it is a
    // resolution artifact that flips either way with the target count.
    InputBoundarySegments inputBoundary;
    const bool protectInputBoundary = !ctrl.options.sealClosedInputHoles
        && inputBoundary.build(*input.vertices, *input.triangles);
    // Two policies for "which boundary loops are the caller's openings":
    //  - default: per-loop proximity, half the loop has to lie within 3/4 of an
    //    output edge of the input border;
    //  - --keep-open-boundaries: by count.  The island's own opening count is the
    //    number kept and the ranking only decides which ones, so a coarse ring that
    //    drifted a couple of edges away from the border is still the opening it is.
    const bool keepOpenByCount = protectInputBoundary && ctrl.options.keepOpenBoundaries;
    const double boundaryTolerance = std::max(1e-12, remeshedMeanEdgeLength() * 0.75);
    if (keepOpenByCount) {
        // Only worth splitting when the walk is provably losing loops: the question
        // is asked of the walk itself, not of how its count compares to the opening
        // count, because a residual crack inflates that count while a pinch is still
        // collapsing two openings into a single walk.
        if (boundaryWalkBreaks(orderedHalfEdges) && splitBoundaryBowties() > 0) {
            Log::write(Log::Debug, "Split open boundary bowtie(s), re-searching loops");
            rebuildHalfEdges();
            orderedHalfEdges = std::set<std::pair<size_t, size_t>>(graph.halfEdges.begin(),
                graph.halfEdges.end());
            loops.clear();
            searchBoundaries(orderedHalfEdges, &loops);
        }
    }
    // The loops to keep open when the count policy is on: the nearest ones to that
    // border, up to the island's own opening count.  Distance is the only handle the
    // pass has on "is this ring an opening or a crack", and it is not a proof: a
    // crack that happens to sit closer to the border than a genuinely drifting
    // opening will be kept while the opening is sealed.  That residual ambiguity is
    // why this policy is opt-in and why the pairing is reported through the hole
    // stats rather than silently trusted.
    std::vector<char> keepOpen(loops.size(), 0);
    if (keepOpenByCount && !loops.empty()) {
        const size_t openingCount = countBoundaryLoops(*input.triangles);
        std::vector<std::pair<double, size_t>> byDistance;
        byDistance.reserve(loops.size());
        for (size_t index = 0; index < loops.size(); ++index) {
            double total = 0.0;
            size_t counted = 0;
            for (const size_t vertex : loops[index]) {
                if (vertex >= output.vertices.size())
                    continue;
                total += inputBoundary.nearestDistance(*input.vertices, output.vertices[vertex]);
                ++counted;
            }
            byDistance.push_back({ counted > 0 ? total / (double)counted : std::numeric_limits<double>::max(), index });
        }
        std::stable_sort(byDistance.begin(), byDistance.end(),
            [](const std::pair<double, size_t>& first, const std::pair<double, size_t>& second) {
                return first.first < second.first;
            });
        const size_t keep = std::min(openingCount, byDistance.size());
        for (size_t index = 0; index < keep; ++index)
            keepOpen[byDistance[index].second] = 1;
    }

    // The thresholds count target edges, not output edges: a hole is "long" when
    // its perimeter is, so a mesh whose edges came out shorter than planned has to
    // allow proportionally more of them before the same hole counts as long.  With
    // no target stated the scale is exactly 1.0 and these keep the 8/65 defaults.
    const double edgeScale = holeEdgeScale();
    const double smallEdges = ctrl.holeSmallEdges * edgeScale;
    const double largeEdges = ctrl.holeLargeEdges * edgeScale;
    for (size_t loopIndex = 0; loopIndex < loops.size(); ++loopIndex) {
        auto& loop = loops[loopIndex];
        // --keep-open-boundaries decides which loops are kept by count, but it
        // must not take away the default proximity protection: a loop that lies
        // on the input border stays open under both policies.  Sealing such a
        // loop with a graded cap is what made horse's sj_neg and self-intersections
        // regress while the flag was on.
        if (keepOpenByCount && keepOpen[loopIndex]) {
            Log::write(Log::Debug, "Leaving input boundary loop open at length:" + std::to_string(loop.size()));
            ++ctrl.stats.holesIgnored;
            ++ctrl.stats.openBoundaryLoopsSkipped;
            continue;
        }
        if (protectInputBoundary && loop.size() >= 3) {
            size_t nearBoundary = 0;
            for (const size_t vertex : loop) {
                if (vertex >= output.vertices.size())
                    continue;
                if (inputBoundary.anyWithin(*input.vertices, output.vertices[vertex],
                        boundaryTolerance))
                    ++nearBoundary;
            }
            // Half the loop has to be on the border: a crack that merely touches the
            // opening at one corner is still a crack, and filling it does not change
            // the silhouette the caller asked for.
            if (nearBoundary * 2 >= loop.size()) {
                Log::write(Log::Debug, "Leaving input boundary loop open at length:" + std::to_string(loop.size()));
                ++ctrl.stats.holesIgnored;
                ++ctrl.stats.openBoundaryLoopsSkipped;
                continue;
            }
        }
        // A closed input cannot have a legitimate hole.  Every loop here is then
        // what the cover left uncovered, and leaving the long ones open hands the
        // caller boundary edges and extra shells.  Sealing them costs about half
        // their perimeter in faces, which also moves the quad count towards the
        // budget instead of away from it.
        if (ctrl.options.sealClosedInputHoles && (double)loop.size() > smallEdges) {
            Log::write(Log::Debug, "Sealing hole of closed input at length:" + std::to_string(loop.size()));
            const size_t added = fillHoleGraded(loop, largeEdges, true);
            gradedFaces += added;
            recordFilledHole(added);
            ++ctrl.stats.holesSealedClosedInput;
            continue;
        }
        if (ctrl.options.gradedHoleFilling && (double)loop.size() > smallEdges
            && ((double)loop.size() <= largeEdges || ctrl.options.projectedHoleCaps)) {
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
            ++ctrl.stats.holesIgnored;
            continue;
        }
        Log::write(Log::Debug, "Fixing hole at length:" + std::to_string(loop.size()));
        if (loop.size() <= 4) {
            std::vector<size_t> loopKey(loop.begin(), loop.end());
            std::sort(loopKey.begin(), loopKey.end());
            bool duplicateExistingFace = false;
            for (const auto& existing : output.polygons) {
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
                ++ctrl.stats.holesIgnored;
                continue;
            }
        }
        // fixHoleWithQuads() consumes the loop it is given, so the fallback below
        // needs its own copy to offer the cap a loop it has not been trimmed down.
        const std::vector<size_t> loopBeforeGreedy(loop);
        const size_t facesBeforeHole = output.polygons.size();
        fixHoleWithQuads(loop, true);
        if (loop.size() >= 4)
            fixHoleWithQuads(loop, false);
        const size_t greedyAdded = output.polygons.size() - facesBeforeHole;
        if (0 == greedyAdded && ctrl.options.sealClosedInputHoles && loopBeforeGreedy.size() > 2) {
            // The greedy cap gives up when its best corner scores non-positive or
            // when the quad it wants would land on an existing face, and it says so
            // by adding nothing.  On a closed input that hole is still an artifact,
            // so it gets the same cap the long ones get; without this the loop stays
            // open and the report counts it as neither filled nor ignored.
            const size_t added = fillHoleGraded(loopBeforeGreedy, largeEdges, true);
            gradedFaces += added;
            recordFilledHole(added);
            ++ctrl.stats.holesSealedClosedInput;
            continue;
        }
        recordFilledHole(greedyAdded);
    }
    if (ctrl.options.gradedHoleFilling && gradedFaces > 0) {
        Log::write(Log::Debug, "Graded hole filling added " + std::to_string(gradedFaces) + " face(s)");
        rebuildHalfEdges();
    }
}

size_t QuadExtractor::Impl::fillHoleGraded(const std::vector<size_t>& hole, double largeHoleEdges,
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
        center += output.vertices[vertex];
        centerUv = centerUv + remeshedVertexUv(vertex);
    }
    center = center / (double)count;
    centerUv = centerUv * (1.0 / (double)count);

    double perimeter = 0.0;
    for (size_t i = 0; i < count; ++i)
        perimeter += (output.vertices[polygon[i]] - output.vertices[polygon[(i + 1) % count]]).length();
    const double averageEdge = perimeter / (double)count;

    const bool useProjectedRing = (ctrl.options.projectedHoleCaps || allowProjectedRing)
        && (double)count > largeHoleEdges;
    const size_t firstNewVertex = output.vertices.size();
    if (useProjectedRing) {
        // Snap the apex and the mid ring onto the source surface: the input is
        // complete where the output has the hole, so the nearest point is the
        // surface the cap is supposed to recreate.
        Vector3 projectedCenter;
        if (projectPointToSource(center, averageEdge * 2.0, &projectedCenter))
            center = projectedCenter;
        // The cap centre is the average of the ring, so its uv is too.
        const size_t centerIndex = appendRemeshedVertex(center, centerUv);
        std::vector<size_t> ring(count);
        for (size_t i = 0; i < count; ++i) {
            Vector3 midpoint = (output.vertices[polygon[i]] + center) * 0.5;
            Vector3 projectedMidpoint;
            if (projectPointToSource(midpoint, averageEdge * 2.0, &projectedMidpoint))
                midpoint = projectedMidpoint;
            ring[i] = appendRemeshedVertex(midpoint,
                (remeshedVertexUv(polygon[i]) + centerUv) * 0.5);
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
        const size_t centerIndex = appendRemeshedVertex(center, centerUv);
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
        truncateRemeshedVertices(firstNewVertex);
        return 0;
    }
    for (auto& face : newFaces)
        output.polygons.push_back(std::move(face));
    return newFaces.size();
}

void QuadExtractor::Impl::fixHoleWithQuads(std::vector<size_t>& hole, bool checkScore)
{
    auto recordHalfEdgesOfLastPolygon = [&]() {
        const auto& it = output.polygons[output.polygons.size() - 1];
        for (size_t i = 0; i < it.size(); ++i) {
            size_t j = (i + 1) % it.size();
            graph.halfEdges.insert({ it[i], it[j] });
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
            if (!graph.halfEdges.contains(e0)
                && !graph.halfEdges.contains(e1)
                && !graph.halfEdges.contains(e2)) {
                output.polygons.push_back({ (size_t)hole[2], (size_t)hole[1], (size_t)hole[0] });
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
            if (!graph.halfEdges.contains(e0)
                && !graph.halfEdges.contains(e1)
                && !graph.halfEdges.contains(e2)
                && !graph.halfEdges.contains(e3)) {
                output.polygons.push_back({ (size_t)hole[3], (size_t)hole[2], (size_t)hole[1], (size_t)hole[0] });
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
            auto left = (output.vertices[hole[h]] - output.vertices[hole[i]]).normalized();
            auto right = (output.vertices[hole[k]] - output.vertices[hole[j]]).normalized();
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
            if (graph.halfEdges.contains({ candidate[0], candidate[1] }) || graph.halfEdges.contains({ candidate[1], candidate[2] }) || graph.halfEdges.contains({ candidate[2], candidate[3] }) || graph.halfEdges.contains({ candidate[3], candidate[0] })) {
                Log::write(Log::Debug, "fixHoleWithQuads ignore score:" + std::to_string(score.second) + " because conflicts with existed quads");
                continue;
            }
            std::vector<size_t> remainPoints;
            for (int w = 0; w < hole.size(); ++w) {
                if (w == i || w == j || w == h || w == k)
                    continue;
                remainPoints.push_back(hole[w]);
            }
            if (testPointInTriangle(output.vertices, { candidate[0], candidate[1], candidate[2] }, remainPoints) || testPointInTriangle(output.vertices, { candidate[2], candidate[3], candidate[0] }, remainPoints)) {
                Log::write(Log::Debug, "fixHoleWithQuads ignore score:" + std::to_string(score.second) + " because other point in the same loop fall into quad plane");
                continue;
            }
            output.polygons.push_back(candidate);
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

void QuadExtractor::Impl::searchBoundaries(const std::set<std::pair<size_t, size_t>>& halfEdges,
    std::vector<std::vector<size_t>>* loops)
{
    Log::write(Log::Debug, "Searching boundaries...");

    std::unordered_map<size_t, std::unordered_set<size_t>> nextMap;
    for (const auto& [fromVert, toVert] : halfEdges) {
        if (halfEdges.contains({ toVert, fromVert }))
            continue;
        nextMap[fromVert].insert(toVert);
    }

    // A vertex with more than one outgoing boundary edge is a pinch: two loops
    // touching at one point, which is what the cleanup passes leave when a
    // duplicated cross point makes a vertex carry four open edges.  Such a loop is
    // skipped rather than capped - capping it adds faces onto edges that already
    // had two, trading open edges for non-manifold ones.  The residual is reported
    // instead of hidden: the file keeps its open edges and the report says how
    // many.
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
