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
#include <AutoRemesher/Deviation>
#include <algorithm>
#include <array>
#include <cmath>
#include <core/geom/trianglequery.h>
#include <cstdint>
#include <limits>
#include <numbers>
#include <numeric>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <unordered_map>
#include <vector>

namespace AutoRemesher {

namespace {

    struct TriRef {
        size_t v0 = 0;
        size_t v1 = 0;
        size_t v2 = 0;
        Vector3 normal;
        Vector3 minBound;
        Vector3 maxBound;
        Vector3 centroid;
    };

    struct BvhNode {
        Vector3 minBound;
        Vector3 maxBound;
        uint32_t left = 0;
        uint32_t right = 0;
        uint32_t start = 0;
        uint32_t count = 0;
    };

    // Closest point of the triangle to `point`, and its squared distance.  The
    // point is what the SubD limit fit pulls a control vertex towards (#106) and
    using geom_detail::closestPointOnTriangleSq;

    double boxDistanceSq(const Vector3& p, const Vector3& lo, const Vector3& hi)
    {
        double sq = 0.0;
        for (int axis = 0; axis < 3; ++axis) {
            if (p[axis] < lo[axis]) {
                const double d = lo[axis] - p[axis];
                sq += d * d;
            } else if (p[axis] > hi[axis]) {
                const double d = p[axis] - hi[axis];
                sq += d * d;
            }
        }
        return sq;
    }

    class SurfaceBvh {
    public:
        bool build(const std::vector<Vector3>& vertices,
            const std::vector<std::vector<size_t>>& faces)
        {
            m_vertices = &vertices;
            m_tris.clear();
            m_order.clear();
            m_nodes.clear();
            if (vertices.empty() || faces.empty())
                return false;

            m_tris.reserve(faces.size() * 2);
            for (const auto& face : faces) {
                if (face.size() < 3)
                    continue;
                for (size_t i = 1; i + 1 < face.size(); ++i) {
                    const size_t i0 = face[0];
                    const size_t i1 = face[i];
                    const size_t i2 = face[i + 1];
                    if (i0 >= vertices.size() || i1 >= vertices.size() || i2 >= vertices.size())
                        continue;
                    const Vector3& a = vertices[i0];
                    const Vector3& b = vertices[i1];
                    const Vector3& c = vertices[i2];
                    TriRef tri;
                    tri.v0 = i0;
                    tri.v1 = i1;
                    tri.v2 = i2;
                    Vector3 n = Vector3::crossProduct(b - a, c - a);
                    const double nLen = n.length();
                    if (nLen > 1e-20)
                        tri.normal = n * (1.0 / nLen);
                    tri.minBound = Vector3(
                        std::min({ a.x(), b.x(), c.x() }),
                        std::min({ a.y(), b.y(), c.y() }),
                        std::min({ a.z(), b.z(), c.z() }));
                    tri.maxBound = Vector3(
                        std::max({ a.x(), b.x(), c.x() }),
                        std::max({ a.y(), b.y(), c.y() }),
                        std::max({ a.z(), b.z(), c.z() }));
                    tri.centroid = (a + b + c) * (1.0 / 3.0);
                    m_tris.push_back(tri);
                }
            }
            if (m_tris.empty())
                return false;

            m_order.resize(m_tris.size());
            std::iota(m_order.begin(), m_order.end(), 0u);
            m_nodes.reserve(m_tris.size() * 2);
            buildRange(0, static_cast<uint32_t>(m_order.size()));
            return !m_nodes.empty();
        }

        double diagonal() const
        {
            if (m_nodes.empty())
                return 0.0;
            return (m_nodes[0].maxBound - m_nodes[0].minBound).length();
        }

        const std::vector<TriRef>& triangles() const { return m_tris; }

