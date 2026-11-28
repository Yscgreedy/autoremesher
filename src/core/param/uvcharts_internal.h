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

// Helpers the uv chart translation units share: the coverage grid the overlap
// numbers are measured on, the layout conflict attribution, and the island/seam
// topology measurement.  They used to be anonymous-namespace functions of the one
// 2.3k line uvcharts.cpp; they are inline here so packing, statistics and the
// chart splitter can each include them without owning a copy.
#ifndef AUTO_REMESHER_UV_CHARTS_INTERNAL_H
#define AUTO_REMESHER_UV_CHARTS_INTERNAL_H

#include <AutoRemesher/UvCharts>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <numeric>
#include <utility>
#include <vector>

namespace AutoRemesher {
namespace detail {

    // Cells per side of the cover square.  512 is what the independent
    // measurement of the exported OBJ uses, so the two can be compared directly;
    // coarser would under-report thin overlaps, finer costs time for texels no
    // bake resolution would ever ask for.
    const size_t UvCoverGridSize = 512;

    // Below this the fan triangle has no area left in double precision.  Such
    // triangles are dropped instead of rasterised: a folded quad paints a line
    // of cells that says nothing about overlap, and the count would depend on
    // which side of the fold the extra cell landed on.
    const double UvCoverMinDet = 1e-18;

    inline bool isFinite(const Vector2& uv)
    {
        return std::isfinite(uv.x()) && std::isfinite(uv.y());
    }

