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

// Patch bookkeeping for the requadrangulation pass: the edge/vertex index the
// commit path maintains incrementally, the seed umbrella that makes an odd
// patch even, the boundary loop walk, and the corner rankings that tell the
// grow step where the patch has to get bigger.

#include <algorithm>
#include <cmath>
#include <core/base/environment.h>
#include <core/extract/quadcreasesmoother.h>
#include <core/extract/quadextractor_impl.h>
#include <core/extract/quadextractor_requad_internal.h>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace AutoRemesher {

void QuadExtractor::Impl::requadInitState(RequadState& state, size_t maximumPatches)
{
    state.maximumPatches = maximumPatches;
    state.trace = environmentPresent(EnvironmentVariable::TopoStats);
    state.creaseCos = detail::creaseCosThreshold(ctrl.options.sharpEdgeDegrees);
    state.meanEdge = remeshedMeanEdgeLength();
    state.tree = projectionTree();
    requadRebuildIndex(state);
    state.inPatch.assign(output.polygons.size(), 0);
}

void QuadExtractor::Impl::requadRebuildIndex(RequadState& state)
{
    auto& edgeFaces = state.edgeFaces;
    edgeFaces.clear();
    edgeFaces.reserve(output.polygons.size() * 2);
    state.vertexFaces.assign(output.vertices.size(), {});
    for (size_t faceIndex = 0; faceIndex < output.polygons.size(); ++faceIndex) {
        const auto& face = output.polygons[faceIndex];
        for (size_t i = 0; i < face.size(); ++i) {
            edgeFaces[requadEdgeOf(face[i], face[(i + 1) % face.size()])].push_back(faceIndex);
            if (face[i] < state.vertexFaces.size())
                state.vertexFaces[face[i]].push_back(faceIndex);
        }
    }
    state.vertexValence.assign(output.vertices.size(), 0);
    for (const auto& [edgeKey, faces] : edgeFaces) {
        (void)faces;
        ++state.vertexValence[edgeKey.first];
        ++state.vertexValence[edgeKey.second];
    }
}

void QuadExtractor::Impl::requadIndexDropFace(RequadState& state, size_t faceIndex)
{
    const auto& face = output.polygons[faceIndex];
    for (const size_t vertex : face) {
        if (vertex >= state.vertexFaces.size())
            continue;
        auto& faces = state.vertexFaces[vertex];
        std::erase(faces, faceIndex);
    }
    for (size_t i = 0; i < face.size(); ++i) {
        const auto found = state.edgeFaces.find(requadEdgeOf(face[i], face[(i + 1) % face.size()]));
        if (state.edgeFaces.end() == found)
            continue;
        auto& owners = found->second;
        for (size_t k = 0; k < owners.size(); ++k) {
            if (owners[k] != faceIndex)
                continue;
            owners.erase(owners.begin() + k);
            break;
        }
        if (!owners.empty())
            continue;
        const RequadEdge key = found->first;
        state.edgeFaces.erase(found);
        for (const size_t vertex : { key.first, key.second }) {
            if (vertex < state.vertexValence.size() && state.vertexValence[vertex] > 0)
                --state.vertexValence[vertex];
        }
    }
}

void QuadExtractor::Impl::requadIndexAddFace(RequadState& state, size_t faceIndex)
{
    const auto& face = output.polygons[faceIndex];
    for (const size_t vertex : face) {
        if (vertex >= state.vertexFaces.size())
            state.vertexFaces.resize(vertex + 1);
        state.vertexFaces[vertex].push_back(faceIndex);
    }
    for (size_t i = 0; i < face.size(); ++i) {
        const RequadEdge key = requadEdgeOf(face[i], face[(i + 1) % face.size()]);
        const bool isNewEdge = !state.edgeFaces.contains(key);
        state.edgeFaces[key].push_back(faceIndex);
        if (!isNewEdge)
            continue;
        for (const size_t vertex : { key.first, key.second }) {
            if (vertex >= state.vertexValence.size())
                state.vertexValence.resize(vertex + 1, 0);
            ++state.vertexValence[vertex];
        }
    }
}

