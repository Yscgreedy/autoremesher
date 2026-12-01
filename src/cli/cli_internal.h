/*
 * AutoRemesher headless CLI - shared declarations.
 *
 * main.cpp used to be one 3.6k line translation unit: argument parsing, the OBJ
 * and GLB writers, and the whole JSON report had no boundary between them, so a
 * change to one could not be compiled or reviewed without the other two.  They
 * are four units now, all inside namespace cli:
 *
 *   cli_args.cpp      Options, presets, the usage text and parseArgs()
 *   cli_mesh_io.cpp   the OBJ reader/writer and the GLB writer
 *   cli_report.cpp    the progress sink and the JSON report/health emitters
 *   main.cpp          the run itself: load, remesh, write, report
 */
#ifndef AUTO_REMESHER_CLI_INTERNAL_H
#define AUTO_REMESHER_CLI_INTERNAL_H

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
#define AR_VERSION "1.3.1"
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

struct IntentRule {
    enum class Scope { Any,
        Material,
        Node };
    Scope scope = Scope::Any;
    std::string pattern;
    AutoRemesher::UsageIntent intent = AutoRemesher::UsageIntent::Default;
};

struct Options {
    std::string input;
    std::string output;
    std::string preset = "organic";
    size_t targetQuads = 20000;
    double adaptivity = 0.5;
    double anisotropy = 0.0;
    double sharpEdgeDegrees = 60.0;
    double smoothNormalDegrees = 0.0;
    double edgeScaling = 1.0;
    // A preset fills in the knobs the command line did not name, so an explicit
    // --sharp-edge always wins no matter where it sits relative to --preset.
    bool adaptivitySet = false;
    bool anisotropySet = false;
    bool sharpEdgeSet = false;
    bool smoothNormalSet = false;
    bool edgeScalingSet = false;
    // Solving the cover scale from the budget is the default: a slider that says
    // 20k and lands at 14.7k reads as a bug.  --legacy-target-quads restores the
    // historical average-edge-length path, which is what old scripts pinned.
    bool exactTargetQuads = true;
    bool relativeTolerance = true;
    double keepIslandFraction = 0.0;
    bool weldPatches = false;
    bool gradedHoles = AutoRemesher::kDefaultGradedHoleFilling;
    // Whether the command line (or a preset file) actually named it: an absent
    // flag must leave the pipeline's own default in force instead of restating it.
    bool gradedHolesSet = false;
    bool projectedCaps = false;
    bool localRemesh = false;
    int threads = 0;
    bool writeUvs = true;
    bool writeNormals = true;
    bool measureDeviation = false;
    std::string uvMode = "corner";
    int symmetryAxis = 0; // 0 off, 1 x, 2 y, 3 z
    // What the symmetry flag should do.  "mirror" is the historical behaviour
    // (cut, weld, mirror); "check" only measures and "snap" only moves near-plane
    // vertices, because a single-view reconstruction is not symmetric and
    // cutting it is destructive.
    std::string symmetryMode = "mirror";
    bool symmetryKeepPositive = true;
    double symmetryPlane = 0.0;
    bool symmetryPlaneSet = false;
    double symmetryTolerance = 0.002;
    double symmetryMinMatch = 0.0;
    // Input inspection only: analyse, decide, exit.  No output file, no remesh.
    bool checkOnly = false;
    // A JSON file that overrides every knob the command line did not name.
    std::string presetFile;
    // Only affects the reported units (edge lengths, snap distances); the
    // geometry and every threshold stay in model units.
    std::string unitHint;
    // Every flag the command line actually named, so a preset file can fill in
    // the rest without silently overriding an explicit choice.
    std::set<std::string> explicitFlags;
    // Chart-aware UV packing; --no-uv-pack restores the historical strip layout.
    bool uvPacking = true;
    // 0 = pack by chart (historical), 1 = pack every face on its own (bakeable,
    // a seam on every edge); see AutoRemesher::setUvPackItemFaces.
    size_t uvPackItemFaces = 0;
    // 0 = the budget loop's own policy; 1 = one cover solve per island.
    int coverAttempts = AutoRemesher::kDefaultCoverAttempts;
    // The extraction yield the quad budget is solved against.  1.0 is the
    // measured default; the core clamps whatever it is given to [0.5, 1.2].
    // Only forwarded when the flag was given: an absent flag must keep the
    // "default" provenance in the report (and the historical geometry) untouched.
    double assumeYield = AutoRemesher::BudgetCalibration::kDefaultEfficiency;
    bool assumeYieldSet = false;
    // --auto-select only: give a candidate that misses the requested count by more
    // than 5% a hard penalty, so the budget is not traded away for ring closure.
    // Off by default: it can pick a different winner than the historical scores.
    bool candidateBudgetGate = false;
    // 0 = full 3F curl correction, 1 = 2F (faster, worse worst-case deviation).
    int curlMode = 0;
    // Degenerate cleanup: zero length edges, degenerate and duplicate faces.
    bool cleanDegenerate = true;
    // Seal every hole when the input itself had no boundary: the loops are
    // extraction artifacts then, and at a low quad budget they used to be handed
    // back as hundreds of boundary edges and several shells.
    bool sealClosedInputHoles = AutoRemesher::kDefaultSealClosedInputHoles;
    bool sealClosedInputHolesSet = false;
    // The consumer contract asks for quad_aspect_max <= --max-aspect with 20 as
    // the default, so 20 is the default here; --max-aspect 0 keeps every sliver.
    double maxAspect = 20.0;
    // A JSON file the result event is also written to, so a batch runner does not
    // have to scrape JSON-lines off stdout to keep one report per mesh.
    std::string reportPath;
    // Gap between packed UV items; negative is relative to the average item size.
    double uvMargin = -1.0;
    bool uvMarginSet = false;
    // Pixel-level padding for a bake at bakeResolution; 0 keeps --uv-margin.
    int uvRelax = 0;
    double uvPaddingPx = 0.0;
    size_t bakeResolution = 2048;
    bool uvPackByMaterial = false;
    // Re-bake the input material's base color from the high-poly source onto the
    // remeshed UVs, and embed it in the output GLB.
    bool bakeTextures = false;
    bool bakeNormal = false;
    // Multi-mesh: pass a small mesh node through instead of remeshing it.
    size_t minRemeshFaces = 0;
    // How many repacks the UV overlap repair may spend; 0/1 turns it off.  The
    // consumer's accept line asks for chart overlap <= 1% by default, and the
    // repair needs more than the historical 3 passes to get there on a 20k mesh;
    // the seam budget inside the packer is what stops it from paying with seams.
    int uvPackRepairs = 12;
    // R18: cut the charts that overlap themselves into conflict-free pieces.  On by
    // default because it is the only pass that reaches the consumer's 1% bar; the
    // switch exists so a caller that has its own downstream repair (and wants the
    // cover's charts kept whole) can turn it off and get the historical layout.
    bool uvSplitSelfOverlap = true;
    // The overlap percentage the repair loop aims at and reports against.
    double uvOverlapTarget = 1.0;
    // Dihedral a reference edge needs to count as a feature in the flow block.
    double featureDegrees = 35.0;
    // Locate the handles as well as count them.  Off by default: the counts ride
    // along in topology for free, the boxes cost a tree-cotree pass, and a box is
    // a viewport hint rather than a number a gate compares.
    bool reportHandles = false;
    // Twist relaxation passes on the finished quads (0 = off, the historical
    // output).  Each pass slides vertices inside their own quads' tangent planes,
    // so the shape is kept and only the twist is taken out; a strength of 0.25
    // moves a corner a quarter of the way towards its quad's centroid at most.
    int twistRelax = 0;
    double twistRelaxStrength = 0.25;
    // The flow block walks the input triangles to find its creases and curvature
    // directions.  On by default (the consumer's gate reads it); a geometry-only
    // run can turn it off and get the ring block on its own.
    bool measureFlow = true;
    // obj (historical) | glb | both.  glb exists so a consumer that only needs the
    // quads, the vt and the vn does not have to re-import the OBJ.
    std::string outputFormat = "obj";
    bool autoSelect = false;
    int autoCandidates = 3;
    bool densityFromVertexColor = false;
    std::string densityMapPath;
    bool materialBoundaries = false;
    std::string intent = "default";
    std::vector<IntentRule> intentMap;
    std::string intentMapSpec;
    std::string skinMapPath;
    // Transfer the input skin onto the remeshed mesh.  On by default; the
    // negative flag exists because a run that only wants geometry should not pay
    // for the nearest-face grid.
    bool transferSkinning = true;
    // A .skin sidecar for the *output* mesh (output only; not a --skin-map input).
    std::string exportSkinPath;
    int logLevel = 1; // 0 = silent, 1 = normal, 2 = debug (core Log::Level order)
    bool json = false;
    bool progress = false;
    bool verbose = false;
    bool quiet = false;
    // Crease-aware upsampling of a low-poly input before the isotropic pass.  Off
    // by default: the historical run never subdivided, so an absent flag has to
    // keep producing the same quads byte for byte.  The level count is the cap on
    // how far a run may go when the input is below --target-quads.
    bool upsampleSmooth = false;
    int upsampleLevels = AutoRemesher::kDefaultUpsampleLevels;
    // #34: pack occlusion/roughness/metallic into one ORM texture and bind both
    // glTF slots to it, plus the two channels the glTF material model has no slot
    // for (written as sidecar PNGs next to the output).
    bool bakeOrm = false;
    bool bakeHeight = false;
    bool bakeColorId = false;

