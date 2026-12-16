/*
 *  Copyright (c) 2020 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved. 
 *
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:

 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.

 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */
#include <AutoRemesher/MeshSeparator>
#include <algorithm>
#include <cmath>
#include <core/geom/meshcleanup.h>
#include <cstdint>
#include <functional>
#include <limits>
#include <queue>
#include <unordered_set>
#include <utility>

namespace AutoRemesher {

namespace {

    // A directed edge packed into one key, so the adjacency lookup can be a
    // sorted array instead of a red black tree with a node per edge.  Vertex
    // indices above 2^32 cannot be packed; the table then keeps an unpacked
    // flat array sorted the same way, so no tree container is needed there
    // either.
    const size_t maximumPackableVertexIndex = 0xffffffffu;

    inline uint64_t packDirectedEdge(size_t from, size_t to)
    {
        return ((uint64_t)from << 32) | (uint64_t)to;
    }

    struct UnpackedDirectedEdgeFace {
        size_t from = 0;
        size_t to = 0;
        size_t face = 0;
    };

    // Directed edge (from, to) -> the last face that wrote it, matching the
    // old std::map assignment (highest face index wins).  Both flat forms use
    // std::stable_sort keyed on the edge alone and never tbb::parallel_sort:
    // entries for one key stay in insertion order (face ascending), so the
    // last entry of the run is the map's winner.
    class DirectedEdgeFaceTable {
    public:
        void build(const std::vector<std::vector<size_t>>& faces)
        {
            packed.clear();
            unpacked.clear();
            size_t edgeCount = 0;
            for (const auto& face : faces)
                edgeCount += face.size();
            packed.reserve(edgeCount);
            bool packable = true;
            for (size_t index = 0; index < faces.size() && packable; ++index) {
                const auto& face = faces[index];
                for (size_t i = 0; i < face.size(); i++) {
                    size_t j = (i + 1) % face.size();
                    if (face[i] > maximumPackableVertexIndex || face[j] > maximumPackableVertexIndex) {
                        packable = false;
                        break;
                    }
                    packed.push_back({ packDirectedEdge(face[i], face[j]), index });
                }
            }
            if (packable) {
                std::ranges::stable_sort(packed, std::less {}, [](const auto& entry) {
                    return entry.first;
                });
                packedMode = true;
                return;
            }
            packed.clear();
            unpacked.reserve(edgeCount);
            for (size_t index = 0; index < faces.size(); ++index) {
                const auto& face = faces[index];
                for (size_t i = 0; i < face.size(); i++) {
                    const size_t j = (i + 1) % face.size();
                    unpacked.push_back({ face[i], face[j], index });
                }
            }
            std::stable_sort(unpacked.begin(), unpacked.end(),
                [](const UnpackedDirectedEdgeFace& lhs, const UnpackedDirectedEdgeFace& rhs) {
                    if (lhs.from != rhs.from)
                        return lhs.from < rhs.from;
                    return lhs.to < rhs.to;
                });
            packedMode = false;
        }

        size_t faceOf(size_t from, size_t to) const
        {
            if (packedMode) {
                const uint64_t key = packDirectedEdge(from, to);
                auto it = std::upper_bound(packed.begin(), packed.end(), key,
                    [](uint64_t value, const std::pair<uint64_t, size_t>& entry) {
                        return value < entry.first;
                    });
                if (it == packed.begin())
                    return std::numeric_limits<size_t>::max();
                --it;
                if (it->first != key)
                    return std::numeric_limits<size_t>::max();
                return it->second;
            }
            const std::pair<size_t, size_t> key { from, to };
            auto it = std::upper_bound(unpacked.begin(), unpacked.end(), key,
                [](const std::pair<size_t, size_t>& value, const UnpackedDirectedEdgeFace& entry) {
                    if (value.first != entry.from)
                        return value.first < entry.from;
                    return value.second < entry.to;
                });
            if (it == unpacked.begin())
                return std::numeric_limits<size_t>::max();
            --it;
            if (it->from != from || it->to != to)
                return std::numeric_limits<size_t>::max();
            return it->face;
        }

    private:
        std::vector<std::pair<uint64_t, size_t>> packed;
        std::vector<UnpackedDirectedEdgeFace> unpacked;
        bool packedMode = true;
    };

    struct UndirectedEdgeUse {
        size_t u = 0;
        size_t v = 0;
        size_t face = 0;
        bool forward = true; // true when face traverses u -> v, false when v -> u
    };

