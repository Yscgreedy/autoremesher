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
#include <AutoRemesher/TangentSpace>
#include <AutoRemesher/TextureBaker>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <core/base/environment.h>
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
#include <map>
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

#include "cli_gltf_scene.h"
#include "cli_gltf_textures.h"
#include "cli_image_io.h"
#include "cli_internal.h"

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
    const bool glbInput = isGltfPath(options.input);
    // The writer emits a GLB container, never a .gltf document, so a .gltf
    // --output would otherwise be overwritten with OBJ text.  Say it here
    // instead of letting the extension lie about the bytes.
    if (options.output.size() >= 5) {
        std::string outputTail = options.output.substr(options.output.size() - 5);
        std::transform(outputTail.begin(), outputTail.end(), outputTail.begin(), ::tolower);
        if (outputTail == ".gltf") {
            const std::string message = "the writer emits GLB only; use --output out.glb instead of out.gltf";
            if (options.json)
                emitLine(errorEvent(message));
            if (!options.quiet)
                fprintf(stderr, "error: %s\n", message.c_str());
            return 1;
        }
    }
    GltfScene gltfScene;
    // A .glb output path IS the GLB; --output-format glb/both also carry one.
    // Skin transfer is only worth its grid build when the output can hold the
    // weights, so this decides the default policy before the remesh starts.
    const auto hasGlbExtension = [](const std::string& path) {
        if (path.size() < 4)
            return false;
        std::string tail = path.substr(path.size() - 4);
        std::transform(tail.begin(), tail.end(), tail.begin(), ::tolower);
        return tail == ".glb";
    };
    // The output can receive a skin only when it is a GLB that also has a skin
    // block to index; the scene decides the second half, so the predicate is
    // completed after the input is loaded (see skinCarrier below).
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
    // Original OBJ UVs and mtllib reference: kept for the bake stage and for the
    // --check-only report; the remesher itself does not consume them.
    std::vector<std::vector<AutoRemesher::Vector2>> objFaceUvs;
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
                   &objFaceUvs, &objMtlLib)) {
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

    AutoRemesher::UsageIntent usageIntent = AutoRemesher::UsageIntent::Default;
    if (options.intent == "static-detail")
        usageIntent = AutoRemesher::UsageIntent::StaticDetail;
    else if (options.intent == "rigged-deform")
        usageIntent = AutoRemesher::UsageIntent::RiggedDeform;
    else if (options.intent == "cloth-sim")
        usageIntent = AutoRemesher::UsageIntent::ClothSim;

    if (!options.quiet) {
        fprintf(stderr, "AutoRemesher %s\n", AR_VERSION);
        fprintf(stderr, "  input: %s (%zu vertices, %zu triangles)\n",
            displayPath(options.input).c_str(), vertices.size(), triangles.size());
        fprintf(stderr, "  output: %s\n", displayPath(options.output).c_str());
        fprintf(stderr, "  target quads: %zu, preset: %s%s\n", options.targetQuads,
            options.preset.c_str(), options.exactTargetQuads ? ", exact target" : "");
    }
    if (options.json) {
        char buffer[1024];
        snprintf(buffer, sizeof(buffer),
            "{\"type\":\"start\",\"version\":\"%s\",\"input\":\"%s\",\"output\":\"%s\","
            "\"targetQuads\":%zu,\"vertices\":%zu,\"triangles\":%zu,\"preset\":\"%s\","
            "\"exactTargetQuads\":%s}",
            AR_VERSION, jsonEscape(displayPath(options.input)).c_str(),
            jsonEscape(displayPath(options.output)).c_str(), options.targetQuads,
            vertices.size(), triangles.size(), jsonEscape(options.preset).c_str(),
            options.exactTargetQuads ? "true" : "false");
        emitLine(buffer);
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
    // This has to be read after the scene is loaded: gltfScene.skinIndex is -1
    // until loadGlbScene() has run.
    const bool skinCarrier = glbOutput && gltfScene.skinIndex >= 0;
    // A skin can come from a rigged .glb or from --skin-map (OBJ included);
    // what decides is whether the weights are usable and whether the output can
    // carry them.  Gating on glbInput made "OBJ + --skin-map + --export-skin"
    // silently transfer nothing.
    const bool transferSkinning = options.transferSkinning && skinningData.valid(vertices.size())
        && (skinCarrier || !options.exportSkinPath.empty());

    AutoRemesher::CandidateParams baseParams;
    baseParams.label = "base";
    baseParams.sharpEdgeDegrees = options.sharpEdgeDegrees;
    baseParams.adaptivity = options.adaptivity;
    baseParams.anisotropy = options.anisotropy;
    baseParams.smoothNormalDegrees = options.smoothNormalDegrees;
    baseParams.edgeScaling = options.edgeScaling;

    const auto configureRemesher = [&](AutoRemesher::AutoRemesher* target,
                                       const AutoRemesher::CandidateParams& params,
                                       bool forSearch) {
        target->setTargetTriangleCount(options.targetQuads * 2);
        target->setScaling(params.edgeScaling);
        target->setGradientAdaptivity(params.adaptivity);
        target->setAnisotropy(params.anisotropy);
        target->setSharpEdgeDegrees(params.sharpEdgeDegrees);
        target->setSmoothNormalDegrees(params.smoothNormalDegrees);
        if (!vertexDensityWeights.empty())
            target->setVertexDensityWeights(vertexDensityWeights);
        if (materialBoundariesActive)
            target->setFaceMaterialIds(faceMaterialIds);
        if (!faceMaterialIds.empty() && faceMaterialIds.size() == triangles.size())
            target->setSkinningFaceMaterials(faceMaterialIds);
        target->setTransferSkinning(transferSkinning);
        target->setUsageIntent(usageIntent);
        if (skinningData.valid(vertices.size()))
            target->setSkinningData(skinningData);
        target->setExactTargetQuads(options.exactTargetQuads);
        target->setRelativePositionTolerance(options.relativeTolerance);
        target->setIslandAreaFraction(options.keepIslandFraction);
        target->setWeldPatches(options.weldPatches);
        // Only when the command line named them: the pipeline owns the default, so
        // an absent flag must not restate it (and a table edit cannot move it).
        if (options.gradedHolesSet)
            target->setGradedHoleFilling(options.gradedHoles);
        target->setProjectedHoleCaps(options.projectedCaps);
        if (options.sealClosedInputHolesSet)
            target->setSealClosedInputHoles(options.sealClosedInputHoles);
        target->setCleanDegenerate(options.cleanDegenerate);
        target->setLocalRemesh(options.localRemesh);
        target->setMaximumAspect(options.maxAspect);
        target->setCoverAttempts(options.coverAttempts);
        target->setCurlMode(options.curlMode);
        // Only when the caller stated it: the default 1.0 already is the library
        // default, and passing it unconditionally would relabel every run's
        // calibration as "caller" and turn the stale-calibration diagnostic into a
        // comparison of a number with itself.
        if (options.assumeYieldSet)
            target->setBudgetCalibration(AutoRemesher::BudgetCalibration(options.assumeYield));
        target->setExportUvs(forSearch ? false : options.writeUvs);
        target->setUvPacking(!forSearch && options.uvPacking && options.uvMode != "vertex");
        target->setUvPackItemFaces(options.uvPackItemFaces);
        if (options.uvMarginSet) {
            const double margin = options.uvMargin > 0.0 ? -20.0 * options.uvMargin : options.uvMargin;
            target->setUvPackMargin(margin);
        }
        // Passed as asked: the core already reads 0 and 1 as "the first layout stands",
        // so rewriting 0 to 1 only made effective_params echo a number the caller did
        // not send.
        target->setUvPackByMaterial(options.uvPackByMaterial);
        target->setUvRelaxIterations(options.uvRelax);
        target->setUvPaddingPixels(options.uvPaddingPx);
        target->setBakeResolution(options.bakeResolution);
        target->setUvPackRepairAttempts(options.uvPackRepairs);
        target->setUvSplitSelfOverlap(options.uvSplitSelfOverlap);
        target->setUvOverlapTarget(options.uvOverlapTarget);
        target->setMeasureDeviation(!forSearch && options.measureDeviation);
        target->setTwistRelaxIterations(forSearch ? 0 : options.twistRelax);
        target->setTwistRelaxStrength(options.twistRelaxStrength);
        target->setMeasureFlow(forSearch ? true : options.measureFlow);
        target->setFeatureDegrees(options.featureDegrees);
        target->setSymmetryAxis(forSearch ? 0 : options.symmetryAxis);
        if (!forSearch && options.symmetryPlaneSet)
            target->setSymmetryPlane(options.symmetryPlane);
        target->setSymmetryTolerance(options.symmetryTolerance);
        target->setSymmetryMode(options.symmetryMode == "check" ? 1 : (options.symmetryMode == "snap" ? 2 : 0));
        target->setSymmetryKeepPositive(options.symmetryKeepPositive);
        target->setReportEnabled(!forSearch && !options.quiet && !options.verbose);
        // A cancel is consumed inside the progress callback, so every run installs
        // a handler: the signal handler only sets the flag (main.cpp:78) and a run
        // without a callback - an --auto-select search instance, or a plain run
        // without --json/--progress - used to catch SIGINT and then ignore it.
        // The reporting branch is unchanged; the other handler writes nothing.
        if (!forSearch && (options.json || options.progress))
            target->setProgressHandler(reportProgress);
        else
            target->setProgressHandler(reportCancelOnly);
        target->setTag(&sink);
    };

    AutoRemesher::AutoRemesher remesher(vertices, triangles);
    configureRemesher(&remesher, baseParams, false);
    if (options.uvMode == "seam") {
        // The cut is gone (see above), so say what the mode now means instead of
        // letting a caller believe it asked for a per-vertex channel.
        if (options.json) {
            std::ostringstream line;
            line << "{\"type\":\"warning\",\"code\":\"uv_mode_seam_is_corner\",\"value\":0"
                 << ",\"message\":\"seam no longer cuts the mesh: it writes the packed per-corner\""
                 << "\" layout of --uv-mode corner, so the topology, shells and boundary edges\""
                 << "\" are the same as corner\"}";
            emitLine(line.str());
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
        std::ostringstream event;
        event << "{\"type\":\"input\",\"topology\":" << topologyJson(remesher.inputStats()) << "}";
        emitLine(event.str());
    }

    if (options.checkOnly) {
        // Analyse and stop.  Everything below costs seconds to minutes, and a batch
        // runner asks "is this file worth remeshing, and with which flags" twenty
        // times before it asks for one remesh.  Nothing is written: the point of
        // the mode is that it cannot leave a half-described artifact behind.
        const GeometryExtent extent = measureGeometry(vertices, triangles);
        const UnitGuess unit = resolveUnit(options.unitHint, extent.diagonal);
        const AutoRemesher::TopologyStats& inputStats = remesher.inputStats();
        const Advisory advice = buildAdvisory(vertices, triangles, inputStats);
        const bool volumeClosed = 0 == inputStats.boundaryEdges;
        // Symmetry, measured here rather than discovered after a full remesh.  A
        // mirror on a mesh with no mirror partner cuts real geometry, so the number
        // that decides it has to arrive before the run that would act on it - and
        // reading it off the finished mesh costs the 14 s this mode exists to avoid.
        // All three axes are measured unless the caller named one, because "which
        // axis is the symmetric one" is the other half of the question.
        const double symmetryTolerance = options.symmetryTolerance
            * (extent.diagonal > 0.0 ? extent.diagonal : 1.0);
        struct AxisSymmetry {
            int axis = 0;
            AutoRemesher::SymmetryCheck check;
        };
        std::vector<AxisSymmetry> axisSymmetries;
        {
            const int firstAxis = options.symmetryAxis > 0 ? options.symmetryAxis : 1;
            const int lastAxis = options.symmetryAxis > 0 ? options.symmetryAxis : 3;
            for (int axis = firstAxis; axis <= lastAxis; ++axis) {
                AxisSymmetry entry;
                entry.axis = axis;
                // An explicitly named plane is measured against that plane; otherwise
                // the median of the coordinates is the estimate, which is what the
                // full run would use for the same mesh.
                entry.check = AutoRemesher::evaluateSymmetry(vertices, triangles, axis,
                    options.symmetryPlane, !options.symmetryPlaneSet, symmetryTolerance);
                axisSymmetries.push_back(entry);
            }
        }
        const AxisSymmetry* bestSymmetry = nullptr;
        for (const auto& entry : axisSymmetries) {
            if (entry.check.consideredVertices > 0
                && (nullptr == bestSymmetry
                    || entry.check.matchPct > bestSymmetry->check.matchPct))
                bestSymmetry = &entry;
        }
        // What the measurement licenses: mirror-half only pays off on a mesh that is
        // nearly symmetric, snap is the repair for a seam that is close, and below
        // half the vertices matching, every mode is a way to lose geometry.
        const char* symmetryVerdict = "off";
        if (nullptr != bestSymmetry) {
            if (bestSymmetry->check.matchPct >= 80.0)
                symmetryVerdict = "mirror-half";
            else if (bestSymmetry->check.matchPct >= 50.0)
                symmetryVerdict = "snap";
        }
        // The two OBJ group channels are input structure, not something the
        // remesher preserves, so the useful thing --check-only can do is say what
        // the file carries and whether the material channel is being honoured.
        const bool hasMaterialGroups = materialGroupCount > 0;
        if (hasMaterialGroups && !options.materialBoundaries && !glbInput) {
            std::ostringstream message;
            message << "the input carries " << materialGroupCount
                    << " usemtl material group(s), but --material-boundaries is off: the "
                       "cross field, quad loops and UV seams will not follow them";
            emitWarning(options, "material_groups_ignored", message.str(),
                (long long)materialGroupCount,
                "add --material-boundaries to lock the flow and the seams to the material borders");
        }
        if (options.json) {
            std::ostringstream payload;
            payload.setf(std::ios::fixed);
            payload << "{\"type\":\"result\",\"checkOnly\":true,\"output\":null"
                    << ",\"seconds\":" << std::setprecision(3) << analysisSeconds
                    << ",\"topology\":{\"input\":" << topologyJson(inputStats) << "}"
                    << ",\"vertices\":" << vertices.size()
                    << ",\"triangles\":" << triangles.size()
                    << ",\"area\":" << std::setprecision(9) << extent.area
                    << ",\"volume\":" << std::setprecision(9) << (volumeClosed ? extent.volume : 0.0)
                    << ",\"volume_closed\":" << (volumeClosed ? "true" : "false")
                    << ",\"bbox\":{\"min\":[" << extent.minimum.x() << "," << extent.minimum.y() << "," << extent.minimum.z() << "]"
                    << ",\"max\":[" << extent.maximum.x() << "," << extent.maximum.y() << "," << extent.maximum.z() << "]"
                    << ",\"diagonal\":" << extent.diagonal << "}"
                    << ",\"unit_guess\":\"" << unit.name << "\""
                    << ",\"unit_scale_to_mm\":" << unit.scaleToMm
                    << ",\"boundary_loops\":" << inputStats.boundaryLoops
                    << ",\"boundary_edges\":" << inputStats.boundaryEdges
                    << ",\"degenerate_edges\":" << extent.degenerateEdges
                    << ",\"shell_count\":" << inputStats.components
                    // What the OBJ carried, per channel: usemtl materials and g/o
                    // groups are separate namespaces and both are reported here.
                    << ",\"groups\":{\"material\":" << materialGroupCount
                    << ",\"objects\":" << objectGroupCount
                    << ",\"material_boundaries\":"
                    << (materialBoundariesActive ? "true" : "false") << "}"
                    // What the OBJ/GLB carried as texture coordinates: the bake
                    // stage needs a complete corner channel, and half a channel is
                    // reported as zero rather than silently mixed with zeros.
                    << ",\"uvs\":{\"corners\":"
                    << (glbInput ? gltfScene.faceUvs.size() * 3 : objFaceUvs.size() * 3)
                    << ",\"mtllib\":\"" << jsonEscape(objMtlLib) << "\"}"
                    << ",\"advice\":{\"preset\":\"" << advice.preset << "\""
                    << ",\"weld_patches\":" << (advice.weldPatches ? "true" : "false")
                    << ",\"projected_caps\":" << (advice.projectedCaps ? "true" : "false")
                    << ",\"expect_holes\":" << (advice.expectHoles ? "true" : "false")
                    << ",\"sharp_edge_share\":" << std::setprecision(4) << advice.sharpEdgeShare
                    << ",\"longest_boundary_loop\":" << advice.longestBoundaryLoop
                    << ",\"reason\":\"" << jsonEscape(advice.reason) << "\"}"
                    << ",\"symmetry\":{\"tolerance\":" << std::setprecision(9) << symmetryTolerance
                    << ",\"auto_axis\":" << (options.symmetryAxis > 0 ? "false" : "true")
                    << ",\"verdict\":\"" << symmetryVerdict << "\""
                    << ",\"axes\":[";
            for (size_t i = 0; i < axisSymmetries.size(); ++i) {
                const AutoRemesher::SymmetryCheck& check = axisSymmetries[i].check;
                if (i > 0)
                    payload << ",";
                payload << "{\"axis\":\"" << symmetryAxisName(axisSymmetries[i].axis) << "\""
                        << ",\"plane\":" << std::setprecision(6) << check.plane
                        << ",\"match_pct\":" << std::setprecision(3) << check.matchPct
                        << ",\"matched\":" << check.matchedVertices
                        << ",\"considered\":" << check.consideredVertices
                        << ",\"max_deviation\":" << std::setprecision(9) << check.maxDeviation
                        << ",\"mean_deviation\":" << check.meanDeviation << "}";
            }
            payload << "]}"
                    << ",\"runConfig\":" << runConfigJson(0)
                    << ",\"effective_params\":" << effectiveParamsJson(options)
                    << "}";
            emitLine(payload.str());
        } else if (!options.quiet) {
            printf("check: %s\n", displayPath(options.input).c_str());
            printf("  %.3f s, %zu vertices, %zu triangles, %.4g %s^2 area, %.4g %s^3 volume%s\n",
                analysisSeconds, vertices.size(), triangles.size(), extent.area, unit.name,
                volumeClosed ? extent.volume : 0.0, unit.name, volumeClosed ? "" : " (open shell)");
            printf("  bbox: %.6g x %.6g x %.6g %s (diagonal %.6g)\n",
                extent.maximum.x() - extent.minimum.x(), extent.maximum.y() - extent.minimum.y(),
                extent.maximum.z() - extent.minimum.z(), unit.name, extent.diagonal);
            printf("  topology: %zu shell(s), %zu boundary edge(s) in %zu loop(s), %zu degenerate edge(s)\n",
                inputStats.components, inputStats.boundaryEdges, inputStats.boundaryLoops,
                extent.degenerateEdges);
            printf("  groups: %zu usemtl material group(s), %zu g/o group(s)%s\n",
                materialGroupCount, objectGroupCount,
                (hasMaterialGroups && !materialBoundariesActive)
                    ? " (materials are not driving boundaries; add --material-boundaries)"
                    : "");
            const size_t uvCorners = glbInput ? gltfScene.faceUvs.size() * 3 : objFaceUvs.size() * 3;
            printf("  uvs: %zu corner(s)%s%s%s\n", uvCorners,
                objMtlLib.empty() ? "" : ", mtllib ", objMtlLib.c_str(),
                uvCorners == 0 ? " (no vt channel; a bake would need one)" : "");
            printf("  advice: preset %s%s%s; %s\n", advice.preset.c_str(),
                advice.weldPatches ? ", weld-patches" : "", advice.projectedCaps ? ", projected-caps" : "",
                advice.reason.c_str());
            if (nullptr != bestSymmetry) {
                // The tolerance is printed as the fraction it is: it is the one
                // number a caller reuses across models, and a raw distance would
                // change meaning with the model's unit.
                printf("  symmetry: best axis %s, %.1f%% of the vertices have a mirror partner "
                       "within %.3g of the bbox diagonal -> %s\n",
                    symmetryAxisName(bestSymmetry->axis), bestSymmetry->check.matchPct,
                    options.symmetryTolerance,
                    strcmp(symmetryVerdict, "off") == 0 ? "leave it off"
                                                        : (strcmp(symmetryVerdict, "snap") == 0
                                                                  ? "snap the seam only"
                                                                  : "mirror-half is safe"));
            }
        }
        return 0;
    }

    // One scheduler for the whole run: this is how --threads is pinned.
#if defined(AR_TBB_LEGACY_INIT)
    std::unique_ptr<tbb::task_scheduler_init> scheduler;
    if (options.threads > 0)
        scheduler.reset(new tbb::task_scheduler_init(options.threads));
#else
    std::unique_ptr<tbb::global_control> parallelism;
    if (options.threads > 0) {
        parallelism.reset(new tbb::global_control(tbb::global_control::max_allowed_parallelism,
            static_cast<size_t>(options.threads)));
    }
#endif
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
    // A normal bake has to use the same vertex normals the writer exports, so
    // they are computed whenever either the file or the bake needs them.
    if (options.writeNormals || (options.bakeTextures && options.bakeNormal))
        normals = computeVertexNormals(active->remeshedVertices(), active->remeshedQuads());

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
        if (options.outputFormat == "both") {
            const size_t dot = options.output.find_last_of('.');
            objPath = options.output.substr(0, dot) + ".obj";
        } else {
            objPath.clear();
        }
    } else {
        const size_t dot = options.output.find_last_of('.');
        const size_t slash = options.output.find_last_of("/\\");
        std::string stem = options.output;
        if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
            stem = options.output.substr(0, dot);
        glbPath = stem + ".glb";
    }
    const bool writeObjFile = !outputIsGlb || options.outputFormat == "both";
    const bool writeGlbFile = outputIsGlb || options.outputFormat == "glb" || options.outputFormat == "both";

    const std::vector<int>& remeshedMaterials = active->remeshedFaceMaterialIds();
    const bool haveRemeshedMaterials = materialBoundariesActive
        && remeshedMaterials.size() == active->remeshedQuads().size();

    // glTF wants a TANGENT on a normal-mapped mesh, and the frame at a UV seam
    // belongs to the corner, not the vertex.  Computed from the same arrays the
    // OBJ writer emits, so the two outputs agree.
    std::vector<std::vector<std::array<double, 4>>> faceTangents;
    if (writeGlbFile && !faceUvs.empty() && !normals.empty()) {
        const auto cornerTangents = AutoRemesher::TangentSpace::computeFaceCorners(
            active->remeshedVertices(), active->remeshedQuads(), faceUvs, vertexUvs, normals);
        if (cornerTangents.size() == active->remeshedQuads().size()) {
            faceTangents.resize(cornerTangents.size());
            for (size_t faceIndex = 0; faceIndex < cornerTangents.size(); ++faceIndex) {
                faceTangents[faceIndex].resize(cornerTangents[faceIndex].size());
                for (size_t corner = 0; corner < cornerTangents[faceIndex].size(); ++corner) {
                    faceTangents[faceIndex][corner] = { { cornerTangents[faceIndex][corner].direction.x(),
                        cornerTangents[faceIndex][corner].direction.y(),
                        cornerTangents[faceIndex][corner].direction.z(),
                        cornerTangents[faceIndex][corner].handedness } };
                }
            }
        }
    }

    std::vector<GltfMeshOutput::BakedTexture> bakedTextures;
    std::string objStem;
    std::string objDirectory;
    std::string mtlName;
    std::map<int, std::string> materialBaseFiles;
    std::map<int, std::string> materialNormalFiles;
    if (writeObjFile) {
        const size_t dot = objPath.find_last_of('.');
        objStem = (dot == std::string::npos) ? objPath : objPath.substr(0, dot);
        const size_t slash = objStem.find_last_of("/\\");
        objDirectory = (slash == std::string::npos) ? std::string() : objStem.substr(0, slash + 1);
        mtlName = objStem.substr(slash == std::string::npos ? 0 : slash + 1) + ".mtl";
    }
    if (options.bakeTextures) {
        if (!glbInput || (!writeGlbFile && !writeObjFile)) {
            emitWarning(options, "bake_textures_requires_glb",
                "--bake-textures needs a textured .glb input and a .glb or .obj output; nothing was baked",
                0, "pass --output out.glb or out.obj");
        } else if (gltfScene.triangles.empty() || gltfScene.faceUvs.empty()) {
            emitWarning(options, "bake_no_source_uvs",
                "the input scene carries no high-poly UVs, so there is nothing to resample",
                0, "export the source with TEXCOORD_0 (the GLB importer reads it)");
        } else {
            std::map<int, ImageRgba> materialImages;
            std::map<int, ImageRgba> metallicRoughnessImages;
            std::map<int, ImageRgba> emissiveImages;
            std::map<int, ImageRgba> occlusionImages;
            if (!loadMaterialBaseColorImages(gltfScene, &materialImages, &error)
                || !loadMaterialTextureImages(gltfScene, "metallicRoughnessTexture",
                    &metallicRoughnessImages, &error)
                || !loadMaterialTextureImages(gltfScene, "emissiveTexture",
                    &emissiveImages, &error)
                || !loadMaterialTextureImages(gltfScene, "occlusionTexture",
                    &occlusionImages, &error)) {
                if (options.json)
                    emitLine(errorEvent(error));
                fprintf(stderr, "error: %s\n", error.c_str());
                return 3;
            }
            std::set<int> materials;
            if (haveRemeshedMaterials) {
                for (const int material : remeshedMaterials)
                    materials.insert(material);
            }
            for (const int material : materials) {
                if (material < 0)
                    continue;
                const auto found = materialImages.find(material);
                if (found == materialImages.end() && !materialImages.empty()) {
                    // Mixed scene: this slot has no baseColorTexture of its own.
                    // Resampling a sibling's image onto it would multiply its
                    // baseColorFactor by another material's colours, so the slot
                    // keeps its factor and gets no baked map.
                    continue;
                }
                ImageRgba source;
                if (found != materialImages.end()) {
                    source = found->second;
                } else {
                    // A scene with no baseColorTexture anywhere keeps the
                    // historical white bake: white multiplied by any factor is
                    // that factor, so the material is unchanged.
                    source.width = 1;
                    source.height = 1;
                    source.pixels = { 255, 255, 255, 255 };
                }
                AutoRemesher::BakeImage sourceBake;
                sourceBake.width = static_cast<size_t>(source.width);
                sourceBake.height = static_cast<size_t>(source.height);
                sourceBake.pixels = source.pixels;
                AutoRemesher::TextureBakeOptions bakeOptions;
                bakeOptions.resolution = options.bakeResolution;
                AutoRemesher::TextureBakeStats bakeStats;
                AutoRemesher::BakeImage baked = AutoRemesher::TextureBaker::bakeBaseColor(
                    active->remeshedVertices(), active->remeshedQuads(), faceUvs,
                    remeshedMaterials, material,
                    gltfScene.vertices, gltfScene.triangles, gltfScene.faceUvs,
                    gltfScene.faceMaterialIds, sourceBake, bakeOptions, &bakeStats);
                if (!baked.valid()) {
                    emitWarning(options, "bake_material_failed",
                        "material " + std::to_string(material) + " produced no bakeable texels", material,
                        "check that the material has a UV layout and source triangles");
                    continue;
                }
                ImageRgba encodedImage;
                encodedImage.width = static_cast<int>(baked.width);
                encodedImage.height = static_cast<int>(baked.height);
                encodedImage.pixels = std::move(baked.pixels);
                // The baker works bottom-left; PNG/glTF store the first row at the top.
                flipImageVertically(&encodedImage);
                std::vector<uint8_t> png;
                if (!encodePngRgba(encodedImage, &png, &error)) {
                    if (options.json)
                        emitLine(errorEvent(error));
                    fprintf(stderr, "error: %s\n", error.c_str());
                    return 3;
                }
                GltfMeshOutput::BakedTexture texture;
                texture.material = material;
                texture.width = encodedImage.width;
                texture.height = encodedImage.height;
                texture.png = std::move(png);
                if (writeObjFile) {
                    const std::string path = objStem + "_mat" + std::to_string(material) + "_basecolor.png";
                    if (!writeImageFile(path, texture.png, &error)) {
                        if (options.json)
                            emitLine(errorEvent(error));
                        fprintf(stderr, "error: %s\n", error.c_str());
                        return 3;
                    }
                    materialBaseFiles[material] = path.substr(objDirectory.size());
                }
                bakedTextures.push_back(std::move(texture));

                if (options.bakeNormal) {
                    AutoRemesher::TextureBakeStats normalStats;
                    AutoRemesher::BakeImage normal = AutoRemesher::TextureBaker::bakeNormalMap(
                        active->remeshedVertices(), active->remeshedQuads(), faceUvs,
                        remeshedMaterials, material,
                        gltfScene.vertices, gltfScene.triangles, gltfScene.faceUvs,
                        gltfScene.faceMaterialIds, gltfScene.normals, normals, bakeOptions, &normalStats);
                    if (!normal.valid()) {
                        emitWarning(options, "bake_normal_failed",
                            "material " + std::to_string(material) + " produced no normal texels", material);
                    } else {
                        ImageRgba normalImage;
                        normalImage.width = static_cast<int>(normal.width);
                        normalImage.height = static_cast<int>(normal.height);
                        normalImage.pixels = std::move(normal.pixels);
                        flipImageVertically(&normalImage);
                        std::vector<uint8_t> normalPng;
                        if (!encodePngRgba(normalImage, &normalPng, &error)) {
                            if (options.json)
                                emitLine(errorEvent(error));
                            fprintf(stderr, "error: %s\n", error.c_str());
                            return 3;
                        }
                        GltfMeshOutput::BakedTexture normalTexture;
                        normalTexture.material = material;
                        normalTexture.width = normalImage.width;
                        normalTexture.height = normalImage.height;
                        normalTexture.channel = "normal";
                        normalTexture.png = std::move(normalPng);
                        if (writeObjFile) {
                            const std::string path = objStem + "_mat" + std::to_string(material) + "_normal.png";
                            if (!writeImageFile(path, normalTexture.png, &error)) {
                                if (options.json)
                                    emitLine(errorEvent(error));
                                fprintf(stderr, "error: %s\n", error.c_str());
                                return 3;
                            }
                            materialNormalFiles[material] = path.substr(objDirectory.size());
                        }
                        bakedTextures.push_back(std::move(normalTexture));
                    }
                }

                const auto mrImage = metallicRoughnessImages.find(material);
                if (mrImage != metallicRoughnessImages.end()) {
                    AutoRemesher::BakeImage mrSource;
                    mrSource.width = static_cast<size_t>(mrImage->second.width);
                    mrSource.height = static_cast<size_t>(mrImage->second.height);
                    mrSource.pixels = mrImage->second.pixels;
                    AutoRemesher::TextureBakeStats mrStats;
                    AutoRemesher::BakeImage mrBaked = AutoRemesher::TextureBaker::bakeBaseColor(
                        active->remeshedVertices(), active->remeshedQuads(), faceUvs,
                        remeshedMaterials, material, gltfScene.vertices, gltfScene.triangles,
                        gltfScene.faceUvs, gltfScene.faceMaterialIds, mrSource, bakeOptions, &mrStats);
                    if (mrBaked.valid()) {
                        ImageRgba mrImageOut;
                        mrImageOut.width = static_cast<int>(mrBaked.width);
                        mrImageOut.height = static_cast<int>(mrBaked.height);
                        mrImageOut.pixels = std::move(mrBaked.pixels);
                        flipImageVertically(&mrImageOut);
                        std::vector<uint8_t> mrPng;
                        if (!encodePngRgba(mrImageOut, &mrPng, &error)) {
                            if (options.json)
                                emitLine(errorEvent(error));
                            fprintf(stderr, "error: %s\n", error.c_str());
                            return 3;
                        }
                        GltfMeshOutput::BakedTexture mrTexture;
                        mrTexture.material = material;
                        mrTexture.width = mrImageOut.width;
                        mrTexture.height = mrImageOut.height;
                        mrTexture.channel = "metallicRoughness";
                        mrTexture.png = std::move(mrPng);
                        bakedTextures.push_back(std::move(mrTexture));
                    }
                }

                for (const auto& extra : { std::make_pair(&emissiveImages, "emissive"),
                         std::make_pair(&occlusionImages, "occlusion") }) {
                    const auto found = extra.first->find(material);
                    if (found == extra.first->end())
                        continue;
                    AutoRemesher::BakeImage extraSource;
                    extraSource.width = static_cast<size_t>(found->second.width);
                    extraSource.height = static_cast<size_t>(found->second.height);
                    extraSource.pixels = found->second.pixels;
                    AutoRemesher::TextureBakeStats extraStats;
                    AutoRemesher::BakeImage extraBaked = AutoRemesher::TextureBaker::bakeBaseColor(
                        active->remeshedVertices(), active->remeshedQuads(), faceUvs,
                        remeshedMaterials, material, gltfScene.vertices, gltfScene.triangles,
                        gltfScene.faceUvs, gltfScene.faceMaterialIds, extraSource, bakeOptions, &extraStats);
                    if (!extraBaked.valid())
                        continue;
                    ImageRgba extraOut;
                    extraOut.width = static_cast<int>(extraBaked.width);
                    extraOut.height = static_cast<int>(extraBaked.height);
                    extraOut.pixels = std::move(extraBaked.pixels);
                    flipImageVertically(&extraOut);
                    std::vector<uint8_t> extraPng;
                    if (!encodePngRgba(extraOut, &extraPng, &error)) {
                        if (options.json)
                            emitLine(errorEvent(error));
                        fprintf(stderr, "error: %s\n", error.c_str());
                        return 3;
                    }
                    GltfMeshOutput::BakedTexture extraTexture;
                    extraTexture.material = material;
                    extraTexture.width = extraOut.width;
                    extraTexture.height = extraOut.height;
                    extraTexture.channel = extra.second;
                    extraTexture.png = std::move(extraPng);
                    bakedTextures.push_back(std::move(extraTexture));
                }
            }
        }
    }

    if (writeObjFile && (!materialBaseFiles.empty() || !materialNormalFiles.empty())) {
        std::ofstream materialFile(objStem + ".mtl");
        if (!materialFile) {
            error = "failed to write " + objStem + ".mtl";
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
        std::set<int> materialsWithFiles;
        for (const auto& entry : materialBaseFiles)
            materialsWithFiles.insert(entry.first);
        for (const auto& entry : materialNormalFiles)
            materialsWithFiles.insert(entry.first);
        for (const int material : materialsWithFiles) {
            const std::string name = (material >= 0 && static_cast<size_t>(material) < materialNames.size())
                ? materialNames[static_cast<size_t>(material)]
                : "material_" + std::to_string(material);
            materialFile << "newmtl " << name << "\nKd 1 1 1\n";
            const auto base = materialBaseFiles.find(material);
            if (base != materialBaseFiles.end())
                materialFile << "map_Kd " << base->second << "\n";
            const auto normal = materialNormalFiles.find(material);
            if (normal != materialNormalFiles.end())
                materialFile << "map_Bump " << normal->second << "\n";
        }
    }

    if (writeObjFile) {
        if (!writeObj(objPath, active->remeshedVertices(), active->remeshedQuads(),
                vertexUvs, faceUvs, normals, writerMode, &uvMode, &uvCorners, &error,
                haveRemeshedMaterials ? &remeshedMaterials : nullptr,
                haveRemeshedMaterials ? &materialNames : nullptr,
                // The remeshed face list has no group partition (the extractor does not
                // track g/o), so the writer will only emit groups when the arrays
                // line up; passing them keeps the channel available for a caller that
                // writes the input's own face list.
                &faceGroupIds, &faceGroupNames, mtlName.empty() ? nullptr : &mtlName)) {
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
        GltfMeshOutput meshOut;
        meshOut.vertices = &active->remeshedVertices();
        meshOut.faces = &active->remeshedQuads();
        meshOut.vertexUvs = &vertexUvs;
        meshOut.faceUvs = &faceUvs;
        meshOut.normals = &normals;
        if (haveRemeshedMaterials)
            meshOut.faceMaterialIds = &remeshedMaterials;
        if (!materialNames.empty())
            meshOut.materialNames = &materialNames;
        if (haveSkinOutput) {
            meshOut.joints = &skinJoints;
            meshOut.weights = &skinWeights;
        }
        if (!faceTangents.empty())
            meshOut.faceTangents = &faceTangents;
        if (!bakedTextures.empty())
            meshOut.bakedTextures = &bakedTextures;
        meshOut.uvMode = writerMode;
        std::string glbUvMode = "none";
        size_t glbUvCorners = 0;
        if (!writeGltfScene(glbPath, targetScene, meshOut, &error, &glbUvMode, &glbUvCorners)) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
        if (!writeObjFile) {
            uvMode = glbUvMode;
            uvCorners = glbUvCorners;
        }
        // glTF requires JOINTS_0/WEIGHTS_0 on a mesh a node draws through a
        // skin.  The remeshed mesh has neither yet, so the writer detaches the
        // target node's skin (the skins[]/animations[] blocks stay intact).  Say
        // so: a silent detach reads as "the exporter lost my rig".
        if (glbInput && gltfScene.hasSkinning && !haveSkinOutput)
            emitWarning(options, "glb_skin_reference_detached",
                "the output mesh has no transferred skin weights yet, so node.skin was detached; "
                "the skins[] and animations[] blocks are preserved verbatim",
                0, "expect JOINTS_0/WEIGHTS_0 and a re-bound node in the skin-transfer milestone");
    }

    if (!options.exportSkinPath.empty()) {
        if (!haveSkinOutput) {
            emitWarning(options, "skin_sidecar_without_transfer",
                "--export-skin was asked for but no skin was transferred: the input is not a rigged .glb, "
                "or the transfer failed, so no sidecar was written",
                0, "supply a rigged .glb input (or a --skin-map) and keep transfer enabled");
        } else if (!writeSkinSidecar(options.exportSkinPath, skinJoints, skinWeights, &error)) {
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

    const double quadsError = (options.targetQuads > 0)
        ? ((double)quads - (double)options.targetQuads) / (double)options.targetQuads
        : 0.0;
    const AutoRemesher::TopologyStats& outputStats = active->outputStats();
    const AutoRemesher::HoleStats& holes = active->holeStats();
    const AutoRemesher::PatchStats& patches = active->patchStats();

    // The report prints edge lengths in model units; unit_guess says which unit the
    // file looks like it is in, and --unit-hint overrides the guess.  Only the
    // printed units move, never a threshold.
    const GeometryExtent outputExtent = measureGeometry(active->remeshedVertices(), active->remeshedQuads());
    const UnitGuess reportUnit = resolveUnit(options.unitHint, outputExtent.diagonal);

    // --report needs the payload whether or not --json was given: the file is the
    // same event, and asking for both is the normal case for a batch runner.
    const bool wantResultJson = options.json || !options.reportPath.empty();
    if (wantResultJson) {
        std::ostringstream payload;
        payload.setf(std::ios::fixed);
        payload << "{\"type\":\"result\",\"output\":\"" << jsonEscape(displayPath(options.output)) << "\""
                << ",\"seconds\":" << std::setprecision(3) << seconds
                << ",\"vertices\":" << active->remeshedVertices().size()
                << ",\"quads\":" << quads
                << ",\"nonQuads\":" << nonQuads
                << ",\"triangles\":" << triangles.size()
                << ",\"requestedQuads\":" << options.targetQuads
                << ",\"quadsError\":" << std::setprecision(4) << quadsError
                << ",\"exactTargetQuads\":" << (options.exactTargetQuads ? "true" : "false")
                << ",\"preset\":\"" << jsonEscape(options.preset) << "\""
                << ",\"islands\":" << active->islandCount()
                << ",\"coresBusy\":" << std::setprecision(2) << active->coresBusy()
                << ",\"topology\":{\"input\":" << topologyJson(active->inputStats())
                << ",\"internal\":" << topologyJson(outputStats)
                // v1 keeps "output" as an alias of "internal" for one release; the
                // pair below is what a caller should read from now on.
                << ",\"output\":" << topologyJson(outputStats)
                << ",\"exported\":" << (haveExported ? topologyJson(exportedStats) : "null")
                << ",\"same\":" << ((haveExported && topologiesAgree(outputStats, exportedStats)) ? "true" : "false")
                << "}"
                << ",\"quality\":" << qualityJson(quality)
                << ",\"aspect_clamp\":{\"threshold\":" << std::setprecision(3) << active->aspectStats().threshold
                << ",\"collapses\":" << active->aspectStats().collapses
                << ",\"faces\":" << active->aspectStats().faces
                << ",\"rejected\":" << active->aspectStats().rejected
                << ",\"too_long_remaining\":" << active->aspectStats().tooLongRemaining << "}"
                << ",\"budget\":" << budgetJson(options, quads, quadsError, outputStats, active->budgetSummary())
                << ",\"unit_guess\":\"" << reportUnit.name << "\""
                << ",\"unit_scale_to_mm\":" << reportUnit.scaleToMm
                << ",\"holes\":{\"filled\":" << holes.filled
                << ",\"ignored\":" << holes.ignored
                << ",\"facesAdded\":" << holes.facesAdded
                << ",\"sealed_closed_input\":" << holes.sealedClosedInput
                // Loops left open because they follow the input's own border (an
                // open mesh); they are in ignored too, this says why.
                << ",\"open_boundary_skipped\":" << holes.openBoundaryLoopsSkipped << "}"
                << ",\"patches\":{\"kept\":" << patches.kept
                << ",\"dropped\":" << patches.dropped
                << ",\"welded_vertices\":" << patches.weldedVertices
                << ",\"remaining_shells\":" << patches.remainingShells
                << ",\"reason\":\"" << jsonEscape(patches.reason) << "\"}"
                << ",\"uvs\":" << (uvMode != "none" ? "true" : "false")
                << ",\"uvMode\":\"" << uvMode << "\""
                << ",\"uvCorners\":" << uvCorners
                << ",\"uvStats\":" << (haveUvStats ? uvStatsJson(uvStats, uvMode, uvPackItemsName(options), active->uvPackResult(), active->remeshedQuads().size()) : "null")
                << ",\"uvByMaterial\":" << (haveUvStats ? uvMaterialStatsJson(uvStats) : "null")
                << ",\"bake\":{\"materials\":" << bakedTextures.size()
                << ",\"resolution\":" << options.bakeResolution
                << ",\"requested\":" << (options.bakeTextures ? "true" : "false") << "}"
                << ",\"skin\":{\"requested\":" << (transferSkinning ? "true" : "false")
                << ",\"applied\":" << (haveSkinOutput ? "true" : "false")
                << ",\"vertices\":" << skinJoints.size()
                << ",\"max_error\":" << std::setprecision(9) << active->skinTransferStats().maximumNormalizationError
                << ",\"fallback\":" << active->skinTransferStats().fallback
                << ",\"unmatched\":" << active->skinTransferStats().unmatched << "}"
                // The two blocks of the consumer's gate that used to need a second
                // application to answer: morph (is this a quad mesh a modeller can
                // work on) and flow (does it follow the surface).  Both are measured
                // on the arrays just written, so they describe the file.
                << ",\"morph\":" << morphJson(active->morphStats())
                << ",\"flow\":" << flowJson(active->flowStats())
                // The budget block answers the question the old report could not:
                // was the requested quad count reachable with the calibration this
                // run used, or did the solve "converge" onto a number that is not
                // the promise.  null when the run took the legacy scale path.
                << ",\"budgetSolve\":" << budgetSolveJson(active->budgetSummary())
                // Recoveries the run absorbed: non-zero means the deliverable lost
                // something the caller asked for, named here instead of leaving it to
                // a seam count in another tool.
                << ",\"diagnostics\":" << diagnosticsJson(active->diagnostics())
                << ",\"symmetry\":{\"axis\":\"" << symmetryAxisName(options.symmetryAxis) << "\""
                << ",\"mode\":\"" << jsonEscape(options.symmetryMode) << "\""
                << ",\"keep_positive\":" << (options.symmetryKeepPositive ? "true" : "false")
                << ",\"match_pct\":" << std::setprecision(3) << active->symmetryCheck().matchPct
                << ",\"max_deviation\":" << std::setprecision(9) << active->symmetryCheck().maxDeviation
                << ",\"mean_deviation\":" << active->symmetryCheck().meanDeviation
                << ",\"plane_estimate\":" << active->symmetryCheck().plane
                // Whether the plane was the caller's or the run's estimate: an
                // explicit --symmetry-plane 0 is not "unset", and the mirror must
                // not be blamed on the estimate when the caller named the plane.
                << ",\"plane_explicit\":" << (options.symmetryPlaneSet ? "true" : "false")
                << ",\"matched_vertices\":" << active->symmetryCheck().matchedVertices
                << ",\"considered_vertices\":" << active->symmetryCheck().consideredVertices
                << ",\"snapped_verts\":" << active->symmetrySnapStats().snappedVertices
                << ",\"max_snap\":" << active->symmetrySnapStats().maxSnap
                << ",\"snap_tolerance\":" << active->symmetrySnapStats().minSnap
                << ",\"seamVertices\":" << symmetry.seamVertices
                << ",\"clippedFaces\":" << symmetry.clippedFaces
                << ",\"mirroredFaces\":" << symmetry.mirroredFaces
                << ",\"verticesBefore\":" << symmetry.verticesBefore
                << ",\"verticesAfter\":" << symmetry.verticesAfter
                << ",\"plane\":" << std::setprecision(6) << symmetry.plane
                << ",\"tolerance\":" << symmetry.tolerance << "}"
                << ",\"normals\":" << (normals.empty() ? "false" : "true")
                // Only a run that actually wrote a sidecar reports one; the
                // path is computed for every run, but an OBJ-only result must keep
                // the historical empty string (the anchors gate pins it).
                << ",\"glb\":\"" << jsonEscape(writeGlbFile ? displayPath(glbPath) : std::string()) << "\""
                << ",\"deviation\":" << deviationJson(active->deviationStats())
                // What to try next, in the run's own words; the same strings ride on
                // the warning events, so a log reader sees them once, in order.
                << ",\"suggestions\":[";
        for (size_t index = 0; index < suggestions.size(); ++index) {
            if (index > 0)
                payload << ",";
            payload << "\"" << jsonEscape(suggestions[index]) << "\"";
        }
        payload << "]"
                // The identity of the binary that produced these numbers.  Same
                // version, different commit, different byte count: a report that
                // only says 1.2.0 cannot be reproduced.
                << ",\"build\":{\"version\":\"" << AR_VERSION << "\""
                << ",\"describe\":\"" << jsonEscape(AR_GIT_DESCRIBE) << "\""
                << ",\"built\":\"" << AR_BUILD_DATE << " " << AR_BUILD_TIME << "\""
                << ",\"executable_bytes\":" << executableBytes(argv[0]) << "}";
        // The handle boxes are a tree-cotree walk, so they are opt-in even though
        // the handle *counts* are already in topology.
        if (options.reportHandles)
            payload << ",\"handles\":" << handlesJson(active->remeshedVertices(), active->remeshedQuads());
        if (options.autoSelect && !autoSelectResult.scores.empty()) {
            payload << ",\"auto_select\":{\"winner\":" << autoSelectResult.winnerIndex
                    // True when the winner row was re-measured after the real
                    // post-process: with --symmetry, the search-time numbers and
                    // the delivered mesh are otherwise not comparable.
                    << ",\"scoresRefreshed\":" << (autoSelectResult.scoresRefreshed ? "true" : "false")
                    << ",\"budgetGate\":" << (autoSelectResult.budgetGate ? "true" : "false")
                    << ",\"candidates\":[";
            for (size_t ci = 0; ci < autoSelectResult.scores.size(); ++ci) {
                const auto& sc = autoSelectResult.scores[ci];
                if (ci > 0)
                    payload << ",";
                payload << "{\"id\":" << sc.index
                        << ",\"label\":\"" << jsonEscape(sc.params.label) << "\""
                        << ",\"succeeded\":" << (sc.succeeded ? "true" : "false")
                        << ",\"seconds\":" << std::setprecision(3) << sc.seconds
                        << ",\"hardPenalty\":" << std::setprecision(2) << sc.hardPenalty
                        << ",\"score\":" << std::setprecision(2) << sc.qualityScore
                        << ",\"quads\":" << sc.quads
                        << ",\"nonQuads\":" << sc.nonQuads
                        << ",\"ringClosedPct\":" << std::setprecision(2) << sc.ringClosedPct
                        << ",\"polesPct\":" << std::setprecision(2) << sc.polesPct
                        << ",\"valenceMax\":" << sc.valenceMax
                        << ",\"params\":{\"sharpEdgeDegrees\":" << std::setprecision(1) << sc.params.sharpEdgeDegrees
                        << ",\"adaptivity\":" << std::setprecision(2) << sc.params.adaptivity
                        << ",\"anisotropy\":" << std::setprecision(2) << sc.params.anisotropy << "}}";
            }
            payload << "]}";
        }
        payload << ",\"runConfig\":" << runConfigJson(active->appliedPostProcessFingerprint())
                << ",\"effective_params\":" << effectiveParamsJson(options)
                << ",\"phases\":" << phasesJson(active->phaseTimings())
                << "}";
        if (options.json)
            emitLine(payload.str());
        writeReportFile(options, payload.str());
    } else if (!options.quiet) {
        printf("result: %s\n", displayPath(options.output).c_str());
        printf("  %.3f s, %zu vertices, %zu quads, %zu non-quads (requested %zu, %+.1f%%)\n",
            seconds, active->remeshedVertices().size(), quads, nonQuads,
            options.targetQuads, quadsError * 100.0);
        if (options.autoSelect && !autoSelectResult.scores.empty()) {
            const auto& win = autoSelectResult.scores[autoSelectResult.winnerIndex];
            printf("  auto-select: winner C%zu (%s), score %.2f (ring %.1f%%, poles %.1f%%, valenceMax %zu)\n",
                win.index, win.params.label.c_str(), win.qualityScore,
                win.ringClosedPct, win.polesPct, win.valenceMax);
        }
        printf("  topology: %zu boundary edge(s) in %zu loop(s), %zu non-manifold edge(s), %zu component(s)\n",
            outputStats.boundaryEdges, outputStats.boundaryLoops,
            outputStats.nonManifoldEdges, outputStats.components);
        if (active->budgetSummary().present) {
            // The promise, the extraction and the delivery on one line: the two
            // ratios say whether a count miss came from the cover or from what ran
            // after it.
            const AutoRemesher::BudgetSummary& budget = active->budgetSummary();
            printf("  budget: predicted %zu, extracted %zu (yield %.3f), delivered %zu "
                   "(post-gain %.3f; hole faces +%zu, mirrored +%zu)\n",
                budget.predicted, budget.extracted, budget.qexYield, budget.actual,
                budget.postGain, budget.holesFacesAdded, budget.mirrorFacesAdded);
        }
        if (options.measureDeviation) {
            printf("  deviation: mean %.6g  p95 %.6g  max %.6g  (%zu samples)\n",
                active->deviationStats().mean, active->deviationStats().p95,
                active->deviationStats().max, active->deviationStats().samples);
        }
        {
            // The same two blocks in one line each: a batch run reads the console and
            // a gate reads the JSON, and both must be one measurement, not two.
            const AutoRemesher::MorphStats& morph = active->morphStats();
            printf("  morph: quads %.1f%%, irregular %.1f%%, valence max %zu, poles %.1f/1k, "
                   "edge CV %.2f (p90/p10 %.2f), aspect p95 %.2f (%.1f%% > 4), "
                   "twist p95 %.1f deg (%.1f%% > 15), folded %.2f%%\n",
                morph.quadRatioPct, morph.irregularVertexPct, morph.valenceMax,
                morph.polePer1kFaces, morph.edgeLenCv, morph.edgeLenP90P10, morph.quadAspectP95,
                morph.quadAspectBadPct, morph.quadTwistP95Deg, morph.quadTwistBadPct,
                morph.foldedEdgePct);
            const AutoRemesher::FlowStats& flow = active->flowStats();
            char creaseText[64];
            char flowText[96];
            if (flow.haveCrease)
                snprintf(creaseText, sizeof(creaseText), "%.1f%%", flow.creaseCoveragePct);
            else
                snprintf(creaseText, sizeof(creaseText), "n/a");
            if (flow.haveEdgeFlow)
                snprintf(flowText, sizeof(flowText), "p50 %.1f deg, %.1f%% within 15",
                    flow.edgeFlowAlignP50Deg, flow.edgeFlowWithin15Pct);
            else
                snprintf(flowText, sizeof(flowText), "n/a");
            printf("  flow: ring %.1f%% closed in %zu ring(s), crease %s, edge flow %s\n",
                flow.ringClosedFacePct, flow.ringComponents, creaseText, flowText);
        }
        printf("  uv: %s (%zu vt, %s), normals: %s\n",
            uvMode != "none" ? "yes" : "none", uvCorners, uvMode.c_str(),
            normals.empty() ? "no" : "yes");
        if (haveUvStats) {
            // The one line that says whether this layout is bakeable in practice:
            // how many pieces the bake sees, how many seams that costs per 1000
            // faces, and the texture the density needs.
            printf("  uv layout: %s, %zu island(s), %zu seam edge(s) (%.1f per 1k faces), "
                   "%.1f texel/quad @%d^2, %lld^2 for 16 texel/quad, overlap %.2f%% "
                   "(repairs %d, split %zu chart(s))\n",
                uvPackItemsName(options), uvStats.islands, uvStats.seams, uvStats.seamsPer1kFaces,
                uvStats.texelPerQuad, (int)AutoRemesher::UvTexelBudgetResolution,
                (long long)std::llround(uvStats.requiredRes16Texel), uvStats.overlapPct,
                active->uvPackResult().repairsSpent, active->uvPackResult().splitCharts);
        }
        if (options.symmetryAxis > 0) {
            printf("  symmetry: %s=%.6g, %zu seam vertices, %zu faces cut, %zu mirrored (%zu -> %zu verts)\n",
                symmetryAxisName(options.symmetryAxis), symmetry.plane, symmetry.seamVertices,
                symmetry.clippedFaces, symmetry.mirroredFaces,
                symmetry.verticesBefore, symmetry.verticesAfter);
        }
        if (active->aspectStats().threshold > 0.0 && active->aspectStats().tooLongRemaining > 0) {
            printf("  aspect: %zu quad(s) still over %g (topology refuses the collapse); "
                   "%zu collapsed, %zu rejected\n",
                active->aspectStats().tooLongRemaining, active->aspectStats().threshold,
                active->aspectStats().collapses, active->aspectStats().rejected);
        }
        if (holes.filled > 0 || holes.ignored > 0 || patches.dropped > 0) {
            printf("  holes: %zu filled, %zu left open (+%zu faces); patches: %zu kept, %zu dropped\n",
                holes.filled, holes.ignored, holes.facesAdded, patches.kept, patches.dropped);
            if (holes.openBoundaryLoopsSkipped > 0) {
                // Not a defect: the loop follows the opening the input already had,
                // so sealing it would have covered modelled geometry.
                printf("  open boundary: %zu loop(s) kept open because they lie on the input border\n",
                    holes.openBoundaryLoopsSkipped);
            }
        }
    }
    return 0;
}
