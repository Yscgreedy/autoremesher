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
#include <AutoRemesher/ConstrainedLeastSquares>
#include <AutoRemesher/MixedIntegerLeastSquares>
#include <AutoRemesher/QuadParameterizer>
#include <AutoRemesher/SurfaceMesh>
#include <core/base/environment.h>
#include <core/base/logging.h>
#include <core/cover/quadparameterizer_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <map>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <queue>
#include <span>

namespace AutoRemesher {

bool QuadParameterizer::parameterize(const ParameterizeRequest& request)
{
    // The request carries pointers, so the mandatory ones (surface, triangles and
    // the result slot) are checked before they are dereferenced; every legacy call
    // site passes all three.
    if (nullptr == request.vertices || nullptr == request.triangles || nullptr == request.result)
        return false;
    const std::vector<Vector3>& vertices = *request.vertices;
    const std::vector<std::vector<size_t>>& triangles = *request.triangles;
    const std::vector<Vector3>* const guidance = request.guidance;
    const double scaling = request.scaling;
    const double hardEdgeDegrees = request.hardEdgeDegrees;
    Result* const result = request.result;
    const std::vector<double>* const faceScaling = request.faceScaling;
    const std::vector<double>* const faceScalingU = request.faceScalingU;
    const std::vector<double>* const faceScalingV = request.faceScalingV;
    const size_t targetQuadCount = request.targetQuadCount;
    const ProgressHandler* const progressHandler = request.progressHandler;
    CoverBudgetReport* const budgetReport = request.budgetReport;
    const BudgetCalibration& calibration = request.calibration;
    const int maximumCoverAttemptsRequested = request.maximumCoverAttempts;
    const int curlMode = request.curlMode;
    const std::vector<int>* const faceMaterialIds = request.faceMaterialIds;
    [[maybe_unused]] const FeatureGraph* const featureGraph = request.featureGraph;

    const bool pinAcrossScale = 1 == curlMode;
    const auto report = [progressHandler](float fraction, const char* name) {
        if (nullptr != progressHandler && *progressHandler)
            (*progressHandler)(fraction, name);
    };

    if (vertices.empty() || triangles.empty() || scaling <= 0.0)
        return false;
    report(0.0f, "Initializing cover field");
    SurfaceMesh mesh(vertices, triangles);
    if (mesh.faceCount() != triangles.size())
        return false;
    if (nullptr != faceMaterialIds && faceMaterialIds->size() == mesh.faceCount())
        mesh.setFaceMaterialIds(*faceMaterialIds);
    const size_t corners = mesh.cornerCount();
    const size_t uvVariables = 2 * corners;
    double scale = std::max(1e-12, scaling * mesh.averageEdgeLength());
    const double baseScale = scale;

    // The report is written even when nobody asks for it: a local sink keeps the
    // bookkeeping uniform instead of threading a nullable pointer through every
    // branch, and clearing here means a reused instance never shows stale samples.
    QuadParameterizer::CoverBudgetReport budgetSink;
    QuadParameterizer::CoverBudgetReport* budget = nullptr != budgetReport ? budgetReport : &budgetSink;
    const double efficiency = cover_detail::clampExtractionEfficiency(calibration.efficiency);
    budget->attempts.clear();
    budget->extractionEfficiency = efficiency;
    budget->tolerancePct = calibration.tolerancePct;
    budget->calibrationSource = calibration.source;
    budget->baseScale = baseScale;
    budget->diverged = false;
    budget->clamped = false;
    budget->targetQuads = targetQuadCount;

    std::vector<Vector3> normals;
    std::vector<Vector3> fieldBeforeBrush;
    cover_detail::initializeFieldAndNormals(mesh,
        guidance ? std::span<const Vector3>(*guidance) : std::span<const Vector3> {},
        &normals, &result->field);
    const bool trackDirectionalScale = faceScalingU && faceScalingV
        && faceScalingU->size() == mesh.faceCount() && faceScalingV->size() == mesh.faceCount();
    if (trackDirectionalScale)
        fieldBeforeBrush = result->field;

    std::vector<double> activeScalingU(mesh.faceCount(), 1.0), activeScalingV(mesh.faceCount(), 1.0);
    if (trackDirectionalScale) {
        activeScalingU = *faceScalingU;
        activeScalingV = *faceScalingV;
    }

    report(0.04f, "Smoothing cross field");
    if (!(guidance && guidance->size() == mesh.faceCount()))
        cover_detail::smoothCrossField(mesh, normals, hardEdgeDegrees, &result->field);
    cover_detail::brushFieldAlongSpanningTree(mesh, normals, &result->field);

    report(0.14f, "Computing corner rotations");
    const std::vector<int> rotation = cover_detail::computeCornerRotations(mesh, result->field, normals);
    result->cornerRotations = rotation;
    std::vector<signed char> cornerConstraints = cover_detail::computeCornerConstraints(mesh, result->field,
        normals, hardEdgeDegrees);
    if (trackDirectionalScale)
        cover_detail::applyDirectionalSwaps(mesh, fieldBeforeBrush, result->field, normals,
            &activeScalingU, &activeScalingV);
    std::vector<Vector3>().swap(fieldBeforeBrush);

    // The scale below is the size of one quad in world units.  The legacy value
    // comes from the average edge length, which is only correct for a uniform
    // density field: the adaptive field scales each face by up to 3x and the
    // produced quad count goes with 1/s^2, so the requested budget can be off by
    // more than 2x.  When a budget is given, solve the single scalar s with
    //     target = SUM_f area_f / (s * fs_f * u_f) / (s * fs_f * v_f)
    // which is one square root, no iteration.  This is the start of the budget
    // search rather than its answer: the closed form is accurate on the body and
    // head models but lands 46% high on the shoe, so the samples below are what
    // decides the scale.  The clamp keeps a degenerate island from asking for a
    // scale the cover cannot represent.
    if (targetQuadCount > 0) {
        double quadFootprintSum = 0.0;
        for (size_t f = 0; f < mesh.faceCount(); ++f) {
            const auto& triangle = triangles[f];
            const Vector3& a = vertices[triangle[0]];
            const Vector3& b = vertices[triangle[1]];
            const Vector3& d = vertices[triangle[2]];
            const double area = 0.5 * Vector3::crossProduct(b - a, d - a).length();
            const double faceScale = faceScaling && faceScaling->size() == mesh.faceCount()
                ? std::max(1e-12, (*faceScaling)[f])
                : 1.0;
            const double directionalU = std::max(1e-12, activeScalingU[f]);
            const double directionalV = std::max(1e-12, activeScalingV[f]);
            quadFootprintSum += area / (faceScale * faceScale * directionalU * directionalV);
        }
        if (quadFootprintSum > 0.0 && std::isfinite(quadFootprintSum)) {
            const double solved = std::sqrt(quadFootprintSum / (double)targetQuadCount);
            const double bounded = std::clamp(solved, baseScale / 3.0, baseScale * 3.0);
            // A clamped start is worth reporting: the analytic scale wanted to
            // leave the range the cover can be trusted in, so the first sample is
            // not the one the model asked for.
            if (bounded != solved)
                budget->clamped = true;
            scale = bounded;
            if (nullptr != getEnvironment("AR_TRACE_EXACT_TARGET")) {
                char trace[512];
                snprintf(trace, sizeof(trace),
                    "[exact-target] faces=%zu target=%zu solved=%.6g base=%.6g used=%.6g\n",
                    mesh.faceCount(), targetQuadCount, solved, baseScale, scale);
                Log::write(Log::Normal, trace);
            }
        }
    }

    report(0.20f, "Correcting field curl");
    cover_detail::applyCurlCorrection(mesh, normals, rotation, cornerConstraints,
        faceScaling ? std::span<const double>(*faceScaling) : std::span<const double> {},
        scale, 1e-4, &activeScalingU, &activeScalingV, &result->field,
        pinAcrossScale);
    std::vector<char> seam = cover_detail::computeSeam(mesh, rotation);

    if (nullptr != getEnvironment("AR_DIAG_CHARTS")) {
        size_t seamEdges = 0;
        for (const char isSeam : seam)
            if (isSeam)
                ++seamEdges;
        // Charts are the connected components of the non seam edges.
        std::vector<size_t> chartOf(mesh.faceCount(), SurfaceMesh::npos);
        std::vector<size_t> chartSizes;
        std::deque<size_t> queue;
        for (size_t f = 0; f < mesh.faceCount(); ++f) {
            if (chartOf[f] != SurfaceMesh::npos)
                continue;
            const size_t chart = chartSizes.size();
            chartOf[f] = chart;
            size_t size = 0;
            queue.push_back(f);
            while (!queue.empty()) {
                const size_t current = queue.front();
                queue.pop_front();
                ++size;
                for (size_t c = 3 * current; c < 3 * current + 3; ++c) {
                    const size_t other = mesh.oppositeCorner(c);
                    if (other == SurfaceMesh::npos || seam[c])
                        continue;
                    const size_t g = mesh.cornerFace(other);
                    if (chartOf[g] != SurfaceMesh::npos)
                        continue;
                    chartOf[g] = chart;
                    queue.push_back(g);
                }
            }
            chartSizes.push_back(size);
        }
        size_t largest = 0;
        for (const size_t size : chartSizes)
            if (size > largest)
                largest = size;
        {
            char trace[512];
            snprintf(trace, sizeof(trace),
                "[charts] faces=%zu seamEdges=%zu charts=%zu largest=%zu (%.1f%%)\n",
                mesh.faceCount(), seamEdges, chartSizes.size(), largest,
                mesh.faceCount() > 0 ? 100.0 * (double)largest / (double)mesh.faceCount() : 0.0);
            Log::write(Log::Debug, trace);
        }
    }

    // The cover solve reports on its own 0..1, so remap it into the tail of this
    // function's range and keep the fractions monotonic end to end.
    ProgressHandler coverProgress;
    if (nullptr != progressHandler && *progressHandler) {
        coverProgress = [progressHandler](float fraction, const char* name) {
            (*progressHandler)(0.35f + 0.63f * fraction, name);
        };
    }

    // How many quads the parameterization covers is its UV area: one quad is one
    // unit cell.  Extraction keeps most of that, so aim slightly above the budget
    // and use the measured UV area to correct the scale.  Only the cover is
    // repeated - the curl correction and the seam stay as they are, because a
    // global change of s scales UV uniformly.
    const auto uvAreaOf = [&mesh](const std::vector<double>& values) {
        double area = 0.0;
        for (size_t f = 0; f < mesh.faceCount(); ++f) {
            const size_t c0 = 3 * f;
            const double ax = values[2 * c0], ay = values[2 * c0 + 1];
            const double bx = values[2 * (c0 + 1)], by = values[2 * (c0 + 1) + 1];
            const double dx = values[2 * (c0 + 2)], dy = values[2 * (c0 + 2) + 1];
            area += 0.5 * std::fabs((bx - ax) * (dy - ay) - (by - ay) * (dx - ax));
        }
        return area;
    };
    // Extraction keeps every unit cell that is fully inside the parameterized
    // region and drops the ones the mesh boundary cuts.  However, boundary edges
    // that are already U/V-aligned (constrained) lose much less than oblique
    // boundary edges, so weight constrained boundary edges at 0.25x.
    double boundaryPerimeter = 0.0;
    for (size_t c = 0; c < mesh.cornerCount(); ++c) {
        if (mesh.oppositeCorner(c) == SurfaceMesh::npos) {
            const double w = (c < cornerConstraints.size() && cornerConstraints[c] != 0) ? 0.25 : 1.0;
            boundaryPerimeter += w * mesh.edgeVector(c).length();
        }
    }
    std::vector<double> allValues;
    // Tiny islands (a handful of quads) cannot be steered this way: their
    // boundary loss is the same order as their UV area, so the correction would
    // chase its own tail.  They keep the analytic scale and one cover solve.
    const bool tightenTarget = targetQuadCount >= 32;
    const double scaleLowerBound = baseScale / 3.0;
    const double scaleUpperBound = baseScale * 3.0;
    // Eight, not four.  The response of the integer cover is a staircase: one more
    // ring of cells around a 2K island is 5-20% of its count, so four samples can
    // miss the step that holds the target and ship the neighbouring one.  The loop
    // still stops on its own (deviation <= 0.02, no improvement, or a repeated
    // probe), so cases that converge in two samples pay nothing.
    int maximumCoverAttempts = tightenTarget ? 8 : 1;
    if (maximumCoverAttemptsRequested > 0)
        maximumCoverAttempts = tightenTarget ? std::clamp(maximumCoverAttemptsRequested, 1, 8) : 1;
    // Reported rather than assumed: the cap is a cost decision, and a caller that
    // asked for more should be able to read that it got eight.
    budget->attemptsRequested = maximumCoverAttemptsRequested;
    budget->attemptsAllowed = maximumCoverAttempts;
    // A sample that overshot bounds the target scale from below and one that came
    // short bounds it from above, so the pair brackets the answer once both exist.
    double boundBelow = 0.0, boundAbove = 0.0;
    // Solving a scale that was already solved would spend 1.8 s to reproduce a
    // number already in the table.
    // Keyed on the response, not on the scale.  Two scales a fraction of a percent
    // apart reproduce the same integer solution, so a 1e-6 scale comparison does
    // not notice that an attempt is about to re-measure a step already in the
    // table: horse@2000 spent its last attempt 0.13% away from a sample that had
    // answered 1.3% differently.  The candidate's uv area is projected with the
    // same 1/s^2 law the step uses, and a small scale radius covers the flat spot
    // itself, where the projection is flat by construction.
    const auto alreadyTried = [&budget](double candidate, double currentScale, double currentUvArea) {
        for (const auto& sample : budget->attempts) {
            if (std::fabs(candidate - sample.scale) <= 5e-3 * std::max(std::fabs(sample.scale), 1e-30))
                return true;
            if (!(sample.uvArea > 0.0) || !(currentUvArea > 0.0) || !(candidate > 0.0) || !(currentScale > 0.0))
                continue;
            const double ratio = currentScale / candidate;
            const double projected = currentUvArea * ratio * ratio;
            if (std::fabs(projected - sample.uvArea) <= 0.02 * sample.uvArea)
                return true;
        }
        return false;
    };
    std::vector<double> bestValues;
    MixedIntegerLeastSquares::IntegerSnapshot bestSnapshot;
    size_t bestAttempt = 0;
    double bestScale = scale, bestDeviation = 0.0, previousDeviation = 0.0;
    double previousScale = scale, previousUvArea = 0.0;
    bool haveBest = false;
    int worseningStreak = 0;
    const double referenceScale = scale;
    {
        cover_detail::CutGraph coverGraph = cover_detail::buildCutGraph(mesh, rotation, seam);
        const size_t coverVariableCount = 2 * coverGraph.cutVertexCount + 2 * coverGraph.seamArcCount;
        MixedIntegerLeastSquares coverSolver(coverVariableCount);
        const cover_detail::CoverContext baseCtx {
            .mesh = mesh,
            .field = result->field,
            .normals = normals,
            .rotation = rotation,
            .seam = seam,
            .cornerConstraints = cornerConstraints,
            .scalingU = activeScalingU,
            .scalingV = activeScalingV,
            .faceScaling = faceScaling ? std::span<const double>(*faceScaling) : std::span<const double> {},
            .scale = referenceScale,
        };
        cover_detail::prepareQuadCover(baseCtx, coverGraph, &coverSolver, coverProgress ? &coverProgress : nullptr);
        std::vector<uint8_t> cutVertexBlocked(coverGraph.cutVertexCount, 0);
        for (size_t c = 0; c < mesh.cornerCount(); ++c) {
            const size_t cutV = coverGraph.cutVertexOfCorner[c];
            if (cutV >= cutVertexBlocked.size())
                continue;
            const size_t v = mesh.cornerVertex(c);
            const bool onBoundary = (mesh.oppositeCorner(c) == SurfaceMesh::npos);
            const bool onSeam = (v < coverGraph.seamEdgesAtVertex.size() && !coverGraph.seamEdgesAtVertex[v].empty());
            const bool isConstrained = (c < cornerConstraints.size() && cornerConstraints[c] != 0);
            if (onBoundary || onSeam || isConstrained)
                cutVertexBlocked[cutV] = 1;
        }
        std::vector<Vector3>().swap(normals);
        std::vector<signed char>().swap(cornerConstraints);
        std::vector<char>().swap(seam);

        for (int attempt = 0; attempt < maximumCoverAttempts; ++attempt) {
            if (!cover_detail::solvePreparedQuadCover(&coverSolver, coverGraph, referenceScale, scale, corners,
                    attempt > 0, nullptr, &allValues, coverProgress ? &coverProgress : nullptr))
                return false;
            if (!tightenTarget)
                break;
            const double uvArea = uvAreaOf(allValues);
            if (!(uvArea > 0.0) || !std::isfinite(uvArea))
                break;
            const double boundaryLossCells = boundaryPerimeter / (2.0 * scale);
            if (boundaryLossCells > 0.5 * uvArea)
                break; // the model does not apply below this size
            // Extraction also loses cells at seams and around irregular vertices; on
            // the test models that residual is a stable 4-5% on top of the boundary
            // strip, so judge the attempt by the calibrated estimate rather than by
            // the raw cell count.
            const double predictedQuads = (uvArea - boundaryLossCells) * efficiency;
            const double error = predictedQuads / (double)targetQuadCount;
            if (nullptr != getEnvironment("AR_TRACE_EXACT_TARGET")) {
                char trace[512];
                snprintf(trace, sizeof(trace),
                    "[exact-target] attempt=%d scale=%.6g uvArea=%.1f boundaryLoss=%.1f predicted=%.1f target=%zu error=%.4f\n",
                    attempt, scale, uvArea, boundaryLossCells, predictedQuads, targetQuadCount, error);
                Log::write(Log::Normal, trace);
            }
            QuadParameterizer::CoverBudgetAttempt sample;
            sample.scale = scale;
            sample.uvArea = uvArea;
            sample.boundaryLoss = boundaryLossCells;
            sample.predicted = predictedQuads;
            sample.error = error;
            budget->attempts.push_back(sample);
            const double deviation = std::fabs(error - 1.0);
            // Keep a copy of the winning solve instead of re-running it at the end:
            // the adopted scale is usually not the last one, and a second solve for it
            // would cost another 1.8 s to reproduce a result already in hand.
            if (!haveBest || deviation < bestDeviation) {
                haveBest = true;
                bestDeviation = deviation;
                bestScale = scale;
                bestAttempt = budget->attempts.size() - 1;
                bestValues = allValues;
                bestSnapshot = coverSolver.captureSnapshot();
            }
            if (deviation <= 0.02)
                break;
            if (error > 1.0) {
                boundBelow = std::max(boundBelow, scale);
            } else if (boundAbove <= 0.0 || scale < boundAbove) {
                boundAbove = scale;
            }
            if (attempt + 1 == maximumCoverAttempts)
                break;
            // Two attempts in a row that both moved away from the budget mean the walk
            // is not heading anywhere; the history already holds a better sample than
            // whatever the next step would produce.
            if (attempt > 0) {
                if (deviation > previousDeviation) {
                    if (++worseningStreak >= 2) {
                        budget->diverged = true;
                        break;
                    }
                } else {
                    worseningStreak = 0;
                }
            }
            previousDeviation = deviation;
            // uvArea goes with 1/s^2 and the boundary loss with 1/s, so the next
            // scale solves uvArea/k^2 - P/(2 s k) = target for k.
            const double neededUvArea = (double)targetQuadCount / efficiency + boundaryLossCells;
            double next = scale * std::sqrt(uvArea / neededUvArea);
            // The end of the allowed range on the side the error asks for; used both as
            // the midpoint anchor below and as the way out of a repeated probe.
            const double farBound = error > 1.0 ? scaleUpperBound : scaleLowerBound;
            if (boundBelow > 0.0 && boundAbove > 0.0) {
                // Both sides have been sampled, so a step that leaves the bracket is an
                // extrapolation nothing measured; bisect the bracket instead.
                if (!(next > boundBelow && next < boundAbove))
                    next = std::sqrt(boundBelow * boundAbove);
            } else if (attempt > 0 && ((scale > previousScale) == (uvArea > previousUvArea))) {
                // Scale and area moved the same way, which is the opposite of what
                // 1/s^2 predicts - the response is the staircase - so the model step is
                // not evidence for anything.  Bisect locally, between the best sample
                // and the sample that just answered: the far bound is a whole cover
                // away, and spending the attempt there measures a scale nobody asked
                // about.  spot@2000 did exactly that and jumped from 1944 to 3283.
                next = std::sqrt(bestScale * scale);
            }
            if (alreadyTried(next, scale, uvArea))
                next = (boundBelow > 0.0 && boundAbove > 0.0)
                    ? std::sqrt(boundBelow * boundAbove)
                    : std::sqrt(bestScale * next);
            if (next < scaleLowerBound) {
                next = scaleLowerBound;
                budget->clamped = true;
            } else if (next > scaleUpperBound) {
                next = scaleUpperBound;
                budget->clamped = true;
            }
            if (std::fabs(next - scale) <= 1e-12 * scale)
                break;
            previousScale = scale;
            previousUvArea = uvArea;
            scale = next;
        }

        // Ship the best sample, not the last one: the loop stops as soon as it stops
        // improving, so the final attempt is often the worst of the set.
        if (haveBest && bestValues.size() == allValues.size()) {
            allValues.swap(bestValues);
            std::vector<double>().swap(bestValues);
            if (bestAttempt < budget->attempts.size())
                budget->attempts[bestAttempt].used = true;
        } else {
            std::vector<double>().swap(bestValues);
        }

        // Hold the winning integer jumps fixed and perform progressive injectivity
        // barrier polishing whenever negative or near-degenerate Jacobians exist.
        const double winningScale = haveBest ? bestScale : scale;
        // #220 stage 2B: the two schedule switches that survived long enough to be
        // measured, both default-off, so the default build is exactly the pre-2B
        // behaviour.  Presence only: AR_...=0 still turns a switch on, the same
        // convention the other AR_* flags in this file use.  Neither one is a
        // keeper - see the stage 2B report; they are kept because they are the
        // reproducible form of a negative result.
        const bool stiffnessOnReachableFolds = nullptr != getEnvironment("AR_POLISH_FACE_MASK");
        const bool backtrackOnReject = nullptr != getEnvironment("AR_POLISH_BACKTRACK");
        auto countNegativeJacobians = [&](const std::vector<double>& cornerUvs, double activeScale,
                                          std::vector<double>* stiffness, double* minJacobianOut) {
            size_t negCount = 0;
            double minJac = std::numeric_limits<double>::max();
            for (size_t f = 0; f < mesh.faceCount(); ++f) {
                const size_t c0 = 3 * f, c1 = c0 + 1, c2 = c0 + 2;
                const double du1 = cornerUvs[2 * c1] - cornerUvs[2 * c0];
                const double dv1 = cornerUvs[2 * c1 + 1] - cornerUvs[2 * c0 + 1];
                const double du2 = cornerUvs[2 * c2] - cornerUvs[2 * c0];
                const double dv2 = cornerUvs[2 * c2 + 1] - cornerUvs[2 * c0 + 1];
                const double uvArea2 = du1 * dv2 - dv1 * du2;
                const auto& tri = triangles[f];
                const double worldArea2 = Vector3::crossProduct(
                    vertices[tri[1]] - vertices[tri[0]],
                    vertices[tri[2]] - vertices[tri[0]])
                                              .length();
                const double faceScale = faceScaling && faceScaling->size() == mesh.faceCount()
                    ? std::max(1e-12, (*faceScaling)[f])
                    : 1.0;
                const double su = activeScale * faceScale * std::max(1e-12, activeScalingU[f]);
                const double sv = activeScale * faceScale * std::max(1e-12, activeScalingV[f]);
                const double targetUvArea2 = worldArea2 / std::max(1e-24, su * sv);
                if (targetUvArea2 <= 1e-24)
                    continue;
                const double jacobian = uvArea2 / targetUvArea2;
                if (jacobian < minJac)
                    minJac = jacobian;
                if (jacobian < -0.02) {
                    ++negCount;
                    if (nullptr != stiffness) {
                        // #220 stage 2B (2a), hypothesis: a fold whose three corners
                        // are all pinned (seam, boundary or constrained) is energy
                        // with nowhere to go, so the solve can only push it into the
                        // free faces around it.  The hypothesis is wrong, and the
                        // switch is the measurement of how wrong: cutVertexBlocked
                        // is the *barrier descent's* movable set, while every cover
                        // vertex is a free continuous variable of the fixed-integer
                        // polish.  With the mask on, fandisk's cover folds go 70 ->
                        // 85 and its exported sj_neg 0.362 -> 0.776.  Kept off.
                        bool reachable = true;
                        if (stiffnessOnReachableFolds) {
                            reachable = false;
                            for (size_t k = 0; k < 3 && !reachable; ++k) {
                                const size_t cutV = coverGraph.cutVertexOfCorner[3 * f + k];
                                if (cutV >= cutVertexBlocked.size() || 0 == cutVertexBlocked[cutV])
                                    reachable = true;
                            }
                        }
                        if (reachable) {
                            (*stiffness)[f] = std::min(16.0, (*stiffness)[f] * 4.0);
                            for (size_t k = 0; k < 3; ++k) {
                                const size_t adj = mesh.adjacentFace(3 * f + k);
                                if (adj != SurfaceMesh::npos)
                                    (*stiffness)[adj] = std::min(4.0, (*stiffness)[adj] * 1.25);
                            }
                        }
                    }
                }
            }
            if (nullptr != minJacobianOut)
                *minJacobianOut = minJac;
            return negCount;
        };

        std::vector<double> faceStiffness(mesh.faceCount(), 1.0);
        // #220 stage 2A: the weight set the polish is about to be asked with.  One
        // pass over the faces per round is free next to a MILS solve, and it is
        // what lets a refusal say whether the system was already stiff (the
        // overshoot reading) or untouched (the gate reading).
        const auto stiffnessProfile = [&faceStiffness](size_t* stiffenedFaces, double* maxWeight) {
            size_t raised = 0;
            double worst = 0.0;
            for (const double weight : faceStiffness) {
                if (weight > 1.0)
                    ++raised;
                if (weight > worst)
                    worst = weight;
            }
            if (nullptr != stiffenedFaces)
                *stiffenedFaces = raised;
            if (nullptr != maxWeight)
                *maxWeight = worst;
        };
        double currentMinJac = 0.0;
        const size_t initialNegCount = countNegativeJacobians(allValues, winningScale, &faceStiffness, &currentMinJac);
        size_t finalNegCount = initialNegCount;
        const bool solverMatchesWinner = (!haveBest && tightenTarget == false)
            || (haveBest && !budget->attempts.empty() && bestAttempt + 1 == budget->attempts.size());
        // #220 stage 2B (2c): one step back into the affine feasible subspace.  The
        // polish and the round before it share the fixed integer jumps and the seam
        // translations, so uv(a) = (1-a)*old + a*new satisfies every constraint the
        // solver would enforce; no re-solve is needed to make the blend legal, and
        // the seam report confirms it stayed legal (edgesOffLattice and
        // arcsInconsistent stay 0 on every model measured).  It does what it says:
        // fandisk roundsRejected 1 -> 0 and cover folds 70 -> 59.  It also raises
        // the exported sj_neg 0.362 -> 0.725 and SI 8 -> 22, which is the real
        // result of stage 2B: the cover's fold census and the export's fold census
        // are not the same quantity.  Kept off.
        const auto backtrackTowardsOld = [&](const std::vector<double>& oldValues,
                                             const std::vector<double>& polishedValues, double activeScale,
                                             size_t* negCount, double* minJacobian) {
            static constexpr double kAlphas[3] = { 0.5, 0.25, 0.125 };
            for (const double alpha : kAlphas) {
                std::vector<double> blended(oldValues.size());
                for (size_t i = 0; i < blended.size(); ++i)
                    blended[i] = (1.0 - alpha) * oldValues[i] + alpha * polishedValues[i];
                double blendedMinJac = 0.0;
                const size_t blendedNeg = countNegativeJacobians(blended, activeScale, nullptr, &blendedMinJac);
                if (blendedNeg < *negCount
                    || (blendedNeg == *negCount && blendedMinJac > *minJacobian + 1e-4)) {
                    allValues = std::move(blended);
                    *negCount = blendedNeg;
                    *minJacobian = blendedMinJac;
                    return true;
                }
            }
            return false;
        };
        if (initialNegCount > 0) {
            if (!solverMatchesWinner && bestSnapshot.valid())
                coverSolver.restoreSnapshot(bestSnapshot, winningScale > 0.0 ? referenceScale / winningScale : 1.0);
            constexpr size_t kMaxPolishRounds = 3;
            for (size_t round = 0; round < kMaxPolishRounds && finalNegCount > 0; ++round) {
                const bool isLastRound = (round + 1 == kMaxPolishRounds);
                ++budget->polish.roundsRequested;
                size_t stiffenedBefore = 0;
                double maxStiffnessBefore = 0.0;
                stiffnessProfile(&stiffenedBefore, &maxStiffnessBefore);
                // The polish answers three things now, not one: whether it was
                // willing to run, why not when it was not, and how many integer
                // jumps were still free.  #220 stage 1 reports them; the accept
                // decision below still keys on the fold count alone.
                const MixedIntegerLeastSquares::PolishingOutcome outcome
                    = coverSolver.polishFixedWithGroupWeights(faceStiffness, isLastRound);
                // numeric answers with four plain flags because it cannot see this
                // layer's report vocabulary; the three states are assigned here,
                // where both vocabularies are visible.
                if (!outcome.attempted) {
                    budget->polish.lastState = BarrierPolishState::NotAttempted;
                    budget->polish.lastReason = BarrierPolishBlockReason::UnfixedIntegerJumps;
                } else if (!outcome.converged) {
                    budget->polish.lastState = BarrierPolishState::NotConverged;
                    budget->polish.lastReason = BarrierPolishBlockReason::UnfixedIntegerJumps;
                } else if (outcome.weightsMatched) {
                    budget->polish.lastState = BarrierPolishState::Converged;
                    budget->polish.lastReason = BarrierPolishBlockReason::WeightsUnchanged;
                } else {
                    budget->polish.lastState = BarrierPolishState::Converged;
                    budget->polish.lastReason = outcome.solved
                        ? BarrierPolishBlockReason::None
                        : BarrierPolishBlockReason::SolveFailed;
                }
                budget->polish.unfixedIntegerJumps = outcome.unfixedIntegerJumps;
                if (!outcome.solved) {
                    if (outcome.weightsMatched)
                        ++budget->polish.roundsEnergyUnchanged;
                    else if (!outcome.converged || !outcome.attempted)
                        ++budget->polish.roundsNotConverged;
                    else
                        ++budget->polish.roundsSolveFailed;
                    break;
                }
                ++budget->polish.roundsSolved;
                std::vector<double> polishedValues(2 * corners);
                for (size_t c = 0; c < corners; ++c) {
                    const size_t cutV = coverGraph.cutVertexOfCorner[c];
                    polishedValues[2 * c] = coverSolver.value(2 * cutV);
                    polishedValues[2 * c + 1] = coverSolver.value(2 * cutV + 1);
                }
                double newMinJac = 0.0;
                const size_t newNegCount = countNegativeJacobians(polishedValues, winningScale, &faceStiffness, &newMinJac);
                if (newNegCount < finalNegCount || (newNegCount == finalNegCount && newMinJac > currentMinJac + 1e-4)) {
                    finalNegCount = newNegCount;
                    currentMinJac = newMinJac;
                    allValues.swap(polishedValues);
                } else if (backtrackOnReject
                    && backtrackTowardsOld(allValues, polishedValues, winningScale, &finalNegCount, &currentMinJac)) {
                    // #220 stage 2B (2c): the polish overshot, but not out of the
                    // feasible set.  Old and polished values share the fixed integer
                    // jumps and the seam translations, so every convex combination of
                    // them is feasible without a re-solve; the recovered blend was
                    // accepted inside the lambda, and the weights the recovered state
                    // implies are what the next round is scheduled with.
                    countNegativeJacobians(allValues, winningScale, &faceStiffness, nullptr);
                } else {
                    // Solved, but the fold count did not move: the cover keeps the
                    // UVs it had, so the round bought nothing.
                    ++budget->polish.roundsRejected;
                    // #220 stage 2A: the refusal has exactly two causes, and the
                    // report keeps them apart instead of leaving "rejected: 1" to be
                    // interpreted.  A round that folded *more* faces than it was
                    // given is the stiffness overshoot; a round that folded the
                    // same faces with a min-jacobian gain under the 1e-4 threshold
                    // is the gate.  The profiles below say which weight set the
                    // round was asked with, before and after its own stiffening.
                    if (newNegCount > finalNegCount)
                        ++budget->polish.rejectedFoldsIncreased;
                    else
                        ++budget->polish.rejectedMinJacBelowThreshold;
                    size_t stiffenedAfter = 0;
                    double maxStiffnessAfter = 0.0;
                    stiffnessProfile(&stiffenedAfter, &maxStiffnessAfter);
                    budget->polish.lastRejectNegBefore = finalNegCount;
                    budget->polish.lastRejectNegAfter = newNegCount;
                    budget->polish.lastRejectMinJacBefore = currentMinJac;
                    budget->polish.lastRejectMinJacAfter = newMinJac;
                    budget->polish.lastRejectStiffenedBefore = stiffenedBefore;
                    budget->polish.lastRejectStiffenedAfter = stiffenedAfter;
                    budget->polish.lastRejectMaxStiffnessBefore = maxStiffnessBefore;
                    budget->polish.lastRejectMaxStiffnessAfter = maxStiffnessAfter;
                    break;
                }
            }
            coverSolver.releaseReducedEnergy();
        }
        if (finalNegCount > 0) {
            // Garanzha-Escobar regularized locally-injective barrier untangler on
            // interior non-seam, non-constrained cut vertices (fixed integer jumps).
            struct TriTargetInv {
                double inv00 = 0.0, inv01 = 0.0, inv10 = 0.0, inv11 = 0.0;
                double targetUvArea2 = 0.0;
                bool valid = false;
            };
            std::vector<TriTargetInv> triInv(mesh.faceCount());
            std::vector<std::vector<size_t>> cutVertexCorners(coverGraph.cutVertexCount);
            std::vector<std::vector<size_t>> cutVertexFaces(coverGraph.cutVertexCount);
            for (size_t c = 0; c < corners; ++c) {
                const size_t cutV = coverGraph.cutVertexOfCorner[c];
                if (cutV < cutVertexCorners.size()) {
                    cutVertexCorners[cutV].push_back(c);
                    const size_t f = mesh.cornerFace(c);
                    if (cutVertexFaces[cutV].empty() || cutVertexFaces[cutV].back() != f)
                        cutVertexFaces[cutV].push_back(f);
                }
            }
            for (size_t f = 0; f < mesh.faceCount(); ++f) {
                const auto& tri = triangles[f];
                const Vector3 w1 = vertices[tri[1]] - vertices[tri[0]];
                const Vector3 w2 = vertices[tri[2]] - vertices[tri[0]];
                const Vector3 crossW = Vector3::crossProduct(w1, w2);
                const double worldArea2 = crossW.length();
                if (!(worldArea2 > 1e-24))
                    continue;
                const double faceScale = faceScaling && faceScaling->size() == mesh.faceCount()
                    ? std::max(1e-12, (*faceScaling)[f])
                    : 1.0;
                const double su = winningScale * faceScale * std::max(1e-12, activeScalingU[f]);
                const double sv = winningScale * faceScale * std::max(1e-12, activeScalingV[f]);
                const double sAvg = std::sqrt(std::max(1e-24, su * sv));
                const Vector3 xAxis = w1.normalized();
                const Vector3 nAxis = crossW / worldArea2;
                const Vector3 yAxis = Vector3::crossProduct(nAxis, xAxis);
                const double a = Vector3::dotProduct(w1, xAxis) / sAvg;
                const double b = Vector3::dotProduct(w2, xAxis) / sAvg;
                const double d = Vector3::dotProduct(w2, yAxis) / sAvg;
                const double detW = a * d;
                if (std::fabs(detW) <= 1e-24)
                    continue;
                triInv[f].inv00 = d / detW;
                triInv[f].inv01 = -b / detW;
                triInv[f].inv10 = 0.0;
                triInv[f].inv11 = a / detW;
                triInv[f].targetUvArea2 = worldArea2 / std::max(1e-24, su * sv);
                triInv[f].valid = true;
            }

            std::vector<uint8_t> activeCutVert(coverGraph.cutVertexCount, 0);
            for (size_t ringPass = 0; ringPass < 2; ++ringPass) {
                std::vector<uint8_t> nextActive = activeCutVert;
                for (size_t f = 0; f < mesh.faceCount(); ++f) {
                    const size_t c0 = 3 * f, c1 = c0 + 1, c2 = c0 + 2;
                    bool markFace = false;
                    if (ringPass == 0) {
                        if (triInv[f].valid) {
                            const double du1 = allValues[2 * c1] - allValues[2 * c0];
                            const double dv1 = allValues[2 * c1 + 1] - allValues[2 * c0 + 1];
                            const double du2 = allValues[2 * c2] - allValues[2 * c0];
                            const double dv2 = allValues[2 * c2 + 1] - allValues[2 * c0 + 1];
                            const double jac = (du1 * dv2 - dv1 * du2) / triInv[f].targetUvArea2;
                            if (jac < 0.05)
                                markFace = true;
                        }
                    } else {
                        for (size_t k = 0; k < 3; ++k) {
                            const size_t cv = coverGraph.cutVertexOfCorner[c0 + k];
                            if (cv < activeCutVert.size() && activeCutVert[cv])
                                markFace = true;
                        }
                    }
                    if (markFace) {
                        for (size_t k = 0; k < 3; ++k) {
                            const size_t cv = coverGraph.cutVertexOfCorner[c0 + k];
                            if (cv < cutVertexBlocked.size() && !cutVertexBlocked[cv])
                                nextActive[cv] = 1;
                        }
                    }
                }
                activeCutVert.swap(nextActive);
            }

            std::vector<size_t> activeList;
            for (size_t cv = 0; cv < activeCutVert.size(); ++cv) {
                if (activeCutVert[cv] && !cutVertexFaces[cv].empty())
                    activeList.push_back(cv);
            }

            if (!activeList.empty()) {
                std::vector<double> barrierValues = allValues;
                auto faceBarrier = [&](size_t f, const std::vector<double>& vals, size_t* negOut) -> double {
                    const TriTargetInv& t = triInv[f];
                    if (!t.valid)
                        return 0.0;
                    const size_t c0 = 3 * f, c1 = c0 + 1, c2 = c0 + 2;
                    const double du1 = vals[2 * c1] - vals[2 * c0];
                    const double dv1 = vals[2 * c1 + 1] - vals[2 * c0 + 1];
                    const double du2 = vals[2 * c2] - vals[2 * c0];
                    const double dv2 = vals[2 * c2 + 1] - vals[2 * c0 + 1];
                    const double j00 = du1 * t.inv00 + du2 * t.inv10;
                    const double j01 = du1 * t.inv01 + du2 * t.inv11;
                    const double j10 = dv1 * t.inv00 + dv2 * t.inv10;
                    const double j11 = dv1 * t.inv01 + dv2 * t.inv11;
                    const double frob2 = j00 * j00 + j01 * j01 + j10 * j10 + j11 * j11;
                    const double det = (du1 * dv2 - dv1 * du2) / t.targetUvArea2;
                    if (nullptr != negOut && det < -0.02)
                        ++(*negOut);
                    constexpr double kEps = 0.05;
                    const double denom = det + std::sqrt(det * det + kEps * kEps);
                    return frob2 / std::max(1e-12, denom);
                };
                auto localEval = [&](size_t cv, const std::vector<double>& vals, size_t* negOut) -> double {
                    double sum = 0.0;
                    size_t neg = 0;
                    for (const size_t f : cutVertexFaces[cv])
                        sum += faceBarrier(f, vals, &neg);
                    if (nullptr != negOut)
                        *negOut = neg;
                    return sum;
                };
                auto setCutVertUv = [&](size_t cv, double u, double v, std::vector<double>& vals) {
                    for (const size_t c : cutVertexCorners[cv]) {
                        vals[2 * c] = u;
                        vals[2 * c + 1] = v;
                    }
                };

                constexpr size_t kMaxBarrierIters = 20;
                for (size_t iter = 0; iter < kMaxBarrierIters; ++iter) {
                    size_t iterMoved = 0;
                    for (const size_t cv : activeList) {
                        const size_t cRep = cutVertexCorners[cv].front();
                        const double u0 = barrierValues[2 * cRep];
                        const double v0 = barrierValues[2 * cRep + 1];
                        size_t negBefore = 0;
                        const double eBefore = localEval(cv, barrierValues, &negBefore);

                        constexpr double kFd = 1e-5;
                        setCutVertUv(cv, u0 + kFd, v0, barrierValues);
                        const double eUPlus = localEval(cv, barrierValues, nullptr);
                        setCutVertUv(cv, u0 - kFd, v0, barrierValues);
                        const double eUMinus = localEval(cv, barrierValues, nullptr);
                        setCutVertUv(cv, u0, v0 + kFd, barrierValues);
                        const double eVPlus = localEval(cv, barrierValues, nullptr);
                        setCutVertUv(cv, u0, v0 - kFd, barrierValues);
                        const double eVMinus = localEval(cv, barrierValues, nullptr);
                        setCutVertUv(cv, u0, v0, barrierValues);

                        const double gu = (eUPlus - eUMinus) / (2.0 * kFd);
                        const double gv = (eVPlus - eVMinus) / (2.0 * kFd);
                        const double gLen = std::hypot(gu, gv);
                        if (!(gLen > 1e-12) || !std::isfinite(gLen))
                            continue;
                        const double dirU = -gu / gLen;
                        const double dirV = -gv / gLen;

                        static constexpr double kSteps[5] = { 0.25, 0.12, 0.05, 0.02, 0.005 };
                        bool accepted = false;
                        for (const double step : kSteps) {
                            setCutVertUv(cv, u0 + step * dirU, v0 + step * dirV, barrierValues);
                            size_t negAfter = 0;
                            const double eAfter = localEval(cv, barrierValues, &negAfter);
                            if (negAfter <= negBefore && eAfter + 1e-9 < eBefore) {
                                accepted = true;
                                ++iterMoved;
                                break;
                            }
                        }
                        if (!accepted)
                            setCutVertUv(cv, u0, v0, barrierValues);
                    }
                    if (0 == iterMoved)
                        break;
                }

                double barrierMinJac = 0.0;
                const size_t barrierNegCount = countNegativeJacobians(barrierValues, winningScale, nullptr, &barrierMinJac);
                if (barrierNegCount < finalNegCount
                    || (barrierNegCount == finalNegCount && barrierMinJac > currentMinJac + 1e-4)) {
                    finalNegCount = barrierNegCount;
                    currentMinJac = barrierMinJac;
                    allValues.swap(barrierValues);
                }
            }
        }
        // #220 stage 1.  Two read-only pictures of the cover's own folds: which of
        // them the descent could reach at all, and whether the seam jumps are
        // still whole cells after rounding.  Nothing below feeds back into the
        // solve - the counters only leave through the report.
        budget->polish.foldedFacesTotal = finalNegCount;
        {
            // A fold whose three corners are pinned (seam, boundary or constrained)
            // cannot be reached by construction, because the descent only moves cut
            // vertices that are not pinned.  Counting the two populations apart is
            // the difference between "the barrier did not converge" and "the barrier
            // was never allowed to try", which is the question #216 had to answer by
            // hand.
            size_t pinnedFaces = 0;
            size_t freeFaces = 0;
            for (size_t f = 0; f < mesh.faceCount(); ++f) {
                const size_t c0 = 3 * f, c1 = c0 + 1, c2 = c0 + 2;
                const auto& tri = triangles[f];
                const double worldArea2 = Vector3::crossProduct(
                    vertices[tri[1]] - vertices[tri[0]],
                    vertices[tri[2]] - vertices[tri[0]])
                                              .length();
                if (!(worldArea2 > 1e-24))
                    continue;
                const double faceScale = faceScaling && faceScaling->size() == mesh.faceCount()
                    ? std::max(1e-12, (*faceScaling)[f])
                    : 1.0;
                const double su = winningScale * faceScale * std::max(1e-12, activeScalingU[f]);
                const double sv = winningScale * faceScale * std::max(1e-12, activeScalingV[f]);
                const double targetUvArea2 = worldArea2 / std::max(1e-24, su * sv);
                const double du1 = allValues[2 * c1] - allValues[2 * c0];
                const double dv1 = allValues[2 * c1 + 1] - allValues[2 * c0 + 1];
                const double du2 = allValues[2 * c2] - allValues[2 * c0];
                const double dv2 = allValues[2 * c2 + 1] - allValues[2 * c0 + 1];
                if ((du1 * dv2 - dv1 * du2) / std::max(1e-24, targetUvArea2) >= -0.02)
                    continue;
                size_t pinnedCorners = 0;
                for (size_t k = 0; k < 3; ++k) {
                    const size_t cv = coverGraph.cutVertexOfCorner[c0 + k];
                    if (cv < cutVertexBlocked.size() && cutVertexBlocked[cv])
                        ++pinnedCorners;
                }
                if (3 == pinnedCorners) {
                    ++pinnedFaces;
                } else {
                    ++freeFaces;
                }
            }
            budget->polish.foldedFacesPinned = pinnedFaces;
            budget->polish.foldedFacesFree = freeFaces;
            size_t pinnedVertices = 0;
            for (size_t cv = 0; cv < cutVertexBlocked.size(); ++cv) {
                if (cutVertexBlocked[cv])
                    ++pinnedVertices;
            }
            budget->polish.pinnedCutVertices = pinnedVertices;
        }
        {
            // Two seam invariants, deliberately kept apart (see the contract
            // comment): an arc must be ONE translation, and every edge's jump must
            // be a whole number of cells.  The first is what the extractor stitches
            // along; the second is what its rounding assumes.  Both are read from
            // the reconstructed jump, not from a UV difference: for a rotated pair
            // the cover pairs u of one side with v of the other, so a difference
            // measures the rotation instead (#220 stage 1 read 464 of fandisk's 580
            // seam edges as 0.4997 cells off lattice that way, which was the
            // half-cell signature of the misreading, not a defect).
            SeamDifferentialDiagnostics& seamStats = budget->seam;
            seamStats.seamEdges = coverGraph.seamEdges.size();
            seamStats.seamArcs = coverGraph.seamArcCount;
            constexpr double kLatticeTolerance = 0.05;
            constexpr double kArcTolerance = 1e-3;
            std::vector<char> offLatticeVertex(mesh.vertexCount(), 0);
            std::vector<char> arcSeen(coverGraph.seamArcCount, 0);
            std::vector<char> arcCounted(coverGraph.seamArcCount, 0);
            std::vector<double> arcU(coverGraph.seamArcCount, 0.0);
            std::vector<double> arcV(coverGraph.seamArcCount, 0.0);
            for (size_t e = 0; e < coverGraph.seamEdges.size(); ++e) {
                // The oriented corner is the side the arc's translation is measured
                // from.  Using the raw edge corner instead would flip the sign on
                // every other edge and turn one arc's single translation into a
                // fake spread of its own magnitude (measured before the fix: 69 to
                // 193 cells on arcs that are 1 cell wide).
                const size_t c = (!coverGraph.orientedSeamCorner.empty() && coverGraph.orientedSeamCorner[e] != SurfaceMesh::npos)
                    ? coverGraph.orientedSeamCorner[e]
                    : coverGraph.seamEdges[e];
                const size_t oc = mesh.oppositeCorner(c);
                if (SurfaceMesh::npos == oc)
                    continue;
                // The copy of one surface vertex on the other side is not the
                // opposite corner: corner c and corner oc are the two ends of the
                // edge, so the B-side copy of c's vertex is nextCorner(oc)'s cut
                // vertex.  The seam constraints in prepareQuadCover pair exactly
                // that way (transitions at the arc), and comparing c against oc
                // instead mixes two different vertices - measured as a 0.49-cell
                // residual on healthy seams before this pairing was fixed.
                const size_t cn = mesh.nextCorner(c);
                const size_t ocn = mesh.nextCorner(oc);
                // A quarter turn between the two charts makes the cover pair u of
                // one side with v of the other, so the jump is reconstructed with
                // the very same four cases prepareQuadCover writes its constraints
                // from, instead of being read off as a difference.  The pair order
                // is part of the formula: the transitions are (corner ->
                // nextCorner(opposite)) and (nextCorner(corner) -> opposite), and
                // treating (c, oc) as the (a, b) pair flips the sign on half of the
                // odd-quarter-turn edges - it reads +0.5 where the jump is -0.5.
                const int quarterTurns = (c < static_cast<size_t>(rotation.size()))
                    ? ((rotation[c] % 4) + 4) % 4
                    : 0;
                if (0 != quarterTurns)
                    ++seamStats.rotatedSeamEdges;
                const auto seamJump = [quarterTurns](double ua, double va, double ub, double vb,
                                          double* jumpU, double* jumpV) {
                    switch (quarterTurns) {
                    case 1:
                        *jumpU = ua - vb;
                        *jumpV = va + ub;
                        break;
                    case 2:
                        *jumpU = ua + ub;
                        *jumpV = va + vb;
                        break;
                    case 3:
                        *jumpU = ua + vb;
                        *jumpV = va - ub;
                        break;
                    default:
                        *jumpU = ua - ub;
                        *jumpV = va - vb;
                        break;
                    }
                };
                double jumpU = 0.0;
                double jumpV = 0.0;
                seamJump(allValues[2 * c], allValues[2 * c + 1],
                    allValues[2 * ocn], allValues[2 * ocn + 1], &jumpU, &jumpV);
                double otherJumpU = 0.0;
                double otherJumpV = 0.0;
                seamJump(allValues[2 * cn], allValues[2 * cn + 1],
                    allValues[2 * oc], allValues[2 * oc + 1], &otherJumpU, &otherJumpV);
                // Both pairs are constrained against the same arc translation, so
                // the residual takes the worse of the two: one number per edge.
                const double residual = std::max(
                    std::max(std::fabs(jumpU - std::round(jumpU)), std::fabs(jumpV - std::round(jumpV))),
                    std::max(std::fabs(otherJumpU - std::round(otherJumpU)),
                        std::fabs(otherJumpV - std::round(otherJumpV))));
                if (residual > seamStats.maxFractionalResidual)
                    seamStats.maxFractionalResidual = residual;
                if (0 != quarterTurns && residual > seamStats.maxRotatedFractionalResidual)
                    seamStats.maxRotatedFractionalResidual = residual;
                if (residual > kLatticeTolerance) {
                    ++seamStats.edgesOffLattice;
                    if (0 == quarterTurns)
                        ++seamStats.alignedEdgesOffLattice;
                    else
                        ++seamStats.rotatedEdgesOffLattice;
                    offLatticeVertex[mesh.cornerVertex(c)] = 1;
                    offLatticeVertex[mesh.cornerVertex(mesh.nextCorner(c))] = 1;
                }
                if (e < coverGraph.seamArcOfEdge.size() && coverGraph.seamArcOfEdge[e] < coverGraph.seamArcCount) {
                    const size_t arc = coverGraph.seamArcOfEdge[e];
                    // One arc, one translation: the comparison is on the
                    // reconstructed jump, so a rotated edge no longer reads as a
                    // spread of its own magnitude against its unrotated neighbours.
                    if (!arcSeen[arc]) {
                        arcSeen[arc] = 1;
                        arcU[arc] = jumpU;
                        arcV[arc] = jumpV;
                    } else {
                        const double spread = std::max(std::fabs(jumpU - arcU[arc]),
                            std::fabs(jumpV - arcV[arc]));
                        if (spread > seamStats.maxArcSpread)
                            seamStats.maxArcSpread = spread;
                        if (!arcCounted[arc] && spread > kArcTolerance) {
                            // One arc, two different jumps: nothing downstream can
                            // stitch along a translation that is not one number.
                            arcCounted[arc] = 1;
                            ++seamStats.arcsInconsistent;
                        }
                    }
                }
            }
            size_t offLattice = 0;
            for (const char flag : offLatticeVertex) {
                if (flag)
                    ++offLattice;
            }
            seamStats.offLatticeVertices = offLattice;
        }
        if (nullptr != getEnvironment("AR_TRACE_EXACT_TARGET")) {
            char trace[256];
            snprintf(trace, sizeof(trace), "[stiffen] initialNeg=%zu finalNeg=%zu\n",
                initialNegCount, finalNegCount);
            Log::write(Log::Normal, trace);
        }
    }
    std::vector<double>().swap(activeScalingU);
    std::vector<double>().swap(activeScalingV);

    report(0.99f, "Building cover uvs");
    cover_detail::buildResultUv(mesh, rotation, allValues, uvVariables, result);

    if (nullptr != getEnvironment("AR_TRACE_EXACT_TARGET")) {
        // The UV area is how many unit cells the parameterization covers, which
        // is the closest thing to a quad count that exists before extraction.
        double uvArea = 0.0;
        for (const auto& triangle : result->triangleUvs) {
            const Vector2& a = triangle[0];
            const Vector2& b = triangle[1];
            const Vector2& d = triangle[2];
            uvArea += 0.5 * std::fabs((b[0] - a[0]) * (d[1] - a[1]) - (b[1] - a[1]) * (d[0] - a[0]));
        }
        char trace[512];
        snprintf(trace, sizeof(trace),
            "[exact-target] final uvArea=%.1f target=%zu ratio=%.4f\n",
            uvArea, targetQuadCount, targetQuadCount > 0 ? uvArea / (double)targetQuadCount : 0.0);
        Log::write(Log::Normal, trace);
    }
    return true;
}

void QuadParameterizer::setExtractionEfficiency(double efficiency)
{
    m_extractionEfficiency = cover_detail::clampExtractionEfficiency(efficiency);
}

bool QuadParameterizer::parameterizeWithBudget(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles,
    const std::vector<Vector3>* guidance, double scaling,
    double hardEdgeDegrees, Result* result,
    const std::vector<double>* faceScaling,
    const std::vector<double>* faceScalingU,
    const std::vector<double>* faceScalingV,
    const ProgressHandler* progressHandler)
{
    return parameterize(ParameterizeRequest {
        .vertices = &vertices,
        .triangles = &triangles,
        .guidance = guidance,
        .scaling = scaling,
        .hardEdgeDegrees = hardEdgeDegrees,
        .result = result,
        .faceScaling = faceScaling,
        .faceScalingU = faceScalingU,
        .faceScalingV = faceScalingV,
        .targetQuadCount = m_targetQuadCount,
        .progressHandler = progressHandler,
        .budgetReport = &m_budgetReport,
        .calibration = m_extractionEfficiency,
    });
}

bool QuadParameterizer::parameterize(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles,
    const std::vector<Vector3>* guidance, double scaling,
    double hardEdgeDegrees, Result* result,
    const std::vector<double>* faceScaling,
    const std::vector<double>* faceScalingU,
    const std::vector<double>* faceScalingV,
    size_t targetQuadCount,
    const ProgressHandler* progressHandler,
    CoverBudgetReport* budgetReport,
    const BudgetCalibration& calibration,
    int maximumCoverAttempts,
    int curlMode,
    const std::vector<int>* faceMaterialIds,
    const FeatureGraph* featureGraph)
{
    return parameterize(ParameterizeRequest {
        .vertices = &vertices,
        .triangles = &triangles,
        .guidance = guidance,
        .scaling = scaling,
        .hardEdgeDegrees = hardEdgeDegrees,
        .result = result,
        .faceScaling = faceScaling,
        .faceScalingU = faceScalingU,
        .faceScalingV = faceScalingV,
        .targetQuadCount = targetQuadCount,
        .progressHandler = progressHandler,
        .budgetReport = budgetReport,
        .calibration = calibration,
        .maximumCoverAttempts = maximumCoverAttempts,
        .curlMode = curlMode,
        .faceMaterialIds = faceMaterialIds,
        .featureGraph = featureGraph,
    });
}
}
