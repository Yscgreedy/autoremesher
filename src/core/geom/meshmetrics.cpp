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
#include <AutoRemesher/MeshMetrics>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <unordered_map>
#include <utility>

// oneAPI TBB (2021+) moved headers under <oneapi/tbb/>; pick whichever path the
// toolchain has, the same way the pipeline does.
#if defined(__has_include)
#if __has_include(<oneapi/tbb/parallel_for.h>)
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#else
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#endif
#else
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#endif

namespace AutoRemesher {

namespace {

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
double percentileLinear(std::vector<double>& values, double fraction)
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

double meanOf(const std::vector<double>& values)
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
double populationStdDev(const std::vector<double>& values, double mean)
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

Vector3 polygonNormal(const std::vector<Vector3>& vertices, const std::vector<size_t>& face)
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

SoupTopology buildTopology(const std::vector<Vector3>& vertices,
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
void fanTriangulate(const std::vector<std::vector<size_t>>& faces,
    std::vector<std::vector<size_t>>* triangles)
{
    triangles->clear();
    for (const std::vector<size_t>& face : faces) {
        for (size_t corner = 1; corner + 1 < face.size(); ++corner)
            triangles->push_back({ face[0], face[corner], face[corner + 1] });
    }
}

} // namespace

MorphStats collectMorph(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces, size_t targetQuads)
{
    MorphStats stats;
    stats.faces = faces.size();
    for (const std::vector<size_t>& face : faces) {
        if (4 == face.size())
            ++stats.quadFaces;
    }
    if (0 == faces.size())
        return stats;
    stats.quadRatioPct = 100.0 * (double)stats.quadFaces / (double)faces.size();

    const SoupTopology topology = buildTopology(vertices, faces);
    stats.edges = topology.edges.size();

    // --- valence, poles and their entropy ------------------------------------
    std::vector<size_t> interiorValenceHistogram;
    size_t interior = 0;
    size_t irregular = 0;
    for (size_t vertex = 0; vertex < vertices.size(); ++vertex) {
        const size_t valence = topology.valence[vertex];
        stats.valenceMax = std::max(stats.valenceMax, valence);
        if (topology.onBoundary[vertex])
            continue;
        ++interior;
        if (4 != valence)
            ++irregular;
        if (interiorValenceHistogram.size() <= valence)
            interiorValenceHistogram.resize(valence + 1, 0);
        ++interiorValenceHistogram[valence];
    }
    stats.interiorVertices = interior;
    stats.irregularVertices = irregular;
    stats.irregularVertexPct = interior > 0 ? 100.0 * (double)irregular / (double)interior : 0.0;
    stats.poleCount = irregular;
    stats.polePer1kFaces = 1000.0 * (double)irregular / (double)faces.size();
    double entropyBits = 0.0;
    if (interior > 0) {
        for (size_t count : interiorValenceHistogram) {
            if (0 == count)
                continue;
            const double probability = (double)count / (double)interior;
            entropyBits -= probability * std::log2(std::max(probability, 1e-12));
        }
    }
    stats.valenceEntropyBits = entropyBits;

    // --- edge length distribution -------------------------------------------
    std::vector<double> edgeLengths;
    edgeLengths.reserve(topology.edges.size());
    for (const EdgeRecord& edge : topology.edges)
        edgeLengths.push_back(edge.length);
    const double meanEdgeLength = meanOf(edgeLengths);
    stats.edgeLengthMean = meanEdgeLength;
    if (!edgeLengths.empty() && meanEdgeLength > 0.0)
        stats.edgeLenCv = populationStdDev(edgeLengths, meanEdgeLength) / meanEdgeLength;
    std::vector<double> sortedForP90(edgeLengths);
    std::vector<double> sortedForP10(edgeLengths);
    const double p10 = percentileLinear(sortedForP10, 0.10);
    const double p90 = percentileLinear(sortedForP90, 0.90);
    stats.edgeLenP90P10 = p90 / std::max(kEpsilon, p10);

    // --- per-quad shape -----------------------------------------------------
    std::vector<double> aspects;
    std::vector<double> areas;
    std::vector<double> twists;
    aspects.reserve(stats.quadFaces);
    areas.reserve(stats.quadFaces);
    twists.reserve(stats.quadFaces);
    size_t nonPlanar = 0;
    size_t bowties = 0;
    size_t aspectBad = 0;
    for (const std::vector<size_t>& face : faces) {
        if (4 != face.size())
            continue;
        const Vector3& p0 = vertices[face[0]];
        const Vector3& p1 = vertices[face[1]];
        const Vector3& p2 = vertices[face[2]];
        const Vector3& p3 = vertices[face[3]];
        const double side[4] = { length(p1 - p0), length(p2 - p1), length(p3 - p2),
            length(p0 - p3) };
        const double longest = std::max(std::max(side[0], side[1]), std::max(side[2], side[3]));
        const double shortest = std::min(std::min(side[0], side[1]), std::min(side[2], side[3]));
        const double aspect = longest / std::max(kEpsilon, shortest);
        aspects.push_back(aspect);
        if (aspect > 4.0)
            ++aspectBad;

        const double area = 0.5 * length(cross(p1 - p0, p2 - p0))
            + 0.5 * length(cross(p2 - p0, p3 - p0));
        areas.push_back(area);

        // Bowtie: two sides cross, and there is no area to speak of.
        const Vector3 n0 = cross(p1 - p0, p3 - p0);
        const Vector3 n1 = cross(p2 - p1, p0 - p1);
        const Vector3 n2 = cross(p3 - p2, p1 - p2);
        const Vector3 n3 = cross(p0 - p3, p2 - p3);
        const double crossings[4] = { dot(n0, n1), dot(n1, n2), dot(n2, n3), dot(n3, n0) };
        const double smallestCrossing = std::min(std::min(crossings[0], crossings[1]),
            std::min(crossings[2], crossings[3]));
        if (smallestCrossing < 0.0 && area < 1e-10)
            ++bowties;

        // Non-planarity: how far the corners sit off their own best-fit plane,
        // against the longest side.  The smallest eigenvector of the covariance
        // is the plane normal; solved in closed form for 3x3 rather than pulling
        // Eigen's solver into a per-face loop.
        const Vector3 centre = (p0 + p1 + p2 + p3) / 4.0;
        const Vector3 q0 = p0 - centre;
        const Vector3 q1 = p1 - centre;
        const Vector3 q2 = p2 - centre;
        const Vector3 q3 = p3 - centre;
        const Vector3 corners[4] = { q0, q1, q2, q3 };
        double covariance[3][3] = { { 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0 } };
        for (const Vector3& corner : corners) {
            for (int row = 0; row < 3; ++row) {
                for (int column = 0; column < 3; ++column)
                    covariance[row][column] += corner[row] * corner[column];
            }
        }
        // Jacobi iterations on the symmetric 3x3: the eigenvector of the
        // smallest eigenvalue is the plane normal, and four points need only a
        // handful of sweeps.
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
            const double angle = 0.5 * std::atan2(2.0 * covariance[p][q],
                covariance[q][q] - covariance[p][p]);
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
        const Vector3 planeNormal(vectors[0][smallestAxis], vectors[1][smallestAxis],
            vectors[2][smallestAxis]);
        double deviation = 0.0;
        for (const Vector3& corner : corners)
            deviation = std::max(deviation, std::fabs(dot(corner, planeNormal)));
        if (deviation > 0.05 * longest)
            ++nonPlanar;

        // Twist: the two triangles the quad's own diagonal makes, and the angle
        // between their normals.  A degenerate side is 180 degrees, which is how
        // the consumer's script treats it: nothing was measured, so it is not
        // reported as flat.
        const Vector3 na = cross(p1 - p0, p2 - p0);
        const Vector3 nb = cross(p2 - p0, p3 - p0);
        const double lengthA = length(na);
        const double lengthB = length(nb);
        if (lengthA > kEpsilon && lengthB > kEpsilon) {
            double cosine = dot(na, nb) / (lengthA * lengthB);
            cosine = std::max(-1.0, std::min(1.0, cosine));
            twists.push_back(std::acos(cosine) * 180.0 / 3.14159265358979323846);
        } else {
            twists.push_back(180.0);
        }
    }

    if (!aspects.empty()) {
        std::vector<double> aspectForP95(aspects);
        stats.quadAspectP95 = percentileLinear(aspectForP95, 0.95);
        stats.quadAspectBadPct = 100.0 * (double)aspectBad / (double)aspects.size();
    }
    const double meanArea = meanOf(areas);
    if (meanArea > 0.0)
        stats.quadAreaCv = populationStdDev(areas, meanArea) / meanArea;
    if (!areas.empty())
        stats.quadNonplanarPct = 100.0 * (double)nonPlanar / (double)areas.size();
    stats.quadBowtieCount = bowties;
    if (!twists.empty()) {
        size_t badTwists = 0;
        for (double twist : twists) {
            if (twist > 15.0)
                ++badTwists;
        }
        std::vector<double> twistForP95(twists);
        stats.quadTwistP95Deg = percentileLinear(twistForP95, 0.95);
        stats.quadTwistBadPct = 100.0 * (double)badTwists / (double)twists.size();
    }

    // --- folded edges -------------------------------------------------------
    if (!topology.edges.empty()) {
        size_t folded = 0;
        for (const EdgeRecord& edge : topology.edges) {
            if (edge.dihedralDeg > 170.0)
                ++folded;
        }
        stats.foldedEdgePct = 100.0 * (double)folded / (double)topology.edges.size();
    }

    // --- budget -------------------------------------------------------------
    if (targetQuads > 0) {
        const double quadError = 100.0 * std::fabs((double)stats.quadFaces - (double)targetQuads)
            / (double)targetQuads;
        const double faceError = 100.0 * std::fabs((double)faces.size() - (double)targetQuads)
            / (double)targetQuads;
        stats.budgetErrPct = std::max(quadError, faceError);
        stats.haveBudget = true;
    }
    return stats;
}

namespace {

struct QuadPlaneFrame {
    Vector3 normal;
    Vector3 centroid;
    double longestSide = 0.0;
    double twistDegrees = 0.0;
};

// The best-fit plane of four corners, plus the twist of the quad, computed
// exactly the way MorphStats computes them - the two must agree, or a relaxation
// pass would chase a number the report does not have.
QuadPlaneFrame measureQuad(const Vector3& p0, const Vector3& p1, const Vector3& p2,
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
        const double angle = 0.5 * std::atan2(2.0 * covariance[p][q],
            covariance[q][q] - covariance[p][p]);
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

} // namespace

size_t relaxTwist(std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces, int iterations, double fraction,
    double thresholdDegrees)
{
    if (iterations <= 0 || vertices.empty() || faces.empty())
        return 0;
    if (!(fraction > 0.0))
        return 0;

    // The step is measured against the mesh's own scale, so the same call works on
    // a model in millimetres and one in metres.
    std::vector<double> edgeLengths;
    for (const std::vector<size_t>& face : faces) {
        for (size_t corner = 0; corner < face.size(); ++corner) {
            const size_t a = face[corner];
            const size_t b = face[(corner + 1) % face.size()];
            if (a < vertices.size() && b < vertices.size())
                edgeLengths.push_back(length(vertices[b] - vertices[a]));
        }
    }
    const double meanEdge = meanOf(edgeLengths);
    if (!(meanEdge > 0.0))
        return 0;
    const double stepLimit = fraction * meanEdge;

    // What the twist of a quad actually is: the angle between the two triangles its
    // own diagonal cuts it into, which is zero for any four *coplanar* corners and
    // large only when a corner sits off the plane the other three span.  So the
    // motion that removes it is the out-of-plane component of each corner, and the
    // only correction that guarantees the angle falls is moving the corner by that
    // amount, towards the quad's best-fit plane:
    //
    //   p_i <- p_i - fraction * dot(p_i - centroid, normal) * normal
    //
    // The previous pass slid corners *inside* their quad's tangent plane (umbrella
    // smoothing with the normal component projected out), which by construction
    // cannot remove an out-of-plane defect at all - it only changes how the defect is
    // distributed.  Measured on a 20k asset: twist p95 56.7 -> 86.3 degrees at four
    // passes, i.e. it made the number it was supposed to fix worse, and the tangential
    // motion also sheared the quads (bowtie count 0 -> 1, false creases 18 -> 201).
    //
    // The step is a fraction of the corner's own distance to the plane rather than a
    // fixed length, so a nearly flat quad barely moves; the per-pass total is clamped
    // to fraction * mean edge, which bounds how far any vertex can drift from the
    // input surface however many passes run.

    std::vector<Vector3> offsets(vertices.size());
    std::vector<double> weights(vertices.size(), 0.0);
    size_t movedVertices = 0;
    for (int pass = 0; pass < iterations; ++pass) {
        std::fill(offsets.begin(), offsets.end(), Vector3());
        std::fill(weights.begin(), weights.end(), 0.0);
        size_t considered = 0;
        for (const std::vector<size_t>& face : faces) {
            if (4 != face.size())
                continue;
            if (face[0] >= vertices.size() || face[1] >= vertices.size()
                || face[2] >= vertices.size() || face[3] >= vertices.size())
                continue;
            const Vector3 p0 = vertices[face[0]];
            const Vector3 p1 = vertices[face[1]];
            const Vector3 p2 = vertices[face[2]];
            const Vector3 p3 = vertices[face[3]];
            const QuadPlaneFrame frame = measureQuad(p0, p1, p2, p3);
            if (frame.twistDegrees <= thresholdDegrees)
                continue;
            ++considered;
            const Vector3 corners[4] = { p0, p1, p2, p3 };
            for (size_t corner = 0; corner < 4; ++corner) {
                const size_t vertex = face[corner];
                const double distance = dot(corners[corner] - frame.centroid, frame.normal);
                // One vertex is proposed a correction by every twisted quad it
                // belongs to; averaging them (below) keeps a vertex shared by two
                // quads that want opposite motions from snapping to either.
                offsets[vertex] = offsets[vertex]
                    + frame.normal * (-fraction * distance);
                weights[vertex] += 1.0;
            }
        }
        if (0 == considered)
            break;

        movedVertices = 0;
        for (size_t vertex = 0; vertex < vertices.size(); ++vertex) {
            if (!(weights[vertex] > 0.0))
                continue;
            Vector3 offset = offsets[vertex] / weights[vertex];
            const double offsetLength = length(offset);
            if (offsetLength < kEpsilon)
                continue;
            if (offsetLength > stepLimit)
                offset = offset * (stepLimit / offsetLength);
            vertices[vertex] = vertices[vertex] + offset;
            ++movedVertices;
        }
        if (0 == movedVertices)
            break;
    }
    return movedVertices;
}

FlowStats collectFlow(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<Vector3>& referenceVertices,
    const std::vector<std::vector<size_t>>& referenceFaces,
    double featureDegreesInput)
{
    FlowStats stats;

    // --- rings: the block that needs no reference -----------------------------
    std::vector<size_t> quadFaces;
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        if (4 == faces[faceIndex].size())
            quadFaces.push_back(faceIndex);
    }
    stats.quadFaces = quadFaces.size();
    if (!quadFaces.empty()) {
        // One step per pair of opposite edges.  Step (2 * quad + 0) owns the two
        // edges a ring crosses; step (2 * quad + 1) owns the other pair.  Two
        // steps are in the same ring when they share an edge, which is exactly
        // "the loop continues through this face".
        const size_t stepCount = quadFaces.size() * 2;
        DisjointSets sets(stepCount);
        std::vector<size_t> sharedEdges(stepCount, 0);
        std::unordered_map<EdgeKey, std::vector<size_t>, EdgeKeyHash> edgeOwners;
        edgeOwners.reserve(stepCount * 2);
        for (size_t index = 0; index < quadFaces.size(); ++index) {
            const std::vector<size_t>& face = faces[quadFaces[index]];
            const EdgeKey first = makeEdgeKey(face[0], face[1]);
            const EdgeKey second = makeEdgeKey(face[1], face[2]);
            const EdgeKey third = makeEdgeKey(face[2], face[3]);
            const EdgeKey fourth = makeEdgeKey(face[3], face[0]);
            edgeOwners[first].push_back(index * 2 + 0);
            edgeOwners[third].push_back(index * 2 + 0);
            edgeOwners[second].push_back(index * 2 + 1);
            edgeOwners[fourth].push_back(index * 2 + 1);
        }
        for (const auto& entry : edgeOwners) {
            const std::vector<size_t>& members = entry.second;
            if (members.size() < 2)
                continue;
            for (size_t position = 1; position < members.size(); ++position) {
                sets.unite(members[0], members[position]);
                ++sharedEdges[members[0]];
                ++sharedEdges[members[position]];
            }
        }
        for (size_t step = 0; step < stepCount; ++step) {
            if (sharedEdges[step] < 2)
                ++stats.openSteps;
        }

        std::unordered_map<size_t, std::vector<size_t>> rings;
        rings.reserve(stepCount);
        for (size_t step = 0; step < stepCount; ++step)
            rings[sets.find(step)].push_back(step);
        stats.ringComponents = rings.size();

        std::vector<uint8_t> faceInClosedRing(quadFaces.size(), 0);
        std::vector<double> ringLengths;
        ringLengths.reserve(rings.size());
        for (const auto& entry : rings) {
            const std::vector<size_t>& members = entry.second;
            ringLengths.push_back((double)members.size());
            bool closed = true;
            for (size_t step : members) {
                if (sharedEdges[step] < 2) {
                    closed = false;
                    break;
                }
            }
            if (!closed)
                continue;
            ++stats.closedRings;
            for (size_t step : members)
                faceInClosedRing[step / 2] = 1;
        }
        size_t closedFaces = 0;
        for (uint8_t flag : faceInClosedRing) {
            if (flag)
                ++closedFaces;
        }
        stats.facesInClosedRings = closedFaces;
        stats.ringClosedFacePct = 100.0 * (double)closedFaces / (double)quadFaces.size();
        if (!ringLengths.empty()) {
            stats.ringLengthMax = (size_t)*std::max_element(ringLengths.begin(), ringLengths.end());
            std::vector<double> lengthsForMedian(ringLengths);
            stats.ringLengthMedian = (size_t)percentileLinear(lengthsForMedian, 0.5);
        }
    }

