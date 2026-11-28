/*
 *  Copyright (c) 2026 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved.
 *
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:
 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */
#include <core/extract/qexextractor.h>

#include <AutoRemesher/SurfaceMesh>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>

namespace AutoRemesher {
namespace {

    constexpr size_t noIndex = std::numeric_limits<size_t>::max();
    constexpr double kPi = 3.14159265358979323846;

    // Exact error-free Dekker/Shewchuk 2x2 determinant for orient2d(a, b, c)
    // so shared-edge queries stay symmetric: orient2d(a,b,q) == -orient2d(b,a,q).
    inline void twoSum(double a, double b, double& sum, double& err)
    {
        sum = a + b;
        const double bVirt = sum - a;
        const double aVirt = sum - bVirt;
        err = (a - aVirt) + (b - bVirt);
    }

    inline void splitDouble(double a, double& hi, double& lo)
    {
        constexpr double splitter = 134217729.0; // 2^27 + 1
        const double c = splitter * a;
        const double big = c - a;
        hi = c - big;
        lo = a - hi;
    }

    inline void twoProduct(double a, double b, double& prod, double& err)
    {
        prod = a * b;
        double aHi, aLo, bHi, bLo;
        splitDouble(a, aHi, aLo);
        splitDouble(b, bHi, bLo);
        err = ((aHi * bHi - prod) + aHi * bLo + aLo * bHi) + aLo * bLo;
    }

    double orient2dExact(double ax, double ay, double bx, double by, double cx, double cy)
    {
        double acx, acxErr, acy, acyErr, bcx, bcxErr, bcy, bcyErr;
        twoSum(ax, -cx, acx, acxErr);
        twoSum(ay, -cy, acy, acyErr);
        twoSum(bx, -cx, bcx, bcxErr);
        twoSum(by, -cy, bcy, bcyErr);

        double detLeft, detLeftErr, detRight, detRightErr;
        twoProduct(acx, bcy, detLeft, detLeftErr);
        twoProduct(acy, bcx, detRight, detRightErr);

        const double mainDet = detLeft - detRight;
        const double crossErr = acx * bcyErr + acxErr * bcy - (acy * bcxErr + acyErr * bcx);
        return mainDet + (detLeftErr - detRightErr) + crossErr;
    }

    inline double orient2d(const Vector2& a, const Vector2& b, const Vector2& c)
    {
        return orient2dExact(a.x(), a.y(), b.x(), b.y(), c.x(), c.y());
    }

    inline Vector2 applyQuarterTurn(int r, const Vector2& p)
    {
        r = (r % 4 + 4) % 4;
        if (r == 0)
            return p;
        if (r == 1)
            return Vector2(p.y(), -p.x());
        if (r == 2)
            return Vector2(-p.x(), -p.y());
        return Vector2(-p.y(), p.x());
    }

    inline void applyIntQuarterTurn(int r, long long x, long long y, long long& ox, long long& oy)
    {
        r = (r % 4 + 4) % 4;
        if (r == 0) {
            ox = x;
            oy = y;
        } else if (r == 1) {
            ox = y;
            oy = -x;
        } else if (r == 2) {
            ox = -x;
            oy = -y;
        } else {
            ox = -y;
            oy = x;
        }
    }

    inline void applyIntTransform(int r, long long tx, long long ty,
        long long x, long long y, long long& ox, long long& oy)
    {
        long long rx = 0, ry = 0;
        applyIntQuarterTurn(r, x, y, rx, ry);
        ox = rx + tx;
        oy = ry + ty;
    }

    struct EdgeTransform {
        int r = 0; // transforms neighbor (oc) UV into local (c) UV: uv_c = R(r)*uv_oc + t
        long long tx = 0;
        long long ty = 0;
        bool valid = false;
    };

    inline EdgeTransform composeTransform(const EdgeTransform& second, const EdgeTransform& first)
    {
        if (!first.valid || !second.valid)
            return {};
        long long rtx = 0, rty = 0;
        applyIntQuarterTurn(second.r, first.tx, first.ty, rtx, rty);
        EdgeTransform out;
        out.r = (first.r + second.r) % 4;
        out.tx = rtx + second.tx;
        out.ty = rty + second.ty;
        out.valid = true;
        return out;
    }

    const int kDirDx[4] = { 1, 0, -1, 0 };
    const int kDirDy[4] = { 0, 1, 0, -1 };

    std::vector<EdgeTransform> computeEdgeTransforms(const SurfaceMesh& mesh,
        const std::vector<std::vector<Vector2>>& uvs,
        size_t* invalidTransformEdges = nullptr)
    {
        const size_t corners = mesh.cornerCount();
        std::vector<EdgeTransform> transforms(corners);
        if (nullptr != invalidTransformEdges)
            *invalidTransformEdges = 0;
        for (size_t c = 0; c < corners; ++c) {
            const size_t oc = mesh.oppositeCorner(c);
            if (SurfaceMesh::npos == oc)
                continue;
            const size_t f = mesh.cornerFace(c);
            const size_t g = mesh.cornerFace(oc);
            const Vector2& a0 = uvs[f][c % 3];
            const Vector2& a1 = uvs[f][mesh.nextCorner(c) % 3];
            const Vector2& b0 = uvs[g][mesh.nextCorner(oc) % 3];
            const Vector2& b1 = uvs[g][oc % 3];

            int bestR = 0;
            long long bestTx = 0, bestTy = 0;
            double bestErr = 1e100;
            for (int r = 0; r < 4; ++r) {
                const Vector2 rb0 = applyQuarterTurn(r, b0);
                const Vector2 rb1 = applyQuarterTurn(r, b1);
                const long long tx = std::llround(0.5 * ((a0.x() - rb0.x()) + (a1.x() - rb1.x())));
                const long long ty = std::llround(0.5 * ((a0.y() - rb0.y()) + (a1.y() - rb1.y())));
                const Vector2 shift(static_cast<double>(tx), static_cast<double>(ty));
                const double err = (a0 - (rb0 + shift)).lengthSquared()
                    + (a1 - (rb1 + shift)).lengthSquared();
                if (err < bestErr) {
                    bestErr = err;
                    bestR = r;
                    bestTx = tx;
                    bestTy = ty;
                }
            }
            const bool ok = bestErr < 1e-2;
            transforms[c] = { bestR, bestTx, bestTy, ok };
            if (!ok && nullptr != invalidTransformEdges)
                ++(*invalidTransformEdges);
        }
        return transforms;
    }

