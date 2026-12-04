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
#ifndef AUTO_REMESHER_SURFACE_MESH_H
#define AUTO_REMESHER_SURFACE_MESH_H

#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace AutoRemesher {

class SurfaceMesh {
public:
    static constexpr size_t npos = std::numeric_limits<size_t>::max();

    SurfaceMesh(const std::vector<Vector3>& positions,
        const std::vector<std::vector<size_t>>& triangles);

    size_t vertexCount() const { return m_positions.size(); }
    size_t faceCount() const { return m_triangles.size() / 3; }
    size_t cornerCount() const { return m_triangles.size(); }
    size_t cornerFace(size_t corner) const { return corner / 3; }
    size_t cornerLocal(size_t corner) const { return corner % 3; }
    size_t cornerVertex(size_t corner) const { return m_triangles[corner]; }
    size_t nextCorner(size_t corner) const { return 3 * (corner / 3) + (corner + 1) % 3; }
    size_t previousCorner(size_t corner) const { return 3 * (corner / 3) + (corner + 2) % 3; }
    size_t oppositeCorner(size_t corner) const
    {
        const uint32_t opposite = m_oppositeCorners[corner];
        return kNpos32 == opposite ? npos : static_cast<size_t>(opposite);
    }
    size_t adjacentFace(size_t corner) const;
    bool isBoundaryCorner(size_t corner) const { return oppositeCorner(corner) == npos; }
    void setFaceMaterialIds(const std::vector<int>& materialIds) { m_faceMaterialIds = materialIds; }
    bool isMaterialBoundary(size_t corner) const
    {
        if (m_faceMaterialIds.size() != faceCount())
            return false;
        const size_t opposite = oppositeCorner(corner);
        if (opposite == npos)
            return false;
        return m_faceMaterialIds[cornerFace(corner)] != m_faceMaterialIds[cornerFace(opposite)];
    }

    const Vector3& position(size_t vertex) const { return m_positions[vertex]; }
    // The corner indices of one triangle, as a view into the flat buffer.
    std::span<const uint32_t> triangle(size_t face) const
    {
        return std::span<const uint32_t>(m_triangles.data() + 3 * face, 3);
    }
    // Compressed sparse row (see m_cornerOffsets): the incident corners of one
    // vertex are a contiguous slice, in ascending corner order, which is the
    // order the old vector-of-vectors held them in.
    std::span<const size_t> cornersAroundVertex(size_t vertex) const
    {
        const size_t begin = m_cornerOffsets[vertex];
        const size_t end = m_cornerOffsets[vertex + 1];
        return std::span<const size_t>(m_cornerIndices.data() + begin, end - begin);
    }
    Vector3 edgeVector(size_t corner) const;
    Vector3 faceNormal(size_t face) const;
    double normalAngle(size_t corner) const;
    double averageEdgeLength() const;

private:
    static constexpr uint32_t kNpos32 = std::numeric_limits<uint32_t>::max();

    std::vector<Vector3> m_positions;
    // Corner indices of every triangle, stride 3, in the same order the caller
    // handed them over.  One flat buffer instead of a vector per face: the face
    // table is read corner by corner all the way through the cover solve, and a
    // million 40-byte blocks turn that into a million pointer chases.
    std::vector<uint32_t> m_triangles;
    std::vector<uint32_t> m_oppositeCorners;
    // Vertex -> incident corners, held as a compressed sparse row: m_cornerOffsets
    // has vertexCount() + 1 entries, and vertex v owns
    // m_cornerIndices[m_cornerOffsets[v] .. m_cornerOffsets[v + 1]).  One vertex
    // fan used to be its own heap allocation (24 B header plus 16 B of allocation
    // metadata for three or six size_t), which on a million-vertex island is a
    // million small blocks the traversal then has to chase; two flat arrays keep
    // the same data in 12 B per corner and nothing else.
    std::vector<size_t> m_cornerOffsets;
    std::vector<size_t> m_cornerIndices;
    std::vector<int> m_faceMaterialIds;
};

}

#endif
