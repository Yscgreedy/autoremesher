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
#ifndef AUTO_REMESHER_QEX_EXTRACTOR_H
#define AUTO_REMESHER_QEX_EXTRACTOR_H

#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <cstddef>
#include <vector>

namespace AutoRemesher {

struct QExResult {
    std::vector<Vector3> vertices;
    std::vector<Vector2> vertexUvs;
    std::vector<std::vector<size_t>> polygons;
    size_t unfoldedTriangles = 0;
    size_t validTriangles = 0;
    size_t invalidTriangles = 0;
    size_t invalidTransforms = 0;
    size_t halfEdges = 0;
    size_t dropInvalidFace = 0;
    size_t dropInvalidTransform = 0;
    size_t dropNoExit = 0;
    size_t dropNoQEnd = 0;
    size_t skippedLoops = 0;
};

// Extracts closed quad-dominant polygons directly in seamless UV space by
// locating integer lattice points and tracing integer grid half-edges across
// non-inverted triangles without spatial PositionKey welding.
bool extractQuadMeshQEx(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles,
    const std::vector<std::vector<Vector2>>& triangleUvs,
    QExResult* result);

} // namespace AutoRemesher

#endif
