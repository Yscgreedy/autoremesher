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
#ifndef AUTO_REMESHER_CANDIDATE_SELECTOR_H
#define AUTO_REMESHER_CANDIDATE_SELECTOR_H

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/FeaturePolicy>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace AutoRemesher {

struct CandidateParams {
    std::string label;
    double sharpEdgeDegrees = 60.0;
    // #230: from the preset; never re-derived from sharpEdgeDegrees.
    FeaturePolicy featurePolicy = FeaturePolicy::Organic;
    double adaptivity = 0.5;
    double anisotropy = 0.0;
    double smoothNormalDegrees = 0.0;
    double edgeScaling = 1.0;
};

struct CandidateScore {
    size_t index = 0;
    CandidateParams params;
    bool succeeded = false;
    double seconds = 0.0;
    // #255: downstream-visible surface defects (self-intersecting faces and the
    // share of inverted quads).  Compared before hardPenalty and qualityScore so
    // a cleaner surface is never traded for topology proxies or a pseudo-metric.
    double surfacePenalty = 0.0;
    double hardPenalty = 0.0;
    double qualityScore = 0.0;
    size_t quads = 0;
    size_t nonQuads = 0;
    size_t boundaryEdges = 0;
    size_t nonManifoldEdges = 0;
    size_t valenceMax = 0;
    double budgetErrPct = 0.0;
    double ringClosedPct = 0.0;
    double polesPct = 0.0;
    double aspectP95 = 0.0;
    double twistP95 = 0.0;
    double creaseCoveragePct = 0.0;
    double edgeFlowP50Deg = 0.0;
    double deviationP95 = 0.0;
    double deviationRmsPctDiag = 0.0;
    double deviationHausdorffPctDiag = 0.0;
    double scaledJacobianMin = 0.0;
    double scaledJacobianNegativePct = 0.0;
    double adjacentPoleRatio = 0.0;
    size_t selfIntersectingFaces = 0;
};

struct AutoSelectResult {
    size_t winnerIndex = 0;
    std::vector<CandidateScore> scores;
    std::unique_ptr<AutoRemesher> winner;
    // True when the winner's row above was re-measured after the post-process
    // that the search had switched off (symmetry, UV export).  Without it,
    // candidates[winner].quads and the delivered topology.faces describe two
    // different meshes whenever --symmetry is in play.
    bool scoresRefreshed = false;
    // Whether the run's winner was chosen with the budget gate on; the report
    // echoes it so a surprising winner can be attributed to the policy.
    bool budgetGate = false;
};

class CandidateSelector {
public:
    static std::vector<CandidateParams> buildCandidates(
        const CandidateParams& base,
        size_t maxCandidates);

    static CandidateScore evaluateCandidate(
        size_t index,
        const CandidateParams& params,
        const AutoRemesher& remesher,
        bool inputClosed,
        double seconds,
        bool budgetGate = false);

    // `budgetGate` puts a hard penalty on a candidate whose delivered count misses
    // the requested budget by more than 5%.  Off by default: the historical winner
    // is the one the scores rank, and turning this on can select a different mesh.
    static bool run(
        const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles,
        const std::vector<CandidateParams>& candidates,
        const std::function<void(AutoRemesher*, const CandidateParams&, bool forSearch)>& configure,
        bool inputClosed,
        size_t inputComponents,
        AutoSelectResult* result,
        bool budgetGate = false);
};

}

#endif