    std::vector<UndirectedEdgeUse> buildUndirectedEdgeUses(const std::vector<std::vector<size_t>>& triangles)
    {
        std::vector<UndirectedEdgeUse> uses;
        uses.reserve(triangles.size() * 3);
        for (size_t fi = 0; fi < triangles.size(); ++fi) {
            const auto& f = triangles[fi];
            if (f.size() != 3)
                continue;
            for (size_t k = 0; k < 3; ++k) {
                const size_t a = f[k];
                const size_t b = f[(k + 1) % 3];
                if (a == b)
                    continue;
                if (a < b)
                    uses.push_back({ a, b, fi, true });
                else
                    uses.push_back({ b, a, fi, false });
            }
        }
        std::sort(uses.begin(), uses.end(), [](const UndirectedEdgeUse& lhs, const UndirectedEdgeUse& rhs) {
            if (lhs.u != rhs.u)
                return lhs.u < rhs.u;
            if (lhs.v != rhs.v)
                return lhs.v < rhs.v;
            return lhs.face < rhs.face;
        });
        return uses;
    }

    double triangleArea(const std::vector<Vector3>& vertices, const std::vector<size_t>& tri)
    {
        if (tri.size() != 3 || tri[0] >= vertices.size() || tri[1] >= vertices.size() || tri[2] >= vertices.size())
            return 0.0;
        const Vector3 e1 = vertices[tri[1]] - vertices[tri[0]];
        const Vector3 e2 = vertices[tri[2]] - vertices[tri[0]];
        return 0.5 * Vector3::crossProduct(e1, e2).length();
    }

    bool rayIntersectsTriangle(const Vector3& origin, const Vector3& dir,
        const Vector3& v0, const Vector3& v1, const Vector3& v2, double tMin)
    {
        const Vector3 e1 = v1 - v0;
        const Vector3 e2 = v2 - v0;
        const Vector3 p = Vector3::crossProduct(dir, e2);
        const double det = Vector3::dotProduct(e1, p);
        if (std::fabs(det) < 1e-12)
            return false;
        const double invDet = 1.0 / det;
        const Vector3 tvec = origin - v0;
        const double u = Vector3::dotProduct(tvec, p) * invDet;
        if (u < 0.0 || u > 1.0)
            return false;
        const Vector3 q = Vector3::crossProduct(tvec, e1);
        const double v = Vector3::dotProduct(dir, q) * invDet;
        if (v < 0.0 || u + v > 1.0)
            return false;
        const double t = Vector3::dotProduct(e2, q) * invDet;
        return t > tMin;
    }

    std::vector<std::vector<size_t>> buildUndirectedComponents(
        const std::vector<std::vector<size_t>>& triangles,
        const std::vector<UndirectedEdgeUse>& uses)
    {
        std::vector<std::vector<size_t>> adj(triangles.size());
        for (size_t i = 0; i < uses.size();) {
            size_t j = i + 1;
            while (j < uses.size() && uses[j].u == uses[i].u && uses[j].v == uses[i].v)
                ++j;
            for (size_t a = i; a < j; ++a) {
                for (size_t b = a + 1; b < j; ++b) {
                    if (uses[a].face != uses[b].face) {
                        adj[uses[a].face].push_back(uses[b].face);
                        adj[uses[b].face].push_back(uses[a].face);
                    }
                }
            }
            i = j;
        }
        for (auto& nbrs : adj) {
            std::sort(nbrs.begin(), nbrs.end());
            nbrs.erase(std::unique(nbrs.begin(), nbrs.end()), nbrs.end());
        }
        std::vector<char> visited(triangles.size(), 0);
        std::vector<std::vector<size_t>> components;
        std::queue<size_t> q;
        for (size_t f = 0; f < triangles.size(); ++f) {
            if (visited[f])
                continue;
            std::vector<size_t> comp;
            visited[f] = 1;
            q.push(f);
            while (!q.empty()) {
                const size_t cur = q.front();
                q.pop();
                comp.push_back(cur);
                for (const size_t nxt : adj[cur]) {
                    if (!visited[nxt]) {
                        visited[nxt] = 1;
                        q.push(nxt);
                    }
                }
            }
            std::sort(comp.begin(), comp.end());
            components.push_back(std::move(comp));
        }
        return components;
    }

    bool pointInTriangle2D(double px, double py,
        double ax, double ay, double bx, double by, double cx, double cy)
    {
        const auto cross2 = [](double ux, double uy, double vx, double vy) {
            return ux * vy - uy * vx;
        };
        const double c1 = cross2(bx - ax, by - ay, px - ax, py - ay);
        const double c2 = cross2(cx - bx, cy - by, px - bx, py - by);
        const double c3 = cross2(ax - cx, ay - cy, px - cx, py - cy);
        const double eps = -1e-12;
        return c1 >= eps && c2 >= eps && c3 >= eps;
    }

