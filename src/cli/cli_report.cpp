#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/ConstrainedLeastSquares>
#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <core/base/environment.h>
#include <core/base/logging.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifndef AR_VERSION
#define AR_VERSION "1.3.1"
#endif

// TBB 2017 (the vendored copy) has tbb::task_scheduler_init; oneAPI TBB removed it
// in favour of global_control.  Pick whichever header the toolchain provides.
#if defined(__has_include)
#if __has_include(<tbb/task_scheduler_init.h>)
#include <tbb/task_scheduler_init.h>
#define AR_TBB_LEGACY_INIT 1
#elif __has_include(<oneapi/tbb/global_control.h>)
#include <oneapi/tbb/global_control.h>
#elif __has_include(<tbb/global_control.h>)
#include <tbb/global_control.h>
#endif
#else
#include <tbb/task_scheduler_init.h>
#define AR_TBB_LEGACY_INIT 1
#endif

#include "cli_internal.h"

namespace cli {

// -------------------------------------------------------------------- progress

// A cancelled run must not leave a file behind that looks like a result, and it
// must say so on the protocol instead of dying silently.  The flag is set from the
// signal handler (only a store, which is all a handler may do) and acted on at the
// next progress callback, i.e. inside the core, where the expensive work actually
// happens.
std::atomic<bool> g_interrupted(false);

extern "C" void handleInterrupt(int)
{
    g_interrupted.store(true);
}

// The one place a cancel turns into an exit.  Both handlers below share it, and
// both may be called from several TBB worker threads at once, so the visible half
// (the abort line, the .tmp removal) is claimed by exactly one caller; the others
// leave immediately instead of racing on the same file and the same stdout line.
// Exit code 130 is the shell's convention for "died on SIGINT", so a batch driver
// sees a cancel without having to parse stderr.
static void exitIfInterrupted(ProgressSink* sink, const char* status)
{
    if (!g_interrupted.load())
        return;
    static std::atomic<bool> leaving(false);
    if (!leaving.exchange(true)) {
        // Deliberately not taking sink->mutex: a cancel must not be able to block
        // behind another worker's stuck stdout write.  A line spliced into a dying
        // process's output is survivable (the GUI turns it into a log event and
        // classifies the job from its own cancel flag); a wedged cancel is not.
        if (sink->json)
            emitLine("{\"type\":\"abort\",\"phase\":\"" + jsonEscape(nullptr != status ? status : "") + "\"}");
        if (!sink->temporaryOutput.empty())
            std::remove(sink->temporaryOutput.c_str());
    }
    std::_Exit(130);
}

// Cancel-only handler.  A run that reports no progress - a plain run without
// --json/--progress, or an --auto-select search instance - still has to notice
// SIGINT: the signal handler only sets the flag (main.cpp:78), and a progress
// callback is the only place that reads it.  Every run installs one of the two
// handlers for exactly that reason; this one writes nothing, so it cannot change
// a normal run's output.
void reportCancelOnly(void* tag, float progress, const char* status)
{
    (void)progress;
    if (nullptr == tag)
        return;
    exitIfInterrupted(static_cast<ProgressSink*>(tag), status);
}

void reportProgress(void* tag, float progress, const char* status)
{
    ProgressSink* sink = static_cast<ProgressSink*>(tag);
    if (nullptr == sink)
        return;
    exitIfInterrupted(sink, status);
    std::lock_guard<std::mutex> lock(sink->mutex);
    double value = static_cast<double>(progress);
    if (!(value >= 0.0))
        value = 0.0;
    if (value > 1.0)
        value = 1.0;
    // Never go backwards: the per-island weights can make the aggregate jitter.
    if (value < sink->lastValue)
        value = sink->lastValue;
    const std::string statusText = (nullptr != status) ? status : sink->lastStatus;
    const auto now = std::chrono::steady_clock::now();
    const bool statusChanged = statusText != sink->lastStatus;
    const bool bigStep = value - sink->lastValue >= 0.005;
    const bool due = !sink->emittedAny
        || now - sink->lastEmit >= std::chrono::milliseconds(40)
        || value >= 1.0;
    if (!(due && (statusChanged || bigStep || value >= 1.0 || !sink->emittedAny)))
        return;
    sink->lastValue = value;
    sink->lastStatus = statusText;
    sink->lastEmit = now;
    sink->emittedAny = true;
    if (sink->json) {
        char buffer[512];
        snprintf(buffer, sizeof(buffer),
            "{\"type\":\"progress\",\"value\":%.4f,\"status\":\"%s\"}",
            value, jsonEscape(statusText).c_str());
        emitLine(buffer);
    }
    if (sink->human) {
        fprintf(stderr, "\r[%5.1f%%] %-40s", value * 100.0, statusText.c_str());
        fflush(stderr);
    }
}

std::string phaseReportJson(const std::vector<std::string>& lines)
{
    std::string out = "{\"type\":\"report\",\"lines\":[";
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i)
            out += ',';
        out += '"';
        out += jsonEscape(lines[i]);
        out += '"';
    }
    out += "]}";
    return out;
}

std::string errorEvent(const std::string& message)
{
    return "{\"type\":\"error\",\"message\":\"" + jsonEscape(message) + "\"}";
}

void stderrLogSink(int level, const char* message)
{
    (void)level;
    if (nullptr == message)
        return;
    fputs(message, stderr);
    fflush(stderr);
}

std::string topologyJson(const AutoRemesher::TopologyStats& stats)
{
    std::ostringstream out;
    out << "{\"vertices\":" << stats.vertices
        << ",\"faces\":" << stats.faces
        << ",\"quads\":" << stats.quads
        << ",\"nonQuads\":" << stats.nonQuads
        << ",\"triangles\":" << stats.triangles
        << ",\"boundaryEdges\":" << stats.boundaryEdges
        << ",\"boundaryLoops\":" << stats.boundaryLoops
        << ",\"nonManifoldEdges\":" << stats.nonManifoldEdges
        << ",\"components\":" << stats.components
        << ",\"degenerateFaces\":" << stats.degenerateFaces
        << "}";
    return out.str();
}

std::string deviationJson(const AutoRemesher::DeviationStats& stats)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out << "{\"samples\":" << stats.samples
        << ",\"unresolved\":" << stats.unresolved
        << ",\"mean\":" << std::setprecision(6) << stats.mean
        << ",\"p50\":" << stats.p50
        << ",\"p95\":" << stats.p95
        << ",\"max\":" << stats.max
        << "}";
    return out.str();
}

std::string phasesJson(const std::vector<AutoRemesher::PhaseTiming>& timings)
{
    std::ostringstream out;
    out << '[';
    for (size_t i = 0; i < timings.size(); ++i) {
        if (i)
            out << ',';
        out << "{\"name\":\"" << jsonEscape(timings[i].name) << "\",\"ms\":"
            << std::fixed << std::setprecision(3) << timings[i].milliseconds
            << ",\"accumulated\":" << (timings[i].accumulated ? "true" : "false") << "}";
    }
    out << ']';
    return out.str();
}

// Warnings are the part that used to be missing entirely: the pipeline knew it
// was handed a shell with thousands of boundary edges, and said nothing.
// The suggestion is part of the event, not a second event: a warning a caller can
// only read cannot be acted on, and one that arrives as two lines can be missed
// when a batch runner keeps only the last one.
void emitWarning(const Options& options, const char* code, const std::string& message, long long value,
    const std::string& suggestion)
{
    // --quiet silences the human narration, not the one warning that asks the caller
    // to change the command line: a deprecated spelling disappears in a later
    // release, and a run that kept it cannot learn that from a suppressed line.  The
    // exemption is named by code rather than by "severity" so it stays a small,
    // auditable list (today: the M15 deprecation notice).
    const bool alwaysSpoken = 0 == std::strcmp(code, "deprecated_flag");
    if (options.json) {
        std::ostringstream line;
        line << "{\"type\":\"warning\",\"code\":\"" << jsonEscape(code) << "\",\"value\":"
             << value << ",\"message\":\"" << jsonEscape(message) << "\"";
        if (!suggestion.empty())
            line << ",\"suggestion\":\"" << jsonEscape(suggestion) << "\"";
        line << "}";
        emitLine(line.str());
    }
    if (!options.quiet || alwaysSpoken) {
        if (suggestion.empty())
            fprintf(stderr, "warning: %s\n", message.c_str());
        else
            fprintf(stderr, "warning: %s | suggestion: %s\n", message.c_str(), suggestion.c_str());
    }
}

// --report: the same result event, written to a file as one object.  The event
// stays on stdout when --json is also given; a batch runner that keeps one report
// per mesh should not have to scrape JSON-lines to get it.
bool writeReportFile(const Options& options, const std::string& payload)
{
    if (options.reportPath.empty())
        return true;
    const std::string temporaryPath = options.reportPath + ".tmp";
    FILE* file = fopen(temporaryPath.c_str(), "wb");
    if (nullptr == file) {
        fprintf(stderr, "error: cannot write --report file %s\n",
            displayPath(options.reportPath).c_str());
        return false;
    }
    fwrite(payload.data(), 1, payload.size(), file);
    fputc('\n', file);
    const bool ok = (0 == ferror(file));
    fclose(file);
    if (!ok)
        return false;
    return replaceFile(temporaryPath, options.reportPath);
}

