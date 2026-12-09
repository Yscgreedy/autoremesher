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

// #190 Stage 1 item 3: find the narrow passages of an input mesh with a voxel
// closing, then plug them on the mesh itself.
//
// The two halves are kept apart on purpose.  The grid is only ever asked "which
// volume did the closing add", which is a question a boolean array answers
// exactly, with no surface to get right; the surface repair is then the old
// annulus excision, whose effect on the Euler characteristic is arithmetic rather
// than a hope.  Everything in this file is index ordered (cells in linear order,
// faces in input order, loops walked from their lowest vertex) so an input record
// and its numbers reproduce byte for byte.

#include <core/geom/meshtunnelplug.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numbers>
#include <oneapi/tbb/parallel_sort.h>
#include <unordered_set>
#include <utility>
#include <vector>

namespace AutoRemesher {

namespace {

    constexpr size_t kInvalidIndex = std::numeric_limits<size_t>::max();
    // Cells per triangle: a triangle whose edges are about one cell long touches
    // a two-cell cube at most, and the rasteriser walks that cube rather than the
    // whole grid.
    constexpr int64_t kRasterPad = 1;
    // A cell counts as crossed when its centre is this close to the triangle.
    // 0.87 is the distance from a cell centre to the farthest corner, so a
    // triangle passing anywhere through a cell always marks it: the band has no
    // holes, which is what keeps the flood fill from leaking through the wall.
    constexpr double kRasterReach = 0.87;

    struct Grid {
        Vector3 origin;
        double cell = 1.0;
        int64_t nx = 0;
        int64_t ny = 0;
        int64_t nz = 0;

        size_t cellCount() const { return static_cast<size_t>(nx) * static_cast<size_t>(ny) * static_cast<size_t>(nz); }
        size_t linear(int64_t x, int64_t y, int64_t z) const
        {
            return (static_cast<size_t>(x) * static_cast<size_t>(ny) + static_cast<size_t>(y)) * static_cast<size_t>(nz) + static_cast<size_t>(z);
        }
        void unlinear(size_t index, int64_t& x, int64_t& y, int64_t& z) const
        {
            z = static_cast<int64_t>(index % static_cast<size_t>(nz));
            index /= static_cast<size_t>(nz);
            y = static_cast<int64_t>(index % static_cast<size_t>(ny));
            x = static_cast<int64_t>(index / static_cast<size_t>(ny));
        }
        Vector3 centre(int64_t x, int64_t y, int64_t z) const
        {
            return Vector3(origin.x() + (static_cast<double>(x) + 0.5) * cell,
                origin.y() + (static_cast<double>(y) + 0.5) * cell,
                origin.z() + (static_cast<double>(z) + 0.5) * cell);
        }
    };

    // The median of every triangle edge, which is the length scale the whole pass
    // is expressed in.  A mean would follow the long thin slivers a marching cubes
    // mesh is full of; the median is the length of an ordinary edge.
    double medianEdgeLength(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles)
    {
        std::vector<double> lengths;
        lengths.reserve(triangles.size() * 3);
        for (const auto& triangle : triangles) {
            for (size_t corner = 0; corner < triangle.size(); ++corner) {
                const size_t from = triangle[corner];
                const size_t to = triangle[(corner + 1) % triangle.size()];
                if (from >= vertices.size() || to >= vertices.size())
                    continue;
                const double length = (vertices[to] - vertices[from]).length();
                if (std::isfinite(length) && length > 0.0)
                    lengths.push_back(length);
            }
        }
        if (lengths.empty())
            return 0.0;
        const size_t middle = lengths.size() / 2;
        std::nth_element(lengths.begin(), lengths.begin() + static_cast<ptrdiff_t>(middle), lengths.end());
        return lengths[middle];
    }

