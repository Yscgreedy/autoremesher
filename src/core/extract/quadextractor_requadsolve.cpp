/*
 *  Copyright (c) 2026 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved. 
 *
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:
 *
 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */

// Quadrangulation search for the requadrangulation pass and the commit that puts
// a solution back into the mesh: the per quad geometric test with its refusal
// counters, the memoised chord search, the interior fan option, the valence floor
// that guards the commit, the commit itself and the patch growth that follows a
// refusal.

#include <algorithm>
#include <cmath>
#include <core/base/logging.h>
#include <core/extract/quadextractor_impl.h>
#include <core/extract/quadextractor_internal.h>
#include <core/extract/quadextractor_requad_internal.h>
#include <cstdint>
#include <limits>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace AutoRemesher {

// The same geometric test the re-pairing uses: convex, not folded, close to
// planar.  Its result doubles as the quality term, so a patch that could be
// quadrangulated in several ways prefers the rounder one.
double QuadExtractor::Impl::requadQuadCost(RequadState& state, size_t a, size_t b, size_t c, size_t d)
{
    using namespace requad_detail;
    const std::vector<size_t> face { a, b, c, d };
    for (size_t i = 0; i < 4; ++i)
        for (size_t j = i + 1; j < 4; ++j)
            if (face[i] == face[j]) {
                ++state.rejectDuplicate;
                return kInvalidCost;
            }
    // Every edge the new quad would own has to be either new, on the patch
    // boundary, or an edge the patch is about to delete.  Reusing an edge
    // that survives outside the patch would give it a third owner
    const auto reusable = [&](size_t u, size_t v) {
        const RequadEdge key = requadEdgeOf(u, v);
        if (!state.edgeFaces.contains(key))
            return true;
        return state.patchBoundaryEdges.contains(key)
            || state.patchInteriorEdges.contains(key);
    };
    const size_t ring[4] { a, b, c, d };
    for (size_t i = 0; i < 4; ++i)
        if (!reusable(ring[i], ring[(i + 1) % 4])) {
            ++state.rejectEdge;
            return kInvalidCost;
        }
    if (!reusable(a, c) || !reusable(b, d)) {
        ++state.rejectEdge;
        return kInvalidCost;
    }
    const Vector3& p0 = output.vertices[a];
    const Vector3& p1 = output.vertices[b];
    const Vector3& p2 = output.vertices[c];
    const Vector3& p3 = output.vertices[d];
    Vector3 normal;
    normal += Vector3::crossProduct(p1 - p0, p2 - p0);
    normal += Vector3::crossProduct(p2 - p0, p3 - p0);
    const double normalLength = normal.length();
    if (!(normalLength > 1e-30)) {
        ++state.rejectNormal;
        return kInvalidCost;
    }
    const Vector3 unitNormal = normal / normalLength;
    const Vector3 corners[4] { p0, p1, p2, p3 };
    double minimumSine = 1.0;
    double perimeter = 0.0;
    double reflexCost = 0.0;
    for (size_t i = 0; i < 4; ++i) {
        const Vector3& previous = corners[(i + 3) % 4];
        const Vector3& current = corners[i];
        const Vector3& next = corners[(i + 1) % 4];
        const Vector3 incoming = current - previous;
        const Vector3 outgoing = next - current;
        perimeter += outgoing.length();
        const double scale = incoming.length() * outgoing.length();
        const Vector3 corner = Vector3::crossProduct(incoming, outgoing);
        const double cornerLength = corner.length();
        const double reflex = cornerLength > 0.0
            ? -Vector3::dotProduct(corner, unitNormal) / cornerLength
            : 0.0;
        if (reflex > kReflexAllowance) {
            ++state.rejectReflex;
            return kInvalidCost;
        }
        if (reflex > 0.0)
            reflexCost += reflex;
        if (scale > 0.0)
            minimumSine = std::min(minimumSine, cornerLength / scale);
    }
    const double averageEdge = perimeter * 0.25;
    if (!(averageEdge > 1e-30) || minimumSine < kSineLimit) {
        ++state.rejectSine;
        return kInvalidCost;
    }
    // A quad whose area is a hundredth of its own edge square is a sliver: it
    // passes the corner test but shows up as a degenerate face downstream
    if (0.5 * normalLength < 0.01 * averageEdge * averageEdge) {
        ++state.rejectSine;
        return kInvalidCost;
    }
    const Vector3 center = (p0 + p1 + p2 + p3) * 0.25;
    double planarity = 0.0;
    for (size_t i = 0; i < 4; ++i)
        planarity = std::max(planarity,
            std::fabs(Vector3::dotProduct(corners[i] - center, unitNormal)));
    if (planarity > averageEdge * kPlanarityLimit) {
        ++state.rejectPlanarity;
        return kInvalidCost;
    }
    if (ctrl.options.maximumAspect > 0.0 && detail::quadAspectRatio(p0, p1, p2, p3) > ctrl.options.maximumAspect) {
        ++state.rejectSine;
        return kInvalidCost;
    }
    // Round, near square quads cost less than slivers, and a reflex corner is
    // paid for on top so a straight version of the same patch still wins
    return (1.0 - minimumSine) + planarity / averageEdge + 4.0 * reflexCost;
}

