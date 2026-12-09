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

#include <core/geom/meshmetrics_internal.h>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <numeric>
#include <unordered_map>

namespace AutoRemesher::detail {

DisjointSets::DisjointSets(size_t count)
    : parent(count)
    , rank(count, 0)
{
    std::iota(parent.begin(), parent.end(), (size_t)0);
}

size_t DisjointSets::find(size_t index)
{
    while (parent[index] != index) {
        parent[index] = parent[parent[index]];
        index = parent[index];
    }
    return index;
}

void DisjointSets::unite(size_t first, size_t second)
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

double meanOf(std::span<const double> values)
{
    if (values.empty())
        return 0.0;
    double sum = 0.0;
    for (double value : values)
        sum += value;
    return sum / (double)values.size();
}

double populationStdDev(std::span<const double> values, double mean)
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

Vector3 polygonNormal(std::span<const Vector3> vertices, std::span<const size_t> face)
{
    // The consumer's face normal: sum of Vector3::crossProduct(p[j], p[j + 1]), normalised.  Not
    // the Newell form about the centroid - for a planar polygon the two agree,
    // for a bowed one they do not, and the dihedral numbers come from this one.
    Vector3 normal;
    for (size_t index = 0; index < face.size(); ++index) {
        if (face[index] >= vertices.size() || face[(index + 1) % face.size()] >= vertices.size())
            return Vector3();
        const Vector3& a = vertices[face[index]];
        const Vector3& b = vertices[face[(index + 1) % face.size()]];
        normal.setData(normal.x() + a.y() * b.z() - a.z() * b.y(),
            normal.y() + a.z() * b.x() - a.x() * b.z(),
            normal.z() + a.x() * b.y() - a.y() * b.x());
    }
    const double len = (normal).length();
    if (len > kEpsilon)
        return Vector3(normal.x() / len, normal.y() / len, normal.z() / len);
    return Vector3();
}

SoupTopology buildTopology(std::span<const Vector3> vertices,
    std::span<const std::vector<size_t>> faces)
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
                record.length = (vertices[key.second] - vertices[key.first]).length();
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
            double cosine = Vector3::dotProduct(na, nb);
            cosine = std::clamp(cosine, -1.0, 1.0);
            record.dihedralDeg = std::acos(cosine) * 180.0 / std::numbers::pi;
        }
        if (record.faceCount == 1) {
            topology.onBoundary[record.first] = 1;
            topology.onBoundary[record.second] = 1;
        }
    }
    return topology;
}

void PointGrid::build(const std::vector<Vector3>& points, double cellSize)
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
    const double diagonal = (m_maximum - m_minimum).length();
    double cell = cellSize;
    if (!(cell > 0.0)) {
        const double target = std::cbrt((double)points.size());
        cell = diagonal > 0.0 ? diagonal / std::max(1.0, target) : 1.0;
    }
    if (!(cell > 0.0))
        cell = 1.0;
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
        cell *= 1.6;
    }
    m_offsets.assign(m_nx * m_ny * m_nz + 1, 0);
    std::vector<size_t> cellOfPoint(points.size(), 0);
    for (size_t index = 0; index < points.size(); ++index) {
        cellOfPoint[index] = cellIndex(points[index]);
        ++m_offsets[cellOfPoint[index] + 1];
    }
    for (size_t cellIdx = 1; cellIdx < m_offsets.size(); ++cellIdx)
        m_offsets[cellIdx] += m_offsets[cellIdx - 1];
    m_entries.assign(points.size(), 0);
    std::vector<size_t> cursor(m_offsets.begin(), m_offsets.end() - 1);
    for (size_t index = 0; index < points.size(); ++index)
        m_entries[cursor[cellOfPoint[index]]++] = index;
}

size_t PointGrid::nearest(const Vector3& query, double maxDistance, double* distance) const
{
    if (empty())
        return (size_t)-1;
    long long ix = 0, iy = 0, iz = 0;
    pointCell(query, &ix, &iy, &iz);
    size_t best = (size_t)-1;
    double bestDistance = maxDistance;
    const long long gridRings = (long long)(m_nx + m_ny + m_nz) + 2;
    long long maxRing = gridRings;
    const double wantedRings = std::ceil(maxDistance / m_cell) + 2.0;
    if (wantedRings < (double)gridRings)
        maxRing = (long long)wantedRings;
    for (long long ring = 0; ring <= maxRing; ++ring) {
        visitShell(ix, iy, iz, ring, [&](size_t index) {
            const double candidate = ((*m_points)[index] - query).length();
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

void PointGrid::nearestK(const Vector3& query, size_t k,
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
            candidates.push_back(std::make_pair(((*m_points)[index] - query).length(), index));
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

void PointGrid::pointCell(const Vector3& point, long long* ix, long long* iy, long long* iz) const
{
    *ix = clampCell((long long)std::floor((point.x() - m_minimum.x()) / m_cell), m_nx);
    *iy = clampCell((long long)std::floor((point.y() - m_minimum.y()) / m_cell), m_ny);
    *iz = clampCell((long long)std::floor((point.z() - m_minimum.z()) / m_cell), m_nz);
}

long long PointGrid::clampCell(long long value, size_t count)
{
    if (value < 0)
        return 0;
    if (value >= (long long)count)
        return (long long)count - 1;
    return value;
}

size_t PointGrid::cellIndex(const Vector3& point) const
{
    long long ix = 0, iy = 0, iz = 0;
    pointCell(point, &ix, &iy, &iz);
    return ((size_t)iz * m_ny + (size_t)iy) * m_nx + (size_t)ix;
}

void fanTriangulate(std::span<const std::vector<size_t>> faces,
    std::vector<std::vector<size_t>>* triangles)
{
    triangles->clear();
    for (const std::vector<size_t>& face : faces) {
        for (size_t corner = 1; corner + 1 < face.size(); ++corner)
            triangles->push_back({ face[0], face[corner], face[corner + 1] });
    }
}

QuadPlaneFrame measureQuad(const Vector3& p0, const Vector3& p1, const Vector3& p2,
    const Vector3& p3)
{
    QuadPlaneFrame frame;
    frame.centroid = (p0 + p1 + p2 + p3) / 4.0;
    const double sides[4] = { (p1 - p0).length(), (p2 - p1).length(), (p3 - p2).length(),
        (p0 - p3).length() };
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
    const double normalLength = (frame.normal).length();
    if (normalLength > kEpsilon)
        frame.normal = Vector3(frame.normal.x() / normalLength, frame.normal.y() / normalLength,
            frame.normal.z() / normalLength);

    const Vector3 na = Vector3::crossProduct(p1 - p0, p2 - p0);
    const Vector3 nb = Vector3::crossProduct(p2 - p0, p3 - p0);
    const double lengthA = (na).length();
    const double lengthB = (nb).length();
    if (lengthA > kEpsilon && lengthB > kEpsilon) {
        double cosine = Vector3::dotProduct(na, nb) / (lengthA * lengthB);
        cosine = std::clamp(cosine, -1.0, 1.0);
        frame.twistDegrees = std::acos(cosine) * 180.0 / std::numbers::pi;
    } else {
        frame.twistDegrees = 180.0;
    }
    return frame;
}

} // namespace AutoRemesher::detail
