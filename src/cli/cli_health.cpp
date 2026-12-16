#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/Vector3>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <numbers>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "cli_report.h"

namespace cli {

void reportTargetHealth(const Options& options, size_t requested, size_t actual,
    const AutoRemesher::HoleStats& holes,
    std::vector<std::string>* suggestions)
{
    if (holes.ignored > 0) {
        std::ostringstream message;
        message << holes.ignored
                << " hole(s) were left open";
        if (holes.openBoundaryLoopsSkipped > 0) {
            // Not every open loop is a missed hole: on an open mesh the loops that
            // follow the input's own border are the shape and must stay open.  Say
            // both numbers so the warning is not read as "the extractor failed".
            message << " (" << holes.openBoundaryLoopsSkipped
                    << " of them follow the input's own border and are meant to stay open)";
        }
        message << ": a boundary loop longer than 65 edges is only sealed "
                << "with --projected-caps, or automatically when the input was closed "
                << "(--no-seal-closed-holes turns that off)";
        emitWarning(options, "holes_left_open", message.str(), (long long)holes.ignored);
    }
    if (requested > 0) {
        const double error = ((double)actual - (double)requested) / (double)requested;
        if (std::fabs(error) > 0.10) {
            std::ostringstream message;
            message.setf(std::ios::fixed);
            message.precision(1);
            message << "actual quads " << actual << " vs requested " << requested
                    << " (" << (error * 100.0) << "%)";
            if (options.exactTargetQuads)
                message << "; the exact path missed its +/-5% window on this input";
            else
                message << "; --exact-target-quads solves the cover scale from the budget "
                        << "and lands within about +/-5%";
            emitWarning(options, "target_quads_off", message.str(), (long long)actual);
        }
    }
}

// A small budget cannot land its count: below about 12000 the cover has too few
// faces to solve a scale against, and the result overshoots.  The consumer asked
// for this to be said out loud, with the number the run actually produced, so a
// 1500 that came back at 1666 is a known limit instead of a bug report.
void reportBudgetOvershoot(const Options& options, size_t requested, size_t faces,
    std::vector<std::string>* suggestions)
{
    if (0 == requested || requested >= 12000 || 0 == faces)
        return;
    const double overshoot = ((double)faces - (double)requested) / (double)requested;
    if (overshoot <= 0.08)
        return;
    std::ostringstream message;
    message.setf(std::ios::fixed);
    message.precision(1);
    message << "budget overshoot: " << faces << " face(s) for a " << requested
            << " budget (+" << (overshoot * 100.0) << "%). Below about 12000 the cover cannot "
            << "land the count; a 20000 target comes back at -2.3% and can be decimated afterwards";
    const std::string suggestion = "run --target-quads 20000 then decimate; small budgets overshoot by design";
    emitWarning(options, "budget_overshoot", message.str(), (long long)faces, suggestion);
    if (nullptr != suggestions)
        suggestions->push_back(suggestion);
}

// R1: the two layout warnings, each with the number that makes it actionable and
// the switch that fixes it.  The suggestion strings ride on the warning events and
// in result.suggestions, so a batch runner sees them once, in order.
void reportUvHealth(const Options& options, bool haveUvStats, const AutoRemesher::UvStats& stats,
    const char* packItems, std::vector<std::string>* suggestions,
    const AutoRemesher::UvPackResult& pack)
{
    if (!haveUvStats)
        return;
    if (0 == strcmp(packItems, "face") && stats.islands > 10000) {
        std::ostringstream message;
        message.setf(std::ios::fixed);
        message.precision(1);
        message << "seam on every edge: --uv-pack-items face gave each of the " << stats.islands
                << " islands its own box, so the layout has " << stats.seams << " seam edge(s) ("
                << stats.seamsPer1kFaces << " per 1000 faces). A texture painted across the "
                << "surface shows a border on every face; --uv-pack-items chart cuts only where the "
                << "cover changes chart";
        const std::string suggestion = "use --uv-pack-items chart when a texture has to cross "
                                       "faces; face packing is for per-face materials and single-face bakes";
        emitWarning(options, "seam_on_every_edge", message.str(), (long long)stats.seams, suggestion);
        if (nullptr != suggestions)
            suggestions->push_back(suggestion);
    }
    // R21: the seam budget is a hard constraint, so breaking it is a warning even
    // when the overlap target was met - "overlapTargetReached: true" used to be the
    // only thing said about a layout with 842 seams per 1000 faces.  The message
    // names which side gave way, because the two need different responses: a chart
    // cut that is over budget needs a coarser cover, a repair that spent the budget
    // needs --uv-pack-repairs lowered.
    if (pack.seamBudgetExceeded) {
        std::ostringstream message;
        message.setf(std::ios::fixed);
        message.precision(1);
        message << "seam budget exceeded: " << pack.seams << " seam edge(s), "
                << pack.seamsPer1kFaces << " per 1000 faces against a budget of "
                << AutoRemesher::UvSeamBudgetPer1kFaces << " (+"
                << pack.seamBudgetOvershootPct << "%); overlap "
                << pack.overlapAfter << "% vs target " << pack.overlapTarget << "% ("
                << (pack.overlapTargetReached ? "target reached" : "target missed") << ")";
        if (pack.seamBudgetDecision == "chart_cut_over_budget") {
            message << "; the chart cut alone already costs " << pack.firstAttemptSeamsPer1k
                    << " per 1000 faces before any repair, so the cuts, not the packing, are the "
                       "cause - the seam budget gives way and the overlap target is reported as it is";
            const std::string suggestion = "raise the quad budget or lower --adaptivity so the cover "
                                           "cuts fewer charts, or accept the cost and pass a coarser "
                                           "--target-quads: the budget counts chart seams, and a chart "
                                           "cut cannot be repaired back under it";
            emitWarning(options, "seam_budget_exceeded", message.str(),
                (long long)pack.seamsPer1kFaces, suggestion);
            if (nullptr != suggestions)
                suggestions->push_back(suggestion);
        } else {
            message << "; the seam budget is the one that gave way";
            const std::string suggestion = "lower --uv-pack-repairs so the repair stops cutting "
                                           "before the seam budget, or use --uv-pack-items chart with a "
                                           "larger --target-quads so the charts are bigger and fewer";
            emitWarning(options, "seam_budget_exceeded", message.str(),
                (long long)pack.seamsPer1kFaces, suggestion);
            if (nullptr != suggestions)
                suggestions->push_back(suggestion);
        }
    }
    if (0 == strcmp(packItems, "chart") && stats.overlapPct > 1.0) {
        std::ostringstream message;
        message.setf(std::ios::fixed);
        message.precision(1);
        message << "chart overlap high: " << stats.overlapPct
                << "% of the covered UV cells are claimed by more than one face ("
                << pack.packedCharts << " packed chart(s), " << stats.islands
                << " measured island(s)), so those "
                << "texels smear in a bake";
        const std::string suggestion = "raise --uv-pack-repairs (each extra pass splits the faces "
                                       "that overlapped and repacks) or use --uv-pack-items face";
        emitWarning(options, "chart_overlap_high", message.str(), (long long)stats.overlapPct,
            suggestion);
        if (nullptr != suggestions)
            suggestions->push_back(suggestion);
    }
}

// R4: a shell that splits off is the failure a modelling workflow notices first,
// and the retry that fixes it is one flag away.  The message names the measured
// numbers rather than the rule, because "2 shells" alone does not say whether a
// weld would have helped.
void reportShellHealth(const Options& options, size_t inputComponents, size_t outputShells,
    std::vector<std::string>* suggestions)
{
    if (outputShells <= 1)
        return;
    std::ostringstream message;
    message << "output has " << outputShells << " shell(s) (extraction gave " << inputComponents
            << " island(s)): the surface is not connected, so a bake, a smoothing pass and a "
            << "deform all split with it";
    const std::string suggestion = "retry --anisotropy 0.5: measured 2 shells / 3 boundary loops -> "
                                   "1 shell / 0 boundaries, crease coverage 69.8% -> 76.0%, 13% faster";
    emitWarning(options, "shell_split", message.str(), (long long)outputShells, suggestion);
    if (nullptr != suggestions)
        suggestions->push_back(suggestion);
}

// R9: the ring metric is the one number that is not linear in the defect count.
// A ring closes only when every face on it is a quad shared on both sides, so a
// single leftover triangle anywhere on a loop that wraps the whole shell opens it:
// measured 2.8% closed at 568 non-quads on 29,204 quads, and 2.5% at 16 non-quads
// on 31,572 - fewer defects, longer rings, same reading.  Saying that here is the
// difference between "the tool cannot close rings" and "this is what closes them".
void reportRingHealth(const Options& options, const AutoRemesher::FlowStats& flow,
    size_t nonQuads, std::vector<std::string>* suggestions)
{
    if (0 == flow.quadFaces || flow.ringClosedFacePct >= 60.0)
        return;
    std::ostringstream message;
    message.setf(std::ios::fixed);
    message.precision(1);
    message << "ring closure low: " << flow.ringClosedFacePct << "% of the " << flow.quadFaces
            << " quad(s) sit in a closed edge ring (" << flow.ringComponents << " ring(s), "
            << flow.openSteps << " open step(s))";
    if (nonQuads > 0) {
        message << "; " << nonQuads
                << " face(s) are not quads, and every edge they share with a quad is where a ring "
                   "stops, so the count has to reach 0 before the percentage can reach the target";
    }
    const std::string suggestion = nonQuads > 0
        ? "rings close only on an all-quad, watertight shell: pair the leftover triangles and "
          "pentagons (--local-remesh runs the patch requadrangulation) before reading this number"
        : "all faces are already quads; open rings remain only where boundary loops or crossed "
          "singularity twists interrupt quad strips";
    emitWarning(options, "ring_closure_low", message.str(), (long long)flow.ringClosedFacePct,
        suggestion);
    if (nullptr != suggestions)
        suggestions->push_back(suggestion);
}

// What --check-only recommends, and why.  The point of the advice block is that
// a batch runner does not have to pay for a full remesh to find out that the
// file it was handed needs --projected-caps: every field here is derived from the
// input alone, and the reason string is what a human reads when the advice
// disagrees with their own judgement.

Advisory buildAdvisory(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles,
    const AutoRemesher::TopologyStats& stats)
{
    Advisory advice;
    advice.weldPatches = stats.components > 1;
    advice.expectHoles = stats.boundaryLoops > 0;

    // One pass over the triangle edges: dihedral angle for the crease share, and
    // the boundary edge graph for the longest open loop.
    std::map<std::pair<size_t, size_t>, std::vector<size_t>> edgeTriangles;
    std::vector<AutoRemesher::Vector3> faceNormals(triangles.size());
    for (size_t index = 0; index < triangles.size(); ++index) {
        const auto& triangle = triangles[index];
        if (triangle.size() < 3)
            continue;
        const AutoRemesher::Vector3& a = vertices[triangle[0]];
        const AutoRemesher::Vector3& b = vertices[triangle[1]];
        const AutoRemesher::Vector3& c = vertices[triangle[2]];
        AutoRemesher::Vector3 normal = AutoRemesher::Vector3::crossProduct(b - a, c - a);
        const double length = normal.length();
        faceNormals[index] = length > 0.0 ? normal * (1.0 / length) : AutoRemesher::Vector3();
        for (size_t i = 0; i < 3; ++i) {
            const size_t first = triangle[i];
            const size_t second = triangle[(i + 1) % 3];
            const auto edge = first < second ? std::make_pair(first, second)
                                             : std::make_pair(second, first);
            edgeTriangles[edge].push_back(index);
        }
    }
    size_t measuredEdges = 0;
    size_t sharpEdges = 0;
    std::map<size_t, std::vector<size_t>> boundaryNeighbors;
    for (const auto& [edgeKey, triList] : edgeTriangles) {
        if (triList.size() > 2)
            continue;
        ++measuredEdges;
        if (2 == triList.size()) {
            const double cosine = AutoRemesher::Vector3::dotProduct(
                faceNormals[triList[0]], faceNormals[triList[1]]);
            const double degrees = std::acos(std::clamp(cosine, -1.0, 1.0)) * 180.0 / std::numbers::pi;
            if (degrees > 40.0)
                ++sharpEdges;
        } else {
            boundaryNeighbors[edgeKey.first].push_back(edgeKey.second);
            boundaryNeighbors[edgeKey.second].push_back(edgeKey.first);
        }
    }
    advice.sharpEdgeShare = measuredEdges > 0 ? (double)sharpEdges / (double)measuredEdges : 0.0;
    // A crease-heavy model wants the hard-surface point: the preset marks more
    // edges sharp and lets density follow curvature less, which is what keeps flat
    // panels evenly dense.
    advice.preset = advice.sharpEdgeShare > 0.05 ? "hard-surface" : "organic";

    // Longest boundary walk, by degree-2 chaining: the graded hole filler gives up
    // above 65 edges unless projected caps are allowed, so that number is the
    // advice threshold, not a guess.
    std::set<size_t> visited;
    for (const auto& [startVertex, neighbors] : boundaryNeighbors) {
        (void)neighbors;
        if (visited.contains(startVertex))
            continue;
        size_t length = 0;
        size_t current = startVertex;
        while (!visited.contains(current)) {
            visited.insert(current);
            ++length;
            size_t next = current;
            bool advanced = false;
            for (const size_t candidate : boundaryNeighbors[current]) {
                if (!visited.contains(candidate)) {
                    next = candidate;
                    advanced = true;
                    break;
                }
            }
            if (!advanced)
                break;
            current = next;
        }
        advice.longestBoundaryLoop = std::max(advice.longestBoundaryLoop, length);
    }
    advice.projectedCaps = advice.longestBoundaryLoop > 65;

    std::ostringstream reason;
    reason.setf(std::ios::fixed);
    reason.precision(1);
    if (advice.expectHoles)
        reason << stats.boundaryLoops << " open boundary loop(s), longest " << advice.longestBoundaryLoop
               << " edge(s); the output keeps a boundary unless the hole is small enough to fill";
    else
        reason << "closed shell, no boundary to fill";
    if (advice.weldPatches)
        reason << "; " << stats.components
               << " component(s) means each is remeshed as its own island, so --weld-patches keeps them joined";
    if (advice.projectedCaps)
        reason << "; a loop above 65 edges is only sealed with --projected-caps";
    reason << "; " << sharpEdges << " of " << measuredEdges << " edges are creases, preset "
           << advice.preset;
    advice.reason = reason.str();
    return advice;
}

} // namespace cli
