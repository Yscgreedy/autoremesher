#include "cli_usage_generated.h"
#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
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
#include <string_view>
#include <vector>

#ifndef AR_VERSION
#define AR_VERSION "1.4.0"
#endif

#include <oneapi/tbb/global_control.h>

#include "cli_internal.h"
#include "cli_spec.h"

namespace cli {

// ---------------------------------------------------------------- JSON output

std::string jsonEscape(std::string_view text)
{
    std::string out;
    out.reserve(text.size() + 8);
    for (const char c : text) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buffer[8];
                snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned char>(c));
                out += buffer;
            } else {
                out += c;
            }
        }
    }
    return out;
}

void emitLine(std::string_view line)
{
    fwrite(line.data(), 1, line.size(), stdout);
    fputc('\n', stdout);
    fflush(stdout);
}

// Paths are shown with forward slashes: readable on every platform and free of
// backslash escapes inside the JSON events.
std::string displayPath(std::string_view path)
{
    std::string out(path);
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

// -------------------------------------------------------------------- options

// Defined with the report helpers below; declared here because --version needs it
// from inside parseArgs, which runs before any of the reporting code.
std::string versionLine(const char* argv0);

// A preset is a name for one point in the four-knob space, because "organic"
// and "hard-surface" are what a user actually thinks in.  The organic point is
// the historical default, so a plain run without --preset keeps producing the
// same quads byte for byte.

const Preset kPresets[] = {
    { "organic", 60.0, 0.0, 0.5, 0.0, 1.0 },
    // Hard surface: keep creases (a lower sharp threshold marks more edges
    // sharp), smooth normals only across shallow blends, and let the density
    // follow curvature less, because flat panels should stay evenly dense.
    { "hard-surface", 40.0, 30.0, 0.2, 0.0, 1.0 },
};

const Preset* findPreset(std::string_view name)
{
    for (const Preset& preset : kPresets) {
        if (name == preset.name)
            return &preset;
    }
    return nullptr;
}

void applyPreset(Options* options)
{
    const Preset* preset = findPreset(options->preset);
    if (nullptr == preset)
        return;
    if (!options->sharpEdgeDegrees)
        options->sharpEdgeDegrees = preset->sharpEdgeDegrees;
    if (!options->smoothNormalDegrees)
        options->smoothNormalDegrees = preset->smoothNormalDegrees;
    if (!options->adaptivity)
        options->adaptivity = preset->adaptivity;
    if (!options->anisotropy)
        options->anisotropy = preset->anisotropy;
    if (!options->edgeScaling)
        options->edgeScaling = preset->edgeScaling;
}

// The help text is generated from the single flag table in cli_spec.cpp:
// formatting it here as well is what made --help, the contract JSON and the
// parser disagree.  Regenerate with tools/gen_cli_spec.py --write-inc.
const char* kUsage = kUsageText;

// ------------------------------------------------------------- preset file
// A deliberately small JSON reader: the file is a flat object of knobs, and being
// strict about what it understands is the point.  Silently ignoring an unknown key
// is the worst outcome available - the caller believes its knob took effect and
// every decision it makes afterwards is wrong.
bool applyPresetFile(const std::string& path, Options* options, int* exitCode)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        fprintf(stderr, "error: failed to open preset file %s\n", displayPath(path).c_str());
        *exitCode = 1;
        return false;
    }
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    const std::string text = buffer.str();

    const auto namedAny = [options](std::initializer_list<const char*> flags) {
        for (const char* flag : flags) {
            if (options->explicitFlags.contains(flag))
                return true;
        }
        return false;
    };

    const std::string_view textView(text);
    size_t cursor = 0;
    size_t applied = 0;
    bool sawObject = false;
    while (cursor < textView.size()) {
        const char c = textView[cursor];
        if (c == '{') {
            sawObject = true;
            ++cursor;
            continue;
        }
        if (c == '}' || c == ',' || c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            ++cursor;
            continue;
        }
        if (c != '"') {
            fprintf(stderr, "error: preset file %s is not a flat JSON object at offset %zu\n",
                displayPath(path).c_str(), cursor);
            *exitCode = 1;
            return false;
        }
        size_t keyEnd = textView.find('"', cursor + 1);
        if (std::string_view::npos == keyEnd) {
            *exitCode = 1;
            return false;
        }
        const std::string_view key = textView.substr(cursor + 1, keyEnd - cursor - 1);
        cursor = keyEnd + 1;
        while (cursor < textView.size() && textView[cursor] != ':')
            ++cursor;
        if (cursor >= textView.size()) {
            *exitCode = 1;
            return false;
        }
        ++cursor;
        while (cursor < textView.size() && (textView[cursor] == ' ' || textView[cursor] == '\t'))
            ++cursor;
        bool quoted = false;
        std::string_view value;
        if (cursor < textView.size() && textView[cursor] == '"') {
            quoted = true;
            const size_t valueEnd = textView.find('"', cursor + 1);
            if (std::string_view::npos == valueEnd) {
                *exitCode = 1;
                return false;
            }
            value = textView.substr(cursor + 1, valueEnd - cursor - 1);
            cursor = valueEnd + 1;
        } else {
            const size_t valueStart = cursor;
            while (cursor < textView.size() && textView[cursor] != ',' && textView[cursor] != '}'
                && textView[cursor] != ' ' && textView[cursor] != '\n' && textView[cursor] != '\r') {
                ++cursor;
            }
            value = textView.substr(valueStart, cursor - valueStart);
        }

        double number = 0.0;
        bool numeric = false;
        if (!quoted && !value.empty()) {
            char stackBuf[64];
            std::string heapBuf;
            const char* numPtr = nullptr;
            if (value.size() < sizeof(stackBuf)) {
                std::memcpy(stackBuf, value.data(), value.size());
                stackBuf[value.size()] = '\0';
                numPtr = stackBuf;
            } else {
                heapBuf.assign(value);
                numPtr = heapBuf.c_str();
            }
            char* end = nullptr;
            number = strtod(numPtr, &end);
            numeric = end != numPtr && *end == '\0';
        }
        const bool flag = !quoted && (value == "true" || value == "false");
        bool handled = true;

        if (key == "targetQuads" && numeric) {
            if (!namedAny({ "--target-quads", "-q" })) {
                // Refused rather than raised, the same policy --assume-yield follows: a
                // caller that wrote 0 deserves to hear that 0 is not a budget.
                if (!(number >= 1.0)) {
                    fprintf(stderr,
                        "preset file %s: targetQuads %g is out of range: the budget must be "
                        "at least 1 quad\n",
                        displayPath(path).c_str(), number);
                    *exitCode = 1;
                    return false;
                }
                options->targetQuads = static_cast<size_t>(number);
            }
        } else if (key == "adaptivity" && numeric) {
            if (!namedAny({ "--adaptivity" }))
                options->adaptivity = number;
        } else if (key == "anisotropy" && numeric) {
            if (!namedAny({ "--anisotropy" }))
                options->anisotropy = number;
        } else if (key == "sharpEdgeDegrees" && numeric) {
            if (!namedAny({ "--sharp-edge" }))
                options->sharpEdgeDegrees = number;
        } else if (key == "smoothNormalDegrees" && numeric) {
            if (!namedAny({ "--smooth-normal" }))
                options->smoothNormalDegrees = number;
        } else if (key == "edgeScaling" && numeric) {
            if (!namedAny({ "--edge-scaling" }))
                options->edgeScaling = number;
        } else if (key == "keepIslandFraction" && numeric) {
            if (!namedAny({ "--keep-island-fraction", "--keep-all-islands" }))
                options->keepIslandFraction = number;
        } else if (key == "maxAspect" && numeric) {
            if (!namedAny({ "--max-aspect" }))
                options->maxAspect = number;
        } else if (key == "threads" && numeric) {
            if (!namedAny({ "--threads" }))
                options->threads = static_cast<int>(number);
        } else if (key == "symmetryPlane" && numeric) {
            if (!namedAny({ "--symmetry-plane" }))
                options->symmetryPlane = number;
        } else if (key == "symmetryTolerance" && numeric) {
            if (!namedAny({ "--symmetry-tolerance" }))
                options->symmetryTolerance = number;
        } else if (key == "preset" && quoted) {
            if (!namedAny({ "--preset", "--model-type" })) {
                std::string_view type = value;
                if (type == "hardsurface" || type == "hard")
                    type = "hard-surface";
                if (nullptr != findPreset(type))
                    options->preset = std::string(type);
                else
                    handled = false;
            }
        } else if (key == "uvMode" && quoted) {
            if (!namedAny({ "--uv-mode" }) && (value == "corner" || value == "vertex" || value == "hybrid" || value == "seam"))
                options->uvMode = std::string(value);
            else if (namedAny({ "--uv-mode" }))
                handled = true;
            else
                handled = false;
        } else if (key == "upsampleMode" && quoted) {
            if (!namedAny({ "--upsample-mode" }) && (value == "loop" || value == "phong"))
                options->upsampleMode = std::string(value);
            else if (namedAny({ "--upsample-mode" }))
                handled = true;
            else
                handled = false;
        } else if (key == "unitHint" && quoted) {
            if (!namedAny({ "--unit-hint" }) && (value == "mm" || value == "cm" || value == "m"))
                options->unitHint = std::string(value);
            else if (!namedAny({ "--unit-hint" }))
                handled = false;
        } else if (key == "symmetryMode" && quoted) {
            if (!namedAny({ "--symmetry-mode", "--symmetry" })
                && (value == "check" || value == "snap" || value == "soft-snap"
                    || value == "mirror" || value == "mirror-half" || value == "pre-mirror"))
                options->symmetryMode = value == "mirror-half" ? std::string("mirror") : std::string(value);
            else if (!namedAny({ "--symmetry-mode", "--symmetry" }))
                handled = false;
        } else if (key == "symmetryAxis" && quoted) {
            if (!namedAny({ "--symmetry" })) {
                if (value == "x")
                    options->symmetryAxis = 1;
                else if (value == "y")
                    options->symmetryAxis = 2;
                else if (value == "z")
                    options->symmetryAxis = 3;
                else if (value == "none")
                    options->symmetryAxis = 0;
                else
                    handled = false;
            }
        } else if (key == "exactTargetQuads" && flag) {
            if (!namedAny({ "--exact-target-quads", "--legacy-target-quads" }))
                options->exactTargetQuads = (value == "true");
        } else if (key == "relativeTolerance" && flag) {
            if (!namedAny({ "--relative-tolerance", "--absolute-tolerance" }))
                options->relativeTolerance = (value == "true");
        } else if (key == "weldPatches" && flag) {
            if (!namedAny({ "--weld-patches" }))
                options->weldPatches = (value == "true");
        } else if (key == "gradedHoles" && flag) {
            if (!namedAny({ "--graded-holes", "--legacy-holes" }))
                options->gradedHoles = (value == "true");
        } else if (key == "projectedCaps" && flag) {
            if (!namedAny({ "--projected-caps" }))
                options->projectedCaps = (value == "true");
        } else if (key == "localRemesh" && flag) {
            if (!namedAny({ "--local-remesh" }))
                options->localRemesh = (value == "true");
        } else if (key == "cleanDegenerate" && flag) {
            if (!namedAny({ "--clean-degenerate", "--no-clean-degenerate" }))
                options->cleanDegenerate = (value == "true");
        } else if (key == "sealClosedInputHoles" && flag) {
            if (!namedAny({ "--seal-closed-holes", "--no-seal-closed-holes" }))
                options->sealClosedInputHoles = (value == "true");
        } else if (key == "writeUvs" && flag) {
            if (!namedAny({ "--no-uv" }))
                options->writeUvs = (value == "true");
        } else if (key == "writeNormals" && flag) {
            if (!namedAny({ "--no-normals" }))
                options->writeNormals = (value == "true");
        } else if (key == "symmetryKeepPositive" && flag) {
            if (!namedAny({ "--symmetry-keep" }))
                options->symmetryKeepPositive = (value == "true");
        } else if (key == "lodBake" && flag) {
            if (!namedAny({ "--lod-bake" })) {
                if (value == "true" || value == "per-level") {
                    options->lodBake = true;
                    options->lodBakeMode = "per-level";
                } else if (value == "shared") {
                    options->lodBake = true;
                    options->lodBakeMode = "shared";
                } else if (value == "false" || value == "off") {
                    options->lodBake = false;
                    options->lodBakeMode = "off";
                }
            }
        } else if (key == "intentMap" && quoted) {
            if (!namedAny({ "--intent-map" })) {
                std::vector<IntentRule> parsed;
                std::string parseError;
                if (parseIntentMapSpec(value, &parsed, &parseError)) {
                    options->intentMap = std::move(parsed);
                    options->intentMapSpec = std::string(value);
                } else {
                    handled = false;
                }
            }
        } else {
            handled = false;
        }

        if (!handled) {
            // A warning, not a silent skip and not a hard failure: a typo in a
            // shared preset file should be loud without stopping a batch run.
            fprintf(stderr, "warning: preset file %s: ignored unknown or malformed key '%.*s'\n",
                displayPath(path).c_str(), static_cast<int>(key.size()), key.data());
        } else {
            ++applied;
        }
    }
    if (!sawObject) {
        fprintf(stderr, "error: preset file %s is not a JSON object\n", displayPath(path).c_str());
        *exitCode = 1;
        return false;
    }
    if (!options->quiet)
        fprintf(stderr, "preset file: %s (%zu knob(s) applied, command line wins)\n",
            displayPath(path).c_str(), applied);
    return true;
}

