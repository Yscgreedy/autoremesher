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
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#ifndef AR_VERSION
#define AR_VERSION "1.4.0"
#endif

#include <oneapi/tbb/global_control.h>

#include "cli_internal.h"
#include "cli_mesh_weld.h"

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
        if (sink->json) {
            JsonValue event = JsonValue::makeObject();
            event.set("type", JsonValue::makeString("abort"));
            event.set("phase", JsonValue::makeString(nullptr != status ? status : ""));
            emitLine(dumpJson(event));
        }
        if (!sink->temporaryOutput.empty())
            std::remove(sink->temporaryOutput.c_str());
    }
    std::_Exit(130);
}

// Cancel-only handler.  A run that reports no progress - a plain run without
// --json/--progress, or an --auto-select search instance - still has to notice
// SIGINT: the signal handler only sets the flag (see loadInputStage), and a
// progress callback is the only place that reads it.  Every run installs one of the two
// handlers for exactly that reason; this one writes nothing, so it cannot change
// a normal run's output.
void reportCancelOnly(void* tag, [[maybe_unused]] float progress, const char* status)
{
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
    std::scoped_lock lock(sink->mutex);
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
        JsonValue event = JsonValue::makeObject();
        event.set("type", JsonValue::makeString("progress"));
        event.set("value", JsonValue::makeFixed(value, 4));
        event.set("status", JsonValue::makeString(statusText));
        emitLine(dumpJson(event));
    }
    if (sink->human) {
        fprintf(stderr, "\r[%5.1f%%] %-40s", value * 100.0, statusText.c_str());
        fflush(stderr);
    }
}

std::string phaseReportJson(std::span<const std::string> lines)
{
    JsonValue out = JsonValue::makeObject();
    out.set("type", JsonValue::makeString("report"));
    JsonValue arr = JsonValue::makeArray();
    for (const std::string& line : lines)
        arr.push(JsonValue::makeString(line));
    out.set("lines", std::move(arr));
    return dumpJson(out);
}

namespace {

    std::string_view exportStageName(ExportFileStage stage)
    {
        switch (stage) {
        case ExportFileStage::OpenTemp:
            return "open-temp";
        case ExportFileStage::WriteTemp:
            return "write-temp";
        case ExportFileStage::FlushTemp:
            return "flush-temp";
        case ExportFileStage::ReplaceOutput:
            return "replace-output";
        case ExportFileStage::None:
            return {};
        }
        return {};
    }

    JsonValue makeErrorEvent(std::string_view message)
    {
        JsonValue out = JsonValue::makeObject();
        out.set("type", JsonValue::makeString("error"));
        out.set("message", JsonValue::makeString(message));
        return out;
    }

} // namespace

std::string errorEvent(std::string_view message)
{
    return dumpJson(makeErrorEvent(message));
}

void emitExportError(const Options& options, const std::string& message, const ExportFileError& failure)
{
    const std::string_view stage = exportStageName(failure.stage);
    if (stage.empty()) {
        if (options.json)
            emitLine(errorEvent(message));
        fprintf(stderr, "error: %s\n", message.c_str());
        return;
    }

    const int number = failure.errorNumber;
    const std::string osMessage = number > 0
        ? std::generic_category().message(number)
        : std::string {};
    if (options.json) {
        JsonValue detail = JsonValue::makeObject();
        detail.set("stage", JsonValue::makeString(stage));
        if (number > 0) {
            detail.set("errno", JsonValue::makeInt(number));
            detail.set("osMessage", JsonValue::makeString(osMessage));
        }
        JsonValue event = makeErrorEvent(message);
        event.set("fileError", std::move(detail));
        emitLine(dumpJson(event));
    }
    if (number > 0)
        fprintf(stderr, "error: %s [%.*s, errno %d: %s]\n", message.c_str(),
            static_cast<int>(stage.size()), stage.data(), number, osMessage.c_str());
    else
        fprintf(stderr, "error: %s [%.*s]\n", message.c_str(), static_cast<int>(stage.size()), stage.data());
}

void stderrLogSink([[maybe_unused]] int level, const char* message)
{
    if (nullptr == message)
        return;
    fputs(message, stderr);
    fflush(stderr);
}

JsonValue topologyJson(const AutoRemesher::TopologyStats& stats)
{
    JsonValue out = JsonValue::makeObject();
    out.set("vertices", JsonValue::makeUInt(stats.vertices));
    out.set("faces", JsonValue::makeUInt(stats.faces));
    out.set("quads", JsonValue::makeUInt(stats.quads));
    out.set("nonQuads", JsonValue::makeUInt(stats.nonQuads));
    out.set("triangles", JsonValue::makeUInt(stats.triangles));
    out.set("boundaryEdges", JsonValue::makeUInt(stats.boundaryEdges));
    out.set("boundaryLoops", JsonValue::makeUInt(stats.boundaryLoops));
    out.set("nonManifoldEdges", JsonValue::makeUInt(stats.nonManifoldEdges));
    out.set("components", JsonValue::makeUInt(stats.components));
    out.set("degenerateFaces", JsonValue::makeUInt(stats.degenerateFaces));
    out.set("inconsistentWindingEdges", JsonValue::makeUInt(stats.inconsistentWindingEdges));
    out.set("nonOrientableComponents", JsonValue::makeUInt(stats.nonOrientableComponents));
    // #190 Stage 1 item 3: the genus is what the --simplify-genus pass exists to
    // move, so every topology block reports it rather than only the handle dump.
    out.set("genus", JsonValue::makeFixed(stats.genusTotal, 3));
    out.set("genusWellDefined", JsonValue::makeBool(stats.genusWellDefined));
    return out;
}

JsonValue deviationJson(const AutoRemesher::DeviationStats& stats)
{
    JsonValue out = JsonValue::makeObject();
    out.set("samples", JsonValue::makeUInt(stats.samples));
    out.set("unresolved", JsonValue::makeUInt(stats.unresolved));
    out.set("mean", JsonValue::makeFixed(stats.mean, 6));
    out.set("rms", JsonValue::makeFixed(stats.rms, 6));
    out.set("p50", JsonValue::makeFixed(stats.p50, 6));
    out.set("p95", JsonValue::makeFixed(stats.p95, 6));
    out.set("p99", JsonValue::makeFixed(stats.p99, 6));
    out.set("max", JsonValue::makeFixed(stats.max, 6));
    out.set("diag", JsonValue::makeFixed(stats.diag, 6));
    out.set("rmsPctDiag", JsonValue::makeFixed(stats.rmsPctDiag, 4));
    out.set("p95PctDiag", JsonValue::makeFixed(stats.p95PctDiag, 4));
    out.set("p99PctDiag", JsonValue::makeFixed(stats.p99PctDiag, 4));
    out.set("maxPctDiag", JsonValue::makeFixed(stats.maxPctDiag, 4));
    if (stats.haveBidirectional) {
        out.set("reverseSamples", JsonValue::makeUInt(stats.reverseSamples));
        out.set("reverseMean", JsonValue::makeFixed(stats.reverseMean, 6));
        out.set("reverseRms", JsonValue::makeFixed(stats.reverseRms, 6));
        out.set("reverseP95", JsonValue::makeFixed(stats.reverseP95, 6));
        out.set("reverseP99", JsonValue::makeFixed(stats.reverseP99, 6));
        out.set("reverseMax", JsonValue::makeFixed(stats.reverseMax, 6));
        out.set("symmetricRms", JsonValue::makeFixed(stats.symmetricRms, 6));
        out.set("symmetricRmsPctDiag", JsonValue::makeFixed(stats.symmetricRmsPctDiag, 4));
        out.set("hausdorff", JsonValue::makeFixed(stats.hausdorff, 6));
        out.set("hausdorffPctDiag", JsonValue::makeFixed(stats.hausdorffPctDiag, 4));
    }
    if (stats.haveNormalDeviation) {
        out.set("normalP50Deg", JsonValue::makeFixed(stats.normalP50Deg, 3));
        out.set("normalP95Deg", JsonValue::makeFixed(stats.normalP95Deg, 3));
    }
    if (stats.haveVolume) {
        out.set("inputVolume", JsonValue::makeFixed(stats.inputVolume, 6));
        out.set("outputVolume", JsonValue::makeFixed(stats.outputVolume, 6));
        out.set("volumeErrorPct", JsonValue::makeFixed(stats.volumeErrorPct, 4));
    }
    if (stats.haveSubd1Deviation) {
        out.set("subd1Rms", JsonValue::makeFixed(stats.subd1Rms, 6));
        out.set("subd1RmsPctDiag", JsonValue::makeFixed(stats.subd1RmsPctDiag, 4));
        out.set("subd1Max", JsonValue::makeFixed(stats.subd1Max, 6));
        out.set("subd1MaxPctDiag", JsonValue::makeFixed(stats.subd1MaxPctDiag, 4));
    }
    return out;
}

JsonValue phasesJson(std::span<const AutoRemesher::PhaseTiming> timings)
{
    JsonValue out = JsonValue::makeArray();
    for (const AutoRemesher::PhaseTiming& timing : timings) {
        JsonValue item = JsonValue::makeObject();
        item.set("name", JsonValue::makeString(timing.name));
        item.set("ms", JsonValue::makeFixed(timing.milliseconds, 3));
        item.set("accumulated", JsonValue::makeBool(timing.accumulated));
        out.push(std::move(item));
    }
    return out;
}

