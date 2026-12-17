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
#ifndef AUTO_REMESHER_MIXED_INTEGER_LEAST_SQUARES_H
#define AUTO_REMESHER_MIXED_INTEGER_LEAST_SQUARES_H

#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

namespace AutoRemesher {

class ConstrainedLeastSquares;

class MixedIntegerLeastSquares {
public:
    explicit MixedIntegerLeastSquares(size_t variableCount);
    ~MixedIntegerLeastSquares();
    void setVariablePeriod(size_t variable, int period);
    void addConstraint(const std::vector<std::pair<size_t, double>>& coefficients);
    void addConstraint(size_t firstVariable, double firstCoefficient);
    void addConstraint(size_t firstVariable, double firstCoefficient,
        size_t secondVariable, double secondCoefficient);
    void addConstraint(size_t firstVariable, double firstCoefficient,
        size_t secondVariable, double secondCoefficient,
        size_t thirdVariable, double thirdCoefficient);
    void finalizeConstraints();
    // Inspect after solving. A representation limit does not imply infeasibility.
    enum class PeriodReductionStatus {
        Supported,
        Recovered,
        InvalidSolution,
        SolverFailed,
        PeriodOverflow,
        UnsupportedCoefficients,
        InexactKernel,
        InvalidInput, // nonfinite or unsafe to aggregate/rescale
    };
    PeriodReductionStatus periodReductionStatus() const;

    void beginConstraint();
    void addConstraintCoefficient(size_t variable, double coefficient);
    bool endConstraint();
    void endPass(size_t pass);

    void clearEnergy();
    void addEnergy(const std::vector<std::pair<size_t, double>>& coefficients,
        double rhs, double weight = 1.0, size_t group = 0);
    void addEnergy(size_t firstVariable, double firstCoefficient,
        size_t secondVariable, double secondCoefficient, double rhs, double weight = 1.0,
        size_t group = 0);
    struct IntegerSnapshot {
        std::vector<double> values;
        std::vector<bool> fixed;
        bool periodBasis = false;
        bool valid() const { return !values.empty() && values.size() == fixed.size(); }
    };

    void resetWithEnergyScale(double rhsScale);
    void resetWithGroupWeightsAndScale(const std::vector<double>* groupWeights, double rhsScale);
    IntegerSnapshot captureSnapshot() const;
    bool restoreSnapshot(const IntegerSnapshot& snapshot, double rhsScale);
    // #220: one polish call's answer is a strong four-state enum rather than a
    // bool.  The state says whether a system was solved; the details carry the two
    // measurements the cover reports (whether the weights already matched, and how
    // many integer jumps were still free) without teaching numeric the contract
    // layer's report names.
    enum class PolishStatus {
        Skipped = 0, // no system was solved (precondition or weights unchanged)
        SolveFailed = 1, // the solver failed or returned non-finite values
        NotConverged = 2, // the integer set still had free jumps
        Converged = 3, // solved with every integer jump fixed
    };
    struct PolishingDetails {
        // The group weights already matched, so no system was rebuilt.
        bool weightsUnchanged = false;
        // Integer variables still free; 0 when the set was complete or the polish
        // never looked.
        size_t unfixedIntegerJumps = 0;
    };
    PolishStatus polishFixedWithGroupWeights(const std::vector<double>& groupWeights,
        bool releaseReducedEnergy = true, PolishingDetails* details = nullptr);
    // Counts free kernel jumps, not the validity of the reconstructed solution.
    size_t unfixedIntegerJumps() const;
    void releaseReducedEnergy();

    bool solveIteration();
    bool converged() const;
    // Checks only the current free continuous coordinates, not integer optimality.
    bool hasStationaryFreeCoordinates(double relativeTolerance) const;
    double value(size_t originalVariable) const;
    size_t kernelSize() const;
    size_t integerKernelVariableCount() const;
    size_t originalIntegerVariableCount() const;

private:
    struct Coeff {
        size_t index;
        double a;
    };
    // A row is a run of coefficients in one of the stores below, never a block
    // of its own: a cover solve holds about 1.8 million rows, and at that count
    // the heap block and its rounding to an allocator size class cost more than
    // the two numbers the row actually carries.
    struct RowView {
        const Coeff* entries = nullptr;
        size_t count = 0;

