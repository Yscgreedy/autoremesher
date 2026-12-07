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

// The last passes of extract(): drop isolated faces, weld the patches, remove
// whatever still makes an edge shared by three faces, validate the result, and
// clamp the faces whose longest side is out of proportion.  Everything
// downstream - statistics, the OBJ writer, the caller's own measurement - sees
// the mesh this unit leaves behind.

#include <AutoRemesher/MeshSeparator>
#include <AutoRemesher/PositionKey>
#include <algorithm>
#include <cmath>
#include <core/base/logging.h>
#include <core/extract/quadcreasesmoother.h>
#include <core/extract/quadextractor.h>
#include <core/extract/quadextractor_internal.h>
#include <functional>
#include <limits>
#include <map>
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/parallel_sort.h>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
namespace AutoRemesher {

bool QuadExtractor::removeIsolatedFaces()
{
    std::vector<std::vector<std::vector<size_t>>> quadsIslands;
    MeshSeparator::splitToIslands(m_remeshedPolygons, quadsIslands);
    if (quadsIslands.empty())
        return false;
    if (m_options.islandAreaFraction <= 0.0) {
        m_remeshedPolygons = *std::max_element(quadsIslands.begin(), quadsIslands.end(), [&](const std::vector<std::vector<size_t>>& first, const std::vector<std::vector<size_t>>& second) {
            return first.size() < second.size();
        });
        m_extractionStats.patchesKept = 1;
        m_extractionStats.patchesDropped = quadsIslands.size() - 1;
        return true;
    }
    const auto patchArea = [this](const std::vector<std::vector<size_t>>& patch) {
        double area = 0.0;
        for (const auto& face : patch)
            for (size_t i = 2; i < face.size(); ++i)
                area += Vector3::area(m_remeshedVertices[face[0]],
                    m_remeshedVertices[face[i - 1]], m_remeshedVertices[face[i]]);
        return area;
    };
    std::vector<double> areas(quadsIslands.size());
    double totalArea = 0.0;
    for (size_t i = 0; i < quadsIslands.size(); ++i) {
        areas[i] = patchArea(quadsIslands[i]);
        totalArea += areas[i];
    }
    if (!(totalArea > 0.0))
        return false;
    std::vector<std::vector<size_t>> kept;
    size_t keptPatches = 0;
    for (size_t i = 0; i < quadsIslands.size(); ++i) {
        if (areas[i] < m_options.islandAreaFraction * totalArea)
            continue;
        ++keptPatches;
        for (const auto& face : quadsIslands[i])
            kept.push_back(face);
    }
    if (kept.empty())
        return false;
    m_remeshedPolygons = std::move(kept);
    m_extractionStats.patchesKept = keptPatches;
    m_extractionStats.patchesDropped = quadsIslands.size() - keptPatches;
    return true;
}

size_t QuadExtractor::weldKeptPatches()
{
    // Patches of one island share their parameterization, so coincident boundary
    // vertices land on the same quantised position.  Re-index through a hash of
    // that key, then drop whatever the weld collapsed or duplicated: without
    // this, keeping the extra patches shows up as edges shared by three faces.
    std::unordered_map<PositionKey, size_t, PositionKeyHash> canonical;
    canonical.reserve(m_remeshedVertices.size() * 2);
    std::vector<Vector3> weldedVertices;
    weldedVertices.reserve(m_remeshedVertices.size());
    std::vector<Vector2> weldedUvs;
    const bool uvsInStep = m_remeshedVertexUvs.size() == m_remeshedVertices.size();
    if (uvsInStep)
        weldedUvs.reserve(m_remeshedVertices.size());
    std::vector<size_t> remap(m_remeshedVertices.size(), 0);
    for (size_t i = 0; i < m_remeshedVertices.size(); ++i) {
        const PositionKey key(m_remeshedVertices[i]);
        auto found = canonical.find(key);
        if (found != canonical.end()) {
            remap[i] = found->second;
            // Two coincident vertices can come from different patches with
            // different uvs.  The remap table this replaces wrote every duplicate
            // onto the survivor in index order, so the last one won; the same rule
            // is kept here, because turning this into a refactor that also changes
            // which seam survives would be a different change.
            if (uvsInStep)
                weldedUvs[found->second] = m_remeshedVertexUvs[i];
            continue;
        }
        const size_t index = weldedVertices.size();
        weldedVertices.push_back(m_remeshedVertices[i]);
        if (uvsInStep)
            weldedUvs.push_back(m_remeshedVertexUvs[i]);
        canonical.emplace(key, index);
        remap[i] = index;
    }
    std::vector<std::vector<size_t>> weldedFaces;
    weldedFaces.reserve(m_remeshedPolygons.size());
    std::set<std::vector<size_t>> seen;
    for (const auto& face : m_remeshedPolygons) {
        std::vector<size_t> mapped;
        mapped.reserve(face.size());
        for (const size_t vertex : face)
            mapped.push_back(remap[vertex]);
        std::vector<size_t> sorted(mapped);
        std::sort(sorted.begin(), sorted.end());
        if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end())
            continue; // the weld collapsed this face
        if (!seen.insert(sorted).second)
            continue; // the other patch already contributed this face
        weldedFaces.push_back(std::move(mapped));
    }
    // The weld keeps the vertex that already owned the quantised position, so the
    // uv collected above is the surviving one; remap still rebases the faces.
    if (uvsInStep)
        replaceRemeshedVertices(std::move(weldedVertices), std::move(weldedUvs));
    else
        replaceRemeshedVertices(std::move(weldedVertices));
    m_remeshedPolygons = std::move(weldedFaces);
    return m_remeshedPolygons.size();
}

