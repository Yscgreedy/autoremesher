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

#include <core/geom/collisionproxy.h>

#include <core/geom/trianglequery.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AutoRemesher {

namespace {

    struct HullFace {
        uint32_t a = 0;
        uint32_t b = 0;
        uint32_t c = 0;
        Vector3 normal;
        double offset = 0.0;
        bool alive = true;
    };

    uint64_t directedEdge(uint32_t a, uint32_t b)
    {
        return (static_cast<uint64_t>(a) << 32) | b;
    }

    // Signed volume of the tetrahedron formed by the origin and a triangle, summed
    // over the mesh: the divergence-theorem volume.  Used both as the outward
    // orientation check for a single face and as the reported volume.
    double triangleVolume(const Vector3& a, const Vector3& b, const Vector3& c)
    {
        return Vector3::dotProduct(a, Vector3::crossProduct(b, c)) / 6.0;
    }

}

double collisionProxyVolume(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles)
{
    double volume = 0.0;
    for (const auto& triangle : triangles) {
        if (triangle.size() != 3)
            continue;
        if (triangle[0] >= vertices.size() || triangle[1] >= vertices.size() || triangle[2] >= vertices.size())
            continue;
        volume += triangleVolume(vertices[triangle[0]], vertices[triangle[1]], vertices[triangle[2]]);
    }
    return volume;
}

bool isWatertightMesh(const std::vector<std::vector<size_t>>& triangles)
{
    if (triangles.empty())
        return false;
    std::unordered_map<uint64_t, uint32_t> edgeUse;
    edgeUse.reserve(triangles.size() * 3);
    for (const auto& triangle : triangles) {
        if (triangle.size() != 3)
            return false;
        for (size_t corner = 0; corner < 3; ++corner) {
            const size_t a = triangle[corner];
            const size_t b = triangle[(corner + 1) % 3];
            const uint64_t key = a < b ? (static_cast<uint64_t>(b) << 32) | a : (static_cast<uint64_t>(a) << 32) | b;
            ++edgeUse[key];
        }
    }
    for (const auto& entry : edgeUse) {
        if (2 != entry.second)
            return false;
    }
    return true;
}

std::size_t countPointsOutside(const std::vector<Vector3>& points,
    const std::vector<Vector3>& proxyVertices,
    const std::vector<std::vector<size_t>>& proxyTriangles,
    double tolerance,
    double* outMaximumDistance)
{
    if (outMaximumDistance)
        *outMaximumDistance = 0.0;
    if (points.empty() || proxyVertices.empty() || proxyTriangles.empty())
        return 0;

    // Validate the faces once: a triangle that indexes a vertex that is not there,
    // or that has no area, contributes nothing to either the distance or the
    // winding sum and would only make the query divide by zero.
    struct Face {
        size_t a = 0;
        size_t b = 0;
        size_t c = 0;
    };
    std::vector<Face> faces;
    faces.reserve(proxyTriangles.size());
    for (const auto& triangle : proxyTriangles) {
        if (triangle.size() != 3)
            continue;
        if (triangle[0] >= proxyVertices.size() || triangle[1] >= proxyVertices.size()
            || triangle[2] >= proxyVertices.size())
            continue;
        const Vector3& a = proxyVertices[triangle[0]];
        const Vector3& b = proxyVertices[triangle[1]];
        const Vector3& c = proxyVertices[triangle[2]];
        if (!(Vector3::crossProduct(b - a, c - a).lengthSquared() > 0.0))
            continue;
        faces.push_back(Face { triangle[0], triangle[1], triangle[2] });
    }
    if (faces.empty())
        return 0;

    // A closed body excludes a point iff the winding number of its surface about
    // the point is ~0 instead of ~1.  The half-space test "outside iff some face
    // plane is passed" is exact only for a convex hull; the simplified proxy keeps
    // its concavities, where a point inside one arm sits on the outward side of a
    // face in the other arm.  The signed solid angle summed over every face
    // (Van Oosterom-Strackee) answers the same question for either body, and
    // closestPointOnTriangleSq gives the depth the report quotes.
    const double clampedTolerance = std::max(0.0, tolerance);
    const double toleranceSq = clampedTolerance * clampedTolerance;
    std::size_t outside = 0;
    double worst = 0.0;
    for (const Vector3& point : points) {
        double bestSq = std::numeric_limits<double>::max();
        for (const Face& face : faces) {
            const double distanceSq = geom_detail::closestPointOnTriangleSq(point,
                proxyVertices[face.a], proxyVertices[face.b], proxyVertices[face.c]);
            bestSq = std::min(bestSq, distanceSq);
        }
        // Within the tolerance the point is touching the body, not leaking through
        // it: the proxy is inflated on purpose so a physics engine sees no gap.
        if (bestSq <= toleranceSq)
            continue;

        double solidAngle = 0.0;
        for (const Face& face : faces) {
            const Vector3 va = proxyVertices[face.a] - point;
            const Vector3 vb = proxyVertices[face.b] - point;
            const Vector3 vc = proxyVertices[face.c] - point;
            const double la = va.length();
            const double lb = vb.length();
            const double lc = vc.length();
            const double numerator = Vector3::dotProduct(va, Vector3::crossProduct(vb, vc));
            const double denominator = la * lb * lc
                + Vector3::dotProduct(va, vb) * lc
                + Vector3::dotProduct(vb, vc) * la
                + Vector3::dotProduct(vc, va) * lb;
            solidAngle += 2.0 * std::atan2(numerator, denominator);
        }
        const double winding = solidAngle / (4.0 * std::numbers::pi);
        if (winding >= 0.5)
            continue;
        ++outside;
        worst = std::max(worst, std::sqrt(bestSq));
    }
    if (outMaximumDistance)
        *outMaximumDistance = worst;
    return outside;
}

