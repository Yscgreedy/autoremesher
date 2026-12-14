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
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#ifndef AR_VERSION
#define AR_VERSION "1.4.0"
#endif

#include <oneapi/tbb/global_control.h>

#include "cli_args_parse_groups.h"
#include "cli_internal.h"
#include "cli_spec.h"

namespace cli {

// ---------------------------------------------------------------- JSON output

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
    { "organic", 60.0, 0.0, 0.5, 0.0, 1.0, AutoRemesher::FeaturePolicy::Organic },
    // Hard surface: keep creases (a lower sharp threshold marks more edges
    // sharp), smooth normals only across shallow blends, and let the density
    // follow curvature less, because flat panels should stay evenly dense.
    // #230: the preset also selects the hard-surface feature policy; overriding
    // --sharp-edge only moves the detection angle, it does not change the policy.
    { "hard-surface", 40.0, 30.0, 0.2, 0.0, 1.0, AutoRemesher::FeaturePolicy::HardSurface },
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
    // The policy is not a knob: no numeric flag overrides it, only the preset.
    options->featurePolicy = preset->featurePolicy;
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
//
// The generated header is included here and nowhere else; the parser itself lives
// in cli_args_parse_groups.cpp and asks for the text through these accessors, so
// the "do not edit" include stays in one translation unit.
const char* usageText() { return kUsageText; }
const char* usageAllText() { return kUsageAllText; }
std::span<const Preset> presetSpan() { return kPresets; }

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
                if (const Preset* preset = findPreset(type)) {
                    options->preset = std::string(type);
                    options->featurePolicy = preset->featurePolicy;
                } else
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
    // One walk over argv.  Each argument is offered to the category functions in
    // cli_args_parse_groups.cpp in turn; a spelling belongs to at most one
    // category (the flag table refuses a duplicate), so the order never decides
    // the answer.
    ArgCursor cursor;
    cursor.argc = argc;
    cursor.argv = argv;
    for (int i = 1; i < argc; ++i) {
        cursor.index = i;
        cursor.arg = argv[i];
        bool matched = false;
        for (const GroupFn group : parseGroups()) {
            const ArgResult result = group(&cursor, options, exitCode);
            if (ArgResult::NotMatched == result)
                continue;
            if (ArgResult::Stop == result)
                return false;
            matched = true;
            break;
        }
        if (!matched) {
            // The grammar outside the flag table: one unknown switch is an error,
            // and the first bare word is the input path.
            if (!cursor.arg.empty() && cursor.arg[0] == '-') {
                fprintf(stderr, "unknown option '%s'\n", cursor.arg.c_str());
                *exitCode = 1;
                return false;
            } else if (!cursor.seenInput) {
                // Allow the bare "autoremesher model.obj" spelling.
                options->input = cursor.arg;
                cursor.seenInput = true;
            } else {
                fprintf(stderr, "unexpected argument '%s'\n", cursor.arg.c_str());
                *exitCode = 1;
                return false;
            }
        }
        if (*exitCode)
            return false;
        if (!cursor.arg.empty() && '-' == cursor.arg[0])
            options->explicitFlags.insert(cursor.arg);
        // A value flag consumed the word after it, so resume from where the cursor
        // stopped rather than from i + 1.
        i = cursor.index;
    }
    if (options->input.empty()) {
        fputs(usageText(), stderr);
        // usageText() is the core surface, and an error is exactly when a caller
        // needs the switch it just mistyped, which is often an advanced one.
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