        bool nearest(const Vector3& point, double* outDistSq, size_t* outTriIndex = nullptr) const
        {
            if (m_nodes.empty() || nullptr == m_vertices)
                return false;
            double bestSq = std::numeric_limits<double>::max();
            size_t bestTri = 0;
            bool found = false;

            std::array<uint32_t, 128> stack {};
            size_t top = 0;
            stack[top++] = 0;
            while (top > 0) {
                const BvhNode& node = m_nodes[stack[--top]];
                if (boxDistanceSq(point, node.minBound, node.maxBound) >= bestSq)
                    continue;
                if (node.count > 0) {
                    const uint32_t end = node.start + node.count;
                    for (uint32_t k = node.start; k < end; ++k) {
                        const uint32_t triIdx = m_order[k];
                        const TriRef& tri = m_tris[triIdx];
                        if (boxDistanceSq(point, tri.minBound, tri.maxBound) >= bestSq)
                            continue;
                        const double sq = closestPointOnTriangleSq(point,
                            (*m_vertices)[tri.v0], (*m_vertices)[tri.v1], (*m_vertices)[tri.v2]);
                        if (sq < bestSq) {
                            bestSq = sq;
                            bestTri = triIdx;
                            found = true;
                        }
                    }
                    continue;
                }
                const double dLeft = boxDistanceSq(point, m_nodes[node.left].minBound, m_nodes[node.left].maxBound);
                const double dRight = boxDistanceSq(point, m_nodes[node.right].minBound, m_nodes[node.right].maxBound);
                if (dLeft < dRight) {
                    if (dRight < bestSq && top < stack.size())
                        stack[top++] = node.right;
                    if (dLeft < bestSq && top < stack.size())
                        stack[top++] = node.left;
                } else {
                    if (dLeft < bestSq && top < stack.size())
                        stack[top++] = node.left;
                    if (dRight < bestSq && top < stack.size())
                        stack[top++] = node.right;
                }
            }
            if (!found)
                return false;
            *outDistSq = bestSq;
            if (nullptr != outTriIndex)
                *outTriIndex = bestTri;
            return true;
        }

    private:
        uint32_t buildRange(uint32_t start, uint32_t end)
        {
            const uint32_t nodeIdx = static_cast<uint32_t>(m_nodes.size());
            m_nodes.push_back(BvhNode {});

            Vector3 lo = m_tris[m_order[start]].minBound;
            Vector3 hi = m_tris[m_order[start]].maxBound;
            Vector3 cLo = m_tris[m_order[start]].centroid;
            Vector3 cHi = cLo;
            for (uint32_t i = start + 1; i < end; ++i) {
                const TriRef& t = m_tris[m_order[i]];
                for (int axis = 0; axis < 3; ++axis) {
                    lo[axis] = std::min(lo[axis], t.minBound[axis]);
                    hi[axis] = std::max(hi[axis], t.maxBound[axis]);
                    cLo[axis] = std::min(cLo[axis], t.centroid[axis]);
                    cHi[axis] = std::max(cHi[axis], t.centroid[axis]);
                }
            }
            m_nodes[nodeIdx].minBound = lo;
            m_nodes[nodeIdx].maxBound = hi;

            const uint32_t count = end - start;
            if (count <= 8) {
                m_nodes[nodeIdx].start = start;
                m_nodes[nodeIdx].count = count;
                return nodeIdx;
            }

            const Vector3 cSpan = cHi - cLo;
            int axis = 0;
            if (cSpan[1] > cSpan[axis])
                axis = 1;
            if (cSpan[2] > cSpan[axis])
                axis = 2;
            if (cSpan[axis] <= 1e-18) {
                m_nodes[nodeIdx].start = start;
                m_nodes[nodeIdx].count = count;
                return nodeIdx;
            }

            const uint32_t mid = start + count / 2;
            std::nth_element(m_order.begin() + start, m_order.begin() + mid, m_order.begin() + end,
                [this, axis](uint32_t a, uint32_t b) {
                    if (m_tris[a].centroid[axis] != m_tris[b].centroid[axis])
                        return m_tris[a].centroid[axis] < m_tris[b].centroid[axis];
                    return a < b;
                });

            const uint32_t left = buildRange(start, mid);
            const uint32_t right = buildRange(mid, end);
            m_nodes[nodeIdx].left = left;
            m_nodes[nodeIdx].right = right;
            return nodeIdx;
        }