void reportInputHealth(const Options& options, const AutoRemesher::TopologyStats& stats)
{
    if (stats.boundaryEdges > 0) {
        std::ostringstream message;
        message << "input has " << stats.boundaryEdges << " boundary edge(s) in "
                << stats.boundaryLoops << " loop(s); remeshing does not stitch input boundaries, "
                << "so the output keeps a boundary there";
        emitWarning(options, "input_open_boundary", message.str(), (long long)stats.boundaryEdges);
    }
    if (stats.nonManifoldEdges > 0) {
        std::ostringstream message;
        message << "input has " << stats.nonManifoldEdges
                << " non-manifold edge(s) (more than two faces); faces around them may be dropped";
        emitWarning(options, "input_non_manifold", message.str(), (long long)stats.nonManifoldEdges);
    }
    if (stats.components > 1) {
        std::ostringstream message;
        message << "input has " << stats.components
                << " disconnected component(s); each is remeshed as its own island and dropped "
                << "unless --keep-island-fraction or --keep-all-islands is given";
        emitWarning(options, "input_multiple_components", message.str(), (long long)stats.components);
    }
    if (stats.degenerateFaces > 0) {
        std::ostringstream message;
        message << "input has " << stats.degenerateFaces
                << " degenerate face(s) (repeated vertex index or zero area)";
        emitWarning(options, "input_degenerate_faces", message.str(), (long long)stats.degenerateFaces);
    }
}

const char* symmetryAxisName(int axis)
{
    switch (axis) {
    case 1:
        return "x";
    case 2:
        return "y";
    case 3:
        return "z";
    default:
        return "none";
    }
}

// Quality of the output quads.  These are the numbers a retopology reviewer looks
// at, and every one of them used to require a second tool: poles away from the
// border, how far a quad is from a square, and whether an edge has collapsed to
// nothing.  The units are the input's units; unit_scale_to_mm is elsewhere in the
// same report so a caller can print millimetres without guessing.
std::string qualityJson(const AutoRemesher::QualityStats& quality)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out << "{\"poles_pct\":" << std::setprecision(2) << quality.polesPct
        << ",\"pole_count\":" << quality.poleCount
        << ",\"interior_vertices\":" << quality.interiorVertices
        << ",\"valence_max\":" << quality.valenceMax
        << ",\"valence_hist\":{\"3\":" << quality.valence3
        << ",\"4\":" << quality.valence4
        << ",\"5\":" << quality.valence5
        << ",\"gt5\":" << quality.valenceGt5 << "}"
        << ",\"edge_len\":{\"min\":" << std::setprecision(9) << quality.edgeLength.min
        << ",\"p50\":" << quality.edgeLength.p50
        << ",\"p95\":" << quality.edgeLength.p95
        << ",\"max\":" << quality.edgeLength.max << "}"
        << ",\"quad_aspect\":{\"p50\":" << std::setprecision(4) << quality.quadAspect.p50
        << ",\"p95\":" << quality.quadAspect.p95
        << ",\"max\":" << quality.quadAspect.max << "}"
        << ",\"quad_aspect_area\":{\"max\":" << quality.quadAspectAreaMax << "}"
        << ",\"zero_length_edges\":" << quality.zeroLengthEdges
        << ",\"degenerate_faces\":" << quality.degenerateFaces
        << "}";
    return out.str();
}

// ---------------------------------------------------------------- identity
// The build this report came from, in the one line a bug report can quote.  A
// version string is not an identity: two binaries both said 1.2.0 and differed
// by a commit and a kilobyte, and a report that cites only the version points at

std::string executableBytes(const char* argv0)
{
    std::ostringstream out;
    out << "0";
    if (nullptr == argv0)
        return out.str();
    std::ifstream stream(argv0, std::ios::binary | std::ios::ate);
    if (!stream)
        return out.str();
    const std::streamoff size = stream.tellg();
    if (size <= 0)
        return out.str();
    out.str(std::string());
    out << (long long)size;
    return out.str();
}

std::string versionLine(const char* argv0)
{
    std::ostringstream out;
    out << AR_VERSION << "+" << AR_GIT_DESCRIBE << " " << AR_BUILD_DATE << " " << AR_BUILD_TIME
        << " " << executableBytes(argv0) << " B";
    return out.str();
}

// ---------------------------------------------------------------- handles
// Per shell: the handle count topology already states, plus the boxes of the
// tree-cotree generators, so a consumer can point at a tunnel instead of
// wondering which one the count refers to.
std::string handlesJson(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    const std::vector<AutoRemesher::HandleComponent> handles
        = AutoRemesher::collectHandles(vertices, faces);
    out << "[";
    for (size_t index = 0; index < handles.size(); ++index) {
        const AutoRemesher::HandleComponent& component = handles[index];
        if (index > 0)
            out << ",";
        out << "{\"firstFace\":" << component.firstFace
            << ",\"generatorCount\":" << component.generatorCount
            << ",\"truncated\":" << (component.truncated ? "true" : "false")
            << ",\"bbox\":[" << std::setprecision(9) << component.bboxMin.x() << ","
            << component.bboxMin.y() << "," << component.bboxMin.z() << ","
            << component.bboxMax.x() << "," << component.bboxMax.y() << ","
            << component.bboxMax.z() << "],\"generators\":[";
        for (size_t generator = 0; generator < component.generators.size(); ++generator) {
            const AutoRemesher::HandleGenerator& entry = component.generators[generator];
            if (generator > 0)
                out << ",";
            out << "{\"loopEdges\":" << entry.loopEdges
                << ",\"min\":[" << entry.min.x() << "," << entry.min.y() << "," << entry.min.z() << "]"
                << ",\"max\":[" << entry.max.x() << "," << entry.max.y() << "," << entry.max.z()
                << "]}";
        }
        out << "]}";
    }
    out << "]";
    return out.str();
}

// The layout the run really packed with, named the way --uv-pack-items names it.
// "none" when the packer never ran: --no-uv-pack, or a per-vertex channel, which
// cannot be packed chart by chart and keeps the historical strip layout.
const char* uvPackItemsName(const Options& options)
{
    if (!options.uvPacking || options.uvMode == "vertex")
        return "none";
    return options.uvPackItemFaces > 0 ? "face" : "chart";
}

// Whether the UV layout can be baked into a texture without two faces fighting
// for the same texels: area <= 1 (the layout fits the cover) and overlap < 1%.
bool uvLayoutBakeable(const AutoRemesher::UvStats& stats)
{
    return stats.area > 1e-12 && stats.area <= 1.0 + 1e-6 && stats.overlapPct < 1.0;
}

// A number, or the JSON null when the measurement did not happen.  Written as a
// string so a field can sit inside one stream insertion without resetting the
// stream's precision, and so "not measured" cannot print as a plausible 0.
std::string optionalJsonNumber(bool have, double value, int precision)
{
    if (!have)
        return "null";
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out.precision(precision);
    out << value;
    return out.str();
}

