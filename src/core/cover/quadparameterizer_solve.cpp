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
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <map>
#include <numbers>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <queue>

namespace AutoRemesher::cover_detail {
Vector3 unit(const Vector3& v, const Vector3& fallback)
{
    return v.length() < 1e-12 ? fallback.normalized() : v.normalized();
}

// The efficiency is a calibrated constant, so an out of range value is a
// caller mistake rather than a request to lean harder on the estimate; the
// band is wide enough for every model measured so far and narrow enough that
// a bad value cannot turn the budget into a runaway.
double clampExtractionEfficiency(double efficiency)
{
    // One definition lives with the contract type, so a caller can predict
    // the value the solve will really use.
    return clampBudgetEfficiency(efficiency);
}

int edgeQuarterTurn(const SurfaceMesh& mesh, size_t corner,
    std::span<const Vector3> field, std::span<const Vector3> normals)
{
    const size_t opposite = mesh.oppositeCorner(corner);
    if (opposite == SurfaceMesh::npos)
        return 0;
    const size_t f = mesh.cornerFace(corner), g = mesh.cornerFace(opposite);
    if (f > g) {
        const int r = edgeQuarterTurn(mesh, opposite, field, normals);
        return (4 - r) % 4;
    }
    size_t v0 = mesh.cornerVertex(corner), v1 = mesh.cornerVertex(mesh.nextCorner(corner));
    if (v1 < v0)
        std::swap(v0, v1);
    const Vector3 e = unit(mesh.position(v1) - mesh.position(v0), Vector3(1, 0, 0));
    const Vector3 y0 = unit(Vector3::crossProduct(normals[f], e), Vector3(0, 1, 0));
    const Vector3 yg = unit(Vector3::crossProduct(normals[g], e), Vector3(0, 1, 0));
    const double a0 = std::atan2(Vector3::dotProduct(field[f], y0), Vector3::dotProduct(field[f], e));
    int best = 0;
    double bestError = 1e100;
    Vector3 candidate = field[g];
    for (int r = 0; r < 4; ++r) {
        const double ag = std::atan2(Vector3::dotProduct(candidate, yg), Vector3::dotProduct(candidate, e));
        double d = std::fabs(a0 - ag);
        while (d > std::numbers::pi)
            d = std::fabs(d - 2.0 * std::numbers::pi);
        if (d < bestError) {
            bestError = d;
            best = r;
        }
        candidate = Vector3::crossProduct(normals[g], candidate);
    }
    return best;
}

enum EdgeConstraint { ConstraintNone = 0,
    ConstraintU = 1,
    ConstraintV = 2 };

// What a feature edge did to the corner constraint, plus why: the two counts are
// the diagnostics that used to be silence at the end of this function.
struct EdgeConstraintVote {
    int constraint = ConstraintNone;
    bool beyondBand = false;
    bool degenerate = false;
};

// A feature edge gets a constraint, always.  The cross field is 4-RoSy: it is only
// defined up to a quarter turn, so "the crease runs 24 deg off the nearest axis"
// is a reason to prefer one axis over the other, never a reason to constrain
// nothing at all.  Refusing those edges is what let the field drift freely across
// the crease, and that drift is the hard-edge staircasing this function used to
// hand downstream.
//
// Two numbers survive here, neither of them a gate:
//   - maxAlignRadians orders the two axes the way the previous code did, so every
//     edge that was constrained before keeps the same U/V; the change only adds
//     constraints.
//   - kMarginRadians marks the one case that still yields no constraint: at 45 deg
//     both axes are equally far from the edge, so pinning either one rotates the
//     field by ~45 deg instead of straightening it (and pinning both would
//     collapse the quad).  That case is counted, not dropped in silence.
EdgeConstraintVote edgeConstraintVote(const SurfaceMesh& mesh, size_t c,
    std::span<const Vector3> field, std::span<const Vector3> normals, double hardEdgeDegrees)
{
    EdgeConstraintVote vote;
    if (!mesh.isMaterialBoundary(c)
        && mesh.oppositeCorner(c) != SurfaceMesh::npos
        && std::fabs(mesh.normalAngle(c)) * 180.0 / std::numbers::pi < hardEdgeDegrees)
        return vote;
    const size_t f = mesh.cornerFace(c);
    const Vector3 edge = unit(mesh.edgeVector(c), Vector3(1, 0, 0));
    const Vector3 b = unit(field[f], edge);
    const Vector3 br = unit(Vector3::crossProduct(normals[f], b), Vector3(0, 1, 0));
    const double angleB = std::acos(std::clamp(std::fabs(Vector3::dotProduct(edge, b)), 0.0, 1.0));
    const double angleBr = std::acos(std::clamp(std::fabs(Vector3::dotProduct(edge, br)), 0.0, 1.0));
    const bool relaxHardSurfaceInterior = hardEdgeDegrees > 0.0
        && hardEdgeDegrees <= 48.0
        && mesh.oppositeCorner(c) != SurfaceMesh::npos;
    const double maxAlignRadians = (relaxHardSurfaceInterior ? 30.0 : 20.0) * std::numbers::pi / 180.0;
    constexpr double kMarginRadians = 5.0 * std::numbers::pi / 180.0;
    if (std::fabs(angleB - angleBr) <= kMarginRadians) {
        vote.degenerate = true;
        return vote;
    }
    // Preference order, not a gate: the axis inside the band wins over the one
    // that missed it, and inside the same band the closer axis wins.  The margin
    // above is narrower than either band, so this agrees with the old U/V choice
    // everywhere the old code constrained the edge.
    const bool bInBand = angleB < maxAlignRadians;
    const bool brInBand = angleBr < maxAlignRadians;
    const bool preferB = bInBand != brInBand ? bInBand : angleB <= angleBr;
    vote.constraint = preferB ? ConstraintV : ConstraintU;
    vote.beyondBand = std::min(angleB, angleBr) >= maxAlignRadians;
    return vote;
}

void initializeFieldAndNormals(const SurfaceMesh& mesh, std::span<const Vector3> guidance,
    std::vector<Vector3>* normals, std::vector<Vector3>* field)
{
    const bool hasGuidance = guidance.size() == mesh.faceCount();
    normals->assign(mesh.faceCount(), Vector3());
    field->resize(mesh.faceCount());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, mesh.faceCount()), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t faceIndex = range.begin(); faceIndex != range.end(); ++faceIndex) {
            (*normals)[faceIndex] = unit(mesh.faceNormal(faceIndex), Vector3(0, 0, 1));
            Vector3 tangentAxis(1, 0, 0);
            if (std::fabs(Vector3::dotProduct(tangentAxis, (*normals)[faceIndex])) > .8)
                tangentAxis = Vector3(0, 1, 0);
            Vector3 fieldDirection = hasGuidance ? guidance[faceIndex] : tangentAxis;
            if (!hasGuidance)
                fieldDirection = fieldDirection - (*normals)[faceIndex] * Vector3::dotProduct(fieldDirection, (*normals)[faceIndex]);
            (*field)[faceIndex] = unit(fieldDirection, mesh.edgeVector(3 * faceIndex));
        }
    });
}

