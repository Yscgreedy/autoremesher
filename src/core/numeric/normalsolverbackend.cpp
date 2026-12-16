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
#include <AutoRemesher/ConstrainedLeastSquares>
#include <core/base/environment.h>
#include <core/base/logging.h>
#include <core/numeric/constrainedleastsquares_internal.h>
#include <core/numeric/normalsolverbackend.h>

#if AUTO_REMESHER_USE_MKL
#include <mkl.h>
#endif
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <new>

namespace AutoRemesher {
namespace {
    using numeric_detail::iterativeMaxIterations;
    using numeric_detail::iterativeThreshold;
    using numeric_detail::iterativeTolerance;

#if AUTO_REMESHER_USE_MKL
    // Efficiency-first thread policy: PARDISO gets 8 workers unless the caller
    // pinned MKL_NUM_THREADS or called setSparseCholeskyThreads().  8 was
    // measured to be the plateau on a 32-core host (32 was not faster), and the
    // choice is recorded in the run report because a threaded PARDISO
    // factorization is not bit-reproducible.
    int& pardisoThreadCount()
    {
        static int threads = [] {
            const char* configured = getEnvironment(EnvironmentVariable::MklNumThreads);
            if (nullptr != configured) {
                const int parsed = std::atoi(configured);
                if (parsed > 0)
                    return parsed;
            }
            return 8;
        }();
        return threads;
    }

    void configurePardisoThreads()
    {
        static std::once_flag once;
        std::call_once(once, [] { mkl_set_num_threads(pardisoThreadCount()); });
    }

    // Below this many variables the simplicial solver wins: a small system pays
    // PARDISO's METIS analysis and thread-pool wake-up but has no numeric work to
    // amortise it.  50k is the measured crossover: the body fixture's 39k masked
    // systems are faster on Eigen, while the 84k cover of a 50k-target ico is
    // 2.7x faster on PARDISO.  The environment override exists for tuning runs
    // and is read once.
    Eigen::Index pardisoMinimumSize()
    {
        static const Eigen::Index threshold = [] {
            const char* override = getEnvironment(EnvironmentVariable::PardisoMinSize);
            if (nullptr != override) {
                const long long parsed = std::atoll(override);
                if (parsed >= 0)
                    return static_cast<Eigen::Index>(parsed);
            }
            return static_cast<Eigen::Index>(50000);
        }();
        return threshold;
    }
#endif

}

namespace {
    // One line per factorization under AR_SOLVER_TRACE: the path that took the
    // matrix and the normal-matrix size the iterative threshold is keyed on.
    // Every call, not once per solver: with a threshold in force one run mixes
    // the two paths, and a line printed on the first call only would name one.
    void traceFactorization(const char* path, const Eigen::SparseMatrix<double>& matrix)
    {
        if (!environmentPresent(EnvironmentVariable::SolverTrace))
            return;
        char line[160];
        snprintf(line, sizeof(line), "[solver] %s rows=%lld nnz=%lld\n", path,
            (long long)matrix.rows(), (long long)matrix.nonZeros());
        Log::write(Log::Normal, line);
    }

    // Limit emergency direct factorization independently of the PCG threshold:
    // at 4096 unknowns a fully filled triangular factor has at most 8.4M
    // entries. This bounds per-factor fill, not total solver or process RSS.
    bool allowBoundedDirect(const Eigen::SparseMatrix<double>& matrix, const char* failure)
    {
        constexpr Eigen::Index maximumFallbackRows = 4096;
        char line[200];
        if (matrix.rows() > maximumFallbackRows) {
            snprintf(line, sizeof(line), "[solver] %s; direct retry skipped (%lld unknowns exceeds the %lld-unknown limit)\n",
                failure, (long long)matrix.rows(), (long long)maximumFallbackRows);
            Log::write(Log::Normal, line);
            return false;
        }
        snprintf(line, sizeof(line), "[solver] %s; retrying directly (%lld unknowns)\n", failure, (long long)matrix.rows());
        Log::write(Log::Normal, line);
        return true;
    }

