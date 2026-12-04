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
//
// The class declaration lives in quadextractor.h; these are the file-local
// helpers its passes share.  They used to sit in an anonymous namespace inside
// the single 7k line quadextractor.cpp, which meant every pass family had to
// live in the same file.  They are inline now, so each unit includes this header
// and none of them owns a copy.
#ifndef AUTO_REMESHER_QUAD_EXTRACTOR_INTERNAL_H
#define AUTO_REMESHER_QUAD_EXTRACTOR_INTERNAL_H

#include <AutoRemesher/Vector3>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <numbers>
#include <oneapi/tbb/parallel_sort.h>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace AutoRemesher::detail {

inline constexpr uint32_t kNoSlot32 = 0xffffffffu;

// A triangle table whose rows are three consecutive indices, plus the deduplicated
// vertex -> incident face adjacency both of them are rebuilt from.  The adjacency
// used to be one std::vector per vertex, which is one heap block per vertex on
// every rebuild; a count-sort into a compressed sparse row costs two passes and
// leaves nothing to free.  Both builders visit the faces in ascending order, so
// every row comes out ascending and the traversal order is unchanged.
struct FlatTriangles {
    std::vector<uint32_t> indices; // stride 3
    std::vector<size_t> cornerStart; // faceCount + 1
    std::vector<uint32_t> cornerVertex;
    std::vector<uint32_t> cornerFace;

    size_t faceCount() const { return cornerStart.empty() ? 0 : cornerStart.size() - 1; }
};

inline bool buildFlatTriangles(const std::vector<std::vector<size_t>>& triangles, FlatTriangles* out)
{
    out->indices.clear();
    out->cornerStart.clear();
    out->cornerVertex.clear();
    out->cornerFace.clear();
    out->indices.reserve(3 * triangles.size());
    out->cornerStart.reserve(triangles.size() + 1);
    out->cornerStart.push_back(0);
    for (const auto& triangle : triangles) {
        out->cornerStart.push_back(out->cornerStart.back() + triangle.size());
    }
    out->indices.reserve(out->cornerStart.back());
    out->cornerVertex.reserve(out->cornerStart.back());
    out->cornerFace.reserve(out->cornerStart.back());
    for (size_t faceIndex = 0; faceIndex < triangles.size(); ++faceIndex) {
        const auto& face = triangles[faceIndex];
        for (const size_t vertex : face) {
            if (vertex > kNoSlot32)
                return false;
            out->indices.push_back(static_cast<uint32_t>(vertex));
            out->cornerVertex.push_back(static_cast<uint32_t>(vertex));
            out->cornerFace.push_back(static_cast<uint32_t>(faceIndex));
        }
    }
    return true;
}

// Directed-edge-free edge table for the hot cleanup loops.  Two vertex indices
// are packed into one 64 bit key (the same shape meshseparator.cpp already
// uses), counts are adjusted in place, and the whole thing is torn down between
// passes instead of being rebuilt with a pair key per edge.
//
// A separate insertion-ordered key list is kept beside the counts so iteration
// order is the order in which edges were first seen, which is the order the
// ordered map these loops used to hold produced.
class PackedEdgeCounter {
public:
    using Key = uint64_t;

    static constexpr size_t kUnpackable = std::numeric_limits<size_t>::max();

    static Key pack(size_t first, size_t second)
    {
        const size_t low = first < second ? first : second;
        const size_t high = first < second ? second : first;
        return (static_cast<uint64_t>(low) << 32) | static_cast<uint64_t>(high);
    }

    // Returns false when either end does not fit in 32 bits: the caller keeps the
    // pair-keyed fallback for that edge.
    static bool packable(size_t first, size_t second)
    {
        return first <= kMaxIndex32 && second <= kMaxIndex32;
    }

    void add(size_t first, size_t second, long long amount = 1)
    {
        if (first == second)
            return;
        if (!packable(first, second)) {
            const auto edge = first < second ? std::make_pair(first, second)
                                             : std::make_pair(second, first);
            unrepresentable[edge] += amount;
            return;
        }
        const Key key = pack(first, second);
        auto [it, inserted] = counts.try_emplace(key, 0);
        if (inserted)
            order.push_back(key);
        it->second += amount;
    }

    long long count(size_t first, size_t second) const
    {
        if (!packable(first, second)) {
            const auto edge = first < second ? std::make_pair(first, second)
                                             : std::make_pair(second, first);
            const auto found = unrepresentable.find(edge);
            return unrepresentable.end() == found ? 0 : found->second;
        }
        const auto found = counts.find(pack(first, second));
        return counts.end() == found ? 0 : found->second;
    }

