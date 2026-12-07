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
    if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) {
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
    if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) {
        const double denom = d2 - d6;
        const double w = (denom != 0.0) ? d2 / denom : 0.0;
        return finish(a + ac * w, 1.0 - w, 0.0, w);
    }

    const double va = d3 * d6 - d5 * d4;
    if (va <= 0.0 && (d4 - d3) >= 0.0 && (d5 - d6) >= 0.0) {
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

} // namespace AutoRemesher::geom_detail

#endif // AUTO_REMESHER_GEOM_TRIANGLE_QUERY_H
