#include <AutoRemesher/UvTransfer>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <queue>

namespace {

double closestPointOnTriangle(const AutoRemesher::Vector3& point,
    const AutoRemesher::Vector3& a,
    const AutoRemesher::Vector3& b,
    const AutoRemesher::Vector3& c,
    double* weightA, double* weightB, double* weightC)
{
    const AutoRemesher::Vector3 ab = b - a;
    const AutoRemesher::Vector3 ac = c - a;
    const AutoRemesher::Vector3 ap = point - a;
    const double d1 = AutoRemesher::Vector3::dotProduct(ab, ap);
    const double d2 = AutoRemesher::Vector3::dotProduct(ac, ap);
    if (d1 <= 0.0 && d2 <= 0.0) {
        *weightA = 1.0;
        *weightB = 0.0;
        *weightC = 0.0;
        return (point - a).lengthSquared();
    }
    const AutoRemesher::Vector3 bp = point - b;
    const double d3 = AutoRemesher::Vector3::dotProduct(ab, bp);
    const double d4 = AutoRemesher::Vector3::dotProduct(ac, bp);
    if (d3 >= 0.0 && d4 <= d3) {
        *weightA = 0.0;
        *weightB = 1.0;
        *weightC = 0.0;
        return (point - b).lengthSquared();
    }
    const double vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) {
        const double denom = d1 - d3;
        const double v = (denom != 0.0) ? d1 / denom : 0.0;
        *weightA = 1.0 - v;
        *weightB = v;
        *weightC = 0.0;
        return (point - (a + ab * v)).lengthSquared();
    }
    const AutoRemesher::Vector3 cp = point - c;
    const double d5 = AutoRemesher::Vector3::dotProduct(ab, cp);
    const double d6 = AutoRemesher::Vector3::dotProduct(ac, cp);
    if (d6 >= 0.0 && d5 <= d6) {
        *weightA = 0.0;
        *weightB = 0.0;
        *weightC = 1.0;
        return (point - c).lengthSquared();
    }
    const double vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) {
        const double denom = d2 - d6;
        const double w = (denom != 0.0) ? d2 / denom : 0.0;
        *weightA = 1.0 - w;
        *weightB = 0.0;
        *weightC = w;
        return (point - (a + ac * w)).lengthSquared();
    }
    const double va = d3 * d6 - d5 * d4;
    if (va <= 0.0 && (d4 - d3) >= 0.0 && (d5 - d6) >= 0.0) {
        const double denom = (d4 - d3) + (d5 - d6);
        const double w = (denom != 0.0) ? (d4 - d3) / denom : 0.0;
        *weightA = 0.0;
        *weightB = 1.0 - w;
        *weightC = w;
        return (point - (b + (c - b) * w)).lengthSquared();
    }
    const double denom = va + vb + vc;
    if (!(std::fabs(denom) > 0.0)) {
        *weightA = 1.0;
        *weightB = 0.0;
        *weightC = 0.0;
        return (point - a).lengthSquared();
    }
    const double v = vb / denom;
    const double w = vc / denom;
    *weightA = 1.0 - v - w;
    *weightB = v;
    *weightC = w;
    return (point - (a + ab * v + ac * w)).lengthSquared();
}

}

