#ifndef AUTO_REMESHER_CLI_UV_CHART_GROUPS_H
#define AUTO_REMESHER_CLI_UV_CHART_GROUPS_H

#include <AutoRemesher/Vector2>

#include <array>
#include <cmath>
#include <map>
#include <numeric>
#include <optional>
#include <utility>
#include <vector>

namespace cli {

inline std::optional<std::vector<int>> uvChartFaceGroups(
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<AutoRemesher::Vector2>>& uv)
{
    using AutoRemesher::Vector2;
    if (faces.empty() || faces.size() != uv.size())
        return std::nullopt;
    struct EdgeUse {
        size_t face;
        Vector2 atLow;
        Vector2 atHigh;
    };
    struct EdgeUses {
        std::array<EdgeUse, 2> firstTwo {};
        size_t count = 0;
    };
    std::map<std::pair<size_t, size_t>, EdgeUses> edges;
    for (size_t face = 0; face < faces.size(); ++face) {
        const auto& vertices = faces[face];
        const auto& corners = uv[face];
        if (vertices.size() < 3 || corners.size() != vertices.size())
            return std::nullopt;
        double doubledArea = 0.0;
        for (size_t i = 0; i < corners.size(); ++i) {
            const auto next = (i + 1) % corners.size();
            const auto a = vertices[i];
            const auto b = vertices[next];
            const auto& u = corners[i];
            const auto& v = corners[next];
            if (a == b || !std::isfinite(u.x()) || !std::isfinite(u.y())
                || (u.x() == v.x() && u.y() == v.y()))
                return std::nullopt;
            const double ux = u.x() - corners.front().x();
            const double uy = u.y() - corners.front().y();
            const double vx = v.x() - corners.front().x();
            const double vy = v.y() - corners.front().y();
            doubledArea += ux * vy - uy * vx;
            auto& uses = edges[a < b ? std::pair { a, b } : std::pair { b, a }];
            if (uses.count < uses.firstTwo.size())
                uses.firstTwo[uses.count] = a < b ? EdgeUse { face, u, v } : EdgeUse { face, v, u };
            ++uses.count;
        }
        if (!std::isfinite(doubledArea) || doubledArea == 0.0)
            return std::nullopt;
    }
    std::vector<size_t> parent(faces.size());
    std::iota(parent.begin(), parent.end(), size_t { 0 });
    const auto root = [&parent](size_t i) {
        while (parent[i] != i) {
            parent[i] = parent[parent[i]];
            i = parent[i];
        }
        return i;
    };
    const auto sameUv = [](const Vector2& a, const Vector2& b) {
        constexpr double tolerance = 1.0e-6;
        return std::fabs(a.x() - b.x()) <= tolerance && std::fabs(a.y() - b.y()) <= tolerance;
    };
    for (const auto& entry : edges) {
        const auto& uses = entry.second;
        if (uses.count != 2)
            continue;
        const auto& a = uses.firstTwo[0];
        const auto& b = uses.firstTwo[1];
        if (a.face != b.face && sameUv(a.atLow, b.atLow) && sameUv(a.atHigh, b.atHigh))
            parent[root(b.face)] = root(a.face);
    }
    std::vector<int> rootIds(faces.size(), -1);
    std::vector<int> ids;
    ids.reserve(faces.size());
    int nextId = 0;
    for (size_t face = 0; face < faces.size(); ++face) {
        int& id = rootIds[root(face)];
        if (id < 0)
            id = nextId++;
        ids.push_back(id);
    }
    return ids;
}

} // namespace cli
#endif
