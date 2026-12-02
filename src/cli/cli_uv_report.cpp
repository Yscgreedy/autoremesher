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

} // namespace cli
