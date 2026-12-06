/*
 *  Copyright (c) 2020-2021 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved. 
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
#ifndef ISOTROPIC_HALFEDGE_MESH_H
#define ISOTROPIC_HALFEDGE_MESH_H
#include <cstdint>
#include <cstddef>
#include <memory>
#include <set>
#include <functional>
#include <vector>
#include "vector3.h"
#include <cstdint>

class IsotropicHalfedgeMesh
{
public:
    struct Halfedge;
      
    // The three node types are the remesh's working set: a 1.3M-face mesh holds
    // 5.9M of them for the whole run.  They carry no debug index and no
    // allocation link, and the fields are ordered so the booleans share one
    // word of padding (Vertex was 160 bytes, Face 72, Halfedge 64).
    struct Vertex
    {
        Vector3 position;
        Halfedge *firstHalfedge = nullptr;
        Vertex *previousVertex = nullptr;
        Vertex *nextVertex = nullptr;
        Vector3 _normal;
        Vector3 _smoothNormal; // Smooth normal from input (propagated through splits)
        double targetEdgeLength = 0.0; // 0 = use global default in split/collapse
        size_t outputIndex = 0;
        int initialFaces = 0;
        int _valence = -1;
        bool _isBoundary = false;
        bool removed = false;
        bool featured = false;
    };

    struct Face
    {
        Halfedge *halfedge = nullptr;
        Face *previousFace = nullptr;
        Face *nextFace = nullptr;
        Vector3 _normal;
        int materialId = -1;
        bool removed = false;
    };

    struct Halfedge
    {
        Vertex *startVertex = nullptr;
        Face *leftFace = nullptr;
        Halfedge *nextHalfedge = nullptr;
        Halfedge *previousHalfedge = nullptr;
        Halfedge *oppositeHalfedge = nullptr;
        int featureState = -1;
    };
    
    IsotropicHalfedgeMesh(const std::vector<Vector3> &vertices,
        const std::vector<std::vector<size_t>> &faces);
    ~IsotropicHalfedgeMesh();
    
    double averageEdgeLength();
    void breakEdge(Halfedge *halfedge);
    bool collapseEdge(Halfedge *halfedge, double maxEdgeLengthSquared);
    bool flipEdge(Halfedge *halfedge);
    void relaxVertex(Vertex *vertex);
    size_t vertexValence(Vertex *vertex, bool *isBoundary=nullptr);
    Face *moveToNextFace(Face *face);
    Vertex *moveToNextVertex(Vertex *vertex);
    void updateVertexValences();
    void updateVertexNormals();
    void updateTriangleNormals();
    void featureEdges(double radians);
    void featureBoundaries();
    void setFaceMaterialIds(const std::vector<int> &materialIds);
    void featureMaterialBoundaries();
private:
    // Nodes come from chunked pools instead of one new per node.  Nothing is
    // freed before the mesh dies, so a bump allocator hands out the same
    // addresses in the same order, without a heap block and a link per node.
    template <typename T>
    class Pool
    {
    public:
        T *allocate()
        {
            if (chunkSize == m_offset) {
                m_chunks.push_back(std::unique_ptr<T[]>(new T[chunkSize]));
                m_offset = 0;
            }
            return &m_chunks.back()[m_offset++];
        }

        void clear()
        {
            m_chunks.clear();
            m_offset = chunkSize;
        }

    private:
        static const size_t chunkSize = 4096;
        std::vector<std::unique_ptr<T[]>> m_chunks;
        size_t m_offset = chunkSize;
    };

    Vertex *m_firstVertex = nullptr;
    Vertex *m_lastVertex = nullptr;
    Face *m_firstFace = nullptr;
    Face *m_lastFace = nullptr;
    Pool<Vertex> m_vertexPool;
    Pool<Face> m_facePool;
    Pool<Halfedge> m_halfedgePool;
    
    static inline uint64_t makeHalfedgeKey(size_t first, size_t second)
    {
        return (first << 32) | second;
    }
    
    static inline uint64_t swapHalfedgeKey(uint64_t key)
    {
        return makeHalfedgeKey(key & 0xffffffff, key >> 32);
    }
    
    Face *firstFace()
    {
        return m_firstFace;
    }
    
    Vertex *firstVertex()
    {
        return m_firstVertex;
    }
    
    Face *newFace();
    Vertex *newVertex();
    Halfedge *newHalfedge();
    void linkFaceHalfedges(std::vector<Halfedge *> &halfedges);
    void updateFaceHalfedgesLeftFace(std::vector<Halfedge *> &halfedges,
        Face *leftFace);
    void linkHalfedgePair(Halfedge *first, Halfedge *second);
    void breakFace(Face *leftOldFace,
        Halfedge *halfedge,
        Vertex *breakPointVertex,
        std::vector<Halfedge *> &leftNewFaceHalfedges,
        std::vector<Halfedge *> &leftOldFaceHalfedges);
    void pointerVertexToNewVertex(Vertex *vertex, Vertex *replacement);
    bool testLengthSquaredAroundVertex(Vertex *vertex, 
        const Vector3 &target, 
        double maxEdgeLengthSquared);
    bool isVertexPairConnected(Vertex *first, Vertex *second);
    bool testMoveWouldDegenerate(Vertex *vertex, const Vector3 &target);
    bool testCollapseWouldFoldOrDegenerate(Vertex *vertex,
        Vertex *otherVertex,
        const Vector3 &collapseTo,
        Face *removedFaceOne,
        Face *removedFaceTwo);
    void collectVerticesAroundVertex(Vertex *vertex,
        std::set<Vertex *> *vertices);
    void featureHalfedge(Halfedge *halfedge, double radians);
    void iterateVertexHalfedges(Vertex *vertex, std::function<bool(Halfedge *halfedge)> handler);
};

#endif
