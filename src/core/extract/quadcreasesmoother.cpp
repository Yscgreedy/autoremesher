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
#include <core/extract/quadcreasesmoother.h>

#include <algorithm>
#include <axisalignedboundingbox.h>
#include <axisalignedboundingboxtree.h>
#include <cmath>

namespace AutoRemesher {

namespace {

    void effectiveCreaseCos(double sharpEdgeDegrees, bool relaxBelowNominal,
        FeaturePolicy featurePolicy, double* remeshCos, double* sourceCos)
    {
        // Hard-surface runs guard bevels slightly below nominal during smoothing so
        // 35 deg reference creases survive; topology cleanup passes pass
        // relaxBelowNominal=false to respect the exact configured angle without
        // freezing shallow fans.  #230: the guard follows the preset-selected
        // FeaturePolicy, not a magic sharpEdgeDegrees threshold.
        if (sharpEdgeDegrees <= 0.0) {
            *remeshCos = -2.0;
            *sourceCos = -2.0;
            return;
        }
        if (relaxBelowNominal && isHardSurface(featurePolicy)) {
            *remeshCos = detail::creaseCosThreshold(sharpEdgeDegrees, 32.0);
            *sourceCos = detail::creaseCosThreshold(sharpEdgeDegrees, 36.0);
        } else {
            *remeshCos = detail::creaseCosThreshold(sharpEdgeDegrees);
            *sourceCos = detail::creaseCosThreshold(sharpEdgeDegrees);
        }
    }

} // namespace

bool isSourceVerifiedCreaseEdge(const Vector3& midpoint,
    double probeRadius,
    double sourceCos,
    std::span<const Vector3> sourceVertices,
    std::span<const std::vector<size_t>> sourceTriangles,
    AxisAlignedBoudingBoxTree& tree)
{
    if (sourceCos < -1.5 || !(probeRadius > 0.0) || sourceTriangles.empty())
        return false;
    AxisAlignedBoudingBox probeBox;
    probeBox.update(::Vector3(midpoint.x() - probeRadius, midpoint.y() - probeRadius, midpoint.z() - probeRadius));
    probeBox.update(::Vector3(midpoint.x() + probeRadius, midpoint.y() + probeRadius, midpoint.z() + probeRadius));
    probeBox.updateCenter();
    static thread_local std::vector<size_t> localTriangles;
    static thread_local std::vector<Vector3> sourceNormals;
    static thread_local std::vector<size_t> outsideHalfCone;
    detail::ScratchTrimGuard<size_t> localTrianglesGuard { localTriangles };
    detail::ScratchTrimGuard<Vector3> sourceNormalsGuard { sourceNormals };
    detail::ScratchTrimGuard<size_t> outsideHalfConeGuard { outsideHalfCone };
    localTriangles.clear();
    tree.query(probeBox, &localTriangles);
    sourceNormals.clear();
    outsideHalfCone.clear();
    const double halfCos = std::sqrt(std::max(0.0, 0.5 * (1.0 + sourceCos)));
    bool hasRef = false;
    Vector3 refNormal;
    for (const size_t triIdx : localTriangles) {
        const auto& tri = sourceTriangles[triIdx];
        const Vector3 tn = Vector3::normal(sourceVertices[tri[0]], sourceVertices[tri[1]], sourceVertices[tri[2]]);
        if (tn.isZero())
            continue;
        if (!hasRef) {
            refNormal = tn;
            hasRef = true;
            sourceNormals.push_back(tn);
            continue;
        }
        const double d = Vector3::dotProduct(refNormal, tn);
        if (d < sourceCos)
            return true;
        const size_t idx = sourceNormals.size();
        sourceNormals.push_back(tn);
        if (d <= halfCos)
            outsideHalfCone.push_back(idx);
    }
    if (outsideHalfCone.empty())
        return false;
    for (const size_t idx : outsideHalfCone) {
        const Vector3& a = sourceNormals[idx];
        for (size_t j = 0; j < sourceNormals.size(); ++j) {
            if (j != idx && Vector3::dotProduct(a, sourceNormals[j]) < sourceCos)
                return true;
        }
    }
    return false;
}

void buildCreaseMask(std::span<const Vector3> remeshedVertices,
    std::span<const std::vector<size_t>> remeshedPolygons,
    const std::map<std::pair<size_t, size_t>, SmoothEdgeAdjacency>& edges,
    std::span<const Vector3> sourceVertices,
    std::span<const std::vector<size_t>> sourceTriangles,
    AxisAlignedBoudingBoxTree& tree,
    double averageEdgeLength,
    double sharpEdgeDegrees,
    FeaturePolicy featurePolicy,
    std::vector<char>* creaseVertexMask,
    std::vector<std::vector<size_t>>* creaseNeighbors)
{
    creaseVertexMask->assign(remeshedVertices.size(), 0);
    if (nullptr != creaseNeighbors)
        creaseNeighbors->assign(remeshedVertices.size(), {});
    if (sharpEdgeDegrees <= 0.0 || averageEdgeLength <= 0.0 || remeshedPolygons.empty())
        return;

    std::vector<Vector3> faceNormals(remeshedPolygons.size());
    for (size_t f = 0; f < remeshedPolygons.size(); ++f)
        faceNormals[f] = detail::polygonAreaNormal(remeshedVertices, remeshedPolygons[f]).normalized();

    double remeshCos = -2.0;
    double sourceCos = -2.0;
    effectiveCreaseCos(sharpEdgeDegrees, true, featurePolicy, &remeshCos, &sourceCos);
    const double probeRadius = 0.35 * averageEdgeLength;
    for (const auto& [edgeKey, edgeInfo] : edges) {
        if (2 != edgeInfo.count)
            continue;
        const Vector3& n0 = faceNormals[edgeInfo.f0];
        const Vector3& n1 = faceNormals[edgeInfo.f1];
        if (n0.isZero() || n1.isZero() || Vector3::dotProduct(n0, n1) >= remeshCos)
            continue;
        const Vector3 mid = 0.5 * (remeshedVertices[edgeKey.first] + remeshedVertices[edgeKey.second]);
        if (isSourceVerifiedCreaseEdge(mid, probeRadius, sourceCos, sourceVertices, sourceTriangles, tree)) {
            const size_t u = edgeKey.first;
            const size_t v = edgeKey.second;
            (*creaseVertexMask)[u] = 1;
            (*creaseVertexMask)[v] = 1;
            if (nullptr != creaseNeighbors) {
                auto& nu = (*creaseNeighbors)[u];
                if (nu.end() == std::find(nu.begin(), nu.end(), v))
                    nu.push_back(v);
                auto& nv = (*creaseNeighbors)[v];
                if (nv.end() == std::find(nv.begin(), nv.end(), u))
                    nv.push_back(u);
            }
        }
    }
}

detail::RemeshedCreaseData buildSourceCreaseData(std::span<const Vector3> remeshedVertices,
    std::span<const std::vector<size_t>> remeshedPolygons,
    const detail::CleanupAdjacency& adj,
    const std::vector<Vector3>* sourceVertices,
    const std::vector<std::vector<size_t>>* sourceTriangles,
    AxisAlignedBoudingBoxTree* tree,
    double averageEdgeLength,
    double sharpEdgeDegrees,
    FeaturePolicy featurePolicy,
    bool relaxBelowNominal)
{
    detail::RemeshedCreaseData data;
    data.vertexIsCrease.assign(remeshedVertices.size(), 0);
    data.vertexNeighbors.resize(remeshedVertices.size());
    double remeshCos = -2.0;
    double sourceCos = -2.0;
    effectiveCreaseCos(sharpEdgeDegrees, relaxBelowNominal, featurePolicy, &remeshCos, &sourceCos);
    if (remeshCos < -1.5 || remeshedPolygons.empty())
        return data;

    if (!(averageEdgeLength > 0.0) && !adj.interiorRuns.empty()) {
        double totalLen = 0.0;
        for (const size_t runIdx : adj.interiorRuns) {
            const uint64_t key = adj.edgeEntries[runIdx].key;
            const size_t a = static_cast<size_t>(key >> 32);
            const size_t b = static_cast<size_t>(key & 0xffffffffu);
            if (a < remeshedVertices.size() && b < remeshedVertices.size())
                totalLen += (remeshedVertices[a] - remeshedVertices[b]).length();
        }
        averageEdgeLength = totalLen / (double)adj.interiorRuns.size();
    }

    const bool hasSource = nullptr != tree && nullptr != sourceVertices
        && nullptr != sourceTriangles && !sourceTriangles->empty() && averageEdgeLength > 0.0;
    const double probeRadius = 0.35 * averageEdgeLength;

    std::vector<Vector3> faceNormals(remeshedPolygons.size());
    for (size_t f = 0; f < remeshedPolygons.size(); ++f)
        faceNormals[f] = detail::polygonAreaNormal(remeshedVertices, remeshedPolygons[f]).normalized();

    for (const size_t runIdx : adj.interiorRuns) {
        const size_t f0 = adj.edgeEntries[runIdx].face;
        const size_t f1 = adj.edgeEntries[runIdx + 1].face;
        const Vector3& n0 = faceNormals[f0];
        const Vector3& n1 = faceNormals[f1];
        if (n0.isZero() || n1.isZero() || Vector3::dotProduct(n0, n1) >= remeshCos)
            continue;
        const uint64_t key = adj.edgeEntries[runIdx].key;
        const size_t a = static_cast<size_t>(key >> 32);
        const size_t b = static_cast<size_t>(key & 0xffffffffu);
        if (a >= remeshedVertices.size() || b >= remeshedVertices.size())
            continue;
        if (hasSource) {
            const Vector3 mid = 0.5 * (remeshedVertices[a] + remeshedVertices[b]);
            if (!isSourceVerifiedCreaseEdge(mid, probeRadius, sourceCos, *sourceVertices, *sourceTriangles, *tree))
                continue;
        }
        const auto edge = a < b ? std::make_pair(a, b) : std::make_pair(b, a);
        if (data.edges.insert(edge).second) {
            data.vertexIsCrease[edge.first] = 1;
            data.vertexIsCrease[edge.second] = 1;
            data.vertexNeighbors[edge.first].push_back(edge.second);
            data.vertexNeighbors[edge.second].push_back(edge.first);
        }
    }
    return data;
}

} // namespace AutoRemesher