void smoothCrossField(const SurfaceMesh& mesh, std::span<const Vector3> normals,
    double hardEdgeDegrees, std::vector<Vector3>* field)
{
    std::vector<double> alpha(2 * mesh.faceCount(), 0.0);
    std::vector<char> locked(mesh.faceCount(), 0);
    std::vector<double> softAlpha(2 * mesh.faceCount(), 0.0);
    std::vector<double> softWeight(mesh.faceCount(), 0.0);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, mesh.faceCount()), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t faceIndex = range.begin(); faceIndex != range.end(); ++faceIndex) {
            alpha[2 * faceIndex] = 1.0;
            double sumC = 0.0, sumS = 0.0, sumW = 0.0;
            size_t sharpCount = 0;
            const Vector3 fieldDirection = (*field)[faceIndex];
            const Vector3 perpendicular = unit(Vector3::crossProduct(normals[faceIndex], fieldDirection), Vector3(0, 1, 0));
            for (size_t localCorner = 0; localCorner < 3; ++localCorner) {
                const size_t cornerIndex = 3 * faceIndex + localCorner, oppositeCornerIndex = mesh.oppositeCorner(cornerIndex);
                if (!mesh.isMaterialBoundary(cornerIndex)
                    && oppositeCornerIndex != SurfaceMesh::npos
                    && std::fabs(mesh.normalAngle(cornerIndex)) * 180.0 / std::numbers::pi < hardEdgeDegrees)
                    continue;
                const Vector3 rawEdge = mesh.edgeVector(cornerIndex);
                const double edgeLen = rawEdge.length();
                if (edgeLen <= 1e-12)
                    continue;
                const Vector3 edge = rawEdge / edgeLen;
                const double fieldAngle = std::atan2(Vector3::dotProduct(edge, perpendicular), Vector3::dotProduct(edge, fieldDirection));
                sumC += edgeLen * std::cos(4.0 * fieldAngle);
                sumS += edgeLen * std::sin(4.0 * fieldAngle);
                sumW += edgeLen;
                ++sharpCount;
            }
            if (sharpCount > 0 && sumW > 0.0) {
                const double resLen = std::hypot(sumC, sumS);
                if (resLen > 1e-12) {
                    const double cu = sumC / resLen, cv = sumS / resLen;
                    alpha[2 * faceIndex] = cu;
                    alpha[2 * faceIndex + 1] = cv;
                    if (1 == sharpCount || (resLen / sumW) >= 0.85) {
                        locked[faceIndex] = 1;
                    } else {
                        softAlpha[2 * faceIndex] = cu;
                        softAlpha[2 * faceIndex + 1] = cv;
                        softWeight[faceIndex] = 8.0 * (resLen / sumW);
                    }
                }
            }
        }
    });
    for (int iteration = 0; iteration < 40; ++iteration) {
        std::vector<double> next = alpha;
        tbb::parallel_for(tbb::blocked_range<size_t>(0, mesh.faceCount()), [&](const tbb::blocked_range<size_t>& range) {
            for (size_t f = range.begin(); f != range.end(); ++f)
                if (!locked[f]) {
                    double x = alpha[2 * f] + softWeight[f] * softAlpha[2 * f];
                    double y = alpha[2 * f + 1] + softWeight[f] * softAlpha[2 * f + 1];
                    const Vector3 bf = (*field)[f];
                    const Vector3 btf = unit(Vector3::crossProduct(normals[f], bf), Vector3(0, 1, 0));
                    for (size_t l = 0; l < 3; ++l) {
                        const size_t oc = mesh.oppositeCorner(3 * f + l);
                        if (oc == SurfaceMesh::npos)
                            continue;
                        const size_t g = mesh.cornerFace(oc);
                        Vector3 bg = (*field)[g];
                        bg = unit(bg - normals[f] * Vector3::dotProduct(bg, normals[f]), bf);
                        const double d = std::atan2(Vector3::dotProduct(bg, btf), Vector3::dotProduct(bg, bf));
                        const double cs = std::cos(4.0 * d), sn = std::sin(4.0 * d);
                        const double edgeWeight = std::max(1e-6, mesh.edgeVector(3 * f + l).length());
                        x += edgeWeight * (cs * alpha[2 * g] - sn * alpha[2 * g + 1]);
                        y += edgeWeight * (sn * alpha[2 * g] + cs * alpha[2 * g + 1]);
                    }
                    const double length = std::hypot(x, y);
                    if (length > 1e-12) {
                        next[2 * f] = x / length;
                        next[2 * f + 1] = y / length;
                    }
                }
        });
        alpha.swap(next);
    }
    tbb::parallel_for(tbb::blocked_range<size_t>(0, mesh.faceCount()), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t faceIndex = range.begin(); faceIndex != range.end(); ++faceIndex) {
            const double fieldAngle = .25 * std::atan2(alpha[2 * faceIndex + 1], alpha[2 * faceIndex]);
            const Vector3 fieldDirection = (*field)[faceIndex];
            const Vector3 perpendicular = unit(Vector3::crossProduct(normals[faceIndex], fieldDirection), Vector3(0, 1, 0));
            (*field)[faceIndex] = unit(fieldDirection * std::cos(fieldAngle) + perpendicular * std::sin(fieldAngle), fieldDirection);
        }
    });
}

