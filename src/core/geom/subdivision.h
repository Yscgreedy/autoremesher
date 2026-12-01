/*
 *  Copyright (c) 2026 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved.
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
#ifndef AUTO_REMESHER_SUBDIVISION_H
#define AUTO_REMESHER_SUBDIVISION_H

#include <AutoRemesher/Vector3>
#include <cstddef>
#include <vector>

namespace AutoRemesher {

// Crease-aware Loop subdivision: the pass that lets a low-poly input reach the
// isotropic stage as the surface it approximates instead of as the facets it is
// written with.  A 80-200 triangle sphere handed to the remesher is flat
// everywhere, so the quads follow the facets and the result reads as lumpy at
// any target count; one or two Loop rounds before the isotropic pass replace
// that shell with a curvature-continuous one.
//
// The subdivision is piecewise smooth (Hoppe's crease rules), not plain Loop:
// an edge above Options::featureDegrees, a material boundary, an open border and
// a non-manifold edge are all sharp, and their edge point stays on the midpoint.
// A vertex touched by exactly two sharp edges follows the cubic B-spline curve
// rule (1/8, 6/8, 1/8), which is what keeps a chamfer a chamfer; a vertex where a
// crease ends, a corner, or a non-manifold vertex is left exactly where it is.
// Everything else uses the Loop mask.
//
// The class is one entry point on purpose: the caller says how dense the input
// may become and how sharp is sharp, and gets back whether anything happened
// plus the counts a report needs.  Level selection, the budget ceiling, the
// stencils and the attribute propagation all live behind it.
class MeshSubdivision {
public:
    struct Options {
        // Upper bound on the number of refinement rounds.  Each round multiplies
        // the triangle count by four, so 2 is already 16x.
        int maximumLevels = 1;
        // A shared edge whose dihedral is at or above this stays sharp.  The
        // pipeline hands over the same number --feature-deg gives the rest of the
        // run, so "hard" means one thing across the tool.
        double featureDegrees = 35.0;
        // 0 = use maximumLevels as written.  Otherwise the smallest level count
        // that brings the triangle count up to this value is used, and NOTHING
        // happens when the mesh is already that dense - the pass exists to fill a
        // density gap, not to refine a mesh that already has one too many faces.
        std::size_t targetTriangles = 0;
        // Hard ceiling on the output triangle count.  A level that would cross it
        // is dropped instead; 0 means no ceiling.  This is the guard that stops a
        // mistyped --target-quads from turning a 1,000 triangle input into a
        // memory failure.
        std::size_t maximumTriangles = 0;
    };
    struct Stats {
        bool applied = false;
        int levels = 0;
        std::size_t inputTriangles = 0;
        std::size_t outputTriangles = 0;
        // Sharp edges found at the last level that ran: how much of the surface
        // was told to stay hard.
        std::size_t creaseEdges = 0;
        // True when the level count was reduced to respect maximumTriangles.
        bool limitedByBudget = false;
    };

    // Refines p triangles in place.  Returns false and leaves every argument
    // untouched when the mesh was not refined: a non-triangle face, an index out
    // of range, an attribute array whose size does not match, a mesh that is
    // already at least targetTriangles dense, or a level count that the budget
    // ceiling reduced to zero.  p faceMaterialIds inherits the parent's id in
    // all four children, and p vertexScalars (a per-vertex channel such as the
    // density multiplier) is carried with the same stencils as the positions, so
    // neither array loses its correspondence with the mesh.
    static bool subdivide(std::vector<Vector3>& vertices,
        std::vector<std::vector<std::size_t>>& triangles,
        const Options& options,
        std::vector<int>* faceMaterialIds,
        std::vector<double>* vertexScalars,
        Stats* stats);
};

}

#endif
