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

// Crease-aware Loop subdivision.  See subdivision.h for the interface; this file
// is the stencil bookkeeping: one round builds the edge table, classifies every
// edge as sharp or smooth, turns the classification into a weighted stencil per
// original vertex and per edge, and then applies those stencils to the positions
// and to every carried per-vertex channel.  Because the channels are applied
// through the same stencils, the arrays can never disagree about which vertex is
// which - that is the whole reason the stencils are built before the geometry.

#include <core/geom/subdivision.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AutoRemesher {

namespace {

    const std::size_t noIndex = std::numeric_limits<std::size_t>::max();
    // Four rounds is 256 triangles per input triangle; the safety ceiling stops
    // a mistyped --target-quads from exhausting memory.
    const int levelLimit = 4;
    const std::size_t maxSubdivisionTriangles = 4000000;
    // Boubekeur & Alexa (2008) shape factor: alpha = 0.5 gives O(theta^4)
    // osculating-sphere radius accuracy with zero overshoot/bloat.
    const double kPhongShapeFactor = 0.5;
    const double kNormalAgreeCos = 0.999;

    bool isFiniteVec3(const Vector3& v)
    {
        return std::isfinite(v.x()) && std::isfinite(v.y()) && std::isfinite(v.z());
    }

    bool isDegenerateTriangle(const Vector3& p0, const Vector3& p1, const Vector3& p2)
    {
        const Vector3 e0 = p1 - p0;
        const Vector3 e1 = p2 - p1;
        const Vector3 e2 = p0 - p2;
        const double maxEdgeSq = std::max(e0.lengthSquared(), std::max(e1.lengthSquared(), e2.lengthSquared()));
        if (!std::isfinite(maxEdgeSq) || maxEdgeSq <= 1e-24)
            return true;
        const double crossSq = Vector3::crossProduct(e0, p2 - p0).lengthSquared();
        if (!std::isfinite(crossSq) || crossSq <= 1e-30)
            return true;
        return crossSq <= 1e-24 * maxEdgeSq * maxEdgeSq;
    }

    // (source vertex, weight) pairs that produce one output vertex position.  The
    // weights of a stencil sum to 1, which is what keeps a subdivided surface
    // inside the convex hull of its input and therefore free of overshoot.
    using Stencil = std::vector<std::pair<std::size_t, double>>;

    // One byte per triangle corner: 1 means "the edge this corner starts is
    // sharp".  The tag is derived once, from the mesh the caller handed over, and
    // then inherited by every child corner.  Re-deriving it per level would let a
    // crease fall out of the threshold: the surface around a sharp edge gets
    // smoother as the rounds go by, and a 36 degree chamfer whose neighbours have
    // just been rounded can measure 33 on the next round and be treated as smooth -
    // which is exactly the "keeps hard edges" promise this class exists for.
    using CornerTags = std::vector<unsigned char>;

    template <typename T>
    T blend(const std::vector<T>& values, const Stencil& stencil)
    {
        T total = T();
        for (const auto& [vertexIdx, weight] : stencil)
            total += values[vertexIdx] * weight;
        return total;
    }

    std::uint64_t edgeKey(std::size_t first, std::size_t second)
    {
        if (first > second)
            std::swap(first, second);
        return ((std::uint64_t)first << 32) | (std::uint64_t)second;
    }

    // One edge of the input, with the (at most two) triangles that share it.  A
    // third triangle makes the edge non-manifold, and the classifier only needs
    // to know that it happened, so the count is capped rather than stored.
    struct EdgeRecord {
        std::size_t firstVertex = noIndex;
        std::size_t secondVertex = noIndex;
        std::size_t firstFace = noIndex;
        std::size_t secondFace = noIndex;
        int faceCount = 0;
        bool sharp = false;
    };

    // Everything one round needs to know about a vertex before it can be placed:
    // whether it sits on the border, how many creases meet there, and - when
    // exactly two do - which two neighbours the crease curve rule needs.
    struct VertexClass {
        std::size_t valence = 0;
        std::size_t boundaryDegree = 0;
        std::size_t sharpDegree = 0;
        std::size_t sharpNeighbor[2] = { noIndex, noIndex };
        bool nonManifold = false;
    };

    void faceNormals(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<std::size_t>>& triangles,
        std::vector<Vector3>& normals)
    {
        normals.assign(triangles.size(), Vector3());
        for (std::size_t face = 0; face < triangles.size(); ++face) {
            const std::vector<std::size_t>& triangle = triangles[face];
            normals[face] = Vector3::normal(vertices[triangle[0]],
                vertices[triangle[1]], vertices[triangle[2]]);
        }
    }

    // The curve rule of the Loop crease scheme, and of the border of a smooth
    // subdivision: a cubic B-spline along the crease, which is why a chamfer
    // keeps its two faces and its rounded edge instead of being smoothed away.
    void appendCreaseRule(std::size_t vertex, std::size_t first, std::size_t second, Stencil& stencil)
    {
        stencil.push_back({ vertex, 0.75 });
        stencil.push_back({ first, 0.125 });
        stencil.push_back({ second, 0.125 });
    }

