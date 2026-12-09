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

// Seams by reference region: which output seams fall on a feature of the
// reference mesh (a boundary or a fold) and which cut through flat surface.

#include <AutoRemesher/MeshMetrics>
#include <algorithm>
#include <cmath>
#include <core/geom/meshmetrics_internal.h>
#include <cstdint>
#include <limits>
#include <numbers>
#include <numeric>
#include <unordered_map>
#include <utility>

namespace AutoRemesher {

// Seams by reference region.  Every step below is the consumer's own: the
// reference is fan-triangulated, a triangle is a feature triangle when one of its
// edges is a boundary edge or a >= seamFeatureDegrees fold, an output face is a
// feature face when at least half of its samples (centre + vertices) land on a
// feature triangle, and a seam is two faces agreeing on a 3D edge but not on the
// UVs at one of its ends.
SeamRegionStats collectSeamRegions(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<Vector3>& referenceVertices,
    const std::vector<std::vector<size_t>>& referenceFaces,
    double seamFeatureDegrees)
{
    SeamRegionStats stats;
    stats.seamFeatureDegrees = seamFeatureDegrees;
    if (referenceVertices.empty() || referenceFaces.empty())
        return stats;
    if (faces.empty() || faceUvs.size() != faces.size())
        return stats;

    std::vector<std::vector<size_t>> triangles;
    detail::fanTriangulate(referenceFaces, &triangles);
    if (triangles.empty())
        return stats;

    std::vector<Vector3> triangleNormals(triangles.size());
    for (size_t triangle = 0; triangle < triangles.size(); ++triangle)
        triangleNormals[triangle] = detail::polygonNormal(referenceVertices, triangles[triangle]);

    // One edge table over the triangulated reference, capped at two triangles per
    // edge: the consumer reads fl[0] and fl[1], and a third face on an edge is a
    // non-manifold reference either way.
    struct ReferenceEdge {
        size_t firstTriangle = 0;
        size_t secondTriangle = (size_t)-1;
        size_t faceCount = 0;
    };
    std::unordered_map<detail::EdgeKey, ReferenceEdge, detail::EdgeKeyHash> edgeIndex;
    edgeIndex.reserve(triangles.size() * 3);
    for (size_t triangle = 0; triangle < triangles.size(); ++triangle) {
        const std::vector<size_t>& corners = triangles[triangle];
        for (size_t corner = 0; corner < corners.size(); ++corner) {
            const size_t a = corners[corner];
            const size_t b = corners[(corner + 1) % corners.size()];
            if (a >= referenceVertices.size() || b >= referenceVertices.size())
                continue;
            const detail::EdgeKey key = detail::makeEdgeKey(a, b);
            auto found = edgeIndex.find(key);
            if (found == edgeIndex.end()) {
                ReferenceEdge edge;
                edge.firstTriangle = triangle;
                edge.faceCount = 1;
                edgeIndex.emplace(key, edge);
            } else if (++found->second.faceCount == 2)
                found->second.secondTriangle = triangle;
        }
    }
    std::vector<char> featureTriangle(triangles.size(), 0);
    for (const auto& [edgeKey, edge] : edgeIndex) {
        (void)edgeKey;
        if (edge.faceCount < 2) {
            featureTriangle[edge.firstTriangle] = 1;
            continue;
        }
        const Vector3& na = triangleNormals[edge.firstTriangle];
        const Vector3& nb = triangleNormals[edge.secondTriangle];
        const double cosine = std::clamp(Vector3::dotProduct(na, nb), -1.0, 1.0);
        if (std::acos(cosine) * 180.0 / std::numbers::pi >= seamFeatureDegrees) {
            featureTriangle[edge.firstTriangle] = 1;
            featureTriangle[edge.secondTriangle] = 1;
        }
    }

    std::vector<Vector3> centroids(triangles.size());
    for (size_t triangle = 0; triangle < triangles.size(); ++triangle) {
        const std::vector<size_t>& corners = triangles[triangle];
        Vector3 sum;
        for (size_t index : corners)
            sum = sum + referenceVertices[index];
        centroids[triangle] = Vector3(sum.x() / (double)corners.size(),
            sum.y() / (double)corners.size(), sum.z() / (double)corners.size());
    }
    // The grid is exact for any radius (see detail::PointGrid::build), so the cell size is
    // a performance choice only: one cell per mean triangle keeps the query to a
    // handful of shells on a 1M-triangle reference.
    double meanReferenceEdge = 0.0;
    {
        double sum = 0.0;
        size_t count = 0;
        for (const std::vector<size_t>& triangle : triangles) {
            for (size_t corner = 0; corner < triangle.size(); ++corner) {
                const Vector3& a = referenceVertices[triangle[corner]];
                const Vector3& b = referenceVertices[triangle[(corner + 1) % triangle.size()]];
                sum += (b - a).length();
                ++count;
            }
        }
        if (count > 0)
            meanReferenceEdge = sum / (double)count;
    }
    detail::PointGrid referenceGrid;
    referenceGrid.build(centroids, meanReferenceEdge > 0.0 ? meanReferenceEdge : 0.0);

    std::vector<char> faceFeature(faces.size(), 0);
    size_t featureFaces = 0;
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        if (face.empty())
            continue;
        Vector3 centre;
        for (size_t vertex : face)
            centre = centre + vertices[vertex];
        centre = Vector3(centre.x() / (double)face.size(), centre.y() / (double)face.size(),
            centre.z() / (double)face.size());
        size_t samples = 1;
        size_t onFeature = 0;
        size_t triangle = referenceGrid.nearest(centre, std::numeric_limits<double>::max(), nullptr);
        if (triangle != (size_t)-1 && featureTriangle[triangle])
            ++onFeature;
        for (size_t vertex : face) {
            ++samples;
            triangle = referenceGrid.nearest(vertices[vertex], std::numeric_limits<double>::max(), nullptr);
            if (triangle != (size_t)-1 && featureTriangle[triangle])
                ++onFeature;
        }
        // The consumer's majority rule: sum * 2 >= samples.
        if (onFeature * 2 >= samples) {
            faceFeature[faceIndex] = 1;
            ++featureFaces;
        }
    }
    stats.have = true;
    stats.featureFaces = featureFaces;
    stats.smoothFaces = faces.size() - featureFaces;
    stats.featureFacePct = 100.0 * (double)featureFaces / (double)faces.size();

