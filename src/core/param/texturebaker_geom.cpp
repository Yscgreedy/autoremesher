#include <core/geom/trianglequery.h>
#include <core/param/texturebaker_geom.h>

#include <oneapi/tbb/parallel_for.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <numeric>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AutoRemesher {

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

    // CSR-style flat spatial grid shared by the geometric maps: concatenated
    // per-cell triangle lists plus a hash of cell -> [begin, end).  Entries are
    // sorted by cell then triangle index so traversal order matches the old
    // map-of-vectors grid and nearest-triangle ties stay deterministic.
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

    bool closer(const Hit& candidate, const Hit& best)
    {
        if (best.triangle == 0xffffffffu)
            return true;
        if (candidate.distanceSquared < best.distanceSquared - 1e-18)
            return true;
        if (candidate.distanceSquared > best.distanceSquared + 1e-18)
            return false;
        return candidate.triangle < best.triangle;
    }

    void queryGrid(const Grid& grid, const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles, const std::vector<int>& materials,
        const Vector3& point, const Vector3& normal, int material, const TextureBakeOptions& options,
        Hit* bestGated, Hit* bestAny)
    {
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
                            if (hit.gated && closer(hit, *bestGated))
                                *bestGated = hit;
                            if (closer(hit, *bestAny))
                                *bestAny = hit;
                        }
                    }
                }
            }
            // Everything outside the visited cells is at least (ring - 1) cells
            // away, so a hit closer than that bound cannot be beaten.  The
            // early out needs an ungated hit as well: a ring that only produced
            // gated misses must not cut the search for the nearest fallback.
            const double settledDistance = std::max(0.0, (ring - 1) * grid.cellSize);
            const bool settled = bestAny->triangle != 0xffffffffu
                && bestAny->distanceSquared <= settledDistance * settledDistance;
            if (ring > 0 && settled && (bestGated->triangle != 0xffffffffu || ring >= grid.maxRing))
                break;
        }
    }

    // Flat deterministic BVH over the high-poly triangle soup.
    class HighPolyBvh {
    public:
        struct TriData {
            float ax = 0.0f, ay = 0.0f, az = 0.0f;
            float e1x = 0.0f, e1y = 0.0f, e1z = 0.0f;
            float e2x = 0.0f, e2y = 0.0f, e2z = 0.0f;
            float nx = 0.0f, ny = 0.0f, nz = 0.0f;
            uint32_t originalIndex = 0;
        };

        struct Node {
            float min[3] = { 0.0f, 0.0f, 0.0f };
            float max[3] = { 0.0f, 0.0f, 0.0f };
            uint32_t leftFirst = 0;
            uint32_t count = 0; // > 0 => leaf, == 0 => internal (left = leftFirst, right = leftFirst + 1)
        };

        double diagonal = 0.0;

        void build(const std::vector<Vector3>& vertices, const std::vector<std::vector<size_t>>& triangles)
        {
            m_tris.clear();
            m_nodes.clear();
            diagonal = 0.0;
            if (vertices.empty() || triangles.empty())
                return;

            Vector3 meshLow = vertices[0];
            Vector3 meshHigh = vertices[0];
            for (const Vector3& v : vertices) {
                for (int axis = 0; axis < 3; ++axis) {
                    meshLow[axis] = std::min(meshLow[axis], v[axis]);
                    meshHigh[axis] = std::max(meshHigh[axis], v[axis]);
                }
            }
            diagonal = (meshHigh - meshLow).length();

            struct BuildItem {
                TriData tri;
                float bmin[3];
                float bmax[3];
                float centroid[3];
            };
            std::vector<BuildItem> items;
            items.reserve(triangles.size());

            for (size_t i = 0; i < triangles.size(); ++i) {
                const std::vector<size_t>& t = triangles[i];
                if (t.size() != 3 || t[0] >= vertices.size() || t[1] >= vertices.size() || t[2] >= vertices.size())
                    continue;
                const Vector3& a = vertices[t[0]];
                const Vector3& b = vertices[t[1]];
                const Vector3& c = vertices[t[2]];
                const Vector3 e1 = b - a;
                const Vector3 e2 = c - a;
                const Vector3 fn = Vector3::crossProduct(e1, e2);
                const double len = fn.length();
                if (len <= 1e-18)
                    continue;
                const Vector3 n = fn / len;

                BuildItem item;
                item.tri.ax = static_cast<float>(a.x());
                item.tri.ay = static_cast<float>(a.y());
                item.tri.az = static_cast<float>(a.z());
                item.tri.e1x = static_cast<float>(e1.x());
                item.tri.e1y = static_cast<float>(e1.y());
                item.tri.e1z = static_cast<float>(e1.z());
                item.tri.e2x = static_cast<float>(e2.x());
                item.tri.e2y = static_cast<float>(e2.y());
                item.tri.e2z = static_cast<float>(e2.z());
                item.tri.nx = static_cast<float>(n.x());
                item.tri.ny = static_cast<float>(n.y());
                item.tri.nz = static_cast<float>(n.z());
                item.tri.originalIndex = static_cast<uint32_t>(i);
                for (int axis = 0; axis < 3; ++axis) {
                    const float va = static_cast<float>(a[axis]);
                    const float vb = static_cast<float>(b[axis]);
                    const float vc = static_cast<float>(c[axis]);
                    item.bmin[axis] = std::min(va, std::min(vb, vc));
                    item.bmax[axis] = std::max(va, std::max(vb, vc));
                    item.centroid[axis] = (va + vb + vc) * (1.0f / 3.0f);
                }
                items.push_back(item);
            }

            if (items.empty())
                return;

            m_nodes.reserve(items.size() * 2);
            m_nodes.push_back(Node {});
            buildRecursive(items, 0, 0, static_cast<uint32_t>(items.size()));

            m_tris.resize(items.size());
            for (size_t i = 0; i < items.size(); ++i)
                m_tris[i] = items[i].tri;
        }

        bool empty() const { return m_nodes.empty() || m_tris.empty(); }

        bool intersectAny(const Vector3& origin, const Vector3& dir,
            double tMin, double tMax, uint32_t ignoreTri) const
        {
            if (empty())
                return false;
            const double invDx = std::fabs(dir.x()) > 1e-18 ? 1.0 / dir.x() : std::copysign(1e18, dir.x());
            const double invDy = std::fabs(dir.y()) > 1e-18 ? 1.0 / dir.y() : std::copysign(1e18, dir.y());
            const double invDz = std::fabs(dir.z()) > 1e-18 ? 1.0 / dir.z() : std::copysign(1e18, dir.z());

            uint32_t stack[64];
            int sp = 0;
            stack[sp++] = 0;

            while (sp > 0) {
                const Node& node = m_nodes[stack[--sp]];
                if (!hitBox(node, origin, invDx, invDy, invDz, tMin, tMax))
                    continue;
                if (node.count > 0) {
                    const uint32_t end = node.leftFirst + node.count;
                    for (uint32_t idx = node.leftFirst; idx < end; ++idx) {
                        const TriData& tri = m_tris[idx];
                        if (tri.originalIndex == ignoreTri)
                            continue;
                        double t = 0.0;
                        if (hitTriangle(tri, origin, dir, tMin, tMax, &t))
                            return true;
                    }
                } else if (sp + 2 <= 64) {
                    stack[sp++] = node.leftFirst;
                    stack[sp++] = node.leftFirst + 1;
                }
            }
            return false;
        }

        bool intersectClosestBackface(const Vector3& origin, const Vector3& dir,
            double tMin, double tMax, uint32_t ignoreTri, double* outT) const
        {
            if (empty())
                return false;
            const double invDx = std::fabs(dir.x()) > 1e-18 ? 1.0 / dir.x() : std::copysign(1e18, dir.x());
            const double invDy = std::fabs(dir.y()) > 1e-18 ? 1.0 / dir.y() : std::copysign(1e18, dir.y());
            const double invDz = std::fabs(dir.z()) > 1e-18 ? 1.0 / dir.z() : std::copysign(1e18, dir.z());

            double bestT = tMax;
            bool found = false;
            uint32_t stack[64];
            int sp = 0;
            stack[sp++] = 0;

            while (sp > 0) {
                const Node& node = m_nodes[stack[--sp]];
                if (!hitBox(node, origin, invDx, invDy, invDz, tMin, bestT))
                    continue;
                if (node.count > 0) {
                    const uint32_t end = node.leftFirst + node.count;
                    for (uint32_t idx = node.leftFirst; idx < end; ++idx) {
                        const TriData& tri = m_tris[idx];
                        if (tri.originalIndex == ignoreTri)
                            continue;
                        // Backface relative to the inward ray: the opposite outer wall
                        // has its outward normal pointing in the same general direction
                        // as the inward ray.
                        const double nd = static_cast<double>(tri.nx) * dir.x()
                            + static_cast<double>(tri.ny) * dir.y()
                            + static_cast<double>(tri.nz) * dir.z();
                        if (nd <= 0.0)
                            continue;
                        double t = 0.0;
                        if (hitTriangle(tri, origin, dir, tMin, bestT, &t)) {
                            bestT = t;
                            found = true;
                        }
                    }
                } else if (sp + 2 <= 64) {
                    stack[sp++] = node.leftFirst;
                    stack[sp++] = node.leftFirst + 1;
                }
            }
            if (found && outT)
                *outT = bestT;
            return found;
        }

    private:
        std::vector<TriData> m_tris;
        std::vector<Node> m_nodes;

        template <typename Item>
        void buildRecursive(std::vector<Item>& items, uint32_t nodeIdx, uint32_t begin, uint32_t end)
        {
            float bmin[3] = { items[begin].bmin[0], items[begin].bmin[1], items[begin].bmin[2] };
            float bmax[3] = { items[begin].bmax[0], items[begin].bmax[1], items[begin].bmax[2] };
            float cmin[3] = { items[begin].centroid[0], items[begin].centroid[1], items[begin].centroid[2] };
            float cmax[3] = { cmin[0], cmin[1], cmin[2] };
            for (uint32_t i = begin + 1; i < end; ++i) {
                for (int axis = 0; axis < 3; ++axis) {
                    bmin[axis] = std::min(bmin[axis], items[i].bmin[axis]);
                    bmax[axis] = std::max(bmax[axis], items[i].bmax[axis]);
                    cmin[axis] = std::min(cmin[axis], items[i].centroid[axis]);
                    cmax[axis] = std::max(cmax[axis], items[i].centroid[axis]);
                }
            }
            for (int axis = 0; axis < 3; ++axis) {
                m_nodes[nodeIdx].min[axis] = bmin[axis];
                m_nodes[nodeIdx].max[axis] = bmax[axis];
            }
            const uint32_t count = end - begin;
            if (count <= 4) {
                m_nodes[nodeIdx].leftFirst = begin;
                m_nodes[nodeIdx].count = count;
                return;
            }
            int axis = 0;
            float bestExtent = cmax[0] - cmin[0];
            for (int a = 1; a < 3; ++a) {
                const float ext = cmax[a] - cmin[a];
                if (ext > bestExtent) {
                    bestExtent = ext;
                    axis = a;
                }
            }
            uint32_t mid = begin + count / 2;
            if (bestExtent > 1e-12f) {
                const float split = 0.5f * (cmin[axis] + cmax[axis]);
                auto it = std::partition(items.begin() + begin, items.begin() + end,
                    [axis, split](const Item& item) { return item.centroid[axis] < split; });
                mid = static_cast<uint32_t>(it - items.begin());
                if (mid == begin || mid == end)
                    mid = begin + count / 2;
            }
            const uint32_t leftIdx = static_cast<uint32_t>(m_nodes.size());
            m_nodes[nodeIdx].leftFirst = leftIdx;
            m_nodes[nodeIdx].count = 0;
            m_nodes.push_back(Node {});
            m_nodes.push_back(Node {});
            buildRecursive(items, leftIdx, begin, mid);
            buildRecursive(items, leftIdx + 1, mid, end);
        }

        static bool hitBox(const Node& node, const Vector3& origin,
            double invDx, double invDy, double invDz, double tMin, double tMax)
        {
            const double inv[3] = { invDx, invDy, invDz };
            double t0 = tMin;
            double t1 = tMax;
            for (int axis = 0; axis < 3; ++axis) {
                double nearT = (static_cast<double>(node.min[axis]) - origin[axis]) * inv[axis];
                double farT = (static_cast<double>(node.max[axis]) - origin[axis]) * inv[axis];
                if (nearT > farT)
                    std::swap(nearT, farT);
                t0 = std::max(t0, nearT);
                t1 = std::min(t1, farT);
                if (t0 > t1)
                    return false;
            }
            return true;
        }

        static bool hitTriangle(const TriData& tri, const Vector3& origin, const Vector3& dir,
            double tMin, double tMax, double* outT)
        {
            const double px = dir.y() * tri.e2z - dir.z() * tri.e2y;
            const double py = dir.z() * tri.e2x - dir.x() * tri.e2z;
            const double pz = dir.x() * tri.e2y - dir.y() * tri.e2x;
            const double det = tri.e1x * px + tri.e1y * py + tri.e1z * pz;
            if (std::fabs(det) < 1e-12)
                return false;
            const double invDet = 1.0 / det;
            const double tx = origin.x() - tri.ax;
            const double ty = origin.y() - tri.ay;
            const double tz = origin.z() - tri.az;
            const double u = (tx * px + ty * py + tz * pz) * invDet;
            if (u < 0.0 || u > 1.0)
                return false;
            const double qx = ty * tri.e1z - tz * tri.e1y;
            const double qy = tz * tri.e1x - tx * tri.e1z;
            const double qz = tx * tri.e1y - ty * tri.e1x;
            const double v = (dir.x() * qx + dir.y() * qy + dir.z() * qz) * invDet;
            if (v < 0.0 || u + v > 1.0)
                return false;
            const double t = (tri.e2x * qx + tri.e2y * qy + tri.e2z * qz) * invDet;
            if (t <= tMin || t > tMax)
                return false;
            *outT = t;
            return true;
        }
    };

    std::vector<Vector3> computeSmoothVertexNormals(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles)
    {
        std::vector<Vector3> normals(vertices.size(), Vector3(0.0, 0.0, 0.0));
        for (const std::vector<size_t>& tri : triangles) {
            if (tri.size() != 3 || tri[0] >= vertices.size() || tri[1] >= vertices.size() || tri[2] >= vertices.size())
                continue;
            const Vector3& a = vertices[tri[0]];
            const Vector3& b = vertices[tri[1]];
            const Vector3& c = vertices[tri[2]];
            const Vector3 areaNormal = Vector3::crossProduct(b - a, c - a);
            normals[tri[0]] += areaNormal;
            normals[tri[1]] += areaNormal;
            normals[tri[2]] += areaNormal;
        }
        for (Vector3& n : normals) {
            if (n.lengthSquared() > 1e-24)
                n = n.normalized();
        }
        return normals;
    }

    // Signed discrete mean curvature per high-poly vertex using signed dihedral
    // angles on interior manifold edges divided by barycentric dual vertex area.
    std::vector<double> computeVertexMeanCurvatures(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles)
    {
        std::vector<double> curvature(vertices.size(), 0.0);
        std::vector<double> dualArea(vertices.size(), 0.0);
        std::vector<Vector3> faceNormals(triangles.size(), Vector3(0.0, 0.0, 0.0));

        struct EdgeRef {
            uint32_t u = 0;
            uint32_t v = 0;
            uint32_t tri = 0;
            bool forward = true;
            bool operator<(const EdgeRef& other) const
            {
                if (u != other.u)
                    return u < other.u;
                if (v != other.v)
                    return v < other.v;
                return tri < other.tri;
            }
        };
        std::vector<EdgeRef> edges;
        edges.reserve(triangles.size() * 3);

        for (size_t ti = 0; ti < triangles.size(); ++ti) {
            const std::vector<size_t>& tri = triangles[ti];
            if (tri.size() != 3 || tri[0] >= vertices.size() || tri[1] >= vertices.size() || tri[2] >= vertices.size())
                continue;
            const Vector3& a = vertices[tri[0]];
            const Vector3& b = vertices[tri[1]];
            const Vector3& c = vertices[tri[2]];
            const Vector3 cross = Vector3::crossProduct(b - a, c - a);
            const double len = cross.length();
            if (len <= 1e-18)
                continue;
            faceNormals[ti] = cross / len;
            // len is twice the triangle area, so 0.5 * len is the area and a
            // third of it is the dual area this vertex owns in that triangle.
            const double barycentricDualAreaPerVertex = (0.5 * len) / 3.0;
            dualArea[tri[0]] += barycentricDualAreaPerVertex;
            dualArea[tri[1]] += barycentricDualAreaPerVertex;
            dualArea[tri[2]] += barycentricDualAreaPerVertex;

            for (int k = 0; k < 3; ++k) {
                const uint32_t p = static_cast<uint32_t>(tri[k]);
                const uint32_t q = static_cast<uint32_t>(tri[(k + 1) % 3]);
                if (p < q)
                    edges.push_back(EdgeRef { p, q, static_cast<uint32_t>(ti), true });
                else
                    edges.push_back(EdgeRef { q, p, static_cast<uint32_t>(ti), false });
            }
        }

        std::sort(edges.begin(), edges.end());
        for (size_t i = 0; i < edges.size();) {
            size_t j = i + 1;
            while (j < edges.size() && edges[j].u == edges[i].u && edges[j].v == edges[i].v)
                ++j;
            if (j - i == 2) {
                const EdgeRef& e0 = edges[i];
                const EdgeRef& e1 = edges[i + 1];
                const Vector3& n0 = faceNormals[e0.tri];
                const Vector3& n1 = faceNormals[e1.tri];
                const Vector3 edgeVec = vertices[e0.v] - vertices[e0.u];
                const double edgeLen = edgeVec.length();
                if (edgeLen > 1e-15 && n0.lengthSquared() > 0.5 && n1.lengthSquared() > 0.5) {
                    const Vector3 dir = (e0.forward ? edgeVec : -edgeVec) / edgeLen;
                    const double sinVal = Vector3::dotProduct(Vector3::crossProduct(n0, n1), dir);
                    const double cosVal = std::clamp(Vector3::dotProduct(n0, n1), -1.0, 1.0);
                    const double angle = std::atan2(sinVal, cosVal);
                    const double contrib = 0.5 * angle * edgeLen;
                    curvature[e0.u] += contrib;
                    curvature[e0.v] += contrib;
                }
            }
            i = j;
        }

        for (size_t v = 0; v < vertices.size(); ++v) {
            if (dualArea[v] > 1e-18)
                curvature[v] /= dualArea[v];
            else
                curvature[v] = 0.0;
        }
        return curvature;
    }

    uint32_t wangHash(uint32_t a)
    {
        a = (a ^ 61u) ^ (a >> 16);
        a *= 9u;
        a = a ^ (a >> 4);
        a *= 0x27d4eb2du;
        a = a ^ (a >> 15);
        return a;
    }

    double radicalInverseBase2(uint32_t bits)
    {
        bits = (bits << 16u) | (bits >> 16u);
        bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
        bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
        bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
        bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
        return static_cast<double>(bits) * 2.3283064365386963e-10;
    }

    void buildOrthonormalBasis(const Vector3& n, Vector3* tangent, Vector3* bitangent)
    {
        const Vector3 axis = std::fabs(n.x()) < 0.9 ? Vector3(1.0, 0.0, 0.0) : Vector3(0.0, 1.0, 0.0);
        *tangent = Vector3::crossProduct(n, axis).normalized();
        *bitangent = Vector3::crossProduct(n, *tangent);
    }

    void dilateBakeImage(BakeImage* image, const std::vector<unsigned char>& written,
        const std::vector<int32_t>& owner, size_t covered, int dilationPixels)
    {
        if (!image || !image->valid())
            return;
        const size_t width = image->width;
        const size_t height = image->height;
        std::vector<unsigned char> coveredTexels = written;
        if (dilationPixels > 0) {
            std::vector<size_t> frontier;
            frontier.reserve(covered);
            for (size_t texel = 0; texel < owner.size(); ++texel) {
                if (owner[texel] >= 0)
                    frontier.push_back(texel);
            }
            std::vector<unsigned char> filled(owner.size(), 0);
            for (const size_t texel : frontier)
                filled[texel] = 1;
            const int offsets[8][2] = { { -1, 0 }, { 1, 0 }, { 0, -1 }, { 0, 1 }, { -1, -1 }, { 1, -1 }, { -1, 1 }, { 1, 1 } };
            for (int step = 0; step < dilationPixels && !frontier.empty(); ++step) {
                std::vector<size_t> next;
                next.reserve(frontier.size() * 4);
                for (const size_t texel : frontier) {
                    const int px = static_cast<int>(texel % width);
                    const int py = static_cast<int>(texel / width);
                    for (const auto& offset : offsets) {
                        const int nx = px + offset[0];
                        const int ny = py + offset[1];
                        if (nx < 0 || ny < 0 || nx >= static_cast<int>(width) || ny >= static_cast<int>(height))
                            continue;
                        const size_t neighbour = static_cast<size_t>(ny) * width + nx;
                        if (filled[neighbour])
                            continue;
                        filled[neighbour] = 1;
                        image->pixels[neighbour * 4] = image->pixels[texel * 4];
                        image->pixels[neighbour * 4 + 1] = image->pixels[texel * 4 + 1];
                        image->pixels[neighbour * 4 + 2] = image->pixels[texel * 4 + 2];
                        image->pixels[neighbour * 4 + 3] = image->pixels[texel * 4 + 3];
                        coveredTexels[neighbour] = coveredTexels[texel];
                        next.push_back(neighbour);
                    }
                }
                frontier.swap(next);
            }
        }
        image->coverage = std::move(coveredTexels);
    }

    BakeImage makeNeutralImage(size_t width, size_t height, uint8_t r, uint8_t g, uint8_t b)
    {
        BakeImage img;
        img.width = width;
        img.height = height;
        img.pixels.resize(width * height * 4);
        for (size_t i = 0; i < width * height; ++i) {
            img.pixels[i * 4] = r;
            img.pixels[i * 4 + 1] = g;
            img.pixels[i * 4 + 2] = b;
            img.pixels[i * 4 + 3] = 255;
        }
        return img;
    }

} // namespace