    // The Loop vertex mask, beta = (1/n) (5/8 - (3/8 + 1/4 cos(2 pi / n))^2).
    void appendSmoothRule(std::size_t vertex, const std::vector<std::size_t>& ring, Stencil& stencil)
    {
        const std::size_t valence = ring.size();
        if (0 == valence) {
            stencil.push_back({ vertex, 1.0 });
            return;
        }
        const double n = (double)valence;
        const double cosine = std::cos(2.0 * std::numbers::pi / n);
        const double beta = (1.0 / n) * (0.625 - (0.375 + 0.25 * cosine) * (0.375 + 0.25 * cosine));
        stencil.push_back({ vertex, 1.0 - n * beta });
        for (const std::size_t neighbor : ring)
            stencil.push_back({ neighbor, beta });
    }

    void buildEdgeTable(const std::vector<std::vector<std::size_t>>& triangles,
        std::vector<EdgeRecord>& edges,
        std::vector<std::size_t>& cornerEdge)
    {
        const std::size_t faceCount = triangles.size();
        edges.clear();
        edges.reserve(faceCount * 3 / 2 + 8);
        std::unordered_map<std::uint64_t, std::size_t> edgeIds;
        edgeIds.reserve(faceCount * 3 / 2 + 8);
        cornerEdge.assign(faceCount * 3, noIndex);
        for (std::size_t face = 0; face < faceCount; ++face) {
            const std::vector<std::size_t>& triangle = triangles[face];
            for (std::size_t corner = 0; corner < 3; ++corner) {
                const std::size_t first = triangle[corner];
                const std::size_t second = triangle[(corner + 1) % 3];
                const std::uint64_t key = edgeKey(first, second);
                const auto [edgeIt, inserted] = edgeIds.insert({ key, edges.size() });
                if (inserted) {
                    EdgeRecord record;
                    record.firstVertex = std::min(first, second);
                    record.secondVertex = std::max(first, second);
                    edges.push_back(record);
                }
                EdgeRecord& record = edges[edgeIt->second];
                if (0 == record.faceCount)
                    record.firstFace = face;
                else if (1 == record.faceCount)
                    record.secondFace = face;
                if (record.faceCount < 3)
                    ++record.faceCount;
                cornerEdge[face * 3 + corner] = edgeIt->second;
            }
        }
    }

    // Detects pinched non-manifold (bowtie) vertices whose incident faces form
    // more than one edge-connected fan.  Marks nonManifoldVertices[v] = 1 and
    // returns the number of bowtie vertices found.
    std::size_t detectBowtieVertices(std::size_t vertexCount,
        const std::vector<std::vector<std::size_t>>& triangles,
        const std::vector<EdgeRecord>& edges,
        const std::vector<std::size_t>& cornerEdge,
        std::vector<std::vector<std::size_t>>& incidentFaces,
        std::vector<unsigned char>& nonManifoldVertices)
    {
        incidentFaces.assign(vertexCount, std::vector<std::size_t>());
        for (std::size_t face = 0; face < triangles.size(); ++face) {
            const auto& tri = triangles[face];
            incidentFaces[tri[0]].push_back(face);
            incidentFaces[tri[1]].push_back(face);
            incidentFaces[tri[2]].push_back(face);
        }
        std::vector<std::size_t> faceStamp(triangles.size(), 0);
        std::vector<std::size_t> queue;
        std::size_t stamp = 0;
        std::size_t bowtieCount = 0;
        for (std::size_t vertex = 0; vertex < vertexCount; ++vertex) {
            const auto& fan = incidentFaces[vertex];
            if (fan.size() <= 1)
                continue;
            ++stamp;
            queue.clear();
            queue.push_back(fan[0]);
            faceStamp[fan[0]] = stamp;
            std::size_t head = 0;
            while (head < queue.size()) {
                const std::size_t face = queue[head++];
                for (std::size_t corner = 0; corner < 3; ++corner) {
                    const EdgeRecord& edge = edges[cornerEdge[face * 3 + corner]];
                    if (2 != edge.faceCount)
                        continue;
                    if (edge.firstVertex != vertex && edge.secondVertex != vertex)
                        continue;
                    const std::size_t other = (edge.firstFace == face) ? edge.secondFace : edge.firstFace;
                    if (other < triangles.size() && faceStamp[other] != stamp) {
                        faceStamp[other] = stamp;
                        queue.push_back(other);
                    }
                }
            }
            if (queue.size() != fan.size()) {
                ++bowtieCount;
                nonManifoldVertices[vertex] = 1;
            }
        }
        return bowtieCount;
    }