    // --lods: one quad budget per level file.  A positive entry is a share of the
    // level-0 quad count (0 < r <= 1), a negative one is an absolute quad count
    // (-n), because one vector then carries both spellings the flag accepts.
    std::vector<double> lodRatios;
    bool lodBake = false;
};
struct Preset {
    const char* name;
    double sharpEdgeDegrees;
    double smoothNormalDegrees;
    double adaptivity;
    double anisotropy;
    double edgeScaling;
};
struct GeometryExtent {
    double area = 0.0;
    double volume = 0.0;
    AutoRemesher::Vector3 minimum;
    AutoRemesher::Vector3 maximum;
    double diagonal = 0.0;
    size_t degenerateEdges = 0;
};
struct UnitGuess {
    const char* name = "unknown";
    double scaleToMm = 1.0;
};
struct ProgressSink {
    std::mutex mutex;
    bool json = false;
    bool human = false;
    // Where the writer is parked while the mesh is being written, so an abort can
    // remove it: the temporary is not an OBJ a caller should ever pick up.
    std::string temporaryOutput;
    double lastValue = -1.0;
    std::string lastStatus;
    std::chrono::steady_clock::time_point lastEmit;
    bool emittedAny = false;
};
struct Advisory {
    std::string preset = "organic";
    bool weldPatches = false;
    bool projectedCaps = false;
    bool expectHoles = false;
    double sharpEdgeShare = 0.0; // share of edges whose dihedral exceeds 40 deg
    size_t longestBoundaryLoop = 0;
    std::string reason;
};
// Set by the SIGINT/SIGTERM handler; reportProgress() turns it into a cancel.
extern std::atomic<bool> g_interrupted;

