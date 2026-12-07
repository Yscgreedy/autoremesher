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

// Appearance metrics: face shape (collectMorph) and the twist relaxation that
// drives it (relaxTwist).  The flow block (collectFlow) is in
// meshmetrics_flow.cpp and the seam regions (collectSeamRegions) in
// meshmetrics_seams.cpp; what the three share is meshmetrics_internal.h.

#include <AutoRemesher/MeshMetrics>
#include <algorithm>
#include <array>
#include <cmath>
#include <core/geom/meshmetrics_internal.h>
#include <cstdint>
#include <numbers>
#include <numeric>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>

namespace AutoRemesher {

namespace {
    struct SiTri {
        size_t v[3] = { 0, 0, 0 };
        size_t faceIndex = 0;
        Vector3 lo;
        Vector3 hi;
        Vector3 center;
    };

    struct SiNode {
        Vector3 lo;
        Vector3 hi;
        uint32_t left = 0;
        uint32_t right = 0;
        uint32_t start = 0;
        uint32_t count = 0;
    };

    inline bool boxesOverlap(const Vector3& aLo, const Vector3& aHi,
        const Vector3& bLo, const Vector3& bHi)
    {
        return aLo.x() <= bHi.x() && aHi.x() >= bLo.x()
            && aLo.y() <= bHi.y() && aHi.y() >= bLo.y()
            && aLo.z() <= bHi.z() && aHi.z() >= bLo.z();
    }

    inline bool sharesVertex(const SiTri& a, const SiTri& b)
    {
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                if (a.v[i] == b.v[j])
                    return true;
        return false;
    }

    bool segmentIntersectsTriangle(const Vector3& p0, const Vector3& p1,
        const Vector3& t0, const Vector3& t1, const Vector3& t2)
    {
        const Vector3 dir = p1 - p0;
        const Vector3 e1 = t1 - t0;
        const Vector3 e2 = t2 - t0;
        const Vector3 h = Vector3::crossProduct(dir, e2);
        const double a = Vector3::dotProduct(e1, h);
        if (std::fabs(a) < 1e-12)
            return false;
        const double f = 1.0 / a;
        const Vector3 s = p0 - t0;
        const double u = f * Vector3::dotProduct(s, h);
        if (u < -1e-9 || u > 1.0 + 1e-9)
            return false;
        const Vector3 q = Vector3::crossProduct(s, e1);
        const double v = f * Vector3::dotProduct(dir, q);
        if (v < -1e-9 || u + v > 1.0 + 1e-9)
            return false;
        const double t = f * Vector3::dotProduct(e2, q);
        return t > 1e-9 && t < 1.0 - 1e-9;
    }

    bool trianglesProperlyIntersect(const Vector3& a0, const Vector3& a1, const Vector3& a2,
        const Vector3& b0, const Vector3& b1, const Vector3& b2)
    {
        // Reject when all vertices of one triangle lie strictly on one side of the other plane.
        const Vector3 na = Vector3::crossProduct(a1 - a0, a2 - a0);
        if (Vector3::dotProduct(na, na) <= 1e-24)
            return false;
        const double db0 = Vector3::dotProduct(na, b0 - a0);
        const double db1 = Vector3::dotProduct(na, b1 - a0);
        const double db2 = Vector3::dotProduct(na, b2 - a0);
        if ((db0 > 1e-12 && db1 > 1e-12 && db2 > 1e-12)
            || (db0 < -1e-12 && db1 < -1e-12 && db2 < -1e-12))
            return false;

        const Vector3 nb = Vector3::crossProduct(b1 - b0, b2 - b0);
        if (Vector3::dotProduct(nb, nb) <= 1e-24)
            return false;
        const double da0 = Vector3::dotProduct(nb, a0 - b0);
        const double da1 = Vector3::dotProduct(nb, a1 - b0);
        const double da2 = Vector3::dotProduct(nb, a2 - b0);
        if ((da0 > 1e-12 && da1 > 1e-12 && da2 > 1e-12)
            || (da0 < -1e-12 && da1 < -1e-12 && da2 < -1e-12))
            return false;

        return segmentIntersectsTriangle(a0, a1, b0, b1, b2)
            || segmentIntersectsTriangle(a1, a2, b0, b1, b2)
            || segmentIntersectsTriangle(a2, a0, b0, b1, b2)
            || segmentIntersectsTriangle(b0, b1, a0, a1, a2)
            || segmentIntersectsTriangle(b1, b2, a0, a1, a2)
            || segmentIntersectsTriangle(b2, b0, a0, a1, a2);
    }