    // --- crease coverage, false creases and edge flow: reference in, numbers out
    if (faces.empty() || referenceVertices.empty() || referenceFaces.empty())
        return stats;

    const SoupTopology outputTopology = buildTopology(vertices, faces);
    double meanEdgeLength = 0.0;
    if (!outputTopology.edges.empty()) {
        double sum = 0.0;
        for (const EdgeRecord& edge : outputTopology.edges)
            sum += edge.length;
        meanEdgeLength = sum / (double)outputTopology.edges.size();
    }
    if (!(meanEdgeLength > 0.0))
        return stats;

    std::vector<std::vector<size_t>> referenceTriangles;
    fanTriangulate(referenceFaces, &referenceTriangles);
    if (referenceTriangles.empty())
        return stats;

    std::vector<Vector3> triangleNormals(referenceTriangles.size());
    std::vector<double> triangleAreas(referenceTriangles.size());
    std::vector<Vector3> referenceNormals(referenceVertices.size());
    for (size_t triangle = 0; triangle < referenceTriangles.size(); ++triangle) {
        const std::vector<size_t>& corners = referenceTriangles[triangle];
        if (corners[0] >= referenceVertices.size() || corners[1] >= referenceVertices.size()
            || corners[2] >= referenceVertices.size())
            continue;
        const Vector3& a = referenceVertices[corners[0]];
        const Vector3& b = referenceVertices[corners[1]];
        const Vector3& c = referenceVertices[corners[2]];
        Vector3 normal = cross(b - a, c - a);
        const double len = length(normal);
        triangleAreas[triangle] = 0.5 * len;
        if (len > kEpsilon)
            normal = Vector3(normal.x() / len, normal.y() / len, normal.z() / len);
        else
            normal = Vector3();
        triangleNormals[triangle] = normal;
        // Area-weighted vertex normals, the same accumulation the consumer's
        // vertex_normals() does: a normal that ignores the face area makes a
        // densely tessellated patch outvote a sparse one.
        for (size_t corner = 0; corner < 3; ++corner) {
            Vector3& accumulator = referenceNormals[corners[corner]];
            accumulator.setData(accumulator.x() + normal.x() * triangleAreas[triangle],
                accumulator.y() + normal.y() * triangleAreas[triangle],
                accumulator.z() + normal.z() * triangleAreas[triangle]);
        }
    }
    for (Vector3& normal : referenceNormals) {
        const double len = length(normal);
        if (len > kEpsilon)
            normal = Vector3(normal.x() / len, normal.y() / len, normal.z() / len);
        else
            normal = Vector3();
    }

