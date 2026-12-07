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
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */
#ifndef AUTO_REMESHER_QUAD_EXTRACTOR_REQUAD_INTERNAL_H
#define AUTO_REMESHER_QUAD_EXTRACTOR_REQUAD_INTERNAL_H

// Private to the two translation units that implement the patch
// requadrangulation pass.  QuadExtractor::Impl::RequadState is forward declared
// in quadextractor_impl.h and defined here, so the ten translation units that
// include the extractor header never parse this layout.

#include <algorithm>
#include <axisalignedboundingboxtree.h>
#include <core/extract/quadextractor_impl.h>
#include <core/extract/quadextractor_internal.h>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace AutoRemesher {

using RequadEdge = std::pair<size_t, size_t>;

inline RequadEdge requadEdgeOf(size_t a, size_t b)
{
    return std::make_pair(std::min(a, b), std::max(a, b));
}

// Memo key for the chord search: two arcs of the block loop that differ only in
// where the search started are the same sub-polygon.
inline uint64_t requadPolygonKey(const std::vector<size_t>& polygon)
{
    uint64_t hash = 1469598103934665603ull;
    for (const size_t vertex : polygon) {
        hash ^= (uint64_t)vertex + 0x9e3779b97f4a7c15ull;
        hash *= 1099511628211ull;
        hash ^= hash >> 29;
    }
    hash ^= (uint64_t)polygon.size();
    return hash;
}

namespace requad_detail {

    // A quad that fails any geometric test is refused with a cost no real quad can
    // reach
    constexpr double kInvalidCost = 1e18;
    // How far a patch quad may lean before it is refused.  The projection pass that
    // follows pulls the new quads onto the source surface, so a patch quad may be
    // less flat than a face the extractor created from scratch.  These numbers were
    // tuned by the sweeps that introduced this pass; they are constants now instead
    // of AR_PATCH_* environment knobs, which existed so the sweep could be rerun
    // without a rebuild and have no caller left.
    constexpr double kPlanarityLimit = 0.5;
    constexpr double kSineLimit = 0.05;
    // Interior-vertex-assisted quadrangulation: put a new point in the middle of a
    // patch polygon and fan len/2 quads around it, instead of spanning the polygon
    // with chords.  Chords are what made the boundary-only version fail: they have
    // to cross the curved middle of the patch (poor planarity) and they can coincide
    // with an edge that survives outside the patch (non-manifold).
    constexpr bool kFanEnabled = true;
    // A fan centre of valence four costs nothing, valence three or five is a new
    // singularity: (len/2 - 4)^2 is what the re-pairing energy uses as well.
    // A centre fan with more than six corners makes a valence 6+ centre, which is a
    // worse defect than the pentagon it removed, so large polygons have to be split
    // by a chord first
    constexpr size_t kFanMaxCorners = 12;
    constexpr double kFanValenceWeight = 0.5;
    // How much reflex a patch quad may have.  Patch boundaries follow the mesh
    // structure, not a nice curve, so demanding strict convexity of every resulting
    // quad rejects most patches.  The projection pass relaxes a mild reflex corner
    // afterwards; a deep fold stays refused.
    constexpr double kReflexAllowance = 0.8;
    // A patch replacement must not leave a boundary vertex with fewer edges than
    // this
    constexpr size_t kMinimumVertexValence = 3;
    // Keeps the old behaviour of rebuilding the whole edge index after every
    // applied patch.  The incremental path is exact by construction, but this
    // switch exists so the two can be compared bit for bit
    constexpr bool kRebuildIndexPerPatch = false;
    // A patch is grown by whole faces; past these sizes the quadrangulation search
    // costs more than the pentagon is worth
    constexpr size_t kMaximumPatchFaces = 20;
    constexpr size_t kMaximumBoundaryCorners = 22;

} // namespace requad_detail

// Everything the phases of requadrangulateNonQuadPatches() share.  One instance
// lives for the whole call; the counters are the ones the trace line reports.
struct QuadExtractor::Impl::RequadState {
    size_t maximumPatches = 0;
    bool trace = false;
    double creaseCos = 0.0;
    double meanEdge = 0.0;
    AxisAlignedBoudingBoxTree* tree = nullptr;

    // Edges the patch boundary owns.  A quadrangulation may use those, and it may
    // introduce new diagonals, but it must never reuse an edge that already exists
    // somewhere else: that edge would gain a third owner and turn non-manifold.
    std::unordered_set<RequadEdge, detail::CleanupEdgeHash> patchBoundaryEdges;
    // Edges that live entirely inside the patch.  They disappear with the patch
    // faces, so a quadrangulation may recreate them freely
    std::unordered_set<RequadEdge, detail::CleanupEdgeHash> patchInteriorEdges;
    // Every edge of the patch faces, used to tell whether a boundary vertex keeps
    // enough of its edges to stay a proper mesh vertex
    std::unordered_set<RequadEdge, detail::CleanupEdgeHash> patchEdgeSet;
    // Edge to owning face index; rebuilt after every applied patch
    std::unordered_map<RequadEdge, std::vector<size_t>, detail::CleanupEdgeHash> edgeFaces;

    // Which geometric test refuses a candidate quad, counted for the report
    size_t rejectDuplicate = 0;
    size_t rejectEdge = 0;
    size_t rejectNormal = 0;
    size_t rejectReflex = 0;
    size_t rejectSine = 0;
    size_t rejectPlanarity = 0;

    std::vector<size_t> vertexValence;
    std::vector<std::vector<size_t>> vertexFaces;

    std::vector<size_t> patchFaces;
    std::vector<size_t> grownFaces;
    std::vector<char> inPatch;
    std::vector<size_t> boundaryLoop;
    std::vector<size_t> touchedVertices;

    size_t applied = 0;
    size_t attempts = 0;
    size_t oddBoundary = 0;
    size_t geometryRejected = 0;
    size_t valenceRejected = 0;
    size_t convexLoops = 0;
    size_t concaveGrowth = 0;

    // Concave corners of the projected boundary, worst first, and the union of
    // those with the boundary vertices that cannot afford to lose a valence
    std::vector<std::pair<double, size_t>> reflexCorners;
    std::vector<std::pair<double, size_t>> problemCorners;

    // One grow iteration
    std::unordered_map<size_t, size_t> next;
    bool loopValid = true;
    std::unordered_map<uint64_t, std::pair<double, std::vector<std::vector<size_t>>>>
        polygonMemo;
    std::vector<std::vector<size_t>> bestQuads;
    double bestTotal = 0.0;
    size_t vertexCountBefore = 0;
};

} // namespace AutoRemesher

#endif
