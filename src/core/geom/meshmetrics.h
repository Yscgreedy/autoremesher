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
#ifndef AUTO_REMESHER_MESHMETRICS_H
#define AUTO_REMESHER_MESHMETRICS_H
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <cstddef>
#include <vector>

namespace AutoRemesher {

// The two blocks a retopology reviewer reads before deciding "can this be
// modelled on": how far the quads are from a clean grid (morph), and whether
// the edge flow follows the surface (flow).
//
// These exist because the consumer's own gate (quad_metrics.py, 38 checks in 5
// groups) could not be answered from the CLI report: the morph and flow groups
// were the part that still needed Blender, at 40-60 s per asset.  Every number
// below is therefore *defined* the way that script defines it - same edge
// population, same percentile interpolation, same epsilons - so the two must
// agree on the same file instead of describing two different meshes.  The
// definitions are spelled out per field rather than left to a README: a field
// whose definition lives elsewhere is a field that drifts.
//
// Two conventions run through the whole struct and are not repeated per field:
// - A "population" is the set of *unique* undirected edges (or faces) of the
//   mesh, each counted once; a half-edge walk that counts interior edges twice
//   would move every mean and every percentile.
// - A percentile is the order statistic with linear interpolation
//   (numpy.percentile's default), not the nearest-rank value that
//   QualityRange uses: the consumer compares these numbers against its own
//   script at 1%, and nearest-rank differs by more than that on a small mesh.
struct MorphStats {
    size_t faces = 0;
    size_t quadFaces = 0;
    // quads / faces * 100.  The budget gate reads the same run's face count, so
    // this is the number that says "the extraction produced a quad mesh" rather
    // than "the extraction mostly produced one".
    double quadRatioPct = 0.0;

    // Interior vertices are the ones no boundary edge touches.  A vertex on the
    // border is irregular by construction (valence 2-3), so counting it would
    // make every open model look like a pole farm; the consumer's script makes
    // the same split, and irregularVertexPct/polePer1kFaces are both defined on
    // the interior set only.
    size_t interiorVertices = 0;
    size_t irregularVertices = 0;
    double irregularVertexPct = 0.0;
    // Over all vertices, border included: a valence-27 fan at the border is a
    // defect the interior-only figures would hide.
    size_t valenceMax = 0;
    // The same maximum split by population.  A six-valent fan on the border is
    // how quads meet an opening; one ring inside the same fan is the defect an
    // acceptance gate should name.  #131 states its target on the interior set
    // ("interior valenceMax <= 5, occasional 6"), so both are reported instead
    // of one being derived from the other.
    size_t valenceMaxInterior = 0;
    size_t valenceMaxBoundary = 0;
    // Interior vertices that break the "occasional 6" allowance.  A cap written
    // as valenceMax <= 6 cannot see the difference between one such vertex and
    // eight, and that difference is what tells a stray pole from a hole fan.
    size_t valenceAboveSix = 0;
    // Shannon entropy of the interior valence histogram, in bits.  A perfect
    // quad grid is 0 (every interior vertex has valence 4); one stray valence
    // spreads the histogram and the number rises.  It answers "how many
    // different valences live here", which a max cannot.
    double valenceEntropyBits = 0.0;
    // Interior poles per 1000 faces.  The percentage above scales with the
    // mesh; this one is comparable across budgets, which is what the consumer's
    // table needs when it lines up a 6k and a 30k run of the same asset.
    size_t poleCount = 0;
    double polePer1kFaces = 0.0;

    // Coefficient of variation (population standard deviation / mean) of the
    // unique edge lengths, and the p90/p10 ratio of the same set.  The CV is
    // scale free, the ratio is what a reviewer can see ("the longest edges are
    // 3x the shortest").
    size_t edges = 0;
    double edgeLengthMean = 0.0;
    double edgeLenCv = 0.0;
    double edgeLenP90P10 = 0.0;

    // Ratio of the longest to the shortest side of a quad, p95 over quads.  The
    // p95 rather than the max because one collapsed sliver sets a max and says
    // nothing about the mesh.
    double quadAspectP95 = 0.0;
    // Share of quads whose aspect is above 4, in percent: the tail the p95
    // hides, which is the part a UV bake and a subdivision surface both punish.
    double quadAspectBadPct = 0.0;
    // CV of the quad areas: a grid whose faces are of wildly different sizes
    // bakes unevenly and deforms unevenly even when every face is a square.
    double quadAreaCv = 0.0;
    // Share of quads, in percent, whose four corners miss the best-fit plane by
    // more than 5% of the longest side.
    double quadNonplanarPct = 0.0;
    // Twist: the angle between the two triangles a quad's own diagonal splits it
    // into.  Scale free by construction, and the reason it matters is that the
    // downstream renderer triangulates along that diagonal - at 15 degrees the
    // crease becomes visible.  p95 over quads plus the share above 15 degrees.
    double quadTwistP95Deg = 0.0;
    double quadTwistBadPct = 0.0;
    // Quads whose corners cross (a bowtie) with no area to speak of.  Should be
    // 0; a non-zero count is a topology bug, not a quality figure.
    size_t quadBowtieCount = 0;
    // Share of unique edges, in percent, whose two faces fold back on each other
    // by more than 170 degrees.  A boundary edge counts as folded, because a
    // surface that stops has no dihedral to measure and the consumer counts it
    // the same way.
    double foldedEdgePct = 0.0;

