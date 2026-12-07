/*
 * AutoRemesher headless CLI - the argument parser split by parameter category.
 *
 * parseArgs() (cli_args.cpp) walks argv once and offers each argument to these
 * groups in turn.  A group owns one category and answers through ArgResult, so
 * "where is --uv-margin handled" is a function name instead of a line number in
 * a 706-line if/else-if chain.
 *
 * The split is mechanical.  The bodies are the chain's, and the error text, the
 * exit codes and the order errors are reported in are unchanged; only the three
 * helpers that had to cross a function boundary moved into ArgCursor (value(),
 * number(), seenInput), plus the two direct argc/argv reads, which became
 * accessors on it.
 */
#ifndef AUTO_REMESHER_CLI_ARGS_PARSE_GROUPS_H
#define AUTO_REMESHER_CLI_ARGS_PARSE_GROUPS_H

#include "cli_options.h"

#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cli {

// What a group did with the argument it was handed.
enum class ArgResult {
    Consumed, // the group owns this spelling and applied it
    NotMatched, // not this group's spelling; ask the next one
    Stop // handled, but the run ends here: --help, --version, or an error
};

// One walk over argv as the groups see it.  This is the value()/number() lambda
// pair parseArgs used to declare inside its loop, promoted to a struct because
// the group functions no longer live in that loop's body.
struct ArgCursor {
    int argc = 0;
    char** argv = nullptr;
    int index = 0;
    std::string arg;
    bool seenInput = false;

    // argv[0] for --version, or nullptr when the program was started with no
    // name at all; versionLine() reports that as an unknown caller.
    const char* argv0() const { return argc > 0 ? argv[0] : nullptr; }

    // Peek only: --lod-bake takes an optional mode, and a following argument
    // that starts with '-' means "no mode given", not "the mode is a flag".
    bool hasValueNext() const { return index + 1 < argc && argv[index + 1][0] != '-'; }

    // Consume the next argument.  A missing one yields the empty string, which
    // is what the chain's value() returned; each caller decides whether empty is
    // an error (number()) or a legal "back to the default" (--preset).
    std::string value()
    {
        if (index + 1 < argc)
            return argv[++index];
        return std::string();
    }

    // Consume the next argument and read it as a number.  Both diagnostics name
    // the flag rather than the value, because the flag is what the caller typed
    // and the value is what it got wrong.
    double number(int* exitCode)
    {
        const std::string text = value();
        if (text.empty()) {
            fprintf(stderr, "missing value for %s\n", arg.c_str());
            *exitCode = 1;
            return 0.0;
        }
        char* end = nullptr;
        const double parsed = strtod(text.c_str(), &end);
        if (end == text.c_str()) {
            fprintf(stderr, "invalid number '%s' for %s\\n", text.c_str(), arg.c_str());
            *exitCode = 1;
            return 0.0;
        }
        return parsed;
    }
};

// A category function: it is handed one argument, decides whether the spelling is
// its own, and either applies it or says so.  --help and --version answer Stop
// because the run ends there; a rejected value also answers Stop, with *exitCode
// set to 1, so the dispatcher leaves through the same path it always did.
using GroupFn = ArgResult (*)(ArgCursor*, Options*, int*);

// The generated --help / --help-all text and the preset table, owned by
// cli_args.cpp so the generated header is included by exactly one translation
// unit.
const char* usageText();
const char* usageAllText();
std::span<const Preset> presetSpan();

// --lods takes a comma-separated budget list; defined in cli_args.cpp next to the
// Options comment that explains the two spellings it accepts.
bool parseLodRatios(std::string_view text, std::vector<double>* ratios);

// The two answers that end the run before anything is configured.
ArgResult parseHelpOrVersionArg(ArgCursor* cursor, Options* options, int* exitCode);
// Paths: what is read, what is written, and the sidecars written beside it.
ArgResult parseIoArg(ArgCursor* cursor, Options* options, int* exitCode);
// The quad budget and the density knobs a preset fills in.
ArgResult parseGeometryArg(ArgCursor* cursor, Options* options, int* exitCode);
// Welding, hole filling, and the island / debris cleanup done before solving.
ArgResult parseHoleAndCleanupArg(ArgCursor* cursor, Options* options, int* exitCode);
// The solve itself: cover attempts, twist relaxation, curl handling, assumed yield.
ArgResult parseSolverArg(ArgCursor* cursor, Options* options, int* exitCode);
// UV charts: the chart mode, packing, margins, and the overlap budget.
ArgResult parseUvArg(ArgCursor* cursor, Options* options, int* exitCode);
// Symmetry: the axis, the mode, the side to keep, and the tolerance.
ArgResult parseSymmetryArg(ArgCursor* cursor, Options* options, int* exitCode);
// What the writer emits besides geometry: format, glTF packing, the collision proxy, framing.
ArgResult parseOutputArg(ArgCursor* cursor, Options* options, int* exitCode);
// The diagnostic heatmap layer and its palette.
ArgResult parseDiagnosticArg(ArgCursor* cursor, Options* options, int* exitCode);
// Texture baking: which maps, and at what cost.
ArgResult parseBakeArg(ArgCursor* cursor, Options* options, int* exitCode);
// The usage intent and its per-material rules.
ArgResult parseIntentArg(ArgCursor* cursor, Options* options, int* exitCode);
// The LOD chain and the skinning transfer.
ArgResult parseLodAndSkinArg(ArgCursor* cursor, Options* options, int* exitCode);
// How the run reports itself: JSON events, progress, verbosity.
ArgResult parseLoggingArg(ArgCursor* cursor, Options* options, int* exitCode);

// The categories in the order parseArgs() offers them.  A spelling belongs to at
// most one category (the flag table refuses a duplicate), so this order decides
// only which function is asked first, never which one answers.
std::span<const GroupFn> parseGroups();

} // namespace cli

#endif // AUTO_REMESHER_CLI_ARGS_PARSE_GROUPS_H