// Spellings this build still parses but no longer advertises.  The tier table in
// cli_spec.cpp owns the list and the replacement text; this function only turns it
// into the one structured event the protocol defines (code "deprecated_flag", the
// replacement as the suggestion).
//
// It runs after the argv loop, not where the flag is matched, because --json and
// --quiet decide how a warning is delivered and either may appear after the flag
// that triggered it.  Before that point the same call would write a plain stderr
// line to a run that asked for JSON, or a JSON event to a run that asked for
// silence.
void reportDeprecatedFlags(const Options& options)
{
    for (const std::string& flag : options.explicitFlags) {
        const FlagSpec* row = findFlag(flag.c_str());
        if (nullptr == row || Tier::Deprecated != row->tier)
            continue;
        std::string message = flag + " is deprecated; it is still parsed, and it will be "
                                     "removed in a later release";
        const std::string suggestion = nullptr == row->replacement ? std::string() : row->replacement;
        if (!suggestion.empty())
            message += ". Instead: " + suggestion;
        emitWarning(options, "deprecated_flag", message, 0, suggestion);
    }
}

// --lods takes a comma-separated budget list: "100%,50%,25%" is a share of the
// level-0 quad count and "20000,8000" is an absolute count per level, so one list
// covers both spellings the issue asks for.  A share is stored as 0 < r <= 1 and an
// absolute count as -n, which keeps Options.lodRatios a plain vector<double>.
bool parseLodRatios(std::string_view text, std::vector<double>* ratios)
{
    ratios->clear();
    size_t cursor = 0;
    while (cursor <= text.size()) {
        const size_t comma = text.find(',', cursor);
        std::string_view token = text.substr(cursor, std::string_view::npos == comma ? std::string_view::npos : comma - cursor);
        cursor = std::string_view::npos == comma ? text.size() + 1 : comma + 1;
        const size_t first = token.find_first_not_of(" \t");
        const size_t last = token.find_last_not_of(" \t");
        if (std::string_view::npos == first)
            return false;
        token = token.substr(first, last - first + 1);
        const bool share = token.size() > 1 && token.back() == '%';
        const std::string_view digits = share ? token.substr(0, token.size() - 1) : token;
        char stackBuf[64];
        std::string heapBuf;
        const char* numPtr = nullptr;
        if (digits.size() < sizeof(stackBuf)) {
            std::memcpy(stackBuf, digits.data(), digits.size());
            stackBuf[digits.size()] = '\0';
            numPtr = stackBuf;
        } else {
            heapBuf.assign(digits);
            numPtr = heapBuf.c_str();
        }
        char* end = nullptr;
        const double parsed = strtod(numPtr, &end);
        if (end == numPtr || nullptr == end || '\0' != *end || !(parsed > 0.0))
            return false;
        if (share) {
            if (parsed > 100.0)
                return false;
            ratios->push_back(parsed / 100.0);
        } else {
            // A bare count is a quad budget, so 0.5 of a quad is not one.
            if (parsed < 1.0)
                return false;
            ratios->push_back(-std::floor(parsed + 0.5));
        }
        if (ratios->size() > 16)
            return false;
    }
    return !ratios->empty();
}