    // Smooth Garanzha-Escobar foldover barrier untangler over regular vertices within
    // 2 rings of any non-positive UV triangle. Uses smooth positive denominator chi(A)
    // so inverted triangles (A <= 0) flow monotonically into positive orientation
    // without ever allowing valid triangles (A > 0) to flip back across zero.
    size_t unfoldChartFoldovers(const SurfaceMesh& mesh,
        const std::vector<EdgeTransform>& transforms,
        std::vector<std::vector<Vector2>>* uvs)
    {
        const size_t faceCount = mesh.faceCount();
        const size_t vertexCount = mesh.vertexCount();

        std::vector<char> faceBad(faceCount, 0);
        size_t initialBad = 0;
        double sumPosArea = 0.0;
        size_t posAreaCount = 0;
        for (size_t f = 0; f < faceCount; ++f) {
            const double a = orient2d((*uvs)[f][0], (*uvs)[f][1], (*uvs)[f][2]);
            if (a <= 0.0) {
                faceBad[f] = 1;
                ++initialBad;
            } else {
                sumPosArea += a;
                ++posAreaCount;
            }
        }
        if (0 == initialBad)
            return 0;

        std::vector<char> vertInZone(vertexCount, 0);
        for (size_t f = 0; f < faceCount; ++f) {
            if (!faceBad[f])
                continue;
            for (int l = 0; l < 3; ++l)
                vertInZone[mesh.cornerVertex(3 * f + l)] = 1;
        }
        for (int ring = 0; ring < 3; ++ring) {
            std::vector<char> nextZone = vertInZone;
            for (size_t f = 0; f < faceCount; ++f) {
                bool touch = false;
                for (int l = 0; l < 3; ++l)
                    if (vertInZone[mesh.cornerVertex(3 * f + l)])
                        touch = true;
                if (touch)
                    for (int l = 0; l < 3; ++l)
                        nextZone[mesh.cornerVertex(3 * f + l)] = 1;
            }
            vertInZone.swap(nextZone);
        }

        struct RegularRing {
            size_t v = 0;
            std::vector<size_t> corners;
            std::vector<EdgeTransform> toBase;
            std::vector<EdgeTransform> fromBase;
            std::vector<std::pair<Vector2, Vector2>> baseOppEdges;
            bool snappedInt = false;
        };

        std::vector<RegularRing> rings;
        for (size_t v = 0; v < vertexCount; ++v) {
            if (!vertInZone[v])
                continue;
            const auto& fan = mesh.cornersAroundVertex(v);
            if (fan.size() < 3)
                continue;

            RegularRing ring;
            ring.v = v;
            const Vector2& refUv = (*uvs)[mesh.cornerFace(fan[0])][fan[0] % 3];
            ring.snappedInt = (std::fabs(refUv.x() - std::round(refUv.x())) < 1e-6)
                && (std::fabs(refUv.y() - std::round(refUv.y())) < 1e-6);

            // Walk CW to find boundary edge if open fan
            size_t startC = fan[0];
            bool isOpen = false;
            {
                size_t scan = startC;
                for (size_t step = 0; step < fan.size() + 1; ++step) {
                    const size_t oc = mesh.oppositeCorner(scan);
                    if (SurfaceMesh::npos == oc) {
                        startC = scan;
                        isOpen = true;
                        break;
                    }
                    scan = mesh.nextCorner(oc);
                    if (scan == fan[0])
                        break;
                }
            }
            if (isOpen)
                ring.snappedInt = true; // keep boundary perturbations gentle (Stage 1 only)

            EdgeTransform toBase { 0, 0, 0, true };
            EdgeTransform fromBase { 0, 0, 0, true };
            size_t cur = startC;
            bool ok = true;
            for (size_t step = 0; step < fan.size() + 1; ++step) {
                const size_t f = mesh.cornerFace(cur);
                const size_t nextC = mesh.nextCorner(cur);
                const size_t prevC = mesh.previousCorner(cur);
                ring.corners.push_back(cur);
                ring.toBase.push_back(toBase);
                ring.fromBase.push_back(fromBase);
                const Vector2 tShift(static_cast<double>(toBase.tx), static_cast<double>(toBase.ty));
                ring.baseOppEdges.emplace_back(
                    applyQuarterTurn(toBase.r, (*uvs)[f][nextC % 3]) + tShift,
                    applyQuarterTurn(toBase.r, (*uvs)[f][prevC % 3]) + tShift);

                const size_t oc = mesh.oppositeCorner(prevC);
                if (SurfaceMesh::npos == oc) {
                    if (!isOpen)
                        ok = false;
                    break;
                }
                if (!transforms[prevC].valid || !transforms[oc].valid) {
                    ok = false;
                    break;
                }
                toBase = composeTransform(toBase, transforms[prevC]);
                fromBase = composeTransform(transforms[oc], fromBase);
                cur = oc;
                if (cur == startC)
                    break;
            }
            if (!ok || (!isOpen && (cur != startC || toBase.r != 0 || toBase.tx != 0 || toBase.ty != 0)))
                continue;
            rings.push_back(std::move(ring));
        }

        if (rings.empty())
            return 0;

        const double meanPosArea = posAreaCount > 0
            ? (sumPosArea / static_cast<double>(posAreaCount))
            : 1e-2;
        const std::array<double, 4> deltaSchedule = {
            std::max(1e-4, 0.12 * meanPosArea),
            std::max(1e-5, 0.03 * meanPosArea),
            std::max(1e-6, 0.005 * meanPosArea),
            std::max(1e-7, 1e-4 * meanPosArea)
        };

        auto updateRingEdges = [&](RegularRing& ring) {
            for (size_t k = 0; k < ring.corners.size(); ++k) {
                const size_t cur = ring.corners[k];
                const size_t f = mesh.cornerFace(cur);
                const size_t nextC = mesh.nextCorner(cur);
                const size_t prevC = mesh.previousCorner(cur);
                const EdgeTransform& tb = ring.toBase[k];
                const Vector2 tShift(static_cast<double>(tb.tx), static_cast<double>(tb.ty));
                ring.baseOppEdges[k] = {
                    applyQuarterTurn(tb.r, (*uvs)[f][nextC % 3]) + tShift,
                    applyQuarterTurn(tb.r, (*uvs)[f][prevC % 3]) + tShift
                };
            }
        };

        auto evalBarrier = [&](const RegularRing& ring, const Vector2& u, double delta,
                               Vector2* gradOut, size_t* badOut) {
            double totalE = 0.0;
            Vector2 grad;
            size_t bad = 0;
            for (const auto& edge : ring.baseOppEdges) {
                const Vector2& p1 = edge.first;
                const Vector2& p2 = edge.second;
                const double a = orient2d(u, p1, p2);
                if (a <= 0.0)
                    ++bad;

                const double sq = (p2 - p1).lengthSquared() + (u - p1).lengthSquared() + (u - p2).lengthSquared();
                const double root = std::sqrt(a * a + delta * delta);
                const double chi = 0.5 * (a + root);
                if (chi <= 1e-30) {
                    totalE += 1e30;
                    continue;
                }
                const double chiPrime = 0.5 * (1.0 + a / root);
                totalE += sq / chi;

                const Vector2 gradSq(4.0 * u.x() - 2.0 * (p1.x() + p2.x()),
                    4.0 * u.y() - 2.0 * (p1.y() + p2.y()));
                const Vector2 gradA(p1.y() - p2.y(), p2.x() - p1.x());
                const Vector2 gTri = (gradSq * (1.0 / chi)) - gradA * ((sq * chiPrime) / (chi * chi));
                grad = grad + gTri;
            }
            if (nullptr != gradOut)
                *gradOut = grad;
            if (nullptr != badOut)
                *badOut = bad;
            return totalE;
        };

        for (int stage = 0; stage < 2; ++stage) {
            const int passesPerDelta = (stage == 0) ? 10 : 8;
            for (double delta : deltaSchedule) {
                for (int pass = 0; pass < passesPerDelta; ++pass) {
                    bool anyMoved = false;
                    for (auto& ring : rings) {
                        if (stage == 0 && ring.snappedInt)
                            continue;
                        updateRingEdges(ring);
                        const size_t c0 = ring.corners[0];
                        const Vector2 uOld = (*uvs)[mesh.cornerFace(c0)][c0 % 3];

                        size_t badBefore = 0;
                        Vector2 grad;
                        const double eBefore = evalBarrier(ring, uOld, delta, &grad, &badBefore);
                        bool nearBad = (badBefore > 0);
                        if (!nearBad) {
                            for (size_t k = 0; k < ring.corners.size(); ++k) {
                                if (faceBad[mesh.cornerFace(ring.corners[k])]) {
                                    nearBad = true;
                                    break;
                                }
                                const double a = orient2d(uOld, ring.baseOppEdges[k].first, ring.baseOppEdges[k].second);
                                if (a <= 0.05 * meanPosArea) {
                                    nearBad = true;
                                    break;
                                }
                            }
                        }
                        if (stage == 1 && !nearBad)
                            continue;
                        if (!nearBad)
                            continue;

                        double avgEdgeLen = 0.0;
                        Vector2 centroid;
                        Vector2 badKick;
                        for (const auto& edge : ring.baseOppEdges) {
                            const Vector2 e = edge.second - edge.first;
                            avgEdgeLen += e.length();
                            centroid = centroid + edge.first;
                            if (orient2d(uOld, edge.first, edge.second) <= 0.0)
                                badKick = badKick + Vector2(-e.y(), e.x());
                        }
                        avgEdgeLen /= static_cast<double>(ring.baseOppEdges.size());
                        centroid = centroid * (1.0 / static_cast<double>(ring.baseOppEdges.size()));

                        Vector2 descentVec = grad * (-1.0);
                        if (descentVec.lengthSquared() <= 1e-24)
                            descentVec = badKick;
                        if (descentVec.lengthSquared() <= 1e-24 && 0 == badBefore)
                            continue;
                        const Vector2 dir = descentVec.lengthSquared() > 1e-24
                            ? descentVec.normalized()
                            : Vector2(1.0, 0.0);
                        const double maxStep = std::min(0.45, std::max(1e-4, 0.35 * avgEdgeLen));
                        const std::array<double, 7> stepFracs = { 1.0, 0.5, 0.25, 0.1, 0.03, 0.01, 0.002 };

                        Vector2 bestCand = uOld;
                        size_t bestBad = badBefore;
                        double bestE = eBefore;

                        auto tryCandidate = [&](const Vector2& cand) {
                            if (stage == 1 && (cand - uOld).length() > 0.35)
                                return;
                            size_t badAfter = 0;
                            const double eAfter = evalBarrier(ring, cand, delta, nullptr, &badAfter);
                            if (badAfter > badBefore)
                                return;
                            if (badAfter == badBefore) {
                                for (const auto& edge : ring.baseOppEdges) {
                                    const bool wasPos = orient2d(uOld, edge.first, edge.second) > 0.0;
                                    if (wasPos && orient2d(cand, edge.first, edge.second) <= 0.0)
                                        return;
                                }
                            }
                            if (badAfter < bestBad || (badAfter == bestBad && eAfter < bestE - 1e-10)) {
                                bestCand = cand;
                                bestBad = badAfter;
                                bestE = eAfter;
                            }
                        };

                        for (double frac : stepFracs)
                            tryCandidate(uOld + dir * (maxStep * frac));
                        tryCandidate(uOld * 0.5 + centroid * 0.5);
                        if (stage == 0)
                            tryCandidate(centroid);

                        if (bestBad < badBefore || bestE < eBefore - 1e-10) {
                            for (size_t k = 0; k < ring.corners.size(); ++k) {
                                const size_t cur = ring.corners[k];
                                const EdgeTransform& fb = ring.fromBase[k];
                                const Vector2 fShift(static_cast<double>(fb.tx), static_cast<double>(fb.ty));
                                const size_t f = mesh.cornerFace(cur);
                                (*uvs)[f][cur % 3] = applyQuarterTurn(fb.r, bestCand) + fShift;
                                faceBad[f] = (orient2d((*uvs)[f][0], (*uvs)[f][1], (*uvs)[f][2]) <= 0.0) ? 1 : 0;
                            }
                            anyMoved = true;
                        }
                    }
                    if (!anyMoved)
                        break;
                }
            }
        }

        size_t finalBad = 0;
        for (size_t f = 0; f < faceCount; ++f) {
            if (orient2d((*uvs)[f][0], (*uvs)[f][1], (*uvs)[f][2]) <= 0.0)
                ++finalBad;
        }
        return initialBad > finalBad ? (initialBad - finalBad) : 0;
    }

