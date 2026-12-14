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
 *
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */

// Quad-mesh topology simplification (valence >= 6 vertex split) and SJ > 0
// foldover-guarded tangential quality / twist / feature optimizer.

#include <algorithm>
#include <array>
#include <cmath>
#include <core/base/environment.h>
#include <core/base/logging.h>
#include <core/extract/quadcreasesmoother.h>
#include <core/extract/quadextractor_impl.h>
#include <core/extract/quadextractor_internal.h>
#include <core/geom/trianglequery.h>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace AutoRemesher {

namespace {

    double quadMinScaledJacobian(
        const std::vector<Vector3>& vertices,
        const std::vector<size_t>& face,
        const Vector3& fallbackNormal)
    {
        if (4 != face.size())
            return 1.0;
        Vector3 refNormal = detail::polygonAreaNormal(vertices, face).normalized();
        if (refNormal.isZero())
            refNormal = fallbackNormal;
        if (refNormal.isZero())
            return 0.0;

        double minSj = std::numeric_limits<double>::max();
        for (size_t k = 0; k < 4; ++k) {
            const Vector3& pPrev = vertices[face[(k + 3) % 4]];
            const Vector3& pCurr = vertices[face[k]];
            const Vector3& pNext = vertices[face[(k + 1) % 4]];
            const Vector3 e1 = pNext - pCurr;
            const Vector3 e2 = pPrev - pCurr;
            const double len12 = e1.length() * e2.length();
            if (!(len12 > 1e-24))
                return 0.0;
            const double sj = Vector3::dotProduct(Vector3::crossProduct(e1, e2), refNormal) / len12;
            if (sj < minSj)
                minSj = sj;
        }
        return minSj;
    }

    double quadCornerOrthogonalityPenalty(
        const std::vector<Vector3>& vertices,
        const std::vector<size_t>& face)
    {
        if (4 != face.size())
            return 0.0;
        double sum = 0.0;
        for (size_t k = 0; k < 4; ++k) {
            const Vector3& pPrev = vertices[face[(k + 3) % 4]];
            const Vector3& pCurr = vertices[face[k]];
            const Vector3& pNext = vertices[face[(k + 1) % 4]];
            const Vector3 e1 = (pNext - pCurr).normalized();
            const Vector3 e2 = (pPrev - pCurr).normalized();
            if (e1.isZero() || e2.isZero())
                return 4.0;
            const double d = Vector3::dotProduct(e1, e2);
            sum += d * d;
        }
        return sum;
    }

    double quadTwistCosPenalty(
        const std::vector<Vector3>& vertices,
        const std::vector<size_t>& face)
    {
        if (4 != face.size())
            return 0.0;
        const Vector3 n0 = Vector3::normal(vertices[face[0]], vertices[face[1]], vertices[face[2]]);
        const Vector3 n1 = Vector3::normal(vertices[face[0]], vertices[face[2]], vertices[face[3]]);
        if (n0.isZero() || n1.isZero())
            return 0.0;
        return std::max(0.0, 1.0 - std::clamp(Vector3::dotProduct(n0, n1), -1.0, 1.0));
    }

    inline int64_t valenceEnergySq(size_t v)
    {
        const int64_t diff = static_cast<int64_t>(v) - 4;
        return diff * diff;
    }

    class LocalTriGrid {
    public:
        void build(const std::vector<Vector3>& vertices,
            const std::vector<std::vector<size_t>>& polygons,
            double cellSize)
        {
            m_vertices = &vertices;
            m_polygons = &polygons;
            m_invCell = 1.0 / std::max(1e-6, cellSize);
            m_cells.clear();
            m_faceSlots.assign(polygons.size(), {});
            m_slots.clear();
            m_slots.reserve(polygons.size() * 2);
            for (size_t f = 0; f < polygons.size(); ++f)
                insertFace(f);
            m_visited.assign(m_slots.size(), 0);
            m_stamp = 1;
        }

        void removeFace(size_t f)
        {
            if (f >= m_faceSlots.size())
                return;
            for (const size_t slotIdx : m_faceSlots[f]) {
                TriSlot& slot = m_slots[slotIdx];
                if (!slot.active)
                    continue;
                for (int64_t cz = slot.bmin[2]; cz <= slot.bmax[2]; ++cz) {
                    for (int64_t cy = slot.bmin[1]; cy <= slot.bmax[1]; ++cy) {
                        for (int64_t cx = slot.bmin[0]; cx <= slot.bmax[0]; ++cx) {
                            auto it = m_cells.find(packCell(cx, cy, cz));
                            if (it == m_cells.end())
                                continue;
                            auto& vec = it->second;
                            for (size_t i = 0; i < vec.size(); ++i) {
                                if (vec[i] == slotIdx) {
                                    vec[i] = vec.back();
                                    vec.pop_back();
                                    break;
                                }
                            }
                        }
                    }
                }
                slot.active = false;
            }
            m_faceSlots[f].clear();
        }

        void insertFace(size_t f)
        {
            if (f >= m_polygons->size())
                return;
            const auto& face = (*m_polygons)[f];
            if (face.size() < 3)
                return;
            if (f >= m_faceSlots.size())
                m_faceSlots.resize(f + 1);
            for (size_t i = 1; i + 1 < face.size(); ++i) {
                const size_t i0 = face[0], i1 = face[i], i2 = face[i + 1];
                if (i0 >= m_vertices->size() || i1 >= m_vertices->size() || i2 >= m_vertices->size())
                    continue;
                TriSlot slot;
                slot.faceIndex = f;
                slot.v[0] = i0;
                slot.v[1] = i1;
                slot.v[2] = i2;
                slot.active = true;
                computeBounds(slot);
                const size_t slotIdx = m_slots.size();
                m_slots.push_back(slot);
                m_faceSlots[f].push_back(slotIdx);
                for (int64_t cz = slot.bmin[2]; cz <= slot.bmax[2]; ++cz) {
                    for (int64_t cy = slot.bmin[1]; cy <= slot.bmax[1]; ++cy) {
                        for (int64_t cx = slot.bmin[0]; cx <= slot.bmax[0]; ++cx)
                            m_cells[packCell(cx, cy, cz)].push_back(slotIdx);
                    }
                }
            }
            if (m_visited.size() < m_slots.size())
                m_visited.resize(m_slots.size(), 0);
        }