double QuadExtractor::Impl::requadSolvePolygon(RequadState& state, const std::vector<size_t>& polygon,
    std::vector<std::vector<size_t>>& out)
{
    using namespace requad_detail;
    const size_t length = polygon.size();
    const uint64_t key = requadPolygonKey(polygon);
    if (const auto memoIt = state.polygonMemo.find(key); state.polygonMemo.end() != memoIt) {
        const auto& [memoCost, memoQuads] = memoIt->second;
        out.insert(out.end(), memoQuads.begin(), memoQuads.end());
        return memoCost;
    }
    if (4 == length) {
        const double cost = requadQuadCost(state, polygon[0], polygon[1], polygon[2],
            polygon[3]);
        if (cost < kInvalidCost)
            out.push_back(polygon);
        return cost;
    }
    double best = kInvalidCost;
    std::vector<std::vector<size_t>> bestHere;
    // A chord splits an even cycle of length L into two even cycles of length
    // d+1 and L-d+1, and a cycle of four corners is one quad.  The sub-polygons
    // are carried as corner lists instead of (start, length) offsets: once a
    // chord's second side wraps past the original start, the offsets no longer
    // describe a contiguous arc of the global loop, which silently produced
    // quads that reused corners the sub-polygon did not own and left the patch
    // boundary partly uncovered.
    for (size_t split = 3; split + 3 <= length; split += 2) {
        std::vector<size_t> first(polygon.begin(),
            polygon.begin() + (std::ptrdiff_t)split + 1);
        std::vector<size_t> second(
            polygon.begin() + (std::ptrdiff_t)split, polygon.end());
        second.push_back(polygon[0]);
        std::vector<std::vector<size_t>> firstQuads;
        std::vector<std::vector<size_t>> secondQuads;
        const double firstCost = requadSolvePolygon(state, first, firstQuads);
        if (firstCost >= kInvalidCost)
            continue;
        const double secondCost = requadSolvePolygon(state, second, secondQuads);
        if (secondCost >= kInvalidCost)
            continue;
        if (firstCost + secondCost < best) {
            best = firstCost + secondCost;
            bestHere = firstQuads;
            bestHere.insert(bestHere.end(), secondQuads.begin(),
                secondQuads.end());
        }
    }
    // Interior-vertex option: one new point in the middle of this polygon and
    // len/2 quads fanned around it.  Every quad then spans two boundary edges and
    // one radial edge, so nothing has to cut across the patch and no chord can hit
    // an edge that survives outside it.  A centre of valence four is free, valence
    // three or five is a new singularity and is paid for.
    if (kFanEnabled && length >= 6 && length <= kFanMaxCorners && 0 == length % 2) {
        Vector3 center;
        Vector2 centerUv;
        for (const size_t vertex : polygon) {
            center += output.vertices[vertex];
            centerUv = centerUv + remeshedVertexUv(vertex);
        }
        center /= (double)length;
        centerUv = centerUv * (1.0 / (double)length);
        double radius = 0.0;
        for (size_t i = 0; i < length; ++i) {
            const Vector3 edge
                = output.vertices[polygon[(i + 1) % length]]
                - output.vertices[polygon[i]];
            radius = std::max(radius, edge.length());
        }
        Vector3 projected;
        if (radius > 0.0
            && projectPointToSource(center, radius * 2.0, &projected))
            center = projected;
        // A fan centre is the average of the polygon it fans
        const size_t centerVertex = appendRemeshedVertex(center, centerUv);
        const double centerValence = (double)(length / 2);
        double fanCost = kFanValenceWeight
            * (centerValence - 4.0) * (centerValence - 4.0);
        std::vector<std::vector<size_t>> fanQuads;
        fanQuads.reserve(length / 2);
        for (size_t i = 0; i < length; i += 2) {
            const double cost = requadQuadCost(state, centerVertex, polygon[i],
                polygon[(i + 1) % length], polygon[(i + 2) % length]);
            if (cost >= kInvalidCost) {
                fanCost = kInvalidCost;
                break;
            }
            fanCost += cost;
            fanQuads.push_back({ centerVertex, polygon[i],
                polygon[(i + 1) % length], polygon[(i + 2) % length] });
        }
        if (fanCost < kInvalidCost && fanCost < best
            && fanQuads.size() * 4 == length * 2) {
            best = fanCost;
            bestHere = std::move(fanQuads);
        } else {
            truncateRemeshedVertices(centerVertex);
        }
    }
    if (best < kInvalidCost)
        out.insert(out.end(), bestHere.begin(), bestHere.end());
    state.polygonMemo.emplace(key, std::make_pair(best, bestHere));
    return best;
}

