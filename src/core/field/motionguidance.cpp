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
#include <AutoRemesher/MotionGuidance>
#include <AutoRemesher/SurfaceMesh>
#include <Eigen/Core>
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <numbers>
#include <queue>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace AutoRemesher {
namespace {

    struct TangentBasis {
        Vector3 u;
        Vector3 v;
        Vector3 n;
    };

    Vector3 unitOr(const Vector3& v, const Vector3& fallback)
    {
        return v.lengthSquared() <= 1e-24 ? fallback.normalized() : v.normalized();
    }

    TangentBasis faceTangentBasis(const Vector3& nIn, const Vector3& edge0)
    {
        const Vector3 n = unitOr(nIn, Vector3(0, 0, 1));
        Vector3 u = edge0 - Vector3::dotProduct(edge0, n) * n;
        if (u.lengthSquared() <= 1e-24) {
            const Vector3 cand = std::fabs(n.x()) < 0.9 ? Vector3(1, 0, 0) : Vector3(0, 1, 0);
            u = cand - Vector3::dotProduct(cand, n) * n;
        }
        u = unitOr(u, Vector3(1, 0, 0));
        return { u, Vector3::crossProduct(n, u), n };
    }

    double tangentAngle(const Vector3& vec, const TangentBasis& basis)
    {
        return std::atan2(Vector3::dotProduct(vec, basis.v), Vector3::dotProduct(vec, basis.u));
    }

    void accumulateTensor(std::array<double, 6>* tensor, const Vector3& edge, double dihedral)
    {
        const double len = edge.length();
        if (len <= 1e-12)
            return;
        const Vector3 d = edge / len;
        const double w = len * dihedral;
        (*tensor)[0] += w * d.x() * d.x();
        (*tensor)[1] += w * d.x() * d.y();
        (*tensor)[2] += w * d.y() * d.y();
        (*tensor)[3] += w * d.x() * d.z();
        (*tensor)[4] += w * d.y() * d.z();
        (*tensor)[5] += w * d.z() * d.z();
    }

    Eigen::Matrix2d projectTensor2x2(const std::array<double, 6>& t3, const TangentBasis& basis)
    {
        const auto mul = [&](const Vector3& p) {
            return Vector3(
                t3[0] * p.x() + t3[1] * p.y() + t3[3] * p.z(),
                t3[1] * p.x() + t3[2] * p.y() + t3[4] * p.z(),
                t3[3] * p.x() + t3[4] * p.y() + t3[5] * p.z());
        };
        const Vector3 pu = mul(basis.u);
        const Vector3 pv = mul(basis.v);
        Eigen::Matrix2d m;
        m(0, 0) = Vector3::dotProduct(basis.u, pu);
        m(0, 1) = Vector3::dotProduct(basis.u, pv);
        m(1, 0) = m(0, 1);
        m(1, 1) = Vector3::dotProduct(basis.v, pv);
        return m;
    }

    double p95Normalize(std::vector<double>* values)
    {
        std::vector<double> nonzero;
        nonzero.reserve(values->size());
        for (double x : *values) {
            if (x > 1e-18)
                nonzero.push_back(x);
        }
        if (nonzero.empty())
            return 0.0;
        const size_t idx = (nonzero.size() - 1) * 95 / 100;
        std::nth_element(nonzero.begin(), nonzero.begin() + idx, nonzero.end());
        const double scale = nonzero[idx];
        if (scale > 1e-18) {
            for (double& x : *values)
                x = std::clamp(x / scale, 0.0, 1.0);
        }
        return scale;
    }

    // Build 1-ring vertex adjacency and boundary mask from SurfaceMesh.
    void buildVertexAdjacency(const SurfaceMesh& mesh,
        std::vector<std::vector<size_t>>* neighbors,
        std::vector<char>* isBoundary)
    {
        const size_t vCount = mesh.vertexCount();
        neighbors->assign(vCount, {});
        isBoundary->assign(vCount, 0);
        for (size_t c = 0; c < mesh.cornerCount(); ++c) {
            const size_t a = mesh.cornerVertex(c);
            const size_t b = mesh.cornerVertex(mesh.nextCorner(c));
            (*neighbors)[a].push_back(b);
            (*neighbors)[b].push_back(a);
            if (mesh.oppositeCorner(c) == SurfaceMesh::npos) {
                (*isBoundary)[a] = 1;
                (*isBoundary)[b] = 1;
            }
        }
        for (size_t v = 0; v < vCount; ++v) {
            auto& ring = (*neighbors)[v];
            std::sort(ring.begin(), ring.end());
            ring.erase(std::unique(ring.begin(), ring.end()), ring.end());
        }
    }

