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
#include <AutoRemesher/SurfaceMesh>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>

namespace AutoRemesher {

// C++11 constexpr static data members still need a definition when odr-used.
constexpr size_t SurfaceMesh::npos;

SurfaceMesh::SurfaceMesh(const std::vector<Vector3>& positions,
    const std::vector<std::vector<size_t>>& triangles)
    : m_positions(positions)
{
    m_triangles.reserve(3 * triangles.size());
    for (const auto& triangle : triangles) {
        if (triangle.size() != 3)
            continue;
        m_triangles.push_back(static_cast<uint32_t>(triangle[0]));
        m_triangles.push_back(static_cast<uint32_t>(triangle[1]));
        m_triangles.push_back(static_cast<uint32_t>(triangle[2]));
    }
    if (positions.size() >= kNpos32 || m_triangles.size() >= kNpos32)
        throw std::overflow_error("SurfaceMesh index exceeds 32-bit internal index limit");
    m_oppositeCorners.assign(m_triangles.size(), kNpos32);

    // Two passes over the corners build the compressed sparse row.  The first
    // counts how many corners each vertex owns, the prefix sum turns that into
    // the row offsets, and the second scatters the corners.  The scatter walks
    // the corners in ascending order and its cursor only advances, so every row
    // comes out in the same ascending corner order the per-vertex vectors used
    // to hold, and the traversal order downstream is unchanged.
    m_cornerOffsets.assign(vertexCount() + 1, 0);
    for (size_t c = 0; c < cornerCount(); ++c) {
        const size_t vertex = cornerVertex(c);
        if (vertex < vertexCount())
            ++m_cornerOffsets[vertex + 1];
    }
    for (size_t vertex = 0; vertex < vertexCount(); ++vertex)
        m_cornerOffsets[vertex + 1] += m_cornerOffsets[vertex];
    m_cornerIndices.resize(cornerCount());
    std::vector<size_t> cursor(m_cornerOffsets.begin(), m_cornerOffsets.end() - 1);
    for (size_t c = 0; c < cornerCount(); ++c) {
        const size_t vertex = cornerVertex(c);
        if (vertex < vertexCount())
            m_cornerIndices[cursor[vertex]++] = c;
    }

    // The fan is stored ascending; this reverses it into a linked list from the
    // highest corner down, which is the order the opposite-corner search below
    // and the rest of the extraction expect.
    std::vector<uint32_t> nextAroundVertex(cornerCount(), kNpos32);
    std::vector<uint32_t> vertexCorner(vertexCount(), kNpos32);
    for (size_t vertex = 0; vertex < vertexCount(); ++vertex) {
        for (const size_t c : cornersAroundVertex(vertex)) {
            nextAroundVertex[c] = vertexCorner[vertex];
            vertexCorner[vertex] = static_cast<uint32_t>(c);
        }
    }
    for (size_t f1 = 0; f1 < faceCount(); ++f1) {
        for (size_t local = 0; local < 3; ++local) {
            const size_t c1 = 3 * f1 + local;
            if (m_oppositeCorners[c1] != kNpos32)
                continue;
            const size_t v2 = cornerVertex(nextCorner(c1));
            for (uint32_t c2 = nextAroundVertex[c1]; c2 != kNpos32;
                 c2 = nextAroundVertex[c2]) {
                if (c2 == c1)
                    continue;
                const size_t c3 = previousCorner(c2);
                if (cornerVertex(c3) != v2 || m_oppositeCorners[c3] != kNpos32)
                    continue;
                m_oppositeCorners[c1] = static_cast<uint32_t>(c3);
                m_oppositeCorners[c3] = static_cast<uint32_t>(c1);
                break;
            }
        }
    }

    const auto detach = [&](size_t c) {
        if (c == npos || c >= m_oppositeCorners.size())
            return;
        const uint32_t mate = m_oppositeCorners[c];
        m_oppositeCorners[c] = kNpos32;
        if (mate != kNpos32 && mate < m_oppositeCorners.size() && m_oppositeCorners[mate] == c)
            m_oppositeCorners[mate] = kNpos32;
    };
    for (size_t c = 0; c < cornerCount(); ++c) {
        const size_t f2 = adjacentFace(c);
        if (f2 == npos)
            continue;
        const size_t f1 = cornerFace(c);
        size_t c2 = npos;
        for (size_t local = 0; local < 3; ++local) {
            const size_t candidate = 3 * f2 + local;
            if (adjacentFace(candidate) == f1) {
                c2 = candidate;
                break;
            }
        }
        if (c2 == npos) {
            detach(c);
            continue;
        }
        if (cornerVertex(c) != cornerVertex(nextCorner(c2))) {
            detach(c);
            detach(c2);
        }
    }
}

size_t SurfaceMesh::adjacentFace(size_t corner) const
{
    const size_t opposite = oppositeCorner(corner);
    return opposite == npos ? npos : cornerFace(opposite);
}

Vector3 SurfaceMesh::edgeVector(size_t corner) const
{
    return position(cornerVertex(nextCorner(corner))) - position(cornerVertex(corner));
}

Vector3 SurfaceMesh::faceNormal(size_t face) const
{
    const std::span<const uint32_t> faceVertices = triangle(face);
    return Vector3::normal(position(faceVertices[0]), position(faceVertices[1]),
        position(faceVertices[2]));
}

double SurfaceMesh::normalAngle(size_t corner) const
{
    const size_t neighbour = adjacentFace(corner);
    if (neighbour == npos)
        return std::numbers::pi;
    const Vector3 first = faceNormal(cornerFace(corner));
    const Vector3 second = faceNormal(neighbour);
    double cosine = Vector3::dotProduct(first, second);
    cosine = std::clamp(cosine, -1.0, 1.0);
    const double sign = Vector3::dotProduct(Vector3::crossProduct(first, second),
                            edgeVector(corner))
            > 0.0
        ? -1.0
        : 1.0;
    return sign * std::acos(cosine);
}

double SurfaceMesh::averageEdgeLength() const
{
    double total = 0.0;
    size_t count = 0;
    for (size_t c = 0; c < cornerCount(); ++c) {
        const size_t opposite = oppositeCorner(c);
        if (opposite != npos && opposite < c)
            continue;
        total += edgeVector(c).length();
        ++count;
    }
    return count == 0 ? 0.0 : total / count;
}

}