    // Every edge in first-seen order.  The callback takes the two vertex indices
    // and the current count, so a caller never sees the packed representation.
    template <typename Callback>
    void forEach(Callback&& callback) const
    {
        for (const Key key : order) {
            const auto found = counts.find(key);
            if (counts.end() == found || 0 == found->second)
                continue;
            callback(static_cast<size_t>(key >> 32),
                static_cast<size_t>(key & 0xffffffffu), found->second);
        }
        for (const auto& [edge, value] : unrepresentable) {
            if (0 == value)
                continue;
            callback(edge.first, edge.second, value);
        }
    }

    void reserve(size_t edges)
    {
        counts.reserve(edges);
        order.reserve(edges);
    }

private:
    static constexpr size_t kMaxIndex32 = 0xffffffffu;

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

// `vertexBound` entries are materialised, one row per vertex below it, so the
// caller can index without a bounds check; vertices above the bound are dropped,
// exactly as the resized vector-of-vectors dropped them.
inline void buildVertexFaceCsr(size_t vertexBound, size_t faceCount,
    const std::vector<std::vector<size_t>>& polygons, VertexFaceCsr* out)
{
    out->offsets.assign(vertexBound + 1, 0);
    for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
        for (const size_t vertex : polygons[faceIndex]) {
            if (vertex >= vertexBound)
                continue;
            ++out->offsets[vertex + 1];
        }
    }
    for (size_t vertex = 0; vertex < vertexBound; ++vertex)
        out->offsets[vertex + 1] += out->offsets[vertex];
    out->faces.resize(out->offsets.back());
    std::vector<size_t> cursor(out->offsets.begin(), out->offsets.end() - 1);
    for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
        for (const size_t vertex : polygons[faceIndex]) {
            if (vertex >= vertexBound)
                continue;
            out->faces[cursor[vertex]++] = static_cast<uint32_t>(faceIndex);
        }
    }
}

// The cleanup passes rebuild their edge and face tables once per accepted
// operation, so those tables are the hot path.  A 64 bit mix of the two vertex
// indices identifies an edge exactly, and a rotation/reflection invariant hash
// is enough to spot a duplicate face: a collision can only make a pass reject a
// candidate it could have taken, never accept one it should not.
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

inline uint64_t mixVertexIndex(size_t vertex)
{
    uint64_t value = (uint64_t)vertex + 0x9e3779b97f4a7c15ull;
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ull;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebull;
    return value ^ (value >> 31);
}

inline uint64_t canonicalFaceHash(std::span<const size_t> face)
{
    const size_t count = face.size();
    if (0 == count)
        return 0;
    uint64_t best = ~(uint64_t)0;
    for (int direction = 0; direction < 2; ++direction) {
        for (size_t start = 0; start < count; ++start) {
            uint64_t hash = 0x100000001b3ull;
            for (size_t i = 0; i < count; ++i) {
                const size_t offset = 0 == direction ? (start + i) % count
                                                     : (start + count - i) % count;
                hash = (hash ^ mixVertexIndex(face[offset])) * 0x100000001b3ull;
                hash ^= hash >> 29;
            }
            if (hash < best)
                best = hash;
        }
    }
    return best;
}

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
    void rebuild(size_t vCount, std::span<const std::vector<size_t>> polys, bool needFaces)
    {
        constexpr size_t kMaxIndex32 = std::numeric_limits<uint32_t>::max();
        if (vCount >= kMaxIndex32 || polys.size() >= kMaxIndex32 || polys.size() > kMaxIndex32 / 4)
            throw std::overflow_error("CleanupAdjacency index exceeds 32-bit range");
        edgeEntries.clear();
        edgeEntries.reserve(polys.size() * 4);
        vertexNeighbors.resize(vCount);
        for (auto& v : vertexNeighbors)
            v.clear();
        if (needFaces) {
            vertexFaces.resize(vCount);
            for (auto& v : vertexFaces)
                v.clear();
        }
        isBorder.assign(vCount, 0);
        touched.assign(vCount, 0);
        for (size_t fi = 0; fi < polys.size(); ++fi) {
            const auto& f = polys[fi];
            const uint32_t fi32 = static_cast<uint32_t>(fi);
            for (size_t i = 0; i < f.size(); ++i) {
                const uint32_t a = static_cast<uint32_t>(f[i]);
                const uint32_t b = static_cast<uint32_t>(f[(i + 1) % f.size()]);
                edgeEntries.push_back({ (static_cast<uint64_t>(std::min(a, b)) << 32) | static_cast<uint64_t>(std::max(a, b)), fi });
                if (std::find(vertexNeighbors[a].begin(), vertexNeighbors[a].end(), b) == vertexNeighbors[a].end())
                    vertexNeighbors[a].push_back(b);
                if (std::find(vertexNeighbors[b].begin(), vertexNeighbors[b].end(), a) == vertexNeighbors[b].end())
                    vertexNeighbors[b].push_back(a);
                if (needFaces)
                    vertexFaces[a].push_back(fi32);
            }
        }
        if (edgeEntries.size() >= kMaxIndex32)
            throw std::overflow_error("CleanupAdjacency edge count exceeds 32-bit range");
        tbb::parallel_sort(edgeEntries.begin(), edgeEntries.end(), [](const Entry& x, const Entry& y) { return x.key < y.key; });
        interiorRuns.clear();
        interiorRuns.reserve(edgeEntries.size() / 2);
        for (size_t idx = 0; idx < edgeEntries.size();) {
            size_t end = idx + 1;
            while (end < edgeEntries.size() && edgeEntries[end].key == edgeEntries[idx].key)
                ++end;
            if (2 == end - idx)
                interiorRuns.push_back(static_cast<uint32_t>(idx));
            else {
                isBorder[edgeEntries[idx].key >> 32] = 1;
                isBorder[edgeEntries[idx].key & 0xffffffffu] = 1;
            }
            idx = end;
        }
    }
};

