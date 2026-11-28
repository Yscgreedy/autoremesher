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

// Face merging: merges two quads that share two edges around a 2-valent vertex.

#include <algorithm>
#include <cmath>
#include <core/base/logging.h>
#include <core/extract/quadextractor.h>
#include <core/extract/quadextractor_internal.h>
#include <limits>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
namespace AutoRemesher {

void QuadExtractor::mergeDoubleSharedEdgeQuads()
{
    if (m_remeshedVertices.empty() || m_remeshedPolygons.empty())
        return;

    const auto indexOfVertex = [](const std::vector<size_t>& face, size_t vertex) {
        for (size_t i = 0; i < face.size(); ++i) {
            if (vertex == face[i])
                return i;
        }
        return face.size();
    };

    size_t mergeNum = 0;
    std::unordered_set<size_t> mergedVertices;
    detail::CleanupAdjacency adj;
    std::unordered_set<uint64_t> existingFaces;
    existingFaces.reserve(m_remeshedPolygons.size());
    for (const auto& face : m_remeshedPolygons)
        existingFaces.insert(detail::canonicalFaceHash(face));
    for (;;) {
        adj.rebuild(m_remeshedVertices.size(), m_remeshedPolygons, true);
        const auto& vertexNeighbors = adj.vertexNeighbors;
        const auto& vertexFaces = adj.vertexFaces;

        std::vector<size_t> middleVertices;
        for (size_t v = 0; v < vertexNeighbors.size(); ++v) {
            if (2 == vertexNeighbors[v].size() && 2 == vertexFaces[v].size())
                middleVertices.push_back(v);
        }

        std::unordered_map<size_t, std::vector<size_t>> replacedFaces;
        std::vector<uint8_t> removedFace(m_remeshedPolygons.size(), 0);
        size_t roundMergeNum = 0;
        for (const auto& middle : middleVertices) {
            const auto& faces = vertexFaces[middle];
            const size_t firstFaceIndex = faces[0];
            const size_t secondFaceIndex = faces[1];
            if (firstFaceIndex == secondFaceIndex)
                continue;
            const auto& firstFace = m_remeshedPolygons[firstFaceIndex];
            const auto& secondFace = m_remeshedPolygons[secondFaceIndex];
            if (4 != firstFace.size() || 4 != secondFace.size())
                continue;
            if (detail::hasRepeatedVertices(firstFace) || detail::hasRepeatedVertices(secondFace))
                continue;
            const size_t firstAt = indexOfVertex(firstFace, middle);
            const size_t secondAt = indexOfVertex(secondFace, middle);
            if (firstAt >= firstFace.size() || secondAt >= secondFace.size())
                continue;
            const size_t previous = firstFace[(firstAt + 3) % 4];
            const size_t next = firstFace[(firstAt + 1) % 4];
            if (previous != secondFace[(secondAt + 1) % 4]
                || next != secondFace[(secondAt + 3) % 4])
                continue;
            const size_t firstApex = firstFace[(firstAt + 2) % 4];
            const size_t secondApex = secondFace[(secondAt + 2) % 4];
            if (firstApex == secondApex)
                continue;
            bool touched = false;
            for (const auto& vertex : { middle, previous, next, firstApex, secondApex }) {
                if (adj.touched[vertex]) {
                    touched = true;
                    break;
                }
            }
            if (touched)
                continue;

            std::vector<size_t> merged { firstApex, previous, secondApex, next };
            if (detail::hasRepeatedVertices(merged))
                continue;
            if (existingFaces.end() != existingFaces.find(detail::canonicalFaceHash(merged)))
                continue;
            const Vector3 combinedNormal = detail::polygonAreaNormal(m_remeshedVertices, firstFace)
                + detail::polygonAreaNormal(m_remeshedVertices, secondFace);
            if (Vector3::dotProduct(combinedNormal,
                    detail::polygonAreaNormal(m_remeshedVertices, merged))
                <= 0.0)
                continue;

            existingFaces.erase(detail::canonicalFaceHash(firstFace));
            existingFaces.erase(detail::canonicalFaceHash(secondFace));
            existingFaces.insert(detail::canonicalFaceHash(merged));
            replacedFaces.insert({ firstFaceIndex, merged });
            removedFace[secondFaceIndex] = 1;
            for (const auto& mv : merged)
                adj.touched[mv] = 1;
            adj.touched[middle] = 1;
            mergedVertices.insert(merged.begin(), merged.end());
            ++roundMergeNum;
        }

        if (0 == roundMergeNum)
            break;

        std::vector<std::vector<size_t>> rewritten;
        rewritten.reserve(m_remeshedPolygons.size() - roundMergeNum);
        for (size_t faceIndex = 0; faceIndex < m_remeshedPolygons.size(); ++faceIndex) {
            if (removedFace[faceIndex])
                continue;
            const auto& findReplaced = replacedFaces.find(faceIndex);
            if (replacedFaces.end() != findReplaced) {
                rewritten.push_back(std::move(findReplaced->second));
                continue;
            }
            rewritten.push_back(std::move(m_remeshedPolygons[faceIndex]));
        }
        m_remeshedPolygons = std::move(rewritten);
        mergeNum += roundMergeNum;
    }

    if (0 == mergeNum)
        return;

    // Drops what the pass left unreferenced; the uv array follows the same table.
    const auto oldToNew = compactRemeshedVertices();
    std::unordered_set<size_t> compactedMergedVertices;
    for (const auto& vertex : mergedVertices) {
        const auto& findNew = oldToNew.find(vertex);
        if (oldToNew.end() != findNew)
            compactedMergedVertices.insert(findNew->second);
    }

    Log::write(Log::Debug, "Merge double shared edge quads:" + std::to_string(mergeNum));
    rebuildHalfEdges();

    smoothAroundVertices(compactedMergedVertices, 3, 5);
}

}
