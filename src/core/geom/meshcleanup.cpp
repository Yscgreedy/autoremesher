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

// #190 Stage 1 item 2: boundary crack stitching and non-manifold edge repair.
//
// Both passes are written around one requirement: what they report is what they
// did.  The numbers in PreprocessCleanupStats are the ones the CLI prints, and a
// gate reads them back, so every count here is incremented at the point the
// change happens rather than derived afterwards from a size difference that a
// later pass could hide.

#include <core/geom/meshcleanup.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <oneapi/tbb/parallel_sort.h>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace AutoRemesher::meshcleanup {

namespace {

    // Every undirected edge of the mesh, as a sorted array.  Sorting once and
    // walking the runs answers the three questions both passes ask: how many
    // faces own an edge, which face walks it forward, and whether an endpoint is
    // on the boundary.  An unordered_map keyed on the endpoint pair would answer
    // the same questions with one heap node per edge, and on a 400k triangle
    // input that is the table that decides whether the pass fits in memory.
    struct EdgeUse {
        size_t low = 0;
        size_t high = 0;
        size_t face = 0;
        // True when the face walks low -> high.
        bool forward = true;
    };

    // `skipFaces` lets a caller leave faces it has already dropped out of the
    // table entirely.  A face that is on its way out still occupies an index in
    // `triangles` until the caller compacts, and counting it again would both
    // scan it on every sweep and, worse, report an edge as still pinched after
    // the repair that dropped it.
    std::vector<EdgeUse> buildEdgeUses(const std::vector<std::vector<size_t>>& triangles,
        const std::vector<char>* skipFaces = nullptr)
    {
        std::vector<EdgeUse> uses;
        size_t cornerCount = 0;
        for (const auto& triangle : triangles)
            cornerCount += triangle.size();
        uses.reserve(cornerCount);
        for (size_t face = 0; face < triangles.size(); ++face) {
            if (nullptr != skipFaces && face < skipFaces->size() && (*skipFaces)[face])
                continue;
            const std::vector<size_t>& triangle = triangles[face];
            for (size_t corner = 0; corner < triangle.size(); ++corner) {
                const size_t from = triangle[corner];
                const size_t to = triangle[(corner + 1) % triangle.size()];
                if (from == to)
                    continue;
                EdgeUse use;
                use.low = from < to ? from : to;
                use.high = from < to ? to : from;
                use.face = face;
                use.forward = from < to;
                uses.push_back(use);
            }
        }
        // tbb::parallel_sort is allowed here only because (low, high, face, kind)
        // is a total order on the entries themselves: two uses of the same edge by
        // the same face cannot exist in a well formed triangle, and the tie break
        // below is spelled out so a future caller cannot make one.
        tbb::parallel_sort(uses.begin(), uses.end(), [](const EdgeUse& first, const EdgeUse& second) {
            if (first.low != second.low)
                return first.low < second.low;
            if (first.high != second.high)
                return first.high < second.high;
            if (first.face != second.face)
                return first.face < second.face;
            return first.forward && !second.forward;
        });
        return uses;
    }

    // A lattice cell.  floor() rather than a truncating cast so a negative
    // coordinate rounds like its positive mirror; a truncating cast would make a
    // double width cell at the origin and weld on one side of it only.
    int64_t cellOf(double value, double cellSize)
    {
        const double scaled = value / cellSize;
        if (!std::isfinite(scaled))
            return 0;
        constexpr double limit = 4.0e18;
        if (scaled > limit)
            return static_cast<int64_t>(limit);
        if (scaled < -limit)
            return static_cast<int64_t>(-limit);
        return static_cast<int64_t>(std::floor(scaled));
    }

    struct CellKey {
        int64_t x = 0;
        int64_t y = 0;
        int64_t z = 0;

        bool operator==(const CellKey& other) const
        {
            return x == other.x && y == other.y && z == other.z;
        }
    };

