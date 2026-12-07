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
#ifndef AUTO_REMESHER_QUAD_EXTRACTOR_IMPL_H
#define AUTO_REMESHER_QUAD_EXTRACTOR_IMPL_H

#include <algorithm>
#include <axisalignedboundingbox.h>
#include <axisalignedboundingboxtree.h>
#include <core/extract/quadextractor.h>
#include <core/extract/quadextractor_internal.h>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace AutoRemesher {

struct QuadExtractor::Impl {
    struct ConnectionInfo {
        size_t triangleIndex = 0;
        int coordIndex = 0;
        int integer = 0;
    };

    struct EdgePairHash {
        size_t operator()(const std::pair<size_t, size_t>& edge) const
        {
            uint64_t hash = (uint64_t)edge.first * 0x9e3779b97f4a7c15ull
                ^ ((uint64_t)edge.second + 0x165667b19e3779f9ull);
            hash ^= hash >> 31;
            hash *= 0xbf58476d1ce4e5b9ull;
            hash ^= hash >> 27;
            return (size_t)hash;
        }
    };

    enum ExtractStage {
        StageExtract = 0,
        StageFixHoles,
        StageTopologyCleanup,
        StageCompact,
        StageSmooth,
        StageRelax,
        StageWeldCoincident,
        StageValidate,
        StageSeal,
        StageClampAspect,
        StageLocalRemesh,
        StageCount
    };

    struct InputMesh {
        const std::vector<Vector3>* vertices = nullptr;
        const std::vector<std::vector<size_t>>* triangles = nullptr;
        const std::vector<std::vector<Vector2>>* triangleUvs = nullptr;
        const std::vector<std::vector<Vector2>>* originalTriangleUvs = nullptr;
        const std::vector<size_t>* singularVertices = nullptr;
        const FeatureGraph* featureGraph = nullptr;
    };

    struct ProjectionSurface {
        const std::vector<Vector3>* vertices = nullptr;
        const std::vector<std::vector<size_t>>* triangles = nullptr;
        const std::vector<int>* faceMaterialIds = nullptr;
        std::vector<AxisAlignedBoudingBox> boxes;
        std::vector<size_t> indices;
        std::vector<Vector3> faceNormals;
        std::unique_ptr<AxisAlignedBoudingBoxTree> tree;

        const std::vector<Vector3>* activeVertices(const InputMesh& input) const
        {
            return (nullptr != vertices && !vertices->empty()) ? vertices : input.vertices;
        }

        const std::vector<std::vector<size_t>>* activeTriangles(const InputMesh& input) const
        {
            return (nullptr != triangles && !triangles->empty()) ? triangles : input.triangles;
        }
    };

    struct OutputMesh {
        std::vector<Vector3> vertices;
        std::vector<Vector2> vertexUvs;
        std::vector<std::vector<size_t>> polygons;
        std::vector<std::pair<Vector3, Vector3>> extractedConnections;
        std::vector<uint8_t> extractedConnectionMoved;
    };

    struct GraphState {
        std::unordered_map<std::pair<size_t, size_t>, ConnectionInfo, EdgePairHash> connectionInfos;
        std::set<std::pair<size_t, size_t>> addedConnections;
        std::unordered_set<std::pair<size_t, size_t>, EdgePairHash> halfEdges;
        detail::VertexFaceCsr vertexFaceScratch;
    };

    struct PipelineControl {
        ExtractionOptions options;
        double holeSmallEdges = 8.0;
        double holeLargeEdges = 65.0;
        double holeTargetEdgeLength = 0.0;
        ExtractionStats stats;
        bool extractEntered = false;
        int lastStage = -1;
        bool stageOrderBroken = false;
        ProgressHandler progressHandler;
    };

    InputMesh input;
    ProjectionSurface proj;
    OutputMesh output;
    GraphState graph;
    PipelineControl ctrl;

    bool extract();
    bool enterStage(ExtractStage stage);
    size_t fillHoleGraded(const std::vector<size_t>& hole, double largeHoleEdges,
        bool allowProjectedRing = false);
    double holeEdgeScale() const;
    size_t weldCoincidentVertices();
    double remeshedMeanEdgeLength() const;
    bool projectPointToSource(const Vector3& position, double radius, Vector3* projected,
        const Vector3* preferredNormal = nullptr, int preferredMaterial = -1);
    size_t optimizeLocalTopology(size_t maximumOperations);
    size_t splitHighValenceQuadVertices(size_t maximumSplits);
    size_t optimizeTangentialQualityAndUntangle(size_t iterations);
    size_t requadrangulateNonQuadPatches(size_t maximumPatches);
    size_t weldKeptPatches();

    const std::vector<Vector3>* projectionVertices() const
    {
        return proj.activeVertices(input);
    }