    void computeMultiScaleWrinkleAndMacro(const SurfaceMesh& mesh,
        const std::vector<std::vector<size_t>>& neighbors,
        const std::vector<char>& isBoundary,
        const std::vector<TangentBasis>& bases,
        std::vector<double>* wrinkleStrength,
        std::vector<Vector3>* wrinkleDir,
        std::vector<double>* macroCertainty,
        std::vector<Vector3>* macroDir)
    {
        const size_t vCount = mesh.vertexCount();
        const size_t fCount = mesh.faceCount();
        wrinkleStrength->assign(fCount, 0.0);
        wrinkleDir->assign(fCount, Vector3(0, 0, 0));
        macroCertainty->assign(fCount, 0.0);
        macroDir->assign(fCount, Vector3(0, 0, 0));

        std::vector<Vector3> macroPos(vCount);
        for (size_t v = 0; v < vCount; ++v)
            macroPos[v] = mesh.position(v);

        std::vector<Vector3> nextPos(vCount);
        for (int pass = 0; pass < 6; ++pass) {
            for (size_t v = 0; v < vCount; ++v) {
                if (isBoundary[v] || neighbors[v].empty()) {
                    nextPos[v] = macroPos[v];
                    continue;
                }
                Vector3 avg(0, 0, 0);
                for (size_t u : neighbors[v])
                    avg += macroPos[u];
                avg /= static_cast<double>(neighbors[v].size());
                nextPos[v] = macroPos[v] * 0.5 + avg * 0.5;
            }
            macroPos.swap(nextPos);
        }

        std::vector<Vector3> macroFaceNormals(fCount);
        for (size_t f = 0; f < fCount; ++f) {
            const auto& tri = mesh.triangle(f);
            macroFaceNormals[f] = unitOr(
                Vector3::normal(macroPos[tri[0]], macroPos[tri[1]], macroPos[tri[2]]),
                bases[f].n);
        }

        std::vector<std::array<double, 6>> origTensor(vCount);
        std::vector<std::array<double, 6>> macroTensor(vCount);
        for (size_t v = 0; v < vCount; ++v) {
            origTensor[v].fill(0.0);
            macroTensor[v].fill(0.0);
        }

        for (size_t c = 0; c < mesh.cornerCount(); ++c) {
            const size_t opp = mesh.oppositeCorner(c);
            if (opp == SurfaceMesh::npos || opp < c)
                continue;
            const size_t va = mesh.cornerVertex(c);
            const size_t vb = mesh.cornerVertex(mesh.nextCorner(c));
            const double dihedral = mesh.normalAngle(c);
            const Vector3 edge = mesh.edgeVector(c);
            accumulateTensor(&origTensor[va], edge, dihedral);
            accumulateTensor(&origTensor[vb], edge, dihedral);

            const Vector3 mEdge = macroPos[vb] - macroPos[va];
            const size_t fa = mesh.cornerFace(c);
            const size_t fb = mesh.cornerFace(opp);
            double dot = Vector3::dotProduct(macroFaceNormals[fa], macroFaceNormals[fb]);
            dot = std::clamp(dot, -1.0, 1.0);
            double mDihedral = std::acos(dot);
            if (Vector3::dotProduct(Vector3::crossProduct(macroFaceNormals[fa], macroFaceNormals[fb]), mEdge) < 0.0)
                mDihedral = -mDihedral;
            accumulateTensor(&macroTensor[va], mEdge, mDihedral);
            accumulateTensor(&macroTensor[vb], mEdge, mDihedral);
        }

        for (size_t f = 0; f < fCount; ++f) {
            std::array<double, 6> totMacro {};
            std::array<double, 6> totRes {};
            for (size_t c = 3 * f; c < 3 * f + 3; ++c) {
                const size_t v = mesh.cornerVertex(c);
                for (size_t k = 0; k < 6; ++k) {
                    totMacro[k] += macroTensor[v][k];
                    totRes[k] += (origTensor[v][k] - macroTensor[v][k]);
                }
            }
            const Eigen::Matrix2d m2 = projectTensor2x2(totMacro, bases[f]);
            const double mDiff = m2(0, 0) - m2(1, 1);
            const double mTwice = 2.0 * m2(0, 1);
            const double mAniso = std::hypot(mDiff, mTwice);
            if (mAniso > 1e-18) {
                const double theta = 0.5 * std::atan2(mTwice, mDiff);
                (*macroDir)[f] = std::cos(theta) * bases[f].u + std::sin(theta) * bases[f].v;
                (*macroCertainty)[f] = mAniso;
            }

            const Eigen::Matrix2d r2 = projectTensor2x2(totRes, bases[f]);
            const double rDiff = r2(0, 0) - r2(1, 1);
            const double rTwice = 2.0 * r2(0, 1);
            const double rAniso = std::hypot(rDiff, rTwice);
            if (rAniso > 1e-18) {
                const double theta = 0.5 * std::atan2(rTwice, rDiff);
                (*wrinkleDir)[f] = std::cos(theta) * bases[f].u + std::sin(theta) * bases[f].v;
                (*wrinkleStrength)[f] = rAniso;
            }
        }
        p95Normalize(macroCertainty);
        p95Normalize(wrinkleStrength);
    }