std::string uvStatsJson(const AutoRemesher::UvStats& stats, const std::string& mode,
    const std::string& packItems, const AutoRemesher::UvPackResult& pack, size_t faceCount)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    const size_t charts = stats.chartCount;
    // Which layout the numbers describe, first: every field after it is a
    // consequence of this one choice (a seam on every edge, or overlap inside the
    // charts).  Both spellings are emitted for one release - the consumer asked
    // for packItems/islands/seams/seamsPer1kFaces/overlapPct/coverageAnalytic, the
    // protocol shipped overlap_pct/area first, and a reader of either name gets the
    // same number instead of a missing key.
    out << "{\"mode\":\"" << mode << "\""
        << ",\"packItems\":\"" << packItems << "\""
        << ",\"pack_items\":\"" << packItems << "\""
        << ",\"islands\":" << stats.islands
        << ",\"uvIslands\":" << stats.islands
        << ",\"seams\":" << stats.seams
        << ",\"uvSeams\":" << stats.seams
        << ",\"seamsPer1kFaces\":" << std::setprecision(2) << stats.seamsPer1kFaces
        << ",\"seams_per_1k_faces\":" << std::setprecision(2) << stats.seamsPer1kFaces
        // R17-b: the seam split by reference region.  null, never 0, when no
        // reference was available: "no seam in the smooth region" and "the smooth
        // region was never measured" are different facts and a consumer that cannot
        // tell them apart reads the second as a pass.
        << ",\"haveSeamRegion\":" << (stats.haveSeamRegion ? "true" : "false")
        << ",\"seamsPer1kFeature\":" << optionalJsonNumber(stats.haveSeamRegion, stats.seamsPer1kFeature, 2)
        << ",\"seams_per_1k_feature\":" << optionalJsonNumber(stats.haveSeamRegion, stats.seamsPer1kFeature, 2)
        << ",\"seamsPer1kSmooth\":" << optionalJsonNumber(stats.haveSeamRegion, stats.seamsPer1kSmooth, 2)
        << ",\"seams_per_1k_smooth\":" << optionalJsonNumber(stats.haveSeamRegion, stats.seamsPer1kSmooth, 2)
        << ",\"seamFeatureRatioChartOnly\":" << optionalJsonNumber(stats.haveSeamRegion, stats.seamFeatureRatioChartOnly, 3)
        << ",\"seam_feature_ratio_chart_only\":" << optionalJsonNumber(stats.haveSeamRegion, stats.seamFeatureRatioChartOnly, 3)
        << ",\"seamFeatureFaces\":" << (stats.haveSeamRegion ? std::to_string(stats.featureFaces) : std::string("null"))
        << ",\"seamSmoothFaces\":" << (stats.haveSeamRegion ? std::to_string(stats.smoothFaces) : std::string("null"))
        << ",\"seamFeatureFacePct\":" << optionalJsonNumber(stats.haveSeamRegion, stats.featureFacePct, 2)
        << ",\"seamsFeature\":" << (stats.haveSeamRegion ? std::to_string(stats.seamsFeature) : std::string("null"))
        << ",\"seamsSmooth\":" << (stats.haveSeamRegion ? std::to_string(stats.seamsSmooth) : std::string("null"))
        << ",\"seamsMixed\":" << (stats.haveSeamRegion ? std::to_string(stats.seamsMixed) : std::string("null"))
        << ",\"coverageAnalytic\":" << std::setprecision(6) << stats.area
        << ",\"coverage_analytic\":" << std::setprecision(6) << stats.area
        // texelPerQuad and requiredRes16Texel are the same two numbers the
        // consumer derives from a baked mask, only from the analytic area: an
        // upper bound on texel density, resolution independent in the required-res
        // form, so two budgets compare without re-baking.
        << ",\"texelPerQuad\":" << std::setprecision(2) << stats.texelPerQuad
        << ",\"texel_per_quad\":" << std::setprecision(2) << stats.texelPerQuad
        << ",\"texelRes\":" << (int)AutoRemesher::UvTexelBudgetResolution
        // Rounded, not ceiled: the consumer's own script reports 1258.13 for the
        // same layout, and a value that rounds to 1258 with one tool and 1259 with
        // the other turns a cross-check into a bug report.
        << ",\"requiredRes16Texel\":" << (long long)std::llround(stats.requiredRes16Texel)
        << ",\"required_res_16_texel\":" << (long long)std::llround(stats.requiredRes16Texel)
        << ",\"area\":" << std::setprecision(6) << stats.area
        << ",\"overlapPct\":" << std::setprecision(3) << stats.overlapPct
        << ",\"overlap_pct\":" << std::setprecision(3) << stats.overlapPct
        << ",\"chart_count\":" << charts
        << ",\"itemsPer1kFaces\":" << std::setprecision(2) << stats.itemsPer1kFaces
        << ",\"items_per_1k_faces\":" << stats.itemsPer1kFaces
        // The shape of the distortion, not just its worst triangle: a bake reads
        // these, and so does "does this need a re-unwrap".
        << ",\"areaDistP99\":" << std::setprecision(4) << stats.areaDistP99
        << ",\"area_dist_p99\":" << stats.areaDistP99
        // The pre-R17 form of the same measurement, kept so a reader with a history
        // on the old number can still line it up: area-weighted normalisation, and
        // the p99 over per-face *worst* corners.  Neither is the field a gate reads.
        << ",\"areaDistP99AreaWeighted\":" << stats.areaDistP99AreaWeighted
        << ",\"angleDistP99Deg\":" << stats.angleDistP99Deg
        << ",\"angle_dist_p99_deg\":" << stats.angleDistP99Deg
        << ",\"angleDistP99WorstCornerDeg\":" << stats.angleDistP99WorstCornerDeg
        << ",\"texelCv\":" << stats.texelCv
        << ",\"texel_cv\":" << stats.texelCv
        << ",\"texelCvArea\":" << stats.texelCvArea
        // R22: the texture size to actually pick for 16 texels per face.  The exact
        // requirement (requiredRes16Texel) is not a texture size; this is.
        << ",\"suggestedTexelRes16\":" << (long long)AutoRemesher::suggestedTexelRes16(stats.requiredRes16Texel)
        << ",\"suggested_texel_res_16\":" << (long long)AutoRemesher::suggestedTexelRes16(stats.requiredRes16Texel)
        << ",\"max_stretch\":" << std::setprecision(4) << stats.maxStretch
        << ",\"median_stretch\":" << stats.medianStretch
        << ",\"stray_triangles\":" << stats.strayTriangles
        << ",\"bakeable\":" << (uvLayoutBakeable(stats) ? "true" : "false")
        << ",\"packed\":" << (pack.ok ? "true" : "false")
        << ",\"packed_charts\":" << pack.packedCharts
        << ",\"pack_fill\":" << std::setprecision(4) << pack.fillRatio
        // What the packer had to do to get this layout: one pass means the charts
        // as the cover cut them were already clean, more means the repair loop had
        // to split faces into their own charts and repack.
        << ",\"pack_attempts\":" << pack.attempts
        << ",\"pack_split_charts\":" << pack.splitCharts
        << ",\"pack_overlap_pct\":" << std::setprecision(3) << pack.overlapPct
        << ",\"pack_welded_vertices\":" << pack.weldedVertices
        // The repair pass, in the caller's own terms: how many repacks it spent,
        // what the layout looked like before and after, how many faces it had to
        // cut out of their chart, and where the overlap that is left actually is.
        // "overlap 7.5%" alone cannot be acted on; "11.1% -> 0.9%, 9 repacks, 1,204
        // charts split, and the residue is 16 charts named by id" can.
        << ",\"repairsSpent\":" << pack.repairsSpent
        << ",\"repairs_spent\":" << pack.repairsSpent
        << ",\"overlapBefore\":" << std::setprecision(3) << pack.overlapBefore
        << ",\"overlap_before\":" << pack.overlapBefore
        << ",\"overlapAfter\":" << pack.overlapAfter
        << ",\"overlap_after\":" << pack.overlapAfter
        << ",\"splitCharts\":" << pack.splitCharts
        // R18: the self-overlap pass, in the caller's terms.  splitCharts is how
        // many charts had to be cut, splitFacesPct how much of the mesh moved into a
        // new piece, and the intra/cross pair says whether what is left is a chart
        // fighting itself (no packing can fix it) or two charts (packing can).
        << ",\"selfOverlapSplitPieces\":" << pack.selfOverlapSplitPieces
        << ",\"splitFaces\":" << pack.selfOverlapSplitFaces
        << ",\"splitFacesPct\":" << std::setprecision(3)
        << (faceCount > 0 ? 100.0 * (double)pack.selfOverlapSplitFaces / (double)faceCount : 0.0)
        << ",\"split_faces_pct\":" << std::setprecision(3)
        << (faceCount > 0 ? 100.0 * (double)pack.selfOverlapSplitFaces / (double)faceCount : 0.0)
        // The attribution R19 asks for, measured on the file this report describes:
        // same 512^2 grid, same island rule an outside tool reproduces from the OBJ.
        // packOverlap* is the packer's own copy of the same split, kept apart on
        // purpose - the two agree to the texel on a packed layout, and when they do
        // not, the file one is the number to trust.
        << ",\"overlapIntraIslandPct\":" << std::setprecision(3) << stats.overlapIntraIslandPct
        << ",\"overlap_intra_island_pct\":" << stats.overlapIntraIslandPct
        << ",\"overlapCrossIslandPct\":" << std::setprecision(3) << stats.overlapCrossIslandPct
        << ",\"overlap_cross_island_pct\":" << stats.overlapCrossIslandPct
        << ",\"overlapCells\":" << stats.overlapCells
        << ",\"overlapIntraIslandCells\":" << stats.overlapIntraIslandCells
        << ",\"overlapCrossIslandCells\":" << stats.overlapCrossIslandCells
        << ",\"overlapIslands\":" << stats.overlapIslands
        << ",\"packOverlapIntraIslandPct\":" << std::setprecision(3) << pack.overlapIntraIslandPct
        << ",\"packOverlapCrossIslandPct\":" << pack.overlapCrossIslandPct
        << ",\"overlapTarget\":" << std::setprecision(3) << pack.overlapTarget
        << ",\"overlapTargetReached\":" << (pack.overlapTargetReached ? "true" : "false")
        << ",\"pack_seams\":" << pack.seams
        << ",\"pack_seams_per_1k_faces\":" << std::setprecision(2) << pack.seamsPer1kFaces
        << ",\"seamBudgetPer1kFaces\":" << std::setprecision(1) << AutoRemesher::UvSeamBudgetPer1kFaces
        << ",\"seam_budget_per_1k_faces\":" << AutoRemesher::UvSeamBudgetPer1kFaces
        // R21: whether the budget held, by how much it did not, and which bar gave
        // way.  The three together are what "cannot be satisfied" has to look like
        // in a batch runner's log: a bool alone says nothing about what to change.
        << ",\"seamBudgetExceeded\":" << (pack.seamBudgetExceeded ? "true" : "false")
        << ",\"seam_budget_exceeded\":" << (pack.seamBudgetExceeded ? "true" : "false")
        << ",\"seamBudgetOvershootPct\":" << std::setprecision(2) << pack.seamBudgetOvershootPct
        << ",\"seam_budget_overshoot_pct\":" << pack.seamBudgetOvershootPct
        // R21: the fold repair the budget forced it to skip.  A non-zero count here
        // is why a run can be inside the seam budget and still above the overlap
        // target - the folds are still there, and they are the intra-island share.
        << ",\"foldedFacesRepaired\":" << pack.foldedFacesRepaired
        << ",\"foldedFacesDeferred\":" << pack.foldedFacesDeferred
        << ",\"seamBudgetDecision\":\"" << pack.seamBudgetDecision << "\""
        << ",\"seam_budget_decision\":\"" << pack.seamBudgetDecision << "\""
        << ",\"firstAttemptSeamsPer1k\":" << std::setprecision(2) << pack.firstAttemptSeamsPer1k
        << ",\"seamBudgetTracePer1k\":[";
    {
        std::ostringstream trace;
        trace.setf(std::ios::fixed);
        trace.precision(2);
        for (size_t index = 0; index < pack.seamTracePer1k.size(); ++index) {
            if (index > 0)
                trace << ",";
            trace << pack.seamTracePer1k[index];
        }
        out << trace.str() << "]";
    }
    out << ",\"overlapTargetTracePct\":[";
    {
        std::ostringstream trace;
        trace.setf(std::ios::fixed);
        trace.precision(3);
        for (size_t index = 0; index < pack.overlapTracePct.size(); ++index) {
            if (index > 0)
                trace << ",";
            trace << pack.overlapTracePct[index];
        }
        out << trace.str() << "]";
    }
    out << ",\"budgetStopped\":" << (pack.budgetStopped ? "true" : "false")
        << ",\"overlapChartsTruncated\":" << (pack.overlapChartsTruncated ? "true" : "false")
        << ",\"overlapCharts\":[";
    // The residual, named twice: overlapCharts is what the first version of this
    // block called it, residualOverlapCharts is what the consumer asked for.  Same
    // array, same order, so a reader of either name gets the charts that still
    // fight over texels, worst first.
    {
        std::ostringstream chartsJson;
        chartsJson.setf(std::ios::fixed);
        for (size_t index = 0; index < pack.overlapCharts.size(); ++index) {
            const AutoRemesher::UvPackResult::OverlapChart& entry = pack.overlapCharts[index];
            if (index > 0)
                chartsJson << ",";
            chartsJson << "{\"id\":" << entry.chart
                       << ",\"faces\":" << entry.faces
                       << ",\"cells\":" << entry.cells
                       << ",\"sharePct\":" << std::setprecision(2) << entry.sharePct
                       << ",\"overlapPctOfChart\":" << std::setprecision(3)
                       << entry.overlapPctOfChart
                       << "}";
        }
        out << chartsJson.str() << "],\"residualOverlapCharts\":[" << chartsJson.str() << "]";
    }
    out << "}";
    return out.str();
}