void brushFieldAlongSpanningTree(const SurfaceMesh& mesh, std::span<const Vector3> normals,
    std::vector<Vector3>* field)
{
    std::vector<char> seen(mesh.faceCount(), 0);
    if (mesh.faceCount() != 0) {
        std::queue<size_t> q;
        q.push(0);
        seen[0] = 1;
        while (!q.empty()) {
            size_t f = q.front();
            q.pop();
            for (size_t l = 0; l < 3; ++l) {
                size_t c = 3 * f + l, oc = mesh.oppositeCorner(c);
                if (oc == SurfaceMesh::npos)
                    continue;
                size_t g = mesh.cornerFace(oc);
                if (!seen[g]) {
                    int turns = edgeQuarterTurn(mesh, c, *field, normals);
                    Vector3 brushed = (*field)[g];
                    for (int k = 0; k < turns; ++k)
                        brushed = Vector3::crossProduct(normals[g], brushed);
                    (*field)[g] = unit(brushed, mesh.edgeVector(3 * g));
                    seen[g] = 1;
                    q.push(g);
                }
            }
        }
    }
}

std::vector<int> computeCornerRotations(const SurfaceMesh& mesh,
    std::span<const Vector3> field, std::span<const Vector3> normals)
{
    const size_t corners = mesh.cornerCount();
    std::vector<int> rotation(corners, 0);
    for (size_t c = 0; c < corners; ++c) {
        const size_t oc = mesh.oppositeCorner(c);
        if (oc == SurfaceMesh::npos)
            continue;
        rotation[c] = edgeQuarterTurn(mesh, c, field, normals);
    }
    return rotation;
}

std::vector<signed char> computeCornerConstraints(const SurfaceMesh& mesh,
    std::span<const Vector3> field, std::span<const Vector3> normals, double hardEdgeDegrees)
{
    const size_t corners = mesh.cornerCount();
    std::vector<signed char> cornerConstraints(corners, ConstraintNone);
    std::atomic<size_t> beyondBand { 0 }, degenerate { 0 };
    tbb::parallel_for(tbb::blocked_range<size_t>(0, corners), [&](const tbb::blocked_range<size_t>& range) {
        size_t beyondBandHere = 0, degenerateHere = 0;
        for (size_t c = range.begin(); c != range.end(); ++c) {
            const EdgeConstraintVote vote = edgeConstraintVote(mesh, c, field, normals, hardEdgeDegrees);
            cornerConstraints[c] = static_cast<signed char>(vote.constraint);
            beyondBandHere += vote.beyondBand ? 1 : 0;
            degenerateHere += vote.degenerate ? 1 : 0;
        }
        beyondBand.fetch_add(beyondBandHere, std::memory_order_relaxed);
        degenerate.fetch_add(degenerateHere, std::memory_order_relaxed);
    });
    // The two edge cases the vote can produce are reported instead of being
    // invisible: how many feature edges used to be dropped by the alignment gate
    // and are now constrained (beyond-band), and how many sit too close to 45 deg
    // to pin without rotating the field.
    const size_t beyondBandCount = beyondBand.load(std::memory_order_relaxed);
    const size_t degenerateCount = degenerate.load(std::memory_order_relaxed);
    if (beyondBandCount > 0 || degenerateCount > 0) {
        char trace[256];
        snprintf(trace, sizeof(trace),
            "[feature-constraints] corners=%zu beyond-band=%zu degenerate=%zu\n",
            corners, beyondBandCount, degenerateCount);
        Log::write(Log::Debug, trace);
    }
    return cornerConstraints;
}

void applyDirectionalSwaps(const SurfaceMesh& mesh, std::span<const Vector3> fieldBeforeBrush,
    std::span<const Vector3> field, std::span<const Vector3> normals,
    std::vector<double>* scalingU, std::vector<double>* scalingV)
{
    size_t directionalSwaps = 0;
    for (size_t f = 0; f < mesh.faceCount(); ++f) {
        const Vector3 before = unit(fieldBeforeBrush[f], field[f]);
        const Vector3 after = unit(field[f], before);
        const Vector3 perpendicular = unit(Vector3::crossProduct(normals[f], after), before);
        if (std::fabs(Vector3::dotProduct(before, after)) < std::fabs(Vector3::dotProduct(before, perpendicular)))
            std::swap((*scalingU)[f], (*scalingV)[f]), ++directionalSwaps;
    }
}

const double quarterTurn[4][2][2] = {
    { { 1, 0 }, { 0, 1 } },
    { { 0, 1 }, { -1, 0 } },
    { { -1, 0 }, { 0, -1 } },
    { { 0, -1 }, { 1, 0 } }
};

