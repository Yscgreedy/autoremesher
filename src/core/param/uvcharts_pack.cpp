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
//
// #162: the stages themselves are in uvcharts_pack_stages.cpp (edge table, chart
// grouping, weld, boxes, shelf packing) and uvcharts_pack_repair.cpp (the repair
// step, the final weld, the fold repair, the overlap attribution), declared in
// uvcharts_pack_internal.h.  This file keeps the validation, the chart grouping
// call and the one loop that drives an attempt: pack, measure, rank, repair.

#include <AutoRemesher/UvCharts>
#include <algorithm>
#include <cmath>
#include <core/param/uvcharts_pack_internal.h>
#include <string>
#include <utility>
#include <vector>

namespace AutoRemesher {

namespace {

    // Why the packer returned without packing anything, or empty when it ran.
    std::string validateUvPackInputs(const std::vector<std::vector<size_t>>& faces,
        const std::vector<std::vector<Vector2>>* faceUvs)
    {
        if (nullptr == faceUvs)
            return "no face-uv array";
        if (faces.empty())
            return "no faces";
        if (faceUvs->size() != faces.size())
            return "face-uv count does not match the face count";
        return {};
    }

    // The extent of the layout and the tolerance the two channels are compared with.
    // The two channels are compared on shared edges, so the tolerance has to be
    // relative to the layout: a cover unit is one quad, and 1e-4 of the whole layout
    // is far below a corner and far above the last-bit noise of two triangles that
    // computed the same intersection point.
    bool measureUvExtent(const std::vector<std::vector<Vector2>>& faceUvs,
        double* tolerance, std::string* skipReason)
    {
        double minU = 0.0;
        double maxU = 0.0;
        double minV = 0.0;
        double maxV = 0.0;
        bool haveUv = false;
        for (const auto& cornerUvs : faceUvs) {
            for (const auto& uv : cornerUvs) {
                if (!std::isfinite(uv.x()) || !std::isfinite(uv.y())) {
                    *skipReason = "a corner uv is not finite";
                    return false;
                }
                minU = haveUv ? std::min(minU, uv.x()) : uv.x();
                maxU = haveUv ? std::max(maxU, uv.x()) : uv.x();
                minV = haveUv ? std::min(minV, uv.y()) : uv.y();
                maxV = haveUv ? std::max(maxV, uv.y()) : uv.y();
                haveUv = true;
            }
        }
        if (!haveUv) {
            *skipReason = "the face-uv array is empty";
            return false;
        }
        const double diagonal = Vector2(maxU - minU, maxV - minV).length();
        *tolerance = std::max(1e-9, 1e-4 * (diagonal > 0.0 ? diagonal : 1.0));
        return true;
    }

    // The verdict on the seam budget, said once, next to the numbers it is about.
    void reportSeamBudgetDecision(const std::vector<std::vector<size_t>>& faces,
        const AutoRemesher::UvStats& layoutStats, double overlapPct, double overlapLimit,
        UvPackResult* result)
    {
        const double budget = UvSeamBudgetPer1kFaces;
        result->seamBudgetExceeded = !faces.empty() && layoutStats.seamsPer1kFaces > budget;
        if (budget > 0.0 && result->seamBudgetExceeded)
            result->seamBudgetOvershootPct = 100.0 * (layoutStats.seamsPer1kFaces / budget - 1.0);
        const bool overlapReached = overlapPct <= overlapLimit;
        if (!result->seamBudgetExceeded && overlapReached)
            result->seamBudgetDecision = "both_met";
        else if (!result->seamBudgetExceeded)
            // The loop stopped cutting to stay inside the budget: the overlap is the
            // side that gave way, and overlapTargetReached says so too.
            result->seamBudgetDecision = "seam_budget_wins";
        else if (result->haveFirstAttemptSeams
            && result->firstAttemptSeamsPer1k > budget)
            // The chart cut itself is over budget, so no repair can bring it back:
            // that is a property of the cover's own seams, and the message has to
            // say so instead of blaming the repair loop.
            result->seamBudgetDecision = "chart_cut_over_budget";
        else if (overlapReached)
            result->seamBudgetDecision = "overlap_target_wins";
        else
            result->seamBudgetDecision = "neither_met";
    }