    // Squared distance from a point to a triangle, Ericson's region walk.
    double pointTriangleDistanceSquared(const Vector3& point, const Vector3& a, const Vector3& b, const Vector3& c)
    {
        const Vector3 ab = b - a;
        const Vector3 ac = c - a;
        const Vector3 ap = point - a;
        const double d1 = Vector3::dotProduct(ab, ap);
        const double d2 = Vector3::dotProduct(ac, ap);
        if (d1 <= 0.0 && d2 <= 0.0)
            return Vector3::dotProduct(ap, ap);
        const Vector3 bp = point - b;
        const double d3 = Vector3::dotProduct(ab, bp);
        const double d4 = Vector3::dotProduct(ac, bp);
        if (d3 >= 0.0 && d4 <= d3)
            return Vector3::dotProduct(bp, bp);
        const double vc = d1 * d4 - d3 * d2;
        if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) {
            const double v = d1 / (d1 - d3);
            const Vector3 projection = a + ab * v;
            const Vector3 delta = point - projection;
            return Vector3::dotProduct(delta, delta);
        }
        const Vector3 cp = point - c;
        const double d5 = Vector3::dotProduct(ab, cp);
        const double d6 = Vector3::dotProduct(ac, cp);
        if (d6 >= 0.0 && d5 <= d6)
            return Vector3::dotProduct(cp, cp);
        const double vb = d5 * d2 - d1 * d6;
        if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) {
            const double w = d2 / (d2 - d6);
            const Vector3 projection = a + ac * w;
            const Vector3 delta = point - projection;
            return Vector3::dotProduct(delta, delta);
        }
        const double va = d3 * d6 - d5 * d4;
        if (va <= 0.0 && (d4 - d3) >= 0.0 && (d5 - d6) >= 0.0) {
            const double w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
            const Vector3 projection = b + (c - b) * w;
            const Vector3 delta = point - projection;
            return Vector3::dotProduct(delta, delta);
        }
        const double denominator = va + vb + vc;
        if (std::fabs(denominator) < 1e-30) {
            const Vector3 delta = point - a;
            return Vector3::dotProduct(delta, delta);
        }
        const double v = vb / denominator;
        const double w = vc / denominator;
        const Vector3 projection = a + ab * v + ac * w;
        const Vector3 delta = point - projection;
        return Vector3::dotProduct(delta, delta);
    }

    // Mark every cell a triangle passes through.  The triangles are visited in
    // parallel and the marked linear indices are merged afterwards, so the band is
    // a set and the answer does not depend on which thread got there first.
    void rasteriseBand(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles,
        Grid& grid, std::vector<uint8_t>& band, size_t& bandCells)
    {
        const double reachSquared = kRasterReach * kRasterReach * grid.cell * grid.cell;
        std::vector<uint32_t> marks;
        marks.reserve(triangles.size() * 8);
        const auto cellOf = [&](double value, double origin) {
            return static_cast<int64_t>(std::floor((value - origin) / grid.cell));
        };
        for (const auto& triangle : triangles) {
            if (triangle.size() != 3)
                continue;
            const size_t i0 = triangle[0];
            const size_t i1 = triangle[1];
            const size_t i2 = triangle[2];
            if (i0 >= vertices.size() || i1 >= vertices.size() || i2 >= vertices.size())
                continue;
            const Vector3& a = vertices[i0];
            const Vector3& b = vertices[i1];
            const Vector3& c = vertices[i2];
            const size_t limit[3] = { static_cast<size_t>(grid.nx), static_cast<size_t>(grid.ny), static_cast<size_t>(grid.nz) };
            int64_t low[3] = { 0, 0, 0 };
            int64_t high[3] = { 0, 0, 0 };
            for (int axis = 0; axis < 3; ++axis) {
                const double minimum = std::min(a[axis], std::min(b[axis], c[axis]));
                const double maximum = std::max(a[axis], std::max(b[axis], c[axis]));
                low[axis] = std::max<int64_t>(0, cellOf(minimum, grid.origin[axis]) - kRasterPad);
                high[axis] = std::min<int64_t>(static_cast<int64_t>(limit[axis]) - 1,
                    cellOf(maximum, grid.origin[axis]) + kRasterPad);
            }
            for (int64_t x = low[0]; x <= high[0]; ++x) {
                for (int64_t y = low[1]; y <= high[1]; ++y) {
                    for (int64_t z = low[2]; z <= high[2]; ++z) {
                        const Vector3 centre = grid.centre(x, y, z);
                        if (pointTriangleDistanceSquared(centre, a, b, c) > reachSquared)
                            continue;
                        marks.push_back(static_cast<uint32_t>(grid.linear(x, y, z)));
                    }
                }
            }
        }
        for (const uint32_t mark : marks)
            band[mark] = 1;
        size_t count = 0;
        for (const uint8_t value : band)
            count += value != 0 ? 1 : 0;
        bandCells = count;
    }

    // Everything the grid border can reach through empty cells.  A depth first
    // walk with an explicit stack rather than a queue: the frontier of a wave
    // crawling over a surface is small, while a queue of every visited cell is a
    // second copy of the grid.
    void floodExterior(const Grid& grid, const std::vector<uint8_t>& band, std::vector<uint8_t>& reachable)
    {
        reachable.assign(band.size(), 0);
        std::vector<size_t> stack;
        stack.reserve(1 << 16);
        const auto seed = [&](int64_t x, int64_t y, int64_t z) {
            if (x < 0 || y < 0 || z < 0 || x >= grid.nx || y >= grid.ny || z >= grid.nz)
                return;
            const size_t index = grid.linear(x, y, z);
            if (band[index] || reachable[index])
                return;
            reachable[index] = 1;
            stack.push_back(index);
        };
        for (int64_t x = 0; x < grid.nx; ++x) {
            for (int64_t y = 0; y < grid.ny; ++y) {
                seed(x, y, 0);
                seed(x, y, grid.nz - 1);
            }
        }
        for (int64_t x = 0; x < grid.nx; ++x) {
            for (int64_t z = 0; z < grid.nz; ++z) {
                seed(x, 0, z);
                seed(x, grid.ny - 1, z);
            }
        }
        for (int64_t y = 0; y < grid.ny; ++y) {
            for (int64_t z = 0; z < grid.nz; ++z) {
                seed(0, y, z);
                seed(grid.nx - 1, y, z);
            }
        }
        while (!stack.empty()) {
            const size_t index = stack.back();
            stack.pop_back();
            int64_t x = 0;
            int64_t y = 0;
            int64_t z = 0;
            grid.unlinear(index, x, y, z);
            if (x > 0)
                seed(x - 1, y, z);
            if (x + 1 < grid.nx)
                seed(x + 1, y, z);
            if (y > 0)
                seed(x, y - 1, z);
            if (y + 1 < grid.ny)
                seed(x, y + 1, z);
            if (z > 0)
                seed(x, y, z - 1);
            if (z + 1 < grid.nz)
                seed(x, y, z + 1);
        }
    }

    // One morphological step on a 6-neighbourhood.  Dilating the solid and then
    // eroding it leaves every feature thicker than the radius alone and fills the
    // ones thinner than it, which is exactly the "close the narrow passage, keep
    // the shape" the pass wants.  Dilation clamps at the grid border (out-of-grid
    // is empty) and erosion treats out-of-grid as solid (matching border-clamped
    // dilation), so morphological closing stays extensive (solid <= closed) even
    // on a 1-cell-padded grid.
    void growSet(const Grid& grid, std::vector<uint8_t>& field, std::vector<uint8_t>& scratch)
    {
        scratch.assign(field.size(), 0);
        for (int64_t x = 0; x < grid.nx; ++x) {
            for (int64_t y = 0; y < grid.ny; ++y) {
                const size_t rowBase = grid.linear(x, y, 0);
                for (int64_t z = 0; z < grid.nz; ++z) {
                    const size_t index = rowBase + static_cast<size_t>(z);
                    uint8_t value = field[index];
                    if (!value) {
                        if (x > 0)
                            value = field[grid.linear(x - 1, y, z)] ? 1 : 0;
                        if (!value && x + 1 < grid.nx)
                            value = field[grid.linear(x + 1, y, z)] ? 1 : 0;
                        if (!value && y > 0)
                            value = field[grid.linear(x, y - 1, z)] ? 1 : 0;
                        if (!value && y + 1 < grid.ny)
                            value = field[grid.linear(x, y + 1, z)] ? 1 : 0;
                        if (!value && z > 0)
                            value = field[index - 1] ? 1 : 0;
                        if (!value && z + 1 < grid.nz)
                            value = field[index + 1] ? 1 : 0;
                    }
                    scratch[index] = value;
                }
            }
        }
        field.swap(scratch);
    }

    void erodeSet(const Grid& grid, std::vector<uint8_t>& field, std::vector<uint8_t>& scratch)
    {
        // Direct 6-neighbourhood erosion reusing scratch (no second grid-sized
        // allocation).  Out-of-grid neighbours count as solid so closing stays
        // extensive (solid <= closed) on a 1-cell-padded grid.
        scratch.assign(field.size(), 0);
        for (int64_t x = 0; x < grid.nx; ++x) {
            for (int64_t y = 0; y < grid.ny; ++y) {
                const size_t rowBase = grid.linear(x, y, 0);
                for (int64_t z = 0; z < grid.nz; ++z) {
                    const size_t index = rowBase + static_cast<size_t>(z);
                    if (!field[index])
                        continue;
                    if ((x == 0 || field[grid.linear(x - 1, y, z)])
                        && (x + 1 >= grid.nx || field[grid.linear(x + 1, y, z)])
                        && (y == 0 || field[grid.linear(x, y - 1, z)])
                        && (y + 1 >= grid.ny || field[grid.linear(x, y + 1, z)])
                        && (z == 0 || field[index - 1])
                        && (z + 1 >= grid.nz || field[index + 1])) {
                        scratch[index] = 1;
                    }
                }
            }
        }
        field.swap(scratch);
    }

    // The six-connected blobs of the cells the closing added.  Each one is a
    // sealed passage; the walk collects the cells and visits them in ascending
    // linear order so the blob list is a function of the mask alone.
    std::vector<std::vector<size_t>> collectBlobs(const Grid& grid, const std::vector<uint8_t>& diff)
    {
        std::vector<std::vector<size_t>> blobs;
        std::vector<uint8_t> taken(diff.size(), 0);
        std::vector<size_t> stack;
        for (size_t start = 0; start < diff.size(); ++start) {
            if (!diff[start] || taken[start])
                continue;
            std::vector<size_t> blob;
            stack.clear();
            stack.push_back(start);
            taken[start] = 1;
            while (!stack.empty()) {
                const size_t index = stack.back();
                stack.pop_back();
                blob.push_back(index);
                int64_t x = 0;
                int64_t y = 0;
                int64_t z = 0;
                grid.unlinear(index, x, y, z);
                const auto visit = [&](int64_t nx2, int64_t ny2, int64_t nz2) {
                    if (nx2 < 0 || ny2 < 0 || nz2 < 0 || nx2 >= grid.nx || ny2 >= grid.ny || nz2 >= grid.nz)
                        return;
                    const size_t next = grid.linear(nx2, ny2, nz2);
                    if (!diff[next] || taken[next])
                        return;
                    taken[next] = 1;
                    stack.push_back(next);
                };
                visit(x - 1, y, z);
                visit(x + 1, y, z);
                visit(x, y - 1, z);
                visit(x, y + 1, z);
                visit(x, y, z - 1);
                visit(x, y, z + 1);
            }
            std::sort(blob.begin(), blob.end());
            blobs.push_back(std::move(blob));
        }
        return blobs;
    }

    // Faces keyed by the cell their centroid falls in, sorted so a region cell
    // answers "which faces are here" with a binary search instead of a hash table
    // with one heap node per face.
    struct FaceCellIndex {
        std::vector<uint64_t> keys;
        std::vector<uint32_t> faces;

        void build(const Grid& grid, const std::vector<Vector3>& vertices,
            const std::vector<std::vector<size_t>>& triangles)
        {
            std::vector<std::pair<uint64_t, uint32_t>> entries;
            entries.reserve(triangles.size());
            for (size_t index = 0; index < triangles.size(); ++index) {
                const auto& triangle = triangles[index];
                if (triangle.size() != 3)
                    continue;
                if (triangle[0] >= vertices.size() || triangle[1] >= vertices.size() || triangle[2] >= vertices.size())
                    continue;
                const Vector3 centroid = (vertices[triangle[0]] + vertices[triangle[1]] + vertices[triangle[2]]) / 3.0;
                const int64_t x = static_cast<int64_t>(std::floor((centroid.x() - grid.origin.x()) / grid.cell));
                const int64_t y = static_cast<int64_t>(std::floor((centroid.y() - grid.origin.y()) / grid.cell));
                const int64_t z = static_cast<int64_t>(std::floor((centroid.z() - grid.origin.z()) / grid.cell));
                if (x < 0 || y < 0 || z < 0 || x >= grid.nx || y >= grid.ny || z >= grid.nz)
                    continue;
                entries.emplace_back(grid.linear(x, y, z), static_cast<uint32_t>(index));
            }
            std::sort(entries.begin(), entries.end());
            keys.reserve(entries.size());
            faces.reserve(entries.size());
            for (const auto& entry : entries) {
                keys.push_back(entry.first);
                faces.push_back(entry.second);
            }
        }

        void collect(size_t cell, std::vector<uint32_t>& out) const
        {
            const auto first = std::lower_bound(keys.begin(), keys.end(), static_cast<uint64_t>(cell));
            for (auto it = first; it != keys.end() && *it == static_cast<uint64_t>(cell); ++it)
                out.push_back(faces[static_cast<size_t>(it - keys.begin())]);
        }
    };

    // Euler characteristic and connectivity of a face patch, then its boundary
    // loops walked in the patch's own orientation.  All of it is index ordered:
    // the directed edges are sorted, the loops start at their lowest vertex.
    struct PatchReport {
        size_t vertices = 0;
        size_t edges = 0;
        size_t faces = 0;
        size_t components = 0;
        std::vector<std::vector<size_t>> loops;

        int64_t chi() const { return static_cast<int64_t>(vertices) - static_cast<int64_t>(edges) + static_cast<int64_t>(faces); }
    };

    uint64_t packEdge(size_t from, size_t to)
    {
        return (static_cast<uint64_t>(from) << 32) | static_cast<uint64_t>(to & 0xffffffffu);
    }

    bool describePatch(const std::vector<std::vector<size_t>>& triangles,
        const std::vector<uint32_t>& patch, PatchReport& report)
    {
        report = PatchReport {};
        report.faces = patch.size();
        if (patch.empty())
            return false;
        std::vector<size_t> usedVertices;
        usedVertices.reserve(patch.size() * 3);
        std::vector<uint64_t> directed;
        directed.reserve(patch.size() * 3);
        for (const uint32_t faceIndex : patch) {
            const auto& triangle = triangles[faceIndex];
            if (triangle.size() != 3)
                return false;
            for (int corner = 0; corner < 3; ++corner) {
                const size_t from = triangle[static_cast<size_t>(corner)];
                const size_t to = triangle[static_cast<size_t>((corner + 1) % 3)];
                if (from == to)
                    return false;
                usedVertices.push_back(from);
                directed.push_back(packEdge(from, to));
            }
        }
        std::sort(usedVertices.begin(), usedVertices.end());
        usedVertices.erase(std::unique(usedVertices.begin(), usedVertices.end()), usedVertices.end());
        report.vertices = usedVertices.size();

        std::vector<uint64_t> undirected;
        undirected.reserve(directed.size());
        for (const uint64_t key : directed) {
            const size_t from = static_cast<size_t>(key >> 32);
            const size_t to = static_cast<size_t>(key & 0xffffffffu);
            undirected.push_back(from < to ? packEdge(from, to) : packEdge(to, from));
        }
        std::sort(undirected.begin(), undirected.end());
        undirected.erase(std::unique(undirected.begin(), undirected.end()), undirected.end());
        report.edges = undirected.size();

        // components of the patch, joined across every edge two of its faces share
        std::vector<size_t> parent(patch.size());
        for (size_t index = 0; index < parent.size(); ++index)
            parent[index] = index;
        const auto find = [&](size_t index) {
            while (parent[index] != index) {
                parent[index] = parent[parent[index]];
                index = parent[index];
            }
            return index;
        };
        std::vector<std::pair<uint64_t, size_t>> edgeOwners;
        edgeOwners.reserve(undirected.size());
        {
            size_t local = 0;
            for (const uint32_t faceIndex : patch) {
                const auto& triangle = triangles[faceIndex];
                for (int corner = 0; corner < 3; ++corner) {
                    const size_t from = triangle[static_cast<size_t>(corner)];
                    const size_t to = triangle[static_cast<size_t>((corner + 1) % 3)];
                    edgeOwners.emplace_back(from < to ? packEdge(from, to) : packEdge(to, from), local);
                }
                ++local;
            }
        }
        std::sort(edgeOwners.begin(), edgeOwners.end());
        for (size_t index = 0; index + 1 < edgeOwners.size();) {
            size_t end = index + 1;
            while (end < edgeOwners.size() && edgeOwners[end].first == edgeOwners[index].first)
                ++end;
            for (size_t other = index + 1; other < end; ++other) {
                const size_t a = find(edgeOwners[index].second);
                const size_t b = find(edgeOwners[other].second);
                if (a != b)
                    parent[b] = a;
            }
            index = end;
        }
        std::vector<size_t> roots;
        roots.reserve(patch.size());
        for (size_t index = 0; index < parent.size(); ++index)
            roots.push_back(find(index));
        std::sort(roots.begin(), roots.end());
        roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
        report.components = roots.size();

        // boundary steps: a directed edge of the patch with no reverse inside it
        std::sort(directed.begin(), directed.end());
        directed.erase(std::unique(directed.begin(), directed.end()), directed.end());
        std::vector<uint64_t> steps;
        for (const uint64_t key : directed) {
            const uint64_t reverse = packEdge(static_cast<size_t>(key & 0xffffffffu), static_cast<size_t>(key >> 32));
            if (!std::binary_search(directed.begin(), directed.end(), reverse))
                steps.push_back(key);
        }
        std::sort(steps.begin(), steps.end());
        std::vector<uint64_t> startOf;
        startOf.reserve(steps.size());
        std::vector<size_t> inDegree;
        for (const uint64_t key : steps) {
            startOf.push_back(key >> 32);
            inDegree.push_back(static_cast<size_t>(key & 0xffffffffu));
        }
        std::sort(inDegree.begin(), inDegree.end());
        std::vector<char> visited(steps.size(), 0);
        for (size_t index = 0; index < steps.size(); ++index) {
            if (visited[index])
                continue;
            const size_t start = static_cast<size_t>(steps[index] >> 32);
            std::vector<size_t> loop;
            size_t cursor = index;
            bool closed = false;
            while (loop.size() <= steps.size()) {
                if (visited[cursor])
                    break;
                visited[cursor] = 1;
                loop.push_back(static_cast<size_t>(steps[cursor] >> 32));
                const size_t next = static_cast<size_t>(steps[cursor] & 0xffffffffu);
                if (next == start) {
                    closed = true;
                    break;
                }
                // exactly one step may leave the next vertex and one arrive at it
                const auto rangeStart = std::lower_bound(startOf.begin(), startOf.end(), next);
                const auto rangeEnd = std::upper_bound(rangeStart, startOf.end(), next);
                if (rangeEnd - rangeStart != 1)
                    break;
                const size_t nextIndex = static_cast<size_t>(rangeStart - startOf.begin());
                const auto inStart = std::lower_bound(inDegree.begin(), inDegree.end(), next);
                const auto inEnd = std::upper_bound(inStart, inDegree.end(), next);
                if (inEnd - inStart != 1)
                    break;
                cursor = nextIndex;
            }
            if (!closed || loop.size() < 3)
                return false;
            report.loops.push_back(std::move(loop));
        }
        return true;
    }

    // A cap is a centroid fan over a boundary loop walked in the surface's own
    // direction, so its triangles carry (next, current, centre) and their winding
    // matches the faces the loop came from.  The loop has to wind once around the
    // centroid for the fan to be a disk rather than a bow tie; anything else is
    // refused and the patch is left alone.
    bool capLoop(const std::vector<Vector3>& vertices, const std::vector<size_t>& loop,
        Vector3& centre, std::vector<std::vector<size_t>>& fan)
    {
        fan.clear();
        if (loop.size() < 3)
            return false;
        Vector3 centroid;
        for (const size_t vertex : loop) {
            if (vertex >= vertices.size())
                return false;
            centroid = centroid + vertices[vertex];
        }
        centroid = centroid / static_cast<double>(loop.size());
        Vector3 normal;
        for (size_t index = 0; index < loop.size(); ++index) {
            const Vector3& current = vertices[loop[index]];
            const Vector3& next = vertices[loop[(index + 1) % loop.size()]];
            normal = normal + Vector3::crossProduct(current - centroid, next - centroid);
        }
        const double normalLength = normal.length();
        if (!(normalLength > 0.0))
            return false;
        normal = normal / normalLength;
        Vector3 reference = vertices[loop[0]] - centroid;
        reference = reference - normal * Vector3::dotProduct(reference, normal);
        if (!(reference.length() > 0.0))
            return false;
        reference = reference / reference.length();
        const Vector3 bitangent = Vector3::crossProduct(normal, reference);
        // The fan is a disk when the loop, projected onto its own plane, is a
        // simple polygon that contains the centroid: a loop that winds twice, or
        // one whose centroid fell outside it, would produce folded triangles and
        // is refused.  Winding is not a good test here -- a tunnel mouth is a
        // wobbly ring and its centroid can sit outside the projection of a single
        // turn -- so this asks the question the fan actually needs answered.
        std::vector<double> flatX;
        std::vector<double> flatY;
        flatX.reserve(loop.size());
        flatY.reserve(loop.size());
        for (const size_t vertex : loop) {
            const Vector3 offset = vertices[vertex] - centroid;
            flatX.push_back(Vector3::dotProduct(offset, reference));
            flatY.push_back(Vector3::dotProduct(offset, bitangent));
        }
        bool inside = false;
        for (size_t index = 0, previous = flatX.size() - 1; index < flatX.size(); previous = index++) {
            const bool straddles = (flatY[index] > 0.0) != (flatY[previous] > 0.0);
            if (!straddles)
                continue;
            const double crossing = flatX[index]
                + (0.0 - flatY[index]) * (flatX[previous] - flatX[index]) / (flatY[previous] - flatY[index]);
            if (crossing > 0.0)
                inside = !inside;
        }
        if (!inside)
            return false;
        centre = centroid;
        fan.reserve(loop.size());
        for (size_t index = 0; index < loop.size(); ++index) {
            fan.push_back({ loop[(index + 1) % loop.size()], loop[index], kInvalidIndex });
        }
        return true;
    }

    // Component count of a triangle soup, by shared edge.  The pass uses it as a
    // veto rather than a measurement: an annulus that happened to separate the
    // surface would still take a handle away, but it would also leave two shells
    // where the input had one, and a remesher is handed one object.
    size_t countShells(const std::vector<std::vector<size_t>>& triangles)
    {
        if (triangles.empty())
            return 0;
        std::vector<size_t> parent(triangles.size());
        for (size_t index = 0; index < parent.size(); ++index)
            parent[index] = index;
        const auto find = [&](size_t index) {
            while (parent[index] != index) {
                parent[index] = parent[parent[index]];
                index = parent[index];
            }
            return index;
        };
        std::vector<std::pair<uint64_t, uint32_t>> owners;
        owners.reserve(triangles.size() * 3);
        for (size_t index = 0; index < triangles.size(); ++index) {
            const auto& triangle = triangles[index];
            if (triangle.size() < 3)
                continue;
            for (size_t corner = 0; corner < triangle.size(); ++corner) {
                const size_t from = triangle[corner];
                const size_t to = triangle[(corner + 1) % triangle.size()];
                owners.emplace_back(from < to ? packEdge(from, to) : packEdge(to, from),
                    static_cast<uint32_t>(index));
            }
        }
        std::sort(owners.begin(), owners.end());
        for (size_t index = 0; index + 1 < owners.size();) {
            size_t end = index + 1;
            while (end < owners.size() && owners[end].first == owners[index].first)
                ++end;
            for (size_t other = index + 1; other < end; ++other) {
                const size_t a = find(owners[index].second);
                const size_t b = find(owners[other].second);
                if (a != b)
                    parent[b] = a;
            }
            index = end;
        }
        std::vector<size_t> roots;
        roots.reserve(parent.size());
        for (size_t index = 0; index < parent.size(); ++index)
            roots.push_back(find(index));
        std::sort(roots.begin(), roots.end());
        roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
        return roots.size();
    }

} // namespace