void applyCurlCorrection(const SurfaceMesh& mesh, std::span<const Vector3> normals,
    std::span<const int> rotation, std::span<const signed char> cornerConstraints,
    std::span<const double> faceScaling, double scale, double regularization,
    std::vector<double>* scalingU, std::vector<double>* scalingV,
    std::vector<Vector3>* field, bool pinAcrossScale)
{
    const size_t faceCount = mesh.faceCount();
    const bool hasFaceScaling = faceScaling.size() == faceCount;
    std::vector<double> su(faceCount), sv(faceCount);
    std::vector<Vector3> perpendicular(faceCount);
    std::vector<double> initialSu(faceCount), initialSv(faceCount);
    for (size_t f = 0; f < faceCount; ++f) {
        const double faceScale = hasFaceScaling ? std::max(1e-12, faceScaling[f]) : 1.0;
        initialSu[f] = scale * faceScale * std::max(1e-12, (*scalingU)[f]);
        initialSv[f] = scale * faceScale * std::max(1e-12, (*scalingV)[f]);
    }

    std::vector<char> anchored(faceCount, 0);
    for (size_t c = 0; c < mesh.cornerCount(); ++c)
        if (cornerConstraints[c] != ConstraintNone)
            anchored[mesh.cornerFace(c)] = 1;

    const auto request = [&](size_t corner, size_t face, double* constant,
                             double* turnGradient, double* alongGradient, double* acrossGradient) {
        const Vector3 e = mesh.edgeVector(corner);
        const double along = Vector3::dotProduct((*field)[face], e);
        const double across = Vector3::dotProduct(perpendicular[face], e);
        constant[0] = along / su[face];
        constant[1] = across / sv[face];
        turnGradient[0] = across / su[face];
        turnGradient[1] = -along / sv[face];
        alongGradient[0] = -along / su[face];
        alongGradient[1] = 0.0;
        acrossGradient[0] = 0.0;
        acrossGradient[1] = -across / sv[face];
    };

    double prevRmsResidual = std::numeric_limits<double>::max();
    constexpr size_t kMaxCurlRounds = 4;
    for (size_t curlRound = 0; curlRound < kMaxCurlRounds; ++curlRound) {
        for (size_t f = 0; f < faceCount; ++f) {
            const double faceScale = hasFaceScaling ? std::max(1e-12, faceScaling[f]) : 1.0;
            su[f] = scale * faceScale * std::max(1e-12, (*scalingU)[f]);
            sv[f] = scale * faceScale * std::max(1e-12, (*scalingV)[f]);
            perpendicular[f] = unit(Vector3::crossProduct(normals[f], (*field)[f]),
                mesh.edgeVector(3 * f));
        }

        ConstrainedLeastSquares system(3 * faceCount);
        size_t edgeCount = 0;
        double residualSqSum = 0.0;
        for (size_t c = 0; c < mesh.cornerCount(); ++c) {
            const size_t oc = mesh.oppositeCorner(c);
            if (oc == SurfaceMesh::npos || oc < c)
                continue;
            const size_t f = mesh.cornerFace(c), g = mesh.cornerFace(oc);
            const int r = (rotation[c] % 4 + 4) % 4;
            double here[2], hereTurn[2], hereAlong[2], hereAcross[2];
            double across[2], acrossTurn[2], acrossAlong[2], acrossAcross[2];
            request(c, f, here, hereTurn, hereAlong, hereAcross);
            request(oc, g, across, acrossTurn, acrossAlong, acrossAcross);
            const auto turned = [&](const double* value, size_t k) {
                return quarterTurn[r][k][0] * value[0] + quarterTurn[r][k][1] * value[1];
            };
            for (size_t k = 0; k < 2; ++k) {
                const double residual = here[k] + turned(across, k);
                residualSqSum += residual * residual;
                system.addEnergy({ { 3 * f, hereTurn[k] },
                                     { 3 * f + 1, hereAlong[k] },
                                     { 3 * f + 2, hereAcross[k] },
                                     { 3 * g, turned(acrossTurn, k) },
                                     { 3 * g + 1, turned(acrossAlong, k) },
                                     { 3 * g + 2, turned(acrossAcross, k) } },
                    -residual, 1.0);
            }
            ++edgeCount;
        }
        if (0 == edgeCount)
            return;
        const double rmsResidual = std::sqrt(residualSqSum / (2.0 * (double)edgeCount));
        if (curlRound > 0 && rmsResidual >= prevRmsResidual * 0.995)
            break;
        prevRmsResidual = rmsResidual;

        for (size_t f = 0; f < faceCount; ++f) {
            if (anchored[f])
                system.addConstraint({ { 3 * f, 1.0 } }, 0.0);
            else
                system.addEnergy({ { 3 * f, 1.0 } }, 0.0, regularization);
            system.addEnergy({ { 3 * f + 1, 1.0 } }, 0.0, regularization);
            if (pinAcrossScale)
                system.addConstraint({ { 3 * f + 2, 1.0 } }, 0.0);
            else
                system.addEnergy({ { 3 * f + 2, 1.0 } }, 0.0, regularization);
        }

        std::vector<double> correction;
        if (!system.solve(&correction) || correction.size() != 3 * faceCount)
            return;

        const double limit = 0.25, scaleLimit = std::log(1.35);
        double maxStep = 0.0;
        for (size_t f = 0; f < faceCount; ++f) {
            const double angle = std::clamp(correction[3 * f], -limit, limit);
            const double dlogU = std::clamp(correction[3 * f + 1], -scaleLimit, scaleLimit);
            const double dlogV = std::clamp(correction[3 * f + 2], -scaleLimit, scaleLimit);
            maxStep = std::max(maxStep, std::max(std::fabs(angle), std::max(std::fabs(dlogU), std::fabs(dlogV))));
            (*field)[f] = unit(std::cos(angle) * (*field)[f] + std::sin(angle) * perpendicular[f],
                (*field)[f]);
            const double faceScale = hasFaceScaling ? std::max(1e-12, faceScaling[f]) : 1.0;
            const double minSu = 0.5 * initialSu[f];
            const double maxSu = 2.0 * initialSu[f];
            const double minSv = 0.5 * initialSv[f];
            const double maxSv = 2.0 * initialSv[f];
            const double nextSu = std::clamp(su[f] * std::exp(dlogU), minSu, maxSu);
            const double nextSv = std::clamp(sv[f] * std::exp(dlogV), minSv, maxSv);
            (*scalingU)[f] = nextSu / (scale * faceScale);
            (*scalingV)[f] = nextSv / (scale * faceScale);
        }
        double areaBefore = 0.0, areaAfter = 0.0;
        for (size_t f = 0; f < faceCount; ++f) {
            const double faceScale = hasFaceScaling ? std::max(1e-12, faceScaling[f]) : 1.0;
            const double area = Vector3::crossProduct(mesh.edgeVector(3 * f),
                -mesh.edgeVector(3 * f + 2))
                                    .length();
            areaBefore += area / (su[f] * sv[f]);
            const double curSu = scale * faceScale * std::max(1e-12, (*scalingU)[f]);
            const double curSv = scale * faceScale * std::max(1e-12, (*scalingV)[f]);
            areaAfter += area / (curSu * curSv);
        }
        if (areaBefore > 0.0 && areaAfter > 0.0) {
            const double factor = std::sqrt(areaAfter / areaBefore);
            for (size_t f = 0; f < faceCount; ++f) {
                (*scalingU)[f] *= factor;
                (*scalingV)[f] *= factor;
            }
        }
        if (maxStep < 1e-3)
            break;
    }
}