namespace AutoRemesher {

size_t UvTransfer::CellKeyHash::operator()(const CellKey& key) const
{
    const size_t first = std::hash<int>()(key.x);
    const size_t second = std::hash<int>()(key.y);
    const size_t third = std::hash<int>()(key.z);
    return first ^ (second * 73856093u) ^ (third * 19349663u);
}

UvTransfer::UvTransfer(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles,
    const std::vector<std::vector<Vector2>>& triangleUvs)
    : m_vertices(vertices)
    , m_triangles(triangles)
    , m_triangleUvs(triangleUvs)
{
    if (m_triangles.empty() || m_triangleUvs.size() != m_triangles.size()
        || m_vertices.empty())
        return;
    double totalEdge = 0.0;
    size_t edgeCount = 0;
    for (const auto& triangle : m_triangles) {
        for (size_t i = 0; i < triangle.size(); ++i) {
            const size_t j = (i + 1) % triangle.size();
            if (triangle[i] >= m_vertices.size() || triangle[j] >= m_vertices.size())
                continue;
            totalEdge += (m_vertices[triangle[i]] - m_vertices[triangle[j]]).length();
            ++edgeCount;
        }
    }
    if (0 == edgeCount)
        return;
    m_cellSize = totalEdge / (double)edgeCount;
    if (!(m_cellSize > 0.0))
        return;
    std::unordered_map<CellKey, std::vector<size_t>, CellKeyHash> cells;
    for (size_t triangleIndex = 0; triangleIndex < m_triangles.size(); ++triangleIndex) {
        const auto& triangle = m_triangles[triangleIndex];
        if (triangle.size() < 3)
            continue;
        bool skippable = false;
        for (const size_t index : triangle) {
            if (index >= m_vertices.size()) {
                skippable = true;
                break;
            }
        }
        if (skippable)
            continue;
        const Vector3& a = m_vertices[triangle[0]];
        Vector3 low = a;
        Vector3 high = a;
        for (size_t i = 1; i < triangle.size(); ++i) {
            const Vector3& vertex = m_vertices[triangle[i]];
            for (int axis = 0; axis < 3; ++axis) {
                low[axis] = std::min(low[axis], vertex[axis]);
                high[axis] = std::max(high[axis], vertex[axis]);
            }
        }
        const CellKey lowCell = cellOf(low);
        const CellKey highCell = cellOf(high);
        for (int x = lowCell.x; x <= highCell.x; ++x) {
            for (int y = lowCell.y; y <= highCell.y; ++y) {
                for (int z = lowCell.z; z <= highCell.z; ++z) {
                    CellKey key;
                    key.x = x;
                    key.y = y;
                    key.z = z;
                    cells[key].push_back(triangleIndex);
                }
            }
        }
    }
    m_cellTriangles.reserve(m_triangles.size() * 2);
    for (auto& [cellKey, cellTriangles] : cells) {
        const size_t begin = m_cellTriangles.size();
        m_cellTriangles.insert(m_cellTriangles.end(), cellTriangles.begin(), cellTriangles.end());
        m_cellStarts[cellKey] = std::make_pair(begin, m_cellTriangles.size());
    }
}

UvTransfer::CellKey UvTransfer::cellOf(const Vector3& point) const
{
    CellKey key;
    key.x = (int)std::floor(point.x() / m_cellSize);
    key.y = (int)std::floor(point.y() / m_cellSize);
    key.z = (int)std::floor(point.z() / m_cellSize);
    return key;
}

bool UvTransfer::locateDetailed(const Vector3& point, size_t* triangleIndex,
    double* weightA, double* weightB, double* weightC) const
{
    if (!valid())
        return false;
    const CellKey center = cellOf(point);
    double bestDistance = std::numeric_limits<double>::max();
    double bestA = 0.0;
    double bestB = 0.0;
    double bestC = 0.0;
    size_t bestTriangle = std::numeric_limits<size_t>::max();
    const int maxRing = 8;
    int bestRing = maxRing + 1;
    for (int ring = 0; ring <= maxRing; ++ring) {
        if (bestRing <= ring - 1)
            break;
        for (int x = center.x - ring; x <= center.x + ring; ++x) {
            for (int y = center.y - ring; y <= center.y + ring; ++y) {
                for (int z = center.z - ring; z <= center.z + ring; ++z) {
                    if (ring > 0) {
                        const bool onShell = std::abs(x - center.x) == ring
                            || std::abs(y - center.y) == ring
                            || std::abs(z - center.z) == ring;
                        if (!onShell)
                            continue;
                    }
                    const auto cell = m_cellStarts.find({ x, y, z });
                    if (cell == m_cellStarts.end())
                        continue;
                    for (size_t i = cell->second.first; i < cell->second.second; ++i) {
                        const size_t candidate = m_cellTriangles[i];
                        const auto& triangle = m_triangles[candidate];
                        double candidateA = 0.0;
                        double candidateB = 0.0;
                        double candidateC = 0.0;
                        const double distance = closestPointOnTriangle(point,
                            m_vertices[triangle[0]], m_vertices[triangle[1]], m_vertices[triangle[2]],
                            &candidateA, &candidateB, &candidateC);
                        if (distance > bestDistance + 1e-18)
                            continue;
                        if (std::fabs(distance - bestDistance) <= 1e-18 && candidate >= bestTriangle)
                            continue;
                        bestDistance = distance;
                        bestTriangle = candidate;
                        bestA = candidateA;
                        bestB = candidateB;
                        bestC = candidateC;
                        bestRing = std::max(std::abs(x - center.x),
                            std::max(std::abs(y - center.y), std::abs(z - center.z)));
                    }
                }
            }
        }
        if (bestTriangle != std::numeric_limits<size_t>::max() && ring > bestRing)
            break;
    }
    if (bestTriangle == std::numeric_limits<size_t>::max())
        return false;
    *triangleIndex = bestTriangle;
    *weightA = bestA;
    *weightB = bestB;
    *weightC = bestC;
    return true;
}

bool UvTransfer::locate(const Vector3& point, Vector2* uv) const
{
    if (nullptr == uv)
        return false;
    size_t triangleIndex = 0;
    double weightA = 0.0;
    double weightB = 0.0;
    double weightC = 0.0;
    if (!locateDetailed(point, &triangleIndex, &weightA, &weightB, &weightC))
        return false;
    const auto& cornerUvs = m_triangleUvs[triangleIndex];
    if (cornerUvs.size() < 3)
        return false;
    uv->setX(weightA * cornerUvs[0].x() + weightB * cornerUvs[1].x() + weightC * cornerUvs[2].x());
    uv->setY(weightA * cornerUvs[0].y() + weightB * cornerUvs[1].y() + weightC * cornerUvs[2].y());
    return std::isfinite(uv->x()) && std::isfinite(uv->y());
}

bool UvTransfer::locateTriangle(const Vector3& point, size_t* triangleIndex) const
{
    if (nullptr == triangleIndex)
        return false;
    double weightA = 0.0;
    double weightB = 0.0;
    double weightC = 0.0;
    return locateDetailed(point, triangleIndex, &weightA, &weightB, &weightC);
}

bool UvTransfer::evaluate(const Vector3& point, size_t triangleIndex, Vector2* uv) const
{
    if (nullptr == uv || triangleIndex >= m_triangles.size()
        || triangleIndex >= m_triangleUvs.size())
        return false;
    const auto& triangle = m_triangles[triangleIndex];
    const auto& cornerUvs = m_triangleUvs[triangleIndex];
    if (triangle.size() < 3 || cornerUvs.size() < 3)
        return false;
    const Vector3& a = m_vertices[triangle[0]];
    const Vector3& b = m_vertices[triangle[1]];
    const Vector3& c = m_vertices[triangle[2]];
    const Vector3 first = b - a;
    const Vector3 second = c - a;
    // Project onto the triangle's plane and solve for the coordinates in the
    // (first, second) basis: that is the same map the parameterization carries.
    Vector3 normal = Vector3::crossProduct(first, second);
    const double normalLengthSquared = normal.lengthSquared();
    if (!(normalLengthSquared > 0.0))
        return locate(point, uv);
    const Vector3 relative = point - a;
    const double offset = Vector3::dotProduct(relative, normal) / normalLengthSquared;
    const Vector3 projected = point - normal * offset;
    const Vector3 inPlane = projected - a;
    const double g11 = Vector3::dotProduct(first, first);
    const double g12 = Vector3::dotProduct(first, second);
    const double g22 = Vector3::dotProduct(second, second);
    const double r1 = Vector3::dotProduct(first, inPlane);
    const double r2 = Vector3::dotProduct(second, inPlane);
    const double determinant = g11 * g22 - g12 * g12;
    if (!(std::fabs(determinant) > 0.0))
        return locate(point, uv);
    const double x = (g22 * r1 - g12 * r2) / determinant;
    const double y = (g11 * r2 - g12 * r1) / determinant;
    uv->setX(cornerUvs[0].x() + x * (cornerUvs[1].x() - cornerUvs[0].x())
        + y * (cornerUvs[2].x() - cornerUvs[0].x()));
    uv->setY(cornerUvs[0].y() + x * (cornerUvs[1].y() - cornerUvs[0].y())
        + y * (cornerUvs[2].y() - cornerUvs[0].y()));
    return std::isfinite(uv->x()) && std::isfinite(uv->y());
}

std::vector<std::vector<Vector2>> UvTransfer::transferSharedAtlasUvs(
    const std::vector<Vector3>& sourceVertices,
    const std::vector<std::vector<size_t>>& sourceFaces,
    const std::vector<std::vector<Vector2>>& sourceFaceUvs,
    const std::vector<int>* sourceFaceMaterials,
    const std::vector<Vector3>& targetVertices,
    const std::vector<std::vector<size_t>>& targetFaces,
    const std::vector<int>* targetFaceMaterials,
    SharedUvTransferStats* stats)
{
    if (stats)
        *stats = SharedUvTransferStats();
    std::vector<std::vector<Vector2>> result(targetFaces.size());
    if (sourceVertices.empty() || sourceFaces.empty() || sourceFaceUvs.size() != sourceFaces.size()
        || targetVertices.empty() || targetFaces.empty())
        return result;

    struct SourceTri {
        size_t v[3] = { 0, 0, 0 };
        Vector2 uv[3];
        Vector3 normal;
        double area3d = 0.0;
        double areaUv = 0.0;
        double uvTo3dScale = 0.0;
        int material = -1;
        int island = -1;
    };
    std::vector<SourceTri> srcTris;
    srcTris.reserve(sourceFaces.size() * 2);

    const bool hasSrcMaterials = sourceFaceMaterials && sourceFaceMaterials->size() == sourceFaces.size();
    for (size_t fi = 0; fi < sourceFaces.size(); ++fi) {
        const auto& face = sourceFaces[fi];
        const auto& fuv = sourceFaceUvs[fi];
        if (face.size() < 3 || fuv.size() != face.size())
            continue;
        const int mat = hasSrcMaterials ? (*sourceFaceMaterials)[fi] : -1;
        for (size_t k = 1; k + 1 < face.size(); ++k) {
            const size_t i0 = face[0];
            const size_t i1 = face[k];
            const size_t i2 = face[k + 1];
            if (i0 >= sourceVertices.size() || i1 >= sourceVertices.size() || i2 >= sourceVertices.size())
                continue;
            SourceTri tri;
            tri.v[0] = i0;
            tri.v[1] = i1;
            tri.v[2] = i2;
            tri.uv[0] = fuv[0];
            tri.uv[1] = fuv[k];
            tri.uv[2] = fuv[k + 1];
            tri.material = mat;
            const Vector3 e1 = sourceVertices[i1] - sourceVertices[i0];
            const Vector3 e2 = sourceVertices[i2] - sourceVertices[i0];
            const Vector3 cross = Vector3::crossProduct(e1, e2);
            const double len = cross.length();
            tri.area3d = 0.5 * len;
            tri.normal = len > 1e-18 ? (cross / len) : Vector3(0.0, 0.0, 0.0);
            const double du1 = tri.uv[1].x() - tri.uv[0].x();
            const double dv1 = tri.uv[1].y() - tri.uv[0].y();
            const double du2 = tri.uv[2].x() - tri.uv[0].x();
            const double dv2 = tri.uv[2].y() - tri.uv[0].y();
            tri.areaUv = 0.5 * std::fabs(du1 * dv2 - du2 * dv1);
            tri.uvTo3dScale = tri.area3d > 1e-18 ? std::sqrt(tri.areaUv / tri.area3d) : 0.0;
            srcTris.push_back(tri);
        }
    }
    if (srcTris.empty())
        return result;

    // Build UV-continuous island IDs over source triangles.
    struct UndirectedEdge {
        size_t a = 0;
        size_t b = 0;
        bool operator<(const UndirectedEdge& o) const
        {
            return a != o.a ? a < o.a : b < o.b;
        }
    };
    struct EdgeIncident {
        size_t tri = 0;
        Vector2 uvA;
        Vector2 uvB;
    };
    std::map<UndirectedEdge, std::vector<EdgeIncident>> edgeMap;
    for (size_t ti = 0; ti < srcTris.size(); ++ti) {
        const SourceTri& t = srcTris[ti];
        for (int e = 0; e < 3; ++e) {
            const size_t va = t.v[e];
            const size_t vb = t.v[(e + 1) % 3];
            const Vector2& uva = t.uv[e];
            const Vector2& uvb = t.uv[(e + 1) % 3];
            if (va < vb)
                edgeMap[UndirectedEdge { va, vb }].push_back(EdgeIncident { ti, uva, uvb });
            else
                edgeMap[UndirectedEdge { vb, va }].push_back(EdgeIncident { ti, uvb, uva });
        }
    }

    std::vector<std::vector<size_t>> adj(srcTris.size());
    const auto uvClose = [](const Vector2& p, const Vector2& q) {
        return std::fabs(p.x() - q.x()) <= 1e-4 && std::fabs(p.y() - q.y()) <= 1e-4;
    };
    for (const auto& [edge, inc] : edgeMap) {
        (void)edge;
        for (size_t i = 0; i < inc.size(); ++i) {
            for (size_t j = i + 1; j < inc.size(); ++j) {
                const size_t t0 = inc[i].tri;
                const size_t t1 = inc[j].tri;
                if (hasSrcMaterials && srcTris[t0].material != srcTris[t1].material)
                    continue;
                if (uvClose(inc[i].uvA, inc[j].uvA) && uvClose(inc[i].uvB, inc[j].uvB)) {
                    adj[t0].push_back(t1);
                    adj[t1].push_back(t0);
                }
            }
        }
    }

    struct IslandBox {
        Vector2 minUv = Vector2(1.0, 1.0);
        Vector2 maxUv = Vector2(0.0, 0.0);
    };
    std::vector<IslandBox> islandBoxes;
    for (size_t ti = 0; ti < srcTris.size(); ++ti) {
        if (srcTris[ti].island >= 0)
            continue;
        const int islandId = static_cast<int>(islandBoxes.size());
        IslandBox box;
        box.minUv = Vector2(std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity());
        box.maxUv = Vector2(-std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity());
        std::queue<size_t> q;
        q.push(ti);
        srcTris[ti].island = islandId;
        while (!q.empty()) {
            const size_t cur = q.front();
            q.pop();
            for (int c = 0; c < 3; ++c) {
                const Vector2& uv = srcTris[cur].uv[c];
                box.minUv.setX(std::min(box.minUv.x(), uv.x()));
                box.minUv.setY(std::min(box.minUv.y(), uv.y()));
                box.maxUv.setX(std::max(box.maxUv.x(), uv.x()));
                box.maxUv.setY(std::max(box.maxUv.y(), uv.y()));
            }
            for (const size_t nb : adj[cur]) {
                if (srcTris[nb].island < 0) {
                    srcTris[nb].island = islandId;
                    q.push(nb);
                }
            }
        }
        box.minUv.setX(std::clamp(box.minUv.x(), 0.0, 1.0));
        box.minUv.setY(std::clamp(box.minUv.y(), 0.0, 1.0));
        box.maxUv.setX(std::clamp(box.maxUv.x(), 0.0, 1.0));
        box.maxUv.setY(std::clamp(box.maxUv.y(), 0.0, 1.0));
        islandBoxes.push_back(box);
    }

    // Build deterministic spatial grid over source triangles.
    Vector3 low = sourceVertices[0];
    Vector3 high = sourceVertices[0];
    for (const Vector3& v : sourceVertices) {
        for (int axis = 0; axis < 3; ++axis) {
            low[axis] = std::min(low[axis], v[axis]);
            high[axis] = std::max(high[axis], v[axis]);
        }
    }
    const double diagonal = (high - low).length();
    const double cellSize = std::max(1e-9, diagonal / std::max(1.0, std::cbrt(static_cast<double>(srcTris.size()))));
    struct GridKey {
        int x = 0, y = 0, z = 0;
        bool operator<(const GridKey& o) const
        {
            if (x != o.x)
                return x < o.x;
            if (y != o.y)
                return y < o.y;
            return z < o.z;
        }
    };
    const auto cellOfPt = [&](const Vector3& p) -> GridKey {
        return GridKey {
            static_cast<int>(std::floor((p.x() - low.x()) / cellSize)),
            static_cast<int>(std::floor((p.y() - low.y()) / cellSize)),
            static_cast<int>(std::floor((p.z() - low.z()) / cellSize))
        };
    };
    std::map<GridKey, std::vector<size_t>> grid;
    for (size_t ti = 0; ti < srcTris.size(); ++ti) {
        const SourceTri& t = srcTris[ti];
        Vector3 tLow = sourceVertices[t.v[0]];
        Vector3 tHigh = tLow;
        for (int c = 1; c < 3; ++c) {
            const Vector3& v = sourceVertices[t.v[c]];
            for (int axis = 0; axis < 3; ++axis) {
                tLow[axis] = std::min(tLow[axis], v[axis]);
                tHigh[axis] = std::max(tHigh[axis], v[axis]);
            }
        }
        const GridKey c0 = cellOfPt(tLow);
        const GridKey c1 = cellOfPt(tHigh);
        for (int x = c0.x; x <= c1.x; ++x)
            for (int y = c0.y; y <= c1.y; ++y)
                for (int z = c0.z; z <= c1.z; ++z)
                    grid[GridKey { x, y, z }].push_back(ti);
    }

    struct TriHit {
        size_t tri = std::numeric_limits<size_t>::max();
        double w[3] = { 0.0, 0.0, 0.0 };
        double distSq = std::numeric_limits<double>::infinity();
    };
    const auto updateBest = [](TriHit* best, size_t ti, double d2, double w0, double w1, double w2) {
        if (d2 > best->distSq + 1e-18)
            return;
        if (std::fabs(d2 - best->distSq) <= 1e-18 && ti >= best->tri)
            return;
        best->tri = ti;
        best->distSq = d2;
        best->w[0] = w0;
        best->w[1] = w1;
        best->w[2] = w2;
    };

    const auto searchGrid = [&](const Vector3& point, int reqMaterial, int reqIsland,
                                const Vector3* reqNormal, double minNormalDot) -> TriHit {
        TriHit best;
        const GridKey center = cellOfPt(point);
        const int maxRing = 8;
        for (int ring = 0; ring <= maxRing; ++ring) {
            for (int x = center.x - ring; x <= center.x + ring; ++x) {
                for (int y = center.y - ring; y <= center.y + ring; ++y) {
                    for (int z = center.z - ring; z <= center.z + ring; ++z) {
                        if (ring > 0 && std::max(std::abs(x - center.x), std::max(std::abs(y - center.y), std::abs(z - center.z))) != ring)
                            continue;
                        const auto it = grid.find(GridKey { x, y, z });
                        if (it == grid.end())
                            continue;
                        for (const size_t ti : it->second) {
                            const SourceTri& t = srcTris[ti];
                            if (reqMaterial >= 0 && t.material >= 0 && t.material != reqMaterial)
                                continue;
                            if (reqIsland >= 0 && t.island != reqIsland)
                                continue;
                            if (reqNormal && reqNormal->lengthSquared() > 0.5 && t.normal.lengthSquared() > 0.5
                                && Vector3::dotProduct(t.normal, *reqNormal) < minNormalDot)
                                continue;
                            double w0 = 0.0, w1 = 0.0, w2 = 0.0;
                            const double d2 = closestPointOnTriangle(point,
                                sourceVertices[t.v[0]], sourceVertices[t.v[1]], sourceVertices[t.v[2]],
                                &w0, &w1, &w2);
                            updateBest(&best, ti, d2, w0, w1, w2);
                        }
                    }
                }
            }
            const double lower = std::max(0.0, (ring - 1) * cellSize);
            if (ring > 0 && best.tri != std::numeric_limits<size_t>::max() && best.distSq <= lower * lower)
                return best;
        }
        if (best.tri != std::numeric_limits<size_t>::max())
            return best;
        // Deterministic brute-force fallback if outside local 8-ring neighborhood.
        for (size_t ti = 0; ti < srcTris.size(); ++ti) {
            const SourceTri& t = srcTris[ti];
            if (reqMaterial >= 0 && t.material >= 0 && t.material != reqMaterial)
                continue;
            if (reqIsland >= 0 && t.island != reqIsland)
                continue;
            if (reqNormal && reqNormal->lengthSquared() > 0.5 && t.normal.lengthSquared() > 0.5
                && Vector3::dotProduct(t.normal, *reqNormal) < minNormalDot)
                continue;
            double w0 = 0.0, w1 = 0.0, w2 = 0.0;
            const double d2 = closestPointOnTriangle(point,
                sourceVertices[t.v[0]], sourceVertices[t.v[1]], sourceVertices[t.v[2]],
                &w0, &w1, &w2);
            updateBest(&best, ti, d2, w0, w1, w2);
        }
        return best;
    };

    const auto evalAffineClamped = [&](const Vector3& point, size_t ti, const IslandBox& box, bool* wasClamped) -> Vector2 {
        const SourceTri& t = srcTris[ti];
        const Vector3& a = sourceVertices[t.v[0]];
        const Vector3& b = sourceVertices[t.v[1]];
        const Vector3& c = sourceVertices[t.v[2]];
        const Vector3 first = b - a;
        const Vector3 second = c - a;
        Vector2 uv = (t.uv[0] + t.uv[1] + t.uv[2]) * (1.0 / 3.0);
        const Vector3 normal = Vector3::crossProduct(first, second);
        const double nLen2 = normal.lengthSquared();
        if (nLen2 > 1e-18) {
            const Vector3 rel = point - a;
            const double off = Vector3::dotProduct(rel, normal) / nLen2;
            const Vector3 inPlane = (point - normal * off) - a;
            const double g11 = Vector3::dotProduct(first, first);
            const double g12 = Vector3::dotProduct(first, second);
            const double g22 = Vector3::dotProduct(second, second);
            const double r1 = Vector3::dotProduct(first, inPlane);
            const double r2 = Vector3::dotProduct(second, inPlane);
            const double det = g11 * g22 - g12 * g12;
            if (std::fabs(det) > 1e-18) {
                const double x = (g22 * r1 - g12 * r2) / det;
                const double y = (g11 * r2 - g12 * r1) / det;
                uv = Vector2(
                    t.uv[0].x() + x * (t.uv[1].x() - t.uv[0].x()) + y * (t.uv[2].x() - t.uv[0].x()),
                    t.uv[0].y() + x * (t.uv[1].y() - t.uv[0].y()) + y * (t.uv[2].y() - t.uv[0].y()));
            }
        }
        const double cx = std::clamp(uv.x(), box.minUv.x(), box.maxUv.x());
        const double cy = std::clamp(uv.y(), box.minUv.y(), box.maxUv.y());
        if (wasClamped && (cx != uv.x() || cy != uv.y()))
            *wasClamped = true;
        return Vector2(std::clamp(cx, 0.0, 1.0), std::clamp(cy, 0.0, 1.0));
    };

    const bool hasTgtMaterials = targetFaceMaterials && targetFaceMaterials->size() == targetFaces.size();
    double distortionSum = 0.0;
    size_t distortionCount = 0;

    for (size_t fi = 0; fi < targetFaces.size(); ++fi) {
        const auto& face = targetFaces[fi];
        if (face.size() < 3)
            continue;
        bool validFace = true;
        Vector3 centroid(0.0, 0.0, 0.0);
        for (const size_t vi : face) {
            if (vi >= targetVertices.size()) {
                validFace = false;
                break;
            }
            centroid += targetVertices[vi];
        }
        if (!validFace)
            continue;
        centroid /= static_cast<double>(face.size());
        const Vector3& p0 = targetVertices[face[0]];
        const Vector3& p1 = targetVertices[face[1]];
        const Vector3& p2 = targetVertices[face[2]];
        const Vector3 fnRaw = Vector3::crossProduct(p1 - p0, p2 - p0);
        const Vector3 fn = fnRaw.lengthSquared() > 1e-24 ? fnRaw.normalized() : Vector3(0.0, 0.0, 0.0);
        const int mat = hasTgtMaterials ? (*targetFaceMaterials)[fi] : -1;

        TriHit centerHit = searchGrid(centroid, mat, -1, &fn, 0.25);
        if (centerHit.tri == std::numeric_limits<size_t>::max() && mat >= 0)
            centerHit = searchGrid(centroid, mat, -1, nullptr, -1.0);
        if (centerHit.tri == std::numeric_limits<size_t>::max())
            centerHit = searchGrid(centroid, -1, -1, nullptr, -1.0);
        if (centerHit.tri == std::numeric_limits<size_t>::max())
            continue;

        const int anchorIsland = srcTris[centerHit.tri].island;
        const IslandBox& box = islandBoxes[static_cast<size_t>(anchorIsland)];
        std::vector<Vector2> outUvs(face.size());
        bool crossedSeam = false;
        bool usedFallback = false;

        for (size_t ci = 0; ci < face.size(); ++ci) {
            const Vector3& pt = targetVertices[face[ci]];
            const TriHit anyHit = searchGrid(pt, mat, -1, nullptr, -1.0);
            if (anyHit.tri != std::numeric_limits<size_t>::max()
                && srcTris[anyHit.tri].island != anchorIsland)
                crossedSeam = true;

            const TriHit islandHit = searchGrid(pt, mat, anchorIsland, nullptr, -1.0);
            if (islandHit.tri != std::numeric_limits<size_t>::max()) {
                const SourceTri& st = srcTris[islandHit.tri];
                const double u = st.uv[0].x() * islandHit.w[0] + st.uv[1].x() * islandHit.w[1] + st.uv[2].x() * islandHit.w[2];
                const double v = st.uv[0].y() * islandHit.w[0] + st.uv[1].y() * islandHit.w[1] + st.uv[2].y() * islandHit.w[2];
                outUvs[ci] = Vector2(std::clamp(u, 0.0, 1.0), std::clamp(v, 0.0, 1.0));
            } else {
                usedFallback = true;
                bool clamped = false;
                outUvs[ci] = evalAffineClamped(pt, centerHit.tri, box, &clamped);
                if (clamped && stats)
                    ++stats->clampedCorners;
            }
        }

        // Guard against collapsed UV polygon when corners snap to a seam edge.
        double uvArea = 0.0;
        for (size_t ci = 1; ci + 1 < outUvs.size(); ++ci) {
            const double du1 = outUvs[ci].x() - outUvs[0].x();
            const double dv1 = outUvs[ci].y() - outUvs[0].y();
            const double du2 = outUvs[ci + 1].x() - outUvs[0].x();
            const double dv2 = outUvs[ci + 1].y() - outUvs[0].y();
            uvArea += 0.5 * std::fabs(du1 * dv2 - du2 * dv1);
        }
        if (uvArea < 1e-12) {
            usedFallback = true;
            for (size_t ci = 0; ci < face.size(); ++ci) {
                bool clamped = false;
                outUvs[ci] = evalAffineClamped(targetVertices[face[ci]], centerHit.tri, box, &clamped);
                if (clamped && stats)
                    ++stats->clampedCorners;
            }
            uvArea = 0.0;
            for (size_t ci = 1; ci + 1 < outUvs.size(); ++ci) {
                const double du1 = outUvs[ci].x() - outUvs[0].x();
                const double dv1 = outUvs[ci].y() - outUvs[0].y();
                const double du2 = outUvs[ci + 1].x() - outUvs[0].x();
                const double dv2 = outUvs[ci + 1].y() - outUvs[0].y();
                uvArea += 0.5 * std::fabs(du1 * dv2 - du2 * dv1);
            }
        }

        double faceArea3d = 0.0;
        for (size_t ci = 1; ci + 1 < face.size(); ++ci) {
            faceArea3d += 0.5 * Vector3::crossProduct(targetVertices[face[ci]] - targetVertices[face[0]], targetVertices[face[ci + 1]] - targetVertices[face[0]]).length();
        }
        const double refScale = srcTris[centerHit.tri].uvTo3dScale;
        if (faceArea3d > 1e-18 && uvArea > 1e-18 && refScale > 1e-12) {
            const double curScale = std::sqrt(uvArea / faceArea3d);
            const double ratio = std::max(curScale / refScale, refScale / curScale);
            if (std::isfinite(ratio)) {
                distortionSum += ratio;
                ++distortionCount;
                if (stats)
                    stats->maxDistortion = std::max(stats->maxDistortion, ratio);
            }
        }

        if (stats) {
            ++stats->faces;
            if (crossedSeam)
                ++stats->seamCrossings;
            if (usedFallback)
                ++stats->fallbackFaces;
        }
        result[fi] = std::move(outUvs);
    }

    if (stats && distortionCount > 0)
        stats->meanDistortion = distortionSum / static_cast<double>(distortionCount);
    return result;
}

}
