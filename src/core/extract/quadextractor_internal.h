/*
 *  Copyright (c) 2026 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved. 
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

// State shared by the QuadExtractor translation units.
#ifndef AUTO_REMESHER_QUAD_EXTRACTOR_INTERNAL_H
#define AUTO_REMESHER_QUAD_EXTRACTOR_INTERNAL_H

#include <AutoRemesher/Vector3>
#include <algorithm>
#include <cmath>
#include <core/extract/polygonpredicates.h>
#include <core/geom/edgekey.h>
#include <core/geom/trianglequery.h>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <numbers>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace AutoRemesher::detail {

inline constexpr uint32_t kNoSlot32 = 0xffffffffu;

class PackedEdgeCounter {
public:
    using Key = uint64_t;

    static Key pack(size_t first, size_t second)
    {
        return geom_detail::packUndirectedEdgeKey(first, second);
    }

    static bool packable(size_t first, size_t second)
    {
        return geom_detail::edgeEndpointsPackable(first, second);
    }

    void add(size_t first, size_t second, long long amount = 1);
    long long count(size_t first, size_t second) const;

    void reserve(size_t edges);

private:
    std::unordered_map<Key, long long> counts;
    std::vector<Key> order;
    std::map<std::pair<size_t, size_t>, long long> unrepresentable;
};

struct VertexFaceCsr {
    std::vector<size_t> offsets;
    std::vector<uint32_t> faces;

    bool empty() const { return offsets.empty(); }

    std::span<const uint32_t> facesAround(size_t vertex) const
    {
        if (vertex + 1 >= offsets.size())
            return {};
        return std::span<const uint32_t>(faces.data() + offsets[vertex],
            offsets[vertex + 1] - offsets[vertex]);
    }
};

void buildVertexFaceCsr(size_t vertexBound, size_t faceCount,
    const std::vector<std::vector<size_t>>& polygons, VertexFaceCsr* out);

struct CleanupEdgeHash {
    size_t operator()(const std::pair<size_t, size_t>& edge) const
    {
        uint64_t hash = (uint64_t)edge.first * 0x9e3779b97f4a7c15ull
            ^ ((uint64_t)edge.second + 0x165667b19e3779f9ull);
        hash ^= hash >> 31;
        hash *= 0xbf58476d1ce4e5b9ull;
        hash ^= hash >> 27;
        return (size_t)hash;
    }
};

uint64_t mixVertexIndex(size_t vertex);
uint64_t canonicalFaceHash(std::span<const size_t> face);

struct CleanupAdjacency {
    struct Entry {
        uint64_t key;
        size_t face;
    };
    std::vector<Entry> edgeEntries;
    std::vector<uint32_t> interiorRuns;
    std::vector<std::vector<uint32_t>> vertexNeighbors;
    std::vector<std::vector<uint32_t>> vertexFaces;
    std::vector<uint8_t> isBorder, touched;
    void rebuild(size_t vCount, std::span<const std::vector<size_t>> polys, bool needFaces);
};

using geom_detail::closestPointOnTriangle;

struct RemeshedCreaseData {
    std::vector<uint8_t> vertexIsCrease;
    std::vector<std::vector<size_t>> vertexNeighbors;
    std::unordered_set<std::pair<size_t, size_t>, CleanupEdgeHash> edges;

    bool isCreaseEdge(size_t a, size_t b) const
    {
        const auto key = a < b ? std::make_pair(a, b) : std::make_pair(b, a);
        return edges.contains(key);
    }

    bool isCreaseVertex(size_t vertex) const
    {
        return vertex < vertexIsCrease.size() && 0 != vertexIsCrease[vertex];
    }

    size_t creaseDegree(size_t vertex) const
    {
        return vertex < vertexNeighbors.size() ? vertexNeighbors[vertex].size() : size_t(0);
    }
};

RemeshedCreaseData buildRemeshedCreaseData(std::span<const Vector3> vertices,
    std::span<const std::vector<size_t>> polygons,
    const CleanupAdjacency& adj,
    double sharpEdgeDegrees,
    double maxDegrees = 40.0);

constexpr size_t kThreadLocalScratchHighWater = 4096;

template <typename T>
struct ScratchTrimGuard {
    std::vector<T>& buffer;
    size_t maxCapacity = kThreadLocalScratchHighWater;
    ~ScratchTrimGuard()
    {
        if (buffer.capacity() > maxCapacity)
            std::vector<T>().swap(buffer);
    }
};

} // namespace AutoRemesher::detail

#endif