std::vector<char> computeSeam(const SurfaceMesh& mesh, std::span<const int> rotation)
{
    const size_t corners = mesh.cornerCount();
    std::vector<char> insideBall(corners, 0), ballSeen(mesh.faceCount(), 0);
    if (mesh.faceCount() != 0) {
        std::queue<size_t> q;
        q.push(0);
        ballSeen[0] = 1;
        while (!q.empty()) {
            const size_t f = q.front();
            q.pop();
            for (size_t l = 0; l < 3; ++l) {
                const size_t c = 3 * f + l, oc = mesh.oppositeCorner(c);
                if (oc == SurfaceMesh::npos || rotation[c] != 0)
                    continue;
                const size_t g = mesh.cornerFace(oc);
                if (!ballSeen[g]) {
                    ballSeen[g] = 1;
                    q.push(g);
                    insideBall[c] = insideBall[oc] = 1;
                }
            }
        }
    }
    std::vector<char> seam(corners, 0);
    for (size_t c = 0; c < corners; ++c)
        seam[c] = (mesh.oppositeCorner(c) == SurfaceMesh::npos || !insideBall[c]);
    std::vector<size_t> borderDegree(mesh.vertexCount(), 0);
    for (size_t c = 0; c < corners; ++c)
        if (seam[c])
            ++borderDegree[mesh.cornerVertex(c)];
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t c = 0; c < corners; ++c) {
            const size_t oc = mesh.oppositeCorner(c);
            if (oc == SurfaceMesh::npos || !seam[c] || rotation[c] != 0)
                continue;
            const size_t v0 = mesh.cornerVertex(c);
            if (borderDegree[v0] != 1)
                continue;
            const size_t v1 = mesh.cornerVertex(mesh.nextCorner(c));
            seam[c] = seam[oc] = 0;
            insideBall[c] = insideBall[oc] = 1;
            if (borderDegree[v0] > 0)
                --borderDegree[v0];
            if (borderDegree[v1] > 0)
                --borderDegree[v1];
            changed = true;
        }
    }
    return seam;
}

void addRotationConstraints(MixedIntegerLeastSquares& s, size_t ax, size_t bx, int r, double sign)
{
    r = (r % 4 + 4) % 4;
    if (r == 0) {
        s.addConstraint(ax, 1, bx, sign);
        s.addConstraint(ax + 1, 1, bx + 1, sign);
    } else if (r == 1) {
        s.addConstraint(ax, 1, bx + 1, sign);
        s.addConstraint(ax + 1, 1, bx, -sign);
    } else if (r == 2) {
        s.addConstraint(ax, 1, bx, -sign);
        s.addConstraint(ax + 1, 1, bx + 1, -sign);
    } else {
        s.addConstraint(ax, 1, bx + 1, -sign);
        s.addConstraint(ax + 1, 1, bx, sign);
    }
}