    // Reference creases: an edge whose dihedral angle is at least 35 degrees, or
    // an edge the reference surface ends at.  35 is the consumer's feature_deg.
    std::vector<Vector3> creaseMidpoints;
    {
        struct ReferenceEdge {
            size_t firstTriangle = 0;
            size_t secondTriangle = (size_t)-1;
            size_t faceCount = 0;
            size_t first = 0;
            size_t second = 0;
        };
        std::unordered_map<EdgeKey, size_t, EdgeKeyHash> edgeIndex;
        std::vector<ReferenceEdge> referenceEdges;
        edgeIndex.reserve(referenceTriangles.size() * 3);
        referenceEdges.reserve(referenceTriangles.size() * 3);
        for (size_t triangle = 0; triangle < referenceTriangles.size(); ++triangle) {
            const std::vector<size_t>& corners = referenceTriangles[triangle];
            for (size_t corner = 0; corner < 3; ++corner) {
                const size_t a = corners[corner];
                const size_t b = corners[(corner + 1) % 3];
                const EdgeKey key = makeEdgeKey(a, b);
                const auto found = edgeIndex.find(key);
                if (found == edgeIndex.end()) {
                    ReferenceEdge edge;
                    edge.first = key.first;
                    edge.second = key.second;
                    edge.faceCount = 1;
                    edge.firstTriangle = triangle;
                    edgeIndex.emplace(key, referenceEdges.size());
                    referenceEdges.push_back(edge);
                } else {
                    ReferenceEdge& edge = referenceEdges[found->second];
                    if (2 == ++edge.faceCount)
                        edge.secondTriangle = triangle;
                }
            }
        }
        // The threshold the caller asked for, clamped to something a dihedral can
        // distinguish: --feature-deg is what the consumer varies when it compares
        // its own feature set with ours, so it must reach this pass.
        const double featureDegrees = std::max(1.0, std::min(179.0, featureDegreesInput));
        creaseMidpoints.reserve(referenceEdges.size() / 8 + 16);
        for (const ReferenceEdge& edge : referenceEdges) {
            bool crease = false;
            if (edge.faceCount < 2) {
                crease = true;
            } else {
                double cosine = dot(triangleNormals[edge.firstTriangle],
                    triangleNormals[edge.secondTriangle]);
                cosine = std::max(-1.0, std::min(1.0, cosine));
                crease = std::acos(cosine) * 180.0 / 3.14159265358979323846 >= featureDegrees;
            }
            if (!crease)
                continue;
            const Vector3& a = referenceVertices[edge.first];
            const Vector3& b = referenceVertices[edge.second];
            creaseMidpoints.push_back(Vector3((a.x() + b.x()) * 0.5, (a.y() + b.y()) * 0.5,
                (a.z() + b.z()) * 0.5));
        }
    }
    stats.referenceCreaseEdges = creaseMidpoints.size();

