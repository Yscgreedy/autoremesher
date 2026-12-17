#include <AutoRemesher/MixedIntegerLeastSquares>
#include <core/cover/quadparameterizer_internal.h>

#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

using AutoRemesher::MixedIntegerLeastSquares;

namespace {
int failures = 0;

void check(bool condition, const char* message)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

bool solve(MixedIntegerLeastSquares& solver)
{
    for (size_t i = 0; i < 32 && !solver.converged(); ++i)
        if (!solver.solveIteration())
            return false;
    return solver.converged();
}

bool matches(const MixedIntegerLeastSquares& solver, const std::vector<double>& expected)
{
    for (size_t i = 0; i < expected.size(); ++i)
        if (!(std::fabs(solver.value(i) - expected[i]) < 1e-8))
            return false;
    return true;
}

void checkEqualities()
{
    MixedIntegerLeastSquares pair(2);
    pair.setVariablePeriod(0, 3);
    pair.setVariablePeriod(1, 2);
    pair.addConstraint(0, 1, 1, -1);
    pair.addEnergy({ { 1, 1 } }, 3.1);
    pair.finalizeConstraints();
    check(solve(pair) && matches(pair, { 6, 6 }), "x = y intersects periods 3 and 2");

    MixedIntegerLeastSquares chain(4);
    chain.setVariablePeriod(0, 4);
    chain.setVariablePeriod(2, 6);
    chain.setVariablePeriod(3, 3);
    chain.addConstraint(0, 1, 1, 1);
    chain.addConstraint(2, 1, 3, -1);
    chain.addConstraint(1, 1, 3, -1);
    chain.addEnergy({ { 1, 1 } }, -7);
    chain.finalizeConstraints();
    check(solve(chain) && matches(chain, { 12, -12, -12, -12 }), "signed LCM through a continuous variable");
}

void checkTwoVariables()
{
    MixedIntegerLeastSquares pair(2);
    pair.setVariablePeriod(0, 2);
    pair.setVariablePeriod(1, 2);
    pair.addConstraint(0, 2, 1, -3);
    pair.addEnergy({ { 1, 1 } }, 2.1);
    pair.finalizeConstraints();
    check(solve(pair) && matches(pair, { 6, 4 }), "2x = 3y respects both periods");
    check(pair.periodReductionStatus() == MixedIntegerLeastSquares::PeriodReductionStatus::Recovered, "recovery is visible");
    const auto retry = pair.captureSnapshot();
    pair.resetWithEnergyScale(-2);
    check(solve(pair) && matches(pair, { -6, -4 }), "primary candidate is already valid");
    const auto primary = pair.captureSnapshot();
    check(!primary.periodBasis && retry.periodBasis, "snapshots distinguish the bases");
    auto incomplete = retry;
    incomplete.values.pop_back();
    incomplete.fixed.pop_back();
    check(!pair.restoreSnapshot(incomplete, 1) && matches(pair, { -6, -4 }), "failed alternate restore is transactional");
    check(pair.restoreSnapshot(retry, 1) && pair.converged() && matches(pair, { 6, 4 }), "restore a recovered solution");
    check(pair.restoreSnapshot(primary, -2) && pair.converged() && matches(pair, { -6, -4 }), "restore an ordinary solution");
}

void checkCorrelated()
{
    for (const double z : { 0.1, 2.1 }) {
        MixedIntegerLeastSquares solver(3);
        for (size_t i = 0; i < 3; ++i)
            solver.setVariablePeriod(i, 2);
        solver.addConstraint(0, 2, 1, -3, 2, -3);
        solver.addEnergy({ { 1, 1 } }, 2.1);
        solver.addEnergy({ { 2, 1 } }, z);
        solver.finalizeConstraints();
        const std::vector<double> expected = z < 1 ? std::vector<double> { 6, 4, 0 } : std::vector<double> { 6, 2, 2 };
        check(solve(solver) && matches(solver, expected), z < 1 ? "reject (3,2,0)" : "retain (6,2,2)");
        check(solver.polishFixedWithGroupWeights({ 2 }, false) == MixedIntegerLeastSquares::PolishStatus::Converged
                && matches(solver, expected),
            "polish preserves the lattice");
        solver.resetWithEnergyScale(-1);
        check(solve(solver) && matches(solver, { -expected[0], -expected[1], -expected[2] }), "reuse the same lattice after reset");
    }
}

void checkMixedRows()
{
    MixedIntegerLeastSquares solver(4);
    solver.setVariablePeriod(1, 3);
    solver.setVariablePeriod(2, 2);
    solver.setVariablePeriod(3, 5);
    solver.addConstraint(0, 2, 1, -1);
    solver.addConstraint(0, 4, 2, -5);
    solver.addConstraint(1, 2, 3, -3);
    solver.addEnergy({ { 0, 1 } }, 7.51);
    solver.finalizeConstraints();
    check(solve(solver) && matches(solver, { 7.5, 15, 6, 10 }), "continuous pivot then coupled periods");
}

void checkUnsupported()
{
    using Status = MixedIntegerLeastSquares::PeriodReductionStatus;
    MixedIntegerLeastSquares overflow(2);
    overflow.setVariablePeriod(0, std::numeric_limits<int>::max());
    overflow.setVariablePeriod(1, 2);
    overflow.addConstraint(0, 1, 1, -1);
    overflow.addEnergy({ { 1, 1 } }, std::numeric_limits<int>::max());
    overflow.finalizeConstraints();
    check(!solve(overflow) && overflow.periodReductionStatus() == Status::PeriodOverflow
            && !overflow.converged(),
        "unrepresentable LCM reports overflow instead of losing one period");

    MixedIntegerLeastSquares fractional(2);
    fractional.setVariablePeriod(0, 1);
    fractional.setVariablePeriod(1, 1);
    fractional.addConstraint(0, 1, 1, -std::sqrt(2.0));
    fractional.addEnergy({ { 1, 1 } }, 1);
    fractional.finalizeConstraints();
    check(!solve(fractional) && fractional.periodReductionStatus() == Status::UnsupportedCoefficients
            && !fractional.converged(),
        "unsupported lattice is distinct from failed least squares");
}

void checkPrimarySolutions()
{
    MixedIntegerLeastSquares periodic(4);
    periodic.setVariablePeriod(0, 1);
    periodic.setVariablePeriod(1, 3);
    periodic.setVariablePeriod(2, 3);
    periodic.setVariablePeriod(3, 1);
    periodic.addConstraint(1, -2, 3, 3);
    periodic.addConstraint(1, -3, 2, 2, 3, 5);
    const std::vector<double> a { -5, -18, 3, -12 };
    for (size_t i = 0; i < a.size(); ++i)
        periodic.addEnergy({ { i, 1 } }, a[i]);
    periodic.finalizeConstraints();
    check(solve(periodic) && matches(periodic, a) && !periodic.captureSnapshot().periodBasis,
        "a valid periodic solution needs no alternate representation");

    MixedIntegerLeastSquares mixed(4);
    mixed.setVariablePeriod(1, 2);
    mixed.setVariablePeriod(2, 3);
    mixed.setVariablePeriod(3, 1);
    mixed.addConstraint({ { 0, 3 }, { 1, 5 }, { 2, -2 }, { 3, 1 } });
    mixed.addConstraint(0, 2, 2, -2, 3, 1);
    const std::vector<double> b { -10, 2, -9, 2 };
    for (size_t i = 0; i < b.size(); ++i)
        mixed.addEnergy({ { i, 1 } }, b[i]);
    mixed.finalizeConstraints();
    check(solve(mixed) && matches(mixed, b) && !mixed.captureSnapshot().periodBasis,
        "a valid continuous pivot survives non-dyadic elimination");
}

void checkInvalidInput()
{
    double nan = std::numeric_limits<double>::quiet_NaN();
    MixedIntegerLeastSquares bad(2);
    bad.addConstraint(0, nan, 1, 1);
    bad.finalizeConstraints();
    check(!solve(bad) && bad.periodReductionStatus() == MixedIntegerLeastSquares::PeriodReductionStatus::InvalidInput,
        "normalization must not discard an invalid constraint");

    MixedIntegerLeastSquares solver(2);
    solver.setVariablePeriod(0, 2);
    solver.addEnergy({ { 0, 1 } }, 2);
    solver.addEnergy({ { 1, 1 } }, 3);
    solver.finalizeConstraints();
    check(solve(solver), "snapshot source solves");
    auto damaged = solver.captureSnapshot();
    damaged.values[1] = nan;
    check(!solver.restoreSnapshot(damaged, 1) && matches(solver, { 2, 3 }), "a non-finite continuous snapshot is rejected");
    damaged.values[1] = 3;
    damaged.values[0] = 1;
    check(!solver.restoreSnapshot(damaged, 1) && matches(solver, { 2, 3 }), "a fixed but off-period snapshot is rejected");
    const auto good = solver.captureSnapshot();
    solver.resetWithEnergyScale(2);
    check(solve(solver) && matches(solver, { 4, 6 }), "second RHS solves");
    check(solver.restoreSnapshot(good, 1) && solver.solveIteration() && solver.converged() && matches(solver, { 2, 3 }),
        "restoring the winner refreshes the cached continuous RHS");
    check(solver.polishFixedWithGroupWeights({ nan }, false) == MixedIntegerLeastSquares::PolishStatus::SolveFailed
            && matches(solver, { 2, 3 }),
        "non-finite polish weights do not replace a valid result");
    solver.resetWithEnergyScale(nan);
    check(!solver.solveIteration() && !solver.converged(), "invalid RHS scale must not reuse an earlier success");
}

void checkOriginalEquations()
{
    for (double factor : { 1.0, 1e-11, -1e-11 }) {
        MixedIntegerLeastSquares solver(2);
        solver.addConstraint(0, factor);
        solver.addEnergy({ { 0, 1 } }, 1e6);
        solver.addEnergy({ { 1, 1 } }, 1);
        solver.finalizeConstraints();
        check(solve(solver) && matches(solver, { 0, 1 }), "multiplying an equality by a small nonzero factor keeps the constraint");
    }
    MixedIntegerLeastSquares mixed(2);
    mixed.addConstraint(0, 1, 1, -1e-11);
    mixed.addEnergy({ { 1, 1 } }, 1e6);
    mixed.finalizeConstraints();
    const bool solved = solve(mixed);
    check(solved ? std::fabs(mixed.value(0) - 1e-11 * mixed.value(1)) <= 1e-10
                 : mixed.periodReductionStatus() == MixedIntegerLeastSquares::PeriodReductionStatus::InvalidSolution,
        "a tiny discarded term cannot certify a large residual");
}

void checkRowScalingAndDuplicates()
{
    for (double factor : { 1.0, 1e-11, 1e11, 1e14, -1e14 }) {
        MixedIntegerLeastSquares solver(2);
        solver.addConstraint(0, 3 * factor, 1, -factor);
        solver.addEnergy({ { 1, 1 } }, 0.3);
        solver.finalizeConstraints();
        check(solve(solver) && matches(solver, { 0.1, 0.3 }), "the same hyperplane has the same certification at every scale");
    }
    for (bool reverse : { false, true }) {
        MixedIntegerLeastSquares duplicate(2);
        duplicate.addConstraint(0, 1e18, 0, reverse ? -1e18 : 1, 0, reverse ? 1 : -1e18);
        duplicate.addEnergy({ { 0, 1 } }, 1e6);
        duplicate.addEnergy({ { 1, 1 } }, 1);
        duplicate.finalizeConstraints();
        check(solve(duplicate) && matches(duplicate, { 0, 1 }), "duplicate coefficients retain a low-order term in either order");
    }
    MixedIntegerLeastSquares overflow(2);
    const double maximum = std::numeric_limits<double>::max();
    overflow.addConstraint(0, maximum, 0, maximum, 1, -1);
    overflow.finalizeConstraints();
    check(!solve(overflow) && overflow.periodReductionStatus() == MixedIntegerLeastSquares::PeriodReductionStatus::InvalidInput,
        "overflowing duplicate columns cannot silently vanish");
}

void checkNonUnitBasis()
{
    for (double factor : { -0.25, 0.5, 2.0, 4.0, 8.0 }) {
        MixedIntegerLeastSquares solver(6);
        const std::vector<double> target { -5, -4, 6, -4, -20, 2 };
        const std::vector<int> periods { 0, 4, 1, 2, 5, 2 };
        for (size_t i = 0; i < target.size(); ++i) {
            solver.setVariablePeriod(i, periods[i]);
            solver.addEnergy({ { i, 1 } }, target[i]);
        }
        solver.addConstraint(1, factor, 3, -factor);
        solver.addConstraint(4, 2, 5, 20);
        solver.addConstraint(3, -20, 4, 4);
        solver.finalizeConstraints();
        check(solve(solver) && matches(solver, target), "scaled nonunit equalities preserve the independent continuous optimum");
    }
}

void checkPolishReuse()
{
    MixedIntegerLeastSquares solver(2);
    solver.setVariablePeriod(0, 2);
    solver.setVariablePeriod(1, 2);
    solver.addConstraint(0, 2, 1, -3);
    solver.addEnergy({ { 1, 1 } }, 6.2, 1, 0);
    solver.addEnergy({ { 1, 1 } }, 2.2, 1, 1);
    solver.finalizeConstraints();
    check(solve(solver) && matches(solver, { 6, 4 }), "unweighted primary");
    check(solver.polishFixedWithGroupWeights({ 1, 5 }, false) == MixedIntegerLeastSquares::PolishStatus::Converged, "primary polish");
    solver.resetWithEnergyScale(0.65);
    check(solve(solver) && matches(solver, { 0, 0 }) && solver.captureSnapshot().periodBasis,
        "lazy alternate receives primary polish weights");
    check(solver.polishFixedWithGroupWeights({ 1, 1 }, false) == MixedIntegerLeastSquares::PolishStatus::Converged, "alternate polish");
    solver.resetWithEnergyScale(1);
    check(solve(solver) && matches(solver, { 6, 4 }) && !solver.captureSnapshot().periodBasis,
        "primary receives alternate polish weights on reset");
}

void checkPreparedCover()
{
    using namespace AutoRemesher::cover_detail;
    CutGraph graph;
    graph.cutVertexCount = 2;
    graph.cutVertexOfCorner = { 0, 1, 0 };
    MixedIntegerLeastSquares solver(4);
    solver.setVariablePeriod(0, 2);
    solver.setVariablePeriod(1, 2);
    solver.addConstraint(0, 2, 1, -3);
    solver.addEnergy({ { 1, 1 } }, 4.2);
    solver.addEnergy({ { 2, 1 } }, 3);
    solver.addEnergy({ { 3, 1 } }, 1);
    solver.finalizeConstraints();
    std::vector<double> uv;
    check(solvePreparedQuadCover(&solver, graph, 1, 1, 3, false, nullptr, &uv, nullptr)
            && matches(solver, { 6, 4, 3, 1 }) && !solver.captureSnapshot().periodBasis,
        "cover primary winner");
    const auto winner = solver.captureSnapshot();
    const std::vector<double> weights { 2 };
    check(solvePreparedQuadCover(&solver, graph, 1, 2, 3, true, &weights, &uv, nullptr)
            && solver.periodReductionStatus() == MixedIntegerLeastSquares::PeriodReductionStatus::Recovered
            && matches(solver, { 6, 4, 1.5, 0.5 }) && uv.size() == 6 && uv[0] == 6 && uv[1] == 4 && uv[4] == 6 && uv[5] == 4,
        "cover retry uses the new RHS and maps the certified basis to corners");
    check(solver.restoreSnapshot(winner, 1) && solver.solveIteration() && matches(solver, { 6, 4, 3, 1 }),
        "cover restores its primary winner after an alternate solve");

    MixedIntegerLeastSquares limited(4);
    limited.setVariablePeriod(0, 1);
    limited.setVariablePeriod(1, 1);
    limited.addConstraint(0, 1, 1, -std::sqrt(2.0));
    limited.addEnergy({ { 1, 1 } }, 0.25);
    limited.addEnergy({ { 2, 1 } }, 3);
    limited.addEnergy({ { 3, 1 } }, 1);
    limited.finalizeConstraints();
    check(solvePreparedQuadCover(&limited, graph, 1, 1, 3, false, nullptr, &uv, nullptr),
        "a valid primary winner survives unsupported retry coefficients");
    const auto prior = limited.captureSnapshot();
    const auto priorUv = uv;
    check(!solvePreparedQuadCover(&limited, graph, 1, 0.25, 3, true, nullptr, &uv, nullptr)
            && limited.periodReductionStatus() == MixedIntegerLeastSquares::PeriodReductionStatus::UnsupportedCoefficients
            && uv == priorUv,
        "a later unsupported attempt cannot publish its corners");
    check(limited.restoreSnapshot(prior, 1)
            && limited.polishFixedWithGroupWeights({ 2 }, false) == MixedIntegerLeastSquares::PolishStatus::Converged
            && matches(limited, { 0, 0, 3, 1 }),
        "polish restores the winner even after a declined attempt");
}

void checkStationarity()
{
    MixedIntegerLeastSquares solver(2);
    solver.setVariablePeriod(0, 1);
    solver.addEnergy({ { 0, 1 } }, 2.2, 100);
    solver.addEnergy({ { 1, 1 } }, 3.0);
    solver.finalizeConstraints();
    constexpr double tolerance = 1e-7;
    check(!solver.hasStationaryFreeCoordinates(tolerance), "unsolved system has no stationarity evidence");
    check(solve(solver) && std::fabs(solver.value(0) - 2.0) < 1e-10
            && std::fabs(solver.value(1) - 3.0) < 1e-6,
        "stationarity fixture reaches a rounded lattice coordinate and its regularized free optimum");
    check(solver.hasStationaryFreeCoordinates(tolerance),
        "nonzero residual on a fixed lattice coordinate does not add a free gradient");
    auto snapshot = solver.captureSnapshot();
    if (!snapshot.valid())
        return;
    for (size_t i = 0; i < snapshot.values.size(); ++i)
        if (!snapshot.fixed[i])
            snapshot.values[i] += 0.01;
    check(solver.restoreSnapshot(snapshot, 1.0) && solver.converged()
            && !solver.hasStationaryFreeCoordinates(tolerance),
        "a valid lattice snapshot with an inaccurate free coordinate is not stationary");
}

void checkReachablePoints()
{
    for (int y = -24; y <= 24; y += 3) {
        for (int z = -30; z <= 30; z += 5) {
            const int numerator = 3 * y - 2 * z;
            if (numerator % 14 != 0)
                continue;
            const std::vector<double> point { double(numerator / 7), double(y), double(z) };
            MixedIntegerLeastSquares exact(3);
            exact.setVariablePeriod(0, 2);
            exact.setVariablePeriod(1, 3);
            exact.setVariablePeriod(2, 5);
            exact.addConstraint(0, 3.5, 1, -1.5, 2, 1);
            for (size_t i = 0; i < 3; ++i)
                exact.addEnergy({ { i, 1 } }, point[i]);
            exact.finalizeConstraints();
            check(solve(exact) && matches(exact, point), "reachable point after multiple shears");
        }
    }
}
}

int main()
{
    checkEqualities();
    checkTwoVariables();
    checkCorrelated();
    checkMixedRows();
    checkUnsupported();
    checkReachablePoints();
    checkPrimarySolutions();
    checkInvalidInput();
    checkOriginalEquations();
    checkPreparedCover();
    checkStationarity();
    checkRowScalingAndDuplicates();
    checkPolishReuse();
    checkNonUnitBasis();
    return failures != 0;
}