std::string jsonEscape(const std::string& text);
void emitLine(const std::string& line);
std::string displayPath(const std::string& path);
std::string versionLine(const char* argv0);

const Preset* findPreset(const std::string& name);
void applyPreset(Options* options);
bool applyPresetFile(const std::string& path, Options* options, int* exitCode);
bool parseArgs(int argc, char** argv, Options* options, int* exitCode);
bool loadObj(const std::string& path,
    std::vector<AutoRemesher::Vector3>* vertices,
    std::vector<std::vector<size_t>>* triangles,
    std::string* error,
    std::vector<AutoRemesher::Vector3>* vertexColors = nullptr,
    std::vector<int>* faceMaterialIds = nullptr,
    std::vector<std::string>* materialNames = nullptr,
    // Repairs the reader had to make to keep going: a corner that named a vertex
    // which does not exist (dropped, the face is triangulated from what is left) and
    // a face with fewer than three usable vertices (skipped entirely).  Both used to
    // be invisible unless *every* face failed; the caller now warns when they happen.
    size_t* droppedCorners = nullptr,
    size_t* skippedFaces = nullptr,
    // OBJ `g` / `o` face groups: one id per triangle, in a namespace of their own.
    // Deliberately separate from faceMaterialIds/materialNames - a group is not a
    // material, and a file that carries both must not have the two channels merged.
    std::vector<int>* faceGroupIds = nullptr,
    std::vector<std::string>* groupNames = nullptr,
    // Counts of the names the file carried, whether or not the caller asked for
    // the arrays: --check-only reports them and hints about --material-boundaries.
    size_t* materialGroupCount = nullptr,
    size_t* objectGroupCount = nullptr,
    // OBJ vt sampled per face corner (three entries per triangle) and the first
    // mtllib name, as written in the file.  Both are optional: a caller that
    // only needs geometry pays nothing, and the historical byte-for-byte OBJ
    // output is untouched because the writer never reads them.
    std::vector<std::vector<AutoRemesher::Vector2>>* faceCornerUvs = nullptr,
    std::string* mtlLib = nullptr);
std::vector<double> vertexColorsToDensityWeights(const std::vector<AutoRemesher::Vector3>& colors);
bool loadDensityMap(const std::string& path,
    size_t expectedCount,
    std::vector<double>* weights,
    std::string* error);
bool loadSkinningFile(const std::string& path,
    size_t expectedVertices,
    AutoRemesher::SkinningData* out,
    std::string* error);
bool loadObjPolygons(const std::string& path,
    std::vector<AutoRemesher::Vector3>* vertices,
    std::vector<std::vector<size_t>>* faces,
    std::vector<std::vector<AutoRemesher::Vector2>>* faceUvs,
    std::string* error);