    // ---- crease coverage ----------------------------------------------------
    //
    // Two directions, and the *source-to-output* one is the field the consumer's gate
    // reads, because "did every crease get an edge" is the question a model has to
    // answer to be usable.
    //
    // - creaseCoverageSourceToOutputPct (reported as creaseCoveragePct): of the
    //   input's feature edges, the share whose midpoint is within 0.5 * mean output
    //   edge length of a sample point of some output edge.  Recall.
    // - creaseCoverageOutputToSourcePct: of the samples on the output's edge set, the
    //   share within that distance of a feature midpoint.  Precision - this is the
    //   number this tool used to call creaseCoveragePct, and it reads 3-10x lower on
    //   the same file because a 20k mesh has far more edges than a scan has creases.
    //   Reported so a reader of the old number keeps their comparison, never as the
    //   field a gate compares.
    if (!creaseMidpoints.empty()) {
        const double tolerance = 0.5 * meanEdgeLength;
        PointGrid creaseGrid;
        creaseGrid.build(creaseMidpoints, tolerance);
        // Samples of the output edge set, the reference for the recall direction.
        std::vector<Vector3> outputSamples;
        outputSamples.reserve(outputTopology.edges.size() * 3);
        size_t samples = 0;
        size_t covered = 0;
        const double positions[3] = { 0.17, 0.5, 0.83 };
        for (const EdgeRecord& edge : outputTopology.edges) {
            const Vector3& a = vertices[edge.first];
            const Vector3& b = vertices[edge.second];
            for (double position : positions) {
                const Vector3 sample(a.x() + (b.x() - a.x()) * position,
                    a.y() + (b.y() - a.y()) * position,
                    a.z() + (b.z() - a.z()) * position);
                ++samples;
                outputSamples.push_back(sample);
                if ((size_t)-1 != creaseGrid.nearest(sample, tolerance, nullptr))
                    ++covered;
            }
        }
        if (samples > 0) {
            stats.haveCrease = true;
            stats.creaseFeatureDegrees = featureDegreesInput;
            stats.creaseCoverageOutputToSourcePct = 100.0 * (double)covered / (double)samples;
        }
        // Recall: every source feature edge midpoint against the output's samples.
        size_t featureEdges = 0;
        size_t featureEdgesCovered = 0;
        if (!outputSamples.empty()) {
            PointGrid outputGrid;
            outputGrid.build(outputSamples, tolerance);
            for (const Vector3& midpoint : creaseMidpoints) {
                ++featureEdges;
                if ((size_t)-1 != outputGrid.nearest(midpoint, tolerance, nullptr))
                    ++featureEdgesCovered;
            }
        }
        if (featureEdges > 0) {
            stats.creaseCoverageSourceToOutputPct = 100.0 * (double)featureEdgesCovered / (double)featureEdges;
            // The aligned field: same name the consumer's gate reads, same direction,
            // same tolerance, so the two numbers answer the same question.
            stats.creaseCoveragePct = stats.creaseCoverageSourceToOutputPct;
        }
        // ---- poles sitting on a feature line --------------------------------
        // A pole (valence != 4) on a crease is where an edge loop has to start or
        // stop, which is a modelling decision; the same pole in the middle of a flat
        // panel is a defect.  The consumer's gate reads the share on the crease as
        // a sign of *intent*, so it is measured here where the crease midpoints are
        // already in hand.
        {
            // One edge table gives both: the valence of each vertex (unique edges,
            // not face corners) and which vertices a boundary edge touches.
            std::unordered_map<EdgeKey, size_t, EdgeKeyHash> edgeUses;
            edgeUses.reserve(faces.size() * 2);
            for (const std::vector<size_t>& face : faces) {
                for (size_t corner = 0; corner < face.size(); ++corner) {
                    const size_t a = face[corner];
                    const size_t b = face[(corner + 1) % face.size()];
                    ++edgeUses[makeEdgeKey(a, b)];
                }
            }
            std::unordered_map<size_t, size_t> valence;
            std::vector<char> onBorder(vertices.size(), 0);
            valence.reserve(vertices.size());
            for (const auto& entry : edgeUses) {
                ++valence[entry.first.first];
                ++valence[entry.first.second];
                if (entry.second != 2) {
                    if (entry.first.first < vertices.size())
                        onBorder[entry.first.first] = 1;
                    if (entry.first.second < vertices.size())
                        onBorder[entry.first.second] = 1;
                }
            }
            size_t poles = 0;
            size_t polesOnFeature = 0;
            for (const auto& entry : valence) {
                const size_t vertex = entry.first;
                if (vertex >= vertices.size())
                    continue;
                if (4 == entry.second)
                    continue;
                if (vertex < onBorder.size() && onBorder[vertex])
                    continue; // a border vertex is irregular by construction
                ++poles;
                // 1.5 mean edges, not the 0.5 the coverage above uses: a pole is
                // where a loop stops, and a loop may stop one face away from the
                // crease.  quad_metrics.py uses exactly this band, so the two
                // numbers answer the same question on the same file.
                if ((size_t)-1 != creaseGrid.nearest(vertices[vertex], 1.5 * meanEdgeLength, nullptr))
                    ++polesOnFeature;
            }
            stats.poleCount = poles;
            if (poles > 0)
                stats.poleOnFeaturePct = 100.0 * (double)polesOnFeature / (double)poles;
        }

        // ---- false creases --------------------------------------------------
        // An output edge the remesher folded (dihedral above 45 degrees) that no
        // reference feature explains is a shading seam the reference surface does
        // not have.  The distance that decides "explains" is two output mean
        // edges, the same band the coverage uses scaled up.
        const double falseTolerance = 2.0 * meanEdgeLength;
        PointGrid falseGrid;
        falseGrid.build(creaseMidpoints, falseTolerance);
        for (const EdgeRecord& edge : outputTopology.edges) {
            if (edge.dihedralDeg <= 45.0)
                continue;
            ++stats.outputCreaseEdges;
            const Vector3& a = vertices[edge.first];
            const Vector3& b = vertices[edge.second];
            const Vector3 midpoint((a.x() + b.x()) * 0.5, (a.y() + b.y()) * 0.5,
                (a.z() + b.z()) * 0.5);
            if ((size_t)-1 == falseGrid.nearest(midpoint, falseTolerance, nullptr))
                ++stats.falseCreaseCount;
        }
    }

