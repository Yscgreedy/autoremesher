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
#include <AutoRemesher/TopologyStats>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <numeric>
#include <oneapi/tbb/parallel_sort.h>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace AutoRemesher {

namespace {

    constexpr uint32_t kNoSlot32 = std::numeric_limits<uint32_t>::max();

    inline uint32_t checkedIndex32(size_t value, const char* what)
    {
        if (value >= static_cast<size_t>(kNoSlot32))
            throw std::overflow_error(std::string("Topology index exceeds 32-bit range: ") + what);
        return static_cast<uint32_t>(value);
    }

    // A union-find, used three times in this file (shells, vertex fans, and the
    // component table collectHandles rebuilds), so it is worth naming once.
    struct DisjointSets {
        std::vector<uint32_t> parent;
        std::vector<uint32_t> rank;

        explicit DisjointSets(size_t count)
            : parent(checkedIndex32(count, "DisjointSets") + 0)
            , rank(count, 0)
        {
            std::iota(parent.begin(), parent.end(), uint32_t { 0 });
        }

        uint32_t find(uint32_t index)
        {
            while (parent[index] != index) {
                parent[index] = parent[parent[index]];
                index = parent[index];
            }
            return index;
        }

        void unite(uint32_t first, uint32_t second)
        {
            uint32_t a = find(first);
            uint32_t b = find(second);
            if (a == b)
                return;
            if (rank[a] < rank[b])
                std::swap(a, b);
            parent[b] = a;
            if (rank[a] == rank[b])
                ++rank[a];
        }
    };

    // An edge is keyed by its packed ordered 32-bit endpoints, so both half edges
    // of a manifold edge land on the same 64-bit key.
    using TopologyEdgeKey = uint64_t;

    inline TopologyEdgeKey packEdgeKey(uint32_t from, uint32_t to)
    {
        const uint32_t low = from < to ? from : to;
        const uint32_t high = from < to ? to : from;
        return (static_cast<uint64_t>(low) << 32) | static_cast<uint64_t>(high);
    }

    // One half edge waiting to be grouped: the packed key it belongs to and the
    // corner that emitted it.  Sorted instead of hashed -- see the comment on
    // halfEdges in analyzeTopology.
    struct HalfEdgeEntry {
        TopologyEdgeKey key = 0;
        uint32_t corner = 0;
    };

    struct TopologyEdgeKeyHash {
        size_t operator()(TopologyEdgeKey key) const
        {
            key ^= key >> 30;
            key *= 0xbf58476d1ce4e5b9ULL;
            key ^= key >> 27;
            key *= 0x94d049bb133111ebULL;
            key ^= key >> 31;
            return static_cast<size_t>(key);
        }
    };

} // namespace

