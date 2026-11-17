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
#include <AutoRemesher/UvCharts>
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <utility>
#include <vector>

namespace AutoRemesher {

namespace {

    struct EdgeCorner {
        size_t face = 0;
        size_t corner = 0;
    };

    double uvDistance(const Vector2& first, const Vector2& second)
    {
        const double du = first.x() - second.x();
        const double dv = first.y() - second.y();
        return std::sqrt(du * du + dv * dv);
    }

}

ChartSplit splitAtChartSeams(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<int>& faceCharts,
    double uvScale)
{
    ChartSplit result;
    result.vertices = vertices;
    result.faces = faces;
    if (faces.empty() || faceUvs.size() != faces.size())
        return result;

    if (!(uvScale > 0.0)) {
        bool have = false;
        double minU = 0.0;
        double maxU = 0.0;
        double minV = 0.0;
        double maxV = 0.0;
        for (const auto& faceUvsOfFace : faceUvs) {
            for (const auto& uv : faceUvsOfFace) {
                minU = have ? std::min(minU, uv.x()) : uv.x();
                maxU = have ? std::max(maxU, uv.x()) : uv.x();
                minV = have ? std::min(minV, uv.y()) : uv.y();
                maxV = have ? std::max(maxV, uv.y()) : uv.y();
                have = true;
            }
        }
        uvScale = have ? std::max(maxU - minU, maxV - minV) : 1.0;
    }
    if (!(uvScale > 0.0))
        uvScale = 1.0;
    // 1% of the UV extent: an independent per-face evaluation of the same chart
    // disagrees by ~1e-3 (extrapolation error), while a cover seam is a whole
    // cell away (>= 0.3 here), so this separates the two without merging charts.
    const double tolerance = 1e-2 * uvScale;

    // Two faces belong to the same chart when their UVs agree on the edge they
    // share.  Across a cover seam the values differ by a whole cell, which is
    // orders of magnitude above this tolerance.
    std::vector<size_t> parent(faces.size());
    std::iota(parent.begin(), parent.end(), 0);
    std::vector<size_t> rank(faces.size(), 0);
    const auto findRoot = [&parent](size_t index) {
        while (parent[index] != index) {
            parent[index] = parent[parent[index]];
            index = parent[index];
        }
        return index;
    };
    const auto unite = [&](size_t first, size_t second) {
        size_t a = findRoot(first);
        size_t b = findRoot(second);
        if (a == b)
            return;
        if (rank[a] < rank[b])
            std::swap(a, b);
        parent[b] = a;
        if (rank[a] == rank[b])
            ++rank[a];
    };

    std::map<std::pair<size_t, size_t>, std::vector<EdgeCorner>> edges;
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const auto& face = faces[faceIndex];
        if (faceUvs[faceIndex].size() != face.size())
            continue;
        for (size_t i = 0; i < face.size(); ++i) {
            size_t first = face[i];
            size_t second = face[(i + 1) % face.size()];
            if (first > second)
                std::swap(first, second);
            edges[{ first, second }].push_back({ faceIndex, i });
        }
    }

    const auto uvAt = [&](size_t faceIndex, size_t vertex) -> const Vector2* {
        const auto& face = faces[faceIndex];
        const auto& uvs = faceUvs[faceIndex];
        for (size_t i = 0; i < face.size(); ++i) {
            if (face[i] == vertex)
                return &uvs[i];
        }
        return nullptr;
    };

    for (const auto& edge : edges) {
        if (edge.second.size() != 2)
            continue;
        const size_t firstFace = edge.second[0].face;
        const size_t secondFace = edge.second[1].face;
        const Vector2* firstA = uvAt(firstFace, edge.first.first);
        const Vector2* secondA = uvAt(secondFace, edge.first.first);
        const Vector2* firstB = uvAt(firstFace, edge.first.second);
        const Vector2* secondB = uvAt(secondFace, edge.first.second);
        if (nullptr == firstA || nullptr == secondA || nullptr == firstB || nullptr == secondB)
            continue;
        const double difference = std::max(uvDistance(*firstA, *secondA),
            uvDistance(*firstB, *secondB));
        if (difference <= tolerance)
            unite(firstFace, secondFace);
    }