bool QuadExtractor::removeNonManifoldFaces()
{
    const size_t vertexCount = m_remeshedVertices.size();
    // Packed directed edges: a parallel sort plus a binary search for the reverse
    // edge replaces the red-black map this pass used to build for every call.  The
    // map form is kept for the (unrealistic) >4G vertex case the 32-bit pack
    // cannot represent.
    std::vector<uint32_t> openBoundaryCount;
    if (vertexCount <= 0xffffffffull) {
        size_t edgeCount = 0;
        for (const auto& face : m_remeshedPolygons)
            edgeCount += face.size();
        std::vector<uint64_t> directedEdges;
        directedEdges.reserve(edgeCount);
        for (const auto& face : m_remeshedPolygons) {
            for (size_t i = 0; i < face.size(); ++i) {
                const size_t from = face[i];
                const size_t to = face[(i + 1) % face.size()];
                directedEdges.push_back((static_cast<uint64_t>(from) << 32) | static_cast<uint64_t>(to));
            }
        }
        tbb::parallel_sort(directedEdges.begin(), directedEdges.end());
        openBoundaryCount.assign(vertexCount, 0);
        for (size_t index = 0; index < directedEdges.size();) {
            size_t end = index + 1;
            while (end < directedEdges.size() && directedEdges[end] == directedEdges[index])
                ++end;
            const uint64_t key = directedEdges[index];
            const uint64_t reverse = (key << 32) | (key >> 32);
            if (!std::binary_search(directedEdges.begin(), directedEdges.end(), reverse)) {
                const size_t from = static_cast<size_t>(key >> 32);
                const size_t to = static_cast<size_t>(key & 0xffffffffu);
                ++openBoundaryCount[from];
                ++openBoundaryCount[to];
            }
            index = end;
        }
    } else {
        std::map<std::pair<size_t, size_t>, size_t> edgeToFaceMap;
        MeshSeparator::buildEdgeToFaceMap(m_remeshedPolygons, edgeToFaceMap);
        std::unordered_map<size_t, size_t> boundaryCountMap;
        for (const auto& [edgeKey, faceIndex] : edgeToFaceMap) {
            (void)faceIndex;
            if (edgeToFaceMap.contains({ edgeKey.second, edgeKey.first }))
                continue;
            ++boundaryCountMap[edgeKey.first];
            ++boundaryCountMap[edgeKey.second];
        }
        openBoundaryCount.assign(vertexCount, 0);
        for (const auto& [vertex, boundaryCount] : boundaryCountMap)
            openBoundaryCount[vertex] = static_cast<uint32_t>(boundaryCount);
    }

    std::vector<uint8_t> keep(m_remeshedPolygons.size(), 1);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, keep.size()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t faceIndex = range.begin(); faceIndex != range.end(); ++faceIndex) {
                for (const size_t vertex : m_remeshedPolygons[faceIndex]) {
                    if (vertex < openBoundaryCount.size() && openBoundaryCount[vertex] > 2) {
                        keep[faceIndex] = 0;
                        break;
                    }
                }
            }
        });

    bool changed = false;
    std::vector<std::vector<size_t>> manifoldFaces;
    manifoldFaces.reserve(m_remeshedPolygons.size());
    for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
        if (!keep[faceIndex]) {
            changed = true;
            continue;
        }
        manifoldFaces.push_back(std::move(m_remeshedPolygons[faceIndex]));
    }
    m_remeshedPolygons = std::move(manifoldFaces);
    return changed;
}

