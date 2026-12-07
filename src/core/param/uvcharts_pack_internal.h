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

// Structures and stage entry points shared by the uv chart packer's two
// translation units.  uvcharts_pack.cpp keeps the input validation, the chart
// grouping and the orchestration of the attempt loop; uvcharts_pack_stages.cpp
// keeps the machinery one attempt runs (boxes, shelf packing, the apply, the
// measurement, the repairs).  Nothing here is part of the public UvCharts
// contract - uvcharts_internal.h stays the small header the other chart
// translation units include.
#ifndef AUTO_REMESHER_UV_CHARTS_PACK_INTERNAL_H
#define AUTO_REMESHER_UV_CHARTS_PACK_INTERNAL_H

#include <AutoRemesher/UvCharts>
#include <core/param/uvcharts_internal.h>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace AutoRemesher::detail {

// One entry per (undirected edge, owning corner), keyed by min << 32 | max.  A
// packed uint64_t key in a flat array carries the same information as the
// std::map<pair, vector<pair>> this replaced; the sort that orders it is stable
// so the per-key owner list keeps the ascending face order the map's push_back
// produced.
using UvEdgeOwner = std::pair<uint64_t, std::pair<size_t, size_t>>;
using UvEdgeOwnerArray = std::vector<UvEdgeOwner>;
using UvEdgeOwnerRange = std::pair<UvEdgeOwnerArray::const_iterator, UvEdgeOwnerArray::const_iterator>;

struct UvEdgeTable {
    UvEdgeOwnerArray owners;

    // End of the run of equal packed keys that starts at begin.
    size_t endOfKey(size_t begin) const;
    // The [first, last) slice of owners that shares one undirected edge.
    UvEdgeOwnerRange ownersOfEdge(size_t first, size_t second) const;
};

UvEdgeTable buildUvEdgeTable(const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs);

// The chart partition the packer works on, plus the per-face translation that
// brings every face into its chart's frame.
struct UvChartGrouping {
    std::vector<size_t> chartOfFace;
    std::vector<Vector2> offsetOfFace;
    size_t chartCount = 0;
};

UvChartGrouping groupUvChartsByTranslation(const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const UvEdgeTable& edges,
    const std::vector<int>* inputChartOfFace,
    size_t maxChartFaces, double tolerance);

// Chart id -> the faces in it, in ascending face order.
void rebuildChartFaceLists(const std::vector<size_t>& chartOfFace, size_t chartCount,
    size_t faceCount, std::vector<std::vector<size_t>>* chartFaces);

// Average the corner UVs of every (chart, vertex) and write them back, so two
// faces of one chart agree exactly along the edge they share.  Returns how many
// (chart, vertex) pairs had more than one corner.
size_t weldChartCorners(const std::vector<std::vector<size_t>>& faces,
    std::vector<std::vector<Vector2>>* faceUvs,
    const std::vector<std::vector<size_t>>& chartFaces,
    const std::vector<Vector2>& offsetOfFace);

struct UvChartBox {
    double minU = 0.0;
    double maxU = 0.0;
    double minV = 0.0;
    double maxV = 0.0;
    bool valid = false;
    double width() const { return maxU - minU; }
    double height() const { return maxV - minV; }
};

std::vector<UvChartBox> computeChartBoxes(const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<size_t>& chartOfFace,
    const std::vector<Vector2>& offsetOfFace,
    size_t chartCount);

// One attempt's placement: the boxes it measured, which of them it turned a
// quarter turn, where each landed, and the scale that fits the used box into
// [border, 1 - border].
struct UvShelfLayout {
    std::vector<UvChartBox> boxes;
    std::vector<char> rotated;
    std::vector<Vector2> chartOffset;
    double scale = 1.0;
    double usedWidth = 0.0;
    double usedHeight = 0.0;
    double totalArea = 0.0;
    double border = 0.0;
    double layoutGap = 0.0;
    size_t packedItems = 0;
    size_t chartBoxes = 0;
    // The attempt cannot place anything: no chart had a usable box.
    bool noUsableBox = false;
};

UvShelfLayout packChartBoxes(std::vector<UvChartBox> boxes,
    double margin, double paddingPixels, size_t bakeResolution);

void applyShelfLayout(const std::vector<std::vector<size_t>>& faces,
    std::vector<std::vector<Vector2>>* faceUvs,
    const std::vector<size_t>& chartOfFace,
    const std::vector<Vector2>& offsetOfFace,
    const UvShelfLayout& layout);

// What one attempt measured, in the terms the best-layout ranking compares.
struct UvLayoutNumbers {
    double overlapPct = 0.0;
    size_t seams = 0;
    double seamsPer1kFaces = 0.0;
    int attempts = 1;
    size_t packedItems = 0;
    size_t chartBoxes = 0;
    size_t chartCount = 0;
    size_t splitCharts = 0;
    size_t splitPieces = 0;
    size_t splitFaces = 0;
    double scale = 1.0;
    double usedWidth = 0.0;
    double usedHeight = 0.0;
    double totalArea = 0.0;
};

