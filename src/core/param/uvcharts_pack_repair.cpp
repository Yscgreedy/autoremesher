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

// Appearance uv layout, part 2b: what one packing attempt does *after* it was
// measured - the repair loop's cut/split step, the per-vertex channel, the final
// weld, the fold repair, and the attribution of the overlap that is left.
//
// Split out of uvcharts_pack.cpp together with part 2a
// (uvcharts_pack_stages.cpp).  Structural only: every function is the same
// statements in the same order as the block it replaces, because the repair
// loop's numbers (which faces are cut, in which order, against which seam
// budget) are what the packing telemetry reports.

#include <algorithm>
#include <array>
#include <cmath>
#include <core/param/uvcharts_pack_internal.h>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

namespace AutoRemesher::detail {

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
    bool* budgetStopped)
{
    // A face that painted a handful of cells is a rounding flicker on a shared
    // border, not a fight over texels; splitting those would quadruple the chart
    // count for nothing.
    const size_t repairMinCells = 8;
    size_t newlySplit = 0;

    // Step one of the repair: cut the charts that overlap themselves into
    // conflict-free pieces.  This is the pass that reaches a low overlap, and it
    // is attempted before any face is pulled out of its chart because it charges
    // a seam for a cut line where the face split charges a seam on every edge of
    // every face it isolates.
    if (splitSelfOverlap && !lastOverlap.conflicts.empty()) {
        const size_t splitBefore = *splitCharts;
        detail::splitChartsAtSelfOverlap(faces, lastOverlap.conflicts, chartOfFace,
            offsetOfFace, chartCount, splitCharts, splitPieces, splitFaces);
        if (*splitCharts > splitBefore)
            return true;
    }

    // Split every face that is actually claiming someone else's texels.  The
    // rest of its chart keeps its shape; the offender becomes a one-face chart,
    // which cannot overlap another chart by construction.
    const std::vector<size_t>& guiltyFaces = lastOverlap.guiltyFaces;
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
        std::ranges::stable_sort(edgeOwner, std::less {}, [](const auto& entry) {
            return entry.first;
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
            if (faceIndex >= chartOfFace->size() || (*chartOfFace)[faceIndex] >= chartFaces.size())
                continue;
            if (chartFaces[(*chartOfFace)[faceIndex]].size() <= 1)
                continue;
            const std::vector<size_t>& face = faces[faceIndex];
            for (size_t corner = 0; corner < face.size(); ++corner) {
                const size_t a = face[corner];
                const size_t b = face[(corner + 1) % face.size()];
                const size_t owner = ownerOf(a, b);
                if ((size_t)-1 == owner || owner == faceIndex)
                    continue;
                const size_t otherChart = (*chartOfFace)[owner];
                if (otherChart == (*chartOfFace)[faceIndex])
                    ++addedSeams;
            }
        }
    }
    const double seamsAfterSplit = (double)currentSeams + (double)addedSeams;
    if (faces.size() > 0
        && 1000.0 * seamsAfterSplit / (double)faces.size() > UvSeamBudgetPer1kFaces) {
        *budgetStopped = true;
        return false;
    }
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        if (guiltyFaces[faceIndex] < repairMinCells)
            continue;
        // chartFaces is rebuilt once per attempt, so a chart this loop just
        // created has no entry yet; comparing against chartFaces.size() (where
        // chartCount keeps growing) would index past the end of it.
        if (faceIndex >= chartOfFace->size() || (*chartOfFace)[faceIndex] >= chartFaces.size())
            continue;
        if (chartFaces[(*chartOfFace)[faceIndex]].size() <= 1)
            continue;
        (*chartOfFace)[faceIndex] = (*chartCount)++;
        (*offsetOfFace)[faceIndex] = Vector2();
        ++newlySplit;
    }
    if (0 == newlySplit)
        return false;
    *splitCharts += (int)newlySplit;
    *splitFaces += newlySplit;
    return true;
}