TopologyStats analyzeTopology(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces)
{
    TopologyStats stats;
    stats.vertices = vertices.size();
    stats.faces = faces.size();
    if (faces.empty())
        return stats;

    checkedIndex32(vertices.size(), "vertices");
    checkedIndex32(faces.size(), "faces");

    // The two faces that own an edge are kept, not just their count: the
    // orientation test, the vertex fan count and the genus report all need to
    // know which faces an edge joins, and a second pass would rebuild the same
    // table to find out.
    struct EdgeUse {
        uint32_t firstFace = 0;
        uint32_t secondFace = 0;
        uint32_t count = 0;
        // Whether the first face walks the edge low -> high.  The second face
        // walking it the same way is what an inconsistent orientation looks
        // like before the orientability walk decides whether it is the file or
        // the surface that is at fault.
        bool firstForward = false;
    };
    // The edge table is a sorted array, not a hash map.  A 1.31M triangle mesh
    // produces ~3.9M half edges, and a node-per-edge unordered_map reserves and
    // touches ~4M nodes: on the ico8 fixture that table alone accounts for most
    // of the 217 MB this function peaks at, more than the remesh itself holds at
    // that point.  Collecting (key, corner) into one vector costs 16 B an entry,
    // sorting it in place and walking the runs gives the same EdgeUse table with
    // no per-edge allocation.
    std::vector<HalfEdgeEntry> halfEdges;
    halfEdges.reserve(faces.size() * 3);
    std::vector<EdgeUse> edges;
    edges.reserve(faces.size() * 3);

    // Per corner of a face with at least three corners: its vertex, its face and
    // the edge starting at that corner.  The fan count walks these, and they
    // stand in for a face -> edge adjacency everywhere below.
    std::vector<uint32_t> cornerStart(faces.size() + 1, 0);
    {
        size_t totalCorners = 0;
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const size_t corners = faces[faceIndex].size() >= 3 ? faces[faceIndex].size() : 0;
            totalCorners += corners;
            cornerStart[faceIndex + 1] = checkedIndex32(totalCorners, "corners");
        }
    }
    const size_t cornerCount = cornerStart.back();
    std::vector<uint32_t> cornerEdge(cornerCount, kNoSlot32);
    std::vector<uint32_t> cornerVertex(cornerCount, kNoSlot32);
    std::vector<uint32_t> cornerFace(cornerCount, kNoSlot32);

    DisjointSets shells(faces.size());

    // One entry per boundary half edge, kept until the shell table exists: a
    // loop has to be charged to a shell, and a pinch vertex belongs to several.
    struct BoundaryEdge {
        uint32_t first = 0;
        uint32_t second = 0;
        uint32_t face = 0;
    };
    std::vector<BoundaryEdge> boundaryEdges;

    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        if (face.size() < 3) {
            ++stats.degenerateFaces;
            continue;
        }
        if (4 == face.size())
            ++stats.quads;
        else
            ++stats.nonQuads;
        stats.triangles += face.size() - 2;

        bool degenerate = false;
        for (size_t i = 0; i < face.size() && !degenerate; ++i) {
            for (size_t j = i + 1; j < face.size(); ++j) {
                if (face[i] == face[j]) {
                    degenerate = true;
                    break;
                }
            }
        }
        if (!degenerate && face.size() >= 3) {
            double area = 0.0;
            for (size_t i = 2; i < face.size(); ++i) {
                if (face[i - 1] >= vertices.size() || face[i] >= vertices.size()
                    || face[0] >= vertices.size()) {
                    degenerate = true;
                    break;
                }
                area += Vector3::area(vertices[face[0]], vertices[face[i - 1]], vertices[face[i]]);
            }
            if (!(area > 0.0))
                degenerate = true;
        }
        if (degenerate)
            ++stats.degenerateFaces;

        const uint32_t faceId = static_cast<uint32_t>(faceIndex);
        const uint32_t base = cornerStart[faceIndex];
        for (size_t i = 0; i < face.size(); ++i) {
            const size_t from = face[i];
            const size_t to = face[(i + 1) % face.size()];
            if (from == to || from >= vertices.size() || to >= vertices.size())
                continue;
            const uint32_t from32 = static_cast<uint32_t>(from);
            const uint32_t to32 = static_cast<uint32_t>(to);
            const uint32_t corner = base + static_cast<uint32_t>(i);
            cornerVertex[corner] = from32;
            cornerFace[corner] = faceId;
            halfEdges.push_back(HalfEdgeEntry { packEdgeKey(from32, to32), corner });
        }
    }

    // Sort by key, then walk the runs: one run is one edge.  The sort has to be
    // stable.  firstFace and firstForward are defined as "the half edge that
    // arrived first", the shell union below is seeded from that face, and the
    // half edges were pushed in ascending corner order, so an unstable sort
    // would reorder the run and change which face opens the edge.  That is not
    // cosmetic: on the sym fixture it turned a one-shell mesh into two.
    std::ranges::stable_sort(halfEdges, std::less {}, &HalfEdgeEntry::key);
    for (size_t slot = 0; slot < halfEdges.size();) {
        const TopologyEdgeKey key = halfEdges[slot].key;
        const uint32_t edgeId = checkedIndex32(edges.size(), "edges");
        EdgeUse use;
        use.count = 0;
        const uint32_t lowVertex = static_cast<uint32_t>(key >> 32);
        bool sameDirection = false;
        while (slot < halfEdges.size() && halfEdges[slot].key == key) {
            const uint32_t corner = halfEdges[slot].corner;
            cornerEdge[corner] = edgeId;
            if (1 == ++use.count) {
                use.firstFace = cornerFace[corner];
                use.firstForward = cornerVertex[corner] == lowVertex;
            } else {
                // A third face on the same edge is the non-manifold case the
                // edge count reports; the faces are still one shell there.
                if (2 == use.count) {
                    use.secondFace = cornerFace[corner];
                    sameDirection = use.firstForward == (cornerVertex[corner] == lowVertex);
                }
                shells.unite(cornerFace[corner], use.firstFace);
            }
            ++slot;
        }
        if (use.count == 2 && use.firstFace != use.secondFace && sameDirection)
            ++stats.inconsistentWindingEdges;
        edges.push_back(use);
    }
    // The fan pass below walks every edge with its two endpoints, so the sorted
    // array it just consumed is exactly that: reuse it instead of keeping a map.
    std::vector<HalfEdgeEntry> edgeKeyOfId;
    edgeKeyOfId.reserve(edges.size());
    for (size_t slot = 0; slot < halfEdges.size();) {
        const TopologyEdgeKey key = halfEdges[slot].key;
        edgeKeyOfId.push_back(HalfEdgeEntry { key, 0 });
        while (slot < halfEdges.size() && halfEdges[slot].key == key)
            ++slot;
    }

    for (const EdgeUse& use : edges) {
        if (1 == use.count) {
            ++stats.boundaryEdges;
            // The direction is recovered below from the faces that own the edge;
            // walking needs it, counting does not.
        } else if (use.count > 2) {
            ++stats.nonManifoldEdges;
        }
    }

    // Second pass for the boundary edges: a boundary edge is owned by exactly one
    // face, so its half edge there names the shell it belongs to.  The direction
    // is recorded but never relied on, because a flipped face reverses it.
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        if (face.size() < 3)
            continue;
        const uint32_t base = cornerStart[faceIndex];
        for (size_t i = 0; i < face.size(); ++i) {
            const uint32_t corner = base + static_cast<uint32_t>(i);
            const uint32_t edge = cornerEdge[corner];
            if (edge == kNoSlot32 || 1 != edges[edge].count)
                continue;
            BoundaryEdge boundaryEdge;
            boundaryEdge.first = cornerVertex[corner];
            boundaryEdge.second = static_cast<uint32_t>(face[(i + 1) % face.size()]);
            boundaryEdge.face = static_cast<uint32_t>(faceIndex);
            boundaryEdges.push_back(boundaryEdge);
        }
    }

    // Shell table.  A face belongs to exactly one shell; a vertex can belong to
    // more than one (two cones meeting at a point is the pinch the fan count
    // exists for), so shells are keyed by face and vertices are charged through
    // them.
    struct Shell {
        uint32_t firstFace = 0;
        uint32_t faces = 0;
    };
    std::unordered_map<uint32_t, uint32_t> shellIndexOfRoot;
    std::vector<Shell> shellList;
    std::vector<uint32_t> componentOfFace(faces.size(), kNoSlot32);
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        if (faces[faceIndex].size() < 3)
            continue;
        const uint32_t root = shells.find(static_cast<uint32_t>(faceIndex));
        auto found = shellIndexOfRoot.find(root);
        if (found == shellIndexOfRoot.end()) {
            Shell shell;
            shell.firstFace = static_cast<uint32_t>(faceIndex);
            shell.faces = 1;
            shellList.push_back(shell);
            const uint32_t shellSlot = static_cast<uint32_t>(shellList.size() - 1);
            componentOfFace[faceIndex] = shellSlot;
            shellIndexOfRoot.insert(std::make_pair(root, shellSlot));
        } else {
            ++shellList[found->second].faces;
            componentOfFace[faceIndex] = found->second;
        }
    }
    stats.components = shellList.size();
    std::unordered_map<uint32_t, uint32_t>().swap(shellIndexOfRoot);

    // Largest shell first: the one a reader cares about is the one holding the
    // model, and the tie break on the first face keeps the numbering stable
    // across runs of the same file.
    std::vector<uint32_t> shellOrder(shellList.size());
    std::iota(shellOrder.begin(), shellOrder.end(), uint32_t { 0 });
    std::sort(shellOrder.begin(), shellOrder.end(),
        [&shellList](uint32_t first, uint32_t second) {
            if (shellList[first].faces != shellList[second].faces)
                return shellList[first].faces > shellList[second].faces;
            return shellList[first].firstFace < shellList[second].firstFace;
        });
    std::vector<Shell> orderedShells;
    orderedShells.reserve(shellList.size());
    std::vector<uint32_t> rankOfShell(shellList.size(), kNoSlot32);
    for (uint32_t rank = 0; rank < shellOrder.size(); ++rank) {
        rankOfShell[shellOrder[rank]] = rank;
        orderedShells.push_back(shellList[shellOrder[rank]]);
    }
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        if (componentOfFace[faceIndex] != kNoSlot32)
            componentOfFace[faceIndex] = rankOfShell[componentOfFace[faceIndex]];
    }

    std::vector<size_t> componentEdges(orderedShells.size(), 0);
    std::vector<size_t> componentNonManifold(orderedShells.size(), 0);
    for (const EdgeUse& use : edges) {
        const uint32_t component = componentOfFace[use.firstFace];
        if (component == kNoSlot32)
            continue;
        ++componentEdges[component];
        if (use.count > 2)
            ++componentNonManifold[component];
    }

    // The corner of a vertex inside a face, or kNoSlot32 when that corner was
    // skipped (a repeated index or an out of range one).  Scanning at most a
    // handful of corners is cheaper than a (vertex, face) -> corner map.
    const auto cornerOf = [&](uint32_t faceIndex, uint32_t vertex) -> uint32_t {
        const std::vector<size_t>& face = faces[faceIndex];
        const uint32_t base = cornerStart[faceIndex];
        for (size_t i = 0; i < face.size(); ++i) {
            if (cornerVertex[base + i] == vertex)
                return base + static_cast<uint32_t>(i);
        }
        return kNoSlot32;
    };

    // Fan count: where two sheets touch a vertex without sharing an edge, the
    // vertex is one vertex on each side.  Corners of the same vertex are joined
    // whenever their faces share an edge ending at that vertex, so the number of
    // groups per vertex is the number of sides the vertex has.  Without this, a
    // pinch would subtract one from chi per touch and report a tunnel that is
    // not there.
    DisjointSets fans(cornerCount);
    for (size_t edgeId = 0; edgeId < edges.size(); ++edgeId) {
        const EdgeUse& use = edges[edgeId];
        if (use.count < 2 || use.secondFace == use.firstFace)
            continue;
        const uint32_t ep0 = static_cast<uint32_t>(edgeKeyOfId[edgeId].key >> 32);
        const uint32_t ep1 = static_cast<uint32_t>(edgeKeyOfId[edgeId].key & 0xffffffffu);
        for (const uint32_t endpoint : { ep0, ep1 }) {
            const uint32_t first = cornerOf(use.firstFace, endpoint);
            const uint32_t second = cornerOf(use.secondFace, endpoint);
            if (first != kNoSlot32 && second != kNoSlot32)
                fans.unite(first, second);
        }
    }
    std::vector<HalfEdgeEntry>().swap(halfEdges);
    std::vector<HalfEdgeEntry>().swap(edgeKeyOfId);

    std::vector<uint32_t> vertexCornerStart(vertices.size() + 1, 0);
    for (size_t corner = 0; corner < cornerCount; ++corner) {
        if (cornerVertex[corner] != kNoSlot32)
            ++vertexCornerStart[cornerVertex[corner] + 1];
    }
    for (size_t vertex = 0; vertex < vertices.size(); ++vertex)
        vertexCornerStart[vertex + 1] += vertexCornerStart[vertex];
    std::vector<uint32_t> vertexCorners(cornerCount, 0);
    {
        std::vector<uint32_t> cursor(vertexCornerStart.begin(), vertexCornerStart.end() - 1);
        for (size_t corner = 0; corner < cornerCount; ++corner) {
            const uint32_t vertex = cornerVertex[corner];
            if (vertex == kNoSlot32)
                continue;
            vertexCorners[cursor[vertex]++] = static_cast<uint32_t>(corner);
        }
    }

    std::vector<size_t> componentVertices(orderedShells.size(), 0);
    std::vector<std::pair<uint32_t, uint32_t>> fansOfVertex;
    for (size_t vertex = 0; vertex < vertices.size(); ++vertex) {
        fansOfVertex.clear();
        for (uint32_t slot = vertexCornerStart[vertex]; slot < vertexCornerStart[vertex + 1]; ++slot) {
            const uint32_t root = fans.find(vertexCorners[slot]);
            bool known = false;
            for (const auto& [fanRoot, fanCorner] : fansOfVertex) {
                (void)fanCorner;
                if (fanRoot == root) {
                    known = true;
                    break;
                }
            }
            if (!known)
                fansOfVertex.push_back(std::make_pair(root, vertexCorners[slot]));
        }
        // Every fan of this vertex is one vertex of its shell, so one shell can
        // receive more than one count for the same index.
        for (const auto& [fanRoot, fanCorner] : fansOfVertex) {
            (void)fanRoot;
            const uint32_t component = componentOfFace[cornerFace[fanCorner]];
            if (component != kNoSlot32)
                ++componentVertices[component];
        }
    }
    std::vector<uint32_t>().swap(vertexCornerStart);
    std::vector<uint32_t>().swap(vertexCorners);
    std::vector<uint32_t>().swap(cornerVertex);
    std::vector<uint32_t>().swap(cornerFace);

    // Orientability: a surface is orientable when its faces can be flipped so
    // that every interior edge is walked in opposite directions by its two
    // faces.  BFS hands out the flips and a conflict is the Moebius signature;
    // testing the raw winding instead would call every mesh with a few flipped
    // faces non-orientable, which is a defect of the file, not of the surface.
    std::vector<char> orientable(orderedShells.size(), 1);
    {
        std::vector<char> visited(faces.size(), 0);
        std::vector<char> flipped(faces.size(), 0);
        std::vector<uint32_t> pending;
        for (size_t seed = 0; seed < faces.size(); ++seed) {
            if (visited[seed] || faces[seed].size() < 3)
                continue;
            visited[seed] = 1;
            pending.push_back(static_cast<uint32_t>(seed));
            while (!pending.empty()) {
                const uint32_t faceIndex = pending.back();
                pending.pop_back();
                const std::vector<size_t>& face = faces[faceIndex];
                const uint32_t base = cornerStart[faceIndex];
                for (size_t i = 0; i < face.size(); ++i) {
                    const uint32_t edge = cornerEdge[base + i];
                    if (edge == kNoSlot32)
                        continue;
                    const EdgeUse& use = edges[edge];
                    if (2 != use.count)
                        continue;
                    const uint32_t other = (use.firstFace == faceIndex) ? use.secondFace : use.firstFace;
                    if (other == faceIndex || faces[other].size() < 3)
                        continue;
                    const bool mineForward = face[i] < face[(i + 1) % face.size()];
                    bool otherForward = mineForward;
                    bool found = false;
                    const std::vector<size_t>& otherFace = faces[other];
                    const uint32_t otherBase = cornerStart[other];
                    for (size_t j = 0; j < otherFace.size(); ++j) {
                        if (cornerEdge[otherBase + j] != edge)
                            continue;
                        otherForward = otherFace[j] < otherFace[(j + 1) % otherFace.size()];
                        found = true;
                        break;
                    }
                    if (!found)
                        continue;
                    // Same direction means one of the two must be flipped.
                    const char needed = flipped[faceIndex] ^ (mineForward == otherForward ? 1 : 0);
                    if (!visited[other]) {
                        visited[other] = 1;
                        flipped[other] = needed;
                        pending.push_back(other);
                    } else if (flipped[other] != needed) {
                        const uint32_t mine = componentOfFace[faceIndex];
                        const uint32_t theirs = componentOfFace[other];
                        if (mine != kNoSlot32)
                            orientable[mine] = 0;
                        if (theirs != kNoSlot32)
                            orientable[theirs] = 0;
                    }
                }
            }
        }
    }

    stats.nonOrientableComponents = static_cast<size_t>(std::ranges::count(orientable, char { 0 }));

    // Boundary loops, charged to their shell.  The boundary pass above only
    // collected the half edges: a pinch vertex belongs to several shells, so a
    // loop has to be found on the boundary vertices of one shell at a time.  The
    // graph is undirected and keeps parallel edges, so a shell whose boundary
    // vertices all have degree two is a set of closed loops whatever the face
    // winding or the face order is; any other degree means that boundary cannot
    // be walked and the loop count of that shell is not one the genus can lean
    // on.
    std::vector<size_t> componentBoundaryLoops(orderedShells.size(), 0);
    std::vector<char> boundaryTrusted(orderedShells.size(), 1);
    {
        std::vector<std::vector<uint32_t>> boundaryOfComponent(orderedShells.size());
        for (size_t index = 0; index < boundaryEdges.size(); ++index) {
            const uint32_t component = componentOfFace[boundaryEdges[index].face];
            if (component == kNoSlot32)
                continue;
            boundaryOfComponent[component].push_back(static_cast<uint32_t>(index));
        }
        std::vector<uint32_t> boundaryVertices;
        std::vector<std::vector<uint32_t>> adjacency;
        std::vector<char> seen;
        std::vector<uint32_t> pending;
        for (size_t component = 0; component < orderedShells.size(); ++component) {
            const std::vector<uint32_t>& boundary = boundaryOfComponent[component];
            if (boundary.empty())
                continue;
            boundaryVertices.clear();
            for (const uint32_t index : boundary) {
                boundaryVertices.push_back(boundaryEdges[index].first);
                boundaryVertices.push_back(boundaryEdges[index].second);
            }
            std::sort(boundaryVertices.begin(), boundaryVertices.end());
            boundaryVertices.erase(std::unique(boundaryVertices.begin(), boundaryVertices.end()),
                boundaryVertices.end());
            const auto slotOfVertex = [&](uint32_t vertex) -> uint32_t {
                return static_cast<uint32_t>(
                    std::lower_bound(boundaryVertices.begin(), boundaryVertices.end(), vertex)
                    - boundaryVertices.begin());
            };
            adjacency.assign(boundaryVertices.size(), std::vector<uint32_t>());
            for (const uint32_t index : boundary) {
                const uint32_t first = slotOfVertex(boundaryEdges[index].first);
                const uint32_t second = slotOfVertex(boundaryEdges[index].second);
                adjacency[first].push_back(second);
                adjacency[second].push_back(first);
            }
            seen.assign(boundaryVertices.size(), 0);
            for (uint32_t seed = 0; seed < boundaryVertices.size(); ++seed) {
                if (seen[seed])
                    continue;
                seen[seed] = 1;
                pending.clear();
                pending.push_back(seed);
                bool allDegreeTwo = true;
                size_t halfEdges = 0;
                while (!pending.empty()) {
                    const uint32_t vertex = pending.back();
                    pending.pop_back();
                    halfEdges += adjacency[vertex].size();
                    if (2 != adjacency[vertex].size())
                        allDegreeTwo = false;
                    for (const uint32_t next : adjacency[vertex]) {
                        if (seen[next])
                            continue;
                        seen[next] = 1;
                        pending.push_back(next);
                    }
                }
                // Three edges is the shortest closed loop; a shorter one is a
                // single edge walked twice, not a hole.
                const size_t edgeCount = halfEdges / 2;
                if (allDegreeTwo && edgeCount >= 3)
                    ++componentBoundaryLoops[component];
                else
                    boundaryTrusted[component] = 0;
            }
        }
    }
    stats.boundaryLoops = 0;
    for (const size_t loops : componentBoundaryLoops)
        stats.boundaryLoops += loops;

    stats.genusPerComponent.reserve(orderedShells.size());
    stats.genusTotal = 0.0;
    bool everyShellDefined = !orderedShells.empty();
    for (size_t index = 0; index < orderedShells.size(); ++index) {
        TopologyStats::GenusComponent component;
        component.component = index;
        component.firstFace = orderedShells[index].firstFace;
        component.vertices = componentVertices[index];
        component.edges = componentEdges[index];
        component.faces = orderedShells[index].faces;
        component.chi = (long long)component.vertices - (long long)component.edges
            + (long long)component.faces;
        component.boundaryLoops = componentBoundaryLoops[index];
        // chi = 2 - 2g - b rewritten for g; a closed shell (b = 0) makes this the
        // familiar (2 - chi) / 2.
        component.genus = 0.5 * (2.0 - (double)component.chi - (double)component.boundaryLoops);
        component.wellDefined = std::fabs(component.genus - std::round(component.genus)) < 1e-9
            && 0 == componentNonManifold[index]
            && 0 != orientable[index]
            && 0 != boundaryTrusted[index];
        everyShellDefined = everyShellDefined && component.wellDefined;
        stats.genusTotal += component.genus;
        stats.genusPerComponent.push_back(component);
    }
    stats.genusWellDefined = everyShellDefined;

    // Filled last so that both derived counters see the final boundary and
    // non-manifold counts no matter how the passes above are reordered later.
    stats.edgesWithMoreThanTwoFaces = stats.nonManifoldEdges;
    stats.nonManifoldEdgesBlender = stats.boundaryEdges + stats.edgesWithMoreThanTwoFaces;
    return stats;
}