    void earClipLoop(const std::vector<Vector3>& vertices,
        const std::vector<size_t>& loop,
        std::vector<std::vector<size_t>>* outTris)
    {
        if (loop.size() < 3)
            return;
        for (const size_t vi : loop) {
            if (vi >= vertices.size())
                return;
        }
        if (loop.size() == 3) {
            outTris->push_back({ loop[0], loop[1], loop[2] });
            return;
        }
        // Newell normal for the loop plane.
        Vector3 normal(0.0, 0.0, 0.0);
        for (size_t i = 0; i < loop.size(); ++i) {
            const Vector3& cur = vertices[loop[i]];
            const Vector3& nxt = vertices[loop[(i + 1) % loop.size()]];
            normal.setX(normal.x() + (cur.y() - nxt.y()) * (cur.z() + nxt.z()));
            normal.setY(normal.y() + (cur.z() - nxt.z()) * (cur.x() + nxt.x()));
            normal.setZ(normal.z() + (cur.x() - nxt.x()) * (cur.y() + nxt.y()));
        }
        if (normal.lengthSquared() < 1e-24)
            normal = Vector3(0.0, 1.0, 0.0);
        else
            normal.normalize();
        const Vector3 helper = std::fabs(normal.x()) < 0.9 ? Vector3(1.0, 0.0, 0.0) : Vector3(0.0, 1.0, 0.0);
        const Vector3 axisU = Vector3::crossProduct(normal, helper).normalized();
        const Vector3 axisV = Vector3::crossProduct(normal, axisU).normalized();

        std::vector<size_t> poly = loop;
        while (poly.size() > 3) {
            const size_t n = poly.size();
            size_t bestIdx = n;
            double bestScore = -1.0;
            size_t fallbackIdx = 0;
            double fallbackArea = std::numeric_limits<double>::max();
            for (size_t i = 0; i < n; ++i) {
                const size_t iPrev = poly[(i + n - 1) % n];
                const size_t iCurr = poly[i];
                const size_t iNext = poly[(i + 1) % n];
                const Vector3& a = vertices[iPrev];
                const Vector3& b = vertices[iCurr];
                const Vector3& c = vertices[iNext];
                const Vector3 cross = Vector3::crossProduct(b - a, c - b);
                const double area2 = cross.length();
                if (area2 < fallbackArea) {
                    fallbackArea = area2;
                    fallbackIdx = i;
                }
                if (Vector3::dotProduct(cross, normal) <= 1e-14)
                    continue;
                const double ax = Vector3::dotProduct(a, axisU);
                const double ay = Vector3::dotProduct(a, axisV);
                const double bx = Vector3::dotProduct(b, axisU);
                const double by = Vector3::dotProduct(b, axisV);
                const double cx = Vector3::dotProduct(c, axisU);
                const double cy = Vector3::dotProduct(c, axisV);
                bool containsOther = false;
                for (size_t j = 0; j < n; ++j) {
                    if (j == i || j == (i + n - 1) % n || j == (i + 1) % n)
                        continue;
                    const size_t vj = poly[j];
                    if (vj == iPrev || vj == iCurr || vj == iNext)
                        continue;
                    const double px = Vector3::dotProduct(vertices[vj], axisU);
                    const double py = Vector3::dotProduct(vertices[vj], axisV);
                    if (pointInTriangle2D(px, py, ax, ay, bx, by, cx, cy)) {
                        containsOther = true;
                        break;
                    }
                }
                if (containsOther)
                    continue;
                // Prefer well-shaped ears (high area / perimeter^2).
                const double perim = (b - a).length() + (c - b).length() + (a - c).length();
                const double score = perim > 1e-12 ? (area2 / (perim * perim)) : 0.0;
                if (score > bestScore) {
                    bestScore = score;
                    bestIdx = i;
                }
            }
            const size_t pick = bestIdx < n ? bestIdx : fallbackIdx;
            const size_t iPrev = poly[(pick + n - 1) % n];
            const size_t iCurr = poly[pick];
            const size_t iNext = poly[(pick + 1) % n];
            outTris->push_back({ iPrev, iCurr, iNext });
            poly.erase(poly.begin() + static_cast<ptrdiff_t>(pick));
        }
        outTris->push_back({ poly[0], poly[1], poly[2] });
    }

}

void MeshSeparator::splitToIslands(const std::vector<std::vector<size_t>>& faces,
    std::vector<std::vector<std::vector<size_t>>>& islands)
{
    // Kept as the reference implementation: splitToIslandsFlat below has to
    // reproduce this face order exactly, and the nested form is what the image
    // side still consumes.
    DirectedEdgeFaceTable edgeToFace;
    edgeToFace.build(faces);

    const auto oppositeFaceOf = [&](size_t from, size_t to) {
        return edgeToFace.faceOf(from, to);
    };

    // The flood fill stays serial and visits faces in the same order as before,
    // so the islands and the faces inside them come out unchanged.
    std::vector<char> processedFaces(faces.size(), 0);
    std::queue<size_t> waitFaces;
    std::vector<size_t> islandIndices;
    for (size_t indexInGroup = 0; indexInGroup < faces.size(); ++indexInGroup) {
        if (processedFaces[indexInGroup])
            continue;
        waitFaces.push(indexInGroup);
        islandIndices.clear();
        while (!waitFaces.empty()) {
            size_t index = waitFaces.front();
            waitFaces.pop();
            if (processedFaces[index])
                continue;
            const auto& face = faces[index];
            for (size_t i = 0; i < face.size(); i++) {
                size_t j = (i + 1) % face.size();
                const size_t oppositeFace = oppositeFaceOf(face[j], face[i]);
                if (std::numeric_limits<size_t>::max() == oppositeFace)
                    continue;
                waitFaces.push(oppositeFace);
            }
            islandIndices.push_back(index);
            processedFaces[index] = 1;
        }
        if (islandIndices.empty())
            continue;
        std::vector<std::vector<size_t>> island;
        island.reserve(islandIndices.size());
        for (const size_t index : islandIndices)
            island.push_back(faces[index]);
        islands.push_back(std::move(island));
    }
}

bool MeshSeparator::splitToIslandsFlat(const std::vector<std::vector<size_t>>& faces,
    IslandSet& islands)
{
    islands.faceOffsets.clear();
    islands.faceIndices.clear();
    if (faces.empty())
        return true;
    // One pass up front: a vertex index past 2^32 means the flat form cannot
    // represent this mesh, and the caller falls back before any work is done.
    for (const auto& face : faces)
        for (const size_t vertex : face)
            if (vertex > 0xffffffffu)
                return false;

    DirectedEdgeFaceTable edgeToFace;
    edgeToFace.build(faces);
    const auto oppositeFaceOf = [&](size_t from, size_t to) {
        return edgeToFace.faceOf(from, to);
    };

    // Same flood fill as the nested overload, in the same order: the island list
    // is emitted as (offset, count) pairs and the corner indices are appended as
    // each island closes, so no intermediate vector of vectors exists.
    std::vector<char> processedFaces(faces.size(), 0);
    std::queue<size_t> waitFaces;
    std::vector<size_t> islandIndices;
    islands.faceOffsets.push_back(0);
    for (size_t indexInGroup = 0; indexInGroup < faces.size(); ++indexInGroup) {
        if (processedFaces[indexInGroup])
            continue;
        waitFaces.push(indexInGroup);
        islandIndices.clear();
        while (!waitFaces.empty()) {
            size_t index = waitFaces.front();
            waitFaces.pop();
            if (processedFaces[index])
                continue;
            const auto& face = faces[index];
            for (size_t i = 0; i < face.size(); i++) {
                size_t j = (i + 1) % face.size();
                const size_t oppositeFace = oppositeFaceOf(face[j], face[i]);
                if (std::numeric_limits<size_t>::max() == oppositeFace)
                    continue;
                waitFaces.push(oppositeFace);
            }
            islandIndices.push_back(index);
            processedFaces[index] = 1;
        }
        if (islandIndices.empty())
            continue;
        for (const size_t index : islandIndices) {
            for (const size_t vertex : faces[index])
                islands.faceIndices.push_back(static_cast<uint32_t>(vertex));
        }
        islands.faceOffsets.push_back(islands.faceIndices.size());
    }
    return true;
}

PreprocessCleanupStats MeshSeparator::cleanupTriangles(std::vector<Vector3>& vertices,
    std::vector<std::vector<size_t>>& triangles,
    const PreprocessCleanupOptions& options,
    std::vector<size_t>* survivingSourceFaceIndices,
    std::vector<size_t>* survivingSourceVertexIndices)
{
    PreprocessCleanupStats stats;
    if (!options.active() || vertices.empty() || triangles.empty())
        return stats;

    std::vector<size_t> sourceFaces(triangles.size());
    for (size_t i = 0; i < triangles.size(); ++i)
        sourceFaces[i] = i;

    // The two vertex-level passes run first, because they
    // decide what the face-level passes below even see.  A seam split into two
    // coincident border rows reads as two islands until it is stitched, so running
    // the debris pass first would delete the shell the stitch was about to join.
    // The order is stitch -> non-manifold -> debris -> winding -> hole fill.
    if (options.stitchCracksTolerance > 0.0) {
        meshcleanup::stitchBoundaryCracks(vertices, triangles, sourceFaces,
            options.stitchCracksTolerance, stats, survivingSourceVertexIndices);
    } else if (nullptr != survivingSourceVertexIndices) {
        survivingSourceVertexIndices->resize(vertices.size());
        for (size_t index = 0; index < vertices.size(); ++index)
            (*survivingSourceVertexIndices)[index] = index;
    }
    if (options.repairNonManifoldEdges)
        meshcleanup::repairNonManifoldEdges(vertices, triangles, sourceFaces, stats);

    // The genus pass, after the two repairs that make the
    // input a closed edge-manifold shell and before anything that reasons about
    // islands.  It is the only pass here that changes the topology, so it runs on
    // the surface the other two just certified, and the cap centroids it appends
    // extend the vertex mapping rather than invalidating it.
    if (options.tunnelPlug.simplifyGenus
        && plugTunnels(vertices, triangles, sourceFaces, options.tunnelPlug, stats.tunnel)) {
        if (nullptr != survivingSourceVertexIndices && stats.tunnel.verticesAdded > 0) {
            survivingSourceVertexIndices->resize(vertices.size(),
                std::numeric_limits<size_t>::max());
        }
    }

    // 1. Island-level floating debris removal.
    if (options.removeDebrisRatio > 0.0 || options.minIslandFaces > 0) {
        const std::vector<UndirectedEdgeUse> uses = buildUndirectedEdgeUses(triangles);
        const std::vector<std::vector<size_t>> components = buildUndirectedComponents(triangles, uses);
        if (components.size() > 1) {
            std::vector<double> areas(components.size(), 0.0);
            double totalArea = 0.0;
            size_t largestIdx = 0;
            for (size_t ci = 0; ci < components.size(); ++ci) {
                double area = 0.0;
                for (const size_t fi : components[ci])
                    area += triangleArea(vertices, triangles[fi]);
                areas[ci] = area;
                totalArea += area;
                if (area > areas[largestIdx]
                    || (area == areas[largestIdx] && components[ci].size() > components[largestIdx].size())) {
                    largestIdx = ci;
                }
            }
            std::vector<char> dropFace(triangles.size(), 0);
            for (size_t ci = 0; ci < components.size(); ++ci) {
                if (ci == largestIdx)
                    continue;
                const bool tooFewFaces = options.minIslandFaces > 0 && components[ci].size() < options.minIslandFaces;
                const bool tooSmallArea = options.removeDebrisRatio > 0.0 && totalArea > 0.0
                    && (areas[ci] / totalArea) < options.removeDebrisRatio;
                if (tooFewFaces || tooSmallArea) {
                    ++stats.debrisIslandsRemoved;
                    stats.debrisFacesRemoved += components[ci].size();
                    for (const size_t fi : components[ci])
                        dropFace[fi] = 1;
                }
            }
            if (stats.debrisFacesRemoved > 0) {
                std::vector<std::vector<size_t>> keptTris;
                std::vector<size_t> keptSources;
                keptTris.reserve(triangles.size() - stats.debrisFacesRemoved);
                keptSources.reserve(triangles.size() - stats.debrisFacesRemoved);
                for (size_t fi = 0; fi < triangles.size(); ++fi) {
                    if (!dropFace[fi]) {
                        keptTris.push_back(std::move(triangles[fi]));
                        keptSources.push_back(sourceFaces[fi]);
                    }
                }
                triangles = std::move(keptTris);
                sourceFaces = std::move(keptSources);
            }
        }
    }

    // 2. Per-island consistent winding unification and outward orientation fix.
    if (options.autoFixWinding && !triangles.empty()) {
        const std::vector<UndirectedEdgeUse> uses = buildUndirectedEdgeUses(triangles);
        const std::vector<std::vector<size_t>> components = buildUndirectedComponents(triangles, uses);

        struct ManifoldLink {
            size_t neighbor = 0;
            bool sameDirection = false;
        };
        std::vector<std::vector<ManifoldLink>> manifoldAdj(triangles.size());
        std::vector<size_t> boundaryEdgesPerFace(triangles.size(), 0);
        for (size_t i = 0; i < uses.size();) {
            size_t j = i + 1;
            while (j < uses.size() && uses[j].u == uses[i].u && uses[j].v == uses[i].v)
                ++j;
            const size_t count = j - i;
            if (count == 2 && uses[i].face != uses[i + 1].face) {
                const bool sameDir = (uses[i].forward == uses[i + 1].forward);
                manifoldAdj[uses[i].face].push_back({ uses[i + 1].face, sameDir });
                manifoldAdj[uses[i + 1].face].push_back({ uses[i].face, sameDir });
            } else if (count == 1) {
                ++boundaryEdgesPerFace[uses[i].face];
            }
            i = j;
        }
        for (auto& links : manifoldAdj) {
            std::ranges::sort(links, std::less {}, &ManifoldLink::neighbor);
        }

        std::vector<char> visited(triangles.size(), 0);
        std::vector<char> flipped(triangles.size(), 0);
        for (const auto& comp : components) {
            if (comp.empty())
                continue;
            // 2a. Unify local winding across manifold edges via BFS.
            for (const size_t seed : comp) {
                if (visited[seed])
                    continue;
                std::queue<size_t> q;
                visited[seed] = 1;
                flipped[seed] = 0;
                q.push(seed);
                while (!q.empty()) {
                    const size_t cur = q.front();
                    q.pop();
                    for (const ManifoldLink& link : manifoldAdj[cur]) {
                        if (visited[link.neighbor])
                            continue;
                        visited[link.neighbor] = 1;
                        // If both faces originally traversed the shared edge in
                        // the same direction, their flip parities must differ.
                        flipped[link.neighbor] = link.sameDirection ? static_cast<char>(1 - flipped[cur]) : flipped[cur];
                        q.push(link.neighbor);
                    }
                }
            }

            // Apply local flips tentatively so volume / ray checks see unified orientation.
            for (const size_t fi : comp) {
                if (flipped[fi] && triangles[fi].size() == 3)
                    std::swap(triangles[fi][1], triangles[fi][2]);
            }

            // 2b. Check global outward orientation of the unified island.
            size_t compBoundaryEdges = 0;
            bool haveBbox = false;
            Vector3 bboxMin;
            Vector3 bboxMax;
            for (const size_t fi : comp) {
                compBoundaryEdges += boundaryEdgesPerFace[fi];
                for (const size_t vi : triangles[fi]) {
                    if (vi < vertices.size()) {
                        if (!haveBbox) {
                            bboxMin = vertices[vi];
                            bboxMax = vertices[vi];
                            haveBbox = true;
                        } else {
                            for (int k = 0; k < 3; ++k) {
                                bboxMin[k] = std::min(bboxMin[k], vertices[vi][k]);
                                bboxMax[k] = std::max(bboxMax[k], vertices[vi][k]);
                            }
                        }
                    }
                }
            }
            if (!haveBbox)
                continue;
            const Vector3 origin = bboxMin;
            bool flipWholeIsland = false;
            if (0 == compBoundaryEdges) {
                const Vector3 span = bboxMax - bboxMin;
                const double extent = std::max({ span.x(), span.y(), span.z() });
                if (!(extent > 0.0) || !std::isfinite(extent))
                    continue;
                const auto normalized = [&](size_t index) {
                    const Vector3 offset = vertices[index] - origin;
                    return Vector3(offset.x() / extent, offset.y() / extent, offset.z() / extent);
                };
                long double signedVol6 = 0.0;
                long double sumAbsVol6 = 0.0;
                for (const size_t fi : comp) {
                    const auto& t = triangles[fi];
                    if (t.size() != 3 || t[0] >= vertices.size() || t[1] >= vertices.size() || t[2] >= vertices.size())
                        continue;
                    const Vector3 a = normalized(t[0]);
                    const Vector3 b = normalized(t[1]);
                    const Vector3 c = normalized(t[2]);
                    const double term = Vector3::dotProduct(a, Vector3::crossProduct(b, c));
                    signedVol6 += term;
                    sumAbsVol6 += std::fabs(term);
                }
                // Decide from the normalized sign, allowing for cancellation
                // between terms without rejecting a legitimate thin shell.
                flipWholeIsland = signedVol6 < -64.0 * std::numeric_limits<double>::epsilon() * sumAbsVol6;
            } else {
                const double diag = (bboxMax - bboxMin).length();
                const double rayEps = std::max(1e-7, diag * 1e-5);
                const size_t stride = std::max<size_t>(1, comp.size() / 64);
                const Vector3 bboxCenter = (bboxMin + bboxMax) * 0.5;
                double inwardVotes = 0.0;
                double outwardVotes = 0.0;
                double radialDotSum = 0.0;
                double totalSampleArea = 0.0;
                for (size_t idx = 0; idx < comp.size(); idx += stride) {
                    const size_t fi = comp[idx];
                    const auto& t = triangles[fi];
                    if (t.size() != 3 || t[0] >= vertices.size() || t[1] >= vertices.size() || t[2] >= vertices.size())
                        continue;
                    const Vector3& v0 = vertices[t[0]];
                    const Vector3& v1 = vertices[t[1]];
                    const Vector3& v2 = vertices[t[2]];
                    const Vector3 cross = Vector3::crossProduct(v1 - v0, v2 - v0);
                    const double area = 0.5 * cross.length();
                    if (area <= 1e-14)
                        continue;
                    const Vector3 n = cross / (2.0 * area);
                    const Vector3 centroid = (v0 + v1 + v2) / 3.0;
                    totalSampleArea += area;
                    radialDotSum += area * Vector3::dotProduct(n, (centroid - bboxCenter));

                    size_t hitsPos = 0;
                    size_t hitsNeg = 0;
                    const Vector3 origPos = centroid + n * rayEps;
                    const Vector3 origNeg = centroid - n * rayEps;
                    for (const size_t otherFi : comp) {
                        if (otherFi == fi)
                            continue;
                        const auto& ot = triangles[otherFi];
                        if (ot.size() != 3 || ot[0] >= vertices.size() || ot[1] >= vertices.size() || ot[2] >= vertices.size())
                            continue;
                        if (rayIntersectsTriangle(origPos, n, vertices[ot[0]], vertices[ot[1]], vertices[ot[2]], rayEps))
                            ++hitsPos;
                        if (rayIntersectsTriangle(origNeg, -n, vertices[ot[0]], vertices[ot[1]], vertices[ot[2]], rayEps))
                            ++hitsNeg;
                    }
                    if ((hitsPos % 2 == 1) && (hitsNeg % 2 == 0))
                        inwardVotes += area;
                    else if ((hitsPos % 2 == 0) && (hitsNeg % 2 == 1))
                        outwardVotes += area;
                    else if (hitsPos > hitsNeg)
                        inwardVotes += 0.5 * area;
                    else if (hitsNeg > hitsPos)
                        outwardVotes += 0.5 * area;
                }
                if (inwardVotes > outwardVotes)
                    flipWholeIsland = true;
                else if (inwardVotes == 0.0 && outwardVotes == 0.0 && totalSampleArea > 0.0 && radialDotSum < -1e-6 * totalSampleArea * diag)
                    flipWholeIsland = true;
            }

            if (flipWholeIsland) {
                for (const size_t fi : comp) {
                    if (triangles[fi].size() == 3) {
                        std::swap(triangles[fi][1], triangles[fi][2]);
                        flipped[fi] = static_cast<char>(1 - flipped[fi]);
                    }
                }
            }

            size_t compFacesFlipped = 0;
            for (const size_t fi : comp) {
                if (flipped[fi])
                    ++compFacesFlipped;
            }
            if (compFacesFlipped > 0) {
                ++stats.windingIslandsFlipped;
                stats.windingFacesFlipped += compFacesFlipped;
            }
        }
    }

    // 3. Small simple boundary-loop hole filling via ear-clipping.
    if (options.fillSmallHolesMaxEdges >= 3 && !triangles.empty()) {
        // Flat arrays and one sort, not a tree per question: the three questions
        // here ("is this directed edge used exactly once", "is the reverse edge
        // present", "which single step leaves this vertex") all come off the same
        // table, the shape buildUndirectedEdgeUses() above already uses.  The sort
        // is std::stable_sort keyed on the pair alone - never tbb::parallel_sort,
        // whose tie order is not specified and would reorder the per-key face list -
        // so the entries a key collects keep ascending face order.
        struct DirectedUse {
            size_t from = 0;
            size_t to = 0;
            size_t face = 0;
        };
        std::vector<DirectedUse> directedUses;
        directedUses.reserve(triangles.size() * 3);
        for (size_t fi = 0; fi < triangles.size(); ++fi) {
            const auto& t = triangles[fi];
            if (t.size() != 3)
                continue;
            for (size_t k = 0; k < 3; ++k) {
                const size_t a = t[k];
                const size_t b = t[(k + 1) % 3];
                if (a != b)
                    directedUses.push_back({ a, b, fi });
            }
        }
        std::stable_sort(directedUses.begin(), directedUses.end(),
            [](const DirectedUse& lhs, const DirectedUse& rhs) {
                if (lhs.from != rhs.from)
                    return lhs.from < rhs.from;
                return lhs.to < rhs.to;
            });
        const auto rangeOfDirectedEdge = [&](size_t from, size_t to) {
            const auto first = std::lower_bound(directedUses.begin(), directedUses.end(),
                std::pair<size_t, size_t> { from, to },
                [](const DirectedUse& entry, const std::pair<size_t, size_t>& key) {
                    return entry.from != key.first ? entry.from < key.first : entry.to < key.second;
                });
            auto last = first;
            while (last != directedUses.end() && last->from == from && last->to == to)
                ++last;
            return std::make_pair(first, last);
        };

        // Hole-boundary edges run in reverse (b -> a) so added triangles match the
        // surrounding winding: a directed edge (a -> b) used exactly once, whose
        // reverse is absent, becomes the step b -> a.  Walking directedUses in its
        // sorted order keeps the per-out-vertex step list in ascending (a, b) order,
        // which is the order std::map gave outEdges.
        struct BoundaryStep {
            size_t out = 0;
            size_t in = 0;
            size_t face = 0;
        };
        std::vector<BoundaryStep> boundarySteps;
        std::vector<size_t> boundarySources; // the in-vertex of every step
        for (size_t index = 0; index < directedUses.size();) {
            size_t end = index + 1;
            while (end < directedUses.size() && directedUses[end].from == directedUses[index].from
                && directedUses[end].to == directedUses[index].to)
                ++end;
            if (end - index == 1) {
                const size_t a = directedUses[index].from;
                const size_t b = directedUses[index].to;
                const auto reverse = rangeOfDirectedEdge(b, a);
                if (reverse.first == reverse.second) {
                    boundarySteps.push_back({ b, a, directedUses[index].face });
                    boundarySources.push_back(a);
                }
            }
            index = end;
        }
        std::stable_sort(boundarySteps.begin(), boundarySteps.end(),
            [](const BoundaryStep& lhs, const BoundaryStep& rhs) {
                if (lhs.out != rhs.out)
                    return lhs.out < rhs.out;
                return lhs.in < rhs.in;
            });
        std::sort(boundarySources.begin(), boundarySources.end());

        // nextEdge[v] exists when exactly one step leaves v and exactly one step
        // arrives at it, and holds that step.  Both counts come off the flat arrays.
        std::vector<BoundaryStep> nextEdge;
        nextEdge.reserve(boundarySteps.size());
        const auto inDegreeOf = [&](size_t vertex) {
            const auto first = std::lower_bound(boundarySources.begin(), boundarySources.end(), vertex);
            const auto last = std::upper_bound(first, boundarySources.end(), vertex);
            return static_cast<size_t>(last - first);
        };
        for (size_t index = 0; index < boundarySteps.size();) {
            size_t end = index + 1;
            while (end < boundarySteps.size() && boundarySteps[end].out == boundarySteps[index].out)
                ++end;
            if (end - index == 1 && 1 == inDegreeOf(boundarySteps[index].out))
                nextEdge.push_back(boundarySteps[index]);
            index = end;
        }
        const auto findNextEdge = [&](size_t vertex) -> const BoundaryStep* {
            const auto it = std::lower_bound(nextEdge.begin(), nextEdge.end(), vertex,
                [](const BoundaryStep& entry, size_t value) {
                    return entry.out < value;
                });
            if (it == nextEdge.end() || it->out != vertex)
                return nullptr;
            return &*it;
        };

        std::unordered_set<size_t> visitedVerts;
        visitedVerts.reserve(nextEdge.size());
        for (const BoundaryStep& startStep : nextEdge) {
            const size_t startV = startStep.out;
            if (visitedVerts.contains(startV))
                continue;
            std::vector<size_t> loop;
            size_t adjFace = std::numeric_limits<size_t>::max();
            size_t cur = startV;
            bool closedSimple = false;
            while (true) {
                if (visitedVerts.contains(cur)) {
                    if (cur == startV)
                        closedSimple = true;
                    break;
                }
                const BoundaryStep* next = findNextEdge(cur);
                if (nullptr == next)
                    break;
                visitedVerts.insert(cur);
                loop.push_back(cur);
                if (adjFace == std::numeric_limits<size_t>::max())
                    adjFace = next->face;
                cur = next->in;
                if (loop.size() > options.fillSmallHolesMaxEdges + 1)
                    break;
            }
            if (!closedSimple || loop.size() < 3 || loop.size() > options.fillSmallHolesMaxEdges)
                continue;
            std::vector<std::vector<size_t>> added;
            earClipLoop(vertices, loop, &added);
            if (added.empty())
                continue;
            const size_t srcFace = (adjFace < sourceFaces.size()) ? sourceFaces[adjFace] : std::numeric_limits<size_t>::max();
            for (auto& tri : added) {
                triangles.push_back(std::move(tri));
                sourceFaces.push_back(srcFace);
            }
            ++stats.smallHolesFilled;
            stats.smallHoleFacesAdded += added.size();
        }
    }

    // The caps above are ear-clipped onto boundary loops, and a
    // cap over a loop that touches itself lands triangles on an edge that already has
    // two faces.  On a sliced input that is exactly the pinched boundary the loop
    // walk refuses to follow, so the cap can hand back the very defect the
    // non-manifold pass just cleared.  Re-running the repair here keeps the flag's
    // promise ("no edge carries more than two faces after this run") true for the
    // whole cleanup rather than only for the input it started from; the removed
    // faces are counted, so the report still adds up.
    if (options.repairNonManifoldEdges && stats.smallHoleFacesAdded > 0) {
        const size_t before = triangles.size();
        meshcleanup::repairNonManifoldEdges(vertices, triangles, sourceFaces, stats);
        if (triangles.size() < before)
            stats.smallHoleFacesAdded -= std::min(stats.smallHoleFacesAdded, before - triangles.size());
    }

    if (nullptr != survivingSourceFaceIndices)
        *survivingSourceFaceIndices = std::move(sourceFaces);
    return stats;
}

}
