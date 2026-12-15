// Headless benchmark harness for the AutoRemesher core (no Qt).
// Loads an OBJ, runs one remesh, prints the phase report and result counts.

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/Vector3>
#include <core/base/environment.h>
#include <core/base/processmemory.h>

#include <oneapi/tbb/global_control.h>

#if defined(AR_USE_MIMALLOC)
#if defined(_WIN32) || defined(__APPLE__)
#include <mimalloc-new-delete.h>
#else
#include <mimalloc.h>
#endif
#endif

#if defined(_WIN32)
// clang-format off
// windows.h must come first: dbghelp.h uses the CONTEXT and DWORD types it
// declares, and the formatter would otherwise sort these two alphabetically.
#include <windows.h>
#include <dbghelp.h>
// clang-format on
#elif defined(__GLIBC__) || defined(__APPLE__)
#include <csignal>
#include <execinfo.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

// Slurping the whole file used to cost a second copy of the OBJ on top of the
// geometry: a 1.3M triangle model is a 55 MB text buffer that the parser then
// walked to completion.  Reading through a fixed 4 MB window keeps the working
// set flat in the file size, which is what the memory numbers are measuring.
constexpr size_t kReadChunkBytes = 4u << 20;

bool loadObj(const char* path,
    std::vector<AutoRemesher::Vector3>* vertices,
    std::vector<std::vector<size_t>>* triangles)
{
    FILE* fp = fopen(path, "rb");
    if (nullptr == fp)
        return false;

    vertices->clear();
    triangles->clear();

    std::vector<char> buffer(kReadChunkBytes + 1);
    std::string carry;
    bool sawVertex = false;

    const auto consumeLine = [&](const char* lineBegin, const char* lineEnd) {
        if (lineBegin + 1 < lineEnd && lineBegin[0] == 'v' && lineBegin[1] == ' ') {
            char* cursor = const_cast<char*>(lineBegin + 2);
            const double x = strtod(cursor, &cursor);
            const double y = strtod(cursor, &cursor);
            const double z = strtod(cursor, &cursor);
            vertices->push_back(AutoRemesher::Vector3(x, y, z));
            sawVertex = true;
        } else if (lineBegin + 1 < lineEnd && lineBegin[0] == 'f' && lineBegin[1] == ' ') {
            std::vector<size_t> face;
            char* cursor = const_cast<char*>(lineBegin + 2);
            while (cursor < lineEnd) {
                while (cursor < lineEnd && (*cursor == ' ' || *cursor == '\t'))
                    ++cursor;
                if (cursor >= lineEnd)
                    break;
                char* next = cursor;
                long index = strtol(cursor, &next, 10);
                if (next == cursor)
                    break;
                cursor = next;
                while (cursor < lineEnd && *cursor != ' ' && *cursor != '\t')
                    ++cursor;
                if (index > 0)
                    face.push_back((size_t)(index - 1));
                else if (index < 0)
                    face.push_back(vertices->size() - (size_t)(-index));
            }
            for (size_t i = 2; i < face.size(); ++i)
                triangles->push_back({ face[0], face[i - 1], face[i] });
        }
    };

    while (true) {
        const size_t got = fread(buffer.data(), 1, kReadChunkBytes, fp);
        if (0 == got)
            break;
        // A line can straddle two windows, so the tail after the last newline is
        // carried into the next round instead of being parsed as a short line.
        std::string window;
        window.reserve(carry.size() + got);
        window.append(carry);
        window.append(buffer.data(), got);
        size_t consumed = 0;
        while (consumed < window.size()) {
            const char* lineBegin = window.data() + consumed;
            const char* newline = static_cast<const char*>(
                memchr(lineBegin, '\n', window.size() - consumed));
            if (nullptr == newline)
                break;
            consumeLine(lineBegin, newline);
            consumed += static_cast<size_t>(newline - lineBegin) + 1;
        }
        carry.assign(window.data() + consumed, window.size() - consumed);
    }
    fclose(fp);
    // The final line of a file without a trailing newline is still a line.
    if (!carry.empty())
        consumeLine(carry.data(), carry.data() + carry.size());
    return sawVertex;
}

