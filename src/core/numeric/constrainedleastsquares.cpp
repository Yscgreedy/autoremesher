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

#include <Eigen/IterativeLinearSolvers>
#include <Eigen/Sparse>
#include <Eigen/SparseCholesky>
#include <Eigen/SparseLU>
#include <Eigen/SparseQR>
#if AUTO_REMESHER_USE_MKL
#include <Eigen/PardisoSupport>
#include <mkl.h>
#endif
#if AUTO_REMESHER_USE_ACCELERATE
#include <Eigen/AccelerateSupport>
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

namespace AutoRemesher {
namespace {
    const size_t noIndex = std::numeric_limits<size_t>::max();

    // The regularizer nudges a rank-deficient normal matrix back to something
    // factorizable, so it only has meaning relative to that matrix.  Callers
    // weight their energies in whatever units they measure -- the quad cover
    // weights each corner equation by the area of one quad, for instance -- so
    // an absolute ridge is negligible on one model and dominant on another that
    // is a hundred times smaller in world units.  It is applied as a fraction of
    // the mean diagonal instead, which keeps a solve's outcome independent of
    // the units the input mesh happens to be modelled in.
    const double relativeRidge = 1e-10;

#if AUTO_REMESHER_USE_MKL
    // Efficiency-first thread policy: PARDISO gets 8 workers unless the caller
    // pinned MKL_NUM_THREADS or called setSparseCholeskyThreads().  8 was
    // measured to be the plateau on a 32-core host (32 was not faster), and the
    // choice is recorded in the run report because a threaded PARDISO
    // factorization is not bit-reproducible.
    int& pardisoThreadCount()
    {
        static int threads = [] {
            const char* configured = getEnvironment("MKL_NUM_THREADS");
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
            const char* override = getEnvironment("AR_PARDISO_MIN_SIZE");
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

    double ridgeFor(const Eigen::SparseMatrix<double>& normalMatrix)
    {
        const Eigen::Index size = normalMatrix.rows();
        if (0 == size)
            return relativeRidge;
        const double mean = normalMatrix.diagonal().sum() / (double)size;
        // An all-zero diagonal leaves nothing to be relative to; any positive
        // ridge does the same job there.
        return mean > 0.0 ? relativeRidge * mean : relativeRidge;
    }

    // Adds ridge * I in place.  A second sparse matrix plus an addition costs a
    // full matrix copy at the peak of an already loaded solve; every column of
    // A^T A has its diagonal entry, so this is one walk adding the same value to
    // the same entry - bit for bit what the explicit regularizer produced.
    void addRidgeInPlace(Eigen::SparseMatrix<double>& normalMatrix)
    {
        const double ridge = ridgeFor(normalMatrix);
        const Eigen::Index size = normalMatrix.rows();
        if (!normalMatrix.isCompressed())
            normalMatrix.makeCompressed();
        // Scan before writing: a missing diagonal sends the whole update to the
        // regularizer, and a half-applied one would add the ridge twice.
        std::vector<Eigen::Index> diagonalSlots(static_cast<size_t>(size), -1);
        for (Eigen::Index col = 0; col < size; ++col) {
            const auto end = normalMatrix.outerIndexPtr()[col + 1];
            for (auto idx = normalMatrix.outerIndexPtr()[col]; idx < end; ++idx) {
                if (normalMatrix.innerIndexPtr()[idx] == col) {
                    diagonalSlots[static_cast<size_t>(col)] = idx;
                    break;
                }
            }
        }
        for (const Eigen::Index slot : diagonalSlots) {
            if (slot < 0) {
                // A column without a diagonal entry: fall back to the explicit
                // regularizer, which adds the entry as a structural one as well.
                Eigen::SparseMatrix<double> regularizer(size, size);
                regularizer.setIdentity();
                normalMatrix += ridge * regularizer;
                return;
            }
        }
        double* values = normalMatrix.valuePtr();
        for (const Eigen::Index slot : diagonalSlots)
            values[slot] += ridge;
    }
}

// Where the iterative path takes over, in non-zeros of the normal matrix.  The
// default is the tuned value below; AR_SOLVER_PCG_THRESHOLD overrides it with a
// non-negative size, -1 or "off" keeps every system direct, and
// AR_SOLVER_PCG_ALWAYS=1 enables it at every size.
//
// The threshold is a memory lever with a time price, and the default is where
// the price is paid back.  Measured on one thread: PCG is 1.5x to 6.6x slower
// than the direct solver up to a 60000-quad target, where the largest system is
// the curl correction at 2,391,760 non-zeros, and its peak saving there is
// bought with that time.  One tier up, at 150000 quads, the systems are
// 2.5M to 9.2M non-zeros: the direct L factors are 9-13x their matrix and set
// the peak (about 83% of it on a 327K-triangle input), and PCG came out level
// on time at -26% peak and 35% faster at -55% peak.  The threshold sits between
// those two tiers, so everything below it - every regression fixture included -
// is bit for bit what it was.
//
// The two paths agree to solver tolerance, not bit for bit, which is why the
// line above matters more than the exact number.
constexpr Eigen::Index defaultIterativeThresholdNnz = 2500000;

inline Eigen::Index iterativeThreshold()
{
    static const Eigen::Index threshold = [] {
        if (nullptr != getEnvironment("AR_SOLVER_PCG_ALWAYS"))
            return static_cast<Eigen::Index>(0);
        const char* configured = getEnvironment("AR_SOLVER_PCG_THRESHOLD");
        if (nullptr != configured && *configured != '\0') {
            if (0 == strcmp(configured, "off"))
                return static_cast<Eigen::Index>(-1);
            // Strict on purpose: atoll() would read a mistyped value as 0, which
            // is "every system", the opposite of what a typo usually means.
            char* end = nullptr;
            const long long parsed = strtoll(configured, &end, 10);
            if (nullptr != end && '\0' == *end) {
                if (parsed < 0)
                    return static_cast<Eigen::Index>(-1);
                return static_cast<Eigen::Index>(parsed);
            }
        }
        return defaultIterativeThresholdNnz;
    }();
    return threshold;
}

inline double iterativeTolerance()
{
    const char* configured = getEnvironment("AR_SOLVER_PCG_TOLERANCE");
    if (nullptr != configured && *configured != '\0') {
        const double parsed = atof(configured);
        if (parsed > 0.0)
            return parsed;
    }
    return 1e-10;
}

inline int iterativeMaxIterations()
{
    const char* configured = getEnvironment("AR_SOLVER_PCG_ITERATIONS");
    if (nullptr != configured && *configured != '\0') {
        const int parsed = atoi(configured);
        if (parsed > 0)
            return parsed;
    }
    return 5000;
}

namespace {
    // One line per factorization under AR_SOLVER_TRACE: the path that took the
    // matrix and the normal-matrix size the iterative threshold is keyed on.
    // Every call, not once per solver: with a threshold in force one run mixes
    // the two paths, and a line printed on the first call only would name one.
    void traceFactorization(const char* path, const Eigen::SparseMatrix<double>& matrix)
    {
        if (nullptr == getEnvironment("AR_SOLVER_TRACE"))
            return;
        char line[160];
        snprintf(line, sizeof(line), "[solver] %s rows=%lld nnz=%lld\n", path,
            (long long)matrix.rows(), (long long)matrix.nonZeros());
        Log::write(Log::Normal, line);
    }

    // Process-wide, because island solves run on separate TBB threads.
    std::atomic<long long>& iterativeFactorizations()
    {
        static std::atomic<long long> count { 0 };
        return count;
    }
}

struct FactorizedNormalSolver {
#if AUTO_REMESHER_USE_MKL
    // Intel oneMKL PARDISO: supernodal LL^T with METIS ordering (Eigen sets
    // iparm[1] = 2) and MKL's thread pool.  The Eigen simplicial path below
    // remains the fallback for a factorization PARDISO refuses (a zero pivot is
    // the realistic case), so a build with MKL cannot regress into a failed run
    // just because one matrix was numerically awkward.
    Eigen::PardisoLLT<Eigen::SparseMatrix<double>> pardisoSolver;
    bool pardisoActive = true;
    bool pardisoFactored = false;
    // A small-island matrix and a large one go to different factor objects, so a
    // backend switch invalidates the shared pattern flag.  Tracking the last
    // backend is what lets one solver instance alternate between the two.
    enum class Backend { None,
        Pardiso,
        Eigen };
    Backend lastBackend = Backend::None;
#endif
    Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>> solver;
#if AUTO_REMESHER_USE_ACCELERATE
    Eigen::AccelerateLLT<Eigen::SparseMatrix<double>, Eigen::Lower> acceleratedSolver;
    bool useAccelerated = true;
#endif
    bool patternAnalyzed = false;
    // False until a factorize() succeeds, and again after release().  A solve
    // without a factor returns a vector that is not the answer rather than
    // failing, so solve() checks this and the caller's retry re-factorizes.
    bool factorActive = false;

    // Iterative path.  A direct SimplicialLDLT on a U-distributed cover system
    // produces an L factor 9-13x the size of the matrix itself (measured: nnz
    // 1.2M -> +127 MB, nnz 2.4M -> +276 MB) and those factors stay resident for
    // the solver's lifetime.  PCG keeps only the matrix plus a few vectors.
    // Incomplete-Cholesky preconditioning is what makes it converge at all: the
    // raw diagonal preconditioner never did inside a budget worth paying.
    Eigen::ConjugateGradient<Eigen::SparseMatrix<double>, Eigen::Lower,
        Eigen::IncompleteCholesky<double>>
        iterativeSolver;
    bool iterativeActive = false;
    bool iterativelySolved = false;
    // Latched by resetIterative(): every later factorize() stays on the direct
    // path instead of re-entering PCG through the size threshold.
    bool forceDirect = false;

    // Turns the iterative path off so the next factorize() takes the direct
    // branch.  The caller's fallback retry uses this.
    void resetIterative()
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
    void release()
    {
        this->~FactorizedNormalSolver();
        new (this) FactorizedNormalSolver();
    }

    bool factorize(const Eigen::SparseMatrix<double>& matrix)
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
            // A matrix the preconditioner refuses drops to the direct path rather
            // than failing the run.
            iterativeActive = false;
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
            if (nullptr != getEnvironment("AR_SOLVER_TRACE"))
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
    Eigen::VectorXd solve(const Eigen::VectorXd& rightHandSide, bool* succeeded,
        const Eigen::VectorXd* guess = nullptr) const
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
};

struct ConstrainedLeastSquares::Cache {
    Eigen::SparseMatrix<double> scaledMatrix;
    Eigen::SparseMatrix<double> normalMatrix;
    Eigen::VectorXd rowShift;
    Eigen::VectorXd rowWeightRoot;
    FactorizedNormalSolver linearSolver;
    bool patternAnalyzed = false;
    bool factorized = false;

    // Persistent unconstrained energy factorization for repeated RHS changes
    // and single-variable fixings during progressive mixed-integer rounding.
    Eigen::SparseMatrix<double> baseScaledMatrix;
    Eigen::SparseMatrix<double> unconstrainedNormal;
    Eigen::SparseMatrix<double> maskedNormal;
    Eigen::VectorXd baseRowWeightRoot;
    FactorizedNormalSolver unconstrainedSolver;
    FactorizedNormalSolver maskedSolver;
    bool hasUnconstrainedCache = false;
    bool maskedPatternReady = false;
    std::vector<char> lastFixedMask;
    std::vector<Eigen::Index> lastFreeIndex;

    bool factorize()
    {
        linearSolver.patternAnalyzed = patternAnalyzed;
        const bool ok = linearSolver.factorize(normalMatrix);
        patternAnalyzed = linearSolver.patternAnalyzed;
        return ok;
    }

    Eigen::VectorXd solve(const Eigen::VectorXd& rightHandSide, bool* succeeded,
        const Eigen::VectorXd* guess = nullptr)
    {
        return linearSolver.solve(rightHandSide, succeeded, guess);
    }

    // The previous answer, one value per variable.  Progressive rounding asks
    // the same energy for a series of systems that differ by one batch of fixed
    // variables, so the last answer is a near-solution of the next ask.  A cold
    // PCG starts every one of them from zero and spends its iterations getting
    // back to where the last one stopped; the iterative path starts from this
    // instead.  Empty until the first solve, and after the energy changes.
    Eigen::VectorXd previousSolution;
};

namespace {
    // One (variable, coefficient) pair of a flat energy row, by value: the two
    // numbers live in different arrays.
    struct Coefficient {
        size_t first;
        double second;
    };
}

// A read-only window on one row of the flat energy store.  It has what the
// solver's loops need from a vector of pairs - size, indexing, range-for with
// structured bindings - and none of that vector's heap block per row.
struct ConstrainedLeastSquares::CoefficientSpan {
    using value_type = Coefficient;

    class const_iterator {
    public:
        const_iterator(const size_t* variable, const double* coefficient)
            : m_variable(variable)
            , m_coefficient(coefficient)
        {
        }

        Coefficient operator*() const
        {
            return { *m_variable, *m_coefficient };
        }

        const_iterator& operator++()
        {
            ++m_variable;
            ++m_coefficient;
            return *this;
        }

        const_iterator operator++(int)
        {
            const_iterator previous = *this;
            ++*this;
            return previous;
        }

        bool operator==(const const_iterator& other) const
        {
            return m_variable == other.m_variable;
        }

    private:
        const size_t* m_variable;
        const double* m_coefficient;
    };

    CoefficientSpan() = default;

    CoefficientSpan(const size_t* variables, const double* coefficients, size_t count)
        : m_variables(variables)
        , m_coefficients(coefficients)
        , m_count(count)
    {
    }

    size_t size() const
    {
        return m_count;
    }

    bool empty() const
    {
        return 0 == m_count;
    }

    Coefficient operator[](size_t index) const
    {
        return { m_variables[index], m_coefficients[index] };
    }

    Coefficient front() const
    {
        return (*this)[0];
    }

    const_iterator begin() const
    {
        return const_iterator(m_variables, m_coefficients);
    }

    const_iterator end() const
    {
        return const_iterator(m_variables + m_count, m_coefficients + m_count);
    }

private:
    const size_t* m_variables = nullptr;
    const double* m_coefficients = nullptr;
    size_t m_count = 0;
};

// The energy store: (variable, coefficient) entries in chunks, appended row by
// row.  A row never spans two chunks, so a row is always one contiguous run.
// One growing array would hold its old and its new copy at every doubling, and
// the frame-field and curl systems carry hundreds of megabytes of entries: that
// copy is a spike taller than everything the flat layout saves.  A chunk that
// fills starts another instead.
struct ConstrainedLeastSquares::EnergyStore {
    static constexpr size_t firstChunkEntries = size_t { 1 } << 16;
    static constexpr size_t largestChunkEntries = size_t { 1 } << 20;

    // Hands out a writable run for one row; the caller fills in count entries.
    void append(size_t count, size_t*& variables, double*& coefficients)
    {
        if (m_used + count > m_capacity) {
            // Chunks grow geometrically up to largestChunkEntries, so a small
            // system never pays for a big one.
            const size_t entries = std::max(count,
                std::min(largestChunkEntries, std::max(firstChunkEntries, m_total)));
            m_variableChunks.push_back(std::unique_ptr<size_t[]>(new size_t[entries]));
            m_coefficientChunks.push_back(std::unique_ptr<double[]>(new double[entries]));
            m_used = 0;
            m_capacity = entries;
        }
        variables = m_variableChunks.back().get() + m_used;
        coefficients = m_coefficientChunks.back().get() + m_used;
        m_used += count;
        m_total += count;
    }

    size_t size() const
    {
        return m_total;
    }

private:
    std::vector<std::unique_ptr<size_t[]>> m_variableChunks;
    std::vector<std::unique_ptr<double[]>> m_coefficientChunks;
    size_t m_used = 0;
    size_t m_capacity = 0;
    size_t m_total = 0;
};

// One row: a run in the energy store and what it asks for.
struct ConstrainedLeastSquares::LinearEquation {
    const size_t* variables = nullptr;
    const double* coefficients = nullptr;
    size_t count = 0;
    double rightHandSide = 0.0;
    double weight = 0.0;
};

// Constraints are few next to the energies, so they keep the simple layout.
struct ConstrainedLeastSquares::ConstraintEquation {
    std::vector<std::pair<size_t, double>> coefficients;
    double rightHandSide = 0.0;
};

ConstrainedLeastSquares::ConstrainedLeastSquares(size_t variableCount)
    : m_variableCount(variableCount)
    , m_energyStore(std::make_unique<EnergyStore>())
    , m_cache(std::make_unique<Cache>())
{
}

ConstrainedLeastSquares::~ConstrainedLeastSquares() = default;

size_t ConstrainedLeastSquares::addEnergy(const std::vector<std::pair<size_t, double>>& coefficients,
    double rightHandSide, double weight)
{
    if (coefficients.empty() || weight <= 0.0)
        return noIndex;
    LinearEquation equation;
    size_t* variableTarget = nullptr;
    double* coefficientTarget = nullptr;
    m_energyStore->append(coefficients.size(), variableTarget, coefficientTarget);
    equation.variables = variableTarget;
    equation.coefficients = coefficientTarget;
    equation.count = coefficients.size();
    equation.rightHandSide = rightHandSide;
    equation.weight = weight;
    size_t index = 0;
    for (const auto& [variable, coefficient] : coefficients) {
        variableTarget[index] = variable;
        coefficientTarget[index] = coefficient;
        ++index;
    }
    m_energyEquations.push_back(equation);
    m_matrixDirty = true;
    m_energyStructureDirty = true;
    return m_energyEquations.size() - 1;
}

size_t ConstrainedLeastSquares::addEnergy(std::span<const size_t> variables,
    std::span<const double> coefficients, double rightHandSide, double weight)
{
    if (variables.empty() || variables.size() != coefficients.size() || weight <= 0.0)
        return noIndex;
    LinearEquation equation;
    size_t* variableTarget = nullptr;
    double* coefficientTarget = nullptr;
    m_energyStore->append(variables.size(), variableTarget, coefficientTarget);
    equation.variables = variableTarget;
    equation.coefficients = coefficientTarget;
    equation.count = variables.size();
    equation.rightHandSide = rightHandSide;
    equation.weight = weight;
    std::copy(variables.begin(), variables.end(), variableTarget);
    std::copy(coefficients.begin(), coefficients.end(), coefficientTarget);
    m_energyEquations.push_back(equation);
    m_matrixDirty = true;
    m_energyStructureDirty = true;
    return m_energyEquations.size() - 1;
}

ConstrainedLeastSquares::CoefficientSpan ConstrainedLeastSquares::energyRow(
    const LinearEquation& equation) const
{
    return CoefficientSpan(equation.variables, equation.coefficients, equation.count);
}

void ConstrainedLeastSquares::setEnergyRightHandSide(size_t energyIndex, double rightHandSide)
{
    if (energyIndex >= m_energyEquations.size())
        return;
    m_energyEquations[energyIndex].rightHandSide = rightHandSide;
}

void ConstrainedLeastSquares::addConstraint(const std::vector<std::pair<size_t, double>>& coefficients,
    double rightHandSide)
{
    if (coefficients.empty())
        return;
    m_constraintEquations.push_back({ coefficients, rightHandSide });
    m_matrixDirty = true;
}

void ConstrainedLeastSquares::clearConstraints()
{
    if (m_constraintEquations.empty())
        return;
    m_constraintEquations.clear();
    m_matrixDirty = true;
}

ConstrainedLeastSquares::Substitution ConstrainedLeastSquares::resolve(size_t variable)
{
    double scale = 1.0, offset = 0.0;
    size_t cursor = variable;
    while (!m_substitutions[cursor].fixed && m_substitutions[cursor].root != cursor) {
        const Substitution& link = m_substitutions[cursor];
        offset += scale * link.offset;
        scale *= link.scale;
        cursor = link.root;
    }
    if (m_substitutions[cursor].fixed)
        m_substitutions[variable] = { variable, 1.0, offset + scale * m_substitutions[cursor].offset, true };
    else
        m_substitutions[variable] = { cursor, scale, offset, false };
    return m_substitutions[variable];
}

bool ConstrainedLeastSquares::buildSubstitutions()
{
    m_substitutions.resize(m_variableCount);
    for (size_t i = 0; i < m_variableCount; ++i)
        m_substitutions[i] = { i, 1.0, 0.0, false };

    std::vector<std::pair<size_t, double>> rootCoefficients;
    for (const ConstraintEquation& constraint : m_constraintEquations) {
        double rightHandSide = constraint.rightHandSide;
        rootCoefficients.clear();
        for (const auto& [varIndex, coeff] : constraint.coefficients) {
            if (varIndex >= m_variableCount)
                return false;
            const Substitution substitution = resolve(varIndex);
            if (substitution.fixed) {
                rightHandSide -= coeff * substitution.offset;
                continue;
            }
            rightHandSide -= coeff * substitution.offset;
            const double scaled = coeff * substitution.scale;
            bool merged = false;
            for (auto& [rootVar, rootCoeff] : rootCoefficients) {
                if (rootVar == substitution.root) {
                    rootCoeff += scaled;
                    merged = true;
                    break;
                }
            }
            if (!merged)
                rootCoefficients.push_back({ substitution.root, scaled });
        }
        std::erase_if(rootCoefficients,
            [](const std::pair<size_t, double>& c) { return std::fabs(c.second) < 1e-12; });
        if (rootCoefficients.empty()) {
            if (std::fabs(rightHandSide) > 1e-9 * (1.0 + std::fabs(constraint.rightHandSide)))
                return false;
            continue;
        }
        if (1 == rootCoefficients.size()) {
            const size_t root = rootCoefficients[0].first;
            m_substitutions[root] = { root, 1.0, rightHandSide / rootCoefficients[0].second, true };
        } else if (2 == rootCoefficients.size()) {
            const size_t a = rootCoefficients[0].first, b = rootCoefficients[1].first;
            m_substitutions[a] = { b, -rootCoefficients[1].second / rootCoefficients[0].second,
                rightHandSide / rootCoefficients[0].second, false };
        } else {
            return false;
        }
    }

    m_freeIndexOfRoot.assign(m_variableCount, noIndex);
    m_freeCount = 0;
    for (size_t i = 0; i < m_variableCount; ++i) {
        const Substitution substitution = resolve(i);
        if (substitution.fixed)
            continue;
        if (noIndex == m_freeIndexOfRoot[substitution.root])
            m_freeIndexOfRoot[substitution.root] = m_freeCount++;
    }
    return true;
}

bool ConstrainedLeastSquares::buildReducedSystem()
{
    const Eigen::Index rowCount = static_cast<Eigen::Index>(m_energyEquations.size());
    const Eigen::Index columnCount = static_cast<Eigen::Index>(m_freeCount);
    Cache& cache = *m_cache;

    std::vector<Eigen::Triplet<double>> entries;
    entries.reserve(m_energyStore->size());

    cache.rowShift = Eigen::VectorXd::Zero(rowCount);
    cache.rowWeightRoot = Eigen::VectorXd::Zero(rowCount);
    for (Eigen::Index row = 0; row < rowCount; ++row) {
        const LinearEquation& equation = m_energyEquations[static_cast<size_t>(row)];
        const double weightRoot = std::sqrt(equation.weight);
        cache.rowWeightRoot[row] = weightRoot;
        double shift = 0.0;
        for (const auto& [varIndex, coeff] : energyRow(equation)) {
            if (varIndex >= m_variableCount)
                return false;
            const Substitution& substitution = m_substitutions[varIndex];
            if (substitution.fixed) {
                shift += coeff * substitution.offset;
                continue;
            }
            shift += coeff * substitution.offset;
            const size_t column = m_freeIndexOfRoot[substitution.root];
            if (noIndex == column)
                continue;
            entries.emplace_back(row, static_cast<Eigen::Index>(column),
                weightRoot * coeff * substitution.scale);
        }
        cache.rowShift[row] = shift;
    }

    const auto innerStart = std::chrono::high_resolution_clock::now();
    const size_t entryCountSnapshot = entries.size();
    cache.scaledMatrix.resize(rowCount, columnCount);
    cache.scaledMatrix.setFromTriplets(entries.begin(), entries.end());
    std::vector<Eigen::Triplet<double>>().swap(entries);
    const auto afterTriplets = std::chrono::high_resolution_clock::now();
    cache.normalMatrix = (cache.scaledMatrix.transpose() * cache.scaledMatrix).pruned();
    if (nullptr != getEnvironment("AUTO_REMESH_PROFILE")) {
        char line[160];
        snprintf(line, sizeof(line), "[cls] triplets=%.1fms normalProduct=%.1fms entries=%zu\n",
            std::chrono::duration<double, std::milli>(afterTriplets - innerStart).count(),
            std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - afterTriplets).count(),
            entryCountSnapshot);
        Log::write(Log::Debug, line);
    }
    addRidgeInPlace(cache.normalMatrix);
    cache.normalMatrix.makeCompressed();
    return true;
}

bool ConstrainedLeastSquares::solveReduced(std::vector<double>* solution)
{
    Cache& cache = *m_cache;
    if (0 == m_freeCount) {
        solution->assign(m_variableCount, 0.0);
        for (size_t i = 0; i < m_variableCount; ++i)
            (*solution)[i] = m_substitutions[i].offset;
        return true;
    }

    const bool profile = nullptr != getEnvironment("AUTO_REMESH_PROFILE");
    const auto profileNow = [] { return std::chrono::high_resolution_clock::now(); };
    const auto profileMs = [](std::chrono::high_resolution_clock::time_point from) {
        return std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - from).count();
    };
    if (m_matrixDirty) {
        const auto tSub = profileNow();
        const bool reduced = buildReducedSystem();
        const double substitutionMs = profileMs(tSub);
        if (!reduced)
            return false;
        const auto tFactorize = profileNow();
        if (!cache.factorize())
            return false;
        if (profile) {
            char line[200];
            snprintf(line, sizeof(line), "[cls] vars=%zu free=%zu rows=%zu substitution=%.1fms factorize=%.1fms\n",
                m_variableCount, m_freeCount, m_energyEquations.size(), substitutionMs,
                profileMs(tFactorize));
            Log::write(Log::Debug, line);
        }
        cache.factorized = true;
        m_matrixDirty = false;
    }
    if (!cache.factorized)
        return false;