    // Largest of |quads - target| / target and |faces - target| / target, in
    // percent.  0 when no target was requested.
    double budgetErrPct = 0.0;
    bool haveBudget = false;

    // Share of interior poles that sit on a reference feature line, filled in by
    // the caller from the flow block (it needs the reference surface, which the
    // morph block does not).  Reported inside morph because the consumer's gate
    // reads it there.  havePoleOnFeature is false when no reference was measured,
    // which is what makes the field null instead of a fake 0.
    double poleOnFeaturePct = 0.0;
    bool havePoleOnFeature = false;

    // Scaled Jacobian per quad (min over its 4 corners against face normal, in [-1, 1]).
    // Values <= 0 mark concave, inverted, or degenerate quads that bowtie checks miss.
    double scaledJacobianMin = 0.0;
    double scaledJacobianP01 = 0.0;
    double scaledJacobianP05 = 0.0;
    size_t scaledJacobianNegativeCount = 0;
    double scaledJacobianNegativePct = 0.0;

    // Interior corner angle distribution across all quad corners (degrees).
    double quadAngleMinDeg = 0.0;
    double quadAngleP05Deg = 0.0;
    double quadAngleP95Deg = 0.0;
    double quadAngleMaxDeg = 0.0;
    double quadAngleWithin60To120Pct = 0.0;

    // Pole clustering: interior edges whose both endpoints are interior poles (valence != 4).
    size_t adjacentPoleEdges = 0;
    double adjacentPoleRatio = 0.0;

    // Faces involved in at least one non-adjacent triangle-triangle self-intersection.
    size_t selfIntersectingFaces = 0;

    // Self-intersection severity (#215), defined the way tools/metrics/si_severity.py
    // defines it.  selfIntersectingFaces above keeps its original quick count
    // (trianglesProperlyIntersect, faces involved); the fields below classify
    // non-adjacent source-face pairs from their fan triangles:
    //   * SI face pair: transversal penetration (both triangles strictly straddle
    //     the other's plane by more than eps, and their chords on the line of
    //     plane intersection overlap by more than eps) or coplanar overlap
    //     (positive intersection area > eps * diagonal^2).
    //   * contact: touching within eps without positive penetration/overlap; it is
    //     not an SI face pair and is reported separately.
    //   * eps = 1e-7 * bounding-box diagonal of the vertices referenced by faces.
    // Shells are face connected components through shared edges, the same
    // definition the Python tool uses.
    size_t siFacePairCount = 0; // SI source-face pairs (penetrating + coplanar)
    size_t siFaceCount = 0; // unique faces in at least one SI face pair
    size_t siPenetratingFacePairCount = 0;
    size_t siCoplanarOverlapFacePairCount = 0; // SI face pairs with no penetrating triangle pair
    size_t siContactFacePairCount = 0; // contact-only face pairs (not already SI)
    size_t siSameShellFacePairCount = 0;
    size_t siCrossShellFacePairCount = 0;
    // Unique SI faces in same-shell / cross-shell pairs respectively; a face can
    // appear in both sets when it intersects faces in its own and another shell.
    size_t siSameShellFaceCount = 0;
    size_t siCrossShellFaceCount = 0;
    // Maximum plane-wise penetration depth over penetrating SI face pairs, in
    // percent of the bounding-box diagonal.  h_A = min(max(dA), -min(dA)) for A's
    // vertices against B's plane, h_B likewise, depth = min(h_A, h_B) per
    // triangle pair; a face pair takes its maximum over its triangle pairs.
    // Undefined (haveSiPenetrationDepth false, emitted as JSON null) when no
    // penetrating SI face pair exists; coplanar overlaps carry no depth.
    bool haveSiPenetrationDepth = false;
    double siMaxPenetrationDepthPct = 0.0;
};

// Edge flow: does the quad grid follow the surface it was fitted to?
//
// Everything here needs the *input* mesh as a reference (its creases and its
// principal curvature directions), so this block is measured against the
// triangles the caller handed in, not against itself.  A block that could only
// be measured on the output would report a mesh as clean because it has nothing
// to disagree with.
struct FlowStats {
    // Rings are the faces an edge loop passes through.  A quad contributes two
    // "steps" (its two pairs of opposite edges); two steps are neighbours when
    // they share an edge, and a ring is one connected component of that relation.
    // A ring is *closed* when every step in it has both of its edges shared with
    // another step - that is what makes the loop selectable and what lets a
    // bevel or a loop cut travel around the model without stopping.  The
    // percentage is faces in closed rings over all quads, which is the form the
    // consumer's gate states (>= 60%).
    size_t quadFaces = 0;
    size_t ringComponents = 0;
    size_t closedRings = 0;
    // Steps with fewer than two shared edges: the points where a loop stops.
    size_t openSteps = 0;
    size_t facesInClosedRings = 0;
    // Deprecated (#241): this is the share of quad faces in rings that no output
    // boundary edge cuts - a boundary/open-mesh proxy, not ring flow quality.
    // Kept unchanged so existing consumers keep parsing the same number; read
    // boundaryPiercedRingPct for the explicit statement of what it measures.
    double ringClosedFacePct = 0.0;
    // Longest and median ring length, in faces: a mesh can be 100% closed with
    // rings of 4 faces, which is not a modelling aid.
    size_t ringLengthMedian = 0;
    size_t ringLengthMax = 0;
    // Closed rings that self-cross (visit a quad along both axes) or wrap excessively
    // like a helix/spiral around the surface.
    size_t spiralRings = 0;
    double spiralRingFacePct = 0.0;
    // #241: rings cut by an open boundary edge, stated directly.  An output
    // boundary edge is a unique undirected edge used by exactly one output face;
    // the counts below mirror topology.exported (boundaryEdges / boundaryLoops).
    // A ring is *pierced* when any step in it owns a boundary edge.
    // boundaryPiercedRingPct is pierced ring components / all ring components
    // * 100.  It is defined only on an open output: with zero boundary edges
    // haveBoundaryPiercedRing stays false and the report emits null (N/A).
    size_t boundaryEdgeCount = 0;
    size_t boundaryLoopCount = 0;
    size_t boundaryPiercedRings = 0;
    double boundaryPiercedRingPct = 0.0;
    bool haveBoundaryPiercedRing = false;