// Pair butterfly non-quads sharing a vertex (such as triangles left by short-edge
// aspect clamping) into their vertex umbrella so the patch starts even.
void QuadExtractor::Impl::requadSeedUmbrella(RequadState& state, size_t seed)
{
    const auto& vertexFaces = state.vertexFaces;
    size_t sharedVertex = std::numeric_limits<size_t>::max();
    for (const size_t v : output.polygons[seed]) {
        if (v >= vertexFaces.size())
            continue;
        for (const size_t cand : vertexFaces[v]) {
            if (cand != seed && !output.polygons[cand].empty()
                && 4 != output.polygons[cand].size()) {
                sharedVertex = v;
                break;
            }
        }
        if (std::numeric_limits<size_t>::max() != sharedVertex)
            break;
    }
    if (std::numeric_limits<size_t>::max() == sharedVertex
        || vertexFaces[sharedVertex].size() > requad_detail::kMaximumPatchFaces)
        return;
    size_t cornerSum = 0;
    for (const size_t uf : vertexFaces[sharedVertex])
        cornerSum += output.polygons[uf].size();
    if (0 != cornerSum % 2)
        return;
    // Verify the vertex umbrella forms a single manifold loop (no pinched
    // duplicate boundary vertices) before adopting it; if not, keep growing
    // from the single seed instead.
    std::unordered_set<size_t> umbSet(
        vertexFaces[sharedVertex].begin(), vertexFaces[sharedVertex].end());
    std::unordered_map<size_t, size_t> testNext;
    bool umbValid = true;
    for (const size_t uf : vertexFaces[sharedVertex]) {
        const auto& uface = output.polygons[uf];
        for (size_t i = 0; i < uface.size() && umbValid; ++i) {
            const size_t a = uface[i];
            const size_t b = uface[(i + 1) % uface.size()];
            const auto oit = state.edgeFaces.find(requadEdgeOf(a, b));
            if (state.edgeFaces.end() == oit || 2 != oit->second.size()) {
                umbValid = false;
                break;
            }
            size_t ins = 0;
            for (const size_t ow : oit->second)
                if (umbSet.contains(ow))
                    ++ins;
            if (1 == ins && !testNext.insert({ a, b }).second)
                umbValid = false;
        }
    }
    if (!umbValid || testNext.empty())
        return;
    for (const size_t uf : vertexFaces[sharedVertex]) {
        if (!state.inPatch[uf] && !output.polygons[uf].empty()) {
            state.inPatch[uf] = 1;
            state.patchFaces.push_back(uf);
        }
    }
}

// An interior edge that is a crease inside the patch would be broken by replacing
// the patch, so a through-crease (two or more such edges) invalidates the loop.
// Ignore near-180-deg inverted pinch folds, and allow an isolated single-edge
// kink inside a disk.
bool QuadExtractor::Impl::requadInteriorEdgeIsCrease(RequadState& state, size_t a, size_t b,
    const std::vector<size_t>& owners)
{
    const double creaseCos = state.creaseCos;
    const double meanEdge = state.meanEdge;
    AxisAlignedBoudingBoxTree* treePointer = state.tree;
    if (a >= b || creaseCos < -1.5)
        return false;
    const Vector3 n0 = detail::polygonAreaNormal(output.vertices, output.polygons[owners[0]]).normalized();
    const Vector3 n1 = detail::polygonAreaNormal(output.vertices, output.polygons[owners[1]]).normalized();
    const double ndot = Vector3::dotProduct(n0, n1);
    if (n0.isZero() || n1.isZero() || !(ndot < creaseCos) || !(ndot > -0.85))
        return false;
    const std::vector<Vector3>* projVerts = projectionVertices();
    const std::vector<std::vector<size_t>>* projTris = projectionTriangles();
    if (nullptr == treePointer || nullptr == projVerts || nullptr == projTris || !(meanEdge > 0.0))
        return true;
    const Vector3 mid = 0.5 * (output.vertices[a] + output.vertices[b]);
    return isSourceVerifiedCreaseEdge(mid, 0.35 * meanEdge, creaseCos, *projVerts,
        *projTris, *treePointer);
}

