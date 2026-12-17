#include "cli_gltf_seams.h"

#include "cli_gltf_scene.h"

#include <AutoRemesher/TopologyStats>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <vector>

namespace cli {
namespace {

    constexpr size_t kDiagnosticMeshLimit = 50000;
    constexpr size_t kDiagnosticValenceLimit = 256;
    constexpr double kMinNormalizedVolume = 1e-12;

    using Position = std::array<double, 3>;

    struct HalfEdge {
        uint32_t low;
        uint32_t high;
        uint32_t corner;
        bool forward;
    };

    struct Corner {
        size_t face;
        size_t index;

        [[nodiscard]] Corner next() const { return { face, (index + 1) % 3 }; }
        [[nodiscard]] size_t vertex(const GltfScene& scene) const { return scene.triangles[face][index]; }
    };

    [[nodiscard]] bool differentFinite(double a, double b)
    {
        return std::isfinite(a) && std::isfinite(b) && a != b;
    }

    [[nodiscard]] bool attributeDiffers(const GltfScene& scene, Corner a, Corner b)
    {
        const size_t u = a.vertex(scene);
        const size_t v = b.vertex(scene);
        if (u == v)
            return false;
        if (scene.faceUvs.size() == scene.triangles.size()
            && 3 == scene.faceUvs[a.face].size() && 3 == scene.faceUvs[b.face].size()) {
            const auto& uv = scene.faceUvs[a.face][a.index];
            const auto& other = scene.faceUvs[b.face][b.index];
            if (differentFinite(uv.x(), other.x()) || differentFinite(uv.y(), other.y()))
                return true;
        }
        if (scene.vertexUvs1.size() == scene.vertices.size()) {
            const auto& uv = scene.vertexUvs1[u];
            const auto& other = scene.vertexUvs1[v];
            if (differentFinite(uv[0], other[0]) || differentFinite(uv[1], other[1]))
                return true;
        }
        if (scene.normals.size() == scene.vertices.size()) {
            const auto& n = scene.normals[u];
            const auto& other = scene.normals[v];
            return differentFinite(n.x(), other.x()) || differentFinite(n.y(), other.y())
                || differentFinite(n.z(), other.z());
        }
        return false;
    }

    [[nodiscard]] bool hasAttributeEvidence(const GltfScene& scene, Corner a, Corner b)
    {
        return (scene.faceMaterialIds.size() == scene.triangles.size()
                   && scene.faceMaterialIds[a.face] != scene.faceMaterialIds[b.face])
            || attributeDiffers(scene, a, b.next()) || attributeDiffers(scene, a.next(), b);
    }

    struct Projection {
        std::vector<AutoRemesher::Vector3> vertices;
        std::vector<std::vector<size_t>> triangles;
        std::vector<HalfEdge> halfEdges;
    };

    [[nodiscard]] bool enclosesVolume(const Projection& projected)
    {
        using AutoRemesher::Vector3;
        // Different triangulations of two sides of a flat card can be closed
        // combinatorially. Check actual volume in local, scale-normalized coordinates.
        const auto& origin = projected.vertices.front();
        double extent = 0.0;
        for (const auto& vertex : projected.vertices) {
            const auto delta = vertex - origin;
            extent = std::max({ extent, std::abs(delta.x()), std::abs(delta.y()), std::abs(delta.z()) });
        }
        if (0.0 == extent || !std::isfinite(extent))
            return false;
        long double sixVolume = 0.0L;
        for (const auto& face : projected.triangles) {
            const auto a = (projected.vertices[face[0]] - origin) / extent;
            const auto b = (projected.vertices[face[1]] - origin) / extent;
            const auto c = (projected.vertices[face[2]] - origin) / extent;
            sixVolume += Vector3::dotProduct(a, Vector3::crossProduct(b, c));
        }
        return std::abs(sixVolume) > 6.0 * kMinNormalizedVolume;
    }

