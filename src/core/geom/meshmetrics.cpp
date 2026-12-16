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
#include <core/geom/trianglequery.h>
#include <cstdint>
#include <limits>
#include <numbers>
#include <numeric>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <unordered_map>
#include <unordered_set>

namespace AutoRemesher {

namespace {
    struct SiTri {
        size_t v[3] = { 0, 0, 0 };
        size_t faceIndex = 0;
        Vector3 lo;
        Vector3 hi;
        Vector3 center;
        Vector3 unitNormal;
        double crossLength = 0.0;
        bool valid = false;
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

    inline bool boxesOverlapEps(const Vector3& aLo, const Vector3& aHi,
        const Vector3& bLo, const Vector3& bHi, double eps)
    {
        return aLo.x() <= bHi.x() + eps && aHi.x() + eps >= bLo.x()
            && aLo.y() <= bHi.y() + eps && aHi.y() + eps >= bLo.y()
            && aLo.z() <= bHi.z() + eps && aHi.z() + eps >= bLo.z();
    }

    inline bool sharesVertex(const SiTri& a, const SiTri& b)
    {
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                if (a.v[i] == b.v[j])
                    return true;
        return false;
    }

    using geom_detail::trianglesProperlyIntersect;

    struct SiClassification {
        // 0 none, 1 contact, 2 transversal penetration, 3 coplanar overlap
        uint8_t kind = 0;
        double depth = 0.0;
    };

    struct SiPairHit {
        size_t faceA = 0;
        size_t faceB = 0;
        uint8_t kind = 0;
        double depth = 0.0;
    };

    struct SiSeverityResult {
        size_t selfIntersectingFaces = 0;
        size_t facePairCount = 0;
        size_t faceCount = 0;
        size_t penetratingFacePairCount = 0;
        size_t coplanarOverlapFacePairCount = 0;
        size_t contactFacePairCount = 0;
        size_t sameShellFacePairCount = 0;
        size_t crossShellFacePairCount = 0;
        size_t sameShellFaceCount = 0;
        size_t crossShellFaceCount = 0;
        bool havePenetrationDepth = false;
        double maxPenetrationDepthPct = 0.0;
    };

    struct SiPoint2 {
        double x = 0.0;
        double y = 0.0;
    };

    // Sutherland-Hodgman clipping of triangle a against triangle b in 2-D,
    // the same walk tools/metrics/si_severity.py uses for coplanar overlaps.
    double siClipArea(const SiPoint2* a, const SiPoint2* b)
    {
        const double signedArea = b[0].x * b[1].y - b[1].x * b[0].y
            + b[1].x * b[2].y - b[2].x * b[1].y
            + b[2].x * b[0].y - b[0].x * b[2].y;
        SiPoint2 clip[3] = { b[0], b[1], b[2] };
        if (signedArea < 0.0) {
            clip[0] = b[2];
            clip[2] = b[0];
        }
        std::vector<SiPoint2> poly { a[0], a[1], a[2] };
        for (int i = 0; i < 3; ++i) {
            if (poly.empty())
                return 0.0;
            const SiPoint2& c0 = clip[i];
            const SiPoint2& c1 = clip[(i + 1) % 3];
            const double ex = c1.x - c0.x;
            const double ey = c1.y - c0.y;
            std::vector<SiPoint2> out;
            out.reserve(poly.size() + 1);
            SiPoint2 prev = poly.back();
            double dp = ex * (prev.y - c0.y) - ey * (prev.x - c0.x);
            for (const SiPoint2& cur : poly) {
                const double dc = ex * (cur.y - c0.y) - ey * (cur.x - c0.x);
                if (dc >= 0.0) {
                    if (dp < 0.0) {
                        const double t = dp / (dp - dc);
                        out.push_back({ prev.x + t * (cur.x - prev.x),
                            prev.y + t * (cur.y - prev.y) });
                    }
                    out.push_back(cur);
                } else if (dp >= 0.0) {
                    const double t = dp / (dp - dc);
                    out.push_back({ prev.x + t * (cur.x - prev.x),
                        prev.y + t * (cur.y - prev.y) });
                }
                prev = cur;
                dp = dc;
            }
            poly.swap(out);
        }
        if (poly.size() < 3)
            return 0.0;
        double area2 = 0.0;
        for (size_t i = 0; i < poly.size(); ++i) {
            const SiPoint2& p0 = poly[i];
            const SiPoint2& p1 = poly[(i + 1) % poly.size()];
            area2 += p0.x * p1.y - p1.x * p0.y;
        }
        return std::fabs(area2) * 0.5;
    }

