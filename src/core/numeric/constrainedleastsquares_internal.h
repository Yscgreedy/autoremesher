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
// Numeric helpers for ConstrainedLeastSquares that carry no state of their own:
// the ridge regularizer and the symmetry pruning applied to a normal matrix.
// They live here rather than in the translation unit because that unit sits at
// the 1500-line file budget R8 sets, and these two are touched independently.
#ifndef AUTO_REMESHER_CONSTRAINED_LEAST_SQUARES_INTERNAL_H
#define AUTO_REMESHER_CONSTRAINED_LEAST_SQUARES_INTERNAL_H

#include <core/base/environment.h>

#include <Eigen/Sparse>

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace AutoRemesher::numeric_detail {

// The regularizer nudges a rank-deficient normal matrix back to something
// factorizable, so it only has meaning relative to that matrix.  Callers
// weight their energies in whatever units they measure -- the quad cover
// weights each corner equation by the area of one quad, for instance -- so
// an absolute ridge is negligible on one model and dominant on another that
// is a hundred times smaller in world units.  It is applied as a fraction of
// the mean diagonal instead, which keeps a solve's outcome independent of
// the units the input mesh happens to be modelled in.
inline constexpr double relativeRidge = 1e-10;

inline double ridgeFor(const Eigen::SparseMatrix<double>& normalMatrix)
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
inline void addRidgeInPlace(Eigen::SparseMatrix<double>& normalMatrix)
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

// The normal matrix is self-adjoint, and every solver backend reads one
// triangle of it: SimplicialLDLT and the conjugate gradient default to Lower,
// AccelerateLLT is instantiated with Lower, and PardisoLLT is declared with
// Lower in normalsolverbackend.h.  Keeping both triangles stored the
// matrix twice, and the masked copy the rounding path keeps beside it stored
// it four times.  The product A^T A still arrives full, so this drops the
// upper half in place: prune() compacts each column into its own segment, so
// the slot being written never sits ahead of the one being read, and no copy
// of the matrix is made to do it.
struct KeepLowerTriangle {
    bool operator()(Eigen::Index row, Eigen::Index column, double) const
    {
        return row >= column;
    }
};

inline void pruneToLowerTriangle(Eigen::SparseMatrix<double>* normalMatrix)
{
    normalMatrix->makeCompressed();
    normalMatrix->prune(KeepLowerTriangle());
}

// Where the iterative path takes over, in non-zeros of the normal matrix.  The
// default is the tuned value below; AR_SOLVER_PCG_THRESHOLD overrides it with a
// non-negative size, -1 or "off" keeps every system direct, and
// AR_SOLVER_PCG_ALWAYS=1 enables it at every size.  AR_SOLVER_PCG_TOLERANCE and
// AR_SOLVER_PCG_ITERATIONS tune the iterative solve itself; the defaults are
// 1e-10 and 5000 iterations.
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
//
// The count is read off the normal matrix as stored, and that is one triangle:
// the same matrix that reported 2,500,000 non-zeros when both halves were kept
// reports about half that plus its diagonal.  The number is halved here so the
// systems that crossed over before still cross over, and the threshold keeps
// meaning "this much of the normal matrix", not "this much of two copies of
// it".  AR_SOLVER_PCG_THRESHOLD is read in the same units.
inline constexpr Eigen::Index defaultIterativeThresholdNnz = 1250000;

inline Eigen::Index iterativeThreshold()
{
    static const Eigen::Index threshold = [] {
        if (environmentPresent(EnvironmentVariable::SolverPcgAlways))
            return static_cast<Eigen::Index>(0);
        const char* configured = getEnvironment(EnvironmentVariable::SolverPcgThreshold);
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
    const char* configured = getEnvironment(EnvironmentVariable::SolverPcgTolerance);
    if (nullptr != configured && *configured != '\0') {
        const double parsed = atof(configured);
        if (parsed > 0.0)
            return parsed;
    }
    return 1e-10;
}

inline int iterativeMaxIterations()
{
    const char* configured = getEnvironment(EnvironmentVariable::SolverPcgIterations);
    if (nullptr != configured && *configured != '\0') {
        const int parsed = atoi(configured);
        if (parsed > 0)
            return parsed;
    }
    return 5000;
}

} // namespace AutoRemesher::numeric_detail

#endif // AUTO_REMESHER_CONSTRAINED_LEAST_SQUARES_INTERNAL_H
