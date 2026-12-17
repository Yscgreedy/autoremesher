#include <core/geom/trianglequery.h>
#include <core/param/texturebaker_hitgrid.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AutoRemesher {
namespace baker_hitgrid {

    namespace {

        const std::vector<Vector3> kNoVectors;
        const std::vector<std::vector<size_t>> kNoFaces;
        const std::vector<std::vector<Vector2>> kNoCornerUvs;
        const std::vector<std::vector<Vector3>> kNoCornerNormals;
        const std::vector<int> kNoIds;

        struct CellKey {
            int x = 0;
            int y = 0;
            int z = 0;
            bool operator==(const CellKey& other) const
            {
                return x == other.x && y == other.y && z == other.z;
            }
            bool operator<(const CellKey& other) const
            {
                if (x != other.x)
                    return x < other.x;
                if (y != other.y)
                    return y < other.y;
                return z < other.z;
            }
        };

        struct CellKeyHash {
            size_t operator()(const CellKey& key) const
            {
                size_t hash = 1469598103934665603ull;
                const auto mix = [&hash](int value) {
                    hash ^= static_cast<size_t>(static_cast<unsigned int>(value));
                    hash *= 1099511628211ull;
                };
                mix(key.x);
                mix(key.y);
                mix(key.z);
                return hash;
            }
        };

        // CSR-style flat spatial grid: per-cell triangle lists are concatenated in
        // one array and the hash maps a cell to its [begin, end) slice.  Triangle
        // order inside a cell is sorted by index, matching the old map-of-vectors
        // traversal order so projection ties resolve identically.
        struct Grid {
            Vector3 minimum;
            double cellSize = 1.0;
            std::unordered_map<CellKey, std::pair<size_t, size_t>, CellKeyHash> ranges;
            std::vector<uint32_t> cellTriangles;
            // Rings of cells searched around the query cell before the texel is
            // reported unmatched.  A bound on the cost, not a tuning knob: a source
            // triangle further than this from every low-poly point cannot matter.
            int maxRing = 12;

            bool empty() const
            {
                return cellTriangles.empty();
            }
        };

        int cellOf(double value, double origin, double cellSize)
        {
            return static_cast<int>(std::floor((value - origin) / cellSize));
        }

        Grid buildGrid(const std::vector<Vector3>& vertices,
            const std::vector<std::vector<size_t>>& triangles)
        {
            Grid grid;
            if (vertices.empty() || triangles.empty())
                return grid;
            Vector3 low = vertices[0];
            Vector3 high = vertices[0];
            for (const Vector3& vertex : vertices) {
                for (int axis = 0; axis < 3; ++axis) {
                    low[axis] = std::min(low[axis], vertex[axis]);
                    high[axis] = std::max(high[axis], vertex[axis]);
                }
            }
            grid.minimum = low;
            const double diagonal = (high - low).length();
            grid.cellSize = std::max(1e-12, diagonal / std::max(1.0, std::cbrt(static_cast<double>(triangles.size()))));
            std::vector<std::pair<CellKey, uint32_t>> entries;
            entries.reserve(triangles.size() * 2);
            for (size_t index = 0; index < triangles.size(); ++index) {
                const std::vector<size_t>& triangle = triangles[index];
                if (triangle.size() != 3)
                    continue;
                Vector3 triangleLow = vertices[triangle[0]];
                Vector3 triangleHigh = triangleLow;
                for (int k = 1; k < 3; ++k) {
                    const Vector3& vertex = vertices[triangle[k]];
                    for (int axis = 0; axis < 3; ++axis) {
                        triangleLow[axis] = std::min(triangleLow[axis], vertex[axis]);
                        triangleHigh[axis] = std::max(triangleHigh[axis], vertex[axis]);
                    }
                }
                const int x0 = cellOf(triangleLow.x(), low.x(), grid.cellSize);
                const int y0 = cellOf(triangleLow.y(), low.y(), grid.cellSize);
                const int z0 = cellOf(triangleLow.z(), low.z(), grid.cellSize);
                const int x1 = cellOf(triangleHigh.x(), low.x(), grid.cellSize);
                const int y1 = cellOf(triangleHigh.y(), low.y(), grid.cellSize);
                const int z1 = cellOf(triangleHigh.z(), low.z(), grid.cellSize);
                for (int x = x0; x <= x1; ++x)
                    for (int y = y0; y <= y1; ++y)
                        for (int z = z0; z <= z1; ++z)
                            entries.push_back({ CellKey { x, y, z }, static_cast<uint32_t>(index) });
            }
            std::sort(entries.begin(), entries.end(),
                [](const std::pair<CellKey, uint32_t>& first, const std::pair<CellKey, uint32_t>& second) {
                    if (first.first < second.first)
                        return true;
                    if (second.first < first.first)
                        return false;
                    return first.second < second.second;
                });
            grid.cellTriangles.reserve(entries.size());
            grid.ranges.reserve(entries.size());
            for (size_t i = 0; i < entries.size();) {
                size_t end = i;
                while (end < entries.size() && entries[end].first == entries[i].first)
                    ++end;
                const size_t begin = grid.cellTriangles.size();
                for (size_t k = i; k < end; ++k)
                    grid.cellTriangles.push_back(entries[k].second);
                grid.ranges.emplace(entries[i].first, std::make_pair(begin, grid.cellTriangles.size()));
                i = end;
            }
            return grid;
        }

