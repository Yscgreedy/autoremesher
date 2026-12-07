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

// The state of one remesh() call, and the stages that fill it in.
//
// remesh() used to be a single 801 line function: it validated, sized the voxels,
// split the islands, built their contexts, ran the isotropic pass, ran the cover
// and extraction pass, merged everything and wrote the phase report, with the
// island-level worker classes declared in the middle of that body.  Each of those
// steps is now its own private function, named after the phase the report already
// prints for it, and RemeshRun is what one call carries from one stage to the next.
//
// The split is structural only: the stages run in the same order, take their
// timestamps at the same boundaries, pull the progress handler at the same points
// with the same values and status strings, and return false from the same places.
#ifndef AUTO_REMESHER_PIPELINE_STAGES_H
#define AUTO_REMESHER_PIPELINE_STAGES_H

#include <AutoRemesher/MeshSeparator>
#include <atomic>
#include <chrono>
#include <core/pipeline/autoremesher_impl.h>
#include <core/pipeline/autoremesher_internal.h>
#include <cstddef>
#include <vector>

namespace AutoRemesher::detail {

// One run's worth of intermediate state.  It lives on remesh()'s stack rather
// than in Impl because none of it outlives the call, and the stages take it by
// reference instead of the pipeline hiding it in members: a stage can only touch
// what it is handed.
struct RemeshRun {
    using Clock = std::chrono::high_resolution_clock;

    // Both read once, in analyzeStage(), because they decide buffer shapes for
    // the rest of the run.
    bool captureSnapshots = false;
    bool hasFaceMaterials = false;
    // Counters the merge stage reports through DiagnosticsStats; they are
    // produced before the merge and only consumed there.
    size_t islandTargetFloored = 0;
    size_t budgetEfficiencyClamped = 0;

    // The island split, the per-island contexts built from it and the per-island
    // solver slots.  Each is freed or replaced at the same point as before.
    IslandSet trianglesIslands;
    std::vector<IslandContext> islandContexes;
    std::vector<ParameterizationThread> parameterizationThreads;

    // The per-island preview scratch and the merged arrays built from it at the
    // end of the isotropic stage.  All four stay empty unless the caller asked
    // for the snapshots, and the workers skip the copies when they do not exist.
    std::vector<std::vector<Vector3>> isotropicIslandVertices;
    std::vector<std::vector<std::vector<size_t>>> isotropicIslandTriangles;
    std::vector<std::vector<Vector3>> decimatedIslandVertices;
    std::vector<std::vector<std::vector<size_t>>> decimatedIslandTriangles;

    // Per-island timers.  They accumulate across the parallel ranges, so they are
    // atomics for the same reason the stage scratch counters are.
    std::atomic<long long> resampleTime { 0 };
    std::atomic<long long> adaptiveFieldTime { 0 };
    DecimationStats decimationStats;
    std::atomic<long long> parameterizeTimeAccumulated { 0 };
    std::atomic<long long> extractTimeAccumulated { 0 };

    // Owned by remesh(), so the guard's destructor still restores the input on
    // every early return; mergeStage() calls the same restore on the success path.
    PreMirrorSnapshot* preMirrorSnapshot = nullptr;

    // The wall-clock boundaries the phase report is built from.  analyzeUs comes
    // from analyzeInput() itself, which measures its own window.
    Clock::time_point start;
    Clock::time_point voxelStart;
    Clock::time_point voxelEnd;
    Clock::time_point splitStart;
    Clock::time_point afterSplit;
    Clock::time_point buildEnd;
    Clock::time_point isotropicEnd;
    Clock::time_point parallelEnd;
    Clock::time_point mergeEnd;
    // Process CPU time across the parallel phase, for the utilisation line.
    long long parallelCpuStartUs = 0;
    long long parallelCpuEndUs = 0;
};

} // namespace AutoRemesher::detail

#endif
