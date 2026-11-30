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
#ifndef AUTO_REMESHER_UV_UNWRAP_H
#define AUTO_REMESHER_UV_UNWRAP_H

#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <cstddef>
#include <vector>

namespace AutoRemesher {

// chartOfFace, when given, receives the chart each face was unwrapped in, -1 for a
// face that ended up in no chart.  This is the partition the unwrapper had to build
// anyway (a chart is what can be flattened without tearing); handing it over means
// the packer no longer has to infer the same grouping from the UVs it was given, and
// "which chart is this face in" stops being answered twice.
bool unwrapAppearanceUvs(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    double sharpEdgeDegrees,
    std::vector<std::vector<Vector2>>* faceUvs,
    std::vector<Vector2>* vertexUvs = nullptr,
    const std::vector<int>* faceMaterialIds = nullptr,
    std::vector<int>* chartOfFace = nullptr,
    // Extra guarded ARAP iterations per island after the initial flatten; 0 keeps
    // the historical 4.  The pass is rejected if it would flip a triangle, so a
    // larger value can only cost time, not correctness.
    int relaxIterations = 0);

}

#endif