    // Crease coverage: how much of the output's edge set sits on a feature of
    // the input.  A feature edge is an input edge whose dihedral is at least
    // 35 degrees, or an input boundary edge.  Every output edge is sampled at
    // three points; a sample counts as covered when it is within half an output
    // mean edge length of some feature edge midpoint.  Percent, 0..100.
    bool haveCrease = false;
    size_t referenceCreaseEdges = 0;
    // Recall, and the definition the consumer's gate reads: of the input's feature
    // edges, the share whose midpoint is within 0.5 * mean output edge length of a
    // sample point of some output edge.  Feature = dihedral >= creaseFeatureDegrees
    // (--feature-deg, default 35) or a boundary edge of the reference.
    double creaseCoveragePct = 0.0;
    double creaseCoverageSourceToOutputPct = 0.0;
    // Precision: of the samples on the output's edge set, the share within that
    // distance of a feature midpoint.  Reported alongside the recall because it
    // measures a different thing - an invented edge near a crease is not a missed
    // crease - so neither direction may be read as the other.
    double creaseCoverageOutputToSourcePct = 0.0;
    double creaseFeatureDegrees = 35.0;
    // Tangential angular alignment between covered reference feature edges and their
    // matched output edges (0..90 deg); catches staircasing that distance-only recall misses.
    bool haveCreaseAlign = false;
    double creaseAlignP50Deg = 0.0;
    double creaseAlignP95Deg = 0.0;
    double creaseAlignWithin15Pct = 0.0;
    // Interior poles (valence != 4) within 1.5 mean edges of a feature midpoint,
    // as a share of all interior poles.  morph.poleOnFeaturePct in --json: a pole on
    // a crease is where a loop has to stop, a pole on a flat panel is a defect.
    // 1.5 is the consumer's band (quad_metrics.py pole_on_feature_pct), not the 0.5
    // the coverage itself uses: a loop may terminate one face away from the crease.
    double poleOnFeaturePct = 0.0;
    size_t poleCount = 0;
    // Output edges whose own dihedral is above 45 degrees, i.e. edges the
    // remesher invented a fold on, far from any input feature: a false crease is
    // a shading seam that no reference surface explains.  Count over the same
    // 2-mean-edge distance the coverage uses.
    size_t falseCreaseCount = 0;
    size_t outputCreaseEdges = 0;

