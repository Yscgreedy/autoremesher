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
// Sparse symmetric-positive-definite normal-equation solver backends shared by
// ConstrainedLeastSquares (SimplicialLDLT, Intel oneMKL PARDISO, Apple
// Accelerate LLT, and incomplete-Cholesky PCG).
#ifndef AUTO_REMESHER_NORMAL_SOLVER_BACKEND_H
#define AUTO_REMESHER_NORMAL_SOLVER_BACKEND_H

#include <Eigen/IterativeLinearSolvers>
#include <Eigen/Sparse>
#include <Eigen/SparseCholesky>
#if AUTO_REMESHER_USE_MKL
#include <Eigen/PardisoSupport>
#endif
#if AUTO_REMESHER_USE_ACCELERATE
#include <Eigen/AccelerateSupport>
#endif

namespace AutoRemesher {

enum class PcgDirectFallback { Default,
    Bounded };

struct FactorizedNormalSolver {
#if AUTO_REMESHER_USE_MKL
    // Intel oneMKL PARDISO: supernodal LL^T with METIS ordering (Eigen sets
    // iparm[1] = 2) and MKL's thread pool.  The normal matrix keeps only its
    // lower triangle, so PardisoLLT is explicitly instantiated with Lower.
    Eigen::PardisoLLT<Eigen::SparseMatrix<double>, Eigen::Lower> pardisoSolver;
    bool pardisoActive = true;
    bool pardisoFactored = false;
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
    bool factorActive = false;

    Eigen::ConjugateGradient<Eigen::SparseMatrix<double>, Eigen::Lower,
        Eigen::IncompleteCholesky<double>>
        iterativeSolver;
    bool iterativeActive = false;
    bool iterativelySolved = false;
    bool forceDirect = false;

    void resetIterative();
    void release();
    bool factorize(const Eigen::SparseMatrix<double>& matrix,
        PcgDirectFallback fallback = PcgDirectFallback::Default);
    bool retryBoundedDirect(const Eigen::SparseMatrix<double>& matrix);
    Eigen::VectorXd solve(const Eigen::VectorXd& rightHandSide, bool* succeeded,
        const Eigen::VectorXd* guess = nullptr) const;
};

} // namespace AutoRemesher

#endif // AUTO_REMESHER_NORMAL_SOLVER_BACKEND_H
