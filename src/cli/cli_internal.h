/*
 * AutoRemesher headless CLI - shared umbrella declarations.
 *
 * Focused declarations live in:
 *   cli_options.h   Options, IntentRule, Preset, and argument parsing
 *   cli_mesh_io.h   OBJ/density/skin/geometry IO and unit helpers
 *   cli_report.h    ProgressSink, Advisory, JSON report, and health checks
 *
 * This header retains the version/TBB macros plus pipeline/glTF/LOD
 * orchestration declarations (RemeshRunConfig, LodInput, configureRemesher).
 */
#ifndef AUTO_REMESHER_CLI_INTERNAL_H
#define AUTO_REMESHER_CLI_INTERNAL_H

#include "cli_diagnostic.h"
#include "cli_mesh_io.h"
#include "cli_mesh_weld.h"
#include "cli_options.h"
#include "cli_report.h"

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/CandidateSelector>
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

// The build this report came from, in the one line a bug report can quote.  A
// version string is not an identity: two binaries both said 1.2.0 and differed
// by a commit and a kilobyte, and a report that cites only the version points at
// the wrong one.
#ifndef AR_BUILD_DATE
#define AR_BUILD_DATE __DATE__
#define AR_BUILD_TIME __TIME__
#endif

namespace cli {

struct GltfScene;
struct GltfMeshOutput;
struct BakeStats;

// Remesh every mesh node of a GLB scene with a shared quad budget and patch the
// results back into the same document.  Returns the process exit code.
int runMultiMesh(const Options& options, GltfScene* scene, const std::string& outputPath);
// Single entry point that maps Options + per-run overrides onto AutoRemesher
// setters, shared by single-mesh, multi-mesh and --lods paths.
struct RemeshRunConfig {
    size_t targetQuads = 0;
    size_t vertexCount = 0;
    size_t triangleCount = 0;
    const AutoRemesher::CandidateParams* params = nullptr;
    bool forSearch = false;
    bool materialBoundariesActive = false;
    const std::vector<int>* faceMaterialIds = nullptr;
    const std::vector<std::string>* materialNames = nullptr;
    const std::vector<int>* faceGroupIds = nullptr;
    const std::vector<std::string>* groupNames = nullptr;
    std::string nodeName;
    std::string meshName;
    const std::vector<double>* vertexDensityWeights = nullptr;
    const AutoRemesher::SkinningData* skinning = nullptr;
    bool transferSkinning = false;
    bool measureDeviation = false;
    bool reportEnabled = false;
    ProgressSink* progressSink = nullptr;
    bool emitProgress = false;
    std::shared_ptr<const AutoRemesher::SharedPreprocessContext> sharedPreprocess;
    const std::vector<AutoRemesher::Vector3>* inputVertexNormals = nullptr;
    const std::vector<AutoRemesher::Vector3>* inputFaceCornerNormals = nullptr;
};
bool parseIntentMapSpec(std::string_view spec,
    std::vector<IntentRule>* outRules,
    std::string* error);
void gltfTargetNames(const GltfScene& scene,
    size_t targetIndex,
    std::string* nodeName,
    std::string* meshName);
AutoRemesher::UsageIntent usageIntentOf(const Options& options);
void configureRemesher(AutoRemesher::AutoRemesher* target,
    const Options& options,
    const RemeshRunConfig& config);

// The input a --lods chain remeshes: the base run already holds it, so a level costs
// one remesh and no re-import.  Pointers are borrowed for the call.
struct LodInput {
    const std::vector<AutoRemesher::Vector3>* vertices = nullptr;
    const std::vector<std::vector<size_t>>* triangles = nullptr;
    const std::vector<int>* faceMaterialIds = nullptr;
    const std::vector<double>* vertexDensityWeights = nullptr;
    const AutoRemesher::SkinningData* skinning = nullptr;
    const std::vector<std::string>* materialNames = nullptr;
    std::string nodeName;
    std::string meshName;
    bool materialBoundariesActive = false;
    bool transferSkinning = false;
    bool glbInput = false;
    std::shared_ptr<const AutoRemesher::SharedPreprocessContext> sharedPreprocess;
    const std::vector<AutoRemesher::Vector3>* inputVertexNormals = nullptr;
    const std::vector<AutoRemesher::Vector3>* inputFaceCornerNormals = nullptr;
};
std::string lodOutputPath(const std::string& base, size_t level);
size_t lodLevelBudget(const Options& options, double entry, bool* clamped);
size_t lodBakeResolution(size_t baseResolution, size_t level);
// Write the --lods chain next to outputPath: the output itself as level 0 and one
// <stem>_LOD<i>.glb per entry of options.lodRatios.  Every file comes from the same
// imported scene, cloned per file, and each level is the same surface remeshed at its
// own quad budget, so the chain shares the document's skeleton, animations, materials
// and textures.  Returns the process exit code (0 written, 3 write failure).
int writeGltfLods(const Options& options, const std::string& outputPath, const GltfScene& source,
    const LodInput& input, const GltfMeshOutput& mesh, std::string* error,
    std::string* uvMode = nullptr, size_t* writtenUvs = nullptr, BakeStats* bakeStats = nullptr,
    ExportFileError* fileError = nullptr);
// Write the transferred skin as a text sidecar.  Output-only: loadSkinningFile()
// requires the vertex count of the *input* mesh, which a sidecar about the
// output mesh does not have.
// joints2/weights2 carry influences five to eight (#105) and may be empty, in
// which case the sidecar is the historical four-influence file exactly.
bool writeSkinSidecar(const std::string& path,
    std::span<const std::array<int, 4>> joints,
    std::span<const std::array<double, 4>> weights,
    std::span<const std::array<int, 4>> joints2,
    std::span<const std::array<double, 4>> weights2,
    std::string* error);

} // namespace cli

#endif
