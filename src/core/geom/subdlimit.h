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
#ifndef AUTO_REMESHER_SUBDLIMIT_H
#define AUTO_REMESHER_SUBDLIMIT_H

#include <AutoRemesher/Vector3>
#include <cstddef>
#include <vector>

namespace AutoRemesher {

// SubD limit-surface fitting for a quad control cage (#106).
//
// A Catmull-Clark cage does not pass through its own limit surface: the limit
// surface sits strictly inside the cage, which is why a remeshed quad mesh
// imported into Blender/Maya with a subdivision modifier "shrinks" and no longer
// hugs the source model.  The fix is not to subdivide and pull the result back -
// that changes the topology the DCC will see.  It is to move each control vertex
// by the amount that makes its own limit position land on the target surface,
// which is a small, well-conditioned inverse problem.
//
// The limit position of a valence-n vertex, with neighbours `n_i` and incident
// face centroids `f_i`, is
//
//   L = ( n(n-1)*V + 2*sum(n_i) + 4*sum(f_i) ) / ( n(n+5) )
//
// (the standard Catmull-Clark 1-ring limit stencil; it follows from the refined
// vertex rule V' = (F + 2R + (n-3)V)/n being applied to the (2n+1) state
// [V, neighbours, face points] to a fixed point - see the derivation note in
// subdlimit.cpp, including why the more commonly quoted "n^2*V + 4*midpoints +
// sum(face points)" form is off by one factor and lands 0.875 instead of 0.75 on
// a cube corner).
//
// Because the mask's weights sum to 1 and all of them sit on the 1-ring, a
// correction the whole ring shares - which is what the "the subdivision shrinks
// towards the neighbours" offset is - moves the limit position about 1:1, so the
// iteration is V += damping * (T - L), with T the closest point of the reference
// surface.  Evaluated Jacobi-style (every limit comes from the same cage), four
// rounds take the residual down by roughly half to a fifth each round depending on
// how local the correction is.
//
// What must not move: a vertex on an open border or on a feature edge.  Moving
// those is what flattens a chamfer or a modelled opening, and the whole point of
// pinning is that the fit is a *correction*, not a re-solve.  The pins come from
// the cage itself (dihedral angle and edge valence), so the fit needs no extra
// input from the field stage.
struct SubdLimitFitOptions {
    // Jacobi rounds.  Each round costs one limit-position pass over the cage plus
    // one BVH projection per unpinned vertex, so this is the knob that trades
    // seconds for the last digits.
    int iterations = 4;
    // Fraction of the offset applied per round.  The limit mask's weights sum to 1,
    // so a smooth (low-frequency) correction moves the limit surface about 1:1 and
    // 1.0 is the natural step; 0.8 leaves room for the curvature terms without
    // slowing a four-round fit down.
    double damping = 0.8;
    // A shared edge whose dihedral angle is at or above this pins both endpoints.
    // The pipeline hands over the same number --feature-deg gives the rest of the
    // run, so "sharp" means one thing across the tool.
    double featureDegrees = 35.0;
    // A limit vertex further than this fraction of the bounding-box diagonal from
    // the reference surface is not corrected: the nearest point belongs to another
    // part of the model (a limb next to the torso), and pulling towards it folds
    // the cage.
    double maximumProjectionFraction = 0.05;
    // Ceiling on how far one vertex may travel from where it started, as a fraction
    // of the diagonal.  The fit corrects the shrink of a subdivision level, which is
    // a few percent of the diagonal on a coarse cage (a 108-quad sphere needs more
    // than 2%) and a fraction of that on a dense one, so the ceiling is a
    // runaway guard rather than the thing that decides the result: the report counts
    // clampedVertices, and a non-zero count means the guard, not the surface, was
    // the limit.
    double totalDisplacementFraction = 0.05;
    // Measure one level of Catmull-Clark subdivision against the reference before
    // and after the fit.  That pair is the acceptance number for the feature, and
    // it costs one extra subdivision plus two BVH passes.
    bool measureSubdivision = true;
};

// The one-level deviation of the control cage's refinement from the reference
// surface: what a DCC shows after one subdivision level.
struct SubdLimitMeasurement {
    std::size_t samples = 0;
    double mean = 0.0;
    double rms = 0.0;
    double p95 = 0.0;
    double max = 0.0;
};

struct SubdLimitFitReport {
    bool applied = false;
    std::size_t vertices = 0;
    std::size_t movedVertices = 0;
    std::size_t pinnedVertices = 0;
    std::size_t boundaryEdges = 0;
    std::size_t creaseEdges = 0;
    std::size_t nonManifoldEdges = 0;
    // Vertices whose projection was refused as out of reach (see
    // maximumProjectionFraction) - a non-zero count on a thin feature is the
    // signal that the fit left that part alone instead of folding it.
    std::size_t skippedProjections = 0;
    // Vertices the displacement ceiling stopped part-way.  A large count means
    // the ceiling, not the surface, decided the result.
    std::size_t clampedVertices = 0;
    int iterations = 0;
    double damping = 0.0;
    double featureDegrees = 0.0;
    double diagonal = 0.0;
    double maxDisplacement = 0.0;
    double meanDisplacement = 0.0;
    SubdLimitMeasurement beforeSubdivision;
    SubdLimitMeasurement afterSubdivision;
};

// One edge a DCC needs as a crease so its subdivision reproduces what the fit
// preserved.  `boundary` is set for an open-border edge, which some importers
// want weighted differently from a modelled crease.
struct SubdCreaseEdge {
    std::size_t a = 0;
    std::size_t b = 0;
    double degrees = 0.0;
    bool boundary = false;
};

// Move the control cage so the limit surface of every unpinned vertex lands on
// the reference mesh.  Reference triangles are the high-poly the run started
// from; the projection is the same exact BVH the deviation block uses.
// Returns false (and leaves `vertices` untouched) when there is nothing to fit:
// no faces, a non-manifold cage, or a reference without triangles.
bool fitSubdLimitSurface(std::vector<Vector3>* vertices,
    const std::vector<std::vector<std::size_t>>& faces,
    const std::vector<Vector3>& referenceVertices,
    const std::vector<std::vector<std::size_t>>& referenceTriangles,
    const SubdLimitFitOptions& options,
    SubdLimitFitReport* report = nullptr);

// The limit position of one vertex of a quad cage (see the formula above).
Vector3 subdLimitPosition(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<std::size_t>>& faces,
    std::size_t vertexIndex);

// One Catmull-Clark level on a quad (or n-gon) cage, boundary and crease rules
// included.  Used by the fit's own before/after measurement and by the manual
// gate in tools/subd_limit_fit_check.py, which re-implements it to keep the two
// from agreeing by construction.
bool subdivideCatmullClarkOnce(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<std::size_t>>& faces,
    std::vector<Vector3>* outVertices,
    std::vector<std::vector<std::size_t>>* outFaces);

// Edges the fit pins: open border, non-manifold, and dihedral at or above
// featureDegrees.  Exposed because the run also writes them as a .crease sidecar
// (and reports the counts), and because the pin set is the honest answer to "did
// the fit flatten my features".
std::vector<SubdCreaseEdge> collectSubdCreaseEdges(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<std::size_t>>& faces,
    double featureDegrees);

}

#endif
