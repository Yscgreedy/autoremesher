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

// The span-based entry points of the polygon predicates, kept apart from the
// extractor's shared state so a change here recompiles one small translation unit
// instead of every translation unit that includes the shared-state header.

#include <core/extract/polygonpredicates.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace AutoRemesher::detail {

Vector3 polygonAreaNormal(std::span<const Vector3> vertices,
    std::span<const size_t> face)
{
    return polygonAreaNormalAt(
        [vertices](size_t index) { return vertices[index]; }, face);
}

double polygonAspectRatio(std::span<const Vector3> vertices,
    std::span<const size_t> face,
    double* outLongestSide, size_t* outLongestSideIndex)
{
    return polygonAspectRatioAt(
        [vertices](size_t index) { return vertices[index]; },
        face, outLongestSide, outLongestSideIndex);
}

double quadAspectRatio(const Vector3& p0, const Vector3& p1,
    const Vector3& p2, const Vector3& p3)
{
    const double edges[4] = {
        (p1 - p0).length(), (p2 - p1).length(), (p3 - p2).length(), (p0 - p3).length()
    };
    double shortestSide = edges[0];
    double longestSide = edges[0];
    for (size_t i = 1; i < 4; ++i) {
        shortestSide = std::min(shortestSide, edges[i]);
        longestSide = std::max(longestSide, edges[i]);
    }
    if (!(shortestSide > 0.0) || !(longestSide > 0.0))
        return std::numeric_limits<double>::max();
    return longestSide / shortestSide;
}

double quadCornerOrthogonalityScore(std::span<const Vector3> vertices,
    std::span<const size_t> quad)
{
    if (quad.empty())
        return 0.0;
    double total = 0.0;
    for (size_t i = 0; i < quad.size(); ++i) {
        const size_t h = (i + quad.size() - 1) % quad.size();
        const size_t j = (i + 1) % quad.size();
        const Vector3 left = (vertices[quad[h]] - vertices[quad[i]]).normalized();
        const Vector3 right = (vertices[quad[j]] - vertices[quad[i]]).normalized();
        total += std::abs(Vector3::dotProduct(left, right));
    }
    return -total / (double)quad.size();
}
} // namespace AutoRemesher::detail
