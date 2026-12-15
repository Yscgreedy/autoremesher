#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/UvUnwrap>
#include <algorithm>
#include <array>
#include <cmath>
#include <core/base/logging.h>
#include <core/geom/deviation.h>
#include <core/geom/subdlimit.h>
#include <core/geom/trianglequery.h>
#include <core/pipeline/autoremesher_impl.h>
#include <core/pipeline/autoremesher_internal.h>
#include <cstdint>
#include <limits>
#include <numeric>
#include <unordered_map>
#include <vector>

namespace AutoRemesher {

void AutoRemesher::packRemeshedUvs()
{
    m_impl->result.uvPackResult = UvPackResult();
    if (m_impl->postConfig.exportUvs && m_impl->postConfig.uvPacking && !m_impl->result.remeshedFaceUvs.empty()) {
        const double margin = m_impl->postConfig.uvPackMargin.value_or(-1.0);
        const std::vector<int>* charts = m_impl->result.remeshedFaceCharts.size() == m_impl->result.remeshedQuads.size()
            ? &m_impl->result.remeshedFaceCharts
            : nullptr;
        const std::vector<int>* materials = (m_impl->postConfig.uvPackByMaterial
                                                && m_impl->result.remeshedFaceMaterialIds.size() == m_impl->result.remeshedQuads.size())
            ? &m_impl->result.remeshedFaceMaterialIds
            : nullptr;
        m_impl->result.uvPackResult = packUvCharts(m_impl->result.remeshedQuads, &m_impl->result.remeshedFaceUvs,
            &m_impl->result.remeshedVertexUvs, margin,
            m_impl->postConfig.uvPackItemFaces, m_impl->postConfig.uvPackRepairAttempts,
            m_impl->postConfig.uvSplitSelfOverlap, m_impl->postConfig.uvOverlapTarget, charts,
            m_impl->postConfig.uvPaddingPixels, m_impl->postConfig.bakeResolution, materials, nullptr != materials);
    }
}

namespace {

    // One fan triangle of a face, with its shell and its bounds.  Separate shells
    // never share a vertex index, so "same shell" is the only relationship the pair
    // test has to know about.
    struct ShellSiTriangle {
        size_t face = 0;
        size_t shell = 0;
        size_t v[3] = { 0, 0, 0 };
        Vector3 lo;
        Vector3 hi;
    };

    inline bool shellBoxesOverlap(const Vector3& aLo, const Vector3& aHi,
        const Vector3& bLo, const Vector3& bHi)
    {
        return aLo.x() <= bHi.x() && aHi.x() >= bLo.x()
            && aLo.y() <= bHi.y() && aHi.y() >= bLo.y()
            && aLo.z() <= bHi.z() && aHi.z() >= bLo.z();
    }

    inline bool shellSharesVertex(const size_t a[3], const size_t b[3])
    {
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                if (a[i] == b[j])
                    return true;
        return false;
    }

