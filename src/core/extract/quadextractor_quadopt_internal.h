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

// Helpers shared by the valence cleanup (splitHighValenceQuadVertices and
// collapseQuadValenceDipoles) and by the tangential quality pass: the scaled
// Jacobian, the corner penalties, the valence energy, and the local triangle grid
// the self intersection guards count with.  Two translation units need them, so
// they live here instead of inside one of them.

#pragma once

#include <AutoRemesher/Vector3>
#include <algorithm>
#include <cmath>
#include <core/extract/polygonpredicates.h>
#include <core/geom/trianglequery.h>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AutoRemesher::detail {

inline double quadMinScaledJacobian(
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

inline double quadCornerOrthogonalityPenalty(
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

inline double quadTwistCosPenalty(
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
        m_freeSlots.clear();
        m_slots.reserve(polygons.size() * 2);
        for (size_t f = 0; f < polygons.size(); ++f)
            insertFace(f);
        m_visited.assign(m_slots.size(), 0);
        m_stamp = 1;
    }

    [[nodiscard]] size_t slotCount() const noexcept
    {
        return m_slots.size();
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
            m_freeSlots.push_back(slotIdx);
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
            const size_t slotIdx = storeSlot(slot);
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

    size_t storeSlot(const TriSlot& slot)
    {
        if (m_freeSlots.empty()) {
            m_slots.push_back(slot);
            return m_slots.size() - 1;
        }
        const size_t slotIdx = m_freeSlots.back();
        m_freeSlots.pop_back();
        m_slots[slotIdx] = slot;
        m_visited[slotIdx] = 0;
        return slotIdx;
    }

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
    std::vector<size_t> m_freeSlots;
    std::vector<std::vector<size_t>> m_faceSlots;
    std::unordered_map<uint64_t, std::vector<size_t>> m_cells;
    std::vector<uint32_t> m_visited;
    uint32_t m_stamp = 1;
};

} // namespace AutoRemesher::detail
