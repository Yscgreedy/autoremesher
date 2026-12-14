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

// Appearance uv layout, part 2a: the stages one packing attempt runs before it
// is measured - the edge table, the chart grouping, the in-chart weld, the chart
// boxes and the shelf packing that places them.
//
// Split out of uvcharts_pack.cpp at the 1500-line file budget: packUvCharts()
// had grown to 1344 lines, so each stage lives in a named function here or in
// uvcharts_pack_repair.cpp.  The split is structural only - every stage is the
// same statements in the same order, on the same values, because the packing
// numbers (attempt count, chart ids, offsets, rounding) all depend on it.

#include <algorithm>
#include <cmath>
#include <core/param/uvcharts_pack_internal.h>
#include <cstdint>
#include <limits>
#include <numeric>
#include <utility>
#include <vector>

namespace AutoRemesher::detail {

namespace {

    // The shelf items of one attempt, flattened: itemWidth/itemHeight are read once
    // per chart instead of once per packing pass, which is the only difference from
    // calling the two small lambdas inline.
    struct UvShelfItems {
        std::vector<size_t> order;
        std::vector<double> width;
        std::vector<double> height;
    };

    // The shelf pass, as a function of the bin width: it places every item in row
    // order and reports the used box.  Pure and cheap, so the width can be searched
    // instead of guessed.
    void packShelfInto(const UvShelfItems& items, double gap, double widthLimit,
        size_t boxCount, std::vector<Vector2>* offsets, double* passWidth, double* passHeight)
    {
        offsets->assign(boxCount, Vector2());
        double cursorX = 0.0;
        double cursorY = 0.0;
        double shelfHeight = 0.0;
        double usedW = 0.0;
        for (const size_t chart : items.order) {
            const double width = items.width[chart] + gap;
            const double height = items.height[chart] + gap;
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
    }

    struct UvShelfSearch {
        std::vector<Vector2> offsets;
        double usedWidth = 0.0;
        double usedHeight = 0.0;
    };

    // A cover is square, so the layout that wastes the least of it is the one whose
    // used box is square: area = fill * (min/max) and the square throws away
    // nothing.  The old code guessed the bin width from the total area and let the
    // height fall where it may, which measured 0.201 area at fill 0.62 - i.e. 0.33
    // of the square, two thirds of the texel budget spent on an aspect ratio
    // (texelPerQuad 10.5 where the same charts hold 27).
    //
    // So: sample a range of widths, keep the squarest used box, then refine twice
    // around it.  Twelve pure O(items) passes, no rasterisation.
    UvShelfSearch searchShelfWidth(const UvShelfItems& items, size_t boxCount,
        double widest, double totalArea, double gap)
    {
        UvShelfSearch search;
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
            packShelfInto(items, gap, width, boxCount, &trialOffsets, &passWidth, &passHeight);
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
        search.offsets = candidateOffsets;
        search.usedWidth = bestUsedWidth;
        search.usedHeight = bestUsedHeight;
        return search;
    }

} // namespace

size_t UvEdgeTable::endOfKey(size_t begin) const
{
    size_t end = begin + 1;
    while (end < owners.size() && owners[end].first == owners[begin].first)
        ++end;
    return end;
}

UvEdgeOwnerRange UvEdgeTable::ownersOfEdge(size_t first, size_t second) const
{
    const uint64_t key = (uint64_t)std::min(first, second) << 32 | (uint64_t)std::max(first, second);
    const auto begin = std::lower_bound(owners.begin(), owners.end(), key,
        [](const UvEdgeOwner& entry, uint64_t value) {
            return entry.first < value;
        });
    auto last = begin;
    while (last != owners.end() && last->first == key)
        ++last;
    return std::make_pair(begin, last);
}

UvEdgeTable buildUvEdgeTable(const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs)
{
    UvEdgeTable table;
    table.owners.reserve(faces.size() * 4);
    size_t packedVertexLimit = 0xffffffffu;
    bool packable = true;
    for (size_t faceIndex = 0; faceIndex < faces.size() && packable; ++faceIndex) {
        const auto& face = faces[faceIndex];
        if (face.size() < 3 || faceUvs[faceIndex].size() != face.size())
            continue;
        for (size_t corner = 0; corner < face.size(); ++corner) {
            const size_t first = face[corner];
            const size_t second = face[(corner + 1) % face.size()];
            if (first > packedVertexLimit || second > packedVertexLimit) {
                packable = false;
                break;
            }
            table.owners.push_back({ (uint64_t)std::min(first, second) << 32 | (uint64_t)std::max(first, second),
                std::make_pair(faceIndex, corner) });
        }
    }
    if (!packable)
        table.owners.clear();
    std::stable_sort(table.owners.begin(), table.owners.end(),
        [](const UvEdgeOwner& lhs, const UvEdgeOwner& rhs) {
            return lhs.first < rhs.first;
        });
    return table;
}

UvChartGrouping groupUvChartsByTranslation(const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const UvEdgeTable& edges,
    const std::vector<int>* inputChartOfFace,
    size_t maxChartFaces, double tolerance)
{
    // Faces are grouped into charts through the UV translation that carries one
    // face's UVs onto its neighbour's.  Corner UVs are per-triangle affine
    // extrapolations of the cover, so neighbours agree only up to a whole cover
    // cell: the translation is an integer vector.  Comparing the UVs directly,
    // without allowing that offset, finds one chart per face - which packs
    // without overlap but leaves a bake with a seam line on every edge.
    // How close two faces have to place their shared edge to count as one chart.
    // A quad's UV edge is one cover cell, so a tenth of a cell is well inside
    // "same chart" and well outside the difference between two charts; the cell
    // is estimated from the median shortest UV edge because the cover scale is
    // not known at this point and a fixed epsilon is wrong in every other unit.
    std::vector<double> shortestEdges;
    shortestEdges.reserve(faces.size());
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const auto& face = faces[faceIndex];
        const auto& cornerUvs = faceUvs[faceIndex];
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
    const UvEdgeOwnerArray& edgeOwners = edges.owners;
    for (size_t begin = 0; begin < edgeOwners.size();) {
        const size_t end = edges.endOfKey(begin);
        // Every branch below advances through the shared loop tail, so the body
        // is wrapped in a lambda that returns whether this key was used.
        const bool used = [&]() -> bool {
            if (end - begin != 2)
                return false;
            const auto [firstFace, firstCorner] = edgeOwners[begin].second;
            const auto [secondFace, secondCorner] = edgeOwners[begin + 1].second;
            const auto& firstFaceRef = faces[firstFace];
            const auto& secondFaceRef = faces[secondFace];
            const auto& firstUvs = faceUvs[firstFace];
            const auto& secondUvs = faceUvs[secondFace];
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
    UvChartGrouping grouping;
    grouping.chartOfFace.assign(faces.size(), (size_t)-1);
    grouping.offsetOfFace.assign(faces.size(), Vector2());
    std::vector<size_t>& chartOfFace = grouping.chartOfFace;
    std::vector<Vector2>& offsetOfFace = grouping.offsetOfFace;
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
    grouping.chartCount = chartCount;
    return grouping;
}

void rebuildChartFaceLists(const std::vector<size_t>& chartOfFace, size_t chartCount,
    size_t faceCount, std::vector<std::vector<size_t>>* chartFaces)
{
    chartFaces->assign(chartCount, std::vector<size_t>());
    for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
        const size_t chart = chartOfFace[faceIndex];
        if (chart < chartCount)
            (*chartFaces)[chart].push_back(faceIndex);
    }
}

size_t weldChartCorners(const std::vector<std::vector<size_t>>& faces,
    std::vector<std::vector<Vector2>>* faceUvs,
    const std::vector<std::vector<size_t>>& chartFaces,
    const std::vector<Vector2>& offsetOfFace)
{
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
    // accumulated in.  std::stable_sort, never tbb::parallel_sort: a parallel
    // sort would reorder visits of one key and break that equality.
    std::vector<std::pair<uint64_t, Vector2>> weldVisits;
    std::vector<size_t> weldOrder;
    std::vector<std::pair<uint64_t, std::pair<Vector2, size_t>>> summed;
    const size_t chartCount = chartFaces.size();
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
    return weldedVertices;
}

std::vector<UvChartBox> computeChartBoxes(const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<size_t>& chartOfFace,
    const std::vector<Vector2>& offsetOfFace,
    size_t chartCount)
{
    std::vector<UvChartBox> boxes(chartCount);
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const size_t chart = chartOfFace[faceIndex];
        if (chart >= chartCount)
            continue;
        UvChartBox& box = boxes[chart];
        const auto& cornerUvs = faceUvs[faceIndex];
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
    return boxes;
}

namespace {

    // Fill the shelf item list of one attempt: which charts have a box, how much they
    // cover, which of them are turned a quarter turn, and the order the shelf pass
    // walks them in (tallest first, ties by chart id).
    void resolveShelfItems(UvShelfLayout* layout, const std::vector<UvChartBox>& chartBoxes,
        UvShelfItems* items)
    {
        items->order.clear();
        items->order.reserve(chartBoxes.size());
        layout->totalArea = 0.0;
        for (size_t i = 0; i < chartBoxes.size(); ++i) {
            if (!chartBoxes[i].valid)
                continue;
            items->order.push_back(i);
            layout->totalArea += chartBoxes[i].width() * chartBoxes[i].height();
        }
        if (items->order.empty()) {
            layout->noUsableBox = true;
            return;
        }
        // Rotation, decided once per chart: a box that is taller than it is wide is
        // turned a quarter turn, so every shelf item is wider than it is tall.  The
        // UV transform is (u,v) -> (v - minV, maxU - u), a rotation (determinant +1),
        // so the winding of every face and the handedness of the layout are kept.
        // Without it the square search below cannot help: the bin can never be
        // narrower than the widest item, and one tall chart pins the whole layout
        // into a strip.
        layout->rotated.assign(chartBoxes.size(), 0);
        for (const size_t chart : items->order) {
            if (chartBoxes[chart].height() > chartBoxes[chart].width())
                layout->rotated[chart] = 1;
        }
        items->width.assign(chartBoxes.size(), 0.0);
        items->height.assign(chartBoxes.size(), 0.0);
        const auto itemWidth = [&chartBoxes, layout](size_t chart) {
            return layout->rotated[chart] ? chartBoxes[chart].height() : chartBoxes[chart].width();
        };
        const auto itemHeight = [&chartBoxes, layout](size_t chart) {
            return layout->rotated[chart] ? chartBoxes[chart].width() : chartBoxes[chart].height();
        };
        for (const size_t chart : items->order) {
            items->width[chart] = itemWidth(chart);
            items->height[chart] = itemHeight(chart);
        }
        std::sort(items->order.begin(), items->order.end(), [&](size_t first, size_t second) {
            const double firstHeight = itemHeight(first);
            const double secondHeight = itemHeight(second);
            if (firstHeight != secondHeight)
                return firstHeight > secondHeight;
            return first < second;
        });
    }

    // The shelf packing itself, and the search for the bin width that makes its used
    // box square.
    void packShelves(UvShelfLayout* layout, const std::vector<UvChartBox>& chartBoxes,
        const UvShelfItems& items, double margin, double paddingPixels, size_t bakeResolution)
    {
        double widest = 0.0;
        for (const size_t chart : items.order)
            widest = std::max(widest, items.width[chart]);
        // A negative margin is the relative form: 5% of the average item size per
        // unit of --uv-margin, so -1 is the historical 5%, -0.5 is 2.5% and -6 is
        // 30%.  An absolute gap cannot serve both ends - one chart of a whole island
        // and a thousand one-face items - without either overflowing the bin or
        // collapsing the layout into a sliver of the cover.
        const double averageItem = std::sqrt(layout->totalArea / (double)items.order.size());
        const bool pixelPadding = paddingPixels > 0.0 && bakeResolution > 0;
        if (pixelPadding) {
            // The border is fixed by the target texture; the shelf gap is in item
            // units and is solved below so the scaled gap still leaves the requested
            // number of pixels between islands.
            layout->border = std::min(0.24, paddingPixels / static_cast<double>(bakeResolution));
            layout->layoutGap = 2.0 * layout->border;
        } else {
            layout->layoutGap = (margin >= 0.0)
                ? std::max(1e-9, margin)
                : std::max(1e-9, -margin * 0.05 * averageItem);
            layout->border = layout->layoutGap;
        }

        layout->chartOffset.assign(chartBoxes.size(), Vector2());
        const auto runLayout = [&](double g) {
            const UvShelfSearch search = searchShelfWidth(items, chartBoxes.size(), widest,
                layout->totalArea, g);
            layout->chartOffset = search.offsets;
            layout->usedWidth = search.usedWidth;
            layout->usedHeight = search.usedHeight;
            const double extent = std::max(std::max(layout->usedWidth, layout->usedHeight), 1e-9);
            const double usable = std::max(1e-6, 1.0 - 2.0 * layout->border);
            layout->scale = usable / extent;
        };
        runLayout(layout->layoutGap);
        if (pixelPadding) {
            // Two fixed-point passes: the first layout measures the scale, the next
            // widens the shelf gap so gap * scale is at least 2 * padding pixels.
            for (int pass = 0; pass < 3; ++pass) {
                const double needed = 2.0 * layout->border / std::max(layout->scale, 1e-9);
                if (needed <= layout->layoutGap * 1.001)
                    break;
                layout->layoutGap = needed;
                runLayout(layout->layoutGap);
            }
        }
        layout->packedItems = items.order.size();
        layout->chartBoxes = chartBoxes.size();
    }

} // namespace

UvShelfLayout packChartBoxes(std::vector<UvChartBox> boxes,
    double margin, double paddingPixels, size_t bakeResolution)
{
    // Shelf packing by decreasing height, into a bin whose width is searched
    // for a *square* result.
    //
    // A width of sqrt(total box area) * 1.15 is a reasonable guess for a bin and
    // a wrong target for a cover: the shelf pass then grows downwards until
    // every item is placed, and the used box comes out 3:1 (measured 0.201 area
    // at fill 0.6176, i.e. 0.33 of the square actually used).  The cover is a
    // square, so two thirds of the texel budget is thrown away by the *shape* of
    // the layout, not by the packing: texelPerQuad 10.5 where the same charts
    // could hold 31.
    //
    // The search is four to eight passes of the same shelf packing, each one
    // correcting the bin width towards a square by the square root of the current
    // height/width ratio, damped so it cannot oscillate.  Each pass is O(items),
    // which is nothing next to the overlap rasterisation that follows it, and the
    // pass with the smallest enclosing square is the one kept.
    UvShelfLayout layout;
    layout.boxes = std::move(boxes);
    const std::vector<UvChartBox>& chartBoxes = layout.boxes;
    UvShelfItems items;
    resolveShelfItems(&layout, chartBoxes, &items);
    if (layout.noUsableBox)
        return layout;
    packShelves(&layout, chartBoxes, items, margin, paddingPixels, bakeResolution);
    return layout;
}

void applyShelfLayout(const std::vector<std::vector<size_t>>& faces,
    std::vector<std::vector<Vector2>>* faceUvs,
    const std::vector<size_t>& chartOfFace,
    const std::vector<Vector2>& offsetOfFace,
    const UvShelfLayout& layout)
{
    // Apply: every corner of a chart moves by the same scale and offset (and the
    // same quarter turn, when it got one), which is what keeps the chart's internal
    // shape - and the seam agreements inside it - intact.  The turn is a rotation,
    // never a mirror: a mirrored chart would bake with an inverted normal map.
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const size_t chart = chartOfFace[faceIndex];
        if (chart >= layout.boxes.size() || !layout.boxes[chart].valid)
            continue;
        const UvChartBox& box = layout.boxes[chart];
        const bool turned = chart < layout.rotated.size() && layout.rotated[chart] != 0;
        const Vector2 origin(layout.border + layout.chartOffset[chart].x() * layout.scale,
            layout.border + layout.chartOffset[chart].y() * layout.scale);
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
            uv = Vector2(localU * layout.scale + origin.x(), localV * layout.scale + origin.y());
        }
    }
}

bool isLayoutBetter(const UvBestLayout& best, size_t faceCount, const UvLayoutNumbers& current)
{
    // Keep the best layout of the loop, not the last one: a cut can cost more
    // than it buys on a chart whose box was fine, and the attempt that follows
    // it must not be able to ship a worse layout than the one before it.
    // The seam budget is the hard constraint and the overlap target the soft
    // one, in that order.  Refusing only to *update* the best layout when the new
    // one was out of budget would let a run whose first layout is already over
    // (rp20: the cover's own chart cut costs 842 seams per 1000 faces) ship an
    // out-of-budget layout and still report overlapTargetReached: true - two
    // facts that contradict each other with nothing in the report saying which
    // one gave way.  Hence the ranking is (in budget, then overlap) and the
    // reason travels with the result.
    const bool withinSeamBudget = faceCount == 0
        || current.seamsPer1kFaces <= UvSeamBudgetPer1kFaces;
    bool better = !best.valid;
    if (best.valid) {
        const bool bestWithinBudget = faceCount == 0
            || best.seamsPer1k <= UvSeamBudgetPer1kFaces;
        if (withinSeamBudget != bestWithinBudget)
            better = withinSeamBudget;
        else if (withinSeamBudget)
            better = current.overlapPct < best.overlap - 1e-9;
        else
            // Nothing is in budget: ship the cheapest cut the loop found, and
            // only break a seam tie on overlap.  Spending more seams for less
            // overlap here would move away from the budget that is the point.
            better = current.seamsPer1kFaces < best.seamsPer1k - 1e-9
                || (std::fabs(current.seamsPer1kFaces - best.seamsPer1k) <= 1e-9
                    && current.overlapPct < best.overlap - 1e-9);
    }
    return better;
}

// Adopt the best layout the attempt loop measured.  The loop mutates
// chartOfFace/offsetOfFace as it repairs, so the arrays that describe the
// returned UVs have to be restored together with the numbers; returns whether
// anything was restored.
bool restoreBestLayout(const UvBestLayout& best, UvLayoutNumbers* carry,
    std::vector<std::vector<Vector2>>* faceUvs,
    std::vector<size_t>* chartOfFace,
    std::vector<Vector2>* offsetOfFace)
{
    if (!best.valid || !(best.overlap < carry->overlapPct - 1e-9))
        return false;
    *faceUvs = best.uvs;
    *chartOfFace = best.chartOfFace;
    *offsetOfFace = best.offsetOfFace;
    carry->chartCount = best.chartCount;
    carry->overlapPct = best.overlap;
    carry->attempts = best.attempts;
    carry->packedItems = best.packedItems;
    carry->chartBoxes = best.chartBoxes;
    carry->splitCharts = best.splitCharts;
    carry->splitPieces = best.splitPieces;
    carry->splitFaces = best.splitFaces;
    carry->scale = best.scale;
    carry->usedWidth = best.usedWidth;
    carry->usedHeight = best.usedHeight;
    carry->totalArea = best.totalArea;
    carry->seams = best.seams;
    carry->seamsPer1kFaces = best.seamsPer1k;
    return true;
}

void rememberLayout(UvBestLayout* best, const UvLayoutNumbers& current,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<size_t>& chartOfFace,
    const std::vector<Vector2>& offsetOfFace)
{
    best->valid = true;
    best->overlap = current.overlapPct;
    best->seams = current.seams;
    best->seamsPer1k = current.seamsPer1kFaces;
    best->attempts = current.attempts;
    best->packedItems = current.packedItems;
    best->chartBoxes = current.chartBoxes;
    best->chartCount = current.chartCount;
    best->splitCharts = current.splitCharts;
    best->splitPieces = current.splitPieces;
    best->splitFaces = current.splitFaces;
    best->scale = current.scale;
    best->fillRatio = (current.usedWidth * current.usedHeight) > 0.0
        ? current.totalArea / (current.usedWidth * current.usedHeight)
        : 0.0;
    best->usedWidth = current.usedWidth;
    best->usedHeight = current.usedHeight;
    best->totalArea = current.totalArea;
    best->uvs = faceUvs;
    best->chartOfFace = chartOfFace;
    best->offsetOfFace = offsetOfFace;
}

UvPackResult packUvChartsByMaterial(const std::vector<std::vector<size_t>>& faces,
    std::vector<std::vector<Vector2>>* faceUvs,
    std::vector<Vector2>* vertexUvs,
    double margin, size_t maxChartFaces, int repairAttempts,
    bool splitSelfOverlap, double overlapTarget,
    const std::vector<int>* inputChartOfFace,
    double paddingPixels, size_t bakeResolution,
    const std::vector<int>* faceMaterialIds)
{
    // With --uv-pack-by-material every material slot gets its own atlas, so the
    // whole-layout numbers below describe one slot at a time and the caller reads
    // the worst of them.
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
        // Nothing was packed: return the default result, not the aggregate, so
        // the caller sees fillRatio 0 with the reason instead of a 1.0 that no
        // layout produced.
        UvPackResult empty;
        empty.skipReason = "no face carried a material slot to pack by";
        return empty;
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

} // namespace AutoRemesher::detail