// The morph block, in the consumer's own field names.  Every key is a number
// their quad_metrics.py already computes; the run must be able to answer that
// gate without a second application, so the names are theirs and not ours.
// Each value carries both spellings the earlier rounds established (camelCase
// for their new readers, snake_case for the older protocol), the same value.
std::string morphJson(const AutoRemesher::MorphStats& morph)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out << "{\"quadRatioPct\":" << std::setprecision(3) << morph.quadRatioPct
        << ",\"quad_ratio_pct\":" << morph.quadRatioPct
        << ",\"irregularVertexPct\":" << morph.irregularVertexPct
        << ",\"irregular_vertex_pct\":" << morph.irregularVertexPct
        << ",\"valenceMax\":" << morph.valenceMax
        << ",\"valence_max\":" << morph.valenceMax
        << ",\"valenceEntropyBits\":" << std::setprecision(4) << morph.valenceEntropyBits
        << ",\"valence_entropy_bits\":" << morph.valenceEntropyBits
        << ",\"polePer1kFaces\":" << std::setprecision(3) << morph.polePer1kFaces
        << ",\"pole_per_1k_faces\":" << morph.polePer1kFaces
        << ",\"poleCount\":" << morph.poleCount
        << ",\"interiorVertices\":" << morph.interiorVertices
        << ",\"edgeLenCv\":" << std::setprecision(4) << morph.edgeLenCv
        << ",\"edge_len_cv\":" << morph.edgeLenCv
        << ",\"edgeLenP90P10\":" << morph.edgeLenP90P10
        << ",\"edge_len_p90_p10\":" << morph.edgeLenP90P10
        << ",\"edgeLenMean\":" << std::setprecision(9) << morph.edgeLengthMean
        << ",\"edges\":" << morph.edges
        << ",\"quadAspectP95\":" << std::setprecision(4) << morph.quadAspectP95
        << ",\"quad_aspect_p95\":" << morph.quadAspectP95
        << ",\"quadAspectBadPct\":" << morph.quadAspectBadPct
        << ",\"quad_aspect_bad_pct\":" << morph.quadAspectBadPct
        << ",\"quadAreaCv\":" << morph.quadAreaCv
        << ",\"quad_area_cv\":" << morph.quadAreaCv
        << ",\"quadNonplanarPct\":" << morph.quadNonplanarPct
        << ",\"quad_nonplanar_pct\":" << morph.quadNonplanarPct
        << ",\"quadTwistP95Deg\":" << morph.quadTwistP95Deg
        << ",\"quad_twist_p95_deg\":" << morph.quadTwistP95Deg
        << ",\"quadTwistBadPct\":" << morph.quadTwistBadPct
        << ",\"quad_twist_bad_pct\":" << morph.quadTwistBadPct
        << ",\"quadBowtieCount\":" << morph.quadBowtieCount
        << ",\"quad_bowtie_count\":" << morph.quadBowtieCount
        << ",\"foldedEdgePct\":" << morph.foldedEdgePct
        << ",\"folded_edge_pct\":" << morph.foldedEdgePct
        << ",\"faces\":" << morph.faces
        << ",\"quads\":" << morph.quadFaces;
    if (morph.havePoleOnFeature) {
        out << ",\"poleOnFeaturePct\":" << std::setprecision(3) << morph.poleOnFeaturePct
            << ",\"pole_on_feature_pct\":" << morph.poleOnFeaturePct;
    } else {
        out << ",\"poleOnFeaturePct\":null,\"pole_on_feature_pct\":null";
    }
    if (morph.haveBudget) {
        out << ",\"budgetErrPct\":" << std::setprecision(3) << morph.budgetErrPct
            << ",\"budget_err_pct\":" << morph.budgetErrPct;
    } else {
        out << ",\"budgetErrPct\":null,\"budget_err_pct\":null";
    }
    out << "}";
    return out.str();
}

std::string diagnosticsJson(const AutoRemesher::DiagnosticsStats& diagnostics)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out << "{\"vertexUvsDropped\":" << diagnostics.vertexUvsDropped
        << ",\"vertex_uvs_dropped\":" << diagnostics.vertexUvsDropped
        << ",\"materialFacesDropped\":" << diagnostics.materialFacesDropped
        << ",\"material_faces_dropped\":" << diagnostics.materialFacesDropped
        << ",\"uvPackSkipped\":" << (diagnostics.uvPackSkipped > 0 ? "true" : "false")
        << ",\"uv_pack_skipped\":" << (diagnostics.uvPackSkipped > 0 ? "true" : "false")
        << ",\"uvVertexChannelIncomplete\":"
        << (diagnostics.uvVertexChannelIncomplete ? "true" : "false")
        << ",\"uv_vertex_channel_incomplete\":"
        << (diagnostics.uvVertexChannelIncomplete ? "true" : "false")
        << ",\"uvFaceChannelIncomplete\":"
        << (diagnostics.uvFaceChannelIncomplete ? "true" : "false")
        << ",\"uv_face_channel_incomplete\":"
        << (diagnostics.uvFaceChannelIncomplete ? "true" : "false")
        << ",\"islandsRefused\":" << diagnostics.islandsRefused
        << ",\"islands_refused\":" << diagnostics.islandsRefused
        // D2: an island the parameterizer gave up on never reached the extractor and
        // produced no faces, so it is not a refusal - the surface is simply missing.
        << ",\"islandsParameterizeFailed\":" << diagnostics.islandsParameterizeFailed
        << ",\"islands_parameterize_failed\":" << diagnostics.islandsParameterizeFailed
        // D1: the per-face chart ids were dropped for the whole run, which is why the
        // layout is one flat chart.  Zero on every run with a chart partition.
        << ",\"chartsInferred\":" << diagnostics.chartsInferred
        << ",\"charts_inferred\":" << diagnostics.chartsInferred
        << ",\"uvPackSkipReason\":"
        << (diagnostics.uvPackSkipReason.empty()
                   ? std::string("null")
                   : "\"" + jsonEscape(diagnostics.uvPackSkipReason) + "\"")
        // The QEx acceptance gate: how many islands the fast path could not
        // describe (and so fell back to the legacy extraction) and the lowest
        // coverage it accepted anywhere.  1.0 means every cover cell became a
        // polygon; a low minimum next to zero fallbacks is a cover that was mostly
        // empty, which is worth seeing before it becomes "the mesh is sparse".
        << ",\"qexFallbackIslands\":" << diagnostics.qexFallbackIslands
        << ",\"qex_fallback_islands\":" << diagnostics.qexFallbackIslands
        << ",\"qexCoverageMin\":" << std::setprecision(4) << diagnostics.qexCoverageMin
        << ",\"qex_coverage_min\":" << diagnostics.qexCoverageMin
        << "}";
    return out.str();
}

