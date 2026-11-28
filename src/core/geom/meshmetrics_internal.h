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
//
// The topology builder, the point grid, the quad plane frame and the small
// statistics are used by collectMorph/collectFlow and collectSeamRegions alike,
// which is why they are inline here instead of anonymous functions of the one
// file meshmetrics.cpp used to be.
#ifndef AUTO_REMESHER_MESH_METRICS_INTERNAL_H
#define AUTO_REMESHER_MESH_METRICS_INTERNAL_H

#include <AutoRemesher/MeshMetrics>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AutoRemesher {
namespace detail {

    // The epsilons are the ones the consumer's script uses (EPS = 1e-12), not the
    // ones this codebase uses elsewhere: these numbers are compared against that
    // script, and a different epsilon on a degenerate edge flips a percentage.
    const double kEpsilon = 1e-12;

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

    typedef std::pair<size_t, size_t> EdgeKey;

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

    // numpy.percentile's default: the order statistic with linear interpolation
    // between the two ranks that bracket the position.  Spelled out because the
    // nearest-rank form this codebase uses elsewhere (QualityRange) is a different
    // number on the same mesh, and the consumer compares at 1%.
    inline double percentileLinear(std::vector<double>& values, double fraction)
    {
        if (values.empty())
            return 0.0;
        if (values.size() == 1)
            return values[0];
        std::sort(values.begin(), values.end());
        const double position = fraction * (double)(values.size() - 1);
        const size_t lower = (size_t)std::floor(position);
        const size_t upper = std::min(lower + 1, values.size() - 1);
        const double weight = position - (double)lower;
        return values[lower] * (1.0 - weight) + values[upper] * weight;
    }

    inline double meanOf(const std::vector<double>& values)
    {
        if (values.empty())
            return 0.0;
        double sum = 0.0;
        for (double value : values)
            sum += value;
        return sum / (double)values.size();
    }

    // Population standard deviation (numpy.std's default), not the sample form: the
    // consumer's CV is std/mean over the same set, and dividing by n-1 would put a
    // different number in the report for every mesh under 100 edges.
    inline double populationStdDev(const std::vector<double>& values, double mean)
    {
        if (values.empty())
            return 0.0;
        double sum = 0.0;
        for (double value : values) {
            const double delta = value - mean;
            sum += delta * delta;
        }
        return std::sqrt(sum / (double)values.size());
    }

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

    inline Vector3 polygonNormal(const std::vector<Vector3>& vertices, const std::vector<size_t>& face)
    {
        // The consumer's face normal: sum of cross(p[j], p[j + 1]), normalised.  Not
        // the Newell form about the centroid - for a planar polygon the two agree,
        // for a bowed one they do not, and the dihedral numbers come from this one.
        Vector3 normal;
        for (size_t index = 0; index < face.size(); ++index) {
            const Vector3& a = vertices[face[index]];
            const Vector3& b = vertices[face[(index + 1) % face.size()]];
            normal.setData(normal.x() + a.y() * b.z() - a.z() * b.y(),
                normal.y() + a.z() * b.x() - a.x() * b.z(),
                normal.z() + a.x() * b.y() - a.y() * b.x());
        }
        const double len = length(normal);
        if (len > kEpsilon)
            return Vector3(normal.x() / len, normal.y() / len, normal.z() / len);
        return Vector3();
    }

    inline SoupTopology buildTopology(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces)
    {
        SoupTopology topology;
        topology.faceNormals.resize(faces.size());
        topology.valence.assign(vertices.size(), 0);
        topology.onBoundary.assign(vertices.size(), 0);

        std::unordered_map<EdgeKey, size_t, EdgeKeyHash> edgeIndex;
        edgeIndex.reserve(faces.size() * 4 + 16);
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const std::vector<size_t>& face = faces[faceIndex];
            topology.faceNormals[faceIndex] = polygonNormal(vertices, face);
            if (face.size() < 2)
                continue;
            for (size_t corner = 0; corner < face.size(); ++corner) {
                const size_t a = face[corner];
                const size_t b = face[(corner + 1) % face.size()];
                if (a >= vertices.size() || b >= vertices.size())
                    continue;
                const EdgeKey key = makeEdgeKey(a, b);
                const auto found = edgeIndex.find(key);
                if (found == edgeIndex.end()) {
                    EdgeRecord record;
                    record.first = key.first;
                    record.second = key.second;
                    record.faceCount = 1;
                    record.firstFace = faceIndex;
                    record.length = length(vertices[key.second] - vertices[key.first]);
                    edgeIndex.emplace(key, topology.edges.size());
                    topology.edges.push_back(record);
                } else {
                    EdgeRecord& record = topology.edges[found->second];
                    ++record.faceCount;
                    if (record.faceCount == 2)
                        record.secondFace = faceIndex;
                }
            }
        }

