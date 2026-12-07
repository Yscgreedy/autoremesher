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

// Appearance and flow metrics: face shape (collectMorph), the twist relaxation
// that drives them (relaxTwist) and the flow alignment / ring closure numbers
// (collectFlow).  collectSeamRegions() lives in meshmetrics_seams.cpp; what the
// two share is meshmetrics_internal.h.

#include <AutoRemesher/MeshMetrics>
#include <algorithm>
#include <array>
#include <cmath>
#include <core/geom/meshmetrics_internal.h>
#include <cstdint>
#include <limits>
#include <numbers>
#include <numeric>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <unordered_map>
#include <utility>

namespace AutoRemesher {

namespace {
    // The crease mask cannot resolve a dihedral narrower than 1 degree or wider than
    // 179.  Keeping the clamp in one place means the threshold that is applied and
    // the threshold the report echoes cannot drift apart.
    double clampFeatureDegrees(double value)
    {
        return std::clamp(value, 1.0, 179.0);
    }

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
        detail::DisjointSets sets(stepCount);
        std::vector<size_t> sharedEdges(stepCount, 0);
        std::unordered_map<detail::EdgeKey, std::vector<size_t>, detail::EdgeKeyHash> edgeOwners;
        edgeOwners.reserve(stepCount * 2);
        for (size_t index = 0; index < quadFaces.size(); ++index) {
            const std::vector<size_t>& face = faces[quadFaces[index]];
            const detail::EdgeKey first = detail::makeEdgeKey(face[0], face[1]);
            const detail::EdgeKey second = detail::makeEdgeKey(face[1], face[2]);
            const detail::EdgeKey third = detail::makeEdgeKey(face[2], face[3]);
            const detail::EdgeKey fourth = detail::makeEdgeKey(face[3], face[0]);
            edgeOwners[first].push_back(index * 2 + 0);
            edgeOwners[third].push_back(index * 2 + 0);
            edgeOwners[second].push_back(index * 2 + 1);
            edgeOwners[fourth].push_back(index * 2 + 1);
        }
        for (const auto& [edgeKey, members] : edgeOwners) {
            (void)edgeKey;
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
        std::vector<uint8_t> faceInSpiralRing(quadFaces.size(), 0);
        std::vector<double> ringLengths;
        ringLengths.reserve(rings.size());
        for (const auto& [ringRoot, members] : rings) {
            (void)ringRoot;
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
            const size_t spiralThreshold = std::max<size_t>(64,
                static_cast<size_t>(6.0 * std::sqrt((double)quadFaces.size())));
            bool isSpiral = members.size() > spiralThreshold;
            if (!isSpiral) {
                // Detect self-crossing closed ring (visits the same quad along both directions).
                std::vector<size_t> qIds;
                qIds.reserve(members.size());
                for (size_t step : members)
                    qIds.push_back(step / 2);
                std::sort(qIds.begin(), qIds.end());
                if (std::adjacent_find(qIds.begin(), qIds.end()) != qIds.end())
                    isSpiral = true;
            }
            if (isSpiral) {
                ++stats.spiralRings;
                for (size_t step : members)
                    faceInSpiralRing[step / 2] = 1;
            }
        }
        size_t closedFaces = 0;
        for (uint8_t flag : faceInClosedRing) {
            if (flag)
                ++closedFaces;
        }
        stats.facesInClosedRings = closedFaces;
        stats.ringClosedFacePct = 100.0 * (double)closedFaces / (double)quadFaces.size();
        size_t spiralFaces = 0;
        for (uint8_t flag : faceInSpiralRing) {
            if (flag)
                ++spiralFaces;
        }
        stats.spiralRingFacePct = 100.0 * (double)spiralFaces / (double)quadFaces.size();
        if (!ringLengths.empty()) {
            stats.ringLengthMax = (size_t)*std::max_element(ringLengths.begin(), ringLengths.end());
            std::vector<double> lengthsForMedian(ringLengths);
            stats.ringLengthMedian = (size_t)detail::percentileLinear(lengthsForMedian, 0.5);
        }
    }

    // --- crease coverage, false creases and edge flow: reference in, numbers out
    if (faces.empty() || referenceVertices.empty() || referenceFaces.empty())
        return stats;