bool parseArgs(int argc, char** argv, Options* options, int* exitCode)
{
    bool seenInput = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const auto value = [&]() -> std::string {
            if (i + 1 < argc)
                return argv[++i];
            return std::string();
        };
        const auto number = [&]() -> double {
            const std::string text = value();
            if (text.empty()) {
                fprintf(stderr, "missing value for %s\n", arg.c_str());
                *exitCode = 1;
                return 0.0;
            }
            char* end = nullptr;
            const double parsed = strtod(text.c_str(), &end);
            if (end == text.c_str()) {
                fprintf(stderr, "invalid number '%s' for %s\n", text.c_str(), arg.c_str());
                *exitCode = 1;
                return 0.0;
            }
            return parsed;
        };

        if (arg == "-h" || arg == "--help") {
            fputs(kUsage, stdout);
            *exitCode = 0;
            return false;
        }
        if (arg == "--help-all") {
            // The same table, unfiltered: the advanced knobs, the legacy
            // algorithms and the deprecated spellings with their replacement.
            fputs(kUsageAllText, stdout);
            *exitCode = 0;
            return false;
        }
        if (arg == "-v" || arg == "--version") {
            // Version, commit, build timestamp and the size of this very file: a
            // report that cites only "1.2.0" points at whichever build the reader
            // happens to have, and two of them were not the same binary.
            printf("AutoRemesher %s\n", versionLine(argc > 0 ? argv[0] : nullptr).c_str());
            *exitCode = 0;
            return false;
        }
        if (arg == "-i" || arg == "--input") {
            options->input = value();
            seenInput = !options->input.empty();
        } else if (arg == "-o" || arg == "--output") {
            options->output = value();
        } else if (arg == "-q" || arg == "--target-quads") {
            const double parsed = number();
            if (*exitCode)
                return false;
            // The budget used to be raised to 1 in silence, which turned "I asked for
            // 0" into "I got one quad" with nothing in the report saying so.  Refuse
            // it instead, as --assume-yield does.
            if (!(parsed >= 1.0)) {
                fprintf(stderr,
                    "--target-quads %g is out of range: the budget must be at least 1 quad\n",
                    parsed);
                *exitCode = 1;
                return false;
            }
            options->targetQuads = static_cast<size_t>(parsed);
        } else if (arg == "--adaptivity") {
            options->adaptivity = number();
        } else if (arg == "--anisotropy") {
            options->anisotropy = number();
        } else if (arg == "--sharp-edge") {
            options->sharpEdgeDegrees = number();
        } else if (arg == "--smooth-normal") {
            options->smoothNormalDegrees = number();
        } else if (arg == "--edge-scaling") {
            options->edgeScaling = number();
        } else if (arg == "--preset" || arg == "--model-type") {
            std::string type = value();
            if (type.empty())
                type = "organic";
            if (type == "hardsurface" || type == "hard")
                type = "hard-surface";
            if (nullptr == findPreset(type)) {
                fprintf(stderr, "unknown preset '%s' (known:", type.c_str());
                for (const Preset& preset : kPresets)
                    fprintf(stderr, " %s", preset.name);
                fprintf(stderr, ")\n");
                *exitCode = 1;
                return false;
            }
            options->preset = type;
        } else if (arg == "--exact-target-quads") {
            options->exactTargetQuads = true;
        } else if (arg == "--legacy-target-quads") {
            options->exactTargetQuads = false;
        } else if (arg == "--absolute-tolerance") {
            options->relativeTolerance = false;
        } else if (arg == "--relative-tolerance") {
            options->relativeTolerance = true;
        } else if (arg == "--keep-island-fraction") {
            options->keepIslandFraction = number();
        } else if (arg == "--keep-all-islands") {
            options->keepIslandFraction = 1e-9;
        } else if (arg == "--weld-patches") {
            options->weldPatches = true;
        } else if (arg == "--graded-holes") {
            options->gradedHoles = true;
        } else if (arg == "--legacy-holes") {
            options->gradedHoles = false;
        } else if (arg == "--projected-caps") {
            options->projectedCaps = true;
        } else if (arg == "--uv-pack-items") {
            const std::string items = value();
            if (items == "chart" || items == "chart-per-island")
                options->uvPackItemFaces = 0;
            else if (items == "face" || items == "per-face")
                options->uvPackItemFaces = 1;
            else {
                fprintf(stderr, "unknown uv pack item '%s' (chart|face)\n", items.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--no-seal-closed-holes") {
            options->sealClosedInputHoles = false;
        } else if (arg == "--seal-closed-holes") {
            options->sealClosedInputHoles = true;
        } else if (arg == "--local-remesh") {
            options->localRemesh = true;
        } else if (arg == "--threads") {
            options->threads = static_cast<int>(number());
        } else if (arg == "--auto-select") {
            options->autoSelect = true;
        } else if (arg == "--auto-candidates") {
            const int n = static_cast<int>(number());
            if (*exitCode)
                return false;
            // The count has a real interval (2..6) and a request outside it used to be
            // clamped without a word; refuse it, as --assume-yield does.
            if (n < 2 || n > 6) {
                fprintf(stderr,
                    "--auto-candidates %d is out of range: the candidate count must be "
                    "within 2..6\n",
                    n);
                *exitCode = 1;
                return false;
            }
            options->autoCandidates = n;
        } else if (arg == "--density-from-vertex-color") {
            options->densityFromVertexColor = true;
        } else if (arg == "--density-map") {
            options->densityMapPath = value();
        } else if (arg == "--material-boundaries") {
            options->materialBoundaries = true;
        } else if (arg == "--symmetry") {
            const std::string axis = value();
            if (axis == "x" || axis == "X")
                options->symmetryAxis = 1;
            else if (axis == "y" || axis == "Y")
                options->symmetryAxis = 2;
            else if (axis == "z" || axis == "Z")
                options->symmetryAxis = 3;
            else if (axis.empty() || axis == "none" || axis == "off")
                options->symmetryAxis = 0;
            else if (axis == "check" || axis == "snap" || axis == "soft-snap" || axis == "pre-mirror") {
                // A mode without an axis still needs one to measure the mirror
                // plane, and x is what a single-view asset is almost always
                // built along.
                options->symmetryMode = axis;
                if (0 == options->symmetryAxis)
                    options->symmetryAxis = 1;
            } else if (axis == "mirror" || axis == "mirror-half") {
                options->symmetryMode = "mirror";
                if (0 == options->symmetryAxis)
                    options->symmetryAxis = 1;
            } else {
                fprintf(stderr, "unknown symmetry axis '%s' (x|y|z|check|snap|soft-snap|mirror|pre-mirror|none)\n", axis.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--symmetry-mode") {
            const std::string mode = value();
            if (mode == "check" || mode == "snap" || mode == "soft-snap"
                || mode == "mirror" || mode == "mirror-half" || mode == "pre-mirror") {
                options->symmetryMode = mode == "mirror-half" ? "mirror" : mode;
                // A mode without an axis still needs one; x is what a single-view
                // asset is built along, and silently doing nothing is worse.
                if (0 == options->symmetryAxis)
                    options->symmetryAxis = 1;
            } else {
                fprintf(stderr, "unknown symmetry mode '%s' (check|snap|soft-snap|mirror|pre-mirror)\n", mode.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--symmetry-min-match") {
            const double pct = number();
            options->symmetryMinMatch = std::clamp(pct, 0.0, 100.0);
        } else if (arg == "--symmetry-keep") {
            const std::string side = value();
            if (side == "positive" || side == "+" || side == "plus") {
                options->symmetryKeepPositive = true;
            } else if (side == "negative" || side == "-" || side == "minus") {
                options->symmetryKeepPositive = false;
            } else {
                fprintf(stderr, "unknown symmetry side '%s' (positive|negative)\n", side.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--symmetry-plane") {
            options->symmetryPlane = number();
        } else if (arg == "--check-only") {
            options->checkOnly = true;
        } else if (arg == "--preset-file") {
            options->presetFile = value();
        } else if (arg == "--unit-hint") {
            const std::string unit = value();
            if (unit == "mm" || unit == "cm" || unit == "m") {
                options->unitHint = unit;
            } else {
                fprintf(stderr, "unknown unit '%s' (mm|cm|m)\n", unit.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--no-clean-degenerate") {
            options->cleanDegenerate = false;
        } else if (arg == "--clean-degenerate") {
            options->cleanDegenerate = true;
        } else if (arg == "--max-aspect") {
            options->maxAspect = number();
        } else if (arg == "--export-collision") {
            const std::string mode = value();
            if (mode == "none" || mode == "hull" || mode == "simplified") {
                options->collisionMode = mode;
            } else {
                fprintf(stderr, "unknown collision mode '%s' (none|hull|simplified)\n", mode.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--collision-target-faces") {
            // A body with fewer than four triangles cannot close, and one with
            // thousands is not a collision proxy: refuse the number here instead of
            // letting the simplifier quietly produce neither.
            const int faces = static_cast<int>(number());
            if (faces < 4 || faces > 100000) {
                fprintf(stderr, "--collision-target-faces %d is out of range (4..100000)\n", faces);
                *exitCode = 1;
                return false;
            }
            options->collisionTargetFaces = static_cast<size_t>(faces);
        } else if (arg == "--subd-limit-fit") {
            options->subdLimitFit = true;
        } else if (arg == "--no-subd-limit-fit") {
            options->subdLimitFit = false;
        } else if (arg == "--twist-relax") {
            options->twistRelax = static_cast<int>(number());
        } else if (arg == "--twist-relax-strength") {
            options->twistRelaxStrength = number();
        } else if (arg == "--no-flow-metrics") {
            options->measureFlow = false;
        } else if (arg == "--output-format") {
            const std::string format = value();
            if (format == "obj" || format == "glb" || format == "both") {
                options->outputFormat = format;
            } else {
                fprintf(stderr, "unknown output format '%s' (obj|glb|both)\n", format.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--gltf-quantize") {
            options->gltfQuantize = true;
        } else if (arg == "--gltf-compress") {
            const std::string mode = value();
            if (mode == "none" || mode == "meshopt") {
                options->gltfCompress = mode;
            } else {
                fprintf(stderr, "unknown gltf compress mode '%s' (none|meshopt)\n", mode.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--bake-textures") {
            options->bakeTextures = true;
        } else if (arg == "--bake-normal") {
            options->bakeNormal = true;
        } else if (arg == "--bake-orm") {
            options->bakeOrm = true;
        } else if (arg == "--bake-height") {
            options->bakeHeight = true;
        } else if (arg == "--bake-id") {
            options->bakeColorId = true;
        } else if (arg == "--bake-geom-ao") {
            options->bakeGeomAo = true;
        } else if (arg == "--bake-curvature") {
            options->bakeCurvature = true;
        } else if (arg == "--bake-thickness") {
            options->bakeThickness = true;
        } else if (arg == "--bake-bent-normal") {
            options->bakeBentNormal = true;
        } else if (arg == "--bake-ao-samples") {
            const long long samples = static_cast<long long>(number());
            if (samples < 4 || samples > 256) {
                fprintf(stderr, "--bake-ao-samples must be 4..256\n");
                *exitCode = 1;
                return false;
            }
            options->bakeAoSamples = static_cast<int>(samples);
        } else if (arg == "--bake-ao-distance") {
            const double dist = number();
            if (!std::isfinite(dist) || dist < 0.0 || dist > 1000.0) {
                fprintf(stderr, "--bake-ao-distance must be 0..1000\n");
                *exitCode = 1;
                return false;
            }
            options->bakeAoDistance = dist;
        } else if (arg == "--min-remesh-faces") {
            const long long faces = static_cast<long long>(number());
            if (faces < 0) {
                fprintf(stderr, "--min-remesh-faces must be >= 0\n");
                *exitCode = 1;
                return false;
            }
            options->minRemeshFaces = static_cast<size_t>(faces);
        } else if (arg == "--uv-pack-by-material") {
            options->uvPackByMaterial = true;
        } else if (arg == "--upsample-smooth") {
            options->upsampleSmooth = true;
        } else if (arg == "--no-upsample-smooth") {
            options->upsampleSmooth = false;
        } else if (arg == "--upsample-levels") {
            // A level count is a power of four in triangles, so 1..4 covers
            // everything the ceiling below would allow anyway; refusing here beats
            // a silent clamp that leaves the caller thinking it asked for 6.
            const long long levels = static_cast<long long>(number());
            if (levels < 1 || levels > 4) {
                fprintf(stderr, "--upsample-levels must be 1..4\n");
                *exitCode = 1;
                return false;
            }
            options->upsampleLevels = static_cast<int>(levels);
        } else if (arg == "--upsample-mode") {
            const std::string mode = value();
            if (mode == "loop" || mode == "phong") {
                options->upsampleMode = mode;
            } else {
                fprintf(stderr, "unknown upsample mode '%s' (loop|phong)\n", mode.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--uv-relax") {
            const long long iterations = static_cast<long long>(number());
            if (iterations < 0 || iterations > 64) {
                fprintf(stderr, "--uv-relax must be 0..64\n");
                *exitCode = 1;
                return false;
            }
            options->uvRelax = static_cast<int>(iterations);
        } else if (arg == "--uv-padding-px") {
            options->uvPaddingPx = number();
            if (options->uvPaddingPx < 0.0) {
                fprintf(stderr, "--uv-padding-px must be >= 0\n");
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--bake-res") {
            const long long resolution = static_cast<long long>(number());
            if (resolution != 512 && resolution != 1024 && resolution != 1536
                && resolution != 2048 && resolution != 4096) {
                fprintf(stderr, "--bake-res must be 512, 1024, 1536, 2048 or 4096\n");
                *exitCode = 1;
                return false;
            }
            options->bakeResolution = static_cast<size_t>(resolution);
        } else if (arg == "--uv-margin") {
            const double margin = number();
            // A margin is a gap in the same units as the layout, which is then
            // scaled into [0,1]^2.  Shrinking the usable square by 2*margin has to
            // leave a square behind: at 0.5 the fit is still a layout (4x less
            // area), at 6 the usable box is negative, every chart is scaled to
            // nothing and "coverage 0, overlap 0" is measured on an empty set -
            // which reads as a clean layout and is the exact opposite.  Refuse it
            // instead of writing a collapsed file.
            const double limit = 0.5;
            if (margin > limit || margin < -40.0) {
                fprintf(stderr,
                    "--uv-margin %g is out of range: an absolute margin must be within 0..%g, "
                    "a negative one within -40..0 (it is a multiple of 5%% of the average "
                    "item size: -1 = 5%%, -2 = 10%%, -40 = 200%%)\n",
                    margin, limit);
                *exitCode = 1;
                return false;
            }
            options->uvMargin = margin;
        } else if (arg == "--uv-pack-repairs") {
            options->uvPackRepairs = static_cast<int>(number());
        } else if (arg == "--uv-overlap-target") {
            const double target = number();
            if (!(target >= 0.0) || target > 50.0) {
                fprintf(stderr, "--uv-overlap-target %g is out of range (0..50 percent)\n", target);
                *exitCode = 1;
                return false;
            }
            options->uvOverlapTarget = target;
        } else if (arg == "--feature-deg") {
            const double degrees = number();
            // The crease mask clamps to [1, 179] because a dihedral cannot
            // distinguish anything narrower; accepting a wider range here only
            // produced a report that echoed a threshold the geometry never used.
            if (!(degrees >= 1.0) || degrees > 179.0) {
                fprintf(stderr,
                    "--feature-deg %g is out of range: the feature angle must be within "
                    "1..179 (the crease mask clamps to the same interval)\n",
                    degrees);
                *exitCode = 1;
                return false;
            }
            options->featureDegrees = degrees;
        } else if (arg == "--uv-split-self-overlap") {
            options->uvSplitSelfOverlap = true;
        } else if (arg == "--no-uv-split-self-overlap") {
            options->uvSplitSelfOverlap = false;
        } else if (arg == "--intent") {
            const std::string intent = value();
            if (intent == "default" || intent == "static-detail" || intent == "rigged-deform" || intent == "cloth-sim") {
                options->intent = intent;
            } else {
                fprintf(stderr, "unknown intent '%s' (default|static-detail|rigged-deform|cloth-sim)\n", intent.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--intent-map") {
            const std::string spec = value();
            std::vector<IntentRule> parsed;
            std::string parseError;
            if (!parseIntentMapSpec(spec, &parsed, &parseError)) {
                fprintf(stderr, "--intent-map: %s\n", parseError.c_str());
                *exitCode = 1;
                return false;
            }
            options->intentMap.insert(options->intentMap.end(), parsed.begin(), parsed.end());
            if (!options->intentMapSpec.empty())
                options->intentMapSpec += ",";
            options->intentMapSpec += spec;
        } else if (arg == "--skin-map") {
            options->skinMapPath = value();
            if (options->skinMapPath.empty()) {
                fprintf(stderr, "--skin-map needs a path\n");
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--transfer-skin") {
            options->transferSkinning = true;
        } else if (arg == "--no-transfer-skin") {
            options->transferSkinning = false;
        } else if (arg == "--export-skin") {
            options->exportSkinPath = value();
            if (options->exportSkinPath.empty()) {
                fprintf(stderr, "--export-skin needs a path\n");
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--max-bone-influences") {
            // 4 and 8 are the only counts glTF can store without a third set.  Refused
            // rather than rounded: a caller who wrote 6 would get four and believe it
            // got six.
            const long long influences = static_cast<long long>(number());
            if (influences != 4 && influences != 8) {
                fprintf(stderr, "--max-bone-influences must be 4 or 8\n");
                *exitCode = 1;
                return false;
            }
            options->maxBoneInfluences = static_cast<int>(influences);
        } else if (arg == "--transfer-texcoord1") {
            options->transferTexcoord1 = true;
        } else if (arg == "--no-transfer-texcoord1") {
            options->transferTexcoord1 = false;
        } else if (arg == "--export-diagnostic") {
            // One spelling per layer, plus "all": the value is echoed into the
            // report and the sidecar names, so a reader can pass it straight back.
            const std::string layer = value();
            if (layer == "none" || layer == "deviation" || layer == "uv-stretch"
                || layer == "valence" || layer == "all") {
                options->exportDiagnostic = layer;
            } else {
                fprintf(stderr, "unknown diagnostic layer '%s' (none|deviation|uv-stretch|valence|all)\n",
                    layer.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--diagnostic-palette") {
            const std::string palette = value();
            if (palette == "viridis" || palette == "turbo") {
                options->diagnosticPalette = palette;
            } else {
                fprintf(stderr, "unknown diagnostic palette '%s' (viridis|turbo)\n", palette.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--report") {
            options->reportPath = value();
            if (options->reportPath.empty()) {
                fprintf(stderr, "--report needs a path\n");
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--report-handles") {
            options->reportHandles = true;
        } else if (arg == "--cover-attempts") {
            options->coverAttempts = static_cast<int>(number());
        } else if (arg == "--assume-yield") {
            // The same interval the core's BudgetCalibration clamp enforces, kept
            // here as a refusal rather than a silent clamp: a caller that asked for
            // 1.5 deserves to know the number it typed did not take effect.
            const double yield = number();
            if (!(yield >= 0.5) || yield > 1.2) {
                fprintf(stderr,
                    "--assume-yield %g is out of range: the extraction yield must be "
                    "within 0.5..1.2 (the budget solve clamps to the same interval)\n",
                    yield);
                *exitCode = 1;
                return false;
            }
            options->assumeYield = yield;
        } else if (arg == "--candidate-budget-gate") {
            options->candidateBudgetGate = true;
        } else if (arg == "--curl-mode") {
            const std::string mode = value();
            if (mode == "full")
                options->curlMode = 0;
            else if (mode == "angle-v" || mode == "2f" || mode == "2F")
                options->curlMode = 1;
            else {
                fprintf(stderr, "unknown curl mode '%s' (full|angle-v)\n", mode.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--symmetry-tolerance") {
            options->symmetryTolerance = number();
        } else if (arg == "--deviation") {
            options->measureDeviation = true;
        } else if (arg == "--uv-mode") {
            const std::string mode = value();
            if (mode == "corner" || mode == "vertex" || mode == "hybrid" || mode == "seam") {
                options->uvMode = mode;
            } else {
                fprintf(stderr, "unknown uv mode '%s' (corner|vertex|hybrid)\n", mode.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--no-uv") {
            options->writeUvs = false;
        } else if (arg == "--no-uv-pack") {
            options->uvPacking = false;
        } else if (arg == "--no-normals") {
            options->writeNormals = false;
        } else if (arg == "--json") {
            options->json = true;
        } else if (arg == "--progress") {
            options->progress = true;
        } else if (arg == "--verbose") {
            options->verbose = true;
        } else if (arg == "--quiet") {
            options->quiet = true;
            options->logLevel = 0;
        } else if (arg == "--log-level") {
            const std::string level = value();
            if (level == "quiet" || level == "silent" || level == "0") {
                options->quiet = true;
                options->logLevel = 0;
            } else if (level == "normal" || level.empty() || level == "1") {
                options->quiet = false;
                options->logLevel = 1;
            } else if (level == "debug" || level == "verbose" || level == "2") {
                options->quiet = false;
                options->logLevel = 2;
            } else {
                fprintf(stderr, "unknown log level '%s' (quiet|normal|debug, or 0|1|2)\n", level.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--lods") {
            const std::string list = value();
            if (!parseLodRatios(list, &options->lodRatios)) {
                fprintf(stderr,
                    "--lods '%s' is not a budget list: pass comma-separated shares like "
                    "100%%,50%%,25%% or absolute quad counts like 20000,8000\n",
                    list.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--lod-bake") {
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                const std::string mode = value();
                if (mode == "off") {
                    options->lodBake = false;
                    options->lodBakeMode = "off";
                } else if (mode == "per-level") {
                    options->lodBake = true;
                    options->lodBakeMode = "per-level";
                } else if (mode == "shared") {
                    options->lodBake = true;
                    options->lodBakeMode = "shared";
                } else {
                    fprintf(stderr, "unknown --lod-bake mode '%s' (off|per-level|shared)\n", mode.c_str());
                    *exitCode = 1;
                    return false;
                }
            } else {
                options->lodBake = true;
                options->lodBakeMode = "per-level";
            }
        } else if (arg == "--remove-debris-ratio") {
            const double ratio = number();
            if (*exitCode)
                return false;
            if (ratio < 0.0 || ratio > 1.0) {
                fprintf(stderr, "invalid --remove-debris-ratio (expected 0..1)\n");
                *exitCode = 1;
                return false;
            }
            options->removeDebrisRatio = ratio;
        } else if (arg == "--min-island-faces") {
            const double raw = number();
            if (*exitCode)
                return false;
            if (raw < 0.0 || raw > 100000000.0) {
                fprintf(stderr, "invalid --min-island-faces (expected 0..100000000)\n");
                *exitCode = 1;
                return false;
            }
            options->minIslandFaces = static_cast<size_t>(raw);
        } else if (arg == "--auto-fix-winding") {
            options->autoFixWinding = true;
        } else if (arg == "--fill-small-holes") {
            const double raw = number();
            if (*exitCode)
                return false;
            if (raw < 0.0 || raw > 10000.0) {
                fprintf(stderr, "invalid --fill-small-holes (expected 0..10000)\n");
                *exitCode = 1;
                return false;
            }
            options->fillSmallHoles = static_cast<size_t>(raw);
        } else if (arg == "--pivot") {
            const std::string mode = value();
            if (mode == "keep" || mode == "center" || mode == "bottom-center") {
                options->pivot = mode;
            } else {
                fprintf(stderr, "unknown --pivot '%s' (keep|center|bottom-center)\n", mode.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--up-axis") {
            const std::string axis = value();
            if (axis == "keep" || axis == "y" || axis == "z") {
                options->upAxis = axis;
            } else {
                fprintf(stderr, "unknown --up-axis '%s' (keep|y|z)\n", axis.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--normalize-scale") {
            const double scale = number();
            if (*exitCode)
                return false;
            if (scale < 0.0 || scale > 1000000.0) {
                fprintf(stderr, "invalid --normalize-scale (expected 0..1000000)\n");
                *exitCode = 1;
                return false;
            }
            options->normalizeScale = scale;
        } else if (!arg.empty() && arg[0] == '-') {
            fprintf(stderr, "unknown option '%s'\n", arg.c_str());
            *exitCode = 1;
            return false;
        } else if (!seenInput) {
            // Allow the bare "autoremesher model.obj" spelling.
            options->input = arg;
            seenInput = true;
        } else {
            fprintf(stderr, "unexpected argument '%s'\n", arg.c_str());
            *exitCode = 1;
            return false;
        }
        if (*exitCode)
            return false;
        if (!arg.empty() && '-' == arg[0])
            options->explicitFlags.insert(arg);
    }
    if (options->input.empty()) {
        fputs(kUsage, stderr);
        // kUsage is the core surface, and an error is exactly when a caller needs the
        // switch it just mistyped, which is often an advanced one.
        fputs("\nRun \"autoremesher --help-all\" for the full flag list.\n", stderr);
        *exitCode = 1;
        return false;
    }
    // Presets are resolved last so an explicit knob always beats the preset,
    // whatever order the flags appeared in.
    applyPreset(options);
    // The file fills in what neither the command line nor the preset named.  A
    // file is how a pipeline pins "its" knobs once instead of repeating twelve
    // flags per call, so it must never quietly beat a flag the caller did pass.
    if (!options->presetFile.empty() && !applyPresetFile(options->presetFile, options, exitCode))
        return false;
    // Last, so the warning is delivered the way this run asked to be reported.
    reportDeprecatedFlags(*options);
    return true;
}

// ---------------------------------------------------------------- OBJ support

} // namespace cli
