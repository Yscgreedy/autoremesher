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

// remesh(): input validation, the stage sequence, and the timing snapshot the
// phase report is built from.  The stages themselves (analyze, split, island
// contexts, resample, parameterize/extract, merge) live in autoremesher_stages.cpp,
// and the preparation passes (edge length, voxel size, area, decimation,
// resampling, progress plumbing) in autoremesher_prepare.cpp.

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/IsotropicRemesher>
#include <AutoRemesher/MeshSeparator>
#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/Parameterizer>
#include <AutoRemesher/QuadExtractor>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/UvTransfer>
#include <AutoRemesher/UvUnwrap>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <core/base/environment.h>
#include <core/base/logging.h>
#include <core/contract/extractionoptions.h>
#include <core/geom/subdivision.h>
#include <core/pipeline/autoremesher_impl.h>
#include <core/pipeline/autoremesher_internal.h>
#include <core/pipeline/autoremesher_stages.h>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <queue>
#include <sstream>
// Qt defines `emit` as a macro, which collides with TBB profiling.h's `void emit()`.
// macOS `<mach/mach.h>` also defines `emit`. Undefine before including TBB headers.
#if defined(__APPLE__) || defined(emit)
#undef emit
#endif

#include <cfloat>
#include <meshoptimizer.h>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/parallel_sort.h>
#if defined(_WIN32)
#include <windows.h>
#endif
#include <unordered_map>
#include <unordered_set>