void applyVertexUvChannel(const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    std::vector<Vector2>* vertexUvs)
{
    // The per-vertex channel can only follow where a vertex sits inside one chart;
    // a vertex shared by two charts has no single correct packed UV, and guessing
    // one would put a fold in the seam.
    if (nullptr == vertexUvs || vertexUvs->empty())
        return;
    std::vector<Vector2> accumulated(vertexUvs->size());
    std::vector<size_t> references(vertexUvs->size(), 0);
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const auto& face = faces[faceIndex];
        const auto& cornerUvs = faceUvs[faceIndex];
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

void weldFinalLayoutCorners(const std::vector<std::vector<size_t>>& faces,
    std::vector<std::vector<Vector2>>* faceUvs,
    const std::vector<size_t>& chartOfFace)
{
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
    //
    // The same (chart, vertex) table as weldChartCorners above, on flat arrays and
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
    std::ranges::stable_sort(order, std::less {}, [&](size_t index) {
        return visits[index].first;
    });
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

void repairFoldedFaces(const std::vector<std::vector<size_t>>& faces,
    std::vector<std::vector<Vector2>>* faceUvs,
    const UvEdgeTable& edges,
    size_t* foldedFacesRepaired,
    size_t* foldedFacesDeferred)
{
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
    for (size_t begin = 0; begin < edges.owners.size();) {
        const size_t end = edges.endOfKey(begin);
        if (end - begin == 2) {
            const auto [firstFace, firstCorner] = edges.owners[begin].second;
            const auto [secondFace, secondCorner] = edges.owners[begin + 1].second;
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
            const auto range = edges.ownersOfEdge(a, b);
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
        const double firstArea = cross(cornerUvs[0], cornerUvs[1], cornerUvs[2]);
        const double secondArea = cross(cornerUvs[0], cornerUvs[2], cornerUvs[3]);
        // A collinear fan triangle does not acquire area when reflected about
        // its diagonal.  Leave that case to the stray-triangle measurement.
        const auto usable = [](double area) { return std::isfinite(area) && std::fabs(area) > UvCoverMinDet; };
        if (!usable(firstArea) || !usable(secondArea) || (firstArea > 0.0) == (secondArea > 0.0))
            continue;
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
        std::array<Vector2, 4> candidate;
        for (size_t corner = 0; corner < candidate.size(); ++corner) {
            candidate[corner] = Vector2(offsetU + (moved[corner].x() - movedMinU) * scale,
                offsetV + (moved[corner].y() - movedMinV) * scale);
        }
        const double candidateFirst = cross(candidate[0], candidate[1], candidate[2]);
        const double candidateSecond = cross(candidate[0], candidate[2], candidate[3]);
        if (!usable(candidateFirst) || !usable(candidateSecond) || (candidateFirst > 0.0) != (candidateSecond > 0.0))
            continue;

        // R21: only a viable move can spend the seam budget or be deferred by
        // it.  A numerical no-op must not prevent a later face's real repair.
        const size_t repairCost = foldRepairCost(faceIndex);
        if ((double)seamBudgetSpent + (double)repairCost > seamBudgetFaces) {
            ++(*foldedFacesDeferred);
            continue;
        }
        seamBudgetSpent += repairCost;
        std::copy(candidate.begin(), candidate.end(), cornerUvs.begin());
        ++(*foldedFacesRepaired);
    }
}

void measureFinalOverlapAttribution(const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<size_t>& chartOfFace,
    UvPackResult* result,
    double* overlapPct)
{
    // Which charts still fight over texels, and for how much of the residual.  The
    // layout is re-measured one last time so this block always describes the UVs
    // this call returns, not the ones the loop happened to stop on.  The same pass
    // supplies the intra/cross split, so the report never states an overlap and a
    // cause that came from two different measurements.
    const detail::LayoutOverlap finalOverlap = detail::measureLayoutOverlap(faces, faceUvs, &chartOfFace);
    *overlapPct = finalOverlap.overlapPct;
    const std::vector<size_t>& guilty = finalOverlap.guiltyFaces;
    const size_t attributed = finalOverlap.intraCells + finalOverlap.crossCells;
    result->overlapIntraIslandPct = attributed > 0
        ? 100.0 * (double)finalOverlap.intraCells / (double)attributed
        : 0.0;
    result->overlapCrossIslandPct = attributed > 0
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
    std::ranges::stable_sort(perChart, std::less {}, [](const auto& entry) {
        return entry.first;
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
    result->overlapChartsTruncated = ranked.size() > keep;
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
        result->overlapCharts.push_back(entry);
    }
}

} // namespace AutoRemesher::detail
