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

#include <core/param/uvcharts_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <utility>
#include <vector>

namespace AutoRemesher::detail {

namespace {
    inline uint64_t packUndirectedEdgeKey(size_t first, size_t second)
    {
        const size_t low = std::min(first, second);
        const size_t high = std::max(first, second);
        return (static_cast<uint64_t>(low) << 32) | static_cast<uint64_t>(high);
    }
}

void rasterizeUvTriangle(std::vector<unsigned char>& cells,
    size_t& coveredCells, size_t& overlappedCells,
    const Vector2& a, const Vector2& b, const Vector2& c, double det,
    size_t* faceOverlapCells,
    std::vector<unsigned>* cellIsland,
    std::vector<unsigned char>* cellCross,
    size_t islandOfTriangle,
    size_t* intraIslandCells,
    size_t* crossIslandCells)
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
    const double firstX = std::clamp(std::floor(lowU), 0.0, grid - 1.0);
    const double lastX = std::clamp(std::floor(highU), 0.0, grid - 1.0);
    const double firstY = std::clamp(std::floor(lowV), 0.0, grid - 1.0);
    const double lastY = std::clamp(std::floor(highV), 0.0, grid - 1.0);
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
    if (firstRoot < secondRoot)
        parent[secondRoot] = firstRoot;
    else
        parent[firstRoot] = secondRoot;
}