namespace AutoRemesher {

ExtractionOptions AutoRemesher::buildExtractionOptions(double voxelSize,
    double sharpEdgeDegrees) const
{
    double positionTolerance = 0.0;
    // Derived rather than copied.  A relative weld step only means something once
    // there is a voxel size to be relative to; sealing loops is only correct when
    // the input had no boundary of its own, because then a hole is what the
    // extraction failed to cover rather than the shape.
    if (m_impl->coreConfig.relativePositionTolerance) {
        if (voxelSize > 0.0) {
            positionTolerance = voxelSize * 1e-3;
        } else {
            Log::write(Log::Normal,
                "buildExtractionOptions: relativePositionTolerance requested with voxelSize <= 0; falling back to 1e-5\n");
        }
    }
    if (m_impl->coreConfig.sealClosedInputHoles && !m_impl->runtime.inputAnalyzed) {
        Log::write(Log::Normal,
            "buildExtractionOptions: sealClosedInputHoles evaluated before analyzeInput(); inputStats may be stale\n");
    }
    const bool sealClosedInputHoles = m_impl->coreConfig.sealClosedInputHoles
        && !m_impl->runtime.preMirrorApplied
        && (0 == m_impl->result.inputStats.boundaryEdges
            || (0 == m_impl->result.inputStats.boundaryLoops && m_impl->result.inputStats.boundaryEdges <= 8))
        && m_impl->result.inputStats.components >= 1;
    // Copied straight across: the extractor's defaults are the same table, so a
    // false here means "off" on both sides instead of "leave the other side alone".
    return ExtractionOptions {
        .positionTolerance = positionTolerance,
        .islandAreaFraction = m_impl->coreConfig.islandAreaFraction,
        .weldPatches = m_impl->coreConfig.weldPatches,
        .gradedHoleFilling = m_impl->coreConfig.gradedHoleFilling,
        .projectedHoleCaps = m_impl->coreConfig.projectedHoleCaps,
        .sealClosedInputHoles = sealClosedInputHoles,
        .localRemesh = m_impl->coreConfig.localRemesh,
        .cleanDegenerate = m_impl->coreConfig.cleanDegenerate,
        .maximumAspect = m_impl->coreConfig.maximumAspect,
        .sharpEdgeDegrees = sharpEdgeDegrees,
    };
}

bool AutoRemesher::remesh()
{
    // Validate inputs before any sizing math. In particular a zero target
    // triangle count would divide by zero in initializeVoxelSize().
    const char* invalidInputReason = nullptr;
    if (m_impl->input.vertices.empty())
        invalidInputReason = "input mesh has no vertices";
    else if (m_impl->input.triangles.empty())
        invalidInputReason = "input mesh has no triangles";
    else if (0 == m_impl->coreConfig.targetTriangleCount)
        invalidInputReason = "target triangle count must be greater than zero";
    if (nullptr != invalidInputReason) {
        m_impl->result.lastError = invalidInputReason;
        Log::write(Log::Normal, std::string("Invalid remesh input: ") + invalidInputReason + "\n");
        if (nullptr != m_impl->coreConfig.progressHandler)
            m_impl->coreConfig.progressHandler(m_impl->coreConfig.tag, 1.0, invalidInputReason);
        return false;
    }

    detail::RemeshRun run;
    run.start = detail::RemeshRun::Clock::now();
    // Legacy [param] preview snapshots are off unless the caller opted in with
    // setCaptureDebugSnapshots(true).  Read once: the value decides whether the
    // island scratch buffers exist at all, both in the isotropic phase and in
    // the parameterize/extract phase.
    run.captureSnapshots = m_impl->coreConfig.captureDebugSnapshots;

    // runInputCleanup() + analyzeInput(), then the voxel sizing stopwatch.
    analyzeStage(run);

    struct PreMirrorGuard {
        AutoRemesher* owner = nullptr;
        detail::PreMirrorSnapshot snapshot;
        void restore()
        {
            if (nullptr != owner)
                owner->restorePreMirror(&snapshot);
        }
        ~PreMirrorGuard() { restore(); }
    } preMirrorGuard { this, detail::PreMirrorSnapshot {} };
    preparePreMirror(&preMirrorGuard.snapshot);
    run.preMirrorSnapshot = &preMirrorGuard.snapshot;

    const double clampedEfficiency = clampBudgetEfficiency(m_impl->coreConfig.budgetCalibration.efficiency);
    run.budgetEfficiencyClamped = !(m_impl->coreConfig.budgetCalibration.efficiency == clampedEfficiency) ? 1 : 0;

    // Split into islands -> build island contexts -> upsample and resample.
    if (!splitIslandsStage(run))
        return false;
    buildIslandContextsStage(run);
    resampleStage(run);
    run.isotropicEnd = detail::RemeshRun::Clock::now();

    // Island quad targets -> parameterize and extract -> merge islands.
    parameterizeStage(run);
    mergeStage(run);

    const auto elapsedUs = [](const std::chrono::high_resolution_clock::time_point& from,
                               const std::chrono::high_resolution_clock::time_point& to) {
        return std::chrono::duration_cast<std::chrono::microseconds>(to - from).count();
    };
    const long long t_voxelUs = elapsedUs(run.voxelStart, run.voxelEnd);
    const long long t_splitUs = elapsedUs(run.splitStart, run.afterSplit);
    const long long t_buildUs = elapsedUs(run.afterSplit, run.buildEnd);
    const long long t_isotropicWallUs = elapsedUs(run.buildEnd, run.isotropicEnd);
    const long long t_parameterizeWallUs = elapsedUs(run.isotropicEnd, run.parallelEnd);
    const long long t_parallelWallUs = elapsedUs(run.buildEnd, run.parallelEnd);
    const long long t_mergeUs = elapsedUs(run.parallelEnd, run.mergeEnd);
    const long long t_totalUs = elapsedUs(run.start, run.mergeEnd);
    const long long t_analyzeUs = (long long)(m_impl->runtime.inputAnalysisMilliseconds * 1000.0);

    const long long t_decimateUs = run.decimationStats.timeUs.load();
    const long long t_adaptiveFieldUs = run.adaptiveFieldTime.load();
    const size_t decimatedIslands = run.decimationStats.islandsDecimated.load();

    detail::RemeshTimingSnapshot timing;
    timing.islandCount = run.islandContexes.size();
    timing.analyzeUs = t_analyzeUs;
    timing.voxelUs = t_voxelUs;
    timing.splitUs = t_splitUs;
    timing.buildUs = t_buildUs;
    timing.isotropicWallUs = t_isotropicWallUs;
    timing.parameterizeWallUs = t_parameterizeWallUs;
    timing.parallelWallUs = t_parallelWallUs;
    timing.mergeUs = t_mergeUs;
    timing.totalUs = t_totalUs;
    timing.decimateUs = t_decimateUs;
    timing.adaptiveFieldUs = t_adaptiveFieldUs;
    timing.decimatedIslands = decimatedIslands;
    timing.islandsConsidered = run.decimationStats.islandsConsidered.load();
    timing.trianglesBefore = run.decimationStats.trianglesBefore.load();
    timing.trianglesAfter = run.decimationStats.trianglesAfter.load();
    timing.resampleTimeUs = run.resampleTime.load();
    timing.parameterizeTimeUs = run.parameterizeTimeAccumulated.load();
    timing.extractTimeUs = run.extractTimeAccumulated.load();
    timing.parallelCpuStartUs = run.parallelCpuStartUs;
    timing.parallelCpuEndUs = run.parallelCpuEndUs;
    buildPhaseReport(timing);

#if AUTO_REMESHER_DEBUG
    Log::write(Log::Debug, "Remesh done\n");
#endif

    if (nullptr != m_impl->coreConfig.progressHandler)
        m_impl->coreConfig.progressHandler(m_impl->coreConfig.tag, 1.0, "Done");

    return true;
}

void AutoRemesher::analyzeInput()
{
    if (m_impl->runtime.inputAnalyzed)
        return;
    if (hasValidSharedPreprocess() && m_impl->input.sharedPreprocess->inputStats.faces == m_impl->input.triangles.size()) {
        m_impl->result.inputStats = m_impl->input.sharedPreprocess->inputStats;
        m_impl->runtime.inputAnalysisMilliseconds = 0.0;
        m_impl->runtime.inputAnalyzed = true;
        return;
    }
    const auto start = std::chrono::high_resolution_clock::now();
    m_impl->result.inputStats = analyzeTopology(m_impl->input.vertices, m_impl->input.triangles);
    const auto end = std::chrono::high_resolution_clock::now();
    m_impl->runtime.inputAnalysisMilliseconds = (double)std::chrono::duration_cast<std::chrono::microseconds>(end - start).count() / 1000.0;
    m_impl->runtime.inputAnalyzed = true;
}

}