inline Vector3 closestPointOnTriangle(const Vector3& p,
    const Vector3& a, const Vector3& b, const Vector3& c)
{
    const auto ab = b - a;
    const auto ac = c - a;
    const auto ap = p - a;
    double d1 = Vector3::dotProduct(ab, ap);
    double d2 = Vector3::dotProduct(ac, ap);
    if (d1 <= 0.0 && d2 <= 0.0)
        return a;

    const auto bp = p - b;
    double d3 = Vector3::dotProduct(ab, bp);
    double d4 = Vector3::dotProduct(ac, bp);
    if (d3 >= 0.0 && d4 <= d3)
        return b;

    double vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) {
        double denom = d1 - d3;
        double v = 0.0 != denom ? d1 / denom : 0.0;
        return a + v * ab;
    }

    const auto cp = p - c;
    double d5 = Vector3::dotProduct(ab, cp);
    double d6 = Vector3::dotProduct(ac, cp);
    if (d6 >= 0.0 && d5 <= d6)
        return c;

    double vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) {
        double denom = d2 - d6;
        double w = 0.0 != denom ? d2 / denom : 0.0;
        return a + w * ac;
    }

    double va = d3 * d6 - d5 * d4;
    if (va <= 0.0 && (d4 - d3) >= 0.0 && (d5 - d6) >= 0.0) {
        double denom = (d4 - d3) + (d5 - d6);
        double w = 0.0 != denom ? (d4 - d3) / denom : 0.0;
        return b + w * (c - b);
    }

    double denom = va + vb + vc;
    if (0.0 == denom)
        return a;
    double v = vb / denom;
    double w = vc / denom;
    return a + ab * v + ac * w;
}

inline bool hasRepeatedVertices(std::span<const size_t> face)
{
    for (size_t i = 0; i < face.size(); ++i) {
        for (size_t j = i + 1; j < face.size(); ++j) {
            if (face[i] == face[j])
                return true;
        }
    }
    return false;
}

inline bool hasNonQuadFaces(std::span<const std::vector<size_t>> polygons)
{
    for (const auto& face : polygons) {
        if (4 != face.size())
            return true;
    }
    return false;
}

template <typename PositionFn>
inline Vector3 polygonAreaNormalAt(PositionFn&& positionOf, std::span<const size_t> face)
{
    Vector3 normal;
    if (face.size() < 3)
        return normal;
    const Vector3 origin = positionOf(face[0]);
    for (size_t i = 1; i + 1 < face.size(); ++i) {
        normal += Vector3::crossProduct(positionOf(face[i]) - origin,
            positionOf(face[i + 1]) - origin);
    }
    return normal;
}

inline Vector3 polygonAreaNormal(std::span<const Vector3> vertices,
    std::span<const size_t> face)
{
    return polygonAreaNormalAt(
        [vertices](size_t index) { return vertices[index]; }, face);
}

template <typename PositionFn>
inline double polygonAspectRatioAt(PositionFn&& positionOf, std::span<const size_t> face,
    double* outLongestSide = nullptr, size_t* outLongestSideIndex = nullptr)
{
    const double infiniteAspect = std::numeric_limits<double>::max();
    double shortestSide = infiniteAspect;
    double longestSide = 0.0;
    size_t longestSideIndex = 0;
    const size_t count = face.size();
    for (size_t i = 0; i < count; ++i) {
        const double length = (positionOf(face[i]) - positionOf(face[(i + 1) % count])).length();
        if (length > longestSide) {
            longestSide = length;
            longestSideIndex = i;
        }
        if (length < shortestSide)
            shortestSide = length;
    }
    if (nullptr != outLongestSide)
        *outLongestSide = longestSide;
    if (nullptr != outLongestSideIndex)
        *outLongestSideIndex = longestSideIndex;
    if (count < 3 || !(shortestSide > 0.0) || !(longestSide > 0.0))
        return infiniteAspect;
    return longestSide / shortestSide;
}