// Replacing the patch drops every patch edge that the new quads do not recreate.
// A boundary vertex that loses all but its two loop edges ends up valence two, a
// degenerate corner, so such a solution is refused here instead of being handed
// to the later passes to undo.
bool QuadExtractor::Impl::requadValenceKept(RequadState& state)
{
    using namespace requad_detail;
    if (0 == kMinimumVertexValence)
        return true;
    const auto& boundaryLoop = state.boundaryLoop;
    std::unordered_map<size_t, size_t> patchDegree;
    for (const auto& [firstVert, secondVert] : state.patchEdgeSet) {
        ++patchDegree[firstVert];
        ++patchDegree[secondVert];
    }
    std::unordered_map<size_t, std::unordered_set<size_t>> keptNeighbors;
    for (const auto& face : state.bestQuads) {
        for (size_t i = 0; i < face.size(); ++i) {
            const size_t a = face[i];
            const size_t b = face[(i + 1) % face.size()];
            keptNeighbors[a].insert(b);
            keptNeighbors[b].insert(a);
        }
    }
    for (const size_t vertex : boundaryLoop) {
        const size_t before = vertex < state.vertexValence.size()
            ? state.vertexValence[vertex]
            : patchDegree[vertex];
        const size_t lost = patchDegree[vertex];
        const size_t kept = keptNeighbors[vertex].size();
        const long long after = (long long)before - (long long)lost
            + (long long)kept;
        if (after < (long long)kMinimumVertexValence)
            return false;
    }
    return true;
}

void QuadExtractor::Impl::requadCommitPatch(RequadState& state, size_t corners)
{
    using namespace requad_detail;
    for (const size_t faceIndex : state.patchFaces)
        requadIndexDropFace(state, faceIndex);
    for (const size_t faceIndex : state.patchFaces)
        output.polygons[faceIndex].clear();
    const size_t firstNewFace = output.polygons.size();
    for (auto& face : state.bestQuads)
        output.polygons.push_back(std::move(face));
    for (size_t faceIndex = firstNewFace; faceIndex < output.polygons.size();
         ++faceIndex)
        requadIndexAddFace(state, faceIndex);
    for (const size_t vertex : state.boundaryLoop)
        state.touchedVertices.push_back(vertex);
    for (const auto& face : state.bestQuads)
        for (const size_t vertex : face)
            state.touchedVertices.push_back(vertex);
    if (state.trace) {
        size_t openEdges = 0;
        size_t badEdges = 0;
        for (const auto& [edgeKey, faces] : state.edgeFaces) {
            (void)edgeKey;
            if (1 == faces.size())
                ++openEdges;
            else if (faces.size() > 2)
                ++badEdges;
        }
        Log::write(Log::Debug, "[patch] " + std::to_string(state.patchFaces.size()) + " faces, " + std::to_string(corners) + " corners -> " + std::to_string(state.bestQuads.size()) + " quads, open edges " + std::to_string(openEdges) + ", non-manifold " + std::to_string(badEdges));
    }
    ++state.applied;
    if (kRebuildIndexPerPatch)
        requadRebuildIndex(state);
    state.inPatch.resize(output.polygons.size(), 0);
}

