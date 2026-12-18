#include "cli_check_only.h"

#include "cli_internal.h"

#include <AutoRemesher/MeshSymmetry>

#include <cstdio>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <vector>

namespace cli {

int runCheckOnly(const CheckOnlyInput& input)
{
    const Options& options = input.options;
    const std::vector<AutoRemesher::Vector3>& vertices = input.vertices;
    const std::vector<std::vector<size_t>>& triangles = input.triangles;
    const AutoRemesher::TopologyStats& inputStats = input.inputStats;
    const double analysisSeconds = input.analysisSeconds;
    const size_t materialGroupCount = input.materialGroupCount;
    const size_t objectGroupCount = input.objectGroupCount;
    const bool materialBoundariesActive = input.materialBoundariesActive;
    const bool glbInput = input.glbInput;
    const std::string& objMtlLib = input.objMtlLib;
    // Analyse and stop.  Everything below costs seconds to minutes, and a batch
    // runner asks "is this file worth remeshing, and with which flags" twenty
    // times before it asks for one remesh. No mesh is written.
    const GeometryExtent extent = measureGeometry(vertices, triangles);
    const UnitGuess unit = resolveUnit(options.unitHint, extent.diagonal);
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
                options.symmetryPlane.value_or(0.0), !options.symmetryPlane.has_value(), symmetryTolerance);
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
    if (options.json || !options.reportPath.empty()) {
        JsonValue payload = JsonValue::makeObject();
        payload.set("type", JsonValue::makeString("result"));
        payload.set("checkOnly", JsonValue::makeBool(true));
        payload.set("output", JsonValue::makeNull());
        payload.set("seconds", JsonValue::makeFixed(analysisSeconds, 3));
        JsonValue topo = JsonValue::makeObject();
        topo.set("input", topologyJson(inputStats));
        payload.set("topology", std::move(topo));
        payload.set("vertices", JsonValue::makeUInt(vertices.size()));
        payload.set("triangles", JsonValue::makeUInt(triangles.size()));
        payload.set("area", JsonValue::makeFixed(extent.area, 9));
        payload.set("volume", JsonValue::makeFixed(volumeClosed ? extent.volume : 0.0, 9));
        payload.set("volume_closed", JsonValue::makeBool(volumeClosed));
        JsonValue bbox = JsonValue::makeObject();
        JsonValue bboxMin = JsonValue::makeArray();
        bboxMin.push(JsonValue::makeFixed(extent.minimum.x(), 9));
        bboxMin.push(JsonValue::makeFixed(extent.minimum.y(), 9));
        bboxMin.push(JsonValue::makeFixed(extent.minimum.z(), 9));
        bbox.set("min", std::move(bboxMin));
        JsonValue bboxMax = JsonValue::makeArray();
        bboxMax.push(JsonValue::makeFixed(extent.maximum.x(), 9));
        bboxMax.push(JsonValue::makeFixed(extent.maximum.y(), 9));
        bboxMax.push(JsonValue::makeFixed(extent.maximum.z(), 9));
        bbox.set("max", std::move(bboxMax));
        bbox.set("diagonal", JsonValue::makeFixed(extent.diagonal, 9));
        payload.set("bbox", std::move(bbox));
        payload.set("unit_guess", JsonValue::makeString(unit.name));
        payload.set("unit_scale_to_mm", JsonValue::makeFixed(unit.scaleToMm, 9));
        payload.set("boundary_loops", JsonValue::makeUInt(inputStats.boundaryLoops));
        payload.set("boundary_edges", JsonValue::makeUInt(inputStats.boundaryEdges));
        payload.set("degenerate_edges", JsonValue::makeUInt(extent.degenerateEdges));
        payload.set("shell_count", JsonValue::makeUInt(inputStats.components));
        JsonValue groups = JsonValue::makeObject();
        groups.set("material", JsonValue::makeUInt(materialGroupCount));
        groups.set("objects", JsonValue::makeUInt(objectGroupCount));
        groups.set("material_boundaries", JsonValue::makeBool(materialBoundariesActive));
        payload.set("groups", std::move(groups));
        JsonValue uvs = JsonValue::makeObject();
        uvs.set("corners", JsonValue::makeUInt(input.inputUvCorners));
        uvs.set("mtllib", JsonValue::makeString(objMtlLib));
        payload.set("uvs", std::move(uvs));
        JsonValue adviceObj = JsonValue::makeObject();
        adviceObj.set("preset", JsonValue::makeString(advice.preset));
        adviceObj.set("weld_patches", JsonValue::makeBool(advice.weldPatches));
        adviceObj.set("projected_caps", JsonValue::makeBool(advice.projectedCaps));
        adviceObj.set("expect_holes", JsonValue::makeBool(advice.expectHoles));
        adviceObj.set("sharp_edge_share", JsonValue::makeFixed(advice.sharpEdgeShare, 4));
        adviceObj.set("longest_boundary_loop", JsonValue::makeUInt(advice.longestBoundaryLoop));
        adviceObj.set("reason", JsonValue::makeString(advice.reason));
        payload.set("advice", std::move(adviceObj));
        JsonValue sym = JsonValue::makeObject();
        sym.set("tolerance", JsonValue::makeFixed(symmetryTolerance, 9));
        sym.set("auto_axis", JsonValue::makeBool(options.symmetryAxis <= 0));
        sym.set("verdict", JsonValue::makeString(symmetryVerdict));
        JsonValue axes = JsonValue::makeArray();
        for (const AxisSymmetry& entry : axisSymmetries) {
            const AutoRemesher::SymmetryCheck& check = entry.check;
            JsonValue ax = JsonValue::makeObject();
            ax.set("axis", JsonValue::makeString(symmetryAxisName(entry.axis)));
            ax.set("plane", JsonValue::makeFixed(check.plane, 6));
            ax.set("match_pct", JsonValue::makeFixed(check.matchPct, 3));
            ax.set("matched", JsonValue::makeUInt(check.matchedVertices));
            ax.set("considered", JsonValue::makeUInt(check.consideredVertices));
            ax.set("max_deviation", JsonValue::makeFixed(check.maxDeviation, 9));
            ax.set("mean_deviation", JsonValue::makeFixed(check.meanDeviation, 9));
            axes.push(std::move(ax));
        }
        sym.set("axes", std::move(axes));
        payload.set("symmetry", std::move(sym));
        payload.set("runConfig", runConfigJson(0));
        payload.set("effective_params", effectiveParamsJson(options));
        if (nullptr != input.cleanup) {
            // #190: the repaired topology is in the "input" block above, so this
            // block has to say what changed to produce it; a caller comparing it
            // against the file would otherwise read the repair as a measurement.
            payload.set("preprocess", preprocessJson(*input.cleanup, OutputNormalizationStats {}, nullptr));
        }
        if (const int exitCode = emitResult(options, payload))
            return exitCode;
    }
    if (!options.quiet && !options.json) {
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
        const size_t uvCorners = input.inputUvCorners;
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

} // namespace cli