    // Edge flow alignment, measured against the input's principal curvature
    // directions: for every output edge, the angle between the edge and the
    // minimum-curvature direction of the nearest input vertex, folded into
    // 0..45 (min(angle, 90 - angle), because a curvature field is a crossed
    // field: an edge along *or* across the direction is aligned).  Only edges
    // where the direction is meaningful are evaluated - the top half of the
    // input's anisotropy - since a sphere or a plane has no direction to
    // follow.  Median angle in degrees and the share within 15 degrees.
    bool haveEdgeFlow = false;
    double edgeFlowAlignP50Deg = 0.0;
    double edgeFlowWithin15Pct = 0.0;
    size_t edgeFlowEvaluatedEdges = 0;
};

// Measures the morph block on the exported quads.  targetQuads is 0 when the
// caller did not ask for a budget, which leaves budgetErrPct unavailable rather
// than reporting a fake 0.
MorphStats collectMorph(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces, size_t targetQuads);

// Measures the flow block.  The reference mesh is the input surface (triangles
// and/or polygons; it is fan-triangulated internally, exactly like the consumer
// script's own reference handling).  An empty reference leaves the crease and
// edge-flow fields unavailable and still fills the ring block, which needs no
// reference at all.
// featureDegrees is the dihedral a reference edge needs to count as a feature:
// 35 is the historical value and the one quad_metrics.py uses; --feature-deg
// overrides it, because "why do our two numbers disagree" was answered by that
// flag on the consumer's side and it has to exist here too.
FlowStats collectFlow(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<Vector3>& referenceVertices,
    const std::vector<std::vector<size_t>>& referenceFaces,
    double featureDegrees = 35.0);

// Seams by reference region: are the UV cuts where the surface actually folds?
//
// Every definition below is the consumer's (quad_metrics.py, uv_seam* /
// seam_feature_ratio_chart_only), because the two tools have to answer with the
// same number on the same file:
// - A reference triangle is a *feature* triangle when one of its edges is a
//   boundary edge of the reference, or when that edge's dihedral angle against
//   the triangle sharing it is at least seamFeatureDegrees (30, not the 35 the
//   crease block uses: two thresholds, because a UV cut may be laid one face
//   away from a crease and 30 is what the consumer calibrates the split on).
// - An *output* face is a feature face when at least half of its sample points
//   (its centre plus every one of its vertices) have a feature triangle as their
//   nearest reference triangle.  The majority rule is the consumer's, and it is
//   what keeps a face straddling a crease from being counted on one side only.
// - A seam is the layout's seam: two faces share a 3D edge and the UV
//   coordinates at one of its endpoints disagree.  Both-feature edges are
//   counted as seamFeature, both-smooth as seamSmooth, a mixed pair is counted
//   in neither density (it is reported, because a cut that runs *along* a crease
//   should be an all-feature edge, and a mixed one means the cut drifted).
// The two densities are seams per 1000 faces *of their own region*, which is why
// they are comparable between meshes with different feature coverage.
struct SeamRegionStats {
    bool have = false;
    double seamFeatureDegrees = 30.0;
    size_t featureFaces = 0;
    size_t smoothFaces = 0;
    double featureFacePct = 0.0;
    size_t seamsFeature = 0;
    size_t seamsSmooth = 0;
    size_t seamsMixed = 0;
    // seamsFeature / featureFaces * 1000 and the smooth counterpart; 0 when the
    // region is empty, with haveDensity* telling "0 because none" from "0
    // because nothing there".
    double seamsPer1kFeature = 0.0;
    double seamsPer1kSmooth = 0.0;
    bool haveDensityFeature = false;
    bool haveDensitySmooth = false;
    // seamsPer1kFeature / seamsPer1kSmooth: > 1 means the cuts are on the folds,
    // which is the direction a modeller wants (a seam in a flat panel is a
    // visible texel-density step and nothing else).
    double seamFeatureRatio = 0.0;
    bool haveRatio = false;
};

// Measures the seam split above.  faceUvs holds one UV per face corner in faces
// order; a face without UVs contributes no seam.  An empty reference leaves
// have false rather than reporting every seam as smooth.
SeamRegionStats collectSeamRegions(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<Vector3>& referenceVertices,
    const std::vector<std::vector<size_t>>& referenceFaces,
    double seamFeatureDegrees = 30.0);

// Twist relaxation, in place: for every quad whose twist is above the threshold,
// move each of its corners along the quad's best-fit plane normal, by fraction
// times that corner's own signed distance to that plane.  Twist is an
// out-of-plane defect (four coplanar corners have zero twist whatever the quad's
// shape), so the plane distance is the only correction that lowers it; a
// tangential slide cannot.  A corner shared by several twisted quads moves by the
// average of their proposals, so opposing demands do not snap it to either.
//
// Returns the number of vertices that moved.  Every vertex moves at most
// fraction * (the mesh's mean edge length) per pass, which bounds the drift no
// matter how many passes run.
size_t relaxTwist(std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces, int iterations, double fraction,
    double thresholdDegrees = 15.0);

}

#endif
