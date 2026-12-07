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
// topology measurement.
#ifndef AUTO_REMESHER_UV_CHARTS_INTERNAL_H
#define AUTO_REMESHER_UV_CHARTS_INTERNAL_H

#include <AutoRemesher/UvCharts>
#include <cmath>
#include <cstddef>
#include <utility>
#include <vector>

namespace AutoRemesher::detail {

inline constexpr size_t UvCoverGridSize = 512;
inline constexpr double UvCoverMinDet = 1e-18;

inline bool isFinite(const Vector2& uv)
{
    return std::isfinite(uv.x()) && std::isfinite(uv.y());
}

void rasterizeUvTriangle(std::vector<unsigned char>& cells,
    size_t& coveredCells, size_t& overlappedCells,
    const Vector2& a, const Vector2& b, const Vector2& c, double det,
    size_t* faceOverlapCells = nullptr,
    std::vector<unsigned>* cellIsland = nullptr,
    std::vector<unsigned char>* cellCross = nullptr,
    size_t islandOfTriangle = 0,
    size_t* intraIslandCells = nullptr,
    size_t* crossIslandCells = nullptr);

size_t findChartRoot(std::vector<size_t>& parent, size_t index);
void uniteChart(std::vector<size_t>& parent, size_t first, size_t second);

struct LayoutOverlap {
    double overlapPct = 0.0;
    size_t coveredCells = 0;
    size_t overlappedCells = 0;
    size_t intraCells = 0;
    size_t crossCells = 0;
    std::vector<size_t> guiltyFaces;
    std::vector<std::pair<size_t, size_t>> conflicts;
    std::vector<size_t> chartCoveredCells;
    std::vector<size_t> chartOverlapCells;
};

void rasterizeOwnedTriangle(std::vector<int>& owners, std::vector<unsigned char>& claimCount,
    LayoutOverlap* report,
    const std::vector<size_t>* chartOfFace,
    const Vector2& a, const Vector2& b, const Vector2& c, double det, size_t faceIndex);

LayoutOverlap measureLayoutOverlap(const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<size_t>* chartOfFace);

size_t splitChartsAtSelfOverlap(const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::pair<size_t, size_t>>& conflicts,
    std::vector<size_t>* chartOfFace, std::vector<Vector2>* offsetOfFace,
    size_t* chartCount, size_t* splitCharts, size_t* splitPieces, size_t* splitFaces);

inline bool uvCornersAgree(const Vector2& first, const Vector2& second)
{
    return std::fabs(first.x() - second.x()) <= 1e-6
        && std::fabs(first.y() - second.y()) <= 1e-6;
}

void measureUvLayoutTopology(const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs, UvStats* stats,
    std::vector<size_t>* islandOfFace = nullptr);

inline double uvDistance(const Vector2& first, const Vector2& second)
{
    const double du = first.x() - second.x();
    const double dv = first.y() - second.y();
    return std::sqrt(du * du + dv * dv);
}

} // namespace AutoRemesher::detail

#endif
