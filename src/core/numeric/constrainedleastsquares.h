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
#ifndef AUTO_REMESHER_CONSTRAINED_LEAST_SQUARES_H
#define AUTO_REMESHER_CONSTRAINED_LEAST_SQUARES_H

#include <cstddef>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace AutoRemesher {

class ConstrainedLeastSquares {
public:
    explicit ConstrainedLeastSquares(size_t variableCount);
    ~ConstrainedLeastSquares();

    size_t addEnergy(const std::vector<std::pair<size_t, double>>& coefficients,
        double rightHandSide, double weight = 1.0);
    // The same row as two arrays.  The cover and frame-field solves build their
    // rows a coefficient at a time, and this form lets them hand the numbers
    // over without packing a pair vector first.
    size_t addEnergy(std::span<const size_t> variables, std::span<const double> coefficients,
        double rightHandSide, double weight = 1.0);
    void setEnergyRightHandSide(size_t energyIndex, double rightHandSide);
    void addConstraint(const std::vector<std::pair<size_t, double>>& coefficients,
        double rightHandSide = 0.0);
    void clearConstraints();

    bool solve(std::vector<double>* solution);

    // The iterative path is chosen per factorization, by the normal matrix's
    // size against the threshold, and one solver that has taken it stays on it.
    // These two carry that choice across solver objects that solve the same
    // energy at different stages - the rounding and its polish - so the later
    // one does not fall back to a direct factorization for being a little
    // smaller.  startIterative() does nothing while the threshold is off.
    void startIterative();
    bool solvedIteratively() const;

private:
    // An energy row is a window into the energy store below, and a constraint
    // row is still a pair vector of its own.  All four are defined in the
    // source file.
    struct LinearEquation;
    struct ConstraintEquation;
    struct CoefficientSpan;
    struct EnergyStore;

    struct Substitution {
        size_t root;
        double scale;
        double offset;
        bool fixed;
    };

    Substitution resolve(size_t variable);
    enum class SubstitutionStatus {
        Ready,
        RequiresGeneralSolve,
        Infeasible,
    };

    SubstitutionStatus buildSubstitutions();
    bool buildReducedSystem();
    bool solveUnconstrainedCached(std::vector<double>* solution);
    bool trySolveSingleVariableFixings(std::vector<double>* solution);
    bool solveReduced(std::vector<double>* solution);
    bool solveWithLagrangeMultipliers(std::vector<double>* solution) const;
    CoefficientSpan energyRow(const LinearEquation& equation) const;

    size_t m_variableCount;
    std::vector<LinearEquation> m_energyEquations;
    std::vector<ConstraintEquation> m_constraintEquations;

    // Every energy row's variables and coefficients, packed flat.  The cover
    // and frame-field solves hold millions of two-coefficient rows, where a heap
    // block per row and its rounding to an allocator size class outweigh the
    // payload.
    std::unique_ptr<EnergyStore> m_energyStore;

    bool m_matrixDirty = true;
    bool m_energyStructureDirty = true;

    std::vector<Substitution> m_substitutions;
    std::vector<size_t> m_freeIndexOfRoot;
    size_t m_freeCount = 0;

    struct Cache;
    std::unique_ptr<Cache> m_cache;
};

// Which sparse Cholesky backend this library was compiled with, and the thread
// count it uses unless the caller pins one (MKL_NUM_THREADS for PARDISO).  The
// CLI records both in the run report: a threaded PARDISO factorization is not
// bit-reproducible, so two outputs are comparable only when the backend and the
// thread count are known.
const char* sparseCholeskyBackendName();
int sparseCholeskyBackendThreads();
// Systems smaller than this stay on the simplicial solver even when PARDISO is
// compiled in: METIS analysis and the thread pool cost more than the numeric
// work on a few-hundred-variable island.  0 means "no hybrid threshold".
int sparseCholeskyMinimumSize();
// Pin the PARDISO worker count.  The CLI calls this when --threads is given, so
// one flag controls both the TBB pool and MKL; a value <= 0 is ignored.  No-op
// when the library was built without MKL.
void setSparseCholeskyThreads(int threads);
// Non-zeros in the normal matrix above which a factorization goes to the
// preconditioned conjugate gradient instead of the direct one; -1 when every
// system stays direct.  The two paths agree to solver tolerance, not bit for
// bit, so the default sits above every regression fixture and below the sizes
// where the direct L factor dominates the peak.
long long sparseIterativeThreshold();
// How many factorizations in this process have taken the iterative path so far.
// With a threshold in force one run mixes both paths, so the compiled backend
// name alone does not say what solved a given system.
long long sparseIterativeFactorizationCount();
}
#endif
