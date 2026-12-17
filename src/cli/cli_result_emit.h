/*
 * AutoRemesher headless CLI - final result JSON and human summary emission.
 */
#ifndef AUTO_REMESHER_CLI_RESULT_EMIT_H
#define AUTO_REMESHER_CLI_RESULT_EMIT_H

#include "cli_bake_extra.h"
#include "cli_collision.h"
#include "cli_diagnostic.h"
#include "cli_gltf_scene.h"
#include "cli_mesh_io.h"
#include "cli_options.h"

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/CandidateSelector>
#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/TopologyStats>
#include <AutoRemesher/UvCharts>

#include <cstddef>
#include <string>
#include <vector>

namespace cli {

struct InputWeldStats;

struct ResultEmitInput {
    const char* argv0 = nullptr;
    const Options& options;
    AutoRemesher::AutoRemesher& active;
    const GltfScene& gltfScene;
    bool glbInput = false;
    double seconds = 0.0;
    size_t inputTriangles = 0;
    size_t quads = 0;
    size_t nonQuads = 0;
    bool haveExported = false;
    const AutoRemesher::TopologyStats& exportedStats;
    const AutoRemesher::QualityStats& quality;
    const std::string& uvMode;
    size_t uvCorners = 0;
    bool haveUvStats = false;
    const AutoRemesher::UvStats& uvStats;
    const BakeProduct& bake;
    bool transferSkinning = false;
    bool haveSkinOutput = false;
    size_t skinVertexCount = 0;
    const AutoRemesher::SymmetryStats& symmetry;
    bool hasNormals = false;
    bool writeGlbFile = false;
    const std::string& glbPath;
    const AutoRemesher::SubdLimitFitStats& subdFit;
    const CollisionBuild& collision;
    const std::string& collisionPath;
    const std::string& creasePath;
    const DiagnosticExport& diagnosticExport;
    const std::vector<std::string>& suggestions;
    const AutoRemesher::AutoSelectResult& autoSelectResult;
    const OutputNormalizationStats& normStats;
    // #190: set when an --weld-input-tolerance pass ran on the imported scene.
    const InputWeldStats* weldStats = nullptr;
    size_t generatedCreaseGroupCount = 0;
};

// Serializes the final result JSON event (--json / --report) or prints the
// human summary for a completed single-mesh remesh run.
void emitRunResult(const ResultEmitInput& input);

} // namespace cli

#endif