    enum class QVertexKind {
        MeshVertex = 0,
        EdgePoint = 1,
        FaceInterior = 2
    };

    struct QVertex {
        QVertexKind kind = QVertexKind::FaceInterior;
        size_t owner = 0; // vertexId, canonicalCorner, or faceId
        long long ci = 0;
        long long cj = 0;
        Vector3 position;
        Vector2 uv;
    };

    struct TriQVert {
        size_t qv = 0;
        long long i = 0;
        long long j = 0;
        double o[3] = { 0.0, 0.0, 0.0 };
        int cornerLocal = -1;
        int edgeLocal = -1;
    };

    struct GridHalfEdge {
        size_t origin = 0;
        size_t target = 0;
        size_t startFace = 0;
        size_t endFace = 0;
        int startDir = 0;
        int endDir = 0;
        double startAngle = 0.0;
        double arriveAngle = 0.0;
    };

    inline bool isCloseInt(double value, long long* intOut, double tol = 1e-5)
    {
        const double rounded = std::round(value);
        if (std::fabs(value - rounded) <= tol) {
            *intOut = std::llround(rounded);
            return true;
        }
        return false;
    }

    inline double vectorAngleInWedge(const Vector2& refEdge, const Vector2& vec)
    {
        const double c = refEdge.x() * vec.y() - refEdge.y() * vec.x();
        const double d = refEdge.x() * vec.x() + refEdge.y() * vec.y();
        double a = std::atan2(c, d);
        if (a < 0.0)
            a += 2.0 * kPi;
        return a;
    }

