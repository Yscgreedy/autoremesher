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
#ifndef AUTO_REMESHER_GEOM_MESH_TUNNEL_PLUG_H
#define AUTO_REMESHER_GEOM_MESH_TUNNEL_PLUG_H

// Optional genus reduction for AI-generated input.
//
// A marching-cubes or SDF-derived mesh leaves the surface with passages the
// exterior can squeeze through that are one or two triangles wide.  Every one of
// them is a handle, so a 1.3M triangle asset can arrive with genus 153, and a
// parameterization that has to route a chart around 153 handles produces the pole
// counts and the inverted quads the remesher is then blamed for.
//
// The pass splits the problem in two, because the two halves have very different
// reliability:
//
//   1. FINDING the passages is the job of a voxel closing, and only that.  The
//      triangles are voxelised conservatively, the exterior is flood filled from
//      the grid border, everything the outside cannot reach is solid, and the
//      solid is dilated by k cells and eroded by k again.  A passage narrower
//      than 2k cells ends up filled; the cells the closing ADDED are therefore a
//      one blob per sealed passage map of exactly the tunnels, with no surface
//      topology to get right.
//   2. PLUGGING them happens on the input mesh, exactly.  Around each added blob
//      the faces that bound it are deleted, and the loops that leaves are capped
//      with centroids fans.  Deleting an annulus (chi = 0, two boundary loops)
//      and capping both loops with disks changes chi by exactly +2, i.e. one
//      handle less, and the same arithmetic rejects every location that is not an
//      annulus: a ball dropped on a plain piece of wall deletes two disks and is
//      refused rather than flattening the wall for nothing.
//
// Extracting a surface from the closed volume instead -- the obvious design --
// was measured and dropped: the zero level set of a voxel solid is a staircase,
// its area came out 2x the input's and it left hundreds of non-manifold edges,
// while the excision above is exact by construction and leaves every triangle it
// does not plug untouched.

#include <AutoRemesher/Vector3>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace AutoRemesher {

struct TunnelPlugOptions {
    // The pass runs only when the caller asks for it.
    bool simplifyGenus = false;
    // Voxel edge as a multiple of the mesh's median triangle edge.  The closing
    // has to resolve the wall to be useful, and the wall of these assets is about
    // two median edges thick, so the default puts two cells across it.
    double voxelScale = 1.0;
    // Morphological closing radius in cells.  A passage narrower than
    // 2 * sealRadius cells is sealed; at the defaults (radius 2, one cell per
    // median edge) that is every passage up to four median edges wide, which is
    // the noise scale and nothing more.
    size_t sealRadius = 2;
    // The blob is grown by this many cells before the faces that bound it are
    // collected, so the deleted patch carries a flange on each sheet.  Without
    // the flange the patch is a tube with no rim and chi != 0, and the pass
    // refuses it.
    size_t growCells = 1;
    // Blobs smaller than this are voxelisation crumbs, larger ones are a real
    // feature that happens to be narrower than the closing radius.  Both are
    // skipped before any face is touched.
    size_t minBlobCells = 4;
    size_t maxBlobCells = 4096;
    // Hard ceiling on the grid.  A 1.3M triangle asset at the default scale wants
    // about 43M cells on a 64-bit build; a pathological input (a millimetre mesh
    // in a metre box) would ask for billions, so the voxel edge is coarsened until
    // the grid fits and only the coarsened size is reported.
    size_t maxGridCells = 64u * 1000u * 1000u;
    // A cap loop longer than this is not a tunnel mouth any more.
    size_t maxLoopEdges = 256;
};

struct TunnelPlugStats {
    // Resolution the pass actually ran at, after the grid cap coarsened it.
    double voxelSize = 0.0;
    size_t gridCells = 0;
    size_t bandCells = 0;
    size_t solidCells = 0;
    // Cells the closing added.  One blob per sealed passage lives in here.
    size_t sealedCells = 0;
    // Blobs the closing added: candidates, and how many survived the checks.
    size_t tunnelBlobs = 0;
    size_t tunnelsPlugged = 0;
    size_t tunnelFacesRemoved = 0;
    size_t tunnelCapFacesAdded = 0;
    // Cap centroids are new vertices appended after the existing ones; a caller
    // that carries per-vertex channels has to extend its mapping by this many.
    size_t verticesAdded = 0;
    // Rejections, counted by reason so a report can tell "no tunnels here" from
    // "the pass refused everything it found".
    size_t blobsTooSmall = 0;
    size_t blobsTooLarge = 0;
    size_t blobsNotAnAnnulus = 0;
    size_t blobsUncappable = 0;
    // 1 when the rebuild would have split a shell and the whole pass was undone.
    size_t blobsRejectedShellSplit = 0;

    bool any() const
    {
        return tunnelsPlugged > 0 || tunnelFacesRemoved > 0 || tunnelCapFacesAdded > 0;
    }
};

// Plug the narrow passages of `triangles`, keeping the mesh closed and
// edge-manifold.  `sourceFaces` stays in step: the caps inherit the source index
// of the patch they replace.  Returns true when anything changed; `stats` is
// filled either way, so a caller can report a run that found nothing.
bool plugTunnels(std::vector<Vector3>& vertices,
    std::vector<std::vector<size_t>>& triangles,
    std::vector<size_t>& sourceFaces,
    const TunnelPlugOptions& options,
    TunnelPlugStats& stats);

} // namespace AutoRemesher

#endif // AUTO_REMESHER_GEOM_MESH_TUNNEL_PLUG_H