// The best layout seen so far, kept whole: a repair pass can make the next
// attempt worse, and returning the worst attempt of a loop that tried six of
// them is how "repairs 40" ends up shipping a layout that "repairs 6" beat.
struct UvBestLayout {
    bool valid = false;
    double overlap = 0.0;
    size_t seams = 0;
    double seamsPer1k = 0.0;
    int attempts = 1;
    size_t packedItems = 0;
    size_t chartBoxes = 0;
    size_t chartCount = 0;
    size_t splitCharts = 0;
    size_t splitPieces = 0;
    size_t splitFaces = 0;
    double scale = 1.0;
    double fillRatio = 0.0;
    double usedWidth = 0.0;
    double usedHeight = 0.0;
    double totalArea = 0.0;
    std::vector<std::vector<Vector2>> uvs;
    std::vector<size_t> chartOfFace;
    std::vector<Vector2> offsetOfFace;
};

// R21: the seam budget is the hard constraint and the overlap target is the soft
// one, in that order.  A layout inside the budget always outranks one outside
// it; two of the same kind are compared on overlap, or - when nothing is in
// budget - on the cheaper cut first and overlap only to break the tie.
bool isLayoutBetter(const UvBestLayout& best, size_t faceCount, const UvLayoutNumbers& current);

// Adopt the best layout the attempt loop measured: the loop mutates
// chartOfFace/offsetOfFace as it repairs, so the arrays that describe the
// returned UVs have to be restored together with the numbers.  Returns whether
// anything was restored.
bool restoreBestLayout(const UvBestLayout& best, UvLayoutNumbers* carry,
    std::vector<std::vector<Vector2>>* faceUvs,
    std::vector<size_t>* chartOfFace,
    std::vector<Vector2>* offsetOfFace);

void rememberLayout(UvBestLayout* best, const UvLayoutNumbers& current,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<size_t>& chartOfFace,
    const std::vector<Vector2>& offsetOfFace);

// The repair one attempt runs after it was measured: cut the charts that overlap
// themselves first (cheapest, and the pass that reaches a low overlap), then
// split the faces that still fight over someone else's texels, and stop before
// either would cross the seam budget.  Returns true when the next attempt should
// run, false when the loop is done.
bool repairOverlappedLayout(const std::vector<std::vector<size_t>>& faces,
    const LayoutOverlap& lastOverlap,
    const std::vector<std::vector<size_t>>& chartFaces,
    std::vector<size_t>* chartOfFace,
    std::vector<Vector2>* offsetOfFace,
    size_t* chartCount,
    size_t* splitCharts,
    size_t* splitPieces,
    size_t* splitFaces,
    double currentSeams,
    bool splitSelfOverlap,
    bool* budgetStopped);

// The per-vertex channel: first corner wins, never an average.
void applyVertexUvChannel(const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    std::vector<Vector2>* vertexUvs);

// The last weld, on the layout that is about to be returned: one UV per
// (chart, vertex) over the whole mesh, no per-face offset.
void weldFinalLayoutCorners(const std::vector<std::vector<size_t>>& faces,
    std::vector<std::vector<Vector2>>* faceUvs,
    const std::vector<size_t>& chartOfFace);

// Reflect the folded corner of a quad across its own diagonal and re-fit the four
// corners into the box the packer gave the face, spending the seam budget in face
// order and counting the faces it did not get to.
void repairFoldedFaces(const std::vector<std::vector<size_t>>& faces,
    std::vector<std::vector<Vector2>>* faceUvs,
    const UvEdgeTable& edges,
    size_t* foldedFacesRepaired,
    size_t* foldedFacesDeferred);

// Re-measure the returned layout and describe where its residual overlap lives,
// per chart and intra/cross split, so the report never states an overlap and a
// cause that came from two different measurements.
void measureFinalOverlapAttribution(const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<size_t>& chartOfFace,
    UvPackResult* result,
    double* overlapPct);

// With --uv-pack-by-material every slot fills [0, 1]^2 independently.
UvPackResult packUvChartsByMaterial(const std::vector<std::vector<size_t>>& faces,
    std::vector<std::vector<Vector2>>* faceUvs,
    std::vector<Vector2>* vertexUvs,
    double margin, size_t maxChartFaces, int repairAttempts,
    bool splitSelfOverlap, double overlapTarget,
    const std::vector<int>* inputChartOfFace,
    double paddingPixels, size_t bakeResolution,
    const std::vector<int>* faceMaterialIds);

} // namespace AutoRemesher::detail

#endif