    bool computeGridVerticesAndWedges(const SurfaceMesh& mesh,
        const std::vector<Vector3>& positions,
        std::vector<std::vector<Vector2>>* uvsPtr,
        const std::vector<EdgeTransform>& transforms,
        const std::vector<char>& faceValid,
        std::vector<QVertex>* qVerts,
        std::vector<std::vector<TriQVert>>* triQVerts,
        std::vector<size_t>* vertexToQVert,
        std::vector<std::map<std::pair<long long, long long>, size_t>>* edgeToQVert)
    {
        auto& uvs = *uvsPtr;
        const size_t faceCount = mesh.faceCount();
        const size_t vertexCount = mesh.vertexCount();
        const size_t cornerCount = mesh.cornerCount();

        qVerts->clear();
        triQVerts->assign(faceCount, {});
        vertexToQVert->assign(vertexCount, noIndex);
        edgeToQVert->assign(cornerCount, {});
        std::vector<std::set<std::pair<long long, long long>>> faceClaimedPoints(faceCount);

        // 1. Mesh vertices whose valid incident corners sit at integer lattice points.
        // Snap near-integer corner UVs to exact integers when doing so keeps all
        // incident valid faces positively oriented.
        for (size_t v = 0; v < vertexCount; ++v) {
            const auto& fan = mesh.cornersAroundVertex(v);
            if (fan.empty())
                continue;
            bool anyValid = false;
            bool allInt = true;
            long long repI = 0, repJ = 0;
            Vector2 repUv;
            for (size_t c : fan) {
                const size_t f = mesh.cornerFace(c);
                if (!faceValid[f])
                    continue;
                anyValid = true;
                long long ci = 0, cj = 0;
                const Vector2& cuv = uvs[f][c % 3];
                if (!isCloseInt(cuv.x(), &ci, 1e-4) || !isCloseInt(cuv.y(), &cj, 1e-4)) {
                    allInt = false;
                    break;
                }
                if (repUv.x() == 0.0 && repUv.y() == 0.0 && SurfaceMesh::npos == (*vertexToQVert)[v]) {
                    repI = ci;
                    repJ = cj;
                    repUv = Vector2(static_cast<double>(ci), static_cast<double>(cj));
                }
            }
            if (!anyValid || !allInt)
                continue;

            bool snapSafe = true;
            for (size_t c : fan) {
                const size_t f = mesh.cornerFace(c);
                if (!faceValid[f])
                    continue;
                const int local = static_cast<int>(c % 3);
                long long ci = 0, cj = 0;
                isCloseInt(uvs[f][local].x(), &ci, 1e-4);
                isCloseInt(uvs[f][local].y(), &cj, 1e-4);
                std::array<Vector2, 3> tri = { uvs[f][0], uvs[f][1], uvs[f][2] };
                tri[local] = Vector2(static_cast<double>(ci), static_cast<double>(cj));
                if (orient2d(tri[0], tri[1], tri[2]) <= 0.0) {
                    snapSafe = false;
                    break;
                }
            }
            if (snapSafe) {
                for (size_t c : fan) {
                    const size_t f = mesh.cornerFace(c);
                    if (!faceValid[f])
                        continue;
                    const int local = static_cast<int>(c % 3);
                    long long ci = 0, cj = 0;
                    isCloseInt(uvs[f][local].x(), &ci, 1e-4);
                    isCloseInt(uvs[f][local].y(), &cj, 1e-4);
                    uvs[f][local] = Vector2(static_cast<double>(ci), static_cast<double>(cj));
                }
            }

            const size_t qv = qVerts->size();
            qVerts->push_back({ QVertexKind::MeshVertex, v, repI, repJ, positions[v], repUv });
            (*vertexToQVert)[v] = qv;

            for (size_t c : fan) {
                const size_t f = mesh.cornerFace(c);
                if (!faceValid[f])
                    continue;
                const int local = static_cast<int>(c % 3);
                long long ci = 0, cj = 0;
                isCloseInt(uvs[f][local].x(), &ci, 1e-4);
                isCloseInt(uvs[f][local].y(), &cj, 1e-4);
                faceClaimedPoints[f].insert({ ci, cj });
                TriQVert item;
                item.qv = qv;
                item.i = ci;
                item.j = cj;
                item.o[local] = 1.0;
                item.cornerLocal = local;
                (*triQVerts)[f].push_back(item);
            }
        }

        // 2. Interior points on undirected mesh edges using consistent segment tolerance
        for (size_t c = 0; c < cornerCount; ++c) {
            const size_t oc = mesh.oppositeCorner(c);
            if (oc != SurfaceMesh::npos && oc < c)
                continue;
            const size_t f = mesh.cornerFace(c);
            const size_t g = (SurfaceMesh::npos != oc) ? mesh.cornerFace(oc) : noIndex;
            const bool fOk = faceValid[f];
            const bool gOk = (noIndex != g) && faceValid[g];
            if (!fOk && !gOk)
                continue;

            const size_t canonCorner = fOk ? c : oc;
            const size_t cf = mesh.cornerFace(canonCorner);
            const int l0 = static_cast<int>(canonCorner % 3);
            const int l1 = (l0 + 1) % 3;
            const int l2 = (l0 + 2) % 3;
            const Vector2& a0 = uvs[cf][l0];
            const Vector2& a1 = uvs[cf][l1];
            const double minU = std::min(a0.x(), a1.x());
            const double maxU = std::max(a0.x(), a1.x());
            const double minV = std::min(a0.y(), a1.y());
            const double maxV = std::max(a0.y(), a1.y());
            if (maxU - minU > 1e5 || maxV - minV > 1e5)
                continue;

            const Vector2 edgeVec = a1 - a0;
            const double edgeLen2 = edgeVec.lengthSquared();
            if (edgeLen2 <= 1e-24)
                continue;
            const double edgeLen = std::sqrt(edgeLen2);

            const long long iMin = static_cast<long long>(std::ceil(minU - 1e-5));
            const long long iMax = static_cast<long long>(std::floor(maxU + 1e-5));
            const long long jMin = static_cast<long long>(std::ceil(minV - 1e-5));
            const long long jMax = static_cast<long long>(std::floor(maxV + 1e-5));

            for (long long i = iMin; i <= iMax; ++i) {
                for (long long j = jMin; j <= jMax; ++j) {
                    if (faceClaimedPoints[cf].count({ i, j }))
                        continue;
                    const Vector2 q(static_cast<double>(i), static_cast<double>(j));
                    const double perp = std::fabs(orient2d(a0, a1, q)) / edgeLen;
                    if (perp > 1e-5)
                        continue;
                    const double t = Vector2::dotProduct(q - a0, edgeVec) / edgeLen2;
                    if (t <= 1e-6 || t >= 1.0 - 1e-6)
                        continue;

                    const size_t opp = mesh.oppositeCorner(canonCorner);
                    long long gi = 0, gj = 0;
                    size_t og = noIndex;
                    bool hasOppValid = false;
                    if (SurfaceMesh::npos != opp) {
                        og = mesh.cornerFace(opp);
                        if (faceValid[og] && transforms[opp].valid) {
                            applyIntTransform(transforms[opp].r, transforms[opp].tx, transforms[opp].ty,
                                i, j, gi, gj);
                            if (faceClaimedPoints[og].count({ gi, gj }))
                                continue;
                            hasOppValid = true;
                        }
                    }

                    const size_t qv = qVerts->size();
                    const Vector3& p0 = positions[mesh.cornerVertex(canonCorner)];
                    const Vector3& p1 = positions[mesh.cornerVertex(mesh.nextCorner(canonCorner))];
                    qVerts->push_back({ QVertexKind::EdgePoint, canonCorner, i, j, p0 * (1.0 - t) + p1 * t, q });
                    (*edgeToQVert)[canonCorner][{ i, j }] = qv;
                    faceClaimedPoints[cf].insert({ i, j });

                    TriQVert fItem;
                    fItem.qv = qv;
                    fItem.i = i;
                    fItem.j = j;
                    fItem.o[l0] = 1.0 - t;
                    fItem.o[l1] = t;
                    fItem.o[l2] = 0.0;
                    fItem.edgeLocal = l0;
                    (*triQVerts)[cf].push_back(fItem);

                    if (hasOppValid) {
                        const int ol0 = static_cast<int>(opp % 3);
                        const int ol1 = (ol0 + 1) % 3;
                        const int ol2 = (ol0 + 2) % 3;
                        (*edgeToQVert)[opp][{ gi, gj }] = qv;
                        faceClaimedPoints[og].insert({ gi, gj });
                        TriQVert gItem;
                        gItem.qv = qv;
                        gItem.i = gi;
                        gItem.j = gj;
                        gItem.o[ol0] = t;
                        gItem.o[ol1] = 1.0 - t;
                        gItem.o[ol2] = 0.0;
                        gItem.edgeLocal = ol0;
                        (*triQVerts)[og].push_back(gItem);
                    }
                }
            }
        }

        // 3. Strictly interior lattice points inside each valid triangle
        for (size_t f = 0; f < faceCount; ++f) {
            if (!faceValid[f])
                continue;
            const Vector2& p0 = uvs[f][0];
            const Vector2& p1 = uvs[f][1];
            const Vector2& p2 = uvs[f][2];
            const double minU = std::min({ p0.x(), p1.x(), p2.x() });
            const double maxU = std::max({ p0.x(), p1.x(), p2.x() });
            const double minV = std::min({ p0.y(), p1.y(), p2.y() });
            const double maxV = std::max({ p0.y(), p1.y(), p2.y() });
            if (maxU - minU > 1e5 || maxV - minV > 1e5)
                continue;

            const long long iMin = static_cast<long long>(std::ceil(minU));
            const long long iMax = static_cast<long long>(std::floor(maxU));
            const long long jMin = static_cast<long long>(std::ceil(minV));
            const long long jMax = static_cast<long long>(std::floor(maxV));
            for (long long i = iMin; i <= iMax; ++i) {
                for (long long j = jMin; j <= jMax; ++j) {
                    if (faceClaimedPoints[f].count({ i, j }))
                        continue;
                    const Vector2 q(static_cast<double>(i), static_cast<double>(j));
                    const double o0 = orient2d(p1, p2, q);
                    if (o0 <= 0.0)
                        continue;
                    const double o1 = orient2d(p2, p0, q);
                    if (o1 <= 0.0)
                        continue;
                    const double o2 = orient2d(p0, p1, q);
                    if (o2 <= 0.0)
                        continue;
                    const double invSum = 1.0 / (o0 + o1 + o2);
                    const Vector3 pos = (o0 * positions[mesh.cornerVertex(3 * f)]
                                            + o1 * positions[mesh.cornerVertex(3 * f + 1)]
                                            + o2 * positions[mesh.cornerVertex(3 * f + 2)])
                        * invSum;
                    const size_t qv = qVerts->size();
                    qVerts->push_back({ QVertexKind::FaceInterior, f, i, j, pos, q });
                    TriQVert item;
                    item.qv = qv;
                    item.i = i;
                    item.j = j;
                    item.o[0] = o0 * invSum;
                    item.o[1] = o1 * invSum;
                    item.o[2] = o2 * invSum;
                    (*triQVerts)[f].push_back(item);
                }
            }
        }
        return !qVerts->empty();
    }