// Boundary of the patch: directed corners whose opposite is missing inside the
// patch.  A single closed loop is required, otherwise the patch is not a disk and
// cannot be quadrangulated as one.
void QuadExtractor::Impl::requadBuildBoundaryLoop(RequadState& state)
{
    auto& next = state.next;
    next.clear();
    state.loopValid = true;
    size_t interiorCreaseEdges = 0;
    for (const size_t faceIndex : state.patchFaces) {
        if (!state.loopValid)
            break;
        const auto& face = output.polygons[faceIndex];
        for (size_t i = 0; i < face.size(); ++i) {
            const size_t a = face[i];
            const size_t b = face[(i + 1) % face.size()];
            const auto ownersIt = state.edgeFaces.find(requadEdgeOf(a, b));
            if (state.edgeFaces.end() == ownersIt || 2 != ownersIt->second.size()) {
                // A non-manifold edge or an open boundary edge would leave a
                // crack when the patch faces are replaced
                state.loopValid = false;
                break;
            }
            size_t insideCount = 0;
            for (const size_t owner : ownersIt->second)
                if (state.inPatch[owner])
                    ++insideCount;
            if (2 == insideCount) {
                // An interior edge that is a crease inside the patch would be
                // broken by replacing the patch, so a through-crease invalidates it
                if (a < b && requadInteriorEdgeIsCrease(state, a, b, ownersIt->second)
                    && ++interiorCreaseEdges >= 2) {
                    state.loopValid = false;
                    break;
                }
                state.patchInteriorEdges.insert(requadEdgeOf(a, b));
                continue; // interior edge of the patch
            }
            if (1 != insideCount) {
                state.loopValid = false;
                break;
            }
            if (next.contains(a)) {
                // The boundary touches itself here; quadrangulating it would
                // produce a non-manifold corner
                state.loopValid = false;
                break;
            }
            next[a] = b;
        }
    }
    state.patchBoundaryEdges.clear();
    state.patchInteriorEdges.clear();
    state.patchEdgeSet.clear();
    for (const size_t faceIndex : state.patchFaces) {
        const auto& face = output.polygons[faceIndex];
        for (size_t i = 0; i < face.size(); ++i)
            state.patchEdgeSet.insert(requadEdgeOf(face[i], face[(i + 1) % face.size()]));
    }
    if (!state.loopValid || next.empty()) {
        state.loopValid = false;
        return;
    }
    for (const auto& [fromVert, toVert] : next)
        state.patchBoundaryEdges.insert(requadEdgeOf(fromVert, toVert));
    auto& boundaryLoop = state.boundaryLoop;
    boundaryLoop.clear();
    const size_t start = next.begin()->first;
    size_t current = start;
    for (size_t step = 0; step <= next.size(); ++step) {
        boundaryLoop.push_back(current);
        if (const auto found = next.find(current); next.end() != found) {
            current = found->second;
        } else {
            state.loopValid = false;
            break;
        }
        if (current == start)
            break;
    }
    // The walk has to close exactly once, visit every boundary vertex
    // and leave no boundary corner behind
    if (state.loopValid
        && (boundaryLoop.size() != next.size() || current != start))
        state.loopValid = false;
}