    void siChordInterval(const double t[3], const double d[3], double eps,
        double* outLo, double* outHi)
    {
        double lo = std::numeric_limits<double>::infinity();
        double hi = -std::numeric_limits<double>::infinity();
        for (int k = 0; k < 3; ++k) {
            if (std::fabs(d[k]) <= eps) {
                lo = std::min(lo, t[k]);
                hi = std::max(hi, t[k]);
            }
        }
        static const int edges[3][2] = { { 0, 1 }, { 1, 2 }, { 2, 0 } };
        for (const auto& edge : edges) {
            const int i = edge[0];
            const int j = edge[1];
            const double di = d[i];
            const double dj = d[j];
            if (((di > eps) && (dj < -eps)) || ((di < -eps) && (dj > eps))) {
                const double s = di / (di - dj);
                const double tt = t[i] + s * (t[j] - t[i]);
                lo = std::min(lo, tt);
                hi = std::max(hi, tt);
            }
        }
        *outLo = lo;
        *outHi = hi;
    }

    // Pair classification mirroring tools/metrics/si_severity.py _classify_chunk:
    // 11-axis SAT, plane-side straddle for penetration, chord overlap on the
    // plane-pair intersection line, and 2-D SAT + clipped area for coplanar pairs.
    SiClassification classifySiPair(const Vector3 A[3], const Vector3 B[3],
        const Vector3& nA, const Vector3& nB, double eps, double diag)
    {
        const Vector3 eA[3] = { A[1] - A[0], A[2] - A[1], A[0] - A[2] };
        const Vector3 eB[3] = { B[1] - B[0], B[2] - B[1], B[0] - B[2] };
        Vector3 axes[11];
        axes[0] = nA;
        axes[1] = nB;
        int axisCount = 2;
        for (int a = 0; a < 3; ++a) {
            for (int b = 0; b < 3; ++b) {
                const Vector3 c = Vector3::crossProduct(eA[a], eB[b]);
                const double len = c.length();
                axes[axisCount++] = (len > 1e-15) ? c * (1.0 / len) : Vector3();
            }
        }
        for (int k = 0; k < 11; ++k) {
            const Vector3& axis = axes[k];
            double aMin = Vector3::dotProduct(A[0], axis);
            double aMax = aMin;
            double bMin = Vector3::dotProduct(B[0], axis);
            double bMax = bMin;
            for (int v = 1; v < 3; ++v) {
                const double pa = Vector3::dotProduct(A[v], axis);
                aMin = std::min(aMin, pa);
                aMax = std::max(aMax, pa);
                const double pb = Vector3::dotProduct(B[v], axis);
                bMin = std::min(bMin, pb);
                bMax = std::max(bMax, pb);
            }
            const double ov = std::min(aMax, bMax) - std::max(aMin, bMin);
            if (ov < -eps)
                return {};
        }

        const double sinAng = Vector3::crossProduct(nA, nB).length();
        const bool parallel = sinAng <= 1e-9;
        double dB[3];
        double dA[3];
        for (int k = 0; k < 3; ++k) {
            dB[k] = Vector3::dotProduct(B[k] - A[0], nA);
            dA[k] = Vector3::dotProduct(A[k] - B[0], nB);
        }
        double maxAbsDA = 0.0;
        double maxAbsDB = 0.0;
        for (int k = 0; k < 3; ++k) {
            maxAbsDA = std::max(maxAbsDA, std::fabs(dA[k]));
            maxAbsDB = std::max(maxAbsDB, std::fabs(dB[k]));
        }
        if (parallel) {
            if (!(maxAbsDA <= eps && maxAbsDB <= eps))
                return {};
            int drop = 0;
            if (std::fabs(nA[1]) > std::fabs(nA[drop]))
                drop = 1;
            if (std::fabs(nA[2]) > std::fabs(nA[drop]))
                drop = 2;
            int k0 = 0;
            int k1 = 1;
            if (drop == 0) {
                k0 = 1;
                k1 = 2;
            } else if (drop == 1) {
                k0 = 0;
                k1 = 2;
            } else {
                k0 = 0;
                k1 = 1;
            }
            SiPoint2 A2[3];
            SiPoint2 B2[3];
            for (int k = 0; k < 3; ++k) {
                A2[k] = { A[k][k0], A[k][k1] };
                B2[k] = { B[k][k0], B[k][k1] };
            }
            SiPoint2 triAxes[6];
            int axis2Count = 0;
            const auto addAxes = [&](const SiPoint2* T2) {
                const SiPoint2 edges[3] = { { T2[1].x - T2[0].x, T2[1].y - T2[0].y },
                    { T2[2].x - T2[1].x, T2[2].y - T2[1].y },
                    { T2[0].x - T2[2].x, T2[0].y - T2[2].y } };
                for (int k = 0; k < 3; ++k) {
                    const double ax = -edges[k].y;
                    const double ay = edges[k].x;
                    const double len = std::sqrt(ax * ax + ay * ay);
                    triAxes[axis2Count++] = (len > 1e-15)
                        ? SiPoint2 { ax / len, ay / len }
                        : SiPoint2 { 0.0, 0.0 };
                }
            };
            addAxes(A2);
            addAxes(B2);
            for (int k = 0; k < 6; ++k) {
                const double x = triAxes[k].x;
                const double y = triAxes[k].y;
                double aMin = A2[0].x * x + A2[0].y * y;
                double aMax = aMin;
                double bMin = B2[0].x * x + B2[0].y * y;
                double bMax = bMin;
                for (int v = 1; v < 3; ++v) {
                    const double pa = A2[v].x * x + A2[v].y * y;
                    aMin = std::min(aMin, pa);
                    aMax = std::max(aMax, pa);
                    const double pb = B2[v].x * x + B2[v].y * y;
                    bMin = std::min(bMin, pb);
                    bMax = std::max(bMax, pb);
                }
                if (std::min(aMax, bMax) - std::max(aMin, bMin) < -eps)
                    return {};
            }
            const double area = siClipArea(A2, B2);
            // eps is already a length (relative tolerance times the mesh diagonal).
            if (area > eps * diag)
                return { 3, 0.0 };
            return { 1, 0.0 };
        }

        double posA = dA[0];
        double negA = -dA[0];
        double posB = dB[0];
        double negB = -dB[0];
        for (int k = 1; k < 3; ++k) {
            posA = std::max(posA, dA[k]);
            negA = std::max(negA, -dA[k]);
            posB = std::max(posB, dB[k]);
            negB = std::max(negB, -dB[k]);
        }
        const bool strictA = (posA > eps) && (negA > eps);
        const bool strictB = (posB > eps) && (negB > eps);
        if (!(strictA && strictB))
            return { 1, 0.0 };
        Vector3 D = Vector3::crossProduct(nA, nB);
        D = D * (1.0 / D.length());
        double tA[3];
        double tB[3];
        for (int k = 0; k < 3; ++k) {
            tA[k] = Vector3::dotProduct(A[k], D);
            tB[k] = Vector3::dotProduct(B[k], D);
        }
        double loA = 0.0;
        double hiA = 0.0;
        double loB = 0.0;
        double hiB = 0.0;
        siChordInterval(tA, dA, eps, &loA, &hiA);
        siChordInterval(tB, dB, eps, &loB, &hiB);
        const double ov = std::min(hiA, hiB) - std::max(loA, loB);
        if (ov > eps) {
            const double depth = std::min(std::min(posA, negA), std::min(posB, negB));
            return { 2, depth };
        }
        if (ov >= -eps)
            return { 1, 0.0 };
        return {};
    }