bool buildConvexHull(const std::vector<Vector3>& points, ConvexHullResult* hull)
{
    if (nullptr == hull)
        return false;
    *hull = ConvexHullResult();
    if (points.size() < 4)
        return false;

    Vector3 minimum = points.front();
    Vector3 maximum = points.front();
    for (const Vector3& point : points) {
        for (int axis = 0; axis < 3; ++axis) {
            minimum[axis] = std::min(minimum[axis], point[axis]);
            maximum[axis] = std::max(maximum[axis], point[axis]);
        }
    }
    const double diagonal = (maximum - minimum).length();
    if (!(diagonal > 0.0))
        return false;
    // Everything is relative to the bounding box: the tolerance has to mean the same
    // thing on a 0.01 unit prop and on a 300 unit character.
    const double epsilon = 1e-9 * diagonal;

    // Four extreme points: two far apart, a third far from that line, a fourth far
    // from that plane.  Each step refuses a degenerate input instead of producing a
    // zero-area seed (which would make every subsequent plane test meaningless).
    size_t i0 = 0;
    for (size_t index = 1; index < points.size(); ++index) {
        if (points[index].x() < points[i0].x() || (points[index].x() == points[i0].x() && points[index].y() < points[i0].y()))
            i0 = index;
    }
    size_t i1 = 0;
    double bestDistanceSq = -1.0;
    for (size_t index = 0; index < points.size(); ++index) {
        const double distanceSq = (points[index] - points[i0]).lengthSquared();
        if (distanceSq > bestDistanceSq) {
            bestDistanceSq = distanceSq;
            i1 = index;
        }
    }
    if (!(std::sqrt(std::max(0.0, bestDistanceSq)) > epsilon))
        return false;

    const Vector3 axis = (points[i1] - points[i0]) * (1.0 / (points[i1] - points[i0]).length());
    size_t i2 = 0;
    double bestArea = -1.0;
    for (size_t index = 0; index < points.size(); ++index) {
        const Vector3 offset = points[index] - points[i0];
        const double along = Vector3::dotProduct(offset, axis);
        const double area = (offset - axis * along).lengthSquared();
        if (area > bestArea) {
            bestArea = area;
            i2 = index;
        }
    }
    if (!(std::sqrt(std::max(0.0, bestArea)) > epsilon))
        return false;

    Vector3 planeNormal = Vector3::crossProduct(points[i1] - points[i0], points[i2] - points[i0]);
    const double planeLength = planeNormal.length();
    if (!(planeLength > 0.0))
        return false;
    planeNormal = planeNormal * (1.0 / planeLength);
    size_t i3 = 0;
    double bestHeight = -1.0;
    for (size_t index = 0; index < points.size(); ++index) {
        const double height = std::fabs(Vector3::dotProduct(planeNormal, points[index] - points[i0]));
        if (height > bestHeight) {
            bestHeight = height;
            i3 = index;
        }
    }
    if (!(bestHeight > epsilon))
        return false;

    std::vector<HullFace> faces;
    faces.reserve(points.size());
    // A fixed interior point: the centroid of the seed tetrahedron.  The hull only
    // grows, so this point stays inside and is a valid "which side is out" probe
    // for every face orientation decision below.
    const Vector3 interior = (points[i0] + points[i1] + points[i2] + points[i3]) * 0.25;
    const auto addFace = [&faces, &interior, &points](size_t a, size_t b, size_t c) {
        const Vector3& pa = points[a];
        const Vector3& pb = points[b];
        const Vector3& pc = points[c];
        Vector3 normal = Vector3::crossProduct(pb - pa, pc - pa);
        const double length = normal.length();
        if (!(length > 0.0))
            return;
        normal = normal * (1.0 / length);
        HullFace face;
        face.normal = normal;
        face.offset = Vector3::dotProduct(normal, pa);
        // Outward means "the interior point is on the negative side".
        if (Vector3::dotProduct(normal, interior) - face.offset > 0.0) {
            face.normal = normal * -1.0;
            face.offset = -face.offset;
            face.a = static_cast<uint32_t>(a);
            face.b = static_cast<uint32_t>(c);
            face.c = static_cast<uint32_t>(b);
        } else {
            face.a = static_cast<uint32_t>(a);
            face.b = static_cast<uint32_t>(b);
            face.c = static_cast<uint32_t>(c);
        }
        faces.push_back(face);
    };
    addFace(i0, i1, i2);
    addFace(i0, i1, i3);
    addFace(i0, i2, i3);
    addFace(i1, i2, i3);
    if (faces.size() != 4)
        return false;

    std::vector<uint8_t> inserted(points.size(), 0);
    inserted[i0] = inserted[i1] = inserted[i2] = inserted[i3] = 1;

    std::vector<uint32_t> visible;
    std::unordered_set<uint64_t> visibleEdges;
    for (size_t pointIndex = 0; pointIndex < points.size(); ++pointIndex) {
        if (inserted[pointIndex])
            continue;
        const Vector3& point = points[pointIndex];
        visible.clear();
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            if (!faces[faceIndex].alive)
                continue;
            if (Vector3::dotProduct(faces[faceIndex].normal, point) - faces[faceIndex].offset > epsilon)
                visible.push_back(static_cast<uint32_t>(faceIndex));
        }
        if (visible.empty()) {
            ++hull->discardedPoints;
            continue;
        }

        visibleEdges.clear();
        for (const uint32_t faceIndex : visible) {
            const HullFace& face = faces[faceIndex];
            visibleEdges.insert(directedEdge(face.a, face.b));
            visibleEdges.insert(directedEdge(face.b, face.c));
            visibleEdges.insert(directedEdge(face.c, face.a));
        }

        // Horizon: the directed edges of the visible patch whose reverse is not
        // itself visible.  Walking them in the same direction the visible faces had
        // is what makes the new fan come out outward-facing without a second check.
        std::vector<std::array<uint32_t, 2>> horizon;
        for (const uint32_t faceIndex : visible) {
            const HullFace& face = faces[faceIndex];
            const std::array<std::array<uint32_t, 2>, 3> edges = { { { face.a, face.b },
                { face.b, face.c },
                { face.c, face.a } } };
            for (const auto& edge : edges) {
                if (visibleEdges.count(directedEdge(edge[1], edge[0])) != 0)
                    continue;
                horizon.push_back(edge);
            }
        }
        for (const uint32_t faceIndex : visible)
            faces[faceIndex].alive = false;

        for (const auto& edge : horizon)
            addFace(edge[0], edge[1], pointIndex);
    }

    // Compact: only the corners survive, in the order they were first referenced.
    std::vector<uint32_t> remap(points.size(), std::numeric_limits<uint32_t>::max());
    std::vector<std::vector<size_t>> triangles;
    triangles.reserve(faces.size());
    for (const HullFace& face : faces) {
        if (!face.alive)
            continue;
        std::vector<size_t> triangle(3);
        for (size_t corner = 0; corner < 3; ++corner) {
            const uint32_t sourceIndex = 0 == corner ? face.a : (1 == corner ? face.b : face.c);
            if (std::numeric_limits<uint32_t>::max() == remap[sourceIndex]) {
                remap[sourceIndex] = static_cast<uint32_t>(hull->vertices.size());
                hull->vertices.push_back(points[sourceIndex]);
            }
            triangle[corner] = remap[sourceIndex];
        }
        if (triangle[0] == triangle[1] || triangle[1] == triangle[2] || triangle[0] == triangle[2])
            continue;
        triangles.push_back(std::move(triangle));
    }
    if (hull->vertices.size() < 4 || triangles.size() < 4) {
        *hull = ConvexHullResult();
        return false;
    }

    // Closed by construction, verified anyway: an edge with anything but two
    // triangles is a hull a physics engine will fall through.
    std::unordered_map<uint64_t, uint32_t> edgeUse;
    edgeUse.reserve(triangles.size() * 3);
    for (const auto& triangle : triangles) {
        for (size_t corner = 0; corner < 3; ++corner) {
            const size_t a = triangle[corner];
            const size_t b = triangle[(corner + 1) % 3];
            const uint64_t key = a < b ? (static_cast<uint64_t>(b) << 32) | a : (static_cast<uint64_t>(a) << 32) | b;
            ++edgeUse[key];
        }
    }
    bool watertight = true;
    for (const auto& entry : edgeUse) {
        if (2 != entry.second) {
            watertight = false;
            break;
        }
    }
    hull->triangles = std::move(triangles);
    hull->watertight = watertight;
    return true;
}

bool buildCollisionHull(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    ConvexHullResult* hull)
{
    if (vertices.empty() || faces.empty())
        return false;
    return buildConvexHull(vertices, hull);
}

}