    // Rasterises one UV triangle into the coverage grid by testing cell centres.
    //
    // The edge functions are evaluated in cell units, scaled by the sign of the
    // determinant: that turns "inside" into "all three >= 0" for both winding
    // orders with no division per cell, and keeping them in cell units means the
    // per-cell work is one multiply-add per edge instead of two divisions.  The
    // terms are rebuilt from the cell index on every row rather than accumulated
    // across columns, because 512 accumulated steps of 1/512 drift by ~1e-13 and
    // would flip the cells whose centre sits on a shared edge.
    // faceOverlapCells, when given, counts the cells this triangle painted on top
    // of coverage that already existed - the attribution the repair pass needs to
    // know *which* faces fight over a texel, not just how many cells do.
    // cellIsland/cellCross/intraIslandCells/crossIslandCells, when given, turn the
    // same walk into an attribution: every cell remembers the island of the face
    // that claimed it first, and a cell claimed by a second island is counted once
    // as cross-island and leaves the intra-island tally.  The split is what tells
    // "this chart folds onto itself" (no packing can fix it) apart from "two chart
    // boxes were placed on top of each other" (a placement bug), and both sides
    // read it off the same grid as overlapPct, so the two shares add up to the
    // cells overlapPct counts.
    inline void rasterizeUvTriangle(std::vector<unsigned char>& cells,
        size_t& coveredCells, size_t& overlappedCells,
        const Vector2& a, const Vector2& b, const Vector2& c, double det,
        size_t* faceOverlapCells = nullptr,
        std::vector<unsigned>* cellIsland = nullptr,
        std::vector<unsigned char>* cellCross = nullptr,
        size_t islandOfTriangle = 0,
        size_t* intraIslandCells = nullptr,
        size_t* crossIslandCells = nullptr)
    {
        const double grid = (double)UvCoverGridSize;
        const double sign = det > 0.0 ? 1.0 : -1.0;
        const double edge0X = sign * (b.y() - c.y());
        const double edge0Y = sign * (c.x() - b.x());
        const double edge1X = sign * (c.y() - a.y());
        const double edge1Y = sign * (a.x() - c.x());
        const double edge2 = std::fabs(det) * grid;
        const double anchorX = c.x() * grid;
        const double anchorY = c.y() * grid;

        // Clipped, not clamped: only the part of the triangle that is inside the
        // cover is measured.  The clamp to the grid range happens on the double
        // value before the cast, so a model with UVs in the thousands cannot
        // overflow the integer range (and a wildly out-of-range triangle simply
        // covers nothing).
        const double lowU = std::min(a.x(), std::min(b.x(), c.x())) * grid;
        const double highU = std::max(a.x(), std::max(b.x(), c.x())) * grid;
        const double lowV = std::min(a.y(), std::min(b.y(), c.y())) * grid;
        const double highV = std::max(a.y(), std::max(b.y(), c.y())) * grid;
        const double firstX = std::max(0.0, std::min(grid - 1.0, std::floor(lowU)));
        const double lastX = std::max(0.0, std::min(grid - 1.0, std::floor(highU)));
        const double firstY = std::max(0.0, std::min(grid - 1.0, std::floor(lowV)));
        const double lastY = std::max(0.0, std::min(grid - 1.0, std::floor(highV)));
        if (!(firstX <= lastX) || !(firstY <= lastY))
            return;
        const size_t firstColumn = (size_t)firstX;
        const size_t lastColumn = (size_t)lastX;
        const size_t firstRow = (size_t)firstY;
        const size_t lastRow = (size_t)lastY;

        for (size_t row = firstRow; row <= lastRow; ++row) {
            const double offsetY = ((double)row + 0.5) - anchorY;
            const double rowBase0 = edge0X * (0.5 - anchorX) + edge0Y * offsetY;
            const double rowBase1 = edge1X * (0.5 - anchorX) + edge1Y * offsetY;
            unsigned char* cell = &cells[row * UvCoverGridSize];
            for (size_t column = firstColumn; column <= lastColumn; ++column) {
                const double edge0 = rowBase0 + edge0X * (double)column;
                const double edge1 = rowBase1 + edge1X * (double)column;
                if (edge0 < 0.0 || edge1 < 0.0 || (edge2 - edge0 - edge1) < 0.0)
                    continue;
                const size_t index = row * UvCoverGridSize + column;
                if (0 == cell[column]) {
                    cell[column] = 1;
                    ++coveredCells;
                    if (nullptr != cellIsland)
                        (*cellIsland)[index] = (unsigned)islandOfTriangle;
                } else {
                    if (1 == cell[column]) {
                        cell[column] = 2;
                        ++overlappedCells;
                        if (nullptr != cellIsland) {
                            if ((*cellIsland)[index] == (unsigned)islandOfTriangle) {
                                ++*intraIslandCells;
                            } else {
                                (*cellCross)[index] = 1;
                                ++*crossIslandCells;
                            }
                        }
                    } else if (nullptr != cellIsland) {
                        // A third claimant: the cell counts once either way, but a
                        // cell that was intra-island becomes cross-island the moment
                        // another island reaches it.
                        if (0 == (*cellCross)[index]
                            && (*cellIsland)[index] != (unsigned)islandOfTriangle) {
                            (*cellCross)[index] = 1;
                            --*intraIslandCells;
                            ++*crossIslandCells;
                        }
                    }
                    if (nullptr != faceOverlapCells)
                        ++*faceOverlapCells;
                }
            }
        }
    }

    // Union-find over face indices; the UV packing only needs "same chart or
    // not", and a parent array is both faster and easier to make deterministic
    // than a hash of chart members.
    inline size_t findChartRoot(std::vector<size_t>& parent, size_t index)
    {
        size_t root = index;
        while (parent[root] != root)
            root = parent[root];
        while (parent[index] != root) {
            const size_t next = parent[index];
            parent[index] = root;
            index = next;
        }
        return root;
    }

    inline void uniteChart(std::vector<size_t>& parent, size_t first, size_t second)
    {
        const size_t firstRoot = findChartRoot(parent, first);
        const size_t secondRoot = findChartRoot(parent, second);
        if (firstRoot == secondRoot)
            return;
        // Smaller index wins, so the representative does not depend on the order
        // the edges happened to be visited in.
        if (firstRoot < secondRoot)
            parent[secondRoot] = firstRoot;
        else
            parent[firstRoot] = secondRoot;
    }