    // ---- edge flow ----------------------------------------------------------
    {
        const size_t neighbourhood = std::min<size_t>(10,
            std::max<size_t>(3, referenceVertices.size() > 1 ? referenceVertices.size() - 1 : 3));
        PointGrid referenceGrid;
        referenceGrid.build(referenceVertices, 0.0);
        std::vector<Vector3> minimumDirections(referenceVertices.size());
        std::vector<double> anisotropy(referenceVertices.size(), 0.0);

        // Per reference vertex, fit the 2x2 shape operator in its own tangent
        // frame over its k nearest neighbours, then take the eigenvector of the
        // smaller curvature magnitude.  A crossed field, so the direction is only
        // meaningful where the anisotropy (|k_max| - |k_min|) is above the median.
        const auto fitOne = [&](size_t vertex) {
            if (referenceVertices.size() < 4)
                return;
            std::vector<std::pair<double, size_t>> neighbours;
            referenceGrid.nearestK(referenceVertices[vertex], neighbourhood, &neighbours);
            if (neighbours.size() < 3)
                return;
            const Vector3& normal = referenceNormals[vertex];
            // Local frame: the axis the normal is least aligned with, crossed with
            // the normal, keeps the frame well conditioned on every orientation.
            int axisIndex = 0;
            double smallestAlignment = std::fabs(normal.x());
            if (std::fabs(normal.y()) < smallestAlignment) {
                smallestAlignment = std::fabs(normal.y());
                axisIndex = 1;
            }
            if (std::fabs(normal.z()) < smallestAlignment) {
                smallestAlignment = std::fabs(normal.z());
                axisIndex = 2;
            }
            Vector3 axis;
            axis[axisIndex] = 1.0;
            Vector3 tangent1 = cross(normal, axis);
            double tangentLength = length(tangent1);
            if (tangentLength < kEpsilon)
                tangentLength = 1.0;
            tangent1 = Vector3(tangent1.x() / tangentLength, tangent1.y() / tangentLength,
                tangent1.z() / tangentLength);
            const Vector3 tangent2 = cross(normal, tangent1);

            double m00 = 0.0, m01 = 0.0, m11 = 0.0;
            double r0 = 0.0, r1 = 0.0, r2 = 0.0, r3 = 0.0;
            for (const auto& neighbour : neighbours) {
                const size_t index = neighbour.second;
                const Vector3 delta = referenceVertices[index] - referenceVertices[vertex];
                const Vector3 normalDelta = referenceNormals[index] - normal;
                const double du = dot(delta, tangent1);
                const double dv = dot(delta, tangent2);
                const double g1 = -dot(normalDelta, tangent1);
                const double g2 = -dot(normalDelta, tangent2);
                m00 += du * du;
                m01 += du * dv;
                m11 += dv * dv;
                r0 += du * g1;
                r1 += dv * g1;
                r2 += du * g2;
                r3 += dv * g2;
            }
            double determinant = m00 * m11 - m01 * m01;
            if (std::fabs(determinant) < 1e-18)
                determinant = 1e-18;
            const double s00 = (m11 * r0 - m01 * r2) / determinant;
            const double s01 = (-m01 * r0 + m00 * r2) / determinant;
            const double s10 = (m11 * r1 - m01 * r3) / determinant;
            const double s11 = (-m01 * r1 + m00 * r3) / determinant;
            const double a = s00;
            const double b = 0.5 * (s01 + s10);
            const double d = s11;
            const double trace = a + d;
            const double difference = a - d;
            const double discriminant = std::sqrt(std::max(difference * difference + 4.0 * b * b, 0.0));
            const double k1 = 0.5 * (trace + discriminant);
            const double k2 = 0.5 * (trace - discriminant);
            double ex = b;
            double ey = k2 - a;
            if (std::fabs(ex) < 1e-15 && std::fabs(ey) < 1e-15) {
                ex = 1.0;
                ey = 0.0;
            }
            double inPlaneLength = std::sqrt(ex * ex + ey * ey);
            if (inPlaneLength < kEpsilon)
                inPlaneLength = 1.0;
            ex /= inPlaneLength;
            ey /= inPlaneLength;
            // Magnitudes, not signs: the sign of a fitted eigenvalue depends on
            // the normal convention, so comparing signed values flips the minimum
            // direction on half the model and the mask goes empty.
            const double magnitude1 = std::fabs(k1);
            const double magnitude2 = std::fabs(k2);
            const bool swap = magnitude2 > magnitude1;
            const double mx = swap ? -ey : ex;
            const double my = swap ? ex : ey;
            double directionLength = std::sqrt(mx * mx + my * my);
            if (directionLength < kEpsilon)
                directionLength = 1.0;
            Vector3 direction(tangent1.x() * (mx / directionLength) + tangent2.x() * (my / directionLength),
                tangent1.y() * (mx / directionLength) + tangent2.y() * (my / directionLength),
                tangent1.z() * (mx / directionLength) + tangent2.z() * (my / directionLength));
            const double directionNorm = length(direction);
            if (directionNorm > kEpsilon)
                direction = Vector3(direction.x() / directionNorm, direction.y() / directionNorm,
                    direction.z() / directionNorm);
            minimumDirections[vertex] = direction;
            anisotropy[vertex] = std::max(magnitude1, magnitude2) - std::min(magnitude1, magnitude2);
        };

        tbb::parallel_for(tbb::blocked_range<size_t>(0, referenceVertices.size()),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t vertex = range.begin(); vertex != range.end(); ++vertex)
                    fitOne(vertex);
            });

