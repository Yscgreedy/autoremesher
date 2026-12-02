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

#include "cli_mesh_io.h"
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
#include <sstream>
#include <string>
#include <vector>

#ifndef AR_VERSION
#define AR_VERSION "1.4.0"
#endif

// TBB 2017 (the vendored copy) has tbb::task_scheduler_init; oneAPI TBB removed it
// in favour of global_control.  Pick whichever header the toolchain provides.
#if defined(__has_include)
#if __has_include(<tbb/task_scheduler_init.h>)
#include <tbb/task_scheduler_init.h>
#define AR_TBB_LEGACY_INIT 1
#elif __has_include(<oneapi/tbb/global_control.h>)
#include <oneapi/tbb/global_control.h>
#elif __has_include(<tbb/global_control.h>)
#include <tbb/global_control.h>
#endif
#else
#include <tbb/task_scheduler_init.h>
#define AR_TBB_LEGACY_INIT 1
#endif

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
bool parseIntentMapSpec(const std::string& spec,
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
    std::string* uvMode = nullptr, size_t* writtenUvs = nullptr);
// Write the transferred skin as a text sidecar.  Output-only: loadSkinningFile()
// requires the vertex count of the *input* mesh, which a sidecar about the
// output mesh does not have.
bool writeSkinSidecar(const std::string& path,
    const std::vector<std::array<int, 4>>& joints,
    const std::vector<std::array<double, 4>>& weights,
    std::string* error);

} // namespace cli

#endif