// A warning is what turns a number the pipeline absorbed into something the caller
// can act on.  The suggestion is part of the event, not a second event: a warning
// a caller can only read cannot be acted on, and one that arrives as two lines can
// be missed when a batch runner keeps only the last one.
void emitWarning(const Options& options, const char* code, std::string_view message, long long value,
    std::string_view suggestion)
{
    // --quiet silences the human narration, not the one warning that asks the caller
    // to change the command line: a deprecated spelling disappears in a later
    // release, and a run that kept it cannot learn that from a suppressed line.  The
    // exemption is named by code rather than by "severity" so it stays a small,
    // auditable list (today: the M15 deprecation notice).
    const bool alwaysSpoken = 0 == std::strcmp(code, "deprecated_flag");
    if (options.json) {
        JsonValue event = JsonValue::makeObject();
        event.set("type", JsonValue::makeString("warning"));
        event.set("code", JsonValue::makeString(code));
        event.set("value", JsonValue::makeInt(value));
        event.set("message", JsonValue::makeString(message));
        if (!suggestion.empty())
            event.set("suggestion", JsonValue::makeString(suggestion));
        emitLine(dumpJson(event));
    }
    if (!options.quiet || alwaysSpoken) {
        if (suggestion.empty())
            fprintf(stderr, "warning: %.*s\n", static_cast<int>(message.size()), message.data());
        else
            fprintf(stderr, "warning: %.*s | suggestion: %.*s\n",
                static_cast<int>(message.size()), message.data(),
                static_cast<int>(suggestion.size()), suggestion.data());
    }
}

namespace {

    bool isReportDestination(const std::filesystem::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file)
            return false;
        const int first = file.peek();
        if (file.eof())
            return !file.bad();
        if (first != '{')
            return false;
        std::string line;
        if (!std::getline(file, line) || file.peek() != std::char_traits<char>::eof())
            return false;
        JsonValue previous;
        if (!parseJson(line, &previous, nullptr))
            return false;
        const JsonValue* type = previous.find("type");
        return type && type->asString() == "result" && previous.find("output")
            && (previous.find("topology") || previous.find("multiMesh"));
    }

    bool writeReportFile(const std::filesystem::path& path, std::string_view payload)
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        const auto status = fs::symlink_status(path, ec);
        if (status.type() != fs::file_type::not_found
            && (!fs::is_regular_file(status) || !isReportDestination(path)))
            return false;

        // Claim private staging on the same filesystem rather than opening a
        // predictable .tmp file that may belong to another run.
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        fs::path staging;
        for (int attempt = 0; attempt < 8; ++attempt) {
            staging = path.parent_path()
                / (".ar-report-" + std::to_string(stamp) + "-" + std::to_string(attempt));
            if (fs::create_directory(staging, ec))
                break;
            if (ec && ec != std::errc::file_exists)
                return false;
            staging.clear();
        }
        if (staging.empty())
            return false;

        const fs::path temporary = staging / "report";
        std::ofstream file(temporary, std::ios::binary);
        file.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        file.put('\n');
        file.close();
        bool written = false;
        if (file) {
            // Do not remove the destination and retry after a failed rename:
            // the caller may have a prior, valid report at this path.
            fs::rename(temporary, path, ec);
            written = !ec;
        }
        if (!written)
            fs::remove(temporary, ec);
        fs::remove(staging, ec);
        return written;
    }

} // namespace

int emitResult(const Options& options, const JsonValue& payload)
{
    const std::string text = dumpJson(payload);
    if (!options.reportPath.empty() && !writeReportFile(options.reportPath, text)) {
        const std::string message = "cannot write --report file " + displayPath(options.reportPath)
            + "; use a writable path dedicated to this report";
        if (options.json)
            emitLine(errorEvent(message));
        fprintf(stderr, "error: %s\n", message.c_str());
        return 3;
    }
    if (options.json)
        emitLine(text);
    return 0;
}