    void computeBoundaryGeodesicField(const SurfaceMesh& mesh,
        const std::vector<std::vector<size_t>>& neighbors,
        const std::vector<char>& seedVertices,
        const std::vector<char>* seedCorners,
        const std::vector<TangentBasis>& bases,
        double sigmaEdges,
        std::vector<Vector3>* boundaryDir,
        std::vector<double>* boundaryWeight,
        std::vector<double>* vertexBoundaryWeight = nullptr)
    {
        const size_t vCount = mesh.vertexCount();
        const size_t fCount = mesh.faceCount();
        boundaryDir->assign(fCount, Vector3(0, 0, 0));
        boundaryWeight->assign(fCount, 0.0);
        if (nullptr != vertexBoundaryWeight)
            vertexBoundaryWeight->assign(vCount, 0.0);

        bool anyBoundary = false;
        for (char b : seedVertices) {
            if (b) {
                anyBoundary = true;
                break;
            }
        }
        if (!anyBoundary)
            return;

        const double meanEdge = std::max(1e-9, mesh.averageEdgeLength());
        const double inf = std::numeric_limits<double>::infinity();
        std::vector<double> dist(vCount, inf);
        using Node = std::pair<double, size_t>;
        std::priority_queue<Node, std::vector<Node>, std::greater<Node>> pq;
        for (size_t v = 0; v < vCount; ++v) {
            if (seedVertices[v]) {
                dist[v] = 0.0;
                pq.push({ 0.0, v });
            }
        }
        while (!pq.empty()) {
            const double d = pq.top().first;
            const size_t u = pq.top().second;
            pq.pop();
            if (d > dist[u])
                continue;
            const Vector3& pu = mesh.position(u);
            for (size_t v : neighbors[u]) {
                const double w = (mesh.position(v) - pu).length();
                if (d + w < dist[v]) {
                    dist[v] = d + w;
                    pq.push({ dist[v], v });
                }
            }
        }

        const double decayScale = std::max(1e-9, sigmaEdges * meanEdge);
        if (nullptr != vertexBoundaryWeight) {
            for (size_t v = 0; v < vCount; ++v) {
                if (std::isfinite(dist[v]))
                    (*vertexBoundaryWeight)[v] = std::exp(-dist[v] / decayScale);
            }
        }

        const bool hasSeedCorners = nullptr != seedCorners && seedCorners->size() == mesh.cornerCount();
        for (size_t f = 0; f < fCount; ++f) {
            const auto& tri = mesh.triangle(f);
            const double d0 = dist[tri[0]];
            const double d1 = dist[tri[1]];
            const double d2 = dist[tri[2]];
            if (!std::isfinite(d0) || !std::isfinite(d1) || !std::isfinite(d2))
                continue;

            const Vector3& p0 = mesh.position(tri[0]);
            const Vector3& p1 = mesh.position(tri[1]);
            const Vector3& p2 = mesh.position(tri[2]);
            const Vector3 e01 = p1 - p0;
            const Vector3 e02 = p2 - p0;
            const Vector3 nVec = Vector3::crossProduct(e01, e02);
            const double twoArea = nVec.length();
            if (twoArea <= 1e-24)
                continue;
            const Vector3 n = nVec / twoArea;
            const Vector3 grad = (Vector3::crossProduct(n, p2 - p1) * d0
                                     + Vector3::crossProduct(n, p0 - p2) * d1
                                     + Vector3::crossProduct(n, p1 - p0) * d2)
                / twoArea;
            if (grad.lengthSquared() > 1e-24) {
                (*boundaryDir)[f] = grad.normalized();
                const double avgDist = (d0 + d1 + d2) / 3.0;
                (*boundaryWeight)[f] = std::exp(-avgDist / decayScale);
                continue;
            }
            if (hasSeedCorners) {
                double sumCos = 0.0;
                double sumSin = 0.0;
                for (size_t c = 3 * f; c < 3 * f + 3; ++c) {
                    if (!(*seedCorners)[c])
                        continue;
                    const Vector3 edge = mesh.edgeVector(c);
                    const double len = edge.length();
                    if (len <= 1e-12)
                        continue;
                    const double ang4 = 4.0 * tangentAngle(edge, bases[f]);
                    sumCos += len * std::cos(ang4);
                    sumSin += len * std::sin(ang4);
                }
                if (std::hypot(sumCos, sumSin) > 1e-12) {
                    const double theta = std::atan2(sumSin, sumCos) / 4.0;
                    (*boundaryDir)[f] = std::cos(theta) * bases[f].u + std::sin(theta) * bases[f].v;
                    (*boundaryWeight)[f] = 1.0;
                }
            }
        }
    }

    bool detectThinShellRimSeeds(const SurfaceMesh& mesh,
        double sharpEdgeDegrees,
        const std::vector<char>* structuralSeamCorners,
        std::vector<char>* proxySeedVertices,
        std::vector<char>* proxySeedCorners)
    {
        const size_t vCount = mesh.vertexCount();
        const size_t fCount = mesh.faceCount();
        const size_t cCount = mesh.cornerCount();
        proxySeedVertices->assign(vCount, 0);
        proxySeedCorners->assign(cCount, 0);

        const double sharpRad = std::clamp(sharpEdgeDegrees, 5.0, 175.0) * std::numbers::pi / 180.0;
        const double rimCreaseRad = std::min(sharpRad, 55.0 * std::numbers::pi / 180.0);
        const double chamferCreaseRad = std::min(rimCreaseRad, 35.0 * std::numbers::pi / 180.0);

        std::vector<Vector3> faceNormals(fCount);
        for (size_t f = 0; f < fCount; ++f)
            faceNormals[f] = unitOr(mesh.faceNormal(f), Vector3(0, 0, 1));

        auto hasReversedOneRingNeighbor = [&](size_t faceIndex) -> bool {
            const auto& tri = mesh.triangle(faceIndex);
            for (int k = 0; k < 3; ++k) {
                for (size_t c : mesh.cornersAroundVertex(tri[k])) {
                    const size_t otherFace = mesh.cornerFace(c);
                    if (otherFace != faceIndex
                        && Vector3::dotProduct(faceNormals[faceIndex], faceNormals[otherFace]) < -0.3) {
                        return true;
                    }
                }
            }
            return false;
        };

        const bool hasExplicitSeams = nullptr != structuralSeamCorners
            && structuralSeamCorners->size() == cCount;
        bool anySeed = false;
        for (size_t c = 0; c < cCount; ++c) {
            const size_t opp = mesh.oppositeCorner(c);
            if (opp == SurfaceMesh::npos || opp < c)
                continue;
            const size_t fa = mesh.cornerFace(c);
            const size_t fb = mesh.cornerFace(opp);
            const double dihedral = std::fabs(mesh.normalAngle(c));
            const bool isExplicitSeam = mesh.isMaterialBoundary(c)
                || (hasExplicitSeams && ((*structuralSeamCorners)[c] != 0 || (*structuralSeamCorners)[opp] != 0));
            const bool isRim = (dihedral >= rimCreaseRad)
                || (dihedral >= chamferCreaseRad && (hasReversedOneRingNeighbor(fa) || hasReversedOneRingNeighbor(fb)))
                || isExplicitSeam;
            if (!isRim)
                continue;
            (*proxySeedCorners)[c] = 1;
            (*proxySeedCorners)[opp] = 1;
            (*proxySeedVertices)[mesh.cornerVertex(c)] = 1;
            (*proxySeedVertices)[mesh.cornerVertex(mesh.nextCorner(c))] = 1;
            anySeed = true;
        }
        return anySeed;
    }