void rasterizeOwnedTriangle(std::vector<int>& owners, std::vector<unsigned char>& claimCount,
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
    const double firstX = std::clamp(std::floor(lowU), 0.0, grid - 1.0);
    const double lastX = std::clamp(std::floor(highU), 0.0, grid - 1.0);
    const double firstY = std::clamp(std::floor(lowV), 0.0, grid - 1.0);
    const double lastY = std::clamp(std::floor(highV), 0.0, grid - 1.0);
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

LayoutOverlap measureLayoutOverlap(const std::vector<std::vector<size_t>>& faces,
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
    std::sort(report.conflicts.begin(), report.conflicts.end());
    report.conflicts.erase(std::unique(report.conflicts.begin(), report.conflicts.end()),
        report.conflicts.end());
    return report;
}

size_t splitChartsAtSelfOverlap(const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::pair<size_t, size_t>>& conflicts,
    std::vector<size_t>* chartOfFace, [[maybe_unused]] std::vector<Vector2>* offsetOfFace,
    size_t* chartCount, size_t* splitCharts, size_t* splitPieces, size_t* splitFaces)
{
    const size_t faceCount = faces.size();
    if (0 == faceCount || nullptr == chartOfFace || chartOfFace->size() != faceCount)
        return 0;
    if (conflicts.empty())
        return 0;

    std::vector<std::vector<size_t>> neighbours(faceCount);
    {
        // Flat packed-key edge table: the stable sort keeps equal keys in
        // insertion order (face ascending, corner ascending), and walking the
        // runs in packed key order reproduces std::map's ascending iteration.
        std::vector<std::pair<uint64_t, size_t>> edgeFaces;
        size_t edgeCount = 0;
        for (const auto& face : faces)
            edgeCount += face.size();
        edgeFaces.reserve(edgeCount);
        for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
            const std::vector<size_t>& face = faces[faceIndex];
            for (size_t corner = 0; corner < face.size(); ++corner) {
                const size_t a = face[corner];
                const size_t b = face[(corner + 1) % face.size()];
                edgeFaces.push_back({ packUndirectedEdgeKey(a, b), faceIndex });
            }
        }
        std::stable_sort(edgeFaces.begin(), edgeFaces.end(),
            [](const std::pair<uint64_t, size_t>& lhs, const std::pair<uint64_t, size_t>& rhs) {
                return lhs.first < rhs.first;
            });
        for (size_t index = 0; index < edgeFaces.size();) {
            size_t end = index + 1;
            while (end < edgeFaces.size() && edgeFaces[end].first == edgeFaces[index].first)
                ++end;
            if (end - index != 2) {
                index = end;
                continue;
            }
            const size_t first = edgeFaces[index].second;
            const size_t second = edgeFaces[index + 1].second;
            if ((*chartOfFace)[first] != (*chartOfFace)[second]) {
                index = end;
                continue;
            }
            neighbours[first].push_back(second);
            neighbours[second].push_back(first);
            index = end;
        }
    }

    std::vector<std::vector<size_t>> conflictNeighbours(faceCount);
    for (const auto& [firstFace, secondFace] : conflicts) {
        if (firstFace >= faceCount || secondFace >= faceCount)
            continue;
        if ((*chartOfFace)[firstFace] != (*chartOfFace)[secondFace])
            continue;
        conflictNeighbours[firstFace].push_back(secondFace);
        conflictNeighbours[secondFace].push_back(firstFace);
    }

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
            const size_t piece = (0 == piecesOfThisChart) ? chart : (*chartCount)++;
            if (piecesOfThisChart > 0) {
                ++newlyCreatedPieces;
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
                    bool conflictsFound = false;
                    for (const size_t enemy : conflictNeighbours[neighbour]) {
                        if (pieceOf[enemy] == piece) {
                            conflictsFound = true;
                            break;
                        }
                    }
                    if (conflictsFound)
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

    std::vector<unsigned char> laidOut(faceCount, 0);
    for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
        if (faceIndex < faceUvs.size() && faceUvs[faceIndex].size() == faces[faceIndex].size())
            laidOut[faceIndex] = 1;
    }

    std::vector<std::pair<uint64_t, size_t>> edgeFaces;
    size_t edgeCount = 0;
    for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
        if (laidOut[faceIndex])
            edgeCount += faces[faceIndex].size();
    }
    edgeFaces.reserve(edgeCount);
    for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
        if (!laidOut[faceIndex])
            continue;
        const std::vector<size_t>& face = faces[faceIndex];
        for (size_t corner = 0; corner < face.size(); ++corner) {
            const size_t a = face[corner];
            const size_t b = face[(corner + 1) % face.size()];
            edgeFaces.push_back({ packUndirectedEdgeKey(a, b), faceIndex });
        }
    }
    std::stable_sort(edgeFaces.begin(), edgeFaces.end(),
        [](const std::pair<uint64_t, size_t>& lhs, const std::pair<uint64_t, size_t>& rhs) {
            return lhs.first < rhs.first;
        });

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

    const double uvTolerance = 1e-6;
    size_t seamCount = 0;
    for (size_t index = 0; index < edgeFaces.size();) {
        size_t end = index + 1;
        while (end < edgeFaces.size() && edgeFaces[end].first == edgeFaces[index].first)
            ++end;
        if (end - index != 2) {
            index = end;
            continue;
        }
        const uint64_t packedKey = edgeFaces[index].first;
        const std::pair<size_t, size_t> key { static_cast<size_t>(packedKey >> 32),
            static_cast<size_t>(packedKey & 0xffffffffu) };
        const size_t firstFace = edgeFaces[index].second;
        const size_t secondFace = edgeFaces[index + 1].second;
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
        if (firstA == (size_t)-1 || secondA == (size_t)-1) {
            index = end;
            continue;
        }
        const Vector2& firstUvA = faceUvs[firstFace][firstA];
        const Vector2& firstUvB = faceUvs[firstFace][firstB];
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
        index = end;
    }

    std::vector<size_t> roots;
    roots.reserve(faceCount);
    for (size_t faceIndex = 0; faceIndex < faceCount; ++faceIndex) {
        if (laidOut[faceIndex])
            roots.push_back(findRoot(faceIndex));
    }
    std::sort(roots.begin(), roots.end());
    roots.erase(std::unique(roots.begin(), roots.end()), roots.end());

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

    if (stats->area > 0.0) {
        stats->texelPerQuad = stats->area * UvTexelBudgetResolution * UvTexelBudgetResolution
            / (double)faceCount;
        stats->requiredRes16Texel = std::sqrt(16.0 * (double)faceCount / stats->area);
    } else {
        stats->texelPerQuad = 0.0;
        stats->requiredRes16Texel = 0.0;
    }
}

} // namespace AutoRemesher::detail