        std::vector<double> anisotropyForMedian(anisotropy);
        const double threshold = std::max(percentileLinear(anisotropyForMedian, 0.5), 1e-6);

        double referenceDiagonal = 0.0;
        if (!referenceVertices.empty()) {
            Vector3 minimum = referenceVertices[0];
            Vector3 maximum = referenceVertices[0];
            for (const Vector3& point : referenceVertices) {
                for (int axis = 0; axis < 3; ++axis) {
                    minimum[axis] = std::min(minimum[axis], point[axis]);
                    maximum[axis] = std::max(maximum[axis], point[axis]);
                }
            }
            referenceDiagonal = length(maximum - minimum);
        }

        std::vector<double> angles;
        angles.reserve(outputTopology.edges.size());
        for (const EdgeRecord& edge : outputTopology.edges) {
            const Vector3& a = vertices[edge.first];
            const Vector3& b = vertices[edge.second];
            Vector3 direction = b - a;
            const double edgeLength = length(direction);
            if (edgeLength < kEpsilon)
                direction = Vector3();
            else
                direction = Vector3(direction.x() / edgeLength, direction.y() / edgeLength,
                    direction.z() / edgeLength);
            const Vector3 midpoint((a.x() + b.x()) * 0.5, (a.y() + b.y()) * 0.5,
                (a.z() + b.z()) * 0.5);
            const size_t nearest = referenceGrid.nearest(midpoint, referenceDiagonal * 2.0 + 1.0,
                nullptr);
            if ((size_t)-1 == nearest)
                continue;
            if (anisotropy[nearest] < threshold)
                continue;
            double cosine = std::fabs(dot(direction, minimumDirections[nearest]));
            cosine = std::max(0.0, std::min(1.0, cosine));
            const double folded = std::acos(cosine) * 180.0 / 3.14159265358979323846;
            // A curvature field is a crossed field: an edge along the direction and
            // an edge across it are both "following the flow", so the angle folds
            // into 0..45.
            angles.push_back(std::min(folded, 90.0 - folded));
        }
        if (angles.size() >= 30) {
            size_t within = 0;
            for (double angle : angles) {
                if (angle <= 15.0)
                    ++within;
            }
            std::vector<double> anglesForMedian(angles);
            stats.haveEdgeFlow = true;
            stats.edgeFlowAlignP50Deg = percentileLinear(anglesForMedian, 0.5);
            stats.edgeFlowWithin15Pct = 100.0 * (double)within / (double)angles.size();
            stats.edgeFlowEvaluatedEdges = angles.size();
        }
    }