    void computeStructuralSeamField(const SurfaceMesh& mesh,
        const std::vector<std::vector<size_t>>& neighbors,
        const std::vector<TangentBasis>& bases,
        const std::vector<char>* structuralSeamCorners,
        const std::vector<UsageIntent>* faceIntents,
        std::vector<Vector3>* seamDir,
        std::vector<double>* seamWeight,
        std::vector<double>* vertexSeamWeight)
    {
        const size_t vCount = mesh.vertexCount();
        const size_t cCount = mesh.cornerCount();
        std::vector<char> seamVertices(vCount, 0);
        std::vector<char> seamCorners(cCount, 0);
        const bool hasExplicit = nullptr != structuralSeamCorners && structuralSeamCorners->size() == cCount;
        const bool hasIntents = nullptr != faceIntents && faceIntents->size() == mesh.faceCount();
        bool anySeam = false;
        for (size_t c = 0; c < cCount; ++c) {
            bool isSeam = mesh.isMaterialBoundary(c) || (hasExplicit && (*structuralSeamCorners)[c] != 0);
            if (!isSeam && hasIntents) {
                const size_t opp = mesh.oppositeCorner(c);
                if (opp != SurfaceMesh::npos) {
                    const UsageIntent ia = (*faceIntents)[mesh.cornerFace(c)];
                    const UsageIntent ib = (*faceIntents)[mesh.cornerFace(opp)];
                    if (ia != ib && (ia == UsageIntent::ClothSim || ib == UsageIntent::ClothSim))
                        isSeam = true;
                }
            }
            if (isSeam) {
                seamCorners[c] = 1;
                seamVertices[mesh.cornerVertex(c)] = 1;
                seamVertices[mesh.cornerVertex(mesh.nextCorner(c))] = 1;
                anySeam = true;
            }
        }
        if (!anySeam) {
            seamDir->assign(mesh.faceCount(), Vector3(0, 0, 0));
            seamWeight->assign(mesh.faceCount(), 0.0);
            vertexSeamWeight->assign(vCount, 0.0);
            return;
        }
        computeBoundaryGeodesicField(mesh, neighbors, seamVertices, &seamCorners, bases,
            4.0, seamDir, seamWeight, vertexSeamWeight);
    }

    bool isGarmentJoint(std::string_view name)
    {
        const auto prefix = name.find_last_of(":|/\\");
        if (prefix != std::string_view::npos)
            name.remove_prefix(prefix + 1);

        std::string token;
        auto matched = [&] { return token == "skirt" || token == "cloth" || token == "cape"; };
        bool previousLower = false;
        for (char ch : name) {
            const bool lower = 'a' <= ch && ch <= 'z';
            const bool upper = 'A' <= ch && ch <= 'Z';
            const bool separator = static_cast<unsigned char>(ch) < 128 && !lower && !upper;
            if (separator || (previousLower && upper)) {
                if (matched())
                    return true;
                token.clear();
            }
            if (!separator)
                token.push_back(upper ? static_cast<char>(ch - 'A' + 'a') : ch);
            previousLower = lower;
        }
        return matched();
    }

    std::vector<Vector3> riggedBoneAxes(const SkinningData& skinning)
    {
        std::vector<Vector3> filtered;
        if (skinning.jointNames.size() != skinning.boneDirections.size())
            return filtered;
        for (size_t j = 0; j < skinning.jointNames.size(); ++j) {
            if (!isGarmentJoint(skinning.jointNames[j]))
                continue;
            if (filtered.empty())
                filtered = skinning.boneDirections;
            filtered[j] = {};
        }
        return filtered;
    }

