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
#ifndef AUTO_REMESHER_DEVIATION_H
#define AUTO_REMESHER_DEVIATION_H
#include <AutoRemesher/Vector3>
#include <cstddef>
#include <vector>

namespace AutoRemesher {

// How far the output sits from the surface it was made from.  Exact BVH queries
// eliminate ring-truncation blind spots; bidirectional sampling catches missing
// input features that one-way output-to-input distance hides.
struct DeviationStats {
    size_t samples = 0;
    size_t unresolved = 0; // retained for schema compatibility; 0 with exact BVH
    double mean = 0.0;
    double rms = 0.0;
    double p50 = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
    double max = 0.0;

    // Input bounding-box diagonal and normalized forward percentiles (% of diag).
    double diag = 0.0;
    double rmsPctDiag = 0.0;
    double p95PctDiag = 0.0;
    double p99PctDiag = 0.0;
    double maxPctDiag = 0.0;

    // Bidirectional (input -> output) and symmetric surface distance.
    bool haveBidirectional = false;
    size_t reverseSamples = 0;
    double reverseMean = 0.0;
    double reverseRms = 0.0;
    double reverseP95 = 0.0;
    double reverseP99 = 0.0;
    double reverseMax = 0.0;
    double symmetricRms = 0.0;
    double symmetricRmsPctDiag = 0.0;
    double hausdorff = 0.0;
    double hausdorffPctDiag = 0.0;

    // Angle between output vertex normals and matched input surface normals.
    bool haveNormalDeviation = false;
    double normalP50Deg = 0.0;
    double normalP95Deg = 0.0;

    // Signed volume preservation for closed meshes.
    bool haveVolume = false;
    double inputVolume = 0.0;
    double outputVolume = 0.0;
    double volumeErrorPct = 0.0;

    // Level-1 Catmull-Clark subdivision limit-surface deviation against input BVH.
    bool haveSubd1Deviation = false;
    double subd1Rms = 0.0;
    double subd1RmsPctDiag = 0.0;
    double subd1Max = 0.0;
    double subd1MaxPctDiag = 0.0;
};

// Exact distance from every point to the nearest place on the triangle surface
// using a flat BVH (cellScale is retained for API compatibility).
DeviationStats measureDeviation(const std::vector<Vector3>& points,
    const std::vector<Vector3>& surfaceVertices,
    const std::vector<std::vector<size_t>>& surfaceFaces,
    double cellScale = 2.0);

// Nearest point on the reference surface for every probe point, with the exact
// distance.  measureSurfaceDeviation() answers "how far", the SubD limit fit
// answers "towards where" - both from the same BVH, so a fit and the deviation it
// reports can never be measuring two different surfaces.  A point with no
// reachable triangle keeps Vector3() and an infinite distance.
bool projectToSurface(const std::vector<Vector3>& points,
    const std::vector<Vector3>& surfaceVertices,
    const std::vector<std::vector<size_t>>& surfaceFaces,
    std::vector<Vector3>* outPoints,
    std::vector<double>* outDistances,
    std::vector<Vector3>* outNormals = nullptr);

// Per-vertex surface distance of `points` to the triangle surface: the same exact
// BVH query measureDeviation() runs, keeping the array instead of collapsing it
// into percentiles.  A point the BVH cannot resolve keeps -1, so a caller can tell
// "no sample" from "distance 0".  This exists because the diagnostic heatmap needs
// one number per vertex and re-deriving it (a linear nearest-triangle scan) would
// be a second, slower definition of the same measurement.
std::vector<double> measureDeviationPerPoint(const std::vector<Vector3>& points,
    const std::vector<Vector3>& surfaceVertices,
    const std::vector<std::vector<size_t>>& surfaceFaces);

// Bidirectional surface-to-surface deviation, normal deviation, and closed-mesh
// volume preservation between the remeshed output and the original input surface.
DeviationStats measureSurfaceDeviation(const std::vector<Vector3>& outputVertices,
    const std::vector<std::vector<size_t>>& outputFaces,
    const std::vector<Vector3>& inputVertices,
    const std::vector<std::vector<size_t>>& inputFaces);

}

#endif