    std::vector<size_t> chart(faces.size());
    if (faceCharts.size() == faces.size()) {
        // The solver told us where it cut: use its ids as they are.
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex)
            chart[faceIndex] = (size_t)(unsigned int)faceCharts[faceIndex];
    } else {
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex)
            chart[faceIndex] = findRoot(faceIndex);
    }
    std::vector<size_t> chartIds(chart);
    std::sort(chartIds.begin(), chartIds.end());
    chartIds.erase(std::unique(chartIds.begin(), chartIds.end()), chartIds.end());
    result.chartCount = chartIds.size();

    // One vertex per (vertex, chart).  The first chart keeps the original index,
    // every other chart gets a copy at the same position with its own UV.
    std::vector<Vector2> vertexUvs(vertices.size());
    std::vector<char> assigned(vertices.size(), 0);
    std::map<std::pair<size_t, size_t>, size_t> copies;
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const auto& face = faces[faceIndex];
        if (faceUvs[faceIndex].size() != face.size())
            continue;
        for (size_t i = 0; i < face.size(); ++i) {
            const size_t vertex = face[i];
            const std::pair<size_t, size_t> key(vertex, chart[faceIndex]);
            if (copies.find(key) != copies.end())
                continue;
            if (!assigned[vertex]) {
                assigned[vertex] = 1;
                vertexUvs[vertex] = faceUvs[faceIndex][i];
                copies[key] = vertex;
                continue;
            }
            const size_t copyIndex = result.vertices.size();
            result.vertices.push_back(vertices[vertex]);
            vertexUvs.push_back(faceUvs[faceIndex][i]);
            copies[key] = copyIndex;
            ++result.splitVertices;
        }
    }

    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        auto& face = result.faces[faceIndex];
        if (faceUvs[faceIndex].size() != face.size())
            continue;
        for (size_t i = 0; i < face.size(); ++i) {
            const auto found = copies.find({ faces[faceIndex][i], chart[faceIndex] });
            if (found != copies.end())
                face[i] = found->second;
        }
    }

    // Drop the vertices no face references any more (a vertex whose every chart
    // got its own copy) and rebuild the UV array for the compacted numbering.
    std::vector<size_t> remap(result.vertices.size(), (size_t)-1);
    std::vector<Vector3> compactedVertices;
    std::vector<Vector2> compactedUvs;
    compactedVertices.reserve(result.vertices.size());
    compactedUvs.reserve(result.vertices.size());
    for (auto& face : result.faces) {
        for (auto& corner : face) {
            if (remap[corner] == (size_t)-1) {
                remap[corner] = compactedVertices.size();
                compactedVertices.push_back(result.vertices[corner]);
                compactedUvs.push_back(vertexUvs[corner]);
            }
            corner = remap[corner];
        }
    }
    result.vertices.swap(compactedVertices);
    result.vertexUvs.swap(compactedUvs);
    return result;
}

namespace {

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

    bool isFinite(const Vector2& uv)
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
    void rasterizeUvTriangle(std::vector<unsigned char>& cells,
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

}

namespace {

    // Union-find over face indices; the UV packing only needs "same chart or
    // not", and a parent array is both faster and easier to make deterministic
    // than a hash of chart members.
    size_t findChartRoot(std::vector<size_t>& parent, size_t index)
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

