#ifndef AUTO_REMESHER_CLI_VERTEX_BAKE_UV_H
#define AUTO_REMESHER_CLI_VERTEX_BAKE_UV_H

#include <AutoRemesher/Vector2>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace cli {

inline bool isBakeAtlasCoordinate(double value)
{
    // Compare the IEEE-754 binary64 encoding so /fp:fast cannot assume away a
    // NaN or infinity before the range check. Both encodings of zero are valid.
    static_assert(std::numeric_limits<double>::is_iec559 && sizeof(double) == sizeof(uint64_t));
    constexpr uint64_t negativeZero = uint64_t { 1 } << 63;
    const auto bits = std::bit_cast<uint64_t>(value);
    return bits <= std::bit_cast<uint64_t>(1.0) || bits == negativeZero;
}

inline std::optional<std::vector<std::vector<AutoRemesher::Vector2>>> makeVertexBakeAtlas(
    std::span<const AutoRemesher::Vector2> vertexUvs,
    std::span<const std::vector<size_t>> faces, size_t vertexCount, size_t resolution)
{
    if (vertexUvs.empty() || vertexUvs.size() != vertexCount || faces.empty() || resolution == 0)
        return std::nullopt;
    if (!std::ranges::all_of(vertexUvs, [](const auto& uv) {
            return isBakeAtlasCoordinate(uv.x()) && isBakeAtlasCoordinate(uv.y());
        }))
        return std::nullopt;

    std::vector<std::vector<AutoRemesher::Vector2>> corners;
    corners.reserve(faces.size());
    const double texelsPerAxis = static_cast<double>(resolution);
    for (const auto& face : faces) {
        if (face.size() < 3)
            return std::nullopt;
        auto& faceUvs = corners.emplace_back();
        faceUvs.reserve(face.size());
        for (const size_t vertex : face) {
            if (vertex >= vertexUvs.size())
                return std::nullopt;
            faceUvs.push_back(vertexUvs[vertex]);
        }
        // The same fan and texel-space degeneracy rule the baker rasterizes.
        const auto origin = faceUvs.front() * texelsPerAxis;
        for (size_t k = 2; k < faceUvs.size(); ++k) {
            const auto u = faceUvs[k - 1] * texelsPerAxis - origin;
            const auto v = faceUvs[k] * texelsPerAxis - origin;
            if (std::abs(u.x() * v.y() - u.y() * v.x()) < 1e-12)
                return std::nullopt;
        }
    }
    return corners;
}

} // namespace cli

#endif