// The three recoveries that used to happen in silence.  Each is reported only when
// it can change what the caller receives: a dropped vertex-uv channel matters when
// UVs were asked for, a skipped pack when a layout was expected, dropped material
// ids when materials were requested.  The geometry is never affected, so these are
// warnings rather than failures.
void reportDiagnosticsHealth(const Options& options, const AutoRemesher::DiagnosticsStats& diagnostics)
{
    if (diagnostics.vertexUvsDropped > 0 && options.writeUvs) {
        std::ostringstream message;
        message << "the vertex-uv bookkeeping could not follow the topology in "
                << diagnostics.vertexUvsDropped
                << " place(s), so the uv channel was dropped and the export falls back to "
                << "per-face UVs (a seam on every edge); the geometry and the quad ratio are "
                << "unchanged";
        emitWarning(options, "uv_vertex_channel_dropped", message.str(),
            (long long)diagnostics.vertexUvsDropped,
            "compare seams per 1k faces against a run with --no-local-remesh, or accept the "
            "per-face channel");
    }
    if (diagnostics.uvPackSkipped > 0) {
        std::ostringstream message;
        message << "the UV layout was not packed (" << diagnostics.uvPackSkipReason
                << "), so the charts keep their cover placement and may overlap";
        emitWarning(options, "uv_pack_skipped", message.str(),
            (long long)diagnostics.uvPackSkipped,
            "check that the run produced faces and UVs; --no-uv turns the channel off on purpose");
    }
    if (diagnostics.islandsRefused > 0) {
        std::ostringstream message;
        message << diagnostics.islandsRefused
                << " island(s) produced no mesh: the extractor refused them, so the "
                   "output is missing their surface.  This is a build invariant, not an "
                   "input problem -- the log line names the pass that ran out of order";
        emitWarning(options, "island_extraction_refused", message.str(),
            (long long)diagnostics.islandsRefused,
            "run with --log-level 2 and read the QuadExtractor line; a build where the "
            "passes run in the declared order does not refuse anything");
    }
    if (diagnostics.uvVertexChannelIncomplete) {
        emitWarning(options, "uv_vertex_channel_incomplete",
            "at least one island could not give every vertex a UV, so the per-vertex "
            "channel was dropped and the export falls back to per-face UVs (a seam on "
            "every edge); the geometry and the quad ratio are unchanged",
            1,
            "compare seams per 1k faces against a run with --no-uv, or repair the island "
            "whose parameterization failed (--log-level 2 names it)");
    }
    if (diagnostics.uvFaceChannelIncomplete) {
        emitWarning(options, "uv_face_channel_incomplete",
            "no UV channel survived: the per-face chart transfer failed for at least one "
            "island, so the export carries no vt lines even though UVs were requested",
            1,
            "run with --log-level 2 to see which island failed, or pass --no-uv to state "
            "that no UVs are wanted");
    }
    if (diagnostics.materialFacesDropped > 0) {
        std::ostringstream message;
        message << diagnostics.materialFacesDropped
                << " face material id(s) were dropped because the mirror rewrote the faces; the "
                << "exported mesh carries no material groups";
        emitWarning(options, "material_boundaries_dropped", message.str(),
            (long long)diagnostics.materialFacesDropped,
            "drop --symmetry, or move the material ids yourself after the run");
    }
}

static const char* calibrationSourceName(AutoRemesher::CalibrationSource source)
{
    switch (source) {
    case AutoRemesher::CalibrationSource::Measured:
        return "measured";
    case AutoRemesher::CalibrationSource::Caller:
        return "caller";
    case AutoRemesher::CalibrationSource::Default:
        break;
    }
    return "default";
}

// The budgetSolve block: what the target-quads promise was solved against, and what
// came out.  measuredEfficiency is actual/predicted - the number the extraction
// passes really achieved - so a value far from efficiency says the calibration
// is stale rather than that the model was impossible.
std::string budgetSolveJson(const AutoRemesher::BudgetSummary& budget)
{
    if (!budget.present)
        return "null";
    std::ostringstream out;
    out.setf(std::ios::fixed);
    // The delivered count carries whatever hole filling and the mirror added, so
    // say so on the same line as the number: a caller comparing it with predicted
    // is otherwise comparing two different populations.
    std::string actualScope = "extracted";
    if (budget.actualIncludesHoleFaces)
        actualScope += "+hole-fill";
    if (budget.actualIncludesMirrorFaces)
        actualScope += "+mirror";
    actualScope += "+cleanup";
    out << "{\"requested\":" << budget.requested
        << ",\"attemptsRequested\":" << budget.attemptsRequested
        << ",\"attempts_requested\":" << budget.attemptsRequested
        << ",\"attemptsAllowed\":" << budget.attemptsAllowed
        << ",\"attempts_allowed\":" << budget.attemptsAllowed
        << ",\"predicted\":" << budget.predicted
        << ",\"actual\":" << budget.actual
        // The two halves of the yield, split so "extraction produced less than the
        // cover predicted" and "post-processing changed the count" are different
        // readings.  extracted is before fixHoles(); actual is what was delivered.
        << ",\"extracted\":" << budget.extracted
        << ",\"qexYield\":" << std::setprecision(4) << budget.qexYield
        << ",\"qex_yield\":" << budget.qexYield
        << ",\"postGain\":" << budget.postGain
        << ",\"post_gain\":" << budget.postGain
        << ",\"uvArea\":" << std::setprecision(2) << budget.uvArea
        << ",\"uv_area\":" << budget.uvArea
        << ",\"holesFacesAdded\":" << budget.holesFacesAdded
        << ",\"holes_faces_added\":" << budget.holesFacesAdded
        << ",\"mirrorFacesAdded\":" << budget.mirrorFacesAdded
        << ",\"mirror_faces_added\":" << budget.mirrorFacesAdded
        << ",\"actualIncludesHoleFaces\":"
        << (budget.actualIncludesHoleFaces ? "true" : "false")
        << ",\"actual_includes_hole_faces\":"
        << (budget.actualIncludesHoleFaces ? "true" : "false")
        << ",\"actualIncludesMirrorFaces\":"
        << (budget.actualIncludesMirrorFaces ? "true" : "false")
        << ",\"actual_includes_mirror_faces\":"
        << (budget.actualIncludesMirrorFaces ? "true" : "false")
        << ",\"actualScope\":\"" << actualScope << "\""
        << ",\"actual_scope\":\"" << actualScope << "\""
        << ",\"efficiency\":" << std::setprecision(4) << budget.efficiency
        << ",\"measuredEfficiency\":" << std::setprecision(4) << budget.measuredEfficiency
        << ",\"measured_efficiency\":" << budget.measuredEfficiency
        << ",\"tolerancePct\":" << std::setprecision(2) << budget.tolerancePct
        << ",\"tolerance_pct\":" << budget.tolerancePct
        << ",\"errorPct\":" << std::setprecision(3) << budget.errorPct
        << ",\"error_pct\":" << budget.errorPct
        << ",\"calibration\":\"" << calibrationSourceName(budget.source) << "\""
        << ",\"diverged\":" << (budget.diverged ? "true" : "false")
        << ",\"clamped\":" << (budget.clamped ? "true" : "false")
        << ",\"attemptsTruncated\":" << (budget.attemptsTruncated ? "true" : "false")
        << ",\"attempts\":[";
    for (size_t index = 0; index < budget.attempts.size(); ++index) {
        const AutoRemesher::BudgetAttemptSummary& attempt = budget.attempts[index];
        if (index > 0)
            out << ",";
        out << "{\"scale\":" << std::setprecision(6) << attempt.scale
            << ",\"uvArea\":" << std::setprecision(1) << attempt.uvArea
            << ",\"boundaryLoss\":" << attempt.boundaryLoss
            << ",\"predicted\":" << std::setprecision(1) << attempt.predicted
            << ",\"error\":" << std::setprecision(4) << attempt.error
            << ",\"used\":" << (attempt.used ? "true" : "false") << "}";
    }
    out << "]}";
    return out.str();
}

// The flow block: rings need no reference, crease coverage and edge flow need the
// input surface.  A field that could not be measured is null rather than 0 - a
// zero would read as "measured, and it is zero", which is the opposite of "this
// run had nothing to measure against".
std::string flowJson(const AutoRemesher::FlowStats& flow)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out << "{\"ringClosedFacePct\":" << std::setprecision(3) << flow.ringClosedFacePct
        << ",\"ring_closed_face_pct\":" << flow.ringClosedFacePct
        << ",\"ringComponents\":" << flow.ringComponents
        << ",\"ring_components\":" << flow.ringComponents
        << ",\"closedRings\":" << flow.closedRings
        << ",\"openSteps\":" << flow.openSteps
        << ",\"quadFaces\":" << flow.quadFaces
        << ",\"facesInClosedRings\":" << flow.facesInClosedRings
        << ",\"ringLenP50\":" << flow.ringLengthMedian
        << ",\"ringLenMax\":" << flow.ringLengthMax;
    if (flow.haveCrease) {
        // creaseCoveragePct is the source-to-output direction from 2026-11-17 on:
        // the consumer's gate compares it against quad_metrics and the two now
        // answer the same question.  The other direction keeps its own name so a
        // reader of a stored report can tell which one changed under them.
        out << ",\"creaseCoveragePct\":" << std::setprecision(3) << flow.creaseCoveragePct
            << ",\"crease_coverage_pct\":" << flow.creaseCoveragePct
            << ",\"creaseCoverageSourceToOutputPct\":" << flow.creaseCoverageSourceToOutputPct
            << ",\"crease_coverage_source_to_output_pct\":" << flow.creaseCoverageSourceToOutputPct
            << ",\"creaseCoverageOutputToSourcePct\":" << flow.creaseCoverageOutputToSourcePct
            << ",\"crease_coverage_output_to_source_pct\":" << flow.creaseCoverageOutputToSourcePct
            << ",\"creaseCoverageDefinition\":\"sourceToOutput\""
            << ",\"creaseFeatureDegrees\":" << std::setprecision(1) << flow.creaseFeatureDegrees
            << ",\"creaseToleranceUnits\":\"0.5xMeanOutputEdge\""
            << ",\"poleOnFeaturePct\":" << std::setprecision(3) << flow.poleOnFeaturePct
            << ",\"pole_on_feature_pct\":" << flow.poleOnFeaturePct
            << ",\"falseCreaseCount\":" << flow.falseCreaseCount
            << ",\"false_crease_count\":" << flow.falseCreaseCount
            << ",\"outputCreaseEdges\":" << flow.outputCreaseEdges
            << ",\"referenceCreaseEdges\":" << flow.referenceCreaseEdges;
    } else {
        out << ",\"creaseCoveragePct\":null,\"crease_coverage_pct\":null"
            << ",\"creaseCoverageSourceToOutputPct\":null"
            << ",\"creaseCoverageOutputToSourcePct\":null"
            << ",\"poleOnFeaturePct\":null,\"pole_on_feature_pct\":null"
            << ",\"falseCreaseCount\":null,\"false_crease_count\":null";
    }
    if (flow.haveEdgeFlow) {
        out << ",\"edgeFlowAlignP50Deg\":" << std::setprecision(3) << flow.edgeFlowAlignP50Deg
            << ",\"edge_flow_align_p50_deg\":" << flow.edgeFlowAlignP50Deg
            << ",\"edgeFlowWithin15Pct\":" << flow.edgeFlowWithin15Pct
            << ",\"edge_flow_within15_pct\":" << flow.edgeFlowWithin15Pct
            << ",\"edgeFlowEvaluatedEdges\":" << flow.edgeFlowEvaluatedEdges;
    } else {
        out << ",\"edgeFlowAlignP50Deg\":null,\"edge_flow_align_p50_deg\":null"
            << ",\"edgeFlowWithin15Pct\":null,\"edge_flow_within15_pct\":null";
    }
    out << "}";
    return out.str();
}

