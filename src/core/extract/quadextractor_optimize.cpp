/*
 *  Copyright (c) 2026 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved. 
 *
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:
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

// Topology optimisation judged by one energy instead of by per pass
// heuristics: optimizeLocalTopology() hill climbs it with merges and splits,
// requadrangulateNonQuadPatches() replaces a small neighbourhood around a
// non-quad face with a quadrangulated disk.  That second pass is the driver of
// the phases spread over quadextractor_requadloop.cpp (patch bookkeeping, the
// boundary loop, the corner rankings) and quadextractor_requadsolve.cpp (the
// quadrangulation search, the commit and the patch growth).

#include <algorithm>
#include <cmath>
#include <core/base/environment.h>
#include <core/base/logging.h>
#include <core/extract/quadcreasesmoother.h>
#include <core/extract/quadextractor_impl.h>
#include <core/extract/quadextractor_internal.h>
#include <core/extract/quadextractor_requad_internal.h>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
namespace AutoRemesher {

size_t QuadExtractor::Impl::optimizeLocalTopology(size_t maximumOperations)
{
    // The twelve cleanup passes before this one each repair a single defect: a
    // triangle pair becomes a quad, a six edge face is cut in two.  None of them
    // can re-pair two faces whose *union* is worth changing, because the state
    // halfway through such a move - a pentagon next to a triangle becomes a
    // hexagon - scores worse than where it started, and a hill climb on one
    // energy never walks uphill to get there.  That is exactly why the earlier
    // prototype of this pass removed 0-3% of the leftovers: 85% of them are
    // pentagons, and every pentagon fix of this shape is such a two step move.
    //
    // So this pass scores the end state only.  For two faces sharing an edge the
    // union polygon is either kept as a single face or cut along any diagonal
    // that is not already an edge.  Moves that become reachable:
    //   pentagon + triangle -> two quads (a diagonal through the hexagon union)
    //   pentagon + pentagon -> two quads (a four + four cut of the octagon union)
    //   quad + quad -> quad + quad with the diagonals swapped, which only pays
    //                  off when it annihilates a valence five vertex against a
    //                  valence three one
    // Every result is checked for convexity, folding and planarity, so the
    // projection pass afterwards is not asked to undo a fold.

    if (output.polygons.empty() || output.vertices.empty())
        return 0;

    const double creaseCos = detail::creaseCosThreshold(ctrl.options.sharpEdgeDegrees);
    const double valenceWeight = 0.25;
    const bool trace = nullptr != getEnvironment("AR_TOPO_STATS");
    using Edge = std::pair<size_t, size_t>;
    const auto edgeOf = [](size_t a, size_t b) {
        return std::make_pair(std::min(a, b), std::max(a, b));
    };
    const auto faceEnergy = [](size_t size) {
        const double delta = (double)size - 4.0;
        return delta * delta;
    };
    // Corners around a vertex stand in for its valence: the two differ by a
    // constant on the boundary and only the change enters the energy.
    const auto valenceEnergy = [valenceWeight](size_t valence) {
        const double delta = (double)valence - 4.0;
        return valenceWeight * delta * delta;
    };

    std::unordered_map<Edge, std::vector<size_t>, detail::CleanupEdgeHash> edgeFaces;
    edgeFaces.reserve(output.polygons.size() * 2);
    std::vector<size_t> vertexValence;
    const auto buildIndex = [&]() {
        edgeFaces.clear();
        edgeFaces.reserve(output.polygons.size() * 2);
        vertexValence.assign(output.vertices.size(), 0);
        for (size_t faceIndex = 0; faceIndex < output.polygons.size(); ++faceIndex) {
            const auto& face = output.polygons[faceIndex];
            for (size_t i = 0; i < face.size(); ++i) {
                edgeFaces[edgeOf(face[i], face[(i + 1) % face.size()])].push_back(faceIndex);
                ++vertexValence[face[i]];
            }
        }
    };
    const auto dropFace = [&](size_t faceIndex) {
        const auto& face = output.polygons[faceIndex];
        for (size_t i = 0; i < face.size(); ++i) {
            if (const auto found = edgeFaces.find(edgeOf(face[i], face[(i + 1) % face.size()]));
                edgeFaces.end() != found) {
                auto& owners = found->second;
                for (size_t k = 0; k < owners.size(); ++k) {
                    if (owners[k] != faceIndex)
                        continue;
                    owners.erase(owners.begin() + k);
                    break;
                }
                if (owners.empty())
                    edgeFaces.erase(found);
            }
        }
        for (const size_t vertex : face) {
            if (vertex < vertexValence.size() && vertexValence[vertex] > 0)
                --vertexValence[vertex];
        }
    };
    const auto addFace = [&](size_t faceIndex) {
        const auto& face = output.polygons[faceIndex];
        for (size_t i = 0; i < face.size(); ++i) {
            edgeFaces[edgeOf(face[i], face[(i + 1) % face.size()])].push_back(faceIndex);
            ++vertexValence[face[i]];
        }
    };

    // The union of the two faces, walked with the winding of the first one.  The
    // shared edge has to run a->b in f and b->a in g, otherwise the two faces are
    // wound the same way and there is no consistent union.
    std::vector<size_t> unionPolygon;
    const auto buildUnion = [&](size_t f, size_t g) {
        const auto& faceF = output.polygons[f];
        const auto& faceG = output.polygons[g];
        const size_t nf = faceF.size();
        const size_t ng = faceG.size();
        if (nf < 3 || ng < 3)
            return false;
        for (size_t i = 0; i < nf; ++i) {
            const size_t a = faceF[i];
            const size_t b = faceF[(i + 1) % nf];
            size_t gIndex = ng;
            for (size_t k = 0; k < ng; ++k) {
                if (faceG[k] == b && faceG[(k + 1) % ng] == a) {
                    gIndex = k;
                    break;
                }
            }
            if (gIndex == ng)
                continue;
            unionPolygon.clear();
            unionPolygon.reserve(nf + ng - 2);
            for (size_t k = 0; k < nf; ++k)
                unionPolygon.push_back(faceF[(i + 1 + k) % nf]);
            for (size_t k = 2; k < ng; ++k)
                unionPolygon.push_back(faceG[(gIndex + k) % ng]);
            if (unionPolygon.size() != nf + ng - 2)
                continue;
            return true;
        }
        return false;
    };

    // A face that is convex, not folded and close to planar.  A near straight
    // corner is refused: the projection turns such a sliver into a fold.
    const auto isValidFace = [&](const std::vector<size_t>& face) {
        const size_t count = face.size();
        if (count < 3)
            return false;
        {
            std::vector<size_t> sorted(face);
            std::sort(sorted.begin(), sorted.end());
            if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end())
                return false;
        }
        const Vector3 origin = output.vertices[face[0]];
        Vector3 normal;
        Vector3 center;
        double perimeter = 0.0;
        for (size_t i = 0; i < count; ++i) {
            const Vector3& current = output.vertices[face[i]];
            const Vector3& next = output.vertices[face[(i + 1) % count]];
            normal += Vector3::crossProduct(current - origin, next - origin);
            perimeter += (next - current).length();
            center += current;
        }
        center /= (double)count;
        const double normalLength = normal.length();
        const double averageEdge = perimeter / (double)count;
        if (!(normalLength > 1e-30) || !(averageEdge > 1e-30))
            return false;
        const Vector3 unitNormal = normal / normalLength;
        double minimumSine = 1.0;
        for (size_t i = 0; i < count; ++i) {
            const Vector3& previous = output.vertices[face[(i + count - 1) % count]];
            const Vector3& current = output.vertices[face[i]];
            const Vector3& next = output.vertices[face[(i + 1) % count]];
            const Vector3 incoming = current - previous;
            const Vector3 outgoing = next - current;
            const double scale = incoming.length() * outgoing.length();
            const Vector3 corner = Vector3::crossProduct(incoming, outgoing);
            if (Vector3::dotProduct(corner, unitNormal) <= 0.0)
                return false;
            if (scale > 0.0)
                minimumSine = std::min(minimumSine, corner.length() / scale);
        }
        if (minimumSine < 0.10)
            return false;
        double planarity = 0.0;
        for (size_t i = 0; i < count; ++i)
            planarity = std::max(planarity,
                std::fabs(Vector3::dotProduct(output.vertices[face[i]] - center, unitNormal)));
        if (planarity > averageEdge * 0.5)
            return false;
        if (ctrl.options.maximumAspect > 0.0 && 4 == count
            && detail::polygonAspectRatio(output.vertices, face) > ctrl.options.maximumAspect)
            return false;
        return true;
    };

    // Accept moves that strictly reduce non-quad count, or pure-quad moves
    // (0 -> 0 non-quads) that strictly reduce valence energy (e.g. 3-5 dipole
    // annihilation or valence >= 6 relaxation) without introducing non-quads.
    const auto acceptsMove = [](size_t nonQuadBefore, size_t nonQuadAfter, double delta) {
        if (delta >= -1e-9)
            return false;
        if (nonQuadBefore == 0 && nonQuadAfter == 0)
            return delta < -0.25;
        if (nonQuadAfter >= nonQuadBefore)
            return false;
        return true;
    };

    struct Move {
        double delta = 0.0;
        size_t kind = 0; // 0 keeps the union as one face, 1 cuts it in two
        size_t pairFace = 0;
        size_t first = 0;
        size_t second = 0;
    };
    std::vector<Move> candidates;
    std::vector<size_t> firstFace;
    std::vector<size_t> secondFace;
    std::vector<std::pair<size_t, int>> valenceDeltas;
    std::unordered_set<size_t> touchedVertices;

    buildIndex();

    if (trace) {
        std::map<size_t, size_t> sizeHistogram;
        for (const auto& face : output.polygons)
            ++sizeHistogram[face.size()];
        std::string sizes;
        for (const auto& [faceLen, faceCount] : sizeHistogram)
            sizes += " " + std::to_string(faceLen) + ":" + std::to_string(faceCount);
        Log::write(Log::Debug, "[topo] before, faces by size:" + sizes);
        // Which re-pairings are even available: edge adjacent pairs where at
        // least one side is not a quad, keyed by the two face sizes.
        std::map<std::pair<size_t, size_t>, size_t> pairCensus;
        for (const auto& [edgeKey, owners] : edgeFaces) {
            (void)edgeKey;
            if (2 != owners.size())
                continue;
            const size_t firstSize = output.polygons[owners[0]].size();
            const size_t secondSize = output.polygons[owners[1]].size();
            if (4 == firstSize && 4 == secondSize)
                continue;
            ++pairCensus[std::make_pair(std::min(firstSize, secondSize),
                std::max(firstSize, secondSize))];
        }
        std::string pairs;
        for (const auto& [sizePair, count] : pairCensus)
            pairs += " " + std::to_string(sizePair.first) + ":" + std::to_string(sizePair.second) + "=" + std::to_string(count);
        Log::write(Log::Debug, "[topo] candidate pairs (small:large):" + pairs);
    }

    size_t mergeCount = 0;
    size_t splitCount = 0;
    size_t applied = 0;

    const auto addValenceDelta = [&](size_t vertex, int delta) {
        for (auto& [v, d] : valenceDeltas) {
            if (v != vertex)
                continue;
            d += delta;
            return;
        }
        valenceDeltas.emplace_back(vertex, delta);
    };
    const auto valenceDeltaEnergy = [&]() {
        double total = 0.0;
        for (const auto& [vertex, delta] : valenceDeltas) {
            if (0 == delta || vertex >= vertexValence.size())
                continue;
            const long long value = (long long)vertexValence[vertex] + delta;
            if (value < 0)
                continue;
            total += valenceEnergy((size_t)value) - valenceEnergy(vertexValence[vertex]);
        }
        return total;
    };

    // One improvement for face f, if any of its edges has one.  Returns true when
    // an operation was applied, in which case the adjacency is already patched.
    const auto tryImprove = [&](size_t f) {
        const size_t faceSize = output.polygons[f].size();
        if (faceSize < 3)
            return false;
        candidates.clear();
        const auto& faceF = output.polygons[f];
        for (size_t i = 0; i < faceSize; ++i) {
            const auto ownersIt = edgeFaces.find(edgeOf(faceF[i], faceF[(i + 1) % faceSize]));
            if (edgeFaces.end() == ownersIt || 2 != ownersIt->second.size())
                continue;
            const size_t g = ownersIt->second[0] == f ? ownersIt->second[1] : ownersIt->second[0];
            if (g == f || g < f)
                continue;
            if (creaseCos >= -1.5) {
                const Vector3 nf = detail::polygonAreaNormal(output.vertices, output.polygons[f]).normalized();
                const Vector3 ng = detail::polygonAreaNormal(output.vertices, output.polygons[g]).normalized();
                if (!nf.isZero() && !ng.isZero() && Vector3::dotProduct(nf, ng) < creaseCos)
                    continue;
            }
            if (!buildUnion(f, g))
                continue;
            const size_t n = unionPolygon.size();
            if (n < 4 || n > 10)
                continue;
            {
                std::vector<size_t> sorted(unionPolygon);
                std::sort(sorted.begin(), sorted.end());
                if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end())
                    continue;
            }
            const size_t sharedFirst = unionPolygon[0];
            const size_t sharedSecond = unionPolygon[faceSize - 1];
            const size_t otherSize = output.polygons[g].size();
            const double before = faceEnergy(faceSize) + faceEnergy(otherSize);
            const size_t nonQuadBefore = (4 == faceSize ? 0 : 1) + (4 == otherSize ? 0 : 1);

            if (n <= 8) {
                valenceDeltas.clear();
                addValenceDelta(sharedFirst, -1);
                addValenceDelta(sharedSecond, -1);
                Move move;
                move.kind = 0;
                move.pairFace = g;
                move.delta = faceEnergy(n) - before + valenceDeltaEnergy();
                if (acceptsMove(nonQuadBefore, 4 == n ? 0 : 1, move.delta))
                    candidates.push_back(move);
            }
            for (size_t p = 0; p + 2 < n; ++p) {
                for (size_t q = p + 2; q < n; ++q) {
                    const size_t firstSize = q - p + 1;
                    const size_t secondSize = n - firstSize + 2;
                    if (firstSize < 3 || secondSize < 3)
                        continue;
                    // Re-adding the edge the two faces already share is not a move
                    if (edgeFaces.contains(edgeOf(unionPolygon[p], unionPolygon[q])))
                        continue;
                    valenceDeltas.clear();
                    addValenceDelta(sharedFirst, -1);
                    addValenceDelta(sharedSecond, -1);
                    addValenceDelta(unionPolygon[p], 1);
                    addValenceDelta(unionPolygon[q], 1);
                    Move move;
                    move.kind = 1;
                    move.pairFace = g;
                    move.first = p;
                    move.second = q;
                    move.delta = faceEnergy(firstSize) + faceEnergy(secondSize) - before
                        + valenceDeltaEnergy();
                    if (acceptsMove(nonQuadBefore, (4 == firstSize ? 0 : 1) + (4 == secondSize ? 0 : 1),
                            move.delta))
                        candidates.push_back(move);
                }
            }
        }
        if (candidates.empty())
            return false;
        std::sort(candidates.begin(), candidates.end(), [](const Move& left, const Move& right) {
            if (left.delta != right.delta)
                return left.delta < right.delta;
            if (left.kind != right.kind)
                return left.kind < right.kind;
            if (left.pairFace != right.pairFace)
                return left.pairFace < right.pairFace;
            return left.first < right.first;
        });

        // The cheapest move whose result is geometrically sound wins; a rejected
        // candidate means the next one down the list is tried
        for (size_t k = 0; k < candidates.size() && k < 8; ++k) {
            const Move move = candidates[k];
            const size_t g = move.pairFace;
            if (g >= output.polygons.size() || output.polygons[g].size() < 3)
                continue;
            if (!buildUnion(f, g))
                continue;
            if (0 == move.kind) {
                if (!isValidFace(unionPolygon))
                    continue;
                const std::vector<size_t> merged = unionPolygon;
                const size_t mergedFrom = output.polygons[f].size() + output.polygons[g].size();
                dropFace(f);
                dropFace(g);
                output.polygons[f] = merged;
                output.polygons[g].clear();
                addFace(f);
                for (const size_t vertex : merged)
                    touchedVertices.insert(vertex);
                ++mergeCount;
                if (trace)
                    Log::write(Log::Debug, "[topo] merge " + std::to_string(mergedFrom) + " -> " + std::to_string(merged.size()));
                return true;
            }
            const size_t n = unionPolygon.size();
            firstFace.assign(unionPolygon.begin() + move.first,
                unionPolygon.begin() + move.second + 1);
            secondFace.clear();
            for (size_t m = move.second; m < n; ++m)
                secondFace.push_back(unionPolygon[m]);
            for (size_t m = 0; m <= move.first; ++m)
                secondFace.push_back(unionPolygon[m]);
            if (!isValidFace(firstFace) || !isValidFace(secondFace))
                continue;
            dropFace(f);
            dropFace(g);
            output.polygons[f] = firstFace;
            output.polygons[g] = secondFace;
            addFace(f);
            addFace(g);
            for (const size_t vertex : firstFace)
                touchedVertices.insert(vertex);
            for (const size_t vertex : secondFace)
                touchedVertices.insert(vertex);
            ++splitCount;
            if (trace)
                Log::write(Log::Debug, "[topo] split " + std::to_string(n) + " -> " + std::to_string(firstFace.size()) + "+" + std::to_string(secondFace.size()));
            return true;
        }
        return false;
    };

    for (size_t round = 0; round < 8 && applied < maximumOperations; ++round) {
        bool changed = false;
        for (size_t f = 0; f < output.polygons.size() && applied < maximumOperations; ++f) {
            for (size_t attempt = 0; attempt < 4; ++attempt) {
                if (!tryImprove(f))
                    break;
                ++applied;
                changed = true;
            }
        }
        if (!changed)
            break;
    }

    std::erase_if(output.polygons,
        [](const std::vector<size_t>& face) { return face.empty(); });

    if (trace) {
        std::map<size_t, size_t> sizeHistogram;
        for (const auto& face : output.polygons)
            ++sizeHistogram[face.size()];
        std::string sizes;
        for (const auto& [faceSize, count] : sizeHistogram)
            sizes += " " + std::to_string(faceSize) + ":" + std::to_string(count);
        Log::write(Log::Debug, "[topo] applied merges:" + std::to_string(mergeCount) + " splits:" + std::to_string(splitCount) + ", faces by size now:" + sizes);
    }

    // Pull the rewired patches back onto the source surface, the way every other
    // cleanup pass ends
    if (!touchedVertices.empty())
        smoothAroundVertices(touchedVertices, 3, 5);

    return applied;
}

size_t QuadExtractor::Impl::requadrangulateNonQuadPatches(size_t maximumPatches)
{
    // The two face re-pairing above is provably unable to remove a pentagon that
    // is surrounded by quads: re-pairing the union of k faces keeps the sum of
    // their corner counts, so pentagon + quad (nine corners) can only become
    // 4+5 or 3+6, and the only pairs that reach two quads are 3+5 and 3+3.  A
    // census of the extraction output shows that is exactly the rare case
    // (head_clean: 1718 pentagon/quad adjacencies against 8 pentagon/triangle
    // ones), which is why the earlier passes and the re-pairing measured 0-3%.
    //
    // The freedom a patch has and a pair does not is that the *interior* vertices
    // of the patch may be dropped.  Cut out a small disk around a non-quad, keep
    // its boundary loop, and the loop can be quadrangulated by diagonals alone as
    // long as it has an even number of corners; the corner deficit that made the
    // pentagon a pentagon disappears with the interior vertex.  A ten corner ring
    // around a pentagon becomes four quads, and the projection pass afterwards
    // pulls those quads back onto the source surface.
    //
    // This driver only walks the seeds and runs the phases in order: seed the
    // patch, build its boundary loop, rank the corners that make it fail, try a
    // quadrangulation and commit it, otherwise grow the patch and try again.  The
    // loop bounds, the seed order and the counter updates are the ones this pass
    // always had; they decide which patches are reached and in what order, so they
    // are not free to change.

    if (output.polygons.empty() || output.vertices.empty())
        return 0;

    RequadState state;
    requadInitState(state, maximumPatches);

    for (size_t seed = 0; seed < output.polygons.size() && state.applied < maximumPatches; ++seed) {
        if (4 == output.polygons[seed].size() || output.polygons[seed].empty())
            continue;
        state.patchFaces.assign(1, seed);
        state.inPatch[seed] = 1;
        if (1 == output.polygons[seed].size() % 2)
            requadSeedUmbrella(state, seed);
        bool solved = false;
        for (size_t grow = 0; grow < 8 && !solved; ++grow) {
            if (state.patchFaces.size() > requad_detail::kMaximumPatchFaces)
                break;
            requadBuildBoundaryLoop(state);
            state.reflexCorners.clear();
            state.problemCorners.clear();
            if (state.loopValid) {
                requadCollectReflexCorners(state);
                requadCollectProblemCorners(state);
            }
            if (state.loopValid)
                solved = requadAttemptReplace(state);
            if (solved)
                break;
            if (!requadGrowPatch(state))
                break;
        }
        if (!solved) {
            for (const size_t faceIndex : state.patchFaces)
                state.inPatch[faceIndex] = 0;
        }
    }

    std::erase_if(output.polygons,
        [](const std::vector<size_t>& face) { return face.empty(); });

    if (state.applied > 0) {
        // Dropping the patch interiors leaves vertices nobody refers to any more
        requadCompactVertices(state.touchedVertices);
    }

    if (state.trace)
        Log::write(Log::Debug, "[patch] applied " + std::to_string(state.applied) + ", even boundaries " + std::to_string(state.attempts) + " (no valid quadrangulation " + std::to_string(state.geometryRejected) + ", valence floor " + std::to_string(state.valenceRejected) + "), odd or oversized " + std::to_string(state.oddBoundary) + ", convex loops " + std::to_string(state.convexLoops) + ", concave-targeted growths " + std::to_string(state.concaveGrowth));
    if (state.trace)
        Log::write(Log::Debug, "[patch] quad refusals: edge " + std::to_string(state.rejectEdge) + ", reflex " + std::to_string(state.rejectReflex) + ", sine " + std::to_string(state.rejectSine) + ", planarity " + std::to_string(state.rejectPlanarity) + ", normal " + std::to_string(state.rejectNormal) + ", duplicate " + std::to_string(state.rejectDuplicate));

    return state.applied;
}

}