    size_t findQVertInFace(const std::vector<TriQVert>& list, long long i, long long j)
    {
        for (const auto& item : list)
            if (item.i == i && item.j == j)
                return item.qv;
        return noIndex;
    }

    struct WedgeAngles {
        std::unordered_map<size_t, std::pair<double, double>> cornerSpan;
        std::vector<std::pair<double, double>> gapIntervals;
        double totalAngle = 2.0 * kPi;
        bool hasBoundaryGap = false;
    };

    WedgeAngles buildVertexWedgeMap(const SurfaceMesh& mesh,
        const std::vector<std::vector<Vector2>>& uvs,
        const std::vector<char>& faceValid,
        const QVertex& qv)
    {
        WedgeAngles w;
        if (qv.kind == QVertexKind::FaceInterior) {
            w.cornerSpan[qv.owner] = { 0.0, 2.0 * kPi };
            w.totalAngle = 2.0 * kPi;
            return w;
        }
        if (qv.kind == QVertexKind::EdgePoint) {
            const size_t c = qv.owner;
            const size_t f = mesh.cornerFace(c);
            w.cornerSpan[f] = { 0.0, kPi };
            const size_t oc = mesh.oppositeCorner(c);
            if (SurfaceMesh::npos != oc && faceValid[mesh.cornerFace(oc)]) {
                w.cornerSpan[mesh.cornerFace(oc)] = { kPi, 2.0 * kPi };
            } else {
                w.gapIntervals.push_back({ kPi, 2.0 * kPi });
                w.hasBoundaryGap = true;
            }
            w.totalAngle = 2.0 * kPi;
            return w;
        }

        const size_t v = qv.owner;
        const auto& fan = mesh.cornersAroundVertex(v);
        if (fan.empty())
            return w;

        size_t startCorner = fan.front();
        bool foundBoundary = false;
        {
            size_t cur = startCorner;
            for (size_t s = 0; s < fan.size() + 2; ++s) {
                const size_t oc = mesh.oppositeCorner(cur);
                if (SurfaceMesh::npos == oc) {
                    startCorner = cur;
                    foundBoundary = true;
                    break;
                }
                cur = mesh.nextCorner(oc);
                if (cur == fan.front())
                    break;
            }
        }
        if (foundBoundary)
            w.hasBoundaryGap = true;

        double accAngle = 0.0;
        size_t cur = startCorner;
        for (size_t step = 0; step < fan.size() + 2; ++step) {
            const size_t f = mesh.cornerFace(cur);
            const Vector2& o = uvs[f][cur % 3];
            const Vector2 outE = uvs[f][mesh.nextCorner(cur) % 3] - o;
            const Vector2 inE = uvs[f][mesh.previousCorner(cur) % 3] - o;
            double delta = vectorAngleInWedge(outE, inE);
            if (!(delta > 0.0) || delta >= kPi)
                delta = kPi * 0.333333;
            if (faceValid[f]) {
                w.cornerSpan[f] = { accAngle, accAngle + delta };
            } else {
                w.gapIntervals.push_back({ accAngle, accAngle + delta });
            }
            accAngle += delta;

            const size_t prevEdge = mesh.previousCorner(cur);
            const size_t nextCornerCCW = mesh.oppositeCorner(prevEdge);
            if (SurfaceMesh::npos == nextCornerCCW) {
                w.hasBoundaryGap = true;
                break;
            }
            cur = nextCornerCCW;
            if (cur == startCorner)
                break;
        }
        w.totalAngle = std::max(1e-6, accAngle);
        return w;
    }

