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

// Appearance uv layout, part 2: the packer.
//
// packUvCharts() places one box per chart into the unit square, repairs what the
// placement cannot fix (charts that fold onto themselves are split, faces that
// still fight over a texel are cut away), and reports what it took.  The
// coverage grid and the topology measurement it calls are in uvcharts_internal.h.

#include <AutoRemesher/UvCharts>
#include <algorithm>
#include <cmath>
#include <core/param/uvcharts_internal.h>
#include <cstdint>
#include <limits>
#include <map>
#include <numeric>
#include <utility>
#include <vector>

namespace AutoRemesher {

UvPackResult packUvCharts(const std::vector<std::vector<size_t>>& faces,
    std::vector<std::vector<Vector2>>* faceUvs,
    std::vector<Vector2>* vertexUvs,
    double margin, size_t maxChartFaces, int repairAttempts,
    bool splitSelfOverlap, double overlapTarget,
    const std::vector<int>* inputChartOfFace,
    double paddingPixels, size_t bakeResolution,
    const std::vector<int>* faceMaterialIds, bool packByMaterial)
{
    UvPackResult result;
    if (nullptr == faceUvs) {
        result.skipReason = "no face-uv array";
        return result;
    }
    if (faces.empty()) {
        result.skipReason = "no faces";
        return result;
    }
    if (faceUvs->size() != faces.size()) {
        result.skipReason = "face-uv count does not match the face count";
        return result;
    }

    if (packByMaterial && nullptr != faceMaterialIds && faceMaterialIds->size() == faces.size()) {
        std::vector<int> materials(*faceMaterialIds);
        std::sort(materials.begin(), materials.end());
        materials.erase(std::unique(materials.begin(), materials.end()), materials.end());
        UvPackResult aggregate;
        aggregate.ok = true;
        aggregate.fillRatio = 1.0;
        double worstOverlap = 0.0;
        bool haveGroup = false;
        bool allOk = true;
        std::string firstSkip;
        for (const int material : materials) {
            std::vector<std::vector<size_t>> subFaces;
            std::vector<std::vector<Vector2>> subUvs;
            // The chart partition the unwrapper produced travels with the faces:
            // without it a sub-pack has to re-derive charts from the UV
            // coordinates, which merges (or splits) what the unwrap decided.
            std::vector<int> subCharts;
            subFaces.reserve(faces.size());
            subUvs.reserve(faces.size());
            for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
                if ((*faceMaterialIds)[faceIndex] != material)
                    continue;
                subFaces.push_back(faces[faceIndex]);
                subUvs.push_back((*faceUvs)[faceIndex]);
                if (nullptr != inputChartOfFace && inputChartOfFace->size() == faces.size())
                    subCharts.push_back((*inputChartOfFace)[faceIndex]);
            }
            if (subFaces.empty())
                continue;
            haveGroup = true;
            const std::vector<int>* subChartInput = (nullptr != inputChartOfFace
                                                        && subCharts.size() == subFaces.size())
                ? &subCharts
                : nullptr;
            UvPackResult sub = packUvCharts(subFaces, &subUvs, nullptr, margin,
                maxChartFaces, repairAttempts, splitSelfOverlap, overlapTarget,
                subChartInput, paddingPixels, bakeResolution, nullptr, false);
            size_t cursor = 0;
            for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
                if ((*faceMaterialIds)[faceIndex] != material)
                    continue;
                (*faceUvs)[faceIndex] = subUvs[cursor++];
            }
            aggregate.chartCount += sub.chartCount;
            aggregate.packedCharts += sub.packedCharts;
            aggregate.splitCharts += sub.splitCharts;
            aggregate.repairsSpent += sub.repairsSpent;
            aggregate.weldedVertices += sub.weldedVertices;
            aggregate.attempts = std::max(aggregate.attempts, sub.attempts);
            worstOverlap = std::max(worstOverlap, sub.overlapPct);
            if (sub.fillRatio > 0.0)
                aggregate.fillRatio = std::min(aggregate.fillRatio, sub.fillRatio);
            if (!sub.ok) {
                allOk = false;
                if (firstSkip.empty())
                    firstSkip = sub.skipReason;
            }
        }
        if (!haveGroup) {
            result.skipReason = "no face carried a material slot to pack by";
            return result;
        }
        // One vertex can belong to several material atlases, so the per-vertex
        // channel has no single correct value.  Callers use the corner channel.
        if (nullptr != vertexUvs)
            vertexUvs->clear();
        aggregate.overlapPct = worstOverlap;
        aggregate.overlapAfter = worstOverlap;
        aggregate.ok = allOk;
        if (!allOk)
            aggregate.skipReason = firstSkip;
        return aggregate;
    }

    // The two channels are compared on shared edges, so the tolerance has to be
    // relative to the layout: a cover unit is one quad, and 1e-4 of the whole
    // layout is far below a corner and far above the last-bit noise of two
    // triangles that computed the same intersection point.
    double minU = 0.0;
    double maxU = 0.0;
    double minV = 0.0;
    double maxV = 0.0;
    bool haveUv = false;
    for (const auto& cornerUvs : *faceUvs) {
        for (const auto& uv : cornerUvs) {
            if (!std::isfinite(uv.x()) || !std::isfinite(uv.y())) {
                result.skipReason = "a corner uv is not finite";
                return result;
            }
            minU = haveUv ? std::min(minU, uv.x()) : uv.x();
            maxU = haveUv ? std::max(maxU, uv.x()) : uv.x();
            minV = haveUv ? std::min(minV, uv.y()) : uv.y();
            maxV = haveUv ? std::max(maxV, uv.y()) : uv.y();
            haveUv = true;
        }
    }
    if (!haveUv) {
        result.skipReason = "the face-uv array is empty";
        return result;
    }
    const double diagonal = Vector2(maxU - minU, maxV - minV).length();
    const double tolerance = std::max(1e-9, 1e-4 * (diagonal > 0.0 ? diagonal : 1.0));

    // One entry per (undirected edge, owning corner), so a shared edge can be
    // compared without a second pass over both faces.  This was a
    // std::map<pair, vector<pair>>: a tree node plus a vector allocation per
    // edge.  A packed uint64_t key in a flat array carries the same information,
    // and std::stable_sort (never tbb::parallel_sort, whose tie order is not
    // specified) keeps the per-key owner list in the ascending face order the
    // map's push_back produced.
    std::vector<std::pair<uint64_t, std::pair<size_t, size_t>>> edgeOwners;
    edgeOwners.reserve(faces.size() * 4);
    size_t packedVertexLimit = 0xffffffffu;
    bool packable = true;
    for (size_t faceIndex = 0; faceIndex < faces.size() && packable; ++faceIndex) {
        const auto& face = faces[faceIndex];
        if (face.size() < 3 || (*faceUvs)[faceIndex].size() != face.size())
            continue;
        for (size_t corner = 0; corner < face.size(); ++corner) {
            const size_t first = face[corner];
            const size_t second = face[(corner + 1) % face.size()];
            if (first > packedVertexLimit || second > packedVertexLimit) {
                packable = false;
                break;
            }
            edgeOwners.push_back({ (uint64_t)std::min(first, second) << 32 | (uint64_t)std::max(first, second),
                std::make_pair(faceIndex, corner) });
        }
    }
    if (!packable)
        edgeOwners.clear();
    std::stable_sort(edgeOwners.begin(), edgeOwners.end(),
        [](const std::pair<uint64_t, std::pair<size_t, size_t>>& lhs,
            const std::pair<uint64_t, std::pair<size_t, size_t>>& rhs) {
            return lhs.first < rhs.first;
        });
    // End of the run of equal packed keys that starts at `begin`.
    const auto nextEdgeKeyEnd = [](const auto& array, size_t begin) {
        size_t end = begin + 1;
        while (end < array.size() && array[end].first == array[begin].first)
            ++end;
        return end;
    };
    // The [begin, end) slice of edgeOwners that shares one undirected edge.
    const auto ownersOfEdge = [&](size_t a, size_t b) {
        const uint64_t key = (uint64_t)std::min(a, b) << 32 | (uint64_t)std::max(a, b);
        const auto first = std::lower_bound(edgeOwners.begin(), edgeOwners.end(), key,
            [](const std::pair<uint64_t, std::pair<size_t, size_t>>& entry, uint64_t value) {
                return entry.first < value;
            });
        auto last = first;
        while (last != edgeOwners.end() && last->first == key)
            ++last;
        return std::make_pair(first, last);
    };

    // Faces are grouped into charts through the UV translation that carries one
    // face's UVs onto its neighbour's.  Corner UVs are per-triangle affine
    // extrapolations of the cover, so neighbours agree only up to a whole cover
    // cell: the translation is an integer vector.  Comparing the UVs directly,
    // without allowing that offset, finds one chart per face - which packs without
    // overlap but leaves a bake with a seam line on every edge.
    // How close two faces have to place their shared edge to count as one chart.
    // A quad's UV edge is one cover cell, so a tenth of a cell is well inside
    // "same chart" and well outside the difference between two charts; the cell is
    // estimated from the median shortest UV edge because the cover scale is not
    // known at this point and a fixed epsilon is wrong in every other unit.
    std::vector<double> shortestEdges;
    shortestEdges.reserve(faces.size());
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const auto& face = faces[faceIndex];
        const auto& cornerUvs = (*faceUvs)[faceIndex];
        if (face.size() < 3 || cornerUvs.size() != face.size())
            continue;
        double shortest = std::numeric_limits<double>::max();
        for (size_t corner = 0; corner < face.size(); ++corner)
            shortest = std::min(shortest, (cornerUvs[(corner + 1) % face.size()] - cornerUvs[corner]).length());
        if (shortest > 0.0 && std::isfinite(shortest))
            shortestEdges.push_back(shortest);
    }
    double cellSize = 0.0;
    if (!shortestEdges.empty()) {
        std::sort(shortestEdges.begin(), shortestEdges.end());
        cellSize = shortestEdges[shortestEdges.size() / 2];
    }
    const double chartTolerance = cellSize > 0.0 ? 0.25 * cellSize : tolerance;
    // Walk the sorted array one key at a time; a key with exactly two owners is
    // the manifold case the map form tested with owners.size() != 2.
    std::vector<std::vector<std::pair<size_t, Vector2>>> neighbours(faces.size());
    for (size_t begin = 0; begin < edgeOwners.size();) {
        const size_t end = nextEdgeKeyEnd(edgeOwners, begin);
        // Every branch below advances through the shared loop tail below, so the
        // body is wrapped in a lambda that returns whether this key was used.
        const bool used = [&]() -> bool {
            if (end - begin != 2)
                return false;
            const auto [firstFace, firstCorner] = edgeOwners[begin].second;
            const auto [secondFace, secondCorner] = edgeOwners[begin + 1].second;
            const auto& firstFaceRef = faces[firstFace];
            const auto& secondFaceRef = faces[secondFace];
            const auto& firstUvs = (*faceUvs)[firstFace];
            const auto& secondUvs = (*faceUvs)[secondFace];
            if (firstUvs.size() != firstFaceRef.size() || secondUvs.size() != secondFaceRef.size())
                return false;
            // A supplied partition wins over the inference below: two faces the
            // unwrapper put in different charts are not neighbours, whatever their
            // UVs look like after the cover wrote them.  The cap and the packing
            // still run, so this only replaces "which faces belong together", never
            // "how many or where".
            if (nullptr != inputChartOfFace && inputChartOfFace->size() == faces.size()
                && (*inputChartOfFace)[firstFace] != (*inputChartOfFace)[secondFace])
                return false;
            // The two faces walk the shared edge in opposite directions.
            const size_t firstNext = (firstCorner + 1) % firstFaceRef.size();
            const size_t secondNext = (secondCorner + 1) % secondFaceRef.size();
            const Vector2 forward = secondUvs[secondNext] - firstUvs[firstCorner];
            const Vector2 backward = secondUvs[secondCorner] - firstUvs[firstNext];
            const Vector2 delta((forward.x() + backward.x()) * 0.5,
                (forward.y() + backward.y()) * 0.5);
            if (delta.length() > chartTolerance)
                return false;
            neighbours[firstFace].push_back(std::make_pair(secondFace, delta));
            neighbours[secondFace].push_back(std::make_pair(firstFace, Vector2(-delta.x(), -delta.y())));
            return true;
        }();
        (void)used;
        begin = end;
    }

    // Breadth-first over the adjacency, accumulating the offset that brings each
    // face into its chart's frame.  Propagation from the chart's seed face keeps a
    // chart's internal cell structure intact instead of flattening it.
    //
    // The tolerance is a quarter of a cover cell: two faces of one chart are one
    // integer translation apart, and the residual left after removing it is the
    // cover's own extrapolation error.  A quarter cell is far below the whole cell
    // that separates two charts, and the weld below removes what is left of the
    // residual, so grouping can be this permissive without merging charts that the
    // solver cut apart.
    std::vector<size_t> chartOfFace(faces.size(), (size_t)-1);
    std::vector<Vector2> offsetOfFace(faces.size());
    size_t chartCount = 0;
    std::vector<size_t> pending;
    for (size_t seed = 0; seed < faces.size(); ++seed) {
        if (chartOfFace[seed] != (size_t)-1)
            continue;
        chartOfFace[seed] = chartCount;
        pending.clear();
        pending.push_back(seed);
        size_t chartFaces = 1;
        while (!pending.empty()) {
            const size_t current = pending.back();
            pending.pop_back();
            // A chart is only as good as its accumulated offset: the per-face UVs
            // inside it agree only up to the cover's own extrapolation error, and
            // that error is what a bake sees as two faces fighting over a texel.
            // Capping the face count caps the accumulated error, at the price of
            // more (smaller) charts.  A cap of 1 makes every face its own chart,
            // which is the layout with no intra-chart error at all.
            if (maxChartFaces > 0 && chartFaces >= maxChartFaces)
                break;
            for (const auto& [neighbourFace, neighbourDelta] : neighbours[current]) {
                if (chartOfFace[neighbourFace] != (size_t)-1)
                    continue;
                if (maxChartFaces > 0 && chartFaces >= maxChartFaces)
                    break;
                ++chartFaces;
                chartOfFace[neighbourFace] = chartCount;
                offsetOfFace[neighbourFace] = Vector2(
                    offsetOfFace[current].x() + neighbourDelta.x(),
                    offsetOfFace[current].y() + neighbourDelta.y());
                pending.push_back(neighbourFace);
            }
        }
        ++chartCount;
    }
    result.chartCount = chartCount;

    // The layout the cover wrote, kept aside: every packing attempt starts from
    // it, so a retry cannot compound the rigid transforms of the previous one.
    const std::vector<std::vector<Vector2>> referenceUvs(*faceUvs);

    std::vector<std::vector<size_t>> chartFaces(chartCount);
    const auto rebuildChartFaces = [&]() {
        chartFaces.assign(chartCount, std::vector<size_t>());
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const size_t chart = chartOfFace[faceIndex];
            if (chart < chartCount)
                chartFaces[chart].push_back(faceIndex);
        }
    };

    // Per-face corner UVs are per-triangle affine extrapolations of the cover, so
    // two faces inside one chart still disagree along the edge they share by a
    // fraction of a cell.  A bake sees that as two faces fighting over one texel:
    // measured on the shoe, chart grouping alone overlapped 8.6% of the covered
    // cells while one-face-per-chart overlapped 0.23%, and the whole difference is
    // this residual.  Averaging the corners of one (chart, vertex) makes the
    // neighbours agree exactly, keeps the chart's outline, and takes out the
    // per-triangle jitter that shows up as the max_stretch outlier.  The chart id
    // is part of the key, so a vertex shared by two charts is never averaged
    // across the seam.
    size_t weldedVertices = 0;
    // Same (chart, vertex) -> corner-sum table as the std::map form, on flat
    // arrays: one packed uint64_t key per corner visit, a stable sort that orders
    // the visits by key *without* reordering visits of one key, and one summed
    // entry per distinct key.  The stable sort is what keeps the arithmetic
    // identical - a visit group is summed in the order the chart's face list and
    // its corner loop produced it, which is the order the map's operator[]
    // accumulated in.  std::stable_sort, never tbb::parallel_sort (#118).
    std::vector<std::pair<uint64_t, Vector2>> weldVisits;
    std::vector<size_t> weldOrder;
    std::vector<std::pair<uint64_t, std::pair<Vector2, size_t>>> summed;
    const auto weldCharts = [&]() {
        weldedVertices = 0;
        for (size_t chart = 0; chart < chartCount; ++chart) {
            if (chartFaces[chart].empty())
                continue;
            weldVisits.clear();
            for (const size_t faceIndex : chartFaces[chart]) {
                const auto& face = faces[faceIndex];
                const auto& cornerUvs = (*faceUvs)[faceIndex];
                if (cornerUvs.size() != face.size())
                    continue;
                const Vector2 offset = offsetOfFace[faceIndex];
                for (size_t corner = 0; corner < face.size(); ++corner) {
                    const size_t vertex = face[corner];
                    if (chart > 0xffffffffu || vertex > 0xffffffffu)
                        continue;
                    weldVisits.push_back({ (uint64_t)chart << 32 | (uint64_t)vertex,
                        Vector2(cornerUvs[corner].x() - offset.x(),
                            cornerUvs[corner].y() - offset.y()) });
                }
            }
            if (weldVisits.empty())
                continue;
            weldOrder.resize(weldVisits.size());
            for (size_t i = 0; i < weldOrder.size(); ++i)
                weldOrder[i] = i;
            std::stable_sort(weldOrder.begin(), weldOrder.end(),
                [&](size_t lhs, size_t rhs) { return weldVisits[lhs].first < weldVisits[rhs].first; });
            summed.clear();
            for (size_t group = 0; group < weldOrder.size();) {
                const uint64_t key = weldVisits[weldOrder[group]].first;
                Vector2 sumUv;
                size_t cornerCount = 0;
                size_t at = group;
                while (at < weldOrder.size() && weldVisits[weldOrder[at]].first == key) {
                    const Vector2& contribution = weldVisits[weldOrder[at]].second;
                    sumUv = Vector2(sumUv.x() + contribution.x(), sumUv.y() + contribution.y());
                    ++cornerCount;
                    ++at;
                }
                summed.push_back({ key, std::make_pair(sumUv, cornerCount) });
                group = at;
            }
            for (const auto& [key, entry] : summed) {
                (void)key;
                if (entry.second > 1)
                    ++weldedVertices;
            }
            for (const size_t faceIndex : chartFaces[chart]) {
                auto& cornerUvs = (*faceUvs)[faceIndex];
                const auto& face = faces[faceIndex];
                if (cornerUvs.size() != face.size())
                    continue;
                const Vector2 offset = offsetOfFace[faceIndex];
                for (size_t corner = 0; corner < face.size(); ++corner) {
                    const uint64_t key = (uint64_t)chart << 32 | (uint64_t)face[corner];
                    const auto found = std::lower_bound(summed.begin(), summed.end(), key,
                        [](const std::pair<uint64_t, std::pair<Vector2, size_t>>& entry, uint64_t value) {
                            return entry.first < value;
                        });
                    if (found != summed.end() && found->first == key && found->second.second > 0) {
                        const auto& [sumUv, cornerCount] = found->second;
                        const double inverse = 1.0 / (double)cornerCount;
                        cornerUvs[corner] = Vector2(sumUv.x() * inverse + offset.x(),
                            sumUv.y() * inverse + offset.y());
                    }
                }
            }
        }
    };

    struct ChartBox {
        double minU = 0.0;
        double maxU = 0.0;
        double minV = 0.0;
        double maxV = 0.0;
        bool valid = false;
        double width() const { return maxU - minU; }
        double height() const { return maxV - minV; }
    };

    // A packed layout is measured on the same 512x512 cover grid the exported file
    // is measured on, and the overlap is repaired in two steps, cheapest first:
    // the chart that overlaps itself is cut into conflict-free pieces (the pass
    // that reaches a low number - see detail::splitChartsAtSelfOverlap), and only the faces
    // that are still guilty afterwards are pulled out into charts of their own.
    // The loop is driven by overlapTarget and capped, so a layout that cannot reach
    // the bar is still returned with its measurement and with the reason it stopped,
    // rather than retried forever or silently truncated.
    const int maximumAttempts = (maxChartFaces > 0) ? 1 : std::max(1, repairAttempts);
    // The bar "bakeable" is defined with, unless the caller asked for a different
    // one.  Clamped to something a 512-cell grid can distinguish from zero.
    const double overlapLimit = std::clamp(overlapTarget, 0.0, 50.0);
    // A face that painted a handful of cells is a rounding flicker on a shared
    // border, not a fight over texels; splitting those would quadruple the chart
    // count for nothing.
    const size_t repairMinCells = 8;

    std::vector<Vector2> chartOffset;
    std::vector<size_t> order;
    double scale = 1.0;
    double usedWidth = 0.0;
    double usedHeight = 0.0;
    double totalArea = 0.0;
    double border = 0.0; // normalised UV border
    double layoutGap = 0.0; // shelf gap in item units
    double overlapPct = 0.0;
    int attempts = 0;
    size_t splitCharts = 0;
    size_t splitPieces = 0;
    size_t splitFaces = 0;
    size_t packedItems = 0;
    size_t chartBoxes = 0;
    // The telemetry the consumer asks with: what the first layout looked like, and
    // what the returned one costs in seams.
    double overlapBefore = 0.0;
    UvStats layoutStats;
    bool budgetStopped = false;
    detail::LayoutOverlap lastOverlap;
    // The best layout seen so far, kept whole: a repair pass can make the next
    // attempt worse (a cut that severs a chart the baker would rather keep), and
    // returning the worst attempt of a loop that tried six of them is how "repairs
    // 40" ends up shipping a layout that "repairs 6" beat.
    struct LayoutSnapshot {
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
    } best;

    for (attempts = 1; attempts <= maximumAttempts; ++attempts) {
        *faceUvs = referenceUvs;
        rebuildChartFaces();
        weldCharts();

        std::vector<ChartBox> boxes(chartCount);
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const size_t chart = chartOfFace[faceIndex];
            if (chart >= chartCount)
                continue;
            ChartBox& box = boxes[chart];
            const auto& cornerUvs = (*faceUvs)[faceIndex];
            const Vector2 offset = offsetOfFace[faceIndex];
            for (const auto& uv : cornerUvs) {
                const double u = uv.x() - offset.x();
                const double v = uv.y() - offset.y();
                if (!box.valid) {
                    box.minU = box.maxU = u;
                    box.minV = box.maxV = v;
                    box.valid = true;
                    continue;
                }
                box.minU = std::min(box.minU, u);
                box.maxU = std::max(box.maxU, u);
                box.minV = std::min(box.minV, v);
                box.maxV = std::max(box.maxV, v);
            }
        }

        // Shelf packing by decreasing height, into a bin whose width is searched
        // for a *square* result.
        //
        // The width used to be the square root of the total box area times 1.15,
        // which is a reasonable guess for a bin and a wrong target for a cover: the
        // shelf pass then grows downwards until every item is placed, and the used
        // box came out 3:1 (measured 0.201 area at fill 0.6176, i.e. 0.33 of the
        // square actually used).  The cover is a square, so two thirds of the texel
        // budget was being thrown away by the *shape* of the layout, not by the
        // packing: texelPerQuad 10.5 where the same charts could hold 31.
        //
        // The search is four to eight passes of the same shelf packing, each one
        // correcting the bin width towards a square by the square root of the current
        // height/width ratio, damped so it cannot oscillate.  Each pass is O(items),
        // which is nothing next to the overlap rasterisation that follows it, and the
        // pass with the smallest enclosing square is the one kept.
        order.clear();
        order.reserve(boxes.size());
        totalArea = 0.0;
        double widest = 0.0;
        for (size_t i = 0; i < boxes.size(); ++i) {
            if (!boxes[i].valid)
                continue;
            order.push_back(i);
            totalArea += boxes[i].width() * boxes[i].height();
            widest = std::max(widest, boxes[i].width());
        }
        if (order.empty()) {
            result.skipReason = "no chart had a usable box to place";
            return result;
        }
        // Rotation, decided once per chart: a box that is taller than it is wide is
        // turned a quarter turn, so every shelf item is wider than it is tall.  The
        // UV transform is (u,v) -> (v - minV, maxU - u), a rotation (determinant +1),
        // so the winding of every face and the handedness of the layout are kept.
        // Without it the square search below cannot help: the bin can never be
        // narrower than the widest item, and one tall chart pins the whole layout
        // into a strip.
        std::vector<char> rotated(boxes.size(), 0);
        for (const size_t chart : order) {
            if (boxes[chart].height() > boxes[chart].width())
                rotated[chart] = 1;
        }
        const auto itemWidth = [&boxes, &rotated](size_t chart) {
            return rotated[chart] ? boxes[chart].height() : boxes[chart].width();
        };
        const auto itemHeight = [&boxes, &rotated](size_t chart) {
            return rotated[chart] ? boxes[chart].width() : boxes[chart].height();
        };
        double tallestItem = 0.0;
        [[maybe_unused]] double widestItem = 0.0;
        for (const size_t chart : order) {
            widest = std::max(widest, itemWidth(chart));
            widestItem = std::max(widestItem, itemWidth(chart));
            tallestItem = std::max(tallestItem, itemHeight(chart));
        }
        std::sort(order.begin(), order.end(), [&](size_t first, size_t second) {
            const double firstHeight = itemHeight(first);
            const double secondHeight = itemHeight(second);
            if (firstHeight != secondHeight)
                return firstHeight > secondHeight;
            return first < second;
        });
        // A negative margin is the relative form: 5% of the average item size per
        // unit of --uv-margin, so -1 is the historical 5%, -0.5 is 2.5% and -6 is
        // 30%.  An absolute gap cannot serve both ends - one chart of a whole island
        // and a thousand one-face items - without either overflowing the bin or
        // collapsing the layout into a sliver of the cover.
        const double averageItem = std::sqrt(totalArea / (double)order.size());
        const bool pixelPadding = paddingPixels > 0.0 && bakeResolution > 0;
        if (pixelPadding) {
            // The border is fixed by the target texture; the shelf gap is in item
            // units and is solved below so the scaled gap still leaves the requested
            // number of pixels between islands.
            border = std::min(0.24, paddingPixels / static_cast<double>(bakeResolution));
            layoutGap = 2.0 * border;
        } else {
            layoutGap = (margin >= 0.0)
                ? std::max(1e-9, margin)
                : std::max(1e-9, -margin * 0.05 * averageItem);
            border = layoutGap;
        }

        chartOffset.assign(boxes.size(), Vector2());
        const auto runLayout = [&](double g) {
            // The shelf pass, as a function of the bin width: it places every item in
            // row order and reports the used box.  Pure and cheap, so the width can be
            // searched instead of guessed.
            const auto packInto = [&](double widthLimit, std::vector<Vector2>* offsets,
                                      double* passWidth, double* passHeight) {
                offsets->assign(boxes.size(), Vector2());
                double cursorX = 0.0;
                double cursorY = 0.0;
                double shelfHeight = 0.0;
                double usedW = 0.0;
                for (const size_t chart : order) {
                    const double width = itemWidth(chart) + g;
                    const double height = itemHeight(chart) + g;
                    if (cursorX > 0.0 && cursorX + width > widthLimit) {
                        cursorY += shelfHeight;
                        cursorX = 0.0;
                        shelfHeight = 0.0;
                    }
                    (*offsets)[chart] = Vector2(cursorX, cursorY);
                    cursorX += width;
                    usedW = std::max(usedW, cursorX);
                    shelfHeight = std::max(shelfHeight, height);
                }
                *passWidth = usedW;
                *passHeight = cursorY + shelfHeight;
            };

            // A cover is square, so the layout that wastes the least of it is the one
            // whose used box is square: area = fill * (min/max) and the square throws
            // away nothing.  The old code guessed the bin width from the total area
            // and let the height fall where it may, which measured 0.201 area at fill
            // 0.62 - i.e. 0.33 of the square, two thirds of the texel budget spent on
            // an aspect ratio (texelPerQuad 10.5 where the same charts hold 27).
            //
            // So: sample a range of widths, keep the squarest used box, then refine
            // twice around it.  Twelve pure O(items) passes, no rasterisation.
            std::vector<Vector2> candidateOffsets;
            std::vector<Vector2> trialOffsets;
            double bestExtent = 0.0;
            double bestUsedWidth = 0.0;
            double bestUsedHeight = 0.0;
            bool haveBest = false;
            const double areaWidth = std::sqrt(std::max(totalArea, 1e-18));
            const double lowestWidth = std::max(widest, areaWidth * 0.5);
            const double highestWidth = std::max(lowestWidth * 1.0001, areaWidth * 4.0);
            const auto tryWidth = [&](double width) {
                width = std::max(width, widest);
                double passWidth = 0.0;
                double passHeight = 0.0;
                packInto(width, &trialOffsets, &passWidth, &passHeight);
                if (!(passWidth > 0.0) || !(passHeight > 0.0))
                    return;
                const double extent = std::max(passWidth, passHeight);
                if (!haveBest || extent < bestExtent) {
                    haveBest = true;
                    bestExtent = extent;
                    bestUsedWidth = passWidth;
                    bestUsedHeight = passHeight;
                    candidateOffsets = trialOffsets;
                }
            };
            const int samples = 12;
            for (int sample = 0; sample <= samples; ++sample) {
                const double fraction = (double)sample / (double)samples;
                tryWidth(lowestWidth * std::pow(highestWidth / lowestWidth, fraction));
            }
            // Two refinement rounds around the best width: the coarse grid is 12% of a
            // decade wide, and a shelf layout's extent is a step function of the width,
            // so a local scan finds the corner the first grid stepped over.
            double refined = bestUsedWidth;
            for (int round = 0; round < 2; ++round) {
                const double step = refined * 0.10;
                for (int sample = -4; sample <= 4; ++sample)
                    tryWidth(refined + step * (double)sample);
                refined = bestUsedWidth;
            }
            chartOffset = candidateOffsets;
            usedWidth = bestUsedWidth;
            usedHeight = bestUsedHeight;
            const double extent = std::max(std::max(usedWidth, usedHeight), 1e-9);
            const double usable = std::max(1e-6, 1.0 - 2.0 * border);
            scale = usable / extent;
        };
        runLayout(layoutGap);
        if (pixelPadding) {
            // Two fixed-point passes: the first layout measures the scale, the next
            // widens the shelf gap so gap * scale is at least 2 * padding pixels.
            for (int pass = 0; pass < 3; ++pass) {
                const double needed = 2.0 * border / std::max(scale, 1e-9);
                if (needed <= layoutGap * 1.001)
                    break;
                layoutGap = needed;
                runLayout(layoutGap);
            }
        }
        packedItems = order.size();
        chartBoxes = boxes.size();

        // Apply: every corner of a chart moves by the same scale and offset (and the
        // same quarter turn, when it got one), which is what keeps the chart's internal
        // shape - and the seam agreements inside it - intact.  The turn is a rotation,
        // never a mirror: a mirrored chart would bake with an inverted normal map.
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const size_t chart = chartOfFace[faceIndex];
            if (chart >= boxes.size() || !boxes[chart].valid)
                continue;
            const ChartBox& box = boxes[chart];
            const bool turned = chart < rotated.size() && rotated[chart] != 0;
            const Vector2 origin(border + chartOffset[chart].x() * scale,
                border + chartOffset[chart].y() * scale);
            auto& cornerUvs = (*faceUvs)[faceIndex];
            const Vector2 faceOffset = offsetOfFace[faceIndex];
            for (auto& uv : cornerUvs) {
                const double u = uv.x() - faceOffset.x();
                const double v = uv.y() - faceOffset.y();
                double localU = 0.0;
                double localV = 0.0;
                if (turned) {
                    // (u,v) -> (v - minV, maxU - u): a quarter turn into the item's box.
                    localU = v - box.minV;
                    localV = box.maxU - u;
                } else {
                    localU = u - box.minU;
                    localV = v - box.minV;
                }
                uv = Vector2(localU * scale + origin.x(), localV * scale + origin.y());
            }
        }

        // One rasterisation answers every question the repair asks: how much
        // overlap is left, which faces caused it, which pairs fought over a cell,
        // and whether the cells were claimed by one chart or by two.
        lastOverlap = detail::measureLayoutOverlap(faces, *faceUvs, &chartOfFace);
        overlapPct = lastOverlap.overlapPct;
        if (1 == attempts)
            overlapBefore = overlapPct;
        // The seams this layout costs, counted on the same UV equality the exported
        // file is measured with.  It is one union-find pass, and it is what makes
        // the budget below a statement about the file rather than an estimate.
        detail::measureUvLayoutTopology(faces, *faceUvs, &layoutStats);

        // Keep the best layout of the loop, not the last one: a cut can cost more
        // than it buys on a chart whose box was fine, and the attempt that follows
        // it must not be able to ship a worse layout than the one before it.
        // R21: the seam budget is the hard constraint and the overlap target is the
        // soft one, in that order.  The old rule only refused to *update* the best
        // layout when the new one was out of budget, which meant a run whose first
        // layout was already over (rp20: the cover's own chart cut costs 842 seams
        // per 1000 faces) shipped an out-of-budget layout and reported
        // overlapTargetReached: true - the two facts contradicted each other and
        // nothing in the report said which one had given way.  Now the ranking is
        // (in budget, then overlap) and the reason travels with the result.
        result.seamTracePer1k.push_back(layoutStats.seamsPer1kFaces);
        result.overlapTracePct.push_back(overlapPct);
        if (1 == attempts && !faces.empty()) {
            result.haveFirstAttemptSeams = true;
            result.firstAttemptSeamsPer1k = layoutStats.seamsPer1kFaces;
        }
        const bool withinSeamBudget = faces.empty()
            || layoutStats.seamsPer1kFaces <= UvSeamBudgetPer1kFaces;
        bool better = !best.valid;
        if (best.valid) {
            const bool bestWithinBudget = faces.empty()
                || best.seamsPer1k <= UvSeamBudgetPer1kFaces;
            if (withinSeamBudget != bestWithinBudget)
                better = withinSeamBudget;
            else if (withinSeamBudget)
                better = overlapPct < best.overlap - 1e-9;
            else
                // Nothing is in budget: ship the cheapest cut the loop found, and
                // only break a seam tie on overlap.  Spending more seams for less
                // overlap here would move away from the budget that is the point.
                better = layoutStats.seamsPer1kFaces < best.seamsPer1k - 1e-9
                    || (std::fabs(layoutStats.seamsPer1kFaces - best.seamsPer1k) <= 1e-9
                        && overlapPct < best.overlap - 1e-9);
        }
        if (better) {
            best.valid = true;
            best.overlap = overlapPct;
            best.seams = layoutStats.seams;
            best.seamsPer1k = layoutStats.seamsPer1kFaces;
            best.attempts = attempts;
            best.packedItems = packedItems;
            best.chartBoxes = chartBoxes;
            best.chartCount = chartCount;
            best.splitCharts = splitCharts;
            best.splitPieces = splitPieces;
            best.splitFaces = splitFaces;
            best.scale = scale;
            best.fillRatio = (usedWidth * usedHeight) > 0.0 ? totalArea / (usedWidth * usedHeight) : 0.0;
            best.usedWidth = usedWidth;
            best.usedHeight = usedHeight;
            best.totalArea = totalArea;
            best.uvs = *faceUvs;
            best.chartOfFace = chartOfFace;
            best.offsetOfFace = offsetOfFace;
        }

        if (overlapPct <= overlapLimit)
            break;
        if (attempts >= maximumAttempts)
            break;

        // Step one of the repair: cut the charts that overlap themselves into
        // conflict-free pieces.  This is the pass that reaches a low overlap, and it
        // is attempted before any face is pulled out of its chart because it charges
        // a seam for a cut line where the face split charges a seam on every edge of
        // every face it isolates.
        if (splitSelfOverlap && !lastOverlap.conflicts.empty()) {
            const size_t splitBefore = splitCharts;
            detail::splitChartsAtSelfOverlap(faces, lastOverlap.conflicts, &chartOfFace,
                &offsetOfFace, &chartCount, &splitCharts, &splitPieces, &splitFaces);
            if (splitCharts > splitBefore)
                continue;
        }

        // Split every face that is actually claiming someone else's texels.  The
        // rest of its chart keeps its shape; the offender becomes a one-face chart,
        // which cannot overlap another chart by construction.
        const std::vector<size_t>& guiltyFaces = lastOverlap.guiltyFaces;
        size_t candidates = 0;
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            if (guiltyFaces[faceIndex] < repairMinCells)
                continue;
            if (faceIndex >= chartOfFace.size() || chartOfFace[faceIndex] >= chartFaces.size())
                continue;
            if (chartFaces[chartOfFace[faceIndex]].size() <= 1)
                continue;
            ++candidates;
        }
        // What the next pass would add to the seam count, measured rather than
        // guessed: a split face turns an edge into a seam only when the face on the
        // other side of that edge stays in the same chart, so those edges are
        // counted on the layout as it stands.  Four seams per face would be the
        // upper bound and it stops the repair long before it has done its work
        // (a 6k mesh refused its first repair at 91% overlap over a bound that was
        // four times the real cost).
        size_t addedSeams = 0;
        {
            // Edge -> last face that used it, as a packed key in a flat array.
            // The std::map form let the last write win, i.e. the highest face
            // index; the stable sort below keeps entries in ascending face order
            // per key and the scan takes the last one, which is the same winner.
            std::vector<std::pair<uint64_t, size_t>> edgeOwner;
            edgeOwner.reserve(faces.size() * 4);
            for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
                const std::vector<size_t>& face = faces[faceIndex];
                for (size_t corner = 0; corner < face.size(); ++corner) {
                    const size_t a = face[corner];
                    const size_t b = face[(corner + 1) % face.size()];
                    if (a > 0xffffffffu || b > 0xffffffffu)
                        continue;
                    edgeOwner.push_back({ (uint64_t)std::min(a, b) << 32 | (uint64_t)std::max(a, b), faceIndex });
                }
            }
            std::stable_sort(edgeOwner.begin(), edgeOwner.end(),
                [](const std::pair<uint64_t, size_t>& lhs, const std::pair<uint64_t, size_t>& rhs) {
                    return lhs.first < rhs.first;
                });
            const auto ownerOf = [&](size_t a, size_t b) -> size_t {
                const uint64_t key = (uint64_t)std::min(a, b) << 32 | (uint64_t)std::max(a, b);
                const auto first = std::lower_bound(edgeOwner.begin(), edgeOwner.end(), key,
                    [](const std::pair<uint64_t, size_t>& entry, uint64_t value) {
                        return entry.first < value;
                    });
                if (first == edgeOwner.end() || first->first != key)
                    return (size_t)-1;
                auto last = first;
                while (last + 1 != edgeOwner.end() && (last + 1)->first == key)
                    ++last;
                return last->second;
            };
            for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
                if (guiltyFaces[faceIndex] < repairMinCells)
                    continue;
                if (faceIndex >= chartOfFace.size() || chartOfFace[faceIndex] >= chartFaces.size())
                    continue;
                if (chartFaces[chartOfFace[faceIndex]].size() <= 1)
                    continue;
                const std::vector<size_t>& face = faces[faceIndex];
                for (size_t corner = 0; corner < face.size(); ++corner) {
                    const size_t a = face[corner];
                    const size_t b = face[(corner + 1) % face.size()];
                    const size_t owner = ownerOf(a, b);
                    if ((size_t)-1 == owner || owner == faceIndex)
                        continue;
                    const size_t otherChart = chartOfFace[owner];
                    if (otherChart == chartOfFace[faceIndex])
                        ++addedSeams;
                }
            }
        }
        const double seamsAfterSplit = (double)layoutStats.seams + (double)addedSeams;
        if (faces.size() > 0
            && 1000.0 * seamsAfterSplit / (double)faces.size() > UvSeamBudgetPer1kFaces) {
            budgetStopped = true;
            break;
        }
        size_t newlySplit = 0;
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            if (guiltyFaces[faceIndex] < repairMinCells)
                continue;
            // chartFaces is rebuilt once per attempt, so a chart this loop just
            // created has no entry yet; comparing against chartCount (which the
            // split below increments) would index past the end of it.
            if (faceIndex >= chartOfFace.size() || chartOfFace[faceIndex] >= chartFaces.size())
                continue;
            if (chartFaces[chartOfFace[faceIndex]].size() <= 1)
                continue;
            chartOfFace[faceIndex] = chartCount++;
            offsetOfFace[faceIndex] = Vector2();
            ++newlySplit;
        }
        if (0 == newlySplit)
            break;
        splitCharts += (int)newlySplit;
        splitFaces += newlySplit;
    }

    // Return the best layout the loop produced, with its own numbering: the
    // attempt loop mutates chartOfFace/offsetOfFace as it repairs, so the arrays
    // that describe the returned UVs have to be restored together with them.
    if (best.valid && best.overlap < overlapPct - 1e-9) {
        *faceUvs = best.uvs;
        chartOfFace = best.chartOfFace;
        offsetOfFace = best.offsetOfFace;
        chartCount = best.chartCount;
        overlapPct = best.overlap;
        attempts = best.attempts;
        packedItems = best.packedItems;
        chartBoxes = best.chartBoxes;
        splitCharts = best.splitCharts;
        splitPieces = best.splitPieces;
        splitFaces = best.splitFaces;
        scale = best.scale;
        usedWidth = best.usedWidth;
        usedHeight = best.usedHeight;
        totalArea = best.totalArea;
        layoutStats.seams = best.seams;
        layoutStats.seamsPer1kFaces = best.seamsPer1k;
    }

    result.chartCount = chartCount;

    // The per-vertex channel can only follow where a vertex sits inside one chart;
    // a vertex shared by two charts has no single correct packed UV, and guessing
    // one would put a fold in the seam.
    if (nullptr != vertexUvs && !vertexUvs->empty()) {
        std::vector<Vector2> accumulated(vertexUvs->size());
        std::vector<size_t> references(vertexUvs->size(), 0);
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const auto& face = faces[faceIndex];
            const auto& cornerUvs = (*faceUvs)[faceIndex];
            if (cornerUvs.size() != face.size())
                continue;
            for (size_t corner = 0; corner < face.size(); ++corner) {
                const size_t vertex = face[corner];
                if (vertex >= vertexUvs->size())
                    continue;
                if (0 == references[vertex])
                    accumulated[vertex] = cornerUvs[corner];
                references[vertex] = 1;
            }
        }
        // First corner wins, never an average: averaging across two charts puts the
        // vertex *between* them, and a quad spanning two chart boxes becomes a
        // hundred times too large in UV space.  The per-vertex channel is only
        // well defined when the mesh is cut at the chart seams (--uv-mode seam),
        // which the caller turns on together with packing for exactly this reason.
        for (size_t vertex = 0; vertex < vertexUvs->size(); ++vertex) {
            if (references[vertex] > 0)
                (*vertexUvs)[vertex] = accumulated[vertex];
        }
    }

    // ---- UV welding inside a chart -------------------------------------------
    // A cover writes one affine UV per face corner, so two faces of one chart agree
    // along their shared edge only up to that extrapolation's error.  The error is
    // tiny per face and it is still an overlap: measured on a 20k chart layout, 10%
    // of the covered cells were claimed twice by faces of the *same* chart, as
    // slivers a texel wide along every interior edge - and splitting charts cannot
    // fix it, because there is no chart boundary to split at.
    //
    // One UV per (chart, vertex) is what a chart means, so every corner of a vertex
    // inside one chart takes the average of its own corners.  Faces then agree
    // exactly along every interior edge of the chart, which removes the sliver by
    // construction.  The average is per chart, not global: two charts that share a
    // vertex keep two UVs, which is what makes it a seam.
    {
        // The same (chart, vertex) table as weldCharts above, on flat arrays and
        // with the same accumulation order: face order, then corner order.
        std::vector<std::pair<uint64_t, Vector2>> visits;
        std::vector<size_t> order;
        std::vector<std::pair<uint64_t, std::pair<Vector2, size_t>>> summed;
        visits.reserve(faces.size() * 4);
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const std::vector<size_t>& face = faces[faceIndex];
            auto& cornerUvs = (*faceUvs)[faceIndex];
            if (cornerUvs.size() != face.size())
                continue;
            const size_t chart = faceIndex < chartOfFace.size() ? chartOfFace[faceIndex] : 0;
            for (size_t corner = 0; corner < face.size(); ++corner) {
                if (chart > 0xffffffffu || face[corner] > 0xffffffffu)
                    continue;
                visits.push_back({ (uint64_t)chart << 32 | (uint64_t)face[corner],
                    Vector2(cornerUvs[corner].x(), cornerUvs[corner].y()) });
            }
        }
        order.resize(visits.size());
        for (size_t i = 0; i < order.size(); ++i)
            order[i] = i;
        std::stable_sort(order.begin(), order.end(),
            [&](size_t lhs, size_t rhs) { return visits[lhs].first < visits[rhs].first; });
        for (size_t group = 0; group < order.size();) {
            const uint64_t key = visits[order[group]].first;
            Vector2 sumUv;
            size_t cornerCount = 0;
            size_t at = group;
            while (at < order.size() && visits[order[at]].first == key) {
                const Vector2& contribution = visits[order[at]].second;
                sumUv = Vector2(sumUv.x() + contribution.x(), sumUv.y() + contribution.y());
                ++cornerCount;
                ++at;
            }
            summed.push_back({ key, std::make_pair(sumUv, cornerCount) });
            group = at;
        }
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const std::vector<size_t>& face = faces[faceIndex];
            auto& cornerUvs = (*faceUvs)[faceIndex];
            if (cornerUvs.size() != face.size())
                continue;
            const size_t chart = faceIndex < chartOfFace.size() ? chartOfFace[faceIndex] : 0;
            for (size_t corner = 0; corner < face.size(); ++corner) {
                if (chart > 0xffffffffu || face[corner] > 0xffffffffu)
                    continue;
                const uint64_t key = (uint64_t)chart << 32 | (uint64_t)face[corner];
                const auto found = std::lower_bound(summed.begin(), summed.end(), key,
                    [](const std::pair<uint64_t, std::pair<Vector2, size_t>>& entry, uint64_t value) {
                        return entry.first < value;
                    });
                if (found != summed.end() && found->first == key && found->second.second > 0) {
                    const auto& [sumUv, cornerCount] = found->second;
                    const double count = (double)cornerCount;
                    cornerUvs[corner] = Vector2(sumUv.x() / count,
                        sumUv.y() / count);
                }
            }
        }
    }

    // ---- folded faces -------------------------------------------------------
    // R21: the fold repair below moves a face's four corners inside its own box,
    // which is right for the fold and costs a seam on every edge that face still
    // shared with its chart.  That cost was invisible to the budget: on rp20 the
    // repair loop stopped at 779.8 seams per 1000 faces (inside the 800 budget) and
    // the fold repair then pushed the returned layout to 831.4, so the run reported
    // a budget it had already broken.  The budget is a hard constraint, so the
    // repair is spent in face order until it would cross it, and the faces it did
    // not get to are counted instead of being repaired silently: a fold left in
    // place is an intra-island overlap the report already measures.
    const auto uvPairAgrees = [](const Vector2& first, const Vector2& second) {
        return std::fabs(first.x() - second.x()) <= 1e-6
            && std::fabs(first.y() - second.y()) <= 1e-6;
    };
    // Seams of the layout as it stands (after the weld), and the edges each face
    // would turn into a seam if its corners moved.
    size_t seamsBeforeFoldRepair = 0;
    for (size_t begin = 0; begin < edgeOwners.size();) {
        const size_t end = nextEdgeKeyEnd(edgeOwners, begin);
        if (end - begin == 2) {
            const auto [firstFace, firstCorner] = edgeOwners[begin].second;
            const auto [secondFace, secondCorner] = edgeOwners[begin + 1].second;
            const auto& firstFaceRef = faces[firstFace];
            const auto& secondFaceRef = faces[secondFace];
            const auto& firstUvs = (*faceUvs)[firstFace];
            const auto& secondUvs = (*faceUvs)[secondFace];
            if (firstUvs.size() == firstFaceRef.size()
                && secondUvs.size() == secondFaceRef.size()) {
                const size_t firstNext = (firstCorner + 1) % firstFaceRef.size();
                const size_t secondNext = (secondCorner + 1) % secondFaceRef.size();
                // Both faces walk the shared edge in opposite directions.
                const bool agree = uvPairAgrees(firstUvs[firstCorner], secondUvs[secondNext])
                    && uvPairAgrees(firstUvs[firstNext], secondUvs[secondCorner]);
                if (!agree)
                    ++seamsBeforeFoldRepair;
            }
        }
        begin = end;
    }
    const double seamBudgetFaces = UvSeamBudgetPer1kFaces * (double)faces.size() / 1000.0;
    size_t seamBudgetSpent = seamsBeforeFoldRepair;
    const auto foldRepairCost = [&](size_t faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        const std::vector<Vector2>& uvs = (*faceUvs)[faceIndex];
        size_t cost = 0;
        for (size_t corner = 0; corner < face.size(); ++corner) {
            const size_t a = face[corner];
            const size_t b = face[(corner + 1) % face.size()];
            const auto range = ownersOfEdge(a, b);
            if (static_cast<size_t>(range.second - range.first) != 2)
                continue;
            size_t otherFace = (size_t)-1;
            size_t otherCorner = 0;
            for (auto entry = range.first; entry != range.second; ++entry) {
                const auto& [ownerFace, ownerCorner] = entry->second;
                if (ownerFace != faceIndex) {
                    otherFace = ownerFace;
                    otherCorner = ownerCorner;
                }
            }
            if ((size_t)-1 == otherFace)
                continue;
            const std::vector<size_t>& otherFaceRef = faces[otherFace];
            const std::vector<Vector2>& otherUvs = (*faceUvs)[otherFace];
            if (otherUvs.size() != otherFaceRef.size())
                continue;
            const size_t otherNext = (otherCorner + 1) % otherFaceRef.size();
            const size_t next = (corner + 1) % face.size();
            if (!uvPairAgrees(uvs[corner], otherUvs[otherNext])
                || !uvPairAgrees(uvs[next], otherUvs[otherCorner]))
                continue; // already a seam, so moving this face costs nothing new
            ++cost;
        }
        return cost;
    };

    // A quad's UVs are an affine extrapolation of the cover per corner, and on a
    // curved patch that extrapolation can cross itself: the two fan triangles of the
    // quad then land on opposite sides of their shared diagonal and the face claims
    // some of its own texels twice.  Splitting charts cannot help - the overlap is
    // inside one face - so the folded corner is reflected across that diagonal, and
    // the four corners are re-fitted into the box the packer gave the face, which
    // keeps the layout and the texel density while removing the fold.
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        auto& cornerUvs = (*faceUvs)[faceIndex];
        if (4 != face.size() || cornerUvs.size() != face.size())
            continue;
        const auto cross = [](const Vector2& a, const Vector2& b, const Vector2& c) {
            return (b.x() - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (b.y() - a.y());
        };
        const double firstArea = 0.5 * cross(cornerUvs[0], cornerUvs[1], cornerUvs[2]);
        const double secondArea = 0.5 * cross(cornerUvs[0], cornerUvs[2], cornerUvs[3]);
        if (firstArea * secondArea > 0.0)
            continue;
        // R21: spend the seam budget in face order.  A repair that would cross it is
        // deferred, not done: the fold is then an intra-island overlap the report
        // measures, which is a number a caller can act on, where a broken seam
        // budget reported as met is not.
        const size_t repairCost = foldRepairCost(faceIndex);
        if ((double)seamBudgetSpent + (double)repairCost > seamBudgetFaces) {
            ++result.foldedFacesDeferred;
            continue;
        }
        seamBudgetSpent += repairCost;
        const Vector2 boxCorners[4] = { cornerUvs[0], cornerUvs[1], cornerUvs[2], cornerUvs[3] };
        double minU = boxCorners[0].x();
        double maxU = boxCorners[0].x();
        double minV = boxCorners[0].y();
        double maxV = boxCorners[0].y();
        for (const Vector2& uv : boxCorners) {
            minU = std::min(minU, uv.x());
            maxU = std::max(maxU, uv.x());
            minV = std::min(minV, uv.y());
            maxV = std::max(maxV, uv.y());
        }
        if (!(maxU - minU > 0.0) || !(maxV - minV > 0.0))
            continue;
        // Reflect the corner on the far side of the diagonal (0, 2) so both fan
        // triangles end up on the same side: that is the whole repair.
        Vector2 moved[4] = { cornerUvs[0], cornerUvs[1], cornerUvs[2], cornerUvs[3] };
        const size_t folded = std::fabs(firstArea) >= std::fabs(secondArea) ? 3 : 1;
        {
            const Vector2 a = moved[0];
            const Vector2 b = moved[2];
            const double dx = b.x() - a.x();
            const double dy = b.y() - a.y();
            const double lengthSquared = dx * dx + dy * dy;
            if (!(lengthSquared > 0.0))
                continue;
            const Vector2& point = moved[folded];
            const double t = ((point.x() - a.x()) * dx + (point.y() - a.y()) * dy) / lengthSquared;
            const Vector2 projection(a.x() + t * dx, a.y() + t * dy);
            moved[folded] = Vector2(2.0 * projection.x() - point.x(),
                2.0 * projection.y() - point.y());
        }
        // Re-fit the four corners into the same box, one scale for both axes: a
        // reflection alone can push a corner outside the box the packer reserved,
        // and a face that leaves its box overlaps its neighbour again.
        double movedMinU = moved[0].x();
        double movedMaxU = moved[0].x();
        double movedMinV = moved[0].y();
        double movedMaxV = moved[0].y();
        for (const Vector2& uv : moved) {
            movedMinU = std::min(movedMinU, uv.x());
            movedMaxU = std::max(movedMaxU, uv.x());
            movedMinV = std::min(movedMinV, uv.y());
            movedMaxV = std::max(movedMaxV, uv.y());
        }
        const double movedWidth = movedMaxU - movedMinU;
        const double movedHeight = movedMaxV - movedMinV;
        if (!(movedWidth > 0.0) || !(movedHeight > 0.0))
            continue;
        const double scale = std::min((maxU - minU) / movedWidth, (maxV - minV) / movedHeight);
        const double offsetU = minU + 0.5 * ((maxU - minU) - scale * movedWidth);
        const double offsetV = minV + 0.5 * ((maxV - minV) - scale * movedHeight);
        for (size_t corner = 0; corner < 4; ++corner) {
            cornerUvs[corner] = Vector2(offsetU + (moved[corner].x() - movedMinU) * scale,
                offsetV + (moved[corner].y() - movedMinV) * scale);
        }
        ++result.foldedFacesRepaired;
    }

    // Which charts still fight over texels, and for how much of the residual.  The
    // layout is re-measured one last time so this block always describes the UVs
    // this call returns, not the ones the loop happened to stop on.  The same pass
    // supplies the intra/cross split, so the report never states an overlap and a
    // cause that came from two different measurements.
    {
        const detail::LayoutOverlap finalOverlap = detail::measureLayoutOverlap(faces, *faceUvs, &chartOfFace);
        overlapPct = finalOverlap.overlapPct;
        const std::vector<size_t>& guilty = finalOverlap.guiltyFaces;
        const size_t attributed = finalOverlap.intraCells + finalOverlap.crossCells;
        result.overlapIntraIslandPct = attributed > 0
            ? 100.0 * (double)finalOverlap.intraCells / (double)attributed
            : 0.0;
        result.overlapCrossIslandPct = attributed > 0
            ? 100.0 * (double)finalOverlap.crossCells / (double)attributed
            : 0.0;
        // chart -> (faces, cells), accumulated in face order.  The std::map form
        // produced its entries in ascending chart order; a counting pass over the
        // chart ids reproduces that order without a tree.
        std::vector<std::pair<size_t, std::pair<size_t, size_t>>> perChart; // chart -> (faces, cells)
        size_t totalCells = 0;
        perChart.reserve(faces.size());
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            if (0 == guilty[faceIndex])
                continue;
            const size_t chart = faceIndex < chartOfFace.size() ? chartOfFace[faceIndex] : 0;
            perChart.push_back({ chart, std::make_pair((size_t)1, guilty[faceIndex]) });
            totalCells += guilty[faceIndex];
        }
        std::stable_sort(perChart.begin(), perChart.end(),
            [](const std::pair<size_t, std::pair<size_t, size_t>>& lhs,
                const std::pair<size_t, std::pair<size_t, size_t>>& rhs) {
                return lhs.first < rhs.first;
            });
        std::vector<std::pair<size_t, std::pair<size_t, size_t>>> ranked;
        ranked.reserve(perChart.size());
        for (size_t begin = 0; begin < perChart.size();) {
            size_t end = begin + 1;
            while (end < perChart.size() && perChart[end].first == perChart[begin].first)
                ++end;
            size_t faceTotal = 0, cellTotal = 0;
            for (size_t at = begin; at < end; ++at) {
                faceTotal += perChart[at].second.first;
                cellTotal += perChart[at].second.second;
            }
            ranked.push_back({ perChart[begin].first, std::make_pair(faceTotal, cellTotal) });
            begin = end;
        }
        std::sort(ranked.begin(), ranked.end(),
            [](const std::pair<size_t, std::pair<size_t, size_t>>& first,
                const std::pair<size_t, std::pair<size_t, size_t>>& second) {
                if (first.second.second != second.second.second)
                    return first.second.second > second.second.second;
                return first.first < second.first;
            });
        const size_t keep = 16;
        result.overlapChartsTruncated = ranked.size() > keep;
        for (size_t index = 0; index < ranked.size() && index < keep; ++index) {
            UvPackResult::OverlapChart entry;
            entry.chart = ranked[index].first;
            entry.faces = ranked[index].second.first;
            entry.cells = ranked[index].second.second;
            entry.sharePct = totalCells > 0 ? 100.0 * (double)entry.cells / (double)totalCells : 0.0;
            const size_t coveredCells = entry.chart < finalOverlap.chartCoveredCells.size()
                ? finalOverlap.chartCoveredCells[entry.chart]
                : 0;
            const size_t cellsOfChart = entry.chart < finalOverlap.chartOverlapCells.size()
                ? finalOverlap.chartOverlapCells[entry.chart]
                : 0;
            const size_t chartTotal = coveredCells + cellsOfChart;
            entry.overlapPctOfChart = chartTotal > 0
                ? 100.0 * (double)cellsOfChart / (double)chartTotal
                : 0.0;
            result.overlapCharts.push_back(entry);
        }
    }

    // The fold repair and the final weld change the layout, so the numbers this
    // call reports are measured on the UVs it is about to return: a number taken
    // before would describe a layout that no longer exists.
    detail::measureUvLayoutTopology(faces, *faceUvs, &layoutStats);

    result.repairsSpent = attempts - 1;
    result.overlapBefore = overlapBefore;
    result.overlapAfter = overlapPct;
    result.seams = layoutStats.seams;
    result.seamsPer1kFaces = layoutStats.seamsPer1kFaces;
    result.budgetStopped = budgetStopped;
    // R21: the verdict on the seam budget, said once, next to the numbers it is
    // about - and measured on the same layout the two above describe, i.e. after
    // the fold repair and the weld, because those move seams too.
    {
        const double budget = UvSeamBudgetPer1kFaces;
        result.seamBudgetExceeded = !faces.empty() && layoutStats.seamsPer1kFaces > budget;
        if (budget > 0.0 && result.seamBudgetExceeded)
            result.seamBudgetOvershootPct = 100.0 * (layoutStats.seamsPer1kFaces / budget - 1.0);
        const bool overlapReached = overlapPct <= overlapLimit;
        if (!result.seamBudgetExceeded && overlapReached)
            result.seamBudgetDecision = "both_met";
        else if (!result.seamBudgetExceeded)
            // The loop stopped cutting to stay inside the budget: the overlap is the
            // side that gave way, and overlapTargetReached says so too.
            result.seamBudgetDecision = "seam_budget_wins";
        else if (result.haveFirstAttemptSeams
            && result.firstAttemptSeamsPer1k > budget)
            // The chart cut itself is over budget, so no repair can bring it back:
            // that is a property of the cover's own seams, and the message has to
            // say so instead of blaming the repair loop.
            result.seamBudgetDecision = "chart_cut_over_budget";
        else if (overlapReached)
            result.seamBudgetDecision = "overlap_target_wins";
        else
            result.seamBudgetDecision = "neither_met";
    }
    result.packedCharts = packedItems;
    result.scale = scale;
    result.fillRatio = (usedWidth * usedHeight) > 0.0 ? totalArea / (usedWidth * usedHeight) : 0.0;
    result.attempts = attempts;
    result.splitCharts = splitCharts;
    result.overlapPct = overlapPct;
    result.weldedVertices = weldedVertices;
    result.selfOverlapSplitCharts = splitCharts;
    result.selfOverlapSplitPieces = splitPieces;
    result.selfOverlapSplitFaces = splitFaces;
    result.overlapTarget = overlapLimit;
    // "Reached" is a statement about the layout that is returned, not about the
    // attempt that happened to hit the bar: the best-layout restore can hand back an
    // earlier attempt, and a target flag that disagreed with overlapAfter would be
    // the one field a caller trusts and should not.
    result.overlapTargetReached = overlapPct <= overlapLimit;
    // ok means every chart that has a box was placed.  A layout that needed the
    // repair pass is still ok - the numbers next to it say what it took.
    result.ok = packedItems == chartBoxes;
    return result;
}

}
