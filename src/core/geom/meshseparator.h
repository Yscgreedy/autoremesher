/*
 *  Copyright (c) 2020 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved. 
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
#ifndef AUTO_REMESHER_MESH_SEPARATOR_H
#define AUTO_REMESHER_MESH_SEPARATOR_H
#include <AutoRemesher/Vector3>
#include <core/geom/meshtunnelplug.h>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <vector>

namespace AutoRemesher {

struct PreprocessCleanupOptions {
    double removeDebrisRatio = 0.0;
    size_t minIslandFaces = 0;
    bool autoFixWinding = false;
    size_t fillSmallHolesMaxEdges = 0;
    // #190 Stage 1 item 2.  Weld boundary vertices that sit within this fraction
    // of the bounding-box diagonal of one another and drop the triangles that
    // collapse as a result: an exporter that split a seam writes two coincident
    // border vertices, and the mesh then reads as two open shells even though the
    // surface is closed.  0 keeps every vertex exactly as the file wrote it.
    double stitchCracksTolerance = 0.0;
    // Resolve edges with more than two incident faces: keep the pair that closes
    // the surface and drop the fin faces that do not.  Off by default because it
    // deletes triangles; when on, the dropped faces are reported.
    bool repairNonManifoldEdges = false;
    // #190 Stage 1 item 3.  Plug the passages narrower than the mesh's own noise
    // scale, which is where the genus of an AI-generated input comes from.  Off by
    // default: it is a topology edit, and a caller that wants it has to say so.
    TunnelPlugOptions tunnelPlug;

    bool active() const
    {
        return removeDebrisRatio > 0.0 || minIslandFaces > 0 || autoFixWinding
            || fillSmallHolesMaxEdges >= 3 || stitchCracksTolerance > 0.0
            || repairNonManifoldEdges || tunnelPlug.simplifyGenus;
    }
};

struct PreprocessCleanupStats {
    size_t debrisIslandsRemoved = 0;
    size_t debrisFacesRemoved = 0;
    size_t windingIslandsFlipped = 0;
    size_t windingFacesFlipped = 0;
    size_t smallHolesFilled = 0;
    size_t smallHoleFacesAdded = 0;
    // #190: the crack stitch.  Boundary vertices merged, triangles that lost a
    // corner to the merge, and the diagonal fraction the tolerance resolved to.
    size_t stitchedVerticesWelded = 0;
    size_t stitchedFacesCollapsed = 0;
    double stitchTolerance = 0.0;
    // #190: the non-manifold pass.  Duplicate triangles dropped first, then the
    // excess faces of every >2-face edge, and how many such edges were seen.
    size_t nonManifoldEdgesRepaired = 0;
    size_t nonManifoldFacesRemoved = 0;
    size_t duplicateFacesRemoved = 0;
    // #190: the genus pass.  Its numbers are kept apart from the repairs above
    // because it is the only one that changes the topology on purpose.
    TunnelPlugStats tunnel;

    bool any() const
    {
        return debrisIslandsRemoved > 0 || debrisFacesRemoved > 0
            || windingIslandsFlipped > 0 || windingFacesFlipped > 0
            || smallHolesFilled > 0 || smallHoleFacesAdded > 0
            || stitchedVerticesWelded > 0 || stitchedFacesCollapsed > 0
            || nonManifoldEdgesRepaired > 0 || nonManifoldFacesRemoved > 0
            || duplicateFacesRemoved > 0 || tunnel.any();
    }
};

// The islands of a mesh, held as compressed sparse rows instead of a vector of
// vectors of vectors.  A 1.3M triangle input is 1.3M std::vector<size_t> in the
// nested form -- one heap block and one 24 byte header each, and the pipeline
// makes a second copy of the whole thing when it builds its island contexts.
// Here every face is three consecutive uint32_t and the island boundaries are a
// prefix sum, so the two copies cost 12 B per face and nothing else.
//
// face(i) of island(k) is faces[faceOffsets[k] + 3 * i]
//                                   .. + 3] and is 3 wide.
struct IslandSet {
    // One entry per island: index into faceIndices where its faces start, plus a
    // trailing sentinel equal to faceIndices.size().
    std::vector<size_t> faceOffsets;
    // Corner indices of every face of every island, stride 3, islands laid out
    // back to back in the order splitToIslands produced them.
    std::vector<uint32_t> faceIndices;

    size_t islandCount() const { return faceOffsets.empty() ? 0 : faceOffsets.size() - 1; }
    size_t faceCount() const { return faceIndices.size() / 3; }
    bool empty() const { return islandCount() == 0; }

    std::span<const uint32_t> islandFaces(size_t island) const
    {
        if (island + 1 >= faceOffsets.size())
            return {};
        return std::span<const uint32_t>(faceIndices.data() + faceOffsets[island],
            faceOffsets[island + 1] - faceOffsets[island]);
    }
};

class MeshSeparator {
public:
    static void splitToIslands(const std::vector<std::vector<size_t>>& faces,
        std::vector<std::vector<std::vector<size_t>>>& islands);
    // The flattened form of the same split, producing exactly the face order the
    // nested overload above produces.  Returns false when a face names a vertex
    // that does not fit in 32 bits; the nested overload stays reachable for that
    // case so a huge mesh keeps working.
    static bool splitToIslandsFlat(const std::vector<std::vector<size_t>>& faces,
        IslandSet& islands);
    static void buildEdgeToFaceMap(const std::vector<std::vector<size_t>>& faces,
        std::map<std::pair<size_t, size_t>, size_t>& edgeToFaceMap);
    // Lightweight optional input cleanup (#103): island-level floating debris
    // removal, per-island winding unification and outward orientation fix, and
    // small simple boundary-loop ear-clipping hole fill.
    //
    // #190 Stage 1 item 2 adds two vertex-level passes ahead of them (boundary
    // crack stitching and non-manifold edge resolution), so the vertex list is an
    // in-out parameter: stitching compacts it to the survivors.  When it is not
    // enabled the list is left exactly as it arrived and the face-level passes see
    // the same geometry they always did.
    static PreprocessCleanupStats cleanupTriangles(std::vector<Vector3>& vertices,
        std::vector<std::vector<size_t>>& triangles,
        const PreprocessCleanupOptions& options,
        std::vector<size_t>* survivingSourceFaceIndices = nullptr,
        std::vector<size_t>* survivingSourceVertexIndices = nullptr);
};

}

#endif