    const std::vector<std::vector<size_t>>* projectionTriangles() const
    {
        return proj.activeTriangles(input);
    }

    AxisAlignedBoudingBoxTree* projectionTree();

    void extractConnections(std::vector<Vector3>* crossPoints,
        std::vector<size_t>* sourceTriangles,
        std::vector<Vector2>* crossPointUvs,
        std::set<std::pair<size_t, size_t>>* connections);
    void holdSingularLines(std::vector<Vector3>* crossPoints,
        std::vector<size_t>* sourceTriangles,
        std::vector<Vector2>* crossPointUvs,
        std::set<std::pair<size_t, size_t>>* connections);
    void extractEdges(const std::set<std::pair<size_t, size_t>>& connections,
        std::unordered_map<size_t, std::unordered_set<size_t>>* edgeConnectMap);
    bool collapseShortEdges(std::vector<Vector3>* crossPoints,
        std::vector<Vector2>* crossPointUvs,
        std::unordered_map<size_t, std::unordered_set<size_t>>* edgeConnectMap);
    bool collapseTriangles(std::vector<Vector3>* crossPoints,
        std::vector<Vector2>* crossPointUvs,
        std::unordered_map<size_t, std::unordered_set<size_t>>* edgeConnectMap);
    bool removeSingleEndpoints(std::vector<Vector3>* crossPoints,
        std::unordered_map<size_t, std::unordered_set<size_t>>* edgeConnectMap);
    void collapseEdge(std::vector<Vector3>* crossPoints,
        std::vector<Vector2>* crossPointUvs,
        std::unordered_map<size_t, std::unordered_set<size_t>>* edgeConnectMap,
        const std::pair<size_t, size_t>& edge);
    void extractMesh(std::vector<Vector3>& points,
        const std::vector<Vector2>& pointUvs,
        const std::vector<size_t>& pointSourceTriangles,
        std::unordered_map<size_t, std::unordered_set<size_t>>& edgeConnectMap,
        std::vector<std::vector<size_t>>* quads);
    void simplifyGraph(std::unordered_map<size_t, std::unordered_set<size_t>>& graph);
    void searchBoundaries(const std::set<std::pair<size_t, size_t>>& halfEdges,
        std::vector<std::vector<size_t>>* loops);
    void fixHoleWithQuads(std::vector<size_t>& hole, bool checkScore = true);
    bool testPointInTriangle(const std::vector<Vector3>& points,
        const std::vector<size_t>& triangle,
        const std::vector<size_t>& testPoints);
    bool removeIsolatedFaces();
    void smoothAndProject(size_t iterations,
        const std::unordered_set<size_t>* movableVertices = nullptr);
    void smoothAroundVertices(const std::unordered_set<size_t>& seedVertices,
        size_t rings, size_t iterations);
    void switchHighValenceEdges();
    void collapseThreeValenceDiagonals();
    void mergeDoubleSharedEdgeQuads();
    void collapseThreeValenceCorners();
    void collapseThreeValenceEdgePairs();
    bool removeNonManifoldFaces();
    void validateRemeshedMesh();
    void relaxOverAspectQuads(double maximumAspect);
    void clampQuadAspect(double maximumAspect);
    void rebuildHalfEdges();
    void fixHoles();

    void recordFilledHole(size_t facesAdded)
    {
        if (0 == facesAdded)
            return;
        ++ctrl.stats.holesFilled;
        ctrl.stats.holeFacesAdded += facesAdded;
    }

    Vector2 remeshedVertexUv(size_t vertex) const
    {
        if (vertex >= output.vertexUvs.size())
            return Vector2();
        return output.vertexUvs[vertex];
    }

    static Vector2 uvOnSegment(const std::vector<Vector3>& positions,
        const std::vector<Vector2>& uvs, size_t first, size_t second,
        const Vector3& position)
    {
        Vector2 firstUv;
        Vector2 secondUv;
        if (first < uvs.size())
            firstUv = uvs[first];
        if (second < uvs.size())
            secondUv = uvs[second];
        const Vector3 span = positions[second] - positions[first];
        const double spanSquared = Vector3::dotProduct(span, span);
        double ratio = 0.5;
        if (!Double::isZero(spanSquared))
            ratio = Vector3::dotProduct(position - positions[first], span) / spanSquared;
        ratio = std::clamp(ratio, 0.0, 1.0);
        return firstUv * (1.0 - ratio) + secondUv * ratio;
    }

    size_t appendRemeshedVertex(const Vector3& position, const Vector2& uv)
    {
        const size_t index = output.vertices.size();
        const bool uvsInStep = output.vertexUvs.size() == index;
        output.vertices.push_back(position);
        if (uvsInStep)
            output.vertexUvs.push_back(uv);
        else
            dropRemeshedVertexUvs();
        return index;
    }