    void uniteChart(std::vector<size_t>& parent, size_t first, size_t second)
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
    void rasterizeOwnedTriangle(std::vector<int>& owners, LayoutOverlap* report,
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
                ++report->overlappedCells;
                if (nullptr != chartOfFace && chartOfFace->size() > face && chartOfFace->size() > owner) {
                    if ((*chartOfFace)[face] == (*chartOfFace)[owner])
                        ++report->intraCells;
                    else
                        ++report->crossCells;
                }
                if (!report->guiltyFaces.empty())
                    ++report->guiltyFaces[face];
                if (nullptr != chartOfFace && chartOfFace->size() > face) {
                    const size_t chart = (*chartOfFace)[face];
                    if (chart < report->chartOverlapCells.size())
                        ++report->chartOverlapCells[chart];
                }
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
    LayoutOverlap measureLayoutOverlap(const std::vector<std::vector<size_t>>& faces,
        const std::vector<std::vector<Vector2>>& faceUvs,
        const std::vector<size_t>* chartOfFace)
    {
        LayoutOverlap report;
        std::vector<int> owners(UvCoverGridSize * UvCoverGridSize, -1);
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
                rasterizeOwnedTriangle(owners, &report, chartOfFace, a, b, c, det, faceIndex);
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

    // Defined next to the layout measurement further down; declared here because the
    // repair loop needs the seam count of the layout it has just produced, and the
    // budget it enforces is stated in seams per 1000 faces.
    void measureUvLayoutTopology(const std::vector<std::vector<size_t>>& faces,
        const std::vector<std::vector<Vector2>>& faceUvs, UvStats* stats,
        std::vector<size_t>* islandOfFace = nullptr);

} // namespace

namespace {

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
    size_t splitChartsAtSelfOverlap(const std::vector<std::vector<size_t>>& faces,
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

} // namespace

UvPackResult packUvCharts(const std::vector<std::vector<size_t>>& faces,
    std::vector<std::vector<Vector2>>* faceUvs,
    std::vector<Vector2>* vertexUvs,
    double margin, size_t maxChartFaces, int repairAttempts,
    bool splitSelfOverlap, double overlapTarget)
{
    UvPackResult result;
    if (nullptr == faceUvs || faceUvs->size() != faces.size() || faces.empty())
        return result;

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
            if (!std::isfinite(uv.x()) || !std::isfinite(uv.y()))
                return result;
            minU = haveUv ? std::min(minU, uv.x()) : uv.x();
            maxU = haveUv ? std::max(maxU, uv.x()) : uv.x();
            minV = haveUv ? std::min(minV, uv.y()) : uv.y();
            maxV = haveUv ? std::max(maxV, uv.y()) : uv.y();
            haveUv = true;
        }
    }
    if (!haveUv)
        return result;
    const double diagonal = Vector2(maxU - minU, maxV - minV).length();
    const double tolerance = std::max(1e-9, 1e-4 * (diagonal > 0.0 ? diagonal : 1.0));

    // One entry per undirected edge: which face owns it and at which corner, so a
    // shared edge can be compared without a second pass over both faces.
    std::map<std::pair<size_t, size_t>, std::vector<std::pair<size_t, size_t>>> edgeOwners;
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const auto& face = faces[faceIndex];
        if (face.size() < 3 || (*faceUvs)[faceIndex].size() != face.size())
            continue;
        for (size_t corner = 0; corner < face.size(); ++corner) {
            const size_t first = face[corner];
            const size_t second = face[(corner + 1) % face.size()];
            const auto edge = first < second ? std::make_pair(first, second)
                                             : std::make_pair(second, first);
            edgeOwners[edge].push_back(std::make_pair(faceIndex, corner));
        }
    }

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
    std::vector<std::vector<std::pair<size_t, Vector2>>> neighbours(faces.size());
    for (const auto& it : edgeOwners) {
        if (it.second.size() != 2)
            continue;
        const size_t firstFace = it.second[0].first;
        const size_t firstCorner = it.second[0].second;
        const size_t secondFace = it.second[1].first;
        const size_t secondCorner = it.second[1].second;
        const auto& firstFaceRef = faces[firstFace];
        const auto& secondFaceRef = faces[secondFace];
        const auto& firstUvs = (*faceUvs)[firstFace];
        const auto& secondUvs = (*faceUvs)[secondFace];
        if (firstUvs.size() != firstFaceRef.size() || secondUvs.size() != secondFaceRef.size())
            continue;
        // The two faces walk the shared edge in opposite directions.
        const size_t firstNext = (firstCorner + 1) % firstFaceRef.size();
        const size_t secondNext = (secondCorner + 1) % secondFaceRef.size();
        const Vector2 forward = secondUvs[secondNext] - firstUvs[firstCorner];
        const Vector2 backward = secondUvs[secondCorner] - firstUvs[firstNext];
        const Vector2 delta((forward.x() + backward.x()) * 0.5,
            (forward.y() + backward.y()) * 0.5);
        if (delta.length() > chartTolerance)
            continue;
        neighbours[firstFace].push_back(std::make_pair(secondFace, delta));
        neighbours[secondFace].push_back(std::make_pair(firstFace, Vector2(-delta.x(), -delta.y())));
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
            for (const auto& neighbour : neighbours[current]) {
                if (chartOfFace[neighbour.first] != (size_t)-1)
                    continue;
                if (maxChartFaces > 0 && chartFaces >= maxChartFaces)
                    break;
                ++chartFaces;
                chartOfFace[neighbour.first] = chartCount;
                offsetOfFace[neighbour.first] = Vector2(
                    offsetOfFace[current].x() + neighbour.second.x(),
                    offsetOfFace[current].y() + neighbour.second.y());
                pending.push_back(neighbour.first);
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
    const auto weldCharts = [&]() {
        std::map<std::pair<size_t, size_t>, std::pair<Vector2, size_t>> accumulated;
        weldedVertices = 0;
        for (size_t chart = 0; chart < chartCount; ++chart) {
            if (chartFaces[chart].empty())
                continue;
            accumulated.clear();
            for (const size_t faceIndex : chartFaces[chart]) {
                const auto& face = faces[faceIndex];
                const auto& cornerUvs = (*faceUvs)[faceIndex];
                if (cornerUvs.size() != face.size())
                    continue;
                const Vector2 offset = offsetOfFace[faceIndex];
                for (size_t corner = 0; corner < face.size(); ++corner) {
                    auto& entry = accumulated[{ chart, face[corner] }];
                    entry.first = Vector2(entry.first.x() + cornerUvs[corner].x() - offset.x(),
                        entry.first.y() + cornerUvs[corner].y() - offset.y());
                    ++entry.second;
                }
            }
            for (const auto& entry : accumulated) {
                if (entry.second.second > 1)
                    ++weldedVertices;
            }
            for (const size_t faceIndex : chartFaces[chart]) {
                auto& cornerUvs = (*faceUvs)[faceIndex];
                const auto& face = faces[faceIndex];
                if (cornerUvs.size() != face.size())
                    continue;
                const Vector2 offset = offsetOfFace[faceIndex];
                for (size_t corner = 0; corner < face.size(); ++corner) {
                    const auto found = accumulated.find({ chart, face[corner] });
                    if (found == accumulated.end() || 0 == found->second.second)
                        continue;
                    const double inverse = 1.0 / (double)found->second.second;
                    cornerUvs[corner] = Vector2(found->second.first.x() * inverse + offset.x(),
                        found->second.first.y() * inverse + offset.y());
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
    // that reaches a low number - see splitChartsAtSelfOverlap), and only the faces
    // that are still guilty afterwards are pulled out into charts of their own.
    // The loop is driven by overlapTarget and capped, so a layout that cannot reach
    // the bar is still returned with its measurement and with the reason it stopped,
    // rather than retried forever or silently truncated.
    const int maximumAttempts = (maxChartFaces > 0) ? 1 : std::max(1, repairAttempts);
    // The bar "bakeable" is defined with, unless the caller asked for a different
    // one.  Clamped to something a 512-cell grid can distinguish from zero.
    const double overlapLimit = std::max(0.0, std::min(50.0, overlapTarget));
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
    double gap = 0.0;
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
    LayoutOverlap lastOverlap;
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
        if (order.empty())
            return result;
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
        double widestItem = 0.0;
        for (const size_t chart : order) {
            widest = std::max(widest, itemWidth(chart));
            widestItem = std::max(widestItem, itemWidth(chart));
            tallestItem = std::max(tallestItem, itemHeight(chart));
        }
        (void)widestItem;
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
        gap = (margin >= 0.0)
            ? std::max(1e-9, margin)
            : std::max(1e-9, -margin * 0.05 * averageItem);

        chartOffset.assign(boxes.size(), Vector2());
        {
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
                    const double width = itemWidth(chart) + gap;
                    const double height = itemHeight(chart) + gap;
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
            const double usable = std::max(1e-6, 1.0 - 2.0 * gap);
            scale = usable / extent;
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
            const Vector2 origin(gap + chartOffset[chart].x() * scale,
                gap + chartOffset[chart].y() * scale);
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
        lastOverlap = measureLayoutOverlap(faces, *faceUvs, &chartOfFace);
        overlapPct = lastOverlap.overlapPct;
        if (1 == attempts)
            overlapBefore = overlapPct;
        // The seams this layout costs, counted on the same UV equality the exported
        // file is measured with.  It is one union-find pass, and it is what makes
        // the budget below a statement about the file rather than an estimate.
        measureUvLayoutTopology(faces, *faceUvs, &layoutStats);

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
            splitChartsAtSelfOverlap(faces, lastOverlap.conflicts, &chartOfFace,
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
            std::map<std::pair<size_t, size_t>, size_t> edgeOwner;
            for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
                const std::vector<size_t>& face = faces[faceIndex];
                for (size_t corner = 0; corner < face.size(); ++corner) {
                    const size_t a = face[corner];
                    const size_t b = face[(corner + 1) % face.size()];
                    edgeOwner[std::make_pair(std::min(a, b), std::max(a, b))] = faceIndex;
                }
            }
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
                    const auto found = edgeOwner.find(std::make_pair(std::min(a, b), std::max(a, b)));
                    if (found == edgeOwner.end() || found->second == faceIndex)
                        continue;
                    const size_t otherChart = chartOfFace[found->second];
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
        std::map<std::pair<size_t, size_t>, std::pair<Vector2, size_t>> accumulated;
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const std::vector<size_t>& face = faces[faceIndex];
            auto& cornerUvs = (*faceUvs)[faceIndex];
            if (cornerUvs.size() != face.size())
                continue;
            const size_t chart = faceIndex < chartOfFace.size() ? chartOfFace[faceIndex] : 0;
            for (size_t corner = 0; corner < face.size(); ++corner) {
                const std::pair<size_t, size_t> key(chart, face[corner]);
                std::pair<Vector2, size_t>& slot = accumulated[key];
                slot.first = Vector2(slot.first.x() + cornerUvs[corner].x(),
                    slot.first.y() + cornerUvs[corner].y());
                ++slot.second;
            }
        }
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const std::vector<size_t>& face = faces[faceIndex];
            auto& cornerUvs = (*faceUvs)[faceIndex];
            if (cornerUvs.size() != face.size())
                continue;
            const size_t chart = faceIndex < chartOfFace.size() ? chartOfFace[faceIndex] : 0;
            for (size_t corner = 0; corner < face.size(); ++corner) {
                const auto found = accumulated.find(std::pair<size_t, size_t>(chart, face[corner]));
                if (found == accumulated.end() || 0 == found->second.second)
                    continue;
                const double count = (double)found->second.second;
                cornerUvs[corner] = Vector2(found->second.first.x() / count,
                    found->second.first.y() / count);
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
    for (const auto& entry : edgeOwners) {
        if (entry.second.size() != 2)
            continue;
        const size_t firstFace = entry.second[0].first;
        const size_t firstCorner = entry.second[0].second;
        const size_t secondFace = entry.second[1].first;
        const size_t secondCorner = entry.second[1].second;
        const auto& firstFaceRef = faces[firstFace];
        const auto& secondFaceRef = faces[secondFace];
        const auto& firstUvs = (*faceUvs)[firstFace];
        const auto& secondUvs = (*faceUvs)[secondFace];
        if (firstUvs.size() != firstFaceRef.size()
            || secondUvs.size() != secondFaceRef.size())
            continue;
        const size_t firstNext = (firstCorner + 1) % firstFaceRef.size();
        const size_t secondNext = (secondCorner + 1) % secondFaceRef.size();
        // Both faces walk the shared edge in opposite directions.
        const bool agree = uvPairAgrees(firstUvs[firstCorner], secondUvs[secondNext])
            && uvPairAgrees(firstUvs[firstNext], secondUvs[secondCorner]);
        if (!agree)
            ++seamsBeforeFoldRepair;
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
            const auto found = edgeOwners.find(a < b ? std::make_pair(a, b)
                                                     : std::make_pair(b, a));
            if (found == edgeOwners.end() || found->second.size() != 2)
                continue;
            size_t otherFace = (size_t)-1;
            size_t otherCorner = 0;
            for (const auto& owner : found->second) {
                if (owner.first != faceIndex) {
                    otherFace = owner.first;
                    otherCorner = owner.second;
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
        const LayoutOverlap finalOverlap = measureLayoutOverlap(faces, *faceUvs, &chartOfFace);
        overlapPct = finalOverlap.overlapPct;
        const std::vector<size_t>& guilty = finalOverlap.guiltyFaces;
        const size_t attributed = finalOverlap.intraCells + finalOverlap.crossCells;
        result.overlapIntraIslandPct = attributed > 0
            ? 100.0 * (double)finalOverlap.intraCells / (double)attributed
            : 0.0;
        result.overlapCrossIslandPct = attributed > 0
            ? 100.0 * (double)finalOverlap.crossCells / (double)attributed
            : 0.0;
        std::map<size_t, std::pair<size_t, size_t>> perChart; // chart -> (faces, cells)
        size_t totalCells = 0;
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            if (0 == guilty[faceIndex])
                continue;
            const size_t chart = faceIndex < chartOfFace.size() ? chartOfFace[faceIndex] : 0;
            std::pair<size_t, size_t>& slot = perChart[chart];
            ++slot.first;
            slot.second += guilty[faceIndex];
            totalCells += guilty[faceIndex];
        }
        std::vector<std::pair<size_t, std::pair<size_t, size_t>>> ranked;
        ranked.reserve(perChart.size());
        for (const auto& entry : perChart)
            ranked.push_back(entry);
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
    measureUvLayoutTopology(faces, *faceUvs, &layoutStats);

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
            result.seamBudgetOvershootPct =
                100.0 * (layoutStats.seamsPer1kFaces / budget - 1.0);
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

namespace {

    // Coordinate equality, with the 1e-6 the reference measurement uses.  The OBJ
    // writer prints 17 significant digits, so this compares real numbers and not a
    // text rounding artifact; two corners of one chart agree to ~1e-12.
    bool uvCornersAgree(const Vector2& first, const Vector2& second)
    {
        return std::fabs(first.x() - second.x()) <= 1e-6
            && std::fabs(first.y() - second.y()) <= 1e-6;
    }

    // UV of one vertex inside one face.  A vertex listed twice (a degenerate face)
    // keeps its first corner; no other answer would be more right.
    bool cornerUvOf(const std::vector<size_t>& face, const std::vector<Vector2>& uvs,
        size_t vertex, Vector2* uv)
    {
        for (size_t corner = 0; corner < face.size(); ++corner) {
            if (face[corner] != vertex)
                continue;
            *uv = uvs[corner];
            return true;
        }
        return false;
    }

    // Islands, seams and the texel budget of the layout, measured the way an
    // outside tool measures the written file: union-find over the faces, joined
    // across every manifold edge whose two faces agree on the UVs at both ends.
    void measureUvLayoutTopology(const std::vector<std::vector<size_t>>& faces,
        const std::vector<std::vector<Vector2>>& faceUvs, UvStats* stats,
        std::vector<size_t>* islandOfFace)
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

} // namespace

// R22: the bake side of requiredRes16Texel.  The requirement is exact (sqrt(16 *
// faces / coverage) px) and no texture is that size, so the answer a caller can act
// on is the smallest rung of the ladder that is not below it: 1024 (below that the
// run would hand out fewer texels than the 1024 budget it already quotes), 1536,
// 2048, 4096, then a doubling for the pathological cases.  1536 is on the ladder
// because it is real, cheap on modern GPUs and the exact answer for the two assets
// that motivated this (requiredRes16Texel 1266 and 1141) - rounding either up to
// 2048 would double the memory to buy texels nobody asked for.
double suggestedTexelRes16(double requiredRes16Texel)
{
    if (!(requiredRes16Texel > 0.0))
        return 1024.0;
    if (requiredRes16Texel <= 1024.0)
        return 1024.0;
    if (requiredRes16Texel <= 1536.0)
        return 1536.0;
    if (requiredRes16Texel <= 2048.0)
        return 2048.0;
    if (requiredRes16Texel <= 4096.0)
        return 4096.0;
    double size = 4096.0;
    while (size < requiredRes16Texel)
        size *= 2.0;
    return size;
}

UvStats collectUvStats(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<int>& faceCharts)
{
    UvStats stats;

    // The solver wrote the chart ids down itself; sorting instead of a set keeps
    // the count independent of any container iteration order.
    if (!faceCharts.empty()) {
        std::vector<int> chartIds(faceCharts);
        std::sort(chartIds.begin(), chartIds.end());
        stats.chartCount = (size_t)(std::unique(chartIds.begin(), chartIds.end()) - chartIds.begin());
    }

    std::vector<double> stretches;
    stretches.reserve(faces.size());
    std::vector<unsigned char> cells(UvCoverGridSize * UvCoverGridSize, 0);
    size_t coveredCells = 0;
    size_t overlappedCells = 0;
    // The same grid, attributed to UV islands: which island claimed a cell first,
    // and whether a second island reached it.  It is the difference between "this
    // chart folds onto itself" and "two chart boxes were placed on top of each
    // other", and it is measured on the file the caller is holding, not on the
    // packer's own copy of it.
    std::vector<size_t> islandOfFace;
    size_t islandOfFaceCount = 0;
    {
        UvStats topologyOnly;
        measureUvLayoutTopology(faces, faceUvs, &topologyOnly, &islandOfFace);
        islandOfFaceCount = topologyOnly.islands;
    }
    std::vector<unsigned> cellIsland(UvCoverGridSize * UvCoverGridSize, 0);
    std::vector<unsigned char> cellCross(UvCoverGridSize * UvCoverGridSize, 0);
    size_t intraIslandCells = 0;
    size_t crossIslandCells = 0;

    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const auto& face = faces[faceIndex];
        const size_t cornerCount = face.size();
        if (faceIndex >= faceUvs.size() || faceUvs[faceIndex].size() != cornerCount) {
            // No UV for this face: it is not laid out at all, so it feeds no
            // metric - but the count of what was skipped is part of the answer.
            stats.strayTriangles += cornerCount >= 3 ? cornerCount - 2 : 1;
            continue;
        }
        const auto& uvs = faceUvs[faceIndex];
        for (size_t k = 1; k + 1 < cornerCount; ++k) {
            const Vector2& a = uvs[0];
            const Vector2& b = uvs[k];
            const Vector2& c = uvs[k + 1];
            if (!isFinite(a) || !isFinite(b) || !isFinite(c)) {
                // A NaN UV reaching the grid would poison the whole row it is
                // compared against, so the triangle is dropped before anything
                // else looks at it.
                ++stats.strayTriangles;
                continue;
            }
            const double det = (b.y() - c.y()) * (a.x() - c.x()) + (c.x() - b.x()) * (a.y() - c.y());
            if (!(std::fabs(det) > UvCoverMinDet)) {
                ++stats.strayTriangles;
                continue;
            }
            stats.area += 0.5 * std::fabs(det);
            // A face with no island of its own (only possible when it has UVs but no
            // manifold neighbour) is attributed to its own bucket, which keeps the
            // shares honest instead of folding it into island 0.
            const size_t island = (faceIndex < islandOfFace.size()
                                      && (size_t)-1 != islandOfFace[faceIndex])
                ? islandOfFace[faceIndex]
                : islandOfFaceCount;
            rasterizeUvTriangle(cells, coveredCells, overlappedCells, a, b, c, det,
                nullptr, &cellIsland, &cellCross, island, &intraIslandCells,
                &crossIslandCells);

            // Stretch is measured on the same fan triangles as the area, so a
            // squeezed corner of a quad is reported the way a bake would find it.
            const size_t first = face[0];
            const size_t second = face[k];
            const size_t third = face[k + 1];
            if (first >= vertices.size() || second >= vertices.size() || third >= vertices.size())
                continue;
            const double uvLongest = std::max(uvDistance(a, b),
                std::max(uvDistance(b, c), uvDistance(c, a)));
            const double worldLongest = std::max((vertices[second] - vertices[first]).length(),
                std::max((vertices[third] - vertices[second]).length(),
                    (vertices[first] - vertices[third]).length()));
            // A 3D-degenerate triangle (welded or duplicate corners) would divide
            // by zero and put an infinity into the maximum, hiding every real
            // stretch behind one broken face; it is left out of the sample
            // instead.  It is not a stray: its UVs are fine.
            if (worldLongest > 0.0)
                stretches.push_back(uvLongest / worldLongest);
        }
    }

    stats.overlapPct = coveredCells > 0
        ? 100.0 * (double)overlappedCells / (double)coveredCells
        : 0.0;
    // Where those cells are: the two shares describe the overlapped cells above and
    // add up to 100 for any layout that overlaps at all.
    stats.overlapCells = overlappedCells;
    stats.overlapIntraIslandCells = intraIslandCells;
    stats.overlapCrossIslandCells = crossIslandCells;
    stats.overlapIslands = islandOfFaceCount;
    {
        const size_t attributed = intraIslandCells + crossIslandCells;
        stats.overlapIntraIslandPct = attributed > 0
            ? 100.0 * (double)intraIslandCells / (double)attributed
            : 0.0;
        stats.overlapCrossIslandPct = attributed > 0
            ? 100.0 * (double)crossIslandCells / (double)attributed
            : 0.0;
    }

    if (!stretches.empty()) {
        std::sort(stretches.begin(), stretches.end());
        const size_t middle = stretches.size() / 2;
        stats.medianStretch = (stretches.size() % 2) != 0
            ? stretches[middle]
            : 0.5 * (stretches[middle - 1] + stretches[middle]);
        if (stats.medianStretch > 0.0)
            stats.maxStretch = stretches.back() / stats.medianStretch;
    }

    // ---- the shape of the distortion ----------------------------------------
    // One more pass over the same fan triangles, but this time per *face*: the
    // density ratio and the corner-angle change both need the 3D geometry next to
    // the UV geometry of the same face, and the population the consumer compares
    // is faces, not triangles.
    {
        std::vector<double> densityRatios;
        // One entry per *corner* (aligned with quad_metrics' angle population) and
        // one per face (the pre-R17 definition, kept under its own name).
        std::vector<double> angleErrors;
        std::vector<double> angleErrorsWorstCorner;
        // sqrt(UV area)/sqrt(3D area) per face - the aligned texel-density figure -
        // and the raw per-face texel counts the pre-R17 CV was taken over.
        std::vector<double> faceTexels;
        std::vector<double> faceTexelAreas;
        densityRatios.reserve(faces.size());
        angleErrors.reserve(faces.size() * 4);
        angleErrorsWorstCorner.reserve(faces.size());
        faceTexels.reserve(faces.size());
        faceTexelAreas.reserve(faces.size());
        double totalUvArea = 0.0;
        double totalWorldArea = 0.0;
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const auto& face = faces[faceIndex];
            if (faceIndex >= faceUvs.size() || faceUvs[faceIndex].size() != face.size())
                continue;
            if (face.size() < 3)
                continue;
            const auto& uvs = faceUvs[faceIndex];
            bool valid = true;
            for (const auto& uv : uvs) {
                if (!isFinite(uv)) {
                    valid = false;
                    break;
                }
            }
            if (!valid)
                continue;
            for (const size_t corner : face) {
                if (corner >= vertices.size()) {
                    valid = false;
                    break;
                }
            }
            if (!valid)
                continue;
            // Areas: the face as a polygon, both channels, so a quad's fan
            // triangulation does not weigh one half of it twice.
            double uvArea = 0.0;
            for (size_t corner = 0; corner + 1 < face.size(); ++corner) {
                const Vector2& a = uvs[0];
                const Vector2& b = uvs[corner];
                const Vector2& c = uvs[corner + 1];
                uvArea += 0.5 * std::fabs((b.x() - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (b.y() - a.y()));
            }
            double worldArea = 0.0;
            for (size_t corner = 0; corner + 1 < face.size(); ++corner) {
                const Vector3& a = vertices[face[0]];
                const Vector3& b = vertices[face[corner]];
                const Vector3& c = vertices[face[corner + 1]];
                worldArea += 0.5 * Vector3::crossProduct(b - a, c - a).length();
            }
            if (!(uvArea > 0.0) || !(worldArea > 0.0))
                continue;
            const double density = uvArea / worldArea;
            densityRatios.push_back(density);
            // R17: quad_metrics takes the CV of td = sqrt(UV area) / sqrt(3D area),
            // not of the area.  The two differ by a square - 0.5301 against 1.006 on
            // the consumer's tsingle, the same layout in the wrong power - so the
            // aligned name gets td and the old value stays as texelCvArea.
            faceTexels.push_back(std::sqrt(uvArea) / std::sqrt(worldArea));
            faceTexelAreas.push_back(uvArea * UvTexelBudgetResolution * UvTexelBudgetResolution);
            totalUvArea += uvArea;
            totalWorldArea += worldArea;
            // Corner-angle change, in degrees, for every corner of this face.
            double worstAngle = 0.0;
            std::vector<double> cornerAngles;
            cornerAngles.reserve(face.size());
            for (size_t corner = 0; corner < face.size(); ++corner) {
                const size_t previous = (corner + face.size() - 1) % face.size();
                const size_t next = (corner + 1) % face.size();
                const Vector2& uvA = uvs[previous];
                const Vector2& uvB = uvs[corner];
                const Vector2& uvC = uvs[next];
                const Vector3& worldA = vertices[face[previous]];
                const Vector3& worldB = vertices[face[corner]];
                const Vector3& worldC = vertices[face[next]];
                const Vector2 uvFirst(uvA.x() - uvB.x(), uvA.y() - uvB.y());
                const Vector2 uvSecond(uvC.x() - uvB.x(), uvC.y() - uvB.y());
                const double uvLengths = uvFirst.length() * uvSecond.length();
                const Vector3 worldFirst = worldA - worldB;
                const Vector3 worldSecond = worldC - worldB;
                const double worldLengths = worldFirst.length() * worldSecond.length();
                if (!(uvLengths > 0.0) || !(worldLengths > 0.0))
                    continue;
                const double uvCosine = std::max(-1.0, std::min(1.0,
                    (uvFirst.x() * uvSecond.x() + uvFirst.y() * uvSecond.y()) / uvLengths));
                const double worldCosine = std::max(-1.0, std::min(1.0,
                    Vector3::dotProduct(worldFirst, worldSecond) / worldLengths));
                const double degrees = std::fabs(std::acos(uvCosine) - std::acos(worldCosine))
                    * 180.0 / 3.14159265358979323846;
                worstAngle = std::max(worstAngle, degrees);
                cornerAngles.push_back(degrees);
            }
            for (double cornerAngle : cornerAngles)
                angleErrors.push_back(cornerAngle);
            angleErrorsWorstCorner.push_back(worstAngle);
        }
        const auto percentile = [](std::vector<double>& values, double fraction) {
            if (values.empty())
                return 0.0;
            std::sort(values.begin(), values.end());
            const double position = fraction * (double)(values.size() - 1);
            const size_t low = (size_t)std::floor(position);
            const size_t high = (size_t)std::ceil(position);
            if (low == high)
                return values[low];
            const double weight = position - (double)low;
            return values[low] * (1.0 - weight) + values[high] * weight;
        };
        // R17: quad_metrics normalises each face's density by the *median* of the
        // ratios, not by the area-weighted mean.  On a layout whose big faces are
        // the stretched ones the two differ by 8-33%, which is what the field was
        // reading.  Both are computed: the aligned one under the shipped name, the
        // old one under areaDistP99AreaWeighted so a reader of the old number keeps
        // their history.
        if (!densityRatios.empty()) {
            std::vector<double> forMedian(densityRatios);
            const double medianDensity = percentile(forMedian, 0.5);
            if (medianDensity > 0.0) {
                std::vector<double> relative(densityRatios);
                for (double& ratio : relative)
                    ratio /= medianDensity;
                stats.areaDistP99 = percentile(relative, 0.99);
            }
        }
        if (totalUvArea > 0.0 && totalWorldArea > 0.0) {
            const double averageDensity = totalUvArea / totalWorldArea;
            if (averageDensity > 0.0) {
                std::vector<double> relative(densityRatios);
                for (double& ratio : relative)
                    ratio /= averageDensity;
                stats.areaDistP99AreaWeighted = percentile(relative, 0.99);
            }
        }
        stats.angleDistP99Deg = percentile(angleErrors, 0.99);
        stats.angleDistP99WorstCornerDeg = percentile(angleErrorsWorstCorner, 0.99);
        const auto coefficientOfVariation = [](const std::vector<double>& values) {
            if (values.empty())
                return 0.0;
            double sum = 0.0;
            for (const double value : values)
                sum += value;
            const double mean = sum / (double)values.size();
            if (!(mean > 0.0))
                return 0.0;
            double variance = 0.0;
            for (const double value : values)
                variance += (value - mean) * (value - mean);
            return std::sqrt(variance / (double)values.size()) / mean;
        };
        stats.texelCv = coefficientOfVariation(faceTexels);
        stats.texelCvArea = coefficientOfVariation(faceTexelAreas);
    }

    // Islands, seams and the texel budget, measured on the layout as written: the
    // same walk an outside tool runs over the file, so the two numbers agree.
    measureUvLayoutTopology(faces, faceUvs, &stats);

    // Exactly the two conditions the field documents: area 0 (nothing laid out)
    // passes, because "is anything unwrapped" is the caller's question, asked
    // through area itself.
    // An empty layout is not bakeable either: "no overlap" over no texels is true
    // and useless, and a caller reading bakeable: true would try to bake nothing.
    stats.bakeable = stats.area > 1e-12 && stats.area <= 1.0 + 1e-6 && stats.overlapPct < 1.0;
    return stats;
}

}