void QuadExtractor::validateRemeshedMesh()
{
    // Every pass above reconnects faces one defect at a time, and a merge can
    // land on a face that already exists: pairing a pentagon with a triangle
    // reads the same quad out of two neighbours, so the merged quad is appended
    // twice.  Nothing checked the result afterwards, and the duplicate is not
    // cosmetic - a face and its copy make every edge they share look shared by
    // three faces, which is what the report used to call "non-manifold output",
    // while those same edges are plain hole boundaries once the copy is gone.
    // Measured on the shoe case: 26 duplicated quads produced the 104
    // non-manifold edges in the JSON, and removing them left the 37 boundary
    // edges Blender reports for the same file.  Validate once, here, so the file
    // that is written and the file that is described are the same mesh.
    if (m_remeshedVertices.empty() || m_remeshedPolygons.empty())
        return;

    Vector3 minimum = m_remeshedVertices[0];
    Vector3 maximum = minimum;
    for (const auto& vertex : m_remeshedVertices) {
        for (int i = 0; i < 3; ++i) {
            minimum[i] = std::min(minimum[i], vertex[i]);
            maximum[i] = std::max(maximum[i], vertex[i]);
        }
    }
    double diagonal = (maximum - minimum).length();
    if (!(diagonal > 0.0))
        diagonal = 1.0;
    // One part in ten million is far below any feature a quad mesh resolves and
    // far above the last-bit noise two intersection computations leave behind.
    const double weldDistance = 1e-7 * diagonal;
    const double minimumArea = 1e-14 * diagonal * diagonal;

    // Zero length edges poison every downstream number (the length percentiles
    // and the aspect ratios the caller measures), and they are cheap to remove:
    // weld the pair and let the face keep its other corners.
    std::vector<size_t> parent(m_remeshedVertices.size());
    for (size_t i = 0; i < parent.size(); ++i)
        parent[i] = i;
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
    for (const auto& face : m_remeshedPolygons) {
        const size_t count = face.size();
        for (size_t i = 0; i < count; ++i) {
            const size_t first = face[i];
            const size_t second = face[(i + 1) % count];
            if (first >= parent.size() || second >= parent.size())
                continue;
            if ((m_remeshedVertices[first] - m_remeshedVertices[second]).length() > weldDistance)
                continue;
            const size_t firstRoot = findRoot(first);
            const size_t secondRoot = findRoot(second);
            if (firstRoot == secondRoot)
                continue;
            parent[secondRoot] = firstRoot;
            ++m_extractionStats.weldedVertices;
        }
    }
    if (m_extractionStats.weldedVertices > 0) {
        for (auto& face : m_remeshedPolygons) {
            for (auto& index : face) {
                if (index < parent.size())
                    index = findRoot(index);
            }
        }
    }

    const auto faceArea = [this](const std::vector<size_t>& face) {
        if (face.size() < 3)
            return 0.0;
        for (const auto& index : face) {
            if (index >= m_remeshedVertices.size())
                return 0.0;
        }
        const Vector3& origin = m_remeshedVertices[face[0]];
        Vector3 sum;
        for (size_t i = 1; i + 1 < face.size(); ++i) {
            sum = sum + Vector3::crossProduct(m_remeshedVertices[face[i]] - origin, m_remeshedVertices[face[i + 1]] - origin);
        }
        return 0.5 * sum.length();
    };

    // A face set is what a caller duplicates by accident, so the de-duplication
    // key is the sorted vertex list: it catches the plain repeat and the copy
    // written with the opposite winding, which is the shipping failure mode.
    std::vector<std::vector<size_t>> keptFaces;
    keptFaces.reserve(m_remeshedPolygons.size());
    std::set<std::vector<size_t>> uniqueFaces;
    std::vector<size_t> key;
    for (auto& face : m_remeshedPolygons) {
        if (face.size() < 3) {
            ++m_extractionStats.degenerateFacesRemoved;
            continue;
        }
        bool usable = true;
        key.assign(face.begin(), face.end());
        std::sort(key.begin(), key.end());
        for (size_t i = 1; i < key.size(); ++i) {
            if (key[i] == key[i - 1]) {
                usable = false;
                break;
            }
        }
        if (!usable || key.back() >= m_remeshedVertices.size()) {
            ++m_extractionStats.degenerateFacesRemoved;
            continue;
        }
        if (faceArea(face) <= minimumArea) {
            ++m_extractionStats.degenerateFacesRemoved;
            continue;
        }
        if (!uniqueFaces.insert(key).second) {
            ++m_extractionStats.duplicateFacesRemoved;
            continue;
        }
        keptFaces.push_back(std::move(face));
    }
    // Always take the kept list, not only when the count changed: the kept faces
    // were *moved* out of m_remeshedPolygons above, so skipping the assignment
    // leaves the vector full of moved-from (empty) polygons.  On the shoe case
    // something is always dropped, which is exactly why the conditional version
    // passed there and emptied every face of a clean mesh.
    const bool facesChanged = keptFaces.size() != m_remeshedPolygons.size();
    m_remeshedPolygons = std::move(keptFaces);

    // Counting faces per undirected edge needs its own map: buildEdgeToFaceMap
    // stores one face index per directed edge, which answers a different
    // question.
    std::map<std::pair<size_t, size_t>, size_t> edgeUseCount;
    for (const auto& face : m_remeshedPolygons) {
        const size_t count = face.size();
        for (size_t i = 0; i < count; ++i) {
            const size_t first = face[i];
            const size_t second = face[(i + 1) % count];
            const auto edge = first < second ? std::make_pair(first, second)
                                             : std::make_pair(second, first);
            ++edgeUseCount[edge];
        }
    }
    size_t overSharedEdges = 0;
    for (const auto& [edgeKey, useCount] : edgeUseCount) {
        (void)edgeKey;
        if (useCount > 2)
            ++overSharedEdges;
    }
    // Anything left is not a duplication but a merge that overlapped a
    // neighbour, and no single-face rule can undo it: drop the faces around it.
    // Bounded, because removeNonManifoldFaces judges vertices, not edges, and
    // cannot be trusted to converge on its own.
    for (size_t pass = 0; pass < 3 && overSharedEdges > 0; ++pass) {
        const size_t before = m_remeshedPolygons.size();
        if (!removeNonManifoldFaces())
            break;
        removeIsolatedFaces();
        if (m_remeshedPolygons.size() >= before)
            break;
        m_extractionStats.nonManifoldFacesRemoved += before - m_remeshedPolygons.size();
        edgeUseCount.clear();
        for (const auto& face : m_remeshedPolygons) {
            const size_t count = face.size();
            for (size_t i = 0; i < count; ++i) {
                const size_t first = face[i];
                const size_t second = face[(i + 1) % count];
                const auto edge = first < second ? std::make_pair(first, second)
                                                 : std::make_pair(second, first);
                ++edgeUseCount[edge];
            }
        }
        overSharedEdges = 0;
        for (const auto& [edgeKey, useCount] : edgeUseCount) {
            (void)edgeKey;
            if (useCount > 2)
                ++overSharedEdges;
        }
    }

    if (facesChanged || m_extractionStats.weldedVertices > 0
        || m_extractionStats.nonManifoldFacesRemoved > 0) {
        std::set<size_t> usedVertices;
        for (const auto& face : m_remeshedPolygons) {
            for (const auto& index : face)
                usedVertices.insert(index);
        }
        if (usedVertices.size() < m_remeshedVertices.size()) {
            std::unordered_map<size_t, size_t> oldToNew;
            compactRemeshedVerticesAscending(usedVertices, &oldToNew);
            for (auto& face : m_remeshedPolygons) {
                for (auto& index : face) {
                    auto found = oldToNew.find(index);
                    if (oldToNew.end() != found)
                        index = found->second;
                }
            }
        }
        rebuildHalfEdges();
    }

    size_t openEdges = 0;
    size_t nonManifoldEdges = 0;
    for (const auto& [edgeKey, useCount] : edgeUseCount) {
        (void)edgeKey;
        if (1 == useCount)
            ++openEdges;
        else if (useCount > 2)
            ++nonManifoldEdges;
    }
    m_extractionStats.openEdges = openEdges;
    m_extractionStats.nonManifoldEdges = nonManifoldEdges;
    if (m_extractionStats.duplicateFacesRemoved > 0
        || m_extractionStats.degenerateFacesRemoved > 0
        || m_extractionStats.weldedVertices > 0) {
        Log::write(Log::Debug, "Validate: welded " + std::to_string(m_extractionStats.weldedVertices) + " vertex/vertices, removed " + std::to_string(m_extractionStats.degenerateFacesRemoved) + " degenerate and " + std::to_string(m_extractionStats.duplicateFacesRemoved) + " duplicate face(s)");
    }
}

