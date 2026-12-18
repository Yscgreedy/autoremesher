/*
 * AutoRemesher headless CLI - the stages main() drives, and the state they share.
 *
 * RunContext names the working set of one run once: the parsed options, the
 * imported geometry, the remesher, the written paths and the report numbers.  Each
 * stage below takes `RunContext&` instead of the twelve to twenty parameters the
 * same code would otherwise need, and the stages stay in the order main() calls
 * them: that order IS the protocol (the emitLine() sequence on stdout and the
 * exit codes).
 *
 * A stage returns the process exit code it must stop with, or nullopt to carry
 * on; the table is in the file comment of cli_run_stages.cpp.
 */
#ifndef AUTO_REMESHER_CLI_RUN_STAGES_H
#define AUTO_REMESHER_CLI_RUN_STAGES_H

#include "cli_bake_extra.h"
#include "cli_check_only.h"
#include "cli_collision.h"
#include "cli_diagnostic.h"
#include "cli_glb_pipeline.h"
#include "cli_gltf_scene.h"
#include "cli_internal.h"
#include "cli_mesh_io.h"
#include "cli_mesh_weld.h"
#include "cli_options.h"
#include "cli_report.h"
#include "cli_result_emit.h"

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/CandidateSelector>
#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/TopologyStats>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace cli {

// Everything one single-mesh run carries from stage to stage.  The fields are
// grouped in the order the stages fill them, so "who writes X" is answered by
// reading downwards.  The vectors the writer reads are borrowed from the core's
// own result arrays (or the --auto-select winner's); nothing here copies a mesh.
// Non-copyable and non-movable on purpose: reportProgress() hands `&sink` to the
// core and the address must stay put for the whole run.
struct RunContext {
    // ---------------------------------------------------------- command line
    Options options;
    // argv[0], for the build-identity line the report quotes.
    const char* argv0 = nullptr;

    // ---------------------------------------------------------- input
    bool glbInput = false;
    GltfScene gltfScene;
    std::vector<AutoRemesher::Vector3> vertices;
    std::vector<AutoRemesher::Vector3> vertexColors;
    std::vector<int> faceMaterialIds;
    std::vector<std::string> materialNames;
    // The OBJ `g`/`o` channel: separate ids and names, never merged with the
    // usemtl material channel above.
    std::vector<int> faceGroupIds;
    std::vector<std::string> faceGroupNames;
    size_t materialGroupCount = 0;
    size_t objectGroupCount = 0;
    std::vector<std::vector<size_t>> triangles;
    // Original OBJ UVs, normals and mtllib reference: kept for the bake / Phong
    // upsample stages and for --check-only; the remesher itself does not consume
    // them unless requested.
    std::vector<std::vector<AutoRemesher::Vector2>> objFaceUvs;
    std::vector<AutoRemesher::Vector3> objFaceCornerNormals;
    // Input OBJ smoothing groups (`s` channel), kept as the input hard-edge
    // prior.  Empty when the file carried no s lines.
    std::vector<int> objFaceSmoothingGroups;
    size_t objSmoothingGroupCount = 0;
    std::string objMtlLib;
    size_t inputDroppedCorners = 0;
    size_t inputSkippedFaces = 0;
    std::vector<double> vertexDensityWeights;
    AutoRemesher::SkinningData skinningData;
    // #190: what an optional input weld did, empty when none ran.  The report
    // prints it so a caller can tell "the file was one shell" from "the weld made
    // it one shell".
    InputWeldStats weldStats;
    bool weldedInput = false;

    // ---------------------------------------------- run policy (post-input)
    // A .glb output path IS the GLB; --output-format glb/both also carry one.
    bool glbOutput = false;
    bool materialBoundariesActive = false;
    // A GLB can carry weights only when the document has a skin block to index.
    bool skinCarrier = false;
    bool transferSkinning = false;
    ProgressSink sink;

    // ---------------------------------------------------------- remesh
    AutoRemesher::CandidateParams baseParams;
    std::shared_ptr<const AutoRemesher::SharedPreprocessContext> sharedPreprocess;
    std::unique_ptr<AutoRemesher::AutoRemesher> remesher;
    AutoRemesher::AutoSelectResult autoSelectResult;
    // The mesh the result is read from: `remesher`, or the search's winner.
    AutoRemesher::AutoRemesher* active = nullptr;
    // One global_control for the whole run: this is how --threads is pinned.
    std::optional<tbb::global_control> parallelism;
    double analysisSeconds = 0.0;
    double seconds = 0.0;