        struct Hit {
            uint32_t triangle = 0xffffffffu;
            double bary[3] = { 0.0, 0.0, 0.0 };
            double distanceSquared = std::numeric_limits<double>::infinity();
            bool gated = false;
        };

        constexpr double kDistanceSquaredTie = 1e-18;

        bool closer(const Hit& candidate, const Hit& best)
        {
            if (best.triangle == 0xffffffffu)
                return true;
            if (candidate.distanceSquared < best.distanceSquared - kDistanceSquaredTie)
                return true;
            if (candidate.distanceSquared > best.distanceSquared + kDistanceSquaredTie)
                return false;
            return candidate.triangle < best.triangle;
        }

        ProjectionHit queryGrid(const Grid& grid, const std::vector<Vector3>& vertices,
            const std::vector<std::vector<size_t>>& triangles, const std::vector<int>& materials,
            const Vector3& point, const Vector3& normal, int material, const TextureBakeOptions& options)
        {
            Hit bestGated;
            Hit bestAny;
            const CellKey center { cellOf(point.x(), grid.minimum.x(), grid.cellSize),
                cellOf(point.y(), grid.minimum.y(), grid.cellSize),
                cellOf(point.z(), grid.minimum.z(), grid.cellSize) };
            for (int ring = 0; ring <= grid.maxRing; ++ring) {
                for (int x = center.x - ring; x <= center.x + ring; ++x) {
                    for (int y = center.y - ring; y <= center.y + ring; ++y) {
                        for (int z = center.z - ring; z <= center.z + ring; ++z) {
                            if (ring > 0 && std::max(std::abs(x - center.x), std::max(std::abs(y - center.y), std::abs(z - center.z))) != ring)
                                continue;
                            const auto found = grid.ranges.find(CellKey { x, y, z });
                            if (found == grid.ranges.end())
                                continue;
                            for (size_t slot = found->second.first; slot < found->second.second; ++slot) {
                                const uint32_t triangleIndex = grid.cellTriangles[slot];
                                const std::vector<size_t>& triangle = triangles[triangleIndex];
                                const Vector3& a = vertices[triangle[0]];
                                const Vector3& b = vertices[triangle[1]];
                                const Vector3& c = vertices[triangle[2]];
                                Hit hit;
                                hit.triangle = triangleIndex;
                                hit.distanceSquared = AutoRemesher::geom_detail::closestPointOnTriangleSq(point, a, b, c,
                                    &hit.bary[0], &hit.bary[1], &hit.bary[2]);
                                const Vector3 faceNormal = Vector3::crossProduct(b - a, c - a);
                                const double normalLength = faceNormal.length();
                                const bool normalPass = normalLength > 1e-15
                                    && Vector3::dotProduct(faceNormal / normalLength, normal) >= options.normalCosine;
                                bool materialPass = true;
                                if (options.requireSameMaterial && material >= 0 && triangleIndex < materials.size())
                                    materialPass = materials[triangleIndex] < 0 || materials[triangleIndex] == material;
                                hit.gated = normalPass && materialPass;
                                if (hit.gated && closer(hit, bestGated))
                                    bestGated = hit;
                                if (closer(hit, bestAny))
                                    bestAny = hit;
                            }
                        }
                    }
                }
                // Unseen cells are at least ring cells away. Leave a half-cell
                // margin for rounding and allow unseen lower indices to win ties.
                const double unseenDistance = (ring - 0.5) * grid.cellSize;
                if (ring > 0 && bestGated.distanceSquared + kDistanceSquaredTie < unseenDistance * unseenDistance)
                    break;
            }
            const Hit* chosen = bestGated.triangle != 0xffffffffu
                ? &bestGated
                : (bestAny.triangle != 0xffffffffu ? &bestAny : nullptr);
            ProjectionHit result;
            if (nullptr != chosen) {
                result.triangle = chosen->triangle;
                result.bary[0] = chosen->bary[0];
                result.bary[1] = chosen->bary[1];
                result.bary[2] = chosen->bary[2];
                result.gated = bestGated.triangle != 0xffffffffu;
            }
            return result;
        }

    } // namespace