// One quadrangulation attempt on the current patch: search the boundary loop,
// check the valence floor, and commit.  Returns true when the patch was replaced.
bool QuadExtractor::Impl::requadAttemptReplace(RequadState& state)
{
    using namespace requad_detail;
    const auto& boundaryLoop = state.boundaryLoop;
    const size_t corners = boundaryLoop.size();
    ++state.attempts;
    if (state.reflexCorners.empty())
        ++state.convexLoops;
    if (0 != corners % 2 || corners > kMaximumBoundaryCorners)
        ++state.oddBoundary;
    if (corners < 4 || corners > kMaximumBoundaryCorners || 0 != corners % 2)
        return false;
    // Sub-polygons are contiguous arcs of the boundary loop, so the same arc is
    // reached through many different split orders.  Without this memo the search
    // is exponential in the corner count (28 corners took 58 s); with it every arc
    // is solved once.
    state.polygonMemo.clear();
    state.vertexCountBefore = output.vertices.size();
    {
        std::vector<std::vector<size_t>> quads;
        state.bestTotal = requadSolvePolygon(state, boundaryLoop, quads);
        state.bestQuads = std::move(quads);
        if (state.bestTotal >= kInvalidCost) {
            // Fan centres allocated by the rejected search are not referenced by
            // anything
            truncateRemeshedVertices(state.vertexCountBefore);
        }
    }
    if (state.bestTotal >= kInvalidCost) {
        ++state.geometryRejected;
        return false;
    }
    if (requadValenceKept(state)) {
        requadCommitPatch(state, corners);
        return true;
    }
    // A solution refused here would leave its fan centres behind
    truncateRemeshedVertices(state.vertexCountBefore);
    ++state.valenceRejected;
    return false;
}

// Grow across the boundary edges at the worst concave corners first.  Adding a
// whole ring instead changes the loop everywhere and usually keeps the same
// concavity, which is why it kept failing.  Returns false when there is nothing
// left to grow into, which ends the grow attempt.
bool QuadExtractor::Impl::requadGrowPatch(RequadState& state)
{
    using namespace requad_detail;
    auto& grownFaces = state.grownFaces;
    grownFaces.clear();
    if (state.loopValid && !state.problemCorners.empty()) {
        const auto& boundaryLoop = state.boundaryLoop;
        const size_t loopSize = boundaryLoop.size();
        const size_t wanted = std::min<size_t>(2, state.problemCorners.size());
        for (size_t k = 0; k < wanted; ++k) {
            const size_t cornerIndex = state.problemCorners[k].second % loopSize;
            for (size_t side = 0; side < 2; ++side) {
                const size_t edgeIndex = (cornerIndex + loopSize - 1 + side) % loopSize;
                const auto ownersIt = state.edgeFaces.find(requadEdgeOf(boundaryLoop[edgeIndex],
                    boundaryLoop[(edgeIndex + 1) % loopSize]));
                if (state.edgeFaces.end() == ownersIt)
                    continue;
                for (const size_t owner : ownersIt->second) {
                    if (owner >= state.inPatch.size() || state.inPatch[owner])
                        continue;
                    if (state.patchFaces.size() + grownFaces.size() >= kMaximumPatchFaces)
                        break;
                    state.inPatch[owner] = 1;
                    grownFaces.push_back(owner);
                }
            }
        }
        if (!grownFaces.empty())
            ++state.concaveGrowth;
    }
    // The fallback ring growth, used when the loop is convex yet nothing
    // could be quadrangulated on it
    if (grownFaces.empty()) {
        for (const size_t faceIndex : state.patchFaces) {
            if (state.patchFaces.size() + grownFaces.size() >= kMaximumPatchFaces)
                break;
            const auto& face = output.polygons[faceIndex];
            for (size_t i = 0; i < face.size(); ++i) {
                if (state.patchFaces.size() + grownFaces.size() >= kMaximumPatchFaces)
                    break;
                const auto ownersIt = state.edgeFaces.find(requadEdgeOf(face[i], face[(i + 1) % face.size()]));
                if (state.edgeFaces.end() == ownersIt)
                    continue;
                for (const size_t owner : ownersIt->second) {
                    if (owner >= state.inPatch.size() || state.inPatch[owner])
                        continue;
                    state.inPatch[owner] = 1;
                    grownFaces.push_back(owner);
                    if (state.patchFaces.size() + grownFaces.size() >= kMaximumPatchFaces)
                        break;
                }
            }
        }
    }
    if (grownFaces.empty())
        return false;
    state.patchFaces.insert(state.patchFaces.end(), grownFaces.begin(), grownFaces.end());
    return true;
}

} // namespace AutoRemesher