    // Overlap of a whole layout, attributed to the faces that caused it.
    //
    // Same grid and same fan triangulation as collectUvStats, so the number this
    // reports for a packed layout is the number the CLI measures on the exported
    // file.  On top of the percentage it keeps three things the repair pass needs
    // and a reader of the report wants:
    // - guiltyFaces: the double-covered cells each face claimed *on top of* a cell
    //   someone (or itself) had already painted, which is the ranking a face-by-face
    //   repair splits by;
    // - conflicts: the pairs of faces that actually fought over a cell.  The chart
    //   splitter treats these as "must not share a piece": two faces that share a
    //   texel cannot be in the same chart and also have zero overlap, whatever the
    //   packer does with the chart's box;
    // - intra/cross totals: whether the residual is one chart arguing with itself
    //   (no packing can fix that) or two charts sharing a texel (packing can).  The
    //   consumer measured 98.6-99.7% intra on its assets, which is why repacking
    //   alone never took the number to zero.
    struct LayoutOverlap {
        // Every counter here describes cells, not claims: a texel claimed by four
        // triangles is one overlapped cell, so overlappedCells <= coveredCells and
        // overlapPct <= 100 by construction.  It used to count claims, which is how
        // this number came to disagree with the one collectUvStats measures on the
        // same layout (audit/uvoverlap_probe.cpp).  guiltyFaces is the exception --
        // it counts claims, because the repair pass ranks how hard a face fought.
        double overlapPct = 0.0;
        size_t coveredCells = 0;
        size_t overlappedCells = 0;
        size_t intraCells = 0;
        size_t crossCells = 0;
        std::vector<size_t> guiltyFaces;
        std::vector<std::pair<size_t, size_t>> conflicts;
        // Per chart id: cells it was the first to claim, and cells one of its faces
        // claimed on top of somebody.  Their ratio is the "this chart is 40% overlap"
        // number a caller needs to decide which chart to cut by hand, and it costs
        // two counters in a pass that was already running.
        std::vector<size_t> chartCoveredCells;
        std::vector<size_t> chartOverlapCells;
    };

