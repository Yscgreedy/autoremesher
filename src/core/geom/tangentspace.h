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
#ifndef AUTO_REMESHER_TANGENTSPACE_H
#define AUTO_REMESHER_TANGENTSPACE_H
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <vector>

namespace AutoRemesher {

// One MikkTSpace-compatible tangent: the direction in the surface and the sign
// of the bitangent, so a normal map is decoded in the same frame it was baked in.
struct UvTangent {
    Vector3 direction;
    double handedness = 1.0;
};

// Per-face-corner tangents from the UV map.  A corner's raw tangent comes from
// the UV gradient of the triangle it belongs to; corners that share a vertex and
// a UV coordinate are averaged, so a UV seam (same vertex, different UV) keeps
// two frames and an island's interior stays smooth.  Degenerate UV triangles and
// zero-length gradients fall back to an edge projected into the tangent plane, so
// every returned tangent is finite, unit length and orthogonal to the vertex
// normal.
class TangentSpace {
public:
    // faceUvs is per face corner (the layout the OBJ writer calls "corner");
    // vertexUvs is the fallback when a face has no corner UVs.  vertexNormals
    // must have one entry per vertex.  faceCornerNormals (optional, #100) is
    // the split-normal channel: when set and aligned per face it replaces the
    // vertex normal at that corner, so a hard edge gets one tangent frame per
    // side instead of averaging across the crease.
    static std::vector<std::vector<UvTangent>> computeFaceCorners(
        const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces,
        const std::vector<std::vector<Vector2>>& faceUvs,
        const std::vector<Vector2>& vertexUvs,
        const std::vector<Vector3>& vertexNormals,
        const std::vector<std::vector<Vector3>>* faceCornerNormals = nullptr);
};

}

#endif