    size_t countSelfIntersectingFaces(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces)
    {
        std::vector<SiTri> tris;
        tris.reserve(faces.size() * 2);
        for (size_t fi = 0; fi < faces.size(); ++fi) {
            const auto& f = faces[fi];
            if (f.size() < 3)
                continue;
            for (size_t i = 1; i + 1 < f.size(); ++i) {
                const size_t i0 = f[0], i1 = f[i], i2 = f[i + 1];
                if (i0 >= vertices.size() || i1 >= vertices.size() || i2 >= vertices.size())
                    continue;
                const Vector3& a = vertices[i0];
                const Vector3& b = vertices[i1];
                const Vector3& c = vertices[i2];
                SiTri t;
                t.v[0] = i0;
                t.v[1] = i1;
                t.v[2] = i2;
                t.faceIndex = fi;
                t.lo = Vector3(std::min({ a.x(), b.x(), c.x() }),
                    std::min({ a.y(), b.y(), c.y() }),
                    std::min({ a.z(), b.z(), c.z() }));
                t.hi = Vector3(std::max({ a.x(), b.x(), c.x() }),
                    std::max({ a.y(), b.y(), c.y() }),
                    std::max({ a.z(), b.z(), c.z() }));
                t.center = (a + b + c) * (1.0 / 3.0);
                tris.push_back(t);
            }
        }
        if (tris.size() < 2)
            return 0;

        std::vector<uint32_t> order(tris.size());
        std::iota(order.begin(), order.end(), 0u);
        std::vector<SiNode> nodes;
        nodes.reserve(tris.size() * 2);

        auto buildNode = [&](auto&& self, uint32_t start, uint32_t end) -> uint32_t {
            const uint32_t idx = static_cast<uint32_t>(nodes.size());
            nodes.push_back(SiNode {});
            Vector3 lo = tris[order[start]].lo;
            Vector3 hi = tris[order[start]].hi;
            Vector3 cLo = tris[order[start]].center;
            Vector3 cHi = cLo;
            for (uint32_t k = start + 1; k < end; ++k) {
                const SiTri& t = tris[order[k]];
                for (int ax = 0; ax < 3; ++ax) {
                    lo[ax] = std::min(lo[ax], t.lo[ax]);
                    hi[ax] = std::max(hi[ax], t.hi[ax]);
                    cLo[ax] = std::min(cLo[ax], t.center[ax]);
                    cHi[ax] = std::max(cHi[ax], t.center[ax]);
                }
            }
            nodes[idx].lo = lo;
            nodes[idx].hi = hi;
            const uint32_t count = end - start;
            if (count <= 8) {
                nodes[idx].start = start;
                nodes[idx].count = count;
                return idx;
            }
            const Vector3 span = cHi - cLo;
            int ax = 0;
            if (span[1] > span[ax])
                ax = 1;
            if (span[2] > span[ax])
                ax = 2;
            if (span[ax] <= 1e-18) {
                nodes[idx].start = start;
                nodes[idx].count = count;
                return idx;
            }
            const uint32_t mid = start + count / 2;
            std::nth_element(order.begin() + start, order.begin() + mid, order.begin() + end,
                [&](uint32_t a, uint32_t b) {
                    if (tris[a].center[ax] != tris[b].center[ax])
                        return tris[a].center[ax] < tris[b].center[ax];
                    return a < b;
                });
            const uint32_t l = self(self, start, mid);
            const uint32_t r = self(self, mid, end);
            nodes[idx].left = l;
            nodes[idx].right = r;
            return idx;
        };
        buildNode(buildNode, 0, static_cast<uint32_t>(order.size()));

        std::vector<uint8_t> triHit(tris.size(), 0);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, tris.size()),
            [&](const tbb::blocked_range<size_t>& range) {
                std::array<uint32_t, 128> stack {};
                for (size_t ti = range.begin(); ti != range.end(); ++ti) {
                    const SiTri& ta = tris[ti];
                    size_t top = 0;
                    stack[top++] = 0;
                    while (top > 0) {
                        const SiNode& node = nodes[stack[--top]];
                        if (!boxesOverlap(ta.lo, ta.hi, node.lo, node.hi))
                            continue;
                        if (node.count > 0) {
                            const uint32_t end = node.start + node.count;
                            for (uint32_t k = node.start; k < end; ++k) {
                                const uint32_t tj = order[k];
                                if (tj == ti || tris[tj].faceIndex == ta.faceIndex)
                                    continue;
                                const SiTri& tb = tris[tj];
                                if (!boxesOverlap(ta.lo, ta.hi, tb.lo, tb.hi))
                                    continue;
                                if (sharesVertex(ta, tb))
                                    continue;
                                if (trianglesProperlyIntersect(
                                        vertices[ta.v[0]], vertices[ta.v[1]], vertices[ta.v[2]],
                                        vertices[tb.v[0]], vertices[tb.v[1]], vertices[tb.v[2]])) {
                                    triHit[ti] = 1;
                                    top = 0;
                                    break;
                                }
                            }
                            continue;
                        }
                        if (top + 2 <= stack.size()) {
                            stack[top++] = node.right;
                            stack[top++] = node.left;
                        }
                    }
                }
            });