        for (EdgeRecord& record : topology.edges) {
            ++topology.valence[record.first];
            ++topology.valence[record.second];
            if (record.faceCount >= 2) {
                const Vector3& na = topology.faceNormals[record.firstFace];
                const Vector3& nb = topology.faceNormals[record.secondFace];
                double cosine = dot(na, nb);
                cosine = std::max(-1.0, std::min(1.0, cosine));
                record.dihedralDeg = std::acos(cosine) * 180.0 / 3.14159265358979323846;
            }
            if (record.faceCount == 1) {
                topology.onBoundary[record.first] = 1;
                topology.onBoundary[record.second] = 1;
            }
        }
        return topology;
    }

    // A uniform grid over a point set, for the two questions the flow block asks of
    // the reference mesh: "which reference vertex is nearest to this output edge
    // midpoint" and "which creep vertices are within a tolerance".  A sorted list
    // would be O(edges x reference) - 60k x 1.4M on a real asset - so the shells of
    // a grid it is.
    class PointGrid {
    public:
        void build(const std::vector<Vector3>& points, double cellSize)
        {
            m_points = &points;
            if (points.empty())
                return;
            m_minimum = points[0];
            m_maximum = points[0];
            for (const Vector3& point : points) {
                for (int axis = 0; axis < 3; ++axis) {
                    m_minimum[axis] = std::min(m_minimum[axis], point[axis]);
                    m_maximum[axis] = std::max(m_maximum[axis], point[axis]);
                }
            }
            const double diagonal = length(m_maximum - m_minimum);
            double cell = cellSize;
            if (!(cell > 0.0)) {
                const double target = std::cbrt((double)points.size());
                cell = diagonal > 0.0 ? diagonal / std::max(1.0, target) : 1.0;
            }
            if (!(cell > 0.0))
                cell = 1.0;
            // The cell size is a *contract*, not a hint: nearest() stops walking shells
            // once the best candidate is closer than ring * m_cell, which is only a
            // valid lower bound on the distance to the cells it has not visited when
            // every cell really is m_cell wide and no point was clamped into a far
            // cell.  The table used to be shrunk by halving the cell *counts* and
            // leaving m_cell at its old value, which silently broke both halves of
            // that contract: a 0.2 m mesh gridded at 0.5 * mean edge needs 219^3
            // cells, got 109^3, and every point past index 109 was clamped into the
            // last cell - so one 0.19 m slab held 3000 crease midpoints and the ring
            // bound stopped the search before it reached them.  R17 caught it: 39% of
            // the poles were reported "not on a feature" that were 0.4 mean edges from
            // one.  Grow the cell instead, so the grid stays a grid.
            const double extentX = m_maximum.x() - m_minimum.x();
            const double extentY = m_maximum.y() - m_minimum.y();
            const double extentZ = m_maximum.z() - m_minimum.z();
            const auto countFor = [](double extent, double size) -> size_t {
                if (!(size > 0.0))
                    return 1;
                const double count = std::ceil(extent / size) + 1.0;
                if (!(count >= 1.0))
                    return 1;
                return (size_t)count;
            };
            const double cellCap = 8.0 * 1024.0 * 1024.0;
            for (int grow = 0; grow < 64; ++grow) {
                m_cell = cell;
                m_nx = std::max((size_t)1, countFor(extentX, m_cell));
                m_ny = std::max((size_t)1, countFor(extentY, m_cell));
                m_nz = std::max((size_t)1, countFor(extentZ, m_cell));
                const double cells = (double)m_nx * (double)m_ny * (double)m_nz;
                if (cells <= cellCap)
                    break;
                // 1.6x rather than 2x: halving the resolution of the grid costs exact
                // queries nothing (the ring bound scales with the cell), and a smaller
                // overshoot keeps the table near the cap instead of a quarter of it.
                cell *= 1.6;
            }
            m_offsets.assign(m_nx * m_ny * m_nz + 1, 0);
            std::vector<size_t> cellOfPoint(points.size(), 0);
            for (size_t index = 0; index < points.size(); ++index) {
                cellOfPoint[index] = cellIndex(points[index]);
                ++m_offsets[cellOfPoint[index] + 1];
            }
            for (size_t cell = 1; cell < m_offsets.size(); ++cell)
                m_offsets[cell] += m_offsets[cell - 1];
            m_entries.assign(points.size(), 0);
            std::vector<size_t> cursor(m_offsets.begin(), m_offsets.end() - 1);
            for (size_t index = 0; index < points.size(); ++index)
                m_entries[cursor[cellOfPoint[index]]++] = index;
        }

        bool empty() const
        {
            return nullptr == m_points || m_points->empty();
        }

        // Nearest point index, or (size_t)-1 when every point is farther than
        // maxDistance.  maxDistance bounds the shells, which is what keeps a far
        // query from walking the whole grid.
        size_t nearest(const Vector3& query, double maxDistance, double* distance) const
        {
            if (empty())
                return (size_t)-1;
            long long ix = 0, iy = 0, iz = 0;
            pointCell(query, &ix, &iy, &iz);
            size_t best = (size_t)-1;
            double bestDistance = maxDistance;
            // A far query (or an unbounded one) must not walk past the grid: after
            // nx + ny + nz shells every cell has been visited anyway.
            const long long gridRings = (long long)(m_nx + m_ny + m_nz) + 2;
            long long maxRing = gridRings;
            const double wantedRings = std::ceil(maxDistance / m_cell) + 2.0;
            if (wantedRings < (double)gridRings)
                maxRing = (long long)wantedRings;
            for (long long ring = 0; ring <= maxRing; ++ring) {
                visitShell(ix, iy, iz, ring, [&](size_t index) {
                    const double candidate = length((*m_points)[index] - query);
                    if (candidate < bestDistance) {
                        bestDistance = candidate;
                        best = index;
                    }
                });
                if (best != (size_t)-1 && bestDistance <= (double)ring * m_cell)
                    break;
            }
            if (best != (size_t)-1 && nullptr != distance)
                *distance = bestDistance;
            return best;
        }

        // The k closest points, sorted by distance.  Used for the local frame of the
        // reference vertex: k = 10 neighbours, the same neighbourhood the consumer's
        // curvature fit takes.
        void nearestK(const Vector3& query, size_t k,
            std::vector<std::pair<double, size_t>>* result) const
        {
            result->clear();
            if (empty() || 0 == k)
                return;
            long long ix = 0, iy = 0, iz = 0;
            pointCell(query, &ix, &iy, &iz);
            std::vector<std::pair<double, size_t>> candidates;
            const long long maxRing = (long long)(m_nx + m_ny + m_nz) + 1;
            for (long long ring = 0; ring <= maxRing; ++ring) {
                visitShell(ix, iy, iz, ring, [&](size_t index) {
                    candidates.push_back(std::make_pair(length((*m_points)[index] - query), index));
                });
                if (candidates.size() >= k) {
                    std::nth_element(candidates.begin(), candidates.begin() + (k - 1), candidates.end());
                    const double kth = candidates[k - 1].first;
                    if (kth <= (double)ring * m_cell)
                        break;
                }
            }
            const size_t take = std::min(k, candidates.size());
            std::partial_sort(candidates.begin(), candidates.begin() + take, candidates.end());
            result->assign(candidates.begin(), candidates.begin() + take);
        }

    private:
        void pointCell(const Vector3& point, long long* ix, long long* iy, long long* iz) const
        {
            *ix = clampCell((long long)std::floor((point.x() - m_minimum.x()) / m_cell), m_nx);
            *iy = clampCell((long long)std::floor((point.y() - m_minimum.y()) / m_cell), m_ny);
            *iz = clampCell((long long)std::floor((point.z() - m_minimum.z()) / m_cell), m_nz);
        }

        static long long clampCell(long long value, size_t count)
        {
            if (value < 0)
                return 0;
            if (value >= (long long)count)
                return (long long)count - 1;
            return value;
        }

        size_t cellIndex(const Vector3& point) const
        {
            long long ix = 0, iy = 0, iz = 0;
            pointCell(point, &ix, &iy, &iz);
            return ((size_t)iz * m_ny + (size_t)iy) * m_nx + (size_t)ix;
        }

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
                        // Only the two x ends of this row are on the shell.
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

    // Fan triangulation (0, k, k + 1), which is how the consumer's reference mesh is
    // triangulated before its creases and normals are measured.  A quad measured
    // through its other diagonal would report a different dihedral.
    inline void fanTriangulate(const std::vector<std::vector<size_t>>& faces,
        std::vector<std::vector<size_t>>* triangles)
    {
        triangles->clear();
        for (const std::vector<size_t>& face : faces) {
            for (size_t corner = 1; corner + 1 < face.size(); ++corner)
                triangles->push_back({ face[0], face[corner], face[corner + 1] });
        }
    }

    struct QuadPlaneFrame {
        Vector3 normal;
        Vector3 centroid;
        double longestSide = 0.0;
        double twistDegrees = 0.0;
    };

    // The best-fit plane of four corners, plus the twist of the quad, computed
    // exactly the way MorphStats computes them - the two must agree, or a relaxation
    // pass would chase a number the report does not have.
    inline QuadPlaneFrame measureQuad(const Vector3& p0, const Vector3& p1, const Vector3& p2,
        const Vector3& p3)
    {
        QuadPlaneFrame frame;
        frame.centroid = (p0 + p1 + p2 + p3) / 4.0;
        const double sides[4] = { length(p1 - p0), length(p2 - p1), length(p3 - p2),
            length(p0 - p3) };
        frame.longestSide = std::max(std::max(sides[0], sides[1]), std::max(sides[2], sides[3]));

        const Vector3 corners[4] = { p0 - frame.centroid, p1 - frame.centroid, p2 - frame.centroid,
            p3 - frame.centroid };
        double covariance[3][3] = { { 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0 } };
        for (const Vector3& corner : corners) {
            for (int row = 0; row < 3; ++row) {
                for (int column = 0; column < 3; ++column)
                    covariance[row][column] += corner[row] * corner[column];
            }
        }
        double vectors[3][3] = { { 1.0, 0.0, 0.0 }, { 0.0, 1.0, 0.0 }, { 0.0, 0.0, 1.0 } };
        for (int sweep = 0; sweep < 12; ++sweep) {
            int p = 0;
            int q = 1;
            double largest = std::fabs(covariance[0][1]);
            if (std::fabs(covariance[0][2]) > largest) {
                largest = std::fabs(covariance[0][2]);
                p = 0;
                q = 2;
            }
            if (std::fabs(covariance[1][2]) > largest) {
                largest = std::fabs(covariance[1][2]);
                p = 1;
                q = 2;
            }
            if (largest < 1e-18)
                break;
            const double angle = 0.5 * std::atan2(2.0 * covariance[p][q], covariance[q][q] - covariance[p][p]);
            const double cosine = std::cos(angle);
            const double sine = std::sin(angle);
            for (int row = 0; row < 3; ++row) {
                const double a = covariance[row][p];
                const double b = covariance[row][q];
                covariance[row][p] = cosine * a - sine * b;
                covariance[row][q] = sine * a + cosine * b;
            }
            for (int column = 0; column < 3; ++column) {
                const double a = covariance[p][column];
                const double b = covariance[q][column];
                covariance[p][column] = cosine * a - sine * b;
                covariance[q][column] = sine * a + cosine * b;
            }
            for (int row = 0; row < 3; ++row) {
                const double a = vectors[row][p];
                const double b = vectors[row][q];
                vectors[row][p] = cosine * a - sine * b;
                vectors[row][q] = sine * a + cosine * b;
            }
        }
        int smallestAxis = 0;
        if (covariance[1][1] < covariance[smallestAxis][smallestAxis])
            smallestAxis = 1;
        if (covariance[2][2] < covariance[smallestAxis][smallestAxis])
            smallestAxis = 2;
        frame.normal = Vector3(vectors[0][smallestAxis], vectors[1][smallestAxis],
            vectors[2][smallestAxis]);
        const double normalLength = length(frame.normal);
        if (normalLength > kEpsilon)
            frame.normal = Vector3(frame.normal.x() / normalLength, frame.normal.y() / normalLength,
                frame.normal.z() / normalLength);

        const Vector3 na = cross(p1 - p0, p2 - p0);
        const Vector3 nb = cross(p2 - p0, p3 - p0);
        const double lengthA = length(na);
        const double lengthB = length(nb);
        if (lengthA > kEpsilon && lengthB > kEpsilon) {
            double cosine = dot(na, nb) / (lengthA * lengthB);
            cosine = std::max(-1.0, std::min(1.0, cosine));
            frame.twistDegrees = std::acos(cosine) * 180.0 / 3.14159265358979323846;
        } else {
            frame.twistDegrees = 180.0;
        }
        return frame;
    }

} // namespace detail
} // namespace AutoRemesher

#endif
