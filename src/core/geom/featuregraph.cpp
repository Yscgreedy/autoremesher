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
#include <AutoRemesher/FeatureGraph>
#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <utility>

namespace AutoRemesher {

namespace {

    struct EdgeUse {
        uint64_t key = 0;
        size_t faceIndex = 0;
    };

    struct FeatureEdgeRecord {
        size_t u = 0;
        size_t v = 0;
        uint8_t kindMask = 0;
    };

    struct AdjacencyEntry {
        size_t neighbor = 0;
        size_t edgeIndex = 0;
    };

    double boxDistanceSquared(const Vector3& p, const Vector3& minBound, const Vector3& maxBound)
    {
        double dist2 = 0.0;
        for (int axis = 0; axis < 3; ++axis) {
            if (p[axis] < minBound[axis]) {
                const double d = minBound[axis] - p[axis];
                dist2 += d * d;
            } else if (p[axis] > maxBound[axis]) {
                const double d = p[axis] - maxBound[axis];
                dist2 += d * d;
            }
        }
        return dist2;
    }

    Vector3 closestPointOnSegment(const Vector3& p, const Vector3& a, const Vector3& b)
    {
        const Vector3 ab = b - a;
        const double len2 = ab.lengthSquared();
        if (!(len2 > 1e-24))
            return a;
        const double t = std::clamp(Vector3::dotProduct(p - a, ab) / len2, 0.0, 1.0);
        return a + ab * t;
    }

