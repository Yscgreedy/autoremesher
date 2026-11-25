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
#include <core/extract/quadcreasesmoother.h>

#include <algorithm>
#include <axisalignedboundingbox.h>
#include <axisalignedboundingboxtree.h>
#include <cmath>

namespace AutoRemesher {

void buildCreaseMask(const std::vector<Vector3>& remeshedVertices,
    const std::vector<std::vector<size_t>>& remeshedPolygons,
    const std::map<std::pair<size_t, size_t>, SmoothEdgeAdjacency>& edges,
    const std::vector<Vector3>& sourceVertices,
    const std::vector<std::vector<size_t>>& sourceTriangles,
    AxisAlignedBoudingBoxTree& tree,
    double averageEdgeLength,
    double sharpEdgeDegrees,
    std::vector<char>* creaseVertexMask)
{
    creaseVertexMask->assign(remeshedVertices.size(), 0);
    if (sharpEdgeDegrees <= 0.0 || averageEdgeLength <= 0.0 || remeshedPolygons.empty())
        return;

    std::vector<Vector3> faceNormals(remeshedPolygons.size());
    for (size_t f = 0; f < remeshedPolygons.size(); ++f) {
        const auto& face = remeshedPolygons[f];
        Vector3 normalSum;
        for (size_t i = 1; i + 1 < face.size(); ++i) {
            normalSum += Vector3::crossProduct(remeshedVertices[face[i]] - remeshedVertices[face[0]],
                remeshedVertices[face[i + 1]] - remeshedVertices[face[0]]);
        }
        faceNormals[f] = normalSum.normalized();
    }

    const double creaseCos = std::cos(sharpEdgeDegrees * (M_PI / 180.0));
    const double probeRadius = 0.35 * averageEdgeLength;
    std::vector<size_t> localTriangles;
    for (const auto& it : edges) {
        if (2 != it.second.count)
            continue;
        const Vector3& n0 = faceNormals[it.second.f0];
        const Vector3& n1 = faceNormals[it.second.f1];
        if (n0.isZero() || n1.isZero() || Vector3::dotProduct(n0, n1) >= creaseCos)
            continue;
        const Vector3 mid = 0.5 * (remeshedVertices[it.first.first] + remeshedVertices[it.first.second]);
        AxisAlignedBoudingBox probeBox;
        probeBox.update(::Vector3(mid.x() - probeRadius, mid.y() - probeRadius, mid.z() - probeRadius));
        probeBox.update(::Vector3(mid.x() + probeRadius, mid.y() + probeRadius, mid.z() + probeRadius));
        probeBox.updateCenter();
        localTriangles.clear();
        tree.query(probeBox, &localTriangles);
        bool sourceSharp = false;
        Vector3 refNormal;
        for (const size_t triIdx : localTriangles) {
            const auto& tri = sourceTriangles[triIdx];
            const Vector3 tn = Vector3::normal(sourceVertices[tri[0]], sourceVertices[tri[1]], sourceVertices[tri[2]]);
            if (tn.isZero())
                continue;
            if (refNormal.isZero()) {
                refNormal = tn;
            } else if (Vector3::dotProduct(refNormal, tn) < creaseCos) {
                sourceSharp = true;
                break;
            }
        }
        if (sourceSharp) {
            (*creaseVertexMask)[it.first.first] = 1;
            (*creaseVertexMask)[it.first.second] = 1;
        }
    }
}

} // namespace AutoRemesher