        bool empty() const { return 0 == count; }
        size_t size() const { return count; }
        const Coeff& operator[](size_t index) const { return entries[index]; }
        const Coeff* begin() const { return entries; }
        const Coeff* end() const { return entries + count; }
    };
    struct Row {
        RowView coefficients;
        double rhs = 0.0;
        double weight = 0.0;
        size_t group = 0;
    };
    struct RowMatrix {
        std::vector<RowView> rows;
    };
    struct SparseMatrix {
        std::vector<std::vector<Coeff>> rows;
    };
    // Chunked, append-only backing store.  A row never spans two chunks, so a
    // row stays one contiguous run; one doubling array would hold its old and
    // its new copy at once, and that copy is a taller spike than the flat layout
    // saves.
    struct CoefficientStore;

    static bool normalize(std::vector<Coeff>* row, double tolerance);
    static bool normalizeConstraint(std::vector<Coeff>* row);
    static void add(std::vector<Coeff>* row, size_t index, double a);
    void axpy(std::vector<Coeff>* row, RowView source, double factor);
    std::vector<Coeff> multiply(const std::vector<Coeff>& row,
        const SparseMatrix& matrix) const;
    void line(size_t originalVariable, std::vector<Coeff>* out) const;
    RowView kernelLine(size_t originalVariable) const;
    void buildKernel();
    std::vector<Coeff> throughM0(const std::vector<Coeff>& row) const;
    std::vector<Coeff> throughM1(const std::vector<Coeff>& row) const;
    bool processConstraint(const std::vector<Coeff>& row);
    void recordConstraint();
    const std::vector<Coeff>& recordedConstraint(size_t index) const;
    void finalizeM0();
    void finalizeM1();
    void finalizeM2();
    void applyColumnDifference(size_t source, const std::vector<Coeff>& difference);
    void preparePeriodRetry();
    void rememberRetryWeights(const std::vector<double>& weights);
    bool satisfiesOriginalSystem(const std::vector<double>& values) const;
    bool reducePeriodicRow(std::vector<Coeff>& row, size_t& pivot);
    void applyRemoveColumn(const std::vector<Coeff>& row, size_t remove);

    size_t m_size;
    size_t m_pass;
    size_t m_kernelSize;
    std::vector<size_t> m_m0;
    std::vector<Coeff> m_m1;
    SparseMatrix m_m2, m_m2t;
    std::vector<int> m_period;
    std::vector<int> m_initialPeriod;
    std::vector<Coeff> m_pendingConstraint;
    std::vector<Coeff> m_constraintData;
    std::vector<std::pair<size_t, size_t>> m_constraintRanges;
    std::vector<Coeff> m_constraintScratch;
    std::vector<size_t> m_singleTermConstraints;
    std::vector<size_t> m_multiTermConstraints;
    mutable std::vector<Coeff> m_rowScratch;
    // The one growable row the callers build into; it is appended to a store and
    // reused, so the only heap block per row is this single buffer.
    std::vector<Coeff> m_rowBuild;
    std::unique_ptr<CoefficientStore> m_energyStore;
    std::unique_ptr<CoefficientStore> m_reducedEnergyStore;
    std::unique_ptr<CoefficientStore> m_kernelStore;
    std::vector<Row> m_energy;
    std::vector<Row> m_reducedEnergy;
    std::vector<double> m_baseReducedRhs;
    std::vector<double> m_baseReducedWeight;
    std::vector<double> m_values;
    std::vector<bool> m_fixed;

    RowMatrix m_kernel;
    bool m_kernelBuilt = false;
    bool m_periodBasis = false;
    bool m_needsRetry = false;
    bool m_usingRetry = false;
    bool m_validated = false;
    double m_retryScale = 1;
    std::vector<double> m_retryWeights;
    std::unique_ptr<MixedIntegerLeastSquares> m_retry;
    PeriodReductionStatus m_periodReductionStatus = PeriodReductionStatus::Supported;

    mutable std::vector<double> m_scatter;
    mutable std::vector<size_t> m_touched;
    mutable std::vector<Coeff> m_merged;

    std::unique_ptr<ConstrainedLeastSquares> m_system;
    // Set once a system of this energy has taken the iterative path.  Every
    // later system built from it - the next cover attempt, the polish - starts
    // on that path too, instead of being measured against the threshold again
    // and falling back to a direct factorization for being a little smaller.
    bool m_iterativeMode = false;
};
}
#endif