        const std::vector<Vector3>* m_vertices = nullptr;
        std::vector<TriRef> m_tris;
        std::vector<uint32_t> m_order;
        std::vector<BvhNode> m_nodes;
    };

    double percentileAt(const std::vector<double>& sorted, double fraction)
    {
        if (sorted.empty())
            return 0.0;
        const size_t index = static_cast<size_t>(fraction * static_cast<double>(sorted.size() - 1));
        return sorted[index];
    }

    struct DistanceSummary {
        size_t samples = 0;
        double mean = 0.0;
        double rms = 0.0;
        double p50 = 0.0;
        double p95 = 0.0;
        double p99 = 0.0;
        double max = 0.0;
    };

    DistanceSummary summarizeDistances(std::vector<double>& distances)
    {
        DistanceSummary s;
        s.samples = distances.size();
        if (distances.empty())
            return s;
        std::sort(distances.begin(), distances.end());
        double total = 0.0;
        double totalSq = 0.0;
        for (const double d : distances) {
            total += d;
            totalSq += d * d;
        }
        const double inv = 1.0 / static_cast<double>(distances.size());
        s.mean = total * inv;
        s.rms = std::sqrt(totalSq * inv);
        s.p50 = percentileAt(distances, 0.50);
        s.p95 = percentileAt(distances, 0.95);
        s.p99 = percentileAt(distances, 0.99);
        s.max = distances.back();
        return s;
    }

    std::vector<Vector3> computeVertexNormals(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces)
    {
        std::vector<Vector3> normals(vertices.size());
        for (const auto& face : faces) {
            if (face.size() < 3)
                continue;
            Vector3 fn;
            for (size_t i = 1; i + 1 < face.size(); ++i) {
                if (face[0] >= vertices.size() || face[i] >= vertices.size() || face[i + 1] >= vertices.size())
                    continue;
                fn += Vector3::crossProduct(
                    vertices[face[i]] - vertices[face[0]],
                    vertices[face[i + 1]] - vertices[face[0]]);
            }
            for (const size_t v : face) {
                if (v < normals.size())
                    normals[v] += fn;
            }
        }
        for (Vector3& n : normals) {
            const double len = n.length();
            if (len > 1e-20)
                n = n * (1.0 / len);
            else
                n = Vector3();
        }
        return normals;
    }

    bool computeClosedSignedVolume(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces, double* outVolume)
    {
        if (vertices.empty() || faces.empty())
            return false;
        std::unordered_map<uint64_t, uint32_t> edgeCounts;
        edgeCounts.reserve(faces.size() * 2);
        double vol6 = 0.0;
        for (const auto& face : faces) {
            if (face.size() < 3)
                continue;
            for (size_t i = 0; i < face.size(); ++i) {
                const size_t a = face[i];
                const size_t b = face[(i + 1) % face.size()];
                if (a >= vertices.size() || b >= vertices.size() || a == b)
                    return false;
                const uint64_t key = (static_cast<uint64_t>(std::min(a, b)) << 32)
                    | static_cast<uint64_t>(std::max(a, b));
                ++edgeCounts[key];
            }
            const Vector3& a = vertices[face[0]];
            for (size_t i = 1; i + 1 < face.size(); ++i) {
                const Vector3& b = vertices[face[i]];
                const Vector3& c = vertices[face[i + 1]];
                vol6 += Vector3::dotProduct(a, Vector3::crossProduct(b, c));
            }
        }
        for (const auto& [key, count] : edgeCounts) {
            (void)key;
            if (count != 2)
                return false;
        }
        *outVolume = std::fabs(vol6) / 6.0;
        return *outVolume > 1e-18;
    }

} // namespace

DeviationStats measureDeviation(const std::vector<Vector3>& points,
    const std::vector<Vector3>& surfaceVertices,
    const std::vector<std::vector<size_t>>& surfaceFaces,
    [[maybe_unused]] double cellScale)
{
    DeviationStats stats;
    if (points.empty() || surfaceFaces.empty() || surfaceVertices.empty())
        return stats;

    SurfaceBvh bvh;
    if (!bvh.build(surfaceVertices, surfaceFaces))
        return stats;
    stats.diag = bvh.diagonal();

    std::vector<double> perPointDist(points.size(), -1.0);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, points.size()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t pointIndex = range.begin(); pointIndex != range.end(); ++pointIndex) {
                double bestSq = 0.0;
                if (bvh.nearest(points[pointIndex], &bestSq))
                    perPointDist[pointIndex] = std::sqrt(std::max(0.0, bestSq));
            }
        });

    std::vector<double> distances;
    distances.reserve(points.size());
    for (const double dist : perPointDist) {
        if (dist < 0.0)
            ++stats.unresolved;
        else
            distances.push_back(dist);
    }

    const DistanceSummary forward = summarizeDistances(distances);
    stats.samples = forward.samples;
    stats.mean = forward.mean;
    stats.rms = forward.rms;
    stats.p50 = forward.p50;
    stats.p95 = forward.p95;
    stats.p99 = forward.p99;
    stats.max = forward.max;
    if (stats.diag > 1e-20) {
        const double pctScale = 100.0 / stats.diag;
        stats.rmsPctDiag = stats.rms * pctScale;
        stats.p95PctDiag = stats.p95 * pctScale;
        stats.p99PctDiag = stats.p99 * pctScale;
        stats.maxPctDiag = stats.max * pctScale;
    }
    return stats;
}