namespace {

    using QualityEdgeKey = std::pair<size_t, size_t>;

    struct QualityEdgeKeyHash {
        size_t operator()(const QualityEdgeKey& key) const
        {
            const size_t first = std::hash<size_t>()(key.first);
            const size_t second = std::hash<size_t>()(key.second);
            return first ^ (second + 0x9e3779b9ULL + (first << 6) + (first >> 2));
        }
    };

    // Order statistic, not an interpolation: (size_t)(p * n) clipped to the last
    // element.  A consumer comparing these against another tool's percentiles can
    // point at a value that exists in the mesh; an interpolated one exists only
    // inside the report and is a fresh argument every time the two tools differ.
    double qualityQuantile(const std::vector<double>& sortedValues, double fraction)
    {
        if (sortedValues.empty())
            return 0.0;
        size_t index = (size_t)(fraction * (double)sortedValues.size());
        if (index >= sortedValues.size())
            index = sortedValues.size() - 1;
        return sortedValues[index];
    }

    QualityRange qualityRange(std::vector<double>& values)
    {
        QualityRange range;
        if (values.empty())
            return range;
        std::sort(values.begin(), values.end());
        range.min = values.front();
        range.p50 = qualityQuantile(values, 0.5);
        range.p95 = qualityQuantile(values, 0.95);
        range.max = values.back();
        return range;
    }

}

