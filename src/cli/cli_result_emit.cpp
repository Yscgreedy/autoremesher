#include "cli_result_emit.h"
#include "cli_bake_write.h"

#include "cli_internal.h"
#include "cli_mesh_weld.h"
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
    const InputWeldStats* weldStats = input.weldStats;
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
        JsonValue payload = JsonValue::makeObject();
        if (options.autoCreaseGroups || options.autoUvChartGroups) {
            JsonValue groups = JsonValue::makeObject();
            groups.set("mode", JsonValue::makeString(options.autoUvChartGroups ? "uv-chart" : "crease"));
            groups.set("applied", JsonValue::makeBool(input.generatedFaceGroupCount > 0));
            groups.set("generatedGroups", JsonValue::makeUInt(input.generatedFaceGroupCount));
            payload.set("autoGroups", std::move(groups));
        }
        payload.set("type", JsonValue::makeString("result"));
        payload.set("output", JsonValue::makeString(displayPath(options.output)));
        payload.set("seconds", JsonValue::makeFixed(seconds, 3));
        payload.set("vertices", JsonValue::makeUInt(active->remeshedVertices().size()));
        payload.set("quads", JsonValue::makeUInt(quads));
        payload.set("nonQuads", JsonValue::makeUInt(nonQuads));
        payload.set("triangles", JsonValue::makeUInt(input.inputTriangles));
        payload.set("requestedQuads", JsonValue::makeUInt(options.targetQuads));
        payload.set("quadsError", JsonValue::makeFixed(quadsError, 4));
        payload.set("exactTargetQuads", JsonValue::makeBool(options.exactTargetQuads));
        payload.set("preset", JsonValue::makeString(options.preset));
        payload.set("islands", JsonValue::makeUInt(active->islandCount()));
        payload.set("coresBusy", JsonValue::makeFixed(active->coresBusy(), 2));
        // Read here, after the export, because it is the high-water mark of
        // the whole process.
        payload.set("peakMemoryMb", JsonValue::makeFixed(peakWorkingSetBytes() / (1024.0 * 1024.0), 1));

        JsonValue topo = JsonValue::makeObject();
        topo.set("input", topologyJson(active->inputStats()));
        topo.set("internal", topologyJson(outputStats));
        // v1 keeps "output" as an alias of "internal" for one release; the
        // pair below is what a caller should read from now on.
        topo.set("output", topologyJson(outputStats));
        topo.set("exported", haveExported ? topologyJson(exportedStats) : JsonValue::makeNull());
        topo.set("same", JsonValue::makeBool(haveExported && topologiesAgree(outputStats, exportedStats)));
        payload.set("topology", std::move(topo));

        payload.set("quality", qualityJson(quality));

        JsonValue aspectClamp = JsonValue::makeObject();
        aspectClamp.set("threshold", JsonValue::makeFixed(active->aspectStats().threshold, 3));
        aspectClamp.set("collapses", JsonValue::makeUInt(active->aspectStats().collapses));
        aspectClamp.set("faces", JsonValue::makeUInt(active->aspectStats().faces));
        aspectClamp.set("rejected", JsonValue::makeUInt(active->aspectStats().rejected));
        aspectClamp.set("too_long_remaining", JsonValue::makeUInt(active->aspectStats().tooLongRemaining));
        payload.set("aspect_clamp", std::move(aspectClamp));

        payload.set("budget", budgetJson(options, quads, quadsError, outputStats, active->budgetSummary()));
        payload.set("unit_guess", JsonValue::makeString(reportUnit.name));
        payload.set("unit_scale_to_mm", JsonValue::makeFixed(reportUnit.scaleToMm, 3));

        JsonValue holesObj = JsonValue::makeObject();
        holesObj.set("filled", JsonValue::makeUInt(holes.filled));
        holesObj.set("ignored", JsonValue::makeUInt(holes.ignored));
        holesObj.set("facesAdded", JsonValue::makeUInt(holes.facesAdded));
        holesObj.set("sealed_closed_input", JsonValue::makeUInt(holes.sealedClosedInput));
        // Loops left open because they follow the input's own border (an
        // open mesh); they are in ignored too, this says why.
        holesObj.set("open_boundary_skipped", JsonValue::makeUInt(holes.openBoundaryLoopsSkipped));
        payload.set("holes", std::move(holesObj));

        JsonValue patchesObj = JsonValue::makeObject();
        patchesObj.set("kept", JsonValue::makeUInt(patches.kept));
        patchesObj.set("dropped", JsonValue::makeUInt(patches.dropped));
        patchesObj.set("welded_vertices", JsonValue::makeUInt(patches.weldedVertices));
        patchesObj.set("remaining_shells", JsonValue::makeUInt(patches.remainingShells));
        patchesObj.set("reason", JsonValue::makeString(patches.reason));
        payload.set("patches", std::move(patchesObj));

        payload.set("uvs", JsonValue::makeBool(uvMode != "none"));
        payload.set("uvMode", JsonValue::makeString(uvMode));
        payload.set("uvCorners", JsonValue::makeUInt(uvCorners));
        payload.set("uvStats",
            haveUvStats
                ? uvStatsJson(uvStats, uvMode, uvPackItemsName(options), active->uvPackResult(),
                      active->remeshedQuads().size())
                : JsonValue::makeNull());
        payload.set("uvByMaterial", haveUvStats ? uvMaterialStatsJson(uvStats) : JsonValue::makeNull());

        JsonValue assetObj = JsonValue::makeObject();
        assetObj.set("applicable", JsonValue::makeBool(glbInput));
        assetObj.set("nodes", JsonValue::makeUInt(assetNodes));
        assetObj.set("skins", JsonValue::makeUInt(assetSkins));
        assetObj.set("animations", JsonValue::makeUInt(assetAnimations));
        assetObj.set("materials", JsonValue::makeUInt(assetMaterials));
        assetObj.set("weight_max_error", JsonValue::makeFixed(active->skinTransferStats().maximumNormalizationError, 9));
        if (options.gltfQuantize || options.gltfCompress != "none") {
            assetObj.set("bin_bytes_raw", JsonValue::makeUInt(gltfScene.binBytesRaw));
            assetObj.set("bin_bytes_final", JsonValue::makeUInt(gltfScene.binBytesFinal));
        }
        payload.set("asset", std::move(assetObj));

        payload.set("bake", bakeStatsJson(options, bake.stats));
        payload.set("upsample", upsampleJson(active->upsampleStats()));

        JsonValue skinObj = JsonValue::makeObject();
        skinObj.set("requested", JsonValue::makeBool(transferSkinning));
        skinObj.set("applied", JsonValue::makeBool(haveSkinOutput));
        skinObj.set("vertices", JsonValue::makeUInt(input.skinVertexCount));
        skinObj.set("max_error", JsonValue::makeFixed(active->skinTransferStats().maximumNormalizationError, 9));
        skinObj.set("fallback", JsonValue::makeUInt(active->skinTransferStats().fallback));
        skinObj.set("unmatched", JsonValue::makeUInt(active->skinTransferStats().unmatched));
        appendExtendedSkinJson(&skinObj, options, active->remeshedVertexJoints2().size(),
            active->skinTransferStats().verticesTruncatedToLimit,
            glbInput && !gltfScene.vertexUvs1.empty());
        payload.set("skin", std::move(skinObj));

        payload.set("morph", morphJson(active->morphStats()));
        payload.set("flow", flowJson(active->flowStats()));
        payload.set("budgetSolve", budgetSolveJson(active->budgetSummary()));
        payload.set("diagnostics", diagnosticsJson(active->diagnostics()));

        JsonValue symObj = JsonValue::makeObject();
        symObj.set("axis", JsonValue::makeString(symmetryAxisName(options.symmetryAxis)));
        symObj.set("mode", JsonValue::makeString(options.symmetryMode));
        symObj.set("keep_positive", JsonValue::makeBool(options.symmetryKeepPositive));
        symObj.set("match_pct", JsonValue::makeFixed(active->symmetryCheck().matchPct, 3));
        symObj.set("max_deviation", JsonValue::makeFixed(active->symmetryCheck().maxDeviation, 9));
        symObj.set("mean_deviation", JsonValue::makeFixed(active->symmetryCheck().meanDeviation, 9));
        symObj.set("plane_estimate", JsonValue::makeFixed(active->symmetryCheck().plane, 9));
        symObj.set("plane_explicit", JsonValue::makeBool(options.symmetryPlane.has_value()));
        symObj.set("matched_vertices", JsonValue::makeUInt(active->symmetryCheck().matchedVertices));
        symObj.set("considered_vertices", JsonValue::makeUInt(active->symmetryCheck().consideredVertices));
        symObj.set("snapped_verts", JsonValue::makeUInt(active->symmetrySnapStats().snappedVertices));
        symObj.set("max_snap", JsonValue::makeFixed(active->symmetrySnapStats().maxSnap, 9));
        symObj.set("snap_tolerance", JsonValue::makeFixed(active->symmetrySnapStats().minSnap, 9));
        symObj.set("seamVertices", JsonValue::makeUInt(symmetry.seamVertices));
        symObj.set("clippedFaces", JsonValue::makeUInt(symmetry.clippedFaces));
        symObj.set("mirroredFaces", JsonValue::makeUInt(symmetry.mirroredFaces));
        symObj.set("verticesBefore", JsonValue::makeUInt(symmetry.verticesBefore));
        symObj.set("verticesAfter", JsonValue::makeUInt(symmetry.verticesAfter));
        symObj.set("plane", JsonValue::makeFixed(symmetry.plane, 6));
        symObj.set("tolerance", JsonValue::makeFixed(symmetry.tolerance, 6));
        payload.set("symmetry", std::move(symObj));

        payload.set("normals", JsonValue::makeBool(input.hasNormals));
        payload.set("glb", JsonValue::makeString(writeGlbFile ? displayPath(glbPath) : std::string()));
        payload.set("deviation", deviationJson(active->deviationStats()));
        payload.set("subdLimitFit", subdLimitFitJson(active->subdLimitFitStats()));
        payload.set("collision", collisionJson(collision));
        payload.set("collisionFile", JsonValue::makeString(displayPath(collisionPath)));
        payload.set("creaseFile", JsonValue::makeString(displayPath(creasePath)));
        payload.set("diagnostic",
            diagnosticExport.layers.empty() ? JsonValue::makeNull() : diagnosticBlockJson(diagnosticExport));

        JsonValue suggestionsArr = JsonValue::makeArray();
        for (const std::string& suggestion : suggestions)
            suggestionsArr.push(JsonValue::makeString(suggestion));
        payload.set("suggestions", std::move(suggestionsArr));

        JsonValue buildObj = JsonValue::makeObject();
        buildObj.set("version", JsonValue::makeString(AR_VERSION));
        buildObj.set("describe", JsonValue::makeString(AR_GIT_DESCRIBE));
        buildObj.set("built", JsonValue::makeString(std::string(AR_BUILD_DATE) + " " + AR_BUILD_TIME));
        buildObj.set("executable_bytes", JsonValue::makeUInt(executableByteCount(input.argv0)));
        payload.set("build", std::move(buildObj));

        if (options.reportHandles)
            payload.set("handles", handlesJson(active->remeshedVertices(), active->remeshedQuads()));
        if (options.autoSelect && !autoSelectResult.scores.empty()) {
            JsonValue autoSel = JsonValue::makeObject();
            autoSel.set("winner", JsonValue::makeUInt(autoSelectResult.winnerIndex));
            autoSel.set("scoresRefreshed", JsonValue::makeBool(autoSelectResult.scoresRefreshed));
            autoSel.set("budgetGate", JsonValue::makeBool(autoSelectResult.budgetGate));
            JsonValue cands = JsonValue::makeArray();
            for (const auto& sc : autoSelectResult.scores) {
                JsonValue cand = JsonValue::makeObject();
                cand.set("id", JsonValue::makeUInt(sc.index));
                cand.set("label", JsonValue::makeString(sc.params.label));
                cand.set("succeeded", JsonValue::makeBool(sc.succeeded));
                cand.set("seconds", JsonValue::makeFixed(sc.seconds, 3));
                cand.set("surfacePenalty", JsonValue::makeFixed(sc.surfacePenalty, 2));
                cand.set("hardPenalty", JsonValue::makeFixed(sc.hardPenalty, 2));
                cand.set("score", JsonValue::makeFixed(sc.qualityScore, 2));
                cand.set("quads", JsonValue::makeUInt(sc.quads));
                cand.set("nonQuads", JsonValue::makeUInt(sc.nonQuads));
                cand.set("boundaryEdges", JsonValue::makeUInt(sc.boundaryEdges));
                cand.set("nonManifoldEdges", JsonValue::makeUInt(sc.nonManifoldEdges));
                cand.set("budgetErrPct", JsonValue::makeFixed(sc.budgetErrPct, 2));
                cand.set("ringClosedPct", JsonValue::makeFixed(sc.ringClosedPct, 2));
                cand.set("polesPct", JsonValue::makeFixed(sc.polesPct, 2));
                cand.set("valenceMax", JsonValue::makeUInt(sc.valenceMax));
                cand.set("aspectP95", JsonValue::makeFixed(sc.aspectP95, 3));
                cand.set("twistP95", JsonValue::makeFixed(sc.twistP95, 2));
                cand.set("adjacentPoleRatio", JsonValue::makeFixed(sc.adjacentPoleRatio, 3));
                cand.set("creaseCoveragePct", JsonValue::makeFixed(sc.creaseCoveragePct, 2));
                cand.set("edgeFlowP50Deg", JsonValue::makeFixed(sc.edgeFlowP50Deg, 2));
                cand.set("symRmsPctDiag", JsonValue::makeFixed(sc.deviationRmsPctDiag, 4));
                cand.set("deviationHausdorffPctDiag", JsonValue::makeFixed(sc.deviationHausdorffPctDiag, 4));
                cand.set("scaledJacobianMin", JsonValue::makeFixed(sc.scaledJacobianMin, 4));
                cand.set("scaledJacobianNegativePct", JsonValue::makeFixed(sc.scaledJacobianNegativePct, 3));
                cand.set("selfIntersectingFaces", JsonValue::makeUInt(sc.selfIntersectingFaces));
                cand.set("featurePolicy", JsonValue::makeString(AutoRemesher::isHardSurface(sc.params.featurePolicy) ? "hard-surface" : "organic"));
                JsonValue params = JsonValue::makeObject();
                params.set("sharpEdgeDegrees", JsonValue::makeFixed(sc.params.sharpEdgeDegrees, 1));
                params.set("adaptivity", JsonValue::makeFixed(sc.params.adaptivity, 2));
                params.set("anisotropy", JsonValue::makeFixed(sc.params.anisotropy, 2));
                cand.set("params", std::move(params));
                cands.push(std::move(cand));
            }
            autoSel.set("candidates", std::move(cands));
            payload.set("auto_select", std::move(autoSel));
        }
        if (options.hasPreprocessCleanup() || options.hasOutputNormalization()
            || active->preprocessCleanupStats().any() || normStats.applied
            || nullptr != weldStats) {
            payload.set("preprocess", preprocessJson(active->preprocessCleanupStats(), normStats, weldStats));
        }
        payload.set("runConfig", runConfigJson(active->appliedPostProcessFingerprint()));
        payload.set("effective_params", effectiveParamsJson(options));
        payload.set("phases", phasesJson(active->phaseTimings()));
        const std::string text = dumpJson(payload);
        if (options.json)
            emitLine(text);
        writeReportFile(options, text);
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
            printf("  flow: legacy closed-ring quad coverage %.1f%% (%zu ring components), crease %s, edge flow %s\n",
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