bool loadObjWholeFile(const char* path,
    std::vector<AutoRemesher::Vector3>* vertices,
    std::vector<std::vector<size_t>>* triangles)
{
    FILE* fp = fopen(path, "rb");
    if (nullptr == fp)
        return false;
    fseek(fp, 0, SEEK_END);
    const long size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    std::string text;
    text.resize((size_t)size);
    if (size > 0 && fread(&text[0], 1, (size_t)size, fp) != (size_t)size) {
        fclose(fp);
        return false;
    }
    fclose(fp);

    vertices->clear();
    triangles->clear();
    const char* p = text.c_str();
    const char* end = p + text.size();
    while (p < end) {
        const char* lineEnd = static_cast<const char*>(memchr(p, '\n', (size_t)(end - p)));
        if (nullptr == lineEnd)
            lineEnd = end;
        if (p + 1 < lineEnd && p[0] == 'v' && p[1] == ' ') {
            char* cursor = const_cast<char*>(p + 2);
            const double x = strtod(cursor, &cursor);
            const double y = strtod(cursor, &cursor);
            const double z = strtod(cursor, &cursor);
            vertices->push_back(AutoRemesher::Vector3(x, y, z));
        } else if (p + 1 < lineEnd && p[0] == 'f' && p[1] == ' ') {
            std::vector<size_t> face;
            char* cursor = const_cast<char*>(p + 2);
            while (cursor < lineEnd) {
                while (cursor < lineEnd && (*cursor == ' ' || *cursor == '\t'))
                    ++cursor;
                if (cursor >= lineEnd)
                    break;
                char* next = cursor;
                long index = strtol(cursor, &next, 10);
                if (next == cursor)
                    break;
                cursor = next;
                while (cursor < lineEnd && *cursor != ' ' && *cursor != '\t')
                    ++cursor;
                if (index > 0)
                    face.push_back((size_t)(index - 1));
                else if (index < 0)
                    face.push_back(vertices->size() - (size_t)(-index));
            }
            for (size_t i = 2; i < face.size(); ++i)
                triangles->push_back({ face[0], face[i - 1], face[i] });
        }
        p = lineEnd + 1;
    }
    return !vertices->empty();
}

#if defined(_WIN32)
LONG WINAPI reportCrash(EXCEPTION_POINTERS* info)
{
    fprintf(stderr, "\n*** crash: code 0x%08lx at %p ***\n",
        info->ExceptionRecord->ExceptionCode, info->ExceptionRecord->ExceptionAddress);
    HANDLE process = GetCurrentProcess();
    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    if (!SymInitialize(process, nullptr, TRUE)) {
        fprintf(stderr, "SymInitialize failed\n");
        return EXCEPTION_EXECUTE_HANDLER;
    }
    CONTEXT context = *info->ContextRecord;
    STACKFRAME64 frame = {};
    frame.AddrPC.Offset = context.Rip;
    frame.AddrPC.Mode = AddrModeFlat;
    frame.AddrFrame.Offset = context.Rbp;
    frame.AddrFrame.Mode = AddrModeFlat;
    frame.AddrStack.Offset = context.Rsp;
    frame.AddrStack.Mode = AddrModeFlat;
    for (int depth = 0; depth < 32; ++depth) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, GetCurrentThread(), &frame, &context,
                nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr))
            break;
        if (0 == frame.AddrPC.Offset)
            break;
        char buffer[sizeof(SYMBOL_INFO) + 256] = {};
        SYMBOL_INFO* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = 255;
        DWORD64 displacement = 0;
        const char* name = SymFromAddr(process, frame.AddrPC.Offset, &displacement, symbol)
            ? symbol->Name
            : "?";
        IMAGEHLP_LINE64 line = {};
        line.SizeOfStruct = sizeof(line);
        DWORD lineDisplacement = 0;
        if (SymGetLineFromAddr64(process, frame.AddrPC.Offset, &lineDisplacement, &line))
            fprintf(stderr, "  #%02d %s + 0x%llx  (%s:%lu)\n", depth, name,
                (unsigned long long)displacement, line.FileName, line.LineNumber);
        else
            fprintf(stderr, "  #%02d %s + 0x%llx\n", depth, name, (unsigned long long)displacement);
    }
    SymCleanup(process);
    return EXCEPTION_EXECUTE_HANDLER;
}