// Vertices that sit on the same point but never share a face: the validate pass
// welds along face edges only, so a cleanup pass that copies a cross point instead
// of reusing it leaves a pair behind that it cannot see.  On a 6k budget that was
// 19 open edges in three boundary walks, with vertices 2e-5 apart and two of them
// on exactly the same position - and a loop that walks through the same vertex
// twice is a figure eight, which fillHoleGraded() cannot cap without folding.
size_t QuadExtractor::weldCoincidentVertices()
{
    if (m_remeshedVertices.size() < 2 || m_remeshedPolygons.empty())
        return 0;
    const double meanEdge = remeshedMeanEdgeLength();
    if (!(meanEdge > 0.0))
        return 0;
    // One hundredth of an output edge.  Far below the shortest feature a quad mesh
    // can resolve, far above the gap the passes leave between a copy and its
    // original (measured 2e-5 against a 4.8e-3 edge on the shoe).
    const double tolerance = 0.01 * meanEdge;
    if (!(tolerance > 0.0))
        return 0;

    // Only vertices on an open edge are candidates.  A merge anywhere else buys
    // nothing - the interior is already closed - and it is not free: two vertices
    // that each carry two faces can end up sharing three faces on one edge, which
    // is a non-manifold edge in exchange for a hole that was not there.
    std::map<std::pair<size_t, size_t>, size_t> edgeUse;
    for (const auto& face : m_remeshedPolygons) {
        const size_t count = face.size();
        for (size_t i = 0; i < count; ++i) {
            const size_t first = face[i];
            const size_t second = face[(i + 1) % count];
            if (first == second)
                continue;
            ++edgeUse[first < second ? std::make_pair(first, second) : std::make_pair(second, first)];
        }
    }
    std::vector<unsigned char> onOpenEdge(m_remeshedVertices.size(), 0);
    size_t openEdgeCount = 0;
    for (const auto& [edgeKey, useCount] : edgeUse) {
        if (useCount != 1)
            continue;
        ++openEdgeCount;
        onOpenEdge[edgeKey.first] = 1;
        onOpenEdge[edgeKey.second] = 1;
    }
    if (0 == openEdgeCount)
        return 0;

    // Which faces each vertex belongs to, so two vertices used by one face are
    // never merged: that would collapse the face into a degenerate one and open a
    // hole in exchange for the one being closed.
    std::vector<std::vector<size_t>> facesOfVertex(m_remeshedVertices.size());
    for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
        for (const size_t vertex : m_remeshedPolygons[faceIndex]) {
            if (vertex < facesOfVertex.size())
                facesOfVertex[vertex].push_back(faceIndex);
        }
    }
    const auto shareFace = [&facesOfVertex](size_t first, size_t second) {
        const auto& a = facesOfVertex[first];
        const auto& b = facesOfVertex[second];
        if (a.empty() || b.empty())
            return false;
        size_t i = 0;
        size_t j = 0;
        while (i < a.size() && j < b.size()) {
            if (a[i] == b[j])
                return true;
            if (a[i] < b[j])
                ++i;
            else
                ++j;
        }
        return false;
    };

    // A hash grid at the tolerance: every candidate pair is inside one cell or in
    // the 26 around it, so this stays linear in the vertex count.
    std::unordered_map<long long, std::vector<size_t>> grid;
    grid.reserve(m_remeshedVertices.size() * 2);
    const auto cellCoordinate = [tolerance](double value) {
        return (long long)std::floor(value / tolerance);
    };
    // A mixed hash, not a packed index: a collision only costs one extra distance
    // test, while a pack overflow would silently alias two far apart cells.
    const auto cellKey = [](long long x, long long y, long long z) {
        return (x * 73856093ll) ^ (y * 19349663ll) ^ (z * 83492791ll);
    };
    std::vector<size_t> parent(m_remeshedVertices.size());
    for (size_t i = 0; i < parent.size(); ++i)
        parent[i] = i;
    std::function<size_t(size_t)> findRoot;
    findRoot = [&parent, &findRoot](size_t index) {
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
    size_t merged = 0;
    for (size_t i = 0; i < m_remeshedVertices.size(); ++i) {
        if (!onOpenEdge[i])
            continue;
        const Vector3& vertex = m_remeshedVertices[i];
        const long long x = cellCoordinate(vertex.x());
        const long long y = cellCoordinate(vertex.y());
        const long long z = cellCoordinate(vertex.z());
        // The 27 cells around it: a pair just under the tolerance apart can still
        // straddle a cell boundary, and missing it is the difference between a
        // sealed mesh and the same 19 open edges.
        for (long long dx = -1; dx <= 1; ++dx) {
            for (long long dy = -1; dy <= 1; ++dy) {
                for (long long dz = -1; dz <= 1; ++dz) {
                    const auto bucket = grid.find(cellKey(x + dx, y + dy, z + dz));
                    if (grid.end() == bucket)
                        continue;
                    for (const size_t other : bucket->second) {
                        if ((m_remeshedVertices[other] - vertex).length() > tolerance)
                            continue;
                        if (shareFace(other, i))
                            continue;
                        const size_t firstRoot = findRoot(other);
                        const size_t secondRoot = findRoot(i);
                        if (firstRoot == secondRoot)
                            continue;
                        parent[secondRoot] = firstRoot;
                        ++merged;
                    }
                }
            }
        }
        grid[cellKey(x, y, z)].push_back(i);
    }
    if (0 == merged)
        return 0;
    for (auto& face : m_remeshedPolygons) {
        for (auto& index : face) {
            if (index < parent.size())
                index = findRoot(index);
        }
    }
    m_extractionStats.weldedVertices += merged;
    Log::write(Log::Debug, "Welded " + std::to_string(merged) + " coincident vertex/vertices");
    return merged;
}

double QuadExtractor::remeshedMeanEdgeLength() const
{
    // Mean edge length rather than the bounding box diagonal: the hole thresholds
    // count edges, so the unit they have to be expressed in is the length an edge of
    // this output actually has.  A diagonal folds shape into the number (a long thin
    // island would read as coarse) and gains nothing, because a uniformly scaled
    // model scales this along with the target and the ratio cancels anyway.
    std::unordered_set<std::pair<size_t, size_t>, EdgePairHash> seen;
    double total = 0.0;
    size_t edges = 0;
    for (const auto& face : m_remeshedPolygons) {
        const size_t count = face.size();
        for (size_t i = 0; i < count; ++i) {
            const size_t first = face[i];
            const size_t second = face[(i + 1) % count];
            if (first >= m_remeshedVertices.size() || second >= m_remeshedVertices.size())
                continue;
            const auto edge = first < second ? std::make_pair(first, second)
                                             : std::make_pair(second, first);
            if (!seen.insert(edge).second)
                continue;
            total += (m_remeshedVertices[first] - m_remeshedVertices[second]).length();
            ++edges;
        }
    }
    if (0 == edges)
        return 0.0;
    return total / (double)edges;
}

double QuadExtractor::holeEdgeScale() const
{
    if (!(m_holeTargetEdgeLength > 0.0))
        return 1.0;
    // A closed input has no physical hole, so its loops are extraction artifacts
    // and the seal policy already says what to do with them.  Moving the 8/65 split
    // by the mesh density there would only decide differently which cap strategy a
    // given artifact gets, and that changes the delivered mesh for no gain; the
    // length-based reading is for openings the caller really modelled.
    if (m_options.sealClosedInputHoles)
        return 1.0;
    const double measured = remeshedMeanEdgeLength();
    if (!(measured > 0.0))
        return 1.0;
    // Output edges twice as long as planned make the same hole half as many of
    // them, so the count threshold has to shrink by the same factor to keep meaning
    // the same perimeter.
    return m_holeTargetEdgeLength / measured;
}