    struct CellKeyHash {
        size_t operator()(const CellKey& key) const
        {
            uint64_t hash = 1469598103934665603ull;
            for (const int64_t value : { key.x, key.y, key.z }) {
                hash ^= static_cast<uint64_t>(value) + 0x9e3779b97f4a7c15ull;
                hash *= 1099511628211ull;
                hash ^= hash >> 29;
            }
            return static_cast<size_t>(hash);
        }
    };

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

    // (A * 2) for a triangle, guarded on the corner count so a stray face shape
    // cannot read past its own list.
    double doubledArea(const std::vector<Vector3>& vertices, const std::vector<size_t>& triangle)
    {
        if (triangle.size() < 3)
            return 0.0;
        for (size_t corner = 0; corner < 3; ++corner) {
            if (triangle[corner] >= vertices.size())
                return 0.0;
        }
        const Vector3 edge1 = vertices[triangle[1]] - vertices[triangle[0]];
        const Vector3 edge2 = vertices[triangle[2]] - vertices[triangle[0]];
        return Vector3::crossProduct(edge1, edge2).length();
    }

    // Drop the flagged faces and the source indices that travelled with them.  One
    // pass, the same order, so the surviving source indices stay a subsequence of
    // the original list.
    void compactFaces(std::vector<std::vector<size_t>>* triangles,
        std::vector<size_t>* sourceFaces,
        const std::vector<char>& drop)
    {
        std::vector<std::vector<size_t>> keptTriangles;
        std::vector<size_t> keptSources;
        keptTriangles.reserve(triangles->size());
        if (nullptr != sourceFaces)
            keptSources.reserve(sourceFaces->size());
        for (size_t face = 0; face < triangles->size(); ++face) {
            if (drop[face])
                continue;
            keptTriangles.push_back(std::move((*triangles)[face]));
            if (nullptr != sourceFaces && face < sourceFaces->size())
                keptSources.push_back((*sourceFaces)[face]);
        }
        *triangles = std::move(keptTriangles);
        if (nullptr != sourceFaces)
            *sourceFaces = std::move(keptSources);
    }

} // namespace