    LowUvRaster rasterizeLowUv(const TextureBakeInput& input, const TextureBakeOptions& options)
    {
        LowUvRaster raster;
        const std::vector<Vector3>& lowVertices = input.lowVertices ? *input.lowVertices : kNoVectors;
        const std::vector<std::vector<size_t>>& lowFaces = input.lowFaces ? *input.lowFaces : kNoFaces;
        const std::vector<std::vector<Vector2>>& lowFaceUvs = input.lowFaceUvs ? *input.lowFaceUvs : kNoCornerUvs;
        const std::vector<int>& lowFaceMaterials = input.lowFaceMaterials ? *input.lowFaceMaterials : kNoIds;
        const std::vector<std::vector<Vector3>>& lowFaceCornerNormals
            = input.lowFaceCornerNormals ? *input.lowFaceCornerNormals : kNoCornerNormals;
        const int material = input.material;
        if (options.resolution == 0 || lowVertices.empty() || lowFaces.empty())
            return raster;

        const size_t width = options.resolution;
        const size_t height = options.resolution;
        for (size_t faceIndex = 0; faceIndex < lowFaces.size(); ++faceIndex) {
            if (!lowFaceMaterials.empty() && lowFaceMaterials[faceIndex] != material)
                continue;
            const std::vector<size_t>& face = lowFaces[faceIndex];
            if (face.size() < 3 || faceIndex >= lowFaceUvs.size() || lowFaceUvs[faceIndex].size() != face.size())
                continue;
            for (size_t corner = 1; corner + 1 < face.size(); ++corner) {
                LowTriangle triangle;
                triangle.face = faceIndex;
                triangle.fanCorner = corner;
                triangle.v[0] = face[0];
                triangle.v[1] = face[corner];
                triangle.v[2] = face[corner + 1];
                triangle.uv[0] = lowFaceUvs[faceIndex][0];
                triangle.uv[1] = lowFaceUvs[faceIndex][corner];
                triangle.uv[2] = lowFaceUvs[faceIndex][corner + 1];
                const bool faceHasCornerNormals = faceIndex < lowFaceCornerNormals.size()
                    && lowFaceCornerNormals[faceIndex].size() == face.size();
                triangle.hasCornerNormals = faceHasCornerNormals;
                if (faceHasCornerNormals) {
                    triangle.n[0] = lowFaceCornerNormals[faceIndex][0];
                    triangle.n[1] = lowFaceCornerNormals[faceIndex][corner];
                    triangle.n[2] = lowFaceCornerNormals[faceIndex][corner + 1];
                }
                raster.triangles.push_back(triangle);
            }
        }
        if (raster.triangles.empty())
            return raster;

        raster.owner.assign(width * height, -1);
        raster.bary1.assign(width * height, 0.0f);
        raster.bary2.assign(width * height, 0.0f);
        for (size_t triangleIndex = 0; triangleIndex < raster.triangles.size(); ++triangleIndex) {
            const LowTriangle& triangle = raster.triangles[triangleIndex];
            if (triangle.v[0] >= lowVertices.size() || triangle.v[1] >= lowVertices.size() || triangle.v[2] >= lowVertices.size())
                continue;
            const double x[3] = { triangle.uv[0].x() * width, triangle.uv[1].x() * width, triangle.uv[2].x() * width };
            const double y[3] = { triangle.uv[0].y() * height, triangle.uv[1].y() * height, triangle.uv[2].y() * height };
            const int minX = std::max(0, static_cast<int>(std::floor(std::min(x[0], std::min(x[1], x[2])))));
            const int maxX = std::min(static_cast<int>(width) - 1, static_cast<int>(std::ceil(std::max(x[0], std::max(x[1], x[2])))));
            const int minY = std::max(0, static_cast<int>(std::floor(std::min(y[0], std::min(y[1], y[2])))));
            const int maxY = std::min(static_cast<int>(height) - 1, static_cast<int>(std::ceil(std::max(y[0], std::max(y[1], y[2])))));
            const double area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
            if (std::fabs(area) < 1e-12)
                continue;
            for (int py = minY; py <= maxY; ++py) {
                for (int px = minX; px <= maxX; ++px) {
                    const double sampleX = px + 0.5;
                    const double sampleY = py + 0.5;
                    const double w0 = ((x[1] - sampleX) * (y[2] - sampleY) - (x[2] - sampleX) * (y[1] - sampleY)) / area;
                    const double w1 = ((x[2] - sampleX) * (y[0] - sampleY) - (x[0] - sampleX) * (y[2] - sampleY)) / area;
                    const double w2 = 1.0 - w0 - w1;
                    if (w0 < -1e-6 || w1 < -1e-6 || w2 < -1e-6)
                        continue;
                    const size_t texel = static_cast<size_t>(py) * width + px;
                    if (raster.owner[texel] >= 0)
                        continue;
                    raster.owner[texel] = static_cast<int32_t>(triangleIndex);
                    raster.bary1[texel] = static_cast<float>(w1);
                    raster.bary2[texel] = static_cast<float>(w2);
                }
            }
        }
        return raster;
    }