void QuadExtractor::relaxOverAspectQuads(double maximumAspect)
{
    if (!(maximumAspect > 0.0))
        return;
    if (m_remeshedVertices.empty() || m_remeshedPolygons.empty())
        return;

    bool hasOverAspect = false;
    for (const auto& face : m_remeshedPolygons) {
        if (4 == face.size() && detail::polygonAspectRatio(m_remeshedVertices, face) > maximumAspect) {
            hasOverAspect = true;
            break;
        }
    }
    if (!hasOverAspect)
        return;

    Vector3 minimum = m_remeshedVertices[0];
    Vector3 maximum = minimum;
    for (const auto& vertex : m_remeshedVertices) {
        for (int i = 0; i < 3; ++i) {
            minimum[i] = std::min(minimum[i], vertex[i]);
            maximum[i] = std::max(maximum[i], vertex[i]);
        }
    }
    double diagonal = (maximum - minimum).length();
    if (!(diagonal > 0.0))
        diagonal = 1.0;
    const double minimumArea = 1e-14 * diagonal * diagonal;
    const double meanEdge = remeshedMeanEdgeLength();

    detail::CleanupAdjacency adj;
    adj.rebuild(m_remeshedVertices.size(), m_remeshedPolygons, true);
    AxisAlignedBoudingBoxTree* treePointer = projectionTree();
    const detail::RemeshedCreaseData creaseData = buildSourceCreaseData(
        m_remeshedVertices, m_remeshedPolygons, adj,
        projectionVertices(), projectionTriangles(), treePointer, meanEdge, m_options.sharpEdgeDegrees, false);

    std::vector<Vector3> faceNormals(m_remeshedPolygons.size());
    std::vector<double> faceAspects(m_remeshedPolygons.size(), 0.0);
    const auto refreshFaceCache = [&]() {
        for (size_t fi = 0; fi < m_remeshedPolygons.size(); ++fi) {
            faceNormals[fi] = detail::polygonAreaNormal(m_remeshedVertices, m_remeshedPolygons[fi]).normalized();
            faceAspects[fi] = detail::polygonAspectRatio(m_remeshedVertices, m_remeshedPolygons[fi]);
        }
    };

    const size_t vertexCount = m_remeshedVertices.size();
    std::vector<uint8_t> active(vertexCount, 0);
    std::vector<size_t> activeVertices;
    std::vector<Vector3> refNormals;
    std::vector<uint8_t> wasBadOrientation;
    std::vector<uint8_t> oldConvexCorners;

    bool useRingExpansion = false;
    for (size_t iter = 0; iter < 20; ++iter) {
        refreshFaceCache();
        std::fill(active.begin(), active.end(), 0);
        activeVertices.clear();
        size_t overAspectFaces = 0;
        for (size_t fi = 0; fi < m_remeshedPolygons.size(); ++fi) {
            const auto& face = m_remeshedPolygons[fi];
            if (4 != face.size())
                continue;
            if (!(faceAspects[fi] > maximumAspect))
                continue;
            ++overAspectFaces;
            for (const size_t v : face) {
                if (v < vertexCount && !active[v]) {
                    active[v] = 1;
                    activeVertices.push_back(v);
                }
            }
        }
        if (0 == overAspectFaces)
            break;

        if (useRingExpansion) {
            const size_t directCount = activeVertices.size();
            for (size_t k = 0; k < directCount; ++k) {
                for (const size_t nb : adj.vertexNeighbors[activeVertices[k]]) {
                    if (nb < vertexCount && !active[nb]) {
                        active[nb] = 1;
                        activeVertices.push_back(nb);
                    }
                }
            }
        }

        size_t movedInRound = 0;
        for (const size_t v : activeVertices) {
            if (v >= adj.isBorder.size() || adj.isBorder[v])
                continue;
            const auto& neighbors = adj.vertexNeighbors[v];
            const auto& incidentFaces = adj.vertexFaces[v];
            if (neighbors.empty() || incidentFaces.empty())
                continue;

            bool alongTangent = false;
            Vector3 tangent;
            const Vector3 oldPos = m_remeshedVertices[v];
            double maxIncidentEdge = 0.0;
            for (const size_t nb : neighbors)
                maxIncidentEdge = std::max(maxIncidentEdge, (m_remeshedVertices[nb] - oldPos).length());
            if (!(maxIncidentEdge > 0.0))
                continue;

            if (creaseData.isCreaseVertex(v)) {
                const size_t cdeg = creaseData.creaseDegree(v);
                if (1 == cdeg) {
                    const size_t n0 = creaseData.vertexNeighbors[v][0];
                    tangent = (m_remeshedVertices[n0] - oldPos).normalized();
                    if (tangent.isZero())
                        continue;
                    alongTangent = true;
                } else if (2 == cdeg) {
                    const size_t n0 = creaseData.vertexNeighbors[v][0];
                    const size_t n1 = creaseData.vertexNeighbors[v][1];
                    const Vector3 e0 = m_remeshedVertices[n0] - oldPos;
                    const Vector3 e1 = m_remeshedVertices[n1] - oldPos;
                    const double len0 = e0.length();
                    const double len1 = e1.length();
                    if (len0 > 0.25 * maxIncidentEdge && len1 > 0.25 * maxIncidentEdge) {
                        const Vector3 d0 = e0 / len0;
                        const Vector3 d1 = e1 / len1;
                        if (Vector3::dotProduct(d0, d1) > -0.70)
                            continue;
                    }
                    tangent = (m_remeshedVertices[n1] - m_remeshedVertices[n0]).normalized();
                    if (tangent.isZero())
                        continue;
                    alongTangent = true;
                } else {
                    continue;
                }
            }

            Vector3 localSheetNormal;
            for (const size_t fi : incidentFaces) {
                if (faceAspects[fi] <= maximumAspect && !faceNormals[fi].isZero())
                    localSheetNormal += faceNormals[fi];
            }
            for (const size_t nb : neighbors) {
                for (const size_t nbf : adj.vertexFaces[nb]) {
                    if (faceAspects[nbf] <= maximumAspect && !faceNormals[nbf].isZero())
                        localSheetNormal += 0.25 * faceNormals[nbf];
                }
            }
            localSheetNormal = localSheetNormal.normalized();

            double beforeWorstAspect = 0.0;
            size_t beforeBadCount = 0;
            refNormals.resize(incidentFaces.size());
            wasBadOrientation.assign(incidentFaces.size(), 0);
            oldConvexCorners.assign(incidentFaces.size() * 4, 0);
            for (size_t k = 0; k < incidentFaces.size(); ++k) {
                const size_t fi = incidentFaces[k];
                const auto& face = m_remeshedPolygons[fi];
                const Vector3 areaNormal = detail::polygonAreaNormal(m_remeshedVertices, face);
                const Vector3& unitNormal = faceNormals[fi];
                beforeWorstAspect = std::max(beforeWorstAspect, faceAspects[fi]);
                const bool zeroOrTiny = unitNormal.isZero() || 0.5 * areaNormal.length() <= minimumArea;
                const bool invertedAgainstSheet = (faceAspects[fi] > maximumAspect)
                    && !localSheetNormal.isZero() && !unitNormal.isZero()
                    && Vector3::dotProduct(unitNormal, localSheetNormal) < -0.25;
                if (zeroOrTiny || invertedAgainstSheet) {
                    if (localSheetNormal.isZero()) {
                        beforeBadCount = std::numeric_limits<size_t>::max();
                        break;
                    }
                    refNormals[k] = localSheetNormal;
                    wasBadOrientation[k] = 1;
                    ++beforeBadCount;
                    continue;
                }
                refNormals[k] = unitNormal;
                if (4 == face.size()) {
                    for (size_t c = 0; c < 4; ++c) {
                        const Vector3 inEdge = m_remeshedVertices[face[c]] - m_remeshedVertices[face[(c + 3) % 4]];
                        const Vector3 outEdge = m_remeshedVertices[face[(c + 1) % 4]] - m_remeshedVertices[face[c]];
                        if (Vector3::dotProduct(Vector3::crossProduct(inEdge, outEdge), unitNormal) > 0.0)
                            oldConvexCorners[k * 4 + c] = 1;
                    }
                }
            }
            if (beforeBadCount == std::numeric_limits<size_t>::max())
                continue;

            Vector3 centroidAll;
            Vector3 centroidNonShort;
            size_t nonShortCount = 0;
            const double shortCutoff = 0.25 * maxIncidentEdge;
            for (const size_t nb : neighbors) {
                const Vector3& pos = m_remeshedVertices[nb];
                centroidAll += pos;
                if ((pos - oldPos).length() > shortCutoff) {
                    centroidNonShort += pos;
                    ++nonShortCount;
                }
            }
            centroidAll /= (double)neighbors.size();
            if (nonShortCount > 0)
                centroidNonShort /= (double)nonShortCount;
            else
                centroidNonShort = centroidAll;

            const Vector3 proposals[2] = { centroidNonShort, centroidAll };
            const double alphas[5] = { 1.0, 0.75, 0.5, 0.25, 0.1 };
            const double probeRadius = std::max(meanEdge * 4.0, maxIncidentEdge * 2.0);
            size_t bestBadCount = beforeBadCount;
            double bestWorstAspect = beforeWorstAspect;
            Vector3 bestPos = oldPos;
            bool foundBetter = false;

            for (size_t pIdx = 0; pIdx < 2; ++pIdx) {
                Vector3 delta = proposals[pIdx] - oldPos;
                if (alongTangent)
                    delta = Vector3::dotProduct(delta, tangent) * tangent;
                if (delta.lengthSquared() <= 1e-24)
                    continue;
                for (const double alpha : alphas) {
                    Vector3 candidatePos = oldPos + alpha * delta;
                    if (nullptr != treePointer && probeRadius > 0.0) {
                        Vector3 projected;
                        if (projectPointToSource(candidatePos, probeRadius, &projected)) {
                            if (alongTangent) {
                                const Vector3 move = projected - candidatePos;
                                const Vector3 perp = move - Vector3::dotProduct(move, tangent) * tangent;
                                if (perp.lengthSquared() <= 0.04 * maxIncidentEdge * maxIncidentEdge)
                                    candidatePos = projected;
                            } else {
                                candidatePos = projected;
                            }
                        }
                    }

                    m_remeshedVertices[v] = candidatePos;
                    double afterWorstAspect = 0.0;
                    size_t afterBadCount = 0;
                    bool validCandidate = true;
                    for (size_t k = 0; k < incidentFaces.size(); ++k) {
                        const auto& face = m_remeshedPolygons[incidentFaces[k]];
                        const Vector3 areaNormal = detail::polygonAreaNormal(m_remeshedVertices, face);
                        const bool okAreaAndOrient = 0.5 * areaNormal.length() > minimumArea
                            && Vector3::dotProduct(areaNormal, refNormals[k]) > 0.0;
                        if (!wasBadOrientation[k]) {
                            if (!okAreaAndOrient) {
                                validCandidate = false;
                                break;
                            }
                            if (4 == face.size()) {
                                for (size_t c = 0; c < 4; ++c) {
                                    if (!oldConvexCorners[k * 4 + c])
                                        continue;
                                    const Vector3 inEdge = m_remeshedVertices[face[c]] - m_remeshedVertices[face[(c + 3) % 4]];
                                    const Vector3 outEdge = m_remeshedVertices[face[(c + 1) % 4]] - m_remeshedVertices[face[c]];
                                    if (Vector3::dotProduct(Vector3::crossProduct(inEdge, outEdge), refNormals[k]) <= 0.0) {
                                        validCandidate = false;
                                        break;
                                    }
                                }
                            }
                        } else if (!okAreaAndOrient) {
                            ++afterBadCount;
                        }
                        if (!validCandidate)
                            break;
                        afterWorstAspect = std::max(afterWorstAspect,
                            detail::polygonAspectRatio(m_remeshedVertices, face));
                    }
                    if (validCandidate && afterBadCount <= bestBadCount
                        && ((afterBadCount < bestBadCount && afterWorstAspect <= std::max(maximumAspect, bestWorstAspect))
                            || afterWorstAspect < bestWorstAspect - 1e-3)) {
                        bestBadCount = afterBadCount;
                        bestWorstAspect = afterWorstAspect;
                        bestPos = candidatePos;
                        foundBetter = true;
                    }
                }
            }

            if (foundBetter) {
                m_remeshedVertices[v] = bestPos;
                ++movedInRound;
            } else {
                m_remeshedVertices[v] = oldPos;
            }
        }

        if (0 == movedInRound) {
            if (!useRingExpansion)
                useRingExpansion = true;
            else
                break;
        }
    }
}