bool topologiesAgree(const AutoRemesher::TopologyStats& first,
    const AutoRemesher::TopologyStats& second)
{
    return first.vertices == second.vertices
        && first.faces == second.faces
        && first.quads == second.quads
        && first.nonQuads == second.nonQuads
        && first.boundaryEdges == second.boundaryEdges
        && first.boundaryLoops == second.boundaryLoops
        && first.nonManifoldEdges == second.nonManifoldEdges
        && first.components == second.components
        && first.degenerateFaces == second.degenerateFaces;
}

// Whether the UV layout can be baked into a texture without two faces fighting
// for the same texels.  area > 1 means the layout overlaps itself even before
// the per-triangle test runs, so both have to hold.
// The scale the budget was solved with, next to the count it produced.  Without
// both, "why did 20k come out as 17k" has no answer in the report.
std::string budgetJson(const Options& options, size_t quads, double error,
    const AutoRemesher::TopologyStats& outputStats,
    const AutoRemesher::BudgetSummary& solve)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    // The budget is a face budget: a target of 20000 means 20000 faces, of which
    // some come out as triangles and pentagons because the cleanup passes could not
    // pair them.  Reporting only the quad count left a 12% "shortfall" unexplained
    // when the face count was within 1% - so both are reported, and the suggestion
    // says which of the two missed.
    const double faceError = (options.targetQuads > 0)
        ? ((double)outputStats.faces - (double)options.targetQuads) / (double)options.targetQuads
        : 0.0;
    // The same split budgetSolve carries, repeated here because this is the block a
    // consumer reads first: extracted is the count the cover's prediction was about,
    // qex_yield is extracted/predicted, post_gain is delivered/extracted.
    std::string actualScope = "extracted";
    if (solve.actualIncludesHoleFaces)
        actualScope += "+hole-fill";
    if (solve.actualIncludesMirrorFaces)
        actualScope += "+mirror";
    actualScope += "+cleanup";
    out << "{\"requested\":" << options.targetQuads
        << ",\"actual\":" << quads
        << ",\"error\":" << std::setprecision(4) << error
        << ",\"withinTolerance\":" << (std::fabs(error) <= 0.05 ? "true" : "false")
        << ",\"faces\":" << outputStats.faces
        << ",\"face_error\":" << std::setprecision(4) << faceError
        << ",\"faces_within_tolerance\":" << (std::fabs(faceError) <= 0.05 ? "true" : "false");
    // The count split only exists when the run took the budget path; null says
    // "not measured" instead of a zero a reader would compare against.
    if (solve.present) {
        out << ",\"extracted\":" << solve.extracted
            << ",\"qex_yield\":" << std::setprecision(4) << solve.qexYield
            << ",\"qexYield\":" << solve.qexYield
            << ",\"post_gain\":" << solve.postGain
            << ",\"postGain\":" << solve.postGain
            << ",\"actual_scope\":\"" << actualScope << "\"";
    } else {
        out << ",\"extracted\":null,\"qex_yield\":null,\"qexYield\":null"
            << ",\"post_gain\":null,\"postGain\":null,\"actual_scope\":null";
    }
    // The two readings of "did the budget land", side by side.  withinTolerance above
    // (and faces_within_tolerance) is computed on the delivered counts; FR2 is
    // defined on the solve's own prediction (ARCHITECTURE section 1.2-3:
    // |predicted - requested| <= tolerance) and the two can disagree - a correct
    // prediction plus a yield loss reads as a miss, and the delivered count alone
    // cannot say which half moved.  Appended, not renamed: the historical keys keep
    // their meaning and the basis of withinTolerance is now stated in the payload.
    const double tolerance = 0.05;
    if (solve.present && options.targetQuads > 0) {
        const double predictionError = ((double)solve.predicted - (double)options.targetQuads)
            / (double)options.targetQuads;
        const char* predictionVerdict = std::fabs(predictionError) <= tolerance ? "true" : "false";
        out << ",\"predictionError\":" << std::setprecision(4) << predictionError
            << ",\"prediction_error\":" << predictionError
            << ",\"predictionWithinTolerance\":" << predictionVerdict
            << ",\"prediction_within_tolerance\":" << predictionVerdict;
    } else {
        out << ",\"predictionError\":null,\"prediction_error\":null"
            << ",\"predictionWithinTolerance\":null,\"prediction_within_tolerance\":null";
    }
    out << ",\"deliveryError\":" << std::setprecision(4) << error
        << ",\"delivery_error\":" << error
        << ",\"deliveryWithinTolerance\":" << (std::fabs(error) <= tolerance ? "true" : "false")
        << ",\"delivery_within_tolerance\":" << (std::fabs(error) <= tolerance ? "true" : "false")
        // Which side the un-suffixed key reads.  "delivery" today, and a reader that
        // wants the FR2 reading has predictionWithinTolerance right above.
        << ",\"withinToleranceBasis\":\"delivery\""
        << ",\"within_tolerance_basis\":\"delivery\""
        << ",\"mode\":\"" << (options.exactTargetQuads ? "solved" : "average-edge-length") << "\""
        << ",\"non_quads\":" << outputStats.nonQuads
        // A caller that reads withinTolerance:false has to decide what to do about
        // it, and the answer depends on which count missed: a face shortfall is what
        // the cover could not spend, while a quad shortfall with the faces on target
        // is the non-quads the cleanup passes left and no budget will fix.
        << ",\"suggestion\":\""
        << (std::fabs(error) <= 0.05
                   ? ""
                   : (std::fabs(faceError) <= 0.05
                             ? "the face count is within tolerance; the gap is the non-quad faces the cleanup passes left, not the budget"
                             : (error < 0.0
                                       ? "raise --target-quads; the cover could not spend the budget on this mesh at this density"
                                       : "lower --target-quads; the cover overshot the budget by more than the tolerance")))
        << "\""
        << "}";
    return out.str();
}

// What the run read that argv does not show.  Four environment variables change
// the geometry, the rest change only diagnostics, and the post-process fingerprint
// says which applied settings the result came out of.  A report that cannot
// restate them is not reproducible, however complete effective_params is.
std::string runConfigJson(unsigned long long postProcessFingerprint)
{
    std::ostringstream out;
    out << "{\"env\":{";
    const std::vector<AutoRemesher::EnvironmentRead> reads = AutoRemesher::environmentReads();
    for (size_t index = 0; index < reads.size(); ++index) {
        if (index > 0)
            out << ",";
        out << "\"" << jsonEscape(reads[index].name) << "\":";
        if (reads[index].present)
            out << "\"" << jsonEscape(reads[index].value) << "\"";
        else
            out << "null";
    }
    out << "},\"postProcessFingerprint\":" << postProcessFingerprint
        // The sparse Cholesky backend is part of the run's identity: a threaded
        // PARDISO factorization is not bit-reproducible, so an OBJ hash cannot be
        // compared across builds without knowing which solver produced it.
        << ",\"solver\":{\"name\":\"" << jsonEscape(AutoRemesher::sparseCholeskyBackendName())
        << "\",\"threads\":" << AutoRemesher::sparseCholeskyBackendThreads()
        << ",\"minSize\":" << AutoRemesher::sparseCholeskyMinimumSize() << "}}";
    return out.str();
}

