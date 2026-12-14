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
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <numbers>
#include <set>
#include <span>
#include <utility>

namespace AutoRemesher {
namespace {
    Vector3 unit(const Vector3& value, const Vector3& fallback)
    {
        return value.length() < 1e-12 ? fallback.normalized() : value.normalized();
    }
    struct Frame {
        Vector3 u;
        Vector3 v;
    };

    Frame frameForFace(const SurfaceMesh& mesh, size_t face)
    {
        const Vector3 normal = unit(mesh.faceNormal(face), Vector3(0, 0, 1));
        Vector3 u = mesh.edgeVector(3 * face);
        u = u - Vector3::dotProduct(u, normal) * normal;
        u = unit(u, std::fabs(normal.x()) < 0.9 ? Vector3(1, 0, 0) : Vector3(0, 1, 0));
        u = u - Vector3::dotProduct(u, normal) * normal;
        u = unit(u, Vector3(1, 0, 0));
        return { u, Vector3::crossProduct(normal, u) };
    }

    double angleInFrame(const Vector3& vector, const Frame& frame)
    {
        return std::atan2(Vector3::dotProduct(vector, frame.v), Vector3::dotProduct(vector, frame.u));
    }

    int quarterTurn(const SurfaceMesh& mesh, size_t corner,
        const std::vector<Frame>& frames,
        const std::vector<double>& fieldAngles)
    {
        const size_t opposite = mesh.oppositeCorner(corner);
        if (opposite == SurfaceMesh::npos)
            return 0;
        const size_t f = mesh.cornerFace(corner), g = mesh.cornerFace(opposite);
        const Vector3 edge = mesh.edgeVector(corner);
        const double connection = angleInFrame(edge, frames[g]) - angleInFrame(edge, frames[f]);
        const int turns = static_cast<int>(std::lround((fieldAngles[g] - fieldAngles[f] - connection) / (std::numbers::pi / 2.0)));
        return ((turns % 4) + 4) % 4;
    }
}

SingularitySimplifier::SingularitySimplifier(const SurfaceMesh& mesh,
    std::vector<Vector3>* faceField)
    : m_mesh(mesh)
    , m_field(faceField)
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
    if (nullptr == m_field || m_field->size() != m_mesh.faceCount())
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
    static const bool verifyCharges = nullptr != getEnvironment("AR_VERIFY_CHARGES");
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
    if (nullptr == m_field || m_field->size() != m_mesh.faceCount()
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
    if (nullptr == m_field || m_field->size() != m_mesh.faceCount())
        return result;
    // simplify() is an inner loop that calls this several times per cancelled
    // pair, so only pay for the per-face frames when the cached corner
    // mismatches are missing and quarterTurn actually needs them.
    const bool useCachedMismatch = m_mismatch.size() == m_mesh.cornerCount();
    std::vector<Frame> frames;
    std::vector<double> fieldAngles;
    if (!useCachedMismatch) {
        frames.reserve(m_mesh.faceCount());
        fieldAngles.reserve(m_mesh.faceCount());
        for (size_t f = 0; f < m_mesh.faceCount(); ++f) {
            frames.push_back(frameForFace(m_mesh, f));
            fieldAngles.push_back(angleInFrame((*m_field)[f], frames.back()));
        }
    }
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
            sum += useCachedMismatch ? m_mismatch[c] : quarterTurn(m_mesh, c, frames, fieldAngles);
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
    m_frameU.resize(faces);
    m_frameV.resize(faces);
    m_angles.resize(faces);
    for (size_t f = 0; f < faces; ++f) {
        const Frame frame = frameForFace(m_mesh, f);
        m_frameU[f] = frame.u;
        m_frameV[f] = frame.v;
        m_angles[f] = std::atan2(Vector3::dotProduct((*m_field)[f], frame.v),
            Vector3::dotProduct((*m_field)[f], frame.u));
    }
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
        m_connection[c] = std::atan2(Vector3::dotProduct(edge, m_frameV[g]), Vector3::dotProduct(edge, m_frameU[g])) - std::atan2(Vector3::dotProduct(edge, m_frameV[f]), Vector3::dotProduct(edge, m_frameU[f]));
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
        (*m_field)[f] = std::cos(m_angles[f]) * m_frameU[f] + std::sin(m_angles[f]) * m_frameV[f];
    return true;
}

// The local frame relocation reasons in.  A cross field on a triangle mesh can
// only run along the edges it has, so the direction the incident edges agree on
// is the motorcycle direction at that vertex; the field of an incident face is
// compared to it modulo 90 degrees, because a cross has four equivalent rays.
// Averaging the 4 * phi histogram is the mode of the quad symmetric edge
// direction histogram without a bin width to choose.
void SingularitySimplifier::buildVertexFrames()
{
    const size_t vertexCount = m_mesh.vertexCount();
    m_vertexTangentU.assign(vertexCount, Vector3(0, 0, 0));
    m_vertexTangentV.assign(vertexCount, Vector3(0, 0, 0));
    m_vertexFrameReady.assign(vertexCount, 0);
    for (size_t v = 0; v < vertexCount; ++v) {
        const std::span<const size_t> corners = m_mesh.cornersAroundVertex(v);
        if (corners.empty())
            continue;
        Vector3 normalSum(0, 0, 0);
        for (const size_t c : corners)
            normalSum = normalSum + m_mesh.faceNormal(m_mesh.cornerFace(c));
        if (normalSum.length() < 1e-12)
            continue;
        const Vector3 normal = normalSum.normalized();
        Vector3 basisU(0, 0, 0);
        for (const size_t c : corners) {
            const Vector3 edge = m_mesh.edgeVector(c);
            const Vector3 projected = edge - Vector3::dotProduct(edge, normal) * normal;
            if (projected.length() > 1e-12) {
                basisU = projected.normalized();
                break;
            }
        }
        if (basisU.length() < 1e-12)
            continue;
        const Vector3 basisV = Vector3::crossProduct(normal, basisU);
        double cosine = 0.0, sine = 0.0;
        for (const size_t c : corners) {
            const Vector3 edge = m_mesh.edgeVector(c);
            const Vector3 projected = edge - Vector3::dotProduct(edge, normal) * normal;
            if (projected.length() < 1e-12)
                continue;
            const Vector3 direction = projected.normalized();
            const double angle = std::atan2(Vector3::dotProduct(direction, basisV),
                Vector3::dotProduct(direction, basisU));
            cosine += std::cos(4.0 * angle);
            sine += std::sin(4.0 * angle);
        }
        if (std::hypot(cosine, sine) < 1e-9)
            continue; // no edge direction dominates here, so there is nothing to align to
        const double mode = std::atan2(sine, cosine) / 4.0;
        m_vertexTangentU[v] = std::cos(mode) * basisU + std::sin(mode) * basisV;
        m_vertexTangentV[v] = Vector3::crossProduct(normal, m_vertexTangentU[v]);
        m_vertexFrameReady[v] = 1;
    }
}

// The single number the relocation minimises, in [0, 1].  Three sources of
// geometric inconsistency are folded in with max(), so they stay one quantity:
//   1. the worst misalignment between an incident face's field and the local
//      motorcycle direction, normalised by the 45 degrees a quad frame can be
//      off by at most;
//   2. feature proximity (m_vertexPenalty, produced by the parameterizer);
//   3. two singularities of the same charge inside one ring, which is the same
//      defect split over an edge and therefore a hard 1.
// Choosing max() over a weighted sum is deliberate: nothing here can be traded
// against anything else, so there is no coefficient to tune.
double SingularitySimplifier::vertexInconsistency(size_t vertex, const std::vector<int>& charges) const
{
    if (m_inconsistency.size() != m_mesh.vertexCount()
        || m_inconsistencyStamp.size() != m_mesh.vertexCount()) {
        m_inconsistency.assign(m_mesh.vertexCount(), 0.0);
        m_inconsistencyStamp.assign(m_mesh.vertexCount(), 0);
    }
    if (m_inconsistencyStamp[vertex] == m_inconsistencyGeneration)
        return m_inconsistency[vertex];
    double value = vertex < m_vertexPenalty.size() ? m_vertexPenalty[vertex] : 0.0;
    if (vertex < charges.size() && 0 != charges[vertex]) {
        for (const size_t c : m_mesh.cornersAroundVertex(vertex)) {
            const size_t u = m_mesh.cornerVertex(m_mesh.nextCorner(c));
            if (u != vertex && u < charges.size() && charges[u] == charges[vertex]) {
                value = 1.0;
                break;
            }
        }
    }
    if (value < 1.0 && m_angles.size() == m_mesh.faceCount()) {
        // The energy side of the same question: how far the field already is
        // from a pure quarter turn relation on the edges around this vertex.
        // Carrying a charge across an edge that is half way between two quarter
        // turns costs the most, one that is already quantized costs nothing, so
        // this is the energy increment a crossing has to pay, averaged over the
        // fan and normalised by the half turn it can be off by.
        double fractional = 0.0;
        size_t samples = 0;
        for (const size_t c : m_mesh.cornersAroundVertex(vertex)) {
            const size_t other = m_mesh.oppositeCorner(c);
            if (other == SurfaceMesh::npos)
                continue;
            const double turns = (m_angles[m_mesh.cornerFace(other)] - m_angles[m_mesh.cornerFace(c)]
                                     - m_connection[c])
                / (std::numbers::pi / 2.0);
            fractional += std::fabs(turns - std::round(turns));
            ++samples;
        }
        if (samples > 0)
            value = std::max(value, std::fmin(fractional / ((double)samples * 0.5), 1.0));
    }
    if (value < 1.0 && m_vertexFrameReady.size() == m_mesh.vertexCount()
        && m_vertexFrameReady[vertex] && m_angles.size() == m_mesh.faceCount()) {
        const Vector3& axisU = m_vertexTangentU[vertex];
        const Vector3& axisV = m_vertexTangentV[vertex];
        double worst = 0.0;
        for (const size_t c : m_mesh.cornersAroundVertex(vertex)) {
            const size_t f = m_mesh.cornerFace(c);
            const Vector3 direction = std::cos(m_angles[f]) * m_frameU[f]
                + std::sin(m_angles[f]) * m_frameV[f];
            double difference = std::atan2(Vector3::dotProduct(direction, axisV),
                Vector3::dotProduct(direction, axisU));
            difference -= (std::numbers::pi / 2.0) * std::round(difference / (std::numbers::pi / 2.0));
            worst = std::max(worst, std::fabs(difference) / (std::numbers::pi / 4.0));
        }
        value = std::max(value, std::min(worst, 1.0));
    }
    m_inconsistency[vertex] = value;
    m_inconsistencyStamp[vertex] = m_inconsistencyGeneration;
    return value;
}

// Cheapest relocation target within the kRelocationMinimumHops ..
// kRelocationMaximumHops band.  The path cost is the *mean* of the geometric
// inconsistency over the vertices it enters, so a 3 hop and an 8 hop candidate
// are compared in the same unit and the longer reach is not taxed for its
// length alone.  Carrying the same charge through a vertex is what makes the
// move multi hop: the charge arriving at the far end is the one that left.
std::vector<size_t> SingularitySimplifier::relocationPath(size_t from, const std::vector<int>& charges) const
{
    std::vector<size_t> path;
    const size_t vertexCount = m_mesh.vertexCount();
    if (from >= vertexCount || m_vertexFrameReady.size() != vertexCount)
        return path;
    const size_t layers = kRelocationMaximumHops + 1;
    if (m_hopCost.size() != layers * vertexCount) {
        m_hopCost.assign(layers * vertexCount, 0.0);
        m_hopStamp.assign(layers * vertexCount, 0);
        m_hopPrevious.assign(layers * vertexCount, SurfaceMesh::npos);
        m_hopReach.assign(layers, std::vector<size_t>());
    }
    const int stamp = ++m_generation;
    const auto slot = [&](size_t vertex, size_t hop) { return hop * vertexCount + vertex; };
    const auto reached = [&](size_t vertex, size_t hop) {
        return m_hopStamp[slot(vertex, hop)] == stamp;
    };
    for (size_t hop = 0; hop < layers; ++hop)
        m_hopReach[hop].clear();
    m_hopReach[0].push_back(from);
    m_hopStamp[slot(from, 0)] = stamp;
    m_hopCost[slot(from, 0)] = 0.0;
    m_hopPrevious[slot(from, 0)] = SurfaceMesh::npos;

    double bestDensity = 0.0;
    size_t bestVertex = SurfaceMesh::npos, bestHop = 0;
    for (size_t hop = 1; hop <= kRelocationMaximumHops; ++hop) {
        for (const size_t previous : m_hopReach[hop - 1]) {
            const double base = m_hopCost[slot(previous, hop - 1)];
            for (const size_t c : m_mesh.cornersAroundVertex(previous)) {
                const size_t next = m_mesh.cornerVertex(m_mesh.nextCorner(c));
                if (next >= vertexCount || next == from)
                    continue;
                const size_t opposite = m_mesh.oppositeCorner(c);
                if (opposite == SurfaceMesh::npos || m_sharpCorner[c] || m_sharpCorner[opposite])
                    continue; // a feature or the boundary is never crossed
                if (next < charges.size() && 0 != charges[next])
                    continue; // never drag one defect through another
                bool seen = false;
                for (size_t lower = 0; lower < hop && !seen; ++lower)
                    seen = reached(next, lower);
                if (seen)
                    continue; // a path that revisits a vertex only adds cost
                const double cost = base + vertexInconsistency(next, charges);
                const size_t at = slot(next, hop);
                const bool first = m_hopStamp[at] != stamp;
                if (!first && m_hopCost[at] <= cost)
                    continue;
                m_hopStamp[at] = stamp;
                m_hopCost[at] = cost;
                m_hopPrevious[at] = previous;
                if (first)
                    m_hopReach[hop].push_back(next);
                if (hop < kRelocationMinimumHops)
                    continue;
                const double density = cost / (double)hop;
                const bool better = bestVertex == SurfaceMesh::npos
                    || density < bestDensity - 1e-12
                    || (std::fabs(density - bestDensity) <= 1e-12
                        && (hop < bestHop || (hop == bestHop && next < bestVertex)));
                if (better) {
                    bestDensity = density;
                    bestVertex = next;
                    bestHop = hop;
                }
            }
        }
    }
    if (bestVertex == SurfaceMesh::npos)
        return path;
    for (size_t vertex = bestVertex, hop = bestHop; vertex != from;) {
        path.push_back(vertex);
        const size_t previous = m_hopPrevious[slot(vertex, hop)];
        if (previous == SurfaceMesh::npos)
            return std::vector<size_t>();
        vertex = previous;
        --hop;
    }
    path.push_back(from);
    std::reverse(path.begin(), path.end());
    return path;
}

// Carries the charge from path.front() to path.back() in one solve.  The region
// is the union of the balls around every vertex of the path, so the jump that
// transports the charge is written across each edge of the path while the whole
// chain is relaxed together; the move is accepted only when the total geometric
// inconsistency over the affected neighbourhood - the number relocationPath
// minimised - strictly drops.
bool SingularitySimplifier::relocateAlongPath(const std::vector<size_t>& path)
{
    if (path.size() < 2 || path.size() > kRelocationMaximumHops + 1)
        return false;
    bool moved = false;
    for (size_t i = 0; i + 1 < path.size(); ++i)
        if (relocateOneHop(path[i], path[i + 1]))
            moved = true;
    return moved;
}

bool SingularitySimplifier::relocateOneHop(size_t fromVertex, size_t toVertex)
{
    const std::vector<size_t> path { fromVertex, toVertex };
    if (toVertex >= m_mesh.vertexCount())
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
    for (size_t i = 0; i + 1 < path.size(); ++i) {
        const size_t edgeCorner = cornerAlongEdge(path[i], path[i + 1]);
        if (edgeCorner == SurfaceMesh::npos)
            return false;
        const size_t edgeOpposite = m_mesh.oppositeCorner(edgeCorner);
        if (edgeOpposite == SurfaceMesh::npos || m_sharpCorner[edgeCorner] || m_sharpCorner[edgeOpposite])
            return false;
    }
    const std::vector<int> chargesBefore = chargesCached();
    if (0 == chargesBefore[fromVertex] || 0 != chargesBefore[toVertex])
        return false;

    const size_t radius = kRelocationRegionRadius;
    const int gen = ++m_generation;
    const int regionGeneration = ++m_generation;
    std::vector<size_t>& region = m_region;
    region.clear();
    std::deque<size_t> queue;
    for (const size_t vertex : path) {
        if (!fillFacetsAroundVertex(vertex, m_seedFan))
            return false;
        for (const size_t f : m_seedFan) {
            if (m_ballStampFirst[f] == gen)
                continue;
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
    for (const size_t vertex : path) {
        if (!fillFacetsAroundVertex(vertex, m_fanScratch))
            return false;
        for (const size_t f : m_fanScratch) {
            if (m_regionStamp[f] != regionGeneration)
                return false;
        }
    }
    // The sweep order must not depend on the order the balls happened to be
    // walked in, so the region is sorted before the free faces are filtered.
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
    size_t beforeCount = 0;
    double beforeConsistency = 0.0;
    for (const size_t vertex : affectedVertices) {
        if (0 != chargesBefore[vertex])
            ++beforeCount;
        beforeConsistency += vertexInconsistency(vertex, chargesBefore);
    }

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
    for (size_t i = 0; i + 1 < path.size(); ++i) {
        const size_t edgeCorner = cornerAlongEdge(path[i], path[i + 1]);
        addJump(edgeCorner, -carried);
        addJump(m_mesh.oppositeCorner(edgeCorner), carried);
    }

    // The edge *vectors* do not move during the sweep, so they are built once
    // instead of once per iteration.  The length still comes from the use site;
    // m_freeFaceEdges says why the double is not cached.
    buildFreeFaceEdges(freeFaces);
    const std::vector<Vector3>& edges = m_freeFaceEdges;
    const size_t sweepRadius = radius + path.size();
    for (size_t iteration = 0; iteration < std::max<size_t>(256, 40 * sweepRadius * sweepRadius); ++iteration) {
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
    ++m_inconsistencyGeneration;
    const std::vector<int>& chargesAfter = chargesCached();
    size_t afterCount = 0;
    double afterConsistency = 0.0;
    for (const size_t vertex : affectedVertices) {
        if (0 != chargesAfter[vertex])
            ++afterCount;
        afterConsistency += vertexInconsistency(vertex, chargesAfter);
    }
    // The charge has to have arrived, no other defect may have appeared, and the
    // neighbourhood has to be more consistent than it was.  That last test is a
    // strict comparison of the same number the path search minimised, so there
    // is no threshold to tune here either.
    if (chargesAfter[fromVertex] != 0 || 0 == chargesAfter[toVertex]
        || afterCount > beforeCount || afterConsistency >= beforeConsistency - 1e-9) {
        for (size_t i = 0; i < freeFaces.size(); ++i)
            m_angles[freeFaces[i]] = saved[i];
        updateMismatches(region);
        ++m_inconsistencyGeneration;
        return false;
    }
    for (const size_t f : freeFaces)
        (*m_field)[f] = std::cos(m_angles[f]) * m_frameU[f] + std::sin(m_angles[f]) * m_frameV[f];
    return true;
}

void SingularitySimplifier::simplify()
{
    if (nullptr == m_field || m_field->empty())
        return;
    buildFramesAndConnection();
    // The vertex frames depend on the geometry only, so they are built once and
    // then read by every relocation candidate in this run.
    buildVertexFrames();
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
        std::vector<Candidate> candidates;
        std::set<std::pair<size_t, size_t>> seen;
        auto consider = [&](size_t a, size_t b, size_t d) {if(a==b||d>m_maximumPairDistance||(charges[singular[a]]+charges[singular[b]])%4)return;auto key=std::minmax(a,b);if(seen.insert(key).second)candidates.push_back({key.first,key.second,d}); };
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
        for (int pass = 0; pass < 6; ++pass) {
            const auto charges = vertexCharges();
            bool movedAny = false;
            for (size_t v = 0; v < charges.size(); ++v) {
                if (0 == charges[v])
                    continue;
                const std::vector<size_t> path = relocationPath(v, charges);
                if (path.size() < 2)
                    continue;
                // Pre-filter in the same unit as the accept test: never pay for a
                // field solve to move a defect onto a vertex that is already at
                // least as inconsistent as the one it would leave.
                if (relocateAlongPath(path))
                    movedAny = true;
            }
            if (!movedAny)
                break;
        }
    }
    m_singularityCountAfter = singularityCount();
}
}
