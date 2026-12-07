/*
 * AutoRemesher headless CLI.
 *
 * The remeshing core (src/AutoRemesher) has no Qt dependency.  This executable is
 * the only entry point: it loads an OBJ, runs one remesh, writes a quad OBJ, and
 * optionally speaks the JSON-lines protocol documented in docs/cli-protocol.md so
 * the Go GUI can drive it without any Qt code in the process.
 */

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/CandidateSelector>
#include <AutoRemesher/ConstrainedLeastSquares>
#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/TextureBaker>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <core/base/environment.h>
#include <core/base/logging.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifndef AR_VERSION
#define AR_VERSION "1.4.0"
#endif

#include <oneapi/tbb/global_control.h>

#if defined(AR_USE_MIMALLOC) && (defined(_WIN32) || defined(__APPLE__))
#include <mimalloc-new-delete.h>
#endif

#include "cli_bake_extra.h"
#include "cli_check_only.h"
#include "cli_collision.h"
#include "cli_gltf_scene.h"
#include "cli_gltf_textures.h"
#include "cli_image_io.h"
#include "cli_internal.h"
#include "cli_process_metrics.h"
#include "cli_result_emit.h"

// Installed as the SIGINT/SIGTERM handler below; it only sets g_interrupted, and
// reportProgress() turns that into a cancel at the next callback.
extern "C" void handleInterrupt(int);

using namespace cli;