    LowSurfacePoint evaluateLowTexel(const LowUvRaster& raster, size_t texel,
        const std::vector<Vector3>& lowVertices,
        const std::vector<Vector3>& lowVertexNormals)
    {
        const LowTriangle& triangle = raster.triangles[static_cast<size_t>(raster.owner[texel])];
        const float bary1 = raster.bary1[texel];
        const float bary2 = raster.bary2[texel];
        const double b0 = 1.0 - bary1 - bary2;
        const Vector3 p0 = lowVertices[triangle.v[0]];
        const Vector3 p1 = lowVertices[triangle.v[1]];
        const Vector3 p2 = lowVertices[triangle.v[2]];
        LowSurfacePoint sample;
        sample.point = p0 * b0 + p1 * bary1 + p2 * bary2;
        sample.flatNormal = Vector3::crossProduct(p1 - p0, p2 - p0).normalized();
        sample.shadingNormal = sample.flatNormal;
        if (triangle.hasCornerNormals) {
            const Vector3 blended = triangle.n[0] * b0
                + triangle.n[1] * bary1
                + triangle.n[2] * bary2;
            if (blended.lengthSquared() > 1e-24)
                sample.shadingNormal = blended.normalized();
        } else if (lowVertexNormals.size() == lowVertices.size()) {
            const Vector3 blended = lowVertexNormals[triangle.v[0]] * b0
                + lowVertexNormals[triangle.v[1]] * bary1
                + lowVertexNormals[triangle.v[2]] * bary2;
            if (blended.lengthSquared() > 1e-24)
                sample.shadingNormal = blended.normalized();
        }
        return sample;
    }