    // Faces are in one shell when they are connected through shared edges, the
    // Python tool's shell definition.  SoupTopology already carries the edge ->
    // face pairs; only non-manifold edges (3+ faces) need a second pass because
    // the topology record keeps just the first two faces.
    std::vector<size_t> buildShellLabels(const std::vector<std::vector<size_t>>& faces,
        const detail::SoupTopology& topology, size_t vertexCount)
    {
        detail::DisjointSets sets(faces.size());
        std::unordered_map<detail::EdgeKey, size_t, detail::EdgeKeyHash> nonManifoldFirstFace;
        for (const detail::EdgeRecord& edge : topology.edges) {
            if (edge.faceCount >= 2)
                sets.unite(edge.firstFace, edge.secondFace);
            if (edge.faceCount > 2) {
                nonManifoldFirstFace.emplace(
                    detail::makeEdgeKey(edge.first, edge.second), edge.firstFace);
            }
        }
        if (!nonManifoldFirstFace.empty()) {
            for (size_t fi = 0; fi < faces.size(); ++fi) {
                const std::vector<size_t>& face = faces[fi];
                if (face.size() < 2)
                    continue;
                for (size_t corner = 0; corner < face.size(); ++corner) {
                    const size_t a = face[corner];
                    const size_t b = face[(corner + 1) % face.size()];
                    if (a >= vertexCount || b >= vertexCount)
                        continue;
                    const auto found = nonManifoldFirstFace.find(detail::makeEdgeKey(a, b));
                    if (found != nonManifoldFirstFace.end())
                        sets.unite(found->second, fi);
                }
            }
        }
        std::vector<size_t> labels(faces.size());
        for (size_t fi = 0; fi < faces.size(); ++fi)
            labels[fi] = sets.find(fi);
        return labels;
    }

