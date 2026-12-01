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
#ifndef AUTO_REMESHER_SKINTRANSFER_H
#define AUTO_REMESHER_SKINTRANSFER_H
#include <AutoRemesher/MotionGuidance>
#include <AutoRemesher/Vector3>
#include <array>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace AutoRemesher {

struct SkinTransferIndex;

// Transfers the skin of the source surface onto the remeshed quad mesh.
//
// A closest-triangle query alone is not enough on a character: the inside of a
// sleeve is centimetres from the arm it covers, and two adjacent fingers touch
// along their whole length.  A candidate triangle is therefore accepted only
// when its normal agrees with the target vertex normal (default 75 degrees) and,
// when both channels are available, when its material slot matches.  A vertex
// with no accepted candidate falls back to the plain nearest triangle, which is
// recorded in the statistics rather than hidden.
//
// The result is always a legal skin: up to four influences per vertex, each
// joint index in range, no NaN, no negative weight, and a sum of exactly 1
// within 1e-12.  A vertex that cannot be given any weight makes the whole
// transfer fail (valid == false) instead of writing a half-bound mesh.
struct SkinTransferOptions {
    // cos(75 degrees): a candidate face whose normal points more than 75 degrees
    // away from the target normal is rejected.
    double normalCosine = 0.25881904510252074;
    bool requireSameMaterial = true;
    // One light Laplacian pass over the target mesh, protected by the normal
    // gate, removes the sawtooth a per-vertex nearest-face lookup leaves at a
    // joint.  Off by default: it is a look decision, not a correctness one.
    bool smoothOneRing = false;
    int smoothingIterations = 1;
};

struct SkinTransferStats {
    size_t outputVertices = 0;
    size_t matched = 0;
    size_t fallback = 0;
    size_t normalRejected = 0;
    size_t materialRejected = 0;
    size_t unmatched = 0;
    double maximumNormalizationError = 0.0;
    size_t maximumInfluenceCount = 0;
};

struct VertexSourceHit {
    size_t triangle = static_cast<size_t>(-1);
    double barycentric[3] = { 0.0, 0.0, 0.0 };
};

struct SkinTransferResult {
    std::vector<std::array<int, 4>> joints;
    std::vector<std::array<double, 4>> weights;
    std::vector<VertexSourceHit> sourceHits;
    SkinTransferStats stats;
    bool valid = false;
};

class SkinTransfer {
public:
    // Build a reusable spatial grid over the source triangle soup once so
    // multiple targets (e.g. LOD levels) can query it without rebuilding.
    static std::shared_ptr<const SkinTransferIndex> buildIndex(
        const std::vector<Vector3>& sourceVertices,
        const std::vector<std::vector<size_t>>& sourceTriangles);

    // sourceFaceMaterials and targetVertexMaterials are optional (-1 means
    // unknown).  targetFaces is needed only for smoothing; targetNormals must
    // have one entry per target vertex.
    static SkinTransferResult transfer(
        const std::vector<Vector3>& sourceVertices,
        const std::vector<std::vector<size_t>>& sourceTriangles,
        const std::vector<int>* sourceFaceMaterials,
        const SkinningData& sourceSkin,
        const std::vector<Vector3>& targetVertices,
        const std::vector<Vector3>& targetNormals,
        const std::vector<std::vector<size_t>>* targetFaces,
        const std::vector<int>* targetVertexMaterials,
        const SkinTransferOptions& options,
        const SkinTransferIndex* prebuiltIndex = nullptr);

    // Compute per-target-vertex closest-triangle barycentric mapping using the
    // same normal/material-gated spatial query without requiring skinning data.
    static std::vector<VertexSourceHit> mapVertices(
        const std::vector<Vector3>& sourceVertices,
        const std::vector<std::vector<size_t>>& sourceTriangles,
        const std::vector<int>* sourceFaceMaterials,
        const std::vector<Vector3>& targetVertices,
        const std::vector<Vector3>& targetNormals,
        const std::vector<int>* targetVertexMaterials,
        const SkinTransferOptions& options,
        const SkinTransferIndex* prebuiltIndex = nullptr);
};

// Bone pairs for a mirrored rig, as local joint indices.  Names win when they
// follow a Left/Right, .L/.R or _L/_R convention; otherwise the bind-pose joint
// positions are paired about the plane.  Unpaired joints are absent from the
// result.  Both output vectors are sorted by the left index.
void buildMirrorJointPairs(const std::vector<std::string>& jointNames,
    const std::vector<Vector3>& jointPositions,
    int symmetryAxis,
    double plane,
    double tolerance,
    std::vector<std::pair<int, int>>* pairs);

}
#endif
