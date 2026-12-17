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
#ifndef AUTO_REMESHER_QUAD_PARAMETERIZER_INTERNAL_H
#define AUTO_REMESHER_QUAD_PARAMETERIZER_INTERNAL_H

#include <AutoRemesher/MixedIntegerLeastSquares>
#include <AutoRemesher/QuadParameterizer>
#include <AutoRemesher/SurfaceMesh>
#include <AutoRemesher/Vector3>

#include <cstddef>
#include <span>
#include <vector>

namespace AutoRemesher::cover_detail {

enum EdgeConstraint { ConstraintNone = 0,
    ConstraintU = 1,
    ConstraintV = 2 };

struct RimWidthEnergy {
    size_t firstCorner;
    size_t lastCorner;
    size_t direction;
    double target;
};

struct OpenRimRetry {
    size_t anchorCut;
    std::vector<RimWidthEnergy> widths;
};

struct CoverContext {
    const SurfaceMesh& mesh;
    std::span<const Vector3> field;
    std::span<const Vector3> normals;
    std::span<const int> rotation;
    std::span<const char> seam;
    std::span<const signed char> cornerConstraints;
    std::span<const double> scalingU;
    std::span<const double> scalingV;
    std::span<const double> faceScaling;
    double scale = 1.0;
};

struct CutGraph {
    std::vector<size_t> cutVertexOfCorner;
    size_t cutVertexCount = 0;
    size_t seamArcCount = 0;
    std::vector<size_t> seamEdges;
    std::vector<size_t> seamArcOfEdge;
    std::vector<size_t> orientedSeamCorner;
    std::vector<size_t> seamEdgeOfCorner;
    std::vector<std::vector<size_t>> seamEdgesAtVertex;
    std::vector<char> isRegularInterior;
};

double clampExtractionEfficiency(double efficiency);
void initializeFieldAndNormals(const SurfaceMesh& mesh, std::span<const Vector3> guidance,
    std::vector<Vector3>* normals, std::vector<Vector3>* field);
void smoothCrossField(const SurfaceMesh& mesh, std::span<const Vector3> normals,
    double hardEdgeDegrees, std::vector<Vector3>* field);
void brushFieldAlongSpanningTree(const SurfaceMesh& mesh, std::span<const Vector3> normals,
    std::vector<Vector3>* field);
std::vector<int> computeCornerRotations(const SurfaceMesh& mesh,
    std::span<const Vector3> field, std::span<const Vector3> normals);
std::vector<signed char> computeCornerConstraints(const SurfaceMesh& mesh,
    std::span<const Vector3> field, std::span<const Vector3> normals, double hardEdgeDegrees,
    FeaturePolicy featurePolicy);
void applyDirectionalSwaps(const SurfaceMesh& mesh, std::span<const Vector3> fieldBeforeBrush,
    std::span<const Vector3> fieldAfterBrush, std::span<const Vector3> normals,
    std::vector<double>* scalingU, std::vector<double>* scalingV);
void applyCurlCorrection(const SurfaceMesh& mesh, std::span<const Vector3> normals,
    std::span<const int> rotation, std::span<const signed char> cornerConstraints,
    std::span<const double> faceScaling, double scale, double regularizer,
    std::vector<double>* scalingU, std::vector<double>* scalingV,
    std::vector<Vector3>* field, bool pinAcrossScale);
std::vector<char> computeSeam(const SurfaceMesh& mesh, std::span<const int> rotation);
CutGraph buildCutGraph(const SurfaceMesh& mesh, std::span<const int> rotation,
    std::span<const char> seam);
void prepareQuadCover(const CoverContext& ctx, const CutGraph& graph,
    MixedIntegerLeastSquares* solver, const ProgressHandler* progressHandler,
    const OpenRimRetry* rimRetry = nullptr);
bool canConsiderFlatOpenRims(const SurfaceMesh& mesh, const FeatureGraph* source);
bool recoverFlatOpenRims(const CoverContext& ctx, const CutGraph& graph,
    const FeatureGraph& source, size_t targetQuads, std::vector<double>* cornerUvValues);
bool solvePreparedQuadCover(MixedIntegerLeastSquares* solver, const CutGraph& graph,
    double referenceScale, double scale, size_t corners, bool reusePrepared,
    const std::vector<double>* groupWeights, std::vector<double>* cornerUvValues,
    const ProgressHandler* progressHandler, double relativeStationarity = 0);
void buildResultUv(const SurfaceMesh& mesh, std::span<const int> rotation,
    std::span<const double> allValues,
    size_t uvVariables, QuadParameterizer::Result* result);

} // namespace AutoRemesher::cover_detail

#endif
