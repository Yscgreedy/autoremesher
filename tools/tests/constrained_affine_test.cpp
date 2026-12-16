#include <AutoRemesher/ConstrainedLeastSquares>

#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

using AutoRemesher::ConstrainedLeastSquares;

namespace {
bool check(bool condition, const char* message)
{
    if (!condition)
        std::fprintf(stderr, "FAIL: %s\n", message);
    return condition;
}

bool runScalar(bool consistent, bool cacheFirst)
{
    ConstrainedLeastSquares solver(3);
    for (size_t i = 0; i < 3; ++i)
        solver.addEnergy({ { i, 1.0 } }, 0.0);
    std::vector<double> answer { 42.0 };
    if (cacheFirst && !check(solver.solve(&answer), "initial unconstrained solve"))
        return false;
    const auto before = answer;
    solver.addConstraint({ { 0, 1.0 } }, 1.0);
    solver.addConstraint({ { 0, 1.0 } }, consistent ? 1.0 : 2.0);
    const bool solved = solver.solve(&answer);
    if (!consistent)
        return check(!solved && before == answer, "contradictory fixed values do not publish a new solution");
    return check(solved && answer.size() == 3 && answer[0] == 1.0, "consistent duplicate fixed values solve");
}

bool runGeneral(bool consistent)
{
    ConstrainedLeastSquares solver(3);
    for (size_t i = 0; i < 3; ++i)
        solver.addEnergy({ { i, 1.0 } }, 0.0);
    solver.addConstraint({ { 0, 1.0 }, { 1, 1.0 }, { 2, 1.0 } }, 6.0);
    solver.addConstraint({ { 0, 2.0 }, { 1, 2.0 }, { 2, 2.0 } }, consistent ? 12.0 : 13.0);
    std::vector<double> answer { 42.0 };
    const bool solved = solver.solve(&answer);
    if (!consistent)
        return check(!solved && answer == std::vector<double> { 42.0 },
            "rank-dependent constraint with conflicting RHS does not publish a new solution");
    bool close = solved && answer.size() == 3;
    for (const auto value : answer)
        close = close && std::fabs(value - 2.0) < 1e-8;
    return check(close, "consistent redundant constraints solve at the constrained optimum");
}

bool runZeroRow()
{
    bool ok = true;
    for (bool empty : { false, true }) {
        for (double rhs : { 0.0, 1.0, 1e-10, std::numeric_limits<double>::quiet_NaN() }) {
            ConstrainedLeastSquares solver(3);
            for (size_t i = 0; i < 3; ++i)
                solver.addEnergy({ { i, 1.0 } }, 3.0);
            solver.addConstraint({ { 0, 1.0 }, { 1, 1.0 }, { 2, 1.0 } }, 6.0);
            if (empty)
                solver.addConstraint({}, rhs);
            else
                solver.addConstraint({ { 0, 0.0 } }, rhs);
            std::vector<double> answer;
            const bool solved = solver.solve(&answer);
            if (rhs == 0.0)
                ok &= check(solved && answer.size() == 3, "zero equals zero is redundant");
            else
                ok &= check(!solved && answer.empty(), "a zero row can equal only exact zero");
        }
    }
    return ok;
}
}

int main()
{
    bool ok = runScalar(false, false);
    ok &= runScalar(false, true);
    ok &= runScalar(true, true);
    ok &= runGeneral(false);
    ok &= runGeneral(true);
    ok &= runZeroRow();
    return ok ? 0 : 1;
}
