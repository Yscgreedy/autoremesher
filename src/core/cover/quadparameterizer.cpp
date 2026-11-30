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

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <map>
#include <queue>
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

namespace AutoRemesher {
namespace {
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
        const std::vector<Vector3>& field, const std::vector<Vector3>& normals)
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
            while (d > M_PI)
                d = std::fabs(d - 2.0 * M_PI);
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
    int edgeConstraint(const SurfaceMesh& mesh, size_t c, const std::vector<Vector3>& field,
        const std::vector<Vector3>& normals, double hardEdgeDegrees)
    {
        if (!mesh.isMaterialBoundary(c)
            && mesh.oppositeCorner(c) != SurfaceMesh::npos
            && std::fabs(mesh.normalAngle(c)) * 180.0 / M_PI < hardEdgeDegrees)
            return ConstraintNone;
        const size_t f = mesh.cornerFace(c);
        const Vector3 edge = unit(mesh.edgeVector(c), Vector3(1, 0, 0));
        const Vector3 b = unit(field[f], edge);
        const Vector3 br = unit(Vector3::crossProduct(normals[f], b), Vector3(0, 1, 0));
        const bool alongB = std::acos(std::max(-1.0, std::min(1.0, std::fabs(Vector3::dotProduct(edge, b))))) < 10.0 * M_PI / 180.0;
        const bool alongBr = std::acos(std::max(-1.0, std::min(1.0, std::fabs(Vector3::dotProduct(edge, br))))) < 10.0 * M_PI / 180.0;
        if (alongB == alongBr)
            return ConstraintNone;
        return alongB ? ConstraintV : ConstraintU;
    }

    struct CoverContext {
        const SurfaceMesh& mesh;
        const std::vector<Vector3>& field;
        const std::vector<Vector3>& normals;
        const std::vector<int>& rotation;
        const std::vector<char>& seam;
        const std::vector<signed char>& cornerConstraints;
        const std::vector<double>& scalingU;
        const std::vector<double>& scalingV;
        const std::vector<double>* faceScaling;
        double scale;
    };

    void initializeFieldAndNormals(const SurfaceMesh& mesh, const std::vector<Vector3>* guidance,
        std::vector<Vector3>* normals, std::vector<Vector3>* field)
    {
        const bool hasGuidance = guidance && guidance->size() == mesh.faceCount();
        normals->assign(mesh.faceCount(), Vector3());
        field->resize(mesh.faceCount());
        tbb::parallel_for(tbb::blocked_range<size_t>(0, mesh.faceCount()), [&](const tbb::blocked_range<size_t>& range) {
            for (size_t faceIndex = range.begin(); faceIndex != range.end(); ++faceIndex) {
                (*normals)[faceIndex] = unit(mesh.faceNormal(faceIndex), Vector3(0, 0, 1));
                Vector3 tangentAxis(1, 0, 0);
                if (std::fabs(Vector3::dotProduct(tangentAxis, (*normals)[faceIndex])) > .8)
                    tangentAxis = Vector3(0, 1, 0);
                Vector3 fieldDirection = hasGuidance ? (*guidance)[faceIndex] : tangentAxis;
                if (!hasGuidance)
                    fieldDirection = fieldDirection - (*normals)[faceIndex] * Vector3::dotProduct(fieldDirection, (*normals)[faceIndex]);
                (*field)[faceIndex] = unit(fieldDirection, mesh.edgeVector(3 * faceIndex));
            }
        });
    }

    void smoothCrossField(const SurfaceMesh& mesh, const std::vector<Vector3>& normals,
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
                        && std::fabs(mesh.normalAngle(cornerIndex)) * 180.0 / M_PI < hardEdgeDegrees)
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