    Eigen::VectorXd scaledRightHandSide(static_cast<Eigen::Index>(m_energyEquations.size()));
    for (Eigen::Index row = 0; row < scaledRightHandSide.size(); ++row) {
        scaledRightHandSide[row] = cache.rowWeightRoot[row]
            * (m_energyEquations[static_cast<size_t>(row)].rightHandSide - cache.rowShift[row]);
    }
    bool solveSucceeded = false;
    const Eigen::VectorXd reducedSolution = cache.solve(cache.scaledMatrix.transpose() * scaledRightHandSide,
        &solveSucceeded);
    if (!solveSucceeded)
        return false;

    solution->resize(m_variableCount);
    for (size_t i = 0; i < m_variableCount; ++i) {
        const Substitution& substitution = m_substitutions[i];
        if (substitution.fixed) {
            (*solution)[i] = substitution.offset;
            continue;
        }
        const size_t column = m_freeIndexOfRoot[substitution.root];
        (*solution)[i] = noIndex == column
            ? substitution.offset
            : substitution.offset + substitution.scale * reducedSolution[static_cast<Eigen::Index>(column)];
    }
    return true;
}

bool ConstrainedLeastSquares::solveUnconstrainedCached(std::vector<double>* solution)
{
    Cache& cache = *m_cache;
    if (!cache.hasUnconstrainedCache) {
        const Eigen::Index rowCount = static_cast<Eigen::Index>(m_energyEquations.size());
        const Eigen::Index columnCount = static_cast<Eigen::Index>(m_variableCount);
        std::vector<Eigen::Triplet<double>> entries;
        entries.reserve(m_energyStore->size());

        cache.baseRowWeightRoot = Eigen::VectorXd::Zero(rowCount);
        for (Eigen::Index row = 0; row < rowCount; ++row) {
            const LinearEquation& equation = m_energyEquations[static_cast<size_t>(row)];
            const double weightRoot = std::sqrt(equation.weight);
            cache.baseRowWeightRoot[row] = weightRoot;
            for (const auto& [varIndex, coeff] : energyRow(equation)) {
                if (varIndex >= m_variableCount)
                    return false;
                entries.emplace_back(row, static_cast<Eigen::Index>(varIndex),
                    weightRoot * coeff);
            }
        }
        cache.baseScaledMatrix.resize(rowCount, columnCount);
        cache.baseScaledMatrix.setFromTriplets(entries.begin(), entries.end());
        std::vector<Eigen::Triplet<double>>().swap(entries);
        Eigen::SparseMatrix<double> normal = (cache.baseScaledMatrix.transpose() * cache.baseScaledMatrix).pruned();
        addRidgeInPlace(normal);
        normal.makeCompressed();
        if (!cache.unconstrainedSolver.factorize(normal))
            return false;
        cache.unconstrainedNormal = std::move(normal);
        cache.hasUnconstrainedCache = true;
        cache.maskedPatternReady = false;
    }

    Eigen::VectorXd scaledRightHandSide(static_cast<Eigen::Index>(m_energyEquations.size()));
    for (Eigen::Index row = 0; row < scaledRightHandSide.size(); ++row)
        scaledRightHandSide[row] = cache.baseRowWeightRoot[row] * m_energyEquations[static_cast<size_t>(row)].rightHandSide;

    bool solveSucceeded = false;
    const Eigen::VectorXd rhs = cache.baseScaledMatrix.transpose() * scaledRightHandSide;
    Eigen::VectorXd sol = cache.unconstrainedSolver.solve(rhs, &solveSucceeded,
        cache.previousSolution.size() == m_variableCount ? &cache.previousSolution : nullptr);
    if (!solveSucceeded) {
        if (!cache.unconstrainedSolver.factorActive) {
            // Released for the masked pass and the energy is unconstrained
            // again: rebuild on the same path, no demotion to the direct solver.
            if (!cache.unconstrainedSolver.factorize(cache.unconstrainedNormal))
                return false;
            sol = cache.unconstrainedSolver.solve(rhs, &solveSucceeded,
                cache.previousSolution.size() == m_variableCount ? &cache.previousSolution : nullptr);
        } else {
            // The iterative solver refused or ran out of iterations.  Re-factor
            // the same matrix directly and retry once, so a PCG that cannot
            // converge costs time instead of the whole run.
            cache.unconstrainedSolver.resetIterative();
            if (!cache.unconstrainedSolver.factorize(cache.unconstrainedNormal))
                return false;
            sol = cache.unconstrainedSolver.solve(rhs, &solveSucceeded);
        }
        if (!solveSucceeded)
            return false;
    }

    solution->resize(m_variableCount);
    for (size_t i = 0; i < m_variableCount; ++i)
        (*solution)[i] = sol[static_cast<Eigen::Index>(i)];
    cache.previousSolution = sol;
    m_matrixDirty = false;
    return true;
}

bool ConstrainedLeastSquares::trySolveSingleVariableFixings(std::vector<double>* solution)
{
    Cache& cache = *m_cache;
    if (!cache.hasUnconstrainedCache || m_constraintEquations.empty())
        return false;

    std::vector<char> fixed(m_variableCount, 0);
    std::vector<double> fixedValue(m_variableCount, 0.0);
    for (const ConstraintEquation& constraint : m_constraintEquations) {
        if (1 != constraint.coefficients.size())
            return false;
        const size_t variable = constraint.coefficients[0].first;
        const double coefficient = constraint.coefficients[0].second;
        if (variable >= m_variableCount || std::fabs(coefficient) < 1e-12)
            return false;
        const double value = constraint.rightHandSide / coefficient;
        if (fixed[variable] && std::fabs(fixedValue[variable] - value) > 1e-9 * (1.0 + std::fabs(value)))
            return false;
        fixed[variable] = 1;
        fixedValue[variable] = value;
    }

    Eigen::VectorXd scaledRightHandSide(static_cast<Eigen::Index>(m_energyEquations.size()));
    for (Eigen::Index row = 0; row < scaledRightHandSide.size(); ++row)
        scaledRightHandSide[row] = cache.baseRowWeightRoot[row] * m_energyEquations[static_cast<size_t>(row)].rightHandSide;
    Eigen::VectorXd rhs = cache.baseScaledMatrix.transpose() * scaledRightHandSide;

    // The reduced-dimension path removes fixed variables and re-analyses every
    // mask.  The fixed-pattern path keeps the full dimension, turns fixed variables
    // into identity rows/columns, and lets analyzePattern() run once per solver.
    // Which one wins is backend-dependent: PARDISO/Accelerate pay a large METIS /
    // symbolic analysis, so they default to fixed-pattern; Eigen's analysis is
    // cheap and its numeric factorization is not, so it keeps the reduced system.
    // AR_REDUCED_MASKED_SOLVE forces the old path; AR_FIXED_MASKED_SOLVE forces the
    // fixed one (useful for an Eigen A/B).
#if AUTO_REMESHER_USE_MKL || AUTO_REMESHER_USE_ACCELERATE
    const bool fixedPatternDefault = true;
#else
    const bool fixedPatternDefault = false;
#endif
    const bool useFixedPattern = fixedPatternDefault
        ? (nullptr == getEnvironment("AR_REDUCED_MASKED_SOLVE"))
        : (nullptr != getEnvironment("AR_FIXED_MASKED_SOLVE"));
    if (!useFixedPattern) {
        const Eigen::Index n = static_cast<Eigen::Index>(m_variableCount);
        const auto* outer = cache.unconstrainedNormal.outerIndexPtr();
        const auto* inner = cache.unconstrainedNormal.innerIndexPtr();
        const double* vals = cache.unconstrainedNormal.valuePtr();

        const bool needRefactor = m_matrixDirty || !cache.maskedPatternReady || cache.lastFixedMask != fixed;
        if (needRefactor) {
            cache.lastFreeIndex.assign(m_variableCount, -1);
            Eigen::Index freeCount = 0;
            for (size_t i = 0; i < m_variableCount; ++i) {
                if (!fixed[i])
                    cache.lastFreeIndex[i] = freeCount++;
            }
            if (0 == freeCount) {
                *solution = fixedValue;
                m_matrixDirty = false;
                return true;
            }

            Eigen::VectorXd reducedRhs(freeCount);
            for (size_t i = 0; i < m_variableCount; ++i) {
                if (!fixed[i])
                    reducedRhs[cache.lastFreeIndex[i]] = rhs[static_cast<Eigen::Index>(i)];
            }

            Eigen::Index freeNnz = 0;
            for (Eigen::Index col = 0; col < n; ++col) {
                const bool colFixed = 0 != fixed[static_cast<size_t>(col)];
                if (colFixed) {
                    const double colVal = fixedValue[static_cast<size_t>(col)];
                    for (auto idx = outer[col]; idx < outer[col + 1]; ++idx) {
                        const Eigen::Index row = static_cast<Eigen::Index>(inner[idx]);
                        if (0 == fixed[static_cast<size_t>(row)])
                            reducedRhs[cache.lastFreeIndex[static_cast<size_t>(row)]] -= vals[idx] * colVal;
                    }
                } else {
                    for (auto idx = outer[col]; idx < outer[col + 1]; ++idx) {
                        const Eigen::Index row = static_cast<Eigen::Index>(inner[idx]);
                        if (0 == fixed[static_cast<size_t>(row)])
                            ++freeNnz;
                    }
                }
            }

            const auto tStart = std::chrono::high_resolution_clock::now();
            Eigen::SparseMatrix<double> subNormal(freeCount, freeCount);
            subNormal.reserve(freeNnz);
            for (Eigen::Index col = 0; col < n; ++col) {
                if (fixed[static_cast<size_t>(col)])
                    continue;
                const Eigen::Index fc = cache.lastFreeIndex[static_cast<size_t>(col)];
                subNormal.startVec(fc);
                for (auto idx = outer[col]; idx < outer[col + 1]; ++idx) {
                    const Eigen::Index row = static_cast<Eigen::Index>(inner[idx]);
                    if (0 == fixed[static_cast<size_t>(row)])
                        subNormal.insertBackByOuterInner(fc, cache.lastFreeIndex[static_cast<size_t>(row)]) = vals[idx];
                }
            }
            subNormal.finalize();

            cache.maskedSolver.patternAnalyzed = false;
            if (!cache.maskedSolver.factorize(subNormal))
                return false;
            cache.maskedPatternReady = true;
            cache.lastFixedMask = fixed;

            if (nullptr != getEnvironment("AUTO_REMESH_PROFILE")) {
                const double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::high_resolution_clock::now() - tStart)
                                      .count();
                char line[160];
                snprintf(line, sizeof(line), "[cls-sub] vars=%zu free=%lld nnz=%lld factorize=%.1fms\n",
                    m_variableCount, (long long)freeCount, (long long)freeNnz, ms);
                Log::write(Log::Debug, line);
            }

            // Start from where the previous solve of this energy ended, with the
            // newly fixed variables dropped: they are the only difference.
            Eigen::VectorXd reducedGuess;
            const bool warm = cache.maskedSolver.iterativelySolved
                && cache.previousSolution.size() == m_variableCount;
            if (warm) {
                reducedGuess.resize(freeCount);
                for (size_t i = 0; i < m_variableCount; ++i)
                    if (!fixed[i])
                        reducedGuess[cache.lastFreeIndex[i]] = cache.previousSolution[i];
            }

            bool solveSucceeded = false;
            const Eigen::VectorXd freeSol = cache.maskedSolver.solve(reducedRhs, &solveSucceeded,
                warm ? &reducedGuess : nullptr);
            if (!solveSucceeded)
                return false;

            solution->resize(m_variableCount);
            for (size_t i = 0; i < m_variableCount; ++i)
                (*solution)[i] = fixed[i] ? fixedValue[i] : freeSol[cache.lastFreeIndex[i]];
            cache.previousSolution = Eigen::Map<const Eigen::VectorXd>(solution->data(),
                static_cast<Eigen::Index>(m_variableCount));
            m_matrixDirty = false;
            return true;
        } else {
            Eigen::Index freeCount = 0;
            for (Eigen::Index idx : cache.lastFreeIndex) {
                if (idx >= 0)
                    ++freeCount;
            }
            if (0 == freeCount) {
                *solution = fixedValue;
                return true;
            }
            Eigen::VectorXd reducedRhs(freeCount);
            for (size_t i = 0; i < m_variableCount; ++i) {
                if (!fixed[i])
                    reducedRhs[cache.lastFreeIndex[i]] = rhs[static_cast<Eigen::Index>(i)];
            }
            for (Eigen::Index col = 0; col < n; ++col) {
                if (!fixed[static_cast<size_t>(col)])
                    continue;
                const double colVal = fixedValue[static_cast<size_t>(col)];
                for (auto idx = outer[col]; idx < outer[col + 1]; ++idx) {
                    const Eigen::Index row = static_cast<Eigen::Index>(inner[idx]);
                    if (0 == fixed[static_cast<size_t>(row)])
                        reducedRhs[cache.lastFreeIndex[static_cast<size_t>(row)]] -= vals[idx] * colVal;
                }
            }
            // Same mask as last time, so the system is factored and the previous
            // answer maps onto it one to one.
            Eigen::VectorXd reducedGuess;
            const bool warm = cache.maskedSolver.iterativelySolved
                && cache.previousSolution.size() == m_variableCount;
            if (warm) {
                reducedGuess.resize(freeCount);
                for (size_t i = 0; i < m_variableCount; ++i)
                    if (!fixed[i])
                        reducedGuess[cache.lastFreeIndex[i]] = cache.previousSolution[i];
            }
            bool solveSucceeded = false;
            const Eigen::VectorXd freeSol = cache.maskedSolver.solve(reducedRhs, &solveSucceeded,
                warm ? &reducedGuess : nullptr);
            if (!solveSucceeded)
                return false;
            solution->resize(m_variableCount);
            for (size_t i = 0; i < m_variableCount; ++i)
                (*solution)[i] = fixed[i] ? fixedValue[i] : freeSol[cache.lastFreeIndex[i]];
            cache.previousSolution = Eigen::Map<const Eigen::VectorXd>(solution->data(),
                static_cast<Eigen::Index>(m_variableCount));
            return true;
        }
    }