void installCrashHandler()
{
    SetUnhandledExceptionFilter(reportCrash);
}
#elif defined(__GLIBC__) || defined(__APPLE__)
void reportPosixCrash(int signalNumber)
{
    const char banner[] = "\n*** crash signal ***\n";
    (void)write(STDERR_FILENO, banner, sizeof(banner) - 1);
    void* frames[32];
    const int depth = backtrace(frames, 32);
    backtrace_symbols_fd(frames, depth, STDERR_FILENO);
    std::signal(signalNumber, SIG_DFL);
    std::raise(signalNumber);
}

void installCrashHandler()
{
    std::signal(SIGSEGV, reportPosixCrash);
    std::signal(SIGABRT, reportPosixCrash);
}
#else
void installCrashHandler()
{
}
#endif

void traceProgress([[maybe_unused]] void* tag, float progress, const char* status)
{
    if (nullptr != status && '\0' != status[0]) {
        const AutoRemesher::ProcessMemorySnapshot memory = AutoRemesher::readProcessMemory();
        if (memory.workingSetBytes > 0 || memory.peakWorkingSetBytes > 0) {
            fprintf(stderr, "[trace %.3f | ws %.1f MB / peak %.1f MB] %s\n", progress,
                memory.workingSetBytes / (1024.0 * 1024.0),
                memory.peakWorkingSetBytes / (1024.0 * 1024.0),
                status);
        } else {
            fprintf(stderr, "[trace %.3f] %s\n", progress, status);
        }
    }
}

const char* g_outputPath = nullptr;

void writeObj(const char* path, const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces)
{
    FILE* fp = fopen(path, "wb");
    if (nullptr == fp) {
        fprintf(stderr, "failed to write %s\n", path);
        return;
    }
    for (const auto& vertex : vertices)
        fprintf(fp, "v %.17g %.17g %.17g\n", vertex.x(), vertex.y(), vertex.z());
    for (const auto& face : faces) {
        fputc('f', fp);
        for (const size_t index : face)
            fprintf(fp, " %zu", index + 1);
        fputc('\n', fp);
    }
    fclose(fp);
}

struct Sample {
    double seconds = 0.0;
    size_t quads = 0;
    size_t nonQuads = 0;
    size_t vertices = 0;
    // A bit exact fingerprint of the result, so two runs (different thread
    // counts, different builds) can be compared for equality.
    uint64_t geometryHash = 0;
};

