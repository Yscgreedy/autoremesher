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
    // times before it asks for one remesh.  Nothing is written: the point of
    // the mode is that it cannot leave a half-described artifact behind.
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
                << input.inputUvCorners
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
