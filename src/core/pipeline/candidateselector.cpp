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
#include <AutoRemesher/CandidateSelector>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <core/base/logging.h>

#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>

namespace AutoRemesher {

std::vector<CandidateParams> CandidateSelector::buildCandidates(
    const CandidateParams& base,
    size_t maxCandidates)
{
    const size_t count = std::clamp<size_t>(maxCandidates, 2, 6);
    std::vector<CandidateParams> candidates;
    candidates.reserve(count);

    CandidateParams c0 = base;
    c0.label = "base";
    candidates.push_back(c0);

    CandidateParams c1 = base;
    c1.label = "crease-tight";
    // #230/#254: base and crease-tight inherit the preset's FeaturePolicy;
    // the angle below only moves feature detection, never the policy.
    if (isHardSurface(base.featurePolicy)) {
        c1.sharpEdgeDegrees = std::min(70.0, base.sharpEdgeDegrees + 15.0);
        c1.adaptivity = std::min(0.5, base.adaptivity + 0.15);
    } else {
        c1.sharpEdgeDegrees = std::max(35.0, base.sharpEdgeDegrees - 15.0);
        c1.adaptivity = std::max(0.15, base.adaptivity - 0.15);
    }
    candidates.push_back(c1);

    if (candidates.size() < count) {
        CandidateParams c2 = base;
        c2.label = "smooth-rings";
        c2.sharpEdgeDegrees = std::min(80.0, base.sharpEdgeDegrees + 15.0);
        c2.anisotropy = 0.0;
        if (base.anisotropy <= 1e-6)
            c2.adaptivity = std::max(0.15, base.adaptivity - 0.2);
        candidates.push_back(c2);
    }

    if (candidates.size() < count && isHardSurface(base.featurePolicy)) {
        // #255: Step 1 measured that HardSurface candidate sets on noisy / thin
        // inputs can have high SI in every same-policy candidate.  From four
        // candidates on, keep one explicit cross-policy safety candidate with the
        // base parameters untouched and only the declared FeaturePolicy switched
        // to Organic.  It is never inferred from an angle or the preset name, and
        // the report discloses featurePolicy per candidate.  (At three candidates
        // smooth-rings stays: replacing it regressed rp_prep@2000 SI 430 -> 973.)
        CandidateParams fallback = base;
        fallback.label = "organic-fallback";
        fallback.featurePolicy = FeaturePolicy::Organic;
        candidates.push_back(fallback);
    }

    if (candidates.size() < count) {
        CandidateParams c3 = base;
        c3.label = "balanced";
        c3.adaptivity = 0.25;
        c3.anisotropy = base.anisotropy > 0.5 ? 0.5 : 1.0;
        candidates.push_back(c3);
    }

    if (candidates.size() < count) {
        CandidateParams c4 = base;
        c4.label = "medium-sharp";
        c4.sharpEdgeDegrees = 45.0;
        c4.adaptivity = 0.3;
        c4.anisotropy = 0.5;
        candidates.push_back(c4);
    }

    if (candidates.size() < count) {
        CandidateParams c5 = base;
        c5.label = "flow-soft";
        c5.sharpEdgeDegrees = 75.0;
        c5.adaptivity = 0.2;
        c5.anisotropy = 0.0;
        candidates.push_back(c5);
    }

    return candidates;
}

CandidateScore CandidateSelector::evaluateCandidate(
    size_t index,
    const CandidateParams& params,
    const AutoRemesher& remesher,
    bool inputClosed,
    double seconds,
    bool budgetGate)
{
    CandidateScore s;
    s.index = index;
    s.params = params;
    s.seconds = seconds;

    const TopologyStats& out = remesher.outputStats();
    const MorphStats& morph = remesher.morphStats();
    const FlowStats& flow = remesher.flowStats();
    const DeviationStats& dev = remesher.deviationStats();

    s.succeeded = out.faces > 0 && morph.quadFaces > 0;
    s.quads = morph.quadFaces;
    s.nonQuads = out.nonQuads;
    s.boundaryEdges = out.boundaryEdges;
    s.nonManifoldEdges = out.nonManifoldEdges;
    s.valenceMax = morph.valenceMax;
    s.budgetErrPct = morph.budgetErrPct;
    s.ringClosedPct = flow.ringClosedFacePct;
    s.polesPct = morph.irregularVertexPct;
    s.aspectP95 = morph.quadAspectP95;
    s.twistP95 = morph.quadTwistP95Deg;
    s.creaseCoveragePct = flow.haveCrease ? flow.creaseCoveragePct : 0.0;
    s.edgeFlowP50Deg = flow.haveEdgeFlow ? flow.edgeFlowAlignP50Deg : 0.0;
    s.deviationP95 = dev.p95;
    s.deviationRmsPctDiag = dev.haveBidirectional ? dev.symmetricRmsPctDiag : dev.rmsPctDiag;
    s.deviationHausdorffPctDiag = dev.haveBidirectional ? dev.hausdorffPctDiag : dev.maxPctDiag;
    s.scaledJacobianMin = morph.scaledJacobianMin;
    s.scaledJacobianNegativePct = morph.scaledJacobianNegativePct;
    s.adjacentPoleRatio = morph.adjacentPoleRatio;
    s.selfIntersectingFaces = morph.selfIntersectingFaces;

    if (!s.succeeded) {
        s.surfacePenalty = 1e9;
        s.hardPenalty = 1e9;
        s.qualityScore = 0.0;
        return s;
    }

    // #255: align candidate selection with the #189 downstream-visible metrics.
    // SI faces and the negative scaled-Jacobian share are ranked before every
    // other hard term and before the quality score, so a bowtie or pole proxy
    // can no longer outvote a significantly dirtier surface.  sj_neg is weighted
    // as a percentage (1000 per percent) rather than a raw count so candidates
    // with different face counts compare on the same scale.
    s.surfacePenalty = 500.0 * static_cast<double>(morph.selfIntersectingFaces)
        + 1000.0 * morph.scaledJacobianNegativePct;

    double penalty = 0.0;
    penalty += 1000.0 * static_cast<double>(out.nonManifoldEdges);
    penalty += 500.0 * static_cast<double>(morph.quadBowtieCount);
    if (inputClosed && out.boundaryEdges > 0)
        penalty += 200.0 + 5.0 * static_cast<double>(out.boundaryEdges);
    if (morph.haveBudget && morph.budgetErrPct > 8.0)
        penalty += 100.0 * (morph.budgetErrPct - 8.0);
    // Opt-in budget gate: the search could hand back a candidate that wins on ring
    // closure while missing the requested count by 30%, and the caller has no way
    // to say "the budget is the promise".  With the gate on, a candidate outside
    // +/-5% carries a penalty that grows with the miss, so a candidate that kept the
    // budget wins at equal topology quality.  It stays a penalty rather than a
    // disqualification: when every candidate misses, the least wrong one still wins.
    if (budgetGate && morph.haveBudget && std::fabs(morph.budgetErrPct) > 5.0)
        penalty += 1000.0 + 100.0 * (std::fabs(morph.budgetErrPct) - 5.0);
    if (morph.quadRatioPct < 98.5)
        penalty += 50.0 * (98.5 - morph.quadRatioPct);
    if (dev.samples > 0 && dev.diag > 1e-20 && s.deviationHausdorffPctDiag > 1.0)
        penalty += 100.0 * (s.deviationHausdorffPctDiag - 1.0);
    s.hardPenalty = penalty;

    // #241: ringClosedFacePct measures rings pierced by a boundary, not flow
    // quality.  It stays in the score row for reporting but carries no weight in
    // candidate selection.  The remaining terms keep their historical ratios and
    // are renormalised to sum 1.0 (0.76 with deviation, 0.72 without) so both
    // branches keep the same 0..100 scale.
    const double poleScore = std::max(0.0, 100.0 - morph.irregularVertexPct * 8.0);
    const double valScore = std::max(0.0, 100.0 - std::max(0.0, static_cast<double>(morph.valenceMax) - 8.0) * 6.0);
    const double aspectSub = std::max(0.0, 100.0 - std::max(0.0, morph.quadAspectP95 - 1.5) * 20.0);
    const double twistSub = std::max(0.0, 100.0 - std::max(0.0, morph.quadTwistP95Deg - 15.0) * 2.5);
    const double sjSub = std::clamp(morph.scaledJacobianP05 * 100.0, 0.0, 100.0);
    const double angleSub = std::clamp(morph.quadAngleWithin60To120Pct, 0.0, 100.0);
    const double shapeScore = 0.30 * aspectSub + 0.30 * twistSub + 0.20 * sjSub + 0.20 * angleSub;
    const double poleClusterAdjusted = std::max(0.0, poleScore - morph.adjacentPoleRatio * 15.0);
    const double creaseSub = flow.haveCrease
        ? (flow.haveCreaseAlign
                  ? 0.6 * flow.creaseCoveragePct + 0.4 * flow.creaseAlignWithin15Pct
                  : flow.creaseCoveragePct)
        : 80.0;
    const double alignSub = flow.haveEdgeFlow ? std::max(0.0, 100.0 - flow.edgeFlowAlignP50Deg * 2.5) : 80.0;
    const double flowScore = 0.5 * creaseSub + 0.5 * alignSub;
    const double budgetScore = morph.haveBudget ? std::max(0.0, 100.0 - morph.budgetErrPct * 10.0) : 100.0;

    if (dev.samples > 0 && dev.diag > 1e-20) {
        const double devScore = std::max(0.0, 100.0 - s.deviationRmsPctDiag * 100.0 - s.deviationHausdorffPctDiag * 20.0);
        s.qualityScore = (0.16 * poleClusterAdjusted
                             + 0.08 * valScore
                             + 0.20 * shapeScore
                             + 0.12 * flowScore
                             + 0.15 * devScore
                             + 0.05 * budgetScore)
            / 0.76;
    } else {
        s.qualityScore = (0.20 * poleClusterAdjusted
                             + 0.10 * valScore
                             + 0.22 * shapeScore
                             + 0.15 * flowScore
                             + 0.05 * budgetScore)
            / 0.72;
    }
    return s;
}

bool CandidateSelector::run(
    const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles,
    const std::vector<CandidateParams>& candidates,
    const std::function<void(AutoRemesher*, const CandidateParams&, bool forSearch)>& configure,
    bool inputClosed,
    size_t inputComponents,
    AutoSelectResult* result,
    bool budgetGate)
{
    if (nullptr == result || candidates.empty())
        return false;

    const size_t count = candidates.size();
    std::vector<std::unique_ptr<AutoRemesher>> instances(count);
    std::vector<CandidateScore> scores(count);
    result->budgetGate = budgetGate;

    const auto runOne = [&](size_t i) {
        const auto t0 = std::chrono::steady_clock::now();
        instances[i] = std::make_unique<AutoRemesher>(vertices, triangles);
        configure(instances[i].get(), candidates[i], true);
        const bool ok = instances[i]->remesh();
        const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (ok) {
            scores[i] = evaluateCandidate(i, candidates[i], *instances[i], inputClosed, sec,
                budgetGate);
        } else {
            scores[i].index = i;
            scores[i].params = candidates[i];
            scores[i].succeeded = false;
            scores[i].seconds = sec;
            scores[i].surfacePenalty = 1e9;
            scores[i].hardPenalty = 1e9;
            scores[i].qualityScore = 0.0;
        }
    };

    const size_t batchSize = (inputComponents <= 4) ? count : 2;
    for (size_t base = 0; base < count; base += batchSize) {
        const size_t end = std::min(count, base + batchSize);
        tbb::parallel_for(tbb::blocked_range<size_t>(base, end, 1),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t i = range.begin(); i != range.end(); ++i)
                    runOne(i);
            });
    }

    size_t winnerIdx = 0;
    for (size_t i = 1; i < count; ++i) {
        const CandidateScore& cur = scores[i];
        const CandidateScore& best = scores[winnerIdx];
        if (cur.succeeded != best.succeeded) {
            if (cur.succeeded)
                winnerIdx = i;
            continue;
        }
        if (cur.surfacePenalty + 1e-6 < best.surfacePenalty) {
            winnerIdx = i;
            continue;
        }
        if (best.surfacePenalty + 1e-6 < cur.surfacePenalty)
            continue;
        if (cur.hardPenalty + 1e-6 < best.hardPenalty) {
            winnerIdx = i;
            continue;
        }
        if (best.hardPenalty + 1e-6 < cur.hardPenalty)
            continue;
        if (cur.qualityScore > best.qualityScore + 1e-6)
            winnerIdx = i;
    }

    result->winnerIndex = winnerIdx;
    result->scores = std::move(scores);
    result->winner = std::move(instances[winnerIdx]);
    for (size_t i = 0; i < count; ++i) {
        if (i != winnerIdx)
            instances[i].reset();
    }

    if (!result->winner || !result->scores[winnerIdx].succeeded)
        return false;

    configure(result->winner.get(), candidates[winnerIdx], false);
    if (!result->winner->finalizePostProcess())
        return false;
    // The search measured every candidate with symmetry off and UV export off,
    // so the winner's row described the mesh before the real post-process ran:
    // mirroring adds and drops faces, packing rewrites the UVs.  Re-measure the
    // winner so the reported row and the delivered mesh are the same object.
    result->scores[winnerIdx] = evaluateCandidate(
        winnerIdx, candidates[winnerIdx], *result->winner,
        inputClosed, result->scores[winnerIdx].seconds, budgetGate);
    result->scoresRefreshed = true;
    return true;
}

}