void reportInputHealth(const Options& options, const AutoRemesher::TopologyStats& stats, bool possibleGltfSeams)
{
    if (stats.boundaryEdges > 0) {
        std::ostringstream message;
        message << "input has " << stats.boundaryEdges << " boundary edge(s) in "
                << stats.boundaryLoops << " loop(s)";
        if (possibleGltfSeams)
            message << " in the imported indices; this count does not establish a physical opening";
        else
            message << "; remeshing does not stitch input boundaries, so the output keeps a boundary there";
        emitWarning(options, "input_open_boundary", message.str(), (long long)stats.boundaryEdges);
        if (possibleGltfSeams) {
            emitWarning(options, "input_gltf_possible_attribute_seams",
                "all indexed boundary edges form exact opposing pairs at attribute changes in the selected glTF mesh; "
                "comparing exact positions gives one closed shell without changing the input",
                static_cast<long long>(stats.boundaryEdges),
                "compare --check-only --weld-input-tolerance 0.000001 and verify the seams are intended to join before remeshing");
        }
    }
    if (stats.nonManifoldEdges > 0) {
        std::ostringstream message;
        message << "input has " << stats.nonManifoldEdges
                << " non-manifold edge(s) (more than two faces); faces around them may be dropped";
        emitWarning(options, "input_non_manifold", message.str(), (long long)stats.nonManifoldEdges);
    }
    if (stats.nonOrientableComponents > 0) {
        std::ostringstream message;
        message << stats.nonOrientableComponents << " input component(s) cannot be oriented consistently";
        emitWarning(options, "input_non_orientable", message.str(), (long long)stats.nonOrientableComponents,
            "repair the surface connectivity; reversing faces alone cannot fix it");
    } else if (stats.inconsistentWindingEdges > 0) {
        std::ostringstream message;
        message << "input has " << stats.inconsistentWindingEdges
                << " shared edge(s) whose faces traverse them in the same direction; this can split one shell into islands";
        if (options.autoFixWinding && !options.checkOnly)
            message << " (measured before the requested winding repair)";
        const char* suggestion = !options.autoFixWinding
            ? "use --auto-fix-winding to unify the face winding before remeshing"
            : (options.checkOnly ? "inspect remaining face winding in the source mesh" : "");
        emitWarning(options, "input_inconsistent_winding", message.str(), (long long)stats.inconsistentWindingEdges,
            suggestion);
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
JsonValue qualityJson(const AutoRemesher::QualityStats& quality)
{
    JsonValue out = JsonValue::makeObject();
    out.set("poles_pct", JsonValue::makeFixed(quality.polesPct, 2));
    out.set("pole_count", JsonValue::makeUInt(quality.poleCount));
    out.set("interior_vertices", JsonValue::makeUInt(quality.interiorVertices));
    out.set("valence_max", JsonValue::makeUInt(quality.valenceMax));
    JsonValue hist = JsonValue::makeObject();
    hist.set("3", JsonValue::makeUInt(quality.valence3));
    hist.set("4", JsonValue::makeUInt(quality.valence4));
    hist.set("5", JsonValue::makeUInt(quality.valence5));
    hist.set("gt5", JsonValue::makeUInt(quality.valenceGt5));
    out.set("valence_hist", std::move(hist));
    JsonValue edgeLen = JsonValue::makeObject();
    edgeLen.set("min", JsonValue::makeFixed(quality.edgeLength.min, 9));
    edgeLen.set("p50", JsonValue::makeFixed(quality.edgeLength.p50, 9));
    edgeLen.set("p95", JsonValue::makeFixed(quality.edgeLength.p95, 9));
    edgeLen.set("max", JsonValue::makeFixed(quality.edgeLength.max, 9));
    out.set("edge_len", std::move(edgeLen));
    JsonValue aspect = JsonValue::makeObject();
    aspect.set("p50", JsonValue::makeFixed(quality.quadAspect.p50, 4));
    aspect.set("p95", JsonValue::makeFixed(quality.quadAspect.p95, 4));
    aspect.set("max", JsonValue::makeFixed(quality.quadAspect.max, 4));
    out.set("quad_aspect", std::move(aspect));
    JsonValue aspectArea = JsonValue::makeObject();
    aspectArea.set("max", JsonValue::makeFixed(quality.quadAspectAreaMax, 4));
    out.set("quad_aspect_area", std::move(aspectArea));
    out.set("zero_length_edges", JsonValue::makeUInt(quality.zeroLengthEdges));
    out.set("degenerate_faces", JsonValue::makeUInt(quality.degenerateFaces));
    return out;
}

// ---------------------------------------------------------------- identity
// The build this report came from, in the one line a bug report can quote.  A
// version string is not an identity: two binaries both said 1.2.0 and differed
// by a commit and a kilobyte, and a report that cites only the version points at

unsigned long long executableByteCount(const char* argv0)
{
    if (nullptr == argv0)
        return 0;
    std::ifstream stream(argv0, std::ios::binary | std::ios::ate);
    if (!stream)
        return 0;
    const std::streamoff size = stream.tellg();
    if (size <= 0)
        return 0;
    return static_cast<unsigned long long>(size);
}

std::string executableBytes(const char* argv0)
{
    return std::to_string(executableByteCount(argv0));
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
JsonValue handlesJson(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces)
{
    const auto makeVec3 = [](const AutoRemesher::Vector3& v) {
        JsonValue arr = JsonValue::makeArray();
        arr.push(JsonValue::makeFixed(v.x(), 9));
        arr.push(JsonValue::makeFixed(v.y(), 9));
        arr.push(JsonValue::makeFixed(v.z(), 9));
        return arr;
    };
    const std::vector<AutoRemesher::HandleComponent> handles
        = AutoRemesher::collectHandles(vertices, faces);
    JsonValue out = JsonValue::makeArray();
    for (const AutoRemesher::HandleComponent& component : handles) {
        JsonValue item = JsonValue::makeObject();
        item.set("firstFace", JsonValue::makeUInt(component.firstFace));
        item.set("generatorCount", JsonValue::makeUInt(component.generatorCount));
        item.set("truncated", JsonValue::makeBool(component.truncated));
        JsonValue bbox = JsonValue::makeArray();
        bbox.push(JsonValue::makeFixed(component.bboxMin.x(), 9));
        bbox.push(JsonValue::makeFixed(component.bboxMin.y(), 9));
        bbox.push(JsonValue::makeFixed(component.bboxMin.z(), 9));
        bbox.push(JsonValue::makeFixed(component.bboxMax.x(), 9));
        bbox.push(JsonValue::makeFixed(component.bboxMax.y(), 9));
        bbox.push(JsonValue::makeFixed(component.bboxMax.z(), 9));
        item.set("bbox", std::move(bbox));
        JsonValue gens = JsonValue::makeArray();
        for (const AutoRemesher::HandleGenerator& entry : component.generators) {
            JsonValue gen = JsonValue::makeObject();
            gen.set("loopEdges", JsonValue::makeUInt(entry.loopEdges));
            gen.set("min", makeVec3(entry.min));
            gen.set("max", makeVec3(entry.max));
            gens.push(std::move(gen));
        }
        item.set("generators", std::move(gens));
        out.push(std::move(item));
    }
    return out;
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

JsonValue uvStatsJson(const AutoRemesher::UvStats& stats, std::string_view mode,
    std::string_view packItems, const AutoRemesher::UvPackResult& pack, size_t faceCount)
{
    JsonValue out = JsonValue::makeObject();
    const auto setBoth = [&out](std::string_view camel, std::string_view snake, const JsonValue& v) {
        out.set(camel, v);
        out.set(snake, v);
    };
    const auto optUInt = [](bool have, size_t v) {
        return have ? JsonValue::makeUInt(v) : JsonValue::makeNull();
    };
    const double splitFacesPct = faceCount > 0
        ? 100.0 * static_cast<double>(pack.selfOverlapSplitFaces) / static_cast<double>(faceCount)
        : 0.0;

    out.set("mode", JsonValue::makeString(mode));
    setBoth("packItems", "pack_items", JsonValue::makeString(packItems));
    setBoth("islands", "uvIslands", JsonValue::makeUInt(stats.islands));
    setBoth("seams", "uvSeams", JsonValue::makeUInt(stats.seams));
    setBoth("seamsPer1kFaces", "seams_per_1k_faces", JsonValue::makeFixed(stats.seamsPer1kFaces, 2));
    out.set("haveSeamRegion", JsonValue::makeBool(stats.haveSeamRegion));
    setBoth("seamsPer1kFeature", "seams_per_1k_feature",
        JsonValue::makeOptionalFixed(stats.haveSeamRegion, stats.seamsPer1kFeature, 2));
    setBoth("seamsPer1kSmooth", "seams_per_1k_smooth",
        JsonValue::makeOptionalFixed(stats.haveSeamRegion, stats.seamsPer1kSmooth, 2));
    setBoth("seamFeatureRatioChartOnly", "seam_feature_ratio_chart_only",
        JsonValue::makeOptionalFixed(stats.haveSeamRegion, stats.seamFeatureRatioChartOnly, 3));
    out.set("seamFeatureFaces", optUInt(stats.haveSeamRegion, stats.featureFaces));
    out.set("seamSmoothFaces", optUInt(stats.haveSeamRegion, stats.smoothFaces));
    out.set("seamFeatureFacePct", JsonValue::makeOptionalFixed(stats.haveSeamRegion, stats.featureFacePct, 2));
    out.set("seamsFeature", optUInt(stats.haveSeamRegion, stats.seamsFeature));
    out.set("seamsSmooth", optUInt(stats.haveSeamRegion, stats.seamsSmooth));
    out.set("seamsMixed", optUInt(stats.haveSeamRegion, stats.seamsMixed));
    setBoth("coverageAnalytic", "coverage_analytic", JsonValue::makeFixed(stats.area, 6));
    setBoth("texelPerQuad", "texel_per_quad", JsonValue::makeFixed(stats.texelPerQuad, 2));
    out.set("texelRes", JsonValue::makeInt(static_cast<int>(AutoRemesher::UvTexelBudgetResolution)));
    setBoth("requiredRes16Texel", "required_res_16_texel",
        JsonValue::makeInt(static_cast<long long>(std::llround(stats.requiredRes16Texel))));
    out.set("area", JsonValue::makeFixed(stats.area, 6));
    setBoth("overlapPct", "overlap_pct", JsonValue::makeFixed(stats.overlapPct, 3));
    out.set("chart_count", JsonValue::makeUInt(stats.chartCount));
    setBoth("itemsPer1kFaces", "items_per_1k_faces", JsonValue::makeFixed(stats.itemsPer1kFaces, 2));
    setBoth("areaDistP99", "area_dist_p99", JsonValue::makeFixed(stats.areaDistP99, 4));
    out.set("areaDistP99AreaWeighted", JsonValue::makeFixed(stats.areaDistP99AreaWeighted, 4));
    setBoth("angleDistP99Deg", "angle_dist_p99_deg", JsonValue::makeFixed(stats.angleDistP99Deg, 4));
    out.set("angleDistP99WorstCornerDeg", JsonValue::makeFixed(stats.angleDistP99WorstCornerDeg, 4));
    setBoth("texelCv", "texel_cv", JsonValue::makeFixed(stats.texelCv, 4));
    out.set("texelCvArea", JsonValue::makeFixed(stats.texelCvArea, 4));
    setBoth("suggestedTexelRes16", "suggested_texel_res_16",
        JsonValue::makeInt(static_cast<long long>(AutoRemesher::suggestedTexelRes16(stats.requiredRes16Texel))));
    out.set("max_stretch", JsonValue::makeFixed(stats.maxStretch, 4));
    out.set("median_stretch", JsonValue::makeFixed(stats.medianStretch, 4));
    out.set("stray_triangles", JsonValue::makeUInt(stats.strayTriangles));
    out.set("bakeable", JsonValue::makeBool(uvLayoutBakeable(stats)));
    out.set("packed", JsonValue::makeBool(pack.ok));
    out.set("packed_charts", JsonValue::makeUInt(pack.packedCharts));
    out.set("pack_fill", JsonValue::makeFixed(pack.fillRatio, 4));
    out.set("pack_attempts", JsonValue::makeInt(pack.attempts));
    out.set("pack_split_charts", JsonValue::makeUInt(pack.splitCharts));
    out.set("pack_overlap_pct", JsonValue::makeFixed(pack.overlapPct, 3));
    out.set("pack_welded_vertices", JsonValue::makeUInt(pack.weldedVertices));
    setBoth("repairsSpent", "repairs_spent", JsonValue::makeInt(pack.repairsSpent));
    setBoth("overlapBefore", "overlap_before", JsonValue::makeFixed(pack.overlapBefore, 3));
    setBoth("overlapAfter", "overlap_after", JsonValue::makeFixed(pack.overlapAfter, 3));
    out.set("splitCharts", JsonValue::makeUInt(pack.splitCharts));
    out.set("selfOverlapSplitPieces", JsonValue::makeUInt(pack.selfOverlapSplitPieces));
    out.set("splitFaces", JsonValue::makeUInt(pack.selfOverlapSplitFaces));
    setBoth("splitFacesPct", "split_faces_pct", JsonValue::makeFixed(splitFacesPct, 3));
    setBoth("overlapIntraIslandPct", "overlap_intra_island_pct", JsonValue::makeFixed(stats.overlapIntraIslandPct, 3));
    setBoth("overlapCrossIslandPct", "overlap_cross_island_pct", JsonValue::makeFixed(stats.overlapCrossIslandPct, 3));
    out.set("overlapCells", JsonValue::makeUInt(stats.overlapCells));
    out.set("overlapIntraIslandCells", JsonValue::makeUInt(stats.overlapIntraIslandCells));
    out.set("overlapCrossIslandCells", JsonValue::makeUInt(stats.overlapCrossIslandCells));
    out.set("overlapIslands", JsonValue::makeUInt(stats.overlapIslands));
    out.set("packOverlapIntraIslandPct", JsonValue::makeFixed(pack.overlapIntraIslandPct, 3));
    out.set("packOverlapCrossIslandPct", JsonValue::makeFixed(pack.overlapCrossIslandPct, 3));
    out.set("overlapTarget", JsonValue::makeFixed(pack.overlapTarget, 3));
    out.set("overlapTargetReached", JsonValue::makeBool(pack.overlapTargetReached));
    out.set("pack_seams", JsonValue::makeUInt(pack.seams));
    out.set("pack_seams_per_1k_faces", JsonValue::makeFixed(pack.seamsPer1kFaces, 2));
    setBoth("seamBudgetPer1kFaces", "seam_budget_per_1k_faces",
        JsonValue::makeFixed(AutoRemesher::UvSeamBudgetPer1kFaces, 1));
    setBoth("seamBudgetExceeded", "seam_budget_exceeded", JsonValue::makeBool(pack.seamBudgetExceeded));
    setBoth("seamBudgetOvershootPct", "seam_budget_overshoot_pct", JsonValue::makeFixed(pack.seamBudgetOvershootPct, 2));
    out.set("foldedFacesRepaired", JsonValue::makeUInt(pack.foldedFacesRepaired));
    out.set("foldedFacesDeferred", JsonValue::makeUInt(pack.foldedFacesDeferred));
    setBoth("seamBudgetDecision", "seam_budget_decision", JsonValue::makeString(pack.seamBudgetDecision));
    out.set("firstAttemptSeamsPer1k", JsonValue::makeFixed(pack.firstAttemptSeamsPer1k, 2));

    JsonValue seamTrace = JsonValue::makeArray();
    for (const double value : pack.seamTracePer1k)
        seamTrace.push(JsonValue::makeFixed(value, 2));
    out.set("seamBudgetTracePer1k", std::move(seamTrace));

    JsonValue overlapTrace = JsonValue::makeArray();
    for (const double value : pack.overlapTracePct)
        overlapTrace.push(JsonValue::makeFixed(value, 3));
    out.set("overlapTargetTracePct", std::move(overlapTrace));

    out.set("budgetStopped", JsonValue::makeBool(pack.budgetStopped));
    out.set("overlapChartsTruncated", JsonValue::makeBool(pack.overlapChartsTruncated));

    JsonValue chartsArr = JsonValue::makeArray();
    for (const AutoRemesher::UvPackResult::OverlapChart& entry : pack.overlapCharts) {
        JsonValue item = JsonValue::makeObject();
        item.set("id", JsonValue::makeInt(entry.chart));
        item.set("faces", JsonValue::makeUInt(entry.faces));
        item.set("cells", JsonValue::makeUInt(entry.cells));
        item.set("sharePct", JsonValue::makeFixed(entry.sharePct, 2));
        item.set("overlapPctOfChart", JsonValue::makeFixed(entry.overlapPctOfChart, 3));
        chartsArr.push(std::move(item));
    }
    out.set("overlapCharts", chartsArr);
    out.set("residualOverlapCharts", std::move(chartsArr));
    return out;
}

void appendExtendedSkinJson(JsonValue* skin, const Options& options, size_t secondSetVertices,
    size_t truncatedVertices, bool inputHadTexcoord1)
{
    if (nullptr == skin)
        return;
    const bool migratedTexcoord1 = options.transferTexcoord1 && inputHadTexcoord1;
    if (4 == options.maxBoneInfluences && 0 == secondSetVertices && 0 == truncatedVertices
        && !migratedTexcoord1)
        return;
    skin->set("max_influences", JsonValue::makeInt(options.maxBoneInfluences));
    skin->set("second_set", JsonValue::makeUInt(secondSetVertices));
    skin->set("truncated", JsonValue::makeUInt(truncatedVertices));
    skin->set("texcoord1", JsonValue::makeBool(migratedTexcoord1));
}

JsonValue morphJson(const AutoRemesher::MorphStats& morph)
{
    JsonValue out = JsonValue::makeObject();
    const auto setBoth = [&out](std::string_view camel, std::string_view snake, const JsonValue& v) {
        out.set(camel, v);
        out.set(snake, v);
    };
    setBoth("quadRatioPct", "quad_ratio_pct", JsonValue::makeFixed(morph.quadRatioPct, 3));
    setBoth("irregularVertexPct", "irregular_vertex_pct", JsonValue::makeFixed(morph.irregularVertexPct, 3));
    setBoth("valenceMax", "valence_max", JsonValue::makeUInt(morph.valenceMax));
    setBoth("valenceMaxInterior", "valence_max_interior", JsonValue::makeUInt(morph.valenceMaxInterior));
    setBoth("valenceMaxBoundary", "valence_max_boundary", JsonValue::makeUInt(morph.valenceMaxBoundary));
    setBoth("valenceAboveSix", "valence_above_six", JsonValue::makeUInt(morph.valenceAboveSix));
    setBoth("valenceEntropyBits", "valence_entropy_bits", JsonValue::makeFixed(morph.valenceEntropyBits, 4));
    setBoth("polePer1kFaces", "pole_per_1k_faces", JsonValue::makeFixed(morph.polePer1kFaces, 3));
    out.set("poleCount", JsonValue::makeUInt(morph.poleCount));
    out.set("interiorVertices", JsonValue::makeUInt(morph.interiorVertices));
    setBoth("edgeLenCv", "edge_len_cv", JsonValue::makeFixed(morph.edgeLenCv, 4));
    setBoth("edgeLenP90P10", "edge_len_p90_p10", JsonValue::makeFixed(morph.edgeLenP90P10, 4));
    out.set("edgeLenMean", JsonValue::makeFixed(morph.edgeLengthMean, 9));
    out.set("edges", JsonValue::makeUInt(morph.edges));
    setBoth("quadAspectP95", "quad_aspect_p95", JsonValue::makeFixed(morph.quadAspectP95, 4));
    setBoth("quadAspectBadPct", "quad_aspect_bad_pct", JsonValue::makeFixed(morph.quadAspectBadPct, 4));
    setBoth("quadAreaCv", "quad_area_cv", JsonValue::makeFixed(morph.quadAreaCv, 4));
    setBoth("quadNonplanarPct", "quad_nonplanar_pct", JsonValue::makeFixed(morph.quadNonplanarPct, 4));
    setBoth("quadTwistP95Deg", "quad_twist_p95_deg", JsonValue::makeFixed(morph.quadTwistP95Deg, 4));
    setBoth("quadTwistBadPct", "quad_twist_bad_pct", JsonValue::makeFixed(morph.quadTwistBadPct, 4));
    setBoth("quadBowtieCount", "quad_bowtie_count", JsonValue::makeUInt(morph.quadBowtieCount));
    setBoth("foldedEdgePct", "folded_edge_pct", JsonValue::makeFixed(morph.foldedEdgePct, 4));
    setBoth("scaledJacobianMin", "scaled_jacobian_min", JsonValue::makeFixed(morph.scaledJacobianMin, 4));
    out.set("scaledJacobianP01", JsonValue::makeFixed(morph.scaledJacobianP01, 4));
    setBoth("scaledJacobianP05", "scaled_jacobian_p05", JsonValue::makeFixed(morph.scaledJacobianP05, 4));
    out.set("scaledJacobianNegativeCount", JsonValue::makeUInt(morph.scaledJacobianNegativeCount));
    setBoth("scaledJacobianNegativePct", "scaled_jacobian_negative_pct",
        JsonValue::makeFixed(morph.scaledJacobianNegativePct, 3));
    out.set("quadAngleMinDeg", JsonValue::makeFixed(morph.quadAngleMinDeg, 2));
    out.set("quadAngleP05Deg", JsonValue::makeFixed(morph.quadAngleP05Deg, 2));
    out.set("quadAngleP95Deg", JsonValue::makeFixed(morph.quadAngleP95Deg, 2));
    out.set("quadAngleMaxDeg", JsonValue::makeFixed(morph.quadAngleMaxDeg, 2));
    setBoth("quadAngleWithin60To120Pct", "quad_angle_within_60_120_pct",
        JsonValue::makeFixed(morph.quadAngleWithin60To120Pct, 3));
    out.set("adjacentPoleEdges", JsonValue::makeUInt(morph.adjacentPoleEdges));
    setBoth("adjacentPoleRatio", "adjacent_pole_ratio", JsonValue::makeFixed(morph.adjacentPoleRatio, 4));
    setBoth("selfIntersectingFaces", "self_intersecting_faces", JsonValue::makeUInt(morph.selfIntersectingFaces));
    // #215 self-intersection severity, additive fields after the historical
    // selfIntersectingFaces count (which keeps its original definition).  The
    // definitions are those of tools/metrics/si_severity.py; the max depth is
    // null when no penetrating SI face pair exists.
    setBoth("siFacePairCount", "si_face_pair_count", JsonValue::makeUInt(morph.siFacePairCount));
    setBoth("siFaceCount", "si_face_count", JsonValue::makeUInt(morph.siFaceCount));
    setBoth("siPenetratingFacePairCount", "si_penetrating_face_pair_count",
        JsonValue::makeUInt(morph.siPenetratingFacePairCount));
    setBoth("siCoplanarOverlapFacePairCount", "si_coplanar_overlap_face_pair_count",
        JsonValue::makeUInt(morph.siCoplanarOverlapFacePairCount));
    setBoth("siContactFacePairCount", "si_contact_face_pair_count",
        JsonValue::makeUInt(morph.siContactFacePairCount));
    setBoth("siSameShellFacePairCount", "si_same_shell_face_pair_count",
        JsonValue::makeUInt(morph.siSameShellFacePairCount));
    setBoth("siCrossShellFacePairCount", "si_cross_shell_face_pair_count",
        JsonValue::makeUInt(morph.siCrossShellFacePairCount));
    setBoth("siSameShellFaceCount", "si_same_shell_face_count",
        JsonValue::makeUInt(morph.siSameShellFaceCount));
    setBoth("siCrossShellFaceCount", "si_cross_shell_face_count",
        JsonValue::makeUInt(morph.siCrossShellFaceCount));
    setBoth("siMaxPenetrationDepthPct", "si_max_penetration_depth_pct",
        JsonValue::makeOptionalFixed(morph.haveSiPenetrationDepth,
            morph.siMaxPenetrationDepthPct, 6));
    out.set("faces", JsonValue::makeUInt(morph.faces));
    out.set("quads", JsonValue::makeUInt(morph.quadFaces));
    setBoth("poleOnFeaturePct", "pole_on_feature_pct",
        JsonValue::makeOptionalFixed(morph.havePoleOnFeature, morph.poleOnFeaturePct, 3));
    setBoth("budgetErrPct", "budget_err_pct",
        JsonValue::makeOptionalFixed(morph.haveBudget, morph.budgetErrPct, 3));
    return out;
}

JsonValue diagnosticsJson(const AutoRemesher::DiagnosticsStats& diagnostics)
{
    JsonValue out = JsonValue::makeObject();
    const auto setBoth = [&out](std::string_view camel, std::string_view snake, const JsonValue& v) {
        out.set(camel, v);
        out.set(snake, v);
    };
    setBoth("vertexUvsDropped", "vertex_uvs_dropped", JsonValue::makeUInt(diagnostics.vertexUvsDropped));
    setBoth("materialFacesDropped", "material_faces_dropped", JsonValue::makeUInt(diagnostics.materialFacesDropped));
    setBoth("uvPackSkipped", "uv_pack_skipped", JsonValue::makeBool(diagnostics.uvPackSkipped > 0));
    setBoth("uvVertexChannelIncomplete", "uv_vertex_channel_incomplete",
        JsonValue::makeBool(diagnostics.uvVertexChannelIncomplete));
    setBoth("uvFaceChannelIncomplete", "uv_face_channel_incomplete",
        JsonValue::makeBool(diagnostics.uvFaceChannelIncomplete));
    setBoth("islandsRefused", "islands_refused", JsonValue::makeUInt(diagnostics.islandsRefused));
    setBoth("islandsParameterizeFailed", "islands_parameterize_failed",
        JsonValue::makeUInt(diagnostics.islandsParameterizeFailed));
    setBoth("chartsInferred", "charts_inferred", JsonValue::makeUInt(diagnostics.chartsInferred));
    out.set("uvPackSkipReason",
        diagnostics.uvPackSkipReason.empty()
            ? JsonValue::makeNull()
            : JsonValue::makeString(diagnostics.uvPackSkipReason));
    setBoth("qexFallbackIslands", "qex_fallback_islands", JsonValue::makeUInt(diagnostics.qexFallbackIslands));
    setBoth("qexCoverageMin", "qex_coverage_min", JsonValue::makeFixed(diagnostics.qexCoverageMin, 4));
    setBoth("uvPlanarFallbackFaces", "uv_planar_fallback_faces",
        JsonValue::makeUInt(diagnostics.uvPlanarFallbackFaces));
    setBoth("islandTargetFloored", "island_target_floored", JsonValue::makeUInt(diagnostics.islandTargetFloored));
    setBoth("budgetEfficiencyClamped", "budget_efficiency_clamped",
        JsonValue::makeUInt(diagnostics.budgetEfficiencyClamped));
    return out;
}

// The losses and repairs the pipeline absorbs without failing.  Each warning fires
// only when it can change what the caller receives: a dropped vertex-uv channel matters when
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
    if (diagnostics.uvPlanarFallbackFaces > 0 && options.writeUvs) {
        std::ostringstream message;
        message << diagnostics.uvPlanarFallbackFaces
                << " face(s) had zero transferred UV area and fell back to local planar projection";
        emitWarning(options, "uv_planar_fallback", message.str(),
            (long long)diagnostics.uvPlanarFallbackFaces);
    }
    if (diagnostics.islandTargetFloored > 0) {
        std::ostringstream message;
        message << diagnostics.islandTargetFloored
                << " small island(s) had a rounded quad budget of 0 and were floored up to 1";
        emitWarning(options, "island_target_floored", message.str(),
            (long long)diagnostics.islandTargetFloored);
    }
    if (diagnostics.budgetEfficiencyClamped > 0) {
        emitWarning(options, "budget_efficiency_clamped",
            "caller budget calibration efficiency was out of range (NaN, <= 0, or outside [0.5, 1.2]) and was clamped",
            (long long)diagnostics.budgetEfficiencyClamped);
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

// #220 stage 1: the polish's three states, spelled out because "never asked" and
// "asked and refused" are the two things a fold count cannot tell apart.
const char* polishStateName(AutoRemesher::BarrierPolishState state)
{
    switch (state) {
    case AutoRemesher::BarrierPolishState::Converged:
        return "converged";
    case AutoRemesher::BarrierPolishState::NotConverged:
        return "not-converged";
    case AutoRemesher::BarrierPolishState::NotAttempted:
        break;
    }
    return "not-attempted";
}

const char* polishBlockReasonName(AutoRemesher::BarrierPolishBlockReason reason)
{
    switch (reason) {
    case AutoRemesher::BarrierPolishBlockReason::UnfixedIntegerJumps:
        return "unfixed-integer-jumps";
    case AutoRemesher::BarrierPolishBlockReason::WeightsUnchanged:
        return "weights-unchanged";
    case AutoRemesher::BarrierPolishBlockReason::SolveFailed:
        return "solve-failed";
    case AutoRemesher::BarrierPolishBlockReason::None:
        break;
    }
    return "none";
}

// The budgetSolve block: what the target-quads promise was solved against, and what
// came out.  measuredEfficiency is actual/predicted - the number the extraction
// passes really achieved - so a value far from efficiency says the calibration
// is stale rather than that the model was impossible.
JsonValue budgetSolveJson(const AutoRemesher::BudgetSummary& budget)
{
    if (!budget.present)
        return JsonValue::makeNull();
    JsonValue out = JsonValue::makeObject();
    const auto setBoth = [&out](std::string_view camel, std::string_view snake, const JsonValue& v) {
        out.set(camel, v);
        out.set(snake, v);
    };
    std::string actualScope = "extracted";
    if (budget.actualIncludesHoleFaces)
        actualScope += "+hole-fill";
    if (budget.actualIncludesMirrorFaces)
        actualScope += "+mirror";
    actualScope += "+cleanup";
    out.set("requested", JsonValue::makeUInt(budget.requested));
    setBoth("attemptsRequested", "attempts_requested", JsonValue::makeUInt(budget.attemptsRequested));
    setBoth("attemptsAllowed", "attempts_allowed", JsonValue::makeUInt(budget.attemptsAllowed));
    out.set("predicted", JsonValue::makeUInt(budget.predicted));
    out.set("actual", JsonValue::makeUInt(budget.actual));
    out.set("extracted", JsonValue::makeUInt(budget.extracted));
    setBoth("qexYield", "qex_yield", JsonValue::makeFixed(budget.qexYield, 4));
    setBoth("postGain", "post_gain", JsonValue::makeFixed(budget.postGain, 4));
    setBoth("uvArea", "uv_area", JsonValue::makeFixed(budget.uvArea, 2));
    setBoth("holesFacesAdded", "holes_faces_added", JsonValue::makeUInt(budget.holesFacesAdded));
    setBoth("mirrorFacesAdded", "mirror_faces_added", JsonValue::makeUInt(budget.mirrorFacesAdded));
    setBoth("actualIncludesHoleFaces", "actual_includes_hole_faces",
        JsonValue::makeBool(budget.actualIncludesHoleFaces));
    setBoth("actualIncludesMirrorFaces", "actual_includes_mirror_faces",
        JsonValue::makeBool(budget.actualIncludesMirrorFaces));
    setBoth("actualScope", "actual_scope", JsonValue::makeString(actualScope));
    out.set("efficiency", JsonValue::makeFixed(budget.efficiency, 4));
    setBoth("measuredEfficiency", "measured_efficiency", JsonValue::makeFixed(budget.measuredEfficiency, 4));
    setBoth("tolerancePct", "tolerance_pct", JsonValue::makeFixed(budget.tolerancePct, 2));
    setBoth("errorPct", "error_pct", JsonValue::makeFixed(budget.errorPct, 3));
    out.set("calibration", JsonValue::makeString(calibrationSourceName(budget.source)));
    out.set("diverged", JsonValue::makeBool(budget.diverged));
    out.set("clamped", JsonValue::makeBool(budget.clamped));
    out.set("attemptsTruncated", JsonValue::makeBool(budget.attemptsTruncated));
    JsonValue attemptsArr = JsonValue::makeArray();
    for (const AutoRemesher::BudgetAttemptSummary& attempt : budget.attempts) {
        JsonValue item = JsonValue::makeObject();
        item.set("scale", JsonValue::makeFixed(attempt.scale, 6));
        item.set("uvArea", JsonValue::makeFixed(attempt.uvArea, 1));
        item.set("boundaryLoss", JsonValue::makeFixed(attempt.boundaryLoss, 1));
        item.set("predicted", JsonValue::makeFixed(attempt.predicted, 1));
        item.set("error", JsonValue::makeFixed(attempt.error, 4));
        item.set("used", JsonValue::makeBool(attempt.used));
        attemptsArr.push(std::move(item));
    }
    out.set("attempts", std::move(attemptsArr));
    // #220 stage 1: the cover's injectivity diagnostics.  Counts only, so a zero
    // means "measured, and there were none" - the one case where that reading is
    // the interesting one.
    {
        const AutoRemesher::BarrierPolishDiagnostics& polish = budget.polish;
        JsonValue item = JsonValue::makeObject();
        const auto both = [&item](std::string_view camel, std::string_view snake, const JsonValue& v) {
            item.set(camel, v);
            item.set(snake, v);
        };
        both("roundsRequested", "rounds_requested", JsonValue::makeUInt(polish.roundsRequested));
        both("roundsSolved", "rounds_solved", JsonValue::makeUInt(polish.roundsSolved));
        both("roundsNotConverged", "rounds_not_converged", JsonValue::makeUInt(polish.roundsNotConverged));
        both("roundsEnergyUnchanged", "rounds_energy_unchanged", JsonValue::makeUInt(polish.roundsEnergyUnchanged));
        both("roundsSolveFailed", "rounds_solve_failed", JsonValue::makeUInt(polish.roundsSolveFailed));
        both("roundsRejected", "rounds_rejected", JsonValue::makeUInt(polish.roundsRejected));
        // #220 stage 2A: the refusal's two causes, and the refused round itself.
        // Counts and measurements only - the decision stays in the cover.
        both("rejectedFoldsIncreased", "rejected_folds_increased",
            JsonValue::makeUInt(polish.rejectedFoldsIncreased));
        both("rejectedMinJacBelowThreshold", "rejected_min_jac_below_threshold",
            JsonValue::makeUInt(polish.rejectedMinJacBelowThreshold));
        both("lastRejectNegBefore", "last_reject_neg_before",
            JsonValue::makeUInt(polish.lastRejectNegBefore));
        both("lastRejectNegAfter", "last_reject_neg_after",
            JsonValue::makeUInt(polish.lastRejectNegAfter));
        both("lastRejectMinJacBefore", "last_reject_min_jac_before",
            JsonValue::makeFixed(polish.lastRejectMinJacBefore, 4));
        both("lastRejectMinJacAfter", "last_reject_min_jac_after",
            JsonValue::makeFixed(polish.lastRejectMinJacAfter, 4));
        both("lastRejectStiffenedBefore", "last_reject_stiffened_before",
            JsonValue::makeUInt(polish.lastRejectStiffenedBefore));
        both("lastRejectStiffenedAfter", "last_reject_stiffened_after",
            JsonValue::makeUInt(polish.lastRejectStiffenedAfter));
        both("lastRejectMaxStiffnessBefore", "last_reject_max_stiffness_before",
            JsonValue::makeFixed(polish.lastRejectMaxStiffnessBefore, 4));
        both("lastRejectMaxStiffnessAfter", "last_reject_max_stiffness_after",
            JsonValue::makeFixed(polish.lastRejectMaxStiffnessAfter, 4));
        both("unfixedIntegerJumps", "unfixed_integer_jumps", JsonValue::makeUInt(polish.unfixedIntegerJumps));
        both("pinnedCutVertices", "pinned_cut_vertices", JsonValue::makeUInt(polish.pinnedCutVertices));
        both("foldedFacesTotal", "folded_faces_total", JsonValue::makeUInt(polish.foldedFacesTotal));
        both("foldedFacesPinned", "folded_faces_pinned", JsonValue::makeUInt(polish.foldedFacesPinned));
        both("foldedFacesFree", "folded_faces_free", JsonValue::makeUInt(polish.foldedFacesFree));
        both("lastState", "last_state", JsonValue::makeString(polishStateName(polish.lastState)));
        both("lastReason", "last_reason", JsonValue::makeString(polishBlockReasonName(polish.lastReason)));
        out.set("polish", std::move(item));
    }
    {
        const AutoRemesher::SeamDifferentialDiagnostics& seam = budget.seam;
        JsonValue item = JsonValue::makeObject();
        const auto both = [&item](std::string_view camel, std::string_view snake, const JsonValue& v) {
            item.set(camel, v);
            item.set(snake, v);
        };
        both("seamEdges", "seam_edges", JsonValue::makeUInt(seam.seamEdges));
        both("seamArcs", "seam_arcs", JsonValue::makeUInt(seam.seamArcs));
        both("rotatedSeamEdges", "rotated_seam_edges", JsonValue::makeUInt(seam.rotatedSeamEdges));
        // #220 stage 2A: the off-lattice count now covers every seam edge, and the
        // split says which population contributed - a rotated pair that reads off
        // lattice after reconstruction is a different finding from an unrotated
        // one, and it is the finding stage 1 could not make at all.
        both("edgesOffLattice", "edges_off_lattice", JsonValue::makeUInt(seam.edgesOffLattice));
        both("alignedEdgesOffLattice", "aligned_edges_off_lattice",
            JsonValue::makeUInt(seam.alignedEdgesOffLattice));
        both("rotatedEdgesOffLattice", "rotated_edges_off_lattice",
            JsonValue::makeUInt(seam.rotatedEdgesOffLattice));
        both("arcsInconsistent", "arcs_inconsistent", JsonValue::makeUInt(seam.arcsInconsistent));
        both("offLatticeVertices", "off_lattice_vertices", JsonValue::makeUInt(seam.offLatticeVertices));
        both("maxFractionalResidual", "max_fractional_residual",
            JsonValue::makeFixed(seam.maxFractionalResidual, 4));
        both("maxRotatedFractionalResidual", "max_rotated_fractional_residual",
            JsonValue::makeFixed(seam.maxRotatedFractionalResidual, 4));
        both("maxArcSpread", "max_arc_spread", JsonValue::makeFixed(seam.maxArcSpread, 4));
        out.set("seam", std::move(item));
    }
    return out;
}

// The flow block: rings need no reference, crease coverage and edge flow need the
// input surface.  A field that could not be measured is null rather than 0 - a
// zero would read as "measured, and it is zero", which is the opposite of "this
// run had nothing to measure against".
JsonValue flowJson(const AutoRemesher::FlowStats& flow)
{
    JsonValue out = JsonValue::makeObject();
    const auto setBoth = [&out](std::string_view camel, std::string_view snake, const JsonValue& v) {
        out.set(camel, v);
        out.set(snake, v);
    };
    // Deprecated (#241): kept unchanged for compatibility; it is the share of
    // quad faces in rings not cut by an output boundary edge, not ring flow.
    setBoth("ringClosedFacePct", "ring_closed_face_pct", JsonValue::makeFixed(flow.ringClosedFacePct, 3));
    setBoth("ringClosedFacePctDeprecated", "ring_closed_face_pct_deprecated", JsonValue::makeBool(true));
    setBoth("boundaryPiercedRingPct", "boundary_pierced_ring_pct",
        flow.haveBoundaryPiercedRing ? JsonValue::makeFixed(flow.boundaryPiercedRingPct, 3)
                                     : JsonValue::makeNull());
    setBoth("boundaryEdgeCount", "boundary_edge_count", JsonValue::makeUInt(flow.boundaryEdgeCount));
    setBoth("boundaryLoopCount", "boundary_loop_count", JsonValue::makeUInt(flow.boundaryLoopCount));
    setBoth("boundaryPiercedRings", "boundary_pierced_rings", JsonValue::makeUInt(flow.boundaryPiercedRings));
    setBoth("ringComponents", "ring_components", JsonValue::makeUInt(flow.ringComponents));
    out.set("closedRings", JsonValue::makeUInt(flow.closedRings));
    out.set("openSteps", JsonValue::makeUInt(flow.openSteps));
    out.set("quadFaces", JsonValue::makeUInt(flow.quadFaces));
    out.set("facesInClosedRings", JsonValue::makeUInt(flow.facesInClosedRings));
    out.set("ringLenP50", JsonValue::makeUInt(flow.ringLengthMedian));
    out.set("ringLenMax", JsonValue::makeUInt(flow.ringLengthMax));
    out.set("spiralRings", JsonValue::makeUInt(flow.spiralRings));
    setBoth("spiralRingFacePct", "spiral_ring_face_pct", JsonValue::makeFixed(flow.spiralRingFacePct, 3));
    if (flow.haveCrease) {
        setBoth("creaseCoveragePct", "crease_coverage_pct", JsonValue::makeFixed(flow.creaseCoveragePct, 3));
        setBoth("creaseCoverageSourceToOutputPct", "crease_coverage_source_to_output_pct",
            JsonValue::makeFixed(flow.creaseCoverageSourceToOutputPct, 3));
        setBoth("creaseCoverageOutputToSourcePct", "crease_coverage_output_to_source_pct",
            JsonValue::makeFixed(flow.creaseCoverageOutputToSourcePct, 3));
        out.set("creaseCoverageDefinition", JsonValue::makeString("sourceToOutput"));
        out.set("creaseFeatureDegrees", JsonValue::makeFixed(flow.creaseFeatureDegrees, 1));
        out.set("creaseToleranceUnits", JsonValue::makeString("0.5xMeanOutputEdge"));
        setBoth("poleOnFeaturePct", "pole_on_feature_pct", JsonValue::makeFixed(flow.poleOnFeaturePct, 3));
        setBoth("falseCreaseCount", "false_crease_count", JsonValue::makeUInt(flow.falseCreaseCount));
        out.set("outputCreaseEdges", JsonValue::makeUInt(flow.outputCreaseEdges));
        out.set("referenceCreaseEdges", JsonValue::makeUInt(flow.referenceCreaseEdges));
        if (flow.haveCreaseAlign) {
            out.set("creaseAlignP50Deg", JsonValue::makeFixed(flow.creaseAlignP50Deg, 3));
            out.set("creaseAlignP95Deg", JsonValue::makeFixed(flow.creaseAlignP95Deg, 3));
            setBoth("creaseAlignWithin15Pct", "crease_align_within15_pct",
                JsonValue::makeFixed(flow.creaseAlignWithin15Pct, 3));
        }
    } else {
        setBoth("creaseCoveragePct", "crease_coverage_pct", JsonValue::makeNull());
        out.set("creaseCoverageSourceToOutputPct", JsonValue::makeNull());
        out.set("creaseCoverageOutputToSourcePct", JsonValue::makeNull());
        setBoth("poleOnFeaturePct", "pole_on_feature_pct", JsonValue::makeNull());
        setBoth("falseCreaseCount", "false_crease_count", JsonValue::makeNull());
    }
    if (flow.haveEdgeFlow) {
        setBoth("edgeFlowAlignP50Deg", "edge_flow_align_p50_deg", JsonValue::makeFixed(flow.edgeFlowAlignP50Deg, 3));
        setBoth("edgeFlowWithin15Pct", "edge_flow_within15_pct", JsonValue::makeFixed(flow.edgeFlowWithin15Pct, 3));
        out.set("edgeFlowEvaluatedEdges", JsonValue::makeUInt(flow.edgeFlowEvaluatedEdges));
    } else {
        setBoth("edgeFlowAlignP50Deg", "edge_flow_align_p50_deg", JsonValue::makeNull());
        setBoth("edgeFlowWithin15Pct", "edge_flow_within15_pct", JsonValue::makeNull());
    }
    return out;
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

JsonValue budgetJson(const Options& options, size_t quads, double error,
    const AutoRemesher::TopologyStats& outputStats,
    const AutoRemesher::BudgetSummary& solve)
{
    JsonValue out = JsonValue::makeObject();
    const double faceError = (options.targetQuads > 0)
        ? (static_cast<double>(outputStats.faces) - static_cast<double>(options.targetQuads))
            / static_cast<double>(options.targetQuads)
        : 0.0;
    std::string actualScope = "extracted";
    if (solve.actualIncludesHoleFaces)
        actualScope += "+hole-fill";
    if (solve.actualIncludesMirrorFaces)
        actualScope += "+mirror";
    actualScope += "+cleanup";

    out.set("requested", JsonValue::makeUInt(options.targetQuads));
    out.set("actual", JsonValue::makeUInt(quads));
    out.set("error", JsonValue::makeFixed(error, 4));
    out.set("withinTolerance", JsonValue::makeBool(std::fabs(error) <= 0.05));
    out.set("faces", JsonValue::makeUInt(outputStats.faces));
    out.set("face_error", JsonValue::makeFixed(faceError, 4));
    out.set("faces_within_tolerance", JsonValue::makeBool(std::fabs(faceError) <= 0.05));
    if (solve.present) {
        out.set("extracted", JsonValue::makeUInt(solve.extracted));
        out.set("qex_yield", JsonValue::makeFixed(solve.qexYield, 4));
        out.set("qexYield", JsonValue::makeFixed(solve.qexYield, 4));
        out.set("post_gain", JsonValue::makeFixed(solve.postGain, 4));
        out.set("postGain", JsonValue::makeFixed(solve.postGain, 4));
        out.set("actual_scope", JsonValue::makeString(actualScope));
    } else {
        out.set("extracted", JsonValue::makeNull());
        out.set("qex_yield", JsonValue::makeNull());
        out.set("qexYield", JsonValue::makeNull());
        out.set("post_gain", JsonValue::makeNull());
        out.set("postGain", JsonValue::makeNull());
        out.set("actual_scope", JsonValue::makeNull());
    }
    const double tolerance = 0.05;
    if (solve.present && options.targetQuads > 0) {
        const double predictionError = (static_cast<double>(solve.predicted) - static_cast<double>(options.targetQuads))
            / static_cast<double>(options.targetQuads);
        const bool predictionOk = std::fabs(predictionError) <= tolerance;
        out.set("predictionError", JsonValue::makeFixed(predictionError, 4));
        out.set("prediction_error", JsonValue::makeFixed(predictionError, 4));
        out.set("predictionWithinTolerance", JsonValue::makeBool(predictionOk));
        out.set("prediction_within_tolerance", JsonValue::makeBool(predictionOk));
    } else {
        out.set("predictionError", JsonValue::makeNull());
        out.set("prediction_error", JsonValue::makeNull());
        out.set("predictionWithinTolerance", JsonValue::makeNull());
        out.set("prediction_within_tolerance", JsonValue::makeNull());
    }
    out.set("deliveryError", JsonValue::makeFixed(error, 4));
    out.set("delivery_error", JsonValue::makeFixed(error, 4));
    out.set("deliveryWithinTolerance", JsonValue::makeBool(std::fabs(error) <= tolerance));
    out.set("delivery_within_tolerance", JsonValue::makeBool(std::fabs(error) <= tolerance));
    out.set("withinToleranceBasis", JsonValue::makeString("delivery"));
    out.set("within_tolerance_basis", JsonValue::makeString("delivery"));
    out.set("mode", JsonValue::makeString(options.exactTargetQuads ? "solved" : "average-edge-length"));
    out.set("non_quads", JsonValue::makeUInt(outputStats.nonQuads));
    const char* suggestion = std::fabs(error) <= 0.05
        ? ""
        : (std::fabs(faceError) <= 0.05
                  ? "the face count is within tolerance; the gap is the non-quad faces the cleanup passes left, not the budget"
                  : (error < 0.0
                            ? "raise --target-quads; the cover could not spend the budget on this mesh at this density"
                            : "lower --target-quads; the cover overshot the budget by more than the tolerance"));
    out.set("suggestion", JsonValue::makeString(suggestion));
    return out;
}

JsonValue runConfigJson(unsigned long long postProcessFingerprint)
{
    JsonValue out = JsonValue::makeObject();
    // Solver getters may be the first to read the environment on --check-only.
    JsonValue solver = JsonValue::makeObject();
    solver.set("name", JsonValue::makeString(AutoRemesher::sparseCholeskyBackendName()));
    solver.set("threads", JsonValue::makeInt(AutoRemesher::sparseCholeskyBackendThreads()));
    solver.set("minSize", JsonValue::makeUInt(AutoRemesher::sparseCholeskyMinimumSize()));
    solver.set("pcgThreshold", JsonValue::makeInt(AutoRemesher::sparseIterativeThreshold()));
    solver.set("pcgFactorizations", JsonValue::makeUInt(AutoRemesher::sparseIterativeFactorizationCount()));
    JsonValue env = JsonValue::makeObject();
    const std::vector<AutoRemesher::EnvironmentRead> reads = AutoRemesher::environmentReads();
    for (const AutoRemesher::EnvironmentRead& read : reads) {
        env.set(read.name, read.present ? JsonValue::makeString(read.value) : JsonValue::makeNull());
    }
    out.set("env", std::move(env));
    out.set("postProcessFingerprint", JsonValue::makeUInt(postProcessFingerprint));
    out.set("solver", std::move(solver));
    return out;
}

JsonValue preprocessJson(const AutoRemesher::PreprocessCleanupStats& cleanup,
    const OutputNormalizationStats& norm,
    const InputWeldStats* weld)
{
    JsonValue out = JsonValue::makeObject();
    if (nullptr != weld) {
        // #190: the import-side weld, named apart from the post-import cleanup
        // below it, because the two answer different questions: "did the file's
        // split vertices collapse" and "did the pipeline repair what it read".
        JsonValue weldObj = JsonValue::makeObject();
        weldObj.set("input_vertices", JsonValue::makeUInt(weld->inputVertices));
        weldObj.set("output_vertices", JsonValue::makeUInt(weld->outputVertices));
        weldObj.set("merged_vertices", JsonValue::makeUInt(weld->mergedVertices));
        weldObj.set("degenerate_triangles_dropped",
            JsonValue::makeUInt(weld->degenerateTrianglesDropped));
        weldObj.set("tolerance", JsonValue::makeFixed(weld->tolerance, 9));
        weldObj.set("tolerance_fraction", JsonValue::makeFixed(weld->toleranceFraction, 6));
        out.set("weld", std::move(weldObj));
    }
    out.set("debris_islands_removed", JsonValue::makeUInt(cleanup.debrisIslandsRemoved));
    out.set("debris_faces_removed", JsonValue::makeUInt(cleanup.debrisFacesRemoved));
    out.set("winding_islands_flipped", JsonValue::makeUInt(cleanup.windingIslandsFlipped));
    out.set("winding_faces_flipped", JsonValue::makeUInt(cleanup.windingFacesFlipped));
    out.set("small_holes_filled", JsonValue::makeUInt(cleanup.smallHolesFilled));
    out.set("small_hole_faces_added", JsonValue::makeUInt(cleanup.smallHoleFacesAdded));
    // #190 Stage 1 item 2: the two repairs the debris pass cannot express, named
    // apart from it so a caller can tell which pass closed a shell.
    out.set("stitched_vertices", JsonValue::makeUInt(cleanup.stitchedVerticesWelded));
    out.set("stitched_faces_collapsed", JsonValue::makeUInt(cleanup.stitchedFacesCollapsed));
    out.set("stitch_tolerance", JsonValue::makeFixed(cleanup.stitchTolerance, 9));
    out.set("non_manifold_edges_repaired", JsonValue::makeUInt(cleanup.nonManifoldEdgesRepaired));
    out.set("non_manifold_faces_removed", JsonValue::makeUInt(cleanup.nonManifoldFacesRemoved));
    out.set("duplicate_faces_removed", JsonValue::makeUInt(cleanup.duplicateFacesRemoved));
    // #190 Stage 1 item 3: the genus pass, in its own block because it is the only
    // preprocess step that edits the topology on purpose.  The numbers include the
    // resolution it actually ran at: the grid cap can coarsen --genus-voxel-scale,
    // and a caller comparing two runs needs to see that it did.
    {
        const AutoRemesher::TunnelPlugStats& tunnel = cleanup.tunnel;
        JsonValue genus = JsonValue::makeObject();
        genus.set("voxel_size", JsonValue::makeFixed(tunnel.voxelSize, 9));
        genus.set("grid_cells", JsonValue::makeUInt(tunnel.gridCells));
        genus.set("band_cells", JsonValue::makeUInt(tunnel.bandCells));
        genus.set("solid_cells", JsonValue::makeUInt(tunnel.solidCells));
        genus.set("sealed_cells", JsonValue::makeUInt(tunnel.sealedCells));
        genus.set("tunnel_blobs", JsonValue::makeUInt(tunnel.tunnelBlobs));
        genus.set("tunnels_plugged", JsonValue::makeUInt(tunnel.tunnelsPlugged));
        genus.set("faces_removed", JsonValue::makeUInt(tunnel.tunnelFacesRemoved));
        genus.set("cap_faces_added", JsonValue::makeUInt(tunnel.tunnelCapFacesAdded));
        genus.set("vertices_added", JsonValue::makeUInt(tunnel.verticesAdded));
        genus.set("blobs_too_small", JsonValue::makeUInt(tunnel.blobsTooSmall));
        genus.set("blobs_too_large", JsonValue::makeUInt(tunnel.blobsTooLarge));
        genus.set("blobs_not_annulus", JsonValue::makeUInt(tunnel.blobsNotAnAnnulus));
        genus.set("blobs_uncappable", JsonValue::makeUInt(tunnel.blobsUncappable));
        genus.set("rejected_shell_split", JsonValue::makeUInt(tunnel.blobsRejectedShellSplit));
        out.set("genus", std::move(genus));
    }
    out.set("normalized", JsonValue::makeBool(norm.applied));
    JsonValue transform = JsonValue::makeArray();
    for (const double value : norm.matrix)
        transform.push(JsonValue::makeFixed(value, 6));
    out.set("transform", std::move(transform));
    return out;
}

JsonValue effectiveParamsJson(const Options& options)
{
    JsonValue out = JsonValue::makeObject();
    out.set("targetQuads", JsonValue::makeUInt(options.targetQuads));
    out.set("adaptivity", JsonValue::makeFixed(options.resolvedAdaptivity(), 4));
    out.set("anisotropy", JsonValue::makeFixed(options.resolvedAnisotropy(), 4));
    out.set("sharpEdgeDegrees", JsonValue::makeFixed(options.resolvedSharpEdgeDegrees(), 4));
    out.set("smoothNormalDegrees", JsonValue::makeFixed(options.resolvedSmoothNormalDegrees(), 4));
    out.set("edgeScaling", JsonValue::makeFixed(options.resolvedEdgeScaling(), 4));
    out.set("preset", JsonValue::makeString(options.preset));
    out.set("exactTargetQuads", JsonValue::makeBool(options.exactTargetQuads));
    out.set("relativeTolerance", JsonValue::makeBool(options.relativeTolerance));
    out.set("keepIslandFraction", JsonValue::makeFixed(options.keepIslandFraction, 4));
    out.set("weldPatches", JsonValue::makeBool(options.weldPatches));
    out.set("weldInputTolerance", JsonValue::makeFixed(options.weldInputTolerance, 6));
    out.set("gradedHoles", JsonValue::makeBool(options.resolvedGradedHoles()));
    out.set("projectedCaps", JsonValue::makeBool(options.projectedCaps));
    out.set("localRemesh", JsonValue::makeBool(options.localRemesh));
    out.set("cleanDegenerate", JsonValue::makeBool(options.cleanDegenerate));
    out.set("sealClosedInputHoles", JsonValue::makeBool(options.resolvedSealClosedInputHoles()));
    out.set("keepOpenBoundaries", JsonValue::makeBool(options.keepOpenBoundaries));
    out.set("maxAspect", JsonValue::makeFixed(options.maxAspect, 4));
    out.set("threads", JsonValue::makeInt(options.threads));
    out.set("uvMode", JsonValue::makeString(options.uvMode));
    out.set("uvPackItems", JsonValue::makeString(options.uvPackItemFaces > 0 ? "face" : (options.uvPacking ? "chart" : "none")));
    out.set("writeUvs", JsonValue::makeBool(options.writeUvs));
    out.set("writeNormals", JsonValue::makeBool(options.writeNormals));
    out.set("normalMode", JsonValue::makeString(options.normalMode));
    out.set("symmetryMode", JsonValue::makeString(options.symmetryMode));
    out.set("symmetryKeepPositive", JsonValue::makeBool(options.symmetryKeepPositive));
    out.set("symmetryAxis", JsonValue::makeString(symmetryAxisName(options.symmetryAxis)));
    out.set("symmetryPlane", JsonValue::makeFixed(options.resolvedSymmetryPlane(), 6));
    out.set("symmetryTolerance", JsonValue::makeFixed(options.symmetryTolerance, 6));
    out.set("unitHint", JsonValue::makeString(options.unitHint.empty() ? "guess" : options.unitHint));
    out.set("uvMargin", JsonValue::makeFixed(options.resolvedUvMargin(), 6));
    out.set("uvPackRepairs", JsonValue::makeInt(options.uvPackRepairs));
    out.set("twistRelax", JsonValue::makeInt(options.twistRelax));
    out.set("twistRelaxStrength", JsonValue::makeFixed(options.twistRelaxStrength, 3));
    out.set("flowMetrics", JsonValue::makeBool(options.measureFlow));
    out.set("coverAttempts", JsonValue::makeUInt(options.coverAttempts));
    out.set("assumeYield", JsonValue::makeFixed(options.resolvedAssumeYield(), 4));
    out.set("candidateBudgetGate", JsonValue::makeBool(options.candidateBudgetGate));
    out.set("curlMode", JsonValue::makeString(options.curlMode > 0 ? "angle-v" : "full"));
    out.set("uvSplitSelfOverlap", JsonValue::makeBool(options.uvSplitSelfOverlap));
    out.set("uvOverlapTarget", JsonValue::makeFixed(options.uvOverlapTarget, 3));
    out.set("featureDegrees", JsonValue::makeFixed(options.featureDegrees, 3));
    out.set("subdLimitFit", JsonValue::makeBool(options.subdLimitFit));
    out.set("collision", JsonValue::makeString(options.collisionMode));
    out.set("collisionTargetFaces", JsonValue::makeUInt(options.collisionTargetFaces));
    out.set("upsampleSmooth", JsonValue::makeBool(options.upsampleSmooth));
    out.set("upsampleLevels", JsonValue::makeInt(options.upsampleSmooth ? options.upsampleLevels : 0));
    out.set("upsampleMode", JsonValue::makeString(options.upsampleMode));
    out.set("measureDeviation", JsonValue::makeBool(options.measureDeviation));
    out.set("materialBoundaries", JsonValue::makeBool(options.materialBoundaries));
    out.set("intent", JsonValue::makeString(options.intent));
    out.set("intentMap", JsonValue::makeString(options.intentMapSpec));
    out.set("densityMap", JsonValue::makeBool(!options.densityMapPath.empty() || options.densityFromVertexColor));
    out.set("skinMap", JsonValue::makeBool(!options.skinMapPath.empty()));
    out.set("transferSkinning", JsonValue::makeBool(options.transferSkinning));
    if (options.maxBoneInfluences != 4)
        out.set("maxBoneInfluences", JsonValue::makeInt(options.maxBoneInfluences));
    out.set("uvPaddingPx", JsonValue::makeInt(options.uvPaddingPx));
    out.set("uvRelax", JsonValue::makeInt(options.uvRelax));
    out.set("bakeResolution", JsonValue::makeInt(options.bakeResolution));
    out.set("uvPackByMaterial", JsonValue::makeBool(options.uvPackByMaterial));
    out.set("bakeTextures", JsonValue::makeBool(options.bakeTextures));
    out.set("removeDebrisRatio", JsonValue::makeFixed(options.removeDebrisRatio, 6));
    out.set("minIslandFaces", JsonValue::makeUInt(options.minIslandFaces));
    out.set("autoFixWinding", JsonValue::makeBool(options.autoFixWinding));
    out.set("fillSmallHoles", JsonValue::makeUInt(options.fillSmallHoles));
    out.set("stitchCracksTolerance", JsonValue::makeFixed(options.stitchCracksTolerance, 6));
    out.set("repairNonManifold", JsonValue::makeBool(options.repairNonManifold));
    out.set("simplifyGenus", JsonValue::makeBool(options.simplifyGenus));
    out.set("genusVoxelScale", JsonValue::makeFixed(options.genusVoxelScale, 4));
    out.set("genusSealRadius", JsonValue::makeUInt(options.genusSealRadius));
    out.set("outputFormat", JsonValue::makeString(options.outputFormat));
    return out;
}

} // namespace cli