    // One refinement round.  \p cornerTags is the sharpness inherited from the
    // previous round: empty on the first round (the classification is then derived
    // from the mesh) and replaced by the children's tags on the way out.
    void refineOnce(std::vector<Vector3>& vertices,
        std::vector<std::vector<std::size_t>>& triangles,
        std::vector<int>* faceMaterialIds,
        double featureRadians,
        CornerTags& cornerTags,
        std::size_t* creaseEdgeCount,
        std::size_t* bowtieCount)
    {
        const std::size_t faceCount = triangles.size();
        const std::size_t vertexCount = vertices.size();
        // Empty tags mean "first round": the classification has to come from the
        // mesh itself.  Every later round inherits it instead.
        const bool derivedTags = cornerTags.size() != faceCount * 3;

        std::vector<Vector3> normals;
        if (derivedTags)
            faceNormals(vertices, triangles, normals);

        std::vector<EdgeRecord> edges;
        std::vector<std::size_t> cornerEdge;
        buildEdgeTable(triangles, edges, cornerEdge);

        // Sharp or smooth.  A border and a non-manifold edge are structural: they
        // are decided from the topology every round, because they are facts about
        // the mesh rather than a judgement about its shape.  Everything else comes
        // from one of two places: on the first round, from the material ids and the
        // dihedral against \p featureRadians; on every later round, from the tags
        // the previous round produced.  A crease therefore stays a crease however
        // smooth its surroundings become.
        std::vector<unsigned char> inheritedSharp(edges.size(), 0);
        if (!derivedTags) {
            for (std::size_t corner = 0; corner < cornerEdge.size(); ++corner) {
                if (0 != cornerTags[corner])
                    inheritedSharp[cornerEdge[corner]] = 1;
            }
        }
        std::size_t sharpCount = 0;
        for (std::size_t index = 0; index < edges.size(); ++index) {
            EdgeRecord& edge = edges[index];
            bool sharp = 2 != edge.faceCount || 0 != inheritedSharp[index];
            if (!sharp && derivedTags) {
                if (nullptr != faceMaterialIds) {
                    const int firstMaterial = (*faceMaterialIds)[edge.firstFace];
                    const int secondMaterial = (*faceMaterialIds)[edge.secondFace];
                    sharp = firstMaterial != secondMaterial;
                }
                if (!sharp) {
                    const Vector3& firstNormal = normals[edge.firstFace];
                    const Vector3& secondNormal = normals[edge.secondFace];
                    if (firstNormal.lengthSquared() <= 0.0 || secondNormal.lengthSquared() <= 0.0)
                        sharp = true; // a degenerate neighbour has no usable normal
                    else
                        sharp = Vector3::angle(firstNormal, secondNormal) >= featureRadians;
                }
            }
            edge.sharp = sharp;
            if (sharp)
                ++sharpCount;
        }
        if (nullptr != creaseEdgeCount)
            *creaseEdgeCount = sharpCount;
        // The sharpness a child corner inherits.  edges[].sharp already holds the
        // answer for this round - derived from the geometry on the first round,
        // from the inherited tag on every later one - so one accessor covers both.
        const auto inheritedOf = [&](std::size_t corner) -> unsigned char {
            return 0 != edges[cornerEdge[corner]].sharp ? 1 : 0;
        };

        // The one-ring of every vertex, used by the smooth mask (and by nothing
        // else, so it is built here rather than stored on the mesh).
        std::vector<std::vector<std::size_t>> rings(vertexCount);
        for (const std::vector<std::size_t>& triangle : triangles) {
            for (std::size_t corner = 0; corner < 3; ++corner) {
                std::vector<std::size_t>& ring = rings[triangle[corner]];
                ring.push_back(triangle[(corner + 1) % 3]);
                ring.push_back(triangle[(corner + 2) % 3]);
            }
        }

        std::vector<VertexClass> classes(vertexCount);
        for (std::size_t vertex = 0; vertex < vertexCount; ++vertex) {
            std::vector<std::size_t>& ring = rings[vertex];
            std::sort(ring.begin(), ring.end());
            ring.erase(std::unique(ring.begin(), ring.end()), ring.end());
            classes[vertex].valence = ring.size();
        }
        for (const EdgeRecord& edge : edges) {
            if (1 == edge.faceCount) {
                ++classes[edge.firstVertex].boundaryDegree;
                ++classes[edge.secondVertex].boundaryDegree;
            } else if (2 != edge.faceCount) {
                classes[edge.firstVertex].nonManifold = true;
                classes[edge.secondVertex].nonManifold = true;
            }
            if (!edge.sharp)
                continue;
            VertexClass& first = classes[edge.firstVertex];
            if (first.sharpDegree < 2)
                first.sharpNeighbor[first.sharpDegree] = edge.secondVertex;
            ++first.sharpDegree;
            VertexClass& second = classes[edge.secondVertex];
            if (second.sharpDegree < 2)
                second.sharpNeighbor[second.sharpDegree] = edge.firstVertex;
            ++second.sharpDegree;
        }
        std::vector<std::vector<std::size_t>> incidentFaces;
        std::vector<unsigned char> bowtieVertices(vertexCount, 0);
        const std::size_t detectedBowties = detectBowtieVertices(
            vertexCount, triangles, edges, cornerEdge, incidentFaces, bowtieVertices);
        for (std::size_t vertex = 0; vertex < vertexCount; ++vertex) {
            if (0 != bowtieVertices[vertex])
                classes[vertex].nonManifold = true;
        }
        if (nullptr != bowtieCount)
            *bowtieCount = detectedBowties;

        std::vector<Stencil> vertexStencils(vertexCount);
        for (std::size_t vertex = 0; vertex < vertexCount; ++vertex) {
            const VertexClass& type = classes[vertex];
            Stencil& stencil = vertexStencils[vertex];
            // A vertex where a crease ends, a corner, a non-manifold vertex and an
            // isolated vertex are all left where they are: moving them would round
            // off the very feature the sharp edges around them draw.
            if (type.nonManifold || 0 == type.valence) {
                stencil.push_back({ vertex, 1.0 });
                continue;
            }
            if (type.boundaryDegree > 0) {
                if (2 == type.boundaryDegree && 2 == type.sharpDegree)
                    appendCreaseRule(vertex, type.sharpNeighbor[0], type.sharpNeighbor[1], stencil);
                else
                    stencil.push_back({ vertex, 1.0 });
                continue;
            }
            if (2 == type.sharpDegree)
                appendCreaseRule(vertex, type.sharpNeighbor[0], type.sharpNeighbor[1], stencil);
            else if (0 == type.sharpDegree)
                appendSmoothRule(vertex, rings[vertex], stencil);
            else
                stencil.push_back({ vertex, 1.0 });
        }
        rings.clear();
        rings.shrink_to_fit();

        std::vector<Stencil> edgeStencils(edges.size());
        for (std::size_t index = 0; index < edges.size(); ++index) {
            const EdgeRecord& edge = edges[index];
            Stencil& stencil = edgeStencils[index];
            std::size_t opposite[2] = { noIndex, noIndex };
            bool sharp = edge.sharp;
            if (!sharp) {
                for (std::size_t side = 0; side < 2; ++side) {
                    const std::size_t face = 0 == side ? edge.firstFace : edge.secondFace;
                    const std::vector<std::size_t>& triangle = triangles[face];
                    for (std::size_t corner = 0; corner < 3; ++corner) {
                        const std::size_t vertex = triangle[corner];
                        if (vertex != edge.firstVertex && vertex != edge.secondVertex) {
                            opposite[side] = vertex;
                            break;
                        }
                    }
                }
                // Only reachable if the edge table and the faces disagree, which
                // they cannot for a mesh that passed validation; a midpoint is the
                // safe answer either way.
                if (noIndex == opposite[0] || noIndex == opposite[1])
                    sharp = true;
            }
            if (sharp) {
                // The crease edge point is the midpoint: an edge point biased
                // towards its two neighbours would pull the crease off the surface
                // the caller asked to keep.
                stencil.push_back({ edge.firstVertex, 0.5 });
                stencil.push_back({ edge.secondVertex, 0.5 });
            } else {
                // 3/8, 3/8 on the edge and 1/8, 1/8 on the two opposite corners.
                stencil.push_back({ edge.firstVertex, 0.375 });
                stencil.push_back({ edge.secondVertex, 0.375 });
                stencil.push_back({ opposite[0], 0.125 });
                stencil.push_back({ opposite[1], 0.125 });
            }
        }

        std::vector<Vector3> refinedVertices(vertexCount + edges.size());
        for (std::size_t vertex = 0; vertex < vertexCount; ++vertex)
            refinedVertices[vertex] = blend(vertices, vertexStencils[vertex]);
        for (std::size_t index = 0; index < edges.size(); ++index)
            refinedVertices[vertexCount + index] = blend(vertices, edgeStencils[index]);

        std::vector<std::vector<std::size_t>> refinedTriangles;
        refinedTriangles.reserve(faceCount * 4);
        for (std::size_t face = 0; face < faceCount; ++face) {
            const std::vector<std::size_t>& triangle = triangles[face];
            const std::size_t first = triangle[0];
            const std::size_t second = triangle[1];
            const std::size_t third = triangle[2];
            const std::size_t firstSecond = vertexCount + cornerEdge[face * 3 + 0];
            const std::size_t secondThird = vertexCount + cornerEdge[face * 3 + 1];
            const std::size_t thirdFirst = vertexCount + cornerEdge[face * 3 + 2];
            // The four children keep the parent's winding, so a face normal that
            // pointed out of the surface still points out of it.
            refinedTriangles.push_back({ first, firstSecond, thirdFirst });
            refinedTriangles.push_back({ firstSecond, second, secondThird });
            refinedTriangles.push_back({ thirdFirst, secondThird, third });
            refinedTriangles.push_back({ firstSecond, secondThird, thirdFirst });
        }
        // The children's tags: a corner keeps the tag of the parent edge it lies
        // on, and the three edges the round introduces are smooth.  This is what
        // carries a crease through the remaining rounds unchanged.
        const std::size_t childCount = faceCount * 4;
        CornerTags refinedTags(childCount * 3, 0);
        for (std::size_t face = 0; face < faceCount; ++face) {
            const unsigned char firstEdge = inheritedOf(3 * face + 0);
            const unsigned char secondEdge = inheritedOf(3 * face + 1);
            const unsigned char thirdEdge = inheritedOf(3 * face + 2);
            refinedTags[(4 * face + 0) * 3 + 0] = firstEdge;
            refinedTags[(4 * face + 0) * 3 + 2] = thirdEdge;
            refinedTags[(4 * face + 1) * 3 + 0] = firstEdge;
            refinedTags[(4 * face + 1) * 3 + 1] = secondEdge;
            refinedTags[(4 * face + 2) * 3 + 1] = secondEdge;
            refinedTags[(4 * face + 2) * 3 + 2] = thirdEdge;
        }

        vertices = std::move(refinedVertices);
        triangles = std::move(refinedTriangles);
        cornerTags = std::move(refinedTags);
        if (nullptr != faceMaterialIds) {
            std::vector<int> refinedMaterials;
            refinedMaterials.reserve(faceCount * 4);
            for (std::size_t face = 0; face < faceCount; ++face)
                for (int child = 0; child < 4; ++child)
                    refinedMaterials.push_back((*faceMaterialIds)[face]);
            *faceMaterialIds = std::move(refinedMaterials);
        }
    }