    inline uint64_t shellPackCell(int64_t x, int64_t y, int64_t z)
    {
        const uint64_t ux = static_cast<uint64_t>(x + (1ll << 20)) & 0x1fffffull;
        const uint64_t uy = static_cast<uint64_t>(y + (1ll << 20)) & 0x1fffffull;
        const uint64_t uz = static_cast<uint64_t>(z + (1ll << 20)) & 0x1fffffull;
        return (ux << 42) | (uy << 21) | uz;
    }

}

// Two shells that the caller only welded in name - a statue and its plinth, a
// scanned part and the support it was captured on - can interpenetrate in the
// input, and every island is remeshed on its own, so nothing ever compares one
// island against another.  The quads that come out then cross along the contact:
// the two surfaces sit a fraction of an edge apart, which is far below the size of
// the quads themselves, so their faces pass through each other even though each
// island is perfectly clean on its own.
//
// The pass moves vertices and only vertices.  For every pair of faces from two
// different shells that properly intersect, each corner behind the partner face's
// plane is pushed back out to its front side, by exactly the depth it penetrated
// plus a small clearance.  Each vertex is displaced at most half a mean edge, and
// the whole move set is kept only when the number of self-intersecting faces of the
// mesh goes down; two shells that truly interlock (a chain link) cannot be
// separated by half an edge, the count does not drop, and the move is dropped with
// it.  The vertex positions are all that change: the topology, the quad count and
// the valence structure are untouched.
size_t AutoRemesher::separateCrossingShells()
{
    std::vector<Vector3>& vertices = m_impl->result.remeshedVertices;
    std::vector<std::vector<size_t>>& faces = m_impl->result.remeshedQuads;
    if (vertices.empty() || faces.size() < 2)
        return 0;

    // Shells are the connected components of the merged mesh over shared vertices.
    // The merge appends one island after another, so this is also the island they
    // came from, without threading the island table down here.
    std::vector<size_t> parent(vertices.size());
    std::iota(parent.begin(), parent.end(), 0);
    const auto findRoot = [&parent](size_t index) {
        size_t root = index;
        while (parent[root] != root)
            root = parent[root];
        while (parent[index] != root) {
            const size_t next = parent[index];
            parent[index] = root;
            index = next;
        }
        return root;
    };
    for (const auto& face : faces) {
        if (face.size() < 3)
            continue;
        size_t root = findRoot(face[0]);
        for (size_t k = 1; k < face.size(); ++k) {
            const size_t other = findRoot(face[k]);
            if (other == root)
                continue;
            parent[other] = root;
            root = findRoot(root);
        }
    }
    std::vector<size_t> shellOfFace(faces.size(), 0);
    std::unordered_map<size_t, size_t> shellIds;
    for (size_t f = 0; f < faces.size(); ++f) {
        if (faces[f].empty())
            continue;
        const size_t root = findRoot(faces[f][0]);
        const auto [it, inserted] = shellIds.insert({ root, shellIds.size() });
        (void)inserted;
        shellOfFace[f] = it->second;
    }
    if (shellIds.size() < 2)
        return 0;

    double totalEdgeLength = 0.0;
    size_t edgeCount = 0;
    for (const auto& face : faces) {
        for (size_t k = 0; k < face.size(); ++k) {
            const size_t u = face[k];
            const size_t v = face[(k + 1) % face.size()];
            if (u >= vertices.size() || v >= vertices.size())
                continue;
            totalEdgeLength += (vertices[u] - vertices[v]).length();
            ++edgeCount;
        }
    }
    if (0 == edgeCount)
        return 0;
    const double meanEdge = totalEdgeLength / static_cast<double>(edgeCount);
    if (!(meanEdge > 0.0))
        return 0;
    // Half an edge is the whole budget: a shell that needs more than that to leave
    // its partner is not in contact with it, it is inside it, and moving it further
    // would reshape the part instead of separating it.
    const double maximumMove = 0.5 * meanEdge;
    // The clearance only has to beat the plane test's own tolerance: the shortest
    // move that puts the corner in front of the partner is the move that changes the
    // surface the least.
    const double clearance = 0.05 * meanEdge;
    const double inverseCell = 1.0 / std::max(1e-9, 1.5 * meanEdge);
    // A pathological input can put every island inside the same box; the cap keeps
    // the pass linear rather than letting the pair list grow without bound.
    constexpr size_t kMaximumPairs = 200000;

    // Scale gate, measured rather than guessed: one detect+recount round costs about
    // 0.6 us per fan triangle on this build (3590 fan triangles -> 2 ms per scan), so
    // a pass costs roughly rounds * 2 * 0.6 us * triangles.  Holding the whole pass to
    // about 0.4 s whatever the mesh size means a small mesh gets all eight rounds, a
    // 200k-triangle mesh gets one, and past half a million fan triangles it does not
    // run at all - at that size the extractor has already spent more time than this
    // separation can buy back.  Every accepted round strictly lowers the count, so a
    // truncated pass is still an improvement, never a regression.
    constexpr double kScanMicrosecondsPerTriangle = 0.6;
    constexpr double kPassBudgetMilliseconds = 400.0;
    constexpr size_t kSkipPassTriangles = 500000;
    size_t totalFanTriangles = 0;
    for (const auto& face : faces)
        if (face.size() >= 3)
            totalFanTriangles += face.size() - 2;
    if (0 == totalFanTriangles || totalFanTriangles > kSkipPassTriangles)
        return 0;
    const double roundsAffordable = kPassBudgetMilliseconds * 1000.0
        / (2.0 * kScanMicrosecondsPerTriangle * static_cast<double>(totalFanTriangles));
    const int maximumRounds = static_cast<int>(std::clamp(roundsAffordable, 1.0, 8.0));

    size_t movedVertices = 0;
    for (int iteration = 0; iteration < maximumRounds; ++iteration) {
        std::vector<ShellSiTriangle> triangles;
        triangles.reserve(faces.size() * 2);
        for (size_t f = 0; f < faces.size(); ++f) {
            const auto& face = faces[f];
            if (face.size() < 3)
                continue;
            for (size_t i = 1; i + 1 < face.size(); ++i) {
                const size_t a = face[0], b = face[i], c = face[i + 1];
                if (a >= vertices.size() || b >= vertices.size() || c >= vertices.size())
                    continue;
                ShellSiTriangle triangle;
                triangle.face = f;
                triangle.shell = shellOfFace[f];
                triangle.v[0] = a;
                triangle.v[1] = b;
                triangle.v[2] = c;
                triangle.lo = Vector3(std::min({ vertices[a].x(), vertices[b].x(), vertices[c].x() }),
                    std::min({ vertices[a].y(), vertices[b].y(), vertices[c].y() }),
                    std::min({ vertices[a].z(), vertices[b].z(), vertices[c].z() }));
                triangle.hi = Vector3(std::max({ vertices[a].x(), vertices[b].x(), vertices[c].x() }),
                    std::max({ vertices[a].y(), vertices[b].y(), vertices[c].y() }),
                    std::max({ vertices[a].z(), vertices[b].z(), vertices[c].z() }));
                triangles.push_back(triangle);
            }
        }
        if (triangles.size() < 2)
            break;

        std::unordered_map<uint64_t, std::vector<uint32_t>> cells;
        std::vector<std::array<int64_t, 6>> bounds(triangles.size());
        for (uint32_t t = 0; t < triangles.size(); ++t) {
            const ShellSiTriangle& triangle = triangles[t];
            for (int axis = 0; axis < 3; ++axis) {
                int64_t low = static_cast<int64_t>(std::floor(triangle.lo[axis] * inverseCell));
                int64_t high = static_cast<int64_t>(std::floor(triangle.hi[axis] * inverseCell));
                if (high - low > 8)
                    high = low + 8;
                bounds[t][2 * axis] = low;
                bounds[t][2 * axis + 1] = high;
            }
            for (int64_t z = bounds[t][4]; z <= bounds[t][5]; ++z)
                for (int64_t y = bounds[t][2]; y <= bounds[t][3]; ++y)
                    for (int64_t x = bounds[t][0]; x <= bounds[t][1]; ++x)
                        cells[shellPackCell(x, y, z)].push_back(t);
        }

        std::vector<uint8_t> hitFace(faces.size(), 0);
        std::vector<Vector3> push(vertices.size());
        size_t crossPairs = 0;
        size_t pairBudget = kMaximumPairs;
        std::vector<uint32_t> candidates;
        for (uint32_t t = 0; t < triangles.size() && pairBudget > 0; ++t) {
            const ShellSiTriangle& first = triangles[t];
            candidates.clear();
            for (int64_t z = bounds[t][4]; z <= bounds[t][5]; ++z)
                for (int64_t y = bounds[t][2]; y <= bounds[t][3]; ++y)
                    for (int64_t x = bounds[t][0]; x <= bounds[t][1]; ++x) {
                        const auto found = cells.find(shellPackCell(x, y, z));
                        if (cells.end() == found)
                            continue;
                        for (const uint32_t other : found->second) {
                            if (other <= t)
                                continue;
                            candidates.push_back(other);
                        }
                    }
            std::sort(candidates.begin(), candidates.end());
            candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
            for (const uint32_t other : candidates) {
                if (0 == pairBudget)
                    break;
                --pairBudget;
                const ShellSiTriangle& second = triangles[other];
                if (first.face == second.face)
                    continue;
                if (shellSharesVertex(first.v, second.v))
                    continue;
                if (!shellBoxesOverlap(first.lo, first.hi, second.lo, second.hi))
                    continue;
                if (!geom_detail::trianglesProperlyIntersect(vertices[first.v[0]], vertices[first.v[1]], vertices[first.v[2]],
                        vertices[second.v[0]], vertices[second.v[1]], vertices[second.v[2]]))
                    continue;
                hitFace[first.face] = 1;
                hitFace[second.face] = 1;
                if (first.shell == second.shell)
                    continue;
                ++crossPairs;
                // Both sides of a contact are below the other's plane symmetric only
                // when the two surfaces really interpenetrate; usually one side is
                // inside and the other is outside, and moving the outside one would
                // buy nothing but deviation.  Both candidate corrections are measured
                // here and only the smaller one - the side that has to travel least -
                // is taken.
                const auto collectPush = [&](const ShellSiTriangle& target, const ShellSiTriangle& partner,
                                             Vector3* out) -> double {
                    const Vector3 normal = Vector3::crossProduct(vertices[partner.v[1]] - vertices[partner.v[0]],
                        vertices[partner.v[2]] - vertices[partner.v[0]]);
                    const double normalLength = normal.length();
                    if (!(normalLength > 0.0))
                        return 0.0;
                    const Vector3 unit = normal * (1.0 / normalLength);
                    double total = 0.0;
                    for (int k = 0; k < 3; ++k) {
                        out[k] = Vector3();
                        const size_t vertex = target.v[k];
                        const double depth = Vector3::dotProduct(unit, vertices[vertex] - vertices[partner.v[0]]);
                        // Behind the partner's plane and shallow enough to be a contact
                        // rather than an interlock.
                        if (!(depth < 0.0) || -depth > maximumMove)
                            continue;
                        out[k] = unit * (-depth + clearance);
                        total += -depth + clearance;
                    }
                    return total;
                };
                Vector3 fromFirst[3];
                Vector3 fromSecond[3];
                const double costFirst = collectPush(first, second, fromFirst);
                const double costSecond = collectPush(second, first, fromSecond);
                if (costFirst <= 0.0 && costSecond <= 0.0)
                    continue;
                const Vector3* chosen = costFirst <= costSecond ? fromFirst : fromSecond;
                const ShellSiTriangle& chosenTarget = costFirst <= costSecond ? first : second;
                for (int k = 0; k < 3; ++k)
                    if (!chosen[k].isZero())
                        push[chosenTarget.v[k]] = push[chosenTarget.v[k]] + chosen[k];
            }
        }
        if (0 == crossPairs)
            break;

        const size_t facesBefore = static_cast<size_t>(std::count(hitFace.begin(), hitFace.end(), 1));
        std::vector<Vector3> saved(vertices);
        size_t movedThisRound = 0;
        for (size_t i = 0; i < vertices.size(); ++i) {
            const double length = push[i].length();
            if (!(length > 0.0))
                continue;
            const Vector3 step = length > maximumMove ? push[i] * (maximumMove / length) : push[i];
            vertices[i] = vertices[i] + step;
            ++movedThisRound;
        }
        if (0 == movedThisRound) {
            vertices = std::move(saved);
            break;
        }

        std::vector<uint8_t> hitAfter(faces.size(), 0);
        size_t pairBudgetAfter = kMaximumPairs;
        std::unordered_map<uint64_t, std::vector<uint32_t>> afterCells;
        std::vector<ShellSiTriangle> afterTriangles;
        afterTriangles.reserve(triangles.size());
        for (size_t f = 0; f < faces.size(); ++f) {
            const auto& face = faces[f];
            if (face.size() < 3)
                continue;
            for (size_t i = 1; i + 1 < face.size(); ++i) {
                const size_t a = face[0], b = face[i], c = face[i + 1];
                if (a >= vertices.size() || b >= vertices.size() || c >= vertices.size())
                    continue;
                ShellSiTriangle triangle;
                triangle.face = f;
                triangle.shell = shellOfFace[f];
                triangle.v[0] = a;
                triangle.v[1] = b;
                triangle.v[2] = c;
                triangle.lo = Vector3(std::min({ vertices[a].x(), vertices[b].x(), vertices[c].x() }),
                    std::min({ vertices[a].y(), vertices[b].y(), vertices[c].y() }),
                    std::min({ vertices[a].z(), vertices[b].z(), vertices[c].z() }));
                triangle.hi = Vector3(std::max({ vertices[a].x(), vertices[b].x(), vertices[c].x() }),
                    std::max({ vertices[a].y(), vertices[b].y(), vertices[c].y() }),
                    std::max({ vertices[a].z(), vertices[b].z(), vertices[c].z() }));
                afterTriangles.push_back(triangle);
            }
        }
        std::vector<std::array<int64_t, 6>> afterBounds(afterTriangles.size());
        for (uint32_t t = 0; t < afterTriangles.size(); ++t) {
            const ShellSiTriangle& triangle = afterTriangles[t];
            for (int axis = 0; axis < 3; ++axis) {
                int64_t low = static_cast<int64_t>(std::floor(triangle.lo[axis] * inverseCell));
                int64_t high = static_cast<int64_t>(std::floor(triangle.hi[axis] * inverseCell));
                if (high - low > 8)
                    high = low + 8;
                afterBounds[t][2 * axis] = low;
                afterBounds[t][2 * axis + 1] = high;
            }
            for (int64_t z = afterBounds[t][4]; z <= afterBounds[t][5]; ++z)
                for (int64_t y = afterBounds[t][2]; y <= afterBounds[t][3]; ++y)
                    for (int64_t x = afterBounds[t][0]; x <= afterBounds[t][1]; ++x)
                        afterCells[shellPackCell(x, y, z)].push_back(t);
        }
        for (uint32_t t = 0; t < afterTriangles.size() && pairBudgetAfter > 0; ++t) {
            const ShellSiTriangle& first = afterTriangles[t];
            candidates.clear();
            for (int64_t z = afterBounds[t][4]; z <= afterBounds[t][5]; ++z)
                for (int64_t y = afterBounds[t][2]; y <= afterBounds[t][3]; ++y)
                    for (int64_t x = afterBounds[t][0]; x <= afterBounds[t][1]; ++x) {
                        const auto found = afterCells.find(shellPackCell(x, y, z));
                        if (afterCells.end() == found)
                            continue;
                        for (const uint32_t other : found->second) {
                            if (other <= t)
                                continue;
                            candidates.push_back(other);
                        }
                    }
            std::sort(candidates.begin(), candidates.end());
            candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
            for (const uint32_t other : candidates) {
                if (0 == pairBudgetAfter)
                    break;
                --pairBudgetAfter;
                const ShellSiTriangle& second = afterTriangles[other];
                if (first.face == second.face)
                    continue;
                if (shellSharesVertex(first.v, second.v))
                    continue;
                if (!shellBoxesOverlap(first.lo, first.hi, second.lo, second.hi))
                    continue;
                if (!geom_detail::trianglesProperlyIntersect(vertices[first.v[0]], vertices[first.v[1]], vertices[first.v[2]],
                        vertices[second.v[0]], vertices[second.v[1]], vertices[second.v[2]]))
                    continue;
                hitAfter[first.face] = 1;
                hitAfter[second.face] = 1;
            }
        }
        const size_t facesAfter = static_cast<size_t>(std::count(hitAfter.begin(), hitAfter.end(), 1));
        if (facesAfter >= facesBefore) {
            // The move did not buy a single face: put the geometry back and stop.
            vertices = std::move(saved);
            break;
        }
        movedVertices = movedThisRound;
    }
    return movedVertices;
}

void AutoRemesher::runPostProcessAndMetrics()
{
    m_impl->result.symmetryStats = SymmetryStats();
    m_impl->result.symmetryCheck = SymmetryCheck();
    m_impl->result.symmetrySnapStats = SymmetrySnapStats();
    if (m_impl->postConfig.symmetryAxis >= 1 && m_impl->postConfig.symmetryAxis <= 3) {
        Vector3 extentMinimum;
        Vector3 extentMaximum;
        if (!m_impl->result.remeshedVertices.empty()) {
            extentMinimum = m_impl->result.remeshedVertices[0];
            extentMaximum = extentMinimum;
            for (const auto& vertex : m_impl->result.remeshedVertices) {
                for (int i = 0; i < 3; ++i) {
                    extentMinimum[i] = std::min(extentMinimum[i], vertex[i]);
                    extentMaximum[i] = std::max(extentMaximum[i], vertex[i]);
                }
            }
        }
        const double diagonal = (extentMaximum - extentMinimum).length();
        const double tolerance = std::max(1e-12,
            m_impl->postConfig.symmetryTolerance * (diagonal > 0.0 ? diagonal : 1.0));
        m_impl->result.symmetryCheck = evaluateSymmetry(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
            m_impl->postConfig.symmetryAxis, m_impl->postConfig.symmetryPlane.value_or(0.0), !m_impl->postConfig.symmetryPlane.has_value(), tolerance);
        if (1 == m_impl->postConfig.symmetryMode) {
            m_impl->result.symmetryStats.axis = m_impl->postConfig.symmetryAxis;
            m_impl->result.symmetryStats.plane = m_impl->result.symmetryCheck.plane;
            m_impl->result.symmetryStats.tolerance = tolerance;
            m_impl->result.symmetryStats.verticesBefore = m_impl->result.remeshedVertices.size();
            m_impl->result.symmetryStats.verticesAfter = m_impl->result.remeshedVertices.size();
        } else if (2 == m_impl->postConfig.symmetryMode) {
            const double plane = m_impl->postConfig.symmetryPlane.value_or(m_impl->result.symmetryCheck.plane);
            m_impl->result.symmetrySnapStats = snapToPlane(&m_impl->result.remeshedVertices, m_impl->postConfig.symmetryAxis, plane, tolerance);
            m_impl->result.symmetryStats.axis = m_impl->postConfig.symmetryAxis;
            m_impl->result.symmetryStats.plane = plane;
            m_impl->result.symmetryStats.tolerance = tolerance;
            m_impl->result.symmetryStats.verticesBefore = m_impl->result.remeshedVertices.size();
            m_impl->result.symmetryStats.verticesAfter = m_impl->result.remeshedVertices.size();
            m_impl->result.symmetryStats.seamVertices = m_impl->result.symmetrySnapStats.snappedVertices;
        } else if (3 == m_impl->postConfig.symmetryMode) {
            const double plane = m_impl->postConfig.symmetryPlane.value_or(m_impl->result.symmetryCheck.plane);
            m_impl->result.symmetrySnapStats = softSnapSymmetry(&m_impl->result.remeshedVertices, m_impl->postConfig.symmetryAxis, plane, tolerance);
            m_impl->result.symmetryStats.axis = m_impl->postConfig.symmetryAxis;
            m_impl->result.symmetryStats.plane = plane;
            m_impl->result.symmetryStats.tolerance = tolerance;
            m_impl->result.symmetryStats.verticesBefore = m_impl->result.remeshedVertices.size();
            m_impl->result.symmetryStats.verticesAfter = m_impl->result.remeshedVertices.size();
            m_impl->result.symmetryStats.seamVertices = m_impl->result.symmetrySnapStats.snappedVertices;
            m_impl->result.symmetryCheck = evaluateSymmetry(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
                m_impl->postConfig.symmetryAxis, plane, false, tolerance);
        } else if (4 == m_impl->postConfig.symmetryMode) {
            double mirrorPlane = m_impl->runtime.preMirrorApplied ? m_impl->runtime.preMirrorPlane : m_impl->postConfig.symmetryPlane.value_or(0.0);
            if (!m_impl->runtime.preMirrorApplied && !m_impl->postConfig.symmetryPlane.has_value()) {
                const SymmetryCheck inputPlane = evaluateSymmetry(m_impl->input.vertices, m_impl->input.triangles, m_impl->postConfig.symmetryAxis, 0.0, true, tolerance);
                if (inputPlane.consideredVertices > 0 && inputPlane.planeEstimated) {
                    const SymmetryCheck aboutPlane = evaluateSymmetry(m_impl->input.vertices, m_impl->input.triangles, m_impl->postConfig.symmetryAxis, inputPlane.plane, false, tolerance);
                    if (aboutPlane.matchPct >= 80.0) {
                        mirrorPlane = inputPlane.plane;
                        if (std::fabs(mirrorPlane) <= 1e-12 * std::max(1.0, diagonal))
                            mirrorPlane = 0.0;
                    }
                }
            }
            if (m_impl->runtime.preMirrorApplied) {
                snapHalfBoundaryToPlane(&m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
                    m_impl->postConfig.symmetryAxis, mirrorPlane, tolerance, m_impl->postConfig.symmetryKeepPositive);
            }
            const bool haveFaceMaterials = !m_impl->result.remeshedFaceMaterialIds.empty()
                && m_impl->result.remeshedFaceMaterialIds.size() == m_impl->result.remeshedQuads.size();
            SymmetryResult mirrored = mirrorHalf(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
                m_impl->result.remeshedFaceUvs, m_impl->result.remeshedVertexUvs,
                m_impl->postConfig.symmetryAxis, mirrorPlane, m_impl->postConfig.symmetryTolerance, m_impl->postConfig.symmetryKeepPositive,
                haveFaceMaterials ? &m_impl->result.remeshedFaceMaterialIds : nullptr);
            m_impl->result.symmetryStats = mirrored.stats;
            m_impl->result.remeshedVertices = std::move(mirrored.vertices);
            m_impl->result.remeshedQuads = std::move(mirrored.faces);
            m_impl->result.remeshedFaceUvs = std::move(mirrored.faceUvs);
            m_impl->result.remeshedVertexUvs = std::move(mirrored.vertexUvs);
            if (!mirrored.faceMaterials.empty()) {
                m_impl->result.remeshedFaceMaterialIds = std::move(mirrored.faceMaterials);
            } else if (!m_impl->result.remeshedFaceMaterialIds.empty()
                && m_impl->result.remeshedFaceMaterialIds.size() != m_impl->result.remeshedQuads.size()) {
                m_impl->result.diagnostics.materialFacesDropped = m_impl->result.remeshedFaceMaterialIds.size();
                m_impl->result.remeshedFaceMaterialIds.clear();
            }
            m_impl->result.symmetryCheck = evaluateSymmetry(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
                m_impl->postConfig.symmetryAxis, mirrorPlane, false, tolerance);
            packRemeshedUvs();
        } else {
            // Mirror at a plane the run measured, not at 0: the output quad mesh is an
            // uneven sampling whose median sits 0.1 off the plane on a symmetric sphere,
            // so the plane comes from the input when the input is symmetric about it.
            double mirrorPlane = m_impl->postConfig.symmetryPlane.value_or(0.0);
            if (!m_impl->postConfig.symmetryPlane.has_value()) {
                const SymmetryCheck inputPlane = evaluateSymmetry(m_impl->input.vertices, m_impl->input.triangles, m_impl->postConfig.symmetryAxis, 0.0, true, tolerance);
                if (inputPlane.consideredVertices > 0 && inputPlane.planeEstimated) {
                    const SymmetryCheck aboutPlane = evaluateSymmetry(m_impl->input.vertices, m_impl->input.triangles, m_impl->postConfig.symmetryAxis, inputPlane.plane, false, tolerance);
                    if (aboutPlane.matchPct >= 80.0) {
                        mirrorPlane = inputPlane.plane;
                        if (std::fabs(mirrorPlane) <= 1e-12 * std::max(1.0, diagonal))
                            mirrorPlane = 0.0;
                    }
                }
            }
            // The mirror is 1:1 per source face, so the material ids can be carried
            // through instead of being dropped: pass them in and take them back.  The
            // fallback below still exists for the case the mirror cannot honour (an
            // array that does not line up with the faces), and it counts what it lost.
            const bool haveFaceMaterials = !m_impl->result.remeshedFaceMaterialIds.empty()
                && m_impl->result.remeshedFaceMaterialIds.size() == m_impl->result.remeshedQuads.size();
            SymmetryResult mirrored = mirrorHalf(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
                m_impl->result.remeshedFaceUvs, m_impl->result.remeshedVertexUvs,
                m_impl->postConfig.symmetryAxis, mirrorPlane, m_impl->postConfig.symmetryTolerance, m_impl->postConfig.symmetryKeepPositive,
                haveFaceMaterials ? &m_impl->result.remeshedFaceMaterialIds : nullptr);
            m_impl->result.symmetryStats = mirrored.stats;
            m_impl->result.remeshedVertices = std::move(mirrored.vertices);
            m_impl->result.remeshedQuads = std::move(mirrored.faces);
            m_impl->result.remeshedFaceUvs = std::move(mirrored.faceUvs);
            m_impl->result.remeshedVertexUvs = std::move(mirrored.vertexUvs);
            if (!mirrored.faceMaterials.empty()) {
                m_impl->result.remeshedFaceMaterialIds = std::move(mirrored.faceMaterials);
            } else if (!m_impl->result.remeshedFaceMaterialIds.empty()
                && m_impl->result.remeshedFaceMaterialIds.size() != m_impl->result.remeshedQuads.size()) {
                // The ids could not be carried (the array did not line up with the
                // faces).  Dropping them is right - the writer skips a channel whose
                // size does not match, so a stale array is a silent loss - but it is
                // counted and reported now.
                m_impl->result.diagnostics.materialFacesDropped = m_impl->result.remeshedFaceMaterialIds.size();
                m_impl->result.remeshedFaceMaterialIds.clear();
            }
            packRemeshedUvs();
        }
    }

    m_impl->result.twistRelaxMoved = 0;
    if (m_impl->postConfig.twistRelaxIterations > 0) {
        auto& outVerts = m_impl->result.remeshedVertices;
        const auto& outQuads = m_impl->result.remeshedQuads;
        const bool canReproject = !m_impl->input.vertices.empty() && !m_impl->input.triangles.empty()
            && !outVerts.empty() && !outQuads.empty();
        if (!canReproject) {
            m_impl->result.twistRelaxMoved = relaxTwist(outVerts, outQuads,
                m_impl->postConfig.twistRelaxIterations, m_impl->postConfig.twistRelaxFraction);
        } else {
            std::vector<std::vector<size_t>> vertexFaces(outVerts.size());
            for (size_t f = 0; f < outQuads.size(); ++f) {
                for (const size_t vi : outQuads[f]) {
                    if (vi < vertexFaces.size())
                        vertexFaces[vi].push_back(f);
                }
            }
            auto quadMinSj = [](const std::vector<Vector3>& verts, const std::vector<size_t>& face) -> double {
                if (4 != face.size())
                    return 1.0;
                const Vector3 fn = (Vector3::crossProduct(verts[face[1]] - verts[face[0]], verts[face[2]] - verts[face[0]])
                    + Vector3::crossProduct(verts[face[2]] - verts[face[0]], verts[face[3]] - verts[face[0]]))
                                       .normalized();
                if (fn.isZero())
                    return 0.0;
                double minSj = std::numeric_limits<double>::max();
                for (size_t k = 0; k < 4; ++k) {
                    const Vector3 e1 = verts[face[(k + 1) % 4]] - verts[face[k]];
                    const Vector3 e2 = verts[face[(k + 3) % 4]] - verts[face[k]];
                    const double len12 = e1.length() * e2.length();
                    if (!(len12 > 1e-24))
                        return 0.0;
                    minSj = std::min(minSj, Vector3::dotProduct(Vector3::crossProduct(e1, e2), fn) / len12);
                }
                return minSj;
            };
            auto vertexNormalAt = [&](const std::vector<Vector3>& verts, size_t v) -> Vector3 {
                Vector3 n;
                for (const size_t f : vertexFaces[v]) {
                    const auto& face = outQuads[f];
                    for (size_t i = 1; i + 1 < face.size(); ++i)
                        n += Vector3::crossProduct(verts[face[i]] - verts[face[0]], verts[face[i + 1]] - verts[face[0]]);
                }
                return n.normalized();
            };

            for (int pass = 0; pass < m_impl->postConfig.twistRelaxIterations; ++pass) {
                const std::vector<Vector3> prevVerts = outVerts;
                const size_t moved = relaxTwist(outVerts, outQuads, 1, m_impl->postConfig.twistRelaxFraction);
                if (0 == moved)
                    break;

                std::vector<size_t> movedIds;
                std::vector<Vector3> movedPts;
                std::vector<Vector3> movedNormals;
                movedIds.reserve(moved);
                movedPts.reserve(moved);
                movedNormals.reserve(moved);
                for (size_t v = 0; v < outVerts.size(); ++v) {
                    if ((outVerts[v] - prevVerts[v]).lengthSquared() > 1e-24) {
                        movedIds.push_back(v);
                        movedPts.push_back(outVerts[v]);
                        movedNormals.push_back(vertexNormalAt(prevVerts, v));
                    }
                }
                if (movedIds.empty())
                    break;

                std::vector<Vector3> projPts;
                std::vector<Vector3> projNormals;
                if (projectToSurface(movedPts, m_impl->input.vertices, m_impl->input.triangles,
                        &projPts, nullptr, &projNormals)) {
                    for (size_t k = 0; k < movedIds.size(); ++k) {
                        const size_t v = movedIds[k];
                        const bool normOk = movedNormals[k].isZero()
                            || (!projNormals[k].isZero() && Vector3::dotProduct(projNormals[k], movedNormals[k]) >= 0.5);
                        if (!normOk)
                            continue;
                        const Vector3 relaxedPos = outVerts[v];
                        outVerts[v] = projPts[k];
                        bool sjOk = true;
                        for (const size_t f : vertexFaces[v]) {
                            const double prevSj = quadMinSj(prevVerts, outQuads[f]);
                            const double newSj = quadMinSj(outVerts, outQuads[f]);
                            if ((prevSj > 0.0 && newSj <= 0.0) || (prevSj <= 0.0 && newSj < prevSj)) {
                                sjOk = false;
                                break;
                            }
                        }
                        if (!sjOk)
                            outVerts[v] = relaxedPos;
                    }
                }
                m_impl->result.twistRelaxMoved = moved;
            }
        }
    }

    // #106: the limit fit is the last geometry move before the measurement block.
    // It runs after mirror/snap/twist because those decide where the cage is at all,
    // and before the skin transfer and the deviation block because both describe the
    // mesh that is actually written: a weight mapped from a pre-fit position, or a
    // deviation measured on it, would be a number about a mesh nobody receives.
    m_impl->result.subdLimitFitStats = SubdLimitFitStats();
    if (m_impl->postConfig.subdLimitFit) {
        SubdLimitFitOptions options;
        options.iterations = m_impl->postConfig.subdLimitFitIterations;
        options.damping = m_impl->postConfig.subdLimitFitDamping;
        // The run's own --sharp-edge threshold (60 by default), not the 35-degree
        // flow threshold: on a coarse cage most neighbour pairs already differ by
        // 35 degrees, so pinning at that number would leave two thirds of the ring
        // immobile (measured: 234 of 337 vertices on a 279-quad sphere) and the fit
        // would have nothing left to correct.
        options.featureDegrees = m_impl->coreConfig.sharpEdgeDegrees;
        SubdLimitFitReport outcome;
        if (fitSubdLimitSurface(&m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
                m_impl->input.vertices, m_impl->input.triangles, options, &outcome)) {
            // The fit lives in geom, whose headers a public header may not pull in;
            // the report type is mirrored here field for field.  Any new field must
            // be copied below or the report silently loses it.
            SubdLimitFitStats& stats = m_impl->result.subdLimitFitStats;
            stats.applied = outcome.applied;
            stats.vertices = outcome.vertices;
            stats.movedVertices = outcome.movedVertices;
            stats.pinnedVertices = outcome.pinnedVertices;
            stats.boundaryEdges = outcome.boundaryEdges;
            stats.creaseEdges = outcome.creaseEdges;
            stats.nonManifoldEdges = outcome.nonManifoldEdges;
            stats.skippedProjections = outcome.skippedProjections;
            stats.clampedVertices = outcome.clampedVertices;
            stats.iterations = outcome.iterations;
            stats.damping = outcome.damping;
            stats.featureDegrees = outcome.featureDegrees;
            stats.diagonal = outcome.diagonal;
            stats.maxDisplacement = outcome.maxDisplacement;
            stats.meanDisplacement = outcome.meanDisplacement;
            stats.beforeSubdivision.samples = outcome.beforeSubdivision.samples;
            stats.beforeSubdivision.mean = outcome.beforeSubdivision.mean;
            stats.beforeSubdivision.rms = outcome.beforeSubdivision.rms;
            stats.beforeSubdivision.p95 = outcome.beforeSubdivision.p95;
            stats.beforeSubdivision.max = outcome.beforeSubdivision.max;
            stats.afterSubdivision.samples = outcome.afterSubdivision.samples;
            stats.afterSubdivision.mean = outcome.afterSubdivision.mean;
            stats.afterSubdivision.rms = outcome.afterSubdivision.rms;
            stats.afterSubdivision.p95 = outcome.afterSubdivision.p95;
            stats.afterSubdivision.max = outcome.afterSubdivision.max;
        }
    }

    // Skin transfer runs after every topology move (mirror, snap, twist) so the
    // weights describe the mesh that is actually written.
    if (m_impl->postConfig.transferSkinning && m_impl->input.skinningData.valid(m_impl->input.vertices.size())) {
        applySkinTransfer();
    } else {
        m_impl->result.remeshedVertexJoints.clear();
        m_impl->result.remeshedVertexWeights.clear();
        m_impl->result.remeshedVertexJoints2.clear();
        m_impl->result.remeshedVertexWeights2.clear();
        m_impl->result.skinTransferStats = SkinTransferStats();
    }

    // Two shells the caller never merged leave the extractor's quads crossing each
    // other at the contact.  Separate them before anything measures the result, so
    // the report, the deviation and the written file all describe the same mesh.
    {
        const size_t separatedVertices = separateCrossingShells();
        if (separatedVertices > 0)
            Log::write(Log::Debug, "Separated crossing shells: " + std::to_string(separatedVertices) + " vertex/vertices moved");
    }

    m_impl->result.deviation = DeviationStats();
    if (m_impl->postConfig.measureDeviation)
        m_impl->result.deviation = measureSurfaceDeviation(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
            m_impl->input.vertices, m_impl->input.triangles);

    m_impl->result.outputStats = analyzeTopology(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads);
    m_impl->result.patchStats.remainingShells = m_impl->result.outputStats.components;
    m_impl->result.patchStats.reason.clear();
    if (m_impl->result.patchStats.remainingShells > 2 && m_impl->coreConfig.weldPatches) {
        m_impl->result.patchStats.reason = (m_impl->result.holeStats.ignored > 0) ? "open_holes" : "gap_exceeds_tolerance";
    } else if (m_impl->result.patchStats.remainingShells > 2 && !m_impl->coreConfig.weldPatches) {
        m_impl->result.patchStats.reason = "no_weld_requested";
    }

    {
        Vector3 extentMinimum;
        Vector3 extentMaximum;
        if (!m_impl->result.remeshedVertices.empty()) {
            extentMinimum = m_impl->result.remeshedVertices[0];
            extentMaximum = extentMinimum;
            for (const auto& vertex : m_impl->result.remeshedVertices) {
                for (int i = 0; i < 3; ++i) {
                    extentMinimum[i] = std::min(extentMinimum[i], vertex[i]);
                    extentMaximum[i] = std::max(extentMaximum[i], vertex[i]);
                }
            }
        }
        m_impl->result.qualityStats = collectQuality(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
            (extentMaximum - extentMinimum).length());
    }

    m_impl->result.morphStats = collectMorph(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
        m_impl->coreConfig.targetTriangleCount / 2);
    if (m_impl->postConfig.measureFlow)
        m_impl->result.flowStats = collectFlow(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads, m_impl->input.vertices, m_impl->input.triangles,
            m_impl->postConfig.featureDegrees);
    else
        m_impl->result.flowStats = collectFlow(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
            std::vector<Vector3>(), std::vector<std::vector<size_t>>(), m_impl->postConfig.featureDegrees);
    m_impl->result.morphStats.poleOnFeaturePct = m_impl->result.flowStats.poleOnFeaturePct;
    m_impl->result.morphStats.havePoleOnFeature = m_impl->result.flowStats.haveCrease && m_impl->result.flowStats.poleCount > 0;

    m_impl->result.remeshedFaceGroupIds.clear();
    if (!m_impl->input.faceGroupIds.empty()
        && m_impl->input.faceGroupIds.size() == m_impl->input.triangles.size()
        && !m_impl->result.remeshedQuads.empty()) {
        bool hasAnyGroup = false;
        for (const int gid : m_impl->input.faceGroupIds) {
            if (gid >= 0) {
                hasAnyGroup = true;
                break;
            }
        }
        if (hasAnyGroup) {
            m_impl->result.remeshedFaceGroupIds = detail::mapFaceGroupsToQuads(
                m_impl->input.vertices, m_impl->input.triangles, m_impl->input.faceGroupIds,
                m_impl->result.remeshedVertices, m_impl->result.remeshedQuads);
        }
    }

    // The block above is destructive and reads a dozen settings.  Remember which
    // settings and input it ran with, so finalizePostProcess() can tell "nothing
    // changed, this is already done" from "the caller reconfigured me or changed
    // an input the block reads, apply again".
    m_impl->runtime.postProcessApplied = true;
    m_impl->runtime.postProcessAppliedFingerprint = postProcessFingerprint();
    m_impl->runtime.postProcessAppliedInputFingerprint = postProcessInputFingerprint();
}

bool AutoRemesher::finalizePostProcess()
{
    if (m_impl->result.remeshedVertices.empty() || m_impl->result.remeshedQuads.empty())
        return false;

    // Idempotent: the post-process (mirror, snap, twist relax, UV packing,
    // metrics) has already been applied with these exact settings, so applying it
    // again would mirror an already mirrored mesh and re-pack packed UVs.  The
    // auto-select path relies on the opposite case: it reconfigures the winner
    // (symmetry off during the search) and finalizes, which changes the
    // fingerprint and does run the block.
    if (m_impl->runtime.postProcessApplied
        && m_impl->runtime.postProcessAppliedFingerprint == postProcessFingerprint()
        && m_impl->runtime.postProcessAppliedInputFingerprint == postProcessInputFingerprint())
        return true;

    if (m_impl->postConfig.exportUvs && m_impl->result.remeshedFaceUvs.empty()) {
        std::vector<Vector2> decoupledVertexUvs;
        m_impl->result.remeshedFaceCharts.clear();
        if (unwrapAppearanceUvs(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads, m_impl->coreConfig.sharpEdgeDegrees,
                &m_impl->result.remeshedFaceUvs, &decoupledVertexUvs,
                m_impl->result.remeshedFaceMaterialIds.size() == m_impl->result.remeshedQuads.size() ? &m_impl->result.remeshedFaceMaterialIds : nullptr,
                &m_impl->result.remeshedFaceCharts, m_impl->postConfig.uvRelaxIterations)
            && m_impl->result.remeshedFaceUvs.size() == m_impl->result.remeshedQuads.size()) {
            if (m_impl->postConfig.uvPacking && decoupledVertexUvs.size() == m_impl->result.remeshedVertices.size())
                m_impl->result.remeshedVertexUvs = std::move(decoupledVertexUvs);
            bool haveUv = false;
            double minU = 0.0, maxU = 0.0, minV = 0.0, maxV = 0.0;
            const auto consider = [&](const Vector2& uv) {
                minU = haveUv ? std::min(minU, uv.x()) : uv.x();
                maxU = haveUv ? std::max(maxU, uv.x()) : uv.x();
                minV = haveUv ? std::min(minV, uv.y()) : uv.y();
                maxV = haveUv ? std::max(maxV, uv.y()) : uv.y();
                haveUv = true;
            };
            for (const auto& uv : m_impl->result.remeshedVertexUvs)
                consider(uv);
            for (const auto& fUvs : m_impl->result.remeshedFaceUvs)
                for (const auto& uv : fUvs)
                    consider(uv);
            const double extent = haveUv ? std::max(maxU - minU, maxV - minV) : 0.0;
            if (extent > 0.0) {
                for (auto& uv : m_impl->result.remeshedVertexUvs) {
                    uv.setX((uv.x() - minU) / extent);
                    uv.setY((uv.y() - minV) / extent);
                }
                for (auto& fUvs : m_impl->result.remeshedFaceUvs) {
                    for (auto& uv : fUvs) {
                        uv.setX((uv.x() - minU) / extent);
                        uv.setY((uv.y() - minV) / extent);
                    }
                }
            }
        }
    }

    packRemeshedUvs();
    runPostProcessAndMetrics();
    refreshBudgetSummary();
    return true;
}

} // namespace AutoRemesher
