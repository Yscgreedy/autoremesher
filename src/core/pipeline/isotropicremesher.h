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
#ifndef AUTO_REMESHER_ISOTROPIC_REMESHER_H
#define AUTO_REMESHER_ISOTROPIC_REMESHER_H
#include <AutoRemesher/Progress>
#include <AutoRemesher/Vector3>
#include <unordered_set>
#include <utility>

namespace AutoRemesher {

class IsotropicRemesher {
public:
    IsotropicRemesher(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles)
        : m_ownedVertices(vertices)
        , m_ownedTriangles(triangles)
        , m_vertices(&m_ownedVertices)
        , m_triangles(&m_ownedTriangles)
    {
    }

    // Borrows the input instead of copying it; both arrays must outlive this
    // object and must not be modified before remesh() returns.  A 1.3M-triangle
    // island is a 63 MB triangle table and a 16 MB vertex table, and the copy
    // sat in the working set for the whole remesh next to the half-edge mesh
    // built from it, which is where that run peaks.
    IsotropicRemesher(const std::vector<Vector3>* vertices,
        const std::vector<std::vector<size_t>>* triangles)
        : m_vertices(vertices)
        , m_triangles(triangles)
    {
    }

    void setConstraintVertices(const std::unordered_set<size_t>* constraintVertices)
    {
        m_constraintVertices = constraintVertices;
    }

    void setVertexTargetEdgeLengths(const std::vector<double>* targetLengths)
    {
        m_vertexTargetEdgeLengths = targetLengths;
    }

    void setTargetEdgeLength(double edgeLength)
    {
        m_targetEdgeLength = edgeLength;
    }

    void setSharpEdgeDegrees(double degrees)
    {
        m_sharpEdgeDegrees = degrees;
    }

    void setSmoothNormalDegrees(double degrees)
    {
        m_smoothNormalDegrees = degrees;
    }

    void setFaceMaterialIds(const std::vector<int>* materialIds)
    {
        m_faceMaterialIds = materialIds;
    }

    void setProgressHandler(ProgressHandler progressHandler)
    {
        m_progressHandler = std::move(progressHandler);
    }

    const std::vector<Vector3>& remeshedVertices()
    {
        return m_remeshedVertices;
    }

    const std::vector<std::vector<size_t>>& remeshedTriangles()
    {
        return m_remeshedTriangles;
    }

    const std::vector<int>& remeshedTriangleMaterialIds() const
    {
        return m_remeshedTriangleMaterialIds;
    }

    bool remesh();

    void debugExportObj(const char* filename);

private:
    // m_vertices / m_triangles point either at the caller's arrays (borrowed)
    // or at the two owned copies below.
    std::vector<Vector3> m_ownedVertices;
    std::vector<std::vector<size_t>> m_ownedTriangles;
    const std::vector<Vector3>* m_vertices = nullptr;
    const std::vector<std::vector<size_t>>* m_triangles = nullptr;
    const std::unordered_set<size_t>* m_constraintVertices = nullptr;
    const std::vector<double>* m_vertexTargetEdgeLengths = nullptr;
    const std::vector<int>* m_faceMaterialIds = nullptr;
    double m_targetEdgeLength = 0;
    double m_sharpEdgeDegrees = 60;
    double m_smoothNormalDegrees = 0.0;
    int m_remeshIterations = 3;
    ProgressHandler m_progressHandler;
    std::vector<Vector3> m_remeshedVertices;
    std::vector<std::vector<size_t>> m_remeshedTriangles;
    std::vector<int> m_remeshedTriangleMaterialIds;
};

}

#endif