CutGraph buildCutGraph(const SurfaceMesh& mesh, std::span<const int> rotation,
    std::span<const char> seam)
{
    CutGraph graph;
    const size_t corners = mesh.cornerCount();
    constexpr uint32_t kNoId32 = std::numeric_limits<uint32_t>::max();
    std::vector<uint32_t> parent(corners);
    for (size_t c = 0; c < corners; ++c)
        parent[c] = static_cast<uint32_t>(c);
    auto findRoot = [&parent](uint32_t x) {
        while (parent[x] != x) {
            parent[x] = parent[parent[x]];
            x = parent[x];
        }
        return x;
    };
    auto unite = [&parent, &findRoot](size_t a, size_t b) {
        const uint32_t ra = findRoot(static_cast<uint32_t>(a));
        const uint32_t rb = findRoot(static_cast<uint32_t>(b));
        if (ra != rb)
            parent[rb] = ra;
    };
    for (size_t c = 0; c < corners; ++c) {
        const size_t oc = mesh.oppositeCorner(c);
        if (oc != SurfaceMesh::npos && !seam[c] && 0 == rotation[c]) {
            unite(c, mesh.nextCorner(oc));
            unite(mesh.nextCorner(c), oc);
        }
    }
    std::vector<uint32_t> cutIdOfRoot(corners, kNoId32);
    graph.cutVertexOfCorner.resize(corners, 0);
    for (size_t c = 0; c < corners; ++c) {
        const uint32_t root = findRoot(static_cast<uint32_t>(c));
        if (kNoId32 == cutIdOfRoot[root])
            cutIdOfRoot[root] = static_cast<uint32_t>(graph.cutVertexCount++);
        graph.cutVertexOfCorner[c] = cutIdOfRoot[root];
    }

    graph.seamEdgeOfCorner.assign(corners, SurfaceMesh::npos);
    graph.seamEdgesAtVertex.resize(mesh.vertexCount());
    for (size_t c = 0; c < corners; ++c) {
        const size_t oc = mesh.oppositeCorner(c);
        if (oc == SurfaceMesh::npos || oc < c || !seam[c])
            continue;
        const size_t edgeIdx = graph.seamEdges.size();
        graph.seamEdges.push_back(c);
        graph.seamEdgeOfCorner[c] = edgeIdx;
        graph.seamEdgeOfCorner[oc] = edgeIdx;
        const size_t v0 = mesh.cornerVertex(c);
        const size_t v1 = mesh.cornerVertex(mesh.nextCorner(c));
        if (v0 < graph.seamEdgesAtVertex.size())
            graph.seamEdgesAtVertex[v0].push_back(edgeIdx);
        if (v1 < graph.seamEdgesAtVertex.size() && v1 != v0)
            graph.seamEdgesAtVertex[v1].push_back(edgeIdx);
    }

    graph.isRegularInterior.assign(mesh.vertexCount(), 0);
    for (size_t vertex = 0; vertex < mesh.vertexCount(); ++vertex) {
        const auto& incident = mesh.cornersAroundVertex(vertex);
        if (incident.empty())
            continue;
        size_t start = incident.front(), c = start;
        int accumulated = 0;
        bool closed = true;
        size_t steps = 0;
        do {
            const size_t oc = mesh.oppositeCorner(c);
            if (oc == SurfaceMesh::npos) {
                closed = false;
                break;
            }
            accumulated = (accumulated + rotation[c]) % 4;
            c = mesh.nextCorner(oc);
            ++steps;
        } while (c != start && steps <= incident.size() + 1);
        graph.isRegularInterior[vertex] = (closed && c == start && 0 == accumulated) ? 1 : 0;
    }

    auto edgeCutPairAtVertex = [&mesh, &rotation, &graph](size_t halfCorner, size_t vertex,
                                   size_t* side0, size_t* side1, int* rot) {
        const size_t oc = mesh.oppositeCorner(halfCorner);
        if (oc == SurfaceMesh::npos)
            return false;
        *rot = (rotation[halfCorner] % 4 + 4) % 4;
        if (mesh.cornerVertex(halfCorner) == vertex) {
            *side0 = graph.cutVertexOfCorner[halfCorner];
            *side1 = graph.cutVertexOfCorner[mesh.nextCorner(oc)];
            return true;
        }
        if (mesh.cornerVertex(mesh.nextCorner(halfCorner)) == vertex) {
            *side0 = graph.cutVertexOfCorner[mesh.nextCorner(halfCorner)];
            *side1 = graph.cutVertexOfCorner[oc];
            return true;
        }
        return false;
    };

    graph.seamArcOfEdge.assign(graph.seamEdges.size(), SurfaceMesh::npos);
    graph.orientedSeamCorner.assign(graph.seamEdges.size(), 0);
    for (size_t startEdge = 0; startEdge < graph.seamEdges.size(); ++startEdge) {
        if (graph.seamArcOfEdge[startEdge] != SurfaceMesh::npos)
            continue;
        const size_t arcId = graph.seamArcCount++;
        graph.seamArcOfEdge[startEdge] = arcId;
        graph.orientedSeamCorner[startEdge] = graph.seamEdges[startEdge];
        std::queue<size_t> q;
        q.push(startEdge);
        while (!q.empty()) {
            const size_t curEdge = q.front();
            q.pop();
            const size_t curCorner = graph.orientedSeamCorner[curEdge];
            const size_t vEnds[2] = {
                mesh.cornerVertex(curCorner),
                mesh.cornerVertex(mesh.nextCorner(curCorner))
            };
            for (size_t v : vEnds) {
                if (v >= graph.isRegularInterior.size() || !graph.isRegularInterior[v]
                    || 2 != graph.seamEdgesAtVertex[v].size())
                    continue;
                size_t curS0 = 0, curS1 = 0;
                int curR = 0;
                if (!edgeCutPairAtVertex(curCorner, v, &curS0, &curS1, &curR))
                    continue;
                const size_t nextEdge = graph.seamEdgesAtVertex[v][0] == curEdge
                    ? graph.seamEdgesAtVertex[v][1]
                    : graph.seamEdgesAtVertex[v][0];
                if (nextEdge == curEdge || graph.seamArcOfEdge[nextEdge] != SurfaceMesh::npos)
                    continue;
                const size_t c0 = graph.seamEdges[nextEdge];
                const size_t c1 = mesh.oppositeCorner(c0);
                for (size_t candCorner : { c0, c1 }) {
                    if (SurfaceMesh::npos == candCorner)
                        continue;
                    size_t candS0 = 0, candS1 = 0;
                    int candR = 0;
                    if (edgeCutPairAtVertex(candCorner, v, &candS0, &candS1, &candR)
                        && candS0 == curS0 && candS1 == curS1 && candR == curR) {
                        graph.seamArcOfEdge[nextEdge] = arcId;
                        graph.orientedSeamCorner[nextEdge] = candCorner;
                        q.push(nextEdge);
                        break;
                    }
                }
            }
        }
    }
    return graph;
}

struct SeamTransitionKey {
    size_t a;
    size_t b;
    size_t t;
    int r;
    bool operator<(const SeamTransitionKey& other) const
    {
        if (a != other.a)
            return a < other.a;
        if (b != other.b)
            return b < other.b;
        if (t != other.t)
            return t < other.t;
        return r < other.r;
    }
    bool operator==(const SeamTransitionKey& other) const
    {
        return a == other.a && b == other.b && t == other.t && r == other.r;
    }
};

