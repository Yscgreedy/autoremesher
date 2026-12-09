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
#ifndef AUTO_REMESHER_GEOM_TRIANGLE_QUERY_H
#define AUTO_REMESHER_GEOM_TRIANGLE_QUERY_H

#include <AutoRemesher/Vector3>

#include <algorithm>
#include <cmath>

namespace AutoRemesher::geom_detail {

// Christer Ericson's Voronoi-region closest-point query on triangle (a, b, c).
// Returns squared distance to `point`, optionally writing barycentric weights
// and the closest surface point.  Shared across geom, param, and extract so
// boundary/degenerate handling cannot drift between projection and metrics.
inline double closestPointOnTriangleSq(const Vector3& point,
    const Vector3& a,
    const Vector3& b,
    const Vector3& c,
    double* weightA = nullptr,
    double* weightB = nullptr,
    double* weightC = nullptr,
    Vector3* outPoint = nullptr)
{
    const auto finish = [&](const Vector3& closest, double wa, double wb, double wc) {
        if (nullptr != weightA)
            *weightA = wa;
        if (nullptr != weightB)
            *weightB = wb;
        if (nullptr != weightC)
            *weightC = wc;
        if (nullptr != outPoint)
            *outPoint = closest;
        return (point - closest).lengthSquared();
    };

    const Vector3 ab = b - a;
    const Vector3 ac = c - a;
    const Vector3 ap = point - a;
    const double d1 = Vector3::dotProduct(ab, ap);
    const double d2 = Vector3::dotProduct(ac, ap);
    if (d1 <= 0.0 && d2 <= 0.0)
        return finish(a, 1.0, 0.0, 0.0);

    const Vector3 bp = point - b;
    const double d3 = Vector3::dotProduct(ab, bp);
    const double d4 = Vector3::dotProduct(ac, bp);
    if (d3 >= 0.0 && d4 <= d3)
        return finish(b, 0.0, 1.0, 0.0);

    const double vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0 && (d1 - d3) > 0.0) {
        const double denom = d1 - d3;
        const double v = (denom != 0.0) ? d1 / denom : 0.0;
        return finish(a + ab * v, 1.0 - v, v, 0.0);
    }

    const Vector3 cp = point - c;
    const double d5 = Vector3::dotProduct(ab, cp);
    const double d6 = Vector3::dotProduct(ac, cp);
    if (d6 >= 0.0 && d5 <= d6)
        return finish(c, 0.0, 0.0, 1.0);

    const double vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0 && (d2 - d6) > 0.0) {
        const double denom = d2 - d6;
        const double w = (denom != 0.0) ? d2 / denom : 0.0;
        return finish(a + ac * w, 1.0 - w, 0.0, w);
    }

    const double va = d3 * d6 - d5 * d4;
    if (va <= 0.0 && (d4 - d3) >= 0.0 && (d5 - d6) >= 0.0 && ((d4 - d3) + (d5 - d6)) > 0.0) {
        const double denom = (d4 - d3) + (d5 - d6);
        const double w = (denom != 0.0) ? (d4 - d3) / denom : 0.0;
        return finish(b + (c - b) * w, 0.0, 1.0 - w, w);
    }

    const double denom = va + vb + vc;
    if (!(std::fabs(denom) > 0.0))
        return finish(a, 1.0, 0.0, 0.0);

    const double v = vb / denom;
    const double w = vc / denom;
    return finish(a + ab * v + ac * w, 1.0 - v - w, v, w);
}

inline double closestPointOnTriangleSq(const Vector3& point,
    const Vector3& a,
    const Vector3& b,
    const Vector3& c,
    Vector3* outPoint)
{
    return closestPointOnTriangleSq(point, a, b, c, nullptr, nullptr, nullptr, outPoint);
}

inline Vector3 closestPointOnTriangle(const Vector3& point,
    const Vector3& a,
    const Vector3& b,
    const Vector3& c)
{
    Vector3 closest;
    closestPointOnTriangleSq(point, a, b, c, nullptr, nullptr, nullptr, &closest);
    return closest;
}