void stitchBoundaryCracks(std::vector<Vector3>& vertices,
    std::vector<std::vector<size_t>>& triangles,
    std::vector<size_t>& sourceFaces,
    double toleranceFraction,
    PreprocessCleanupStats& stats,
    std::vector<size_t>* survivingSourceVertices)
{
    stats.stitchTolerance = 0.0;
    if (!(toleranceFraction > 0.0) || vertices.empty() || triangles.empty())
        return;
    const double diagonal = boundingDiagonal(vertices);
    if (!(diagonal > 0.0))
        return;
    // Stated as a fraction so the same model authored in millimetres and in metres
    // stitches to one topology; capped well below the box so a mistyped number
    // cannot collapse the model onto a point.
    const double tolerance = std::min(toleranceFraction * diagonal, 0.5 * diagonal);
    if (!(tolerance > 0.0))
        return;
    stats.stitchTolerance = tolerance;

    // Boundary vertices: an endpoint of an edge exactly one face walks.
    const std::vector<EdgeUse> uses = buildEdgeUses(triangles);
    std::vector<char> onBoundary(vertices.size(), 0);
    size_t boundaryVertices = 0;
    for (size_t index = 0; index < uses.size();) {
        size_t end = index + 1;
        while (end < uses.size() && uses[end].low == uses[index].low && uses[end].high == uses[index].high)
            ++end;
        if (end - index == 1) {
            for (const size_t endpoint : { uses[index].low, uses[index].high }) {
                if (!onBoundary[endpoint]) {
                    onBoundary[endpoint] = 1;
                    ++boundaryVertices;
                }
            }
        }
        index = end;
    }
    if (boundaryVertices < 2)
        return;

    // Visited in ascending index order and the first member of a cluster becomes
    // its representative, so the merge is a pure function of the input order and
    // the before/after counts reproduce exactly.
    std::unordered_map<CellKey, std::vector<uint32_t>, CellKeyHash> grid;
    grid.reserve(boundaryVertices);
    // Identity by default: a vertex the stitch never looks at -- every interior
    // vertex, and any boundary vertex that found no partner -- is its own
    // representative, which is what makes the compaction below a no-op for them.
    std::vector<size_t> representative(vertices.size());
    for (size_t vertex = 0; vertex < vertices.size(); ++vertex)
        representative[vertex] = vertex;
    const double squaredTolerance = tolerance * tolerance;
    for (size_t vertex = 0; vertex < vertices.size(); ++vertex) {
        if (!onBoundary[vertex])
            continue;
        const Vector3& position = vertices[vertex];
        const int64_t cx = cellOf(position.x(), tolerance);
        const int64_t cy = cellOf(position.y(), tolerance);
        const int64_t cz = cellOf(position.z(), tolerance);
        size_t target = std::numeric_limits<size_t>::max();
        for (int64_t dx = -1; dx <= 1 && target == std::numeric_limits<size_t>::max(); ++dx) {
            for (int64_t dy = -1; dy <= 1 && target == std::numeric_limits<size_t>::max(); ++dy) {
                for (int64_t dz = -1; dz <= 1 && target == std::numeric_limits<size_t>::max(); ++dz) {
                    const auto found = grid.find(CellKey { cx + dx, cy + dy, cz + dz });
                    if (found == grid.end())
                        continue;
                    for (const uint32_t candidate : found->second) {
                        if ((vertices[candidate] - position).lengthSquared() <= squaredTolerance) {
                            target = candidate;
                            break;
                        }
                    }
                }
            }
        }
        if (target == std::numeric_limits<size_t>::max()) {
            representative[vertex] = vertex;
            if (vertices.size() > 0xffffffffu)
                continue; // cannot index the grid; the vertex simply stays unwelded
            grid[CellKey { cx, cy, cz }].push_back(static_cast<uint32_t>(vertex));
            continue;
        }
        representative[vertex] = target;
        ++stats.stitchedVerticesWelded;
    }
    if (0 == stats.stitchedVerticesWelded) {
        if (nullptr != survivingSourceVertices) {
            survivingSourceVertices->resize(vertices.size());
            for (size_t index = 0; index < vertices.size(); ++index)
                (*survivingSourceVertices)[index] = index;
        }
        return;
    }

    // Faces follow their corners; a triangle that lost a corner to the merge has
    // no area left and is dropped here rather than handed on as a degenerate the
    // next pass would have to recognise.
    std::vector<char> drop(triangles.size(), 0);
    for (size_t face = 0; face < triangles.size(); ++face) {
        std::vector<size_t>& triangle = triangles[face];
        for (size_t corner = 0; corner < triangle.size(); ++corner) {
            const size_t vertex = triangle[corner];
            if (vertex < representative.size())
                triangle[corner] = representative[vertex];
        }
        if (triangle.size() != 3)
            continue;
        if (triangle[0] == triangle[1] || triangle[1] == triangle[2] || triangle[0] == triangle[2]) {
            drop[face] = 1;
            ++stats.stitchedFacesCollapsed;
        }
    }
    if (stats.stitchedFacesCollapsed > 0)
        compactFaces(&triangles, &sourceFaces, drop);

    // Compact the vertices to the survivors, keeping their order so an index that
    // survives keeps a lower index than every index it displaced.
    std::vector<size_t> remap(vertices.size(), std::numeric_limits<size_t>::max());
    std::vector<Vector3> compacted;
    compacted.reserve(vertices.size() - stats.stitchedVerticesWelded);
    std::vector<size_t> sources;
    if (nullptr != survivingSourceVertices)
        sources.reserve(compacted.capacity());
    for (size_t vertex = 0; vertex < vertices.size(); ++vertex) {
        if (representative[vertex] != vertex)
            continue;
        remap[vertex] = compacted.size();
        compacted.push_back(vertices[vertex]);
        if (nullptr != survivingSourceVertices)
            sources.push_back(vertex);
    }
    for (std::vector<size_t>& triangle : triangles) {
        for (size_t& corner : triangle) {
            if (corner < remap.size() && remap[corner] != std::numeric_limits<size_t>::max())
                corner = remap[corner];
        }
    }
    vertices = std::move(compacted);
    if (nullptr != survivingSourceVertices)
        *survivingSourceVertices = std::move(sources);
}