uint64_t hashBytes(uint64_t hash, const void* data, size_t size)
{
    const unsigned char* bytes = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

uint64_t hashMesh(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces)
{
    uint64_t hash = 1469598103934665603ull;
    for (const auto& vertex : vertices) {
        const double coordinates[3] = { vertex.x(), vertex.y(), vertex.z() };
        hash = hashBytes(hash, coordinates, sizeof(coordinates));
    }
    for (const auto& face : faces) {
        const size_t count = face.size();
        hash = hashBytes(hash, &count, sizeof(count));
        hash = hashBytes(hash, face.data(), face.size() * sizeof(size_t));
    }
    return hash;
}

Sample runOnce(std::vector<AutoRemesher::Vector3>& vertices,
    std::vector<std::vector<size_t>>& triangles,
    bool releaseInput,
    size_t targetTriangleCount, double scaling, double adaptivity,
    double anisotropy, double sharpEdgeDegrees, double smoothNormalDegrees,
    bool exactTargetQuads, bool absoluteTolerance, double keepIslandFraction,
    bool weldPatches, bool gradedHoles, bool projectedCaps, bool localRemesh,
    std::vector<std::string>* phaseReport)
{
    AutoRemesher::AutoRemesher remesher(vertices, triangles);
    if (releaseInput) {
        // The remesher owns its input copy from here on.  A single run has no
        // use for the harness copy, and releasing it before remesh() keeps the
        // 1.3M-triangle fixture from being counted twice in the peak.
        std::vector<AutoRemesher::Vector3>().swap(vertices);
        std::vector<std::vector<size_t>>().swap(triangles);
    }
    remesher.setTargetTriangleCount(targetTriangleCount);
    remesher.setExactTargetQuads(exactTargetQuads);
    remesher.setRelativePositionTolerance(!absoluteTolerance);
    remesher.setIslandAreaFraction(keepIslandFraction);
    remesher.setWeldPatches(weldPatches);
    remesher.setGradedHoleFilling(gradedHoles);
    remesher.setProjectedHoleCaps(projectedCaps);
    remesher.setLocalRemesh(localRemesh);
    remesher.setScaling(scaling);
    remesher.setGradientAdaptivity(adaptivity);
    remesher.setAnisotropy(anisotropy);
    remesher.setSharpEdgeDegrees(sharpEdgeDegrees);
    remesher.setSmoothNormalDegrees(smoothNormalDegrees);
    if (nullptr != AutoRemesher::getEnvironment("AR_TRACE"))
        remesher.setProgressHandler(traceProgress);

    const auto start = std::chrono::high_resolution_clock::now();
    const bool ok = remesher.remesh();
    const auto stop = std::chrono::high_resolution_clock::now();

    Sample sample;
    sample.seconds = std::chrono::duration<double>(stop - start).count();
    if (!ok) {
        fprintf(stderr, "remesh() failed\n");
        return sample;
    }
    for (const auto& face : remesher.remeshedQuads()) {
        if (4 == face.size())
            ++sample.quads;
        else
            ++sample.nonQuads;
    }
    sample.vertices = remesher.remeshedVertices().size();
    sample.geometryHash = hashMesh(remesher.remeshedVertices(), remesher.remeshedQuads());
    if (nullptr != g_outputPath)
        writeObj(g_outputPath, remesher.remeshedVertices(), remesher.remeshedQuads());
    if (nullptr != phaseReport)
        *phaseReport = remesher.phaseReport();
    return sample;
}

} // namespace

