#include "cli_result_emit.h"

#include "cli_internal.h"
#include "cli_process_metrics.h"

#include <cmath>
#include <cstdio>
#include <iomanip>
#include <sstream>
#include <string>

namespace cli {

void emitRunResult(const ResultEmitInput& input)
{
    const Options& options = input.options;
    AutoRemesher::AutoRemesher* active = &input.active;
    const GltfScene& gltfScene = input.gltfScene;
    const bool glbInput = input.glbInput;
    const double seconds = input.seconds;
    const size_t quads = input.quads;
    const size_t nonQuads = input.nonQuads;
    const bool haveExported = input.haveExported;
    const AutoRemesher::TopologyStats& exportedStats = input.exportedStats;
    const AutoRemesher::QualityStats& quality = input.quality;
    const std::string& uvMode = input.uvMode;
    const size_t uvCorners = input.uvCorners;
    const bool haveUvStats = input.haveUvStats;
    const AutoRemesher::UvStats& uvStats = input.uvStats;
    const BakeProduct& bake = input.bake;
    const bool transferSkinning = input.transferSkinning;
    const bool haveSkinOutput = input.haveSkinOutput;
    const AutoRemesher::SymmetryStats& symmetry = input.symmetry;
    const bool writeGlbFile = input.writeGlbFile;
    const std::string& glbPath = input.glbPath;
    const AutoRemesher::SubdLimitFitStats& subdFit = input.subdFit;
    const CollisionBuild& collision = input.collision;
    const std::string& collisionPath = input.collisionPath;
    const std::string& creasePath = input.creasePath;
    const DiagnosticExport& diagnosticExport = input.diagnosticExport;
    const std::vector<std::string>& suggestions = input.suggestions;
    const AutoRemesher::AutoSelectResult& autoSelectResult = input.autoSelectResult;
    const OutputNormalizationStats& normStats = input.normStats;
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
    // The asset-preservation block is always present: a caller that gates on
    // it needs to see applicable:false on an OBJ run, not a missing field.
    const auto arraySize = [](const JsonValue* value) {
        return (nullptr != value && value->isArray()) ? value->size() : static_cast<size_t>(0);
    };
    size_t assetNodes = 0;
    size_t assetSkins = 0;
    size_t assetAnimations = 0;
    size_t assetMaterials = 0;
    if (glbInput) {
        assetNodes = arraySize(gltfScene.json.find("nodes"));
        assetSkins = arraySize(gltfScene.json.find("skins"));
        assetAnimations = arraySize(gltfScene.json.find("animations"));
        assetMaterials = arraySize(gltfScene.json.find("materials"));
    }
    const bool wantResultJson = options.json || !options.reportPath.empty();
    if (wantResultJson) {
        std::ostringstream payload;
        payload.setf(std::ios::fixed);
        payload << "{\"type\":\"result\",\"output\":\"" << jsonEscape(displayPath(options.output)) << "\""
                << ",\"seconds\":" << std::setprecision(3) << seconds
                << ",\"vertices\":" << active->remeshedVertices().size()
                << ",\"quads\":" << quads
                << ",\"nonQuads\":" << nonQuads
                << ",\"triangles\":" << input.inputTriangles
                << ",\"requestedQuads\":" << options.targetQuads
                << ",\"quadsError\":" << std::setprecision(4) << quadsError
                << ",\"exactTargetQuads\":" << (options.exactTargetQuads ? "true" : "false")
                << ",\"preset\":\"" << jsonEscape(options.preset) << "\""
                << ",\"islands\":" << active->islandCount()
                << ",\"coresBusy\":" << std::setprecision(2) << active->coresBusy()
                // Read here, after the export, because it is the high-water mark of
                // the whole process.  Precision goes straight back to 2 so every
                // field below prints exactly as it did before this one existed.
                << ",\"peakMemoryMb\":" << std::setprecision(1)
                << peakWorkingSetBytes() / (1024.0 * 1024.0) << std::setprecision(2)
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
                << ",\"asset\":{\"applicable\":" << (glbInput ? "true" : "false")
                << ",\"nodes\":" << assetNodes << ",\"skins\":" << assetSkins
                << ",\"animations\":" << assetAnimations << ",\"materials\":" << assetMaterials
                << ",\"weight_max_error\":" << std::setprecision(9)
                << active->skinTransferStats().maximumNormalizationError;
        if (options.gltfQuantize || options.gltfCompress != "none") {
            payload << ",\"bin_bytes_raw\":" << gltfScene.binBytesRaw
                    << ",\"bin_bytes_final\":" << gltfScene.binBytesFinal;
        }
        payload << "}"
                << ",\"bake\":" << bakeStatsJson(options, bake.stats)
                << ",\"upsample\":" << upsampleJson(active->upsampleStats())
                << ",\"skin\":{\"requested\":" << (transferSkinning ? "true" : "false")
                << ",\"applied\":" << (haveSkinOutput ? "true" : "false")
                << ",\"vertices\":" << input.skinVertexCount
                << ",\"max_error\":" << std::setprecision(9) << active->skinTransferStats().maximumNormalizationError
                << ",\"fallback\":" << active->skinTransferStats().fallback
                << ",\"unmatched\":" << active->skinTransferStats().unmatched
                // #105: only a run the extended attributes touch says anything about
                // them.  The block is written conditionally because a default run's
                // stdout has to stay byte-identical to the historical report, and a
                // report that always carries "max_influences": 4 has said nothing
                // while changing every existing run's bytes.
                << extendedSkinJson(options, active->remeshedVertexJoints2().size(),
                       active->skinTransferStats().verticesTruncatedToLimit,
                       glbInput && !gltfScene.vertexUvs1.empty())
                << "}"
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
                << ",\"plane_explicit\":" << (options.symmetryPlane.has_value() ? "true" : "false")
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
                << ",\"normals\":" << ((!input.hasNormals) ? "false" : "true")
                // Only a run that actually wrote a sidecar reports one; the
                // path is computed for every run, but an OBJ-only result must keep
                // the historical empty string (the anchors gate pins it).
                << ",\"glb\":\"" << jsonEscape(writeGlbFile ? displayPath(glbPath) : std::string()) << "\""
                << ",\"deviation\":" << deviationJson(active->deviationStats())
                // #106: the two optional exports, always present so a caller can read
                // them unconditionally; "applied":false / "mode":"none" says the run
                // did not produce them rather than leaving the key missing.
                << ",\"subdLimitFit\":" << subdLimitFitJson(active->subdLimitFitStats())
                << ",\"collision\":" << collisionJson(collision)
                << ",\"collisionFile\":\"" << jsonEscape(displayPath(collisionPath)) << "\""
                << ",\"creaseFile\":\"" << jsonEscape(displayPath(creasePath)) << "\""
                // #107: only when the switch was given, so a default run's
                // report is the byte-for-byte report it was before.
                << ",\"diagnostic\":" << (diagnosticExport.layers.empty() ? std::string("null") : diagnosticBlockJson(diagnosticExport))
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
                << ",\"executable_bytes\":" << executableBytes(input.argv0) << "}";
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
        if (options.hasPreprocessCleanup() || options.hasOutputNormalization()
            || active->preprocessCleanupStats().any() || normStats.applied) {
            payload << ",\"preprocess\":" << preprocessJson(active->preprocessCleanupStats(), normStats);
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
        if (subdFit.applied) {
            // The one line a modeller wants: how far one subdivision level still sits
            // from the high-poly, against how far it sat before the fit.
            printf("  subd limit fit: %zu/%zu vertices moved (rms %.6g -> %.6g, max %.6g -> %.6g over %zu refined points; %zu pinned)\n",
                subdFit.movedVertices, subdFit.vertices,
                subdFit.beforeSubdivision.rms, subdFit.afterSubdivision.rms,
                subdFit.beforeSubdivision.max, subdFit.afterSubdivision.max,
                subdFit.afterSubdivision.samples, subdFit.pinnedVertices);
        }
        if (!collision.proxies.empty()) {
            printf("  collision: %zu body(s), %zu tri(s) from %zu face(s), %zu watertight, %zu point(s) outside\n",
                collision.proxies.size(), collision.proxyFaces, collision.sourceFaces,
                collision.watertightIslands, collision.outsidePoints);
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
            (!input.hasNormals) ? "no" : "yes");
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
}

} // namespace cli