inline double polygonAspectRatio(std::span<const Vector3> vertices,
    std::span<const size_t> face,
    double* outLongestSide = nullptr, size_t* outLongestSideIndex = nullptr)
{
    return polygonAspectRatioAt(
        [vertices](size_t index) { return vertices[index]; },
        face, outLongestSide, outLongestSideIndex);
}

inline double quadAspectRatio(const Vector3& p0, const Vector3& p1,
    const Vector3& p2, const Vector3& p3)
{
    const double edges[4] = {
        (p1 - p0).length(), (p2 - p1).length(), (p3 - p2).length(), (p0 - p3).length()
    };
    double shortestSide = edges[0];
    double longestSide = edges[0];
    for (size_t i = 1; i < 4; ++i) {
        shortestSide = std::min(shortestSide, edges[i]);
        longestSide = std::max(longestSide, edges[i]);
    }
    if (!(shortestSide > 0.0) || !(longestSide > 0.0))
        return std::numeric_limits<double>::max();
    return longestSide / shortestSide;
}

inline double quadCornerOrthogonalityScore(std::span<const Vector3> vertices,
    std::span<const size_t> quad)
{
    if (quad.empty())
        return 0.0;
    double total = 0.0;
    for (size_t i = 0; i < quad.size(); ++i) {
        const size_t h = (i + quad.size() - 1) % quad.size();
        const size_t j = (i + 1) % quad.size();
        const Vector3 left = (vertices[quad[h]] - vertices[quad[i]]).normalized();
        const Vector3 right = (vertices[quad[j]] - vertices[quad[i]]).normalized();
        total += std::abs(Vector3::dotProduct(left, right));
    }
    return -total / (double)quad.size();
}

inline double creaseCosThreshold(double sharpEdgeDegrees, double maxDegrees = 0.0)
{
    if (!(sharpEdgeDegrees > 0.0))
        return -2.0;
    const double deg = maxDegrees > 0.0 ? std::min(sharpEdgeDegrees, maxDegrees) : sharpEdgeDegrees;
    const double kPi = std::numbers::pi;
    return std::cos(deg * (kPi / 180.0));
}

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

inline RemeshedCreaseData buildRemeshedCreaseData(std::span<const Vector3> vertices,
    std::span<const std::vector<size_t>> polygons,
    const CleanupAdjacency& adj,
    double sharpEdgeDegrees,
    double maxDegrees = 40.0)
{
    RemeshedCreaseData data;
    data.vertexIsCrease.assign(vertices.size(), 0);
    data.vertexNeighbors.resize(vertices.size());
    const double creaseCos = creaseCosThreshold(sharpEdgeDegrees, maxDegrees);
    if (creaseCos < -1.5 || polygons.empty())
        return data;
    std::vector<Vector3> faceNormals(polygons.size());
    for (size_t f = 0; f < polygons.size(); ++f)
        faceNormals[f] = polygonAreaNormal(vertices, polygons[f]).normalized();
    for (const size_t runIdx : adj.interiorRuns) {
        const uint64_t key = adj.edgeEntries[runIdx].key;
        const size_t f0 = adj.edgeEntries[runIdx].face;
        const size_t f1 = adj.edgeEntries[runIdx + 1].face;
        const Vector3& n0 = faceNormals[f0];
        const Vector3& n1 = faceNormals[f1];
        if (n0.isZero() || n1.isZero() || Vector3::dotProduct(n0, n1) >= creaseCos)
            continue;
        const size_t a = static_cast<size_t>(key >> 32);
        const size_t b = static_cast<size_t>(key & 0xffffffffu);
        if (a >= vertices.size() || b >= vertices.size())
            continue;
        const auto edge = a < b ? std::make_pair(a, b) : std::make_pair(b, a);
        if (data.edges.insert(edge).second) {
            data.vertexIsCrease[edge.first] = 1;
            data.vertexIsCrease[edge.second] = 1;
            data.vertexNeighbors[edge.first].push_back(edge.second);
            data.vertexNeighbors[edge.second].push_back(edge.first);
        }
    }
    return data;
}

constexpr size_t kThreadLocalScratchHighWater = 4096;

// Releases thread_local query scratch buffers when an unusually dense AABB hit
// pushes capacity past the high-water threshold, preventing permanent thread-pool
// memory retention across subsequent models or phases.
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