int main(int argc, char** argv)
{
    installCrashHandler();
#if defined(AR_USE_MIMALLOC)
    // Eager purge (delay 0) keeps freed pages from lingering in each worker's
    // allocator arena between pipeline stages.  AR_MIMALLOC_PURGE_DELAY can
    // restore another delay for A/B runs; read through getEnvironment so the
    // value is recorded like every other AR_ knob.
    if (const char* purgeDelay = AutoRemesher::getEnvironment("AR_MIMALLOC_PURGE_DELAY"))
        mi_option_set(mi_option_purge_delay, atol(purgeDelay));
    else
        mi_option_set(mi_option_purge_delay, 0);
#endif
    const char* input = nullptr;
    size_t targetQuads = 20000;
    double scaling = 1.0;
    double adaptivity = 0.5;
    double anisotropy = 0.0;
    double sharpEdgeDegrees = 60.0;
    double smoothNormalDegrees = 0.0;
    int repeat = 1;
    int threads = 0;
    bool verbose = false;
    bool exactTargetQuads = false;
    bool absoluteTolerance = false;
    double keepIslandFraction = 0.0;
    bool weldPatches = false;
    bool gradedHoles = true;
    bool projectedCaps = false;
    bool localRemesh = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const auto value = [&]() { return (i + 1 < argc) ? argv[++i] : ""; };
        if (arg == "--input")
            input = value();
        else if (arg == "--target-quads")
            targetQuads = (size_t)atoll(value());
        else if (arg == "--edge-scaling")
            scaling = atof(value());
        else if (arg == "--adaptivity")
            adaptivity = atof(value());
        else if (arg == "--anisotropy")
            anisotropy = atof(value());
        else if (arg == "--sharp-edge")
            sharpEdgeDegrees = atof(value());
        else if (arg == "--smooth-normal")
            smoothNormalDegrees = atof(value());
        else if (arg == "--repeat")
            repeat = atoi(value());
        else if (arg == "--threads")
            threads = atoi(value());
        else if (arg == "--verbose")
            verbose = true;
        else if (arg == "--exact-target-quads")
            exactTargetQuads = true;
        else if (arg == "--absolute-tolerance")
            absoluteTolerance = true;
        else if (arg == "--keep-island-fraction")
            keepIslandFraction = atof(value());
        else if (arg == "--keep-all-islands")
            keepIslandFraction = 1e-9;
        else if (arg == "--weld-patches")
            weldPatches = true;
        else if (arg == "--graded-holes")
            gradedHoles = true;
        else if (arg == "--legacy-holes")
            gradedHoles = false;
        else if (arg == "--projected-caps")
            projectedCaps = true;
        else if (arg == "--local-remesh")
            localRemesh = true;
        else if (arg == "--output") {
            static std::string outputStorage;
            outputStorage = value();
            g_outputPath = outputStorage.c_str();
        }
    }
    // One global_control for the whole run: this is how a thread count is pinned, so
    // results from different thread counts can be compared for bit equality.
    std::optional<tbb::global_control> parallelism;
    if (threads > 0) {
        parallelism.emplace(tbb::global_control::max_allowed_parallelism,
            static_cast<size_t>(threads));
    }
    if (nullptr == input) {
        fprintf(stderr, "usage: arbench --input model.obj --target-quads N [--repeat N] [--threads N] [--exact-target-quads]\n");
        return 1;
    }

    std::vector<AutoRemesher::Vector3> vertices;
    std::vector<std::vector<size_t>> triangles;
    // AR_BENCH_WHOLE_FILE keeps the old slurp-the-file reader reachable, so the
    // streaming path can be A/B'd against it without rebuilding.
    const bool wholeFileReader = nullptr != getenv("AR_BENCH_WHOLE_FILE");
    const bool loaded = wholeFileReader
        ? loadObjWholeFile(input, &vertices, &triangles)
        : loadObj(input, &vertices, &triangles);
    if (!loaded) {
        fprintf(stderr, "failed to load %s\n", input);
        return 1;
    }
    printf("input: %s\n", input);
    printf("vertices: %zu  triangles: %zu  target quads: %zu  threads: %u\n",
        vertices.size(), triangles.size(), targetQuads, std::thread::hardware_concurrency());

    std::vector<double> times;
    Sample last;
    std::vector<std::string> phaseReport;
    for (int i = 0; i < repeat; ++i) {
        last = runOnce(vertices, triangles, 1 == repeat, targetQuads * 2, scaling, adaptivity,
            anisotropy, sharpEdgeDegrees, smoothNormalDegrees, exactTargetQuads,
            absoluteTolerance, keepIslandFraction, weldPatches, gradedHoles,
            projectedCaps, localRemesh, &phaseReport);
        times.push_back(last.seconds);
        printf("run %d: %.3f s  quads %zu  non-quads %zu  vertices %zu  hash %016llx\n",
            i + 1, last.seconds, last.quads, last.nonQuads, last.vertices,
            (unsigned long long)last.geometryHash);
        fflush(stdout);
    }

    std::sort(times.begin(), times.end());
    printf("best: %.3f s  median: %.3f s\n", times.front(), times[times.size() / 2]);

    const AutoRemesher::ProcessMemorySnapshot memory = AutoRemesher::readProcessMemory();
    if (memory.peakWorkingSetBytes > 0)
        printf("peak working set: %.1f MB\n", memory.peakWorkingSetBytes / (1024.0 * 1024.0));

    if (verbose) {
        for (const auto& line : phaseReport)
            printf("%s\n", line.c_str());
    }
    return 0;
}