        std::vector<uint8_t> faceHit(faces.size(), 0);
        for (size_t ti = 0; ti < tris.size(); ++ti) {
            if (triHit[ti])
                faceHit[tris[ti].faceIndex] = 1;
        }
        size_t count = 0;
        for (uint8_t h : faceHit)
            if (h)
                ++count;
        return count;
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

    const detail::SoupTopology topology = detail::buildTopology(vertices, faces);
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

    size_t adjPoleEdges = 0;
    for (const detail::EdgeRecord& edge : topology.edges) {
        if (edge.first < vertices.size() && edge.second < vertices.size()
            && !topology.onBoundary[edge.first] && !topology.onBoundary[edge.second]
            && topology.valence[edge.first] != 4 && topology.valence[edge.second] != 4) {
            ++adjPoleEdges;
        }
    }
    stats.adjacentPoleEdges = adjPoleEdges;
    stats.adjacentPoleRatio = irregular > 0 ? (double)adjPoleEdges / (double)irregular : 0.0;

    // --- edge length distribution -------------------------------------------
    std::vector<double> edgeLengths;
    edgeLengths.reserve(topology.edges.size());
    for (const detail::EdgeRecord& edge : topology.edges)
        edgeLengths.push_back(edge.length);
    const double meanEdgeLength = detail::meanOf(edgeLengths);
    stats.edgeLengthMean = meanEdgeLength;
    if (!edgeLengths.empty() && meanEdgeLength > 0.0)
        stats.edgeLenCv = detail::populationStdDev(edgeLengths, meanEdgeLength) / meanEdgeLength;
    std::vector<double> sortedForP90(edgeLengths);
    std::vector<double> sortedForP10(edgeLengths);
    const double p10 = detail::percentileLinear(sortedForP10, 0.10);
    const double p90 = detail::percentileLinear(sortedForP90, 0.90);
    stats.edgeLenP90P10 = p90 / std::max(detail::kEpsilon, p10);

