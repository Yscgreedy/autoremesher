#include "cli_report.h"

#include <iomanip>
#include <sstream>

namespace cli {

std::string uvMaterialStatsJson(const AutoRemesher::UvStats& stats)
{
    if (stats.byMaterial.empty())
        return "null";
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out << "[";
    for (size_t i = 0; i < stats.byMaterial.size(); ++i) {
        const AutoRemesher::UvMaterialStats& entry = stats.byMaterial[i];
        if (i > 0)
            out << ",";
        out << "{\"material\":" << entry.material
            << ",\"faces\":" << entry.faces
            << ",\"area\":" << std::setprecision(6) << entry.area
            << ",\"overlap_pct\":" << std::setprecision(4) << entry.overlapPct
            << ",\"texel_per_quad\":" << std::setprecision(2) << entry.texelPerQuad
            << ",\"bakeable\":" << (entry.bakeable ? "true" : "false") << "}";
    }
    out << "]";
    return out.str();
}

std::string upsampleJson(const AutoRemesher::UpsampleStats& stats)
{
    std::ostringstream out;
    out << "{\"applied\":" << (stats.applied() ? "true" : "false")
        << ",\"mode\":\"" << (AutoRemesher::UpsampleMode::Phong == stats.mode ? "phong" : "loop") << "\""
        << ",\"levels\":" << stats.levels
        << ",\"islandsSubdivided\":" << stats.islandsSubdivided
        << ",\"islandsCapped\":" << stats.islandsCapped
        << ",\"trianglesBefore\":" << stats.trianglesBefore
        << ",\"trianglesAfter\":" << stats.trianglesAfter
        << ",\"creaseEdges\":" << stats.creaseEdges
        << ",\"filteredTriangles\":" << stats.filteredTriangles
        << ",\"bowtieVertices\":" << stats.bowtieVertices
        << ",\"limitedByBudget\":" << (stats.limitedByBudget ? "true" : "false") << "}";
    return out.str();
}

// #106: the acceptance number for the SubD limit fit.  before/after are the same
// measurement - the cage subdivided one Catmull-Clark level, every refined vertex to
// the nearest place on the input high-poly - so a caller can judge the fit without
// re-running anything, and a regression shows up as after >= before.
std::string subdLimitFitJson(const AutoRemesher::SubdLimitFitStats& stats)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out << "{\"applied\":" << (stats.applied ? "true" : "false")
        << ",\"iterations\":" << stats.iterations
        << ",\"damping\":" << std::setprecision(3) << stats.damping
        << ",\"featureDegrees\":" << std::setprecision(3) << stats.featureDegrees
        << ",\"vertices\":" << stats.vertices
        << ",\"movedVertices\":" << stats.movedVertices
        << ",\"pinnedVertices\":" << stats.pinnedVertices
        << ",\"boundaryEdges\":" << stats.boundaryEdges
        << ",\"creaseEdges\":" << stats.creaseEdges
        << ",\"nonManifoldEdges\":" << stats.nonManifoldEdges
        << ",\"skippedProjections\":" << stats.skippedProjections
        << ",\"clampedVertices\":" << stats.clampedVertices
        << ",\"diagonal\":" << std::setprecision(9) << stats.diagonal
        << ",\"maxDisplacement\":" << std::setprecision(9) << stats.maxDisplacement
        << ",\"meanDisplacement\":" << std::setprecision(9) << stats.meanDisplacement
        // The pairs a reviewer reads: rms and max of one Catmull-Clark level against
        // the input, before and after the fit.  percent_of_diagonal is the same
        // number normalised, which is the only form comparable across models.
        << ",\"before\":{\"samples\":" << stats.beforeSubdivision.samples
        << ",\"mean\":" << std::setprecision(9) << stats.beforeSubdivision.mean
        << ",\"rms\":" << std::setprecision(9) << stats.beforeSubdivision.rms
        << ",\"p95\":" << std::setprecision(9) << stats.beforeSubdivision.p95
        << ",\"max\":" << std::setprecision(9) << stats.beforeSubdivision.max << "}"
        << ",\"after\":{\"samples\":" << stats.afterSubdivision.samples
        << ",\"mean\":" << std::setprecision(9) << stats.afterSubdivision.mean
        << ",\"rms\":" << std::setprecision(9) << stats.afterSubdivision.rms
        << ",\"p95\":" << std::setprecision(9) << stats.afterSubdivision.p95
        << ",\"max\":" << std::setprecision(9) << stats.afterSubdivision.max << "}";
    if (stats.diagonal > 1e-20 && stats.beforeSubdivision.samples > 0 && stats.afterSubdivision.samples > 0) {
        const double scale = 100.0 / stats.diagonal;
        out << ",\"rms_before_pct_diag\":" << std::setprecision(4) << stats.beforeSubdivision.rms * scale
            << ",\"rms_after_pct_diag\":" << std::setprecision(4) << stats.afterSubdivision.rms * scale
            << ",\"improvement_pct\":" << std::setprecision(2)
            << (stats.beforeSubdivision.rms > 0.0
                       ? (1.0 - stats.afterSubdivision.rms / stats.beforeSubdivision.rms) * 100.0
                       : 0.0);
    }
    out << "}";
    return out.str();
}

} // namespace cli