    void brushFieldAlongSpanningTree(const SurfaceMesh& mesh, const std::vector<Vector3>& normals,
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
        const std::vector<Vector3>& field, const std::vector<Vector3>& normals)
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
        const std::vector<Vector3>& field, const std::vector<Vector3>& normals, double hardEdgeDegrees)
    {
        const size_t corners = mesh.cornerCount();
        std::vector<signed char> cornerConstraints(corners, ConstraintNone);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, corners), [&](const tbb::blocked_range<size_t>& range) {
            for (size_t c = range.begin(); c != range.end(); ++c)
                cornerConstraints[c] = static_cast<signed char>(edgeConstraint(mesh, c, field, normals, hardEdgeDegrees));
        });
        return cornerConstraints;
    }

    void applyDirectionalSwaps(const SurfaceMesh& mesh, const std::vector<Vector3>& fieldBeforeBrush,
        const std::vector<Vector3>& field, const std::vector<Vector3>& normals,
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

    void applyCurlCorrection(const SurfaceMesh& mesh, const std::vector<Vector3>& normals,
        const std::vector<int>& rotation, const std::vector<signed char>& cornerConstraints,
        const std::vector<double>* faceScaling, double scale, double regularization,
        std::vector<double>* scalingU, std::vector<double>* scalingV,
        std::vector<Vector3>* field, bool pinAcrossScale)
    {
        const size_t faceCount = mesh.faceCount();
        const bool hasFaceScaling = faceScaling && faceScaling->size() == faceCount;
        std::vector<double> su(faceCount), sv(faceCount);
        std::vector<Vector3> perpendicular(faceCount);
        for (size_t f = 0; f < faceCount; ++f) {
            const double faceScale = hasFaceScaling ? std::max(1e-12, (*faceScaling)[f]) : 1.0;
            su[f] = scale * faceScale * std::max(1e-12, (*scalingU)[f]);
            sv[f] = scale * faceScale * std::max(1e-12, (*scalingV)[f]);
            perpendicular[f] = unit(Vector3::crossProduct(normals[f], (*field)[f]),
                mesh.edgeVector(3 * f));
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

        ConstrainedLeastSquares system(3 * faceCount);
        size_t edgeCount = 0;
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
        // Pinning one scale unknown instead of regularizing it turns the 3F system
        // into 2F, and the factor dominates the parameterization's cost.  Measured
        // on the shoe (20k target): curl 1411 -> 438 ms, mean deviation unchanged,
        // poles 9.68 -> 9.43, aspect max 119 -> 19, at the price of a worse
        // worst-case deviation (1.44 -> 2.76 mm on a 260 mm model).  On the smaller
        // body model the same switch saves 0.2 s and moves nothing much, so it is a
        // choice for the caller rather than a new default.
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

        const double limit = .3, scaleLimit = std::log(1.5);
        for (size_t f = 0; f < faceCount; ++f) {
            const double angle = std::max(-limit, std::min(limit, correction[3 * f]));
            (*field)[f] = unit(std::cos(angle) * (*field)[f] + std::sin(angle) * perpendicular[f],
                (*field)[f]);
            (*scalingU)[f] *= std::exp(std::max(-scaleLimit, std::min(scaleLimit, correction[3 * f + 1])));
            (*scalingV)[f] *= std::exp(std::max(-scaleLimit, std::min(scaleLimit, correction[3 * f + 2])));
        }
        double areaBefore = 0.0, areaAfter = 0.0;
        for (size_t f = 0; f < faceCount; ++f) {
            const double faceScale = hasFaceScaling ? std::max(1e-12, (*faceScaling)[f]) : 1.0;
            const double area = Vector3::crossProduct(mesh.edgeVector(3 * f),
                -mesh.edgeVector(3 * f + 2))
                                    .length();
            areaBefore += area / (su[f] * sv[f]);
            su[f] = scale * faceScale * std::max(1e-12, (*scalingU)[f]);
            sv[f] = scale * faceScale * std::max(1e-12, (*scalingV)[f]);
            areaAfter += area / (su[f] * sv[f]);
        }
        if (areaBefore > 0.0 && areaAfter > 0.0) {
            const double factor = std::sqrt(areaAfter / areaBefore);
            for (size_t f = 0; f < faceCount; ++f) {
                (*scalingU)[f] *= factor;
                (*scalingV)[f] *= factor;
            }
        }
    }

    std::vector<char> computeSeam(const SurfaceMesh& mesh, const std::vector<int>& rotation)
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

    struct CutGraph {
        std::vector<size_t> cutVertexOfCorner;
        size_t cutVertexCount = 0;
        size_t seamArcCount = 0;
        std::vector<size_t> seamEdges;
        std::vector<size_t> seamArcOfEdge;
        std::vector<size_t> orientedSeamCorner;
        std::vector<size_t> seamEdgeOfCorner;
        std::vector<std::vector<size_t>> seamEdgesAtVertex;
        std::vector<char> isRegularInterior;
    };

    CutGraph buildCutGraph(const SurfaceMesh& mesh, const std::vector<int>& rotation,
        const std::vector<char>& seam)
    {
        CutGraph graph;
        const size_t corners = mesh.cornerCount();
        std::vector<size_t> parent(corners);
        for (size_t c = 0; c < corners; ++c)
            parent[c] = c;
        auto findRoot = [&parent](size_t x) {
            while (parent[x] != x) {
                parent[x] = parent[parent[x]];
                x = parent[x];
            }
            return x;
        };
        auto unite = [&parent, &findRoot](size_t a, size_t b) {
            a = findRoot(a);
            b = findRoot(b);
            if (a != b)
                parent[b] = a;
        };
        for (size_t c = 0; c < corners; ++c) {
            const size_t oc = mesh.oppositeCorner(c);
            if (oc != SurfaceMesh::npos && !seam[c] && 0 == rotation[c]) {
                unite(c, mesh.nextCorner(oc));
                unite(mesh.nextCorner(c), oc);
            }
        }
        std::vector<size_t> cutIdOfRoot(corners, SurfaceMesh::npos);
        graph.cutVertexOfCorner.resize(corners, 0);
        for (size_t c = 0; c < corners; ++c) {
            const size_t root = findRoot(c);
            if (SurfaceMesh::npos == cutIdOfRoot[root])
                cutIdOfRoot[root] = graph.cutVertexCount++;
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
        const std::vector<Vector3>& field = ctx.field;
        const std::vector<Vector3>& normals = ctx.normals;
        const std::vector<int>& rotation = ctx.rotation;
        const std::vector<char>& seam = ctx.seam;
        const std::vector<signed char>& cornerConstraints = ctx.cornerConstraints;
        const std::vector<double>& activeScalingU = ctx.scalingU;
        const std::vector<double>& activeScalingV = ctx.scalingV;
        const std::vector<double>* faceScaling = ctx.faceScaling;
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
            const double faceScale = faceScaling && faceScaling->size() == mesh.faceCount()
                ? std::max(1e-12, (*faceScaling)[f])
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

    void buildResultUv(const SurfaceMesh& mesh, const std::vector<int>& rotation,
        const std::vector<double>& allValues,
        size_t uvVariables, QuadParameterizer::Result* result)
    {
        std::vector<double> uv(allValues.begin(), allValues.begin() + uvVariables);
        // Its own switch: this is a cover-side rounding change, and it used to ride on
        // AR_LEGACY_EXTRACT, so turning on the legacy extractor silently also coarsened
        // the cover's snapping.  One variable, one effect.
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
        // the solved UVs agree at both ends of the edge they share.  After the
        // integer snap above, sides of a cut are a whole cell apart while solver
        // residual inside a chart is a fraction of a percent.  Kept on: the
        // extractor does not consume these ids yet, but they are the solver's own
        // answer and cost one pass over the triangles.
        std::vector<size_t> parent(mesh.faceCount());
        for (size_t f = 0; f < parent.size(); ++f)
            parent[f] = f;
        const std::function<size_t(size_t)> chartRoot = [&parent](size_t index) {
            while (parent[index] != index) {
                parent[index] = parent[parent[index]];
                index = parent[index];
            }
            return index;
        };
        const auto uniteCharts = [&](size_t first, size_t second) {
            const size_t a = chartRoot(first);
            const size_t b = chartRoot(second);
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
        std::map<size_t, int> chartIds;
        for (size_t f = 0; f < mesh.faceCount(); ++f) {
            const auto inserted = chartIds.insert({ chartRoot(f), (int)chartIds.size() });
            result->triangleCharts[f] = inserted.first->second;
        }
    }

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
    int maximumCoverAttemptsRequested,
    int curlMode,
    const std::vector<int>* faceMaterialIds)
{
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
    const double efficiency = clampExtractionEfficiency(calibration.efficiency);
    budget->attempts.clear();
    budget->extractionEfficiency = efficiency;
    budget->tolerancePct = calibration.tolerancePct;
    budget->calibrationSource = calibration.source;
    budget->baseScale = baseScale;
    budget->diverged = false;
    budget->clamped = false;
    budget->targetQuads = targetQuadCount;

    std::vector<Vector3> normals;
    initializeFieldAndNormals(mesh, guidance, &normals, &result->field);
    const std::vector<Vector3> fieldBeforeBrush = result->field;

    std::vector<double> activeScalingU(mesh.faceCount(), 1.0), activeScalingV(mesh.faceCount(), 1.0);
    const bool trackDirectionalScale = faceScalingU && faceScalingV
        && faceScalingU->size() == mesh.faceCount() && faceScalingV->size() == mesh.faceCount();
    if (trackDirectionalScale) {
        activeScalingU = *faceScalingU;
        activeScalingV = *faceScalingV;
    }

    report(0.04f, "Smoothing cross field");
    if (!(guidance && guidance->size() == mesh.faceCount()))
        smoothCrossField(mesh, normals, hardEdgeDegrees, &result->field);
    brushFieldAlongSpanningTree(mesh, normals, &result->field);

    report(0.14f, "Computing corner rotations");
    const std::vector<int> rotation = computeCornerRotations(mesh, result->field, normals);
    result->cornerRotations = rotation;
    const std::vector<signed char> cornerConstraints = computeCornerConstraints(mesh, result->field,
        normals, hardEdgeDegrees);
    if (trackDirectionalScale)
        applyDirectionalSwaps(mesh, fieldBeforeBrush, result->field, normals,
            &activeScalingU, &activeScalingV);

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
            const double bounded = std::min(baseScale * 3.0, std::max(baseScale / 3.0, solved));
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
    applyCurlCorrection(mesh, normals, rotation, cornerConstraints,
        faceScaling, scale, 1e-4, &activeScalingU, &activeScalingV, &result->field,
        pinAcrossScale);
    const std::vector<char> seam = computeSeam(mesh, rotation);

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
    const auto uvAreaOf = [&mesh, uvVariables](const std::vector<double>& values) {
        double area = 0.0;
        for (size_t f = 0; f < mesh.faceCount(); ++f) {
            const size_t c0 = 3 * f;
            const double ax = values[2 * c0], ay = values[2 * c0 + 1];
            const double bx = values[2 * (c0 + 1)], by = values[2 * (c0 + 1) + 1];
            const double dx = values[2 * (c0 + 2)], dy = values[2 * (c0 + 2) + 1];
            area += 0.5 * std::fabs((bx - ax) * (dy - ay) - (by - ay) * (dx - ax));
        }
        (void)uvVariables;
        return area;
    };
    // Extraction keeps every unit cell that is fully inside the parameterized
    // region and drops the ones the mesh boundary cuts.  A boundary strip of
    // length P_uv costs P_uv/2 cells, which is the whole gap on the test models
    // (body: 231 cells predicted vs 231 measured; head: 1729 vs 1729).  So the
    // budget the cover has to reach is target + P_uv/2, not target.
    double boundaryPerimeter = 0.0;
    for (size_t c = 0; c < mesh.cornerCount(); ++c)
        if (mesh.oppositeCorner(c) == SurfaceMesh::npos)
            boundaryPerimeter += mesh.edgeVector(c).length();
    std::vector<double> allValues;
    // Tiny islands (a handful of quads) cannot be steered this way: their
    // boundary loss is the same order as their UV area, so the correction would
    // chase its own tail.  They keep the analytic scale and one cover solve.
    const bool tightenTarget = targetQuadCount >= 32;
    // The continuous part of the cover answers scale as 1/s^2, but the MILS
    // rounding re-solves its integer part for every sample, so the measured UV
    // area moves in steps: on the shoe at target 6000 a 1.21x step in scale
    // doubled the area.  Following the closed form from one sample therefore
    // walks away from the budget, which is how the old loop ended up shipping the
    // last attempt at +157%.  A cover solve costs about 1.8 s, so the four
    // attempts buy samples and a winner, not convergence.
    const double scaleLowerBound = baseScale / 3.0;
    const double scaleUpperBound = baseScale * 3.0;
    // The correction pass is worth a solve per attempt; a caller that asked for a
    // specific budget wins over the default policy, and one attempt is always
    // allowed so --cover-attempts 1 is a real speed switch.
    int maximumCoverAttempts = tightenTarget ? 4 : 1;
    if (maximumCoverAttemptsRequested > 0)
        maximumCoverAttempts = tightenTarget ? std::min(4, std::max(1, maximumCoverAttemptsRequested)) : 1;
    // Reported rather than assumed: the cap is a cost decision, and a caller that
    // asked for more should be able to read that it got four.
    budget->attemptsRequested = maximumCoverAttemptsRequested;
    budget->attemptsAllowed = maximumCoverAttempts;
    // A sample that overshot bounds the target scale from below and one that came
    // short bounds it from above, so the pair brackets the answer once both exist.
    double boundBelow = 0.0, boundAbove = 0.0;
    // Solving a scale that was already solved would spend 1.8 s to reproduce a
    // number already in the table.
    const auto alreadyTried = [&budget](double candidate) {
        for (const auto& sample : budget->attempts)
            if (std::fabs(candidate - sample.scale) <= 1e-6 * std::max(std::fabs(sample.scale), 1e-30))
                return true;
        return false;
    };
    std::vector<double> bestValues;
    size_t bestAttempt = 0;
    double bestScale = scale, bestDeviation = 0.0, previousDeviation = 0.0;
    double previousScale = scale, previousUvArea = 0.0;
    bool haveBest = false;
    int worseningStreak = 0;
    const double referenceScale = scale;
    const CutGraph coverGraph = buildCutGraph(mesh, rotation, seam);
    const size_t coverVariableCount = 2 * coverGraph.cutVertexCount + 2 * coverGraph.seamArcCount;
    MixedIntegerLeastSquares coverSolver(coverVariableCount);
    const CoverContext baseCtx { mesh, result->field, normals, rotation, seam, cornerConstraints,
        activeScalingU, activeScalingV, faceScaling, referenceScale };
    prepareQuadCover(baseCtx, coverGraph, &coverSolver, coverProgress ? &coverProgress : nullptr);

    for (int attempt = 0; attempt < maximumCoverAttempts; ++attempt) {
        if (!solvePreparedQuadCover(&coverSolver, coverGraph, referenceScale, scale, corners,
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
            // not evidence for anything.  Spend the attempt on the geometric
            // midpoint between the best sample and the far bound.
            next = std::sqrt(bestScale * farBound);
        }
        if (alreadyTried(next))
            next = std::sqrt(next * farBound);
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
        if (bestAttempt < budget->attempts.size())
            budget->attempts[bestAttempt].used = true;
    }

    // Hold the winning integer jumps fixed and perform one local stiffening
    // continuous solve if strictly negative-Jacobian chart foldovers exist.
    const double winningScale = haveBest ? bestScale : scale;
    auto countNegativeJacobians = [&](const std::vector<double>& cornerUvs, double activeScale,
                                      std::vector<double>* stiffness) {
        size_t negCount = 0;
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
            if (jacobian < -0.05) {
                ++negCount;
                if (nullptr != stiffness)
                    (*stiffness)[f] = std::min(16.0, (*stiffness)[f] * 4.0);
            }
        }
        return negCount;
    };

    // Note: coverSolver currently holds the last attempted solve, which matches
    // winningScale whenever bestAttempt is the last sample; polish fixed-integer
    // continuous UVs only in that matching state so discrete jumps stay intact.
    std::vector<double> faceStiffness(mesh.faceCount(), 1.0);
    const size_t initialNegCount = countNegativeJacobians(allValues, winningScale, &faceStiffness);
    size_t finalNegCount = initialNegCount;
    const bool solverMatchesWinner = (!haveBest && tightenTarget == false)
        || (haveBest && !budget->attempts.empty() && bestAttempt + 1 == budget->attempts.size());
    if (initialNegCount > 0 && solverMatchesWinner) {
        if (coverSolver.polishFixedWithGroupWeights(faceStiffness)) {
            std::vector<double> polishedValues(2 * corners);
            for (size_t c = 0; c < corners; ++c) {
                const size_t cutV = coverGraph.cutVertexOfCorner[c];
                polishedValues[2 * c] = coverSolver.value(2 * cutV);
                polishedValues[2 * c + 1] = coverSolver.value(2 * cutV + 1);
            }
            const size_t newNegCount = countNegativeJacobians(polishedValues, winningScale, nullptr);
            if (newNegCount < initialNegCount) {
                finalNegCount = newNegCount;
                allValues.swap(polishedValues);
            }
        }
    }
    if (nullptr != getEnvironment("AR_TRACE_EXACT_TARGET")) {
        char trace[256];
        snprintf(trace, sizeof(trace), "[stiffen] initialNeg=%zu finalNeg=%zu\n",
            initialNegCount, finalNegCount);
        Log::write(Log::Normal, trace);
    }

    report(0.99f, "Building cover uvs");
    buildResultUv(mesh, rotation, allValues, uvVariables, result);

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
    m_extractionEfficiency = clampExtractionEfficiency(efficiency);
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
    return parameterize(vertices, triangles, guidance, scaling, hardEdgeDegrees, result,
        faceScaling, faceScalingU, faceScalingV, m_targetQuadCount, progressHandler,
        &m_budgetReport, m_extractionEfficiency);
}
}