// Every knob as the run actually used it: after --preset, after --preset-file,
// after the command line.  Keys keep the CLI spellings so a caller can diff this
// block against the command line it sent instead of reading the source.
std::string effectiveParamsJson(const Options& options)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out << "{\"targetQuads\":" << options.targetQuads
        << ",\"adaptivity\":" << std::setprecision(4) << options.adaptivity
        << ",\"anisotropy\":" << options.anisotropy
        << ",\"sharpEdgeDegrees\":" << options.sharpEdgeDegrees
        << ",\"smoothNormalDegrees\":" << options.smoothNormalDegrees
        << ",\"edgeScaling\":" << options.edgeScaling
        << ",\"preset\":\"" << jsonEscape(options.preset) << "\""
        << ",\"exactTargetQuads\":" << (options.exactTargetQuads ? "true" : "false")
        << ",\"relativeTolerance\":" << (options.relativeTolerance ? "true" : "false")
        << ",\"keepIslandFraction\":" << options.keepIslandFraction
        << ",\"weldPatches\":" << (options.weldPatches ? "true" : "false")
        << ",\"gradedHoles\":" << (options.gradedHoles ? "true" : "false")
        << ",\"projectedCaps\":" << (options.projectedCaps ? "true" : "false")
        << ",\"localRemesh\":" << (options.localRemesh ? "true" : "false")
        << ",\"cleanDegenerate\":" << (options.cleanDegenerate ? "true" : "false")
        << ",\"sealClosedInputHoles\":" << (options.sealClosedInputHoles ? "true" : "false")
        << ",\"maxAspect\":" << options.maxAspect
        << ",\"threads\":" << options.threads
        << ",\"uvMode\":\"" << jsonEscape(options.uvMode) << "\""
        << ",\"uvPackItems\":\"" << (options.uvPackItemFaces > 0 ? "face" : (options.uvPacking ? "chart" : "none")) << "\""
        << ",\"writeUvs\":" << (options.writeUvs ? "true" : "false")
        << ",\"writeNormals\":" << (options.writeNormals ? "true" : "false")
        << ",\"symmetryMode\":\"" << jsonEscape(options.symmetryMode) << "\""
        << ",\"symmetryKeepPositive\":" << (options.symmetryKeepPositive ? "true" : "false")
        << ",\"symmetryAxis\":\"" << symmetryAxisName(options.symmetryAxis) << "\""
        << ",\"symmetryPlane\":" << std::setprecision(6) << options.symmetryPlane
        << ",\"symmetryTolerance\":" << options.symmetryTolerance
        << ",\"unitHint\":\"" << jsonEscape(options.unitHint.empty() ? "guess" : options.unitHint) << "\""
        << ",\"uvMargin\":" << std::setprecision(6) << (options.uvMarginSet ? options.uvMargin : -1.0)
        << ",\"uvPackRepairs\":" << options.uvPackRepairs
        << ",\"twistRelax\":" << options.twistRelax
        << ",\"twistRelaxStrength\":" << std::setprecision(3) << options.twistRelaxStrength
        << ",\"flowMetrics\":" << (options.measureFlow ? "true" : "false")
        // The knobs the first version of this block forgot.  Each one is pushed to
        // a core setter by configureRemesher(), so leaving it out meant the report
        // could not reproduce the run it described: replaying effective_params
        // produced a different solve (coverAttempts/curlMode), a different UV
        // repair budget (uvSplitSelfOverlap/uvOverlapTarget), or a different flow
        // block (featureDegrees).  tools/gen_cli_spec.py --check now fails when a
        // flag marked pushedToCore is neither echoed here nor classified as a
        // run-only spelling.
        << ",\"coverAttempts\":" << options.coverAttempts
        // The extraction yield the budget was solved against.  Always echoed: the
        // default is the library's 1.0, and a run whose count moved because the
        // caller changed it has to say so here.
        << ",\"assumeYield\":" << std::setprecision(4) << options.assumeYield
        << ",\"candidateBudgetGate\":" << (options.candidateBudgetGate ? "true" : "false")
        // Echoed as the spelling the flag takes, not the internal int: this block
        // exists so a caller can diff it against the command line it sent.
        << ",\"curlMode\":\"" << (options.curlMode > 0 ? "angle-v" : "full") << "\""
        << ",\"uvSplitSelfOverlap\":" << (options.uvSplitSelfOverlap ? "true" : "false")
        << ",\"uvOverlapTarget\":" << std::setprecision(3) << options.uvOverlapTarget
        << ",\"featureDegrees\":" << std::setprecision(3) << options.featureDegrees
        << ",\"upsampleSmooth\":" << (options.upsampleSmooth ? "true" : "false")
        << ",\"upsampleLevels\":" << (options.upsampleSmooth ? options.upsampleLevels : 0)
        << ",\"measureDeviation\":" << (options.measureDeviation ? "true" : "false")
        << ",\"materialBoundaries\":" << (options.materialBoundaries ? "true" : "false")
        << ",\"intent\":\"" << jsonEscape(options.intent) << "\""
        << ",\"intentMap\":\"" << jsonEscape(options.intentMapSpec) << "\""
        // Inputs, echoed as presence only: a path is not portable and not the
        // caller's business, but "a density map was in play" is what makes two
        // otherwise identical effective_params blocks differ.
        << ",\"densityMap\":" << ((!options.densityMapPath.empty() || options.densityFromVertexColor) ? "true" : "false")
        << ",\"skinMap\":" << (!options.skinMapPath.empty() ? "true" : "false")
        << ",\"transferSkinning\":" << (options.transferSkinning ? "true" : "false")
        << ",\"uvPaddingPx\":" << options.uvPaddingPx
        << ",\"uvRelax\":" << options.uvRelax
        << ",\"bakeResolution\":" << options.bakeResolution
        << ",\"uvPackByMaterial\":" << (options.uvPackByMaterial ? "true" : "false")
        << ",\"bakeTextures\":" << (options.bakeTextures ? "true" : "false")
        << ",\"outputFormat\":\"" << jsonEscape(options.outputFormat) << "\""
        << "}";
    return out.str();
}

void reportTargetHealth(const Options& options, size_t requested, size_t actual,
    const AutoRemesher::HoleStats& holes,
    std::vector<std::string>* suggestions = nullptr)
{
    if (holes.ignored > 0) {
        std::ostringstream message;
        message << holes.ignored
                << " hole(s) were left open";
        if (holes.openBoundaryLoopsSkipped > 0) {
            // Not every open loop is a missed hole: on an open mesh the loops that
            // follow the input's own border are the shape and must stay open.  Say
            // both numbers so the warning is not read as "the extractor failed".
            message << " (" << holes.openBoundaryLoopsSkipped
                    << " of them follow the input's own border and are meant to stay open)";
        }
        message << ": a boundary loop longer than 65 edges is only sealed "
                << "with --projected-caps, or automatically when the input was closed "
                << "(--no-seal-closed-holes turns that off)";
        emitWarning(options, "holes_left_open", message.str(), (long long)holes.ignored);
    }
    if (requested > 0) {
        const double error = ((double)actual - (double)requested) / (double)requested;
        if (std::fabs(error) > 0.10) {
            std::ostringstream message;
            message.setf(std::ios::fixed);
            message.precision(1);
            message << "actual quads " << actual << " vs requested " << requested
                    << " (" << (error * 100.0) << "%)";
            if (options.exactTargetQuads)
                message << "; the exact path missed its +/-5% window on this input";
            else
                message << "; --exact-target-quads solves the cover scale from the budget "
                        << "and lands within about +/-5%";
            emitWarning(options, "target_quads_off", message.str(), (long long)actual);
        }
    }
}

// A small budget cannot land its count: below about 12000 the cover has too few
// faces to solve a scale against, and the result overshoots.  The consumer asked
// for this to be said out loud, with the number the run actually produced, so a
// 1500 that came back at 1666 is a known limit instead of a bug report.
void reportBudgetOvershoot(const Options& options, size_t requested, size_t faces,
    std::vector<std::string>* suggestions)
{
    if (0 == requested || requested >= 12000 || 0 == faces)
        return;
    const double overshoot = ((double)faces - (double)requested) / (double)requested;
    if (overshoot <= 0.08)
        return;
    std::ostringstream message;
    message.setf(std::ios::fixed);
    message.precision(1);
    message << "budget overshoot: " << faces << " face(s) for a " << requested
            << " budget (+" << (overshoot * 100.0) << "%). Below about 12000 the cover cannot "
            << "land the count; a 20000 target comes back at -2.3% and can be decimated afterwards";
    const std::string suggestion = "run --target-quads 20000 then decimate; small budgets overshoot by design";
    emitWarning(options, "budget_overshoot", message.str(), (long long)faces, suggestion);
    if (nullptr != suggestions)
        suggestions->push_back(suggestion);
}

