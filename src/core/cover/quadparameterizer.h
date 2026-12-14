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
#ifndef AUTO_REMESHER_QUAD_PARAMETERIZER_H
#define AUTO_REMESHER_QUAD_PARAMETERIZER_H

#include <AutoRemesher/FeaturePolicy>
#include <AutoRemesher/Progress>
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <core/contract/budgetcalibration.h>
#include <cstddef>
#include <vector>

namespace AutoRemesher {

class FeatureGraph;

class QuadParameterizer {
public:
    struct Result {
        std::vector<std::vector<Vector2>> triangleUvs;
        std::vector<Vector3> field;
        std::vector<int> cornerRotations;
        std::vector<size_t> singularVertices;
        // Chart id per triangle: two triangles share a chart when their cover UVs
        // agree on the edge they share.  Across a seam the values differ by whole
        // cover cells, so this is the solver's own answer to "where are the cuts",
        // instead of something a downstream consumer has to guess from the UVs.
        std::vector<int> triangleCharts;
    };

    // One cover solve of the budget search.  Scale drives the MILS rounding as
    // well as the continuous energy, so the UV area answers it in steps instead
    // of following 1/s^2; a single sample therefore says nothing about which way
    // to move, and every sample is kept for the caller to inspect.
    struct CoverBudgetAttempt {
        double scale = 0.0;
        double uvArea = 0.0;
        double boundaryLoss = 0.0;
        double predicted = 0.0;
        double error = 0.0;
        bool used = false;
    };

    struct CoverBudgetReport {
        std::vector<CoverBudgetAttempt> attempts;
        double extractionEfficiency = 1.0;
        // Echo of the calibration the caller supplied, so the report can say
        // whether the efficiency above came from the caller, from a measurement
        // or from the historical default.
        double tolerancePct = 5.0;
        CalibrationSource calibrationSource = CalibrationSource::Default;
        double baseScale = 0.0;
        bool diverged = false;
        bool clamped = false;
        // #220 stage 1: the injectivity polish (allowed? converged? what did it
        // leave folded?) and the post-rounding seam consistency.  Both are
        // measurement: no branch in the solve reads them back.
        BarrierPolishDiagnostics polish;
        SeamDifferentialDiagnostics seam;
        size_t targetQuads = 0;
        // The cap the loop applied, and what the caller asked for.  The loop spends
        // at most 4 solves (one costs ~1.8 s and more buys samples, not convergence),
        // so --cover-attempts 8 used to do 4 with nothing saying so.
        int attemptsRequested = 0;
        int attemptsAllowed = 0;
    };

    // How much of the cover's UV area survives extraction is model dependent, so
    // the constant is a calibration knob rather than a property of the algorithm.
    void setExtractionEfficiency(double efficiency);
    double extractionEfficiency() const { return m_extractionEfficiency; }

    void setTargetQuadCount(size_t targetQuads) { m_targetQuadCount = targetQuads; }

    size_t targetQuadCount() const { return m_targetQuadCount; }

    // Result of the last solve run through this instance, empty when the budget
    // path was not taken (targetQuadCount == 0).
    const CoverBudgetReport& budgetReport() const { return m_budgetReport; }

