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
#include <core/cover/quadparameterizer_internal.h>
#include <core/geom/featuregraph.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <vector>

namespace AutoRemesher::cover_detail {
namespace {

    constexpr double kLatticeTolerance = 1e-6;
    constexpr size_t kMaxBoundaryEdges = 96;
    constexpr size_t kMaxTrialFaces = 256;

    struct RimWalk {
        std::vector<size_t> corners;
        std::vector<size_t> turns;
        bool interior = false;
    };

    struct Rectangle {
        std::array<double, 2> lower;
        std::array<double, 2> upper;
    };

    const Vector3& position(const SurfaceMesh& mesh, size_t corner)
    {
        return mesh.position(mesh.cornerVertex(corner));
    }

    bool samePosition(const Vector3& a, const Vector3& b, double tolerance)
    {
        return (a - b).length() <= tolerance;
    }

    bool liesOnSide(const Vector3& point, const Vector3& start, const Vector3& axis, double length, double tolerance)
    {
        const Vector3 delta = point - start;
        const double along = Vector3::dotProduct(delta, axis);
        return along >= -tolerance && along <= length + tolerance
            && (delta - axis * along).length() <= tolerance;
    }

    bool backedBySourceSide(const FeatureGraph& source, const Vector3& a, const Vector3& b, double tolerance)
    {
        constexpr auto open = static_cast<uint8_t>(FeatureEdgeKind::OpenBoundary);
        const Vector3 axis = (b - a).normalized();
        return std::ranges::any_of(source.polylines(), [&](const FeaturePolyline& path) {
            if (path.kindMask != open || path.closed || path.points.size() < 2)
                return false;
            if (!(samePosition(path.points.front(), a, tolerance) && samePosition(path.points.back(), b, tolerance))
                && !(samePosition(path.points.front(), b, tolerance) && samePosition(path.points.back(), a, tolerance)))
                return false;
            const double length = (b - a).length();
            return std::ranges::all_of(path.points, [&](const Vector3& point) {
                return liesOnSide(point, a, axis, length, tolerance);
            });
        });
    }

    bool isContinuousAcrossCuts(const SurfaceMesh& mesh, const CutGraph& graph, std::span<const double> uv)
    {
        const auto agrees = [&](size_t first, size_t last) {
            return std::fabs(uv[2 * first] - uv[2 * last]) <= kLatticeTolerance
                && std::fabs(uv[2 * first + 1] - uv[2 * last + 1]) <= kLatticeTolerance;
        };
        for (const size_t corner : graph.orientedSeamCorner) {
            const size_t opposite = mesh.oppositeCorner(corner);
            if (!agrees(corner, mesh.nextCorner(opposite)) || !agrees(mesh.nextCorner(corner), opposite))
                return false;
        }
        return true;
    }

    bool traceSourceRectangles(const CoverContext& ctx, const FeatureGraph& source,
        std::vector<RimWalk>* walks)
    {
        const SurfaceMesh& mesh = ctx.mesh;
        const Vector3 normal = ctx.normals.front();
        if (!std::ranges::all_of(ctx.normals, [&](const Vector3& candidate) {
                return Vector3::dotProduct(candidate, normal) >= 1.0 - 1e-9;
            }))
            return false;

        const double tolerance = 1e-8 * mesh.averageEdgeLength();
        if (!std::isfinite(tolerance) || tolerance <= 0.0)
            return false;
        const Vector3 origin = position(mesh, 0);
        for (size_t c = 0; c < mesh.cornerCount(); ++c)
            if (std::fabs(Vector3::dotProduct(normal, position(mesh, c) - origin)) > tolerance)
                return false;
        std::map<size_t, size_t> outgoing;
        for (size_t c = 0; c < mesh.cornerCount(); ++c) {
            if (!mesh.isBoundaryCorner(c))
                continue;
            if (ctx.cornerConstraints[c] == ConstraintNone
                || !outgoing.emplace(mesh.cornerVertex(c), c).second
                || outgoing.size() > kMaxBoundaryEdges)
                return false;
        }

        while (!outgoing.empty()) {
            const size_t start = outgoing.begin()->first;
            RimWalk& walk = walks->emplace_back();
            size_t vertex = start;
            do {
                const auto it = outgoing.find(vertex);
                if (it == outgoing.end())
                    return false;
                const size_t c = it->second;
                walk.corners.push_back(c);
                outgoing.erase(it);
                vertex = mesh.cornerVertex(mesh.nextCorner(c));
            } while (vertex != start);

            const size_t n = walk.corners.size();
            if (n < 4)
                return false;
            const Vector3 origin = position(mesh, walk.corners.front());
            double signedArea = 0.0;
            for (size_t i = 0; i < n; ++i) {
                const size_t c = walk.corners[i];
                const size_t prev = walk.corners[(i + n - 1) % n];
                signedArea += Vector3::dotProduct(normal, Vector3::crossProduct(position(mesh, prev) - origin, position(mesh, c) - origin));
                if (ctx.cornerConstraints[c] != ctx.cornerConstraints[prev])
                    walk.turns.push_back(c);
            }
            if (walk.turns.size() != 4 || std::fabs(signedArea) <= tolerance * tolerance)
                return false;
            walk.interior = signedArea < 0.0;
            size_t side = 0;
            auto c = std::ranges::find(walk.corners, walk.turns.front());
            for (size_t i = 0; i < 4; ++i) {
                const Vector3& previous = position(mesh, walk.turns[(i + 3) % 4]);
                const Vector3& a = position(mesh, walk.turns[i]);
                const Vector3& b = position(mesh, walk.turns[(i + 1) % 4]);
                const double turnCosine = std::fabs(Vector3::dotProduct((a - previous).normalized(),
                    (b - a).normalized()));
                if (turnCosine > 1e-8 || samePosition(a, b, tolerance)
                    || !backedBySourceSide(source, a, b, tolerance))
                    return false;
                const Vector3 axis = (b - a).normalized();
                const double length = (b - a).length();
                do {
                    if (!liesOnSide(position(mesh, *c), a, axis, length, tolerance))
                        return false;
                    if (++c == walk.corners.end())
                        c = walk.corners.begin();
                    if (++side > n)
                        return false;
                } while (*c != walk.turns[(i + 1) % 4]);
            }
        }
        return walks->size() >= 3 && std::ranges::count(*walks, false, &RimWalk::interior) == 1;
    }