GeometryExtent measureGeometry(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles);
UnitGuess guessUnit(double diagonal);
UnitGuess resolveUnit(const std::string& hint, double diagonal);
std::vector<AutoRemesher::Vector3> computeVertexNormals(
    const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces);
bool replaceFile(const std::string& from, const std::string& to);
bool writeObj(const std::string& path,
    const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<AutoRemesher::Vector2>& vertexUvs,
    const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs,
    const std::vector<AutoRemesher::Vector3>& normals,
    const std::string& mode,
    std::string* uvMode,
    size_t* writtenUvs,
    std::string* error,
    const std::vector<int>* faceMaterialIds = nullptr,
    const std::vector<std::string>* materialNames = nullptr,
    // `g <name>` lines for an OBJ that carries face groups.  The arrays are per
    // face, so the writer emits them only when they line up with `faces`; the
    // remeshed output has no group partition, and a stale one must not be written.
    const std::vector<int>* faceGroupIds = nullptr,
    const std::vector<std::string>* groupNames = nullptr,
    // The mtllib line to emit (the .mtl file the caller just wrote), or null.
    const std::string* mtlLib = nullptr);
std::string defaultOutputPath(const std::string& input);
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
void reportProgress(void* tag, float progress, const char* status);
// Cancel-only handler: installed on runs that report nothing, because the SIGINT
// flag is read here and nowhere else (see reportCancelOnly in cli_report.cpp).
void reportCancelOnly(void* tag, float progress, const char* status);
std::string phaseReportJson(const std::vector<std::string>& lines);
std::string errorEvent(const std::string& message);
void stderrLogSink(int level, const char* message);
std::string topologyJson(const AutoRemesher::TopologyStats& stats);
std::string deviationJson(const AutoRemesher::DeviationStats& stats);
std::string phasesJson(const std::vector<AutoRemesher::PhaseTiming>& timings);
std::string runConfigJson(unsigned long long postProcessFingerprint);
void emitWarning(const Options& options, const char* code, const std::string& message, long long value,
    const std::string& suggestion = std::string());
bool writeReportFile(const Options& options, const std::string& payload);
void reportInputHealth(const Options& options, const AutoRemesher::TopologyStats& stats);
const char* symmetryAxisName(int axis);
std::string qualityJson(const AutoRemesher::QualityStats& quality);
std::string executableBytes(const char* argv0);
std::string versionLine(const char* argv0);
std::string handlesJson(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces);
const char* uvPackItemsName(const Options& options);
bool uvLayoutBakeable(const AutoRemesher::UvStats& stats);
std::string optionalJsonNumber(bool have, double value, int precision);
std::string uvStatsJson(const AutoRemesher::UvStats& stats, const std::string& mode,
    const std::string& packItems, const AutoRemesher::UvPackResult& pack, size_t faceCount);
// Per-material atlas table, "null" when the layout was not packed by material.
std::string uvMaterialStatsJson(const AutoRemesher::UvStats& stats);
std::string upsampleJson(const AutoRemesher::UpsampleStats& stats);
std::string morphJson(const AutoRemesher::MorphStats& morph);
std::string flowJson(const AutoRemesher::FlowStats& flow);
std::string budgetSolveJson(const AutoRemesher::BudgetSummary& budget);
std::string diagnosticsJson(const AutoRemesher::DiagnosticsStats& diagnostics);
void reportDiagnosticsHealth(const Options& options, const AutoRemesher::DiagnosticsStats& diagnostics);
bool topologiesAgree(const AutoRemesher::TopologyStats& first,
    const AutoRemesher::TopologyStats& second);
std::string budgetJson(const Options& options, size_t quads, double error,
    const AutoRemesher::TopologyStats& outputStats,
    const AutoRemesher::BudgetSummary& solve);
std::string effectiveParamsJson(const Options& options);
void reportTargetHealth(const Options& options, size_t requested, size_t actual,
    const AutoRemesher::HoleStats& holes,
    std::vector<std::string>* suggestions);
void reportBudgetOvershoot(const Options& options, size_t requested, size_t faces,
    std::vector<std::string>* suggestions);
void reportUvHealth(const Options& options, bool haveUvStats, const AutoRemesher::UvStats& stats,
    const char* packItems, std::vector<std::string>* suggestions,
    const AutoRemesher::UvPackResult& pack);
void reportShellHealth(const Options& options, size_t inputComponents, size_t outputShells,
    std::vector<std::string>* suggestions);
void reportRingHealth(const Options& options, const AutoRemesher::FlowStats& flow,
    size_t nonQuads, std::vector<std::string>* suggestions);
Advisory buildAdvisory(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles,
    const AutoRemesher::TopologyStats& stats);

} // namespace cli

#endif