    // Process-wide, because island solves run on separate TBB threads.
    std::atomic<long long>& iterativeFactorizations()
    {
        static std::atomic<long long> count { 0 };
        return count;
    }
}

// Turns the iterative path off so the next factorize() takes the direct
// branch.  The caller's fallback retry uses this.
void FactorizedNormalSolver::resetIterative()
{
    iterativeActive = false;
    iterativelySolved = false;
    patternAnalyzed = false;
    factorActive = false;
    forceDirect = true;
}

// Drops the factor and the memory behind it, keeping the solver usable: a
// later factorize() re-analyses the pattern it no longer holds.  Destroy and
// reconstruct rather than reassign, because each direct backend frees its
// own factor from its destructor (PARDISO's m_pt, Accelerate's two
// unique_ptr factorizations) and an overwrite would leak the very memory
// this is meant to return.
void FactorizedNormalSolver::release()
{
    const bool keepIterative = iterativeActive;
    const bool keepForceDirect = forceDirect;
#if AUTO_REMESHER_USE_MKL
    const bool keepPardiso = pardisoActive;
#endif
#if AUTO_REMESHER_USE_ACCELERATE
    const bool keepAccelerated = useAccelerated;
#endif
    this->~FactorizedNormalSolver();
    new (this) FactorizedNormalSolver();
    iterativeActive = keepIterative;
    forceDirect = keepForceDirect;
#if AUTO_REMESHER_USE_MKL
    pardisoActive = keepPardiso;
#endif
#if AUTO_REMESHER_USE_ACCELERATE
    useAccelerated = keepAccelerated;
#endif
}

bool FactorizedNormalSolver::retryBoundedDirect(const Eigen::SparseMatrix<double>& matrix)
{
    if (!allowBoundedDirect(matrix, "constrained PCG did not converge"))
        return false;
    resetIterative();
    release();
    return factorize(matrix);
}

bool FactorizedNormalSolver::factorize(const Eigen::SparseMatrix<double>& matrix, PcgDirectFallback fallback)
{
    // Above the threshold the factorization costs more memory than the rest
    // of the pipeline, so take the iterative path before touching it.
    iterativelySolved = false;
    const Eigen::Index threshold = iterativeThreshold();
    if (!forceDirect && threshold >= 0
        && (iterativeActive || matrix.nonZeros() >= threshold)) {
        iterativeActive = true;
        iterativeSolver.setTolerance(iterativeTolerance());
        iterativeSolver.setMaxIterations(iterativeMaxIterations());
        iterativeSolver.compute(matrix);
        if (iterativeSolver.info() == Eigen::Success) {
            traceFactorization("PCG (incomplete Cholesky)", matrix);
            ++iterativeFactorizations();
            iterativelySolved = true;
            factorActive = true;
            return true;
        }
        // Do not exchange an iterative failure for an unbounded direct
        // factorization where the caller requested bounded recovery.
        iterativeActive = false;
        if (PcgDirectFallback::Bounded == fallback) {
            if (!allowBoundedDirect(matrix, "constrained PCG preconditioner failed")) {
                factorActive = false;
                return false;
            }
            release();
        }
    }
#if AUTO_REMESHER_USE_MKL
    if (pardisoActive && matrix.rows() >= pardisoMinimumSize()) {
        if (lastBackend != Backend::Pardiso)
            patternAnalyzed = false;
        configurePardisoThreads();
        if (!patternAnalyzed)
            pardisoSolver.analyzePattern(matrix);
        pardisoSolver.factorize(matrix);
        if (pardisoSolver.info() == Eigen::Success) {
            traceFactorization("PARDISO LLT", matrix);
            lastBackend = Backend::Pardiso;
            patternAnalyzed = true;
            pardisoFactored = true;
            factorActive = true;
            return true;
        }
        // Fall through to the simplicial path for this and later matrices.
        if (environmentPresent(EnvironmentVariable::SolverTrace))
            Log::write(Log::Normal, "[solver] PARDISO failed, falling back to Eigen SimplicialLDLT");
        pardisoActive = false;
        pardisoFactored = false;
        patternAnalyzed = false;
    } else {
        // Small island: the simplicial solver is cheaper.  A pattern that was
        // analysed by PARDISO belongs to another factor object and cannot be
        // reused here.
        pardisoFactored = false;
        if (lastBackend == Backend::Pardiso)
            patternAnalyzed = false;
    }
#endif
#if AUTO_REMESHER_USE_ACCELERATE
    if (useAccelerated) {
        if (!patternAnalyzed)
            acceleratedSolver.analyzePattern(matrix);
        acceleratedSolver.factorize(matrix);
        if (acceleratedSolver.info() == Eigen::Success) {
            traceFactorization("Accelerate LLT", matrix);
            patternAnalyzed = true;
            factorActive = true;
            return true;
        }
        useAccelerated = false;
        patternAnalyzed = false;
    }
#endif
    if (!patternAnalyzed)
        solver.analyzePattern(matrix);
    solver.factorize(matrix);
    if (solver.info() != Eigen::Success)
        return false;
    traceFactorization("Eigen SimplicialLDLT", matrix);
#if AUTO_REMESHER_USE_MKL
    lastBackend = Backend::Eigen;
#endif
    patternAnalyzed = true;
    factorActive = true;
    return true;
}

// guess is where an iterative solve starts; the direct paths ignore it.  A
// guess of another size is dropped rather than padded.
Eigen::VectorXd FactorizedNormalSolver::solve(const Eigen::VectorXd& rightHandSide, bool* succeeded,
    const Eigen::VectorXd* guess) const
{
    if (!factorActive) {
        // Released or never factored: the answer would be a zero vector that
        // reads as a solution.  Fail, and let the caller re-factorize.
        *succeeded = false;
        return Eigen::VectorXd();
    }
    if (iterativelySolved) {
        // Eigen's solve() and solveWithGuess() are different expression
        // types, so the choice is a statement, not a conditional.
        Eigen::VectorXd solution;
        if (nullptr != guess && guess->size() == rightHandSide.size())
            solution = iterativeSolver.solveWithGuess(rightHandSide, *guess);
        else
            solution = iterativeSolver.solve(rightHandSide);
        // An unconverged PCG returns a finite vector that is simply wrong;
        // handing it back turns into zero quads downstream (observed).
        *succeeded = iterativeSolver.info() == Eigen::Success && solution.allFinite();
        return solution;
    }
#if AUTO_REMESHER_USE_MKL
    if (pardisoFactored) {
        const Eigen::VectorXd solution = pardisoSolver.solve(rightHandSide);
        *succeeded = pardisoSolver.info() == Eigen::Success && solution.allFinite();
        return solution;
    }
#endif
#if AUTO_REMESHER_USE_ACCELERATE
    if (useAccelerated) {
        const Eigen::VectorXd solution = acceleratedSolver.solve(rightHandSide);
        *succeeded = acceleratedSolver.info() == Eigen::Success && solution.allFinite();
        return solution;
    }
#endif
    const Eigen::VectorXd solution = solver.solve(rightHandSide);
    *succeeded = solver.info() == Eigen::Success && solution.allFinite();
    return solution;
}

const char* sparseCholeskyBackendName()
{
#if AUTO_REMESHER_USE_MKL
    return "pardiso-llt";
#elif AUTO_REMESHER_USE_ACCELERATE
    return "accelerate-llt";
#else
    return "eigen-simplicial-ldlt";
#endif
}

int sparseCholeskyBackendThreads()
{
#if AUTO_REMESHER_USE_MKL
    return pardisoThreadCount();
#else
    return 1;
#endif
}

void setSparseCholeskyThreads([[maybe_unused]] int threads)
{
#if AUTO_REMESHER_USE_MKL
    if (threads > 0) {
        pardisoThreadCount() = threads;
        mkl_set_num_threads(threads);
    }
#endif
}

int sparseCholeskyMinimumSize()
{
#if AUTO_REMESHER_USE_MKL
    return static_cast<int>(pardisoMinimumSize());
#else
    return 0;
#endif
}

long long sparseIterativeThreshold()
{
    return static_cast<long long>(iterativeThreshold());
}

long long sparseIterativeFactorizationCount()
{
    return iterativeFactorizations().load();
}

}