    // Corner UVs by (face, vertex), the same lookup the consumer builds: a vertex
    // of a face has exactly one UV corner in this layout.
    std::vector<std::unordered_map<size_t, size_t>> cornerIndex(faces.size());
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        const std::vector<Vector2>& uvs = faceUvs[faceIndex];
        if (uvs.size() != face.size())
            continue;
        for (size_t corner = 0; corner < face.size(); ++corner)
            cornerIndex[faceIndex].emplace(face[corner], corner);
    }
    const double uvTolerance = 1e-6;
    std::unordered_map<detail::EdgeKey, std::vector<size_t>, detail::EdgeKeyHash> edgeFaces;
    edgeFaces.reserve(faces.size() * 2);
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        for (size_t corner = 0; corner < face.size(); ++corner) {
            const size_t a = face[corner];
            const size_t b = face[(corner + 1) % face.size()];
            if (a >= vertices.size() || b >= vertices.size())
                continue;
            edgeFaces[detail::makeEdgeKey(a, b)].push_back(faceIndex);
        }
    }
    for (const auto& [edgeKey, shared] : edgeFaces) {
        if (shared.size() != 2)
            continue;
        const size_t first = shared[0];
        const size_t second = shared[1];
        // A face without UVs contributes no seam: there is no UV split to measure,
        // and treating the missing data as one would count every un-unwrapped face
        // as split.
        if (cornerIndex[first].empty() || cornerIndex[second].empty())
            continue;
        bool seam = false;
        bool measurable = true;
        for (size_t endpoint : { edgeKey.first, edgeKey.second }) {
            const auto a = cornerIndex[first].find(endpoint);
            const auto b = cornerIndex[second].find(endpoint);
            if (a == cornerIndex[first].end() || b == cornerIndex[second].end()) {
                measurable = false;
                break;
            }
            const Vector2& ua = faceUvs[first][a->second];
            const Vector2& ub = faceUvs[second][b->second];
            if (std::fabs(ua.x() - ub.x()) > uvTolerance
                || std::fabs(ua.y() - ub.y()) > uvTolerance) {
                seam = true;
                break;
            }
        }
        if (!measurable || !seam)
            continue;
        const bool firstFeature = 0 != faceFeature[first];
        const bool secondFeature = 0 != faceFeature[second];
        if (firstFeature && secondFeature)
            ++stats.seamsFeature;
        else if (!firstFeature && !secondFeature)
            ++stats.seamsSmooth;
        else
            ++stats.seamsMixed;
    }
    if (stats.featureFaces > 0) {
        stats.haveDensityFeature = true;
        stats.seamsPer1kFeature = 1000.0 * (double)stats.seamsFeature / (double)stats.featureFaces;
    }
    if (stats.smoothFaces > 0) {
        stats.haveDensitySmooth = true;
        stats.seamsPer1kSmooth = 1000.0 * (double)stats.seamsSmooth / (double)stats.smoothFaces;
    }
    if (stats.haveDensityFeature && stats.haveDensitySmooth && stats.seamsPer1kSmooth > 0.0) {
        stats.haveRatio = true;
        stats.seamFeatureRatio = stats.seamsPer1kFeature / stats.seamsPer1kSmooth;
    }
    return stats;
}

}
