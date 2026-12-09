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
#ifndef AUTO_REMESHER_GEOM_MESH_CLEANUP_H
#define AUTO_REMESHER_GEOM_MESH_CLEANUP_H

// #190 Stage 1 item 2: the vertex-level input repairs that the face-level passes
// in MeshSeparator cannot express.  Both functions keep `sourceFaces` in step
// with `triangles`, so the caller can still map every surviving face back to the
// file it came from, and both are deterministic: an input record and its
// diagnostics reproduce byte for byte.

#include <AutoRemesher/MeshSeparator>
#include <AutoRemesher/Vector3>
#include <cstddef>
#include <vector>

namespace AutoRemesher::meshcleanup {

// Weld boundary vertices that lie within `toleranceFraction` of the bounding-box
// diagonal of one another, then drop the triangles that lost a corner to the
// merge.  An exporter that splits a seam writes two coincident border vertices,
// and the mesh then reads as two open shells even though the surface is closed;
// this is the pass that puts them back together.  Merging is confined to the
// boundary, which is where a crack lives: an interior vertex that coincides with
// a border vertex is a T-junction the surface deliberately has, and welding it
// would fold a sheet onto itself.
//
// `vertices` is compacted in place to the survivors, so `survivingSourceVertices`
// receives one original index per surviving vertex when the caller asks for it.
// The caller needs that mapping to compact the per-vertex channels (normals,
// density weights, skin influences) the geometry layer does not own.
void stitchBoundaryCracks(std::vector<Vector3>& vertices,
    std::vector<std::vector<size_t>>& triangles,
    std::vector<size_t>& sourceFaces,
    double toleranceFraction,
    PreprocessCleanupStats& stats,
    std::vector<size_t>* survivingSourceVertices = nullptr);

// Resolve edges shared by more than two triangles.  Exact duplicate triangles go
// first, because a doubled patch reports every edge of itself as non-manifold and
// one deletion fixes six of them.  What remains is a pinch: two sheets joined
// along one edge, where the extra faces are fins.  For every remaining edge with
// more than two faces, the pair of oppositely wound faces with the largest
// combined area is kept -- that is the pairing a consistently oriented surface
// produces -- falling back to the two largest faces when every incident face
// shares one winding; ties go to the lexicographically smallest (forward,
// reverse) face index pair.  The excess faces are then dropped unconditionally,
// so the edge reads as manifold once the pass returns.  Dropping a pinched-sheet
// sliver can therefore open a small slit -- a 4-face pinch whose other edges are
// interior is the usual case -- and the downstream hole-fill pass in
// MeshSeparator::cleanupTriangles is what closes it.
void repairNonManifoldEdges(const std::vector<Vector3>& vertices,
    std::vector<std::vector<size_t>>& triangles,
    std::vector<size_t>& sourceFaces,
    PreprocessCleanupStats& stats);

} // namespace AutoRemesher::meshcleanup

#endif // AUTO_REMESHER_GEOM_MESH_CLEANUP_H