    // A fixed variable becomes an identity row/column: off-diagonals in its row
    // and column are zeroed, its diagonal becomes 1 and its right-hand side is the
    // fixed value.  The sparsity pattern is the unconstrained one, so this is the
    // path that lets analyzePattern() run once for the whole MILS sequence.
    const bool maskChanged = cache.lastFixedMask != fixed;
    if (m_matrixDirty || !cache.maskedPatternReady || maskChanged) {
        if (!cache.maskedPatternReady) {
            // Once the masked system exists every later solve of this energy
            // goes through cache.maskedSolver, so the unconstrained factor is
            // released before the masked one allocates - the two would otherwise
            // set the peak together.  The matrix itself stays: it is the source
            // of the masked values below and can be solved again later.
            cache.maskedNormal = cache.unconstrainedNormal;
            cache.unconstrainedSolver.release();
            cache.maskedSolver.patternAnalyzed = false;
            cache.maskedPatternReady = true;
        } else {
            const Eigen::Index nnz = cache.unconstrainedNormal.nonZeros();
            std::copy(cache.unconstrainedNormal.valuePtr(),
                cache.unconstrainedNormal.valuePtr() + nnz,
                cache.maskedNormal.valuePtr());
        }

        const Eigen::Index n = static_cast<Eigen::Index>(m_variableCount);
        const auto* outer = cache.maskedNormal.outerIndexPtr();
        const auto* inner = cache.maskedNormal.innerIndexPtr();
        double* vals = cache.maskedNormal.valuePtr();
        size_t fixedCount = 0;
        for (Eigen::Index col = 0; col < n; ++col) {
            const bool colFixed = 0 != fixed[static_cast<size_t>(col)];
            const double colVal = colFixed ? fixedValue[static_cast<size_t>(col)] : 0.0;
            if (colFixed)
                ++fixedCount;
            for (auto idx = outer[col]; idx < outer[col + 1]; ++idx) {
                const Eigen::Index row = static_cast<Eigen::Index>(inner[idx]);
                if (row == col) {
                    if (colFixed) {
                        vals[idx] = 1.0;
                        rhs[col] = colVal;
                    }
                    continue;
                }
                const bool rowFixed = 0 != fixed[static_cast<size_t>(row)];
                if (colFixed) {
                    if (!rowFixed)
                        rhs[row] -= vals[idx] * colVal;
                    vals[idx] = 0.0;
                } else if (rowFixed) {
                    vals[idx] = 0.0;
                }
            }
        }
        const bool firstAnalysis = !cache.maskedSolver.patternAnalyzed;
        const auto factorStart = std::chrono::high_resolution_clock::now();
        if (!cache.maskedSolver.factorize(cache.maskedNormal))
            return false;
        cache.lastFixedMask = fixed;
        if (nullptr != getEnvironment("AUTO_REMESH_PROFILE")) {
            char line[200];
            snprintf(line, sizeof(line),
                "[cls-fp] vars=%zu fixed=%zu analyzed=%d factorize=%.1fms\n",
                m_variableCount, fixedCount, firstAnalysis ? 1 : 0,
                std::chrono::duration<double, std::milli>(
                    std::chrono::high_resolution_clock::now() - factorStart)
                    .count());
            Log::write(Log::Debug, line);
        }
    } else {
        const Eigen::Index n = static_cast<Eigen::Index>(m_variableCount);
        const auto* outer = cache.unconstrainedNormal.outerIndexPtr();
        const auto* inner = cache.unconstrainedNormal.innerIndexPtr();
        const double* vals = cache.unconstrainedNormal.valuePtr();
        for (Eigen::Index col = 0; col < n; ++col) {
            const bool colFixed = 0 != fixed[static_cast<size_t>(col)];
            if (!colFixed)
                continue;
            const double colVal = fixedValue[static_cast<size_t>(col)];
            for (auto idx = outer[col]; idx < outer[col + 1]; ++idx) {
                const Eigen::Index row = static_cast<Eigen::Index>(inner[idx]);
                if (row == col)
                    rhs[col] = colVal;
                else if (0 == fixed[static_cast<size_t>(row)])
                    rhs[row] -= vals[idx] * colVal;
            }
        }
    }