    const detail::SoupTopology outputTopology = detail::buildTopology(vertices, faces);
    double meanEdgeLength = 0.0;
    if (!outputTopology.edges.empty()) {
        double sum = 0.0;
        for (const detail::EdgeRecord& edge : outputTopology.edges)
            sum += edge.length;
        meanEdgeLength = sum / (double)outputTopology.edges.size();
    }
    if (!(meanEdgeLength > 0.0))
        return stats;

    std::vector<std::vector<size_t>> referenceTriangles;
    detail::fanTriangulate(referenceFaces, &referenceTriangles);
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
        Vector3 normal = Vector3::crossProduct(b - a, c - a);
        const double len = (normal).length();
        triangleAreas[triangle] = 0.5 * len;
        if (len > detail::kEpsilon)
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
        const double len = (normal).length();
        if (len > detail::kEpsilon)
            normal = Vector3(normal.x() / len, normal.y() / len, normal.z() / len);
        else
            normal = Vector3();
    }

    // Reference creases: an edge whose dihedral angle is at least 35 degrees, or
    // an edge the reference surface ends at.  35 is the consumer's feature_deg.
    std::vector<Vector3> creaseMidpoints;
    std::vector<Vector3> creaseDirections;
    {
        struct ReferenceEdge {
            size_t firstTriangle = 0;
            size_t secondTriangle = (size_t)-1;
            size_t faceCount = 0;
            size_t first = 0;
            size_t second = 0;
        };
        std::unordered_map<detail::EdgeKey, size_t, detail::EdgeKeyHash> edgeIndex;
        std::vector<ReferenceEdge> referenceEdges;
        edgeIndex.reserve(referenceTriangles.size() * 3);
        referenceEdges.reserve(referenceTriangles.size() * 3);
        for (size_t triangle = 0; triangle < referenceTriangles.size(); ++triangle) {
            const std::vector<size_t>& corners = referenceTriangles[triangle];
            for (size_t corner = 0; corner < 3; ++corner) {
                const size_t a = corners[corner];
                const size_t b = corners[(corner + 1) % 3];
                const detail::EdgeKey key = detail::makeEdgeKey(a, b);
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
        const double featureDegrees = clampFeatureDegrees(featureDegreesInput);
        creaseMidpoints.reserve(referenceEdges.size() / 8 + 16);
        for (const ReferenceEdge& edge : referenceEdges) {
            bool crease = false;
            if (edge.faceCount < 2) {
                crease = true;
            } else {
                double cosine = Vector3::dotProduct(triangleNormals[edge.firstTriangle],
                    triangleNormals[edge.secondTriangle]);
                cosine = std::clamp(cosine, -1.0, 1.0);
                crease = std::acos(cosine) * 180.0 / std::numbers::pi >= featureDegrees;
            }
            if (!crease)
                continue;
            const Vector3& a = referenceVertices[edge.first];
            const Vector3& b = referenceVertices[edge.second];
            creaseMidpoints.push_back(Vector3((a.x() + b.x()) * 0.5, (a.y() + b.y()) * 0.5,
                (a.z() + b.z()) * 0.5));
            const Vector3 cDiff = b - a;
            const double cLen = (cDiff).length();
            creaseDirections.push_back(cLen > detail::kEpsilon ? cDiff * (1.0 / cLen) : Vector3());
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
        detail::PointGrid creaseGrid;
        creaseGrid.build(creaseMidpoints, tolerance);
        // Samples of the output edge set, the reference for the recall direction.
        const size_t edgeCount = outputTopology.edges.size();
        std::vector<Vector3> outputSamples(edgeCount * 3);
        std::vector<char> sampleCovered(edgeCount * 3, 0);
        const double positions[3] = { 0.17, 0.5, 0.83 };
        tbb::parallel_for(tbb::blocked_range<size_t>(0, edgeCount),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t e = range.begin(); e != range.end(); ++e) {
                    const detail::EdgeRecord& edge = outputTopology.edges[e];
                    const Vector3& a = vertices[edge.first];
                    const Vector3& b = vertices[edge.second];
                    for (size_t k = 0; k < 3; ++k) {
                        const double position = positions[k];
                        const Vector3 sample(a.x() + (b.x() - a.x()) * position,
                            a.y() + (b.y() - a.y()) * position,
                            a.z() + (b.z() - a.z()) * position);
                        outputSamples[3 * e + k] = sample;
                        if ((size_t)-1 != creaseGrid.nearest(sample, tolerance, nullptr))
                            sampleCovered[3 * e + k] = 1;
                    }
                }
            });
        const size_t samples = outputSamples.size();
        size_t covered = 0;
        for (const char hit : sampleCovered) {
            if (hit)
                ++covered;
        }
        if (samples > 0) {
            stats.haveCrease = true;
            // Report the threshold that was used, not the one that was asked for:
            // the clamp is invisible otherwise, and a caller that passed 179.5
            // would read back a number the crease mask never applied.
            stats.creaseFeatureDegrees = clampFeatureDegrees(featureDegreesInput);
            stats.creaseCoverageOutputToSourcePct = 100.0 * (double)covered / (double)samples;
        }
        // Recall: every source feature edge midpoint against the output's samples.
        const size_t featureEdges = creaseMidpoints.size();
        size_t featureEdgesCovered = 0;
        if (!outputSamples.empty()) {
            detail::PointGrid outputGrid;
            outputGrid.build(outputSamples, tolerance);
            std::vector<char> featureHit(featureEdges, 0);
            std::vector<double> featureAlignDeg(featureEdges, -1.0);
            tbb::parallel_for(tbb::blocked_range<size_t>(0, featureEdges),
                [&](const tbb::blocked_range<size_t>& range) {
                    for (size_t idx = range.begin(); idx != range.end(); ++idx) {
                        const size_t hitSample = outputGrid.nearest(creaseMidpoints[idx], tolerance, nullptr);
                        if ((size_t)-1 != hitSample) {
                            featureHit[idx] = 1;
                            const size_t outEdgeIdx = hitSample / 3;
                            if (outEdgeIdx < outputTopology.edges.size() && idx < creaseDirections.size()
                                && !creaseDirections[idx].isZero()) {
                                const detail::EdgeRecord& oe = outputTopology.edges[outEdgeIdx];
                                const Vector3 oDiff = vertices[oe.second] - vertices[oe.first];
                                const double oLen = (oDiff).length();
                                if (oLen > detail::kEpsilon) {
                                    const double cosA = std::clamp(
                                        std::fabs(Vector3::dotProduct(creaseDirections[idx], oDiff * (1.0 / oLen))),
                                        0.0, 1.0);
                                    featureAlignDeg[idx] = std::acos(cosA) * 180.0 / std::numbers::pi;
                                }
                            }
                        }
                    }
                });
            std::vector<double> validAlign;
            validAlign.reserve(featureEdges);
            size_t within15 = 0;
            for (size_t idx = 0; idx < featureEdges; ++idx) {
                if (featureHit[idx])
                    ++featureEdgesCovered;
                if (featureAlignDeg[idx] >= 0.0) {
                    validAlign.push_back(featureAlignDeg[idx]);
                    if (featureAlignDeg[idx] <= 15.0)
                        ++within15;
                }
            }
            if (!validAlign.empty()) {
                stats.haveCreaseAlign = true;
                std::vector<double> forP50(validAlign);
                std::vector<double> forP95(validAlign);
                stats.creaseAlignP50Deg = detail::percentileLinear(forP50, 0.50);
                stats.creaseAlignP95Deg = detail::percentileLinear(forP95, 0.95);
                stats.creaseAlignWithin15Pct = 100.0 * (double)within15 / (double)validAlign.size();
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
            std::unordered_map<detail::EdgeKey, size_t, detail::EdgeKeyHash> edgeUses;
            edgeUses.reserve(faces.size() * 2);
            for (const std::vector<size_t>& face : faces) {
                for (size_t corner = 0; corner < face.size(); ++corner) {
                    const size_t a = face[corner];
                    const size_t b = face[(corner + 1) % face.size()];
                    ++edgeUses[detail::makeEdgeKey(a, b)];
                }
            }
            std::unordered_map<size_t, size_t> valence;
            std::vector<char> onBorder(vertices.size(), 0);
            valence.reserve(vertices.size());
            for (const auto& [edgeKey, useCount] : edgeUses) {
                ++valence[edgeKey.first];
                ++valence[edgeKey.second];
                if (useCount != 2) {
                    if (edgeKey.first < vertices.size())
                        onBorder[edgeKey.first] = 1;
                    if (edgeKey.second < vertices.size())
                        onBorder[edgeKey.second] = 1;
                }
            }
            size_t poles = 0;
            size_t polesOnFeature = 0;
            for (const auto& [vertex, vertexValence] : valence) {
                if (vertex >= vertices.size())
                    continue;
                if (4 == vertexValence)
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
        detail::PointGrid falseGrid;
        falseGrid.build(creaseMidpoints, falseTolerance);
        for (const detail::EdgeRecord& edge : outputTopology.edges) {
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
        detail::PointGrid referenceGrid;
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
            Vector3 tangent1 = Vector3::crossProduct(normal, axis);
            double tangentLength = (tangent1).length();
            if (tangentLength < detail::kEpsilon)
                tangentLength = 1.0;
            tangent1 = Vector3(tangent1.x() / tangentLength, tangent1.y() / tangentLength,
                tangent1.z() / tangentLength);
            const Vector3 tangent2 = Vector3::crossProduct(normal, tangent1);

            double m00 = 0.0, m01 = 0.0, m11 = 0.0;
            double r0 = 0.0, r1 = 0.0, r2 = 0.0, r3 = 0.0;
            for (const auto& [distSq, index] : neighbours) {
                (void)distSq;
                const Vector3 delta = referenceVertices[index] - referenceVertices[vertex];
                const Vector3 normalDelta = referenceNormals[index] - normal;
                const double du = Vector3::dotProduct(delta, tangent1);
                const double dv = Vector3::dotProduct(delta, tangent2);
                const double g1 = -Vector3::dotProduct(normalDelta, tangent1);
                const double g2 = -Vector3::dotProduct(normalDelta, tangent2);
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
            if (inPlaneLength < detail::kEpsilon)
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
            if (directionLength < detail::kEpsilon)
                directionLength = 1.0;
            Vector3 direction(tangent1.x() * (mx / directionLength) + tangent2.x() * (my / directionLength),
                tangent1.y() * (mx / directionLength) + tangent2.y() * (my / directionLength),
                tangent1.z() * (mx / directionLength) + tangent2.z() * (my / directionLength));
            const double directionNorm = (direction).length();
            if (directionNorm > detail::kEpsilon)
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
        const double threshold = std::max(detail::percentileLinear(anisotropyForMedian, 0.5), 1e-6);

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
            referenceDiagonal = (maximum - minimum).length();
        }

        const size_t outEdgeCount = outputTopology.edges.size();
        std::vector<double> perEdgeAngle(outEdgeCount, -1.0);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, outEdgeCount),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t e = range.begin(); e != range.end(); ++e) {
                    const detail::EdgeRecord& edge = outputTopology.edges[e];
                    const Vector3& a = vertices[edge.first];
                    const Vector3& b = vertices[edge.second];
                    Vector3 direction = b - a;
                    const double edgeLength = (direction).length();
                    if (edgeLength < detail::kEpsilon)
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
                    double cosine = std::fabs(Vector3::dotProduct(direction, minimumDirections[nearest]));
                    cosine = std::clamp(cosine, 0.0, 1.0);
                    const double folded = std::acos(cosine) * 180.0 / std::numbers::pi;
                    // A curvature field is a crossed field: an edge along the direction and
                    // an edge across it are both "following the flow", so the angle folds
                    // into 0..45.
                    perEdgeAngle[e] = std::min(folded, 90.0 - folded);
                }
            });
        std::vector<double> angles;
        angles.reserve(outEdgeCount);
        for (const double angle : perEdgeAngle) {
            if (angle >= 0.0)
                angles.push_back(angle);
        }
        if (angles.size() >= 30) {
            size_t within = 0;
            for (double angle : angles) {
                if (angle <= 15.0)
                    ++within;
            }
            std::vector<double> anglesForMedian(angles);
            stats.haveEdgeFlow = true;
            stats.edgeFlowAlignP50Deg = detail::percentileLinear(anglesForMedian, 0.5);
            stats.edgeFlowWithin15Pct = 100.0 * (double)within / (double)angles.size();
            stats.edgeFlowEvaluatedEdges = angles.size();
        }
    }

    return stats;
}

}