inline bool segmentIntersectsTriangle(const Vector3& p0, const Vector3& p1,
    const Vector3& t0, const Vector3& t1, const Vector3& t2)
{
    const Vector3 dir = p1 - p0;
    const Vector3 e1 = t1 - t0;
    const Vector3 e2 = t2 - t0;
    const Vector3 h = Vector3::crossProduct(dir, e2);
    const double a = Vector3::dotProduct(e1, h);
    // The determinant scales with all three edge lengths, so the degeneracy test has
    // to scale with them too.  An absolute floor silently stops seeing
    // intersections as soon as the whole mesh is modelled in a smaller unit.
    const double scale = std::sqrt(e1.lengthSquared() * e2.lengthSquared() * dir.lengthSquared());
    if (!(scale > 0.0) || std::fabs(a) < 1e-12 * scale)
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

inline bool trianglesProperlyIntersect(const Vector3& a0, const Vector3& a1, const Vector3& a2,
    const Vector3& b0, const Vector3& b1, const Vector3& b2)
{
    // Reject when all vertices of one triangle lie strictly on one side of the other
    // plane.  Every quantity here (normal squared, plane distances) carries a
    // different power of the model scale, so each test is normalized against the
    // edges that produced it: a mesh scaled down by 1e-4 must answer exactly as the
    // same mesh at unit size does.
    const Vector3 eA1 = a1 - a0;
    const Vector3 eA2 = a2 - a0;
    const Vector3 na = Vector3::crossProduct(eA1, eA2);
    const double naSq = Vector3::dotProduct(na, na);
    const double areaScaleA = eA1.lengthSquared() * eA2.lengthSquared();
    if (!(areaScaleA > 0.0) || naSq <= 1e-24 * areaScaleA)
        return false;
    const double naLen = std::sqrt(naSq);
    const double maxSpanB = std::sqrt(std::max({ (b0 - a0).lengthSquared(),
        (b1 - a0).lengthSquared(),
        (b2 - a0).lengthSquared() }));
    const double epsA = 1e-12 * naLen * maxSpanB;
    const double db0 = Vector3::dotProduct(na, b0 - a0);
    const double db1 = Vector3::dotProduct(na, b1 - a0);
    const double db2 = Vector3::dotProduct(na, b2 - a0);
    if ((db0 > epsA && db1 > epsA && db2 > epsA)
        || (db0 < -epsA && db1 < -epsA && db2 < -epsA))
        return false;

    const Vector3 eB1 = b1 - b0;
    const Vector3 eB2 = b2 - b0;
    const Vector3 nb = Vector3::crossProduct(eB1, eB2);
    const double nbSq = Vector3::dotProduct(nb, nb);
    const double areaScaleB = eB1.lengthSquared() * eB2.lengthSquared();
    if (!(areaScaleB > 0.0) || nbSq <= 1e-24 * areaScaleB)
        return false;
    const double nbLen = std::sqrt(nbSq);
    const double maxSpanA = std::sqrt(std::max({ (a0 - b0).lengthSquared(),
        (a1 - b0).lengthSquared(),
        (a2 - b0).lengthSquared() }));
    const double epsB = 1e-12 * nbLen * maxSpanA;
    const double da0 = Vector3::dotProduct(nb, a0 - b0);
    const double da1 = Vector3::dotProduct(nb, a1 - b0);
    const double da2 = Vector3::dotProduct(nb, a2 - b0);
    if ((da0 > epsB && da1 > epsB && da2 > epsB)
        || (da0 < -epsB && da1 < -epsB && da2 < -epsB))
        return false;

    return segmentIntersectsTriangle(a0, a1, b0, b1, b2)
        || segmentIntersectsTriangle(a1, a2, b0, b1, b2)
        || segmentIntersectsTriangle(a2, a0, b0, b1, b2)
        || segmentIntersectsTriangle(b0, b1, a0, a1, a2)
        || segmentIntersectsTriangle(b1, b2, a0, a1, a2)
        || segmentIntersectsTriangle(b2, b0, a0, a1, a2);
}

} // namespace AutoRemesher::geom_detail

#endif // AUTO_REMESHER_GEOM_TRIANGLE_QUERY_H