QualityStats collectQuality(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces, double bboxDiagonal)
{
    QualityStats quality;

    // "Zero length" means zero: the number is compared against another tool's count
    // of collapsed edges, and a threshold that moves with the model size makes the
    // two disagree on every mesh that is not authored at 1 m.  The weld pass that
    // removes them works with a relative epsilon of its own; this is the report, so
    // it says what a collapsed edge is in any unit.
    const double diagonal = (bboxDiagonal > 0.0) ? bboxDiagonal : 0.0;
    const double zeroLengthThreshold = 1e-12;
    const double zeroAreaThreshold = std::max(1e-18, 1e-14 * diagonal * diagonal);

    // One table serves both the topology and the geometry: an edge's multiplicity
    // says whether it is a boundary edge, and its two endpoints say how long it is
    // and which vertices it gives valence to.  Building it once keeps the function
    // at one face pass plus one table pass, which is what makes 20k faces fit in a
    // frame's worth of time without reaching for TBB.
    std::unordered_map<QualityEdgeKey, size_t, QualityEdgeKeyHash> edgeFaceCount;
    edgeFaceCount.reserve(faces.size() * 3);
    std::vector<double> quadAspects;
    quadAspects.reserve(faces.size() / 2);

    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        if (face.size() < 3) {
            // Fewer than three corners bounds no area, and analyzeTopology already
            // calls that degenerate; both reports then agree on the same file.
            ++quality.degenerateFaces;
            continue;
        }

        bool indicesValid = true;
        for (size_t i = 0; i < face.size(); ++i) {
            if (face[i] >= vertices.size()) {
                indicesValid = false;
                break;
            }
        }

        bool degenerate = false;
        for (size_t i = 0; i < face.size() && !degenerate; ++i) {
            for (size_t j = i + 1; j < face.size(); ++j) {
                if (face[i] == face[j]) {
                    degenerate = true;
                    break;
                }
            }
        }

        double area = 0.0;
        if (indicesValid) {
            // The same fan decomposition analyzeTopology uses, so the two
            // functions cannot disagree on whether a given quad has area.
            for (size_t i = 2; i < face.size(); ++i)
                area += Vector3::area(vertices[face[0]], vertices[face[i - 1]], vertices[face[i]]);
        }
        // A negated comparison, so a NaN area from non-finite input counts as
        // degenerate instead of slipping through as "not small enough".
        if (!(area > zeroAreaThreshold))
            degenerate = true;
        if (degenerate)
            ++quality.degenerateFaces;

        if (4 == face.size() && indicesValid) {
            double shortest = 0.0;
            double longest = 0.0;
            for (size_t i = 0; i < 4; ++i) {
                const double length = (vertices[face[(i + 1) % 4]] - vertices[face[i]]).length();
                if (0 == i || length < shortest)
                    shortest = length;
                if (0 == i || length > longest)
                    longest = length;
            }
            // A zero shortest side has no finite ratio: leaving it in would put an
            // infinity into a list that is then sorted and indexed, so one collapsed
            // quad would drag p95 to inf on an otherwise healthy mesh.  Such a quad
            // is still visible - as a zero length edge, and as a zero area face when
            // the collapse takes the whole area with it - and both aspect numbers
            // below describe the same set of quads so they cannot be read as two
            // different populations.
            if (shortest > 0.0 && std::isfinite(longest)) {
                quadAspects.push_back(longest / shortest);
                if (area > 0.0 && std::isfinite(area)) {
                    const double areaAspect = longest * longest / (4.0 * area);
                    if (areaAspect > quality.quadAspectAreaMax)
                        quality.quadAspectAreaMax = areaAspect;
                }
            }
        }

        for (size_t i = 0; i < face.size(); ++i) {
            const size_t from = face[i];
            const size_t to = face[(i + 1) % face.size()];
            // A repeated index makes a self loop with no direction and no length; it
            // is skipped here exactly as analyzeTopology skips it, so the edge counts
            // of the two functions stay comparable on the same file.
            if (from == to || from >= vertices.size() || to >= vertices.size())
                continue;
            const QualityEdgeKey key = (from < to) ? QualityEdgeKey(from, to) : QualityEdgeKey(to, from);
            auto [edgeIt, inserted] = edgeFaceCount.insert(std::make_pair(key, (size_t)1));
            if (!inserted)
                ++edgeIt->second;
        }
    }

    std::vector<size_t> valence(vertices.size(), 0);
    std::vector<bool> onBoundaryEdge(vertices.size(), false);
    std::vector<double> edgeLengths;
    edgeLengths.reserve(edgeFaceCount.size());

    for (const auto& [edgeKey, count] : edgeFaceCount) {
        const size_t from = edgeKey.first;
        const size_t to = edgeKey.second;
        // valence counts distinct edges, not incident corners: a quad touching the
        // same edge twice is a broken face, not a higher valence.
        ++valence[from];
        ++valence[to];
        if (1 == count) {
            onBoundaryEdge[from] = true;
            onBoundaryEdge[to] = true;
        }
        const double length = (vertices[to] - vertices[from]).length();
        // Filtered before it reaches the sorter: sorting a list containing NaN is
        // undefined behaviour, not merely a bad maximum.
        if (std::isfinite(length)) {
            edgeLengths.push_back(length);
            if (length <= zeroLengthThreshold)
                ++quality.zeroLengthEdges;
        }
    }

    for (size_t vertexIndex = 0; vertexIndex < valence.size(); ++vertexIndex) {
        const size_t vertexValence = valence[vertexIndex];
        if (vertexValence > quality.valenceMax)
            quality.valenceMax = vertexValence;
        // valence 0 means no face touches the vertex, so it is not on the surface
        // at all; counting it would invent a pole for a stray point.
        if (0 == vertexValence || onBoundaryEdge[vertexIndex])
            continue;
        ++quality.interiorVertices;
        if (3 == vertexValence)
            ++quality.valence3;
        else if (4 == vertexValence)
            ++quality.valence4;
        else if (5 == vertexValence)
            ++quality.valence5;
        else if (vertexValence > 5)
            ++quality.valenceGt5;
        if (4 != vertexValence)
            ++quality.poleCount;
    }

    if (quality.interiorVertices > 0)
        quality.polesPct = 100.0 * (double)quality.poleCount / (double)quality.interiorVertices;

    // A histogram says how many vertices are high valence; it does not say where
    // they are, and "valence_max 54 at a 30k budget" is only actionable when the
    // caller can look at that spot.  So the outliers carry their position, their
    // shortest and longest incident edge (the sliver test) and the worst normal
    // fold around the fan (the spike test) - the two shapes a valence 54 fan can
    // have.  Cost is bounded by the outlier count: the tables below are only
    // walked for vertices already known to be outliers.
    if (quality.valenceMax > quality.valenceOutlierThreshold) {
        const size_t noSlot = (size_t)-1;
        std::vector<size_t> slotOfVertex(vertices.size(), noSlot);
        std::vector<ValenceOutlier> candidates;
        for (size_t vertexIndex = 0; vertexIndex < valence.size(); ++vertexIndex) {
            if (valence[vertexIndex] <= quality.valenceOutlierThreshold)
                continue;
            ValenceOutlier entry;
            entry.vertex = vertexIndex;
            entry.valence = valence[vertexIndex];
            entry.position = vertices[vertexIndex];
            entry.minEdge = std::numeric_limits<double>::max();
            slotOfVertex[vertexIndex] = candidates.size();
            candidates.push_back(entry);
        }
        quality.valenceOutlierCount = candidates.size();
        if (!candidates.empty()) {
            for (const auto& [edgeKey, count] : edgeFaceCount) {
                (void)count;
                const double length = (vertices[edgeKey.second] - vertices[edgeKey.first]).length();
                if (!std::isfinite(length))
                    continue;
                for (const size_t endpoint : { edgeKey.first, edgeKey.second }) {
                    const size_t slot = slotOfVertex[endpoint];
                    if (slot == noSlot)
                        continue;
                    candidates[slot].minEdge = std::min(candidates[slot].minEdge, length);
                    candidates[slot].maxEdge = std::max(candidates[slot].maxEdge, length);
                }
            }
            // Faces around each outlier, collected in one pass over the faces.
            std::vector<std::vector<size_t>> facesOfCandidate(candidates.size());
            for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
                const std::vector<size_t>& face = faces[faceIndex];
                for (const size_t vertex : face) {
                    if (vertex >= slotOfVertex.size())
                        continue;
                    const size_t slot = slotOfVertex[vertex];
                    if (slot == noSlot)
                        continue;
                    if (candidates[slot].face == 0)
                        candidates[slot].face = faceIndex;
                    facesOfCandidate[slot].push_back(faceIndex);
                }
            }
            for (size_t slot = 0; slot < candidates.size(); ++slot) {
                ValenceOutlier& entry = candidates[slot];
                if (entry.minEdge == std::numeric_limits<double>::max())
                    entry.minEdge = 0.0;
                // The fan fold: the most opposed pair of face normals meeting at
                // the vertex.  A fan that is nearly flat stays near 1, a spike or
                // a fold goes negative.
                const auto& incident = facesOfCandidate[slot];
                double worst = 1.0;
                std::vector<Vector3> normals;
                normals.reserve(incident.size());
                for (const size_t faceIndex : incident) {
                    const std::vector<size_t>& face = faces[faceIndex];
                    if (face.size() < 3
                        || face[0] >= vertices.size()
                        || face[1] >= vertices.size()
                        || face[2] >= vertices.size())
                        continue;
                    normals.push_back(Vector3::normal(vertices[face[0]], vertices[face[1]], vertices[face[2]]));
                }
                for (size_t i = 0; i < normals.size(); ++i) {
                    for (size_t j = i + 1; j < normals.size(); ++j) {
                        const double cosine = Vector3::dotProduct(normals[i], normals[j]);
                        if (cosine < worst)
                            worst = cosine;
                    }
                }
                if (!normals.empty())
                    entry.minFaceCosine = worst;
            }
            // Worst first, vertex index as the tie break so the report is stable
            // across runs of the same mesh.
            std::sort(candidates.begin(), candidates.end(),
                [](const ValenceOutlier& first, const ValenceOutlier& second) {
                    if (first.valence != second.valence)
                        return first.valence > second.valence;
                    return first.vertex < second.vertex;
                });
            const size_t keep = std::min<size_t>(candidates.size(), 8);
            quality.valenceOutliers.assign(candidates.begin(), candidates.begin() + keep);
        }
    }

    quality.edgeLength = qualityRange(edgeLengths);
    quality.quadAspect = qualityRange(quadAspects);
    return quality;
}