    std::size_t growTriangles(std::size_t count, int levels)
    {
        for (int level = 0; level < levels; ++level) {
            if (count > std::numeric_limits<std::size_t>::max() / 4)
                return std::numeric_limits<std::size_t>::max();
            count *= 4;
        }
        return count;
    }

    Vector3 safeNormalized(const Vector3& v)
    {
        if (!isFiniteVec3(v))
            return Vector3();
        const double lenSq = v.lengthSquared();
        if (!(lenSq > 1e-24))
            return Vector3();
        return v * (1.0 / std::sqrt(lenSq));
    }

    // Angle-weighted smooth-group corner normals computed by partitioning each
    // vertex's incident faces across non-sharp manifold edges.  Sharp creases,
    // material seams, borders, and bowtie fans are isolated automatically.
    std::vector<Vector3> computeSmoothGroupCornerNormals(
        const std::vector<Vector3>& vertices,
        const std::vector<std::vector<std::size_t>>& triangles,
        const std::vector<EdgeRecord>& edges,
        const std::vector<std::size_t>& cornerEdge,
        const std::vector<std::vector<std::size_t>>& incidentFaces,
        const std::vector<Vector3>& faceNormalsList)
    {
        const std::size_t faceCount = triangles.size();
        std::vector<Vector3> out(faceCount * 3, Vector3());
        std::vector<std::size_t> faceStamp(faceCount, 0);
        std::vector<std::size_t> queue;
        std::size_t stamp = 0;

        for (std::size_t vertex = 0; vertex < vertices.size(); ++vertex) {
            const auto& fan = incidentFaces[vertex];
            if (fan.empty())
                continue;
            const std::size_t vertexMinStamp = stamp + 1;
            for (const std::size_t seed : fan) {
                if (faceStamp[seed] >= vertexMinStamp)
                    continue;
                ++stamp;
                queue.clear();
                queue.push_back(seed);
                faceStamp[seed] = stamp;
                std::size_t head = 0;
                Vector3 sumNormal;
                while (head < queue.size()) {
                    const std::size_t face = queue[head++];
                    const auto& tri = triangles[face];
                    std::size_t cornerOfV = 0;
                    for (std::size_t c = 0; c < 3; ++c) {
                        if (tri[c] == vertex) {
                            cornerOfV = c;
                            break;
                        }
                    }
                    const Vector3 e1 = vertices[tri[(cornerOfV + 1) % 3]] - vertices[vertex];
                    const Vector3 e2 = vertices[tri[(cornerOfV + 2) % 3]] - vertices[vertex];
                    double weight = 1.0;
                    if (e1.lengthSquared() > 1e-24 && e2.lengthSquared() > 1e-24)
                        weight = std::max(1e-6, Vector3::angle(e1, e2));
                    sumNormal += faceNormalsList[face] * weight;

                    for (std::size_t c = 0; c < 3; ++c) {
                        const EdgeRecord& edge = edges[cornerEdge[face * 3 + c]];
                        if (2 != edge.faceCount || edge.sharp)
                            continue;
                        if (edge.firstVertex != vertex && edge.secondVertex != vertex)
                            continue;
                        const std::size_t other = (edge.firstFace == face) ? edge.secondFace : edge.firstFace;
                        if (other < faceCount && faceStamp[other] < vertexMinStamp) {
                            faceStamp[other] = stamp;
                            queue.push_back(other);
                        }
                    }
                }
                const Vector3 smoothN = safeNormalized(sumNormal);
                for (const std::size_t face : queue) {
                    const auto& tri = triangles[face];
                    for (std::size_t c = 0; c < 3; ++c) {
                        if (tri[c] == vertex) {
                            out[face * 3 + c] = smoothN.lengthSquared() > 0.0 ? smoothN : faceNormalsList[face];
                            break;
                        }
                    }
                }
            }
        }
        return out;
    }