// R1: the two layout warnings, each with the number that makes it actionable and
// the switch that fixes it.  The suggestion strings ride on the warning events and
// in result.suggestions, so a batch runner sees them once, in order.
void reportUvHealth(const Options& options, bool haveUvStats, const AutoRemesher::UvStats& stats,
    const char* packItems, std::vector<std::string>* suggestions,
    const AutoRemesher::UvPackResult& pack)
{
    if (!haveUvStats)
        return;
    if (0 == strcmp(packItems, "face") && stats.islands > 10000) {
        std::ostringstream message;
        message.setf(std::ios::fixed);
        message.precision(1);
        message << "seam on every edge: --uv-pack-items face gave each of the " << stats.islands
                << " islands its own box, so the layout has " << stats.seams << " seam edge(s) ("
                << stats.seamsPer1kFaces << " per 1000 faces). A texture painted across the "
                << "surface shows a border on every face; --uv-pack-items chart cuts only where the "
                << "cover changes chart";
        const std::string suggestion = "use --uv-pack-items chart when a texture has to cross "
                                       "faces; face packing is for per-face materials and single-face bakes";
        emitWarning(options, "seam_on_every_edge", message.str(), (long long)stats.seams, suggestion);
        if (nullptr != suggestions)
            suggestions->push_back(suggestion);
    }
    // R21: the seam budget is a hard constraint, so breaking it is a warning even
    // when the overlap target was met - "overlapTargetReached: true" used to be the
    // only thing said about a layout with 842 seams per 1000 faces.  The message
    // names which side gave way, because the two need different responses: a chart
    // cut that is over budget needs a coarser cover, a repair that spent the budget
    // needs --uv-pack-repairs lowered.
    if (pack.seamBudgetExceeded) {
        std::ostringstream message;
        message.setf(std::ios::fixed);
        message.precision(1);
        message << "seam budget exceeded: " << pack.seams << " seam edge(s), "
                << pack.seamsPer1kFaces << " per 1000 faces against a budget of "
                << AutoRemesher::UvSeamBudgetPer1kFaces << " (+"
                << pack.seamBudgetOvershootPct << "%); overlap "
                << pack.overlapAfter << "% vs target " << pack.overlapTarget << "% ("
                << (pack.overlapTargetReached ? "target reached" : "target missed") << ")";
        if (pack.seamBudgetDecision == "chart_cut_over_budget") {
            message << "; the chart cut alone already costs " << pack.firstAttemptSeamsPer1k
                    << " per 1000 faces before any repair, so the cuts, not the packing, are the "
                       "cause - the seam budget gives way and the overlap target is reported as it is";
            const std::string suggestion = "raise the quad budget or lower --adaptivity so the cover "
                                           "cuts fewer charts, or accept the cost and pass a coarser "
                                           "--target-quads: the budget counts chart seams, and a chart "
                                           "cut cannot be repaired back under it";
            emitWarning(options, "seam_budget_exceeded", message.str(),
                (long long)pack.seamsPer1kFaces, suggestion);
            if (nullptr != suggestions)
                suggestions->push_back(suggestion);
        } else {
            message << "; the seam budget is the one that gave way";
            const std::string suggestion = "lower --uv-pack-repairs so the repair stops cutting "
                                           "before the seam budget, or use --uv-pack-items chart with a "
                                           "larger --target-quads so the charts are bigger and fewer";
            emitWarning(options, "seam_budget_exceeded", message.str(),
                (long long)pack.seamsPer1kFaces, suggestion);
            if (nullptr != suggestions)
                suggestions->push_back(suggestion);
        }
    }
    if (0 == strcmp(packItems, "chart") && stats.overlapPct > 1.0) {
        std::ostringstream message;
        message.setf(std::ios::fixed);
        message.precision(1);
        message << "chart overlap high: " << stats.overlapPct
                << "% of the covered UV cells are claimed by more than one face ("
                << stats.chartCount << " chart(s), " << stats.islands << " island(s)), so those "
                << "texels smear in a bake";
        const std::string suggestion = "raise --uv-pack-repairs (each extra pass splits the faces "
                                       "that overlapped and repacks) or use --uv-pack-items face";
        emitWarning(options, "chart_overlap_high", message.str(), (long long)stats.overlapPct,
            suggestion);
        if (nullptr != suggestions)
            suggestions->push_back(suggestion);
    }
}

// R4: a shell that splits off is the failure a modelling workflow notices first,
// and the retry that fixes it is one flag away.  The message names the measured
// numbers rather than the rule, because "2 shells" alone does not say whether a
// weld would have helped.
void reportShellHealth(const Options& options, size_t inputComponents, size_t outputShells,
    std::vector<std::string>* suggestions)
{
    if (outputShells <= 1)
        return;
    std::ostringstream message;
    message << "output has " << outputShells << " shell(s) (extraction gave " << inputComponents
            << " island(s)): the surface is not connected, so a bake, a smoothing pass and a "
            << "deform all split with it";
    const std::string suggestion = "retry --anisotropy 0.5: measured 2 shells / 3 boundary loops -> "
                                   "1 shell / 0 boundaries, crease coverage 69.8% -> 76.0%, 13% faster";
    emitWarning(options, "shell_split", message.str(), (long long)outputShells, suggestion);
    if (nullptr != suggestions)
        suggestions->push_back(suggestion);
}

// R9: the ring metric is the one number that is not linear in the defect count.
// A ring closes only when every face on it is a quad shared on both sides, so a
// single leftover triangle anywhere on a loop that wraps the whole shell opens it:
// measured 2.8% closed at 568 non-quads on 29,204 quads, and 2.5% at 16 non-quads
// on 31,572 - fewer defects, longer rings, same reading.  Saying that here is the
// difference between "the tool cannot close rings" and "this is what closes them".
void reportRingHealth(const Options& options, const AutoRemesher::FlowStats& flow,
    size_t nonQuads, std::vector<std::string>* suggestions)
{
    if (0 == flow.quadFaces || flow.ringClosedFacePct >= 60.0)
        return;
    std::ostringstream message;
    message.setf(std::ios::fixed);
    message.precision(1);
    message << "ring closure low: " << flow.ringClosedFacePct << "% of the " << flow.quadFaces
            << " quad(s) sit in a closed edge ring (" << flow.ringComponents << " ring(s), "
            << flow.openSteps << " open step(s))";
    if (nonQuads > 0) {
        message << "; " << nonQuads
                << " face(s) are not quads, and every edge they share with a quad is where a ring "
                   "stops, so the count has to reach 0 before the percentage can reach the target";
    }
    const std::string suggestion = nonQuads > 0
        ? "rings close only on an all-quad, watertight shell: pair the leftover triangles and "
          "pentagons (--local-remesh runs the patch requadrangulation) before reading this number"
        : "all faces are already quads; open rings remain only where boundary loops or crossed "
          "singularity twists interrupt quad strips";
    emitWarning(options, "ring_closure_low", message.str(), (long long)flow.ringClosedFacePct,
        suggestion);
    if (nullptr != suggestions)
        suggestions->push_back(suggestion);
}

// What --check-only recommends, and why.  The point of the advice block is that
// a batch runner does not have to pay for a full remesh to find out that the
// file it was handed needs --projected-caps: every field here is derived from the
// input alone, and the reason string is what a human reads when the advice
// disagrees with their own judgement.

Advisory buildAdvisory(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles,
    const AutoRemesher::TopologyStats& stats)
{
    Advisory advice;
    advice.weldPatches = stats.components > 1;
    advice.expectHoles = stats.boundaryLoops > 0;

    // One pass over the triangle edges: dihedral angle for the crease share, and
    // the boundary edge graph for the longest open loop.
    std::map<std::pair<size_t, size_t>, std::vector<size_t>> edgeTriangles;
    std::vector<AutoRemesher::Vector3> faceNormals(triangles.size());
    for (size_t index = 0; index < triangles.size(); ++index) {
        const auto& triangle = triangles[index];
        if (triangle.size() < 3)
            continue;
        const AutoRemesher::Vector3& a = vertices[triangle[0]];
        const AutoRemesher::Vector3& b = vertices[triangle[1]];
        const AutoRemesher::Vector3& c = vertices[triangle[2]];
        AutoRemesher::Vector3 normal = AutoRemesher::Vector3::crossProduct(b - a, c - a);
        const double length = normal.length();
        faceNormals[index] = length > 0.0 ? normal * (1.0 / length) : AutoRemesher::Vector3();
        for (size_t i = 0; i < 3; ++i) {
            const size_t first = triangle[i];
            const size_t second = triangle[(i + 1) % 3];
            const auto edge = first < second ? std::make_pair(first, second)
                                             : std::make_pair(second, first);
            edgeTriangles[edge].push_back(index);
        }
    }
    size_t measuredEdges = 0;
    size_t sharpEdges = 0;
    std::map<size_t, std::vector<size_t>> boundaryNeighbors;
    for (const auto& it : edgeTriangles) {
        if (it.second.size() > 2)
            continue;
        ++measuredEdges;
        if (2 == it.second.size()) {
            const double cosine = AutoRemesher::Vector3::dotProduct(
                faceNormals[it.second[0]], faceNormals[it.second[1]]);
            const double degrees = std::acos(std::max(-1.0, std::min(1.0, cosine))) * 180.0 / 3.14159265358979323846;
            if (degrees > 40.0)
                ++sharpEdges;
        } else {
            boundaryNeighbors[it.first.first].push_back(it.first.second);
            boundaryNeighbors[it.first.second].push_back(it.first.first);
        }
    }
    advice.sharpEdgeShare = measuredEdges > 0 ? (double)sharpEdges / (double)measuredEdges : 0.0;
    // A crease-heavy model wants the hard-surface point: the preset marks more
    // edges sharp and lets density follow curvature less, which is what keeps flat
    // panels evenly dense.
    advice.preset = advice.sharpEdgeShare > 0.05 ? "hard-surface" : "organic";

    // Longest boundary walk, by degree-2 chaining: the graded hole filler gives up
    // above 65 edges unless projected caps are allowed, so that number is the
    // advice threshold, not a guess.
    std::set<size_t> visited;
    for (const auto& it : boundaryNeighbors) {
        if (visited.end() != visited.find(it.first))
            continue;
        size_t length = 0;
        size_t current = it.first;
        while (visited.end() == visited.find(current)) {
            visited.insert(current);
            ++length;
            size_t next = current;
            bool advanced = false;
            for (const size_t candidate : boundaryNeighbors[current]) {
                if (visited.end() == visited.find(candidate)) {
                    next = candidate;
                    advanced = true;
                    break;
                }
            }
            if (!advanced)
                break;
            current = next;
        }
        advice.longestBoundaryLoop = std::max(advice.longestBoundaryLoop, length);
    }
    advice.projectedCaps = advice.longestBoundaryLoop > 65;

    std::ostringstream reason;
    reason.setf(std::ios::fixed);
    reason.precision(1);
    if (advice.expectHoles)
        reason << stats.boundaryLoops << " open boundary loop(s), longest " << advice.longestBoundaryLoop
               << " edge(s); the output keeps a boundary unless the hole is small enough to fill";
    else
        reason << "closed shell, no boundary to fill";
    if (advice.weldPatches)
        reason << "; " << stats.components
               << " component(s) means each is remeshed as its own island, so --weld-patches keeps them joined";
    if (advice.projectedCaps)
        reason << "; a loop above 65 edges is only sealed with --projected-caps";
    reason << "; " << sharpEdges << " of " << measuredEdges << " edges are creases, preset "
           << advice.preset;
    advice.reason = reason.str();
    return advice;
}

} // namespace cli
