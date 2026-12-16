#ifndef AUTO_REMESHER_CLI_OBJ_POLYGON_H
#define AUTO_REMESHER_CLI_OBJ_POLYGON_H

#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <numeric>
#include <vector>

namespace cli::obj_polygon {

using CornerTriangle = std::array<size_t, 3>;
using AutoRemesher::Vector2;
using AutoRemesher::Vector3;

enum class Triangulation {
    Invalid,
    Fan,
    Ears,
};

inline double turn(const Vector2& a, const Vector2& b, const Vector2& c)
{
    return (b.x() - a.x()) * (c.y() - a.y()) - (b.y() - a.y()) * (c.x() - a.x());
}

// Inputs have been translated and scaled to a unit extent.
inline constexpr double epsilon = 32.0 * std::numeric_limits<double>::epsilon();

inline bool onSegment(const Vector2& a, const Vector2& b, const Vector2& p)
{
    return std::fabs(turn(a, b, p)) <= epsilon
        && p.x() >= std::min(a.x(), b.x()) - epsilon
        && p.x() <= std::max(a.x(), b.x()) + epsilon
        && p.y() >= std::min(a.y(), b.y()) - epsilon
        && p.y() <= std::max(a.y(), b.y()) + epsilon;
}

inline bool segmentsIntersect(const Vector2& a, const Vector2& b, const Vector2& c, const Vector2& d)
{
    const auto opposite = [](double x, double y) {
        return (x > epsilon && y < -epsilon) || (x < -epsilon && y > epsilon);
    };
    return (opposite(turn(a, b, c), turn(a, b, d)) && opposite(turn(c, d, a), turn(c, d, b)))
        || onSegment(a, b, c) || onSegment(a, b, d) || onSegment(c, d, a) || onSegment(c, d, b);
}

// Emit polygon-local corner indices so callers can apply the same permutation to
// positions, UVs and normals. Invalid polygons must not leak partial triangles.
inline Triangulation triangulate(const std::vector<Vector3>& vertices,
    const std::vector<size_t>& corners, std::vector<CornerTriangle>* ears)
{
    ears->clear();
    const size_t n = corners.size();
    if (n < 3)
        return Triangulation::Invalid;
    if (n == 3)
        return Triangulation::Fan;

    const Vector3 origin = vertices[corners.front()];
    double extent = 0.0;
    for (const size_t index : corners) {
        const Vector3 offset = vertices[index] - origin;
        for (int axis = 0; axis < 3; ++axis) {
            if (!std::isfinite(offset[axis]))
                return Triangulation::Invalid;
            extent = std::max(extent, std::fabs(offset[axis]));
        }
    }
    if (!(extent > 0.0))
        return Triangulation::Invalid;

    // The summed signed triangle normals give the polygon's projected areas.
    // Dropping the dominant axis keeps the largest usable 2-D projection.
    const auto normalized = [&](size_t corner) {
        const Vector3 p = vertices[corners[corner]] - origin;
        return Vector3(p.x() / extent, p.y() / extent, p.z() / extent);
    };
    Vector3 normal;
    Vector3 previous = normalized(1);
    for (size_t i = 2; i < n; ++i) {
        const Vector3 next = normalized(i);
        normal += Vector3::crossProduct(previous, next);
        previous = next;
    }
    int drop = 0;
    for (int axis = 1; axis < 3; ++axis) {
        if (std::fabs(normal[axis]) > std::fabs(normal[drop]))
            drop = axis;
    }
    if (std::fabs(normal[drop]) <= epsilon)
        return Triangulation::Invalid;
    const double winding = normal[drop] > 0.0 ? 1.0 : -1.0;
    const auto project = [&](size_t corner) {
        const Vector3 p = normalized(corner);
        return Vector2(p[(drop + 1) % 3], p[(drop + 2) % 3]);
    };
    const auto oriented = [&](const Vector2& a, const Vector2& b, const Vector2& c) {
        return winding * turn(a, b, c);
    };

    // The historical fan is exact for convex loops. Check that its rays stay
    // in the first corner's convex wedge and advance in order: local turns
    // alone can also accept a self-crossing star. No ear buffer on this path.
    const Vector2 first = project(0);
    const Vector2 second = project(1);
    const Vector2 last = project(n - 1);
    bool convex = oriented(first, second, last) > epsilon;
    for (size_t i = 1; i + 1 < n && convex; ++i) {
        const Vector2 before = project(i - 1);
        const Vector2 current = project(i);
        const Vector2 after = project(i + 1);
        convex = oriented(first, current, after) > epsilon
            && oriented(first, second, current) >= -epsilon
            && oriented(first, current, last) >= -epsilon
            && oriented(before, current, after) >= -epsilon;
    }
    if (convex && oriented(project(n - 2), last, first) >= -epsilon)
        return Triangulation::Fan;

    std::vector<Vector2> points;
    points.reserve(n);
    for (size_t i = 0; i < n; ++i)
        points.push_back(project(i));
    for (size_t i = 0; i < n; ++i) {
        const size_t next = (i + 1) % n;
        if (std::fabs(points[i].x() - points[next].x()) <= epsilon
            && std::fabs(points[i].y() - points[next].y()) <= epsilon)
            return Triangulation::Invalid;
        // Collinear continuation is fine; adjacent edges that double back are not.
        const Vector2& before = points[(i + n - 1) % n];
        if (onSegment(before, points[i], points[next]) || onSegment(points[i], points[next], before))
            return Triangulation::Invalid;
        for (size_t j = i + 2; j < n; ++j) {
            const size_t end = (j + 1) % n;
            if (end != i && segmentsIntersect(points[i], points[next], points[j], points[end]))
                return Triangulation::Invalid;
        }
    }

    std::vector<size_t> ring(n);
    std::iota(ring.begin(), ring.end(), size_t { 0 });
    ears->reserve(n - 2);
    while (ring.size() > 3) {
        bool clipped = false;
        for (size_t i = 0; i < ring.size(); ++i) {
            const size_t a = ring[(i + ring.size() - 1) % ring.size()];
            const size_t b = ring[i];
            const size_t c = ring[(i + 1) % ring.size()];
            if (oriented(points[a], points[b], points[c]) <= epsilon)
                continue;
            const bool containsCorner = std::ranges::any_of(ring, [&](size_t q) {
                return q != a && q != b && q != c
                    && oriented(points[a], points[b], points[q]) >= -epsilon
                    && oriented(points[b], points[c], points[q]) >= -epsilon
                    && oriented(points[c], points[a], points[q]) >= -epsilon;
            });
            if (containsCorner)
                continue;
            ears->push_back({ a, b, c });
            ring.erase(ring.begin() + static_cast<std::ptrdiff_t>(i));
            clipped = true;
            break;
        }
        if (!clipped) {
            ears->clear();
            return Triangulation::Invalid;
        }
    }
    if (oriented(points[ring[0]], points[ring[1]], points[ring[2]]) <= epsilon) {
        ears->clear();
        return Triangulation::Invalid;
    }
    ears->push_back({ ring[0], ring[1], ring[2] });
    return Triangulation::Ears;
}

} // namespace cli::obj_polygon
#endif
