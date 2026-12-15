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
 *  The above copyright notice and this permission notice shall be included in
 *  all copies or substantial portions of the Software.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */
#ifndef AUTOREMESHER_BASE_ENVIRONMENT_H
#define AUTOREMESHER_BASE_ENVIRONMENT_H

// Every environment variable the core consults is read through one funnel that
// records the name/value on first use, so a result report can state the
// environment it ran under instead of leaving the reader to diff two shells.
// The recorded value is the one the static locals were initialised from;
// changing an env var mid-process still does not re-initialise them, so the
// report describes the run, not the shell it is read from.
#include <cstddef>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace AutoRemesher {

// One registry row per environment variable the code may read.  The X-macro is
// the single source of truth: adding a switch means adding one row here, and
// call sites name it through EnvironmentVariable so a typo is a compile error.
// "Presence" means any defined value enables the switch (the existing contract
// of those flags); Integer/Decimal document how a present value is parsed.
#define AUTOREMESHER_ENVIRONMENT_VARIABLES(X)                                                                                                 \
    X(BakeTexelBudget, "AR_BAKE_TEXEL_BUDGET", Integer, "67108864", "Bake texel ceiling override; invalid values keep the default", true)     \
    X(DiagCharts, "AR_DIAG_CHARTS", Presence, "unset", "Dump param/cover chart diagnostics", false)                                           \
    X(FixedMaskedSolve, "AR_FIXED_MASKED_SOLVE", Presence, "unset", "Force the fixed masked least-squares solver", true)                      \
    X(LegacyExtract, "AR_LEGACY_EXTRACT", Presence, "unset", "Use the legacy QuadExtractor instead of QEx", false)                            \
    X(LegacySnap, "AR_LEGACY_SNAP", Presence, "1e-6", "Presence switches cover UV snapping tolerance to 0.01", true)                          \
    X(LegacyUv, "AR_LEGACY_UV", Presence, "unset", "Use the legacy UV path", false)                                                           \
    X(MimallocPurgeDelay, "AR_MIMALLOC_PURGE_DELAY", Integer, "0", "Mimalloc purge delay in ms; unset forces 0", false)                       \
    X(PardisoMinSize, "AR_PARDISO_MIN_SIZE", Integer, "50000", "Minimum variable count for the PARDISO solver", false)                        \
    X(ReducedMaskedSolve, "AR_REDUCED_MASKED_SOLVE", Presence, "unset", "Use the old reduced masked least-squares solve", true)               \
    X(SolverPcgAlways, "AR_SOLVER_PCG_ALWAYS", Presence, "unset", "Use the PCG solver at every system size", false)                           \
    X(SolverPcgIterations, "AR_SOLVER_PCG_ITERATIONS", Integer, "5000", "Maximum PCG iterations", false)                                      \
    X(SolverPcgThreshold, "AR_SOLVER_PCG_THRESHOLD", Integer, "1250000", "Normal-matrix nnz where PCG takes over; -1 or off disables", false) \
    X(SolverPcgTolerance, "AR_SOLVER_PCG_TOLERANCE", Decimal, "1e-10", "PCG residual tolerance", false)                                       \
    X(SolverTrace, "AR_SOLVER_TRACE", Presence, "unset", "Log one line per solver factorization", false)                                      \
    X(TopoStats, "AR_TOPO_STATS", Presence, "unset", "Log topology optimization statistics", false)                                           \
    X(Trace, "AR_TRACE", Presence, "unset", "Enable CLI phase memory tracing", false)                                                         \
    X(TraceExactTarget, "AR_TRACE_EXACT_TARGET", Presence, "unset", "Log exact-target cover tracing", false)                                  \
    X(TraceTopo, "AR_TRACE_TOPO", Presence, "unset", "Log per-pass topology optimization timings", false)                                     \
    X(VerifyCharges, "AR_VERIFY_CHARGES", Presence, "unset", "Cross-check cached singularity charges against the uncached oracle", true)      \
    X(NoVertexCache, "AUTO_REMESH_NO_VERTEX_CACHE", Presence, "unset", "Skip the glTF vertex-cache reorder pass for A/B checks", true)        \
    X(NoVertexFetch, "AUTO_REMESH_NO_VERTEX_FETCH", Presence, "unset", "Skip the glTF vertex-fetch reorder pass for A/B checks", true)        \
    X(Profile, "AUTO_REMESH_PROFILE", Presence, "unset", "Emit internal solver and stage timing lines", false)                                \
    X(MklNumThreads, "MKL_NUM_THREADS", Integer, "8", "PARDISO worker count in MKL builds", false)