    return stats;
}

// Seams by reference region.  Every step below is the consumer's own: the
// reference is fan-triangulated, a triangle is a feature triangle when one of its
// edges is a boundary edge or a >= seamFeatureDegrees fold, an output face is a
// feature face when at least half of its samples (centre + vertices) land on a
// feature triangle, and a seam is two faces agreeing on a 3D edge but not on the
// UVs at one of its ends.
SeamRegionStats collectSeamRegions(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<Vector3>& referenceVertices,
    const std::vector<std::vector<size_t>>& referenceFaces,
    double seamFeatureDegrees)
{
    SeamRegionStats stats;
    stats.seamFeatureDegrees = seamFeatureDegrees;
    if (referenceVertices.empty() || referenceFaces.empty())
        return stats;
    if (faces.empty() || faceUvs.size() != faces.size())
        return stats;

    std::vector<std::vector<size_t>> triangles;
    fanTriangulate(referenceFaces, &triangles);
    if (triangles.empty())
        return stats;

    std::vector<Vector3> triangleNormals(triangles.size());
    for (size_t triangle = 0; triangle < triangles.size(); ++triangle)
        triangleNormals[triangle] = polygonNormal(referenceVertices, triangles[triangle]);

    // One edge table over the triangulated reference, capped at two triangles per
    // edge: the consumer reads fl[0] and fl[1], and a third face on an edge is a
    // non-manifold reference either way.
    struct ReferenceEdge {
        size_t firstTriangle = 0;
        size_t secondTriangle = (size_t)-1;
        size_t faceCount = 0;
    };
    std::unordered_map<EdgeKey, ReferenceEdge, EdgeKeyHash> edgeIndex;
    edgeIndex.reserve(triangles.size() * 3);
    for (size_t triangle = 0; triangle < triangles.size(); ++triangle) {
        const std::vector<size_t>& corners = triangles[triangle];
        for (size_t corner = 0; corner < corners.size(); ++corner) {
            const size_t a = corners[corner];
            const size_t b = corners[(corner + 1) % corners.size()];
            if (a >= referenceVertices.size() || b >= referenceVertices.size())
                continue;
            const EdgeKey key = makeEdgeKey(a, b);
            auto found = edgeIndex.find(key);
            if (found == edgeIndex.end()) {
                ReferenceEdge edge;
                edge.firstTriangle = triangle;
                edge.faceCount = 1;
                edgeIndex.emplace(key, edge);
            } else if (++found->second.faceCount == 2)
                found->second.secondTriangle = triangle;
        }
    }
    std::vector<char> featureTriangle(triangles.size(), 0);
    for (const auto& entry : edgeIndex) {
        const ReferenceEdge& edge = entry.second;
        if (edge.faceCount < 2) {
            featureTriangle[edge.firstTriangle] = 1;
            continue;
        }
        const Vector3& na = triangleNormals[edge.firstTriangle];
        const Vector3& nb = triangleNormals[edge.secondTriangle];
        const double cosine = std::max(-1.0, std::min(1.0, dot(na, nb)));
        if (std::acos(cosine) * 180.0 / 3.14159265358979323846 >= seamFeatureDegrees) {
            featureTriangle[edge.firstTriangle] = 1;
            featureTriangle[edge.secondTriangle] = 1;
        }
    }

    std::vector<Vector3> centroids(triangles.size());
    for (size_t triangle = 0; triangle < triangles.size(); ++triangle) {
        const std::vector<size_t>& corners = triangles[triangle];
        Vector3 sum;
        for (size_t index : corners)
            sum = sum + referenceVertices[index];
        centroids[triangle] = Vector3(sum.x() / (double)corners.size(),
            sum.y() / (double)corners.size(), sum.z() / (double)corners.size());
    }
    // The grid is exact for any radius (see PointGrid::build), so the cell size is
    // a performance choice only: one cell per mean triangle keeps the query to a
    // handful of shells on a 1M-triangle reference.
    double meanReferenceEdge = 0.0;
    {
        double sum = 0.0;
        size_t count = 0;
        for (const std::vector<size_t>& triangle : triangles) {
            for (size_t corner = 0; corner < triangle.size(); ++corner) {
                const Vector3& a = referenceVertices[triangle[corner]];
                const Vector3& b = referenceVertices[triangle[(corner + 1) % triangle.size()]];
                sum += length(b - a);
                ++count;
            }
        }
        if (count > 0)
            meanReferenceEdge = sum / (double)count;
    }
    PointGrid referenceGrid;
    referenceGrid.build(centroids, meanReferenceEdge > 0.0 ? meanReferenceEdge : 0.0);

    std::vector<char> faceFeature(faces.size(), 0);
    size_t featureFaces = 0;
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        if (face.empty())
            continue;
        Vector3 centre;
        for (size_t vertex : face)
            centre = centre + vertices[vertex];
        centre = Vector3(centre.x() / (double)face.size(), centre.y() / (double)face.size(),
            centre.z() / (double)face.size());
        size_t samples = 1;
        size_t onFeature = 0;
        size_t triangle = referenceGrid.nearest(centre, std::numeric_limits<double>::max(), nullptr);
        if (triangle != (size_t)-1 && featureTriangle[triangle])
            ++onFeature;
        for (size_t vertex : face) {
            ++samples;
            triangle = referenceGrid.nearest(vertices[vertex], std::numeric_limits<double>::max(), nullptr);
            if (triangle != (size_t)-1 && featureTriangle[triangle])
                ++onFeature;
        }
        // The consumer's majority rule: sum * 2 >= samples.
        if (onFeature * 2 >= samples) {
            faceFeature[faceIndex] = 1;
            ++featureFaces;
        }
    }
    stats.have = true;
    stats.featureFaces = featureFaces;
    stats.smoothFaces = faces.size() - featureFaces;
    stats.featureFacePct = 100.0 * (double)featureFaces / (double)faces.size();

    // Corner UVs by (face, vertex), the same lookup the consumer builds: a vertex
    // of a face has exactly one UV corner in this layout.
    std::vector<std::unordered_map<size_t, size_t>> cornerIndex(faces.size());
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        const std::vector<Vector2>& uvs = faceUvs[faceIndex];
        if (uvs.size() != face.size())
            continue;
        for (size_t corner = 0; corner < face.size(); ++corner)
            cornerIndex[faceIndex].emplace(face[corner], corner);
    }
    const double uvTolerance = 1e-6;
    std::unordered_map<EdgeKey, std::vector<size_t>, EdgeKeyHash> edgeFaces;
    edgeFaces.reserve(faces.size() * 2);
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        for (size_t corner = 0; corner < face.size(); ++corner) {
            const size_t a = face[corner];
            const size_t b = face[(corner + 1) % face.size()];
            if (a >= vertices.size() || b >= vertices.size())
                continue;
            edgeFaces[makeEdgeKey(a, b)].push_back(faceIndex);
        }
    }
    for (const auto& entry : edgeFaces) {
        const std::vector<size_t>& shared = entry.second;
        if (shared.size() != 2)
            continue;
        const size_t first = shared[0];
        const size_t second = shared[1];
        bool seam = false;
        for (size_t endpoint : { entry.first.first, entry.first.second }) {
            const auto a = cornerIndex[first].find(endpoint);
            const auto b = cornerIndex[second].find(endpoint);
            if (a == cornerIndex[first].end() || b == cornerIndex[second].end()) {
                seam = true;
                break;
            }
            const Vector2& ua = faceUvs[first][a->second];
            const Vector2& ub = faceUvs[second][b->second];
            if (std::fabs(ua.x() - ub.x()) > uvTolerance
                || std::fabs(ua.y() - ub.y()) > uvTolerance) {
                seam = true;
                break;
            }
        }
        if (!seam)
            continue;
        const bool firstFeature = 0 != faceFeature[first];
        const bool secondFeature = 0 != faceFeature[second];
        if (firstFeature && secondFeature)
            ++stats.seamsFeature;
        else if (!firstFeature && !secondFeature)
            ++stats.seamsSmooth;
        else
            ++stats.seamsMixed;
    }
    if (stats.featureFaces > 0) {
        stats.haveDensityFeature = true;
        stats.seamsPer1kFeature = 1000.0 * (double)stats.seamsFeature / (double)stats.featureFaces;
    }
    if (stats.smoothFaces > 0) {
        stats.haveDensitySmooth = true;
        stats.seamsPer1kSmooth = 1000.0 * (double)stats.seamsSmooth / (double)stats.smoothFaces;
    }
    if (stats.haveDensityFeature && stats.haveDensitySmooth && stats.seamsPer1kSmooth > 0.0) {
        stats.haveRatio = true;
        stats.seamFeatureRatio = stats.seamsPer1kFeature / stats.seamsPer1kSmooth;
    }
    return stats;
}

}