    BakeTangentFrame makeTangentFrame(const Vector3& a, const Vector3& b, const Vector3& c,
        const Vector2* uv, const Vector3& normal)
    {
        const Vector3 edge1 = b - a;
        const Vector3 edge2 = c - a;
        const double du1 = uv[1].x() - uv[0].x();
        const double dv1 = uv[1].y() - uv[0].y();
        const double du2 = uv[2].x() - uv[0].x();
        const double dv2 = uv[2].y() - uv[0].y();
        const double determinant = du1 * dv2 - du2 * dv1;
        Vector3 rawTangent;
        Vector3 rawBitangent;
        if (std::isfinite(determinant) && std::fabs(determinant) > 1e-20) {
            const double inverseDeterminant = 1.0 / determinant;
            rawTangent = (edge1 * dv2 - edge2 * dv1) * inverseDeterminant;
            rawBitangent = (edge2 * du1 - edge1 * du2) * inverseDeterminant;
        } else {
            rawTangent = edge1.lengthSquared() > 1e-24 ? edge1 : edge2;
        }
        Vector3 tangent = rawTangent - normal * Vector3::dotProduct(rawTangent, normal);
        if (tangent.lengthSquared() < 1e-24) {
            const Vector3 axis = std::fabs(normal.x()) < 0.9 ? Vector3(1.0, 0.0, 0.0) : Vector3(0.0, 1.0, 0.0);
            tangent = Vector3::crossProduct(normal, axis);
        }
        tangent = tangent.normalized();
        Vector3 bitangent = Vector3::crossProduct(normal, tangent);
        if (Vector3::dotProduct(bitangent, rawBitangent) < 0.0)
            bitangent = -bitangent;
        return { tangent, bitangent };
    }

    BakeTangentFrame evaluateLowTangentFrame(const LowUvRaster& raster, size_t texel,
        const std::vector<Vector3>& vertices, const Vector3& normal,
        const std::vector<std::vector<UvTangent>>* faceTangents)
    {
        const LowTriangle& triangle = raster.triangles[static_cast<size_t>(raster.owner[texel])];
        if (faceTangents && triangle.face < faceTangents->size()
            && triangle.fanCorner + 1 < (*faceTangents)[triangle.face].size()) {
            const auto& corners = (*faceTangents)[triangle.face];
            const UvTangent& a = corners[0];
            const UvTangent& b = corners[triangle.fanCorner];
            const UvTangent& c = corners[triangle.fanCorner + 1];
            const double w1 = raster.bary1[texel];
            const double w2 = raster.bary2[texel];
            const double w0 = 1.0 - w1 - w2;
            const Vector3 blend = a.direction * w0 + b.direction * w1 + c.direction * w2;
            const Vector3 projected = blend - normal * Vector3::dotProduct(blend, normal);
            if (projected.lengthSquared() > 1e-24) {
                const Vector3 tangent = projected.normalized();
                const double sign = a.handedness * w0 + b.handedness * w1 + c.handedness * w2;
                return { tangent, Vector3::crossProduct(normal, tangent) * (sign < 0.0 ? -1.0 : 1.0) };
            }
        }
        return makeTangentFrame(vertices[triangle.v[0]], vertices[triangle.v[1]], vertices[triangle.v[2]], triangle.uv, normal);
    }

    struct HighSurfaceIndex::Impl {
        Grid grid;
        const std::vector<Vector3>* vertices = nullptr;
        const std::vector<std::vector<size_t>>* triangles = nullptr;
        const std::vector<int>* materials = nullptr;
    };

    HighSurfaceIndex::HighSurfaceIndex(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles,
        const std::vector<int>& materials)
        : m_impl(std::make_unique<Impl>())
    {
        m_impl->vertices = &vertices;
        m_impl->triangles = &triangles;
        m_impl->materials = &materials;
        m_impl->grid = buildGrid(vertices, triangles);
    }

    HighSurfaceIndex::~HighSurfaceIndex() = default;
    HighSurfaceIndex::HighSurfaceIndex(HighSurfaceIndex&&) noexcept = default;
    HighSurfaceIndex& HighSurfaceIndex::operator=(HighSurfaceIndex&&) noexcept = default;

    bool HighSurfaceIndex::empty() const
    {
        return !m_impl || m_impl->grid.empty();
    }

    ProjectionHit HighSurfaceIndex::project(const Vector3& point, const Vector3& normal,
        int material, const TextureBakeOptions& options) const
    {
        if (empty())
            return ProjectionHit();
        return queryGrid(m_impl->grid, *m_impl->vertices, *m_impl->triangles, *m_impl->materials,
            point, normal, material, options);
    }

} // namespace baker_hitgrid
} // namespace AutoRemesher
