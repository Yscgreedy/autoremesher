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

// Pipeline helpers shared by the AutoRemesher stages.
#ifndef AUTO_REMESHER_PIPELINE_INTERNAL_H
#define AUTO_REMESHER_PIPELINE_INTERNAL_H

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/FeatureGraph>
#include <AutoRemesher/Parameterizer>
#include <AutoRemesher/QuadExtractor>
#include <AutoRemesher/SkinTransfer>
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace AutoRemesher::detail {

inline constexpr float parallelPhaseBegin = 0.03f;
inline constexpr float parallelPhaseEnd = 0.95f;
inline constexpr float islandResampleEnd = 0.17f;
inline constexpr float islandParameterizeEnd = 0.50f;
inline constexpr double decimateTriggerRatio = 8.0;
inline constexpr double decimateTargetRatio = 4.0;
inline constexpr double kEquilateralTriangleAreaFactor = 0.86602540378 * 0.5;

bool flattenIslandSet(const std::vector<std::vector<std::vector<size_t>>>& nested,
    IslandSet* out);

long long processCpuTimeUs();

void markSharpEdgeVertices(std::span<const Vector3> vertices,
    std::span<const unsigned int> indices,
    double sharpEdgeRadians,
    std::vector<unsigned char>& vertexLock,
    const std::vector<int>* faceMaterialIds = nullptr);

std::vector<double> mapVertexDensityToPoints(
    const std::vector<Vector3>& sourceVertices,
    const std::vector<double>& sourceWeights,
    const std::vector<Vector3>& queryPoints,
    double voxelSize);

std::vector<Vector3> computeAreaWeightedVertexNormals(
    const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces);

std::vector<int> computeVertexMaterialsFromFaces(
    size_t vertexCount,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<int>* faceMaterials);

bool blendTriangleSkinWeights(
    const SkinningData& sourceSkin,
    const std::vector<size_t>& triangle,
    const double barycentric[3],
    std::array<int, 4>* jointsOut,
    std::array<double, 4>* weightsOut);

SkinningData mapSkinningToPoints(
    const std::vector<Vector3>& sourceVertices,
    const std::vector<std::vector<size_t>>& sourceTriangles,
    const SkinningData& sourceSkinning,
    const std::vector<Vector3>& targetVertices,
    const std::vector<std::vector<size_t>>& targetTriangles,
    const std::vector<int>* sourceFaceMaterials = nullptr,
    const std::vector<int>* targetFaceMaterials = nullptr,
    double normalCosine = 0.25881904510252074);

SkinningData mapSkinningToPoints(
    const std::vector<Vector3>& sourceVertices,
    const SkinningData& sourceSkinning,
    const std::vector<Vector3>& queryPoints,
    double voxelSize,
    const std::vector<Vector3>* sourceNormals = nullptr,
    const std::vector<Vector3>* queryNormals = nullptr,
    const std::vector<int>* sourceMaterials = nullptr,
    const std::vector<int>* queryMaterials = nullptr,
    double normalCosine = 0.25881904510252074);

std::vector<int> mapFaceGroupsToQuads(
    const std::vector<Vector3>& sourceVertices,
    const std::vector<std::vector<size_t>>& sourceFaces,
    const std::vector<int>& sourceGroups,
    const std::vector<Vector3>& targetVertices,
    const std::vector<std::vector<size_t>>& targetFaces);

std::vector<int> mapFaceMaterialsToCentroids(
    const std::vector<Vector3>& sourceVertices,
    const std::vector<std::vector<size_t>>& sourceFaces,
    const std::vector<int>& sourceMaterials,
    const std::vector<Vector3>& targetVertices,
    const std::vector<std::vector<size_t>>& targetFaces,
    double voxelSize);

std::vector<UsageIntent> mapFaceIntentsToResampled(
    const std::vector<Vector3>& sourceVertices,
    const std::vector<std::vector<size_t>>& sourceFaces,
    const std::vector<UsageIntent>& sourceIntents,
    const std::vector<int>* sourceMaterials,
    const std::vector<Vector3>& targetVertices,
    const std::vector<std::vector<size_t>>& targetFaces,
    const std::vector<int>* targetMaterials,
    double voxelSize,
    UsageIntent fallbackIntent);

double meshArea(std::span<const Vector3> vertices,
    std::span<const std::vector<size_t>> triangles);

double estimateIslandTargetTriangles(std::span<const Vector3> vertices,
    std::span<const std::vector<size_t>> triangles,
    double voxelSize);

struct IslandContext {
    std::vector<Vector3> vertices;
    std::vector<std::vector<size_t>> triangles;
    std::vector<Vector3> vertexNormals;
    std::vector<Vector3> faceCornerNormals;
    std::vector<double> vertexDensityWeights;
    std::vector<Vector3> sourceVertices;
    std::vector<std::vector<size_t>> sourceTriangles;
    std::vector<double> sourceDensityWeights;
    SkinningData sourceSkinning;
    std::vector<int> sourceFaceMaterialIds;
    std::vector<int> faceMaterialIds;
    std::vector<UsageIntent> sourceFaceIntents;
    std::vector<Vector3> projectionVertices;
    std::vector<std::vector<size_t>> projectionTriangles;
    std::vector<int> projectionFaceMaterialIds;
    FeatureGraph sourceFeatureGraph;
    double voxelSize = 0.0;
    double scaling = 0.0;
    double adaptivity = 0.0;
    double anisotropy = 0.0;
    double sharpEdgeDegrees = 0.0;
    double smoothNormalDegrees = 0.0;
    size_t targetQuads = 0;

    void releaseSourceBuffers();
    void releaseProjectionBuffers();
    void releaseGeometryBuffers();
};

struct ParameterizationThread {
    size_t islandIndex = 0;
    IslandContext* island = nullptr;
    std::unique_ptr<Parameterizer> parameterizer;
    std::unique_ptr<QuadExtractor> remesher;
    AutoRemesher* autoRemesher = nullptr;
    std::vector<std::vector<Vector2>> capturedUvs;
    std::vector<std::vector<Vector2>> capturedOriginalUvs;
    std::vector<uint8_t> capturedExtractedConnectionMoved;
    std::vector<Vector3> capturedSingularVertices;
    std::vector<size_t> capturedSingularVertexIndices;
    std::vector<std::pair<Vector3, Vector3>> capturedExtractedConnections;
    BudgetSummary capturedBudgetSummary;
    QuadExtractor::ExtractionStats capturedStats;
    bool hasCapturedStats = false;
    bool refused = false;
    bool parameterizeFailed = false;
};

struct RemeshTimingSnapshot {
    size_t islandCount = 0;
    long long analyzeUs = 0;
    long long voxelUs = 0;
    long long splitUs = 0;
    long long buildUs = 0;
    long long isotropicWallUs = 0;
    long long parameterizeWallUs = 0;
    long long parallelWallUs = 0;
    long long mergeUs = 0;
    long long totalUs = 0;
    long long decimateUs = 0;
    long long adaptiveFieldUs = 0;
    size_t decimatedIslands = 0;
    size_t islandsConsidered = 0;
    size_t trianglesBefore = 0;
    size_t trianglesAfter = 0;
    long long resampleTimeUs = 0;
    long long parameterizeTimeUs = 0;
    long long extractTimeUs = 0;
    long long parallelCpuStartUs = 0;
    long long parallelCpuEndUs = 0;
};

} // namespace AutoRemesher::detail

#endif
