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
// extractor, not of the cover solver, so it is an input with a declared
// provenance rather than a constant inside the cover: every change in the
// extraction passes would otherwise silently invalidate the budget promise,
// leaving the closed loop to "converge" on a yield that is no longer true.  A
// caller can say "this run assumes 0.93 because the last run measured it", and
// the report can say whether the assumption held.
enum class CalibrationSource {
    Default = 0, // nobody supplied one: the library default (1.0 since 2026-11)
    Measured = 1, // carried over from a previous run's measured efficiency
    Caller = 2 // supplied explicitly by the application
};

struct BudgetCalibration {
    // Named so the CLI's documented default (--assume-yield) is this number, not
    // a second copy of it: tools/gen_cli_spec.py reads this line and fails when
    // the two disagree.  Measured on the ico/body fixtures the yield is ~1.0; the
    // older 0.955 biased the delivered count by +4~5% and bought an extra cover
    // attempt.  Callers can still pass a measured value.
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

// #220 stage 1: the cover's injectivity polish, counted instead of inferred.
//
// The polish used to answer yes/no, and that answer merged two different defects:
// a solver that refused to polish at all (its integer jumps were still free) and
// a solver that polished and could not turn the remaining faces around.  They
// have different fixes, so they are different states now.  This block is
// measurement only: no consumer of it decides anything.
enum class BarrierPolishState {
    NotAttempted = 0, // the round never reached the polish
    NotConverged = 1, // reached it, but the gating condition held it back
    Converged = 2, // the polish ran on a fully fixed integer set
};

enum class BarrierPolishBlockReason {
    None = 0,
    UnfixedIntegerJumps = 1, // converged() false: MILS still had free jumps
    WeightsUnchanged = 2, // every group weight matched: no system to solve
    SolveFailed = 3, // the polish system refused to solve
};

struct BarrierPolishDiagnostics {
    // Rounds the cover asked the polish for, and how each one came out.  A round
    // is "requested" whether or not the polish was willing to run: the ratio of
    // solved to requested is the one number that says whether the folds were
    // attacked at all.
    size_t roundsRequested = 0;
    size_t roundsSolved = 0;
    size_t roundsNotConverged = 0;
    size_t roundsEnergyUnchanged = 0;
    size_t roundsSolveFailed = 0;
    // Solved, but the fold count did not improve, so the cover kept its old UVs.
    size_t roundsRejected = 0;
    // The state of the last round: one line for a reader, the counters above are
    // the distribution.
    BarrierPolishState lastState = BarrierPolishState::NotAttempted;
    BarrierPolishBlockReason lastReason = BarrierPolishBlockReason::None;
    // Merge bookkeeping, not a measurement: which island's state lastState came
    // from, so summing islands does not let a silent one overwrite a loud one.
    size_t lastStateRounds = 0;
    size_t unfixedIntegerJumps = 0; // last round, 0 when the polish never looked
    // Cut vertices the descent may not move at all, and the folds that sit
    // entirely on them.  The cover is the only layer that knows what "pinned"
    // means here (a seam, the boundary or a constrained edge), so it counts them
    // even though the descent lives a layer down.
    size_t pinnedCutVertices = 0;
    size_t foldedFacesPinned = 0;
    size_t foldedFacesFree = 0;
    // Faces still inverted when the cover handed its UVs over.
    size_t foldedFacesTotal = 0;