    Vector3 cornerNormalOfVertex(const std::vector<std::vector<std::size_t>>& triangles,
        const std::vector<Vector3>& cornerNormals,
        std::size_t face,
        std::size_t vertex)
    {
        const auto& tri = triangles[face];
        for (std::size_t c = 0; c < 3; ++c) {
            if (tri[c] == vertex)
                return cornerNormals[face * 3 + c];
        }
        return Vector3();
    }

    // Normal-driven Phong Tessellation (Boubekeur & Alexa 2008, edge-quadratic form)
    // subdividing each input triangle into N*N children (N = 2^levels) in one pass.
    void refinePhong(std::vector<Vector3>& vertices,
        std::vector<std::vector<std::size_t>>& triangles,
        std::vector<int>* faceMaterialIds,
        const std::vector<Vector3>* inputVertexNormals,
        const std::vector<Vector3>* inputCornerNormals,
        double featureRadians,
        int levels,
        std::size_t* creaseEdgeCount,
        std::size_t* bowtieCount)
    {
        const std::size_t vertexCount = vertices.size();
        const std::size_t faceCount = triangles.size();
        const std::size_t n = std::size_t(1) << levels;

        std::vector<Vector3> fNormals;
        faceNormals(vertices, triangles, fNormals);

        std::vector<EdgeRecord> edges;
        std::vector<std::size_t> cornerEdge;
        buildEdgeTable(triangles, edges, cornerEdge);

        std::vector<Vector3> resolvedNormals(faceCount * 3, Vector3());
        bool hasInputNormals = false;
        if (nullptr != inputCornerNormals && inputCornerNormals->size() == faceCount * 3) {
            hasInputNormals = true;
            for (std::size_t i = 0; i < faceCount * 3; ++i)
                resolvedNormals[i] = safeNormalized((*inputCornerNormals)[i]);
        } else if (nullptr != inputVertexNormals && inputVertexNormals->size() == vertexCount) {
            hasInputNormals = true;
            for (std::size_t f = 0; f < faceCount; ++f) {
                for (std::size_t c = 0; c < 3; ++c)
                    resolvedNormals[f * 3 + c] = safeNormalized((*inputVertexNormals)[triangles[f][c]]);
            }
        }

        std::size_t sharpCount = 0;
        for (EdgeRecord& edge : edges) {
            bool sharp = 2 != edge.faceCount;
            if (!sharp && nullptr != faceMaterialIds) {
                if ((*faceMaterialIds)[edge.firstFace] != (*faceMaterialIds)[edge.secondFace])
                    sharp = true;
            }
            if (!sharp) {
                bool classifiedByNormals = false;
                if (hasInputNormals) {
                    const Vector3 n0a = cornerNormalOfVertex(triangles, resolvedNormals, edge.firstFace, edge.firstVertex);
                    const Vector3 n1a = cornerNormalOfVertex(triangles, resolvedNormals, edge.secondFace, edge.firstVertex);
                    const Vector3 n0b = cornerNormalOfVertex(triangles, resolvedNormals, edge.firstFace, edge.secondVertex);
                    const Vector3 n1b = cornerNormalOfVertex(triangles, resolvedNormals, edge.secondFace, edge.secondVertex);
                    if (n0a.lengthSquared() > 0.0 && n1a.lengthSquared() > 0.0
                        && n0b.lengthSquared() > 0.0 && n1b.lengthSquared() > 0.0) {
                        classifiedByNormals = true;
                        sharp = Vector3::dotProduct(n0a, n1a) < kNormalAgreeCos
                            || Vector3::dotProduct(n0b, n1b) < kNormalAgreeCos;
                    }
                }
                if (!classifiedByNormals) {
                    const Vector3& fn0 = fNormals[edge.firstFace];
                    const Vector3& fn1 = fNormals[edge.secondFace];
                    if (fn0.lengthSquared() <= 0.0 || fn1.lengthSquared() <= 0.0)
                        sharp = true;
                    else
                        sharp = Vector3::angle(fn0, fn1) >= featureRadians;
                }
            }
            edge.sharp = sharp;
            if (sharp)
                ++sharpCount;
        }
        if (nullptr != creaseEdgeCount)
            *creaseEdgeCount = sharpCount * n;

        std::vector<std::vector<std::size_t>> incidentFaces;
        std::vector<unsigned char> bowtieVertices(vertexCount, 0);
        const std::size_t detectedBowties = detectBowtieVertices(
            vertexCount, triangles, edges, cornerEdge, incidentFaces, bowtieVertices);
        if (nullptr != bowtieCount)
            *bowtieCount = detectedBowties;

        bool needSmoothSynthesis = !hasInputNormals;
        if (!needSmoothSynthesis) {
            for (const Vector3& cn : resolvedNormals) {
                if (cn.lengthSquared() <= 0.0) {
                    needSmoothSynthesis = true;
                    break;
                }
            }
        }
        if (needSmoothSynthesis) {
            const std::vector<Vector3> smoothNormals = computeSmoothGroupCornerNormals(
                vertices, triangles, edges, cornerEdge, incidentFaces, fNormals);
            for (std::size_t f = 0; f < faceCount; ++f) {
                for (std::size_t c = 0; c < 3; ++c) {
                    if (resolvedNormals[f * 3 + c].lengthSquared() <= 0.0) {
                        const Vector3& sn = smoothNormals[f * 3 + c];
                        resolvedNormals[f * 3 + c] = sn.lengthSquared() > 0.0 ? sn : fNormals[f];
                    }
                }
            }
        }
        incidentFaces.clear();
        incidentFaces.shrink_to_fit();

        const std::size_t edgeInteriorCount = n - 1;
        const std::size_t interiorPerFace = (n >= 3) ? ((n - 1) * (n - 2)) / 2 : 0;
        std::vector<Vector3> refinedVertices;
        refinedVertices.reserve(vertexCount + edges.size() * edgeInteriorCount + faceCount * interiorPerFace);
        refinedVertices.insert(refinedVertices.end(), vertices.begin(), vertices.end());

        auto edgeOffset = [&](std::size_t u, std::size_t v, const Vector3& nu, const Vector3& nv) -> Vector3 {
            const Vector3 d = vertices[v] - vertices[u];
            return nv * Vector3::dotProduct(d, nv) - nu * Vector3::dotProduct(d, nu);
        };

        // Shared edge interior vertices: computed once per undirected edge so
        // adjacent triangles share identical indices and coordinates.
        for (const EdgeRecord& edge : edges) {
            const Vector3& p0 = vertices[edge.firstVertex];
            const Vector3& p1 = vertices[edge.secondVertex];
            Vector3 e01;
            if (!edge.sharp) {
                Vector3 n0 = cornerNormalOfVertex(triangles, resolvedNormals, edge.firstFace, edge.firstVertex);
                Vector3 n1 = cornerNormalOfVertex(triangles, resolvedNormals, edge.firstFace, edge.secondVertex);
                if (2 == edge.faceCount) {
                    const Vector3 n0b = cornerNormalOfVertex(triangles, resolvedNormals, edge.secondFace, edge.firstVertex);
                    const Vector3 n1b = cornerNormalOfVertex(triangles, resolvedNormals, edge.secondFace, edge.secondVertex);
                    const Vector3 avg0 = safeNormalized(n0 + n0b);
                    const Vector3 avg1 = safeNormalized(n1 + n1b);
                    if (avg0.lengthSquared() > 0.0)
                        n0 = avg0;
                    if (avg1.lengthSquared() > 0.0)
                        n1 = avg1;
                }
                e01 = edgeOffset(edge.firstVertex, edge.secondVertex, n0, n1);
            }
            for (std::size_t k = 1; k < n; ++k) {
                const double t = double(k) / double(n);
                const Vector3 linear = p0 * (1.0 - t) + p1 * t;
                Vector3 pos = linear;
                if (!edge.sharp) {
                    pos = linear + e01 * (kPhongShapeFactor * (1.0 - t) * t);
                    if (!isFiniteVec3(pos))
                        pos = linear;
                }
                refinedVertices.push_back(pos);
            }
        }

        std::vector<std::vector<std::size_t>> refinedTriangles;
        refinedTriangles.reserve(faceCount * n * n);
        std::vector<int> refinedMaterials;
        if (nullptr != faceMaterialIds)
            refinedMaterials.reserve(faceCount * n * n);

        const std::size_t gridStride = n + 1;
        std::vector<std::size_t> grid(gridStride * gridStride, noIndex);
        for (std::size_t face = 0; face < faceCount; ++face) {
            const auto& tri = triangles[face];
            const std::size_t v0 = tri[0];
            const std::size_t v1 = tri[1];
            const std::size_t v2 = tri[2];
            const std::size_t eIdx01 = cornerEdge[face * 3 + 0];
            const std::size_t eIdx12 = cornerEdge[face * 3 + 1];
            const std::size_t eIdx20 = cornerEdge[face * 3 + 2];
            const double s01 = edges[eIdx01].sharp ? 0.0 : 1.0;
            const double s12 = edges[eIdx12].sharp ? 0.0 : 1.0;
            const double s20 = edges[eIdx20].sharp ? 0.0 : 1.0;
            const Vector3& p0 = vertices[v0];
            const Vector3& p1 = vertices[v1];
            const Vector3& p2 = vertices[v2];
            const Vector3 e01 = s01 > 0.0 ? edgeOffset(v0, v1, resolvedNormals[face * 3 + 0], resolvedNormals[face * 3 + 1]) : Vector3();
            const Vector3 e12 = s12 > 0.0 ? edgeOffset(v1, v2, resolvedNormals[face * 3 + 1], resolvedNormals[face * 3 + 2]) : Vector3();
            const Vector3 e20 = s20 > 0.0 ? edgeOffset(v2, v0, resolvedNormals[face * 3 + 2], resolvedNormals[face * 3 + 0]) : Vector3();

            grid[0 * gridStride + 0] = v0;
            grid[n * gridStride + 0] = v1;
            grid[0 * gridStride + n] = v2;
            for (std::size_t k = 1; k < n; ++k) {
                const std::size_t k01 = (edges[eIdx01].firstVertex == v0) ? (k - 1) : (n - k - 1);
                grid[k * gridStride + 0] = vertexCount + eIdx01 * edgeInteriorCount + k01;

                const std::size_t k12 = (edges[eIdx12].firstVertex == v1) ? (k - 1) : (n - k - 1);
                grid[(n - k) * gridStride + k] = vertexCount + eIdx12 * edgeInteriorCount + k12;

                const std::size_t k20 = (edges[eIdx20].firstVertex == v2) ? (n - k - 1) : (k - 1);
                grid[0 * gridStride + k] = vertexCount + eIdx20 * edgeInteriorCount + k20;
            }
            for (std::size_t i = 1; i < n; ++i) {
                for (std::size_t j = 1; i + j < n; ++j) {
                    const double b0 = double(n - i - j) / double(n);
                    const double b1 = double(i) / double(n);
                    const double b2 = double(j) / double(n);
                    const Vector3 linear = p0 * b0 + p1 * b1 + p2 * b2;
                    Vector3 pos = linear + (e01 * (s01 * b0 * b1) + e12 * (s12 * b1 * b2) + e20 * (s20 * b2 * b0)) * kPhongShapeFactor;
                    if (!isFiniteVec3(pos))
                        pos = linear;
                    grid[i * gridStride + j] = refinedVertices.size();
                    refinedVertices.push_back(pos);
                }
            }
            for (std::size_t i = 0; i < n; ++i) {
                for (std::size_t j = 0; i + j < n; ++j) {
                    const std::size_t a = grid[i * gridStride + j];
                    const std::size_t b = grid[(i + 1) * gridStride + j];
                    const std::size_t c = grid[i * gridStride + (j + 1)];
                    refinedTriangles.push_back({ a, b, c });
                    if (i + j + 1 < n) {
                        const std::size_t d = grid[(i + 1) * gridStride + (j + 1)];
                        refinedTriangles.push_back({ b, d, c });
                    }
                }
            }
            if (nullptr != faceMaterialIds) {
                const int mat = (*faceMaterialIds)[face];
                for (std::size_t t = 0; t < n * n; ++t)
                    refinedMaterials.push_back(mat);
            }
        }

        vertices = std::move(refinedVertices);
        triangles = std::move(refinedTriangles);
        if (nullptr != faceMaterialIds)
            *faceMaterialIds = std::move(refinedMaterials);
    }

} // namespace

