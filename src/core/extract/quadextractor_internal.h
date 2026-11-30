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
#include <unordered_set>
#include <utility>
#include <vector>
#if defined(__has_include)
#if __has_include(<oneapi/tbb/parallel_sort.h>)
#include <oneapi/tbb/parallel_sort.h>
#else
#include <tbb/parallel_sort.h>
#endif
#else
#include <tbb/parallel_sort.h>
#endif

namespace AutoRemesher {
namespace detail {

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

    inline uint64_t canonicalFaceHash(const std::vector<size_t>& face)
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
        std::vector<size_t> interiorRuns;
        std::vector<std::vector<size_t>> vertexNeighbors;
        std::vector<std::vector<size_t>> vertexFaces;
        std::vector<uint8_t> isBorder, touched;
        void rebuild(size_t vCount, const std::vector<std::vector<size_t>>& polys, bool needFaces)
        {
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
                for (size_t i = 0; i < f.size(); ++i) {
                    const size_t a = f[i], b = f[(i + 1) % f.size()];
                    edgeEntries.push_back({ (static_cast<uint64_t>(std::min(a, b)) << 32) | static_cast<uint64_t>(std::max(a, b)), fi });
                    if (std::find(vertexNeighbors[a].begin(), vertexNeighbors[a].end(), b) == vertexNeighbors[a].end())
                        vertexNeighbors[a].push_back(b);
                    if (std::find(vertexNeighbors[b].begin(), vertexNeighbors[b].end(), a) == vertexNeighbors[b].end())
                        vertexNeighbors[b].push_back(a);
                    if (needFaces)
                        vertexFaces[a].push_back(fi);
                }
            }
            tbb::parallel_sort(edgeEntries.begin(), edgeEntries.end(), [](const Entry& x, const Entry& y) { return x.key < y.key; });
            interiorRuns.clear();
            interiorRuns.reserve(edgeEntries.size() / 2);
            for (size_t idx = 0; idx < edgeEntries.size();) {
                size_t end = idx + 1;
                while (end < edgeEntries.size() && edgeEntries[end].key == edgeEntries[idx].key)
                    ++end;
                if (2 == end - idx)
                    interiorRuns.push_back(idx);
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

    inline bool hasRepeatedVertices(const std::vector<size_t>& face)
    {
        for (size_t i = 0; i < face.size(); ++i) {
            for (size_t j = i + 1; j < face.size(); ++j) {
                if (face[i] == face[j])
                    return true;
            }
        }
        return false;
    }

    inline bool hasNonQuadFaces(const std::vector<std::vector<size_t>>& polygons)
    {
        for (const auto& face : polygons) {
            if (4 != face.size())
                return true;
        }
        return false;
    }

    template <typename PositionFn>
    inline Vector3 polygonAreaNormalAt(PositionFn&& positionOf, const std::vector<size_t>& face)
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

    inline Vector3 polygonAreaNormal(const std::vector<Vector3>& vertices,
        const std::vector<size_t>& face)
    {
        return polygonAreaNormalAt(
            [&vertices](size_t index) { return vertices[index]; }, face);
    }

    template <typename PositionFn>
    inline double polygonAspectRatioAt(PositionFn&& positionOf, const std::vector<size_t>& face,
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

    inline double polygonAspectRatio(const std::vector<Vector3>& vertices,
        const std::vector<size_t>& face,
        double* outLongestSide = nullptr, size_t* outLongestSideIndex = nullptr)
    {
        return polygonAspectRatioAt(
            [&vertices](size_t index) { return vertices[index]; },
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

    inline double quadCornerOrthogonalityScore(const std::vector<Vector3>& vertices,
        const std::vector<size_t>& quad)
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
        const double kPi = 3.14159265358979323846;
        return std::cos(deg * (kPi / 180.0));
    }

    struct RemeshedCreaseData {
        std::vector<uint8_t> vertexIsCrease;
        std::vector<std::vector<size_t>> vertexNeighbors;
        std::unordered_set<std::pair<size_t, size_t>, CleanupEdgeHash> edges;

        bool isCreaseEdge(size_t a, size_t b) const
        {
            const auto key = a < b ? std::make_pair(a, b) : std::make_pair(b, a);
            return edges.end() != edges.find(key);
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

    inline RemeshedCreaseData buildRemeshedCreaseData(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& polygons,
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

} // namespace detail
} // namespace AutoRemesher

#endif
