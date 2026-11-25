/*
 * AutoRemesher headless CLI.
 *
 * The remeshing core (src/AutoRemesher) has no Qt dependency.  This executable is
 * the only entry point: it loads an OBJ, runs one remesh, writes a quad OBJ, and
 * optionally speaks the JSON-lines protocol documented in docs/cli-protocol.md so
 * the Go GUI can drive it without any Qt code in the process.
 */

#include <AutoRemesher/AutoRemesher>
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
#define AR_VERSION "1.2.0"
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
    const bool profileRequested = nullptr != std::getenv("AUTO_REMESH_PROFILE");
    AutoRemesher::Log::setSink(&stderrLogSink);
    AutoRemesher::Log::setLevel(options.quiet ? AutoRemesher::Log::Silent
                                              : ((options.logLevel >= 2 || profileRequested) ? AutoRemesher::Log::Debug
                                                                                             : AutoRemesher::Log::Normal));

    std::vector<AutoRemesher::Vector3> vertices;
    std::vector<std::vector<size_t>> triangles;
    std::string error;
    if (!loadObj(options.input, &vertices, &triangles, &error)) {
        if (options.json)
            emitLine(errorEvent(error));
        if (!options.quiet)
            fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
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

    AutoRemesher::AutoRemesher remesher(vertices, triangles);
    remesher.setTargetTriangleCount(options.targetQuads * 2);
    remesher.setScaling(options.edgeScaling);
    remesher.setGradientAdaptivity(options.adaptivity);
    remesher.setAnisotropy(options.anisotropy);
    remesher.setSharpEdgeDegrees(options.sharpEdgeDegrees);
    remesher.setSmoothNormalDegrees(options.smoothNormalDegrees);
    remesher.setExactTargetQuads(options.exactTargetQuads);
    remesher.setRelativePositionTolerance(options.relativeTolerance);
    remesher.setIslandAreaFraction(options.keepIslandFraction);
    remesher.setWeldPatches(options.weldPatches);
    remesher.setGradedHoleFilling(options.gradedHoles);
    remesher.setProjectedHoleCaps(options.projectedCaps);
    remesher.setSealClosedInputHoles(options.sealClosedInputHoles);
    remesher.setCleanDegenerate(options.cleanDegenerate);
    remesher.setLocalRemesh(options.localRemesh);
    remesher.setMaximumAspect(options.maxAspect);
    remesher.setCoverAttempts(options.coverAttempts);
    remesher.setCurlMode(options.curlMode);
    remesher.setExportUvs(options.writeUvs);
    // A per-vertex UV channel can only describe charts that do not share vertices,
    // so a vertex-mode layout would need the mesh cut at the chart seams - and
    // cutting the mesh is not a UV operation.  --uv-mode seam used to do exactly
    // that and handed back 558 shells and 6,222 boundary edges where --uv-mode
    // corner had 3 and 12: packing must not change topology, and a consumer that
    // asked for a layout got a different mesh.  The cut is gone (and with it the
    // uv-seam-splitting switch it was gated on); seam is now the corner layout,
    // which the writer emits per face corner anyway (one vt per corner), so the
    // seams land in the vt channel where they belong.
    // Packing rewrites the per-corner channel.  The per-vertex channel (--uv-mode
    // vertex) still keeps the historical strip layout for now: it cannot be packed
    // chart by chart without first grouping the faces by vertex connectivity.
    remesher.setUvPacking(options.uvPacking && options.uvMode != "vertex");
    remesher.setUvPackItemFaces(options.uvPackItemFaces);
    if (options.uvMarginSet) {
        // The core reads a negative margin as "5% of the average item size per
        // unit" and a positive one as an absolute gap in layout units.  An
        // absolute gap cannot serve a layout of thousands of items: 0.02 between
        // 3,777 of them already halves texel/quad, and 0.5 makes the used box so
        // wide that the final scale collapses every chart onto one point - which
        // then measures coverage 0, overlap 0 on an empty set, a file that reads
        // as clean and bakes to nothing.  Keep the documented 0..0.5 range, but
        // hand a positive margin over in the same relative unit the negative side
        // uses: 0.5 = half an average item, not half the bin.
        const double margin = options.uvMargin > 0.0 ? -20.0 * options.uvMargin : options.uvMargin;
        remesher.setUvPackMargin(margin);
    }
    remesher.setUvPackRepairAttempts(options.uvPackRepairs > 0 ? options.uvPackRepairs : 1);
    remesher.setUvSplitSelfOverlap(options.uvSplitSelfOverlap);
    remesher.setUvOverlapTarget(options.uvOverlapTarget);
    remesher.setMeasureDeviation(options.measureDeviation);
    remesher.setTwistRelaxIterations(options.twistRelax);
    remesher.setTwistRelaxStrength(options.twistRelaxStrength);
    remesher.setMeasureFlow(options.measureFlow);
    remesher.setFeatureDegrees(options.featureDegrees);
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
    remesher.setSymmetryAxis(options.symmetryAxis);
    // Only an explicitly named plane overrides the estimate: a check on a model
    // that is not centred on the origin would otherwise measure against a plane
    // the caller never chose.
    if (options.symmetryPlaneSet)
        remesher.setSymmetryPlane(options.symmetryPlane);
    remesher.setSymmetryTolerance(options.symmetryTolerance);
    remesher.setSymmetryMode(options.symmetryMode == "check" ? 1 : (options.symmetryMode == "snap" ? 2 : 0));
    remesher.setSymmetryKeepPositive(options.symmetryKeepPositive);
    // --verbose prints the report itself below, so the library must not print it
    // a second time; --quiet suppresses it entirely.
    remesher.setReportEnabled(!options.quiet && !options.verbose);
    if (options.json || options.progress) {
        remesher.setProgressHandler(reportProgress);
        remesher.setTag(&sink);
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

    const auto start = std::chrono::steady_clock::now();
    const bool remeshed = remesher.remesh();
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    if (options.progress && !options.json)
        fputc('\n', stderr);

    if (!remeshed) {
        const std::string message = remesher.lastError().empty() ? "remeshing failed" : remesher.lastError();
        if (options.json)
            emitLine(errorEvent(message));
        fprintf(stderr, "error: %s\n", message.c_str());
        return 2;
    }

    size_t quads = 0;
    size_t nonQuads = 0;
    for (const auto& face : remesher.remeshedQuads()) {
        if (4 == face.size())
            ++quads;
        else
            ++nonQuads;
    }

    const std::vector<AutoRemesher::Vector2>& vertexUvs = remesher.remeshedVertexUvs();
    const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs = remesher.remeshedFaceUvs();
    std::vector<AutoRemesher::Vector3> normals;
    if (options.writeNormals)
        normals = computeVertexNormals(remesher.remeshedVertices(), remesher.remeshedQuads());

    std::string uvMode = "none";
    size_t uvCorners = 0;
    // seam is the corner layout: the writer emits one vt per face corner, which is
    // exactly what a seam needs, without cutting the mesh.
    const std::string writerMode = (options.uvMode == "seam") ? "corner" : options.uvMode;
    if (!writeObj(options.output, remesher.remeshedVertices(), remesher.remeshedQuads(),
            vertexUvs, faceUvs, normals, writerMode, &uvMode, &uvCorners, &error)) {
        if (options.json)
            emitLine(errorEvent(error));
        fprintf(stderr, "error: %s\n", error.c_str());
        return 3;
    }
    // "seam" writes the same per-vertex channel as "vertex"; keep the requested
    // name in the report so a caller can tell how the UVs were produced.
    if (options.uvMode == "seam" && uvMode == "vertex")
        uvMode = "seam";

    // --output-format glb: the same mesh in a binary glTF next to the OBJ.  The OBJ
    // stays, because the "exported" topology block below is measured by reading the
    // written file back, and that reader is the OBJ one - a report that skipped it
    // would lose the check that the file and the memory agree.
    std::string glbPath;
    if (options.outputFormat == "glb" || options.outputFormat == "both") {
        glbPath = options.output;
        const size_t dot = glbPath.find_last_of('.');
        const size_t slash = glbPath.find_last_of("/\\");
        if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
            glbPath = glbPath.substr(0, dot);
        glbPath += ".glb";
        std::string glbUvMode = "none";
        size_t glbUvCorners = 0;
        if (!writeGlb(glbPath, remesher.remeshedVertices(), remesher.remeshedQuads(),
                vertexUvs, faceUvs, normals, writerMode, &glbUvMode, &glbUvCorners, &error)) {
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
        if (loadObjPolygons(options.output, &writtenVertices, &writtenFaces, &writtenFaceUvs, &readError)) {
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

    AutoRemesher::QualityStats quality = remesher.qualityStats();
    AutoRemesher::UvStats uvStats;
    bool haveUvStats = false;
    if (options.writeUvs && uvMode != "none" && haveExported) {
        // Measured from the file, not from the core's arrays: the four UV modes
        // write four different channels, and "is what I wrote bakeable" is a
        // question about the file.  Reading the vt indices back resolves per-corner
        // and per-vertex channels the same way a baker resolves them.
        uvStats = AutoRemesher::collectUvStats(writtenVertices, writtenFaces, writtenFaceUvs,
            std::vector<int>());
        // Chart count of the layout that was actually written.  The packer grouped
        // the written corners chart by chart, so its count is the one a baker sees.
        const AutoRemesher::UvPackResult& pack = remesher.uvPackResult();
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
        &suggestions, remesher.uvPackResult());

    if (options.verbose) {
        if (options.json) {
            emitLine(phaseReportJson(remesher.phaseReport()));
        } else {
            for (const auto& line : remesher.phaseReport())
                fprintf(stderr, "%s\n", line.c_str());
        }
    }

    reportTargetHealth(options, options.targetQuads, quads, remesher.holeStats(), &suggestions);
    reportBudgetOvershoot(options, options.targetQuads, remesher.outputStats().faces, &suggestions);
    reportShellHealth(options, remesher.islandCount(), remesher.outputStats().components, &suggestions);
    reportRingHealth(options, remesher.flowStats(), remesher.outputStats().nonQuads, &suggestions);
    // A closed input that comes back with boundary edges is the one failure the
    // consumer cannot work around: measured at a 6k budget the residual is a
    // pinched boundary loop - a figure eight through one duplicated vertex - which
    // the loop walk skips and which no cap can close without adding a face onto an
    // edge that already has two.  Naming it is the difference between "the tool
    // left a hole" and "this is what is left and why".
    if (0 == remesher.inputStats().boundaryEdges && remesher.outputStats().boundaryEdges > 0) {
        std::ostringstream message;
        message << remesher.outputStats().boundaryEdges
                << " boundary edge(s) in " << remesher.outputStats().boundaryLoops
                << " loop(s) survived on a closed input: a loop that walks through one vertex "
                << "twice cannot be capped without giving an edge a third face, so it is "
                << "reported rather than sealed";
        emitWarning(options, "closed_input_left_open", message.str(),
            (long long)remesher.outputStats().boundaryEdges);
    }

    // Symmetry advice, never a veto: on a single-view reconstruction the honest
    // answer is usually "this mesh is not symmetric", and the caller decides
    // whether that matters.  A mirror that had to cut a large share of the model
    // is reported for the same reason - it is the case where the pass does damage.
    if (options.symmetryAxis > 0) {
        const AutoRemesher::SymmetryCheck& check = remesher.symmetryCheck();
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
        const size_t facesBeforeMirror = remesher.remeshedQuads().size();
        if (remesher.symmetryStats().clippedFaces > 0 && facesBeforeMirror > 0
            && remesher.symmetryStats().clippedFaces * 50 > facesBeforeMirror) {
            std::ostringstream message;
            message << remesher.symmetryStats().clippedFaces
                    << " face(s) were cut by the mirror plane (more than 2% of the mesh); "
                    << "--symmetry check measures instead, --symmetry snap moves the seam without cutting";
            emitWarning(options, "symmetry_clip_heavy", message.str(),
                (long long)remesher.symmetryStats().clippedFaces);
        }
    }

    const AutoRemesher::SymmetryStats& symmetry = remesher.symmetryStats();

    const double quadsError = (options.targetQuads > 0)
        ? ((double)quads - (double)options.targetQuads) / (double)options.targetQuads
        : 0.0;
    const AutoRemesher::TopologyStats& outputStats = remesher.outputStats();
    const AutoRemesher::HoleStats& holes = remesher.holeStats();
    const AutoRemesher::PatchStats& patches = remesher.patchStats();

    // The report prints edge lengths in model units; unit_guess says which unit the
    // file looks like it is in, and --unit-hint overrides the guess.  Only the
    // printed units move, never a threshold.
    const GeometryExtent outputExtent = measureGeometry(remesher.remeshedVertices(), remesher.remeshedQuads());
    const UnitGuess reportUnit = resolveUnit(options.unitHint, outputExtent.diagonal);

    // --report needs the payload whether or not --json was given: the file is the
    // same event, and asking for both is the normal case for a batch runner.
    const bool wantResultJson = options.json || !options.reportPath.empty();
    if (wantResultJson) {
        std::ostringstream payload;
        payload.setf(std::ios::fixed);
        payload << "{\"type\":\"result\",\"output\":\"" << jsonEscape(displayPath(options.output)) << "\""
                << ",\"seconds\":" << std::setprecision(3) << seconds
                << ",\"vertices\":" << remesher.remeshedVertices().size()
                << ",\"quads\":" << quads
                << ",\"nonQuads\":" << nonQuads
                << ",\"triangles\":" << triangles.size()
                << ",\"requestedQuads\":" << options.targetQuads
                << ",\"quadsError\":" << std::setprecision(4) << quadsError
                << ",\"exactTargetQuads\":" << (options.exactTargetQuads ? "true" : "false")
                << ",\"preset\":\"" << jsonEscape(options.preset) << "\""
                << ",\"islands\":" << remesher.islandCount()
                << ",\"coresBusy\":" << std::setprecision(2) << remesher.coresBusy()
                << ",\"topology\":{\"input\":" << topologyJson(remesher.inputStats())
                << ",\"internal\":" << topologyJson(outputStats)
                // v1 keeps "output" as an alias of "internal" for one release; the
                // pair below is what a caller should read from now on.
                << ",\"output\":" << topologyJson(outputStats)
                << ",\"exported\":" << (haveExported ? topologyJson(exportedStats) : "null")
                << ",\"same\":" << ((haveExported && topologiesAgree(outputStats, exportedStats)) ? "true" : "false")
                << "}"
                << ",\"quality\":" << qualityJson(quality)
                << ",\"aspect_clamp\":{\"threshold\":" << std::setprecision(3) << remesher.aspectStats().threshold
                << ",\"collapses\":" << remesher.aspectStats().collapses
                << ",\"faces\":" << remesher.aspectStats().faces
                << ",\"rejected\":" << remesher.aspectStats().rejected
                << ",\"too_long_remaining\":" << remesher.aspectStats().tooLongRemaining << "}"
                << ",\"budget\":" << budgetJson(options, quads, quadsError, outputStats)
                << ",\"unit_guess\":\"" << reportUnit.name << "\""
                << ",\"unit_scale_to_mm\":" << reportUnit.scaleToMm
                << ",\"holes\":{\"filled\":" << holes.filled
                << ",\"ignored\":" << holes.ignored
                << ",\"facesAdded\":" << holes.facesAdded
                << ",\"sealed_closed_input\":" << holes.sealedClosedInput << "}"
                << ",\"patches\":{\"kept\":" << patches.kept
                << ",\"dropped\":" << patches.dropped
                << ",\"welded_vertices\":" << patches.weldedVertices
                << ",\"remaining_shells\":" << patches.remainingShells
                << ",\"reason\":\"" << jsonEscape(patches.reason) << "\"}"
                << ",\"uvs\":" << (uvMode != "none" ? "true" : "false")
                << ",\"uvMode\":\"" << uvMode << "\""
                << ",\"uvCorners\":" << uvCorners
                << ",\"uvStats\":" << (haveUvStats ? uvStatsJson(uvStats, uvMode, uvPackItemsName(options), remesher.uvPackResult(), remesher.remeshedQuads().size()) : "null")
                // The two blocks of the consumer's gate that used to need a second
                // application to answer: morph (is this a quad mesh a modeller can
                // work on) and flow (does it follow the surface).  Both are measured
                // on the arrays just written, so they describe the file.
                << ",\"morph\":" << morphJson(remesher.morphStats())
                << ",\"flow\":" << flowJson(remesher.flowStats())
                << ",\"symmetry\":{\"axis\":\"" << symmetryAxisName(options.symmetryAxis) << "\""
                << ",\"mode\":\"" << jsonEscape(options.symmetryMode) << "\""
                << ",\"keep_positive\":" << (options.symmetryKeepPositive ? "true" : "false")
                << ",\"match_pct\":" << std::setprecision(3) << remesher.symmetryCheck().matchPct
                << ",\"max_deviation\":" << std::setprecision(9) << remesher.symmetryCheck().maxDeviation
                << ",\"mean_deviation\":" << remesher.symmetryCheck().meanDeviation
                << ",\"plane_estimate\":" << remesher.symmetryCheck().plane
                << ",\"matched_vertices\":" << remesher.symmetryCheck().matchedVertices
                << ",\"considered_vertices\":" << remesher.symmetryCheck().consideredVertices
                << ",\"snapped_verts\":" << remesher.symmetrySnapStats().snappedVertices
                << ",\"max_snap\":" << remesher.symmetrySnapStats().maxSnap
                << ",\"snap_tolerance\":" << remesher.symmetrySnapStats().minSnap
                << ",\"seamVertices\":" << symmetry.seamVertices
                << ",\"clippedFaces\":" << symmetry.clippedFaces
                << ",\"mirroredFaces\":" << symmetry.mirroredFaces
                << ",\"verticesBefore\":" << symmetry.verticesBefore
                << ",\"verticesAfter\":" << symmetry.verticesAfter
                << ",\"plane\":" << std::setprecision(6) << symmetry.plane
                << ",\"tolerance\":" << symmetry.tolerance << "}"
                << ",\"normals\":" << (normals.empty() ? "false" : "true")
                << ",\"glb\":\"" << jsonEscape(glbPath.empty() ? std::string() : displayPath(glbPath)) << "\""
                << ",\"deviation\":" << deviationJson(remesher.deviationStats())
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
            payload << ",\"handles\":" << handlesJson(remesher.remeshedVertices(), remesher.remeshedQuads());
        payload << ",\"effective_params\":" << effectiveParamsJson(options)
                << ",\"phases\":" << phasesJson(remesher.phaseTimings())
                << "}";
        if (options.json)
            emitLine(payload.str());
        writeReportFile(options, payload.str());
    } else if (!options.quiet) {
        printf("result: %s\n", displayPath(options.output).c_str());
        printf("  %.3f s, %zu vertices, %zu quads, %zu non-quads (requested %zu, %+.1f%%)\n",
            seconds, remesher.remeshedVertices().size(), quads, nonQuads,
            options.targetQuads, quadsError * 100.0);
        printf("  topology: %zu boundary edge(s) in %zu loop(s), %zu non-manifold edge(s), %zu component(s)\n",
            outputStats.boundaryEdges, outputStats.boundaryLoops,
            outputStats.nonManifoldEdges, outputStats.components);
        if (options.measureDeviation) {
            printf("  deviation: mean %.6g  p95 %.6g  max %.6g  (%zu samples)\n",
                remesher.deviationStats().mean, remesher.deviationStats().p95,
                remesher.deviationStats().max, remesher.deviationStats().samples);
        }
        {
            // The same two blocks in one line each: a batch run reads the console and
            // a gate reads the JSON, and both must be one measurement, not two.
            const AutoRemesher::MorphStats& morph = remesher.morphStats();
            printf("  morph: quads %.1f%%, irregular %.1f%%, valence max %zu, poles %.1f/1k, "
                   "edge CV %.2f (p90/p10 %.2f), aspect p95 %.2f (%.1f%% > 4), "
                   "twist p95 %.1f deg (%.1f%% > 15), folded %.2f%%\n",
                morph.quadRatioPct, morph.irregularVertexPct, morph.valenceMax,
                morph.polePer1kFaces, morph.edgeLenCv, morph.edgeLenP90P10, morph.quadAspectP95,
                morph.quadAspectBadPct, morph.quadTwistP95Deg, morph.quadTwistBadPct,
                morph.foldedEdgePct);
            const AutoRemesher::FlowStats& flow = remesher.flowStats();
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
                remesher.uvPackResult().repairsSpent, remesher.uvPackResult().splitCharts);
        }
        if (options.symmetryAxis > 0) {
            printf("  symmetry: %s=%.6g, %zu seam vertices, %zu faces cut, %zu mirrored (%zu -> %zu verts)\n",
                symmetryAxisName(options.symmetryAxis), symmetry.plane, symmetry.seamVertices,
                symmetry.clippedFaces, symmetry.mirroredFaces,
                symmetry.verticesBefore, symmetry.verticesAfter);
        }
        if (remesher.aspectStats().threshold > 0.0 && remesher.aspectStats().tooLongRemaining > 0) {
            printf("  aspect: %zu quad(s) still over %g (topology refuses the collapse); "
                   "%zu collapsed, %zu rejected\n",
                remesher.aspectStats().tooLongRemaining, remesher.aspectStats().threshold,
                remesher.aspectStats().collapses, remesher.aspectStats().rejected);
        }
        if (holes.filled > 0 || holes.ignored > 0 || patches.dropped > 0) {
            printf("  holes: %zu filled, %zu left open (+%zu faces); patches: %zu kept, %zu dropped\n",
                holes.filled, holes.ignored, holes.facesAdded, patches.kept, patches.dropped);
        }
    }
    return 0;
}