enum class EnvironmentValueType {
    Presence,
    Integer,
    Decimal,
};

enum class EnvironmentVariable {
#define AUTOREMESHER_ENVIRONMENT_ENUM(id, name, type, defaultValue, description, testOnly) id,
    AUTOREMESHER_ENVIRONMENT_VARIABLES(AUTOREMESHER_ENVIRONMENT_ENUM)
#undef AUTOREMESHER_ENVIRONMENT_ENUM
        Count
};

struct EnvironmentVariableInfo {
    EnvironmentVariable variable;
    const char* name;
    EnvironmentValueType type;
    const char* defaultValue;
    const char* description;
    bool testOnly;
};

inline constexpr EnvironmentVariableInfo kEnvironmentVariables[] = {
#define AUTOREMESHER_ENVIRONMENT_INFO(id, name, type, defaultValue, description, testOnly) \
    { EnvironmentVariable::id, name, EnvironmentValueType::type, defaultValue, description, testOnly },
    AUTOREMESHER_ENVIRONMENT_VARIABLES(AUTOREMESHER_ENVIRONMENT_INFO)
#undef AUTOREMESHER_ENVIRONMENT_INFO
};

static_assert(sizeof(kEnvironmentVariables) / sizeof(kEnvironmentVariables[0])
        == static_cast<size_t>(EnvironmentVariable::Count),
    "environment registry must have one row per EnvironmentVariable");

#undef AUTOREMESHER_ENVIRONMENT_VARIABLES

[[nodiscard]] inline const EnvironmentVariableInfo& environmentVariableInfo(EnvironmentVariable variable)
{
    return kEnvironmentVariables[static_cast<size_t>(variable)];
}

struct EnvironmentRead {
    std::string name;
    std::string value;
    bool present = false;
};

inline std::map<std::string, EnvironmentRead>& environmentRecords()
{
    static std::map<std::string, EnvironmentRead> records;
    return records;
}

inline std::mutex& environmentMutex()
{
    static std::mutex mutex;
    return mutex;
}

// Returns the same pointer std::getenv would, but only after recording the read.
// A map (not a vector) keeps every stored string's address stable across later
// inserts, so the returned pointer stays valid for the process lifetime.
[[nodiscard]] inline const char* getEnvironment(const char* name)
{
    std::scoped_lock lock(environmentMutex());
    std::map<std::string, EnvironmentRead>& records = environmentRecords();
    if (const auto found = records.find(name); found != records.end())
        return found->second.present ? found->second.value.c_str() : nullptr;
    const char* value = std::getenv(name);
    EnvironmentRead read;
    read.name = name;
    read.value = value ? value : "";
    read.present = nullptr != value;
    const auto [insertedIt, inserted] = records.emplace(name, read);
    (void)inserted;
    return insertedIt->second.present ? insertedIt->second.value.c_str() : nullptr;
}

// Prefer this overload in new code: the name comes from the registry instead of
// being spelled out, so an unregistered switch cannot slip in unnoticed.
[[nodiscard]] inline const char* getEnvironment(EnvironmentVariable variable)
{
    return getEnvironment(environmentVariableInfo(variable).name);
}

// Presence semantics of the existing flags: any defined value turns the switch
// on, including an empty string.  The value itself is still recorded.
[[nodiscard]] inline bool environmentPresent(EnvironmentVariable variable)
{
    return nullptr != getEnvironment(variable);
}

// Sorted by name (std::map), one entry per variable the core has consulted so far.
[[nodiscard]] inline std::vector<EnvironmentRead> environmentReads()
{
    std::scoped_lock lock(environmentMutex());
    std::vector<EnvironmentRead> reads;
    for (const auto& [name, entry] : environmentRecords()) {
        (void)name;
        reads.push_back(entry);
    }
    return reads;
}

} // namespace AutoRemesher

#endif