bool MeshSubdivision::subdivide(const Target& target,
    const Options& options,
    Stats* stats)
{
    Stats result;
    result.mode = options.mode;
    if (nullptr == target.vertices || nullptr == target.triangles) {
        if (nullptr != stats)
            *stats = result;
        return false;
    }
    const std::vector<Vector3>& inputVertices = *target.vertices;
    const std::vector<std::vector<std::size_t>>& inputTriangles = *target.triangles;
    const std::vector<int>* inputMaterials = (nullptr != target.faceMaterialIds && !target.faceMaterialIds->empty())
        ? target.faceMaterialIds
        : nullptr;
    const std::size_t inputCount = inputTriangles.size();
    if (nullptr != stats)
        *stats = result;

    if (inputTriangles.empty() || inputVertices.empty())
        return false;
    if (inputVertices.size() > (std::size_t)std::numeric_limits<std::uint32_t>::max())
        return false; // the edge table keys on 32 bit indices
    if (nullptr != inputMaterials && inputMaterials->size() != inputTriangles.size())
        return false;
    for (const std::vector<std::size_t>& triangle : inputTriangles) {
        if (3 != triangle.size())
            return false; // a polygon here would need a different scheme
        for (const std::size_t index : triangle) {
            if (index >= inputVertices.size() || !isFiniteVec3(inputVertices[index]))
                return false;
        }
    }

    const bool hasInputCornerNormals = nullptr != target.cornerNormals
        && target.cornerNormals->size() == inputTriangles.size() * 3;
    std::vector<std::vector<std::size_t>> workTriangles;
    workTriangles.reserve(inputTriangles.size());
    std::vector<int> workMaterials;
    if (nullptr != inputMaterials)
        workMaterials.reserve(inputTriangles.size());
    std::vector<Vector3> workCornerNormals;
    if (hasInputCornerNormals)
        workCornerNormals.reserve(inputTriangles.size() * 3);

    std::size_t filteredTriangles = 0;
    for (std::size_t face = 0; face < inputTriangles.size(); ++face) {
        const auto& tri = inputTriangles[face];
        const std::size_t a = tri[0];
        const std::size_t b = tri[1];
        const std::size_t c = tri[2];
        if (a == b || b == c || c == a || isDegenerateTriangle(inputVertices[a], inputVertices[b], inputVertices[c])) {
            ++filteredTriangles;
            continue;
        }
        workTriangles.push_back(tri);
        if (nullptr != inputMaterials)
            workMaterials.push_back((*inputMaterials)[face]);
        if (hasInputCornerNormals) {
            workCornerNormals.push_back((*target.cornerNormals)[face * 3 + 0]);
            workCornerNormals.push_back((*target.cornerNormals)[face * 3 + 1]);
            workCornerNormals.push_back((*target.cornerNormals)[face * 3 + 2]);
        }
    }
    result.filteredTriangles = filteredTriangles;
    if (workTriangles.empty()) {
        if (nullptr != stats)
            *stats = result;
        return false;
    }

    int levels = std::min(options.maximumLevels, levelLimit);
    if (levels <= 0)
        return false;
    // A level count that the density gap does not justify would refine a mesh
    // that is already dense enough: the pass fills a gap, it does not add detail.
    if (options.targetTriangles > 0) {
        if (workTriangles.size() >= options.targetTriangles)
            return false;
        int chosen = levels;
        for (int level = 1; level <= levels; ++level) {
            if (growTriangles(workTriangles.size(), level) >= options.targetTriangles) {
                chosen = level;
                break;
            }
        }
        levels = chosen;
    }
    while (levels > 0 && growTriangles(workTriangles.size(), levels) > maxSubdivisionTriangles) {
        --levels;
        result.limitedByBudget = true;
    }
    if (result.limitedByBudget && 0 == levels) {
        result.islandsCapped = 1;
        if (nullptr != stats)
            *stats = result;
        return false;
    }
    if (result.limitedByBudget)
        result.islandsCapped = 1;

    const double featureRadians = std::clamp(options.featureDegrees, 0.0, 180.0) * (std::numbers::pi / 180.0);
    std::vector<Vector3> workVertices = inputVertices;
    std::size_t creaseEdges = 0;
    std::size_t bowtieVertices = 0;
    if (UpsampleMode::Phong == options.mode) {
        refinePhong(workVertices, workTriangles,
            nullptr != inputMaterials ? &workMaterials : nullptr,
            target.vertexNormals,
            hasInputCornerNormals ? &workCornerNormals : nullptr,
            featureRadians, levels, &creaseEdges, &bowtieVertices);
    } else {
        // Empty on the first round, so that round derives the classification from the
        // geometry the caller gave us; filled in afterwards and inherited by every
        // round that follows.
        CornerTags cornerTags;
        for (int level = 0; level < levels; ++level) {
            std::size_t roundBowties = 0;
            refineOnce(workVertices, workTriangles,
                nullptr != inputMaterials ? &workMaterials : nullptr,
                featureRadians, cornerTags, &creaseEdges,
                0 == level ? &roundBowties : nullptr);
            if (0 == level)
                bowtieVertices = roundBowties;
        }
    }

    *target.vertices = std::move(workVertices);
    *target.triangles = std::move(workTriangles);
    if (nullptr != target.faceMaterialIds && !target.faceMaterialIds->empty())
        *target.faceMaterialIds = std::move(workMaterials);

    result.islandsSubdivided = 1;
    result.levels = levels;
    result.trianglesBefore = inputCount;
    result.trianglesAfter = target.triangles->size();
    result.creaseEdges = creaseEdges;
    result.bowtieVertices = bowtieVertices;
    if (nullptr != stats)
        *stats = result;
    return true;
}

}
