#ifndef AUTO_REMESHER_CLI_CREASE_GROUPS_H
#define AUTO_REMESHER_CLI_CREASE_GROUPS_H

#include <AutoRemesher/Vector3>

#include <algorithm>
#include <cmath>
#include <map>
#include <numbers>
#include <numeric>
#include <utility>
#include <vector>

namespace cli {

inline std::vector<int> creaseFaceGroups(
    const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces, double thresholdDegrees)
{
    using AutoRemesher::Vector3;
    if (!std::isfinite(thresholdDegrees) || thresholdDegrees <= 0.0) {
        std::vector<int> separate(faces.size());
        std::iota(separate.begin(), separate.end(), 0);
        return separate;
    }
    struct EdgeFaces {
        size_t first = 0;
        size_t second = 0;
        size_t count = 0;
    };
    std::map<std::pair<size_t, size_t>, EdgeFaces> edges;
    std::vector<Vector3> normals(faces.size());
    for (size_t face = 0; face < faces.size(); ++face) {
        const auto& corners = faces[face];
        if (corners.size() < 3)
            continue;
        const auto& origin = vertices[corners.front()];
        Vector3 area;
        for (size_t i = 1; i + 1 < corners.size(); ++i)
            area += Vector3::crossProduct(vertices[corners[i]] - origin,
                vertices[corners[i + 1]] - origin);
        if (const double length = area.length(); length > 0.0 && std::isfinite(length))
            normals[face] = area / length;
        for (size_t i = 0; i < corners.size(); ++i) {
            const size_t a = corners[i];
            const size_t b = corners[(i + 1) % corners.size()];
            if (a == b)
                continue;
            auto& edge = edges[std::minmax(a, b)];
            if (edge.count == 0)
                edge.first = face;
            else if (edge.count == 1)
                edge.second = face;
            ++edge.count;
        }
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
    const double minimumDot = std::cos(std::clamp(thresholdDegrees, 0.0, 180.0)
        * std::numbers::pi_v<double> / 180.0);
    for (const auto& entry : edges) {
        const auto& edge = entry.second;
        if (edge.count != 2 || edge.first == edge.second)
            continue;
        const auto& a = normals[edge.first];
        const auto& b = normals[edge.second];
        if (a.lengthSquared() > 0.0 && b.lengthSquared() > 0.0
            && std::clamp(Vector3::dotProduct(a, b), -1.0, 1.0) > minimumDot)
            parent[root(edge.second)] = root(edge.first);
    }

    std::vector<int> rootIds(faces.size(), -1);
    std::vector<int> groupIds;
    groupIds.reserve(faces.size());
    int nextId = 0;
    for (size_t face = 0; face < faces.size(); ++face) {
        int& id = rootIds[root(face)];
        if (id < 0)
            id = nextId++;
        groupIds.push_back(id);
    }
    return groupIds;
}

} // namespace cli

#endif
