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

struct FlagSpec {
    const char* longName; // "--sharp-edge" (leading dashes included)
    const char* shortName; // "-q", or nullptr when no short spelling exists
    Kind kind; // the value shape parseArgs stores
    const char* range; // the guard parseArgs applies, or nullptr for none
    const char* defaultValue; // see the convention in cli_spec.cpp's header
    const char* help; // kUsage text; continuation lines carry 30 spaces
    const char* contractGroup; // geometry/uv/output/hole/symmetry/report/io/misc
    bool pushedToCore; // configureRemesher() hands it to an AutoRemesher setter
};

extern const FlagSpec kFlags[];
extern const std::size_t kFlagCount;

// The table through a function, so a test or a gate has a linkable entry point
// without reaching for the array itself.  It has no behaviour beyond returning
// kFlags.
const FlagSpec* flagTable();

} // namespace cli

#endif // AUTO_REMESHER_CLI_SPEC_H