    double directionAngleAtQVert(const SurfaceMesh& mesh,
        const std::vector<std::vector<Vector2>>& uvs,
        const std::vector<char>& faceValid,
        const QVertex& qv,
        const WedgeAngles& w,
        size_t face,
        int dir,
        bool isArrival)
    {
        const Vector2 dv(static_cast<double>(kDirDx[dir]), static_cast<double>(kDirDy[dir]));
        if (qv.kind == QVertexKind::FaceInterior) {
            double ang = vectorAngleInWedge(Vector2(1.0, 0.0), dv);
            if (isArrival && ang < 1e-7)
                ang += 2.0 * kPi;
            return ang;
        }
        if (qv.kind == QVertexKind::EdgePoint) {
            const size_t canon = qv.owner;
            const size_t cf = mesh.cornerFace(canon);
            const int l0 = static_cast<int>(canon % 3);
            const Vector2 edgeVec = (uvs[cf][(l0 + 1) % 3] - uvs[cf][l0]).normalized();
            if (face == cf) {
                double ang = vectorAngleInWedge(edgeVec, dv);
                if (ang > 1.5 * kPi)
                    ang = 0.0;
                else if (ang > kPi)
                    ang = kPi;
                if (isArrival && ang < 1e-6) {
                    const size_t oc = mesh.oppositeCorner(canon);
                    if (SurfaceMesh::npos != oc && faceValid[mesh.cornerFace(oc)])
                        return 2.0 * kPi;
                }
                return ang;
            }
            const size_t oc = mesh.oppositeCorner(canon);
            const size_t gf = mesh.cornerFace(oc);
            const int gl0 = static_cast<int>(oc % 3);
            const Vector2 gEdge = (uvs[gf][(gl0 + 1) % 3] - uvs[gf][gl0]).normalized();
            double ang = vectorAngleInWedge(gEdge, dv);
            if (ang > 1.5 * kPi)
                ang = 0.0;
            else if (ang > kPi)
                ang = kPi;
            double total = kPi + ang;
            if (!isArrival && total >= 2.0 * kPi - 1e-6)
                total = 0.0;
            return total;
        }

        const auto it = w.cornerSpan.find(face);
        if (it == w.cornerSpan.end())
            return 0.0;
        const size_t v = qv.owner;
        size_t cornerAtV = 3 * face;
        for (int k = 0; k < 3; ++k) {
            if (mesh.cornerVertex(3 * face + k) == v) {
                cornerAtV = 3 * face + k;
                break;
            }
        }
        const Vector2& o = uvs[face][cornerAtV % 3];
        const Vector2 outE = (uvs[face][mesh.nextCorner(cornerAtV) % 3] - o).normalized();
        double local = vectorAngleInWedge(outE, dv);
        const double span = it->second.second - it->second.first;
        if (local > 2.0 * kPi - 1e-5)
            local = 0.0;
        else if (local > span)
            local = (local - span < 2.0 * kPi - local) ? span : 0.0;
        double ang = it->second.first + local;
        if (!w.hasBoundaryGap) {
            if (isArrival && ang <= 1e-6)
                ang += w.totalAngle;
            else if (!isArrival && ang >= w.totalAngle - 1e-6)
                ang -= w.totalAngle;
        }
        return ang;
    }

} // namespace

bool extractQuadMeshQEx(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles,
    const std::vector<std::vector<Vector2>>& triangleUvs,
    QExResult* result)
{
    if (nullptr == result || vertices.empty() || triangles.empty()
        || triangleUvs.size() != triangles.size())
        return false;

    *result = QExResult();
    SurfaceMesh mesh(vertices, triangles);
    if (mesh.faceCount() != triangles.size())
        return false;

    std::vector<std::vector<Vector2>> uvs = triangleUvs;
    size_t initInvalidTransforms = 0;
    std::vector<EdgeTransform> workingTransforms = computeEdgeTransforms(mesh, uvs, &initInvalidTransforms);
    result->unfoldedTriangles = unfoldChartFoldovers(mesh, workingTransforms, &uvs);
    const std::vector<EdgeTransform> transforms = (result->unfoldedTriangles > 0)
        ? computeEdgeTransforms(mesh, uvs, &result->invalidTransforms)
        : workingTransforms;
    if (0 == result->unfoldedTriangles)
        result->invalidTransforms = initInvalidTransforms;

    const size_t faceCount = mesh.faceCount();
    std::vector<char> faceValid(faceCount, 0);
    for (size_t f = 0; f < faceCount; ++f) {
        if (orient2d(uvs[f][0], uvs[f][1], uvs[f][2]) > 0.0) {
            faceValid[f] = 1;
            ++result->validTriangles;
        } else {
            ++result->invalidTriangles;
        }
    }
    if (0 == result->validTriangles)
        return false;

    std::vector<QVertex> qVerts;
    std::vector<std::vector<TriQVert>> triQVerts;
    std::vector<size_t> vertexToQVert;
    std::vector<std::map<std::pair<long long, long long>, size_t>> edgeToQVert;
    if (!computeGridVerticesAndWedges(mesh, vertices, &uvs, transforms, faceValid,
            &qVerts, &triQVerts, &vertexToQVert, &edgeToQVert))
        return false;

    std::vector<GridHalfEdge> halfEdges;
    halfEdges.reserve(4 * qVerts.size());

    auto traceFrom = [&](size_t startFace, const TriQVert& item, int startDir) {
        const Vector2 dirStart(static_cast<double>(kDirDx[startDir]), static_cast<double>(kDirDy[startDir]));

        // Check whether startDir enters startFace (with edge-collinear canonical ownership)
        if (item.cornerLocal >= 0) {
            const int k = item.cornerLocal;
            const Vector2& pk = uvs[startFace][k];
            const Vector2 outV = uvs[startFace][(k + 1) % 3] - pk;
            const Vector2 toPrev = uvs[startFace][(k + 2) % 3] - pk;
            const double outLen = outV.length();
            const double prevLen = toPrev.length();
            const double cOut = outV.x() * dirStart.y() - outV.y() * dirStart.x();
            const double cIn = dirStart.x() * toPrev.y() - dirStart.y() * toPrev.x();
            if (cOut < -1e-7 * outLen || cIn < -1e-7 * prevLen)
                return;
            if (std::fabs(cIn) <= 1e-7 * prevLen) {
                const size_t prevC = mesh.previousCorner(3 * startFace + k);
                const size_t oc = mesh.oppositeCorner(prevC);
                if (SurfaceMesh::npos != oc && faceValid[mesh.cornerFace(oc)] && transforms[oc].valid)
                    return;
            }
        } else if (item.edgeLocal >= 0) {
            const int l = item.edgeLocal;
            const Vector2 edgeV = uvs[startFace][(l + 1) % 3] - uvs[startFace][l];
            const double eLen = edgeV.length();
            const double cross = edgeV.x() * dirStart.y() - edgeV.y() * dirStart.x();
            if (cross < -1e-7 * eLen)
                return;
            if (std::fabs(cross) <= 1e-7 * eLen && Vector2::dotProduct(edgeV, dirStart) < 0.0) {
                const size_t ec = 3 * startFace + l;
                const size_t oc = mesh.oppositeCorner(ec);
                if (SurfaceMesh::npos != oc && faceValid[mesh.cornerFace(oc)] && transforms[oc].valid)
                    return;
            }
        }

        size_t curF = startFace;
        long long ci0 = item.i, cj0 = item.j;
        long long ci1 = item.i + kDirDx[startDir], cj1 = item.j + kDirDy[startDir];
        int curD = startDir;
        double progress = 0.0;

        for (int step = 0; step < 256; ++step) {
            const size_t qEnd = findQVertInFace(triQVerts[curF], ci1, cj1);
            if (noIndex != qEnd && qEnd != item.qv) {
                halfEdges.push_back({ item.qv, qEnd, startFace, curF, startDir, (curD + 2) % 4, 0.0, 0.0 });
                return;
            }

            const Vector2 segA(static_cast<double>(ci0), static_cast<double>(cj0));
            const Vector2 segB(static_cast<double>(ci1), static_cast<double>(cj1));
            const Vector2 dir2 = segB - segA;
            const double segLen2 = dir2.lengthSquared();
            const double segLen = std::sqrt(segLen2);

            size_t exitCorner = noIndex;
            int hitVertexLocal = -1;
            double bestT = 1e100;
            for (int l = 0; l < 3; ++l) {
                const size_t ec = 3 * curF + l;
                const Vector2& pa = uvs[curF][l];
                const Vector2& pb = uvs[curF][(l + 1) % 3];
                const Vector2 edge2 = pb - pa;
                const double edgeLen = edge2.length();
                if (edgeLen <= 1e-12)
                    continue;
                const double denom = dir2.x() * edge2.y() - dir2.y() * edge2.x();
                if (denom > 1e-10 * segLen * edgeLen) {
                    const Vector2 diff = pa - segA;
                    const double tHit = (diff.x() * edge2.y() - diff.y() * edge2.x()) / denom;
                    const double uEdge = (diff.x() * dir2.y() - diff.y() * dir2.x()) / denom;
                    if (tHit >= progress - 1e-7 && tHit <= 1.0 + 1e-7
                        && uEdge >= -1e-6 && uEdge <= 1.0 + 1e-6 && tHit < bestT) {
                        bestT = tHit;
                        exitCorner = ec;
                        if (uEdge <= 1e-5)
                            hitVertexLocal = l;
                        else if (uEdge >= 1.0 - 1e-5)
                            hitVertexLocal = (l + 1) % 3;
                        else
                            hitVertexLocal = -1;
                    }
                } else if (std::fabs(denom) <= 1e-10 * segLen * edgeLen
                    && std::fabs(orient2d(pa, pb, segA)) / edgeLen <= 1e-6
                    && Vector2::dotProduct(dir2, edge2) > 0.0) {
                    const double tVertex = Vector2::dotProduct(pb - segA, dir2) / segLen2;
                    if (tVertex >= progress - 1e-7 && tVertex <= 1.0 + 1e-7 && tVertex < bestT) {
                        bestT = tVertex;
                        exitCorner = ec;
                        hitVertexLocal = (l + 1) % 3;
                    }
                }
            }

            if (noIndex == exitCorner) {
                const double o0 = orient2d(uvs[curF][1], uvs[curF][2], segB);
                const double o1 = orient2d(uvs[curF][2], uvs[curF][0], segB);
                const double o2 = orient2d(uvs[curF][0], uvs[curF][1], segB);
                if (o0 >= -1e-6 && o1 >= -1e-6 && o2 >= -1e-6)
                    ++result->dropNoQEnd;
                else
                    ++result->dropNoExit;
                return;
            }

            if (hitVertexLocal >= 0) {
                // Pivot cleanly across the 1-ring fan of vertex hitVertexLocal
                const size_t hitCorner = 3 * curF + static_cast<size_t>(hitVertexLocal);
                const size_t vHit = mesh.cornerVertex(hitCorner);
                const auto& fan = mesh.cornersAroundVertex(vHit);
                std::unordered_map<size_t, EdgeTransform> fanTrans;
                fanTrans[curF] = { 0, 0, 0, true };
                std::vector<size_t> qFaces;
                qFaces.push_back(curF);
                bool pivoted = false;
                for (size_t qi = 0; qi < qFaces.size(); ++qi) {
                    const size_t fBase = qFaces[qi];
                    const EdgeTransform& fT = fanTrans[fBase];
                    size_t cornerAtV = noIndex;
                    for (int k = 0; k < 3; ++k) {
                        if (mesh.cornerVertex(3 * fBase + k) == vHit) {
                            cornerAtV = 3 * fBase + k;
                            break;
                        }
                    }
                    if (noIndex == cornerAtV)
                        continue;

                    if (fBase != curF && faceValid[fBase]) {
                        long long fi0 = 0, fj0 = 0, fi1 = 0, fj1 = 0;
                        applyIntTransform(fT.r, fT.tx, fT.ty, ci0, cj0, fi0, fj0);
                        applyIntTransform(fT.r, fT.tx, fT.ty, ci1, cj1, fi1, fj1);
                        const size_t candEnd = findQVertInFace(triQVerts[fBase], fi1, fj1);
                        if (noIndex != candEnd && candEnd != item.qv) {
                            const int fd = (curD + 4 - fT.r) % 4;
                            halfEdges.push_back({ item.qv, candEnd, startFace, fBase, startDir, (fd + 2) % 4, 0.0, 0.0 });
                            return;
                        }
                        const int lk = static_cast<int>(cornerAtV % 3);
                        const Vector2& pk = uvs[fBase][lk];
                        const Vector2 outV = uvs[fBase][(lk + 1) % 3] - pk;
                        const Vector2 toPrev = uvs[fBase][(lk + 2) % 3] - pk;
                        const Vector2 dLocal(static_cast<double>(fi1 - fi0), static_cast<double>(fj1 - fj0));
                        if ((outV.x() * dLocal.y() - outV.y() * dLocal.x()) >= -1e-6 * outV.length()
                            && (dLocal.x() * toPrev.y() - dLocal.y() * toPrev.x()) >= -1e-6 * toPrev.length()) {
                            // Verify opposite edge advances progress past bestT
                            const Vector2& oa = uvs[fBase][(lk + 1) % 3];
                            const Vector2& ob = uvs[fBase][(lk + 2) % 3];
                            const Vector2 oEdge = ob - oa;
                            const double od = dLocal.x() * oEdge.y() - dLocal.y() * oEdge.x();
                            if (od > 1e-10 * dLocal.length() * oEdge.length()) {
                                const double tOpp = ((oa.x() - static_cast<double>(fi0)) * oEdge.y()
                                                        - (oa.y() - static_cast<double>(fj0)) * oEdge.x())
                                    / od;
                                if (tOpp > bestT + 1e-6) {
                                    ci0 = fi0;
                                    cj0 = fj0;
                                    ci1 = fi1;
                                    cj1 = fj1;
                                    curD = (curD + 4 - fT.r) % 4;
                                    progress = std::max(progress, bestT);
                                    curF = fBase;
                                    pivoted = true;
                                    break;
                                }
                            }
                        }
                    }

                    // Expand across the two incident edges of vHit in fBase
                    for (size_t ec : { cornerAtV, mesh.previousCorner(cornerAtV) }) {
                        const size_t oc = mesh.oppositeCorner(ec);
                        if (SurfaceMesh::npos == oc)
                            continue;
                        const size_t nf = mesh.cornerFace(oc);
                        if (!faceValid[nf] || !transforms[oc].valid || fanTrans.count(nf))
                            continue;
                        fanTrans[nf] = composeTransform(transforms[oc], fT);
                        if (fanTrans.size() <= fan.size() + 2)
                            qFaces.push_back(nf);
                    }
                }
                if (pivoted)
                    continue;
                // Fallback: step directly across exitCorner
            }

            const size_t oc = mesh.oppositeCorner(exitCorner);
            if (SurfaceMesh::npos == oc)
                return;
            const size_t nextF = mesh.cornerFace(oc);
            if (!faceValid[nextF]) {
                ++result->dropInvalidFace;
                return;
            }
            if (!transforms[oc].valid) {
                ++result->dropInvalidTransform;
                return;
            }

            long long ni0 = 0, nj0 = 0, ni1 = 0, nj1 = 0;
            applyIntTransform(transforms[oc].r, transforms[oc].tx, transforms[oc].ty, ci0, cj0, ni0, nj0);
            applyIntTransform(transforms[oc].r, transforms[oc].tx, transforms[oc].ty, ci1, cj1, ni1, nj1);
            ci0 = ni0;
            cj0 = nj0;
            ci1 = ni1;
            cj1 = nj1;
            curD = (curD + 4 - transforms[oc].r) % 4;
            progress = std::max(progress, bestT);
            curF = nextF;
        }
    };

    for (size_t f = 0; f < faceCount; ++f) {
        if (!faceValid[f])
            continue;
        for (const auto& item : triQVerts[f])
            for (int d = 0; d < 4; ++d)
                traceFrom(f, item, d);
    }

    if (halfEdges.empty())
        return false;

    // Deduplicate identical directed half-edges (origin, target) strictly once
    {
        std::vector<GridHalfEdge> uniqueHes;
        uniqueHes.reserve(halfEdges.size());
        std::set<std::pair<size_t, size_t>> seenDirected;
        for (const auto& he : halfEdges) {
            if (seenDirected.insert({ he.origin, he.target }).second)
                uniqueHes.push_back(he);
        }
        halfEdges.swap(uniqueHes);
    }
    result->halfEdges = halfEdges.size();

    // Build CCW ordered outgoing fans around every QVertex and compute arrival angles
    std::vector<WedgeAngles> vertexWedges(qVerts.size());
    std::vector<std::vector<std::pair<double, size_t>>> outgoing(qVerts.size());
    for (size_t qv = 0; qv < qVerts.size(); ++qv)
        vertexWedges[qv] = buildVertexWedgeMap(mesh, uvs, faceValid, qVerts[qv]);

    for (size_t h = 0; h < halfEdges.size(); ++h) {
        auto& he = halfEdges[h];
        he.startAngle = directionAngleAtQVert(mesh, uvs, faceValid, qVerts[he.origin],
            vertexWedges[he.origin], he.startFace, he.startDir, false);
        he.arriveAngle = directionAngleAtQVert(mesh, uvs, faceValid, qVerts[he.target],
            vertexWedges[he.target], he.endFace, he.endDir, true);
        outgoing[he.origin].push_back({ he.startAngle, h });
    }
    for (auto& list : outgoing) {
        std::sort(list.begin(), list.end(),
            [](const std::pair<double, size_t>& a, const std::pair<double, size_t>& b) {
                return a.first < b.first;
            });
    }

    auto crossesGap = [](const WedgeAngles& w, double low, double high) {
        for (const auto& gap : w.gapIntervals) {
            if (gap.first < high - 1e-5 && gap.second > low + 1e-5)
                return true;
        }
        return false;
    };

    auto nextHalfEdge = [&](size_t h) -> size_t {
        const auto& he = halfEdges[h];
        const auto& w = vertexWedges[he.target];
        const auto& list = outgoing[he.target];
        if (list.empty())
            return noIndex;
        const double arr = he.arriveAngle;
        size_t bestIdx = noIndex;
        for (size_t i = 0; i < list.size(); ++i) {
            if (list[i].first < arr - 1e-5)
                bestIdx = i;
        }
        double cwTurn = 0.0;
        if (noIndex != bestIdx) {
            const double candAng = list[bestIdx].first;
            if (crossesGap(w, candAng, arr))
                return noIndex;
            cwTurn = arr - candAng;
        } else {
            if (w.hasBoundaryGap)
                return noIndex;
            bestIdx = list.size() - 1;
            const double candAng = list[bestIdx].first;
            if (candAng <= arr + 1e-5)
                return noIndex;
            if (crossesGap(w, 0.0, arr) || crossesGap(w, candAng, w.totalAngle))
                return noIndex;
            cwTurn = arr + (w.totalAngle - candAng);
        }
        if (cwTurn <= 1e-5 || cwTurn >= kPi * 1.1)
            return noIndex;
        return list[bestIdx].second;
    };

    std::vector<char> visited(halfEdges.size(), 0);
    for (size_t h0 = 0; h0 < halfEdges.size(); ++h0) {
        if (visited[h0])
            continue;
        std::vector<size_t> loopVerts;
        size_t cur = h0;
        bool closed = false;
        for (int step = 0; step < 6; ++step) {
            if (noIndex == cur || visited[cur])
                break;
            visited[cur] = 1;
            loopVerts.push_back(halfEdges[cur].origin);
            cur = nextHalfEdge(cur);
            if (cur == h0) {
                closed = true;
                break;
            }
        }
        if (!closed || loopVerts.size() < 3 || loopVerts.size() > 5) {
            ++result->skippedLoops;
            continue;
        }
        bool uniqueVerts = true;
        for (size_t a = 0; a < loopVerts.size() && uniqueVerts; ++a)
            for (size_t b = a + 1; b < loopVerts.size(); ++b)
                if (loopVerts[a] == loopVerts[b]) {
                    uniqueVerts = false;
                    break;
                }
        if (!uniqueVerts) {
            ++result->skippedLoops;
            continue;
        }
        result->polygons.push_back(std::move(loopVerts));
    }

    if (result->polygons.empty())
        return false;

    result->vertices.reserve(qVerts.size());
    result->vertexUvs.reserve(qVerts.size());
    for (const auto& qv : qVerts) {
        result->vertices.push_back(qv.position);
        result->vertexUvs.push_back(qv.uv);
    }
    return true;
}

} // namespace AutoRemesher