    Rectangle rimBounds(const RimWalk& walk, const std::span<const double> uv)
    {
        const size_t first = 2 * walk.turns.front();
        Rectangle box { { uv[first], uv[first + 1] }, { uv[first], uv[first + 1] } };
        for (const size_t corner : walk.turns) {
            for (size_t dir = 0; dir < 2; ++dir) {
                box.lower[dir] = std::min(box.lower[dir], uv[2 * corner + dir]);
                box.upper[dir] = std::max(box.upper[dir], uv[2 * corner + dir]);
            }
        }
        return box;
    }

    bool hasZeroWidth(const Rectangle& box)
    {
        return box.upper[0] - box.lower[0] < kLatticeTolerance
            || box.upper[1] - box.lower[1] < kLatticeTolerance;
    }

    bool hasFourLatticeCorners(const RimWalk& walk, const Rectangle& box, std::span<const double> uv)
    {
        unsigned corners = 0;
        for (const size_t corner : walk.turns) {
            unsigned quadrant = 0;
            for (size_t dir = 0; dir < 2; ++dir) {
                const double coordinate = uv[2 * corner + dir];
                if (std::fabs(coordinate - std::round(coordinate)) > kLatticeTolerance)
                    return false;
                if (std::fabs(coordinate - box.upper[dir]) <= kLatticeTolerance)
                    quadrant |= 1u << dir;
                else if (std::fabs(coordinate - box.lower[dir]) > kLatticeTolerance)
                    return false;
            }
            corners |= 1u << quadrant;
        }
        return corners == 0b1111;
    }

    bool fitSeparateApertures(const std::vector<RimWalk>& walks, std::span<const double> uv)
    {
        const auto perimeter = std::ranges::find(walks, false, &RimWalk::interior);
        const Rectangle outerBox = rimBounds(*perimeter, uv);
        std::vector<Rectangle> holes;
        for (const RimWalk& walk : walks) {
            const Rectangle box = rimBounds(walk, uv);
            if (hasZeroWidth(box) || !hasFourLatticeCorners(walk, box, uv))
                return false;
            if (!walk.interior)
                continue;
            for (size_t dir = 0; dir < 2; ++dir) {
                if (box.lower[dir] - outerBox.lower[dir] < 1.0 - kLatticeTolerance
                    || outerBox.upper[dir] - box.upper[dir] < 1.0 - kLatticeTolerance)
                    return false;
            }
            for (const Rectangle& hole : holes) {
                const double separation = std::max({ box.lower[0] - hole.upper[0], box.lower[1] - hole.upper[1],
                    hole.lower[0] - box.upper[0], hole.lower[1] - box.upper[1] });
                if (separation < 1.0 - kLatticeTolerance)
                    return false;
            }
            holes.push_back(box);
        }
        return true;
    }

    bool fitsFaceBudget(std::span<const double> uv, size_t targetQuads)
    {
        double doubleArea = 0.0;
        for (size_t a = 0; a < uv.size(); a += 6) {
            const double bx = uv[a + 2] - uv[a], by = uv[a + 3] - uv[a + 1];
            const double cx = uv[a + 4] - uv[a], cy = uv[a + 5] - uv[a + 1];
            const double area = bx * cy - cx * by;
            if (!std::isfinite(area) || area <= kLatticeTolerance)
                return false;
            doubleArea += area;
        }
        return doubleArea <= 2.0 * static_cast<double>(targetQuads) + kLatticeTolerance;
    }