// Nearest point on the surface for every input point.  The deviation block only
// needs distances, but the SubD limit fit (#106) needs the *places*: the target a
// control vertex is pulled towards is exactly the closest point of the reference
// high-poly.  Sharing SurfaceBvh here is what keeps the fit and the reported
// deviation describing the same surface - two BVHs would be two references.
bool projectToSurface(const std::vector<Vector3>& points,
    const std::vector<Vector3>& surfaceVertices,
    const std::vector<std::vector<size_t>>& surfaceFaces,
    std::vector<Vector3>* outPoints,
    std::vector<double>* outDistances,
    std::vector<Vector3>* outNormals)
{
    if (nullptr == outPoints)
        return false;
    outPoints->assign(points.size(), Vector3());
    if (nullptr != outDistances)
        outDistances->assign(points.size(), std::numeric_limits<double>::infinity());
    if (nullptr != outNormals)
        outNormals->assign(points.size(), Vector3());
    if (points.empty())
        return false;

    SurfaceBvh bvh;
    if (!bvh.build(surfaceVertices, surfaceFaces))
        return false;

    const std::vector<TriRef>& triangles = bvh.triangles();
    std::vector<Vector3> nearest(points.size());
    std::vector<Vector3> nearestNormals(points.size());
    std::vector<double> nearestSq(points.size(), -1.0);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, points.size()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t pointIndex = range.begin(); pointIndex != range.end(); ++pointIndex) {
                double bestSq = 0.0;
                size_t triIndex = 0;
                if (!bvh.nearest(points[pointIndex], &bestSq, &triIndex))
                    continue;
                const TriRef& tri = triangles[triIndex];
                Vector3 closest;
                const double sq = closestPointOnTriangleSq(points[pointIndex],
                    surfaceVertices[tri.v0], surfaceVertices[tri.v1], surfaceVertices[tri.v2], &closest);
                nearest[pointIndex] = closest;
                nearestNormals[pointIndex] = Vector3::normal(
                    surfaceVertices[tri.v0], surfaceVertices[tri.v1], surfaceVertices[tri.v2]);
                nearestSq[pointIndex] = sq;
            }
        });

    bool anyResolved = false;
    for (size_t index = 0; index < points.size(); ++index) {
        if (nearestSq[index] < 0.0)
            continue;
        (*outPoints)[index] = nearest[index];
        if (nullptr != outDistances)
            (*outDistances)[index] = std::sqrt(std::max(0.0, nearestSq[index]));
        if (nullptr != outNormals)
            (*outNormals)[index] = nearestNormals[index];
        anyResolved = true;
    }
    return anyResolved;
}

