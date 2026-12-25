/*
 * AutoRemesher headless CLI - the run stages main() drives.
 *
 * Each stage owns one hunk of the run and takes RunContext& (cli_run_stages.h),
 * so the working set is named once instead of being captured implicitly.  The
 * stages run in exactly the order main() calls them, because that order is the
 * protocol: the emitLine() sequence on stdout and the exit codes are behaviour a
 * caller observes.
 *
 * Exit codes, stated once here (cli_run_stages.h points at this table):
 *   0   the run completed (returned by main(), never by a stage)
 *   1   bad arguments, a .gltf output, or a failed input/density/skin read
 *   2   the remesh itself failed (active->lastError())
 *   3   the OBJ, GLB, skin, collision or crease file could not be written
 *   130 the SIGINT cancel path, raised from the core's progress callback
 *       (cli_report.cpp:exitIfInterrupted), not from here
 */

#include "cli_run_stages.h"

#include "cli_crease_groups.h"
#include "cli_gltf_seams.h"
#include "cli_gltf_textures.h"
#include "cli_normals.h"
#include "cli_uv_chart_groups.h"

#include <AutoRemesher/CandidateSelector>
#include <AutoRemesher/ConstrainedLeastSquares>
#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/Subdivision>
#include <AutoRemesher/TopologyStats>
#include <AutoRemesher/UvCharts>
#include <core/base/environment.h>
#include <core/base/logging.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <iomanip>
#include <set>
#include <sstream>
#include <string>
#include <utility>

// Installed as the SIGINT/SIGTERM handler in loadInputStage(); it only sets
// g_interrupted, and reportProgress() turns that into a cancel at the next
// callback.
extern "C" void handleInterrupt(int);

namespace cli {
namespace {

