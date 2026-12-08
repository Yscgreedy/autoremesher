/*
 * AutoRemesher headless CLI - pre-flight --check-only analysis and output.
 */
#ifndef AUTO_REMESHER_CLI_CHECK_ONLY_H
#define AUTO_REMESHER_CLI_CHECK_ONLY_H

#include "cli_options.h"

#include <AutoRemesher/MeshSeparator>
#include <AutoRemesher/TopologyStats>
#include <AutoRemesher/Vector3>

#include <cstddef>
#include <string>
#include <vector>

namespace cli {

struct CheckOnlyInput {
    const Options& options;
    const std::vector<AutoRemesher::Vector3>& vertices;
    const std::vector<std::vector<size_t>>& triangles;
    const AutoRemesher::TopologyStats& inputStats;
    double analysisSeconds = 0.0;
    size_t materialGroupCount = 0;
    size_t objectGroupCount = 0;
    bool materialBoundariesActive = false;
    bool glbInput = false;
    size_t inputUvCorners = 0;
    const std::string& objMtlLib;
    // #190: what the optional input cleanup did, null when no cleanup flag was
    // given.  The counts are echoed so the caller can tell a file that was
    // already clean from one the repair closed.
    const AutoRemesher::PreprocessCleanupStats* cleanup = nullptr;
};

// Runs the pre-flight geometry, symmetry, and advisory checks and emits the
// --check-only JSON or human report without writing any output mesh.
int runCheckOnly(const CheckOnlyInput& input);

} // namespace cli

#endif
