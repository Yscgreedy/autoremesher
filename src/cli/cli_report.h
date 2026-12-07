/*
 * AutoRemesher headless CLI - JSON report, progress, health, and advisory declarations.
 */
#ifndef AUTO_REMESHER_CLI_REPORT_H
#define AUTO_REMESHER_CLI_REPORT_H

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/Vector3>

#include "cli_options.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cli {

struct ProgressSink {
    std::mutex mutex;
    bool json = false;
    bool human = false;
    // Where the writer is parked while the mesh is being written, so an abort can
    // remove it: the temporary is not an OBJ a caller should ever pick up.
    std::string temporaryOutput;
    double lastValue = -1.0;
    std::string lastStatus;
    std::chrono::steady_clock::time_point lastEmit;
    bool emittedAny = false;
};

struct Advisory {
    std::string preset = "organic";
    bool weldPatches = false;
    bool projectedCaps = false;
    bool expectHoles = false;
    double sharpEdgeShare = 0.0; // share of edges whose dihedral exceeds 40 deg
    size_t longestBoundaryLoop = 0;
    std::string reason;
};

// Set by the SIGINT/SIGTERM handler; reportProgress() turns it into a cancel.
extern std::atomic<bool> g_interrupted;

std::string jsonEscape(std::string_view text);
void emitLine(std::string_view line);
std::string displayPath(std::string_view path);
std::string executableBytes(const char* argv0);
std::string versionLine(const char* argv0);

void reportProgress(void* tag, float progress, const char* status);
// Cancel-only handler: installed on runs that report nothing, because the SIGINT
// flag is read here and nowhere else (see reportCancelOnly in cli_report.cpp).
void reportCancelOnly(void* tag, float progress, const char* status);
std::string phaseReportJson(std::span<const std::string> lines);
std::string errorEvent(std::string_view message);
void stderrLogSink(int level, const char* message);
std::string topologyJson(const AutoRemesher::TopologyStats& stats);
std::string deviationJson(const AutoRemesher::DeviationStats& stats);
std::string phasesJson(std::span<const AutoRemesher::PhaseTiming> timings);
std::string runConfigJson(unsigned long long postProcessFingerprint);
void emitWarning(const Options& options, const char* code, std::string_view message, long long value,
    std::string_view suggestion = {});
bool writeReportFile(const Options& options, const std::string& payload);
void reportInputHealth(const Options& options, const AutoRemesher::TopologyStats& stats);
const char* symmetryAxisName(int axis);
std::string qualityJson(const AutoRemesher::QualityStats& quality);
std::string handlesJson(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces);
const char* uvPackItemsName(const Options& options);
bool uvLayoutBakeable(const AutoRemesher::UvStats& stats);
std::string optionalJsonNumber(bool have, double value, int precision);
std::string uvStatsJson(const AutoRemesher::UvStats& stats, std::string_view mode,
    std::string_view packItems, const AutoRemesher::UvPackResult& pack, size_t faceCount);
// Per-material atlas table, "null" when the layout was not packed by material.
std::string uvMaterialStatsJson(const AutoRemesher::UvStats& stats);
std::string upsampleJson(const AutoRemesher::UpsampleStats& stats);
// #106: what the inverse Catmull-Clark pass did, including the before/after one-level
// subdivision deviation that is the feature's acceptance number.
std::string subdLimitFitJson(const AutoRemesher::SubdLimitFitStats& stats);
std::string morphJson(const AutoRemesher::MorphStats& morph);
// The #105 half of the skin block: JOINTS_1/WEIGHTS_1 usage, the truncation the
// limit cost, and whether TEXCOORD_1 was migrated.  Empty - the default - when the
// run used four influences, dropped nothing and had no second UV channel, because
// a default run's report has to stay byte-identical to the historical one.
std::string extendedSkinJson(const Options& options, size_t secondSetVertices,
    size_t truncatedVertices, bool inputHadTexcoord1);
std::string flowJson(const AutoRemesher::FlowStats& flow);
std::string budgetSolveJson(const AutoRemesher::BudgetSummary& budget);
std::string diagnosticsJson(const AutoRemesher::DiagnosticsStats& diagnostics);
void reportDiagnosticsHealth(const Options& options, const AutoRemesher::DiagnosticsStats& diagnostics);
bool topologiesAgree(const AutoRemesher::TopologyStats& first,
    const AutoRemesher::TopologyStats& second);
std::string budgetJson(const Options& options, size_t quads, double error,
    const AutoRemesher::TopologyStats& outputStats,
    const AutoRemesher::BudgetSummary& solve);
struct OutputNormalizationStats;
std::string preprocessJson(const AutoRemesher::PreprocessCleanupStats& cleanup,
    const OutputNormalizationStats& norm);
std::string effectiveParamsJson(const Options& options);
void reportTargetHealth(const Options& options, size_t requested, size_t actual,
    const AutoRemesher::HoleStats& holes,
    std::vector<std::string>* suggestions);
void reportBudgetOvershoot(const Options& options, size_t requested, size_t faces,
    std::vector<std::string>* suggestions);
void reportUvHealth(const Options& options, bool haveUvStats, const AutoRemesher::UvStats& stats,
    const char* packItems, std::vector<std::string>* suggestions,
    const AutoRemesher::UvPackResult& pack);
void reportShellHealth(const Options& options, size_t inputComponents, size_t outputShells,
    std::vector<std::string>* suggestions);
void reportRingHealth(const Options& options, const AutoRemesher::FlowStats& flow,
    size_t nonQuads, std::vector<std::string>* suggestions);
Advisory buildAdvisory(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles,
    const AutoRemesher::TopologyStats& stats);

} // namespace cli

#endif
