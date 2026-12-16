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
#include <AutoRemesher/SingularitySimplifier>
#include <core/base/environment.h>
#include <core/base/logging.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <numbers>
#include <span>
#include <utility>

namespace AutoRemesher {
namespace {
    double angleInFrame(const Vector3& vector, const Vector3& frameU, const Vector3& frameV)
    {
        return std::atan2(Vector3::dotProduct(vector, frameV), Vector3::dotProduct(vector, frameU));
    }

    int quarterTurn(const SurfaceMesh& mesh, const FrameField& field, size_t corner)
    {
        const size_t opposite = mesh.oppositeCorner(corner);
        if (opposite == SurfaceMesh::npos)
            return 0;
        const size_t f = mesh.cornerFace(corner), g = mesh.cornerFace(opposite);
        const Vector3 edge = mesh.edgeVector(corner);
        const double connection = angleInFrame(edge, field.faceFrameU(g), field.faceFrameV(g))
            - angleInFrame(edge, field.faceFrameU(f), field.faceFrameV(f));
        const int turns = static_cast<int>(std::lround((field.faceAngle(g) - field.faceAngle(f) - connection) / (std::numbers::pi / 2.0)));
        return ((turns % 4) + 4) % 4;
    }
}

SingularitySimplifier::SingularitySimplifier(const SurfaceMesh& mesh,
    std::vector<Vector3>* faceField)
    : m_mesh(mesh)
{
    if (nullptr != faceField && faceField->size() == mesh.faceCount()) {
        m_ownedField = FrameField(mesh, faceField);
        m_field = &m_ownedField;
    }
}

SingularitySimplifier::SingularitySimplifier(const SurfaceMesh& mesh,
    FrameField& faceField)
    : m_mesh(mesh)
    , m_field(&faceField)
{
}

// The closed-fan test only depends on topology, so it is evaluated once per
// vertex; the sum itself is mirrored in m_chargeSum and kept up to date by
// writeMismatch().
void SingularitySimplifier::buildChargeSums()
{
    const size_t vertexCount = m_mesh.vertexCount();
    m_chargeSum.assign(vertexCount, 0);
    m_chargeClosed.assign(vertexCount, 0);
    for (size_t v = 0; v < vertexCount; ++v) {
        const std::span<const size_t> corners = m_mesh.cornersAroundVertex(v);
        if (corners.empty())
            continue;
        size_t c = corners.front();
        const size_t start = c;
        bool closed = true;
        size_t steps = 0;
        do {
            if (++steps > m_mesh.cornerCount()) {
                closed = false;
                break;
            }
            const size_t opposite = m_mesh.oppositeCorner(c);
            if (SurfaceMesh::npos == opposite) {
                closed = false;
                break;
            }
            c = m_mesh.nextCorner(opposite);
            if (m_mesh.cornerVertex(c) != v) {
                closed = false;
                break;
            }
        } while (c != start);
        m_chargeClosed[v] = closed ? 1 : 0;
    }
}

void SingularitySimplifier::writeMismatch(size_t corner, int value)
{
    const int previous = m_mismatch[corner];
    if (previous == value)
        return;
    m_mismatch[corner] = value;
    const size_t vertex = m_mesh.cornerVertex(corner);
    if (vertex < m_chargeSum.size())
        m_chargeSum[vertex] += value - previous;
}

std::vector<int> SingularitySimplifier::vertexCharges() const
{
    if (nullptr == m_field || m_field->faceCount() != m_mesh.faceCount())
        return std::vector<int>(m_mesh.vertexCount(), 0);
    // Without cached mismatches there is nothing to sum, so fall back to the
    // per-corner quarter turn evaluation.
    if (m_mismatch.size() != m_mesh.cornerCount()
        || m_chargeSum.size() != m_mesh.vertexCount())
        return vertexChargesUncached();
    std::vector<int> result(m_mesh.vertexCount(), 0);
    for (size_t v = 0; v < result.size(); ++v) {
        if (!m_chargeClosed[v])
            continue;
        result[v] = ((m_chargeSum[v] % 4) + 4) % 4;
    }
    static const bool verifyCharges = environmentPresent(EnvironmentVariable::VerifyCharges);
    if (verifyCharges) {
        const std::vector<int> reference = vertexChargesUncached();
        for (size_t v = 0; v < reference.size() && v < result.size(); ++v)
            if (reference[v] != result[v]) {
                char trace[256];
                snprintf(trace, sizeof(trace),
                    "charge mismatch at %zu: incremental %d reference %d\n",
                    v, result[v], reference[v]);
                Log::write(Log::Normal, trace);
            }
    }
    return result;
}

const std::vector<int>& SingularitySimplifier::chargesCached() const
{
    if (m_chargeCache.size() != m_mesh.vertexCount())
        m_chargeCache.assign(m_mesh.vertexCount(), 0);
    if (nullptr == m_field || m_field->faceCount() != m_mesh.faceCount()
        || m_mismatch.size() != m_mesh.cornerCount()
        || m_chargeSum.size() != m_mesh.vertexCount()) {
        m_chargeCache = vertexChargesUncached();
        return m_chargeCache;
    }
    for (size_t v = 0; v < m_chargeCache.size(); ++v)
        m_chargeCache[v] = m_chargeClosed[v] ? ((m_chargeSum[v] % 4) + 4) % 4 : 0;
    return m_chargeCache;
}

std::vector<int> SingularitySimplifier::vertexChargesUncached() const
{
    std::vector<int> result(m_mesh.vertexCount(), 0);
    if (nullptr == m_field || m_field->faceCount() != m_mesh.faceCount())
        return result;
    // simplify() is an inner loop that calls this several times per cancelled
    // pair, so quarterTurn reads the field's cached per-face frames and angles.
    const bool useCachedMismatch = m_mismatch.size() == m_mesh.cornerCount();
    for (size_t v = 0; v < m_mesh.vertexCount(); ++v) {
        const std::span<const size_t> corners = m_mesh.cornersAroundVertex(v);
        if (corners.empty())
            continue;
        size_t c = corners.front();
        const size_t start = c;
        int sum = 0;
        size_t steps = 0;
        do {
            if (++steps > m_mesh.cornerCount()) {
                sum = 0;
                break;
            }
            sum += useCachedMismatch ? m_mismatch[c] : quarterTurn(m_mesh, *m_field, c);
            const size_t opposite = m_mesh.oppositeCorner(c);
            if (opposite == SurfaceMesh::npos) {
                sum = 0;
                break;
            }
            c = m_mesh.nextCorner(opposite);
            if (m_mesh.cornerVertex(c) != v) {
                sum = 0;
                break;
            }
        } while (c != start);
        if (c == start) {
            result[v] = ((sum % 4) + 4) % 4;
        }
    }
    return result;
}

size_t SingularitySimplifier::singularityCount() const
{
    size_t result = 0;
    for (int charge : vertexCharges())
        if (charge != 0)
            ++result;
    return result;
}

void SingularitySimplifier::buildFramesAndConnection()
{
    const size_t faces = m_mesh.faceCount(), corners = m_mesh.cornerCount();
    m_angles = m_field->faceAngles();
    m_connection.assign(corners, 0.0);
    m_mismatch.assign(corners, 0);
    m_sharpCorner.assign(corners, false);
    buildChargeSums();
    for (size_t c = 0; c < corners; ++c) {
        const size_t other = m_mesh.oppositeCorner(c);
        if (other == SurfaceMesh::npos)
            continue;
        const size_t f = m_mesh.cornerFace(c), g = m_mesh.cornerFace(other);
        const Vector3 edge = m_mesh.edgeVector(c);
        m_connection[c] = std::atan2(Vector3::dotProduct(edge, m_field->faceFrameV(g)), Vector3::dotProduct(edge, m_field->faceFrameU(g))) - std::atan2(Vector3::dotProduct(edge, m_field->faceFrameV(f)), Vector3::dotProduct(edge, m_field->faceFrameU(f)));
        m_sharpCorner[c] = m_mesh.normalAngle(c) >= m_sharpEdgeDegrees * std::numbers::pi / 180.0;
    }
    std::vector<size_t> every(faces);
    for (size_t f = 0; f < faces; ++f)
        every[f] = f;
    updateMismatches(every);
}

void SingularitySimplifier::updateMismatches(const std::vector<size_t>& faces)
{
    for (const size_t f : faces)
        for (size_t c = 3 * f; c < 3 * f + 3; ++c) {
            const size_t other = m_mesh.oppositeCorner(c);
            if (other == SurfaceMesh::npos)
                continue;
            const size_t g = m_mesh.cornerFace(other);
            const int turns = static_cast<int>(std::lround((m_angles[g] - (m_angles[f] + m_connection[c])) / (std::numbers::pi / 2.0)));
            writeMismatch(c, ((turns % 4) + 4) % 4);
            writeMismatch(other, (4 - m_mismatch[c]) % 4);
        }
}

// Fills the fan into a caller supplied buffer so the hot loops can reuse one
// scratch vector instead of allocating per visited vertex.  Returns false with
// the buffer empty when the corners do not close a fan around the vertex.
bool SingularitySimplifier::fillFacetsAroundVertex(size_t vertex, std::vector<size_t>& fan) const
{
    fan.clear();
    const std::span<const size_t> incident = m_mesh.cornersAroundVertex(vertex);
    if (incident.empty())
        return false;
    size_t c = incident.front(), start = c;
    do {
        if (fan.size() > m_mesh.cornerCount()) {
            fan.clear();
            return false;
        }
        fan.push_back(m_mesh.cornerFace(c));
        const size_t other = m_mesh.oppositeCorner(c);
        if (other == SurfaceMesh::npos) {
            fan.clear();
            return false;
        }
        c = m_mesh.nextCorner(other);
        if (m_mesh.cornerVertex(c) != vertex) {
            fan.clear();
            return false;
        }
    } while (c != start);
    return true;
}

std::vector<size_t> SingularitySimplifier::facetsAroundVertex(size_t vertex) const
{
    std::vector<size_t> fan;
    fillFacetsAroundVertex(vertex, fan);
    return fan;
}

// One edge vector per free-face corner, in the same 3 * index + k layout the
// sweep walks.  Boundary corners get a zero vector; the sweep still takes the
// oppositeCorner() test first, so those entries are never read.
void SingularitySimplifier::buildFreeFaceEdges(const std::vector<size_t>& freeFaces)
{
    m_freeFaceEdges.resize(3 * freeFaces.size());
    for (size_t index = 0; index < freeFaces.size(); ++index) {
        const size_t f = freeFaces[index];
        for (size_t k = 0; k < 3; ++k)
            m_freeFaceEdges[3 * index + k] = m_mesh.edgeVector(3 * f + k);
    }
}

size_t SingularitySimplifier::cornerAlongEdge(size_t from, size_t to) const
{
    for (const size_t c : m_mesh.cornersAroundVertex(from)) {
        if (m_mesh.cornerVertex(m_mesh.nextCorner(c)) == to && m_mesh.oppositeCorner(c) != SurfaceMesh::npos)
            return c;
    }
    return SurfaceMesh::npos;
}

std::vector<size_t> SingularitySimplifier::pathBetween(size_t first, size_t second,
    const std::vector<int>& regionStamp, int regionGeneration,
    const std::vector<size_t>& freeFaces) const
{
    if (m_pathPrevious.size() != m_mesh.vertexCount()) {
        m_pathPrevious.assign(m_mesh.vertexCount(), SurfaceMesh::npos);
        m_pathStamp.assign(m_mesh.vertexCount(), 0);
    }
    if (m_freeStamp.size() != m_mesh.faceCount())
        m_freeStamp.assign(m_mesh.faceCount(), 0);
    const int generation = ++m_generation;
    // Membership of freeFaces would otherwise be a whole-mesh std::vector<char>
    // allocated and cleared for every candidate pair; a generation stamp makes
    // the same test O(1) per face and costs nothing to "clear".
    const int freeGeneration = ++m_generation;
    for (const size_t f : freeFaces)
        m_freeStamp[f] = freeGeneration;
    const auto isFree = [&](size_t face) {
        return m_freeStamp[face] == freeGeneration;
    };
    const auto usable = [&](size_t vertex) {
        if (!fillFacetsAroundVertex(vertex, m_fanScratch))
            return false;
        for (const size_t f : m_fanScratch)
            if (regionStamp[f] != regionGeneration)
                return false;
        return true;
    };
    const auto crossable = [&](size_t corner) {
        const size_t other = m_mesh.oppositeCorner(corner);
        return other != SurfaceMesh::npos && isFree(m_mesh.cornerFace(corner)) && isFree(m_mesh.cornerFace(other));
    };
    std::deque<size_t> queue;
    m_pathStamp[first] = generation;
    m_pathPrevious[first] = first;
    queue.push_back(first);
    while (!queue.empty()) {
        const size_t v = queue.front();
        queue.pop_front();
        if (v == second) {
            std::vector<size_t> path;
            for (size_t at = second; at != first; at = m_pathPrevious[at])
                path.push_back(at);
            path.push_back(first);
            std::reverse(path.begin(), path.end());
            return path;
        }
        for (const size_t c : m_mesh.cornersAroundVertex(v)) {
            const size_t next = m_mesh.cornerVertex(m_mesh.nextCorner(c));
            if (m_pathStamp[next] == generation || !crossable(c))
                continue;
            if (next != second && !usable(next))
                continue;
            m_pathStamp[next] = generation;
            m_pathPrevious[next] = v;
            queue.push_back(next);
        }
    }
    return {};
}

bool SingularitySimplifier::cancelPair(size_t first, size_t second, size_t hops)
{
    const size_t radius = hops + m_regionMargin;
    const size_t faceCount = m_mesh.faceCount();
    const size_t vertexCount = m_mesh.vertexCount();
    const size_t cornerCount = m_mesh.cornerCount();
    if (m_ballDistance.size() != faceCount) {
        m_ballDistance.assign(faceCount, SurfaceMesh::npos);
        m_ballStampFirst.assign(faceCount, 0);
        m_ballStampSecond.assign(faceCount, 0);
        m_regionStamp.assign(faceCount, 0);
    }
    if (m_affectedStamp.size() != vertexCount)
        m_affectedStamp.assign(vertexCount, 0);
    if (m_jump.size() != cornerCount) {
        m_jump.assign(cornerCount, 0);
        m_jumpStamp.assign(cornerCount, 0);
    }

    // Every array below is reused and cleared through a generation stamp, so a
    // candidate costs work proportional to its own neighborhood instead of a
    // pass over the whole mesh.
    const int generationFirst = ++m_generation;
    const int generationSecond = ++m_generation;
    std::vector<size_t>& firstBall = m_firstBall;
    std::vector<size_t>& secondBall = m_secondBall;
    const auto ball = [&](const std::vector<size_t>& seeds, std::vector<int>& stamps,
                          int stamp, std::vector<size_t>& visited) {
        visited.clear();
        std::deque<size_t> queue;
        for (size_t f : seeds)
            if (stamps[f] != stamp) {
                stamps[f] = stamp;
                m_ballDistance[f] = 0;
                visited.push_back(f);
                queue.push_back(f);
            }
        while (!queue.empty()) {
            const size_t f = queue.front();
            queue.pop_front();
            if (m_ballDistance[f] >= radius)
                continue;
            for (size_t c = 3 * f; c < 3 * f + 3; ++c) {
                const size_t other = m_mesh.oppositeCorner(c);
                if (other == SurfaceMesh::npos)
                    continue;
                const size_t g = m_mesh.cornerFace(other);
                if (stamps[g] == stamp)
                    continue;
                stamps[g] = stamp;
                m_ballDistance[g] = m_ballDistance[f] + 1;
                visited.push_back(g);
                queue.push_back(g);
            }
        }
    };

    // The fan is consumed by ball() as a seed list, so one scratch is enough: the
    // second call only has to run after the first one is done with it.
    if (!fillFacetsAroundVertex(first, m_seedFan))
        return false;
    ball(m_seedFan, m_ballStampFirst, generationFirst, firstBall);
    if (!fillFacetsAroundVertex(second, m_seedFan))
        return false;
    ball(m_seedFan, m_ballStampSecond, generationSecond, secondBall);

    const bool firstIsSmaller = firstBall.size() <= secondBall.size();
    const std::vector<size_t>& smallerBall = firstIsSmaller ? firstBall : secondBall;
    const std::vector<int>& otherStamps = firstIsSmaller ? m_ballStampSecond : m_ballStampFirst;
    const int otherGeneration = firstIsSmaller ? generationSecond : generationFirst;
    const int regionGeneration = ++m_generation;
    std::vector<size_t>& region = m_region;
    std::vector<size_t>& freeFaces = m_freeFaces;
    region.clear();
    freeFaces.clear();
    for (const size_t f : smallerBall) {
        if (otherStamps[f] != otherGeneration)
            continue;
        m_regionStamp[f] = regionGeneration;
        region.push_back(f);
    }
    if (region.empty())
        return false;
    // The Gauss-Seidel sweep below walks the free faces in this order, so sort them
    // ascending: the result then does not depend on which of the two balls happened
    // to be the smaller one.
    std::sort(region.begin(), region.end());
    for (const size_t f : region) {
        bool frozen = false;
        for (size_t c = 3 * f; c < 3 * f + 3; ++c) {
            const size_t other = m_mesh.oppositeCorner(c);
            if (m_sharpCorner[c] || other == SurfaceMesh::npos
                || m_regionStamp[m_mesh.cornerFace(other)] != regionGeneration) {
                frozen = true;
                break;
            }
        }
        if (!frozen)
            freeFaces.push_back(f);
    }
    if (freeFaces.empty())
        return false;
    for (const size_t v : { first, second }) {
        if (!fillFacetsAroundVertex(v, m_fanScratch))
            return false;
        for (const size_t f : m_fanScratch)
            if (m_regionStamp[f] != regionGeneration)
                return false;
    }
    const std::vector<size_t> path = pathBetween(first, second, m_regionStamp,
        regionGeneration, freeFaces);
    if (path.size() < 2)
        return false;

    const int affectedGeneration = ++m_generation;
    std::vector<size_t>& affectedVertices = m_affectedVertices;
    affectedVertices.clear();
    for (const size_t f : region)
        for (size_t c = 3 * f; c < 3 * f + 3; ++c) {
            const size_t vertex = m_mesh.cornerVertex(c);
            if (m_affectedStamp[vertex] == affectedGeneration)
                continue;
            m_affectedStamp[vertex] = affectedGeneration;
            affectedVertices.push_back(vertex);
        }
    const std::vector<int>& chargesBefore = chargesCached();
    size_t before = 0;
    for (const size_t vertex : affectedVertices)
        if (0 != chargesBefore[vertex])
            ++before;

    std::vector<double>& saved = m_savedAngles;
    saved.clear();
    saved.reserve(freeFaces.size());
    for (const size_t f : freeFaces)
        saved.push_back(m_angles[f]);

    const int jumpGeneration = ++m_generation;
    const auto addJump = [&](size_t corner, int delta) {
        if (m_jumpStamp[corner] != jumpGeneration) {
            m_jumpStamp[corner] = jumpGeneration;
            m_jump[corner] = 0;
        }
        m_jump[corner] += delta;
    };
    const auto jumpAt = [&](size_t corner) {
        return m_jumpStamp[corner] == jumpGeneration ? m_jump[corner] : 0;
    };
    for (const size_t f : region)
        for (size_t c = 3 * f; c < 3 * f + 3; ++c) {
            const size_t other = m_mesh.oppositeCorner(c);
            if (other == SurfaceMesh::npos)
                continue;
            const int jump = static_cast<int>(std::lround(
                (m_angles[m_mesh.cornerFace(other)] - m_angles[f] - m_connection[c]) / (std::numbers::pi / 2.0)));
            if (0 != jump)
                addJump(c, jump);
        }
    const int carried = (((chargesBefore[first] + 1) % 4) + 4) % 4 - 1;
    for (size_t i = 0; i + 1 < path.size(); ++i) {
        const size_t corner = cornerAlongEdge(path[i], path[i + 1]);
        if (corner == SurfaceMesh::npos)
            return false;
        const size_t other = m_mesh.oppositeCorner(corner);
        addJump(corner, -carried);
        addJump(other, carried);
    }

    // The edge *vectors* do not move during the sweep, so they are built once
    // instead of once per iteration.  The length still comes from the use site;
    // m_freeFaceEdges says why the double is not cached.
    buildFreeFaceEdges(freeFaces);
    const std::vector<Vector3>& edges = m_freeFaceEdges;
    for (size_t iteration = 0; iteration < std::max<size_t>(256, 40 * radius * radius); ++iteration) {
        double maxChange = 0;
        for (size_t index = 0; index < freeFaces.size(); ++index) {
            const size_t f = freeFaces[index];
            double sum = 0, sw = 0;
            for (size_t k = 0; k < 3; ++k) {
                const size_t c = 3 * f + k;
                const size_t other = m_mesh.oppositeCorner(c);
                if (other == SurfaceMesh::npos)
                    continue; // boundary corner: no neighbour across it
                const size_t g = m_mesh.cornerFace(other);
                const double w = edges[3 * index + k].length();
                sum += w * (m_angles[g] - m_connection[c] - jumpAt(c) * (std::numbers::pi / 2.0));
                sw += w;
            }
            if (sw > 0) {
                const double value = sum / sw;
                maxChange = std::max(maxChange, std::fabs(value - m_angles[f]));
                m_angles[f] = value;
            }
        }
        if (maxChange < 1e-10)
            break;
    }
    updateMismatches(region);
    const std::vector<int>& chargesAfter = chargesCached();
    size_t after = 0;
    for (const size_t vertex : affectedVertices)
        if (0 != chargesAfter[vertex])
            ++after;
    if (chargesAfter[first] != 0 || chargesAfter[second] != 0 || after + 2 > before) {
        for (size_t i = 0; i < freeFaces.size(); ++i)
            m_angles[freeFaces[i]] = saved[i];
        updateMismatches(region);
        return false;
    }
    for (const size_t f : freeFaces)
        m_field->setFaceAngle(f, m_angles[f]);
    return true;
}

bool SingularitySimplifier::relocateSingularity(size_t fromVertex, size_t toVertex)
{
    if (m_vertexPenalty.size() != m_mesh.vertexCount())
        return false;
    const size_t faceCount = m_mesh.faceCount();
    const size_t vertexCount = m_mesh.vertexCount();
    const size_t cornerCount = m_mesh.cornerCount();
    if (m_ballDistance.size() != faceCount) {
        m_ballDistance.assign(faceCount, SurfaceMesh::npos);
        m_ballStampFirst.assign(faceCount, 0);
        m_ballStampSecond.assign(faceCount, 0);
        m_regionStamp.assign(faceCount, 0);
    }
    if (m_affectedStamp.size() != vertexCount)
        m_affectedStamp.assign(vertexCount, 0);
    if (m_jump.size() != cornerCount) {
        m_jump.assign(cornerCount, 0);
        m_jumpStamp.assign(cornerCount, 0);
    }
    const size_t edgeCorner = cornerAlongEdge(fromVertex, toVertex);
    if (edgeCorner == SurfaceMesh::npos)
        return false;
    const size_t edgeOpposite = m_mesh.oppositeCorner(edgeCorner);
    if (edgeOpposite == SurfaceMesh::npos || m_sharpCorner[edgeCorner] || m_sharpCorner[edgeOpposite])
        return false;

    if (!fillFacetsAroundVertex(fromVertex, m_seedFan))
        return false;
    const size_t radius = 3;
    const int gen = ++m_generation;
    const int regionGeneration = ++m_generation;
    std::vector<size_t>& region = m_region;
    region.clear();
    std::deque<size_t> queue;
    for (size_t f : m_seedFan) {
        if (m_ballStampFirst[f] != gen) {
            m_ballStampFirst[f] = gen;
            m_ballDistance[f] = 0;
            m_regionStamp[f] = regionGeneration;
            region.push_back(f);
            queue.push_back(f);
        }
    }
    while (!queue.empty()) {
        const size_t f = queue.front();
        queue.pop_front();
        if (m_ballDistance[f] >= radius)
            continue;
        for (size_t c = 3 * f; c < 3 * f + 3; ++c) {
            const size_t other = m_mesh.oppositeCorner(c);
            if (other == SurfaceMesh::npos)
                continue;
            const size_t g = m_mesh.cornerFace(other);
            if (m_ballStampFirst[g] == gen)
                continue;
            m_ballStampFirst[g] = gen;
            m_ballDistance[g] = m_ballDistance[f] + 1;
            m_regionStamp[g] = regionGeneration;
            region.push_back(g);
            queue.push_back(g);
        }
    }
    for (const size_t v : { fromVertex, toVertex }) {
        if (!fillFacetsAroundVertex(v, m_fanScratch))
            return false;
        for (size_t f : m_fanScratch) {
            if (m_regionStamp[f] != regionGeneration)
                return false;
        }
    }
    std::sort(region.begin(), region.end());
    std::vector<size_t>& freeFaces = m_freeFaces;
    freeFaces.clear();
    for (const size_t f : region) {
        bool frozen = false;
        for (size_t c = 3 * f; c < 3 * f + 3; ++c) {
            const size_t other = m_mesh.oppositeCorner(c);
            if (m_sharpCorner[c] || other == SurfaceMesh::npos
                || m_regionStamp[m_mesh.cornerFace(other)] != regionGeneration) {
                frozen = true;
                break;
            }
        }
        if (!frozen)
            freeFaces.push_back(f);
    }
    if (freeFaces.empty())
        return false;

    const int affectedGeneration = ++m_generation;
    std::vector<size_t>& affectedVertices = m_affectedVertices;
    affectedVertices.clear();
    for (const size_t f : region) {
        for (size_t c = 3 * f; c < 3 * f + 3; ++c) {
            const size_t vertex = m_mesh.cornerVertex(c);
            if (m_affectedStamp[vertex] == affectedGeneration)
                continue;
            m_affectedStamp[vertex] = affectedGeneration;
            affectedVertices.push_back(vertex);
        }
    }
    const auto basePenaltyAt = [&](size_t vertex) -> double {
        return vertex < m_vertexPenalty.size() ? m_vertexPenalty[vertex] : 0.0;
    };
    const auto countAdjacentSingular = [&](size_t vertex, const std::vector<int>& chargesVec) -> size_t {
        size_t count = 0;
        for (const size_t c : m_mesh.cornersAroundVertex(vertex)) {
            const size_t u = m_mesh.cornerVertex(m_mesh.nextCorner(c));
            if (u != vertex && u < chargesVec.size() && 0 != chargesVec[u])
                ++count;
        }
        return count;
    };
    const std::vector<int>& chargesBefore = chargesCached();
    size_t beforeCount = 0;
    double beforePenalty = 0.0;
    for (const size_t vertex : affectedVertices) {
        if (0 != chargesBefore[vertex]) {
            ++beforeCount;
            beforePenalty += basePenaltyAt(vertex) + 0.6 * (double)countAdjacentSingular(vertex, chargesBefore);
        }
    }
    if (0 == chargesBefore[fromVertex])
        return false;

    std::vector<double>& saved = m_savedAngles;
    saved.clear();
    saved.reserve(freeFaces.size());
    for (const size_t f : freeFaces)
        saved.push_back(m_angles[f]);

    const int jumpGeneration = ++m_generation;
    const auto addJump = [&](size_t corner, int delta) {
        if (m_jumpStamp[corner] != jumpGeneration) {
            m_jumpStamp[corner] = jumpGeneration;
            m_jump[corner] = 0;
        }
        m_jump[corner] += delta;
    };
    const auto jumpAt = [&](size_t corner) {
        return m_jumpStamp[corner] == jumpGeneration ? m_jump[corner] : 0;
    };
    for (const size_t f : region) {
        for (size_t c = 3 * f; c < 3 * f + 3; ++c) {
            const size_t other = m_mesh.oppositeCorner(c);
            if (other == SurfaceMesh::npos)
                continue;
            const int jump = static_cast<int>(std::lround(
                (m_angles[m_mesh.cornerFace(other)] - m_angles[f] - m_connection[c]) / (std::numbers::pi / 2.0)));
            if (0 != jump)
                addJump(c, jump);
        }
    }
    const int carried = (((chargesBefore[fromVertex] + 1) % 4) + 4) % 4 - 1;
    addJump(edgeCorner, -carried);
    addJump(edgeOpposite, carried);

    // Same edge table as cancelPair, and the same rule: the vectors are constant
    // across the 256 sweeps, the length stays where it was written.
    buildFreeFaceEdges(freeFaces);
    const std::vector<Vector3>& edges = m_freeFaceEdges;
    for (size_t iteration = 0; iteration < 256; ++iteration) {
        double maxChange = 0.0;
        for (size_t index = 0; index < freeFaces.size(); ++index) {
            const size_t f = freeFaces[index];
            double sum = 0.0;
            double sw = 0.0;
            for (size_t k = 0; k < 3; ++k) {
                const size_t c = 3 * f + k;
                const size_t other = m_mesh.oppositeCorner(c);
                if (other == SurfaceMesh::npos)
                    continue; // boundary corner: no neighbour across it
                const size_t g = m_mesh.cornerFace(other);
                const double w = edges[3 * index + k].length();
                sum += w * (m_angles[g] - m_connection[c] - jumpAt(c) * (std::numbers::pi / 2.0));
                sw += w;
            }
            if (sw > 0.0) {
                const double value = sum / sw;
                maxChange = std::max(maxChange, std::fabs(value - m_angles[f]));
                m_angles[f] = value;
            }
        }
        if (maxChange < 1e-10)
            break;
    }

    updateMismatches(region);
    const std::vector<int>& chargesAfter = chargesCached();
    size_t afterCount = 0;
    double afterPenalty = 0.0;
    for (const size_t vertex : affectedVertices) {
        if (0 != chargesAfter[vertex]) {
            ++afterCount;
            afterPenalty += basePenaltyAt(vertex) + 0.6 * (double)countAdjacentSingular(vertex, chargesAfter);
        }
    }
    if (chargesAfter[fromVertex] != 0 || afterCount > beforeCount || afterPenalty + 1e-6 >= beforePenalty) {
        for (size_t i = 0; i < freeFaces.size(); ++i)
            m_angles[freeFaces[i]] = saved[i];
        updateMismatches(region);
        return false;
    }
    for (const size_t f : freeFaces)
        m_field->setFaceAngle(f, m_angles[f]);
    return true;
}

void SingularitySimplifier::simplify()
{
    if (nullptr == m_field || m_field->empty()
        || m_field->faceCount() != m_mesh.faceCount())
        return;
    buildFramesAndConnection();
    m_cancelledPairCount = 0;
    const auto initial = vertexCharges();
    m_singularityCountBefore = 0;
    for (int i : initial)
        if (i)
            m_singularityCountBefore++;
    m_singularityCountAfter = m_singularityCountBefore;
    for (size_t round = 0; round < m_maximumRounds; ++round) {
        const auto charges = vertexCharges();
        std::vector<size_t> singular;
        for (size_t v = 0; v < charges.size(); ++v)
            if (charges[v])
                singular.push_back(v);
        if (singular.size() < 2)
            break;
        std::vector<size_t> owner(m_mesh.faceCount(), SurfaceMesh::npos), distance(m_mesh.faceCount(), 0);
        std::deque<size_t> queue;
        std::vector<std::pair<size_t, size_t>> encounters;
        for (size_t i = 0; i < singular.size(); ++i) {
            if (!fillFacetsAroundVertex(singular[i], m_fanScratch))
                continue; // an open fan contributes no seed, exactly as {} did
            for (size_t f : m_fanScratch) {
                if (owner[f] == SurfaceMesh::npos) {
                    owner[f] = i;
                    queue.push_back(f);
                } else
                    encounters.push_back({ owner[f], i });
            }
        }
        struct Candidate {
            size_t a, b, hops;
        };
        struct SeenCandidate {
            uint64_t key = 0;
            size_t hops = 0;
            size_t order = 0;
        };
        std::vector<Candidate> candidates;
        std::vector<SeenCandidate> seen;
        auto consider = [&](size_t a, size_t b, size_t d) {
            if (a == b || d > m_maximumPairDistance || (charges[singular[a]] + charges[singular[b]]) % 4)
                return;
            if (a > b)
                std::swap(a, b);
            const size_t order = seen.size();
            seen.push_back({ (static_cast<uint64_t>(a) << 32) | static_cast<uint64_t>(b), d, order });
        };
        for (const auto& [first, second] : encounters)
            consider(first, second, 0);
        while (!queue.empty()) {
            const size_t f = queue.front();
            queue.pop_front();
            for (size_t c = 3 * f; c < 3 * f + 3; ++c) {
                const size_t other = m_mesh.oppositeCorner(c);
                if (other == SurfaceMesh::npos)
                    continue;
                const size_t g = m_mesh.cornerFace(other);
                if (owner[g] == SurfaceMesh::npos) {
                    if (distance[f] + 1 > m_maximumPairDistance)
                        continue;
                    owner[g] = owner[f];
                    distance[g] = distance[f] + 1;
                    queue.push_back(g);
                } else
                    consider(owner[f], owner[g], distance[f] + distance[g]);
            }
        }
        // The std::set is replaced by a flat packed-key table: a stable sort
        // groups equal pairs while keeping the first consideration at the head
        // of each run, then the representatives are replayed in that original
        // encounter order so the candidate sort below sees the same sequence.
        std::stable_sort(seen.begin(), seen.end(),
            [](const SeenCandidate& lhs, const SeenCandidate& rhs) {
                return lhs.key < rhs.key;
            });
        std::vector<size_t> firstSeen;
        firstSeen.reserve(seen.size());
        for (size_t index = 0; index < seen.size();) {
            firstSeen.push_back(index);
            size_t end = index + 1;
            while (end < seen.size() && seen[end].key == seen[index].key)
                ++end;
            index = end;
        }
        std::sort(firstSeen.begin(), firstSeen.end(), [&](size_t lhs, size_t rhs) {
            return seen[lhs].order < seen[rhs].order;
        });
        candidates.reserve(firstSeen.size());
        for (const size_t index : firstSeen) {
            const uint64_t key = seen[index].key;
            candidates.push_back({ static_cast<size_t>(key >> 32),
                static_cast<size_t>(key & 0xffffffffu), seen[index].hops });
        }
        const bool hasPenalty = m_vertexPenalty.size() == m_mesh.vertexCount();
        std::sort(candidates.begin(), candidates.end(), [&](const Candidate& x, const Candidate& y) {
            if (x.hops != y.hops)
                return x.hops < y.hops;
            if (hasPenalty) {
                const double px = m_vertexPenalty[singular[x.a]] + m_vertexPenalty[singular[x.b]];
                const double py = m_vertexPenalty[singular[y.a]] + m_vertexPenalty[singular[y.b]];
                if (std::fabs(px - py) > 1e-9)
                    return px > py;
            }
            return x.a < y.a || (x.a == y.a && x.b < y.b);
        });
        std::vector<char> used(singular.size(), 0);
        size_t cancelled = 0;
        for (const Candidate& c : candidates)
            if (!used[c.a] && !used[c.b] && cancelPair(singular[c.a], singular[c.b], c.hops)) {
                used[c.a] = used[c.b] = 1;
                ++cancelled;
            }
        if (!cancelled)
            break;
        m_cancelledPairCount += cancelled;
    }
    {
        const auto basePenaltyOf = [&](size_t vertex) -> double {
            return vertex < m_vertexPenalty.size() ? m_vertexPenalty[vertex] : 0.0;
        };
        const auto adjacentSingularCount = [&](size_t vertex, const std::vector<int>& chargesVec, size_t excludeVertex) -> size_t {
            size_t count = 0;
            for (const size_t c : m_mesh.cornersAroundVertex(vertex)) {
                const size_t u = m_mesh.cornerVertex(m_mesh.nextCorner(c));
                if (u != vertex && u != excludeVertex && u < chargesVec.size() && 0 != chargesVec[u])
                    ++count;
            }
            return count;
        };
        for (int pass = 0; pass < 6; ++pass) {
            const auto charges = vertexCharges();
            bool movedAny = false;
            for (size_t v = 0; v < charges.size(); ++v) {
                if (0 == charges[v])
                    continue;
                const double currentScore = basePenaltyOf(v)
                    + 0.6 * (double)adjacentSingularCount(v, charges, v);
                if (currentScore < 0.35)
                    continue;
                size_t bestNeighbor = SurfaceMesh::npos;
                double bestScore = currentScore - 0.1;
                for (size_t c : m_mesh.cornersAroundVertex(v)) {
                    const size_t u = m_mesh.cornerVertex(m_mesh.nextCorner(c));
                    if (u >= charges.size() || 0 != charges[u])
                        continue;
                    const double candidateScore = basePenaltyOf(u)
                        + 0.6 * (double)adjacentSingularCount(u, charges, v);
                    if (candidateScore < bestScore || (candidateScore == bestScore && u < bestNeighbor)) {
                        bestScore = candidateScore;
                        bestNeighbor = u;
                    }
                }
                if (bestNeighbor != SurfaceMesh::npos && relocateSingularity(v, bestNeighbor)) {
                    movedAny = true;
                    continue;
                }
                // 2-hop guided relocation when 1-hop moves cannot clear the 0.1 threshold.
                size_t bestHop1 = SurfaceMesh::npos;
                size_t bestHop2 = SurfaceMesh::npos;
                double bestHop2Score = currentScore - 0.15;
                for (size_t c : m_mesh.cornersAroundVertex(v)) {
                    const size_t u = m_mesh.cornerVertex(m_mesh.nextCorner(c));
                    if (u >= charges.size() || 0 != charges[u])
                        continue;
                    const double scoreU = basePenaltyOf(u)
                        + 0.6 * (double)adjacentSingularCount(u, charges, v);
                    if (scoreU >= currentScore - 1e-3)
                        continue;
                    for (size_t c2 : m_mesh.cornersAroundVertex(u)) {
                        const size_t w = m_mesh.cornerVertex(m_mesh.nextCorner(c2));
                        if (w == v || w >= charges.size() || 0 != charges[w])
                            continue;
                        const double scoreW = basePenaltyOf(w)
                            + 0.6 * (double)adjacentSingularCount(w, charges, v);
                        if (scoreW < bestHop2Score || (scoreW == bestHop2Score && w < bestHop2)) {
                            bestHop2Score = scoreW;
                            bestHop1 = u;
                            bestHop2 = w;
                        }
                    }
                }
                if (bestHop1 != SurfaceMesh::npos && relocateSingularity(v, bestHop1)) {
                    movedAny = true;
                    relocateSingularity(bestHop1, bestHop2);
                }
            }
            if (!movedAny)
                break;
        }
    }
    m_singularityCountAfter = singularityCount();
}
}
