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
#ifndef AUTO_REMESHER_SINGULARITY_SIMPLIFIER_H
#define AUTO_REMESHER_SINGULARITY_SIMPLIFIER_H

#include <AutoRemesher/SurfaceMesh>
#include <cstddef>
#include <vector>

namespace AutoRemesher {

class SingularitySimplifier {
public:
    SingularitySimplifier(const SurfaceMesh& mesh,
        std::vector<Vector3>* faceField);
    void setMaximumPairDistance(size_t hops) { m_maximumPairDistance = hops; }
    void setSharpEdgeDegrees(double degrees) { m_sharpEdgeDegrees = degrees; }
    void setVertexPenaltyWeights(const std::vector<double>& weights) { m_vertexPenalty = weights; }
    void simplify();
    std::vector<int> vertexCharges() const;
    size_t singularityCount() const;
    size_t singularityCountBefore() const { return m_singularityCountBefore; }
    size_t singularityCountAfter() const { return m_singularityCountAfter; }
    size_t cancelledPairCount() const { return m_cancelledPairCount; }

private:
    const SurfaceMesh& m_mesh;
    std::vector<Vector3>* m_field;
    size_t m_maximumPairDistance = 6, m_maximumRounds = 4, m_regionMargin = 6;
    // #134 relocation band.  A 1-hop move cannot leave a vertex whose whole
    // 1-ring is crowded, and a spiral ring spans far more than one edge, so the
    // search is allowed to carry the charge 3..8 hops before it commits.  These
    // are part of the mechanism, not knobs: nothing outside this file tunes them.
    static constexpr size_t kRelocationMinimumHops = 3, kRelocationMaximumHops = 8;
    static constexpr size_t kRelocationRegionRadius = 3;
    double m_sharpEdgeDegrees = 90.0;
    size_t m_singularityCountBefore = 0, m_singularityCountAfter = 0, m_cancelledPairCount = 0;
    std::vector<double> m_angles, m_connection;
    std::vector<int> m_mismatch;
    std::vector<bool> m_sharpCorner;
    std::vector<Vector3> m_frameU, m_frameV;
    // A vertex charge is the sum of the 90 degree mismatches of the corners
    // around it, modulo 4, or zero when that fan is not closed.  cancelPair
    // asks for the whole charge field several times per candidate pair, and
    // recomputing every vertex each time dominated the simplification, so the
    // fan sum is kept per vertex and updated by the mismatch writes themselves.
    mutable std::vector<int> m_chargeSum;
    mutable std::vector<char> m_chargeClosed;
    void buildChargeSums();
    void writeMismatch(size_t corner, int value);
    std::vector<int> vertexChargesUncached() const;
    // Same values as vertexCharges(), without copying the whole field: the
    // pair loop asks for it several times per candidate.
    const std::vector<int>& chargesCached() const;
    // cancelPair runs once per candidate pair, so every array it walks is kept
    // and reused.  Membership is tracked with per-array generation stamps, which
    // makes clearing O(1) instead of O(faces).
    mutable std::vector<size_t> m_ballDistance;
    mutable std::vector<int> m_ballStampFirst, m_ballStampSecond;
    mutable std::vector<int> m_regionStamp, m_affectedStamp, m_jumpStamp, m_pathStamp;
    mutable std::vector<int> m_jump;
    mutable std::vector<size_t> m_pathPrevious;
    // The faces of the current path are marked through a generation stamp, so
    // pathBetween never memsets a whole-mesh table per candidate pair.
    mutable std::vector<int> m_freeStamp;
    // The ball, region, free-face and affected lists are rebuilt for every
    // candidate, so they live here and are cleared instead of being allocated.
    std::vector<size_t> m_firstBall, m_secondBall, m_region, m_freeFaces, m_affectedVertices;
    std::vector<double> m_savedAngles;
    // Edge vectors of the free faces, built once before the Gauss-Seidel sweep.
    // The *length* is deliberately still taken at the use site: caching the
    // double instead moved the last bit of a few weights, because whether the
    // compiler contracts x * x + y * y + z * z into an FMA depends on the
    // surrounding expression, and the sweep's fixed point is sensitive to that.
    // Caching the Vector3 keeps the per-iteration floating point sequence exactly
    // while removing the repeated corner and position lookups.
    std::vector<Vector3> m_freeFaceEdges;
    // Reused neighbourhood fans.  usable() asks for one per visited vertex, and
    // the pair loops ask for one per seed vertex; ball() only reads its seed list
    // and writes into the fan it builds, so the seed fan can never alias it.
    mutable std::vector<size_t> m_fanScratch;
    std::vector<size_t> m_seedFan;
    mutable std::vector<int> m_chargeCache;
    mutable int m_generation = 0;
    std::vector<double> m_vertexPenalty;
    // The one geometric quantity relocation minimises: for every vertex, the
    // worst angle between the field of an incident face and the dominant edge
    // direction of that vertex's own tangent plane, normalised to [0, 1] by the
    // 45 degrees a quad-symmetric frame can be off by.  A vertex that hosts a
    // face fighting the local flow scores high, so a relocation target is a
    // place where the field already runs along the mesh's own structure.
    // Feature proximity (m_vertexPenalty) and same sign 1-ring co-existence are
    // folded in with max(), i.e. as hard 1s, so the three sources stay one
    // dimensionless number instead of three coefficients to trade off.
    std::vector<Vector3> m_vertexTangentU, m_vertexTangentV;
    std::vector<char> m_vertexFrameReady;
    void buildVertexFrames();
    double vertexInconsistency(size_t vertex, const std::vector<int>& charges) const;
    std::vector<size_t> relocationPath(size_t from, const std::vector<int>& charges) const;
    bool relocateAlongPath(const std::vector<size_t>& path);
    bool relocateOneHop(size_t fromVertex, size_t toVertex);
    // The inconsistency cache is only valid for the field angles it was built
    // from, so every accepted field write bumps the generation.
    mutable std::vector<double> m_inconsistency;
    mutable std::vector<int> m_inconsistencyStamp;
    mutable int m_inconsistencyGeneration = 0;
    // Bounded hop layers used by relocationPath: cost and predecessor of the
    // cheapest path that reaches a vertex in exactly h hops.
    mutable std::vector<double> m_hopCost;
    mutable std::vector<int> m_hopStamp;
    mutable std::vector<size_t> m_hopPrevious;
    mutable std::vector<std::vector<size_t>> m_hopReach;
    void buildFramesAndConnection();
    void updateMismatches(const std::vector<size_t>& faces);
    bool fillFacetsAroundVertex(size_t vertex, std::vector<size_t>& fan) const;
    std::vector<size_t> facetsAroundVertex(size_t vertex) const;
    void buildFreeFaceEdges(const std::vector<size_t>& freeFaces);
    size_t cornerAlongEdge(size_t from, size_t to) const;
    std::vector<size_t> pathBetween(size_t first, size_t second,
        const std::vector<int>& regionStamp, int regionGeneration,
        const std::vector<size_t>& freeFaces) const;
    bool cancelPair(size_t first, size_t second, size_t hops);
};

}
#endif
