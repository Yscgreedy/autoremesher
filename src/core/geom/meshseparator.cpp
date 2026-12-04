/*
 *  Copyright (c) 2020 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved. 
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
#include <AutoRemesher/MeshSeparator>
#include <algorithm>
#include <limits>
#include <oneapi/tbb/parallel_sort.h>
#include <queue>
#include <unordered_set>

namespace AutoRemesher {

namespace {

    // A directed edge packed into one key, so the adjacency lookup can be a
    // sorted array instead of a red black tree with a node per edge.  Vertex
    // indices above 2^32 cannot be packed, and the caller falls back to the tree
    // in that case.
    const size_t maximumPackableVertexIndex = 0xffffffffu;

    inline uint64_t packDirectedEdge(size_t from, size_t to)
    {
        return ((uint64_t)from << 32) | (uint64_t)to;
    }

    bool buildPackedEdgeToFaceTable(const std::vector<std::vector<size_t>>& faces,
        std::vector<std::pair<uint64_t, size_t>>& table)
    {
        size_t edgeCount = 0;
        for (const auto& face : faces)
            edgeCount += face.size();
        table.clear();
        table.reserve(edgeCount);
        for (size_t index = 0; index < faces.size(); ++index) {
            const auto& face = faces[index];
            for (size_t i = 0; i < face.size(); i++) {
                size_t j = (i + 1) % face.size();
                if (face[i] > maximumPackableVertexIndex || face[j] > maximumPackableVertexIndex)
                    return false;
                table.push_back({ packDirectedEdge(face[i], face[j]), index });
            }
        }
        // Sorting by (edge, face) leaves the highest face index for a repeated
        // directed edge last, which is the face the map form used to keep: it
        // assigned in ascending face order and let the last write win.
        tbb::parallel_sort(table.begin(), table.end());
        return true;
    }

    size_t findFaceOfDirectedEdge(const std::vector<std::pair<uint64_t, size_t>>& table,
        size_t from, size_t to)
    {
        const uint64_t key = packDirectedEdge(from, to);
        auto it = std::upper_bound(table.begin(), table.end(), key,
            [](uint64_t value, const std::pair<uint64_t, size_t>& entry) {
                return value < entry.first;
            });
        if (it == table.begin())
            return std::numeric_limits<size_t>::max();
        --it;
        if (it->first != key)
            return std::numeric_limits<size_t>::max();
        return it->second;
    }

}

void MeshSeparator::splitToIslands(const std::vector<std::vector<size_t>>& faces,
    std::vector<std::vector<std::vector<size_t>>>& islands)
{
    // Kept as the reference implementation: splitToIslandsFlat below has to
    // reproduce this face order exactly, and the nested form is what the image
    // side still consumes.
    std::vector<std::pair<uint64_t, size_t>> packedEdgeToFace;
    std::map<std::pair<size_t, size_t>, size_t> edgeToFaceMap;
    const bool packed = buildPackedEdgeToFaceTable(faces, packedEdgeToFace);
    if (!packed)
        buildEdgeToFaceMap(faces, edgeToFaceMap);

    const auto oppositeFaceOf = [&](size_t from, size_t to) {
        if (packed)
            return findFaceOfDirectedEdge(packedEdgeToFace, from, to);
        auto found = edgeToFaceMap.find({ from, to });
        return found == edgeToFaceMap.end() ? std::numeric_limits<size_t>::max() : found->second;
    };

    // The flood fill stays serial and visits faces in the same order as before,
    // so the islands and the faces inside them come out unchanged.
    std::vector<char> processedFaces(faces.size(), 0);
    std::queue<size_t> waitFaces;
    std::vector<size_t> islandIndices;
    for (size_t indexInGroup = 0; indexInGroup < faces.size(); ++indexInGroup) {
        if (processedFaces[indexInGroup])
            continue;
        waitFaces.push(indexInGroup);
        islandIndices.clear();
        while (!waitFaces.empty()) {
            size_t index = waitFaces.front();
            waitFaces.pop();
            if (processedFaces[index])
                continue;
            const auto& face = faces[index];
            for (size_t i = 0; i < face.size(); i++) {
                size_t j = (i + 1) % face.size();
                const size_t oppositeFace = oppositeFaceOf(face[j], face[i]);
                if (std::numeric_limits<size_t>::max() == oppositeFace)
                    continue;
                waitFaces.push(oppositeFace);
            }
            islandIndices.push_back(index);
            processedFaces[index] = 1;
        }
        if (islandIndices.empty())
            continue;
        std::vector<std::vector<size_t>> island;
        island.reserve(islandIndices.size());
        for (const size_t index : islandIndices)
            island.push_back(faces[index]);
        islands.push_back(std::move(island));
    }
}

bool MeshSeparator::splitToIslandsFlat(const std::vector<std::vector<size_t>>& faces,
    IslandSet& islands)
{
    islands.faceOffsets.clear();
    islands.faceIndices.clear();
    if (faces.empty())
        return true;
    // One pass up front: a vertex index past 2^32 means the flat form cannot
    // represent this mesh, and the caller falls back before any work is done.
    for (const auto& face : faces)
        for (const size_t vertex : face)
            if (vertex > 0xffffffffu)
                return false;

    std::vector<std::pair<uint64_t, size_t>> packedEdgeToFace;
    std::map<std::pair<size_t, size_t>, size_t> edgeToFaceMap;
    const bool packed = buildPackedEdgeToFaceTable(faces, packedEdgeToFace);
    if (!packed)
        buildEdgeToFaceMap(faces, edgeToFaceMap);
    const auto oppositeFaceOf = [&](size_t from, size_t to) {
        if (packed)
            return findFaceOfDirectedEdge(packedEdgeToFace, from, to);
        auto found = edgeToFaceMap.find({ from, to });
        return found == edgeToFaceMap.end() ? std::numeric_limits<size_t>::max() : found->second;
    };

    // Same flood fill as the nested overload, in the same order: the island list
    // is emitted as (offset, count) pairs and the corner indices are appended as
    // each island closes, so no intermediate vector of vectors exists.
    std::vector<char> processedFaces(faces.size(), 0);
    std::queue<size_t> waitFaces;
    std::vector<size_t> islandIndices;
    islands.faceOffsets.push_back(0);
    for (size_t indexInGroup = 0; indexInGroup < faces.size(); ++indexInGroup) {
        if (processedFaces[indexInGroup])
            continue;
        waitFaces.push(indexInGroup);
        islandIndices.clear();
        while (!waitFaces.empty()) {
            size_t index = waitFaces.front();
            waitFaces.pop();
            if (processedFaces[index])
                continue;
            const auto& face = faces[index];
            for (size_t i = 0; i < face.size(); i++) {
                size_t j = (i + 1) % face.size();
                const size_t oppositeFace = oppositeFaceOf(face[j], face[i]);
                if (std::numeric_limits<size_t>::max() == oppositeFace)
                    continue;
                waitFaces.push(oppositeFace);
            }
            islandIndices.push_back(index);
            processedFaces[index] = 1;
        }
        if (islandIndices.empty())
            continue;
        for (const size_t index : islandIndices) {
            for (const size_t vertex : faces[index])
                islands.faceIndices.push_back(static_cast<uint32_t>(vertex));
        }
        islands.faceOffsets.push_back(islands.faceIndices.size());
    }
    return true;
}

void MeshSeparator::buildEdgeToFaceMap(const std::vector<std::vector<size_t>>& faces,
    std::map<std::pair<size_t, size_t>, size_t>& edgeToFaceMap)
{
    edgeToFaceMap.clear();
    for (size_t index = 0; index < faces.size(); ++index) {
        const auto& face = faces[index];
        for (size_t i = 0; i < face.size(); i++) {
            size_t j = (i + 1) % face.size();
            edgeToFaceMap[{ face[i], face[j] }] = index;
        }
    }
}

}