    // Rasterises one UV triangle into an ownership grid: each cell remembers the
    // first face that claimed it, so the second claimant can be turned into an
    // overlap count, a conflict pair and an intra/cross classification in one pass.
    // claimCount is how many triangles have claimed each cell so far, capped at 2.
    // It exists so the counters below can describe *cells* rather than claims: see
    // the note on overlappedCells in LayoutOverlap.
    inline void rasterizeOwnedTriangle(std::vector<int>& owners, std::vector<unsigned char>& claimCount,
        LayoutOverlap* report,
        const std::vector<size_t>* chartOfFace,
        const Vector2& a, const Vector2& b, const Vector2& c, double det, size_t faceIndex)
    {
        const double grid = (double)UvCoverGridSize;
        const double sign = det > 0.0 ? 1.0 : -1.0;
        const double edge0X = sign * (b.y() - c.y());
        const double edge0Y = sign * (c.x() - b.x());
        const double edge1X = sign * (c.y() - a.y());
        const double edge1Y = sign * (a.x() - c.x());
        const double edge2 = std::fabs(det) * grid;
        const double anchorX = c.x() * grid;
        const double anchorY = c.y() * grid;

        const double lowU = std::min(a.x(), std::min(b.x(), c.x())) * grid;
        const double highU = std::max(a.x(), std::max(b.x(), c.x())) * grid;
        const double lowV = std::min(a.y(), std::min(b.y(), c.y())) * grid;
        const double highV = std::max(a.y(), std::max(b.y(), c.y())) * grid;
        const double firstX = std::max(0.0, std::min(grid - 1.0, std::floor(lowU)));
        const double lastX = std::max(0.0, std::min(grid - 1.0, std::floor(highU)));
        const double firstY = std::max(0.0, std::min(grid - 1.0, std::floor(lowV)));
        const double lastY = std::max(0.0, std::min(grid - 1.0, std::floor(highV)));
        if (!(firstX <= lastX) || !(firstY <= lastY))
            return;
        const size_t firstColumn = (size_t)firstX;
        const size_t lastColumn = (size_t)lastX;
        const size_t firstRow = (size_t)firstY;
        const size_t lastRow = (size_t)lastY;
        const size_t face = faceIndex;

        for (size_t row = firstRow; row <= lastRow; ++row) {
            const double offsetY = ((double)row + 0.5) - anchorY;
            const double rowBase0 = edge0X * (0.5 - anchorX) + edge0Y * offsetY;
            const double rowBase1 = edge1X * (0.5 - anchorX) + edge1Y * offsetY;
            int* cell = &owners[row * UvCoverGridSize];
            for (size_t column = firstColumn; column <= lastColumn; ++column) {
                const double edge0 = rowBase0 + edge0X * (double)column;
                const double edge1 = rowBase1 + edge1X * (double)column;
                if (edge0 < 0.0 || edge1 < 0.0 || (edge2 - edge0 - edge1) < 0.0)
                    continue;
                if (-1 == cell[column]) {
                    cell[column] = (int)face;
                    ++report->coveredCells;
                    if (nullptr != chartOfFace && chartOfFace->size() > face) {
                        const size_t chart = (*chartOfFace)[face];
                        if (chart < report->chartCoveredCells.size())
                            ++report->chartCoveredCells[chart];
                    }
                    continue;
                }
                const size_t owner = (size_t)cell[column];
                const size_t index = row * UvCoverGridSize + column;
                // Cells, not claims: a texel claimed by four triangles is one overlapped
                // cell.  Counting claims let overlapPct exceed 100% and made it a
                // different number from the one collectUvStats measures on the same
                // layout -- see audit/uvoverlap_probe.cpp, which exists because the two
                // were only ever compared in a comment.  guiltyFaces still counts every
                // claim, because the repair pass ranks who fought, not only where.
                const unsigned repeats = claimCount[index] & 3u;
                const bool crossedChart = 0 != (claimCount[index] & 4u);
                const bool haveCharts = nullptr != chartOfFace && chartOfFace->size() > face
                    && chartOfFace->size() > owner;
                const bool sameChart = haveCharts
                    ? ((*chartOfFace)[face] == (*chartOfFace)[owner])
                    : true;
                if (0 == repeats) {
                    ++report->overlappedCells;
                    if (haveCharts && sameChart)
                        ++report->intraCells;
                    else if (haveCharts) {
                        ++report->crossCells;
                        claimCount[index] |= 4u;
                    }
                    if (nullptr != chartOfFace && chartOfFace->size() > face) {
                        const size_t chart = (*chartOfFace)[face];
                        if (chart < report->chartOverlapCells.size())
                            ++report->chartOverlapCells[chart];
                    }
                } else if (haveCharts && !crossedChart && !sameChart) {
                    // A third claimant from another chart turns an intra-chart cell into
                    // a cross-chart one; it still counts once, the same rule
                    // rasterizeUvTriangle applies with islands.
                    if (report->intraCells > 0)
                        --report->intraCells;
                    ++report->crossCells;
                    claimCount[index] |= 4u;
                }
                claimCount[index] = (unsigned char)((claimCount[index] & 4u)
                    | std::min(2u, repeats + 1u));
                if (!report->guiltyFaces.empty())
                    ++report->guiltyFaces[face];
                if (owner != face) {
                    const std::pair<size_t, size_t> pair = owner < face
                        ? std::make_pair(owner, face)
                        : std::make_pair(face, owner);
                    report->conflicts.push_back(pair);
                }
            }
        }
    }

    // Measures a layout from scratch.  chartOfFace, when given, is only used to
    // split the residual overlap into "one chart against itself" and "two charts",
    // never to group the layout itself.
    inline LayoutOverlap measureLayoutOverlap(const std::vector<std::vector<size_t>>& faces,
        const std::vector<std::vector<Vector2>>& faceUvs,
        const std::vector<size_t>* chartOfFace)
    {
        LayoutOverlap report;
        std::vector<int> owners(UvCoverGridSize * UvCoverGridSize, -1);
        std::vector<unsigned char> claimCount(UvCoverGridSize * UvCoverGridSize, 0);
        report.guiltyFaces.assign(faces.size(), 0);
        if (nullptr != chartOfFace && !chartOfFace->empty()) {
            size_t largestChart = 0;
            for (const size_t chart : *chartOfFace)
                largestChart = std::max(largestChart, chart);
            report.chartCoveredCells.assign(largestChart + 1, 0);
            report.chartOverlapCells.assign(largestChart + 1, 0);
        }
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const auto& face = faces[faceIndex];
            if (faceIndex >= faceUvs.size())
                continue;
            const auto& cornerUvs = faceUvs[faceIndex];
            if (face.size() < 3 || cornerUvs.size() != face.size())
                continue;
            for (size_t corner = 1; corner + 1 < face.size(); ++corner) {
                const Vector2& a = cornerUvs[0];
                const Vector2& b = cornerUvs[corner];
                const Vector2& c = cornerUvs[corner + 1];
                const double det = (b.x() - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (b.y() - a.y());
                if (std::fabs(det) < UvCoverMinDet)
                    continue;
                if (!isFinite(a) || !isFinite(b) || !isFinite(c))
                    continue;
                rasterizeOwnedTriangle(owners, claimCount, &report, chartOfFace, a, b, c, det,
                    faceIndex);
            }
        }
        report.overlapPct = report.coveredCells > 0
            ? 100.0 * (double)report.overlappedCells / (double)report.coveredCells
            : 0.0;
        // One entry per face pair: the splitter asks "may these two share a piece",
        // and a pair that fought over forty cells answers that question once.
        std::sort(report.conflicts.begin(), report.conflicts.end());
        report.conflicts.erase(std::unique(report.conflicts.begin(), report.conflicts.end()),
            report.conflicts.end());
        return report;
    }

