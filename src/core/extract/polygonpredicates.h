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

// Polygon predicates the cleanup passes test every candidate quad against: area
// normal, aspect ratio, corner orthogonality and the crease cosine threshold.
//
// They live here rather than in quadextractor_internal.h because the shared-state
// header is what the sibling translation units recompile on every edit, and these
// are pure functions of a position table - the shape, not the extractor's state.
// The two templated forms stay in a header because callers pass a lambda that
// overrides one vertex's position, which a span of vertices cannot express.
#ifndef AUTO_REMESHER_QUAD_POLYGON_PREDICATES_H
#define AUTO_REMESHER_QUAD_POLYGON_PREDICATES_H

#include <AutoRemesher/Vector3>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <numbers>
#include <span>

namespace AutoRemesher::detail {

inline bool hasRepeatedVertices(std::span<const size_t> face)
{
    for (size_t i = 0; i < face.size(); ++i) {
        for (size_t j = i + 1; j < face.size(); ++j) {
            if (face[i] == face[j])
                return true;
        }
    }
    return false;
}

template <typename PositionFn>
inline Vector3 polygonAreaNormalAt(PositionFn&& positionOf, std::span<const size_t> face)
{
    Vector3 normal;
    if (face.size() < 3)
        return normal;
    const Vector3 origin = positionOf(face[0]);
    for (size_t i = 1; i + 1 < face.size(); ++i) {
        normal += Vector3::crossProduct(positionOf(face[i]) - origin,
            positionOf(face[i + 1]) - origin);
    }
    return normal;
}

Vector3 polygonAreaNormal(std::span<const Vector3> vertices,
    std::span<const size_t> face);

template <typename PositionFn>
inline double polygonAspectRatioAt(PositionFn&& positionOf, std::span<const size_t> face,
    double* outLongestSide = nullptr, size_t* outLongestSideIndex = nullptr)
{
    const double infiniteAspect = std::numeric_limits<double>::max();
    double shortestSide = infiniteAspect;
    double longestSide = 0.0;
    size_t longestSideIndex = 0;
    const size_t count = face.size();
    for (size_t i = 0; i < count; ++i) {
        const double length = (positionOf(face[i]) - positionOf(face[(i + 1) % count])).length();
        if (length > longestSide) {
            longestSide = length;
            longestSideIndex = i;
        }
        if (length < shortestSide)
            shortestSide = length;
    }
    if (nullptr != outLongestSide)
        *outLongestSide = longestSide;
    if (nullptr != outLongestSideIndex)
        *outLongestSideIndex = longestSideIndex;
    if (count < 3 || !(shortestSide > 0.0) || !(longestSide > 0.0))
        return infiniteAspect;
    return longestSide / shortestSide;
}

double polygonAspectRatio(std::span<const Vector3> vertices,
    std::span<const size_t> face,
    double* outLongestSide = nullptr, size_t* outLongestSideIndex = nullptr);

double quadAspectRatio(const Vector3& p0, const Vector3& p1,
    const Vector3& p2, const Vector3& p3);

double quadCornerOrthogonalityScore(std::span<const Vector3> vertices,
    std::span<const size_t> quad);

// The cosine a dihedral angle has to fall below to count as a crease.  A
// non-positive threshold can never be a crease, which is what -2.0 spells.
inline double creaseCosThreshold(double sharpEdgeDegrees, double maxDegrees = 0.0)
{
    if (!(sharpEdgeDegrees > 0.0))
        return -2.0;
    const double deg = maxDegrees > 0.0 ? std::min(sharpEdgeDegrees, maxDegrees) : sharpEdgeDegrees;
    const double kPi = std::numbers::pi;
    return std::cos(deg * (kPi / 180.0));
}

} // namespace AutoRemesher::detail

#endif // AUTO_REMESHER_QUAD_POLYGON_PREDICATES_H
