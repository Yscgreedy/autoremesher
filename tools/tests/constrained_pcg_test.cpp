#include <AutoRemesher/ConstrainedLeastSquares>
#include <core/base/logging.h>

#include <cmath>
#include <cstdio>
#include <string_view>
#include <utility>
#include <vector>

namespace {
int retries = 0;
int skips = 0;

void captureLog(int, const char* line)
{
    std::string_view text(line);
    if (text.find("constrained PCG did not converge; retrying directly") != std::string_view::npos)
        ++retries;
    if (text.find("constrained PCG did not converge; direct retry skipped") != std::string_view::npos)
        ++skips;
}

bool check(bool condition, const char* message)
{
    if (!condition)
        std::fprintf(stderr, "FAIL: %s\n", message);
    return condition;
}

bool runGrid(unsigned side, bool expectRecovery)
{
    using AutoRemesher::ConstrainedLeastSquares;
    const unsigned count = side * side;
    ConstrainedLeastSquares solver(count);
    std::vector<std::pair<size_t, double>> rows;
    const auto target = [](unsigned i) { return ((i * 7U) % 43U) / 9.0; };
    const auto addRow = [&](const std::vector<std::pair<size_t, double>>& lhs, double rhs, double weight) {
        rows.emplace_back(solver.addEnergy(lhs, rhs, weight), rhs);
    };
    for (unsigned i = 0; i < count; ++i) {
        addRow({ { i, 1.0 } }, target(i), 0.01);
        if (i % side + 1 < side)
            addRow({ { i, 1.0 }, { i + 1, -1.0 } }, target(i) - target(i + 1), 1.0);
        if (i + side < count)
            addRow({ { i, 1.0 }, { i + side, -1.0 } }, target(i) - target(i + side), 1.0);
    }
    solver.addConstraint({ { 0, 1.0 } }, 0.0);

    retries = skips = 0;
    const auto firstPcgCount = AutoRemesher::sparseIterativeFactorizationCount();
    std::vector<double> solution;
    const bool solved = solver.solve(&solution);
    bool ok = check(AutoRemesher::sparseIterativeFactorizationCount() == firstPcgCount + 1, "factorized once with PCG");
    ok &= check(solved == expectRecovery, "direct recovery is bounded");
    if (!expectRecovery) {
        ok &= check(skips == 1 && retries == 0 && solution.empty(), "large system skipped direct retry");
        for (const auto& row : rows)
            solver.setEnergyRightHandSide(row.first, 0.0);
        ok &= check(solver.solve(&solution) && solution == std::vector<double>(count, 0.0),
            "oversize refusal preserves PCG for a later, easier RHS");
        ok &= check(skips == 1 && retries == 0 && AutoRemesher::sparseIterativeFactorizationCount() == firstPcgCount + 1,
            "later RHS reused the PCG preconditioner without retrying directly");
        return ok;
    }

    const auto verify = [&](double scale) {
        if (solution.size() != count)
            return false;
        for (unsigned i = 0; i < count; ++i)
            if (std::fabs(solution[i] - scale * target(i)) > 1e-5)
                return false;
        return solution[0] == 0.0;
    };
    ok &= check(retries == 1 && skips == 0 && verify(1.0), "small recovery returns the constrained reference solution");
    for (const auto& [i, rhs] : rows)
        solver.setEnergyRightHandSide(i, 2.0 * rhs);
    ok &= check(solver.solve(&solution) && verify(2.0), "reuse after RHS change preserves the correct solution");
    ok &= check(retries == 1 && AutoRemesher::sparseIterativeFactorizationCount() == firstPcgCount + 1,
        "RHS change reused the direct factor rather than retrying again");
    return ok;
}
}

int main()
{
    AutoRemesher::Log::setSink(captureLog);
    const bool small = runGrid(64, true); // 4095 free variables.
    const bool large = runGrid(65, false); // 4224 free variables.
    return small && large ? 0 : 1;
}