    void truncateRemeshedVertices(size_t count)
    {
        if (count >= output.vertices.size())
            return;
        output.vertices.resize(count);
        if (output.vertexUvs.size() < count)
            dropRemeshedVertexUvs();
        else
            output.vertexUvs.resize(count);
    }

    void replaceRemeshedVertices(std::vector<Vector3>&& vertices,
        std::vector<Vector2>&& uvs)
    {
        output.vertices = std::move(vertices);
        output.vertexUvs = std::move(uvs);
    }

    void replaceRemeshedVertices(std::vector<Vector3>&& vertices)
    {
        output.vertices = std::move(vertices);
        if (output.vertexUvs.size() != output.vertices.size())
            dropRemeshedVertexUvs();
    }

    void dropRemeshedVertexUvs()
    {
        if (output.vertexUvs.empty())
            return;
        ++ctrl.stats.vertexUvsDropped;
        output.vertexUvs.clear();
    }

    void setRemeshedVertexUv(size_t vertex, const Vector2& uv)
    {
        if (vertex >= output.vertexUvs.size()) {
            ++ctrl.stats.vertexUvsDropped;
            output.vertexUvs.clear();
            return;
        }
        output.vertexUvs[vertex] = uv;
    }

    void compactRemeshedVerticesAscending(const std::set<size_t>& usedVertices,
        std::unordered_map<size_t, size_t>* oldToNew)
    {
        std::vector<Vector3> compactedVertices;
        std::vector<Vector2> compactedUvs;
        const bool uvsInStep = output.vertexUvs.size() == output.vertices.size();
        compactedVertices.reserve(usedVertices.size());
        if (uvsInStep)
            compactedUvs.reserve(usedVertices.size());
        for (const auto& oldIndex : usedVertices) {
            (*oldToNew)[oldIndex] = compactedVertices.size();
            compactedVertices.push_back(output.vertices[oldIndex]);
            if (uvsInStep)
                compactedUvs.push_back(output.vertexUvs[oldIndex]);
        }
        if (uvsInStep)
            replaceRemeshedVertices(std::move(compactedVertices), std::move(compactedUvs));
        else
            replaceRemeshedVertices(std::move(compactedVertices));
    }

    std::map<size_t, size_t> compactRemeshedVertices()
    {
        std::map<size_t, size_t> oldToNew;
        std::vector<Vector3> compactedVertices;
        std::vector<Vector2> compactedUvs;
        const bool uvsInStep = output.vertexUvs.size() == output.vertices.size();
        compactedVertices.reserve(output.vertices.size());
        if (uvsInStep)
            compactedUvs.reserve(output.vertices.size());
        for (const auto& face : output.polygons) {
            for (const auto vertex : face) {
                if (oldToNew.contains(vertex))
                    continue;
                oldToNew[vertex] = compactedVertices.size();
                compactedVertices.push_back(output.vertices[vertex]);
                if (uvsInStep)
                    compactedUvs.push_back(output.vertexUvs[vertex]);
            }
        }
        for (auto& face : output.polygons) {
            for (auto& vertex : face)
                vertex = oldToNew.at(vertex);
        }
        if (uvsInStep)
            replaceRemeshedVertices(std::move(compactedVertices), std::move(compactedUvs));
        else
            replaceRemeshedVertices(std::move(compactedVertices));
        return oldToNew;
    }

    std::vector<size_t> compactRemeshedVerticesIndexed()
    {
        const size_t absent = std::numeric_limits<size_t>::max();
        std::vector<size_t> oldToNew(output.vertices.size(), absent);
        std::vector<Vector3> compactedVertices;
        std::vector<Vector2> compactedUvs;
        const bool uvsInStep = output.vertexUvs.size() == output.vertices.size();
        compactedVertices.reserve(output.vertices.size());
        if (uvsInStep)
            compactedUvs.reserve(output.vertices.size());
        for (const auto& face : output.polygons) {
            for (const auto vertex : face) {
                if (absent != oldToNew[vertex])
                    continue;
                oldToNew[vertex] = compactedVertices.size();
                compactedVertices.push_back(output.vertices[vertex]);
                if (uvsInStep)
                    compactedUvs.push_back(output.vertexUvs[vertex]);
            }
        }
        for (auto& face : output.polygons)
            for (auto& vertex : face)
                vertex = oldToNew[vertex];
        if (uvsInStep)
            replaceRemeshedVertices(std::move(compactedVertices), std::move(compactedUvs));
        else
            replaceRemeshedVertices(std::move(compactedVertices));
        return oldToNew;
    }
};

} // namespace AutoRemesher

#endif