    // Everything one cover solve needs, named instead of positional.  The old
    // seventeen-parameter form below is kept as a forwarder so existing callers
    // keep compiling; this is the entry point new code should use, because the
    // knobs are optional fields rather than trailing defaults and a designated
    // initialiser cannot silently land in the wrong slot:
    //
    //   QuadParameterizer::parameterize(ParameterizeRequest{
    //       .vertices = &vertices, .triangles = &triangles,
    //       .scaling = scaling, .hardEdgeDegrees = 30.0,
    //       .result = &cover, .targetQuadCount = 2000 });
    struct ParameterizeRequest {
        // The surface to parameterize: positions, and triangles as vertex indices.
        const std::vector<Vector3>* vertices = nullptr;
        const std::vector<std::vector<size_t>>* triangles = nullptr;
        // Optional guiding field, one vector per face.  Absent means the solver
        // smooths its own cross field from the surface, which is the normal path.
        const std::vector<Vector3>* guidance = nullptr;
        // Copies per unit edge length: the legacy cover scale is scaling x average
        // edge length.
        double scaling = 0.0;
        // Faces whose dihedral angle exceeds this are treated as hard edges and
        // keep their field instead of being smoothed across.
        double hardEdgeDegrees = 0.0;
        // #230: preset-selected feature policy.  hardEdgeDegrees only decides
        // which edges are features; the policy decides whether the cover relaxes
        // its interior alignment as a hard-surface run.
        FeaturePolicy featurePolicy = FeaturePolicy::Organic;
        // The solved field, corner rotations, UVs and charts are written here.
        Result* result = nullptr;
        // Optional per-face symmetric scale, and the directional pair when the
        // anisotropy field is active (both are required together to take effect).
        const std::vector<double>* faceScaling = nullptr;
        const std::vector<double>* faceScalingU = nullptr;
        const std::vector<double>* faceScalingV = nullptr;
        // 0 keeps the legacy scale (scaling x average edge length); a positive
        // value solves the cover scale so the surface area divided by the quad
        // footprint matches this budget.
        size_t targetQuadCount = 0;
        // Reports 0..1 across the quad cover solve, which is the single longest
        // step of the whole pipeline and would otherwise be one silent block.
        const ProgressHandler* progressHandler = nullptr;
        // Filled with the samples the budget search took, which one was kept and
        // why it stopped; untouched on the legacy path.
        CoverBudgetReport* budgetReport = nullptr;
        // Where the "how much UV area survives extraction" number comes from.
        // A plain double still converts here (see BudgetCalibration), so the
        // historical call sites keep compiling unchanged.
        BudgetCalibration calibration;
        // 0 keeps the budget loop's own policy; 1 spends a single cover solve per
        // island, which is the speed switch a caller picks when it would rather
        // have the wall clock than the last few percent of count accuracy.
        int maximumCoverAttempts = 0;
        // 0 regularizes both scale unknowns, 1 pins the across-scale one and turns
        // the 3F curl system into 2F (measured 3x faster on the shoe, see
        // applyCurlCorrection for what it costs in worst-case deviation).
        int curlMode = 0;
        // Per-face material slots, applied to the internal SurfaceMesh so the
        // solver can keep field values consistent across material borders.
        const std::vector<int>* faceMaterialIds = nullptr;
        // Reserved: the solver currently reads the creases from the mesh itself.
        const FeatureGraph* featureGraph = nullptr;
    };

    // Main entry: one request in, one bool out, nothing positional to swap.
    static bool parameterize(const ParameterizeRequest& request);

    // Legacy positional form, kept for source compatibility with out-of-tree
    // callers.  It only fills a ParameterizeRequest and forwards.
    static bool parameterize(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles,
        const std::vector<Vector3>* guidance, double scaling,
        double hardEdgeDegrees, Result* result,
        const std::vector<double>* faceScaling = nullptr,
        const std::vector<double>* faceScalingU = nullptr,
        const std::vector<double>* faceScalingV = nullptr,
        size_t targetQuadCount = 0,
        const ProgressHandler* progressHandler = nullptr,
        CoverBudgetReport* budgetReport = nullptr,
        const BudgetCalibration& calibration = BudgetCalibration(),
        int maximumCoverAttempts = 0,
        int curlMode = 0,
        const std::vector<int>* faceMaterialIds = nullptr,
        const FeatureGraph* featureGraph = nullptr);

    // Instance form of the solve, with the budget knobs and the trace kept on the
    // object.  Named apart because the static form above has to keep its exact
    // signature for callers that never instantiate this class.
    bool parameterizeWithBudget(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles,
        const std::vector<Vector3>* guidance, double scaling,
        double hardEdgeDegrees, Result* result,
        const std::vector<double>* faceScaling = nullptr,
        const std::vector<double>* faceScalingU = nullptr,
        const std::vector<double>* faceScalingV = nullptr,
        const ProgressHandler* progressHandler = nullptr);

private:
    double m_extractionEfficiency = 1.0;
    size_t m_targetQuadCount = 0;
    CoverBudgetReport m_budgetReport;
};

}
#endif
