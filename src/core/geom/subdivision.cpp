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
#include <unordered_map>
#include <utility>
#include <vector>

namespace AutoRemesher {

namespace {

    const std::size_t noIndex = std::numeric_limits<std::size_t>::max();
    // Four rounds is 256 triangles per input triangle; the caller's own ceiling is
    // what actually stops a large mesh, this only keeps the loop count sane.
    const int levelLimit = 4;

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
        for (const auto& term : stencil)
            total += values[term.first] * term.second;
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
        const double cosine = std::cos(2.0 * M_PI / n);
        const double beta = (1.0 / n) * (0.625 - (0.375 + 0.25 * cosine) * (0.375 + 0.25 * cosine));
        stencil.push_back({ vertex, 1.0 - n * beta });
        for (const std::size_t neighbor : ring)
            stencil.push_back({ neighbor, beta });
    }

    // One refinement round.  \p cornerTags is the sharpness inherited from the
    // previous round: empty on the first round (the classification is then derived
    // from the mesh) and replaced by the children's tags on the way out.
    void refineOnce(std::vector<Vector3>& vertices,
        std::vector<std::vector<std::size_t>>& triangles,
        std::vector<int>* faceMaterialIds,
        std::vector<double>* vertexScalars,
        double featureRadians,
        CornerTags& cornerTags,
        std::size_t* creaseEdgeCount)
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
        edges.reserve(faceCount * 3 / 2 + 8);
        std::unordered_map<std::uint64_t, std::size_t> edgeIds;
        edgeIds.reserve(faceCount * 3 / 2 + 8);
        std::vector<std::size_t> cornerEdge(faceCount * 3, noIndex);
        for (std::size_t face = 0; face < faceCount; ++face) {
            const std::vector<std::size_t>& triangle = triangles[face];
            for (std::size_t corner = 0; corner < 3; ++corner) {
                const std::size_t first = triangle[corner];
                const std::size_t second = triangle[(corner + 1) % 3];
                const std::uint64_t key = edgeKey(first, second);
                const auto inserted = edgeIds.insert({ key, edges.size() });
                if (inserted.second) {
                    EdgeRecord record;
                    record.firstVertex = std::min(first, second);
                    record.secondVertex = std::max(first, second);
                    edges.push_back(record);
                }
                EdgeRecord& record = edges[inserted.first->second];
                if (0 == record.faceCount)
                    record.firstFace = face;
                else if (1 == record.faceCount)
                    record.secondFace = face;
                if (record.faceCount < 3)
                    ++record.faceCount;
                cornerEdge[face * 3 + corner] = inserted.first->second;
            }
        }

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

        std::vector<double> refinedScalars;
        if (nullptr != vertexScalars) {
            refinedScalars.resize(vertexCount + edges.size(), 1.0);
            for (std::size_t vertex = 0; vertex < vertexCount; ++vertex)
                refinedScalars[vertex] = blend(*vertexScalars, vertexStencils[vertex]);
            for (std::size_t index = 0; index < edges.size(); ++index)
                refinedScalars[vertexCount + index] = blend(*vertexScalars, edgeStencils[index]);
        }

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
        if (nullptr != vertexScalars)
            *vertexScalars = std::move(refinedScalars);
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

} // namespace

bool MeshSubdivision::subdivide(std::vector<Vector3>& vertices,
    std::vector<std::vector<std::size_t>>& triangles,
    const Options& options,
    std::vector<int>* faceMaterialIds,
    std::vector<double>* vertexScalars,
    Stats* stats)
{
    Stats result;
    result.inputTriangles = triangles.size();
    if (nullptr != stats)
        *stats = result;

    if (triangles.empty() || vertices.empty())
        return false;
    if (vertices.size() > (std::size_t)std::numeric_limits<std::uint32_t>::max())
        return false; // the edge table keys on 32 bit indices
    if (nullptr != faceMaterialIds && faceMaterialIds->size() != triangles.size())
        return false;
    if (nullptr != vertexScalars && vertexScalars->size() != vertices.size())
        return false;
    for (const std::vector<std::size_t>& triangle : triangles) {
        if (3 != triangle.size())
            return false; // a polygon here would need a different scheme
        for (const std::size_t index : triangle) {
            if (index >= vertices.size())
                return false;
        }
    }

    int levels = std::min(options.maximumLevels, levelLimit);
    if (levels <= 0)
        return false;
    // A level count that the density gap does not justify would refine a mesh
    // that is already dense enough: the pass fills a gap, it does not add detail.
    if (options.targetTriangles > 0) {
        if (triangles.size() >= options.targetTriangles)
            return false;
        int chosen = levels;
        for (int level = 1; level <= levels; ++level) {
            if (growTriangles(triangles.size(), level) >= options.targetTriangles) {
                chosen = level;
                break;
            }
        }
        levels = chosen;
    }
    if (options.maximumTriangles > 0) {
        while (levels > 0 && growTriangles(triangles.size(), levels) > options.maximumTriangles) {
            --levels;
            result.limitedByBudget = true;
        }
        if (0 == levels) {
            if (nullptr != stats)
                *stats = result;
            return false;
        }
    }

    const double featureRadians = std::min(180.0, std::max(0.0, options.featureDegrees)) * (M_PI / 180.0);
    std::size_t creaseEdges = 0;
    // Empty on the first round, so that round derives the classification from the
    // geometry the caller gave us; filled in afterwards and inherited by every
    // round that follows.
    CornerTags cornerTags;
    for (int level = 0; level < levels; ++level)
        refineOnce(vertices, triangles, faceMaterialIds, vertexScalars, featureRadians, cornerTags, &creaseEdges);

    result.applied = true;
    result.levels = levels;
    result.outputTriangles = triangles.size();
    result.creaseEdges = creaseEdges;
    if (nullptr != stats)
        *stats = result;
    return true;
}

}