        template <typename FaceRange>
        size_t countFaceSetSelfIntersections(const FaceRange& faces)
        {
            size_t hits = 0;
            for (const size_t f : faces) {
                if (f >= m_polygons->size())
                    continue;
                const auto& face = (*m_polygons)[f];
                if (face.size() < 3)
                    continue;
                for (size_t i = 1; i + 1 < face.size(); ++i) {
                    const size_t a0 = face[0], a1 = face[i], a2 = face[i + 1];
                    if (a0 >= m_vertices->size() || a1 >= m_vertices->size() || a2 >= m_vertices->size())
                        continue;
                    TriSlot probe;
                    probe.faceIndex = f;
                    probe.v[0] = a0;
                    probe.v[1] = a1;
                    probe.v[2] = a2;
                    computeBounds(probe);
                    const uint32_t stamp = nextStamp();
                    bool triHit = false;
                    for (int64_t cz = probe.bmin[2]; cz <= probe.bmax[2] && !triHit; ++cz) {
                        for (int64_t cy = probe.bmin[1]; cy <= probe.bmax[1] && !triHit; ++cy) {
                            for (int64_t cx = probe.bmin[0]; cx <= probe.bmax[0] && !triHit; ++cx) {
                                const auto it = m_cells.find(packCell(cx, cy, cz));
                                if (it == m_cells.end())
                                    continue;
                                for (const size_t slotIdx : it->second) {
                                    if (m_visited[slotIdx] == stamp)
                                        continue;
                                    m_visited[slotIdx] = stamp;
                                    const TriSlot& other = m_slots[slotIdx];
                                    if (!other.active || other.faceIndex == f)
                                        continue;
                                    if (sharesVertex(probe.v, other.v))
                                        continue;
                                    if (!boxesOverlap(probe.lo, probe.hi, other.lo, other.hi))
                                        continue;
                                    if (geom_detail::trianglesProperlyIntersect(
                                            (*m_vertices)[a0], (*m_vertices)[a1], (*m_vertices)[a2],
                                            (*m_vertices)[other.v[0]], (*m_vertices)[other.v[1]], (*m_vertices)[other.v[2]])) {
                                        triHit = true;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    if (triHit)
                        ++hits;
                }
            }
            return hits;
        }

    private:
        struct TriSlot {
            size_t faceIndex = 0;
            size_t v[3] = { 0, 0, 0 };
            Vector3 lo;
            Vector3 hi;
            int64_t bmin[3] = { 0, 0, 0 };
            int64_t bmax[3] = { 0, 0, 0 };
            bool active = false;
        };

        static uint64_t packCell(int64_t x, int64_t y, int64_t z)
        {
            const uint64_t ux = static_cast<uint64_t>(x + (1ll << 20)) & 0x1fffffull;
            const uint64_t uy = static_cast<uint64_t>(y + (1ll << 20)) & 0x1fffffull;
            const uint64_t uz = static_cast<uint64_t>(z + (1ll << 20)) & 0x1fffffull;
            return (ux << 42) | (uy << 21) | uz;
        }

        static bool sharesVertex(const size_t a[3], const size_t b[3])
        {
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j)
                    if (a[i] == b[j])
                        return true;
            return false;
        }

        static bool boxesOverlap(const Vector3& aLo, const Vector3& aHi,
            const Vector3& bLo, const Vector3& bHi)
        {
            return aLo.x() <= bHi.x() && aHi.x() >= bLo.x()
                && aLo.y() <= bHi.y() && aHi.y() >= bLo.y()
                && aLo.z() <= bHi.z() && aHi.z() >= bLo.z();
        }

        void computeBounds(TriSlot& slot) const
        {
            const Vector3& p0 = (*m_vertices)[slot.v[0]];
            const Vector3& p1 = (*m_vertices)[slot.v[1]];
            const Vector3& p2 = (*m_vertices)[slot.v[2]];
            slot.lo = Vector3(std::min({ p0.x(), p1.x(), p2.x() }),
                std::min({ p0.y(), p1.y(), p2.y() }),
                std::min({ p0.z(), p1.z(), p2.z() }));
            slot.hi = Vector3(std::max({ p0.x(), p1.x(), p2.x() }),
                std::max({ p0.y(), p1.y(), p2.y() }),
                std::max({ p0.z(), p1.z(), p2.z() }));
            for (int ax = 0; ax < 3; ++ax) {
                int64_t lo = static_cast<int64_t>(std::floor(slot.lo[ax] * m_invCell));
                int64_t hi = static_cast<int64_t>(std::floor(slot.hi[ax] * m_invCell));
                if (hi - lo > 8)
                    hi = lo + 8;
                slot.bmin[ax] = lo;
                slot.bmax[ax] = hi;
            }
        }

        uint32_t nextStamp()
        {
            if (m_stamp == std::numeric_limits<uint32_t>::max()) {
                std::fill(m_visited.begin(), m_visited.end(), 0);
                m_stamp = 1;
            }
            return m_stamp++;
        }

        const std::vector<Vector3>* m_vertices = nullptr;
        const std::vector<std::vector<size_t>>* m_polygons = nullptr;
        double m_invCell = 1.0;
        std::vector<TriSlot> m_slots;
        std::vector<std::vector<size_t>> m_faceSlots;
        std::unordered_map<uint64_t, std::vector<size_t>> m_cells;
        std::vector<uint32_t> m_visited;
        uint32_t m_stamp = 1;
    };

} // namespace

size_t QuadExtractor::Impl::splitHighValenceQuadVertices(size_t maximumSplits)
{
    if (0 == maximumSplits || output.polygons.empty() || output.vertices.empty())
        return 0;

    size_t totalSplits = 0;
    const double creaseCos = detail::creaseCosThreshold(ctrl.options.sharpEdgeDegrees);
    const double meanEdge = remeshedMeanEdgeLength();
    if (!(meanEdge > 0.0))
        return 0;
    const bool trace = nullptr != getEnvironment("AR_TOPO_STATS");
    const auto globalSelfIntersections = [&]() {
        LocalTriGrid grid;
        grid.build(output.vertices, output.polygons, 1.5 * meanEdge);
        std::vector<size_t> all(output.polygons.size());
        for (size_t f = 0; f < all.size(); ++f)
            all[f] = f;
        return grid.countFaceSetSelfIntersections(all);
    };
    if (trace)
        Log::write(Log::Debug, "[split] entering with " + std::to_string(globalSelfIntersections()) + " self intersection(s)");
    const auto traceSkip = [&](size_t v, size_t d, const char* reason, const std::string& detail) {
        if (trace)
            Log::write(Log::Debug, "[split] v=" + std::to_string(v) + " d=" + std::to_string(d) + " skipped: " + reason + detail);
    };

    for (size_t round = 0; round < 8 && totalSplits < maximumSplits; ++round) {
        const size_t vertexCount = output.vertices.size();
        std::vector<std::vector<size_t>> vertexFaces(vertexCount);
        std::unordered_map<std::pair<size_t, size_t>, std::vector<size_t>, detail::CleanupEdgeHash> edgeFaces;
        edgeFaces.reserve(output.polygons.size() * 2);

        for (size_t f = 0; f < output.polygons.size(); ++f) {
            const auto& face = output.polygons[f];
            for (size_t k = 0; k < face.size(); ++k) {
                const size_t u = face[k];
                const size_t v = face[(k + 1) % face.size()];
                if (u < vertexCount)
                    vertexFaces[u].push_back(f);
                edgeFaces[{ std::min(u, v), std::max(u, v) }].push_back(f);
            }
        }

        std::vector<uint8_t> vertexBoundaryBlocked(vertexCount, 0);
        std::vector<uint8_t> vertexCreaseBlocked(vertexCount, 0);
        for (const auto& [edge, owners] : edgeFaces) {
            if (owners.size() != 2) {
                if (edge.first < vertexCount)
                    vertexBoundaryBlocked[edge.first] = 1;
                if (edge.second < vertexCount)
                    vertexBoundaryBlocked[edge.second] = 1;
                continue;
            }
            if (creaseCos > -1.5) {
                const Vector3 n0 = detail::polygonAreaNormal(output.vertices, output.polygons[owners[0]]).normalized();
                const Vector3 n1 = detail::polygonAreaNormal(output.vertices, output.polygons[owners[1]]).normalized();
                if (!n0.isZero() && !n1.isZero() && Vector3::dotProduct(n0, n1) < creaseCos) {
                    if (edge.first < vertexCount)
                        vertexCreaseBlocked[edge.first] = 1;
                    if (edge.second < vertexCount)
                        vertexCreaseBlocked[edge.second] = 1;
                }
            }
        }

        LocalTriGrid triGrid;
        triGrid.build(output.vertices, output.polygons, 1.5 * meanEdge);

        size_t roundSplits = 0;
        std::vector<uint8_t> vertexDirty(vertexCount, 0);
        for (size_t v = 0; v < vertexCount && totalSplits < maximumSplits; ++v) {
            const auto& vf = vertexFaces[v];
            const size_t d = vf.size();
            if (d < 6)
                continue;
            if (vertexBoundaryBlocked[v]) {
                traceSkip(v, d, "open or non manifold edge in the ring", "");
                continue;
            }
            if (vertexDirty[v])
                continue;
            if (d < 8 && vertexCreaseBlocked[v]) {
                traceSkip(v, d, "crease in the ring below eight", "");
                continue;
            }
            bool allTriOrQuad = true;
            for (size_t f : vf) {
                const size_t n = output.polygons[f].size();
                if (n != 3 && n != 4) {
                    allTriOrQuad = false;
                    break;
                }
            }
            if (!allTriOrQuad) {
                traceSkip(v, d, "an incident face is not a triangle or a quad", "");
                continue;
            }

            // Order incident faces cyclically around v:
            // each face has (..., ringVerts[m], v, nextRadial, ...).
            std::vector<size_t> ringFaces;
            std::vector<size_t> ringVerts;
            ringFaces.reserve(d);
            ringVerts.reserve(d);

            auto findCornersAroundV = [&](size_t faceIdx, size_t* prevOut, size_t* nextOut) -> bool {
                const auto& face = output.polygons[faceIdx];
                const size_t n = face.size();
                for (size_t k = 0; k < n; ++k) {
                    if (face[k] == v) {
                        *prevOut = face[(k + n - 1) % n];
                        *nextOut = face[(k + 1) % n];
                        return true;
                    }
                }
                return false;
            };

            std::vector<uint8_t> usedFace(d, 0);
            size_t prev0 = 0, next0 = 0;
            if (!findCornersAroundV(vf[0], &prev0, &next0))
                continue;
            ringFaces.push_back(vf[0]);
            ringVerts.push_back(prev0);
            usedFace[0] = 1;
            size_t curNext = next0;
            bool cycleOk = true;
            for (size_t step = 1; step < d; ++step) {
                size_t foundIdx = d;
                size_t fp = 0, fn = 0;
                for (size_t cand = 0; cand < d; ++cand) {
                    if (usedFace[cand])
                        continue;
                    if (findCornersAroundV(vf[cand], &fp, &fn) && fp == curNext) {
                        foundIdx = cand;
                        break;
                    }
                }
                if (foundIdx == d) {
                    cycleOk = false;
                    break;
                }
                usedFace[foundIdx] = 1;
                ringFaces.push_back(vf[foundIdx]);
                ringVerts.push_back(fp);
                curNext = fn;
            }
            if (!cycleOk || curNext != prev0 || ringFaces.size() != d) {
                traceSkip(v, d, "the face fan does not close",
                    " (cycleOk=" + std::to_string(cycleOk ? 1 : 0) + " ring=" + std::to_string(ringFaces.size()) + ")");
                continue;
            }

            bool neighborDirtyOrBlocked = false;
            for (size_t rv : ringVerts) {
                if (rv >= vertexCount || vertexDirty[rv]) {
                    neighborDirtyOrBlocked = true;
                    break;
                }
            }
            if (neighborDirtyOrBlocked) {
                traceSkip(v, d, "a ring vertex was already split this round", "");
                continue;
            }

            // Collect and rank split pairs (k0, k1 = (k0 + d/2) % d) that strictly
            // reduce valence energy sum((v-4)^2) and point in opposite directions.
            struct SplitCandidate {
                double score;
                size_t k0;
                size_t k1;
            };
            std::vector<SplitCandidate> candidates;
            candidates.reserve(d);
            size_t rejNeighbourValence = 0, rejEnergy = 0, rejExistingChord = 0, rejNotOpposite = 0;
            const size_t half = d / 2;
            const size_t d1 = half + 1;
            const size_t d2 = (d - half) + 1;
            const size_t maxAllowedNeighborVal = (d >= 10) ? 6 : ((d >= 8) ? 5 : 4);
            const Vector3 pv = output.vertices[v];
            for (size_t k0 = 0; k0 < d; ++k0) {
                const size_t k1 = (k0 + half) % d;
                const size_t u0 = ringVerts[k0];
                const size_t u1 = ringVerts[k1];
                if (u0 == u1)
                    continue;
                const size_t v0 = vertexFaces[u0].size();
                const size_t v1 = vertexFaces[u1].size();
                if (v0 > maxAllowedNeighborVal || v1 > maxAllowedNeighborVal) {
                    ++rejNeighbourValence;
                    continue;
                }
                const int64_t energyBefore = valenceEnergySq(d) + valenceEnergySq(v0) + valenceEnergySq(v1);
                const int64_t energyAfter = valenceEnergySq(d1) + valenceEnergySq(d2)
                    + valenceEnergySq(v0 + 1) + valenceEnergySq(v1 + 1);
                if (energyAfter >= energyBefore) {
                    ++rejEnergy;
                    continue;
                }
                if (edgeFaces.contains({ std::min(u0, u1), std::max(u0, u1) })) {
                    ++rejExistingChord;
                    continue;
                }
                // A chord that already is the diagonal of one of the fan's own quads
                // would put the new quad on top of it; the two would then share both of
                // their long edges.
                bool chordIsADiagonal = false;
                for (const size_t f : vf) {
                    const auto& face = output.polygons[f];
                    if (std::find(face.begin(), face.end(), u0) != face.end()
                        && std::find(face.begin(), face.end(), u1) != face.end()) {
                        chordIsADiagonal = true;
                        break;
                    }
                }
                if (chordIsADiagonal) {
                    ++rejExistingChord;
                    continue;
                }
                const Vector3 dir0 = (output.vertices[u0] - pv).normalized();
                const Vector3 dir1 = (output.vertices[u1] - pv).normalized();
                const double opp = Vector3::dotProduct(dir0, dir1);
                if (opp > -0.20) {
                    ++rejNotOpposite;
                    continue;
                }
                const double score = (double)(energyAfter - energyBefore) + 0.5 * opp;
                candidates.push_back({ score, k0, k1 });
            }
            if (candidates.empty()) {
                traceSkip(v, d, "no admissible split pair",
                    " (neighbour over the cap " + std::to_string(rejNeighbourValence)
                        + ", energy " + std::to_string(rejEnergy)
                        + ", chord already an edge " + std::to_string(rejExistingChord)
                        + ", not opposite " + std::to_string(rejNotOpposite) + ")");
                continue;
            }
            std::sort(candidates.begin(), candidates.end(), [](const SplitCandidate& a, const SplitCandidate& b) {
                if (a.score != b.score)
                    return a.score < b.score;
                return a.k0 < b.k0;
            });

            // Compute average normal around v once, then try ranked split pairs.
            Vector3 avgNormal;
            for (size_t f : ringFaces)
                avgNormal += detail::polygonAreaNormal(output.vertices, output.polygons[f]);
            avgNormal.normalize();
            if (avgNormal.isZero())
                continue;

            double minSpokeLen = std::numeric_limits<double>::max();
            for (size_t rv : ringVerts) {
                const double len = (output.vertices[rv] - pv).length();
                if (len < minSpokeLen)
                    minSpokeLen = len;
            }
            const double localStep = (d >= 8)
                ? std::max(0.18 * meanEdge, 0.30 * minSpokeLen)
                : std::min(0.18 * meanEdge, 0.30 * minSpokeLen);
            const double baseStep = std::min(localStep, 0.45 * minSpokeLen);
            if (!(baseStep > 1e-6 * meanEdge))
                continue;

            // One scaled Jacobian per ring face, before anything moves: the split is
            // judged against each face's own previous value, not against the worst one
            // in the ring.  A shared floor taken from a neighbourhood that already
            // holds a folded quad is zero, and then every candidate fails for a reason
            // the split did not cause.
            std::vector<double> ringSjBefore(ringFaces.size(), 1.0);
            for (size_t k = 0; k < ringFaces.size(); ++k) {
                if (4 == output.polygons[ringFaces[k]].size())
                    ringSjBefore[k] = quadMinScaledJacobian(output.vertices, output.polygons[ringFaces[k]], avgNormal);
            }

            // The self intersection guard watches the split's whole neighbourhood,
            // not only the faces it rewrites: the new quad and the two moved apexes can
            // cross a face that merely shares a vertex with the ring, and counting
            // crossings among the rewritten faces alone would miss that.
            std::vector<size_t> splitNeighbourhood;
            {
                std::unordered_set<size_t> splitVerts(ringVerts.begin(), ringVerts.end());
                splitVerts.insert(v);
                for (size_t f = 0; f < output.polygons.size(); ++f) {
                    for (size_t vi : output.polygons[f]) {
                        if (splitVerts.contains(vi)) {
                            splitNeighbourhood.push_back(f);
                            break;
                        }
                    }
                }
            }
            const size_t siBefore = triGrid.countFaceSetSelfIntersections(splitNeighbourhood);
            const Vector2 vUv = (v < output.vertexUvs.size()) ? output.vertexUvs[v] : Vector2();
            const Vector3 oldPosV = output.vertices[v];

            bool splitCommitted = false;
            std::string rejectNote = "every candidate failed the normal or the scaled Jacobian check";
            for (const SplitCandidate& cand : candidates) {
                Vector3 cKeep, cNew;
                size_t cntKeep = 0, cntNew = 0;
                // Keep sectors [cand.k0 .. cand.k1) on v; move [cand.k1 .. cand.k0) to vNew.
                std::vector<size_t> newFanFaces;
                for (size_t step = 0; step < d; ++step) {
                    const size_t idx = (cand.k0 + step) % d;
                    const auto& f = output.polygons[ringFaces[idx]];
                    Vector3 fc;
                    for (size_t vi : f)
                        fc += output.vertices[vi];
                    fc /= static_cast<double>(f.size());
                    if (step < half) {
                        cKeep += fc;
                        ++cntKeep;
                    } else {
                        cNew += fc;
                        ++cntNew;
                        newFanFaces.push_back(ringFaces[idx]);
                    }
                }
                if (cntKeep == 0 || cntNew == 0)
                    continue;
                cKeep /= (double)cntKeep;
                cNew /= (double)cntNew;

                Vector3 dirKeep = cKeep - pv;
                dirKeep = dirKeep - Vector3::dotProduct(dirKeep, avgNormal) * avgNormal;
                dirKeep.normalize();
                Vector3 dirNew = cNew - pv;
                dirNew = dirNew - Vector3::dotProduct(dirNew, avgNormal) * avgNormal;
                dirNew.normalize();

                const size_t u0 = ringVerts[cand.k0];
                const size_t u1 = ringVerts[cand.k1];

                // Two axes for separating the apexes.  The first follows the two
                // sectors' own centroids, which is the natural direction when the fan
                // is flat.  The second is the chord's normal in the tangent plane: the
                // quad the split creates has the chord as one diagonal, so it is convex
                // exactly when the two apexes sit on opposite sides of that chord.  On
                // a crumpled fan the sector centroids can both point the same way and
                // only the second axis produces a sound quad at all.
                Vector3 chordNormal = Vector3::crossProduct(avgNormal, output.vertices[u1] - output.vertices[u0]);
                chordNormal = chordNormal - Vector3::dotProduct(chordNormal, avgNormal) * avgNormal;
                chordNormal.normalize();
                if (!chordNormal.isZero() && Vector3::dotProduct(chordNormal, dirKeep) < 0.0)
                    chordNormal = -1.0 * chordNormal;
                std::vector<std::pair<Vector3, Vector3>> axes;
                if (!chordNormal.isZero())
                    axes.emplace_back(Vector3(), -2.0 * chordNormal);
                axes.emplace_back(dirKeep, dirNew);
                if (!chordNormal.isZero()) {
                    axes.emplace_back(chordNormal, -1.0 * chordNormal);
                    // Third option: leave the vertex where it is and only lift the
                    // half that is moved.  The kept fan keeps its exact geometry, so a
                    // ring that is already crumpled cannot be made worse on that side.
                    axes.emplace_back(Vector3(), -2.0 * chordNormal);
                }
                // Progressively smaller displacements: the smallest one still keeps
                // the two apexes apart, so a ring that only tolerates a small move is
                // not lost to the first step length tried.
                for (const auto& [axisKeep, axisNew] : axes)
                    for (const double stepLen : { 2.0 * baseStep, 1.5 * baseStep, baseStep }) {
                        Vector3 posKeep = pv + stepLen * axisKeep;
                        Vector3 posNew = pv + stepLen * axisNew;
                        Vector3 projKeep, projNew;
                        if (projectPointToSource(posKeep, meanEdge, &projKeep, &avgNormal))
                            posKeep = projKeep;
                        if (projectPointToSource(posNew, meanEdge, &projNew, &avgNormal))
                            posNew = projNew;
                        if ((posKeep - posNew).lengthSquared() <= 1e-6 * meanEdge * meanEdge)
                            continue;

                        const size_t vNew = appendRemeshedVertex(posNew, vUv);
                        output.vertices[v] = posKeep;

                        for (size_t f : newFanFaces) {
                            for (size_t& vi : output.polygons[f]) {
                                if (vi == v)
                                    vi = vNew;
                            }
                        }
                        const size_t newFaceIdx = output.polygons.size();
                        output.polygons.push_back({ v, u0, vNew, u1 });

                        // A ring face has to come out no worse than it went in, and the
                        // face the split creates has to be sound.  Deepening a fold that
                        // was already there is refused; so is a fold that was not.
                        bool splitValid = true;
                        auto checkFace = [&](size_t fIdx, double sjBefore, bool ringFace) {
                            const auto& face = output.polygons[fIdx];
                            const Vector3 fn = detail::polygonAreaNormal(output.vertices, face).normalized();
                            const double normalDot = fn.isZero() ? -1.0 : Vector3::dotProduct(fn, avgNormal);
                            const bool alreadyFolded = ringFace && sjBefore <= 0.0;
                            if (!alreadyFolded && normalDot <= 0.25) {
                                splitValid = false;
                                rejectNote = "face " + std::to_string(fIdx) + " normal dot " + std::to_string(normalDot);
                                return;
                            }
                            if (4 != face.size())
                                return;
                            const double sj = quadMinScaledJacobian(output.vertices, face, avgNormal);
                            // A healthy ring face keeps the quality floor it had.  A ring
                            // face that is *already* folded is not evidence against the
                            // split - it was folded before the split existed - so it is
                            // held to a relative bound instead: it may not come out more
                            // than 2% more folded than it went in.  That keeps the promise
                            // the pass makes (no new negative Jacobian, no existing one
                            // made materially worse) without turning a damaged
                            // neighbourhood into a permanent veto on splitting the pole
                            // inside it.
                            const double floor = ringFace
                                ? (sjBefore > 0.0 ? std::min(0.05, sjBefore - 1e-4)
                                                  : sjBefore * 1.02 - 1e-6)
                                : 0.05;
                            if (sj <= floor) {
                                splitValid = false;
                                rejectNote = "face " + std::to_string(fIdx) + " sj " + std::to_string(sj)
                                    + " <= floor " + std::to_string(floor);
                            }
                        };
                        for (size_t k = 0; k < ringFaces.size(); ++k) {
                            checkFace(ringFaces[k], ringSjBefore[k], true);
                            if (!splitValid)
                                break;
                        }
                        if (splitValid)
                            checkFace(newFaceIdx, 1.0, false);

                        if (splitValid) {
                            // No edge may end up with more than two faces: a new quad that
                            // lands on a face already holding the same corner triple turns an
                            // edge into a three face edge, and no geometric test sees it.
                            const size_t newEdges[4][2] = { { v, u0 }, { u0, vNew }, { vNew, u1 }, { u1, v } };
                            for (const auto& newEdge : newEdges) {
                                const size_t low = std::min(newEdge[0], newEdge[1]);
                                const size_t high = std::max(newEdge[0], newEdge[1]);
                                size_t owners = 0;
                                for (const auto& face : output.polygons) {
                                    for (size_t i = 0; i < face.size(); ++i) {
                                        if (std::min(face[i], face[(i + 1) % face.size()]) == low
                                            && std::max(face[i], face[(i + 1) % face.size()]) == high) {
                                            ++owners;
                                            break;
                                        }
                                    }
                                }
                                if (owners > 2) {
                                    splitValid = false;
                                    rejectNote = "the new quad reuses an existing edge";
                                    break;
                                }
                            }
                        }
                        if (splitValid) {
                            for (const size_t f : splitNeighbourhood) {
                                triGrid.removeFace(f);
                                triGrid.insertFace(f);
                            }
                            triGrid.insertFace(newFaceIdx);
                            std::vector<size_t> checkFaces = splitNeighbourhood;
                            checkFaces.push_back(newFaceIdx);
                            const size_t siAfter = triGrid.countFaceSetSelfIntersections(checkFaces);
                            if (siAfter > siBefore) {
                                splitValid = false;
                                rejectNote = "the split introduced a self intersection (" + std::to_string(siBefore)
                                    + " -> " + std::to_string(siAfter) + ")";
                            }
                        }

                        if (!splitValid) {
                            // Roll back cleanly.
                            triGrid.removeFace(newFaceIdx);
                            output.polygons.pop_back();
                            for (size_t f : newFanFaces) {
                                for (size_t& vi : output.polygons[f]) {
                                    if (vi == vNew)
                                        vi = v;
                                }
                            }
                            output.vertices[v] = oldPosV;
                            truncateRemeshedVertices(vNew);
                            for (const size_t f : splitNeighbourhood) {
                                triGrid.removeFace(f);
                                triGrid.insertFace(f);
                            }
                            continue;
                        }

                        splitCommitted = true;
                        break;
                    }
                if (splitCommitted)
                    break;
            }
            if (!splitCommitted) {
                traceSkip(v, d, "no candidate committed", " (" + rejectNote + ")");
                continue;
            }

            vertexDirty[v] = 1;
            for (size_t rv : ringVerts) {
                if (rv < vertexCount)
                    vertexDirty[rv] = 1;
            }
            ++roundSplits;
            ++totalSplits;
        }
        if (0 == roundSplits)
            break;
    }
    if (trace)
        Log::write(Log::Debug, "[split] global self intersections now " + std::to_string(globalSelfIntersections()));
    return totalSplits;
}

size_t QuadExtractor::Impl::collapseQuadValenceDipoles(size_t maximumCollapses)
{
    if (0 == maximumCollapses || output.polygons.empty() || output.vertices.empty())
        return 0;

    const double creaseCos = detail::creaseCosThreshold(ctrl.options.sharpEdgeDegrees);
    const double meanEdge = remeshedMeanEdgeLength();
    if (!(meanEdge > 0.0))
        return 0;

    size_t totalCollapses = 0;
    for (size_t round = 0; round < 3 && totalCollapses < maximumCollapses; ++round) {
        const size_t vertexCount = output.vertices.size();
        const size_t faceCount = output.polygons.size();
        std::vector<std::vector<size_t>> vertexFaces(vertexCount);
        std::unordered_map<std::pair<size_t, size_t>, std::vector<size_t>, detail::CleanupEdgeHash> edgeFaces;
        edgeFaces.reserve(faceCount * 2);

        for (size_t f = 0; f < faceCount; ++f) {
            const auto& face = output.polygons[f];
            for (size_t k = 0; k < face.size(); ++k) {
                const size_t u = face[k];
                const size_t v = face[(k + 1) % face.size()];
                if (u < vertexCount)
                    vertexFaces[u].push_back(f);
                edgeFaces[{ std::min(u, v), std::max(u, v) }].push_back(f);
            }
        }

        // Before the doublets, the flips that make them.  A dipole sits in a quad as
        // two diagonals (two valence three corners, two valence five ones) and the
        // collapse below can only take one that already looks like that; a flip carries
        // a pole across a quad to arrange it.  A flip keeps the face count - the budget
        // holds no room for removed quads - and is taken only when it removes two poles
        // outright: the shared edge's endpoints give one each (five to four) and the two
        // opposite corners take one each (three to four).
        std::vector<size_t> valence(vertexCount, 0);
        for (size_t vertex = 0; vertex < vertexCount; ++vertex)
            valence[vertex] = vertexFaces[vertex].size();
        const auto rebuildValenceIndex = [&]() {
            vertexFaces.assign(vertexCount, {});
            edgeFaces.clear();
            for (size_t f = 0; f < output.polygons.size(); ++f) {
                const auto& face = output.polygons[f];
                for (size_t k = 0; k < face.size(); ++k) {
                    const size_t u = face[k];
                    const size_t next = face[(k + 1) % face.size()];
                    if (u < vertexCount)
                        vertexFaces[u].push_back(f);
                    edgeFaces[{ std::min(u, next), std::max(u, next) }].push_back(f);
                }
            }
            for (size_t vertex = 0; vertex < vertexCount; ++vertex)
                valence[vertex] = vertexFaces[vertex].size();
        };
        const auto quadsAreSound = [&](const std::vector<size_t>& first, const std::vector<size_t>& second,
                                       const Vector3& reference) {
            for (const std::vector<size_t>* face : { &first, &second }) {
                const Vector3 normal = detail::polygonAreaNormal(output.vertices, *face).normalized();
                if (normal.isZero() || Vector3::dotProduct(normal, reference) <= 0.25)
                    return false;
                // The scaled Jacobian is taken against the quad's own area normal, so a
                // quad that folds out of its own plane fails here without a separate
                // planarity test.
                if (quadMinScaledJacobian(output.vertices, *face, reference) <= 0.05)
                    return false;
            }
            return true;
        };
        size_t roundFlips = 0;
        for (size_t sweep = 0; sweep < 4; ++sweep) {
            int bestDelta = -1;
            std::vector<size_t> bestFirst, bestSecond;
            size_t bestFirstFace = 0, bestSecondFace = 0;
            for (const auto& [edge, owners] : edgeFaces) {
                if (2 != owners.size())
                    continue;
                const auto& quadFirst = output.polygons[owners[0]];
                const auto& quadSecond = output.polygons[owners[1]];
                if (4 != quadFirst.size() || 4 != quadSecond.size())
                    continue;
                const Vector3 normalFirst = detail::polygonAreaNormal(output.vertices, quadFirst).normalized();
                const Vector3 normalSecond = detail::polygonAreaNormal(output.vertices, quadSecond).normalized();
                if (normalFirst.isZero() || normalSecond.isZero())
                    continue;
                if (creaseCos > -1.5 && Vector3::dotProduct(normalFirst, normalSecond) < creaseCos)
                    continue;
                const Vector3 reference = (normalFirst + normalSecond).normalized();
                if (reference.isZero())
                    continue;
                // The shared edge has to run a->b in one quad and b->a in the other,
                // otherwise the two are wound the same way and there is no hexagon.
                // Hexagon in winding order: a, p, q, b, x, y, with a-b the shared edge.
                size_t hexA = 0, hexB = 0, hexP = 0, hexQ = 0, hexX = 0, hexY = 0;
                bool found = false;
                for (size_t k = 0; k < 4 && !found; ++k) {
                    const size_t u = quadFirst[k];
                    const size_t w = quadFirst[(k + 1) % 4];
                    for (size_t m = 0; m < 4; ++m) {
                        if (quadSecond[m] != w || quadSecond[(m + 1) % 4] != u)
                            continue;
                        hexA = u;
                        hexB = w;
                        hexX = quadFirst[(k + 2) % 4];
                        hexY = quadFirst[(k + 3) % 4];
                        hexP = quadSecond[(m + 2) % 4];
                        hexQ = quadSecond[(m + 3) % 4];
                        found = true;
                        break;
                    }
                }
                if (!found)
                    continue;
                // A doublet (two quads sharing two edges) has fewer than six distinct
                // corners and flipping it would fold a vertex onto itself; the merge pass
                // that runs before this one is the place for those.
                const size_t hexagonVerts[6] = { hexA, hexB, hexP, hexQ, hexX, hexY };
                bool distinctHexagon = true;
                for (size_t i = 0; i < 6 && distinctHexagon; ++i)
                    for (size_t k = i + 1; k < 6; ++k)
                        if (hexagonVerts[i] == hexagonVerts[k])
                            distinctHexagon = false;
                if (!distinctHexagon)
                    continue;
                // The diagonals that are not the shared edge: (p,x) and (q,y).  Either
                // one splits the hexagon back into two quads.
                const std::pair<size_t, size_t> diagonals[2] = { { hexP, hexX }, { hexQ, hexY } };
                const std::vector<size_t> splitFirst[2] = { { hexP, hexQ, hexB, hexX }, { hexQ, hexB, hexX, hexY } };
                const std::vector<size_t> splitSecond[2] = { { hexP, hexX, hexY, hexA }, { hexQ, hexY, hexA, hexP } };
                for (size_t option = 0; option < 2; ++option) {
                    const size_t gainFirst = diagonals[option].first;
                    const size_t gainSecond = diagonals[option].second;
                    if (edgeFaces.contains({ std::min(gainFirst, gainSecond), std::max(gainFirst, gainSecond) }))
                        continue;
                    int delta = 0;
                    bool admissible = true;
                    for (const auto& [vertex, step] : { std::make_pair(hexA, -1), std::make_pair(hexB, -1),
                             std::make_pair(gainFirst, 1), std::make_pair(gainSecond, 1) }) {
                        const long long after = (long long)valence[vertex] + step;
                        if (after < 3 || after > 6) {
                            admissible = false;
                            break;
                        }
                        const int before = (0 == valence[vertex] || 4 == valence[vertex]) ? 0 : 1;
                        const int now = (4 == after) ? 0 : 1;
                        delta += now - before;
                    }
                    if (!admissible || delta >= bestDelta)
                        continue;
                    if (!quadsAreSound(splitFirst[option], splitSecond[option], reference))
                        continue;
                    bestDelta = delta;
                    bestFirst = splitFirst[option];
                    bestSecond = splitSecond[option];
                    bestFirstFace = owners[0];
                    bestSecondFace = owners[1];
                }
            }
            if (bestDelta > -2 || bestFirst.empty())
                break;
            output.polygons[bestFirstFace] = bestFirst;
            output.polygons[bestSecondFace] = bestSecond;
            rebuildValenceIndex();
            ++roundFlips;
        }

        std::vector<uint8_t> vertexBlocked(vertexCount, 0);
        for (const auto& [edge, owners] : edgeFaces) {
            if (owners.size() != 2) {
                if (edge.first < vertexCount)
                    vertexBlocked[edge.first] = 1;
                if (edge.second < vertexCount)
                    vertexBlocked[edge.second] = 1;
                continue;
            }
            if (creaseCos > -1.5) {
                const Vector3 n0 = detail::polygonAreaNormal(output.vertices, output.polygons[owners[0]]).normalized();
                const Vector3 n1 = detail::polygonAreaNormal(output.vertices, output.polygons[owners[1]]).normalized();
                if (!n0.isZero() && !n1.isZero() && Vector3::dotProduct(n0, n1) < creaseCos) {
                    if (edge.first < vertexCount)
                        vertexBlocked[edge.first] = 1;
                    if (edge.second < vertexCount)
                        vertexBlocked[edge.second] = 1;
                }
            }
        }

        LocalTriGrid triGrid;
        triGrid.build(output.vertices, output.polygons, 1.5 * meanEdge);

        std::vector<uint8_t> faceRemoved(faceCount, 0);
        std::vector<uint8_t> vertexDirty(vertexCount, 0);
        size_t roundCollapses = 0;

        for (size_t f = 0; f < faceCount && totalCollapses < maximumCollapses; ++f) {
            if (faceRemoved[f] || 4 != output.polygons[f].size())
                continue;
            const auto faceCopy = output.polygons[f];
            for (size_t diag = 0; diag < 2 && !faceRemoved[f]; ++diag) {
                const size_t a = faceCopy[diag];
                const size_t b = faceCopy[diag + 1];
                const size_t c = faceCopy[diag + 2];
                const size_t d = faceCopy[(diag + 3) % 4];
                if (a >= vertexCount || b >= vertexCount || c >= vertexCount || d >= vertexCount)
                    continue;
                if (vertexBlocked[a] || vertexBlocked[c] || vertexDirty[a] || vertexDirty[c] || vertexDirty[b] || vertexDirty[d])
                    continue;
                if (vertexFaces[a].size() != 3 || vertexFaces[c].size() != 3)
                    continue;
                if (vertexFaces[b].size() < 5 || vertexFaces[d].size() < 5)
                    continue;
                if (edgeFaces.contains({ std::min(a, c), std::max(a, c) }))
                    continue;

                bool allQuadsAndClean = true;
                std::vector<size_t> affectedFaces;
                affectedFaces.reserve(6);
                std::vector<size_t> otherNeighborsA;
                for (const size_t af : vertexFaces[a]) {
                    if (faceRemoved[af] || 4 != output.polygons[af].size()) {
                        allQuadsAndClean = false;
                        break;
                    }
                    affectedFaces.push_back(af);
                    for (const size_t vi : output.polygons[af]) {
                        if (vi != a && vi != b && vi != c && vi != d)
                            otherNeighborsA.push_back(vi);
                    }
                }
                if (!allQuadsAndClean)
                    continue;
                for (const size_t cf : vertexFaces[c]) {
                    if (faceRemoved[cf] || 4 != output.polygons[cf].size()) {
                        allQuadsAndClean = false;
                        break;
                    }
                    if (cf == f)
                        continue;
                    for (const size_t vi : output.polygons[cf]) {
                        if (vi == a) {
                            allQuadsAndClean = false;
                            break;
                        }
                        if (vi != b && vi != c && vi != d
                            && std::find(otherNeighborsA.begin(), otherNeighborsA.end(), vi) != otherNeighborsA.end()) {
                            allQuadsAndClean = false;
                            break;
                        }
                    }
                    if (!allQuadsAndClean)
                        break;
                    affectedFaces.push_back(cf);
                }
                if (!allQuadsAndClean)
                    continue;

                Vector3 avgNormal;
                for (const size_t af : affectedFaces)
                    avgNormal += detail::polygonAreaNormal(output.vertices, output.polygons[af]);
                avgNormal.normalize();
                if (avgNormal.isZero())
                    continue;

                Vector3 projMid = 0.5 * (output.vertices[a] + output.vertices[c]);
                Vector3 snapped;
                if (projectPointToSource(projMid, meanEdge, &snapped, &avgNormal))
                    projMid = snapped;

                const size_t siBefore = triGrid.countFaceSetSelfIntersections(affectedFaces);
                const Vector3 oldPosA = output.vertices[a];
                output.vertices[a] = projMid;

                std::vector<size_t> remainingFaces;
                remainingFaces.reserve(4);
                for (const size_t af : affectedFaces) {
                    if (af == f)
                        continue;
                    remainingFaces.push_back(af);
                    for (size_t& vi : output.polygons[af]) {
                        if (vi == c)
                            vi = a;
                    }
                }

                bool valid = true;
                for (const size_t rf : remainingFaces) {
                    const auto& poly = output.polygons[rf];
                    // Ensure no duplicate vertices in the updated quad.
                    if (poly[0] == poly[1] || poly[0] == poly[2] || poly[0] == poly[3]
                        || poly[1] == poly[2] || poly[1] == poly[3] || poly[2] == poly[3]) {
                        valid = false;
                        break;
                    }
                    const double sj = quadMinScaledJacobian(output.vertices, poly, avgNormal);
                    const Vector3 fn = detail::polygonAreaNormal(output.vertices, poly).normalized();
                    if (sj <= 0.05 || fn.isZero() || Vector3::dotProduct(fn, avgNormal) <= 0.25) {
                        valid = false;
                        break;
                    }
                }

                if (valid) {
                    triGrid.removeFace(f);
                    for (const size_t rf : remainingFaces) {
                        triGrid.removeFace(rf);
                        triGrid.insertFace(rf);
                    }
                    const size_t siAfter = triGrid.countFaceSetSelfIntersections(remainingFaces);
                    if (siAfter > siBefore)
                        valid = false;
                }

                if (!valid) {
                    output.vertices[a] = oldPosA;
                    for (const size_t cf : vertexFaces[c]) {
                        if (cf == f)
                            continue;
                        for (size_t& vi : output.polygons[cf]) {
                            if (vi == a)
                                vi = c;
                        }
                    }
                    triGrid.removeFace(f);
                    triGrid.insertFace(f);
                    for (const size_t rf : remainingFaces) {
                        triGrid.removeFace(rf);
                        triGrid.insertFace(rf);
                    }
                    continue;
                }

                faceRemoved[f] = 1;
                vertexDirty[a] = 1;
                vertexDirty[b] = 1;
                vertexDirty[c] = 1;
                vertexDirty[d] = 1;
                for (const size_t vi : otherNeighborsA) {
                    if (vi < vertexCount)
                        vertexDirty[vi] = 1;
                }
                ++roundCollapses;
                ++totalCollapses;
            }
        }

        if (0 == roundCollapses)
            break;

        std::vector<std::vector<size_t>> compacted;
        compacted.reserve(faceCount - roundCollapses);
        for (size_t f = 0; f < faceCount; ++f) {
            if (!faceRemoved[f])
                compacted.push_back(std::move(output.polygons[f]));
        }
        output.polygons = std::move(compacted);
    }
    return totalCollapses;
}

size_t QuadExtractor::Impl::optimizeTangentialQualityAndUntangle(size_t iterations)
{
    const std::vector<Vector3>* projVerts = projectionVertices();
    const std::vector<std::vector<size_t>>* projTris = projectionTriangles();
    if (0 == iterations
        || output.vertices.empty()
        || output.polygons.empty()
        || nullptr == projVerts
        || nullptr == projTris
        || projTris->empty())
        return 0;

    AxisAlignedBoudingBoxTree* treePointer = projectionTree();
    if (nullptr == treePointer)
        return 0;

    std::vector<std::unordered_set<size_t>> neighbors(output.vertices.size());
    std::map<std::pair<size_t, size_t>, SmoothEdgeAdjacency> edges;
    for (size_t f = 0; f < output.polygons.size(); ++f) {
        const auto& face = output.polygons[f];
        for (size_t i = 0; i < face.size(); ++i) {
            const size_t j = (i + 1) % face.size();
            if (face[i] >= neighbors.size() || face[j] >= neighbors.size())
                continue;
            neighbors[face[i]].insert(face[j]);
            neighbors[face[j]].insert(face[i]);
            auto& info = edges[{ std::min(face[i], face[j]), std::max(face[i], face[j]) }];
            if (0 == info.count)
                info.f0 = f;
            else if (1 == info.count)
                info.f1 = f;
            ++info.count;
        }
    }
    if (edges.empty())
        return 0;

    std::vector<bool> locked(output.vertices.size(), false);
    double totalEdgeLength = 0.0;
    for (const auto& [edgeKey, edgeInfo] : edges) {
        totalEdgeLength += (output.vertices[edgeKey.first] - output.vertices[edgeKey.second]).length();
        if (1 == edgeInfo.count) {
            locked[edgeKey.first] = true;
            locked[edgeKey.second] = true;
        }
    }
    const double averageEdgeLength = totalEdgeLength / (double)edges.size();
    if (!(averageEdgeLength > 0.0))
        return 0;

    std::vector<char> creaseVertexMask;
    std::vector<std::vector<size_t>> creaseNeighbors;
    buildCreaseMask(output.vertices, output.polygons, edges,
        *projVerts, *projTris, *treePointer, averageEdgeLength, ctrl.options.sharpEdgeDegrees,
        &creaseVertexMask, &creaseNeighbors);

    detail::buildVertexFaceCsr(output.vertices.size(), output.polygons.size(),
        output.polygons, &graph.vertexFaceScratch);
    const detail::VertexFaceCsr& vertexFaces = graph.vertexFaceScratch;

    const auto ridgeTangentAt = [&](size_t i, Vector3* tangentOut) {
        const auto& ridgeNeighbors = creaseNeighbors[i];
        if (2 != ridgeNeighbors.size())
            return false;
        const Vector3 d0 = (output.vertices[ridgeNeighbors[0]] - output.vertices[i]).normalized();
        const Vector3 d1 = (output.vertices[ridgeNeighbors[1]] - output.vertices[i]).normalized();
        if (Vector3::dotProduct(d0, d1) > -0.70)
            return false;
        *tangentOut = (output.vertices[ridgeNeighbors[1]] - output.vertices[ridgeNeighbors[0]]).normalized();
        return !tangentOut->isZero();
    };

    const bool hardPinCorners = ctrl.options.sharpEdgeDegrees <= 48.0;
    LocalTriGrid triGrid;
    triGrid.build(output.vertices, output.polygons, 1.5 * averageEdgeLength);
    size_t movedCount = 0;

    if (nullptr != input.featureGraph && !input.featureGraph->empty()) {
        const double cornerSnapRadius = 0.35 * averageEdgeLength;
        for (size_t i = 0; i < output.vertices.size(); ++i) {
            if (locked[i] || !creaseVertexMask[i] || neighbors[i].empty())
                continue;
            Vector3 dummyTangent;
            if (ridgeTangentAt(i, &dummyTangent))
                continue;
            const auto incidentFaces = vertexFaces.facesAround(i);
            if (incidentFaces.empty())
                continue;
            Vector3 cornerPos;
            if (!input.featureGraph->queryNearestCorner(output.vertices[i], cornerSnapRadius, &cornerPos))
                continue;
            const Vector3 oldPos = output.vertices[i];
            if ((cornerPos - oldPos).lengthSquared() <= 1e-18)
                continue;

            Vector3 vertexNormal;
            for (const size_t f : incidentFaces)
                vertexNormal += detail::polygonAreaNormal(output.vertices, output.polygons[f]);
            vertexNormal.normalize();

            double sjBefore = std::numeric_limits<double>::max();
            for (const size_t f : incidentFaces)
                sjBefore = std::min(sjBefore, quadMinScaledJacobian(output.vertices, output.polygons[f], vertexNormal));
            const size_t siBefore = triGrid.countFaceSetSelfIntersections(incidentFaces);

            output.vertices[i] = cornerPos;
            double sjAfter = std::numeric_limits<double>::max();
            for (const size_t f : incidentFaces)
                sjAfter = std::min(sjAfter, quadMinScaledJacobian(output.vertices, output.polygons[f], vertexNormal));

            bool ok = (sjBefore <= 0.0) ? (sjAfter > sjBefore + 1e-4) : (sjAfter > 0.05);
            if (ok) {
                for (const size_t f : incidentFaces) {
                    triGrid.removeFace(f);
                    triGrid.insertFace(f);
                }
                const size_t siAfter = triGrid.countFaceSetSelfIntersections(incidentFaces);
                if (siAfter > siBefore)
                    ok = false;
            }
            if (ok) {
                ++movedCount;
                locked[i] = true;
            } else {
                output.vertices[i] = oldPos;
                for (const size_t f : incidentFaces) {
                    triGrid.removeFace(f);
                    triGrid.insertFace(f);
                }
            }
        }
    }

    for (size_t iter = 0; iter < iterations; ++iter) {
        for (size_t i = 0; i < output.vertices.size(); ++i) {
            if (locked[i] || neighbors[i].empty())
                continue;
            const auto incidentFaces = vertexFaces.facesAround(i);
            if (incidentFaces.empty())
                continue;

            Vector3 tangent;
            const bool isRidgeLine = creaseVertexMask[i] && ridgeTangentAt(i, &tangent);
            if (creaseVertexMask[i] && !isRidgeLine && hardPinCorners)
                continue;

            Vector3 vertexNormal;
            for (const size_t f : incidentFaces)
                vertexNormal += detail::polygonAreaNormal(output.vertices, output.polygons[f]);
            vertexNormal.normalize();

            const Vector3 oldPos = output.vertices[i];
            double sjBefore = std::numeric_limits<double>::max();
            double penaltyBefore = 0.0;
            for (const size_t f : incidentFaces) {
                const auto& face = output.polygons[f];
                sjBefore = std::min(sjBefore, quadMinScaledJacobian(output.vertices, face, vertexNormal));
                penaltyBefore += quadCornerOrthogonalityPenalty(output.vertices, face)
                    + 0.5 * quadTwistCosPenalty(output.vertices, face);
            }

            Vector3 targetPos;
            if (isRidgeLine) {
                const auto& rn = creaseNeighbors[i];
                const Vector3 mid = 0.5 * (output.vertices[rn[0]] + output.vertices[rn[1]]);
                const Vector3 offset = mid - oldPos;
                targetPos = oldPos + 0.35 * Vector3::dotProduct(offset, tangent) * tangent;
            } else {
                // Combine 1-ring centroid with quad-diagonal midpoint relaxation (untangles
                // flipped/twisted quads and pulls interior angles toward 90 deg), then
                // project the displacement onto the local tangent plane.
                Vector3 centroid;
                for (const size_t nb : neighbors[i])
                    centroid += output.vertices[nb];
                centroid /= (double)neighbors[i].size();

                Vector3 quadTarget;
                size_t quadCount = 0;
                for (const size_t f : incidentFaces) {
                    const auto& face = output.polygons[f];
                    if (4 != face.size())
                        continue;
                    for (size_t k = 0; k < 4; ++k) {
                        if (face[k] == i) {
                            const Vector3& pNext = output.vertices[face[(k + 1) % 4]];
                            const Vector3& pOpp = output.vertices[face[(k + 2) % 4]];
                            const Vector3& pPrev = output.vertices[face[(k + 3) % 4]];
                            quadTarget += (pNext + pPrev - pOpp);
                            ++quadCount;
                            break;
                        }
                    }
                }
                Vector3 rawTarget = centroid;
                if (quadCount > 0) {
                    quadTarget /= (double)quadCount;
                    rawTarget = 0.65 * centroid + 0.35 * quadTarget;
                }
                Vector3 delta = rawTarget - oldPos;
                if (!vertexNormal.isZero())
                    delta = delta - Vector3::dotProduct(delta, vertexNormal) * vertexNormal;
                targetPos = oldPos + 0.5 * delta;
            }

            const Vector3* prefNorm = vertexNormal.isZero() ? nullptr : &vertexNormal;
            const size_t siBefore = triGrid.countFaceSetSelfIntersections(incidentFaces);
            static constexpr double kAlphas[3] = { 1.0, 0.5, 0.25 };
            bool accepted = false;
            for (const double alpha : kAlphas) {
                Vector3 cand = oldPos + alpha * (targetPos - oldPos);
                Vector3 projected;
                if (!projectPointToSource(cand, averageEdgeLength, &projected, prefNorm))
                    continue;
                if (isRidgeLine) {
                    if (nullptr != input.featureGraph && !input.featureGraph->empty()) {
                        FeatureQueryHit hit;
                        const double snapRadius = 0.35 * averageEdgeLength;
                        if (input.featureGraph->queryNearestSegment(cand, snapRadius, &hit)
                            && hit.valid
                            && hit.distanceSquared < (projected - cand).lengthSquared()) {
                            projected = hit.point;
                        }
                    }
                    const Vector3 move = projected - cand;
                    const Vector3 normalDrift = move - Vector3::dotProduct(move, tangent) * tangent;
                    if (normalDrift.lengthSquared() > 0.04 * averageEdgeLength * averageEdgeLength)
                        continue;
                }
                if ((projected - oldPos).lengthSquared() <= 1e-18)
                    continue;

                output.vertices[i] = projected;
                double sjAfter = std::numeric_limits<double>::max();
                double penaltyAfter = 0.0;
                for (const size_t f : incidentFaces) {
                    const auto& face = output.polygons[f];
                    sjAfter = std::min(sjAfter, quadMinScaledJacobian(output.vertices, face, vertexNormal));
                    penaltyAfter += quadCornerOrthogonalityPenalty(output.vertices, face)
                        + 0.5 * quadTwistCosPenalty(output.vertices, face);
                }

                bool ok = false;
                if (sjBefore <= 0.0) {
                    ok = (sjAfter > sjBefore + 1e-4);
                } else if (sjAfter > 0.05) {
                    ok = (sjAfter >= sjBefore - 0.015)
                        || (sjAfter >= 0.30 && penaltyAfter + 1e-4 < penaltyBefore);
                }

                if (ok) {
                    for (const size_t f : incidentFaces) {
                        triGrid.removeFace(f);
                        triGrid.insertFace(f);
                    }
                    const size_t siAfter = triGrid.countFaceSetSelfIntersections(incidentFaces);
                    bool siOk = false;
                    if (siBefore == 0) {
                        siOk = (siAfter == 0);
                    } else {
                        siOk = (siAfter < siBefore)
                            || (siAfter == siBefore && sjBefore <= 0.0 && sjAfter > sjBefore + 1e-4);
                    }
                    if (siOk) {
                        accepted = true;
                        ++movedCount;
                        break;
                    }
                }
                output.vertices[i] = oldPos;
                for (const size_t f : incidentFaces) {
                    triGrid.removeFace(f);
                    triGrid.insertFace(f);
                }
            }
            if (!accepted)
                output.vertices[i] = oldPos;
        }
    }
    return movedCount;
}

} // namespace AutoRemesher