void QuadExtractor::clampQuadAspect(double maximumAspect)
{
    if (!(maximumAspect > 0.0))
        return;
    if (m_remeshedVertices.empty() || m_remeshedPolygons.empty())
        return;

    relaxOverAspectQuads(maximumAspect);

    double diagonal = 0.0;
    {
        Vector3 minimum = m_remeshedVertices[0];
        Vector3 maximum = minimum;
        for (const auto& vertex : m_remeshedVertices) {
            for (int i = 0; i < 3; ++i) {
                minimum[i] = std::min(minimum[i], vertex[i]);
                maximum[i] = std::max(maximum[i], vertex[i]);
            }
        }
        diagonal = (maximum - minimum).length();
    }
    if (!(diagonal > 0.0))
        diagonal = 1.0;
    // The same floor validateRemeshedMesh() accepted this mesh against: a collapse
    // that flattens a face has to drop it, because a flat polygon is what the next
    // measurement reads as a zero length edge.
    const double minimumArea = 1e-14 * diagonal * diagonal;
    const double infiniteAspect = std::numeric_limits<double>::max();

    // A side of zero length is an aspect this pass exists to fix, not a ratio to
    // divide by, so it reports the worst possible aspect instead.
    const auto measureAspect = [this](const std::vector<size_t>& face,
                                   double* longestSide, size_t* longestSideIndex) {
        return detail::polygonAspectRatio(m_remeshedVertices, face, longestSide, longestSideIndex);
    };

    const auto faceArea = [this](const std::vector<size_t>& face) {
        if (face.size() < 3)
            return 0.0;
        for (const auto index : face) {
            if (index >= m_remeshedVertices.size())
                return 0.0;
        }
        const Vector3& origin = m_remeshedVertices[face[0]];
        Vector3 sum;
        for (size_t i = 1; i + 1 < face.size(); ++i) {
            sum = sum + Vector3::crossProduct(m_remeshedVertices[face[i]] - origin, m_remeshedVertices[face[i + 1]] - origin);
        }
        return 0.5 * sum.length();
    };

    // A quad collapsed along one side is a triangle, so the renumbering keeps the
    // face and only the corners that became each other go.  distinct is the count of
    // different indices left: below three there is no face, and a repeated non
    // neighbouring corner is not a polygon either, so both are judged here.
    const auto collapseFace = [](const std::vector<size_t>& source, size_t gone, size_t survivor,
                                  std::vector<size_t>* mapped, size_t* distinct) {
        mapped->clear();
        mapped->reserve(source.size());
        for (const auto vertex : source) {
            const size_t renamed = vertex == gone ? survivor : vertex;
            if (!mapped->empty() && mapped->back() == renamed)
                continue;
            mapped->push_back(renamed);
        }
        if (mapped->size() > 1 && mapped->front() == mapped->back())
            mapped->pop_back();
        std::vector<size_t> sorted(*mapped);
        std::sort(sorted.begin(), sorted.end());
        *distinct = (size_t)(std::unique(sorted.begin(), sorted.end()) - sorted.begin());
    };

    const auto keepsFace = [](size_t distinct, const std::vector<size_t>& mapped) {
        return distinct >= 3 && distinct == mapped.size();
    };

    // Signed change per undirected edge, in edge *occurrences*: a face whose two
    // corners collapse onto the same pair contributes twice, which is exactly what
    // the count downstream will see.
    const auto accumulateEdges = [](const std::vector<size_t>& polygon, long long amount,
                                     std::map<std::pair<size_t, size_t>, long long>* delta) {
        const size_t count = polygon.size();
        if (count < 3)
            return;
        for (size_t i = 0; i < count; ++i) {
            const size_t first = polygon[i];
            const size_t second = polygon[(i + 1) % count];
            if (first == second)
                continue;
            (*delta)[first < second ? std::make_pair(first, second)
                                    : std::make_pair(second, first)]
                += amount;
        }
    };

    const auto compactVertices = [this]() {
        std::set<size_t> usedVertices;
        for (const auto& face : m_remeshedPolygons) {
            for (const auto index : face)
                usedVertices.insert(index);
        }
        if (usedVertices.size() >= m_remeshedVertices.size())
            return;
        std::unordered_map<size_t, size_t> oldToNew;
        compactRemeshedVerticesAscending(usedVertices, &oldToNew);
        for (auto& face : m_remeshedPolygons) {
            for (auto& index : face) {
                auto found = oldToNew.find(index);
                if (oldToNew.end() != found)
                    index = found->second;
            }
        }
    };

    // Four rounds because one collapse fixes one side of one face and a quad only
    // needs merging again when a neighbour's collapse just made it long: past the
    // second round the mesh is already under the threshold or a face is a triangle
    // the loop no longer looks at.
    for (size_t round = 0; round < 4; ++round) {
        // Undirected use per edge, and the faces around every vertex: a collapse
        // renumbers one vertex in every face that named it, so the change set of a
        // candidate is exactly facesAroundVertex[gone] and nothing else moves.
        //
        // The edge key packs the two vertex indices into one 64 bit word instead of
        // building a std::pair key, which halves the key and removes the padding a
        // pair carries on a 64 bit build.  Edges whose vertices do not fit in 32
        // bits each fall back to the pair-keyed map, and the two agree because the
        // packed key is only consulted when both ends are representable.
        detail::PackedEdgeCounter edgeUse;
        std::vector<char> dropped(m_remeshedPolygons.size(), 0);
        for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
            const auto& face = m_remeshedPolygons[faceIndex];
            const size_t count = face.size();
            bool usable = count >= 3;
            for (const auto vertex : face) {
                if (vertex >= m_remeshedVertices.size()) {
                    usable = false;
                    break;
                }
            }
            if (!usable) {
                dropped[faceIndex] = 1;
                ++m_extractionStats.degenerateFacesRemoved;
                continue;
            }
            for (size_t i = 0; i < count; ++i) {
                const size_t first = face[i];
                const size_t second = face[(i + 1) % count];
                edgeUse.add(first, second);
            }
        }

        detail::VertexFaceCsr facesAroundVertex;
        detail::buildVertexFaceCsr(m_remeshedVertices.size(), m_remeshedPolygons.size(),
            m_remeshedPolygons, &facesAroundVertex);
        // A CSR row cannot grow, so the attribute pass that attaches rewritten
        // faces to a vertex it had not seen before keeps its additions here and
        // both lists are read together.
        std::vector<std::vector<uint32_t>> facesAroundVertexExtra(m_remeshedVertices.size());

        const auto attachFace = [&facesAroundVertexExtra](size_t vertex, size_t faceIndex) {
            auto& bucket = facesAroundVertexExtra[vertex];
            const uint32_t index = static_cast<uint32_t>(faceIndex);
            if (bucket.end() == std::find(bucket.begin(), bucket.end(), index))
                bucket.push_back(index);
        };

        std::vector<size_t> listed(m_remeshedPolygons.size(), 0);
        size_t listStamp = 0;
        std::vector<size_t> affected;
        std::map<std::pair<size_t, size_t>, long long> delta;
        size_t merged = 0;
        for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
            if (dropped[faceIndex])
                continue;
            const std::vector<size_t> face = m_remeshedPolygons[faceIndex];
            if (4 != face.size())
                continue;
            // A face that already names a corner twice has no side to merge along:
            // validate leaves none of those behind, and guessing at one here would
            // delete a face the caller never asked about.
            {
                std::vector<size_t> corners(face);
                std::sort(corners.begin(), corners.end());
                if (std::adjacent_find(corners.begin(), corners.end()) != corners.end())
                    continue;
            }
            double longestSide = 0.0;
            size_t longestSideIndex = 0;
            if (!(measureAspect(face, &longestSide, &longestSideIndex) > maximumAspect))
                continue;

            // Merge along the *shortest* side.  A needle is two long sides and two
            // nearly zero ones: collapsing the long side leaves the needle (and its
            // aspect), while collapsing a zero side turns it into a triangle and
            // removes the defect.  For a quad that is merely long and thin, the
            // short side is still the one whose loss shortens the ratio.
            double shortestSide = std::numeric_limits<double>::max();
            size_t shortestSideIndex = longestSideIndex;
            for (size_t i = 0; i < 4; ++i) {
                const double length = (m_remeshedVertices[face[i]] - m_remeshedVertices[face[(i + 1) % 4]]).length();
                if (length < shortestSide) {
                    shortestSide = length;
                    shortestSideIndex = i;
                }
            }

            const size_t first = face[shortestSideIndex];
            const size_t second = face[(shortestSideIndex + 1) % 4];
            const size_t survivor = first < second ? first : second;
            const size_t gone = first < second ? second : first;
            if (survivor == gone)
                continue;

            ++listStamp;
            affected.clear();
            for (const uint32_t other : facesAroundVertex.facesAround(gone)) {
                // A face an earlier collapse of this round dropped is still listed
                // here and its edges are already out of the count, so letting it in
                // would subtract them twice.
                if (dropped[other] || listed[other] == listStamp)
                    continue;
                listed[other] = listStamp;
                affected.push_back(other);
            }
            // The table is rebuilt once per round and a previous merge in this round
            // moved faces onto the survivor, so the candidate itself has to be
            // present even if the table lost it.
            if (listed[faceIndex] != listStamp) {
                listed[faceIndex] = listStamp;
                affected.push_back(faceIndex);
            }

            delta.clear();
            for (const size_t other : affected) {
                std::vector<size_t> mapped;
                size_t distinct = 0;
                collapseFace(m_remeshedPolygons[other], gone, survivor, &mapped, &distinct);
                accumulateEdges(m_remeshedPolygons[other], -1, &delta);
                if (keepsFace(distinct, mapped))
                    accumulateEdges(mapped, 1, &delta);
            }
            bool rejected = false;
            for (const auto& [edgeKey, deltaCount] : delta) {
                if (deltaCount <= 0)
                    continue;
                const long long total = deltaCount
                    + edgeUse.count(edgeKey.first, edgeKey.second);
                if (total > 2) {
                    rejected = true;
                    break;
                }
            }
            // Leaving this face long is the cheaper failure: an edge with three
            // faces is exactly what the caller's own measurement reports as
            // non-manifold output, and that is the defect this pass must not create.
            if (rejected) {
                ++m_extractionStats.aspectRejectedFaces;
                continue;
            }

            // The midpoint is on the surface between the two ends, so the survivor
            // stays on it instead of dragging its neighbourhood to one side.
            m_remeshedVertices[survivor] = (m_remeshedVertices[survivor] + m_remeshedVertices[gone]) * 0.5;
            setRemeshedVertexUv(survivor, (remeshedVertexUv(survivor) + remeshedVertexUv(gone)) * 0.5);
            ++m_extractionStats.aspectClampedEdges;
            ++merged;

            for (const size_t other : affected) {
                const std::vector<size_t> before = m_remeshedPolygons[other];
                std::vector<size_t> mapped;
                size_t distinct = 0;
                collapseFace(before, gone, survivor, &mapped, &distinct);
                const size_t count = before.size();
                for (size_t i = 0; i < count; ++i) {
                    const size_t a = before[i];
                    const size_t b = before[(i + 1) % count];
                    edgeUse.add(a, b, -1);
                }
                if (keepsFace(distinct, mapped) && faceArea(mapped) > minimumArea) {
                    const size_t mappedCount = mapped.size();
                    for (size_t i = 0; i < mappedCount; ++i) {
                        const size_t a = mapped[i];
                        const size_t b = mapped[(i + 1) % mappedCount];
                        edgeUse.add(a, b);
                        attachFace(a, other);
                    }
                    m_remeshedPolygons[other] = std::move(mapped);
                } else {
                    dropped[other] = 1;
                    ++m_extractionStats.degenerateFacesRemoved;
                }
                if (other == faceIndex)
                    ++m_extractionStats.aspectClampedFaces;
            }
        }

        bool removedAny = false;
        for (const char flag : dropped) {
            if (!flag)
                continue;
            removedAny = true;
            break;
        }
        if (removedAny) {
            std::vector<std::vector<size_t>> kept;
            kept.reserve(m_remeshedPolygons.size());
            for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
                if (dropped[faceIndex])
                    continue;
                kept.push_back(std::move(m_remeshedPolygons[faceIndex]));
            }
            m_remeshedPolygons = std::move(kept);
        }
        if (0 == merged && !removedAny)
            break;
        // The absorbed vertices are unreferenced now; compacting per round keeps the
        // position and uv arrays from carrying them into the next round's tables.
        compactVertices();
        rebuildHalfEdges();
    }

    // A collapse can leave two faces reading the same corner list: the pair still
    // counts as two faces per shared edge, but a caller comparing faces sees a
    // duplicate, and the validate pass already decided a duplicate is worth removing.
    if (m_extractionStats.aspectClampedEdges > 0) {
        std::set<std::vector<size_t>> keptFaces;
        std::vector<std::vector<size_t>> kept;
        kept.reserve(m_remeshedPolygons.size());
        for (auto& face : m_remeshedPolygons) {
            std::vector<size_t> key(face);
            std::sort(key.begin(), key.end());
            if (!keptFaces.insert(key).second) {
                ++m_extractionStats.duplicateFacesRemoved;
                continue;
            }
            kept.push_back(std::move(face));
        }
        m_remeshedPolygons = std::move(kept);
        compactVertices();
        rebuildHalfEdges();
    }

    size_t tooLong = 0;
    for (const auto& face : m_remeshedPolygons) {
        if (4 != face.size())
            continue;
        double longestSide = 0.0;
        size_t longestSideIndex = 0;
        if (measureAspect(face, &longestSide, &longestSideIndex) > maximumAspect)
            ++tooLong;
    }
    m_extractionStats.facesTooLongRemaining = tooLong;
    if (m_extractionStats.aspectClampedEdges > 0 || tooLong > 0) {
        Log::write(Log::Debug, "Aspect clamp: " + std::to_string(m_extractionStats.aspectClampedEdges) + " collapse(s) on " + std::to_string(m_extractionStats.aspectClampedFaces) + " face(s), " + std::to_string(m_extractionStats.aspectRejectedFaces) + " rejected, " + std::to_string(tooLong) + " quad(s) still over " + std::to_string(maximumAspect));
    }
    // Not a debug line: a face over the threshold the caller stated is a promise
    // kept or broken, and it used to be visible only with --log-level debug.  The
    // residual is structural - collapsing the short side would give some edge a
    // third face - so saying "the clamp is best effort" is the honest report.
    if (tooLong > 0) {
        Log::write(Log::Normal, "Aspect clamp: " + std::to_string(tooLong) + " quad(s) still over " + std::to_string(maximumAspect) + " - their short side cannot be collapsed without giving an edge a third face");
    }
}

}