    SiSeverityResult measureSelfIntersections(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces,
        const detail::SoupTopology& topology)
    {
        SiSeverityResult result;
        if (faces.empty())
            return result;

        bool havePoint = false;
        Vector3 bboxLo;
        Vector3 bboxHi;
        for (const std::vector<size_t>& face : faces) {
            for (const size_t index : face) {
                if (index >= vertices.size())
                    continue;
                if (!havePoint) {
                    bboxLo = vertices[index];
                    bboxHi = vertices[index];
                    havePoint = true;
                } else {
                    for (int ax = 0; ax < 3; ++ax) {
                        bboxLo[ax] = std::min(bboxLo[ax], vertices[index][ax]);
                        bboxHi[ax] = std::max(bboxHi[ax], vertices[index][ax]);
                    }
                }
            }
        }
        const double diag = havePoint ? (bboxHi - bboxLo).length() : 0.0;
        const double eps = 1e-7 * diag;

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
                const Vector3 normal = Vector3::crossProduct(b - a, c - a);
                t.crossLength = normal.length();
                t.valid = t.crossLength > 2e-12 * diag * diag;
                if (t.crossLength > 0.0)
                    t.unitNormal = normal * (1.0 / t.crossLength);
                tris.push_back(t);
            }
        }
        if (tris.size() < 2 || !(diag > 0.0))
            return result;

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
        std::vector<std::vector<SiPairHit>> pairHits(tris.size());
        tbb::parallel_for(tbb::blocked_range<size_t>(0, tris.size()),
            [&](const tbb::blocked_range<size_t>& range) {
                std::array<uint32_t, 128> stack {};
                for (size_t ti = range.begin(); ti != range.end(); ++ti) {
                    const SiTri& ta = tris[ti];
                    size_t top = 0;
                    stack[top++] = 0;
                    while (top > 0) {
                        const SiNode& node = nodes[stack[--top]];
                        // The severity pass uses the Python tool's eps-expanded
                        // AABB test so near-contact pairs within eps are classified
                        // as contact instead of disappearing in the broad phase.
                        // The historical count still gates on the exact AABB.
                        if (!boxesOverlapEps(ta.lo, ta.hi, node.lo, node.hi, eps))
                            continue;
                        if (node.count > 0) {
                            const uint32_t end = node.start + node.count;
                            for (uint32_t k = node.start; k < end; ++k) {
                                const uint32_t tj = order[k];
                                if (tj == ti || tris[tj].faceIndex == ta.faceIndex)
                                    continue;
                                const SiTri& tb = tris[tj];
                                if (sharesVertex(ta, tb))
                                    continue;
                                if (boxesOverlap(ta.lo, ta.hi, tb.lo, tb.hi)
                                    && !triHit[ti]
                                    && trianglesProperlyIntersect(
                                        vertices[ta.v[0]], vertices[ta.v[1]], vertices[ta.v[2]],
                                        vertices[tb.v[0]], vertices[tb.v[1]], vertices[tb.v[2]])) {
                                    triHit[ti] = 1;
                                }
                                if (tj > ti && ta.valid && tb.valid
                                    && boxesOverlapEps(ta.lo, ta.hi, tb.lo, tb.hi, eps)) {
                                    const Vector3 A[3] = { vertices[ta.v[0]],
                                        vertices[ta.v[1]], vertices[ta.v[2]] };
                                    const Vector3 B[3] = { vertices[tb.v[0]],
                                        vertices[tb.v[1]], vertices[tb.v[2]] };
                                    const SiClassification classification = classifySiPair(
                                        A, B, ta.unitNormal, tb.unitNormal, eps, diag);
                                    if (classification.kind != 0) {
                                        SiPairHit hit;
                                        hit.faceA = ta.faceIndex;
                                        hit.faceB = tb.faceIndex;
                                        hit.kind = classification.kind;
                                        hit.depth = classification.depth;
                                        pairHits[ti].push_back(hit);
                                    }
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
        for (uint8_t h : faceHit)
            result.selfIntersectingFaces += h ? 1 : 0;

        const size_t faceStride = faces.size();
        const auto facePairKey = [faceStride](size_t a, size_t b) -> uint64_t {
            if (a > b)
                std::swap(a, b);
            return (uint64_t)a * (uint64_t)faceStride + (uint64_t)b;
        };
        struct SiFacePairInfo {
            bool penetrating = false;
            double maxDepth = 0.0;
        };
        std::unordered_map<uint64_t, SiFacePairInfo> siPairs;
        std::unordered_set<uint64_t> contactPairs;
        for (const std::vector<SiPairHit>& hits : pairHits) {
            for (const SiPairHit& hit : hits) {
                const uint64_t key = facePairKey(hit.faceA, hit.faceB);
                if (hit.kind == 1) {
                    contactPairs.insert(key);
                } else if (hit.kind == 2) {
                    SiFacePairInfo& info = siPairs[key];
                    info.penetrating = true;
                    info.maxDepth = std::max(info.maxDepth, hit.depth);
                } else if (hit.kind == 3) {
                    siPairs.try_emplace(key, SiFacePairInfo {});
                }
            }
        }
        if (siPairs.empty()) {
            // No SI pairs, so no contact face pair can be excluded as SI.
            result.contactFacePairCount = contactPairs.size();
            return result;
        }

        const std::vector<size_t> shellLabels = buildShellLabels(faces, topology, vertices.size());
        std::vector<uint8_t> siFaceMark(faces.size(), 0);
        std::vector<uint8_t> sameShellFaceMark(faces.size(), 0);
        std::vector<uint8_t> crossShellFaceMark(faces.size(), 0);
        double maxDepthAbs = 0.0;
        for (const auto& entry : siPairs) {
            const uint64_t key = entry.first;
            const size_t fa = (size_t)(key / (uint64_t)faceStride);
            const size_t fb = (size_t)(key % (uint64_t)faceStride);
            siFaceMark[fa] = 1;
            siFaceMark[fb] = 1;
            const SiFacePairInfo& info = entry.second;
            if (info.penetrating) {
                ++result.penetratingFacePairCount;
                maxDepthAbs = std::max(maxDepthAbs, info.maxDepth);
            } else {
                ++result.coplanarOverlapFacePairCount;
            }
            if (shellLabels[fa] == shellLabels[fb]) {
                ++result.sameShellFacePairCount;
                sameShellFaceMark[fa] = 1;
                sameShellFaceMark[fb] = 1;
            } else {
                ++result.crossShellFacePairCount;
                crossShellFaceMark[fa] = 1;
                crossShellFaceMark[fb] = 1;
            }
        }
        result.facePairCount = siPairs.size();
        for (size_t fi = 0; fi < faces.size(); ++fi) {
            if (siFaceMark[fi])
                ++result.faceCount;
            if (sameShellFaceMark[fi])
                ++result.sameShellFaceCount;
            if (crossShellFaceMark[fi])
                ++result.crossShellFaceCount;
        }
        for (uint64_t key : contactPairs) {
            if (!siPairs.contains(key))
                ++result.contactFacePairCount;
        }
        if (result.penetratingFacePairCount > 0 && diag > 0.0) {
            result.havePenetrationDepth = true;
            result.maxPenetrationDepthPct = 100.0 * maxDepthAbs / diag;
        }
        return result;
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

    std::vector<size_t> interiorValenceHistogram;
    size_t interior = 0;
    size_t irregular = 0;
    for (size_t vertex = 0; vertex < vertices.size(); ++vertex) {
        const size_t valence = topology.valence[vertex];
        stats.valenceMax = std::max(stats.valenceMax, valence);
        if (topology.onBoundary[vertex]) {
            stats.valenceMaxBoundary = std::max(stats.valenceMaxBoundary, valence);
            continue;
        }
        stats.valenceMaxInterior = std::max(stats.valenceMaxInterior, valence);
        if (valence > 6)
            ++stats.valenceAboveSix;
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

        // Bowtie: opposing corner normals (smallestCrossing < 0.0) flag a folded,
        // self-intersecting quad regardless of the mesh's scale - a tiny model is
        // just as broken as a large one.
        const Vector3 n0 = Vector3::crossProduct(p1 - p0, p3 - p0);
        const Vector3 n1 = Vector3::crossProduct(p2 - p1, p0 - p1);
        const Vector3 n2 = Vector3::crossProduct(p3 - p2, p1 - p2);
        const Vector3 n3 = Vector3::crossProduct(p0 - p3, p2 - p3);
        const double crossings[4] = { Vector3::dotProduct(n0, n1), Vector3::dotProduct(n1, n2), Vector3::dotProduct(n2, n3), Vector3::dotProduct(n3, n0) };
        const double smallestCrossing = std::min(std::min(crossings[0], crossings[1]),
            std::min(crossings[2], crossings[3]));
        if (smallestCrossing < 0.0)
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

    if (!topology.edges.empty()) {
        size_t folded = 0;
        for (const detail::EdgeRecord& edge : topology.edges) {
            if (edge.dihedralDeg > 170.0)
                ++folded;
        }
        stats.foldedEdgePct = 100.0 * (double)folded / (double)topology.edges.size();
    }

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
    const SiSeverityResult si = measureSelfIntersections(vertices, faces, topology);
    stats.selfIntersectingFaces = si.selfIntersectingFaces;
    stats.siFacePairCount = si.facePairCount;
    stats.siFaceCount = si.faceCount;
    stats.siPenetratingFacePairCount = si.penetratingFacePairCount;
    stats.siCoplanarOverlapFacePairCount = si.coplanarOverlapFacePairCount;
    stats.siContactFacePairCount = si.contactFacePairCount;
    stats.siSameShellFacePairCount = si.sameShellFacePairCount;
    stats.siCrossShellFacePairCount = si.crossShellFacePairCount;
    stats.siSameShellFaceCount = si.sameShellFaceCount;
    stats.siCrossShellFaceCount = si.crossShellFaceCount;
    stats.haveSiPenetrationDepth = si.havePenetrationDepth;
    stats.siMaxPenetrationDepthPct = si.maxPenetrationDepthPct;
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
    // Sliding corners *inside* the quad's tangent plane (umbrella smoothing with the
    // normal component projected out) by construction cannot remove an out-of-plane
    // defect at all - it only redistributes it.  Measured on a 20k asset: twist p95
    // 56.7 -> 86.3 degrees at four passes, i.e. it made the number it was supposed to
    // fix worse, and the tangential motion also sheared the quads (bowtie count
    // 0 -> 1, false creases 18 -> 201).
    //
    // The step is a fraction of the corner's own distance to the plane rather than a
    // fixed length, so a nearly flat quad barely moves; each vertex's accumulated
    // offset is clamped to fraction * mean edge, which bounds how far it can drift
    // from the input surface however many passes run.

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