void repairNonManifoldEdges(const std::vector<Vector3>& vertices,
    std::vector<std::vector<size_t>>& triangles,
    std::vector<size_t>& sourceFaces,
    PreprocessCleanupStats& stats)
{
    if (triangles.empty())
        return;

    // Exact duplicates first.  A doubled patch reports every one of its edges as
    // non-manifold, and dropping the copy is the whole repair: pairing faces at
    // those edges would keep one of each pair and delete the same triangle anyway,
    // only with the rest of the surface disturbed.
    {
        // The first face of every vertex-set, keyed by its three sorted corners.
        // A polygon with more than three corners is left out of the duplicate test
        // rather than flattened into it, because two different quads with the same
        // corner set are not the same face.
        struct TripleKey {
            size_t a = 0;
            size_t b = 0;
            size_t c = 0;
        };
        std::vector<std::pair<TripleKey, size_t>> triples;
        triples.reserve(triangles.size());
        for (size_t face = 0; face < triangles.size(); ++face) {
            const std::vector<size_t>& triangle = triangles[face];
            if (triangle.size() != 3)
                continue;
            TripleKey key { triangle[0], triangle[1], triangle[2] };
            if (key.b < key.a)
                std::swap(key.a, key.b);
            if (key.c < key.b)
                std::swap(key.b, key.c);
            if (key.b < key.a)
                std::swap(key.a, key.b);
            triples.push_back({ key, face });
        }
        if (!triples.empty()) {
            std::sort(triples.begin(), triples.end(), [](const auto& first, const auto& second) {
                const TripleKey& left = first.first;
                const TripleKey& right = second.first;
                if (left.a != right.a)
                    return left.a < right.a;
                if (left.b != right.b)
                    return left.b < right.b;
                if (left.c != right.c)
                    return left.c < right.c;
                return first.second < second.second;
            });
            std::vector<char> drop(triangles.size(), 0);
            for (size_t index = 0; index < triples.size();) {
                size_t end = index + 1;
                while (end < triples.size() && triples[end].first.a == triples[index].first.a
                    && triples[end].first.b == triples[index].first.b
                    && triples[end].first.c == triples[index].first.c)
                    ++end;
                for (size_t duplicate = index + 1; duplicate < end; ++duplicate) {
                    drop[triples[duplicate].second] = 1;
                    ++stats.duplicateFacesRemoved;
                }
                index = end;
            }
            if (stats.duplicateFacesRemoved > 0)
                compactFaces(&triangles, &sourceFaces, drop);
        }
    }

    // Then the pinches.  Every >2-face edge is judged on the current face list, so
    // a face already dropped as a duplicate cannot be kept here by a stale table.
    //
    // The pass reaches a fixpoint: dropping the fins of one pinched edge can expose
    // a second edge of the same sheet as pinched too (its third face was a fin that
    // just went), and one sweep would leave that one counted.  Each sweep either
    // drops at least one face or the loop ends, so the bound is the face count.
    std::vector<char> drop(triangles.size(), 0);
    // Distinct pinched edges, across every sweep: the same edge can come back in
    // the next sweep with fewer faces, and counting it again would report more
    // repairs than the mesh had defects.
    std::unordered_set<uint64_t> repairedEdges;
    bool changed = true;
    while (changed) {
        changed = false;
        // Dropped faces are filtered out here rather than inside the sweep, so
        // `end - index` is the number of live faces on the edge and a group that
        // was already repaired does not come back as pinched on the next sweep.
        const std::vector<EdgeUse> uses = buildEdgeUses(triangles, &drop);
        for (size_t index = 0; index < uses.size();) {
            size_t end = index + 1;
            while (end < uses.size() && uses[end].low == uses[index].low && uses[end].high == uses[index].high)
                ++end;
            const size_t incident = end - index;
            if (incident <= 2) {
                index = end;
                continue;
            }
            // `index` is always the first use of a new edge group here, because
            // every branch below advances it to `end`.
            const uint64_t key = (static_cast<uint64_t>(uses[index].low) << 32)
                | static_cast<uint64_t>(uses[index].high);
            // The pair to keep is one forward and one reverse face with the largest
            // combined area: that is the pairing a consistently oriented surface
            // produces, and area is what separates the sheet from the fin.  Ties go
            // to the lexicographically smallest (forward, reverse) face index pair,
            // so two runs of the same file keep the same faces.
            size_t bestForward = std::numeric_limits<size_t>::max();
            size_t bestReverse = std::numeric_limits<size_t>::max();
            double bestArea = -1.0;
            for (size_t forward = index; forward < end; ++forward) {
                if (!uses[forward].forward || drop[uses[forward].face])
                    continue;
                const double forwardArea = doubledArea(vertices, triangles[uses[forward].face]);
                for (size_t reverse = index; reverse < end; ++reverse) {
                    if (uses[reverse].forward || uses[reverse].face == uses[forward].face || drop[uses[reverse].face])
                        continue;
                    const double combined = forwardArea + doubledArea(vertices, triangles[uses[reverse].face]);
                    if (combined > bestArea
                        || (combined == bestArea
                            && std::tie(uses[forward].face, uses[reverse].face) < std::tie(bestForward, bestReverse))) {
                        bestArea = combined;
                        bestForward = uses[forward].face;
                        bestReverse = uses[reverse].face;
                    }
                }
            }
            // No opposite pair at all means the sheets share a winding there; the
            // counter is what the caller measured, so the repair still resolves it
            // by keeping the two largest faces and letting the winding pass unify
            // them.
            if (bestForward == std::numeric_limits<size_t>::max() || bestReverse == std::numeric_limits<size_t>::max()) {
                size_t first = std::numeric_limits<size_t>::max();
                size_t second = std::numeric_limits<size_t>::max();
                double firstArea = -1.0;
                double secondArea = -1.0;
                for (size_t slot = index; slot < end; ++slot) {
                    const size_t face = uses[slot].face;
                    if (drop[face])
                        continue;
                    const double area = doubledArea(vertices, triangles[face]);
                    if (area > firstArea || (area == firstArea && face < first)) {
                        second = first;
                        secondArea = firstArea;
                        first = face;
                        firstArea = area;
                    } else if (area > secondArea || (area == secondArea && face < second)) {
                        second = face;
                        secondArea = area;
                    }
                }
                bestForward = first;
                bestReverse = second;
            }
            bool droppedAny = false;
            for (size_t slot = index; slot < end; ++slot) {
                const size_t face = uses[slot].face;
                if (face == bestForward || face == bestReverse || drop[face])
                    continue;
                drop[face] = 1;
                changed = true;
                droppedAny = true;
            }
            // Count the edge only when this repair actually removed a face from
            // it; an edge that stops being pinched some other way is not a repair
            // this pass can claim.
            if (droppedAny)
                repairedEdges.insert(key);
            index = end;
        }
    }

    size_t removed = 0;
    for (size_t face = 0; face < drop.size(); ++face) {
        if (drop[face])
            ++removed;
    }
    stats.nonManifoldEdgesRepaired += repairedEdges.size();
    stats.nonManifoldFacesRemoved += removed;
    if (removed > 0)
        compactFaces(&triangles, &sourceFaces, drop);
}

} // namespace AutoRemesher::meshcleanup