    // Cuts every chart into connected pieces whose faces do not overlap each other.
    //
    // This is the repair that actually reaches a low overlap.  A chart's faces are
    // laid out by the cover's own per-face affine patches, and inside a chart those
    // patches can disagree (a thin band, a fold, a cover cell that lands on its
    // neighbour) by a sliver of a texel: measured on a 20,113-face remesh, 98.6% of
    // all double-covered cells are two faces of the *same* chart.  No arrangement of
    // chart boxes can fix that - a chart's box is rigid, so the two faces keep
    // fighting inside it - which is why the face-by-face repair pass stalled at 5
    // attempts while the number sat at 10%: it was splitting the 1.4% that packing
    // could fix and paying a seam on every edge for it.
    //
    // So: build the conflict graph of the layout (two faces that shared a texel
    // cannot be in one piece), then grow connected pieces through the mesh
    // adjacency and refuse to add a face whose conflict neighbour is already in the
    // piece being grown.  Each piece is a normal chart afterwards: one box, packed
    // with the others, and its faces no longer overlap anything.  The cost is the
    // seams along the new piece borders - the cuts follow the conflicts instead of
    // surrounding every face, which is the 4-14% the consumer measured rather than
    // the 100% a per-face split costs.
    //
    // Growth order is face index over a stack, so the same layout always produces
    // the same pieces.
    inline size_t splitChartsAtSelfOverlap(const std::vector<std::vector<size_t>>& faces,
        const std::vector<std::pair<size_t, size_t>>& conflicts,
        std::vector<size_t>* chartOfFace, std::vector<Vector2>* offsetOfFace,
        size_t* chartCount, size_t* splitCharts, size_t* splitPieces, size_t* splitFaces)
    {
        const size_t faceCount = faces.size();
        if (0 == faceCount || nullptr == chartOfFace || chartOfFace->size() != faceCount)
            return 0;
        if (conflicts.empty())
            return 0;

        // Mesh adjacency, restricted to the pairs that are in the same chart: a
        // piece has to be connected through edges, and growing across a chart
        // border would merge two charts that the cover deliberately cut apart.
        std::vector<std::vector<size_t>> neighbours(faceCount);
        {
            std::map<std::pair<size_t, size_t>, std::vector<size_t>> edgeFaces;
            for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
                const std::vector<size_t>& face = faces[faceIndex];
                for (size_t corner = 0; corner < face.size(); ++corner) {
                    const size_t a = face[corner];
                    const size_t b = face[(corner + 1) % face.size()];
                    edgeFaces[std::make_pair(std::min(a, b), std::max(a, b))].push_back(faceIndex);
                }
            }
            for (const auto& entry : edgeFaces) {
                if (entry.second.size() != 2)
                    continue;
                const size_t first = entry.second[0];
                const size_t second = entry.second[1];
                if ((*chartOfFace)[first] != (*chartOfFace)[second])
                    continue;
                neighbours[first].push_back(second);
                neighbours[second].push_back(first);
            }
        }

