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

namespace AutoRemesher {

// Everything the pipeline can tell the extractor about how to run, in one value
// object with one default table.
//
// It used to be ten individual setters, and the pipeline applied only some of
// them: the switches went through `if (m_flag) setFlag(true)`, which reproduces
// the extractor's own default only while that default happens to be false.  Every
// one of those defaults could have been flipped by an unrelated change, and the
// first thing to break would have been the negative flag: `--no-graded-holes`
// would have kept filling holes, with nothing in the report saying otherwise.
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
};

}

#endif
