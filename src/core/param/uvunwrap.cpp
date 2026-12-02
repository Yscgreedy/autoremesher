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
#include <AutoRemesher/UvUnwrap>

#include <Eigen/Sparse>
#include <Eigen/SparseCholesky>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <queue>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AutoRemesher {
namespace {

    constexpr double kPi = 3.14159265358979323846;

    struct DualEdge {
        size_t neighborFace = 0;
        double edgeLen = 0.0;
        double dihedral = 0.0;
        bool isCrease = false;
    };

    struct RawHalfEdge {
        size_t u = 0;
        size_t v = 0;
        size_t face = 0;
    };

    struct FaceGeom {
        Vector3 normal;
        Vector3 centroid;
        double area = 0.0;
        bool valid = false;
    };

    Vector3 safeNormalize(const Vector3& v, const Vector3& fallback = Vector3(0.0, 0.0, 1.0))
    {
        const double len = v.length();
        if (len > 1e-18 && std::isfinite(len))
            return v / len;
        const double fbLen = fallback.length();
        return fbLen > 1e-18 ? (fallback / fbLen) : Vector3(0.0, 0.0, 1.0);
    }

    FaceGeom computeFaceGeom(const std::vector<Vector3>& vertices, const std::vector<size_t>& face)
    {
        FaceGeom geom;
        if (face.size() < 3)
            return geom;
        Vector3 centroid;
        Vector3 rawNormal;
        for (size_t i = 0; i < face.size(); ++i) {
            if (face[i] >= vertices.size())
                return geom;
            const Vector3& cur = vertices[face[i]];
            const size_t nextIdx = face[(i + 1) % face.size()];
            if (nextIdx >= vertices.size())
                return geom;
            const Vector3& nxt = vertices[nextIdx];
            centroid = centroid + cur;
            rawNormal = rawNormal + Vector3((cur.y() - nxt.y()) * (cur.z() + nxt.z()), (cur.z() - nxt.z()) * (cur.x() + nxt.x()), (cur.x() - nxt.x()) * (cur.y() + nxt.y()));
        }
        geom.centroid = centroid / (double)face.size();
        const double nLen = rawNormal.length();
        if (nLen > 1e-24 && std::isfinite(nLen)) {
            geom.normal = rawNormal / nLen;
            geom.area = 0.5 * nLen;
            geom.valid = true;
        }
        return geom;
    }

    std::vector<Vector2> fallbackPlanarFaceUvs(const std::vector<Vector3>& vertices,
        const std::vector<size_t>& face, const FaceGeom& geom)
    {
        std::vector<Vector2> uvs(face.size(), Vector2(0.0, 0.0));
        if (face.size() < 3)
            return uvs;
        const Vector3 normal = geom.valid ? geom.normal : Vector3(0.0, 0.0, 1.0);
        const Vector3 origin = vertices[face[0]];
        Vector3 axisU = vertices[face[1]] - origin;
        axisU = axisU - normal * Vector3::dotProduct(axisU, normal);
        if (axisU.length() <= 1e-12) {
            axisU = std::fabs(normal.x()) < 0.9 ? Vector3(1.0, 0.0, 0.0) : Vector3(0.0, 1.0, 0.0);
            axisU = axisU - normal * Vector3::dotProduct(axisU, normal);
        }
        axisU = safeNormalize(axisU, Vector3(1.0, 0.0, 0.0));
        const Vector3 axisV = Vector3::crossProduct(normal, axisU);
        for (size_t i = 0; i < face.size(); ++i) {
            const Vector3 rel = vertices[face[i]] - origin;
            uvs[i] = Vector2(Vector3::dotProduct(rel, axisU), Vector3::dotProduct(rel, axisV));
        }
        return uvs;
    }

    // Topological disk check for adding `faceIdx` into a growing disk chart:
    // a polygon shares a single contiguous chain of k >= 1 chart edges iff
    // sharedEdges >= 1, sharedEdges < n, and sharedVerts == sharedEdges + 1.
    bool preservesDiskTopology(size_t faceIdx,
        size_t chartId,
        uint32_t stamp,
        const std::vector<std::vector<size_t>>& faces,
        const std::vector<int>& faceChart,
        const std::vector<uint32_t>& vertInChart,
        const std::vector<std::vector<DualEdge>>& dualAdj,
        size_t* outSharedEdges)
    {
        const auto& face = faces[faceIdx];
        const size_t n = face.size();
        if (n < 3)
            return false;

        size_t sharedVerts = 0;
        for (size_t i = 0; i < n; ++i) {
            const size_t v = face[i];
            // Reject polygons with repeated vertex indices inside the same face.
            for (size_t j = 0; j < i; ++j) {
                if (face[j] == v)
                    return false;
            }
            if (vertInChart[v] == stamp)
                ++sharedVerts;
        }

        size_t sharedEdges = 0;
        for (const DualEdge& edge : dualAdj[faceIdx]) {
            if (faceChart[edge.neighborFace] == (int)chartId)
                ++sharedEdges;
        }
        if (nullptr != outSharedEdges)
            *outSharedEdges = sharedEdges;
        return sharedEdges >= 1 && sharedEdges < n && sharedVerts == sharedEdges + 1;
    }

    struct HeapItem {
        double cost;
        size_t face;
        bool operator>(const HeapItem& other) const
        {
            return cost > other.cost;
        }
    };