    // IC-PCG warm start: the previous answer is a near-solution of this system
    // too (one more batch of variables pinned, those entries overwritten below).
    // The direct backends ignore a guess, so their numerics are untouched.
    Eigen::VectorXd warmStart;
    if (cache.maskedSolver.iterativelySolved && cache.previousSolution.size() == m_variableCount)
        warmStart = cache.previousSolution;

    bool solveSucceeded = false;
    Eigen::VectorXd sol = cache.maskedSolver.solve(rhs, &solveSucceeded,
        warmStart.size() == static_cast<Eigen::Index>(m_variableCount) ? &warmStart : nullptr);
    if (!solveSucceeded && !cache.maskedSolver.factorActive) {
        // No factor held (released, or the pattern branch skipped it): rebuild
        // it from the same masked system rather than failing the island.
        if (!cache.maskedSolver.factorize(cache.maskedNormal))
            return false;
        sol = cache.maskedSolver.solve(rhs, &solveSucceeded,
            warmStart.size() == static_cast<Eigen::Index>(m_variableCount) ? &warmStart : nullptr);
    }
    if (!solveSucceeded)
        return false;

    solution->resize(m_variableCount);
    for (size_t i = 0; i < m_variableCount; ++i)
        (*solution)[i] = fixed[i] ? fixedValue[i] : sol[static_cast<Eigen::Index>(i)];
    cache.previousSolution = Eigen::Map<const Eigen::VectorXd>(solution->data(),
        static_cast<Eigen::Index>(m_variableCount));
    m_matrixDirty = false;
    return true;
}

