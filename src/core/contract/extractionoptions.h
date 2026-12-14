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
#ifndef AUTO_REMESHER_EXTRACTION_OPTIONS_H
#define AUTO_REMESHER_EXTRACTION_OPTIONS_H

#include <AutoRemesher/FeaturePolicy>

namespace AutoRemesher {

// Everything the pipeline can tell the extractor about how to run, in one value
// object with one default table.
//
// A switch arrives as a value, not as a setter the pipeline calls only when the
// switch is true: `if (flag) setFlag(true)` reproduces the extractor's own default
// only while that default happens to be false, so a default-true field would stay
// on with nothing in the report saying otherwise.
//
// Two rules keep it honest:
//   * the defaults here are the extractor's own defaults, so a
//     default-constructed ExtractionOptions describes an unconfigured extractor;
//   * the extractor stores this struct and reads it, instead of keeping a second
//     copy of every field.
struct ExtractionOptions {
    // 0 keeps the historical fixed 1e-5 cross point weld.
    double positionTolerance = 0.0;
    // 0 keeps only the largest extracted patch; a positive share keeps every
    // patch above it and welds their coincident vertices.
    double islandAreaFraction = 0.0;
    // Runs the coincident-vertex weld even when only the largest patch is kept.
    bool weldPatches = false;
    // Ear clipping seals every boundary loop instead of applying the 8/65 edge
    // thresholds.
    bool gradedHoleFilling = false;
    // Large holes get a two-ring cap projected onto the source surface.
    bool projectedHoleCaps = false;
    // Seal every loop, whatever its perimeter: only correct when the input had no
    // boundary of its own, because then a hole is an extraction artifact.
    bool sealClosedInputHoles = false;
    // Keep the caller's openings open by count instead of by proximity: the island's
    // own boundary loops are the number of loops the output keeps, ordered by how
    // near they sit to that border, and only the residual ones past that count are
    // sealed.  Off by default because it changes what a coarse run delivers: a
    // boundary ring that drifts a couple of output edges away from the input border
    // stays open, which keeps the openings but also keeps the small interior cracks
    // the cover left when there are fewer output loops than input ones.
    bool keepOpenBoundaries = false;
    // Topology optimisation by one global energy instead of per-pass heuristics.
    bool localRemesh = false;
    // The end-of-extraction cleanup: weld zero length edges, drop degenerate and
    // duplicate faces, remove the faces around a non-manifold edge.
    bool cleanDegenerate = true;
    // Collapses a quad whose longest over shortest side exceeds this; 0 keeps
    // every face the topology passes produced.
    double maximumAspect = 0.0;
    // Flow guidance strength for the crease and curvature fields.
    double sharpEdgeDegrees = 0.0;
    // #230: preset-selected feature policy.  sharpEdgeDegrees only sets which
    // edges count as creases; the policy decides how crease corners are handled.
    FeaturePolicy featurePolicy = FeaturePolicy::Organic;
};

}

#endif