    void buildDualAdjacency(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces,
        const std::vector<FaceGeom>& faceGeoms,
        double creaseRad,
        const std::vector<int>* faceMaterialIds,
        std::vector<std::vector<DualEdge>>* dualAdj,
        double* avgEdgeLength)
    {
        dualAdj->assign(faces.size(), {});
        std::vector<RawHalfEdge> edges;
        edges.reserve(faces.size() * 4);
        double edgeLenSum = 0.0;
        size_t edgeLenCount = 0;

        for (size_t f = 0; f < faces.size(); ++f) {
            const auto& face = faces[f];
            if (face.size() < 3 || !faceGeoms[f].valid)
                continue;
            for (size_t i = 0; i < face.size(); ++i) {
                const size_t a = face[i];
                const size_t b = face[(i + 1) % face.size()];
                if (a == b || a >= vertices.size() || b >= vertices.size())
                    continue;
                const size_t u = std::min(a, b);
                const size_t v = std::max(a, b);
                edges.push_back({ u, v, f });
                edgeLenSum += (vertices[b] - vertices[a]).length();
                ++edgeLenCount;
            }
        }
        *avgEdgeLength = edgeLenCount > 0 ? std::max(1e-9, edgeLenSum / (double)edgeLenCount) : 1.0;

        std::sort(edges.begin(), edges.end(), [](const RawHalfEdge& lhs, const RawHalfEdge& rhs) {
            if (lhs.u != rhs.u)
                return lhs.u < rhs.u;
            if (lhs.v != rhs.v)
                return lhs.v < rhs.v;
            return lhs.face < rhs.face;
        });

        size_t i = 0;
        while (i < edges.size()) {
            size_t j = i + 1;
            while (j < edges.size() && edges[j].u == edges[i].u && edges[j].v == edges[i].v)
                ++j;
            if (j - i == 2 && edges[i].face != edges[i + 1].face) {
                const size_t f0 = edges[i].face;
                const size_t f1 = edges[i + 1].face;
                const double len = (vertices[edges[i].v] - vertices[edges[i].u]).length();
                const double dotN = std::max(-1.0, std::min(1.0, Vector3::dotProduct(faceGeoms[f0].normal, faceGeoms[f1].normal)));
                const double dihedral = std::acos(dotN);
                const bool matBoundary = nullptr != faceMaterialIds
                    && faceMaterialIds->size() == faces.size()
                    && (*faceMaterialIds)[f0] != (*faceMaterialIds)[f1];
                const bool crease = dihedral > creaseRad || matBoundary;
                (*dualAdj)[f0].push_back({ f1, len, dihedral, crease });
                (*dualAdj)[f1].push_back({ f0, len, dihedral, crease });
            }
            i = j;
        }
    }

    std::vector<std::vector<size_t>> segmentDiskCharts(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces,
        const std::vector<FaceGeom>& faceGeoms,
        const std::vector<std::vector<DualEdge>>& dualAdj,
        double avgEdgeLength,
        double creaseRad,
        const std::vector<int>* faceMaterialIds)
    {
        const size_t numFaces = faces.size();
        const size_t numVerts = vertices.size();
        std::vector<int> faceChart(numFaces, -1);
        std::vector<uint32_t> vertInChart(numVerts, 0);
        uint32_t stamp = 0;

        const double cosMaxCone = std::cos(56.0 * kPi / 180.0);
        const double cosMaxSeedCone = std::cos(70.0 * kPi / 180.0);
        const size_t maxFacesPerChart = 900;

        std::vector<std::vector<size_t>> charts;
        std::vector<Vector3> chartNormalSums;
        std::vector<Vector3> chartSeedNormals;

        for (size_t seed = 0; seed < numFaces; ++seed) {
            if (faceChart[seed] != -1)
                continue;
            if (!faceGeoms[seed].valid) {
                faceChart[seed] = (int)charts.size();
                charts.push_back({ seed });
                chartNormalSums.push_back(Vector3(0.0, 0.0, 1.0));
                chartSeedNormals.push_back(Vector3(0.0, 0.0, 1.0));
                continue;
            }

            const size_t chartId = charts.size();
            charts.emplace_back();
            auto& chartFaces = charts.back();
            chartFaces.push_back(seed);
            faceChart[seed] = (int)chartId;
            ++stamp;
            for (size_t v : faces[seed])
                vertInChart[v] = stamp;

            const Vector3 seedNormal = faceGeoms[seed].normal;
            const Vector3 seedPos = faceGeoms[seed].centroid;
            Vector3 normalSum = seedNormal * std::max(1e-18, faceGeoms[seed].area);
            chartSeedNormals.push_back(seedNormal);

            std::priority_queue<HeapItem, std::vector<HeapItem>, std::greater<HeapItem>> pq;
            const auto pushNeighbors = [&](size_t fromFace) {
                const Vector3 avgNormal = safeNormalize(normalSum, seedNormal);
                for (const DualEdge& de : dualAdj[fromFace]) {
                    const size_t nb = de.neighborFace;
                    if (faceChart[nb] != -1 || de.isCrease || !faceGeoms[nb].valid)
                        continue;
                    size_t sharedEdges = 0;
                    if (!preservesDiskTopology(nb, chartId, stamp, faces, faceChart, vertInChart, dualAdj, &sharedEdges))
                        continue;
                    const double dotAvg = Vector3::dotProduct(faceGeoms[nb].normal, avgNormal);
                    const double dotSeed = Vector3::dotProduct(faceGeoms[nb].normal, seedNormal);
                    if (dotAvg < cosMaxCone || dotSeed < cosMaxSeedCone)
                        continue;
                    const double distNorm = (faceGeoms[nb].centroid - seedPos).length() / avgEdgeLength;
                    const double normalDiff = std::acos(std::max(-1.0, std::min(1.0, dotAvg)));
                    const double cost = distNorm + 2.5 * normalDiff + 4.0 * (de.dihedral / kPi)
                        - 0.65 * (double)(sharedEdges - 1);
                    pq.push({ cost, nb });
                }
            };

            pushNeighbors(seed);
            while (!pq.empty() && chartFaces.size() < maxFacesPerChart) {
                const HeapItem top = pq.top();
                pq.pop();
                const size_t f = top.face;
                if (faceChart[f] != -1)
                    continue;
                const Vector3 avgNormal = safeNormalize(normalSum, seedNormal);
                const double dotAvg = Vector3::dotProduct(faceGeoms[f].normal, avgNormal);
                const double dotSeed = Vector3::dotProduct(faceGeoms[f].normal, seedNormal);
                if (dotAvg < cosMaxCone || dotSeed < cosMaxSeedCone)
                    continue;
                if (!preservesDiskTopology(f, chartId, stamp, faces, faceChart, vertInChart, dualAdj, nullptr))
                    continue;

                faceChart[f] = (int)chartId;
                chartFaces.push_back(f);
                for (size_t v : faces[f])
                    vertInChart[v] = stamp;
                normalSum = normalSum + faceGeoms[f].normal * std::max(1e-18, faceGeoms[f].area);
                pushNeighbors(f);
            }
            chartNormalSums.push_back(normalSum);
        }

        // Absorb tiny pocket charts (<= 8 faces) into an adjacent non-crease neighbor chart when
        // doing so preserves the target chart's topological disk invariant and hemisphere cone.
        const double cosAbsorbCone = std::cos(80.0 * kPi / 180.0);
        const double softCreaseTol = std::max(creaseRad, 55.0 * kPi / 180.0);
        for (size_t cid = 0; cid < charts.size(); ++cid) {
            if (charts[cid].empty() || charts[cid].size() > 8)
                continue;
            if (!faceGeoms[charts[cid].front()].valid)
                continue;

            std::vector<std::pair<size_t, double>> candidateTargets;
            for (size_t f : charts[cid]) {
                for (const DualEdge& de : dualAdj[f]) {
                    const int otherCid = faceChart[de.neighborFace];
                    if (otherCid < 0 || (size_t)otherCid == cid || charts[otherCid].size() <= charts[cid].size())
                        continue;
                    if (nullptr != faceMaterialIds && faceMaterialIds->size() == faces.size()
                        && (*faceMaterialIds)[f] != (*faceMaterialIds)[de.neighborFace])
                        continue;
                    if (charts[cid].size() > 2 && de.isCrease)
                        continue;
                    if (de.dihedral > softCreaseTol)
                        continue;
                    candidateTargets.emplace_back((size_t)otherCid, de.dihedral);
                }
            }
            if (candidateTargets.empty())
                continue;
            std::sort(candidateTargets.begin(), candidateTargets.end(), [](const auto& a, const auto& b) {
                return a.second < b.second;
            });

            for (const auto& cand : candidateTargets) {
                const size_t targetCid = cand.first;
                if (charts[targetCid].size() + charts[cid].size() > maxFacesPerChart)
                    continue;
                const Vector3 targetNormal = safeNormalize(chartNormalSums[targetCid], chartSeedNormals[targetCid]);
                bool orientOk = true;
                for (size_t f : charts[cid]) {
                    if (!faceGeoms[f].valid || Vector3::dotProduct(faceGeoms[f].normal, targetNormal) < cosAbsorbCone) {
                        orientOk = false;
                        break;
                    }
                }
                if (!orientOk)
                    continue;

                // Rebuild stamp for target chart vertices before verifying iterative insertion.
                ++stamp;
                for (size_t tf : charts[targetCid]) {
                    for (size_t v : faces[tf])
                        vertInChart[v] = stamp;
                }
                std::vector<size_t> remaining = charts[cid];
                std::vector<size_t> absorbed;
                absorbed.reserve(remaining.size());
                bool progress = true;
                while (!remaining.empty() && progress) {
                    progress = false;
                    for (size_t k = 0; k < remaining.size(); ++k) {
                        const size_t rf = remaining[k];
                        if (preservesDiskTopology(rf, targetCid, stamp, faces, faceChart, vertInChart, dualAdj, nullptr)) {
                            faceChart[rf] = (int)targetCid;
                            absorbed.push_back(rf);
                            for (size_t v : faces[rf])
                                vertInChart[v] = stamp;
                            remaining[k] = remaining.back();
                            remaining.pop_back();
                            progress = true;
                            break;
                        }
                    }
                }
                if (remaining.empty()) {
                    for (size_t af : absorbed) {
                        charts[targetCid].push_back(af);
                        chartNormalSums[targetCid] = chartNormalSums[targetCid] + faceGeoms[af].normal * std::max(1e-18, faceGeoms[af].area);
                    }
                    charts[cid].clear();
                    break;
                } else {
                    // Roll back partial absorption.
                    for (size_t af : absorbed)
                        faceChart[af] = (int)cid;
                }
            }
        }

        std::vector<std::vector<size_t>> compacted;
        compacted.reserve(charts.size());
        for (auto& c : charts) {
            if (!c.empty())
                compacted.push_back(std::move(c));
        }
        return compacted;
    }

