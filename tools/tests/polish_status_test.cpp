/*
 * Focused #220 test: the polish answers with a strong four-state enum and
 * reports the same metadata the cover used to derive from plain flags.
 */
#include <AutoRemesher/MixedIntegerLeastSquares>

#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

using AutoRemesher::MixedIntegerLeastSquares;

namespace {
int failures = 0;

void check(bool condition, const char* what)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

void configureDiagonalSystem(MixedIntegerLeastSquares& solver, size_t variables, double rhs)
{
    for (size_t i = 0; i < variables; ++i) {
        solver.setVariablePeriod(i, 1);
        solver.addEnergy({ { i, 1.0 } }, rhs, 1.0, 0);
    }
    solver.finalizeConstraints();
}

void testSkippedBeforePasses()
{
    MixedIntegerLeastSquares solver(1);
    MixedIntegerLeastSquares::PolishingDetails details;
    const auto status = solver.polishFixedWithGroupWeights({ 1.0 }, true, &details);
    check(status == MixedIntegerLeastSquares::PolishStatus::Skipped,
        "unfinalized solver is Skipped");
    check(!details.weightsUnchanged, "precondition skip is not weights-unchanged");
    check(details.unfixedIntegerJumps == 0, "precondition skip reports zero jumps");
}

void testNotConvergedWithFreeJumps()
{
    MixedIntegerLeastSquares solver(8);
    configureDiagonalSystem(solver, 8, 0.25);
    check(solver.solveIteration(), "first solve succeeds");
    check(!solver.converged(), "first solve leaves integer jumps free");
    MixedIntegerLeastSquares::PolishingDetails details;
    const auto status = solver.polishFixedWithGroupWeights({ 2.0 }, false, &details);
    check(status == MixedIntegerLeastSquares::PolishStatus::NotConverged,
        "free integer jumps report NotConverged");
    check(!details.weightsUnchanged, "NotConverged is not a weights skip");
    check(details.unfixedIntegerJumps > 0, "NotConverged reports the free jumps");
}

void testSkippedWhenWeightsUnchangedThenConverged()
{
    MixedIntegerLeastSquares solver(8);
    configureDiagonalSystem(solver, 8, 0.25);
    for (size_t i = 0; i < 32 && !solver.converged(); ++i)
        check(solver.solveIteration(), "fixed-set solve succeeds");
    check(solver.converged(), "all integer jumps become fixed");
    MixedIntegerLeastSquares::PolishingDetails unchanged;
    const auto skipped = solver.polishFixedWithGroupWeights({ 1.0 }, false, &unchanged);
    check(skipped == MixedIntegerLeastSquares::PolishStatus::Skipped,
        "matching weights skip the polish");
    check(unchanged.weightsUnchanged, "skip reports weights unchanged");
    check(unchanged.unfixedIntegerJumps == 0, "converged skip reports zero free jumps");

    MixedIntegerLeastSquares::PolishingDetails solved;
    const auto converged = solver.polishFixedWithGroupWeights({ 2.0 }, false, &solved);
    check(converged == MixedIntegerLeastSquares::PolishStatus::Converged,
        "changed weights solve and converge");
    check(!solved.weightsUnchanged, "solved call is not weights-unchanged");
    check(solved.unfixedIntegerJumps == 0, "solved call reports zero free jumps");
}

void testSolveFailedOnNonFiniteSystem()
{
    MixedIntegerLeastSquares solver(1);
    solver.addEnergy({ { 0, 1.0 } }, std::numeric_limits<double>::quiet_NaN(), 1.0, 0);
    solver.finalizeConstraints();
    check(!solver.solveIteration() && !solver.converged(), "a failed solve does not converge even with no integer jumps");
    MixedIntegerLeastSquares::PolishingDetails details;
    const auto status = solver.polishFixedWithGroupWeights({ 2.0 }, true, &details);
    check(status == MixedIntegerLeastSquares::PolishStatus::SolveFailed,
        "non-finite solve reports SolveFailed");
    check(!details.weightsUnchanged, "failed solve is not weights-unchanged");
    check(details.unfixedIntegerJumps == 0, "failed solve reports zero free jumps");
}
}

int main()
{
    testSkippedBeforePasses();
    testNotConvergedWithFreeJumps();
    testSkippedWhenWeightsUnchangedThenConverged();
    testSolveFailedOnNonFiniteSystem();
    if (failures != 0) {
        std::fprintf(stderr, "%d polish status check(s) failed\n", failures);
        return 1;
    }
    std::printf("polish status: all checks passed\n");
    return 0;
}
