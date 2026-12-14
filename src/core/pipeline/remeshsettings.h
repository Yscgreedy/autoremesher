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
#ifndef AUTO_REMESHER_REMESH_SETTINGS_H
#define AUTO_REMESHER_REMESH_SETTINGS_H

#include <AutoRemesher/BudgetCalibration>
#include <AutoRemesher/FeaturePolicy>
#include <AutoRemesher/Subdivision>

#include <cstddef>
#include <optional>

namespace AutoRemesher {

// The progress callback a run reports through.  Spelled here as well as on the
// facade because this header must not include autoremesher.h - the facade is what
// includes it.
using AutoRemesherProgressHandler = void (*)(void* tag, float progress, const char* status);

// The knobs one AutoRemesher run reads, grouped by the question they answer.
//
// Why this exists (#165): the facade carries one setter per knob, and a caller that
// wanted to change three numbers at once had to spell three calls in the right
// order, with no way to see from the call site which settings it had left alone.
//
// The setters stay - they are what the per-knob CLI path and every existing caller
// use, and removing them would break source compatibility for no gain.  These
// structs add a way to say a whole sub-domain at once.  Every field starts at the
// value the corresponding setter's absence produces, so a group that is only
// partly filled in leaves the rest at exactly the state an untouched AutoRemesher
// has; AutoRemesher::configure() forwards each field to its setter, which keeps
// the state/store/fingerprint plumbing in one place.

// Density, feature detection and the triangle budget: "what shape am I asking
// for", not "what do I do with it afterwards".
struct RemeshOptions {
    size_t targetTriangleCount = 0;
    double scaling = 0.0;
    // The gradient-adaptive remesh strength.  0 turns the field off.
    double adaptivity = 1.0;
    double anisotropy = 1.0;
    // The two angles are the values the facade's own defaults name; spelled as
    // literals here because the constexpr they come from lives in autoremesher.h,
    // which is what includes this header.
    double sharpEdgeDegrees = 90.0;
    double smoothNormalDegrees = 0.0;
    // #230: the preset's feature policy.  sharpEdgeDegrees only says which edges
    // are features; this decides how they are protected.  Organic is the
    // historical default and leaves every hard-surface protection off.
    FeaturePolicy featurePolicy = FeaturePolicy::Organic;
};

// Which of the cover's recovery paths may fire: the switches that decide what a
// difficult input does instead of failing.
struct TopologyRecoveryOptions {
    bool exactTargetQuads = false;
    bool relativePositionTolerance = true;
    double islandAreaFraction = 0.0;
    bool weldPatches = false;
    bool localRemesh = false;
    double maximumAspect = 0.0;
    bool cleanDegenerate = true;
    int coverAttempts = 0;
    int curlMode = 0;
    // Nullopt means "the pipeline decides"; a value means the caller chose.
    // The two defaults match the constants the facade declares.
    std::optional<bool> gradedHoleFilling = true;
    std::optional<bool> sealClosedInputHoles = true;
    bool projectedHoleCaps = false;
    // Keep the caller's openings open by count instead of by proximity.  A plain
    // bool, not an optional: configure() is a full state reset, so the field has to
    // travel with it or a setter call would survive into the next configuration.
    bool keepOpenBoundaries = false;
};

// The UV layout that comes out.  Apart from RemeshOptions because a caller
// searching candidates turns most of it off while still needing the same density.
struct UvOptions {
    bool exportUvs = true;
    bool packing = true;
    size_t packItemFaces = 0;
    // Negative means "shrink the margin"; --uv-margin converts a positive number
    // to that form, which is why the sign is meaningful here.
    std::optional<double> packMargin;
    bool packByMaterial = false;
    double paddingPixels = 0.0;
    size_t bakeResolution = 2048;
    int relaxIterations = 0;
    int repairAttempts = 3;
    bool splitSelfOverlap = true;
    double overlapTarget = 1.0;
    double featureDegrees = 35.0;
};

// The mirror/snap passes.  One block because they only make sense together: a
// plane without a mode, or a tolerance without an axis, is a caller mistake.
struct SymmetryOptions {
    int axis = 0;
    std::optional<double> plane;
    // 0 mirror, 1 check, 2 snap, 3 soft-snap, 4 pre-mirror: the integers the
    // setter already takes, because --symmetry-mode spells them that way.
    int mode = 0;
    bool keepPositive = true;
    double tolerance = 0.002;
};

// The measurements a report carries.  Turning one off is how a caller says "do
// not spend the time", so these stay apart from the shape knobs.
struct MeasurementOptions {
    bool measureFlow = true;
    bool measureDeviation = false;
    int twistRelaxIterations = 0;
    double twistRelaxStrength = 0.25;
    // #106: inverse Catmull-Clark on the finished cage.  Off during a candidate
    // search - the search compares topology, not the limit surface.
    bool subdLimitFit = false;
    int subdLimitFitIterations = 4;
    double subdLimitFitDamping = 0.8;
    bool reportEnabled = true;
    bool captureDebugSnapshots = false;
};

// The final subdivision pass, when the caller wants one.
struct UpsampleOptions {
    bool smooth = false;
    int levels = 2;
    UpsampleMode mode = UpsampleMode::Loop;
};

// Everything above, plus the two callbacks.  AutoRemesher::configure() applies it
// in the same order the individual setters would have been called.
struct RemeshSettings {
    RemeshOptions remesh;
    TopologyRecoveryOptions recovery;
    UvOptions uv;
    SymmetryOptions symmetry;
    MeasurementOptions measurement;
    UpsampleOptions upsample;
    std::optional<BudgetCalibration> budgetCalibration;
    AutoRemesherProgressHandler progressHandler = nullptr;
    void* tag = nullptr;
};

} // namespace AutoRemesher

#endif // AUTO_REMESHER_REMESH_SETTINGS_H