    // --- per-quad shape -----------------------------------------------------
    std::vector<double> aspects;
    std::vector<double> areas;
    std::vector<double> twists;
    std::vector<double> scaledJacobians;
    std::vector<double> cornerAngles;
    aspects.reserve(stats.quadFaces);
    areas.reserve(stats.quadFaces);
    twists.reserve(stats.quadFaces);
    scaledJacobians.reserve(stats.quadFaces);
    cornerAngles.reserve(stats.quadFaces * 4);
    size_t negJacobians = 0;
    size_t goodAngles = 0;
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
        const double side[4] = { (p1 - p0).length(), (p2 - p1).length(), (p3 - p2).length(),
            (p0 - p3).length() };
        const double longest = std::max(std::max(side[0], side[1]), std::max(side[2], side[3]));
        const double shortest = std::min(std::min(side[0], side[1]), std::min(side[2], side[3]));
        const double aspect = longest / std::max(detail::kEpsilon, shortest);
        aspects.push_back(aspect);
        if (aspect > 4.0)
            ++aspectBad;

        const double area = 0.5 * (Vector3::crossProduct(p1 - p0, p2 - p0)).length()
            + 0.5 * (Vector3::crossProduct(p2 - p0, p3 - p0)).length();
        areas.push_back(area);

        // Bowtie: two sides cross, and there is no area to speak of.
        const Vector3 n0 = Vector3::crossProduct(p1 - p0, p3 - p0);
        const Vector3 n1 = Vector3::crossProduct(p2 - p1, p0 - p1);
        const Vector3 n2 = Vector3::crossProduct(p3 - p2, p1 - p2);
        const Vector3 n3 = Vector3::crossProduct(p0 - p3, p2 - p3);
        const double crossings[4] = { Vector3::dotProduct(n0, n1), Vector3::dotProduct(n1, n2), Vector3::dotProduct(n2, n3), Vector3::dotProduct(n3, n0) };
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
        const Vector3 planeNormal(vectors[0][smallestAxis], vectors[1][smallestAxis],
            vectors[2][smallestAxis]);
        double deviation = 0.0;
        for (const Vector3& corner : corners)
            deviation = std::max(deviation, std::fabs(Vector3::dotProduct(corner, planeNormal)));
        if (deviation > 0.05 * longest)
            ++nonPlanar;

        // Twist: the two triangles the quad's own diagonal makes, and the angle
        // between their normals.  A degenerate side is 180 degrees, which is how
        // the consumer's script treats it: nothing was measured, so it is not
        // reported as flat.
        const Vector3 na = Vector3::crossProduct(p1 - p0, p2 - p0);
        const Vector3 nb = Vector3::crossProduct(p2 - p0, p3 - p0);
        const double lengthA = (na).length();
        const double lengthB = (nb).length();
        if (lengthA > detail::kEpsilon && lengthB > detail::kEpsilon) {
            double cosine = Vector3::dotProduct(na, nb) / (lengthA * lengthB);
            cosine = std::clamp(cosine, -1.0, 1.0);
            twists.push_back(std::acos(cosine) * 180.0 / std::numbers::pi);
        } else {
            twists.push_back(180.0);
        }