void prepareQuadCover(const CoverContext& ctx, const CutGraph& graph,
    MixedIntegerLeastSquares* solver, const ProgressHandler* progressHandler)
{
    const SurfaceMesh& mesh = ctx.mesh;
    const std::span<const Vector3> field = ctx.field;
    const std::span<const Vector3> normals = ctx.normals;
    const std::span<const int> rotation = ctx.rotation;
    const std::span<const char> seam = ctx.seam;
    const std::span<const signed char> cornerConstraints = ctx.cornerConstraints;
    const std::span<const double> activeScalingU = ctx.scalingU;
    const std::span<const double> activeScalingV = ctx.scalingV;
    const std::span<const double> faceScaling = ctx.faceScaling;
    const double scale = ctx.scale;
    const size_t corners = mesh.cornerCount();
    const size_t cutUvVars = 2 * graph.cutVertexCount;
    const auto report = [progressHandler](float fraction, const char* name) {
        if (nullptr != progressHandler && *progressHandler)
            (*progressHandler)(fraction, name);
    };
    report(0.0f, "Building cover system");
    MixedIntegerLeastSquares& s = *solver;
    for (size_t t = 0; t < 2 * graph.seamArcCount; ++t)
        s.setVariablePeriod(cutUvVars + t, 2);
    for (size_t f = 0; f < mesh.faceCount(); ++f) {
        const Vector3 u = field[f], v = unit(Vector3::crossProduct(normals[f], u), mesh.edgeVector(3 * f));
        const double faceScale = faceScaling.size() == mesh.faceCount()
            ? std::max(1e-12, faceScaling[f])
            : 1.0;
        const double directionalU = std::max(1e-12, activeScalingU[f]);
        const double directionalV = std::max(1e-12, activeScalingV[f]);
        const double su = scale * faceScale * directionalU;
        const double sv = scale * faceScale * directionalV;
        for (size_t l = 0; l < 3; ++l) {
            const size_t c = 3 * f + l, n = mesh.nextCorner(c);
            const size_t cutC = graph.cutVertexOfCorner[c], cutN = graph.cutVertexOfCorner[n];
            const Vector3 e = mesh.edgeVector(c);
            const double weight = su * sv;
            s.addEnergy(2 * cutN, 1, 2 * cutC, -1, Vector3::dotProduct(u, e) / su, weight, f);
            s.addEnergy(2 * cutN + 1, 1, 2 * cutC + 1, -1, Vector3::dotProduct(v, e) / sv, weight, f);
        }
    }
    const size_t anchorCut = corners > 0 ? graph.cutVertexOfCorner[0] : 0;
    s.addConstraint(2 * anchorCut, 1);
    s.addConstraint(2 * anchorCut + 1, 1);

    std::vector<SeamTransitionKey> transitions;
    transitions.reserve(2 * graph.seamEdges.size());
    for (size_t e = 0; e < graph.seamEdges.size(); ++e) {
        const size_t c = graph.orientedSeamCorner[e];
        const size_t oc = mesh.oppositeCorner(c);
        const size_t t = cutUvVars + 2 * graph.seamArcOfEdge[e];
        const int r = (rotation[c] % 4 + 4) % 4;
        transitions.push_back({ graph.cutVertexOfCorner[c], graph.cutVertexOfCorner[mesh.nextCorner(oc)], t, r });
        transitions.push_back({ graph.cutVertexOfCorner[mesh.nextCorner(c)], graph.cutVertexOfCorner[oc], t, r });
    }
    std::sort(transitions.begin(), transitions.end());
    transitions.erase(std::unique(transitions.begin(), transitions.end()), transitions.end());
    for (const auto& tr : transitions) {
        if (tr.r == 0) {
            if (tr.a != tr.b) {
                s.addConstraint(2 * tr.a, 1, 2 * tr.b, -1, tr.t, -1);
                s.addConstraint(2 * tr.a + 1, 1, 2 * tr.b + 1, -1, tr.t + 1, -1);
            } else {
                s.addConstraint(tr.t, 1);
                s.addConstraint(tr.t + 1, 1);
            }
        } else if (tr.r == 1) {
            s.addConstraint(2 * tr.a, 1, 2 * tr.b + 1, -1, tr.t, -1);
            s.addConstraint(2 * tr.a + 1, 1, 2 * tr.b, 1, tr.t + 1, -1);
        } else if (tr.r == 2) {
            s.addConstraint(2 * tr.a, 1, 2 * tr.b, 1, tr.t, -1);
            s.addConstraint(2 * tr.a + 1, 1, 2 * tr.b + 1, 1, tr.t + 1, -1);
        } else {
            s.addConstraint(2 * tr.a, 1, 2 * tr.b + 1, 1, tr.t, -1);
            s.addConstraint(2 * tr.a + 1, 1, 2 * tr.b, -1, tr.t + 1, -1);
        }
    }

    for (size_t vertex = 0; vertex < mesh.vertexCount(); ++vertex) {
        if (!graph.isRegularInterior[vertex] || graph.seamEdgesAtVertex[vertex].size() < 3)
            continue;
        const auto& incident = mesh.cornersAroundVertex(vertex);
        size_t start = incident.front(), c = start;
        int accumulated = 0;
        std::vector<std::pair<size_t, double>> rowX, rowY;
        do {
            const size_t oc = mesh.oppositeCorner(c);
            const int stepR = (rotation[c] % 4 + 4) % 4;
            const int nextAcc = (accumulated + stepR) % 4;
            if (seam[c] && graph.seamEdgeOfCorner[c] != SurfaceMesh::npos) {
                const size_t e = graph.seamEdgeOfCorner[c];
                const size_t t = cutUvVars + 2 * graph.seamArcOfEdge[e];
                const bool forward = (c == graph.orientedSeamCorner[e]);
                const int rot = forward ? accumulated : nextAcc;
                const double sgn = forward ? 1.0 : -1.0;
                if (rot == 0) {
                    rowX.push_back({ t, sgn });
                    rowY.push_back({ t + 1, sgn });
                } else if (rot == 1) {
                    rowX.push_back({ t + 1, sgn });
                    rowY.push_back({ t, -sgn });
                } else if (rot == 2) {
                    rowX.push_back({ t, -sgn });
                    rowY.push_back({ t + 1, -sgn });
                } else {
                    rowX.push_back({ t + 1, -sgn });
                    rowY.push_back({ t, sgn });
                }
            }
            accumulated = nextAcc;
            c = mesh.nextCorner(oc);
        } while (c != start);
        s.addConstraint(rowX);
        s.addConstraint(rowY);
    }

    for (size_t c = 0; c < corners; ++c) {
        const size_t n = mesh.nextCorner(c);
        const size_t cutC = graph.cutVertexOfCorner[c], cutN = graph.cutVertexOfCorner[n];
        const int constraint = cornerConstraints[c];
        if (constraint == ConstraintV) {
            s.setVariablePeriod(2 * cutC + 1, 1);
            s.setVariablePeriod(2 * cutN + 1, 1);
            if (cutC != cutN)
                s.addConstraint(2 * cutC + 1, 1, 2 * cutN + 1, -1);
        } else if (constraint == ConstraintU) {
            s.setVariablePeriod(2 * cutC, 1);
            s.setVariablePeriod(2 * cutN, 1);
            if (cutC != cutN)
                s.addConstraint(2 * cutC, 1, 2 * cutN, -1);
        }
    }
    report(0.2f, "Eliminating cover constraints");
    s.finalizeConstraints();
}