bool plugTunnels(std::vector<Vector3>& vertices,
    std::vector<std::vector<size_t>>& triangles,
    std::vector<size_t>& sourceFaces,
    const TunnelPlugOptions& options,
    TunnelPlugStats& stats)
{
    stats = TunnelPlugStats {};
    if (vertices.size() < 4 || triangles.size() < 4)
        return false;
    const double medianEdge = medianEdgeLength(vertices, triangles);
    if (!(medianEdge > 0.0))
        return false;

    // Grid setup, with the cell cap applied before a single cell is allocated.
    Vector3 minimum = vertices[0];
    Vector3 maximum = vertices[0];
    for (const Vector3& vertex : vertices) {
        for (int axis = 0; axis < 3; ++axis) {
            minimum[axis] = std::min(minimum[axis], vertex[axis]);
            maximum[axis] = std::max(maximum[axis], vertex[axis]);
        }
    }
    const Vector3 extent = maximum - minimum;
    Grid grid;
    grid.origin = minimum - Vector3(medianEdge, medianEdge, medianEdge);
    double cell = std::max(1e-12, options.voxelScale * medianEdge);
    const double paddedExtent[3] = { extent.x() + 2.0 * medianEdge, extent.y() + 2.0 * medianEdge, extent.z() + 2.0 * medianEdge };
    const size_t cellCap = std::max<size_t>(options.maxGridCells, 1u);
    for (int attempt = 0; attempt < 64; ++attempt) {
        grid.cell = cell;
        grid.nx = static_cast<int64_t>(std::ceil(paddedExtent[0] / cell)) + 1;
        grid.ny = static_cast<int64_t>(std::ceil(paddedExtent[1] / cell)) + 1;
        grid.nz = static_cast<int64_t>(std::ceil(paddedExtent[2] / cell)) + 1;
        if (grid.cellCount() <= cellCap)
            break;
        // coarsening by the cube root of the overshoot lands within a few percent
        // of the cap in one step, and the loop only exists for the pathological
        // case where the extent is so anisotropic that it does not.
        const double overshoot = static_cast<double>(grid.cellCount()) / static_cast<double>(cellCap);
        cell *= std::max(1.05, std::cbrt(overshoot));
    }
    if (grid.cellCount() > cellCap || grid.nx < 3 || grid.ny < 3 || grid.nz < 3)
        return false;
    stats.voxelSize = grid.cell;
    stats.gridCells = grid.cellCount();

    std::vector<uint8_t> band(grid.cellCount(), 0);
    rasteriseBand(vertices, triangles, grid, band, stats.bandCells);
    if (stats.bandCells == 0)
        return false;

    std::vector<uint8_t> reachable;
    floodExterior(grid, band, reachable);
    std::vector<uint8_t> solid(grid.cellCount(), 0);
    stats.solidCells = 0;
    for (size_t index = 0; index < solid.size(); ++index) {
        solid[index] = reachable[index] ? 0 : 1;
        stats.solidCells += solid[index];
    }

    // The closing.  The cells it adds are the passages it sealed, nothing else.
    std::vector<uint8_t> scratch;
    std::vector<uint8_t> closed = solid;
    for (size_t step = 0; step < options.sealRadius; ++step)
        growSet(grid, closed, scratch);
    for (size_t step = 0; step < options.sealRadius; ++step)
        erodeSet(grid, closed, scratch);
    std::vector<uint8_t> diff(grid.cellCount(), 0);
    for (size_t index = 0; index < diff.size(); ++index) {
        diff[index] = (closed[index] && !solid[index]) ? 1 : 0;
        stats.sealedCells += diff[index];
    }

    const size_t shellsBefore = countShells(triangles);
    const std::vector<std::vector<size_t>> blobs = collectBlobs(grid, diff);
    stats.tunnelBlobs = blobs.size();
    if (blobs.empty())
        return false;

    FaceCellIndex faceCellIndex;
    faceCellIndex.build(grid, vertices, triangles);
    std::vector<char> alive(triangles.size(), 1);
    std::vector<size_t> capsOwner; // source face of the patch each fan replaces
    std::vector<std::vector<std::vector<size_t>>> capFaces;
    std::vector<Vector3> capCentres;
    std::vector<Vector3> acceptedCentres;

    for (const std::vector<size_t>& blob : blobs) {
        if (blob.size() < options.minBlobCells) {
            ++stats.blobsTooSmall;
            continue;
        }
        if (blob.size() > options.maxBlobCells) {
            ++stats.blobsTooLarge;
            continue;
        }
        // the blob's own centre, so two blobs on one tunnel are not plugged twice
        Vector3 blobCentre;
        for (const size_t cellIndex : blob) {
            int64_t x = 0;
            int64_t y = 0;
            int64_t z = 0;
            grid.unlinear(cellIndex, x, y, z);
            blobCentre = blobCentre + grid.centre(x, y, z);
        }
        blobCentre = blobCentre / static_cast<double>(blob.size());
        bool near = false;
        for (const Vector3& other : acceptedCentres) {
            if ((other - blobCentre).length() <= grid.cell * 3.0) {
                near = true;
                break;
            }
        }
        if (near)
            continue;

        // region = the blob grown by growCells, so the patch carries a flange on
        // each sheet and comes out an annulus rather than a bare tube
        std::unordered_set<uint64_t> region;
        region.reserve(blob.size() * 8);
        const int64_t grow = static_cast<int64_t>(options.growCells);
        for (const size_t cellIndex : blob) {
            int64_t x = 0;
            int64_t y = 0;
            int64_t z = 0;
            grid.unlinear(cellIndex, x, y, z);
            for (int64_t dx = -grow; dx <= grow; ++dx) {
                for (int64_t dy = -grow; dy <= grow; ++dy) {
                    for (int64_t dz = -grow; dz <= grow; ++dz) {
                        const int64_t nx2 = x + dx;
                        const int64_t ny2 = y + dy;
                        const int64_t nz2 = z + dz;
                        if (nx2 < 0 || ny2 < 0 || nz2 < 0 || nx2 >= grid.nx || ny2 >= grid.ny || nz2 >= grid.nz)
                            continue;
                        region.insert(grid.linear(nx2, ny2, nz2));
                    }
                }
            }
        }
        std::vector<uint32_t> picked;
        for (const uint64_t cellIndex : region)
            faceCellIndex.collect(static_cast<size_t>(cellIndex), picked);
        std::sort(picked.begin(), picked.end());
        picked.erase(std::unique(picked.begin(), picked.end()), picked.end());
        picked.erase(std::remove_if(picked.begin(), picked.end(), [&](uint32_t faceIndex) {
            return faceIndex >= alive.size() || !alive[faceIndex] || triangles[faceIndex].size() != 3;
        }),
            picked.end());
        if (picked.size() < 3)
            continue;

        PatchReport report;
        if (!describePatch(triangles, picked, report)) {
            ++stats.blobsNotAnAnnulus;
            continue;
        }
        // one connected annulus with two boundary loops: chi 0 and 2 loops is the
        // one shape whose excision plus two caps is exactly one handle less
        if (report.components != 1 || report.chi() != 0 || report.loops.size() != 2) {
            ++stats.blobsNotAnAnnulus;
            continue;
        }
        std::vector<std::vector<std::vector<size_t>>> fans;
        std::vector<Vector3> centres;
        bool cappable = true;
        for (const std::vector<size_t>& loop : report.loops) {
            if (loop.size() > options.maxLoopEdges) {
                cappable = false;
                break;
            }
            Vector3 centre;
            std::vector<std::vector<size_t>> fan;
            if (!capLoop(vertices, loop, centre, fan)) {
                cappable = false;
                break;
            }
            centres.push_back(centre);
            fans.push_back(std::move(fan));
        }
        if (!cappable) {
            ++stats.blobsUncappable;
            continue;
        }
        const size_t sourceFace = sourceFaces.size() > picked[0] ? sourceFaces[picked[0]] : kInvalidIndex;
        for (const uint32_t faceIndex : picked)
            alive[faceIndex] = 0;
        stats.tunnelFacesRemoved += picked.size();
        for (size_t index = 0; index < fans.size(); ++index) {
            capsOwner.push_back(sourceFace);
            capCentres.push_back(centres[index]);
            capFaces.push_back(std::move(fans[index]));
        }
        acceptedCentres.push_back(blobCentre);
        ++stats.tunnelsPlugged;
    }

    if (0 == stats.tunnelsPlugged)
        return false;

    // Rebuild the face list: survivors first in input order, then the caps, whose
    // centroid vertices are appended after the existing ones.
    size_t plannedCapFaces = 0;
    for (const std::vector<std::vector<size_t>>& fan : capFaces)
        plannedCapFaces += fan.size();
    std::vector<std::vector<size_t>> rebuilt;
    rebuilt.reserve(triangles.size() - stats.tunnelFacesRemoved + plannedCapFaces);
    std::vector<size_t> rebuiltSources;
    rebuiltSources.reserve(rebuilt.capacity());
    for (size_t index = 0; index < triangles.size(); ++index) {
        if (!alive[index])
            continue;
        rebuilt.push_back(triangles[index]);
        rebuiltSources.push_back(sourceFaces.size() > index ? sourceFaces[index] : kInvalidIndex);
    }
    const size_t verticesBefore = vertices.size();
    for (size_t index = 0; index < capFaces.size(); ++index) {
        const size_t centreIndex = vertices.size();
        vertices.push_back(capCentres[index]);
        stats.verticesAdded += 1;
        for (std::vector<size_t>& fanTriangle : capFaces[index]) {
            fanTriangle[2] = centreIndex;
            rebuilt.push_back(std::move(fanTriangle));
            rebuiltSources.push_back(capsOwner[index]);
            ++stats.tunnelCapFacesAdded;
        }
    }
    // The arithmetic says every accepted patch is one handle less, but it says
    // nothing about whether the annulus that was removed was separating.  If the
    // rebuild ended up with more shells than the input had, the pass put a seam
    // through the model instead of plugging a tunnel inside it, so the whole pass
    // is discarded: a preprocessing step that is asked to reduce genus must never
    // be the reason a shell count moved.
    if (countShells(rebuilt) > shellsBefore) {
        stats = TunnelPlugStats();
        stats.voxelSize = grid.cell;
        stats.gridCells = grid.cellCount();
        stats.tunnelBlobs = blobs.size();
        stats.blobsRejectedShellSplit = 1;
        // the cap centroids were appended to the caller's vertex array above, so a
        // discarded pass has to take them back out or the vertices outlive the faces
        // that referenced them
        vertices.resize(verticesBefore);
        return false;
    }
    triangles = std::move(rebuilt);
    sourceFaces = std::move(rebuiltSources);
    return true;
}

} // namespace AutoRemesher
