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

// Geometry helpers shared by the metric collectors.
#ifndef AUTO_REMESHER_MESH_METRICS_INTERNAL_H
#define AUTO_REMESHER_MESH_METRICS_INTERNAL_H

#include <AutoRemesher/MeshMetrics>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <span>
#include <utility>
#include <vector>

namespace AutoRemesher::detail {

// The epsilons are the ones the consumer's script uses (EPS = 1e-12), not the
// ones this codebase uses elsewhere: these numbers are compared against that
// script, and a different epsilon on a degenerate edge flips a percentage.
inline constexpr double kEpsilon = 1e-12;

struct DisjointSets {
    std::vector<size_t> parent;
    std::vector<size_t> rank;

    explicit DisjointSets(size_t count)
        : parent(count)
        , rank(count, 0)
    {
        std::iota(parent.begin(), parent.end(), (size_t)0);
    }

    size_t find(size_t index)
    {
        while (parent[index] != index) {
            parent[index] = parent[parent[index]];
            index = parent[index];
        }
        return index;
    }

    void unite(size_t first, size_t second)
    {
        size_t a = find(first);
        size_t b = find(second);
        if (a == b)
            return;
        if (rank[a] < rank[b])
            std::swap(a, b);
        parent[b] = a;
        if (rank[a] == rank[b])
            ++rank[a];
    }
};

using EdgeKey = std::pair<size_t, size_t>;

struct EdgeKeyHash {
    size_t operator()(const EdgeKey& key) const
    {
        const size_t first = std::hash<size_t>()(key.first);
        const size_t second = std::hash<size_t>()(key.second);
        return first ^ (second + 0x9e3779b97f4a7c15ULL + (first << 6) + (first >> 2));
    }
};

inline EdgeKey makeEdgeKey(size_t a, size_t b)
{
    return a < b ? EdgeKey(a, b) : EdgeKey(b, a);
}

inline double dot(const Vector3& a, const Vector3& b)
{
    return a.x() * b.x() + a.y() * b.y() + a.z() * b.z();
}

inline Vector3 cross(const Vector3& a, const Vector3& b)
{
    return Vector3(a.y() * b.z() - a.z() * b.y(),
        a.z() * b.x() - a.x() * b.z(),
        a.x() * b.y() - a.y() * b.x());
}

inline double length(const Vector3& v)
{
    return std::sqrt(v.x() * v.x() + v.y() * v.y() + v.z() * v.z());
}

double percentileLinear(std::vector<double>& values, double fraction);
double meanOf(std::span<const double> values);
double populationStdDev(std::span<const double> values, double mean);

// One undirected edge of a polygon soup, with the two faces that use it.  More
// than two faces is possible on a broken mesh; those keep the first two, which
// is what both sides of the comparison do for a dihedral angle.
struct EdgeRecord {
    size_t first = 0;
    size_t second = 0;
    size_t faceCount = 0;
    size_t firstFace = 0;
    size_t secondFace = 0;
    // 180 for a boundary edge: a surface that stops has no dihedral, and the
    // consumer counts it in foldedEdgePct and in the false-crease set.
    double dihedralDeg = 180.0;
    double length = 0.0;
};

// What both blocks need from the mesh: unique edges with their face pairs, the
// valence of every vertex, the boundary vertices, and a face normal.  Built
// once so the morph block and the flow block cannot disagree on what one edge
// is - the consumer's gate compares both blocks against one run of one script.
struct SoupTopology {
    std::vector<EdgeRecord> edges;
    std::vector<size_t> valence;
    std::vector<uint8_t> onBoundary;
    std::vector<Vector3> faceNormals;
};

Vector3 polygonNormal(std::span<const Vector3> vertices, std::span<const size_t> face);
SoupTopology buildTopology(std::span<const Vector3> vertices,
    std::span<const std::vector<size_t>> faces);

// A uniform grid over a point set, for the two questions the flow block asks of
// the reference mesh: "which reference vertex is nearest to this output edge
// midpoint" and "which creep vertices are within a tolerance".
class PointGrid {
public:
    void build(const std::vector<Vector3>& points, double cellSize);

    bool empty() const
    {
        return nullptr == m_points || m_points->empty();
    }

    size_t nearest(const Vector3& query, double maxDistance, double* distance) const;
    void nearestK(const Vector3& query, size_t k,
        std::vector<std::pair<double, size_t>>* result) const;

private:
    void pointCell(const Vector3& point, long long* ix, long long* iy, long long* iz) const;
    static long long clampCell(long long value, size_t count);
    size_t cellIndex(const Vector3& point) const;

    template <typename Callback>
    void visitShell(long long centreX, long long centreY, long long centreZ, long long ring,
        Callback callback) const
    {
        const long long lowX = std::max(0LL, centreX - ring);
        const long long highX = std::min((long long)m_nx - 1, centreX + ring);
        const long long lowY = std::max(0LL, centreY - ring);
        const long long highY = std::min((long long)m_ny - 1, centreY + ring);
        const long long lowZ = std::max(0LL, centreZ - ring);
        const long long highZ = std::min((long long)m_nz - 1, centreZ + ring);
        for (long long z = lowZ; z <= highZ; ++z) {
            const bool zOnShell = (ring == 0) || (z == centreZ - ring) || (z == centreZ + ring);
            for (long long y = lowY; y <= highY; ++y) {
                const bool yOnShell = (ring == 0) || (y == centreY - ring) || (y == centreY + ring);
                if (!zOnShell && !yOnShell) {
                    visitCell((long long)centreX - ring, y, z, callback);
                    visitCell((long long)centreX + ring, y, z, callback);
                    continue;
                }
                for (long long x = lowX; x <= highX; ++x)
                    visitCell(x, y, z, callback);
            }
        }
    }

    template <typename Callback>
    void visitCell(long long x, long long y, long long z, Callback& callback) const
    {
        if (x < 0 || y < 0 || z < 0 || x >= (long long)m_nx || y >= (long long)m_ny
            || z >= (long long)m_nz)
            return;
        const size_t cell = ((size_t)z * m_ny + (size_t)y) * m_nx + (size_t)x;
        for (size_t slot = m_offsets[cell]; slot < m_offsets[cell + 1]; ++slot)
            callback(m_entries[slot]);
    }

    const std::vector<Vector3>* m_points = nullptr;
    Vector3 m_minimum;
    Vector3 m_maximum;
    double m_cell = 1.0;
    size_t m_nx = 1;
    size_t m_ny = 1;
    size_t m_nz = 1;
    std::vector<size_t> m_offsets;
    std::vector<size_t> m_entries;
};

void fanTriangulate(std::span<const std::vector<size_t>> faces,
    std::vector<std::vector<size_t>>* triangles);

struct QuadPlaneFrame {
    Vector3 normal;
    Vector3 centroid;
    double longestSide = 0.0;
    double twistDegrees = 0.0;
};

QuadPlaneFrame measureQuad(const Vector3& p0, const Vector3& p1, const Vector3& p2,
    const Vector3& p3);

} // namespace AutoRemesher::detail

#endif