int main(int argc, char** argv)
{
    Options options;
    int exitCode = 0;
    if (!parseArgs(argc, argv, &options, &exitCode))
        return exitCode;
    if (options.output.empty())
        options.output = defaultOutputPath(options.input);

    // A .glb input is a scene, not a triangle soup: it is read whole and the
    // remeshed mesh is patched back into the same document at write time.  The
    // flag also drives the material-slot and skinning defaults below.
    const auto lowerAscii = [](std::string text) {
        std::transform(text.begin(), text.end(), text.begin(),
            [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        return text;
    };
    const bool glbInput = isGltfPath(options.input);
    // The writer emits a GLB container, never a .gltf document, so a .gltf
    // --output would otherwise be overwritten with OBJ text.  Say it here
    // instead of letting the extension lie about the bytes.
    if (lowerAscii(std::filesystem::path(options.output).extension().string()) == ".gltf") {
        const std::string message = "the writer emits GLB only; use --output out.glb instead of out.gltf";
        if (options.json)
            emitLine(errorEvent(message));
        if (!options.quiet)
            fprintf(stderr, "error: %s\n", message.c_str());
        return 1;
    }
    GltfScene gltfScene;
    // A .glb output path IS the GLB; --output-format glb/both also carry one.
    // Skin transfer is only worth its grid build when the output can hold the
    // weights, so this decides the default policy before the remesh starts.
    const auto hasGlbExtension = [&lowerAscii](const std::string& path) {
        return lowerAscii(std::filesystem::path(path).extension().string()) == ".glb";
    };
    // The output can receive a skin only when it is a GLB that also has a skin
    // block to index; the scene decides the second half, so the full predicate
    // is completed after the input is loaded (see skinCarrier below).
    const bool glbOutput = hasGlbExtension(options.output)
        || options.outputFormat == "glb" || options.outputFormat == "both";

    // The core library no longer writes to stderr on its own: this sink is what
    // turns its phase report and debug traces into lines the CLI owns, so
    // --quiet can be quiet and --verbose can print exactly once.
    // A cancel is acted on inside the core's progress callback, which is where the
    // work actually is; the handler itself only sets the flag.
    std::signal(SIGINT, handleInterrupt);
#ifdef SIGTERM
    std::signal(SIGTERM, handleInterrupt);
#endif

    // AUTO_REMESH_PROFILE turns on the library's internal timing lines, which is
    // the whole point of the switch, so it implies the debug sink level even when
    // --log-level was left at its default.
    const bool profileRequested = nullptr != AutoRemesher::getEnvironment("AUTO_REMESH_PROFILE");
    AutoRemesher::Log::setSink(&stderrLogSink);
    AutoRemesher::Log::setLevel(options.quiet ? AutoRemesher::Log::Silent
                                              : ((options.logLevel >= 2 || profileRequested) ? AutoRemesher::Log::Debug
                                                                                             : AutoRemesher::Log::Normal));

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
    std::string objMtlLib;
    std::string error;
    size_t inputDroppedCorners = 0;
    size_t inputSkippedFaces = 0;
    if (glbInput) {
        if (!loadGlbScene(options.input, &gltfScene, &error)) {
            if (options.json)
                emitLine(errorEvent(error));
            if (!options.quiet)
                fprintf(stderr, "error: %s\n", error.c_str());
            return 1;
        }
        // Copy, not move: the bake stage needs the high-poly geometry and UVs
        // after the remesh, and the scene document itself is kept for the export.
        vertices = gltfScene.vertices;
        triangles = gltfScene.triangles;
        faceMaterialIds = gltfScene.faceMaterialIds;
        materialNames = gltfScene.materialNames;
        materialGroupCount = materialNames.size();
        objectGroupCount = gltfScene.targets.size();
        if (!options.quiet && gltfScene.targets.size() > 1) {
            fprintf(stderr, "  glb: %zu mesh node(s); remeshing the largest (%zu triangles), the rest pass through\n",
                gltfScene.targets.size(), gltfScene.targets[gltfScene.selected].triangleCount);
        }
    } else if (!loadObj(options.input, &vertices, &triangles, &error,
                   options.densityFromVertexColor ? &vertexColors : nullptr,
                   &faceMaterialIds, &materialNames,
                   &inputDroppedCorners, &inputSkippedFaces,
                   &faceGroupIds, &faceGroupNames,
                   &materialGroupCount, &objectGroupCount,
                   &objFaceUvs, &objMtlLib,
                   (options.upsampleSmooth && options.upsampleMode == "phong") ? &objFaceCornerNormals : nullptr)) {
        if (options.json)
            emitLine(errorEvent(error));
        if (!options.quiet)
            fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }
    // The reader repairs an OBJ to keep going; saying so is the difference between
    // "the remesher lost a third of my surface" and "the file referenced vertices
    // that are not in it".  Both used to be silent unless every face failed.
    if (inputDroppedCorners > 0) {
        std::ostringstream message;
        message << inputDroppedCorners
                << " face corner(s) named a vertex that is not in the file and were dropped; "
                << "those faces were triangulated from the corners that remained";
        emitWarning(options, "input_corners_dropped", message.str(),
            (long long)inputDroppedCorners,
            "check the OBJ for indices past the vertex count (a negative index below -V does it)");
    }
    if (inputSkippedFaces > 0) {
        std::ostringstream message;
        message << inputSkippedFaces
                << " face(s) had fewer than three usable vertices and were skipped";
        emitWarning(options, "input_faces_skipped", message.str(),
            (long long)inputSkippedFaces, "repair the file, or export it again");
    }

    std::vector<double> vertexDensityWeights;
    if (options.densityFromVertexColor && vertexColors.size() == vertices.size())
        vertexDensityWeights = vertexColorsToDensityWeights(vertexColors);
    if (!options.densityMapPath.empty()) {
        if (!loadDensityMap(options.densityMapPath, vertices.size(), &vertexDensityWeights, &error)) {
            if (options.json)
                emitLine(errorEvent(error));
            if (!options.quiet)
                fprintf(stderr, "error: %s\n", error.c_str());
            return 1;
        }
    }

    AutoRemesher::SkinningData skinningData;
    if (!options.skinMapPath.empty()) {
        if (!loadSkinningFile(options.skinMapPath, vertices.size(), &skinningData, &error)) {
            if (options.json)
                emitLine(errorEvent(error));
            if (!options.quiet)
                fprintf(stderr, "error: %s\n", error.c_str());
            return 1;
        }
    } else if (glbInput && gltfScene.hasSkinning && gltfScene.skinning.valid(vertices.size())) {
        // A rigged .glb carries its own skin; asking for --skin-map on top of it
        // was the only way to get motion guidance before this reader existed.
        skinningData = std::move(gltfScene.skinning);
    }

    if (!options.quiet) {
        fprintf(stderr, "AutoRemesher %s\n", AR_VERSION);
        fprintf(stderr, "  input: %s (%zu vertices, %zu triangles)\n",
            displayPath(options.input).c_str(), vertices.size(), triangles.size());
        fprintf(stderr, "  output: %s\n", displayPath(options.output).c_str());
        fprintf(stderr, "  target quads: %zu, preset: %s%s\n", options.targetQuads,
            options.preset.c_str(), options.exactTargetQuads ? ", exact target" : "");
    }
    if (options.json) {
        JsonValue event = JsonValue::makeObject();
        event.set("type", JsonValue::makeString("start"));
        event.set("version", JsonValue::makeString(AR_VERSION));
        event.set("input", JsonValue::makeString(displayPath(options.input)));
        event.set("output", JsonValue::makeString(displayPath(options.output)));
        event.set("targetQuads", JsonValue::makeUInt(options.targetQuads));
        event.set("vertices", JsonValue::makeUInt(vertices.size()));
        event.set("triangles", JsonValue::makeUInt(triangles.size()));
        event.set("preset", JsonValue::makeString(options.preset));
        event.set("exactTargetQuads", JsonValue::makeBool(options.exactTargetQuads));
        emitLine(dumpJson(event));
    }

    ProgressSink sink;
    sink.json = options.json;
    sink.human = options.progress && !options.json;
    // The writer's staging path, so an abort before the rename can clean it up.
    sink.temporaryOutput = options.output + ".tmp";

    // A GLB input already carries its material slots; keeping them is the
    // difference between an in-place patch and a single-slot mesh.  OBJ keeps
    // the historical opt-in flag.
    const bool materialBoundariesActive = !faceMaterialIds.empty()
        && (options.materialBoundaries || glbInput);

    // A GLB can carry weights only when the document has a skin block to index
    // (an OBJ input starts from an empty scene, so it has none); --export-skin
    // writes them on the side whether or not the main output can hold them.
    const bool skinCarrier = glbOutput && gltfScene.skinIndex >= 0;
    // A skin can come from a rigged .glb or from --skin-map (OBJ included);
    // what decides is whether the weights are usable and whether the output can
    // carry them.  Gating on glbInput made "OBJ + --skin-map + --export-skin"
    // silently transfer nothing.
    const bool transferSkinning = options.transferSkinning && skinningData.valid(vertices.size())
        && (skinCarrier || !options.exportSkinPath.empty());

    const AutoRemesher::CandidateParams baseParams {
        .label = "base",
        .sharpEdgeDegrees = options.resolvedSharpEdgeDegrees(),
        .adaptivity = options.resolvedAdaptivity(),
        .anisotropy = options.resolvedAnisotropy(),
        .smoothNormalDegrees = options.resolvedSmoothNormalDegrees(),
        .edgeScaling = options.resolvedEdgeScaling(),
    };

    std::shared_ptr<const AutoRemesher::SharedPreprocessContext> sharedPreprocess;
    const auto configureRemesher = [&](AutoRemesher::AutoRemesher* target,
                                       const AutoRemesher::CandidateParams& params,
                                       bool forSearch) {
        std::string nodeName;
        std::string meshName;
        if (glbInput)
            gltfTargetNames(gltfScene, gltfScene.selected, &nodeName, &meshName);
        const RemeshRunConfig config {
            .targetQuads = options.targetQuads,
            .vertexCount = vertices.size(),
            .triangleCount = triangles.size(),
            .params = &params,
            .forSearch = forSearch,
            .materialBoundariesActive = materialBoundariesActive,
            .faceMaterialIds = &faceMaterialIds,
            .materialNames = &materialNames,
            .faceGroupIds = &faceGroupIds,
            .groupNames = &faceGroupNames,
            .nodeName = std::move(nodeName),
            .meshName = std::move(meshName),
            .vertexDensityWeights = &vertexDensityWeights,
            .skinning = &skinningData,
            .transferSkinning = transferSkinning,
            .measureDeviation = options.measureDeviation,
            .reportEnabled = !options.quiet && !options.verbose,
            .progressSink = &sink,
            .emitProgress = options.json || options.progress,
            .sharedPreprocess = sharedPreprocess,
            .inputVertexNormals = (glbInput && gltfScene.normals.size() == vertices.size() && !gltfScene.normals.empty())
                ? &gltfScene.normals
                : nullptr,
            .inputFaceCornerNormals = (!glbInput && objFaceCornerNormals.size() == triangles.size() * 3 && !objFaceCornerNormals.empty())
                ? &objFaceCornerNormals
                : nullptr,
        };
        cli::configureRemesher(target, options, config);
    };

    // A scene with several mesh nodes is remeshed node by node: each keeps its
    // own transform, skin and material slots, and the shared budget is split by
    // input triangle share.  Only a .glb output can hold them.
    if (glbInput && gltfScene.targets.size() > 1 && hasGlbExtension(options.output)
        && !options.checkOnly && !options.autoSelect) {
        return runMultiMesh(options, &gltfScene, options.output);
    }

    if ((!options.lodRatios.empty() || options.autoSelect) && !options.checkOnly) {
        sharedPreprocess = AutoRemesher::AutoRemesher::buildSharedPreprocess(
            vertices, triangles, transferSkinning);
    }

    AutoRemesher::AutoRemesher remesher(vertices, triangles);
    configureRemesher(&remesher, baseParams, false);
    if (options.uvMode == "seam") {
        // The cut is gone (see above), so say what the mode now means instead of
        // letting a caller believe it asked for a per-vertex channel.
        if (options.json) {
            JsonValue event = JsonValue::makeObject();
            event.set("type", JsonValue::makeString("warning"));
            event.set("code", JsonValue::makeString("uv_mode_seam_is_corner"));
            event.set("value", JsonValue::makeInt(0));
            event.set("message",
                JsonValue::makeString("seam no longer cuts the mesh: it writes the packed per-corner"
                                      " layout of --uv-mode corner, so the topology, shells and boundary edges"
                                      " are the same as corner"));
            emitLine(dumpJson(event));
        }
        if (!options.quiet)
            fprintf(stderr,
                "note: --uv-mode seam writes the packed per-corner layout (same topology as corner)\n");
    }

    // Describe the input before spending minutes on it.  A shell with thousands
    // of boundary edges is going to keep a boundary; the run says so up front
    // instead of leaving it to be discovered in another tool afterwards.
    const auto analysisStart = std::chrono::steady_clock::now();
    remesher.analyzeInput();
    const double analysisSeconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - analysisStart)
                                       .count();
    reportInputHealth(options, remesher.inputStats());
    if (options.json) {
        JsonValue event = JsonValue::makeObject();
        event.set("type", JsonValue::makeString("input"));
        event.set("topology", topologyJson(remesher.inputStats()));
        emitLine(dumpJson(event));
    }

    if (options.checkOnly) {
        return runCheckOnly(CheckOnlyInput {
            .options = options,
            .vertices = vertices,
            .triangles = triangles,
            .inputStats = remesher.inputStats(),
            .analysisSeconds = analysisSeconds,
            .materialGroupCount = materialGroupCount,
            .objectGroupCount = objectGroupCount,
            .materialBoundariesActive = materialBoundariesActive,
            .glbInput = glbInput,
            .inputUvCorners = glbInput ? gltfScene.faceUvs.size() * 3 : objFaceUvs.size() * 3,
            .objMtlLib = objMtlLib,
        });
    }

    // One global_control for the whole run: this is how --threads is pinned.
    std::optional<tbb::global_control> parallelism;
    if (options.threads > 0) {
        parallelism.emplace(tbb::global_control::max_allowed_parallelism,
            static_cast<size_t>(options.threads));
    }
    // One thread knob for both pools: --threads also pins PARDISO's workers when
    // the library was built with MKL.  --threads 1 therefore makes the threaded
    // factorization bit-reproducible without a second environment variable.
    if (options.threads > 0)
        AutoRemesher::setSparseCholeskyThreads(options.threads);

    const auto start = std::chrono::steady_clock::now();
    AutoRemesher::AutoSelectResult autoSelectResult;
    AutoRemesher::AutoRemesher* active = &remesher;
    bool remeshed = false;
    if (options.autoSelect) {
        const auto candidates = AutoRemesher::CandidateSelector::buildCandidates(
            baseParams, options.preset, static_cast<size_t>(options.autoCandidates));
        remeshed = AutoRemesher::CandidateSelector::run(
            vertices, triangles, candidates, configureRemesher,
            0 == remesher.inputStats().boundaryEdges,
            remesher.inputStats().components, &autoSelectResult,
            options.candidateBudgetGate);
        if (remeshed && autoSelectResult.winner)
            active = autoSelectResult.winner.get();
    } else {
        remeshed = remesher.remesh();
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    if (options.progress && !options.json)
        fputc('\n', stderr);

    if (!remeshed) {
        const std::string message = active->lastError().empty() ? "remeshing failed" : active->lastError();
        if (options.json)
            emitLine(errorEvent(message));
        fprintf(stderr, "error: %s\n", message.c_str());
        return 2;
    }

    const std::vector<std::array<int, 4>>& skinJoints = active->remeshedVertexJoints();
    const std::vector<std::array<double, 4>>& skinWeights = active->remeshedVertexWeights();
    const bool haveSkinOutput = !skinJoints.empty()
        && skinJoints.size() == active->remeshedVertices().size()
        && skinWeights.size() == skinJoints.size();
    if (transferSkinning && !haveSkinOutput) {
        const AutoRemesher::SkinTransferStats& stats = active->skinTransferStats();
        std::ostringstream message;
        message << "skin transfer did not produce a legal skin for every vertex ("
                << stats.unmatched << " unmatched, max normalization error "
                << stats.maximumNormalizationError << "); no weights were written";
        emitWarning(options, "skin_transfer_failed", message.str(),
            static_cast<long long>(stats.unmatched),
            "check that the source mesh has JOINTS_0/WEIGHTS_0 for every vertex and that the "
            "target normals are usable");
    }

    size_t quads = 0;
    size_t nonQuads = 0;
    for (const auto& face : active->remeshedQuads()) {
        if (4 == face.size())
            ++quads;
        else
            ++nonQuads;
    }

    const std::vector<AutoRemesher::Vector2>& vertexUvs = active->remeshedVertexUvs();
    const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs = active->remeshedFaceUvs();
    std::vector<AutoRemesher::Vector3> normals;
    // A normal bake (or bent-normal bake) has to use the same vertex normals the
    // writer exports, so they are computed whenever either the file or the bake
    // needs them.
    if (options.writeNormals || (options.bakeTextures && options.bakeNormal) || options.bakeBentNormal)
        normals = computeVertexNormals(active->remeshedVertices(), active->remeshedQuads());

    // #107: the diagnostic layers are measured here, before any output
    // normalization/rewrite, so the heatmap quotes the same space the result
    // event's deviation block does.  Off by default, and then this is one empty
    // vector: nothing below runs, and the written output is untouched.
    DiagnosticExport diagnosticExport;
    if (options.wantsDiagnostic() && !options.checkOnly) {
        // The layers that need UVs read the packed layout the writer will emit;
        // an empty faceUvs leaves uv-stretch unmeasured rather than painting
        // every vertex as perfect, which the report block then says out loud.
        diagnosticExport = measureDiagnosticLayers(options,
            active->remeshedVertices(), active->remeshedQuads(), faceUvs,
            vertices, triangles);
        if (diagnosticExport.layers.empty() && options.json) {
            // "all" asking for three layers is never empty; an empty list means
            // the spec did not reach the parser, which is a bug worth a warning
            // rather than a silent no-op.
            emitWarning(options, "diagnostic_export_empty",
                "--export-diagnostic was set but produced no layer; nothing was written", 0,
                "pass none|deviation|uv-stretch|valence|all");
        }
    }

    std::string uvMode = "none";
    size_t uvCorners = 0;
    // seam is the corner layout: the writer emits one vt per face corner, which is
    // exactly what a seam needs, without cutting the mesh.
    const std::string writerMode = (options.uvMode == "seam") ? "corner" : options.uvMode;

    // Where the output goes.  A .glb output IS the GLB: writing an OBJ into that
    // path and then replacing it left the report measuring a file that no longer
    // existed in that form.  Every other path keeps the historical contract,
    // where --output-format glb/both add a sidecar next to the OBJ.
    const bool outputIsGlb = hasGlbExtension(options.output);
    std::string objPath = options.output;
    std::string glbPath = options.output;
    if (outputIsGlb) {
        if (options.outputFormat == "both")
            objPath = std::filesystem::path(options.output).replace_extension(".obj").string();
        else
            objPath.clear();
    } else {
        glbPath = std::filesystem::path(options.output).replace_extension(".glb").string();
    }
    const bool writeObjFile = !outputIsGlb || options.outputFormat == "both";
    const bool writeGlbFile = outputIsGlb || options.outputFormat == "glb" || options.outputFormat == "both";

    const std::vector<int>& remeshedMaterials = active->remeshedFaceMaterialIds();
    const bool haveRemeshedMaterials = materialBoundariesActive
        && remeshedMaterials.size() == active->remeshedQuads().size();
    const std::vector<int>& remeshedGroups = active->remeshedFaceGroupIds();
    const bool haveRemeshedGroups = !faceGroupNames.empty()
        && remeshedGroups.size() == active->remeshedQuads().size();

    // The material bake stage (five channels per material plus the OBJ/MTL
    // write-back) lives in cli_bake_extra.cpp: this file names the paths and the
    // material slots, and nothing else.  No pixel budget: one mesh at the
    // resolution the caller named is the request, and the guard belongs to the
    // node walk that multiplies it (nullptr means "no ceiling").
    BakeTargets bakeTargets;
    bakeTargets.objPath = objPath;
    bakeTargets.writeObj = writeObjFile;
    bakeTargets.writeGlb = writeGlbFile;
    bakeTargets.glbInput = glbInput;

    BakeProduct bake;
    BakeMeshInput bakeMeshInput(*active, faceUvs, normals,
        haveRemeshedMaterials ? &remeshedMaterials : nullptr);
    bakeMeshInput.highVertices = &vertices;
    bakeMeshInput.highTriangles = &triangles;
    bakeMeshInput.highFaceMaterials = &faceMaterialIds;
    const int bakeExit = bakeMeshTextures(options, gltfScene,
        bakeMeshInput,
        bakeTargets,
        materialNames, nullptr, &bake);
    if (0 != bakeExit)
        return bakeExit;

    OutputNormalizationStats normStats;
    if (options.hasOutputNormalization()) {
        if (skinCarrier || haveSkinOutput) {
            normStats.skippedSkinned = true;
            emitWarning(options, "normalize_skipped_skinned",
                "output normalization (--pivot/--up-axis/--normalize-scale) was skipped on a skinned "
                "mesh so skeleton bind matrices are not broken",
                0, "omit --pivot/--up-axis/--normalize-scale on rigged assets");
        } else {
            normStats = computeOutputNormalization(active->remeshedVertices(),
                options.upAxis, options.normalizeScale, options.pivot);
            if (normStats.applied) {
                active->transformRemeshedVertices(normStats.matrix);
                rotateNormals(&normals, normStats.rotation);
            }
        }
    }

    // #106: the collision body is built from the mesh as it will be written, i.e.
    // after the pivot/up-axis/scale normalization above - a body built before it
    // would live in a different space than the visual mesh it accompanies, which is
    // exactly the bug that makes a character collide a metre from where it is drawn.
    CollisionBuild collision;
    if (options.collisionMode != "none") {
        collision = buildCollisionProxies(active->remeshedVertices(), active->remeshedQuads(),
            options.collisionMode == "hull" ? CollisionMode::Hull : CollisionMode::Simplified,
            options.collisionTargetFaces);
        if (collision.proxies.empty()) {
            emitWarning(options, "collision_empty",
                "no island could be turned into a collision body: every island is degenerate "
                "(coplanar, collinear, or fewer than four corners)",
                static_cast<long long>(collision.failedIslands),
                "the visual mesh is unaffected; give the collision export a volumetric mesh");
        } else if (collision.outsidePoints > 0) {
            std::ostringstream message;
            message.setf(std::ios::fixed);
            message.precision(6);
            message << collision.outsidePoints << " of " << collision.checkedPoints
                    << " island vertices are still outside their collision body (worst "
                    << collision.maximumOutside
                    << "); hull mode has none by construction, so this is the simplified "
                       "mode hitting a concavity it could not expand past";
            emitWarning(options, "collision_not_enclosing", message.str(),
                static_cast<long long>(collision.outsidePoints),
                "--export-collision hull for a body that provably contains the mesh");
        }
    }

    if (writeObjFile) {
        if (!writeObj(objPath, active->remeshedVertices(), active->remeshedQuads(),
                vertexUvs, faceUvs, normals, writerMode, &uvMode, &uvCorners, &error,
                haveRemeshedMaterials ? &remeshedMaterials : nullptr,
                haveRemeshedMaterials ? &materialNames : nullptr,
                haveRemeshedGroups ? &remeshedGroups : nullptr,
                haveRemeshedGroups ? &faceGroupNames : nullptr,
                // Only an OBJ whose .mtl was actually written may point at one:
                // emitting mtllib unconditionally leaves every plain OBJ run
                // referencing a file that does not exist (and makes the bytes
                // depend on the output name).
                bake.wroteMtl ? &bake.mtlName : nullptr)) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
    }
    // "seam" writes the same per-vertex channel as "vertex"; keep the requested
    // name in the report so a caller can tell how the UVs were produced.
    if (options.uvMode == "seam" && uvMode == "vertex")
        uvMode = "seam";

    // #107: the sidecars go beside the delivered file, never into it.  Written
    // after the result so a failure here cannot cost the run its output, and the
    // error is reported per file rather than as an exit code: a preview that
    // could not be written is not a failed remesh.
    if (!diagnosticExport.layers.empty()) {
        std::string diagnosticError;
        const std::string sidecarBase = writeObjFile ? objPath : glbPath;
        if (!writeDiagnosticSidecars(options, &diagnosticExport, sidecarBase,
                active->remeshedVertices(), active->remeshedQuads(), &diagnosticError)
            || !diagnosticError.empty()) {
            emitWarning(options, "diagnostic_sidecar_failed", diagnosticError, 0,
                "the result file itself was written; the heatmap sidecar was not");
        }
    }

    if (writeGlbFile) {
        // GLB input: patch the loaded document in place, so nodes, skins,
        // animations and every untouched mesh survive.  OBJ input: a fresh
        // one-node document, which is the historical single-mesh GLB.
        GltfScene emptyScene;
        GltfScene* targetScene = &gltfScene;
        if (!glbInput) {
            makeEmptyGltfScene(&emptyScene);
            targetScene = &emptyScene;
        }
        GlbMeshStage stage(*active, faceUvs, normals);
        std::vector<int> syntheticBakeMaterials;
        if (haveRemeshedMaterials) {
            stage.faceMaterialIds = &remeshedMaterials;
        } else if (!bake.textures.empty()) {
            syntheticBakeMaterials.assign(active->remeshedQuads().size(), 0);
            stage.faceMaterialIds = &syntheticBakeMaterials;
        }
        if (!materialNames.empty())
            stage.materialNames = &materialNames;
        if (haveRemeshedGroups) {
            stage.faceGroupIds = &remeshedGroups;
            stage.groupNames = &faceGroupNames;
        }
        if (haveSkinOutput) {
            stage.joints = &skinJoints;
            stage.weights = &skinWeights;
        }
        const std::vector<std::array<int, 4>>& skinJoints2 = active->remeshedVertexJoints2();
        const std::vector<std::array<double, 4>>& skinWeights2 = active->remeshedVertexWeights2();
        if (haveSkinOutput && !skinJoints2.empty() && skinJoints2.size() == skinJoints.size()
            && skinWeights2.size() == skinJoints2.size()) {
            stage.joints2 = &skinJoints2;
            stage.weights2 = &skinWeights2;
        }
        stage.transferTexcoord1 = options.transferTexcoord1;
        if (!bake.textures.empty())
            stage.bakedTextures = &bake.textures;
        stage.uvMode = writerMode;
        std::string glbUvMode = "none";
        size_t glbUvCorners = 0;
        LodInput lodInput;
        if (!options.lodRatios.empty()) {
            std::string lodNodeName;
            std::string lodMeshName;
            if (glbInput)
                gltfTargetNames(gltfScene, gltfScene.selected, &lodNodeName, &lodMeshName);
            lodInput = LodInput {
                .vertices = &vertices,
                .triangles = &triangles,
                .faceMaterialIds = &faceMaterialIds,
                .vertexDensityWeights = vertexDensityWeights.empty() ? nullptr : &vertexDensityWeights,
                .skinning = &skinningData,
                .materialNames = &materialNames,
                .nodeName = std::move(lodNodeName),
                .meshName = std::move(lodMeshName),
                .materialBoundariesActive = materialBoundariesActive,
                .transferSkinning = transferSkinning,
                .glbInput = glbInput,
                .sharedPreprocess = sharedPreprocess,
                .inputVertexNormals = (glbInput && gltfScene.normals.size() == vertices.size() && !gltfScene.normals.empty())
                    ? &gltfScene.normals
                    : nullptr,
                .inputFaceCornerNormals = (!glbInput && objFaceCornerNormals.size() == triangles.size() * 3 && !objFaceCornerNormals.empty())
                    ? &objFaceCornerNormals
                    : nullptr,
            };
        }
        const int glbExit = writeRemeshedGlb(options, targetScene, glbInput, stage,
            glbPath, &glbUvMode, &glbUvCorners,
            options.lodRatios.empty() ? nullptr : &lodInput, &bake.stats);
        if (0 != glbExit)
            return glbExit;
        if (targetScene != &gltfScene) {
            gltfScene.binBytesRaw = targetScene->binBytesRaw;
            gltfScene.binBytesFinal = targetScene->binBytesFinal;
        }
        if (!writeObjFile) {
            uvMode = glbUvMode;
            uvCorners = glbUvCorners;
        }
    }

    if (!writeGlbFile && !options.lodRatios.empty())
        emitWarning(options, "lods_requires_glb",
            "--lods writes .glb files only: this run has no GLB output, so no LOD chain was produced",
            0, "add --output-format glb (or both), or point --output at a .glb");

    if (!options.exportSkinPath.empty()) {
        if (!haveSkinOutput) {
            emitWarning(options, "skin_sidecar_without_transfer",
                "--export-skin was asked for but no skin was transferred: the input is not a rigged .glb, "
                "or the transfer failed, so no sidecar was written",
                0, "supply a rigged .glb input (or a --skin-map) and keep transfer enabled");
        } else if (!writeSkinSidecar(options.exportSkinPath, skinJoints, skinWeights,
                       active->remeshedVertexJoints2(), active->remeshedVertexWeights2(), &error)) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
    }

    // #106 sidecars: the collision bodies and the crease set.  Both are derived from
    // the written mesh, and both are output-only (nothing reads them back), so they
    // are named from the output path like every other sidecar this tool writes.
    std::string collisionPath;
    if (!collision.proxies.empty()) {
        collisionPath = collisionSidecarPath(options.output);
        std::string namePrefix;
        if (glbInput) {
            std::string nodeName;
            std::string meshName;
            gltfTargetNames(gltfScene, gltfScene.selected, &nodeName, &meshName);
            namePrefix = !meshName.empty() ? meshName : (!nodeName.empty() ? nodeName : std::string("mesh"));
        } else {
            namePrefix = std::filesystem::path(options.output).stem().string();
        }
        // Unreal's importer keys on the name shape, so a name with spaces or slashes
        // would produce a UCX_ body it silently ignores.
        for (char& c : namePrefix) {
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_')
                c = '_';
        }
        if (!writeCollisionSidecar(collisionPath, collision, namePrefix, &error)) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
    }

    std::string creasePath;
    const AutoRemesher::SubdLimitFitStats& subdFit = active->subdLimitFitStats();
    if (subdFit.applied) {
        creasePath = creaseSidecarPath(options.output);
        const std::vector<AutoRemesher::SubdCreaseEdge> creaseEdges = AutoRemesher::collectSubdCreaseEdges(
            active->remeshedVertices(), active->remeshedQuads(), options.featureDegrees);
        if (!writeCreaseSidecar(creasePath, creaseEdges, &error)) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
    }

    // Re-read what was actually written.  The topology block above describes the
    // mesh in memory, and a caller comparing it against its own measurement of the
    // file is entitled to know the two agree: they did not, once - duplicate faces
    // in the file turned boundary edges into three-face edges, which is exactly
    // what an outside tool reports as non-manifold.
    std::vector<AutoRemesher::Vector3> writtenVertices;
    std::vector<std::vector<size_t>> writtenFaces;
    std::vector<std::vector<AutoRemesher::Vector2>> writtenFaceUvs;
    bool haveExported = false;
    AutoRemesher::TopologyStats exportedStats;
    {
        std::string readError;
        const bool readBack = writeObjFile
            ? loadObjPolygons(objPath, &writtenVertices, &writtenFaces, &writtenFaceUvs, &readError)
            : readGlbMeshPolygons(glbPath, &writtenVertices, &writtenFaces, &writtenFaceUvs, &readError);
        if (readBack) {
            exportedStats = AutoRemesher::analyzeTopology(writtenVertices, writtenFaces);
            haveExported = true;
        } else {
            emitWarning(options, "output_reload_failed", readError, 0);
        }
    }
    // Every advice string the run produced, in the order the checks found them:
    // they ride on the warning events and in result.suggestions, so a batch runner
    // that keeps only the JSON still gets the "try this instead".
    std::vector<std::string> suggestions;

    AutoRemesher::QualityStats quality = active->qualityStats();
    AutoRemesher::UvStats uvStats;
    bool haveUvStats = false;
    if (options.writeUvs && uvMode != "none" && haveExported) {
        // Measured from the file, not from the core's arrays: the four UV modes
        // write four different channels, and "is what I wrote bakeable" is a
        // question about the file.  Reading the vt indices back resolves per-corner
        // and per-vertex channels the same way a baker resolves them.
        const std::vector<int>& writtenMaterials = active->remeshedFaceMaterialIds();
        const std::vector<int>* materialChannel = (options.uvPackByMaterial
                                                      && writtenMaterials.size() == writtenFaces.size())
            ? &writtenMaterials
            : nullptr;
        uvStats = AutoRemesher::collectUvStats(writtenVertices, writtenFaces, writtenFaceUvs,
            std::vector<int>(), materialChannel);
        // Chart count of the layout that was actually written.  The packer grouped
        // the written corners chart by chart, so its count is the one a baker sees.
        const AutoRemesher::UvPackResult& pack = active->uvPackResult();
        if (pack.chartCount > 0)
            uvStats.chartCount = pack.chartCount;
        else if (pack.packedCharts > 0)
            uvStats.chartCount = pack.packedCharts;
        // R17-b: the seam split needs the *input* surface, which the UV measurement
        // does not have - it only sees the exported file.  Measured on the same
        // written arrays so the numbers describe the file, not the pipeline's copy,
        // and against the same reference the crease block uses.
        if (!vertices.empty() && !triangles.empty()) {
            const AutoRemesher::SeamRegionStats regions = AutoRemesher::collectSeamRegions(
                writtenVertices, writtenFaces, writtenFaceUvs, vertices, triangles, 30.0);
            if (regions.have) {
                uvStats.haveSeamRegion = true;
                uvStats.featureFaces = regions.featureFaces;
                uvStats.smoothFaces = regions.smoothFaces;
                uvStats.featureFacePct = regions.featureFacePct;
                uvStats.seamsFeature = regions.seamsFeature;
                uvStats.seamsSmooth = regions.seamsSmooth;
                uvStats.seamsMixed = regions.seamsMixed;
                uvStats.seamsPer1kFeature = regions.seamsPer1kFeature;
                uvStats.seamsPer1kSmooth = regions.seamsPer1kSmooth;
                uvStats.seamFeatureRatioChartOnly = regions.seamFeatureRatio;
            }
        }
        haveUvStats = true;
    }
    reportUvHealth(options, haveUvStats, uvStats, uvPackItemsName(options),
        &suggestions, active->uvPackResult());

    if (options.verbose) {
        if (options.json) {
            emitLine(phaseReportJson(active->phaseReport()));
        } else {
            for (const auto& line : active->phaseReport())
                fprintf(stderr, "%s\n", line.c_str());
        }
    }

    reportDiagnosticsHealth(options, active->diagnostics());
    // Two losses the pipeline absorbs without failing, and neither of them showed up
    // anywhere before: an island the parameterizer gave up on (no UV field means no
    // quads, so its surface is simply absent from the output) and a chart partition
    // that had to be inferred (the chart ids are dropped for the whole run, so the UV
    // layout is one flat chart).  Both are counted in the pipeline and are named here,
    // where every other run-level warning is raised.
    {
        const AutoRemesher::DiagnosticsStats& diagnostics = active->diagnostics();
        if (diagnostics.islandsParameterizeFailed > 0) {
            std::ostringstream message;
            message << diagnostics.islandsParameterizeFailed
                    << " island(s) produced no mesh: parameterization failed before extraction, "
                       "so the output is missing their surface.  This is not an extraction "
                       "refusal - the log line names the island and the failure";
            emitWarning(options, "island_parameterize_failed", message.str(),
                (long long)diagnostics.islandsParameterizeFailed,
                "run with --log-level 2 and read the Parameterizer line for that island, or heal "
                "the shell (self-intersection and non-manifold edges are the usual causes)");
        }
        if (diagnostics.chartsInferred > 0) {
            std::ostringstream message;
            message << diagnostics.chartsInferred
                    << " island(s) came back without a chart partition, so the per-face chart ids "
                       "were dropped for the whole run and the UV layout falls back to one flat "
                       "chart: nothing overlaps, and nothing tiles across a cover chart";
            emitWarning(options, "chart_partition_dropped", message.str(),
                (long long)diagnostics.chartsInferred,
                "run with --log-level 2 to see which island lost the transfer, or pass "
                "--uv-pack-items face to pack per face instead of per chart");
        }
    }
    reportTargetHealth(options, options.targetQuads, quads, active->holeStats(), &suggestions);
    reportBudgetOvershoot(options, options.targetQuads, active->outputStats().faces, &suggestions);
    // "The solve could not reach the target" and "the solve assumed the wrong
    // yield" are different failures with different fixes, and the report used to
    // lump them into one count-missed warning.  The budget loop converges on its
    // prediction to within about 1% (measured across 500..8000 quads); when the
    // delivered count is still off, the gap is the calibration, and the run now
    // knows both numbers.  Naming it turns "why is 2000 coming out as 2118" from a
    // documentation dig into a warning.
    {
        const AutoRemesher::BudgetSummary& budget = active->budgetSummary();
        // measuredEfficiency == 0 means nothing was extracted, so there is no yield to
        // compare: calling that a stale calibration would blame the constant for an
        // empty run.
        if (budget.present && budget.attemptsRequested > budget.attemptsAllowed
            && budget.attemptsAllowed > 0) {
            std::ostringstream message;
            message << "--cover-attempts asked for " << budget.attemptsRequested
                    << " cover solve(s) and the loop spent at most " << budget.attemptsAllowed
                    << ": extra samples buy a better estimate of the area, not a closer count, "
                       "and each one costs a full cover solve";
            emitWarning(options, "cover_attempts_capped", message.str(),
                (long long)budget.attemptsAllowed, "ask for 4 or fewer, or raise the cap in the library");
        }
        if (budget.present && budget.efficiency > 0.0 && budget.requested > 0
            && budget.measuredEfficiency > 0.0) {
            const double ratio = budget.measuredEfficiency / budget.efficiency;
            const double explainedPct = std::fabs(ratio - 1.0) * 100.0;
            if (explainedPct > budget.tolerancePct
                && std::fabs(budget.errorPct) > budget.tolerancePct) {
                std::ostringstream message;
                message << "the budget was solved against an extraction yield of "
                        << std::setprecision(3) << budget.efficiency << " but this run measured "
                        << std::setprecision(4) << budget.measuredEfficiency << " ("
                        << std::setprecision(2) << (ratio - 1.0) * 100.0
                        << "% off), which accounts for the " << std::setprecision(2)
                        << budget.errorPct << "% miss; the constant is stale for this asset, "
                        << "not the target unreachable";
                emitWarning(options, "budget_calibration_stale", message.str(),
                    (long long)std::llround(ratio * 1000.0),
                    "library callers can pass the measured value back through "
                    "AutoRemesher::setBudgetCalibration; a batch runner can carry "
                    "budgetSolve.measuredEfficiency from the previous run");
            }
        }
    }
    reportShellHealth(options, active->islandCount(), active->outputStats().components, &suggestions);
    reportRingHealth(options, active->flowStats(), active->outputStats().nonQuads, &suggestions);
    // A closed input that comes back with boundary edges is the one failure the
    // consumer cannot work around: measured at a 6k budget the residual is a
    // pinched boundary loop - a figure eight through one duplicated vertex - which
    // the loop walk skips and which no cap can close without adding a face onto an
    // edge that already has two.  Naming it is the difference between "the tool
    // left a hole" and "this is what is left and why".
    if (0 == active->inputStats().boundaryEdges && active->outputStats().boundaryEdges > 0) {
        std::ostringstream message;
        message << active->outputStats().boundaryEdges
                << " boundary edge(s) in " << active->outputStats().boundaryLoops
                << " loop(s) survived on a closed input: a loop that walks through one vertex "
                << "twice cannot be capped without giving an edge a third face, so it is "
                << "reported rather than sealed";
        emitWarning(options, "closed_input_left_open", message.str(),
            (long long)active->outputStats().boundaryEdges);
    }

    // Symmetry advice, never a veto: on a single-view reconstruction the honest
    // answer is usually "this mesh is not symmetric", and the caller decides
    // whether that matters.  A mirror that had to cut a large share of the model
    // is reported for the same reason - it is the case where the pass does damage.
    if (options.symmetryAxis > 0) {
        const AutoRemesher::SymmetryCheck& check = active->symmetryCheck();
        if (check.consideredVertices > 0 && check.matchPct < 80.0) {
            std::ostringstream message;
            message.setf(std::ios::fixed);
            message.precision(1);
            message << "only " << check.matchPct << "% of the vertices have a mirror partner within "
                    << options.symmetryTolerance * 100.0 << "% of the bbox diagonal; mirroring this "
                    << "mesh will cut real geometry";
            emitWarning(options, "symmetry_mismatch", message.str(),
                (long long)check.matchedVertices);
        }
        const size_t facesBeforeMirror = active->remeshedQuads().size();
        if (active->symmetryStats().clippedFaces > 0 && facesBeforeMirror > 0
            && active->symmetryStats().clippedFaces * 50 > facesBeforeMirror) {
            std::ostringstream message;
            message << active->symmetryStats().clippedFaces
                    << " face(s) were cut by the mirror plane (more than 2% of the mesh); "
                    << "--symmetry check measures instead, --symmetry snap moves the seam without cutting";
            emitWarning(options, "symmetry_clip_heavy", message.str(),
                (long long)active->symmetryStats().clippedFaces);
        }
    }

    const AutoRemesher::SymmetryStats& symmetry = active->symmetryStats();

    emitRunResult(ResultEmitInput {
        .argv0 = argv[0],
        .options = options,
        .active = *active,
        .gltfScene = gltfScene,
        .glbInput = glbInput,
        .seconds = seconds,
        .inputTriangles = triangles.size(),
        .quads = quads,
        .nonQuads = nonQuads,
        .haveExported = haveExported,
        .exportedStats = exportedStats,
        .quality = quality,
        .uvMode = uvMode,
        .uvCorners = uvCorners,
        .haveUvStats = haveUvStats,
        .uvStats = uvStats,
        .bake = bake,
        .transferSkinning = transferSkinning,
        .haveSkinOutput = haveSkinOutput,
        .skinVertexCount = skinJoints.size(),
        .symmetry = symmetry,
        .hasNormals = !normals.empty(),
        .writeGlbFile = writeGlbFile,
        .glbPath = glbPath,
        .subdFit = subdFit,
        .collision = collision,
        .collisionPath = collisionPath,
        .creasePath = creasePath,
        .diagnosticExport = diagnosticExport,
        .suggestions = suggestions,
        .autoSelectResult = autoSelectResult,
        .normStats = normStats,
    });
    return 0;
}
