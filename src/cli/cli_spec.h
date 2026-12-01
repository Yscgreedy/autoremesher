/*
 * AutoRemesher headless CLI - the flag table (P0-3).
 *
 * One row per option parseArgs() accepts, as data.  The table has no behaviour
 * and includes nothing from the core: src/cli/cli_spec.cpp holds the rows and
 * both the usage text and the published contract are generated from them
 * (tools/gen_cli_spec.py), so a flag cannot be spelled one way in --help and
 * another in docs/cli-contract.json.
 *
 * Covered by tools/check_boundaries.py like the rest of src/cli: standard
 * headers and the sibling "cli_spec.h" only.
 */
#ifndef AUTO_REMESHER_CLI_SPEC_H
#define AUTO_REMESHER_CLI_SPEC_H

#include <cstddef>

namespace cli {

// The value shape parseArgs gives the flag.  String and Counter exist so that a
// future flag does not have to be squeezed into a neighbour; no flag uses them
// today (every text flag is an Enum list or a Path).
enum class Kind {
    Bool,
    Int,
    Double,
    String,
    Enum,
    Path,
    Counter
};

// How visible a flag is in --help.  A field of the row, because the row *is* the
// flag: "what does this switch do" and "does it belong in the everyday surface" are
// the same question about the same data, and a second table keyed by name would
// have to be kept in step with this one by hand.
//
//   Core        printed by --help: the everyday surface (I/O, the knobs the Go GUI
//               exposes, the JSON switch)
//   Advanced    printed by --help-all only: solver/UV/legacy knobs and the batch
//               switches a daily run does not need, every one still parsed
//   Deprecated  printed by --help-all only, still parsed, and a run that uses one
//               emits warning/deprecated_flag naming its replacement; retire one or
//               two minor releases later (docs/cli-protocol.md)
enum class Tier {
    Core,
    Advanced,
    Deprecated
};

struct FlagSpec {
    const char* longName; // "--sharp-edge" (leading dashes included)
    const char* shortName; // "-q", or nullptr when no short spelling exists
    Kind kind; // the value shape parseArgs stores
    const char* range; // the guard parseArgs applies, or nullptr for none
    const char* defaultValue; // see the convention in cli_spec.cpp's header
    const char* help; // kUsage text; continuation lines carry 30 spaces
    const char* contractGroup; // geometry/uv/output/hole/symmetry/report/io/misc
    bool pushedToCore; // configureRemesher() hands it to an AutoRemesher setter
    // The two M15 fields, defaulted so every row written before them still
    // compiles: a row that says nothing is Core and has no replacement to name.
    // Written on the row as ", Tier::Advanced" or ", Tier::Deprecated, \"--preset\"".
    Tier tier = Tier::Core;
    const char* replacement = nullptr;
};

extern const FlagSpec kFlags[];
extern const std::size_t kFlagCount;

// The table through a function, so a test or a gate has a linkable entry point
// without reaching for the array itself.  It has no behaviour beyond returning
// kFlags.
const FlagSpec* flagTable();

// The row for one long name, or nullptr when the table does not carry it.  This is
// what parseArgs asks to decide whether a spelling it just saw is deprecated.
const FlagSpec* findFlag(const char* longName);

// The tier of one flag.  A flag the table does not carry is Tier::Core: a new flag
// is visible until somebody decides otherwise, so a flag cannot disappear from
// --help by being forgotten.
Tier tierOf(const char* longName);

// "core" | "advanced" | "deprecated", for the generated contract and the help
// renderer.  The spellings are the contract's, not a second vocabulary.
const char* tierName(Tier tier);

} // namespace cli

#endif // AUTO_REMESHER_CLI_SPEC_H