    void smoothAndComputeSkinningFields(const SurfaceMesh& mesh,
        const std::vector<std::vector<size_t>>& neighbors,
        const SkinningData& skinning,
        const auto& boneAxesAt,
        const std::vector<TangentBasis>& bases,
        const std::vector<double>& macroCertainty,
        const std::vector<Vector3>& macroDir,
        std::vector<double>* vertexBendZone,
        std::vector<Vector3>* boneDir,
        std::vector<double>* boneConfidence)
    {
        const size_t vCount = mesh.vertexCount();
        const size_t fCount = mesh.faceCount();
        vertexBendZone->assign(vCount, 0.0);
        boneDir->assign(fCount, Vector3(0, 0, 0));
        boneConfidence->assign(fCount, 0.0);

        const size_t jCount = skinning.boneDirections.size();
        // Normalize raw top-4 weights per vertex.
        std::vector<std::array<int, 4>> joints = skinning.vertexJoints;
        std::vector<std::array<double, 4>> weights = skinning.vertexWeights;
        for (size_t v = 0; v < vCount; ++v) {
            double sum = 0.0;
            for (int s = 0; s < 4; ++s) {
                if (joints[v][s] < 0 || static_cast<size_t>(joints[v][s]) >= jCount || weights[v][s] <= 0.0) {
                    joints[v][s] = -1;
                    weights[v][s] = 0.0;
                } else {
                    sum += weights[v][s];
                }
            }
            if (sum > 1e-12) {
                for (int s = 0; s < 4; ++s)
                    weights[v][s] /= sum;
            }
        }

        // 1-ring smoothing pass (0.6 self + 0.4 avg neighbor) to suppress upstream point noise.
        std::vector<std::array<int, 4>> smoothedJoints = joints;
        std::vector<std::array<double, 4>> smoothedWeights = weights;
        std::vector<std::pair<int, double>> accum;
        accum.reserve(32);
        for (size_t v = 0; v < vCount; ++v) {
            if (neighbors[v].empty())
                continue;
            accum.clear();
            auto addEntry = [&](int j, double w) {
                if (j < 0 || w <= 1e-9)
                    return;
                for (auto& [itemJoint, itemWeight] : accum) {
                    if (itemJoint == j) {
                        itemWeight += w;
                        return;
                    }
                }
                accum.push_back({ j, w });
            };
            for (int s = 0; s < 4; ++s)
                addEntry(joints[v][s], 0.6 * weights[v][s]);
            const double invN = 0.4 / static_cast<double>(neighbors[v].size());
            for (size_t u : neighbors[v]) {
                for (int s = 0; s < 4; ++s)
                    addEntry(joints[u][s], invN * weights[u][s]);
            }
            std::ranges::sort(accum, std::greater {}, [](const auto& entry) {
                return entry.second;
            });
            double sum = 0.0;
            for (int s = 0; s < 4; ++s) {
                if (static_cast<size_t>(s) < accum.size()) {
                    smoothedJoints[v][s] = accum[s].first;
                    smoothedWeights[v][s] = accum[s].second;
                    sum += accum[s].second;
                } else {
                    smoothedJoints[v][s] = -1;
                    smoothedWeights[v][s] = 0.0;
                }
            }
            if (sum > 1e-12) {
                for (int s = 0; s < 4; ++s)
                    smoothedWeights[v][s] /= sum;
            }
        }

        // Entropy H(v) and 1-ring weight L1 gradient proxy -> joint bend-zone scalar J_skin(v).
        const double ln2 = std::log(2.0);
        std::vector<double> entropy(vCount, 0.0);
        for (size_t v = 0; v < vCount; ++v) {
            double h = 0.0;
            for (int s = 0; s < 4; ++s) {
                const double w = smoothedWeights[v][s];
                if (w > 1e-6)
                    h -= w * std::log(w);
            }
            entropy[v] = std::clamp(h / ln2, 0.0, 1.0);
        }

        for (size_t v = 0; v < vCount; ++v) {
            double maxL1 = 0.0;
            for (size_t u : neighbors[v]) {
                double l1 = 0.0;
                for (int sv = 0; sv < 4; ++sv) {
                    const int j = smoothedJoints[v][sv];
                    if (j < 0)
                        continue;
                    double wu = 0.0;
                    for (int su = 0; su < 4; ++su) {
                        if (smoothedJoints[u][su] == j) {
                            wu = smoothedWeights[u][su];
                            break;
                        }
                    }
                    l1 += std::fabs(smoothedWeights[v][sv] - wu);
                }
                for (int su = 0; su < 4; ++su) {
                    const int j = smoothedJoints[u][su];
                    if (j < 0)
                        continue;
                    bool inV = false;
                    for (int sv = 0; sv < 4; ++sv) {
                        if (smoothedJoints[v][sv] == j) {
                            inV = true;
                            break;
                        }
                    }
                    if (!inV)
                        l1 += smoothedWeights[u][su];
                }
                maxL1 = std::max(maxL1, 0.5 * l1);
            }
            const double gradNorm = std::min(1.0, maxL1 * 2.0);
            (*vertexBendZone)[v] = std::min(1.0, 0.7 * entropy[v] + 0.3 * gradNorm);
        }

        // Garment helpers still contribute to bend-zone weights, not limb axes.
        for (size_t f = 0; f < fCount; ++f) {
            const auto& axes = boneAxesAt(f);
            const auto& tri = mesh.triangle(f);
            Vector3 dirSum(0, 0, 0);
            for (int l = 0; l < 3; ++l) {
                const size_t v = tri[l];
                for (int s = 0; s < 4; ++s) {
                    const int j = smoothedJoints[v][s];
                    const double w = smoothedWeights[v][s];
                    if (j >= 0 && static_cast<size_t>(j) < jCount && w > 0.0)
                        dirSum += axes[j] * w;
                }
            }
            const Vector3 t = dirSum - Vector3::dotProduct(dirSum, bases[f].n) * bases[f].n;
            const double tLen = t.length();
            if (tLen <= 1e-9)
                continue;
            const Vector3 bDir = t / tLen;
            double conf = std::min(1.0, tLen / 3.0);
            if (macroCertainty[f] > 0.3 && macroDir[f].lengthSquared() > 1e-12) {
                const double dot = std::clamp(Vector3::dotProduct(bDir, macroDir[f]), -1.0, 1.0);
                const double dTheta = std::acos(dot);
                const double align = std::max(0.0, 0.5 * (1.0 + std::cos(4.0 * dTheta)));
                conf *= (0.35 + 0.65 * align);
            }
            (*boneDir)[f] = bDir;
            (*boneConfidence)[f] = conf;
        }
    }

} // namespace

