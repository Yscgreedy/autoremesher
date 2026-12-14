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

// Valence raising: switches shared diagonals between high-valence vertices
// when switching keeps the mesh manifold and does not duplicate a face.

#include <algorithm>
#include <cmath>
#include <core/base/logging.h>
#include <core/extract/quadcreasesmoother.h>
#include <core/extract/quadextractor_impl.h>
#include <core/extract/quadextractor_internal.h>
#include <limits>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
namespace AutoRemesher {

void QuadExtractor::Impl::switchHighValenceEdges()
{
    if (output.vertices.empty() || output.polygons.empty())
        return;

    using Edge = std::pair<size_t, size_t>;
    const auto edgeOf = [](size_t a, size_t b) {
        return std::make_pair(std::min(a, b), std::max(a, b));
    };
    const auto findDirectedEdge = [](const std::vector<size_t>& face, size_t from, size_t to) {
        for (size_t i = 0; i < face.size(); ++i) {
            if (from == face[i] && to == face[(i + 1) % face.size()])
                return i;
        }
        return face.size();
    };
    const auto valenceScore = [](size_t valence) {
        return valence > 4 ? (int)(valence - 4) : (int)(4 - valence);
    };

    // Two quads sharing an edge make a hexagon with three diagonals, the shared
    // edge being one of them. Switching to another diagonal takes one neighbor
    // away from each end of the shared edge and hands one to each end of the new
    // diagonal, no point is added, removed or moved
    size_t switchNum = 0;
    std::unordered_set<size_t> switchedVertices;
    const size_t vertexCount = output.vertices.size();
    auto hasNbr = [](const std::vector<uint32_t>& vec, size_t val) { return std::find(vec.begin(), vec.end(), static_cast<uint32_t>(val)) != vec.end(); };
    detail::CleanupAdjacency adj;
    adj.rebuild(vertexCount, output.polygons, false);
    const detail::RemeshedCreaseData creaseData = buildSourceCreaseData(
        output.vertices, output.polygons, adj,
        projectionVertices(), projectionTriangles(), projectionTree(), 0.0, ctrl.options.sharpEdgeDegrees,
        ctrl.options.featurePolicy, false);
    std::unordered_set<uint64_t> existingFaces;
    existingFaces.reserve(output.polygons.size());
    for (const auto& face : output.polygons)
        existingFaces.insert(detail::canonicalFaceHash(face));

    for (size_t round = 0;; ++round) {
        if (round > 0)
            adj.rebuild(vertexCount, output.polygons, false);
        const auto& vertexNeighbors = adj.vertexNeighbors;

        // A second switch reaching into the same hexagon would work off the face
        // indices and the valences the first one left behind
        size_t roundSwitchNum = 0;
        for (const size_t runIdx : adj.interiorRuns) {
            const uint64_t key = adj.edgeEntries[runIdx].key;
            const size_t a = static_cast<size_t>(key >> 32);
            const size_t b = static_cast<size_t>(key & 0xffffffffu);
            const size_t aValence = vertexNeighbors[a].size();
            const size_t bValence = vertexNeighbors[b].size();
            if (aValence <= 4 || bValence <= 4)
                continue;
            if (adj.isBorder[a] || adj.isBorder[b])
                continue;
            if (creaseData.isCreaseEdge(a, b))
                continue;

            size_t first = adj.edgeEntries[runIdx].face;
            size_t second = adj.edgeEntries[runIdx + 1].face;
            if (4 != output.polygons[first].size()
                || 4 != output.polygons[second].size())
                continue;
            size_t firstEntry = findDirectedEdge(output.polygons[first], a, b);
            if (firstEntry >= output.polygons[first].size()) {
                std::swap(first, second);
                firstEntry = findDirectedEdge(output.polygons[first], a, b);
            }
            const size_t secondEntry = findDirectedEdge(output.polygons[second], b, a);
            if (firstEntry >= output.polygons[first].size()
                || secondEntry >= output.polygons[second].size())
                continue;

            // The hexagon runs b, c, d, a, e, f, keeping the winding of both quads
            const auto& firstFace = output.polygons[first];
            const auto& secondFace = output.polygons[second];
            const size_t c = firstFace[(firstEntry + 2) % 4];
            const size_t d = firstFace[(firstEntry + 3) % 4];
            const size_t e = secondFace[(secondEntry + 2) % 4];
            const size_t f = secondFace[(secondEntry + 3) % 4];
            const std::unordered_set<size_t> hexagon = { a, b, c, d, e, f };
            if (6 != hexagon.size())
                continue;
            bool anyTouched = false;
            for (const auto& vertex : hexagon) {
                if (adj.touched[vertex]) {
                    anyTouched = true;
                    break;
                }
            }
            if (anyTouched)
                continue;

            const Vector3 oldNormal = detail::polygonAreaNormal(output.vertices, firstFace)
                + detail::polygonAreaNormal(output.vertices, secondFace);
            const double oldMaxAspect = ctrl.options.maximumAspect > 0.0
                ? std::max(detail::polygonAspectRatio(output.vertices, firstFace),
                      detail::polygonAspectRatio(output.vertices, secondFace))
                : 0.0;
            const int oldValenceScore = valenceScore(aValence) + valenceScore(bValence);

            int bestGain = 0;
            double bestShape = 0.0;
            std::vector<size_t> bestFace1;
            std::vector<size_t> bestFace2;
            for (size_t candidate = 0; candidate < 2; ++candidate) {
                const size_t x = 0 == candidate ? c : d;
                const size_t y = 0 == candidate ? e : f;
                if (adj.isBorder[x] || adj.isBorder[y])
                    continue;
                // The new diagonal would land on an edge which is already there
                if (hasNbr(vertexNeighbors[x], y))
                    continue;
                const size_t xValence = vertexNeighbors[x].size();
                const size_t yValence = vertexNeighbors[y].size();
                const int gain = oldValenceScore + valenceScore(xValence) + valenceScore(yValence)
                    - (valenceScore(aValence - 1) + valenceScore(bValence - 1)
                        + valenceScore(xValence + 1) + valenceScore(yValence + 1));
                if (gain <= 0)
                    continue;
                std::vector<size_t> face1 = 0 == candidate
                    ? std::vector<size_t> { c, d, a, e }
                    : std::vector<size_t> { d, a, e, f };
                std::vector<size_t> face2 = 0 == candidate
                    ? std::vector<size_t> { e, f, b, c }
                    : std::vector<size_t> { f, b, c, d };
                const Vector3 n1Area = detail::polygonAreaNormal(output.vertices, face1);
                const Vector3 n2Area = detail::polygonAreaNormal(output.vertices, face2);
                if (Vector3::dotProduct(oldNormal, n1Area) <= 0.0
                    || Vector3::dotProduct(oldNormal, n2Area) <= 0.0)
                    continue;
                if (ctrl.options.maximumAspect > 0.0) {
                    const double switchLimit = std::max(2.5 * ctrl.options.maximumAspect, oldMaxAspect);
                    const double newMaxAspect = std::max(
                        detail::polygonAspectRatio(output.vertices, face1),
                        detail::polygonAspectRatio(output.vertices, face2));
                    if (newMaxAspect > switchLimit)
                        continue;
                }
                if (existingFaces.contains(detail::canonicalFaceHash(face1))
                    || existingFaces.contains(detail::canonicalFaceHash(face2)))
                    continue;
                const double shape = detail::quadCornerOrthogonalityScore(output.vertices, face1)
                    + detail::quadCornerOrthogonalityScore(output.vertices, face2);
                if (gain < bestGain || (gain == bestGain && shape <= bestShape))
                    continue;
                bestGain = gain;
                bestShape = shape;
                bestFace1 = std::move(face1);
                bestFace2 = std::move(face2);
            }
            if (bestFace1.empty())
                continue;

            existingFaces.erase(detail::canonicalFaceHash(firstFace));
            existingFaces.erase(detail::canonicalFaceHash(secondFace));
            existingFaces.insert(detail::canonicalFaceHash(bestFace1));
            existingFaces.insert(detail::canonicalFaceHash(bestFace2));
            output.polygons[first] = std::move(bestFace1);
            output.polygons[second] = std::move(bestFace2);
            for (const auto& hv : hexagon)
                adj.touched[hv] = 1;
            switchedVertices.insert(hexagon.begin(), hexagon.end());
            ++roundSwitchNum;
        }

        if (0 == roundSwitchNum)
            break;
        switchNum += roundSwitchNum;
    }

    if (0 == switchNum)
        return;

    Log::write(Log::Debug, "Switch high valence edges:" + std::to_string(switchNum));
    rebuildHalfEdges();

    // The switched quads kept their points, pull the reconnected patches back
    // into shape
    smoothAroundVertices(switchedVertices, 3, 5);
}

}