bool ConstrainedLeastSquares::solve(std::vector<double>* solution)
{
    if (0 == m_variableCount)
        return false;

    if (m_energyStructureDirty) {
        m_cache->hasUnconstrainedCache = false;
        m_cache->maskedPatternReady = false;
        m_cache->patternAnalyzed = false;
        m_cache->factorized = false;
        m_cache->lastFixedMask.clear();
        m_cache->lastFreeIndex.clear();
        // Another energy is another system: the previous answer is no longer a
        // near-solution of it.
        Eigen::VectorXd().swap(m_cache->previousSolution);
        m_energyStructureDirty = false;
        m_matrixDirty = true;
    }

    if (m_constraintEquations.empty()) {
        if (solveUnconstrainedCached(solution))
            return true;
    } else if (m_cache->hasUnconstrainedCache) {
        if (trySolveSingleVariableFixings(solution))
            return true;
    }

    if (m_matrixDirty) {
        m_cache->patternAnalyzed = false;
        m_cache->factorized = false;
        if (!buildSubstitutions())
            return solveWithLagrangeMultipliers(solution);
    }
    return solveReduced(solution);
}

void ConstrainedLeastSquares::startIterative()
{
    // The latched flag is what a solver sets once its matrix has passed the
    // threshold; setting it here has the same effect, and none while the
    // threshold itself is off.
    if (iterativeThreshold() < 0)
        return;
    m_cache->linearSolver.iterativeActive = true;
    m_cache->unconstrainedSolver.iterativeActive = true;
    m_cache->maskedSolver.iterativeActive = true;
}

