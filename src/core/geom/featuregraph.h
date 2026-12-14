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
#ifndef AUTO_REMESHER_FEATURE_GRAPH_H
#define AUTO_REMESHER_FEATURE_GRAPH_H

#include <AutoRemesher/Vector3>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace AutoRemesher {

enum class FeatureEdgeKind : uint8_t {
    None = 0,
    Crease = 1,
    MaterialBoundary = 2,
    OpenBoundary = 4
};

struct FeatureSegment {
    Vector3 a;
    Vector3 b;
    Vector3 tangent;
    uint8_t kindMask = 0;
    size_t polylineId = 0;
};

struct FeaturePolyline {
    std::vector<Vector3> points;
    uint8_t kindMask = 0;
    bool closed = false;
};

struct FeatureCorner {
    Vector3 position;
    uint8_t kindMask = 0;
    size_t degree = 0;
};

struct FeatureQueryHit {
    bool valid = false;
    Vector3 point;
    Vector3 tangent;
    double distanceSquared = 0.0;
    uint8_t kindMask = 0;
    bool isCorner = false;
    // Identity of the polyline the matched segment belongs to, so a caller can ask
    // for "the point on *this* crease" instead of "the nearest point on any crease".
    size_t polylineId = 0;
};

// Explicit feature skeleton extracted from the un-decimated source mesh
// (sharp/medium creases, material boundaries, open boundaries) with flat BVH
// spatial acceleration for deterministic nearest-segment and corner queries.
class FeatureGraph {
public:
    struct BvhNode {
        Vector3 minBound;
        Vector3 maxBound;
        size_t left = 0;
        size_t right = 0;
        size_t start = 0;
        size_t count = 0;
    };

    static FeatureGraph extract(
        std::span<const Vector3> vertices,
        std::span<const std::vector<size_t>> triangles,
        double creaseDegrees,
        const std::vector<int>* faceMaterialIds = nullptr,
        double cornerTurnDegrees = 35.0);

    bool empty() const
    {
        return m_segments.empty() && m_corners.empty();
    }

    const std::vector<FeaturePolyline>& polylines() const
    {
        return m_polylines;
    }

    const std::vector<FeatureCorner>& corners() const
    {
        return m_corners;
    }

    const std::vector<FeatureSegment>& segments() const
    {
        return m_segments;
    }

    bool queryNearestSegment(const Vector3& p, double maxRadius, FeatureQueryHit* hit) const;
    bool queryNearestCorner(const Vector3& p, double maxRadius, Vector3* cornerPos, double* distSq = nullptr) const;

private:
    std::vector<FeaturePolyline> m_polylines;
    std::vector<FeatureCorner> m_corners;
    std::vector<FeatureSegment> m_segments;
    std::vector<size_t> m_segmentOrder;
    std::vector<BvhNode> m_segmentBvh;
    std::vector<size_t> m_cornerOrder;
    std::vector<BvhNode> m_cornerBvh;

    void buildBvh();
};

} // namespace AutoRemesher

#endif