GeometricBakeResult bakeGeometricMapsImpl(
    const TextureBakeInput& input,
    const TextureBakeOptions& options,
    const GeometricBakeRequest& request)
{
    GeometricBakeResult result;
    if (!request.geometricAo && !request.bentNormal && !request.curvature && !request.thickness)
        return result;

    const std::vector<Vector3>& lowVertices = input.lowVertices ? *input.lowVertices : kNoVectors;
    const std::vector<std::vector<size_t>>& lowFaces = input.lowFaces ? *input.lowFaces : kNoFaces;
    const std::vector<std::vector<Vector2>>& lowFaceUvs = input.lowFaceUvs ? *input.lowFaceUvs : kNoCornerUvs;
    const std::vector<int>& lowFaceMaterials = input.lowFaceMaterials ? *input.lowFaceMaterials : kNoIds;
    const std::vector<Vector3>& highVertices = input.highVertices ? *input.highVertices : kNoVectors;
    const std::vector<std::vector<size_t>>& highTriangles = input.highTriangles ? *input.highTriangles : kNoFaces;
    const std::vector<int>& highFaceMaterials = input.highFaceMaterials ? *input.highFaceMaterials : kNoIds;
    const std::vector<Vector3>& lowVertexNormals = input.lowVertexNormals ? *input.lowVertexNormals : kNoVectors;
    const std::vector<std::vector<Vector3>>& lowFaceCornerNormals
        = input.lowFaceCornerNormals ? *input.lowFaceCornerNormals : kNoCornerNormals;
    const int material = input.material;

    if (options.resolution == 0 || lowVertices.empty() || lowFaces.empty()
        || highVertices.empty() || highTriangles.empty())
        return result;

    const size_t width = options.resolution;
    const size_t height = options.resolution;

    struct LowTriangle {
        size_t v[3];
        Vector2 uv[3];
        Vector3 n[3];
        bool hasCornerNormals = false;
    };
    std::vector<LowTriangle> lowTriangles;
    for (size_t faceIndex = 0; faceIndex < lowFaces.size(); ++faceIndex) {
        if (!lowFaceMaterials.empty() && lowFaceMaterials[faceIndex] != material)
            continue;
        const std::vector<size_t>& face = lowFaces[faceIndex];
        if (face.size() < 3 || faceIndex >= lowFaceUvs.size() || lowFaceUvs[faceIndex].size() != face.size())
            continue;
        for (size_t corner = 1; corner + 1 < face.size(); ++corner) {
            LowTriangle triangle;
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
            lowTriangles.push_back(triangle);
        }
    }
    if (lowTriangles.empty())
        return result;

    std::vector<int32_t> owner(width * height, -1);
    std::vector<float> bary1(width * height, 0.0f);
    std::vector<float> bary2(width * height, 0.0f);

    for (size_t triangleIndex = 0; triangleIndex < lowTriangles.size(); ++triangleIndex) {
        const LowTriangle& triangle = lowTriangles[triangleIndex];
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
                if (owner[texel] >= 0)
                    continue;
                owner[texel] = static_cast<int32_t>(triangleIndex);
                bary1[texel] = static_cast<float>(w1);
                bary2[texel] = static_cast<float>(w2);
            }
        }
    }

    const Grid grid = buildGrid(highVertices, highTriangles);
    if (grid.empty())
        return result;

    HighPolyBvh bvh;
    if (request.geometricAo || request.bentNormal || request.thickness)
        bvh.build(highVertices, highTriangles);

    double meshDiag = bvh.diagonal;
    if (meshDiag <= 0.0) {
        Vector3 low = highVertices[0];
        Vector3 high = highVertices[0];
        for (const Vector3& v : highVertices) {
            for (int axis = 0; axis < 3; ++axis) {
                low[axis] = std::min(low[axis], v[axis]);
                high[axis] = std::max(high[axis], v[axis]);
            }
        }
        meshDiag = (high - low).length();
    }

    std::vector<Vector3> computedHighNormals;
    const std::vector<Vector3>* highVertexNormals = input.highVertexNormals;
    if (!highVertexNormals || highVertexNormals->size() != highVertices.size()) {
        computedHighNormals = computeSmoothVertexNormals(highVertices, highTriangles);
        highVertexNormals = &computedHighNormals;
    }

    std::vector<double> vertexCurvature;
    if (request.curvature)
        vertexCurvature = computeVertexMeanCurvatures(highVertices, highTriangles);

    if (request.geometricAo)
        result.geometricAo = makeNeutralImage(width, height, 255, 255, 255);
    if (request.bentNormal)
        result.bentNormal = makeNeutralImage(width, height, 128, 128, 255);
    if (request.curvature)
        result.curvature = makeNeutralImage(width, height, 128, 128, 128);
    if (request.thickness)
        result.thickness = makeNeutralImage(width, height, 255, 255, 255);

    const int raySamples = std::max(1, options.raySamples);
    const double aoMaxDist = (options.rayMaxDistance > 0.0)
        ? options.rayMaxDistance
        : std::max(1e-6, meshDiag * 0.25);
    const double thickMaxDist = (options.rayMaxDistance > 0.0)
        ? options.rayMaxDistance
        : std::max(1e-6, meshDiag);
    const double bias = std::max(1e-6, meshDiag * options.rayBias);
    // Mean curvature is 1/length, so the tanh encoding has to be scaled by the
    // model's own size; 0.05 * diagonal puts the interesting band on the linear
    // part of tanh whatever unit the mesh is modelled in.
    const double curvatureEncodingScale = 0.05 * std::max(1e-9, meshDiag);
    const double cosConeMax = std::cos(std::numbers::pi * 0.25); // 45 deg half-angle cone
    result.thicknessMaxDistance = thickMaxDist;

    std::vector<unsigned char> written(owner.size(), 0);
    size_t covered = 0;
    for (const int32_t value : owner) {
        if (value >= 0)
            ++covered;
    }
    std::atomic<size_t> projected { 0 };
    std::atomic<size_t> fallback { 0 };
    std::atomic<size_t> unmatched { 0 };

    tbb::parallel_for(tbb::blocked_range<size_t>(0, owner.size()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t texel = range.begin(); texel < range.end(); ++texel) {
                if (owner[texel] < 0)
                    continue;
                const LowTriangle& triangle = lowTriangles[static_cast<size_t>(owner[texel])];
                const double b0 = 1.0 - bary1[texel] - bary2[texel];
                const Vector3 p0 = lowVertices[triangle.v[0]];
                const Vector3 p1 = lowVertices[triangle.v[1]];
                const Vector3 p2 = lowVertices[triangle.v[2]];
                const Vector3 point = p0 * b0 + p1 * bary1[texel] + p2 * bary2[texel];
                const Vector3 flatNormal = Vector3::crossProduct(p1 - p0, p2 - p0).normalized();

                Vector3 shadingNormal = flatNormal;
                if (triangle.hasCornerNormals) {
                    const Vector3 blended = triangle.n[0] * b0
                        + triangle.n[1] * bary1[texel]
                        + triangle.n[2] * bary2[texel];
                    if (blended.lengthSquared() > 1e-24)
                        shadingNormal = blended.normalized();
                } else if (lowVertexNormals.size() == lowVertices.size()) {
                    const Vector3 blended = lowVertexNormals[triangle.v[0]] * b0
                        + lowVertexNormals[triangle.v[1]] * bary1[texel]
                        + lowVertexNormals[triangle.v[2]] * bary2[texel];
                    if (blended.lengthSquared() > 1e-24)
                        shadingNormal = blended.normalized();
                }

                Hit gated;
                Hit any;
                queryGrid(grid, highVertices, highTriangles, highFaceMaterials, point, flatNormal, material, options, &gated, &any);
                const Hit* hit = gated.triangle != 0xffffffffu ? &gated : (any.triangle != 0xffffffffu ? &any : nullptr);
                if (nullptr == hit) {
                    ++unmatched;
                    continue;
                }
                if (gated.triangle == 0xffffffffu)
                    ++fallback;
                else
                    ++projected;

                if (hit->triangle >= highTriangles.size() || highTriangles[hit->triangle].size() != 3)
                    continue;
                const std::vector<size_t>& highTri = highTriangles[hit->triangle];
                if (highTri[0] >= highVertices.size() || highTri[1] >= highVertices.size() || highTri[2] >= highVertices.size())
                    continue;

                const Vector3& ha = highVertices[highTri[0]];
                const Vector3& hb = highVertices[highTri[1]];
                const Vector3& hc = highVertices[highTri[2]];
                const Vector3 highPoint = ha * hit->bary[0] + hb * hit->bary[1] + hc * hit->bary[2];
                Vector3 highGeomNormal = Vector3::crossProduct(hb - ha, hc - ha);
                if (highGeomNormal.lengthSquared() < 1e-24)
                    highGeomNormal = shadingNormal;
                else
                    highGeomNormal = highGeomNormal.normalized();

                Vector3 sampleNormal = highGeomNormal;
                if (highVertexNormals->size() == highVertices.size()) {
                    const Vector3 interp = (*highVertexNormals)[highTri[0]] * hit->bary[0]
                        + (*highVertexNormals)[highTri[1]] * hit->bary[1]
                        + (*highVertexNormals)[highTri[2]] * hit->bary[2];
                    if (interp.lengthSquared() > 1e-24) {
                        sampleNormal = interp.normalized();
                        if (Vector3::dotProduct(sampleNormal, highGeomNormal) < 0.0)
                            sampleNormal = -sampleNormal;
                    }
                }

                // Tangent frame on the low-poly mesh (matches BakeChannel::Normal / TANGENT).
                Vector3 lowTangent;
                Vector3 lowBitangent;
                if (request.bentNormal) {
                    const double du1 = triangle.uv[1].x() - triangle.uv[0].x();
                    const double dv1 = triangle.uv[1].y() - triangle.uv[0].y();
                    const double du2 = triangle.uv[2].x() - triangle.uv[0].x();
                    const double dv2 = triangle.uv[2].y() - triangle.uv[0].y();
                    Vector3 rawTangent = (p1 - p0) * dv2 - (p2 - p0) * dv1;
                    if (rawTangent.lengthSquared() < 1e-24)
                        rawTangent = p1 - p0;
                    lowTangent = rawTangent - shadingNormal * Vector3::dotProduct(rawTangent, shadingNormal);
                    if (lowTangent.lengthSquared() < 1e-24) {
                        const Vector3 axis = std::fabs(shadingNormal.x()) < 0.9 ? Vector3(1.0, 0.0, 0.0) : Vector3(0.0, 1.0, 0.0);
                        lowTangent = Vector3::crossProduct(shadingNormal, axis);
                    }
                    lowTangent = lowTangent.normalized();
                    lowBitangent = Vector3::crossProduct(shadingNormal, lowTangent);
                    const Vector3 uvBitangent = (p2 - p0) * du1 - (p1 - p0) * du2;
                    if (Vector3::dotProduct(lowBitangent, uvBitangent) < 0.0)
                        lowBitangent = -lowBitangent;
                }

                const uint32_t h1 = wangHash(static_cast<uint32_t>(texel) ^ 0x9e3779b9u);
                const uint32_t h2 = wangHash(static_cast<uint32_t>(texel) * 0x85ebca6bu ^ 0xc2b2ae35u);
                const double rot1 = static_cast<double>(h1 & 0xffffffu) / static_cast<double>(0x1000000u);
                const double rot2 = static_cast<double>(h2 & 0xffffffu) / static_cast<double>(0x1000000u);

                // 1) Shared AO + Bent Normal cosine-weighted hemisphere pass.
                if (request.geometricAo || request.bentNormal) {
                    Vector3 hemT, hemB;
                    buildOrthonormalBasis(sampleNormal, &hemT, &hemB);
                    const Vector3 origin = highPoint + highGeomNormal * bias;
                    int validRays = 0;
                    int unoccluded = 0;
                    Vector3 bentSum(0.0, 0.0, 0.0);
                    for (int s = 0; s < raySamples; ++s) {
                        double u1 = (static_cast<double>(s) + 0.5) / static_cast<double>(raySamples) + rot1;
                        u1 -= std::floor(u1);
                        double u2 = radicalInverseBase2(static_cast<uint32_t>(s)) + rot2;
                        u2 -= std::floor(u2);

                        const double r = std::sqrt(u1);
                        const double phi = 2.0 * std::numbers::pi * u2;
                        const double lx = r * std::cos(phi);
                        const double ly = r * std::sin(phi);
                        const double lz = std::sqrt(std::max(0.0, 1.0 - u1));
                        const Vector3 worldDir = (hemT * lx + hemB * ly + sampleNormal * lz).normalized();
                        if (Vector3::dotProduct(worldDir, highGeomNormal) <= 1e-4)
                            continue;
                        ++validRays;
                        if (!bvh.intersectAny(origin, worldDir, 0.0, aoMaxDist, hit->triangle)) {
                            ++unoccluded;
                            bentSum += worldDir;
                        }
                    }
                    const double ao = validRays > 0
                        ? static_cast<double>(unoccluded) / static_cast<double>(validRays)
                        : 1.0;
                    if (request.geometricAo) {
                        const uint8_t byteVal = static_cast<uint8_t>(std::clamp(std::lround(ao * 255.0), 0l, 255l));
                        result.geometricAo.pixels[texel * 4] = byteVal;
                        result.geometricAo.pixels[texel * 4 + 1] = byteVal;
                        result.geometricAo.pixels[texel * 4 + 2] = byteVal;
                        result.geometricAo.pixels[texel * 4 + 3] = 255;
                    }
                    if (request.bentNormal) {
                        Vector3 bentWorld = bentSum.lengthSquared() > 1e-24
                            ? bentSum.normalized()
                            : sampleNormal;
                        const Vector3 bentTangent(
                            Vector3::dotProduct(bentWorld, lowTangent),
                            Vector3::dotProduct(bentWorld, lowBitangent),
                            Vector3::dotProduct(bentWorld, shadingNormal));
                        result.bentNormal.pixels[texel * 4] = static_cast<uint8_t>(std::clamp((bentTangent.x() * 0.5 + 0.5) * 255.0, 0.0, 255.0));
                        result.bentNormal.pixels[texel * 4 + 1] = static_cast<uint8_t>(std::clamp((bentTangent.y() * 0.5 + 0.5) * 255.0, 0.0, 255.0));
                        result.bentNormal.pixels[texel * 4 + 2] = static_cast<uint8_t>(std::clamp((bentTangent.z() * 0.5 + 0.5) * 255.0, 0.0, 255.0));
                        result.bentNormal.pixels[texel * 4 + 3] = 255;
                    }
                }

                // 2) Signed mean curvature interpolated from high-poly vertices.
                if (request.curvature) {
                    const double h = vertexCurvature[highTri[0]] * hit->bary[0]
                        + vertexCurvature[highTri[1]] * hit->bary[1]
                        + vertexCurvature[highTri[2]] * hit->bary[2];
                    const double encoded = 0.5 + 0.5 * std::tanh(h * curvatureEncodingScale);
                    const uint8_t byteVal = static_cast<uint8_t>(std::clamp(std::lround(encoded * 255.0), 0l, 255l));
                    result.curvature.pixels[texel * 4] = byteVal;
                    result.curvature.pixels[texel * 4 + 1] = byteVal;
                    result.curvature.pixels[texel * 4 + 2] = byteVal;
                    result.curvature.pixels[texel * 4 + 3] = 255;
                }

                // 3) Local thickness via inward cone ray-casting to closest backface.
                if (request.thickness) {
                    const Vector3 inwardNormal = -sampleNormal;
                    const Vector3 inwardGeom = -highGeomNormal;
                    Vector3 coneT, coneB;
                    buildOrthonormalBasis(inwardNormal, &coneT, &coneB);
                    const Vector3 inwardOrigin = highPoint + inwardGeom * bias;
                    const int thickSamples = std::clamp(raySamples, 8, 32);
                    int validRays = 0;
                    double distSum = 0.0;
                    for (int s = 0; s < thickSamples; ++s) {
                        double u1 = (static_cast<double>(s) + 0.5) / static_cast<double>(thickSamples) + rot1;
                        u1 -= std::floor(u1);
                        double u2 = radicalInverseBase2(static_cast<uint32_t>(s)) + rot2;
                        u2 -= std::floor(u2);

                        const double cosTheta = cosConeMax + (1.0 - cosConeMax) * u1;
                        const double sinTheta = std::sqrt(std::max(0.0, 1.0 - cosTheta * cosTheta));
                        const double phi = 2.0 * std::numbers::pi * u2;
                        const Vector3 worldDir = (coneT * (sinTheta * std::cos(phi))
                            + coneB * (sinTheta * std::sin(phi))
                            + inwardNormal * cosTheta)
                                                     .normalized();
                        if (Vector3::dotProduct(worldDir, inwardGeom) <= 1e-4)
                            continue;
                        ++validRays;
                        double hitT = thickMaxDist;
                        if (bvh.intersectClosestBackface(inwardOrigin, worldDir, 0.0, thickMaxDist, hit->triangle, &hitT))
                            distSum += hitT;
                        else
                            distSum += thickMaxDist;
                    }
                    const double normThick = validRays > 0
                        ? std::clamp((distSum / static_cast<double>(validRays)) / thickMaxDist, 0.0, 1.0)
                        : 1.0;
                    const uint8_t byteVal = static_cast<uint8_t>(std::clamp(std::lround(normThick * 255.0), 0l, 255l));
                    result.thickness.pixels[texel * 4] = byteVal;
                    result.thickness.pixels[texel * 4 + 1] = byteVal;
                    result.thickness.pixels[texel * 4 + 2] = byteVal;
                    result.thickness.pixels[texel * 4 + 3] = 255;
                }

                written[texel] = 1;
            }
        });

    if (request.geometricAo)
        dilateBakeImage(&result.geometricAo, written, owner, covered, options.dilationPixels);
    if (request.bentNormal)
        dilateBakeImage(&result.bentNormal, written, owner, covered, options.dilationPixels);
    if (request.curvature)
        dilateBakeImage(&result.curvature, written, owner, covered, options.dilationPixels);
    if (request.thickness)
        dilateBakeImage(&result.thickness, written, owner, covered, options.dilationPixels);

    size_t writtenTexels = 0;
    for (const unsigned char value : written) {
        if (value)
            ++writtenTexels;
    }
    result.stats.texels = width * height;
    result.stats.covered = covered;
    result.stats.projected = projected.load();
    result.stats.fallback = fallback.load();
    result.stats.unmatched = unmatched.load();
    // The dilation above does run; only the single-channel bakes count the texels
    // it fills, so this stays 0 here (see TextureBakeStats::dilated).
    result.stats.dilated = 0;
    result.stats.written = writtenTexels;
    return result;
}

} // namespace AutoRemesher