bool ConstrainedLeastSquares::solvedIteratively() const
{
    return m_cache->linearSolver.iterativelySolved || m_cache->unconstrainedSolver.iterativelySolved
        || m_cache->maskedSolver.iterativelySolved;
}

bool ConstrainedLeastSquares::solveWithLagrangeMultipliers(std::vector<double>* solution) const
{
    const Eigen::Index variableCount = static_cast<Eigen::Index>(m_variableCount);
    const Eigen::Index originalConstraintCount = static_cast<Eigen::Index>(m_constraintEquations.size());

    Eigen::SparseMatrix<double> constraintMatrix(originalConstraintCount, variableCount);
    std::vector<Eigen::Triplet<double>> constraintEntries;
    for (Eigen::Index constraintIndex = 0; constraintIndex < originalConstraintCount; ++constraintIndex) {
        for (const auto& [varIndex, coeff] : m_constraintEquations[static_cast<size_t>(constraintIndex)].coefficients) {
            if (varIndex >= m_variableCount)
                return false;
            constraintEntries.emplace_back(constraintIndex, static_cast<Eigen::Index>(varIndex), coeff);
        }
    }
    constraintMatrix.setFromTriplets(constraintEntries.begin(), constraintEntries.end());
    Eigen::SparseQR<Eigen::SparseMatrix<double>, Eigen::COLAMDOrdering<int>> constraintQR;
    constraintQR.compute(constraintMatrix.transpose());
    if (constraintQR.info() != Eigen::Success)
        return false;
    const Eigen::Index independentConstraintCount = constraintQR.rank();
    std::vector<Eigen::Index> selectedConstraints;
    selectedConstraints.reserve(static_cast<size_t>(independentConstraintCount));
    const auto permutation = constraintQR.colsPermutation().indices();
    for (Eigen::Index i = 0; i < independentConstraintCount; ++i)
        selectedConstraints.push_back(permutation[i]);

    Eigen::SparseMatrix<double> normal(variableCount + independentConstraintCount, variableCount + independentConstraintCount);
    std::vector<Eigen::Triplet<double>> entries;
    Eigen::VectorXd rightHandSide = Eigen::VectorXd::Zero(variableCount + independentConstraintCount);
    double diagonalSum = 0.0;
    for (const LinearEquation& equation : m_energyEquations) {
        const CoefficientSpan coefficients = energyRow(equation);
        for (const auto& [varIndex, coeff] : coefficients) {
            if (varIndex >= m_variableCount)
                return false;
            rightHandSide[static_cast<Eigen::Index>(varIndex)] += equation.weight * coeff * equation.rightHandSide;
            for (const auto& [otherVarIndex, otherCoeff] : coefficients) {
                if (otherVarIndex >= m_variableCount)
                    return false;
                const double entry = equation.weight * coeff * otherCoeff;
                if (varIndex == otherVarIndex)
                    diagonalSum += entry;
                entries.emplace_back(static_cast<Eigen::Index>(varIndex), static_cast<Eigen::Index>(otherVarIndex),
                    entry);
            }
        }
    }
    for (Eigen::Index constraintIndex = 0; constraintIndex < independentConstraintCount; ++constraintIndex) {
        const ConstraintEquation& equation = m_constraintEquations[static_cast<size_t>(selectedConstraints[constraintIndex])];
        rightHandSide[variableCount + constraintIndex] = equation.rightHandSide;
        for (const auto& [varIndex, coeff] : equation.coefficients) {
            entries.emplace_back(static_cast<Eigen::Index>(varIndex), variableCount + constraintIndex, coeff);
            entries.emplace_back(variableCount + constraintIndex, static_cast<Eigen::Index>(varIndex), coeff);
        }
    }
    const double meanDiagonal = variableCount > 0 ? diagonalSum / (double)variableCount : 0.0;
    const double ridge = meanDiagonal > 0.0 ? relativeRidge * meanDiagonal : relativeRidge;
    for (Eigen::Index i = 0; i < variableCount; ++i)
        entries.emplace_back(i, i, ridge);
    normal.setFromTriplets(entries.begin(), entries.end());
    Eigen::SparseLU<Eigen::SparseMatrix<double>> solver;
    solver.compute(normal);
    if (solver.info() != Eigen::Success)
        return false;
    const Eigen::VectorXd solutionVector = solver.solve(rightHandSide);
    if (solver.info() != Eigen::Success || !solutionVector.allFinite())
        return false;
    solution->resize(m_variableCount);
    for (size_t i = 0; i < m_variableCount; ++i)
        (*solution)[i] = solutionVector[static_cast<Eigen::Index>(i)];
    return true;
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