    struct LocalTri {
        size_t v[3];
        double x[3];
        double y[3];
        double area3d;
        double cotan[3]; // cotan[m] is cotangent at corner v[m], weighting opposite edge (m+1, m+2)
    };

    double signedArea2D(const Vector2& a, const Vector2& b, const Vector2& c)
    {
        return 0.5 * ((b.x() - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (b.y() - a.y()));
    }

    size_t countFlippedTriangles(const std::vector<LocalTri>& tris, const std::vector<Vector2>& uvs,
        double areaFloor)
    {
        size_t flipped = 0;
        for (const LocalTri& t : tris) {
            const double area = signedArea2D(uvs[t.v[0]], uvs[t.v[1]], uvs[t.v[2]]);
            if (!std::isfinite(area) || area <= areaFloor)
                ++flipped;
        }
        return flipped;
    }

    // Checks strict single-boundary disk topology and collects ordered boundary loop.
    bool extractChartBoundaryDisk(size_t localVertCount,
        const std::vector<LocalTri>& tris,
        std::vector<size_t>* boundaryLoop)
    {
        boundaryLoop->clear();
        if (tris.empty() || localVertCount < 3)
            return false;

        std::vector<std::pair<size_t, size_t>> dirEdges;
        dirEdges.reserve(tris.size() * 3);
        std::vector<std::pair<size_t, size_t>> undirEdges;
        undirEdges.reserve(tris.size() * 3);
        for (const LocalTri& t : tris) {
            for (int i = 0; i < 3; ++i) {
                const size_t a = t.v[i];
                const size_t b = t.v[(i + 1) % 3];
                dirEdges.emplace_back(a, b);
                undirEdges.emplace_back(std::min(a, b), std::max(a, b));
            }
        }
        std::sort(dirEdges.begin(), dirEdges.end());
        for (size_t i = 1; i < dirEdges.size(); ++i) {
            if (dirEdges[i] == dirEdges[i - 1])
                return false; // non-manifold duplicate directed edge
        }
        std::sort(undirEdges.begin(), undirEdges.end());
        undirEdges.erase(std::unique(undirEdges.begin(), undirEdges.end()), undirEdges.end());

        const int64_t chi = (int64_t)localVertCount - (int64_t)undirEdges.size() + (int64_t)tris.size();
        if (chi != 1)
            return false;

        std::vector<size_t> nextBoundary(localVertCount, std::numeric_limits<size_t>::max());
        size_t boundaryCount = 0;
        size_t firstBoundaryVert = std::numeric_limits<size_t>::max();
        for (const auto& de : dirEdges) {
            if (!std::binary_search(dirEdges.begin(), dirEdges.end(), std::make_pair(de.second, de.first))) {
                if (nextBoundary[de.first] != std::numeric_limits<size_t>::max())
                    return false; // pinch vertex on boundary
                nextBoundary[de.first] = de.second;
                ++boundaryCount;
                if (firstBoundaryVert == std::numeric_limits<size_t>::max())
                    firstBoundaryVert = de.first;
            }
        }
        if (boundaryCount < 3 || firstBoundaryVert == std::numeric_limits<size_t>::max())
            return false;

        boundaryLoop->reserve(boundaryCount);
        size_t cur = firstBoundaryVert;
        for (size_t step = 0; step < boundaryCount; ++step) {
            boundaryLoop->push_back(cur);
            cur = nextBoundary[cur];
            if (cur == std::numeric_limits<size_t>::max())
                return false;
        }
        return cur == firstBoundaryVert;
    }

    void runGuardedArap(size_t vCount,
        size_t pinA,
        const std::vector<LocalTri>& tris,
        double meanTriArea,
        int maxIterations,
        std::vector<Vector2>* uvs)
    {
        if (vCount <= 2 || tris.empty() || maxIterations <= 0)
            return;
        std::vector<int> arapFree(vCount, -1);
        size_t arapCount = 0;
        for (size_t v = 0; v < vCount; ++v) {
            if (v != pinA)
                arapFree[v] = (int)(arapCount++);
        }
        std::vector<Eigen::Triplet<double>> lapTriplets;
        lapTriplets.reserve(tris.size() * 12 + arapCount);
        for (const LocalTri& t : tris) {
            for (int m = 0; m < 3; ++m) {
                const int nxt = (m + 1) % 3;
                const int prv = (m + 2) % 3;
                const size_t va = t.v[nxt];
                const size_t vb = t.v[prv];
                const double w = t.cotan[m];
                const int fa = arapFree[va];
                const int fb = arapFree[vb];
                if (fa >= 0)
                    lapTriplets.emplace_back(fa, fa, w);
                if (fb >= 0)
                    lapTriplets.emplace_back(fb, fb, w);
                if (fa >= 0 && fb >= 0)
                    lapTriplets.emplace_back(std::max(fa, fb), std::min(fa, fb), -w);
            }
        }
        for (size_t i = 0; i < arapCount; ++i)
            lapTriplets.emplace_back((int)i, (int)i, 1e-12);

        Eigen::SparseMatrix<double> lapMat((int)arapCount, (int)arapCount);
        lapMat.setFromTriplets(lapTriplets.begin(), lapTriplets.end());
        Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>, Eigen::Lower> lapSolver;
        lapSolver.compute(lapMat);
        if (lapSolver.info() != Eigen::Success)
            return;

        const double areaFloor = 1e-12 * meanTriArea;
        std::vector<Vector2> candidate = *uvs;
        const Vector2 originOffset = candidate[pinA];
        for (Vector2& uv : candidate)
            uv = uv - originOffset;
        for (int arapIter = 0; arapIter < maxIterations; ++arapIter) {
            Eigen::VectorXd rhsU = Eigen::VectorXd::Zero((int)arapCount);
            Eigen::VectorXd rhsV = Eigen::VectorXd::Zero((int)arapCount);
            for (const LocalTri& t : tris) {
                double s00 = 0.0, s01 = 0.0, s10 = 0.0, s11 = 0.0;
                for (int m = 0; m < 3; ++m) {
                    const int nxt = (m + 1) % 3;
                    const int prv = (m + 2) % 3;
                    const double w = t.cotan[m];
                    const double qx = t.x[prv] - t.x[nxt];
                    const double qy = t.y[prv] - t.y[nxt];
                    const double ux = candidate[t.v[prv]].x() - candidate[t.v[nxt]].x();
                    const double uy = candidate[t.v[prv]].y() - candidate[t.v[nxt]].y();
                    s00 += w * ux * qx;
                    s01 += w * ux * qy;
                    s10 += w * uy * qx;
                    s11 += w * uy * qy;
                }
                const double rc = s00 + s11;
                const double rs = s10 - s01;
                const double rLen = std::hypot(rc, rs);
                const double cTheta = rLen > 1e-20 ? rc / rLen : 1.0;
                const double sTheta = rLen > 1e-20 ? rs / rLen : 0.0;

                for (int m = 0; m < 3; ++m) {
                    const int nxt = (m + 1) % 3;
                    const int prv = (m + 2) % 3;
                    const double w = t.cotan[m];
                    const double qx = t.x[prv] - t.x[nxt];
                    const double qy = t.y[prv] - t.y[nxt];
                    const double rotX = cTheta * qx - sTheta * qy;
                    const double rotY = sTheta * qx + cTheta * qy;
                    const int fa = arapFree[t.v[nxt]];
                    const int fb = arapFree[t.v[prv]];
                    if (fa >= 0) {
                        rhsU(fa) -= w * rotX;
                        rhsV(fa) -= w * rotY;
                    }
                    if (fb >= 0) {
                        rhsU(fb) += w * rotX;
                        rhsV(fb) += w * rotY;
                    }
                }
            }
            const Eigen::VectorXd nextU = lapSolver.solve(rhsU);
            const Eigen::VectorXd nextV = lapSolver.solve(rhsV);
            if (lapSolver.info() != Eigen::Success || !nextU.allFinite() || !nextV.allFinite())
                break;

            // Backtracking line search preserves strict positive determinant (zero flips)
            // even when relaxing out of a tightly constrained Tutte circle embedding.
            bool accepted = false;
            double alpha = 1.0;
            std::vector<Vector2> trial(vCount, Vector2(0.0, 0.0));
            for (int ls = 0; ls < 8; ++ls) {
                for (size_t v = 0; v < vCount; ++v) {
                    if (arapFree[v] < 0)
                        trial[v] = Vector2(0.0, 0.0);
                    else {
                        const Vector2 target(nextU(arapFree[v]), nextV(arapFree[v]));
                        trial[v] = Vector2(
                            candidate[v].x() + alpha * (target.x() - candidate[v].x()),
                            candidate[v].y() + alpha * (target.y() - candidate[v].y()));
                    }
                }
                if (countFlippedTriangles(tris, trial, areaFloor) == 0) {
                    candidate.swap(trial);
                    accepted = true;
                    break;
                }
                alpha *= 0.5;
            }
            if (!accepted)
                break;
        }
        *uvs = std::move(candidate);
    }

    bool solveLscmAndArap(const std::vector<Vector3>& localPos,
        const std::vector<LocalTri>& tris,
        const std::vector<size_t>& boundaryLoop,
        const std::vector<Vector2>& uvPlanarInit,
        double total3dArea,
        std::vector<Vector2>* outUvs,
        int relaxIterations = 0)
    {
        const size_t vCount = localPos.size();
        if (vCount < 3 || tris.empty() || boundaryLoop.size() < 3)
            return false;

        // Pick two maximally separated boundary vertices as LSCM conformal scale/rotation pins.
        size_t pinA = boundaryLoop[0];
        size_t pinB = boundaryLoop[1];
        double maxDistSq = -1.0;
        for (size_t i = 0; i < boundaryLoop.size(); ++i) {
            const size_t va = boundaryLoop[i];
            const Vector3& pa = localPos[va];
            // Strided scan if boundary is huge, exact O(B^2) up to 400 vertices.
            const size_t step = boundaryLoop.size() > 400 ? std::max<size_t>(1, boundaryLoop.size() / 200) : 1;
            for (size_t j = i + 1; j < boundaryLoop.size(); j += step) {
                const size_t vb = boundaryLoop[j];
                const double d2 = (localPos[vb] - pa).lengthSquared();
                if (d2 > maxDistSq) {
                    maxDistSq = d2;
                    pinA = va;
                    pinB = vb;
                }
            }
        }
        // Refine around the two best candidates when strided.
        if (boundaryLoop.size() > 400) {
            const size_t approxA = pinA;
            for (size_t vb : boundaryLoop) {
                const double d2 = (localPos[vb] - localPos[approxA]).lengthSquared();
                if (d2 > maxDistSq) {
                    maxDistSq = d2;
                    pinB = vb;
                }
            }
            const size_t bestB = pinB;
            for (size_t va : boundaryLoop) {
                const double d2 = (localPos[va] - localPos[bestB]).lengthSquared();
                if (d2 > maxDistSq) {
                    maxDistSq = d2;
                    pinA = va;
                }
            }
        }

        Vector2 pinUvA = uvPlanarInit[pinA];
        Vector2 pinUvB = uvPlanarInit[pinB];
        if ((pinUvB - pinUvA).lengthSquared() <= 1e-16) {
            pinUvA = Vector2(0.0, 0.0);
            pinUvB = Vector2(std::sqrt(std::max(1e-18, maxDistSq)), 0.0);
        }

        std::vector<int> freeIdx(vCount, -1);
        size_t freeCount = 0;
        for (size_t v = 0; v < vCount; ++v) {
            if (v == pinA || v == pinB)
                continue;
            freeIdx[v] = (int)(freeCount++);
        }

        std::vector<Vector2> uvs(vCount, Vector2(0.0, 0.0));
        uvs[pinA] = pinUvA;
        uvs[pinB] = pinUvB;

        if (freeCount > 0) {
            const int nVars = (int)(2 * freeCount);
            std::vector<Eigen::Triplet<double>> triplets;
            triplets.reserve(tris.size() * 36 + nVars);
            Eigen::VectorXd rhs = Eigen::VectorXd::Zero(nVars);

            for (const LocalTri& t : tris) {
                const double twiceA = std::max(1e-16 * total3dArea / (double)tris.size(),
                    std::fabs(t.x[1] * t.y[2]));
                const double scale = 1.0 / std::sqrt(twiceA);
                double a[3];
                double b[3];
                for (int m = 0; m < 3; ++m) {
                    const int nxt = (m + 1) % 3;
                    const int prv = (m + 2) % 3;
                    a[m] = scale * (t.y[nxt] - t.y[prv]);
                    b[m] = scale * (t.x[prv] - t.x[nxt]);
                }

                // Two Cauchy-Riemann rows per triangle: accumulate A^T A and A^T (-b_pin).
                double rowRealVal[6];
                double rowImagVal[6];
                int rowVar[6];
                double fixedReal = 0.0;
                double fixedImag = 0.0;
                int activeCount = 0;
                for (int m = 0; m < 3; ++m) {
                    const size_t vid = t.v[m];
                    if (freeIdx[vid] < 0) {
                        const double uPin = uvs[vid].x();
                        const double vPin = uvs[vid].y();
                        fixedReal += a[m] * uPin - b[m] * vPin;
                        fixedImag += b[m] * uPin + a[m] * vPin;
                    } else {
                        const int fv = freeIdx[vid];
                        rowVar[activeCount] = 2 * fv;
                        rowRealVal[activeCount] = a[m];
                        rowImagVal[activeCount] = b[m];
                        ++activeCount;
                        rowVar[activeCount] = 2 * fv + 1;
                        rowRealVal[activeCount] = -b[m];
                        rowImagVal[activeCount] = a[m];
                        ++activeCount;
                    }
                }
                for (int r = 0; r < activeCount; ++r) {
                    rhs(rowVar[r]) -= rowRealVal[r] * fixedReal + rowImagVal[r] * fixedImag;
                    for (int c = r; c < activeCount; ++c) {
                        const double val = rowRealVal[r] * rowRealVal[c] + rowImagVal[r] * rowImagVal[c];
                        const int ri = rowVar[r];
                        const int ci = rowVar[c];
                        if (ri == ci)
                            triplets.emplace_back(ri, ci, val);
                        else {
                            const int lo = std::min(ri, ci);
                            const int hi = std::max(ri, ci);
                            triplets.emplace_back(hi, lo, val);
                        }
                    }
                }
            }

            // Tiny relative ridge keeps LSCM SPD even on poorly conditioned patches.
            for (int i = 0; i < nVars; ++i)
                triplets.emplace_back(i, i, 1e-12);

            Eigen::SparseMatrix<double> normalMat(nVars, nVars);
            normalMat.setFromTriplets(triplets.begin(), triplets.end());
            Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>, Eigen::Lower> solver;
            solver.compute(normalMat);
            if (solver.info() != Eigen::Success)
                return false;
            const Eigen::VectorXd sol = solver.solve(rhs);
            if (solver.info() != Eigen::Success || !sol.allFinite())
                return false;
            for (size_t v = 0; v < vCount; ++v) {
                if (freeIdx[v] >= 0)
                    uvs[v] = Vector2(sol(2 * freeIdx[v]), sol(2 * freeIdx[v] + 1));
            }
        }

        const double meanTriArea = total3dArea / (double)tris.size();
        const double flipFloor = -1e-10 * meanTriArea;
        double signedUvSum = 0.0;
        for (const LocalTri& t : tris)
            signedUvSum += signedArea2D(uvs[t.v[0]], uvs[t.v[1]], uvs[t.v[2]]);
        if (signedUvSum < 0.0) {
            for (Vector2& uv : uvs)
                uv.setX(-uv.x());
        }

        // Run Local-Global Cotan ARAP using one scalar SimplicialLDLT factorization
        // to bring area distortion close to 1.0 while keeping angle distortion low.
        size_t flipped = countFlippedTriangles(tris, uvs, 1e-12 * meanTriArea);
        if (0 == flipped)
            runGuardedArap(vCount, pinA, tris, meanTriArea,
                relaxIterations > 0 ? relaxIterations : 4, &uvs);

        // Guaranteed flip-free convex Tutte rescue if LSCM had any inverted or collapsed triangle.
        if (countFlippedTriangles(tris, uvs, flipFloor) > 0) {
            std::vector<char> isBoundary(vCount, 0);
            for (size_t bv : boundaryLoop)
                isBoundary[bv] = 1;
            double perimeter = 0.0;
            for (size_t i = 0; i < boundaryLoop.size(); ++i) {
                const size_t a = boundaryLoop[i];
                const size_t b = boundaryLoop[(i + 1) % boundaryLoop.size()];
                perimeter += (localPos[b] - localPos[a]).length();
            }
            const double radius = std::sqrt(std::max(1e-18, total3dArea) / kPi);
            double accumLen = 0.0;
            std::vector<Vector2> tutteUvs(vCount, Vector2(0.0, 0.0));
            for (size_t i = 0; i < boundaryLoop.size(); ++i) {
                const size_t a = boundaryLoop[i];
                const size_t b = boundaryLoop[(i + 1) % boundaryLoop.size()];
                const double angle = perimeter > 1e-18
                    ? (2.0 * kPi * accumLen / perimeter)
                    : (2.0 * kPi * (double)i / (double)boundaryLoop.size());
                tutteUvs[a] = Vector2(radius * std::cos(angle), radius * std::sin(angle));
                accumLen += (localPos[b] - localPos[a]).length();
            }
            std::vector<int> interiorIdx(vCount, -1);
            size_t interiorCount = 0;
            for (size_t v = 0; v < vCount; ++v) {
                if (!isBoundary[v])
                    interiorIdx[v] = (int)(interiorCount++);
            }
            if (interiorCount > 0) {
                std::vector<Eigen::Triplet<double>> tTriplets;
                tTriplets.reserve(tris.size() * 12);
                Eigen::VectorXd rhsU = Eigen::VectorXd::Zero((int)interiorCount);
                Eigen::VectorXd rhsV = Eigen::VectorXd::Zero((int)interiorCount);
                for (const LocalTri& t : tris) {
                    for (int m = 0; m < 3; ++m) {
                        const int nxt = (m + 1) % 3;
                        const int prv = (m + 2) % 3;
                        const size_t va = t.v[nxt];
                        const size_t vb = t.v[prv];
                        const double w = std::max(0.05, t.cotan[m]);
                        const int ia = interiorIdx[va];
                        const int ib = interiorIdx[vb];
                        if (ia >= 0) {
                            tTriplets.emplace_back(ia, ia, w);
                            if (ib >= 0)
                                tTriplets.emplace_back(std::max(ia, ib), std::min(ia, ib), -w);
                            else {
                                rhsU(ia) += w * tutteUvs[vb].x();
                                rhsV(ia) += w * tutteUvs[vb].y();
                            }
                        }
                        if (ib >= 0) {
                            tTriplets.emplace_back(ib, ib, w);
                            if (ia < 0) {
                                rhsU(ib) += w * tutteUvs[va].x();
                                rhsV(ib) += w * tutteUvs[va].y();
                            }
                        }
                    }
                }
                Eigen::SparseMatrix<double> tMat((int)interiorCount, (int)interiorCount);
                tMat.setFromTriplets(tTriplets.begin(), tTriplets.end());
                Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>, Eigen::Lower> tSolver;
                tSolver.compute(tMat);
                if (tSolver.info() == Eigen::Success) {
                    const Eigen::VectorXd su = tSolver.solve(rhsU);
                    const Eigen::VectorXd sv = tSolver.solve(rhsV);
                    if (tSolver.info() == Eigen::Success && su.allFinite() && sv.allFinite()) {
                        for (size_t v = 0; v < vCount; ++v) {
                            if (interiorIdx[v] >= 0)
                                tutteUvs[v] = Vector2(su(interiorIdx[v]), sv(interiorIdx[v]));
                        }
                        if (countFlippedTriangles(tris, tutteUvs, flipFloor) == 0) {
                            uvs.swap(tutteUvs);
                            runGuardedArap(vCount, pinA, tris, meanTriArea, 8, &uvs);
                        }
                    }
                }
            } else if (countFlippedTriangles(tris, tutteUvs, flipFloor) == 0) {
                uvs.swap(tutteUvs);
                runGuardedArap(vCount, pinA, tris, meanTriArea, 8, &uvs);
            }
        }

        // Normalize chart UV area strictly to its 3D surface area for uniform texel density.
        double totalUvArea = 0.0;
        for (const LocalTri& t : tris)
            totalUvArea += std::fabs(signedArea2D(uvs[t.v[0]], uvs[t.v[1]], uvs[t.v[2]]));
        if (totalUvArea > 1e-24 && total3dArea > 1e-24) {
            const double uniformScale = std::sqrt(total3dArea / totalUvArea);
            for (Vector2& uv : uvs)
                uv = uv * uniformScale;
        }

        *outUvs = std::move(uvs);
        return true;
    }

    bool flattenChart(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces,
        const std::vector<FaceGeom>& faceGeoms,
        const std::vector<size_t>& chartFaces,
        std::vector<std::vector<Vector2>>* chartFaceUvs,
        int relaxIterations = 0)
    {
        chartFaceUvs->clear();
        if (chartFaces.empty())
            return false;
        chartFaceUvs->resize(chartFaces.size());

        if (1 == chartFaces.size()) {
            const size_t f = chartFaces[0];
            (*chartFaceUvs)[0] = fallbackPlanarFaceUvs(vertices, faces[f], faceGeoms[f]);
            return true;
        }

        std::vector<size_t> localToGlobal;
        std::unordered_map<size_t, size_t> globalToLocal;
        localToGlobal.reserve(chartFaces.size() * 2);
        for (size_t f : chartFaces) {
            for (size_t gv : faces[f]) {
                if (globalToLocal.find(gv) == globalToLocal.end()) {
                    globalToLocal[gv] = localToGlobal.size();
                    localToGlobal.push_back(gv);
                }
            }
        }
        const size_t vCount = localToGlobal.size();
        std::vector<Vector3> localPos(vCount);
        Vector3 normalSum;
        Vector3 centerSum;
        for (size_t i = 0; i < vCount; ++i) {
            localPos[i] = vertices[localToGlobal[i]];
            centerSum = centerSum + localPos[i];
        }
        const Vector3 center = centerSum / (double)vCount;
        for (size_t f : chartFaces) {
            if (faceGeoms[f].valid)
                normalSum = normalSum + faceGeoms[f].normal * faceGeoms[f].area;
        }
        const Vector3 avgNormal = safeNormalize(normalSum, Vector3(0.0, 0.0, 1.0));
        Vector3 eU = std::fabs(avgNormal.x()) < 0.9 ? Vector3(1.0, 0.0, 0.0) : Vector3(0.0, 1.0, 0.0);
        eU = safeNormalize(eU - avgNormal * Vector3::dotProduct(eU, avgNormal), Vector3(1.0, 0.0, 0.0));
        const Vector3 eV = Vector3::crossProduct(avgNormal, eU);

        std::vector<Vector2> uvInit(vCount);
        for (size_t i = 0; i < vCount; ++i) {
            const Vector3 rel = localPos[i] - center;
            uvInit[i] = Vector2(Vector3::dotProduct(rel, eU), Vector3::dotProduct(rel, eV));
        }

        // Build triangulated chart matching packUvCharts fan diagonal (0, 2) on quads.
        std::vector<LocalTri> tris;
        tris.reserve(chartFaces.size() * 2);
        double total3dArea = 0.0;
        double minNormalDot = 1.0;
        for (size_t f : chartFaces) {
            const auto& face = faces[f];
            if (face.size() < 3)
                continue;
            if (faceGeoms[f].valid)
                minNormalDot = std::min(minNormalDot, Vector3::dotProduct(faceGeoms[f].normal, avgNormal));

            const auto addLocalTri = [&](size_t a, size_t b, size_t c) {
                LocalTri t {};
                t.v[0] = globalToLocal[a];
                t.v[1] = globalToLocal[b];
                t.v[2] = globalToLocal[c];
                const Vector3& p0 = localPos[t.v[0]];
                const Vector3& p1 = localPos[t.v[1]];
                const Vector3& p2 = localPos[t.v[2]];
                const Vector3 e10 = p1 - p0;
                const Vector3 e20 = p2 - p0;
                const Vector3 cr = Vector3::crossProduct(e10, e20);
                const double twiceA = cr.length();
                t.area3d = 0.5 * twiceA;
                total3dArea += t.area3d;
                const double len10 = e10.length();
                if (len10 > 1e-18 && twiceA > 1e-24) {
                    const Vector3 ex = e10 / len10;
                    const Vector3 ez = cr / twiceA;
                    const Vector3 ey = Vector3::crossProduct(ez, ex);
                    t.x[0] = 0.0;
                    t.y[0] = 0.0;
                    t.x[1] = len10;
                    t.y[1] = 0.0;
                    t.x[2] = Vector3::dotProduct(e20, ex);
                    t.y[2] = Vector3::dotProduct(e20, ey);
                } else {
                    t.x[0] = 0.0;
                    t.y[0] = 0.0;
                    t.x[1] = 1e-6;
                    t.y[1] = 0.0;
                    t.x[2] = 0.0;
                    t.y[2] = 1e-6;
                }
                for (int m = 0; m < 3; ++m) {
                    const int nxt = (m + 1) % 3;
                    const int prv = (m + 2) % 3;
                    const double ax = t.x[nxt] - t.x[m];
                    const double ay = t.y[nxt] - t.y[m];
                    const double bx = t.x[prv] - t.x[m];
                    const double by = t.y[prv] - t.y[m];
                    const double cross2d = std::fabs(ax * by - ay * bx);
                    const double dot2d = ax * bx + ay * by;
                    const double cval = cross2d > 1e-24 ? (dot2d / cross2d) : 1.0;
                    t.cotan[m] = std::max(1e-4, std::min(100.0, cval));
                }
                tris.push_back(t);
            };

            for (size_t k = 1; k + 1 < face.size(); ++k)
                addLocalTri(face[0], face[k], face[k + 1]);
        }

        if (tris.empty() || !(total3dArea > 1e-24)) {
            for (size_t ci = 0; ci < chartFaces.size(); ++ci)
                (*chartFaceUvs)[ci] = fallbackPlanarFaceUvs(vertices, faces[chartFaces[ci]], faceGeoms[chartFaces[ci]]);
            return true;
        }

        std::vector<size_t> boundaryLoop;
        const bool isDisk = extractChartBoundaryDisk(vCount, tris, &boundaryLoop);
        const double meanTriArea = total3dArea / (double)tris.size();
        if (isDisk && minNormalDot > 0.997 && countFlippedTriangles(tris, uvInit, 1e-10 * meanTriArea) == 0) {
            for (size_t ci = 0; ci < chartFaces.size(); ++ci) {
                const auto& f = faces[chartFaces[ci]];
                auto& out = (*chartFaceUvs)[ci];
                out.reserve(f.size());
                for (size_t gv : f)
                    out.push_back(uvInit[globalToLocal[gv]]);
            }
            return true;
        }

        std::vector<Vector2> solvedUvs;
        if (isDisk
            && solveLscmAndArap(localPos, tris, boundaryLoop, uvInit, total3dArea, &solvedUvs,
                relaxIterations)) {
            for (size_t ci = 0; ci < chartFaces.size(); ++ci) {
                const auto& f = faces[chartFaces[ci]];
                auto& out = (*chartFaceUvs)[ci];
                out.reserve(f.size());
                for (size_t gv : f)
                    out.push_back(solvedUvs[globalToLocal[gv]]);
            }
            return true;
        }

        // Defensive fallback if an unusual input mesh prevents clean disk boundary extraction.
        for (size_t ci = 0; ci < chartFaces.size(); ++ci)
            (*chartFaceUvs)[ci] = fallbackPlanarFaceUvs(vertices, faces[chartFaces[ci]], faceGeoms[chartFaces[ci]]);
        return true;
    }

} // namespace

bool unwrapAppearanceUvs(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    double sharpEdgeDegrees,
    std::vector<std::vector<Vector2>>* faceUvs,
    std::vector<Vector2>* vertexUvs,
    const std::vector<int>* faceMaterialIds,
    std::vector<int>* chartOfFace,
    int relaxIterations)
{
    if (nullptr == faceUvs || vertices.empty() || faces.empty())
        return false;

    std::vector<FaceGeom> faceGeoms(faces.size());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, faces.size()), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t f = range.begin(); f != range.end(); ++f)
            faceGeoms[f] = computeFaceGeom(vertices, faces[f]);
    });

    const double creaseDeg = std::max(25.0, std::min(sharpEdgeDegrees > 0.0 ? sharpEdgeDegrees : 45.0, 48.0));
    const double creaseRad = creaseDeg * kPi / 180.0;
    std::vector<std::vector<DualEdge>> dualAdj;
    double avgEdgeLength = 1.0;
    buildDualAdjacency(vertices, faces, faceGeoms, creaseRad, faceMaterialIds, &dualAdj, &avgEdgeLength);

    const std::vector<std::vector<size_t>> charts = segmentDiskCharts(
        vertices, faces, faceGeoms, dualAdj, avgEdgeLength, creaseRad, faceMaterialIds);
    if (charts.empty())
        return false;

    // The partition this function already had: one chart per entry of charts, -1 for
    // a face that segmentDiskCharts left out.
    if (nullptr != chartOfFace) {
        chartOfFace->assign(faces.size(), -1);
        for (size_t ci = 0; ci < charts.size(); ++ci) {
            for (const size_t f : charts[ci]) {
                if (f < chartOfFace->size())
                    (*chartOfFace)[f] = (int)ci;
            }
        }
    }

    std::vector<std::vector<std::vector<Vector2>>> perChartFaceUvs(charts.size());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, charts.size()), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t ci = range.begin(); ci != range.end(); ++ci)
            flattenChart(vertices, faces, faceGeoms, charts[ci], &perChartFaceUvs[ci], relaxIterations);
    });

    // Separate distinct charts sequentially along U by a scale-invariant margin so packUvCharts
    // preserves chart boundaries while shared edges inside each chart agree identically.
    faceUvs->assign(faces.size(), {});
    double cursorU = 0.0;
    for (size_t ci = 0; ci < charts.size(); ++ci) {
        const auto& chartFaces = charts[ci];
        auto& chartUvs = perChartFaceUvs[ci];
        double minU = std::numeric_limits<double>::max();
        double maxU = -std::numeric_limits<double>::max();
        double minV = std::numeric_limits<double>::max();
        double maxV = -std::numeric_limits<double>::max();
        bool have = false;
        for (const auto& fUvs : chartUvs) {
            for (const Vector2& uv : fUvs) {
                if (!std::isfinite(uv.x()) || !std::isfinite(uv.y()))
                    continue;
                minU = have ? std::min(minU, uv.x()) : uv.x();
                maxU = have ? std::max(maxU, uv.x()) : uv.x();
                minV = have ? std::min(minV, uv.y()) : uv.y();
                maxV = have ? std::max(maxV, uv.y()) : uv.y();
                have = true;
            }
        }
        const double shiftU = have ? (cursorU - minU) : cursorU;
        const double shiftV = have ? (-minV) : 0.0;
        const double spanU = have ? std::max(avgEdgeLength * 0.5, maxU - minU) : avgEdgeLength;
        for (size_t k = 0; k < chartFaces.size(); ++k) {
            const size_t f = chartFaces[k];
            (*faceUvs)[f].reserve(chartUvs[k].size());
            for (const Vector2& uv : chartUvs[k]) {
                (*faceUvs)[f].push_back(Vector2(uv.x() + shiftU, uv.y() + shiftV));
            }
        }
        const double chartGap = std::max(4.0 * avgEdgeLength, 0.25 * spanU);
        cursorU += spanU + chartGap;
    }

    if (nullptr != vertexUvs) {
        vertexUvs->assign(vertices.size(), Vector2(0.0, 0.0));
        std::vector<char> assigned(vertices.size(), 0);
        for (size_t f = 0; f < faces.size(); ++f) {
            const auto& face = faces[f];
            const auto& fUvs = (*faceUvs)[f];
            if (fUvs.size() != face.size())
                continue;
            for (size_t k = 0; k < face.size(); ++k) {
                const size_t v = face[k];
                if (v < vertices.size() && !assigned[v]) {
                    (*vertexUvs)[v] = fUvs[k];
                    assigned[v] = 1;
                }
            }
        }
    }

    return true;
}

}