        // Only conflicts inside one chart can be fixed by cutting that chart: two
        // charts fighting over a texel are a packing problem, and the packer never
        // puts two boxes on top of each other, so a cross-chart pair here is a
        // rasterisation sliver on a box border.
        std::vector<std::vector<size_t>> conflictNeighbours(faceCount);
        for (const auto& pair : conflicts) {
            if (pair.first >= faceCount || pair.second >= faceCount)
                continue;
            if ((*chartOfFace)[pair.first] != (*chartOfFace)[pair.second])
                continue;
            conflictNeighbours[pair.first].push_back(pair.second);
            conflictNeighbours[pair.second].push_back(pair.first);
        }

        // Faces of each chart, in face order, so the walk below is deterministic.
        // The count is copied: the walk below numbers every piece it creates by
        // raising *chartCount, so reading the live value as a loop bound walks past
        // the end of chartFaces (which is how this pass first shipped as an access
        // violation instead of a layout).
        const size_t chartCountAtEntry = *chartCount;
        std::vector<std::vector<size_t>> chartFaces(chartCountAtEntry);
        for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
            const size_t chart = (*chartOfFace)[faceIndex];
            if (chart < chartCountAtEntry)
                chartFaces[chart].push_back(faceIndex);
        }

        std::vector<size_t> pieceOf(faceCount, (size_t)-1);
        std::vector<size_t> pending;
        size_t newlySplitCharts = 0;
        size_t newlyCreatedPieces = 0;
        size_t movedFaces = 0;
        for (size_t chart = 0; chart < chartCountAtEntry; ++chart) {
            const std::vector<size_t>& members = chartFaces[chart];
            if (members.size() < 2)
                continue;
            bool chartHasConflict = false;
            for (const size_t faceIndex : members) {
                if (!conflictNeighbours[faceIndex].empty()) {
                    chartHasConflict = true;
                    break;
                }
            }
            if (!chartHasConflict)
                continue;
            size_t piecesOfThisChart = 0;
            for (const size_t seed : members) {
                if ((size_t)-1 != pieceOf[seed])
                    continue;
                // The first piece keeps the chart's own id: a chart that does not need
                // cutting must keep its numbering, and the report names charts by id.
                const size_t piece = (0 == piecesOfThisChart) ? chart : (*chartCount)++;
                if (piecesOfThisChart > 0) {
                    ++newlyCreatedPieces;
                    // The per-face offsets stay as they are: a piece is a subset of
                    // one chart and keeps that chart's frame, so every face of it is
                    // already described in one consistent box.
                    (void)offsetOfFace;
                }
                ++piecesOfThisChart;
                pieceOf[seed] = piece;
                pending.clear();
                pending.push_back(seed);
                while (!pending.empty()) {
                    const size_t current = pending.back();
                    pending.pop_back();
                    for (const size_t neighbour : neighbours[current]) {
                        if ((size_t)-1 != pieceOf[neighbour])
                            continue;
                        if ((*chartOfFace)[neighbour] != chart)
                            continue;
                        bool conflicts = false;
                        for (const size_t enemy : conflictNeighbours[neighbour]) {
                            if (pieceOf[enemy] == piece) {
                                conflicts = true;
                                break;
                            }
                        }
                        if (conflicts)
                            continue;
                        pieceOf[neighbour] = piece;
                        pending.push_back(neighbour);
                    }
                }
            }
            if (piecesOfThisChart > 1) {
                ++newlySplitCharts;
                for (const size_t faceIndex : members) {
                    if (pieceOf[faceIndex] != chart) {
                        (*chartOfFace)[faceIndex] = pieceOf[faceIndex];
                        ++movedFaces;
                    }
                }
            } else {
                // Nothing to do: the chart could not be cut (a single conflict pair
                // with no adjacency to grow through) and keeps its id.
                for (const size_t faceIndex : members)
                    pieceOf[faceIndex] = (size_t)-1;
            }
        }
        if (nullptr != splitCharts)
            *splitCharts += newlySplitCharts;
        if (nullptr != splitPieces)
            *splitPieces += newlyCreatedPieces;
        if (nullptr != splitFaces)
            *splitFaces += movedFaces;
        return newlyCreatedPieces;
    }

    // Coordinate equality, with the 1e-6 the reference measurement uses.  The OBJ
    // writer prints 17 significant digits, so this compares real numbers and not a
    // text rounding artifact; two corners of one chart agree to ~1e-12.
    inline bool uvCornersAgree(const Vector2& first, const Vector2& second)
    {
        return std::fabs(first.x() - second.x()) <= 1e-6
            && std::fabs(first.y() - second.y()) <= 1e-6;
    }

    // Islands, seams and the texel budget of the layout, measured the way an
    // outside tool measures the written file: union-find over the faces, joined
    // across every manifold edge whose two faces agree on the UVs at both ends.
    inline void measureUvLayoutTopology(const std::vector<std::vector<size_t>>& faces,
        const std::vector<std::vector<Vector2>>& faceUvs, UvStats* stats,
        std::vector<size_t>* islandOfFace = nullptr)
    {
        const size_t faceCount = faces.size();
        stats->islands = 0;
        stats->seams = 0;
        stats->seamsPer1kFaces = 0.0;
        stats->texelPerQuad = 0.0;
        stats->requiredRes16Texel = 0.0;
        if (0 == faceCount)
            return;

        // Only faces with one UV per corner are laid out at all; the rest are the
        // stray count collectUvStats already reports, and they would otherwise weld
        // islands together through a face that has no UVs to disagree about.
        std::vector<unsigned char> laidOut(faceCount, 0);
        for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
            if (faceIndex < faceUvs.size() && faceUvs[faceIndex].size() == faces[faceIndex].size())
                laidOut[faceIndex] = 1;
        }

        // Edge -> the faces that use it.  A std::map keyed by the ordered index pair
        // keeps the walk independent of any hash order, so the same mesh always
        // reports the same islands.
        std::map<std::pair<size_t, size_t>, std::vector<size_t>> edgeFaces;
        for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
            if (!laidOut[faceIndex])
                continue;
            const std::vector<size_t>& face = faces[faceIndex];
            for (size_t corner = 0; corner < face.size(); ++corner) {
                const size_t a = face[corner];
                const size_t b = face[(corner + 1) % face.size()];
                edgeFaces[std::make_pair(std::min(a, b), std::max(a, b))].push_back(faceIndex);
            }
        }

        std::vector<size_t> parent(faceCount);
        for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex)
            parent[faceIndex] = faceIndex;
        const auto findRoot = [&parent](size_t index) {
            size_t root = index;
            while (parent[root] != root)
                root = parent[root];
            while (parent[index] != root) {
                const size_t next = parent[index];
                parent[index] = root;
                index = next;
            }
            return root;
        };
        const auto unite = [&parent, &findRoot](size_t first, size_t second) {
            const size_t firstRoot = findRoot(first);
            const size_t secondRoot = findRoot(second);
            if (firstRoot == secondRoot)
                return;
            if (firstRoot < secondRoot)
                parent[secondRoot] = firstRoot;
            else
                parent[firstRoot] = secondRoot;
        };

        // Two faces are in the same island when the UVs agree at both ends of the
        // edge they share.  Compared by coordinate, never by vt index: every corner
        // of our own files carries its own vt, so index equality would report one
        // island per face for every layout.  The tolerance is the reference one.
        const double uvTolerance = 1e-6;
        size_t seamCount = 0;
        for (const auto& entry : edgeFaces) {
            const std::vector<size_t>& owners = entry.second;
            if (owners.size() < 2)
                continue;
            if (owners.size() > 2) {
                // A non-manifold edge joins nothing and is not a seam: neither
                // "one island" nor "cut here" describes what a baker sees.
                continue;
            }
            const std::pair<size_t, size_t>& key = entry.first;
            const size_t firstFace = owners[0];
            const size_t secondFace = owners[1];
            size_t firstA = (size_t)-1;
            size_t firstB = (size_t)-1;
            size_t secondA = (size_t)-1;
            size_t secondB = (size_t)-1;
            const std::vector<size_t>& firstCorners = faces[firstFace];
            const std::vector<size_t>& secondCorners = faces[secondFace];
            for (size_t corner = 0; corner < firstCorners.size(); ++corner) {
                const size_t vertex = firstCorners[corner];
                const size_t next = firstCorners[(corner + 1) % firstCorners.size()];
                if ((vertex == key.first && next == key.second)
                    || (vertex == key.second && next == key.first)) {
                    firstA = corner;
                    firstB = (corner + 1) % firstCorners.size();
                    break;
                }
            }
            for (size_t corner = 0; corner < secondCorners.size(); ++corner) {
                const size_t vertex = secondCorners[corner];
                const size_t next = secondCorners[(corner + 1) % secondCorners.size()];
                if ((vertex == key.first && next == key.second)
                    || (vertex == key.second && next == key.first)) {
                    secondA = corner;
                    secondB = (corner + 1) % secondCorners.size();
                    break;
                }
            }
            if (firstA == (size_t)-1 || secondA == (size_t)-1)
                continue;
            const Vector2& firstUvA = faceUvs[firstFace][firstA];
            const Vector2& firstUvB = faceUvs[firstFace][firstB];
            // The two faces walk the shared edge in opposite directions on a
            // consistently oriented mesh, so the comparison has to try both ends.
            const Vector2& secondUvA = faceUvs[secondFace][secondA];
            const Vector2& secondUvB = faceUvs[secondFace][secondB];
            const bool forward = std::fabs(firstUvA.x() - secondUvB.x()) <= uvTolerance
                && std::fabs(firstUvA.y() - secondUvB.y()) <= uvTolerance
                && std::fabs(firstUvB.x() - secondUvA.x()) <= uvTolerance
                && std::fabs(firstUvB.y() - secondUvA.y()) <= uvTolerance;
            const bool backward = std::fabs(firstUvA.x() - secondUvA.x()) <= uvTolerance
                && std::fabs(firstUvA.y() - secondUvA.y()) <= uvTolerance
                && std::fabs(firstUvB.x() - secondUvB.x()) <= uvTolerance
                && std::fabs(firstUvB.y() - secondUvB.y()) <= uvTolerance;
            if (forward || backward)
                unite(firstFace, secondFace);
            else
                ++seamCount;
        }

        std::vector<size_t> roots;
        roots.reserve(faceCount);
        for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
            if (laidOut[faceIndex])
                roots.push_back(findRoot(faceIndex));
        }
        std::sort(roots.begin(), roots.end());
        roots.erase(std::unique(roots.begin(), roots.end()), roots.end());

        // The island of every face, in root order: the overlap attribution groups
        // its cells by this id, and an outside tool that reads the file back gets
        // the same partition from the same rule.
        if (nullptr != islandOfFace) {
            islandOfFace->assign(faceCount, (size_t)-1);
            for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
                if (!laidOut[faceIndex])
                    continue;
                const auto found = std::lower_bound(roots.begin(), roots.end(),
                    findRoot(faceIndex));
                if (found != roots.end() && *found == findRoot(faceIndex))
                    (*islandOfFace)[faceIndex] = (size_t)(found - roots.begin());
            }
        }

        stats->islands = roots.size();
        stats->seams = seamCount;
        stats->seamsPer1kFaces = 1000.0 * (double)seamCount / (double)faceCount;
        stats->itemsPer1kFaces = 1000.0 * (double)roots.size() / (double)faceCount;

        // The texture budget the layout implies: both numbers come from the
        // analytic area, so they are an upper bound on what a mask bake hits, and
        // requiredRes16Texel is resolution independent by construction.  They are
        // computed here rather than in the caller so every entry point that measures
        // a layout reports the same pair.
        if (stats->area > 0.0) {
            stats->texelPerQuad = stats->area * UvTexelBudgetResolution * UvTexelBudgetResolution
                / (double)faceCount;
            stats->requiredRes16Texel = std::sqrt(16.0 * (double)faceCount / stats->area);
        } else {
            stats->texelPerQuad = 0.0;
            stats->requiredRes16Texel = 0.0;
        }
    }

    inline double uvDistance(const Vector2& first, const Vector2& second)
    {
        const double du = first.x() - second.x();
        const double dv = first.y() - second.y();
        return std::sqrt(du * du + dv * dv);
    }

} // namespace detail
} // namespace AutoRemesher

#endif
