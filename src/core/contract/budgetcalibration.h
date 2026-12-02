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
#ifndef AUTO_REMESHER_BUDGET_CALIBRATION_H
#define AUTO_REMESHER_BUDGET_CALIBRATION_H

#include <cstddef>
#include <vector>

namespace AutoRemesher {

// How much of the quad cover's UV area survives extraction is a property of the
// extractor, not of the cover solver.  The cover used to carry that number as a
// private constant (0.955; now 1.0, see below), which meant every change in the extraction passes
// silently invalidated the budget promise: the closed loop kept "converging"
// while shipping +64% (see docs/quad-budget-drift-20261119.md).
//
// The value is now an input with a declared provenance, so a caller can say
// "this run assumes 0.93 because the last run measured it", and the report can
// say whether the assumption held.
enum class CalibrationSource {
    Default = 0, // nobody supplied one: the library default (1.0 since 2026-11)
    Measured = 1, // carried over from a previous run's measured efficiency
    Caller = 2 // supplied explicitly by the application
};

struct BudgetCalibration {
    // Named so the CLI's documented default is this number, not a second copy of
    // it: tools/gen_cli_spec.py reads this line and fails when the two disagree.
    // 0.955 was calibrated before the extraction passes changed; measured on the
    // ico/body fixtures the actual yield is ~1.0, and the old constant biased the
    // delivered count by +4~5% and bought an extra cover attempt.  1.0 is the
    // default; callers can still pass a measured value.
    static constexpr double kDefaultEfficiency = 1.0;
    double efficiency = kDefaultEfficiency;
    // The budget promise is "within this percentage of the requested count".
    // The report compares the realised count against it; nothing in the solve
    // reads it, so it cannot influence the geometry.
    double tolerancePct = 5.0;
    CalibrationSource source = CalibrationSource::Default;

    BudgetCalibration() = default;
    // Implicit on purpose: a bare double at a call site still means "the
    // efficiency", which keeps every existing caller of the cover entry point
    // compiling unchanged.
    BudgetCalibration(double assumedEfficiency)
        : efficiency(assumedEfficiency)
        , source(CalibrationSource::Caller)
    {
    }
};

// One sample of the budget search, flattened for the report.
struct BudgetAttemptSummary {
    double scale = 0.0;
    double uvArea = 0.0;
    double boundaryLoss = 0.0;
    double predicted = 0.0;
    double error = 0.0;
    bool used = false;
};

// What the budget loop did, summed over the islands of one remesh.  This is the
// machine-readable answer to "was the target quads promise kept, and if not,
// was the calibration the reason" - the data the solver already computed and
// then dropped on the floor.
struct BudgetSummary {
    // False when the run never took the budget path (targetQuadCount == 0), so
    // a consumer can tell "nothing to report" from "reported zero".
    bool present = false;
    double efficiency = BudgetCalibration::kDefaultEfficiency; // what the solve assumed
    double tolerancePct = 5.0;
    CalibrationSource source = CalibrationSource::Default;
    size_t requested = 0; // sum of the per-island targets
    size_t predicted = 0; // sum of the winning sample's prediction
    size_t actual = 0; // faces that came out, after hole filling and the mirror
    // Faces the extractor produced before fixHoles() ran, summed over the islands.
    // qexYield is measured against this count rather than against |actual|, because
    // |actual| also carries what hole filling and the mirror added: the promise the
    // cover made is about extraction, and post-processing is a separate gain.
    size_t extracted = 0;
    // Sum of the winning samples' uv area, in cover cells.  Kept next to
    // predicted so "the prediction was wrong" and "the cover was given the wrong
    // area" can be told apart.
    double uvArea = 0.0;
    // extracted / predicted: how much of the covered area survived extraction.
    double qexYield = 0.0;
    // actual / extracted: what hole filling, the mirror and the cleanup passes did
    // to the extracted count (1.0 = they changed nothing).
    double postGain = 0.0;
    size_t holesFacesAdded = 0; // faces fixHoles() appended, summed over the islands
    size_t mirrorFacesAdded = 0; // faces the symmetry mirror copied
    // |actual| is the delivered face count, so it includes the two additions above
    // whenever they happened.  A consumer comparing it with predicted has to know
    // that; these flags are the answer, and the CLI budget block spells it out.
    bool actualIncludesHoleFaces = false;
    bool actualIncludesMirrorFaces = false;
    // actual / predicted when the run took the budget path, 0 when unknown.
    // A value far from "efficiency" is the signal that the calibration is stale.
    double measuredEfficiency = 0.0;
    // (actual - requested) / requested * 100, the number the promise is about.
    double errorPct = 0.0;
    bool diverged = false;
    bool clamped = false;
    // What the caller asked the loop to spend, and the cap it actually applied.
    int attemptsRequested = 0;
    int attemptsAllowed = 0;
    // Samples of the search across every island, capped so a 400-island model
    // does not turn the report into a spreadsheet.  The scalars above are never
    // truncated, only this list.
    bool attemptsTruncated = false;
    std::vector<BudgetAttemptSummary> attempts;
};

// Same clamp the cover applies internally, exposed so a caller can report the
// effective value it will really use.
[[nodiscard]] inline double clampBudgetEfficiency(double efficiency)
{
    if (!(efficiency > 0.0) || !(efficiency < 1.0e9))
        return BudgetCalibration::kDefaultEfficiency;
    if (efficiency < 0.5)
        return 0.5;
    if (efficiency > 1.2)
        return 1.2;
    return efficiency;
}

}

#endif