// Concave corners of the projected boundary, worst first.  Every quad has to
// cover the boundary edges at a concave corner and such a quad is concave
// itself, which is what the geometry test refuses: 88% of all quad refusals
// are reflex ones.  Growing the patch *at those corners* is the way to hand
// the quadrangulation a boundary it can satisfy.
void QuadExtractor::Impl::requadCollectReflexCorners(RequadState& state)
{
    auto& reflexCorners = state.reflexCorners;
    const auto& boundaryLoop = state.boundaryLoop;
    const size_t count = boundaryLoop.size();
    if (count < 4)
        return;
    const Vector3 origin = output.vertices[boundaryLoop[0]];
    Vector3 normal;
    Vector3 center;
    for (size_t i = 0; i < count; ++i) {
        const Vector3& current = output.vertices[boundaryLoop[i]];
        const Vector3& next = output.vertices[boundaryLoop[(i + 1) % count]];
        normal += Vector3::crossProduct(current - origin, next - origin);
        center += current;
    }
    center /= (double)count;
    const double normalLength = normal.length();
    if (!(normalLength > 1e-30))
        return;
    const Vector3 unitNormal = normal / normalLength;
    const Vector3 reference = output.vertices[boundaryLoop[1]] - origin;
    if (!(reference.length() > 1e-30))
        return;
    const Vector3 tangent = reference.normalized();
    const Vector3 bitangent = Vector3::crossProduct(unitNormal, tangent);
    std::vector<Vector2> flat(count);
    for (size_t i = 0; i < count; ++i) {
        const Vector3 offset = output.vertices[boundaryLoop[i]] - center;
        flat[i] = Vector2(Vector3::dotProduct(offset, tangent),
            Vector3::dotProduct(offset, bitangent));
    }
    double twiceArea = 0.0;
    for (size_t i = 0; i < count; ++i) {
        const Vector2& current = flat[i];
        const Vector2& next = flat[(i + 1) % count];
        twiceArea += current.x() * next.y() - next.x() * current.y();
    }
    const double orientation = twiceArea >= 0.0 ? 1.0 : -1.0;
    for (size_t i = 0; i < count; ++i) {
        const Vector2& previous = flat[(i + count - 1) % count];
        const Vector2& current = flat[i];
        const Vector2& next = flat[(i + 1) % count];
        const Vector2 incoming = current - previous;
        const Vector2 outgoing = next - current;
        const double scale = incoming.length() * outgoing.length();
        if (!(scale > 1e-30))
            continue;
        const double turn = incoming.x() * outgoing.y() - incoming.y() * outgoing.x();
        const double sine = orientation * turn / scale;
        if (sine < -1e-6)
            reflexCorners.emplace_back(-sine, i);
    }
    std::sort(reflexCorners.begin(), reflexCorners.end(),
        [](const std::pair<double, size_t>& left, const std::pair<double, size_t>& right) {
            return left.first > right.first;
        });
}

// Corners that make the patch fail, worst first: concave corners (the quads
// covering them are concave, which the geometry test refuses) and boundary
// vertices already at valence three, because replacing a patch costs every
// boundary corner one valence and those would drop to two.
void QuadExtractor::Impl::requadCollectProblemCorners(RequadState& state)
{
    auto& problemCorners = state.problemCorners;
    problemCorners = state.reflexCorners;
    const auto& boundaryLoop = state.boundaryLoop;
    for (size_t i = 0; i < boundaryLoop.size(); ++i) {
        const size_t vertex = boundaryLoop[i];
        const size_t valence = vertex < state.vertexValence.size() ? state.vertexValence[vertex] : 4;
        if (valence > 3)
            continue;
        problemCorners.emplace_back(10.0 + (3.0 - (double)valence), i);
    }
    std::sort(problemCorners.begin(), problemCorners.end(),
        [](const std::pair<double, size_t>& left, const std::pair<double, size_t>& right) {
            return left.first > right.first;
        });
}

// Dropping the patch interiors leaves vertices nobody refers to any more.
void QuadExtractor::Impl::requadCompactVertices(std::vector<size_t>& touchedVertices)
{
    std::vector<char> used(output.vertices.size(), 0);
    for (const auto& face : output.polygons)
        for (const size_t vertex : face)
            used[vertex] = 1;
    std::vector<size_t> remap(output.vertices.size(), 0);
    std::vector<Vector3> compactedVertices;
    std::vector<Vector2> compactedUvs;
    const bool uvsInStep = output.vertexUvs.size() == output.vertices.size();
    compactedVertices.reserve(output.vertices.size());
    if (uvsInStep)
        compactedUvs.reserve(output.vertices.size());
    for (size_t vertex = 0; vertex < output.vertices.size(); ++vertex) {
        if (!used[vertex])
            continue;
        remap[vertex] = compactedVertices.size();
        compactedVertices.push_back(output.vertices[vertex]);
        if (uvsInStep)
            compactedUvs.push_back(output.vertexUvs[vertex]);
    }
    for (auto& face : output.polygons)
        for (auto& vertex : face)
            vertex = remap[vertex];
    if (uvsInStep)
        replaceRemeshedVertices(std::move(compactedVertices), std::move(compactedUvs));
    else
        replaceRemeshedVertices(std::move(compactedVertices));
    for (auto& vertex : touchedVertices)
        vertex = remap[vertex];
    std::sort(touchedVertices.begin(), touchedVertices.end());
    touchedVertices.erase(std::unique(touchedVertices.begin(), touchedVertices.end()),
        touchedVertices.end());
    const std::unordered_set<size_t> seeds(touchedVertices.begin(), touchedVertices.end());
    smoothAroundVertices(seeds, 3, 5);
}

} // namespace AutoRemesher