bool solvePreparedQuadCover(MixedIntegerLeastSquares* solver, const CutGraph& graph,
    double referenceScale, double scale, size_t corners, bool reusePrepared,
    const std::vector<double>* groupWeights, std::vector<double>* cornerUvValues,
    const ProgressHandler* progressHandler)
{
    const auto report = [progressHandler](float fraction, const char* name) {
        if (nullptr != progressHandler && *progressHandler)
            (*progressHandler)(fraction, name);
    };
    MixedIntegerLeastSquares& s = *solver;
    if (reusePrepared || nullptr != groupWeights)
        s.resetWithGroupWeightsAndScale(groupWeights, scale > 0.0 ? referenceScale / scale : 1.0);
    const size_t maximumIterations = 100;
    const size_t expectedIterations = 5;
    for (size_t iteration = 0; iteration < maximumIterations; ++iteration) {
        report(0.3f + 0.65f * std::min(1.0f, (float)iteration / expectedIterations),
            "Rounding cover to integers");
        if (!s.solveIteration())
            return false;
        if (s.converged())
            break;
    }
    report(0.98f, "Rounding cover to integers");
    cornerUvValues->resize(2 * corners);
    for (size_t c = 0; c < corners; ++c) {
        const size_t cutV = graph.cutVertexOfCorner[c];
        (*cornerUvValues)[2 * c] = s.value(2 * cutV);
        (*cornerUvValues)[2 * c + 1] = s.value(2 * cutV + 1);
    }
    return s.converged();
}

void buildResultUv(const SurfaceMesh& mesh, std::span<const int> rotation,
    std::span<const double> allValues,
    size_t uvVariables, QuadParameterizer::Result* result)
{
    std::vector<double> uv(allValues.begin(), allValues.begin() + uvVariables);
    // Its own switch: this is a cover-side rounding change, so it is not tied to
    // AR_LEGACY_EXTRACT - riding on that switch would coarsen the cover's snapping
    // as a side effect of choosing the legacy extractor.  One variable, one effect.
    const double snapEps = (nullptr != getEnvironment("AR_LEGACY_SNAP")) ? 0.01 : 1e-6;
    for (double& coordinate : uv) {
        const double integer = std::round(coordinate);
        if (std::fabs(coordinate - integer) < snapEps)
            coordinate = integer;
    }
    result->singularVertices.clear();
    for (size_t vertex = 0; vertex < mesh.vertexCount(); ++vertex) {
        const auto& fan = mesh.cornersAroundVertex(vertex);
        int sum = 0;
        bool boundary = false;
        for (size_t c : fan) {
            sum = (sum + rotation[c]) % 4;
            if (mesh.oppositeCorner(c) == SurfaceMesh::npos)
                boundary = true;
        }
        if (!boundary && sum != 0)
            result->singularVertices.push_back(vertex);
    }
    result->triangleUvs.assign(mesh.faceCount(), std::vector<Vector2>(3));
    for (size_t f = 0; f < mesh.faceCount(); ++f)
        for (size_t l = 0; l < 3; ++l) {
            size_t c = 3 * f + l;
            result->triangleUvs[f][l] = Vector2(uv[2 * c], uv[2 * c + 1]);
        }

    // Chart ids straight from the cover: two triangles stay in one chart when
    // their solved UVs agree at both ends of the edge they share, within the
    // 0.05 cell tolerance below.  After the integer snap above, the two sides of
    // a cut sit a whole cell apart, so that tolerance only absorbs solver
    // residual.  The extractor does not consume these ids; the parameterizer
    // carries them through as the solver's own answer to "where are the cuts",
    // at the cost of one pass over the triangles.
    std::vector<uint32_t> parent(mesh.faceCount());
    for (size_t f = 0; f < parent.size(); ++f)
        parent[f] = static_cast<uint32_t>(f);
    const auto chartRoot = [&parent](uint32_t index) {
        while (parent[index] != index) {
            parent[index] = parent[parent[index]];
            index = parent[index];
        }
        return index;
    };
    const auto uniteCharts = [&parent, &chartRoot](size_t first, size_t second) {
        const uint32_t a = chartRoot(static_cast<uint32_t>(first));
        const uint32_t b = chartRoot(static_cast<uint32_t>(second));
        if (a != b)
            parent[b] = a;
    };
    const auto uvAtVertex = [&mesh, &uv](size_t face, size_t vertex) -> const double* {
        for (size_t local = 0; local < 3; ++local) {
            const size_t corner = 3 * face + local;
            if (mesh.cornerVertex(corner) == vertex)
                return &uv[2 * corner];
        }
        return nullptr;
    };
    const double chartTolerance = 0.05;
    for (size_t corner = 0; corner < mesh.cornerCount(); ++corner) {
        const size_t opposite = mesh.oppositeCorner(corner);
        if (opposite == SurfaceMesh::npos || corner > opposite)
            continue;
        const size_t first = mesh.cornerFace(corner);
        const size_t second = mesh.cornerFace(opposite);
        if (first == second)
            continue;
        const size_t v0 = mesh.cornerVertex(corner);
        const size_t v1 = mesh.cornerVertex(mesh.nextCorner(corner));
        const double* a0 = uvAtVertex(first, v0);
        const double* b0 = uvAtVertex(second, v0);
        const double* a1 = uvAtVertex(first, v1);
        const double* b1 = uvAtVertex(second, v1);
        if (nullptr == a0 || nullptr == b0 || nullptr == a1 || nullptr == b1)
            continue;
        const double difference = std::max(
            std::max(std::fabs(a0[0] - b0[0]), std::fabs(a0[1] - b0[1])),
            std::max(std::fabs(a1[0] - b1[0]), std::fabs(a1[1] - b1[1])));
        if (difference <= chartTolerance)
            uniteCharts(first, second);
    }
    result->triangleCharts.assign(mesh.faceCount(), 0);
    std::vector<int> chartIdOfRoot(mesh.faceCount(), -1);
    int nextChartId = 0;
    for (size_t f = 0; f < mesh.faceCount(); ++f) {
        const uint32_t root = chartRoot(static_cast<uint32_t>(f));
        if (chartIdOfRoot[root] < 0)
            chartIdOfRoot[root] = nextChartId++;
        result->triangleCharts[f] = chartIdOfRoot[root];
    }
}

} // namespace AutoRemesher::cover_detail
