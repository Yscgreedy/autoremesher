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
#ifndef AUTO_REMESHER_QUAD_CREASE_SMOOTHER_H
#define AUTO_REMESHER_QUAD_CREASE_SMOOTHER_H

#include <AutoRemesher/FeaturePolicy>
#include <AutoRemesher/Vector3>
#include <core/extract/quadextractor_internal.h>
#include <cstddef>
#include <map>
#include <span>
#include <utility>
#include <vector>

class AxisAlignedBoudingBoxTree;

namespace AutoRemesher {

struct SmoothEdgeAdjacency {
    size_t count = 0;
    size_t f0 = 0;
    size_t f1 = 0;
};

bool isSourceVerifiedCreaseEdge(const Vector3& midpoint,
    double probeRadius,
    double sourceCos,
    std::span<const Vector3> sourceVertices,
    std::span<const std::vector<size_t>> sourceTriangles,
    AxisAlignedBoudingBoxTree& tree);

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
    std::vector<std::vector<size_t>>* creaseNeighbors = nullptr);

detail::RemeshedCreaseData buildSourceCreaseData(std::span<const Vector3> remeshedVertices,
    std::span<const std::vector<size_t>> remeshedPolygons,
    const detail::CleanupAdjacency& adj,
    const std::vector<Vector3>* sourceVertices,
    const std::vector<std::vector<size_t>>* sourceTriangles,
    AxisAlignedBoudingBoxTree* tree,
    double averageEdgeLength,
    double sharpEdgeDegrees,
    FeaturePolicy featurePolicy,
    bool relaxBelowNominal = true);

} // namespace AutoRemesher

#endif