namespace {

    std::vector<size_t> orderedGeneratorLoop(uint32_t start, uint32_t end, const std::vector<uint32_t>& parent,
        const std::vector<uint32_t>& depth, size_t loopEdges)
    {
        std::vector<size_t> loop(loopEdges);
        size_t left = 0;
        size_t right = loopEdges - 1;
        while (start != end && left < right) {
            if (depth[start] >= depth[end]) {
                loop[left++] = start;
                start = parent[start];
            } else {
                loop[right--] = end;
                end = parent[end];
            }
        }
        if (start != end || left != right)
            return {};
        loop[left] = start;
        return loop;
    }

    struct LocatedHandleGenerator {
        HandleGenerator bounds;
        uint32_t start;
        uint32_t end;
    };

}

static std::vector<HandleComponent> collectHandleBasis(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces, size_t maxGenerators, std::vector<HandleLoopComponent>* paths)
{
    std::vector<HandleComponent> handles;
    if (faces.empty() || vertices.empty())
        return handles;

    checkedIndex32(vertices.size(), "vertices");
    checkedIndex32(faces.size(), "faces");

    struct EdgeUse {
        uint32_t firstFace = 0;
        uint32_t secondFace = 0;
        uint32_t count = 0;
    };

    std::unordered_map<TopologyEdgeKey, uint32_t, TopologyEdgeKeyHash> edgeIndex;
    edgeIndex.reserve(faces.size() * 3);
    std::vector<EdgeUse> edges;
    edges.reserve(faces.size() * 3);

    std::vector<uint32_t> cornerStart(faces.size() + 1, 0);
    {
        size_t totalCorners = 0;
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const size_t corners = faces[faceIndex].size() >= 3 ? faces[faceIndex].size() : 0;
            totalCorners += corners;
            cornerStart[faceIndex + 1] = checkedIndex32(totalCorners, "corners");
        }
    }
    const size_t cornerCount = cornerStart.back();
    std::vector<uint32_t> cornerEdge(cornerCount, kNoSlot32);

    DisjointSets shells(faces.size());
    // Primal adjacency: vertex -> (neighbour, edge).  One entry per direction,
    // added when the edge is first seen so a shared edge is not added twice.
    std::vector<std::vector<std::pair<uint32_t, uint32_t>>> vertexEdges(vertices.size());

    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        if (face.size() < 3)
            continue;
        const uint32_t faceId = static_cast<uint32_t>(faceIndex);
        const uint32_t base = cornerStart[faceIndex];
        for (size_t i = 0; i < face.size(); ++i) {
            const size_t from = face[i];
            const size_t to = face[(i + 1) % face.size()];
            if (from == to || from >= vertices.size() || to >= vertices.size())
                continue;
            const uint32_t from32 = static_cast<uint32_t>(from);
            const uint32_t to32 = static_cast<uint32_t>(to);
            const TopologyEdgeKey key = packEdgeKey(from32, to32);
            const uint32_t nextEdgeId = checkedIndex32(edges.size(), "edges");
            auto [edgeIt, inserted] = edgeIndex.insert(std::make_pair(key, nextEdgeId));
            if (inserted) {
                EdgeUse use;
                use.firstFace = faceId;
                use.count = 1;
                edges.push_back(use);
                cornerEdge[base + i] = nextEdgeId;
                vertexEdges[from].push_back(std::make_pair(to32, nextEdgeId));
                vertexEdges[to].push_back(std::make_pair(from32, nextEdgeId));
            } else {
                EdgeUse& use = edges[edgeIt->second];
                ++use.count;
                if (2 == use.count) {
                    use.secondFace = faceId;
                    shells.unite(faceId, use.firstFace);
                }
                cornerEdge[base + i] = edgeIt->second;
            }
        }
    }

    // Tree 1: a spanning forest of the vertices.  A DFS or a BFS gives the same
    // count; what matters is that the tree edges are marked, because the
    // generators are exactly the edges in neither tree.
    std::vector<char> treeEdge(edges.size(), 0);
    std::vector<char> visitedVertex(vertices.size(), 0);
    std::vector<uint32_t> parent(vertices.size(), kNoSlot32);
    std::vector<uint32_t> depth(vertices.size(), 0);
    std::vector<uint32_t> pending;
    for (size_t seed = 0; seed < vertices.size(); ++seed) {
        if (visitedVertex[seed])
            continue;
        visitedVertex[seed] = 1;
        parent[seed] = static_cast<uint32_t>(seed);
        depth[seed] = 0;
        pending.push_back(static_cast<uint32_t>(seed));
        while (!pending.empty()) {
            const uint32_t vertex = pending.back();
            pending.pop_back();
            for (const auto& [nextVertex, edgeIdx] : vertexEdges[vertex]) {
                if (visitedVertex[nextVertex])
                    continue;
                visitedVertex[nextVertex] = 1;
                parent[nextVertex] = vertex;
                depth[nextVertex] = depth[vertex] + 1;
                treeEdge[edgeIdx] = 1;
                pending.push_back(nextVertex);
            }
        }
    }
    std::vector<std::vector<std::pair<uint32_t, uint32_t>>>().swap(vertexEdges);

    // Tree 2: a spanning forest of the dual graph, one node per face, one dual
    // edge per interior edge.  On a closed orientable shell
    //   E - (V - 1) - (F - 1) = 2 * genus
    // edges are in neither tree, which is the independent check on the Euler
    // count and the location of the handles at the same time.
    std::vector<char> dualTree(edges.size(), 0);
    std::vector<char> visitedFace(faces.size(), 0);
    for (size_t seed = 0; seed < faces.size(); ++seed) {
        if (visitedFace[seed] || faces[seed].size() < 3)
            continue;
        visitedFace[seed] = 1;
        pending.push_back(static_cast<uint32_t>(seed));
        while (!pending.empty()) {
            const uint32_t faceIndex = pending.back();
            pending.pop_back();
            const std::vector<size_t>& face = faces[faceIndex];
            const uint32_t base = cornerStart[faceIndex];
            for (size_t i = 0; i < face.size(); ++i) {
                const uint32_t edge = cornerEdge[base + i];
                // An edge of the primal tree is never a generator, so the dual
                // tree is grown from the complement alone: what is left outside
                // both trees is then exactly the 2 * genus handles.
                if (edge == kNoSlot32 || treeEdge[edge])
                    continue;
                const EdgeUse& use = edges[edge];
                if (2 != use.count)
                    continue;
                const uint32_t other = (use.firstFace == faceIndex) ? use.secondFace : use.firstFace;
                if (other == faceIndex || visitedFace[other] || faces[other].size() < 3)
                    continue;
                visitedFace[other] = 1;
                dualTree[edge] = 1;
                pending.push_back(other);
            }
        }
    }
    std::vector<uint32_t>().swap(cornerStart);
    std::vector<uint32_t>().swap(cornerEdge);

    struct Collector {
        size_t firstFace = 0;
        size_t generatorCount = 0;
        Vector3 min;
        Vector3 max;
        bool hasBox = false;
        std::vector<LocatedHandleGenerator> generators;
        bool truncated = false;
    };
    std::unordered_map<uint32_t, uint32_t> collectorOfRoot;
    std::vector<Collector> collectors;
    std::vector<uint32_t> rootOfCollector;
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        if (face.size() < 3)
            continue;
        const uint32_t root = shells.find(static_cast<uint32_t>(faceIndex));
        uint32_t slot = kNoSlot32;
        auto found = collectorOfRoot.find(root);
        if (found == collectorOfRoot.end()) {
            Collector collector;
            collector.firstFace = faceIndex;
            collectors.push_back(collector);
            slot = static_cast<uint32_t>(collectors.size() - 1);
            collectorOfRoot.insert(std::make_pair(root, slot));
            rootOfCollector.push_back(root);
        } else {
            slot = found->second;
        }
        // The shell box is free: every vertex the shell uses is already here.
        Collector& collector = collectors[slot];
        for (const size_t vertex : face) {
            if (vertex >= vertices.size())
                continue;
            if (!collector.hasBox) {
                collector.min = vertices[vertex];
                collector.max = vertices[vertex];
                collector.hasBox = true;
            } else {
                for (size_t axis = 0; axis < 3; ++axis) {
                    collector.min[axis] = std::min(collector.min[axis], vertices[vertex][axis]);
                    collector.max[axis] = std::max(collector.max[axis], vertices[vertex][axis]);
                }
            }
        }
    }

    // A short generator is the local one; a long one wraps several handles and
    // its box covers all of them.  Both are true statements about the basis,
    // which is why the box is labelled approximate at the far end.
    const size_t collectCap = std::max<size_t>(maxGenerators * 8, 512);
    for (const auto& [edgeKeyVal, edge] : edgeIndex) {
        if (treeEdge[edge] || dualTree[edge])
            continue;
        const EdgeUse& use = edges[edge];
        const uint32_t root = shells.find(use.firstFace);
        const auto found = collectorOfRoot.find(root);
        if (found == collectorOfRoot.end())
            continue;
        Collector& collector = collectors[found->second];
        ++collector.generatorCount;
        if (collector.generators.size() >= collectCap) {
            collector.truncated = true;
            continue;
        }

        const uint32_t start = static_cast<uint32_t>(edgeKeyVal >> 32);
        const uint32_t end = static_cast<uint32_t>(edgeKeyVal & 0xffffffffu);
        if (start >= vertices.size() || end >= vertices.size())
            continue;
        Vector3 low = vertices[start];
        Vector3 high = vertices[start];
        HandleGenerator generator;
        const auto touch = [&](size_t vertex) {
            for (size_t axis = 0; axis < 3; ++axis) {
                low[axis] = std::min(low[axis], vertices[vertex][axis]);
                high[axis] = std::max(high[axis], vertices[vertex][axis]);
            }
        };
        touch(end);
        size_t walked = 0;
        size_t a = start;
        size_t b = end;
        const size_t guard = depth[start] + depth[end] + 2;
        while (a != b && walked <= guard) {
            if (depth[a] >= depth[b]) {
                if (parent[a] == a)
                    break;
                a = parent[a];
                touch(a);
                ++walked;
            } else {
                if (parent[b] == b)
                    break;
                b = parent[b];
                touch(b);
                ++walked;
            }
        }
        generator.min = low;
        generator.max = high;
        generator.loopEdges = walked + 1;
        collector.generators.push_back({ generator, start, end });
    }

    if (paths)
        paths->reserve(collectors.size());
    else
        handles.reserve(collectors.size());

    for (size_t slot = 0; slot < collectors.size(); ++slot) {
        Collector& collector = collectors[slot];
        std::sort(collector.generators.begin(), collector.generators.end(),
            [](const LocatedHandleGenerator& first, const LocatedHandleGenerator& second) {
                if (first.bounds.loopEdges != second.bounds.loopEdges)
                    return first.bounds.loopEdges < second.bounds.loopEdges;
                return first.bounds.min < second.bounds.min;
            });
        if (collector.generators.size() > maxGenerators) {
            collector.generators.resize(maxGenerators);
            collector.truncated = true;
        }
        if (paths) {
            auto& loops = paths->emplace_back(HandleLoopComponent { collector.firstFace, {} }).loops;
            loops.reserve(collector.generators.size());
            for (const auto& generator : collector.generators)
                loops.push_back(orderedGeneratorLoop(generator.start, generator.end, parent, depth, generator.bounds.loopEdges));
            continue;
        }
        HandleComponent component;
        component.firstFace = collector.firstFace;
        component.generatorCount = collector.generatorCount;
        component.bboxMin = collector.hasBox ? collector.min : Vector3();
        component.bboxMax = collector.hasBox ? collector.max : Vector3();
        component.truncated = collector.truncated;
        component.generators.reserve(collector.generators.size());
        for (const auto& generator : collector.generators)
            component.generators.push_back(generator.bounds);
        handles.push_back(std::move(component));
    }
    return handles;
}

std::vector<HandleComponent> collectHandles(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces, size_t maxGenerators)
{
    return collectHandleBasis(vertices, faces, maxGenerators, nullptr);
}

std::vector<HandleLoopComponent> collectHandleLoops(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces, size_t maxGenerators)
{
    std::vector<HandleLoopComponent> paths;
    collectHandleBasis(vertices, faces, maxGenerators, &paths);
    return paths;
}

}