    // Everything the caller reads, taken from the layout this call returns.
    void fillPackReport(const std::vector<std::vector<size_t>>& faces,
        const AutoRemesher::UvStats& layoutStats, double overlapLimit,
        const detail::UvLayoutNumbers& numbers, double overlapBefore,
        size_t weldedVertices, bool budgetStopped, UvPackResult* result)
    {
        result->chartCount = numbers.chartCount;
        result->repairsSpent = numbers.attempts - 1;
        result->overlapBefore = overlapBefore;
        result->overlapAfter = numbers.overlapPct;
        result->seams = layoutStats.seams;
        result->seamsPer1kFaces = layoutStats.seamsPer1kFaces;
        result->budgetStopped = budgetStopped;
        // R21: the verdict on the seam budget, said once, next to the numbers it is
        // about - and measured on the same layout the two above describe, i.e. after
        // the fold repair and the weld, because those move seams too.
        reportSeamBudgetDecision(faces, layoutStats, numbers.overlapPct, overlapLimit, result);
        result->packedCharts = numbers.packedItems;
        result->scale = numbers.scale;
        result->fillRatio = (numbers.usedWidth * numbers.usedHeight) > 0.0
            ? numbers.totalArea / (numbers.usedWidth * numbers.usedHeight)
            : 0.0;
        result->attempts = numbers.attempts;
        result->splitCharts = numbers.splitCharts;
        result->overlapPct = numbers.overlapPct;
        result->weldedVertices = weldedVertices;
        result->selfOverlapSplitCharts = numbers.splitCharts;
        result->selfOverlapSplitPieces = numbers.splitPieces;
        result->selfOverlapSplitFaces = numbers.splitFaces;
        result->overlapTarget = overlapLimit;
        // "Reached" is a statement about the layout that is returned, not about the
        // attempt that happened to hit the bar: the best-layout restore can hand back an
        // earlier attempt, and a target flag that disagreed with overlapAfter would be
        // the one field a caller trusts and should not.
        result->overlapTargetReached = numbers.overlapPct <= overlapLimit;
        // ok means every chart that has a box was placed.  A layout that needed the
        // repair pass is still ok - the numbers next to it say what it took.
        result->ok = numbers.packedItems == numbers.chartBoxes;
    }

} // namespace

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
    const std::string inputSkip = validateUvPackInputs(faces, faceUvs);
    if (!inputSkip.empty()) {
        result.skipReason = inputSkip;
        return result;
    }

    if (packByMaterial && nullptr != faceMaterialIds && faceMaterialIds->size() == faces.size())
        return detail::packUvChartsByMaterial(faces, faceUvs, vertexUvs, margin,
            maxChartFaces, repairAttempts, splitSelfOverlap, overlapTarget,
            inputChartOfFace, paddingPixels, bakeResolution, faceMaterialIds);

    double tolerance = 0.0;
    if (!measureUvExtent(*faceUvs, &tolerance, &result.skipReason))
        return result;

    const detail::UvEdgeTable edgeTable = detail::buildUvEdgeTable(faces, *faceUvs);
    detail::UvChartGrouping grouping = detail::groupUvChartsByTranslation(faces, *faceUvs,
        edgeTable, inputChartOfFace, maxChartFaces, tolerance);
    std::vector<size_t> chartOfFace = std::move(grouping.chartOfFace);
    std::vector<Vector2> offsetOfFace = std::move(grouping.offsetOfFace);
    size_t chartCount = grouping.chartCount;
    result.chartCount = chartCount;

    // The layout the cover wrote, kept aside: every packing attempt starts from
    // it, so a retry cannot compound the rigid transforms of the previous one.
    const std::vector<std::vector<Vector2>> referenceUvs(*faceUvs);

    std::vector<std::vector<size_t>> chartFaces(chartCount);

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

    // The loop-carried state: what the current attempt produced, and what the
    // returned layout will be measured as.
    detail::UvLayoutNumbers numbers;
    size_t weldedVertices = 0;
    // The telemetry the consumer asks with: what the first layout looked like.
    double overlapBefore = 0.0;
    AutoRemesher::UvStats layoutStats;
    bool budgetStopped = false;
    detail::LayoutOverlap lastOverlap;
    detail::UvBestLayout best;