std::vector<double> measureDeviationPerPoint(const std::vector<Vector3>& points,
    const std::vector<Vector3>& surfaceVertices,
    const std::vector<std::vector<size_t>>& surfaceFaces)
{
    std::vector<double> perPoint(points.size(), -1.0);
    if (points.empty() || surfaceFaces.empty() || surfaceVertices.empty())
        return perPoint;

    SurfaceBvh bvh;
    if (!bvh.build(surfaceVertices, surfaceFaces))
        return perPoint;

    tbb::parallel_for(tbb::blocked_range<size_t>(0, points.size()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t pointIndex = range.begin(); pointIndex != range.end(); ++pointIndex) {
                double bestSq = 0.0;
                if (bvh.nearest(points[pointIndex], &bestSq))
                    perPoint[pointIndex] = std::sqrt(std::max(0.0, bestSq));
            }
        });
    return perPoint;
}

DeviationStats measureSurfaceDeviation(const std::vector<Vector3>& outputVertices,
    const std::vector<std::vector<size_t>>& outputFaces,
    const std::vector<Vector3>& inputVertices,
    const std::vector<std::vector<size_t>>& inputFaces)
{
    DeviationStats stats;
    if (outputVertices.empty() || outputFaces.empty() || inputVertices.empty() || inputFaces.empty())
        return stats;

    SurfaceBvh inputBvh;
    SurfaceBvh outputBvh;
    if (!inputBvh.build(inputVertices, inputFaces) || !outputBvh.build(outputVertices, outputFaces))
        return stats;
    stats.diag = inputBvh.diagonal();

    const std::vector<Vector3> outNormals = computeVertexNormals(outputVertices, outputFaces);
    const auto& inputTris = inputBvh.triangles();

    // Forward: output vertices -> input surface (distance + normal deviation)
    std::vector<double> forwardDist(outputVertices.size(), -1.0);
    std::vector<double> normalAngles(outputVertices.size(), -1.0);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, outputVertices.size()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t i = range.begin(); i != range.end(); ++i) {
                double bestSq = 0.0;
                size_t triIdx = 0;
                if (inputBvh.nearest(outputVertices[i], &bestSq, &triIdx)) {
                    forwardDist[i] = std::sqrt(std::max(0.0, bestSq));
                    const Vector3& nOut = outNormals[i];
                    const Vector3& nIn = inputTris[triIdx].normal;
                    if (!nOut.isZero() && !nIn.isZero()) {
                        const double cosA = std::clamp(Vector3::dotProduct(nOut, nIn), -1.0, 1.0);
                        normalAngles[i] = std::acos(cosA) * 180.0 / std::numbers::pi;
                    }
                }
            }
        });

    std::vector<double> validForward;
    validForward.reserve(outputVertices.size());
    std::vector<double> validNormals;
    validNormals.reserve(outputVertices.size());
    for (size_t i = 0; i < outputVertices.size(); ++i) {
        if (forwardDist[i] < 0.0)
            ++stats.unresolved;
        else
            validForward.push_back(forwardDist[i]);
        if (normalAngles[i] >= 0.0)
            validNormals.push_back(normalAngles[i]);
    }
    const DistanceSummary forward = summarizeDistances(validForward);
    stats.samples = forward.samples;
    stats.mean = forward.mean;
    stats.rms = forward.rms;
    stats.p50 = forward.p50;
    stats.p95 = forward.p95;
    stats.p99 = forward.p99;
    stats.max = forward.max;

    if (!validNormals.empty()) {
        std::sort(validNormals.begin(), validNormals.end());
        stats.haveNormalDeviation = true;
        stats.normalP50Deg = percentileAt(validNormals, 0.50);
        stats.normalP95Deg = percentileAt(validNormals, 0.95);
    }

    // Reverse: input vertices + input triangle centroids -> output surface
    std::vector<Vector3> reversePoints;
    reversePoints.reserve(inputVertices.size() + inputTris.size());
    reversePoints.insert(reversePoints.end(), inputVertices.begin(), inputVertices.end());
    for (const TriRef& tri : inputTris)
        reversePoints.push_back(tri.centroid);

    std::vector<double> reverseDist(reversePoints.size(), -1.0);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, reversePoints.size()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t i = range.begin(); i != range.end(); ++i) {
                double bestSq = 0.0;
                if (outputBvh.nearest(reversePoints[i], &bestSq))
                    reverseDist[i] = std::sqrt(std::max(0.0, bestSq));
            }
        });

    std::vector<double> validReverse;
    validReverse.reserve(reversePoints.size());
    for (const double d : reverseDist) {
        if (d >= 0.0)
            validReverse.push_back(d);
    }
    const DistanceSummary reverse = summarizeDistances(validReverse);
    if (reverse.samples > 0) {
        stats.haveBidirectional = true;
        stats.reverseSamples = reverse.samples;
        stats.reverseMean = reverse.mean;
        stats.reverseRms = reverse.rms;
        stats.reverseP95 = reverse.p95;
        stats.reverseP99 = reverse.p99;
        stats.reverseMax = reverse.max;
        stats.symmetricRms = std::sqrt(0.5 * (stats.rms * stats.rms + stats.reverseRms * stats.reverseRms));
        stats.hausdorff = std::max(stats.max, stats.reverseMax);
    }

    if (stats.diag > 1e-20) {
        const double pctScale = 100.0 / stats.diag;
        stats.rmsPctDiag = stats.rms * pctScale;
        stats.p95PctDiag = stats.p95 * pctScale;
        stats.p99PctDiag = stats.p99 * pctScale;
        stats.maxPctDiag = stats.max * pctScale;
        if (stats.haveBidirectional) {
            stats.symmetricRmsPctDiag = stats.symmetricRms * pctScale;
            stats.hausdorffPctDiag = stats.hausdorff * pctScale;
        }
    }

    double inVol = 0.0;
    double outVol = 0.0;
    if (computeClosedSignedVolume(inputVertices, inputFaces, &inVol)
        && computeClosedSignedVolume(outputVertices, outputFaces, &outVol)) {
        stats.haveVolume = true;
        stats.inputVolume = inVol;
        stats.outputVolume = outVol;
        stats.volumeErrorPct = 100.0 * std::fabs(outVol - inVol) / inVol;
    }

    // Level-1 Catmull-Clark subdivision vertex deviation against inputBvh.
    if (!outputFaces.empty() && outputFaces.size() <= 100000 && !outputVertices.empty()) {
        std::vector<Vector3> facePoints(outputFaces.size());
        for (size_t f = 0; f < outputFaces.size(); ++f) {
            const auto& face = outputFaces[f];
            if (face.empty())
                continue;
            Vector3 sum;
            size_t cnt = 0;
            for (const size_t vi : face) {
                if (vi < outputVertices.size()) {
                    sum += outputVertices[vi];
                    ++cnt;
                }
            }
            if (cnt > 0)
                facePoints[f] = sum * (1.0 / static_cast<double>(cnt));
        }

        struct SubdEdge {
            size_t u = 0;
            size_t v = 0;
            size_t f0 = 0;
            size_t f1 = 0;
            size_t count = 0;
        };
        std::vector<std::pair<uint64_t, size_t>> rawEdges;
        rawEdges.reserve(outputFaces.size() * 4);
        for (size_t f = 0; f < outputFaces.size(); ++f) {
            const auto& face = outputFaces[f];
            for (size_t k = 0; k < face.size(); ++k) {
                const size_t a = face[k];
                const size_t b = face[(k + 1) % face.size()];
                if (a >= outputVertices.size() || b >= outputVertices.size() || a == b)
                    continue;
                const uint64_t key = (static_cast<uint64_t>(std::min(a, b)) << 32)
                    | static_cast<uint64_t>(std::max(a, b));
                rawEdges.emplace_back(key, f);
            }
        }
        std::sort(rawEdges.begin(), rawEdges.end());

        std::vector<Vector3> subdPoints;
        subdPoints.reserve(outputVertices.size() + outputFaces.size() + rawEdges.size() / 2);
        subdPoints.insert(subdPoints.end(), facePoints.begin(), facePoints.end());

        std::vector<Vector3> edgeFaceSum(outputVertices.size());
        std::vector<Vector3> edgeMidSum(outputVertices.size());
        std::vector<size_t> edgeCount(outputVertices.size(), 0);
        std::vector<Vector3> boundaryNbrSum(outputVertices.size());
        std::vector<size_t> boundaryCount(outputVertices.size(), 0);
        std::vector<uint8_t> isNonManifold(outputVertices.size(), 0);

        for (size_t i = 0; i < rawEdges.size();) {
            size_t j = i + 1;
            while (j < rawEdges.size() && rawEdges[j].first == rawEdges[i].first)
                ++j;
            const size_t u = static_cast<size_t>(rawEdges[i].first >> 32);
            const size_t v = static_cast<size_t>(rawEdges[i].first & 0xffffffffu);
            const Vector3 mid = (outputVertices[u] + outputVertices[v]) * 0.5;
            const size_t mult = j - i;
            if (mult == 2) {
                const size_t f0 = rawEdges[i].second;
                const size_t f1 = rawEdges[i + 1].second;
                subdPoints.push_back((outputVertices[u] + outputVertices[v] + facePoints[f0] + facePoints[f1]) * 0.25);
                const Vector3 fpAvg = (facePoints[f0] + facePoints[f1]) * 0.5;
                edgeFaceSum[u] += fpAvg;
                edgeFaceSum[v] += fpAvg;
                edgeMidSum[u] += mid;
                edgeMidSum[v] += mid;
                ++edgeCount[u];
                ++edgeCount[v];
            } else {
                subdPoints.push_back(mid);
                if (mult == 1) {
                    boundaryNbrSum[u] += outputVertices[v];
                    boundaryNbrSum[v] += outputVertices[u];
                    ++boundaryCount[u];
                    ++boundaryCount[v];
                } else if (mult > 2) {
                    // Three or more faces on one edge: no single-ring Catmull-Clark
                    // rule applies, and the face averages belong to faces on both
                    // sides of the fold.  Mark the endpoints so the vertex pass
                    // leaves them where they are instead of pulling them towards
                    // the average of every incident face.
                    isNonManifold[u] = 1;
                    isNonManifold[v] = 1;
                }
                if (mult <= 2) {
                    ++edgeCount[u];
                    ++edgeCount[v];
                }
            }
            i = j;
        }

        for (size_t v = 0; v < outputVertices.size(); ++v) {
            if (isNonManifold[v]) {
                subdPoints.push_back(outputVertices[v]);
            } else if (boundaryCount[v] == 2) {
                subdPoints.push_back((outputVertices[v] * 6.0 + boundaryNbrSum[v]) * (1.0 / 8.0));
            } else if (boundaryCount[v] == 0 && edgeCount[v] >= 3) {
                const double n = static_cast<double>(edgeCount[v]);
                const Vector3 fAvg = edgeFaceSum[v] * (1.0 / n);
                const Vector3 rAvg = edgeMidSum[v] * (1.0 / n);
                subdPoints.push_back((fAvg + rAvg * 2.0 + outputVertices[v] * (n - 3.0)) * (1.0 / n));
            } else {
                subdPoints.push_back(outputVertices[v]);
            }
        }

        std::vector<double> subdDist(subdPoints.size(), -1.0);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, subdPoints.size()),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t i = range.begin(); i != range.end(); ++i) {
                    double bestSq = 0.0;
                    if (inputBvh.nearest(subdPoints[i], &bestSq))
                        subdDist[i] = std::sqrt(std::max(0.0, bestSq));
                }
            });
        std::vector<double> validSubd;
        validSubd.reserve(subdPoints.size());
        for (const double d : subdDist) {
            if (d >= 0.0)
                validSubd.push_back(d);
        }
        const DistanceSummary subdSum = summarizeDistances(validSubd);
        if (subdSum.samples > 0) {
            stats.haveSubd1Deviation = true;
            stats.subd1Rms = subdSum.rms;
            stats.subd1Max = subdSum.max;
            if (stats.diag > 1e-20) {
                const double pctScale = 100.0 / stats.diag;
                stats.subd1RmsPctDiag = stats.subd1Rms * pctScale;
                stats.subd1MaxPctDiag = stats.subd1Max * pctScale;
            }
        }
    }

    return stats;
}

}