MotionGuidanceFields MotionGuidance::compute(const SurfaceMesh& mesh,
    UsageIntent intent,
    const SkinningData* skinning,
    const MotionGuidanceOptions& options)
{
    MotionGuidanceFields out;
    const size_t vCount = mesh.vertexCount();
    const size_t fCount = mesh.faceCount();
    const bool hasSkin = nullptr != skinning && skinning->valid(vCount);
    if (fCount == 0 || vCount == 0)
        return out;

    const bool hasFaceIntents = nullptr != options.faceIntents && options.faceIntents->size() == fCount;
    auto faceIntentAt = [&](size_t f) -> UsageIntent {
        return hasFaceIntents ? (*options.faceIntents)[f] : intent;
    };

    bool anyNonDefault = false;
    bool anyRiggedDeform = false;
    bool anyClothSim = false;
    bool allClothSim = true;
    bool anyStaticDetail = false;
    bool hasMixedIntents = false;
    const UsageIntent firstIntent = faceIntentAt(0);
    if (!hasFaceIntents) {
        anyNonDefault = (intent != UsageIntent::Default);
        anyRiggedDeform = (intent == UsageIntent::RiggedDeform);
        anyClothSim = (intent == UsageIntent::ClothSim);
        allClothSim = (intent == UsageIntent::ClothSim);
        anyStaticDetail = (intent == UsageIntent::StaticDetail);
    } else {
        for (size_t f = 0; f < fCount; ++f) {
            const UsageIntent fi = (*options.faceIntents)[f];
            if (fi != firstIntent)
                hasMixedIntents = true;
            if (fi != UsageIntent::Default)
                anyNonDefault = true;
            if (fi == UsageIntent::RiggedDeform)
                anyRiggedDeform = true;
            if (fi == UsageIntent::ClothSim)
                anyClothSim = true;
            else
                allClothSim = false;
            if (fi == UsageIntent::StaticDetail)
                anyStaticDetail = true;
        }
    }

    if (!anyNonDefault && !hasSkin)
        return out;

    const UsageIntent uniformIntent = hasMixedIntents ? intent : firstIntent;

    out.active = true;
    out.guideDirections.assign(fCount, Vector3(0, 0, 0));
    out.guideWeights.assign(fCount, 0.0);
    out.faceDensityMultipliers.assign(fCount, 1.0);
    out.faceAnisotropyScale.assign(fCount, 1.0);
    out.vertexSingularityPenalty.assign(vCount, 0.0);

    std::vector<TangentBasis> bases(fCount);
    for (size_t f = 0; f < fCount; ++f)
        bases[f] = faceTangentBasis(mesh.faceNormal(f), mesh.edgeVector(3 * f));

    std::vector<std::vector<size_t>> neighbors;
    std::vector<char> isBoundary;
    buildVertexAdjacency(mesh, &neighbors, &isBoundary);

    std::vector<double> wrinkleStrength, macroCertainty;
    std::vector<Vector3> wrinkleDir, macroDir;
    computeMultiScaleWrinkleAndMacro(mesh, neighbors, isBoundary, bases,
        &wrinkleStrength, &wrinkleDir, &macroCertainty, &macroDir);

    const double sigmaEdges = anyClothSim ? 12.0 : 4.0;
    std::vector<Vector3> boundaryDir;
    std::vector<double> boundaryWeight;
    std::vector<double> vertexBoundaryWeight(vCount, 0.0);

    bool hasOpenBoundary = false;
    for (char b : isBoundary) {
        if (b) {
            hasOpenBoundary = true;
            break;
        }
    }
    if (hasOpenBoundary) {
        std::vector<char> openCorners(mesh.cornerCount(), 0);
        for (size_t c = 0; c < mesh.cornerCount(); ++c) {
            if (mesh.oppositeCorner(c) == SurfaceMesh::npos)
                openCorners[c] = 1;
        }
        computeBoundaryGeodesicField(mesh, neighbors, isBoundary, &openCorners, bases,
            sigmaEdges, &boundaryDir, &boundaryWeight, &vertexBoundaryWeight);
    } else if (anyClothSim) {
        std::vector<char> proxySeedVertices;
        std::vector<char> proxySeedCorners;
        if (detectThinShellRimSeeds(mesh, options.sharpEdgeDegrees, options.structuralSeamCorners,
                &proxySeedVertices, &proxySeedCorners)) {
            out.usedProxyBoundary = true;
            computeBoundaryGeodesicField(mesh, neighbors, proxySeedVertices, &proxySeedCorners, bases,
                sigmaEdges, &boundaryDir, &boundaryWeight, &vertexBoundaryWeight);
        } else {
            boundaryDir.assign(fCount, Vector3(0, 0, 0));
            boundaryWeight.assign(fCount, 0.0);
        }
    } else {
        boundaryDir.assign(fCount, Vector3(0, 0, 0));
        boundaryWeight.assign(fCount, 0.0);
    }

    std::vector<Vector3> seamDir;
    std::vector<double> seamWeight;
    std::vector<double> vertexSeamWeight(vCount, 0.0);
    computeStructuralSeamField(mesh, neighbors, bases, options.structuralSeamCorners,
        hasMixedIntents ? options.faceIntents : nullptr,
        &seamDir, &seamWeight, &vertexSeamWeight);

    std::vector<double> vertexBendZone(vCount, 0.0);
    std::vector<Vector3> boneDir(fCount, Vector3(0, 0, 0));
    std::vector<double> boneConfidence(fCount, 0.0);
    if (hasSkin) {
        const auto riggedAxes = anyRiggedDeform ? riggedBoneAxes(*skinning) : std::vector<Vector3>();
        auto boneAxesAt = [&](size_t f) -> const std::vector<Vector3>& {
            return !riggedAxes.empty() && faceIntentAt(f) == UsageIntent::RiggedDeform
                ? riggedAxes
                : skinning->boneDirections;
        };
        smoothAndComputeSkinningFields(mesh, neighbors, *skinning, boneAxesAt, bases,
            macroCertainty, macroDir, &vertexBendZone, &boneDir, &boneConfidence);
    }

    const bool hasExplicitSeams = nullptr != options.structuralSeamCorners
        && options.structuralSeamCorners->size() == mesh.cornerCount();

    if (!hasMixedIntents) {
        double kBone = 0.0;
        double kBoundary = 0.0;
        double kWrinkle = 0.0;
        double kSeam = 0.0;
        switch (uniformIntent) {
        case UsageIntent::Default:
            out.curvatureAnchorScale = 0.85;
            kBone = 1.5;
            break;
        case UsageIntent::StaticDetail:
            out.curvatureAnchorScale = 1.25;
            kWrinkle = 1.5;
            kBoundary = 0.8;
            kBone = 0.5;
            if (hasExplicitSeams)
                kSeam = 1.5;
            out.minimumAnisotropy = 0.5;
            break;
        case UsageIntent::RiggedDeform:
            out.curvatureAnchorScale = 0.55;
            kBone = 2.5;
            kBoundary = 1.0;
            if (hasExplicitSeams)
                kSeam = 1.5;
            break;
        case UsageIntent::ClothSim:
            out.curvatureAnchorScale = 0.2;
            kBoundary = 2.2;
            kSeam = 2.4;
            kBone = 0.4;
            out.forceIsotropic = true;
            break;
        }

        for (size_t v = 0; v < vCount; ++v) {
            if (uniformIntent == UsageIntent::ClothSim) {
                const double edgeBand = std::max(vertexBoundaryWeight[v], vertexSeamWeight[v]);
                out.vertexSingularityPenalty[v] = std::min(0.8, std::max(0.65 * vertexBendZone[v], 0.5 * edgeBand));
            } else if (uniformIntent == UsageIntent::StaticDetail)
                out.vertexSingularityPenalty[v] = 0.25 * vertexBendZone[v];
            else
                out.vertexSingularityPenalty[v] = vertexBendZone[v];
        }

        for (size_t f = 0; f < fCount; ++f) {
            const auto& tri = mesh.triangle(f);
            const double jFace = (vertexBendZone[tri[0]] + vertexBendZone[tri[1]] + vertexBendZone[tri[2]]) / 3.0;

            if (uniformIntent == UsageIntent::Default) {
                out.faceDensityMultipliers[f] = 1.0 + 0.55 * jFace;
                out.faceAnisotropyScale[f] = 1.0;
            } else if (uniformIntent == UsageIntent::StaticDetail) {
                out.faceDensityMultipliers[f] = 1.0 + 0.6 * wrinkleStrength[f];
                out.faceAnisotropyScale[f] = 0.5 + 1.0 * wrinkleStrength[f];
            } else if (uniformIntent == UsageIntent::RiggedDeform) {
                out.faceDensityMultipliers[f] = 1.0 + 0.85 * jFace;
                out.faceAnisotropyScale[f] = 0.25;
            } else {
                out.faceDensityMultipliers[f] = 1.0;
                out.faceAnisotropyScale[f] = 0.0;
            }

            double sumCos = 0.0;
            double sumSin = 0.0;
            auto addCue = [&](const Vector3& dir, double w) {
                if (w <= 1e-9 || dir.lengthSquared() <= 1e-24)
                    return;
                const double angle4 = 4.0 * tangentAngle(dir, bases[f]);
                sumCos += w * std::cos(angle4);
                sumSin += w * std::sin(angle4);
            };
            addCue(boneDir[f], kBone * boneConfidence[f]);
            addCue(boundaryDir[f], kBoundary * boundaryWeight[f]);
            addCue(seamDir[f], kSeam * seamWeight[f]);
            addCue(wrinkleDir[f], kWrinkle * wrinkleStrength[f]);

            const double len = std::hypot(sumCos, sumSin);
            if (len > 1e-9) {
                const double theta = std::atan2(sumSin, sumCos) / 4.0;
                out.guideDirections[f] = std::cos(theta) * bases[f].u + std::sin(theta) * bases[f].v;
                out.guideWeights[f] = len;
            }
        }

        return out;
    }

    // Mixed per-face intents: compute per-face parameters, smooth across intent
    // boundaries so density/anisotropy/anchoring transition without shock, then
    // assemble 4-RoSy guide vectors and vertex singularity penalties.
    out.forceIsotropic = allClothSim;
    out.minimumAnisotropy = anyStaticDetail ? 0.5 : 0.0;
    out.curvatureAnchorScale = 1.0;

    std::vector<double> curvScale(fCount, 0.85);
    std::vector<double> kBone(fCount, 0.0);
    std::vector<double> kBoundary(fCount, 0.0);
    std::vector<double> kWrinkle(fCount, 0.0);
    std::vector<double> kSeam(fCount, 0.0);
    std::vector<double> density(fCount, 1.0);
    std::vector<double> anisoScale(fCount, 1.0);

    for (size_t f = 0; f < fCount; ++f) {
        const auto& tri = mesh.triangle(f);
        const double jFace = (vertexBendZone[tri[0]] + vertexBendZone[tri[1]] + vertexBendZone[tri[2]]) / 3.0;
        switch (faceIntentAt(f)) {
        case UsageIntent::Default:
            curvScale[f] = 0.85;
            kBone[f] = 1.5;
            density[f] = 1.0 + 0.55 * jFace;
            anisoScale[f] = 1.0;
            break;
        case UsageIntent::StaticDetail:
            curvScale[f] = 1.25;
            kWrinkle[f] = 1.5;
            kBoundary[f] = 0.8;
            kBone[f] = 0.5;
            if (hasExplicitSeams)
                kSeam[f] = 1.5;
            density[f] = 1.0 + 0.6 * wrinkleStrength[f];
            anisoScale[f] = 0.5 + 1.0 * wrinkleStrength[f];
            break;
        case UsageIntent::RiggedDeform:
            curvScale[f] = 0.55;
            kBone[f] = 2.5;
            kBoundary[f] = 1.0;
            if (hasExplicitSeams)
                kSeam[f] = 1.5;
            density[f] = 1.0 + 0.85 * jFace;
            anisoScale[f] = 0.25;
            break;
        case UsageIntent::ClothSim:
            curvScale[f] = 0.2;
            kBoundary[f] = 2.2;
            kSeam[f] = 2.4;
            kBone[f] = 0.4;
            density[f] = 1.0;
            anisoScale[f] = 0.0;
            break;
        }
    }

    auto smoothFaceField = [&](std::vector<double>* field) {
        std::vector<double> next(fCount, 0.0);
        for (int pass = 0; pass < 2; ++pass) {
            for (size_t f = 0; f < fCount; ++f) {
                double sum = 0.0;
                int count = 0;
                for (size_t c = 3 * f; c < 3 * f + 3; ++c) {
                    const size_t opp = mesh.oppositeCorner(c);
                    if (opp != SurfaceMesh::npos) {
                        sum += (*field)[mesh.cornerFace(opp)];
                        ++count;
                    }
                }
                next[f] = (count > 0) ? (0.6 * (*field)[f] + 0.4 * (sum / static_cast<double>(count))) : (*field)[f];
            }
            field->swap(next);
        }
    };
    smoothFaceField(&curvScale);
    smoothFaceField(&kBone);
    smoothFaceField(&kBoundary);
    smoothFaceField(&kWrinkle);
    smoothFaceField(&kSeam);
    smoothFaceField(&density);
    smoothFaceField(&anisoScale);

    out.faceCurvatureAnchorScale = std::move(curvScale);
    out.faceDensityMultipliers = std::move(density);
    out.faceAnisotropyScale = std::move(anisoScale);

    std::vector<double> vertexPenaltySum(vCount, 0.0);
    std::vector<size_t> vertexPenaltyCount(vCount, 0);
    for (size_t f = 0; f < fCount; ++f) {
        const UsageIntent fi = faceIntentAt(f);
        const auto& tri = mesh.triangle(f);
        for (size_t k = 0; k < 3; ++k) {
            const size_t v = tri[k];
            double p = vertexBendZone[v];
            if (fi == UsageIntent::ClothSim) {
                const double edgeBand = std::max(vertexBoundaryWeight[v], vertexSeamWeight[v]);
                p = std::min(0.8, std::max(0.65 * vertexBendZone[v], 0.5 * edgeBand));
            } else if (fi == UsageIntent::StaticDetail) {
                p = 0.25 * vertexBendZone[v];
            }
            vertexPenaltySum[v] += p;
            vertexPenaltyCount[v] += 1;
        }
    }
    for (size_t v = 0; v < vCount; ++v) {
        if (vertexPenaltyCount[v] > 0)
            out.vertexSingularityPenalty[v] = vertexPenaltySum[v] / static_cast<double>(vertexPenaltyCount[v]);
    }

    for (size_t f = 0; f < fCount; ++f) {
        double sumCos = 0.0;
        double sumSin = 0.0;
        auto addCue = [&](const Vector3& dir, double w) {
            if (w <= 1e-9 || dir.lengthSquared() <= 1e-24)
                return;
            const double angle4 = 4.0 * tangentAngle(dir, bases[f]);
            sumCos += w * std::cos(angle4);
            sumSin += w * std::sin(angle4);
        };
        addCue(boneDir[f], kBone[f] * boneConfidence[f]);
        addCue(boundaryDir[f], kBoundary[f] * boundaryWeight[f]);
        addCue(seamDir[f], kSeam[f] * seamWeight[f]);
        addCue(wrinkleDir[f], kWrinkle[f] * wrinkleStrength[f]);

        const double len = std::hypot(sumCos, sumSin);
        if (len > 1e-9) {
            const double theta = std::atan2(sumSin, sumCos) / 4.0;
            out.guideDirections[f] = std::cos(theta) * bases[f].u + std::sin(theta) * bases[f].v;
            out.guideWeights[f] = len;
        }
    }

    return out;
}

}