    // #220 stage 2A: why a solved round was refused.  The accept test is "fewer
    // folded faces, or the same count with a min-jacobian gain above 1e-4", so a
    // refusal is exactly one of two things and they have different fixes:
    //
    //   * the round made the cover worse (more folds than before): the stiffness
    //     the previous round handed it overshot, and the system moved away;
    //   * the round changed nothing measurable (same folds, jacobian gain under
    //     the threshold): the gate held, and no amount of extra stiffness would
    //     have moved it past that threshold in one round.
    //
    // Counted apart because "polish rejected 1 round" reads the same in both
    // cases, and the next stage has to know which one it is looking at.
    size_t rejectedFoldsIncreased = 0; // newNegCount > the count the round started with
    size_t rejectedMinJacBelowThreshold = 0; // count flat, min-jacobian gain <= 1e-4
    // The last refused round, before and after: the fold count and the
    // min-jacobian the decision keys on, and how stiff the system already was
    // when the round was asked (faces with an inflated weight, and the largest
    // weight).  A round that folded more faces while a large part of the mesh
    // carried an inflated weight is the overshoot signature; one that folded the
    // same faces on an untouched weight set is the gate.  Doubles and counts
    // only - nothing here is read by the solve.
    size_t lastRejectNegBefore = 0;
    size_t lastRejectNegAfter = 0;
    double lastRejectMinJacBefore = 0.0;
    double lastRejectMinJacAfter = 0.0;
    size_t lastRejectStiffenedBefore = 0;
    size_t lastRejectStiffenedAfter = 0;
    double lastRejectMaxStiffnessBefore = 0.0;
    double lastRejectMaxStiffnessAfter = 0.0;
};

// Seam differentials after rounding.  Two invariants are worth measuring, and
// they are not the same invariant:
//
//   * an arc is one translation.  Every seam edge of one arc must show the same
//     jump; if it does not, the arc's jump is not a single number and nothing
//     downstream can stitch along it.
//   * a seam edge's jump is a whole number of cells.  The cover's own seam
//     constraints force exactly that (they pair the two sides of an edge against
//     one integer arc translation), so the lattice residual is a defect count
//     after all - provided the jump is reconstructed the way the constraints
//     define it, which for a rotated pair is not a plain difference.
//
// #220 stage 1 read the rotated pairs as a UV difference anyway and reported 464
// of fandisk@hard-surface's 580 seam edges "0.4997 cells off lattice"; that was
// the half-cell signature of subtracting the wrong component (the cover pairs u
// of one side with v of the other), not a property of the layout, and #220 stage
// 2A dropped the misreading together with the skip.  The four cases below are
// read from the reconstruction, so edgesOffLattice now covers every seam edge and
// the two split counters say which population contributed.
struct SeamDifferentialDiagnostics {
    size_t seamEdges = 0;
    size_t seamArcs = 0;
    // Seam edges whose two sides are a quarter turn apart.  Their jump is
    // reconstructed with the same four-case table prepareQuadCover writes its
    // constraints from (t_u/t_v as u_a +/- v_b and v_a +/- u_b), with the pairs
    // ordered the way the transitions are: (corner, nextCorner(opposite)) and
    // (nextCorner(corner), opposite).  Subtracting the two sides as if the charts
    // shared axes does more than flip a sign: it folds the edge's own in-chart
    // increment into the jump, so every edge whose own increment is fractional
    // reads as fractional.  On fandisk's 464 rotated edges that is 437 of them at a
    // residual of ~0.5 cells, which is what stage 1 measured.
    size_t rotatedSeamEdges = 0;
    // Edges whose reconstructed jump is not a whole number of cells: the total,
    // and the same count split by whether the pair is rotated, so "the rotated
    // pairs are the broken ones" and "the rotation reconstruction is broken" stay
    // distinguishable in the report.
    size_t edgesOffLattice = 0;
    size_t alignedEdgesOffLattice = 0;
    size_t rotatedEdgesOffLattice = 0;
    // Surface vertices touching an off-lattice seam edge, counted once each.
    size_t offLatticeVertices = 0;
    // Arcs whose edges do not all show the same jump: the one invariant that must
    // hold for the extractor to stitch the two charts together.
    size_t arcsInconsistent = 0;
    // Worst |jump - round(jump)| over all seam edges, over the rotated ones only,
    // and worst deviation from one arc's own first jump, all in cells.  Reported
    // rather than only thresholded, because the tolerance is a judgement call.
    double maxFractionalResidual = 0.0;
    double maxRotatedFractionalResidual = 0.0;
    double maxArcSpread = 0.0;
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
    // #220 stage 1, summed over the islands: what the injectivity polish was
    // allowed to do and what the seam jumps looked like after rounding.  Present
    // whether or not the run took the budget path; the fields stay at 0 when the
    // cover never got that far.
    BarrierPolishDiagnostics polish;
    SeamDifferentialDiagnostics seam;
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
