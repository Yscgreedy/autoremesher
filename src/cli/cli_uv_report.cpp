#include "cli_report.h"

namespace cli {

JsonValue uvMaterialStatsJson(const AutoRemesher::UvStats& stats)
{
    if (stats.byMaterial.empty())
        return JsonValue::makeNull();
    JsonValue out = JsonValue::makeArray();
    for (const AutoRemesher::UvMaterialStats& entry : stats.byMaterial) {
        JsonValue item = JsonValue::makeObject();
        item.set("material", JsonValue::makeInt(entry.material));
        item.set("faces", JsonValue::makeUInt(entry.faces));
        item.set("area", JsonValue::makeFixed(entry.area, 6));
        item.set("overlap_pct", JsonValue::makeFixed(entry.overlapPct, 4));
        item.set("texel_per_quad", JsonValue::makeFixed(entry.texelPerQuad, 2));
        item.set("bakeable", JsonValue::makeBool(entry.bakeable));
        out.push(std::move(item));
    }
    return out;
}

JsonValue upsampleJson(const AutoRemesher::UpsampleStats& stats)
{
    JsonValue out = JsonValue::makeObject();
    out.set("applied", JsonValue::makeBool(stats.applied()));
    out.set("mode", JsonValue::makeString(AutoRemesher::UpsampleMode::Phong == stats.mode ? "phong" : "loop"));
    out.set("levels", JsonValue::makeInt(stats.levels));
    out.set("islandsSubdivided", JsonValue::makeUInt(stats.islandsSubdivided));
    out.set("islandsCapped", JsonValue::makeUInt(stats.islandsCapped));
    out.set("trianglesBefore", JsonValue::makeUInt(stats.trianglesBefore));
    out.set("trianglesAfter", JsonValue::makeUInt(stats.trianglesAfter));
    out.set("creaseEdges", JsonValue::makeUInt(stats.creaseEdges));
    out.set("filteredTriangles", JsonValue::makeUInt(stats.filteredTriangles));
    out.set("bowtieVertices", JsonValue::makeUInt(stats.bowtieVertices));
    out.set("limitedByBudget", JsonValue::makeBool(stats.limitedByBudget));
    return out;
}

// #106: the acceptance number for the SubD limit fit.  before/after are the same
// measurement - the cage subdivided one Catmull-Clark level, every refined vertex to
// the nearest place on the input high-poly - so a caller can judge the fit without
// re-running anything, and a regression shows up as after >= before.
JsonValue subdLimitFitJson(const AutoRemesher::SubdLimitFitStats& stats)
{
    const auto makeSubdivBlock = [](const AutoRemesher::SubdLimitDeviation& sub) {
        JsonValue block = JsonValue::makeObject();
        block.set("samples", JsonValue::makeUInt(sub.samples));
        block.set("mean", JsonValue::makeFixed(sub.mean, 9));
        block.set("rms", JsonValue::makeFixed(sub.rms, 9));
        block.set("p95", JsonValue::makeFixed(sub.p95, 9));
        block.set("max", JsonValue::makeFixed(sub.max, 9));
        return block;
    };

    JsonValue out = JsonValue::makeObject();
    out.set("applied", JsonValue::makeBool(stats.applied));
    out.set("iterations", JsonValue::makeInt(stats.iterations));
    out.set("damping", JsonValue::makeFixed(stats.damping, 3));
    out.set("featureDegrees", JsonValue::makeFixed(stats.featureDegrees, 3));
    out.set("vertices", JsonValue::makeUInt(stats.vertices));
    out.set("movedVertices", JsonValue::makeUInt(stats.movedVertices));
    out.set("pinnedVertices", JsonValue::makeUInt(stats.pinnedVertices));
    out.set("boundaryEdges", JsonValue::makeUInt(stats.boundaryEdges));
    out.set("creaseEdges", JsonValue::makeUInt(stats.creaseEdges));
    out.set("nonManifoldEdges", JsonValue::makeUInt(stats.nonManifoldEdges));
    out.set("skippedProjections", JsonValue::makeUInt(stats.skippedProjections));
    out.set("clampedVertices", JsonValue::makeUInt(stats.clampedVertices));
    out.set("diagonal", JsonValue::makeFixed(stats.diagonal, 9));
    out.set("maxDisplacement", JsonValue::makeFixed(stats.maxDisplacement, 9));
    out.set("meanDisplacement", JsonValue::makeFixed(stats.meanDisplacement, 9));
    out.set("before", makeSubdivBlock(stats.beforeSubdivision));
    out.set("after", makeSubdivBlock(stats.afterSubdivision));
    if (stats.diagonal > 1e-20 && stats.beforeSubdivision.samples > 0 && stats.afterSubdivision.samples > 0) {
        const double scale = 100.0 / stats.diagonal;
        out.set("rms_before_pct_diag", JsonValue::makeFixed(stats.beforeSubdivision.rms * scale, 4));
        out.set("rms_after_pct_diag", JsonValue::makeFixed(stats.afterSubdivision.rms * scale, 4));
        out.set("improvement_pct",
            JsonValue::makeFixed(stats.beforeSubdivision.rms > 0.0
                    ? (1.0 - stats.afterSubdivision.rms / stats.beforeSubdivision.rms) * 100.0
                    : 0.0,
                2));
    }
    return out;
}

} // namespace cli