    for (numbers.attempts = 1; numbers.attempts <= maximumAttempts; ++numbers.attempts) {
        *faceUvs = referenceUvs;
        detail::rebuildChartFaceLists(chartOfFace, chartCount, faces.size(), &chartFaces);
        weldedVertices = detail::weldChartCorners(faces, faceUvs, chartFaces, offsetOfFace);

        detail::UvShelfLayout layout = detail::packChartBoxes(
            detail::computeChartBoxes(faces, *faceUvs, chartOfFace, offsetOfFace, chartCount),
            margin, paddingPixels, bakeResolution);
        if (layout.noUsableBox) {
            result.skipReason = "no chart had a usable box to place";
            return result;
        }
        detail::applyShelfLayout(faces, faceUvs, chartOfFace, offsetOfFace, layout);

        // One rasterisation answers every question the repair asks: how much
        // overlap is left, which faces caused it, which pairs fought over a cell,
        // and whether the cells were claimed by one chart or by two.
        lastOverlap = detail::measureLayoutOverlap(faces, *faceUvs, &chartOfFace);
        // The seams this layout costs, counted on the same UV equality the exported
        // file is measured with.  It is one union-find pass, and it is what makes
        // the budget below a statement about the file rather than an estimate.
        detail::measureUvLayoutTopology(faces, *faceUvs, &layoutStats);

        result.seamTracePer1k.push_back(layoutStats.seamsPer1kFaces);
        result.overlapTracePct.push_back(lastOverlap.overlapPct);
        if (1 == numbers.attempts)
            overlapBefore = lastOverlap.overlapPct;
        if (1 == numbers.attempts && !faces.empty()) {
            result.haveFirstAttemptSeams = true;
            result.firstAttemptSeamsPer1k = layoutStats.seamsPer1kFaces;
        }
        numbers.chartCount = chartCount;
        numbers.overlapPct = lastOverlap.overlapPct;
        numbers.seams = layoutStats.seams;
        numbers.seamsPer1kFaces = layoutStats.seamsPer1kFaces;
        numbers.packedItems = layout.packedItems;
        numbers.chartBoxes = layout.chartBoxes;
        numbers.scale = layout.scale;
        numbers.usedWidth = layout.usedWidth;
        numbers.usedHeight = layout.usedHeight;
        numbers.totalArea = layout.totalArea;
        if (detail::isLayoutBetter(best, faces.size(), numbers))
            detail::rememberLayout(&best, numbers, *faceUvs, chartOfFace, offsetOfFace);

        if (numbers.overlapPct <= overlapLimit)
            break;
        if (numbers.attempts >= maximumAttempts)
            break;

        // Stop when the next cut would cross the seam budget, or when there is
        // nothing left to cut; otherwise the loop repacks the repaired partition.
        if (!detail::repairOverlappedLayout(faces, lastOverlap, chartFaces, &chartOfFace,
                &offsetOfFace, &chartCount, &numbers.splitCharts, &numbers.splitPieces,
                &numbers.splitFaces, (double)layoutStats.seams, splitSelfOverlap,
                &budgetStopped))
            break;
    }

    // Return the best layout the loop produced, with its own numbering.
    detail::restoreBestLayout(best, &numbers, faceUvs, &chartOfFace, &offsetOfFace);
    chartCount = numbers.chartCount;

    detail::applyVertexUvChannel(faces, *faceUvs, vertexUvs);
    detail::weldFinalLayoutCorners(faces, faceUvs, chartOfFace);
    detail::repairFoldedFaces(faces, faceUvs, edgeTable,
        &result.foldedFacesRepaired, &result.foldedFacesDeferred);
    detail::measureFinalOverlapAttribution(faces, *faceUvs, chartOfFace, &result,
        &numbers.overlapPct);

    // The fold repair and the final weld change the layout, so the numbers this
    // call reports are measured on the UVs it is about to return: a number taken
    // before would describe a layout that no longer exists.
    detail::measureUvLayoutTopology(faces, *faceUvs, &layoutStats);

    fillPackReport(faces, layoutStats, overlapLimit, numbers, overlapBefore,
        weldedVertices, budgetStopped, &result);
    return result;
}

} // namespace AutoRemesher