    // ---------------------------------------------------------- result
    const std::vector<std::array<int, 4>>* skinJoints = nullptr;
    const std::vector<std::array<double, 4>>* skinWeights = nullptr;
    bool haveSkinOutput = false;
    size_t quads = 0;
    size_t nonQuads = 0;
    const std::vector<AutoRemesher::Vector2>* vertexUvs = nullptr;
    const std::vector<std::vector<AutoRemesher::Vector2>>* faceUvs = nullptr;
    std::vector<AutoRemesher::Vector3> normals;
    // Hard-edge mode (#100): per-corner normals and smoothing groups read by
    // the OBJ/glTF writers and the normal baker.  Empty in the other modes.
    std::vector<std::vector<AutoRemesher::Vector3>> faceCornerNormals;
    std::vector<int> faceSmoothingGroups;
    size_t normalSmoothingGroupCount = 0;
    size_t normalHardEdgeCount = 0;
    DiagnosticExport diagnosticExport;

    // ---------------------------------------------------------- output paths
    std::string writerMode;
    std::string objPath;
    std::string glbPath;
    bool writeObjFile = false;
    bool writeGlbFile = false;
    const std::vector<int>* remeshedMaterials = nullptr;
    const std::vector<int>* remeshedGroups = nullptr;
    std::vector<int> generatedFaceGroups;
    size_t glbUvChartGroupCount = 0;
    bool haveRemeshedMaterials = false;
    bool haveRemeshedGroups = false;

    // ---------------------------------------------------------- artifacts
    BakeProduct bake;
    OutputNormalizationStats normStats;
    CollisionBuild collision;
    std::string collisionPath;
    std::string creasePath;
    const AutoRemesher::SubdLimitFitStats* subdFit = nullptr;

    // ---------------------------------------------------------- read-back
    std::vector<AutoRemesher::Vector3> writtenVertices;
    std::vector<std::vector<size_t>> writtenFaces;
    std::vector<std::vector<AutoRemesher::Vector2>> writtenFaceUvs;
    bool haveExported = false;
    AutoRemesher::TopologyStats exportedStats;
    // Every advice string the run produced, in the order the checks found them.
    std::vector<std::string> suggestions;

    // ---------------------------------------------------------- report
    AutoRemesher::QualityStats quality;
    AutoRemesher::UvStats uvStats;
    bool haveUvStats = false;
    std::string uvMode = "none";
    size_t uvCorners = 0;
};

// ---------------------------------------------------------------- the stages
// In call order.  See the file comment in cli_run_stages.cpp for the exit codes.
std::optional<int> parseAndPrepareStage(RunContext& ctx, int argc, char** argv);
std::optional<int> loadInputStage(RunContext& ctx);
void announceStage(RunContext& ctx);
void prepareRunPolicyStage(RunContext& ctx);
std::optional<int> runMultiMeshStage(RunContext& ctx);
void startRemeshStage(RunContext& ctx);
std::optional<int> runCheckOnlyStage(RunContext& ctx);
std::optional<int> executeRemeshStage(RunContext& ctx);
void collectResultStage(RunContext& ctx);
void measureDiagnosticsStage(RunContext& ctx);
std::optional<int> resolveOutputPathsStage(RunContext& ctx);
std::optional<int> bakeStage(RunContext& ctx);
void normalizeAndCollideStage(RunContext& ctx);
std::optional<int> writeObjStage(RunContext& ctx);
void writeDiagnosticStage(RunContext& ctx);
std::optional<int> writeGlbStage(RunContext& ctx);
std::optional<int> writeSidecarsStage(RunContext& ctx);
void measureExportedStage(RunContext& ctx);
void measureUvStage(RunContext& ctx);
void reportHealthStage(RunContext& ctx);
void reportBudgetStage(RunContext& ctx);
void reportAdviceStage(RunContext& ctx);
void emitResultStage(RunContext& ctx);

} // namespace cli

#endif
