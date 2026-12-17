#ifndef AUTO_REMESHER_TEXTUREBAKER_HITGRID_H
#define AUTO_REMESHER_TEXTUREBAKER_HITGRID_H

#include <AutoRemesher/TangentSpace>
#include <AutoRemesher/TextureBaker>
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace AutoRemesher {
namespace baker_hitgrid {

    // One low-poly triangle in the material's UV atlas: corners, UVs, and --
    // when the low face carries them -- the split corner normals the shading
    // frame is built from.
    struct LowTriangle {
        size_t v[3];
        size_t face;
        size_t fanCorner;
        Vector2 uv[3];
        Vector3 n[3];
        bool hasCornerNormals = false;
    };

    // Low-poly triangles of one material and their UV-space rasterization.
    // owner[texel] < 0 means uncovered; otherwise it indexes triangles and
    // bary1/bary2 hold that triangle's w1/w2 at the texel centre (w0 = 1 - w1 - w2).
    struct LowUvRaster {
        std::vector<LowTriangle> triangles;
        std::vector<int32_t> owner;
        std::vector<float> bary1;
        std::vector<float> bary2;
    };

    // Triangulates the material's low faces (fan around corner 0) and
    // rasterises them at options.resolution, keeping the first triangle that
    // covers each texel centre.  Returns an empty raster when the resolution
    // or low mesh is missing or no triangle survives.
    LowUvRaster rasterizeLowUv(const TextureBakeInput& input, const TextureBakeOptions& options);

    // Low-poly surface values at one raster-covered texel: the interpolated
    // position, the flat geometric normal, and the interpolated shading normal
    // (corner normals when present, else vertex normals when aligned, else the
    // flat normal).
    struct LowSurfacePoint {
        Vector3 point;
        Vector3 flatNormal;
        Vector3 shadingNormal;
    };

    LowSurfacePoint evaluateLowTexel(const LowUvRaster& raster, size_t texel,
        const std::vector<Vector3>& lowVertices,
        const std::vector<Vector3>& lowVertexNormals);

    struct BakeTangentFrame {
        Vector3 tangent;
        Vector3 bitangent;
    };

    // Per-triangle UV frame, using the same signed UV derivatives as the
    // exported corner tangents.  uv has three entries in vertex order.
    BakeTangentFrame makeTangentFrame(const Vector3& a, const Vector3& b, const Vector3& c,
        const Vector2* uv, const Vector3& normal);

    BakeTangentFrame evaluateLowTangentFrame(const LowUvRaster& raster, size_t texel,
        const std::vector<Vector3>& vertices, const Vector3& normal,
        const std::vector<std::vector<UvTangent>>* faceTangents);

    // One projection result for a covered low-poly texel.  The hit follows the
    // historical gated-first rule: the nearest candidate passing the normal and
    // material gates when one exists, otherwise the nearest candidate regardless
    // of the gates (fallback).  gated distinguishes the two; triangle == 0xffffffffu
    // means no candidate was found.
    struct ProjectionHit {
        uint32_t triangle = 0xffffffffu;
        double bary[3] = { 0.0, 0.0, 0.0 };
        bool gated = false;

        bool valid() const
        {
            return triangle != 0xffffffffu;
        }
    };

    // Spatial grid over the high-poly triangle soup for nearest-surface
    // projection.  Borrows the vertex, triangle and material arrays for the
    // object's lifetime.
    class HighSurfaceIndex {
    public:
        HighSurfaceIndex(const std::vector<Vector3>& vertices,
            const std::vector<std::vector<size_t>>& triangles,
            const std::vector<int>& materials);
        ~HighSurfaceIndex();
        HighSurfaceIndex(HighSurfaceIndex&&) noexcept;
        HighSurfaceIndex& operator=(HighSurfaceIndex&&) noexcept;
        HighSurfaceIndex(const HighSurfaceIndex&) = delete;
        HighSurfaceIndex& operator=(const HighSurfaceIndex&) = delete;

        // True when the high mesh produced at least one occupied cell.
        bool empty() const;

        // Finds the nearest high-poly triangle for a low-poly point.  normal is
        // the low-poly flat normal the normal gate is evaluated against.
        ProjectionHit project(const Vector3& point, const Vector3& normal,
            int material, const TextureBakeOptions& options) const;

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };

} // namespace baker_hitgrid
} // namespace AutoRemesher

#endif