    void preferOneCellWidths(const CoverContext& ctx, const RimWalk& walk,
        std::vector<RimWidthEnergy>* widths)
    {
        for (size_t side = 0; side < walk.turns.size(); ++side) {
            const size_t first = walk.turns[side];
            const size_t last = walk.turns[(side + 1) % walk.turns.size()];
            const size_t face = ctx.mesh.cornerFace(first);
            const size_t direction = (ctx.cornerConstraints[first] == ConstraintV) ? 0 : 1;
            const Vector3 edge = position(ctx.mesh, last) - position(ctx.mesh, first);
            const Vector3 basis = (direction == 0)
                ? ctx.field[face]
                : Vector3::crossProduct(ctx.normals[face], ctx.field[face]).normalized();
            const double directionalScale = (direction == 0) ? ctx.scalingU[face] : ctx.scalingV[face];
            const double faceScale = (ctx.faceScaling.size() == ctx.mesh.faceCount())
                ? std::max(1e-12, ctx.faceScaling[face])
                : 1.0;
            const double span = Vector3::dotProduct(basis, edge) / (ctx.scale * faceScale * directionalScale);
            if (std::fabs(span) > kLatticeTolerance && std::fabs(span) < 1.0)
                widths->push_back({ first, last, direction, std::copysign(1.0, span) });
        }
    }

    bool makeRetry(const CoverContext& ctx, const CutGraph& graph, const std::vector<RimWalk>& walks,
        std::span<const double> uv, OpenRimRetry* retry)
    {
        const RimWalk* collapsed = nullptr;
        for (const RimWalk& walk : walks) {
            if (!hasZeroWidth(rimBounds(walk, uv)))
                continue;
            if (!walk.interior || collapsed != nullptr)
                return false;
            collapsed = &walk;
        }
        if (collapsed == nullptr)
            return false;

        const RimWalk* neighbor = nullptr;
        size_t anchor = SurfaceMesh::npos;
        double closest = ctx.scale * 2.0;
        for (const RimWalk& walk : walks) {
            if (!walk.interior || &walk == collapsed)
                continue;
            for (const size_t c : walk.turns) {
                for (const size_t d : collapsed->turns) {
                    const double distance = (position(ctx.mesh, c) - position(ctx.mesh, d)).length();
                    if (distance < closest || (distance == closest && c < anchor)) {
                        closest = distance;
                        anchor = c;
                        neighbor = &walk;
                    }
                }
            }
        }
        if (neighbor == nullptr)
            return false;
        retry->anchorCut = graph.cutVertexOfCorner[anchor];
        preferOneCellWidths(ctx, *collapsed, &retry->widths);
        preferOneCellWidths(ctx, *neighbor, &retry->widths);
        return !retry->widths.empty();
    }

} // namespace

bool canConsiderFlatOpenRims(const SurfaceMesh& mesh, const FeatureGraph* source)
{
    constexpr size_t kMinSourceSides = 3 * 4;
    constexpr size_t kMaxSourcePolylines = 64;
    constexpr size_t kMaxSourceSegments = 4096;
    if (mesh.faceCount() == 0 || mesh.faceCount() > kMaxTrialFaces || source == nullptr)
        return false;
    const size_t sides = source->polylines().size();
    return sides >= kMinSourceSides && sides <= kMaxSourcePolylines
        && source->segments().size() <= kMaxSourceSegments;
}

bool recoverFlatOpenRims(const CoverContext& ctx, const CutGraph& graph,
    const FeatureGraph& source, size_t targetQuads, std::vector<double>* cornerUvValues)
{
    if (!canConsiderFlatOpenRims(ctx.mesh, &source)
        || !std::ranges::all_of(ctx.rotation, [](int turn) { return turn == 0; })
        || !isContinuousAcrossCuts(ctx.mesh, graph, *cornerUvValues))
        return false;
    std::vector<RimWalk> walks;
    OpenRimRetry retry {};
    if (!traceSourceRectangles(ctx, source, &walks)
        || !makeRetry(ctx, graph, walks, *cornerUvValues, &retry))
        return false;

    // A phase based on an already integer source turn removes the unnecessary
    // integer pin at the unrelated first interior vertex. The one retry solves
    // and certifies its seam and feature equations in the new phase.
    MixedIntegerLeastSquares solver(2 * graph.cutVertexCount + 2 * graph.seamArcCount);
    prepareQuadCover(ctx, graph, &solver, nullptr, &retry);
    std::vector<double> trial;
    constexpr double kRetryStationarity = 1e-7;
    if (!solvePreparedQuadCover(&solver, graph, ctx.scale, ctx.scale, ctx.mesh.cornerCount(), false, nullptr,
            &trial, nullptr, kRetryStationarity)
        || !isContinuousAcrossCuts(ctx.mesh, graph, trial)
        || !fitSeparateApertures(walks, trial) || !fitsFaceBudget(trial, targetQuads))
        return false;

    cornerUvValues->swap(trial);
    return true;
}

} // namespace AutoRemesher::cover_detail