    [[nodiscard]] bool projectExactPositions(const GltfScene& scene, Projection& out)
    {
        // std::map compares the finite doubles directly (including -0 == +0).
        // No epsilon: nearby edges may be real narrow gaps.
        std::map<Position, uint32_t> byPosition;
        std::vector<uint32_t> positionOf(scene.vertices.size(), kDiagnosticMeshLimit);
        std::vector<size_t> valences;
        out.vertices.reserve(scene.vertices.size());
        out.triangles.reserve(scene.triangles.size());
        out.halfEdges.reserve(scene.triangles.size() * 3);
        for (const auto& face : scene.triangles) {
            if (3 != face.size())
                return false;
            std::array<uint32_t, 3> projected {};
            for (size_t i = 0; i < face.size(); ++i) {
                const auto vertex = face[i];
                if (vertex >= scene.vertices.size())
                    return false;
                uint32_t& id = positionOf[vertex];
                if (id == kDiagnosticMeshLimit) {
                    const auto& v = scene.vertices[vertex];
                    if (!std::isfinite(v.x()) || !std::isfinite(v.y()) || !std::isfinite(v.z()))
                        return false;
                    const auto [it, inserted] = byPosition.try_emplace(
                        Position { v.x(), v.y(), v.z() }, static_cast<uint32_t>(out.vertices.size()));
                    if (inserted) {
                        out.vertices.push_back(v);
                        valences.push_back(0);
                    }
                    id = it->second;
                }
                if (++valences[id] > kDiagnosticValenceLimit)
                    return false;
                projected[i] = id;
            }
            const auto cornerBase = static_cast<uint32_t>(3 * out.triangles.size());
            for (uint32_t i = 0; i < 3; ++i) {
                const uint32_t from = projected[i];
                const uint32_t to = projected[(i + 1) % 3];
                if (from == to)
                    return false;
                out.halfEdges.push_back({ std::min(from, to), std::max(from, to), cornerBase + i, from < to });
            }
            out.triangles.emplace_back(projected.begin(), projected.end());
        }
        return true;
    }

    [[nodiscard]] bool hasOppositeSplitPairs(const GltfScene& scene, Projection& projected, size_t boundaryEdges)
    {
        auto& edges = projected.halfEdges;
        const auto key = [](const HalfEdge& e) { return std::pair { e.low, e.high }; };
        std::ranges::sort(edges, {}, key);
        size_t splitPairs = 0;
        for (size_t i = 0; i < edges.size(); i += 2) {
            if (i + 1 >= edges.size() || key(edges[i]) != key(edges[i + 1])
                || (i + 2 < edges.size() && key(edges[i]) == key(edges[i + 2]))
                || edges[i].forward == edges[i + 1].forward)
                return false;

            const Corner a { edges[i].corner / 3, edges[i].corner % 3 };
            const Corner b { edges[i + 1].corner / 3, edges[i + 1].corner % 3 };
            if (projected.triangles[a.face][(a.index + 2) % 3] == projected.triangles[b.face][(b.index + 2) % 3])
                return false; // Opposite copies of the same triangle are not a seam.
            if (a.vertex(scene) == b.next().vertex(scene) && a.next().vertex(scene) == b.vertex(scene))
                continue;
            if (!hasAttributeEvidence(scene, a, b))
                return false;
            ++splitPairs;
        }
        return splitPairs * 2 == boundaryEdges;
    }

}

bool hasPossibleGltfAttributeSeams(const GltfScene& scene, size_t boundaryEdges)
{
    if (0 == boundaryEdges || scene.selected >= scene.targets.size()
        || scene.vertices.size() > kDiagnosticMeshLimit || scene.triangles.size() > kDiagnosticMeshLimit)
        return false;

    Projection projected;
    if (!projectExactPositions(scene, projected) || !hasOppositeSplitPairs(scene, projected, boundaryEdges)
        || !enclosesVolume(projected))
        return false;

    const auto stats = AutoRemesher::analyzeTopology(projected.vertices, projected.triangles);
    return 1 == stats.components && 0 == stats.boundaryEdges && 0 == stats.nonManifoldEdges
        && 0 == stats.degenerateFaces && stats.genusWellDefined
        && stats.genusPerComponent.front().vertices == projected.vertices.size();
}

} // namespace cli