    std::string lowerAscii(std::string text)
    {
        std::transform(text.begin(), text.end(), text.begin(),
            [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        return text;
    }

    // A .glb output path IS the GLB; --output-format glb/both also carry one.  Named
    // once here because the multi-mesh gate, the path resolution and the LOD gate
    // all ask the same question.
    bool hasGlbExtension(const std::string& path)
    {
        return lowerAscii(std::filesystem::path(path).extension().string()) == ".glb";
    }

    bool sameReportPath(const std::filesystem::path& report, const std::filesystem::path& artifact)
    {
        namespace fs = std::filesystem;
        if (artifact.empty())
            return false;
        std::error_code ec;
        if (fs::equivalent(report, artifact, ec))
            return true;
        const auto absoluteReport = fs::absolute(report, ec);
        if (ec)
            return false;
        const auto absoluteArtifact = fs::absolute(artifact, ec);
        if (ec)
            return false;
        const auto resolvedReport = fs::weakly_canonical(absoluteReport, ec);
        if (ec)
            return false;
        const auto resolvedArtifact = fs::weakly_canonical(absoluteArtifact, ec);
        return !ec && resolvedReport == resolvedArtifact;
    }

    // The one mapping from Options + per-run overrides onto the core's setters.
    // Being a function of the context is what lets the single-mesh run and the
    // --auto-select search share it without threading twenty arguments.
    void configureFromContext(RunContext& ctx,
        AutoRemesher::AutoRemesher* target,
        const AutoRemesher::CandidateParams& params,
        bool forSearch)
    {
        std::string nodeName;
        std::string meshName;
        if (ctx.glbInput)
            gltfTargetNames(ctx.gltfScene, ctx.gltfScene.selected, &nodeName, &meshName);
        const RemeshRunConfig config {
            .targetQuads = ctx.options.targetQuads,
            .vertexCount = ctx.vertices.size(),
            .triangleCount = ctx.triangles.size(),
            .params = &params,
            .forSearch = forSearch,
            .materialBoundariesActive = ctx.materialBoundariesActive,
            .faceMaterialIds = &ctx.faceMaterialIds,
            .materialNames = &ctx.materialNames,
            .faceGroupIds = &ctx.faceGroupIds,
            .groupNames = &ctx.faceGroupNames,
            .nodeName = std::move(nodeName),
            .meshName = std::move(meshName),
            .vertexDensityWeights = &ctx.vertexDensityWeights,
            .skinning = &ctx.skinningData,
            .transferSkinning = ctx.transferSkinning,
            .measureDeviation = ctx.options.measureDeviation,
            .reportEnabled = !ctx.options.quiet && !ctx.options.verbose,
            .progressSink = &ctx.sink,
            .emitProgress = ctx.options.json || ctx.options.progress,
            .sharedPreprocess = ctx.sharedPreprocess,
            .inputVertexNormals = (ctx.glbInput && ctx.gltfScene.normals.size() == ctx.vertices.size() && !ctx.gltfScene.normals.empty())
                ? &ctx.gltfScene.normals
                : nullptr,
            .inputFaceCornerNormals = (!ctx.glbInput && ctx.objFaceCornerNormals.size() == ctx.triangles.size() * 3 && !ctx.objFaceCornerNormals.empty())
                ? &ctx.objFaceCornerNormals
                : nullptr,
        };
        cli::configureRemesher(target, ctx.options, config);
    }

    // The --lods chain remeshes the same input the base run already holds, under the
    // same policy; an empty --lods produces an empty LodInput, which the GLB writer
    // treats as "no chain" (it is only read when the caller passes a pointer).
    LodInput makeLodInput(const RunContext& ctx)
    {
        LodInput lodInput;
        if (ctx.options.lodRatios.empty())
            return lodInput;
        std::string lodNodeName;
        std::string lodMeshName;
        if (ctx.glbInput)
            gltfTargetNames(ctx.gltfScene, ctx.gltfScene.selected, &lodNodeName, &lodMeshName);
        lodInput = LodInput {
            .vertices = &ctx.vertices,
            .triangles = &ctx.triangles,
            .faceMaterialIds = &ctx.faceMaterialIds,
            .vertexDensityWeights = ctx.vertexDensityWeights.empty() ? nullptr : &ctx.vertexDensityWeights,
            .skinning = &ctx.skinningData,
            .materialNames = &ctx.materialNames,
            .nodeName = std::move(lodNodeName),
            .meshName = std::move(lodMeshName),
            .materialBoundariesActive = ctx.materialBoundariesActive,
            .transferSkinning = ctx.transferSkinning,
            .glbInput = ctx.glbInput,
            .sharedPreprocess = ctx.sharedPreprocess,
            .inputVertexNormals = (ctx.glbInput && ctx.gltfScene.normals.size() == ctx.vertices.size() && !ctx.gltfScene.normals.empty())
                ? &ctx.gltfScene.normals
                : nullptr,
            .inputFaceCornerNormals = (!ctx.glbInput && ctx.objFaceCornerNormals.size() == ctx.triangles.size() * 3 && !ctx.objFaceCornerNormals.empty())
                ? &ctx.objFaceCornerNormals
                : nullptr,
        };
        return lodInput;
    }

    bool usesMultiMeshGlbPath(const RunContext& ctx)
    {
        return ctx.glbInput && ctx.gltfScene.targets.size() > 1 && hasGlbExtension(ctx.options.output)
            && !ctx.options.checkOnly && !ctx.options.autoSelect;
    }

    const JsonValue* targetMesh(const GltfScene& scene, size_t target)
    {
        if (target >= scene.targets.size())
            return nullptr;
        const auto* meshes = scene.json.find("meshes");
        const size_t mesh = scene.targets[target].mesh;
        return meshes && mesh < meshes->size() ? &meshes->at(mesh) : nullptr;
    }

    bool hasFaceGroups(const JsonValue& mesh)
    {
        const auto* extras = mesh.find("extras");
        return extras && extras->find("AR_faceGroups");
    }

    bool supportsGlbUvChartInput(const GltfScene& scene)
    {
        const auto* nodes = scene.json.find("nodes");
        const auto* meshes = scene.json.find("meshes");
        if (!scene.fromGlb || scene.targets.size() != 1
            || !nodes || !nodes->isArray() || nodes->size() != 1
            || !meshes || !meshes->isArray() || meshes->size() != 1
            || scene.targets.front().node != 0 || scene.targets.front().mesh != 0)
            return false;
        const auto* primitives = meshes->at(0).find("primitives");
        if (!primitives || !primitives->isArray() || primitives->size() != 1)
            return false;
        const auto* skins = scene.json.find("skins");
        const auto* animations = scene.json.find("animations");
        return !nodes->at(0).find("skin") && !scene.hasSkinning && scene.skinIndex < 0
            && (!skins || skins->size() == 0) && (!animations || animations->size() == 0)
            && !primitives->at(0).find("targets") && scene.morphTargets.empty();
    }

    bool hasPrimitiveMaterialVariants(const JsonValue& mesh)
    {
        const auto* primitives = mesh.find("primitives");
        if (!primitives)
            return false;
        for (const auto& primitive : primitives->items) {
            const auto* extensions = primitive.find("extensions");
            if (extensions && extensions->find("KHR_materials_variants"))
                return true;
        }
        return false;
    }

    void collectPrimitiveMaterials(const JsonValue& mesh, std::set<long long>& materials)
    {
        if (const auto* primitives = mesh.find("primitives")) {
            for (const auto& primitive : primitives->items) {
                if (const auto* material = primitive.find("material"); material && material->asInt(-1) >= 0)
                    materials.insert(material->asInt());
            }
        }
    }

    bool variantUsesBakedMaterial(const JsonValue& mesh, const std::set<long long>& materials)
    {
        const auto* primitives = mesh.find("primitives");
        if (!primitives)
            return false;
        for (const auto& primitive : primitives->items) {
            const auto* mappings = materialVariantMappings(primitive);
            if (!mappings)
                continue;
            for (const auto& mapping : mappings->items) {
                if (const auto* material = mapping.find("material"); material && materials.contains(material->asInt(-1)))
                    return true;
            }
        }
        return false;
    }

    // An input problem goes out on both channels: the JSON error event first (a
    // GUI reads it), then the stderr line unless --quiet.
    void reportInputError(const RunContext& ctx, const std::string& message)
    {
        if (ctx.options.json)
            emitLine(errorEvent(message));
        if (!ctx.options.quiet)
            fprintf(stderr, "error: %s\n", message.c_str());
    }

    // The optional density map and skin, plus the two reader repairs that have to be
    // named before the run starts.  Split out of loadInputStage() so that function
    // stays readable; the call order it keeps is the order of the warnings.
    std::optional<int> loadAuxiliaryInputsStage(RunContext& ctx)
    {
        // The reader repairs an OBJ to keep going; saying so is the difference between
        // "the remesher lost a third of my surface" and "the file referenced vertices
        // that are not in it".
        if (ctx.inputDroppedCorners > 0) {
            std::ostringstream message;
            message << ctx.inputDroppedCorners
                    << " face corner(s) named a vertex that is not in the file and were dropped; "
                    << "those faces were triangulated from the corners that remained";
            emitWarning(ctx.options, "input_corners_dropped", message.str(),
                (long long)ctx.inputDroppedCorners,
                "check the OBJ for indices past the vertex count (a negative index below -V does it)");
        }
        if (ctx.inputSkippedFaces > 0) {
            std::ostringstream message;
            message << ctx.inputSkippedFaces
                    << " face(s) could not be triangulated and were skipped";
            emitWarning(ctx.options, "input_faces_skipped", message.str(),
                (long long)ctx.inputSkippedFaces, "repair the file, or export it again");
        }

        if (ctx.options.densityFromVertexColor && ctx.vertexColors.size() == ctx.vertices.size())
            ctx.vertexDensityWeights = vertexColorsToDensityWeights(ctx.vertexColors);

        std::string error;
        if (!ctx.options.densityMapPath.empty()) {
            if (!loadDensityMap(ctx.options.densityMapPath, ctx.vertices.size(), &ctx.vertexDensityWeights, &error)) {
                reportInputError(ctx, error);
                return 1;
            }
        }

        if (!ctx.options.skinMapPath.empty()) {
            if (!loadSkinningFile(ctx.options.skinMapPath, ctx.vertices.size(), &ctx.skinningData, &error)) {
                reportInputError(ctx, error);
                return 1;
            }
        } else if (ctx.glbInput && ctx.gltfScene.hasSkinning && ctx.gltfScene.skinning.valid(ctx.vertices.size())) {
            // A rigged .glb carries its own skin; an explicit --skin-map still wins
            // (handled above).
            if (needsSourceBoneIds(ctx.options, ctx.gltfScene))
                ctx.skinningData = ctx.gltfScene.skinning;
            else
                ctx.skinningData = std::move(ctx.gltfScene.skinning);
        }
        return std::nullopt;
    }

} // namespace

// ------------------------------------------------------ argument pre-flight
// Parsing, the default output name, and the two questions that must be answered
// before anything is imported: is the input a scene, and can the output hold one.
std::optional<int> parseAndPrepareStage(RunContext& ctx, int argc, char** argv)
{
    int exitCode = 0;
    if (!parseArgs(argc, argv, &ctx.options, &exitCode))
        return exitCode;
    if (ctx.options.output.empty())
        ctx.options.output = defaultOutputPath(ctx.options.input);

    // A .glb input is a scene, not a triangle soup: it is read whole and the
    // remeshed mesh is patched back into the same document at write time.  The
    // flag also drives the material-slot and skinning defaults below.
    ctx.glbInput = isGltfPath(ctx.options.input);
    // The writer emits a GLB container, never a .gltf document, so a .gltf
    // --output would otherwise be overwritten with OBJ text.  Say it here
    // instead of letting the extension lie about the bytes.
    if (lowerAscii(std::filesystem::path(ctx.options.output).extension().string()) == ".gltf") {
        reportInputError(ctx, "the writer emits GLB only; use --output out.glb instead of out.gltf");
        return 1;
    }
    // A .glb output can hold a scene; weights additionally need a skin block in
    // the document to index, which only the input decides, so the skin half of the
    // predicate is completed in prepareRunPolicyStage (ctx.skinCarrier).
    const bool outputIsGlb = hasGlbExtension(ctx.options.output);
    ctx.glbOutput = outputIsGlb
        || ctx.options.outputFormat == "glb" || ctx.options.outputFormat == "both";
    if (!ctx.options.reportPath.empty()) {
        const std::filesystem::path report = ctx.options.reportPath;
        const auto conflicts = [&](const std::filesystem::path& artifact) {
            return sameReportPath(report, artifact);
        };
        const bool inputConflict = conflicts(ctx.options.input)
            || conflicts(ctx.options.densityMapPath) || conflicts(ctx.options.skinMapPath);
        bool outputConflict = false;
        if (!ctx.options.checkOnly) {
            outputConflict = conflicts(ctx.options.output) || conflicts(ctx.options.exportSkinPath);
            if (ctx.glbOutput) {
                const auto glb = std::filesystem::path(ctx.options.output).replace_extension(".glb");
                outputConflict = outputConflict || conflicts(glb);
                for (size_t level = 0; level < ctx.options.lodRatios.size() && !outputConflict; ++level)
                    outputConflict = conflicts(lodOutputPath(glb.string(), level));
            }
            if (outputIsGlb && ctx.options.outputFormat == "both")
                outputConflict = outputConflict
                    || conflicts(std::filesystem::path(ctx.options.output).replace_extension(".obj"));
        }
        if (inputConflict || outputConflict) {
            reportInputError(ctx, "--report must use a separate path from inputs and mesh outputs");
            return 1;
        }
    }
    if (ctx.options.autoUvChartGroups
        && (!ctx.options.writeUvs
            || (ctx.options.uvMode != "corner" && ctx.options.uvMode != "seam"))) {
        reportInputError(ctx, "--auto-groups uv-chart requires corner or seam UVs");
        return 1;
    }
    if (ctx.options.autoUvChartGroups && ctx.glbInput
        && (!hasGlbExtension(ctx.options.input) || !outputIsGlb || ctx.options.autoSelect || ctx.options.checkOnly)) {
        reportInputError(ctx, "--auto-groups uv-chart with GLB input requires a binary .glb input and primary .glb output, without auto-select or check-only");
        return 1;
    }
    if (ctx.options.autoUvChartGroups && ctx.glbOutput
        && (!outputIsGlb || ctx.options.outputFormat == "both" || !ctx.options.lodRatios.empty()
            || ctx.options.gltfQuantize || ctx.options.gltfCompress != "none"
            || ctx.options.bakeTextures || ctx.options.hasGeometricBakeChannels())) {
        reportInputError(ctx, "--auto-groups uv-chart requires primary unbaked GLB with a .glb output path, without a dual output, LOD, quantization or compression");
        return 1;
    }
    if (ctx.options.autoCreaseGroups) {
        if (!std::isfinite(ctx.options.resolvedSharpEdgeDegrees())) {
            reportInputError(ctx, "--auto-groups crease requires a finite --sharp-edge angle");
            return 1;
        }
        if (ctx.glbOutput && !ctx.options.lodRatios.empty() && !ctx.options.checkOnly) {
            reportInputError(ctx, "--auto-groups crease is not supported with GLB LOD output");
            return 1;
        }
    }
    return std::nullopt;
}

// ------------------------------------------------------------- input loading
// Signals, the log sink, then the geometry.  The signal handlers go in before
// the first read because a cancel during a long import must still exit 130.
std::optional<int> loadInputStage(RunContext& ctx)
{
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
    const bool profileRequested = AutoRemesher::environmentPresent(AutoRemesher::EnvironmentVariable::Profile);
    AutoRemesher::Log::setSink(&stderrLogSink);
    AutoRemesher::Log::setLevel(ctx.options.quiet ? AutoRemesher::Log::Silent
                                                  : ((ctx.options.logLevel >= 2 || profileRequested) ? AutoRemesher::Log::Debug
                                                                                                     : AutoRemesher::Log::Normal));

    std::string error;
    if (ctx.glbInput) {
        if (!loadGlbScene(ctx.options.input, &ctx.gltfScene, &error)) {
            reportInputError(ctx, error);
            return 1;
        }
        if (ctx.glbOutput && !ctx.options.checkOnly) {
            const bool multiMesh = usesMultiMeshGlbPath(ctx);
            std::set<long long> bakedMaterials;
            for (size_t target = 0; target < ctx.gltfScene.targets.size(); ++target) {
                const bool willRemesh = multiMesh ? ctx.gltfScene.targets[target].triangleCount >= ctx.options.minRemeshFaces : target == ctx.gltfScene.selected;
                if (!willRemesh)
                    continue;
                const auto* mesh = targetMesh(ctx.gltfScene, target);
                if (!mesh)
                    continue;
                if (hasPrimitiveMaterialVariants(*mesh)) {
                    reportInputError(ctx, "mesh " + std::to_string(ctx.gltfScene.targets[target].mesh) + " has KHR_materials_variants: primitive material mappings cannot yet be transferred");
                    return 1;
                }
                if (!multiMesh && (ctx.options.bakeTextures || ctx.options.hasGeometricBakeChannels())) {
                    collectPrimitiveMaterials(*mesh, bakedMaterials);
                    if (bakedMaterials.empty() && ctx.options.hasGeometricBakeChannels())
                        bakedMaterials.insert(0); // Geometric baking without material assignments uses slot 0.
                }
                if (hasFaceGroups(*mesh)) {
                    reportInputError(ctx, "mesh " + std::to_string(ctx.gltfScene.targets[target].mesh) + " has existing AR_faceGroups: face groups cannot yet be transferred to newly remeshed GLB polygons");
                    return 1;
                }
            }
            if (const auto* meshes = ctx.gltfScene.json.find("meshes"); !bakedMaterials.empty() && meshes) {
                for (size_t i = 0; i < meshes->size(); ++i) {
                    if (variantUsesBakedMaterial(meshes->at(i), bakedMaterials)) {
                        reportInputError(ctx, "mesh " + std::to_string(i) + " has KHR_materials_variants: rebaking a shared material would alter an untouched variant");
                        return 1;
                    }
                }
            }
        }
        if (ctx.options.autoUvChartGroups && !supportsGlbUvChartInput(ctx.gltfScene)) {
            reportInputError(ctx, "--auto-groups uv-chart with GLB input requires a static binary GLB with one node, one mesh and one primitive");
            return 1;
        }
        const auto* selectedMesh = targetMesh(ctx.gltfScene, ctx.gltfScene.selected);
        if (ctx.options.autoCreaseGroups && !ctx.options.checkOnly && selectedMesh && hasFaceGroups(*selectedMesh)) {
            reportInputError(ctx, "--auto-groups crease cannot remesh a GLB with existing AR_faceGroups");
            return 1;
        }
        // #190: an exporter splits a vertex whenever two corners disagree on a UV,
        // a normal or a material, so a closed statue can import as dozens of open
        // islands.  The weld runs on the imported scene, before anything measures
        // it, and only when the caller asked for it.
        if (ctx.options.weldInputTolerance > 0.0
            && weldSceneVertices(&ctx.gltfScene, ctx.options.weldInputTolerance, &ctx.weldStats)) {
            ctx.weldedInput = true;
        }
        // Copy, not move: the bake stage needs the high-poly geometry and UVs
        // after the remesh, and the scene document itself is kept for the export.
        ctx.vertices = ctx.gltfScene.vertices;
        ctx.triangles = ctx.gltfScene.triangles;
        ctx.faceMaterialIds = ctx.gltfScene.faceMaterialIds;
        ctx.materialNames = ctx.gltfScene.materialNames;
        ctx.materialGroupCount = ctx.materialNames.size();
        ctx.objectGroupCount = ctx.gltfScene.targets.size();
        if (!ctx.options.quiet && ctx.gltfScene.targets.size() > 1) {
            fprintf(stderr, "  glb: %zu mesh node(s); remeshing the largest (%zu triangles), the rest pass through\n",
                ctx.gltfScene.targets.size(), ctx.gltfScene.targets[ctx.gltfScene.selected].triangleCount);
        }
    } else {
        // The reader fills one result struct: the channels this run consumes are
        // named in the request, and whatever it did not ask for stays empty.
        const ObjLoadRequest request {
            .path = ctx.options.input,
            .readVertexColors = ctx.options.densityFromVertexColor,
            .readFaceCornerNormals = ctx.options.upsampleSmooth && ctx.options.upsampleMode == "phong",
            .readSmoothingGroups = true,
        };
        ObjLoadResult loaded;
        if (!loadObj(request, &loaded)) {
            reportInputError(ctx, loaded.error);
            return 1;
        }
        ctx.vertices = std::move(loaded.vertices);
        ctx.triangles = std::move(loaded.triangles);
        ctx.vertexColors = std::move(loaded.vertexColors);
        ctx.faceMaterialIds = std::move(loaded.faceMaterialIds);
        ctx.materialNames = std::move(loaded.materialNames);
        ctx.faceGroupIds = std::move(loaded.faceGroupIds);
        ctx.faceGroupNames = std::move(loaded.groupNames);
        ctx.materialGroupCount = loaded.materialGroupCount;
        ctx.objectGroupCount = loaded.objectGroupCount;
        ctx.inputDroppedCorners = loaded.droppedCorners;
        ctx.inputSkippedFaces = loaded.skippedFaces;
        ctx.objFaceUvs = std::move(loaded.faceCornerUvs);
        ctx.objMtlLib = std::move(loaded.mtlLib);
        ctx.objFaceCornerNormals = std::move(loaded.faceCornerNormals);
        ctx.objFaceSmoothingGroups = std::move(loaded.faceSmoothingGroupIds);
        ctx.objSmoothingGroupCount = loaded.smoothingGroupCount;
    }
    return loadAuxiliaryInputsStage(ctx);
}

// --------------------------------------------------------------- announcement
// The human banner and then the JSON "start" event: a GUI reads that event to
// learn the counts it is about to be told about, so it keeps its position.
void announceStage(RunContext& ctx)
{
    if (!ctx.options.quiet) {
        fprintf(stderr, "AutoRemesher %s\n", AR_VERSION);
        fprintf(stderr, "  input: %s (%zu vertices, %zu triangles)\n",
            displayPath(ctx.options.input).c_str(), ctx.vertices.size(), ctx.triangles.size());
        if (ctx.weldedInput) {
            // The two counts a caller checks a weld by: vertices merged, and the
            // triangles that had no area left afterwards.  Printed with the input
            // line it describes, not before the banner.
            fprintf(stderr, "  glb weld: %zu -> %zu vertices (tolerance %.6g = %.3g of the diagonal), %zu degenerate triangle(s) dropped\n",
                ctx.weldStats.inputVertices, ctx.weldStats.outputVertices,
                ctx.weldStats.tolerance, ctx.weldStats.toleranceFraction,
                ctx.weldStats.degenerateTrianglesDropped);
        }
        fprintf(stderr, "  output: %s\n", displayPath(ctx.options.output).c_str());
        fprintf(stderr, "  target quads: %zu, preset: %s%s\n", ctx.options.targetQuads,
            ctx.options.preset.c_str(), ctx.options.exactTargetQuads ? ", exact target" : "");
    }
    if (ctx.options.json) {
        JsonValue event = JsonValue::makeObject();
        event.set("type", JsonValue::makeString("start"));
        event.set("version", JsonValue::makeString(AR_VERSION));
        event.set("input", JsonValue::makeString(displayPath(ctx.options.input)));
        event.set("output", JsonValue::makeString(displayPath(ctx.options.output)));
        event.set("targetQuads", JsonValue::makeUInt(ctx.options.targetQuads));
        event.set("vertices", JsonValue::makeUInt(ctx.vertices.size()));
        event.set("triangles", JsonValue::makeUInt(ctx.triangles.size()));
        event.set("preset", JsonValue::makeString(ctx.options.preset));
        event.set("exactTargetQuads", JsonValue::makeBool(ctx.options.exactTargetQuads));
        emitLine(dumpJson(event));
    }
}

// ---------------------------------------------------------- run policy setup
// Everything that depends on the options AND the imported scene, plus the
// progress sink the core reports into.
void prepareRunPolicyStage(RunContext& ctx)
{
    ctx.sink.json = ctx.options.json;
    ctx.sink.human = ctx.options.progress && !ctx.options.json;
    // The writer's staging path, so an abort before the rename can clean it up.
    ctx.sink.temporaryOutput = ctx.options.output + ".tmp";

    // A GLB input already carries its material slots; keeping them is the
    // difference between an in-place patch and a single-slot mesh.  OBJ keeps
    // the historical opt-in flag.
    ctx.materialBoundariesActive = !ctx.faceMaterialIds.empty()
        && (ctx.options.materialBoundaries || ctx.glbInput);

    // A GLB can carry weights only when the document has a skin block to index
    // (an OBJ input starts from an empty scene, so it has none); --export-skin
    // writes them on the side whether or not the main output can hold them.
    ctx.skinCarrier = ctx.glbOutput && ctx.gltfScene.skinIndex >= 0;
    // A skin can come from a rigged .glb or from --skin-map (OBJ included);
    // what decides is whether the weights are usable and whether the output can
    // carry them.  Gating on glbInput made "OBJ + --skin-map + --export-skin"
    // silently transfer nothing.
    ctx.transferSkinning = ctx.options.transferSkinning && ctx.skinningData.valid(ctx.vertices.size())
        && (ctx.skinCarrier || !ctx.options.exportSkinPath.empty());

    ctx.baseParams = AutoRemesher::CandidateParams {
        .label = "base",
        .sharpEdgeDegrees = ctx.options.resolvedSharpEdgeDegrees(),
        .featurePolicy = ctx.options.featurePolicy,
        .adaptivity = ctx.options.resolvedAdaptivity(),
        .anisotropy = ctx.options.resolvedAnisotropy(),
        .smoothNormalDegrees = ctx.options.resolvedSmoothNormalDegrees(),
        .edgeScaling = ctx.options.resolvedEdgeScaling(),
    };
}

// ------------------------------------------------------------- multi-mesh gate
// A scene with several mesh nodes is remeshed node by node: each keeps its own
// transform, skin and material slots, and the shared budget is split by input
// triangle share.  Only a .glb output can hold them.  This is a branch of the
// run, not a report: when it fires it owns the exit code.
std::optional<int> runMultiMeshStage(RunContext& ctx)
{
    const bool multiMesh = usesMultiMeshGlbPath(ctx);
    if (ctx.glbInput && ctx.glbOutput && !ctx.options.checkOnly && !ctx.options.transferTexcoord1) {
        for (size_t i = 0; i < ctx.gltfScene.targets.size(); ++i) {
            const auto& target = ctx.gltfScene.targets[i];
            if (multiMesh ? target.triangleCount < ctx.options.minRemeshFaces : i != ctx.gltfScene.selected)
                continue;
            const int material = materialRequiringSecondUv(ctx.gltfScene, target.mesh);
            if (material >= 0) {
                reportInputError(ctx, "--no-transfer-texcoord1 conflicts with material " + std::to_string(material) + " on mesh " + std::to_string(target.mesh) + ": a texture references TEXCOORD_1");
                return 1;
            }
        }
    }
    if (multiMesh) {
        if (ctx.options.autoCreaseGroups) {
            reportInputError(ctx, "--auto-groups crease is not supported for multi-mesh GLB export");
            return 1;
        }
        return runMultiMesh(ctx.options, &ctx.gltfScene, ctx.options.output);
    }
    return std::nullopt;
}

// -------------------------------------------------------------- remesh startup
// Construct the remesher, configure it, and describe the input before spending
// minutes on it: a shell with thousands of boundary edges is going to keep a
// boundary, and the run says so up front instead of leaving it to be discovered
// in another tool afterwards.
void startRemeshStage(RunContext& ctx)
{
    if ((!ctx.options.lodRatios.empty() || ctx.options.autoSelect) && !ctx.options.checkOnly) {
        ctx.sharedPreprocess = AutoRemesher::AutoRemesher::buildSharedPreprocess(
            ctx.vertices, ctx.triangles, ctx.transferSkinning);
    }

    ctx.remesher = std::make_unique<AutoRemesher::AutoRemesher>(ctx.vertices, ctx.triangles);
    ctx.active = ctx.remesher.get();
    configureFromContext(ctx, ctx.remesher.get(), ctx.baseParams, false);
    if (ctx.options.uvMode == "seam") {
        // seam no longer cuts the mesh, so say what the mode writes instead of
        // letting a caller believe it asked for a per-vertex channel.
        if (ctx.options.json) {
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
        if (!ctx.options.quiet)
            fprintf(stderr,
                "note: --uv-mode seam writes the packed per-corner layout (same topology as corner)\n");
    }

    // #190: --check-only exists to answer "is this file worth remeshing, and with
    // which flags", so when the caller named cleanup flags the report has to
    // describe the repaired mesh rather than the file.  Without a cleanup flag this
    // is a no-op and the analysis below measures exactly what it always did.
    if (ctx.options.checkOnly && ctx.options.hasPreprocessCleanup()) {
        ctx.remesher->applyInputCleanup();
        if (!ctx.options.quiet) {
            const AutoRemesher::PreprocessCleanupStats& cleanup = ctx.remesher->preprocessCleanupStats();
            fprintf(stderr, "  cleanup: %zu vertices stitched, %zu face(s) collapsed, %zu duplicate face(s) dropped, %zu non-manifold edge(s) repaired\n",
                cleanup.stitchedVerticesWelded, cleanup.stitchedFacesCollapsed,
                cleanup.duplicateFacesRemoved, cleanup.nonManifoldEdgesRepaired);
        }
    }

    const auto analysisStart = std::chrono::steady_clock::now();
    ctx.remesher->analyzeInput();
    ctx.analysisSeconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - analysisStart)
                              .count();
    const auto& inputStats = ctx.remesher->inputStats();
    const bool possibleGltfSeams = ctx.options.checkOnly && ctx.glbInput
        && 0.0 == ctx.options.weldInputTolerance && !ctx.options.hasPreprocessCleanup()
        && 0 == inputStats.nonManifoldEdges && 0 == inputStats.degenerateFaces
        && 0 == inputStats.inconsistentWindingEdges
        && hasPossibleGltfAttributeSeams(ctx.gltfScene, inputStats.boundaryEdges);
    reportInputHealth(ctx.options, inputStats, possibleGltfSeams);
    if (ctx.options.json) {
        JsonValue event = JsonValue::makeObject();
        event.set("type", JsonValue::makeString("input"));
        event.set("topology", topologyJson(ctx.remesher->inputStats()));
        emitLine(dumpJson(event));
    }
}

// --check-only: analyse, decide, exit. No output mesh, no remesh.
std::optional<int> runCheckOnlyStage(RunContext& ctx)
{
    if (!ctx.options.checkOnly)
        return std::nullopt;
    // The cleaned arrays when the cleanup ran, the file's own arrays otherwise: the
    // remesher owns the only copy that reflects what the run would measure.
    const bool cleaned = ctx.options.hasPreprocessCleanup();
    return runCheckOnly(CheckOnlyInput {
        .options = ctx.options,
        .vertices = cleaned ? ctx.remesher->inputVertices() : ctx.vertices,
        .triangles = cleaned ? ctx.remesher->inputTriangles() : ctx.triangles,
        .inputStats = ctx.remesher->inputStats(),
        .analysisSeconds = ctx.analysisSeconds,
        .materialGroupCount = ctx.materialGroupCount,
        .objectGroupCount = ctx.objectGroupCount,
        .materialBoundariesActive = ctx.materialBoundariesActive,
        .glbInput = ctx.glbInput,
        .inputUvCorners = ctx.glbInput ? ctx.gltfScene.faceUvs.size() * 3 : ctx.objFaceUvs.size() * 3,
        .objMtlLib = ctx.objMtlLib,
        .cleanup = cleaned ? &ctx.remesher->preprocessCleanupStats() : nullptr,
    });
}

// ------------------------------------------------------------------ the remesh
// --threads pins both pools and then the work happens, either as one remesh or
// as the --auto-select candidate search whose winner becomes the active mesh.
std::optional<int> executeRemeshStage(RunContext& ctx)
{
    // One global_control for the whole run: this is how --threads is pinned.
    if (ctx.options.threads > 0) {
        ctx.parallelism.emplace(tbb::global_control::max_allowed_parallelism,
            static_cast<size_t>(ctx.options.threads));
    }
    // One thread knob for both pools: --threads also pins PARDISO's workers when
    // the library was built with MKL.  --threads 1 therefore makes the threaded
    // factorization bit-reproducible without a second environment variable.
    if (ctx.options.threads > 0)
        AutoRemesher::setSparseCholeskyThreads(ctx.options.threads);

    const auto start = std::chrono::steady_clock::now();
    bool remeshed = false;
    if (ctx.options.autoSelect) {
        const auto candidates = AutoRemesher::CandidateSelector::buildCandidates(
            ctx.baseParams, static_cast<size_t>(ctx.options.autoCandidates));
        remeshed = AutoRemesher::CandidateSelector::run(
            ctx.vertices, ctx.triangles, candidates,
            [&ctx](AutoRemesher::AutoRemesher* target, const AutoRemesher::CandidateParams& params, bool forSearch) {
                configureFromContext(ctx, target, params, forSearch);
            },
            0 == ctx.remesher->inputStats().boundaryEdges,
            ctx.remesher->inputStats().components, &ctx.autoSelectResult,
            ctx.options.candidateBudgetGate);
        // Candidate selection retains the best candidate even when none
        // succeeded, so its error is more useful than the untouched base's.
        if (ctx.autoSelectResult.winner)
            ctx.active = ctx.autoSelectResult.winner.get();
    } else {
        remeshed = ctx.remesher->remesh();
    }
    ctx.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    if (ctx.options.progress && !ctx.options.json)
        fputc('\n', stderr);

    if (!remeshed) {
        const std::string message = ctx.active->lastError().empty() ? "remeshing failed" : ctx.active->lastError();
        if (ctx.options.json)
            emitLine(errorEvent(message));
        fprintf(stderr, "error: %s\n", message.c_str());
        return 2;
    }
    return std::nullopt;
}

// ------------------------------------------------------------ result collection
// The arrays the writer and the report read, all borrowed from the active mesh
// (the winner when --auto-select ran).  Filled once here so no later stage has
// to ask whether they are live.
void collectResultStage(RunContext& ctx)
{
    ctx.skinJoints = &ctx.active->remeshedVertexJoints();
    ctx.skinWeights = &ctx.active->remeshedVertexWeights();
    ctx.haveSkinOutput = !ctx.skinJoints->empty()
        && ctx.skinJoints->size() == ctx.active->remeshedVertices().size()
        && ctx.skinWeights->size() == ctx.skinJoints->size();
    if (ctx.transferSkinning && !ctx.haveSkinOutput) {
        const AutoRemesher::SkinTransferStats& stats = ctx.active->skinTransferStats();
        std::ostringstream message;
        message << "skin transfer did not produce a legal skin for every vertex ("
                << stats.unmatched << " unmatched, max normalization error "
                << stats.maximumNormalizationError << "); no weights were written";
        emitWarning(ctx.options, "skin_transfer_failed", message.str(),
            static_cast<long long>(stats.unmatched),
            "check that the source mesh has JOINTS_0/WEIGHTS_0 for every vertex and that the "
            "target normals are usable");
    }

    for (const auto& face : ctx.active->remeshedQuads()) {
        if (4 == face.size())
            ++ctx.quads;
        else
            ++ctx.nonQuads;
    }

    ctx.vertexUvs = &ctx.active->remeshedVertexUvs();
    ctx.faceUvs = &ctx.active->remeshedFaceUvs();
    // A normal bake (or bent-normal bake) has to use the same vertex normals the
    // writer exports, so they are computed whenever either the file or the bake
    // needs them.  The smoothing-group partition is separate from the vn channel:
    // --no-normals still needs the OBJ `s` lines, so non-smooth modes compute the
    // field even when no normal channel is written.
    NormalMode mode = NormalMode::Smooth;
    parseNormalMode(ctx.options.normalMode, &mode);
    const bool needsNormalChannel = ctx.options.writeNormals
        || (ctx.options.bakeTextures && ctx.options.bakeNormal) || ctx.options.bakeBentNormal;
    if (needsNormalChannel || NormalMode::Smooth != mode) {
        NormalField field = computeNormalField(
            ctx.active->remeshedVertices(), ctx.active->remeshedQuads(), mode, ctx.options.featureDegrees);
        if (needsNormalChannel) {
            ctx.normals = std::move(field.vertexNormals);
            if (!field.faceCornerNormals.empty())
                ctx.faceCornerNormals = std::move(field.faceCornerNormals);
        }
        ctx.faceSmoothingGroups = std::move(field.faceSmoothingGroups);
        ctx.normalSmoothingGroupCount = field.smoothingGroupCount;
        ctx.normalHardEdgeCount = field.hardEdgeCount;
    }
}

// #107: the diagnostic layers are measured here, before any output
// normalization/rewrite, so the heatmap quotes the same space the result
// event's deviation block does.  Off by default, and then this is one empty
// vector: nothing below runs, and the written output is untouched.
void measureDiagnosticsStage(RunContext& ctx)
{
    if (!ctx.options.wantsDiagnostic() || ctx.options.checkOnly)
        return;
    // The layers that need UVs read the packed layout the writer will emit;
    // an empty faceUvs leaves uv-stretch unmeasured rather than painting
    // every vertex as perfect, which the report block then says out loud.
    ctx.diagnosticExport = measureDiagnosticLayers(ctx.options,
        ctx.active->remeshedVertices(), ctx.active->remeshedQuads(), *ctx.faceUvs,
        ctx.vertices, ctx.triangles);
    if (ctx.diagnosticExport.layers.empty() && ctx.options.json) {
        // "all" asking for three layers is never empty; an empty list means
        // the spec did not reach the parser, which is a bug worth a warning
        // rather than a silent no-op.
        emitWarning(ctx.options, "diagnostic_export_empty",
            "--export-diagnostic was set but produced no layer; nothing was written", 0,
            "pass none|deviation|uv-stretch|valence|all");
    }
}

// -------------------------------------------------------------- the output paths
// Where the output goes.  A .glb output IS the GLB: writing an OBJ into that
// path and then replacing it left the report measuring a file that no longer
// existed in that form.  Every other path keeps the historical contract, where
// --output-format glb/both add a sidecar next to the OBJ.
std::optional<int> resolveOutputPathsStage(RunContext& ctx)
{
    // seam is the corner layout: the writer emits one vt per face corner, which is
    // exactly what a seam needs, without cutting the mesh.
    ctx.writerMode = (ctx.options.uvMode == "seam") ? "corner" : ctx.options.uvMode;

    const bool outputIsGlb = hasGlbExtension(ctx.options.output);
    ctx.objPath = ctx.options.output;
    ctx.glbPath = ctx.options.output;
    if (outputIsGlb) {
        if (ctx.options.outputFormat == "both")
            ctx.objPath = std::filesystem::path(ctx.options.output).replace_extension(".obj").string();
        else
            ctx.objPath.clear();
    } else {
        ctx.glbPath = std::filesystem::path(ctx.options.output).replace_extension(".glb").string();
    }
    ctx.writeObjFile = !outputIsGlb || ctx.options.outputFormat == "both";
    ctx.writeGlbFile = outputIsGlb || ctx.options.outputFormat == "glb" || ctx.options.outputFormat == "both";

    ctx.remeshedMaterials = &ctx.active->remeshedFaceMaterialIds();
    ctx.haveRemeshedMaterials = ctx.materialBoundariesActive
        && ctx.remeshedMaterials->size() == ctx.active->remeshedQuads().size();
    ctx.remeshedGroups = &ctx.active->remeshedFaceGroupIds();
    if ((ctx.options.autoCreaseGroups || (ctx.options.autoUvChartGroups && !ctx.writeGlbFile))
        && ctx.faceGroupNames.empty()) {
        if (ctx.options.autoUvChartGroups) {
            auto groups = uvChartFaceGroups(ctx.active->remeshedQuads(), *ctx.faceUvs);
            if (!groups) {
                reportInputError(ctx, "--auto-groups uv-chart requires complete, finite, nondegenerate final corner UVs");
                return 1;
            }
            ctx.generatedFaceGroups = std::move(*groups);
        } else {
            ctx.generatedFaceGroups = creaseFaceGroups(ctx.active->remeshedVertices(),
                ctx.active->remeshedQuads(), ctx.options.resolvedSharpEdgeDegrees());
        }
        int lastGroup = -1;
        for (const int id : ctx.generatedFaceGroups)
            lastGroup = std::max(lastGroup, id);
        for (int i = 0; i <= lastGroup; ++i)
            ctx.faceGroupNames.push_back((ctx.options.autoUvChartGroups ? "chart_" : "crease_") + std::to_string(i));
        ctx.remeshedGroups = &ctx.generatedFaceGroups;
    }
    ctx.haveRemeshedGroups = !ctx.faceGroupNames.empty()
        && ctx.remeshedGroups->size() == ctx.active->remeshedQuads().size();
    return std::nullopt;
}

// --------------------------------------------------------------- the bake stage
// The material bake stage (five channels per material plus the OBJ/MTL
// write-back) lives in cli_bake_extra.cpp: this file names the paths and the
// material slots, and nothing else.  No pixel budget: one mesh at the
// resolution the caller named is the request, and the guard belongs to the node
// walk that multiplies it (nullptr means "no ceiling").
std::optional<int> bakeStage(RunContext& ctx)
{
    BakeTargets bakeTargets;
    bakeTargets.objPath = ctx.objPath;
    bakeTargets.writeObj = ctx.writeObjFile;
    bakeTargets.writeGlb = ctx.writeGlbFile;
    bakeTargets.glbInput = ctx.glbInput;

    BakeMeshInput bakeMeshInput(*ctx.active, *ctx.faceUvs, ctx.normals,
        ctx.haveRemeshedMaterials ? ctx.remeshedMaterials : nullptr);
    if (ctx.writerMode == "vertex")
        bakeMeshInput.vertexUvs = ctx.vertexUvs;
    bakeMeshInput.faceCornerNormals = ctx.faceCornerNormals.empty() ? nullptr : &ctx.faceCornerNormals;
    bakeMeshInput.highVertices = &ctx.vertices;
    bakeMeshInput.highTriangles = &ctx.triangles;
    bakeMeshInput.highFaceMaterials = &ctx.faceMaterialIds;
    const int bakeExit = bakeMeshTextures(ctx.options, ctx.gltfScene,
        bakeMeshInput,
        bakeTargets,
        ctx.materialNames, nullptr, &ctx.bake);
    if (0 != bakeExit)
        return bakeExit;
    return std::nullopt;
}

// ---------------------------------------------------- normalization + collision
// #106: the collision body is built from the mesh as it will be written, i.e.
// after the pivot/up-axis/scale normalization - a body built before it would
// live in a different space than the visual mesh it accompanies, which is
// exactly the bug that makes a character collide a metre from where it is drawn.
void normalizeAndCollideStage(RunContext& ctx)
{
    if (ctx.options.hasOutputNormalization()) {
        if (ctx.skinCarrier || ctx.haveSkinOutput) {
            ctx.normStats.skippedSkinned = true;
            emitWarning(ctx.options, "normalize_skipped_skinned",
                "output normalization (--pivot/--up-axis/--normalize-scale) was skipped on a skinned "
                "mesh so skeleton bind matrices are not broken",
                0, "omit --pivot/--up-axis/--normalize-scale on rigged assets");
        } else {
            ctx.normStats = computeOutputNormalization(ctx.active->remeshedVertices(),
                ctx.options.upAxis, ctx.options.normalizeScale, ctx.options.pivot);
            if (ctx.normStats.applied) {
                ctx.active->transformRemeshedVertices(ctx.normStats.matrix);
                rotateNormals(&ctx.normals, ctx.normStats.rotation);
                for (auto& corners : ctx.faceCornerNormals)
                    rotateNormals(&corners, ctx.normStats.rotation);
            }
        }
    }

    if (ctx.options.collisionMode == "none")
        return;
    ctx.collision = buildCollisionProxies(ctx.active->remeshedVertices(), ctx.active->remeshedQuads(),
        ctx.options.collisionMode == "hull" ? CollisionMode::Hull : CollisionMode::Simplified,
        ctx.options.collisionTargetFaces);
    if (ctx.collision.proxies.empty()) {
        emitWarning(ctx.options, "collision_empty",
            "no island could be turned into a collision body: every island is degenerate "
            "(coplanar, collinear, or fewer than four corners)",
            static_cast<long long>(ctx.collision.failedIslands),
            "the visual mesh is unaffected; give the collision export a volumetric mesh");
    } else if (ctx.collision.outsidePoints > 0) {
        std::ostringstream message;
        message.setf(std::ios::fixed);
        message.precision(6);
        message << ctx.collision.outsidePoints << " of " << ctx.collision.checkedPoints
                << " island vertices are still outside their collision body (worst "
                << ctx.collision.maximumOutside
                << "); hull mode has none by construction, so this is the simplified "
                   "mode hitting a concavity it could not expand past";
        emitWarning(ctx.options, "collision_not_enclosing", message.str(),
            static_cast<long long>(ctx.collision.outsidePoints),
            "--export-collision hull for a body that provably contains the mesh");
    }
}

// --------------------------------------------------------------- the OBJ write
std::optional<int> writeObjStage(RunContext& ctx)
{
    if (!ctx.writeObjFile)
        return std::nullopt;
    const ObjWriteRequest request {
        .path = ctx.objPath,
        .vertices = ctx.active->remeshedVertices(),
        .faces = ctx.active->remeshedQuads(),
        .vertexUvs = *ctx.vertexUvs,
        .faceUvs = *ctx.faceUvs,
        // --no-normals gates the vn channel itself: a bake may still have needed
        // ctx.normals, but the OBJ must not write vn lines from it.  The s groups
        // below stay independent of that channel.
        .normals = ctx.options.writeNormals ? std::span<const AutoRemesher::Vector3>(ctx.normals)
                                            : std::span<const AutoRemesher::Vector3>(),
        .faceCornerNormals = ctx.options.writeNormals
            ? std::span<const std::vector<AutoRemesher::Vector3>>(ctx.faceCornerNormals)
            : std::span<const std::vector<AutoRemesher::Vector3>>(),
        .faceSmoothingGroups = ctx.faceSmoothingGroups,
        .uvMode = ctx.writerMode,
        // An empty span is "this mesh has no such partition": a material or
        // group channel is written only when the run actually produced one.
        .faceMaterialIds = ctx.haveRemeshedMaterials
            ? std::span<const int>(*ctx.remeshedMaterials)
            : std::span<const int>(),
        .materialNames = ctx.haveRemeshedMaterials
            ? std::span<const std::string>(ctx.materialNames)
            : std::span<const std::string>(),
        .faceGroupIds = ctx.haveRemeshedGroups
            ? std::span<const int>(*ctx.remeshedGroups)
            : std::span<const int>(),
        .groupNames = ctx.haveRemeshedGroups
            ? std::span<const std::string>(ctx.faceGroupNames)
            : std::span<const std::string>(),
        // Only an OBJ whose .mtl was actually written may point at one:
        // emitting mtllib unconditionally leaves every plain OBJ run
        // referencing a file that does not exist (and makes the bytes
        // depend on the output name).
        .mtlLib = ctx.bake.wroteMtl ? std::string_view(ctx.bake.mtlName) : std::string_view(),
    };
    ObjWriteResult written;
    const bool wroteObj = writeObj(request, &written);
    // The writer reports the channel it actually produced even when it then
    // failed, because the result struct is filled where the out-parameters used
    // to be written - before the flush and the rename.
    ctx.uvMode = written.uvMode;
    ctx.uvCorners = written.writtenUvs;
    if (!wroteObj) {
        emitExportError(ctx.options, written.error, written.fileError);
        return 3;
    }
    // --uv-mode seam asks for the corner layout; when the writer had no per-corner
    // UVs it reports the per-vertex fallback, and the requested name is restored so
    // the report keeps the mode the caller asked for.
    if (ctx.options.uvMode == "seam" && ctx.uvMode == "vertex")
        ctx.uvMode = "seam";
    return std::nullopt;
}

// #107: the sidecars go beside the delivered file, never into it.  Written
// after the result so a failure here cannot cost the run its output, and the
// error is reported per file rather than as an exit code: a preview that could
// not be written is not a failed remesh.
void writeDiagnosticStage(RunContext& ctx)
{
    if (ctx.diagnosticExport.layers.empty())
        return;
    std::string diagnosticError;
    const std::string sidecarBase = ctx.writeObjFile ? ctx.objPath : ctx.glbPath;
    if (!writeDiagnosticSidecars(ctx.options, &ctx.diagnosticExport, sidecarBase,
            ctx.active->remeshedVertices(), ctx.active->remeshedQuads(), &diagnosticError)
        || !diagnosticError.empty()) {
        emitWarning(ctx.options, "diagnostic_sidecar_failed", diagnosticError, 0,
            "the result file itself was written; the heatmap sidecar was not");
    }
}

// --------------------------------------------------------------- the GLB write
std::optional<int> writeGlbStage(RunContext& ctx)
{
    if (ctx.writeGlbFile) {
        // GLB input: patch the loaded document in place, so nodes, skins,
        // animations and every untouched mesh survive.  OBJ input: a fresh
        // one-node document, which is the historical single-mesh GLB.
        GltfScene emptyScene;
        GltfScene* targetScene = &ctx.gltfScene;
        if (!ctx.glbInput) {
            makeEmptyGltfScene(&emptyScene);
            targetScene = &emptyScene;
        }
        const auto& atlasCorners = ctx.bake.vertexAtlasCorners.empty()
            ? *ctx.faceUvs
            : ctx.bake.vertexAtlasCorners;
        GlbMeshStage stage(*ctx.active, atlasCorners, ctx.normals);
        if (ctx.options.autoUvChartGroups && ctx.faceGroupNames.empty())
            stage.uvChartGroupCount = &ctx.glbUvChartGroupCount;
        if (!ctx.normStats.applied && !ctx.bake.faceTangents.empty())
            stage.faceTangents = &ctx.bake.faceTangents;
        stage.faceCornerNormals = ctx.faceCornerNormals.empty() ? nullptr : &ctx.faceCornerNormals;
        std::vector<int> syntheticBakeMaterials;
        if (ctx.haveRemeshedMaterials) {
            stage.faceMaterialIds = ctx.remeshedMaterials;
        } else if (!ctx.bake.textures.empty()) {
            syntheticBakeMaterials.assign(ctx.active->remeshedQuads().size(), 0);
            stage.faceMaterialIds = &syntheticBakeMaterials;
        }
        if (!ctx.materialNames.empty())
            stage.materialNames = &ctx.materialNames;
        if (ctx.haveRemeshedGroups) {
            stage.faceGroupIds = ctx.remeshedGroups;
            stage.groupNames = &ctx.faceGroupNames;
        }
        if (!ctx.bake.textures.empty())
            stage.bakedTextures = &ctx.bake.textures;
        stage.uvMode = ctx.writerMode;
        std::string glbUvMode = "none";
        size_t glbUvCorners = 0;
        const LodInput lodInput = makeLodInput(ctx);
        const int glbExit = writeRemeshedGlb(ctx.options, targetScene, ctx.glbInput, stage,
            ctx.glbPath, &glbUvMode, &glbUvCorners,
            ctx.options.lodRatios.empty() ? nullptr : &lodInput, &ctx.bake.stats);
        if (0 != glbExit)
            return glbExit;
        if (targetScene != &ctx.gltfScene) {
            ctx.gltfScene.binBytesRaw = targetScene->binBytesRaw;
            ctx.gltfScene.binBytesFinal = targetScene->binBytesFinal;
        }
        if (!ctx.writeObjFile) {
            ctx.uvMode = glbUvMode;
            ctx.uvCorners = glbUvCorners;
        }
    }

    if (!ctx.writeGlbFile && !ctx.options.lodRatios.empty())
        emitWarning(ctx.options, "lods_requires_glb",
            "--lods writes .glb files only: this run has no GLB output, so no LOD chain was produced",
            0, "add --output-format glb (or both), or point --output at a .glb");
    return std::nullopt;
}

// ------------------------------------------------------------ the sidecar files
// #106 sidecars: the skin sidecar, the collision bodies and the crease set.  All
// three are output-only (nothing reads them back), so they are named from the
// output path like every other sidecar this tool writes.
std::optional<int> writeSidecarsStage(RunContext& ctx)
{
    std::string error;
    if (!ctx.options.exportSkinPath.empty()) {
        if (!ctx.haveSkinOutput) {
            emitWarning(ctx.options, "skin_sidecar_without_transfer",
                "--export-skin was asked for but no skin was transferred: the input is not a rigged .glb, "
                "or the transfer failed, so no sidecar was written",
                0, "supply a rigged .glb input (or a --skin-map) and keep transfer enabled");
        } else if (!writeSkinSidecar(ctx.options.exportSkinPath, *ctx.skinJoints, *ctx.skinWeights,
                       ctx.active->remeshedVertexJoints2(), ctx.active->remeshedVertexWeights2(), &error)) {
            if (ctx.options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
    }

    if (!ctx.collision.proxies.empty()) {
        ctx.collisionPath = collisionSidecarPath(ctx.options.output);
        std::string namePrefix;
        if (ctx.glbInput) {
            std::string nodeName;
            std::string meshName;
            gltfTargetNames(ctx.gltfScene, ctx.gltfScene.selected, &nodeName, &meshName);
            namePrefix = !meshName.empty() ? meshName : (!nodeName.empty() ? nodeName : std::string("mesh"));
        } else {
            namePrefix = std::filesystem::path(ctx.options.output).stem().string();
        }
        // Unreal's importer keys on the name shape, so a name with spaces or slashes
        // would produce a UCX_ body it silently ignores.
        for (char& c : namePrefix) {
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_')
                c = '_';
        }
        if (!writeCollisionSidecar(ctx.collisionPath, ctx.collision, namePrefix, &error)) {
            if (ctx.options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
    }

    ctx.subdFit = &ctx.active->subdLimitFitStats();
    if (ctx.subdFit->applied) {
        ctx.creasePath = creaseSidecarPath(ctx.options.output);
        const std::vector<AutoRemesher::SubdCreaseEdge> creaseEdges = AutoRemesher::collectSubdCreaseEdges(
            ctx.active->remeshedVertices(), ctx.active->remeshedQuads(), ctx.options.featureDegrees);
        if (!writeCreaseSidecar(ctx.creasePath, creaseEdges, &error)) {
            if (ctx.options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
    }
    return std::nullopt;
}

// --------------------------------------------------------------- the read-back
// Re-read what was actually written.  The topology block describes the mesh in
// memory, and a caller comparing it against its own measurement of the file is
// entitled to know the two agree: they did not, once - duplicate faces in the
// file turned boundary edges into three-face edges, which is exactly what an
// outside tool reports as non-manifold.
void measureExportedStage(RunContext& ctx)
{
    std::string readError;
    const bool readBack = ctx.writeObjFile
        ? loadObjPolygons(ctx.objPath, &ctx.writtenVertices, &ctx.writtenFaces, &ctx.writtenFaceUvs, &readError)
        : readGlbMeshPolygons(ctx.glbPath, &ctx.writtenVertices, &ctx.writtenFaces, &ctx.writtenFaceUvs, &readError);
    if (readBack) {
        ctx.exportedStats = AutoRemesher::analyzeTopology(ctx.writtenVertices, ctx.writtenFaces);
        ctx.haveExported = true;
    } else {
        emitWarning(ctx.options, "output_reload_failed", readError, 0);
    }
}

// ----------------------------------------------------------------- the UV block
// Measured from the file, not from the core's arrays: the four UV modes write
// four different channels, and "is what I wrote bakeable" is a question about
// the file.  Reading the vt indices back resolves per-corner and per-vertex
// channels the same way a baker resolves them.
void measureUvStage(RunContext& ctx)
{
    ctx.quality = ctx.active->qualityStats();

    if (ctx.options.writeUvs && ctx.uvMode != "none" && ctx.haveExported) {
        const std::vector<int>& writtenMaterials = ctx.active->remeshedFaceMaterialIds();
        const std::vector<int>* materialChannel = (ctx.options.uvPackByMaterial
                                                      && writtenMaterials.size() == ctx.writtenFaces.size())
            ? &writtenMaterials
            : nullptr;
        // Everything in this block is measured on the written arrays, chartCount
        // included; the packer's own count stays in packed_charts.
        ctx.uvStats = AutoRemesher::collectUvStats(ctx.writtenVertices, ctx.writtenFaces, ctx.writtenFaceUvs,
            std::vector<int>(), materialChannel);
        // R17-b: the seam split needs the *input* surface, which the UV measurement
        // does not have - it only sees the exported file.  Measured on the same
        // written arrays so the numbers describe the file, not the pipeline's copy,
        // and against the same reference the crease block uses.
        if (!ctx.vertices.empty() && !ctx.triangles.empty()) {
            const AutoRemesher::SeamRegionStats regions = AutoRemesher::collectSeamRegions(
                ctx.writtenVertices, ctx.writtenFaces, ctx.writtenFaceUvs, ctx.vertices, ctx.triangles, 30.0);
            if (regions.have) {
                ctx.uvStats.haveSeamRegion = true;
                ctx.uvStats.featureFaces = regions.featureFaces;
                ctx.uvStats.smoothFaces = regions.smoothFaces;
                ctx.uvStats.featureFacePct = regions.featureFacePct;
                ctx.uvStats.seamsFeature = regions.seamsFeature;
                ctx.uvStats.seamsSmooth = regions.seamsSmooth;
                ctx.uvStats.seamsMixed = regions.seamsMixed;
                ctx.uvStats.seamsPer1kFeature = regions.seamsPer1kFeature;
                ctx.uvStats.seamsPer1kSmooth = regions.seamsPer1kSmooth;
                ctx.uvStats.seamFeatureRatioChartOnly = regions.seamFeatureRatio;
            }
        }
        ctx.haveUvStats = true;
    }
    reportUvHealth(ctx.options, ctx.haveUvStats, ctx.uvStats, uvPackItemsName(ctx.options),
        &ctx.suggestions, ctx.active->uvPackResult());
}

// ------------------------------------------------------------ the health checks
void reportHealthStage(RunContext& ctx)
{
    if (ctx.options.verbose) {
        if (ctx.options.json) {
            emitLine(phaseReportJson(ctx.active->phaseReport()));
        } else {
            for (const auto& line : ctx.active->phaseReport())
                fprintf(stderr, "%s\n", line.c_str());
        }
    }

    reportDiagnosticsHealth(ctx.options, ctx.active->diagnostics());
    // Two losses the pipeline absorbs without failing, and neither of them showed up
    // anywhere before: an island the parameterizer gave up on (no UV field means no
    // quads, so its surface is simply absent from the output) and a chart partition
    // that had to be inferred (the chart ids are dropped for the whole run, so the UV
    // layout is one flat chart).  Both are counted in the pipeline and are named here,
    // where every other run-level warning is raised.
    {
        const AutoRemesher::DiagnosticsStats& diagnostics = ctx.active->diagnostics();
        if (diagnostics.islandsParameterizeFailed > 0) {
            std::ostringstream message;
            message << diagnostics.islandsParameterizeFailed
                    << " island(s) produced no mesh: parameterization failed before extraction, "
                       "so the output is missing their surface.  This is not an extraction "
                       "refusal - the log line names the island and the failure";
            emitWarning(ctx.options, "island_parameterize_failed", message.str(),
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
            emitWarning(ctx.options, "chart_partition_dropped", message.str(),
                (long long)diagnostics.chartsInferred,
                "run with --log-level 2 to see which island lost the transfer, or pass "
                "--uv-pack-items face to pack per face instead of per chart");
        }
    }
    reportTargetHealth(ctx.options, ctx.options.targetQuads, ctx.quads, ctx.active->holeStats(), &ctx.suggestions);
    reportBudgetOvershoot(ctx.options, ctx.options.targetQuads, ctx.active->outputStats().faces, &ctx.suggestions);
}

// "The solve could not reach the target" and "the solve assumed the wrong yield"
// are different failures with different fixes, and one count-missed warning
// cannot tell them apart.  The budget loop converges on its prediction to within
// about 1% (measured across 500..8000 quads), so a count that is still off points
// at the calibration; naming both numbers turns "why is 2000 coming out as 2118"
// into a warning.
void reportBudgetStage(RunContext& ctx)
{
    const AutoRemesher::BudgetSummary& budget = ctx.active->budgetSummary();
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
        emitWarning(ctx.options, "cover_attempts_capped", message.str(),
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
            emitWarning(ctx.options, "budget_calibration_stale", message.str(),
                (long long)std::llround(ratio * 1000.0),
                "library callers can pass the measured value back through "
                "AutoRemesher::setBudgetCalibration; a batch runner can carry "
                "budgetSolve.measuredEfficiency from the previous run");
        }
    }
}

// ------------------------------------------------------------- the advice block
// Shells, ring closure, a closed input that came back open, and symmetry: every
// one of these is advice rather than a veto, so they only add suggestions and
// warning events.
void reportAdviceStage(RunContext& ctx)
{
    reportShellHealth(ctx.options, ctx.active->islandCount(), ctx.active->outputStats().components, &ctx.suggestions);
    reportRingHealth(ctx.options, ctx.active->flowStats(), ctx.active->outputStats().nonQuads, &ctx.suggestions);
    // A closed input that comes back with boundary edges is the one failure the
    // consumer cannot work around: measured at a 6k budget the residual is a
    // pinched boundary loop - a figure eight through one duplicated vertex - which
    // the loop walk skips and which no cap can close without adding a face onto an
    // edge that already has two.  Naming it is the difference between "the tool
    // left a hole" and "this is what is left and why".
    if (0 == ctx.active->inputStats().boundaryEdges && ctx.active->outputStats().boundaryEdges > 0) {
        std::ostringstream message;
        message << ctx.active->outputStats().boundaryEdges
                << " boundary edge(s) in " << ctx.active->outputStats().boundaryLoops
                << " loop(s) survived on a closed input: a loop that walks through one vertex "
                << "twice cannot be capped without giving an edge a third face, so it is "
                << "reported rather than sealed";
        emitWarning(ctx.options, "closed_input_left_open", message.str(),
            (long long)ctx.active->outputStats().boundaryEdges);
    }

    // Symmetry advice, never a veto: on a single-view reconstruction the honest
    // answer is usually "this mesh is not symmetric", and the caller decides
    // whether that matters.  A mirror that had to cut a large share of the model
    // is reported for the same reason - it is the case where the pass does damage.
    if (ctx.options.symmetryAxis > 0) {
        const AutoRemesher::SymmetryCheck& check = ctx.active->symmetryCheck();
        if (check.consideredVertices > 0 && check.matchPct < 80.0) {
            std::ostringstream message;
            message.setf(std::ios::fixed);
            message.precision(1);
            message << "only " << check.matchPct << "% of the vertices have a mirror partner within "
                    << ctx.options.symmetryTolerance * 100.0 << "% of the bbox diagonal; mirroring this "
                    << "mesh will cut real geometry";
            emitWarning(ctx.options, "symmetry_mismatch", message.str(),
                (long long)check.matchedVertices);
        }
        const size_t facesBeforeMirror = ctx.active->remeshedQuads().size();
        if (ctx.active->symmetryStats().clippedFaces > 0 && facesBeforeMirror > 0
            && ctx.active->symmetryStats().clippedFaces * 50 > facesBeforeMirror) {
            std::ostringstream message;
            message << ctx.active->symmetryStats().clippedFaces
                    << " face(s) were cut by the mirror plane (more than 2% of the mesh); "
                    << "--symmetry check measures instead, --symmetry snap moves the seam without cutting";
            emitWarning(ctx.options, "symmetry_clip_heavy", message.str(),
                (long long)ctx.active->symmetryStats().clippedFaces);
        }
    }
}

// -------------------------------------------------------------- the final event
int emitResultStage(RunContext& ctx)
{
    const AutoRemesher::SymmetryStats& symmetry = ctx.active->symmetryStats();

    return emitRunResult(ResultEmitInput {
        .argv0 = ctx.argv0,
        .options = ctx.options,
        .active = *ctx.active,
        .gltfScene = ctx.gltfScene,
        .glbInput = ctx.glbInput,
        .seconds = ctx.seconds,
        .inputTriangles = ctx.triangles.size(),
        .quads = ctx.quads,
        .nonQuads = ctx.nonQuads,
        .haveExported = ctx.haveExported,
        .exportedStats = ctx.exportedStats,
        .quality = ctx.quality,
        .uvMode = ctx.uvMode,
        .uvCorners = ctx.uvCorners,
        .haveUvStats = ctx.haveUvStats,
        .uvStats = ctx.uvStats,
        .bake = ctx.bake,
        .transferSkinning = ctx.transferSkinning,
        .haveSkinOutput = ctx.haveSkinOutput,
        .skinVertexCount = ctx.skinJoints->size(),
        .symmetry = symmetry,
        .hasNormals = !ctx.normals.empty(),
        .writeGlbFile = ctx.writeGlbFile,
        .glbPath = ctx.glbPath,
        .subdFit = *ctx.subdFit,
        .collision = ctx.collision,
        .collisionPath = ctx.collisionPath,
        .creasePath = ctx.creasePath,
        .diagnosticExport = ctx.diagnosticExport,
        .suggestions = ctx.suggestions,
        .autoSelectResult = ctx.autoSelectResult,
        .normStats = ctx.normStats,
        .weldStats = ctx.weldedInput ? &ctx.weldStats : nullptr,
        .generatedFaceGroupCount = ctx.generatedFaceGroups.empty() ? ctx.glbUvChartGroupCount : ctx.faceGroupNames.size(),
    });
}

} // namespace cli