    template <typename BoundsFn>
    size_t buildBvhRecursive(
        std::vector<size_t>& order,
        size_t start,
        size_t end,
        const BoundsFn& boundsOf,
        std::vector<FeatureGraph::BvhNode>& nodes)
    {
        const size_t nodeIndex = nodes.size();
        nodes.emplace_back();

        Vector3 minB(std::numeric_limits<double>::max(),
            std::numeric_limits<double>::max(),
            std::numeric_limits<double>::max());
        Vector3 maxB(-std::numeric_limits<double>::max(),
            -std::numeric_limits<double>::max(),
            -std::numeric_limits<double>::max());
        for (size_t i = start; i < end; ++i) {
            const auto [itemMin, itemMax] = boundsOf(order[i]);
            for (int axis = 0; axis < 3; ++axis) {
                minB[axis] = std::min(minB[axis], itemMin[axis]);
                maxB[axis] = std::max(maxB[axis], itemMax[axis]);
            }
        }
        nodes[nodeIndex].minBound = minB;
        nodes[nodeIndex].maxBound = maxB;

        const size_t count = end - start;
        if (count <= 4) {
            nodes[nodeIndex].start = start;
            nodes[nodeIndex].count = count;
            return nodeIndex;
        }

        const Vector3 extent = maxB - minB;
        int splitAxis = 0;
        if (extent.y() > extent.x())
            splitAxis = 1;
        if (extent.z() > extent[splitAxis])
            splitAxis = 2;

        const size_t mid = start + count / 2;
        std::nth_element(order.begin() + static_cast<std::ptrdiff_t>(start),
            order.begin() + static_cast<std::ptrdiff_t>(mid),
            order.begin() + static_cast<std::ptrdiff_t>(end),
            [&](size_t ia, size_t ib) {
                const auto [minA, maxA] = boundsOf(ia);
                const auto [minB2, maxB2] = boundsOf(ib);
                const double ca = 0.5 * (minA[splitAxis] + maxA[splitAxis]);
                const double cb = 0.5 * (minB2[splitAxis] + maxB2[splitAxis]);
                if (ca != cb)
                    return ca < cb;
                return ia < ib;
            });

        const size_t leftIdx = buildBvhRecursive(order, start, mid, boundsOf, nodes);
        const size_t rightIdx = buildBvhRecursive(order, mid, end, boundsOf, nodes);
        nodes[nodeIndex].left = leftIdx;
        nodes[nodeIndex].right = rightIdx;
        nodes[nodeIndex].count = 0;
        return nodeIndex;
    }

} // namespace

FeatureGraph FeatureGraph::extract(
    std::span<const Vector3> vertices,
    std::span<const std::vector<size_t>> triangles,
    double creaseDegrees,
    const std::vector<int>* faceMaterialIds,
    double cornerTurnDegrees)
{
    FeatureGraph graph;
    if (vertices.empty() || triangles.empty())
        return graph;

    const bool hasMaterials = nullptr != faceMaterialIds && faceMaterialIds->size() == triangles.size();
    const double cosCrease = creaseDegrees > 0.0
        ? std::cos(std::clamp(creaseDegrees, 0.0, 180.0) * (std::numbers::pi / 180.0))
        : -2.0;
    const double cosCornerTurn = std::cos(std::clamp(cornerTurnDegrees, 0.0, 180.0) * (std::numbers::pi / 180.0));

    std::vector<Vector3> faceNormals(triangles.size());
    std::vector<EdgeUse> uses;
    uses.reserve(triangles.size() * 3);

    for (size_t f = 0; f < triangles.size(); ++f) {
        const auto& tri = triangles[f];
        if (tri.size() < 3)
            continue;
        if (tri[0] < vertices.size() && tri[1] < vertices.size() && tri[2] < vertices.size())
            faceNormals[f] = Vector3::normal(vertices[tri[0]], vertices[tri[1]], vertices[tri[2]]);
        for (size_t k = 0; k < 3; ++k) {
            size_t a = tri[k];
            size_t b = tri[(k + 1) % 3];
            if (a == b || a >= vertices.size() || b >= vertices.size())
                continue;
            if (a > b)
                std::swap(a, b);
            uses.push_back({ (static_cast<uint64_t>(a) << 32) | static_cast<uint64_t>(b), f });
        }
    }

    if (uses.empty())
        return graph;

    std::stable_sort(uses.begin(), uses.end(), [](const EdgeUse& a, const EdgeUse& b) {
        return a.key < b.key;
    });

    std::vector<FeatureEdgeRecord> featureEdges;
    for (size_t i = 0; i < uses.size();) {
        size_t j = i + 1;
        while (j < uses.size() && uses[j].key == uses[i].key)
            ++j;
        const size_t runLen = j - i;
        uint8_t mask = 0;
        if (runLen == 1) {
            mask |= static_cast<uint8_t>(FeatureEdgeKind::OpenBoundary);
        } else if (runLen == 2) {
            const size_t f0 = uses[i].faceIndex;
            const size_t f1 = uses[i + 1].faceIndex;
            if (hasMaterials && (*faceMaterialIds)[f0] != (*faceMaterialIds)[f1])
                mask |= static_cast<uint8_t>(FeatureEdgeKind::MaterialBoundary);
            if (cosCrease > -1.5) {
                const Vector3& n0 = faceNormals[f0];
                const Vector3& n1 = faceNormals[f1];
                if (!n0.isZero() && !n1.isZero() && Vector3::dotProduct(n0, n1) < cosCrease)
                    mask |= static_cast<uint8_t>(FeatureEdgeKind::Crease);
            }
        } else {
            mask |= static_cast<uint8_t>(FeatureEdgeKind::OpenBoundary);
            if (cosCrease > -1.5)
                mask |= static_cast<uint8_t>(FeatureEdgeKind::Crease);
        }
        if (mask != 0) {
            const size_t u = static_cast<size_t>(uses[i].key >> 32);
            const size_t v = static_cast<size_t>(uses[i].key & 0xffffffffu);
            featureEdges.push_back({ u, v, mask });
        }
        i = j;
    }

    if (featureEdges.empty())
        return graph;

    std::vector<std::vector<AdjacencyEntry>> adj(vertices.size());
    std::vector<uint8_t> vertexKindMask(vertices.size(), 0);
    for (size_t ei = 0; ei < featureEdges.size(); ++ei) {
        const auto& e = featureEdges[ei];
        adj[e.u].push_back({ e.v, ei });
        adj[e.v].push_back({ e.u, ei });
        vertexKindMask[e.u] |= e.kindMask;
        vertexKindMask[e.v] |= e.kindMask;
    }
    for (auto& list : adj) {
        std::sort(list.begin(), list.end(), [](const AdjacencyEntry& a, const AdjacencyEntry& b) {
            if (a.neighbor != b.neighbor)
                return a.neighbor < b.neighbor;
            return a.edgeIndex < b.edgeIndex;
        });
    }

    std::vector<uint8_t> isCorner(vertices.size(), 0);
    for (size_t v = 0; v < vertices.size(); ++v) {
        const size_t deg = adj[v].size();
        if (deg == 0)
            continue;
        bool corner = (deg != 2);
        if (!corner) {
            const auto& a0 = adj[v][0];
            const auto& a1 = adj[v][1];
            if (featureEdges[a0.edgeIndex].kindMask != featureEdges[a1.edgeIndex].kindMask) {
                corner = true;
            } else {
                const Vector3 d0 = (vertices[v] - vertices[a0.neighbor]).normalized();
                const Vector3 d1 = (vertices[a1.neighbor] - vertices[v]).normalized();
                if (!d0.isZero() && !d1.isZero() && Vector3::dotProduct(d0, d1) < cosCornerTurn)
                    corner = true;
            }
        }
        if (corner) {
            isCorner[v] = 1;
            graph.m_corners.push_back({ vertices[v], vertexKindMask[v], deg });
        }
    }

    std::vector<uint8_t> edgeVisited(featureEdges.size(), 0);
    auto traceChain = [&](size_t startV, size_t firstEdgeIdx, size_t firstNextV, bool closedLoop) {
        FeaturePolyline poly;
        poly.closed = closedLoop;
        poly.kindMask = featureEdges[firstEdgeIdx].kindMask;
        poly.points.push_back(vertices[startV]);

        edgeVisited[firstEdgeIdx] = 1;
        size_t currV = firstNextV;
        poly.points.push_back(vertices[currV]);

        while (!isCorner[currV] && adj[currV].size() == 2) {
            size_t nextEdge = std::numeric_limits<size_t>::max();
            size_t nextV = std::numeric_limits<size_t>::max();
            for (const auto& entry : adj[currV]) {
                if (!edgeVisited[entry.edgeIndex]) {
                    nextEdge = entry.edgeIndex;
                    nextV = entry.neighbor;
                    break;
                }
            }
            if (nextEdge == std::numeric_limits<size_t>::max())
                break;
            edgeVisited[nextEdge] = 1;
            poly.kindMask |= featureEdges[nextEdge].kindMask;
            if (closedLoop && nextV == startV)
                break;
            currV = nextV;
            poly.points.push_back(vertices[currV]);
        }

        const size_t polyId = graph.m_polylines.size();
        const size_t count = poly.points.size();
        for (size_t i = 0; i + 1 < count; ++i) {
            const Vector3& a = poly.points[i];
            const Vector3& b = poly.points[i + 1];
            const Vector3 t = (b - a).normalized();
            graph.m_segments.push_back({ a, b, t, poly.kindMask, polyId });
        }
        if (closedLoop && count >= 2) {
            const Vector3& a = poly.points.back();
            const Vector3& b = poly.points.front();
            const Vector3 t = (b - a).normalized();
            graph.m_segments.push_back({ a, b, t, poly.kindMask, polyId });
        }
        graph.m_polylines.push_back(std::move(poly));
    };

    for (size_t v = 0; v < vertices.size(); ++v) {
        if (!isCorner[v])
            continue;
        for (const auto& entry : adj[v]) {
            if (!edgeVisited[entry.edgeIndex])
                traceChain(v, entry.edgeIndex, entry.neighbor, false);
        }
    }

    for (size_t v = 0; v < vertices.size(); ++v) {
        if (isCorner[v] || adj[v].empty())
            continue;
        for (const auto& entry : adj[v]) {
            if (!edgeVisited[entry.edgeIndex])
                traceChain(v, entry.edgeIndex, entry.neighbor, true);
        }
    }

    graph.buildBvh();
    return graph;
}

void FeatureGraph::buildBvh()
{
    m_segmentBvh.clear();
    m_segmentOrder.clear();
    if (!m_segments.empty()) {
        m_segmentOrder.resize(m_segments.size());
        for (size_t i = 0; i < m_segments.size(); ++i)
            m_segmentOrder[i] = i;
        m_segmentBvh.reserve(m_segments.size() * 2);
        auto segBounds = [&](size_t idx) -> std::pair<Vector3, Vector3> {
            const auto& s = m_segments[idx];
            return {
                Vector3(std::min(s.a.x(), s.b.x()), std::min(s.a.y(), s.b.y()), std::min(s.a.z(), s.b.z())),
                Vector3(std::max(s.a.x(), s.b.x()), std::max(s.a.y(), s.b.y()), std::max(s.a.z(), s.b.z()))
            };
        };
        buildBvhRecursive(m_segmentOrder, 0, m_segmentOrder.size(), segBounds, m_segmentBvh);
    }

    m_cornerBvh.clear();
    m_cornerOrder.clear();
    if (!m_corners.empty()) {
        m_cornerOrder.resize(m_corners.size());
        for (size_t i = 0; i < m_corners.size(); ++i)
            m_cornerOrder[i] = i;
        m_cornerBvh.reserve(m_corners.size() * 2);
        auto cornerBounds = [&](size_t idx) -> std::pair<Vector3, Vector3> {
            const Vector3& pos = m_corners[idx].position;
            return { pos, pos };
        };
        buildBvhRecursive(m_cornerOrder, 0, m_cornerOrder.size(), cornerBounds, m_cornerBvh);
    }
}

bool FeatureGraph::queryNearestSegment(const Vector3& p, double maxRadius, FeatureQueryHit* hit) const
{
    if (nullptr == hit)
        return false;
    *hit = FeatureQueryHit {};
    if (m_segmentBvh.empty() || !(maxRadius > 0.0))
        return false;

    double bestDist2 = maxRadius * maxRadius;
    size_t bestSeg = std::numeric_limits<size_t>::max();
    Vector3 bestPoint;

    size_t stack[128];
    size_t sp = 0;
    stack[sp++] = 0;
    while (sp > 0) {
        const BvhNode& node = m_segmentBvh[stack[--sp]];
        if (boxDistanceSquared(p, node.minBound, node.maxBound) > bestDist2)
            continue;
        if (node.count > 0) {
            for (size_t k = 0; k < node.count; ++k) {
                const size_t segIdx = m_segmentOrder[node.start + k];
                const auto& seg = m_segments[segIdx];
                const Vector3 candidate = closestPointOnSegment(p, seg.a, seg.b);
                const double d2 = (candidate - p).lengthSquared();
                if (d2 < bestDist2 || (d2 == bestDist2 && segIdx < bestSeg)) {
                    bestDist2 = d2;
                    bestSeg = segIdx;
                    bestPoint = candidate;
                }
            }
        } else {
            const double dLeft = boxDistanceSquared(p, m_segmentBvh[node.left].minBound, m_segmentBvh[node.left].maxBound);
            const double dRight = boxDistanceSquared(p, m_segmentBvh[node.right].minBound, m_segmentBvh[node.right].maxBound);
            if (dLeft < dRight) {
                if (dRight <= bestDist2 && sp < 128)
                    stack[sp++] = node.right;
                if (dLeft <= bestDist2 && sp < 128)
                    stack[sp++] = node.left;
            } else {
                if (dLeft <= bestDist2 && sp < 128)
                    stack[sp++] = node.left;
                if (dRight <= bestDist2 && sp < 128)
                    stack[sp++] = node.right;
            }
        }
    }

    if (bestSeg == std::numeric_limits<size_t>::max())
        return false;
    const auto& seg = m_segments[bestSeg];
    hit->valid = true;
    hit->point = bestPoint;
    hit->tangent = seg.tangent;
    hit->distanceSquared = bestDist2;
    hit->kindMask = seg.kindMask;
    hit->isCorner = false;
    hit->polylineId = seg.polylineId;
    return true;
}

bool FeatureGraph::queryNearestCorner(const Vector3& p, double maxRadius, Vector3* cornerPos, double* distSq) const
{
    if (m_cornerBvh.empty() || !(maxRadius > 0.0))
        return false;

    double bestDist2 = maxRadius * maxRadius;
    size_t bestIdx = std::numeric_limits<size_t>::max();

    size_t stack[128];
    size_t sp = 0;
    stack[sp++] = 0;
    while (sp > 0) {
        const BvhNode& node = m_cornerBvh[stack[--sp]];
        if (boxDistanceSquared(p, node.minBound, node.maxBound) > bestDist2)
            continue;
        if (node.count > 0) {
            for (size_t k = 0; k < node.count; ++k) {
                const size_t cIdx = m_cornerOrder[node.start + k];
                const double d2 = (m_corners[cIdx].position - p).lengthSquared();
                if (d2 < bestDist2 || (d2 == bestDist2 && cIdx < bestIdx)) {
                    bestDist2 = d2;
                    bestIdx = cIdx;
                }
            }
        } else {
            const double dLeft = boxDistanceSquared(p, m_cornerBvh[node.left].minBound, m_cornerBvh[node.left].maxBound);
            const double dRight = boxDistanceSquared(p, m_cornerBvh[node.right].minBound, m_cornerBvh[node.right].maxBound);
            if (dLeft < dRight) {
                if (dRight <= bestDist2 && sp < 128)
                    stack[sp++] = node.right;
                if (dLeft <= bestDist2 && sp < 128)
                    stack[sp++] = node.left;
            } else {
                if (dLeft <= bestDist2 && sp < 128)
                    stack[sp++] = node.left;
                if (dRight <= bestDist2 && sp < 128)
                    stack[sp++] = node.right;
            }
        }
    }

    if (bestIdx == std::numeric_limits<size_t>::max())
        return false;
    if (nullptr != cornerPos)
        *cornerPos = m_corners[bestIdx].position;
    if (nullptr != distSq)
        *distSq = bestDist2;
    return true;
}

} // namespace AutoRemesher
