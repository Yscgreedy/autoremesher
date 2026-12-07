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
#ifndef AUTO_REMESHER_QUAD_EXTRACTOR_H
#define AUTO_REMESHER_QUAD_EXTRACTOR_H

#include <AutoRemesher/ExtractionOptions>
#include <AutoRemesher/FeatureGraph>
#include <AutoRemesher/Progress>
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace AutoRemesher {

class QuadExtractor {
public:
    QuadExtractor(const std::vector<Vector3>* vertices,
        const std::vector<std::vector<size_t>>* triangles,
        const std::vector<std::vector<Vector2>>* triangleUvs);
    ~QuadExtractor();
    QuadExtractor(QuadExtractor&&) noexcept;
    QuadExtractor& operator=(QuadExtractor&&) noexcept;

    const std::vector<Vector3>& remeshedVertices() const;

    // One UV per remeshed vertex, in the same order as remeshedVertices(); empty
    // when any pass could not keep it in step.
    const std::vector<Vector2>& remeshedVertexUvs() const;

    const std::vector<std::vector<size_t>>& remeshedQuads() const;

    // What the last extract() run did, counted on the mesh that run ended with
    // rather than on the sum of its internal passes.
    struct ExtractionStats {
        size_t holesFilled = 0;
        size_t holesIgnored = 0;
        size_t holesSealedClosedInput = 0;
        size_t holeFacesAdded = 0;
        size_t openBoundaryLoopsSkipped = 0;
        size_t facesBeforeHoles = 0;
        double qexCoverage = 0.0;
        bool qexFallback = false;
        size_t patchesKept = 0;
        size_t patchesDropped = 0;
        size_t boundaryLoops = 0;
        size_t openEdges = 0;
        size_t nonManifoldEdges = 0;
        size_t duplicateFacesRemoved = 0;
        size_t degenerateFacesRemoved = 0;
        size_t weldedVertices = 0;
        size_t nonManifoldFacesRemoved = 0;
        size_t vertexUvsDropped = 0;
        size_t aspectClampedEdges = 0;
        size_t aspectClampedFaces = 0;
        size_t aspectRejectedFaces = 0;
        size_t facesTooLongRemaining = 0;
    };

    const ExtractionStats& extractionStats() const;

    // The raw connections produced by extractConnections(), before graph cleanup.
    const std::vector<std::pair<Vector3, Vector3>>& extractedConnections() const;

    void setOriginalTriangleUvs(const std::vector<std::vector<Vector2>>* originalTriangleUvs);
    void setSingularVertices(const std::vector<size_t>* singularVertices);

    // Optional high-resolution original surface for BVH projection and crease
    // verification; falls back to the working mesh when unset.
    void setProjectionSurface(const std::vector<Vector3>* vertices,
        const std::vector<std::vector<size_t>>* triangles,
        const std::vector<int>* faceMaterialIds = nullptr);

    void setFeatureGraph(const FeatureGraph* featureGraph);
    void setProgressHandler(ProgressHandler progressHandler);

    // The pipeline's entry point: every knob at once, from one struct.
    void setExtractionOptions(const ExtractionOptions& options);

    void setPositionTolerance(double tolerance);
    void setIslandAreaFraction(double fraction);
    void setWeldPatches(bool weld);
    void setGradedHoleFilling(bool graded);
    void setProjectedHoleCaps(bool projected);
    void setSealClosedInputHoles(bool seal);
    void setHoleLengthThresholds(double smallEdges, double largeEdges);
    void setHoleTargetEdgeLength(double targetEdgeLength);
    void setCleanDegenerate(bool enabled);
    void setMaximumAspect(double maximumAspect);
    void setSharpEdgeDegrees(double degrees);
    void setLocalRemesh(bool enabled);

    // Per connection of extractedConnections(): 0 untouched, 1 on a triangle whose uv
    // was repaired, 2 added by holdSingularLines(). Drives the [Param] preview color.
    const std::vector<uint8_t>& extractedConnectionMoved() const;

    // Single-shot by contract.
    bool extract();

    struct Impl;

private:
    std::unique_ptr<Impl> m_impl;
};

} // namespace AutoRemesher

#endif