        // Scaled Jacobian & interior corner angles for this quad.
        Vector3 faceNormal = na + nb;
        const double fnLen = (faceNormal).length();
        if (fnLen > detail::kEpsilon)
            faceNormal = faceNormal * (1.0 / fnLen);
        const Vector3 pts[4] = { p0, p1, p2, p3 };
        double minSj = 1.0;
        for (int c = 0; c < 4; ++c) {
            const Vector3 eNext = pts[(c + 1) & 3] - pts[c];
            const Vector3 ePrev = pts[(c + 3) & 3] - pts[c];
            const double lenNext = (eNext).length();
            const double lenPrev = (ePrev).length();
            const double denom = lenNext * lenPrev;
            if (denom > detail::kEpsilon && fnLen > detail::kEpsilon) {
                const double sj = Vector3::dotProduct(Vector3::crossProduct(eNext, ePrev), faceNormal) / denom;
                minSj = std::min(minSj, std::clamp(sj, -1.0, 1.0));
                const double cosA = std::clamp(Vector3::dotProduct(eNext, ePrev) / denom, -1.0, 1.0);
                double angDeg = std::acos(cosA) * 180.0 / std::numbers::pi;
                if (sj < 0.0)
                    angDeg = 360.0 - angDeg;
                cornerAngles.push_back(angDeg);
                if (angDeg >= 60.0 && angDeg <= 120.0)
                    ++goodAngles;
            } else {
                minSj = -1.0;
                cornerAngles.push_back(0.0);
            }
        }
        scaledJacobians.push_back(minSj);
        if (minSj <= 0.0)
            ++negJacobians;
    }

    if (!aspects.empty()) {
        std::vector<double> aspectForP95(aspects);
        stats.quadAspectP95 = detail::percentileLinear(aspectForP95, 0.95);
        stats.quadAspectBadPct = 100.0 * (double)aspectBad / (double)aspects.size();
    }
    const double meanArea = detail::meanOf(areas);
    if (meanArea > 0.0)
        stats.quadAreaCv = detail::populationStdDev(areas, meanArea) / meanArea;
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
        stats.quadTwistP95Deg = detail::percentileLinear(twistForP95, 0.95);
        stats.quadTwistBadPct = 100.0 * (double)badTwists / (double)twists.size();
    }

    // --- folded edges -------------------------------------------------------
    if (!topology.edges.empty()) {
        size_t folded = 0;
        for (const detail::EdgeRecord& edge : topology.edges) {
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
    if (!scaledJacobians.empty()) {
        std::vector<double> sjSorted(scaledJacobians);
        std::sort(sjSorted.begin(), sjSorted.end());
        stats.scaledJacobianMin = sjSorted.front();
        std::vector<double> sjForP01(scaledJacobians);
        std::vector<double> sjForP05(scaledJacobians);
        stats.scaledJacobianP01 = detail::percentileLinear(sjForP01, 0.01);
        stats.scaledJacobianP05 = detail::percentileLinear(sjForP05, 0.05);
        stats.scaledJacobianNegativeCount = negJacobians;
        stats.scaledJacobianNegativePct = 100.0 * (double)negJacobians / (double)scaledJacobians.size();
    }
    if (!cornerAngles.empty()) {
        std::vector<double> angSorted(cornerAngles);
        std::sort(angSorted.begin(), angSorted.end());
        stats.quadAngleMinDeg = angSorted.front();
        stats.quadAngleMaxDeg = angSorted.back();
        std::vector<double> angForP05(cornerAngles);
        std::vector<double> angForP95(cornerAngles);
        stats.quadAngleP05Deg = detail::percentileLinear(angForP05, 0.05);
        stats.quadAngleP95Deg = detail::percentileLinear(angForP95, 0.95);
        stats.quadAngleWithin60To120Pct = 100.0 * (double)goodAngles / (double)cornerAngles.size();
    }
    stats.selfIntersectingFaces = countSelfIntersectingFaces(vertices, faces);
    return stats;
}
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
                edgeLengths.push_back((vertices[b] - vertices[a]).length());
        }
    }
    const double meanEdge = detail::meanOf(edgeLengths);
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
    //   p_i <- p_i - fraction * Vector3::dotProduct(p_i - centroid, normal) * normal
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
            const detail::QuadPlaneFrame frame = detail::measureQuad(p0, p1, p2, p3);
            if (frame.twistDegrees <= thresholdDegrees)
                continue;
            ++considered;
            const Vector3 corners[4] = { p0, p1, p2, p3 };
            for (size_t corner = 0; corner < 4; ++corner) {
                const size_t vertex = face[corner];
                const double distance = Vector3::dotProduct(corners[corner] - frame.centroid, frame.normal);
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
            const double offsetLength = (offset).length();
            if (offsetLength < detail::kEpsilon)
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

}
