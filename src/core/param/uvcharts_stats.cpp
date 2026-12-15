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

// Appearance uv layout, part 3: the numbers the caller sees.
//
// collectUvStats() measures a finished layout the way an outside tool measures
// the written file - coverage, overlap, stretch, islands, seams, texel budget -
// and suggestedTexelRes16() turns the texel requirement into a bake resolution.

#include <AutoRemesher/UvCharts>
#include <algorithm>
#include <cmath>
#include <core/param/uvcharts_internal.h>
#include <limits>
#include <map>
#include <numbers>
#include <numeric>
#include <utility>
#include <vector>

namespace AutoRemesher {

// R22: the bake side of requiredRes16Texel.  The requirement is exact (sqrt(16 *
// faces / coverage) px) and no texture is that size, so the answer a caller can act
// on is the smallest rung of the ladder that is not below it: 1024 (below that the
// run would hand out fewer texels than the 1024 budget it already quotes), 1536,
// 2048, 4096, then a doubling for the pathological cases.  1536 is on the ladder
// because it is real, cheap on modern GPUs and the exact answer for the two assets
// that motivated this (requiredRes16Texel 1266 and 1141) - rounding either up to
// 2048 would double the memory to buy texels nobody asked for.
double suggestedTexelRes16(double requiredRes16Texel)
{
    if (!(requiredRes16Texel > 0.0))
        return 1024.0;
    if (requiredRes16Texel <= 1024.0)
        return 1024.0;
    if (requiredRes16Texel <= 1536.0)
        return 1536.0;
    if (requiredRes16Texel <= 2048.0)
        return 2048.0;
    if (requiredRes16Texel <= 4096.0)
        return 4096.0;
    double size = 4096.0;
    while (size < requiredRes16Texel)
        size *= 2.0;
    return size;
}

UvStats collectUvStats(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<int>& faceCharts,
    const std::vector<int>* faceMaterialIds)
{
    UvStats stats;

    // The solver may hand over its own chart ids; sorting instead of a set keeps
    // the count independent of any container iteration order.
    if (!faceCharts.empty()) {
        std::vector<int> chartIds(faceCharts);
        std::sort(chartIds.begin(), chartIds.end());
        stats.chartCount = (size_t)(std::unique(chartIds.begin(), chartIds.end()) - chartIds.begin());
    }

    std::vector<double> stretches;
    stretches.reserve(faces.size());
    std::vector<unsigned char> cells(detail::UvCoverGridSize * detail::UvCoverGridSize, 0);
    size_t coveredCells = 0;
    size_t overlappedCells = 0;
    // The same grid, attributed to UV islands: which island claimed a cell first,
    // and whether a second island reached it.  It is the difference between "this
    // chart folds onto itself" and "two chart boxes were placed on top of each
    // other", and it is measured on the file the caller is holding, not on the
    // packer's own copy of it.
    std::vector<size_t> islandOfFace;
    size_t islandOfFaceCount = 0;
    {
        UvStats topologyOnly;
        detail::measureUvLayoutTopology(faces, faceUvs, &topologyOnly, &islandOfFace);
        islandOfFaceCount = topologyOnly.islands;
    }
    std::vector<unsigned> cellIsland(detail::UvCoverGridSize * detail::UvCoverGridSize, 0);
    std::vector<unsigned char> cellCross(detail::UvCoverGridSize * detail::UvCoverGridSize, 0);
    size_t intraIslandCells = 0;
    size_t crossIslandCells = 0;

    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const auto& face = faces[faceIndex];
        const size_t cornerCount = face.size();
        if (faceIndex >= faceUvs.size() || faceUvs[faceIndex].size() != cornerCount) {
            // No UV for this face: it is not laid out at all, so it feeds no
            // metric - but the count of what was skipped is part of the answer.
            stats.strayTriangles += cornerCount >= 3 ? cornerCount - 2 : 1;
            continue;
        }
        const auto& uvs = faceUvs[faceIndex];
        for (size_t k = 1; k + 1 < cornerCount; ++k) {
            const Vector2& a = uvs[0];
            const Vector2& b = uvs[k];
            const Vector2& c = uvs[k + 1];
            if (!detail::isFinite(a) || !detail::isFinite(b) || !detail::isFinite(c)) {
                // A NaN UV reaching the grid would poison the whole row it is
                // compared against, so the triangle is dropped before anything
                // else looks at it.
                ++stats.strayTriangles;
                continue;
            }
            const double det = (b.y() - c.y()) * (a.x() - c.x()) + (c.x() - b.x()) * (a.y() - c.y());
            if (!(std::fabs(det) > detail::UvCoverMinDet)) {
                ++stats.strayTriangles;
                continue;
            }
            stats.area += 0.5 * std::fabs(det);
            // A face with no island of its own (only possible when it has UVs but no
            // manifold neighbour) is attributed to its own bucket, which keeps the
            // shares honest instead of folding it into island 0.
            const size_t island = (faceIndex < islandOfFace.size()
                                      && (size_t)-1 != islandOfFace[faceIndex])
                ? islandOfFace[faceIndex]
                : islandOfFaceCount;
            detail::rasterizeUvTriangle(cells, coveredCells, overlappedCells, a, b, c, det,
                nullptr, &cellIsland, &cellCross, island, &intraIslandCells,
                &crossIslandCells);

            // Stretch is measured on the same fan triangles as the area, so a
            // squeezed corner of a quad is reported the way a bake would find it.
            const size_t first = face[0];
            const size_t second = face[k];
            const size_t third = face[k + 1];
            if (first >= vertices.size() || second >= vertices.size() || third >= vertices.size())
                continue;
            const double uvLongest = std::max(detail::uvDistance(a, b),
                std::max(detail::uvDistance(b, c), detail::uvDistance(c, a)));
            const double worldLongest = std::max((vertices[second] - vertices[first]).length(),
                std::max((vertices[third] - vertices[second]).length(),
                    (vertices[first] - vertices[third]).length()));
            // A 3D-degenerate triangle (welded or duplicate corners) would divide
            // by zero and put an infinity into the maximum, hiding every real
            // stretch behind one broken face; it is left out of the sample
            // instead.  It is not a stray: its UVs are fine.
            if (worldLongest > 0.0)
                stretches.push_back(uvLongest / worldLongest);
        }
    }

    stats.overlapPct = coveredCells > 0
        ? 100.0 * (double)overlappedCells / (double)coveredCells
        : 0.0;
    // Where those cells are: the two shares describe the overlapped cells above and
    // add up to 100 for any layout that overlaps at all.
    stats.overlapCells = overlappedCells;
    stats.overlapIntraIslandCells = intraIslandCells;
    stats.overlapCrossIslandCells = crossIslandCells;
    stats.overlapIslands = islandOfFaceCount;
    {
        const size_t attributed = intraIslandCells + crossIslandCells;
        stats.overlapIntraIslandPct = attributed > 0
            ? 100.0 * (double)intraIslandCells / (double)attributed
            : 0.0;
        stats.overlapCrossIslandPct = attributed > 0
            ? 100.0 * (double)crossIslandCells / (double)attributed
            : 0.0;
    }

    if (!stretches.empty()) {
        std::sort(stretches.begin(), stretches.end());
        const size_t middle = stretches.size() / 2;
        stats.medianStretch = (stretches.size() % 2) != 0
            ? stretches[middle]
            : 0.5 * (stretches[middle - 1] + stretches[middle]);
        if (stats.medianStretch > 0.0)
            stats.maxStretch = stretches.back() / stats.medianStretch;
    }

    // ---- the shape of the distortion ----------------------------------------
    // One more pass over the same fan triangles, but this time per *face*: the
    // density ratio and the corner-angle change both need the 3D geometry next to
    // the UV geometry of the same face, and the population the consumer compares
    // is faces, not triangles.
    {
        std::vector<double> densityRatios;
        // One entry per *corner* (aligned with quad_metrics' angle population) and
        // one per face (the pre-R17 definition, kept under its own name).
        std::vector<double> angleErrors;
        std::vector<double> angleErrorsWorstCorner;
        // sqrt(UV area)/sqrt(3D area) per face - the aligned texel-density figure -
        // and the raw per-face texel counts the pre-R17 CV was taken over.
        std::vector<double> faceTexels;
        std::vector<double> faceTexelAreas;
        densityRatios.reserve(faces.size());
        angleErrors.reserve(faces.size() * 4);
        angleErrorsWorstCorner.reserve(faces.size());
        faceTexels.reserve(faces.size());
        faceTexelAreas.reserve(faces.size());
        double totalUvArea = 0.0;
        double totalWorldArea = 0.0;
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const auto& face = faces[faceIndex];
            if (faceIndex >= faceUvs.size() || faceUvs[faceIndex].size() != face.size())
                continue;
            if (face.size() < 3)
                continue;
            const auto& uvs = faceUvs[faceIndex];
            bool valid = true;
            for (const auto& uv : uvs) {
                if (!detail::isFinite(uv)) {
                    valid = false;
                    break;
                }
            }
            if (!valid)
                continue;
            for (const size_t corner : face) {
                if (corner >= vertices.size()) {
                    valid = false;
                    break;
                }
            }
            if (!valid)
                continue;
            // Areas: the face as a polygon, both channels, so a quad's fan
            // triangulation does not weigh one half of it twice.
            double uvArea = 0.0;
            for (size_t corner = 0; corner + 1 < face.size(); ++corner) {
                const Vector2& a = uvs[0];
                const Vector2& b = uvs[corner];
                const Vector2& c = uvs[corner + 1];
                uvArea += 0.5 * std::fabs((b.x() - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (b.y() - a.y()));
            }
            double worldArea = 0.0;
            for (size_t corner = 0; corner + 1 < face.size(); ++corner) {
                const Vector3& a = vertices[face[0]];
                const Vector3& b = vertices[face[corner]];
                const Vector3& c = vertices[face[corner + 1]];
                worldArea += 0.5 * Vector3::crossProduct(b - a, c - a).length();
            }
            if (!(uvArea > 0.0) || !(worldArea > 0.0))
                continue;
            const double density = uvArea / worldArea;
            densityRatios.push_back(density);
            // R17: quad_metrics takes the CV of td = sqrt(UV area) / sqrt(3D area),
            // not of the area.  The two differ by a square - 0.5301 against 1.006 on
            // the consumer's tsingle, the same layout in the wrong power - so the
            // aligned name gets td and the old value stays as texelCvArea.
            faceTexels.push_back(std::sqrt(uvArea) / std::sqrt(worldArea));
            faceTexelAreas.push_back(uvArea * UvTexelBudgetResolution * UvTexelBudgetResolution);
            totalUvArea += uvArea;
            totalWorldArea += worldArea;
            // Corner-angle change, in degrees, for every corner of this face.
            double worstAngle = 0.0;
            std::vector<double> cornerAngles;
            cornerAngles.reserve(face.size());
            for (size_t corner = 0; corner < face.size(); ++corner) {
                const size_t previous = (corner + face.size() - 1) % face.size();
                const size_t next = (corner + 1) % face.size();
                const Vector2& uvA = uvs[previous];
                const Vector2& uvB = uvs[corner];
                const Vector2& uvC = uvs[next];
                const Vector3& worldA = vertices[face[previous]];
                const Vector3& worldB = vertices[face[corner]];
                const Vector3& worldC = vertices[face[next]];
                const Vector2 uvFirst(uvA.x() - uvB.x(), uvA.y() - uvB.y());
                const Vector2 uvSecond(uvC.x() - uvB.x(), uvC.y() - uvB.y());
                const double uvLengths = uvFirst.length() * uvSecond.length();
                const Vector3 worldFirst = worldA - worldB;
                const Vector3 worldSecond = worldC - worldB;
                const double worldLengths = worldFirst.length() * worldSecond.length();
                if (!(uvLengths > 0.0) || !(worldLengths > 0.0))
                    continue;
                const double uvCosine = std::clamp((uvFirst.x() * uvSecond.x() + uvFirst.y() * uvSecond.y()) / uvLengths, -1.0, 1.0);
                const double worldCosine = std::clamp(Vector3::dotProduct(worldFirst, worldSecond) / worldLengths, -1.0, 1.0);
                const double degrees = std::fabs(std::acos(uvCosine) - std::acos(worldCosine))
                    * 180.0 / std::numbers::pi;
                worstAngle = std::max(worstAngle, degrees);
                cornerAngles.push_back(degrees);
            }
            for (double cornerAngle : cornerAngles)
                angleErrors.push_back(cornerAngle);
            angleErrorsWorstCorner.push_back(worstAngle);
        }
        const auto percentile = [](std::vector<double>& values, double fraction) {
            if (values.empty())
                return 0.0;
            std::sort(values.begin(), values.end());
            const double position = fraction * (double)(values.size() - 1);
            const size_t low = (size_t)std::floor(position);
            const size_t high = (size_t)std::ceil(position);
            if (low == high)
                return values[low];
            const double weight = position - (double)low;
            return values[low] * (1.0 - weight) + values[high] * weight;
        };
        // R17: quad_metrics normalises each face's density by the *median* of the
        // ratios, not by the area-weighted mean.  On a layout whose big faces are
        // the stretched ones the two differ by 8-33%, which is what the field was
        // reading.  Both are computed: the aligned one under the shipped name, the
        // old one under areaDistP99AreaWeighted so a reader of the old number keeps
        // their history.
        if (!densityRatios.empty()) {
            std::vector<double> forMedian(densityRatios);
            const double medianDensity = percentile(forMedian, 0.5);
            if (medianDensity > 0.0) {
                std::vector<double> relative(densityRatios);
                for (double& ratio : relative)
                    ratio /= medianDensity;
                stats.areaDistP99 = percentile(relative, 0.99);
            }
        }
        if (totalUvArea > 0.0 && totalWorldArea > 0.0) {
            const double averageDensity = totalUvArea / totalWorldArea;
            if (averageDensity > 0.0) {
                std::vector<double> relative(densityRatios);
                for (double& ratio : relative)
                    ratio /= averageDensity;
                stats.areaDistP99AreaWeighted = percentile(relative, 0.99);
            }
        }
        stats.angleDistP99Deg = percentile(angleErrors, 0.99);
        stats.angleDistP99WorstCornerDeg = percentile(angleErrorsWorstCorner, 0.99);
        const auto coefficientOfVariation = [](const std::vector<double>& values) {
            if (values.empty())
                return 0.0;
            double sum = 0.0;
            for (const double value : values)
                sum += value;
            const double mean = sum / (double)values.size();
            if (!(mean > 0.0))
                return 0.0;
            double variance = 0.0;
            for (const double value : values)
                variance += (value - mean) * (value - mean);
            return std::sqrt(variance / (double)values.size()) / mean;
        };
        stats.texelCv = coefficientOfVariation(faceTexels);
        stats.texelCvArea = coefficientOfVariation(faceTexelAreas);
    }

    // Islands, seams and the texel budget, measured on the layout as written: the
    // same walk an outside tool runs over the file, so the two numbers agree.
    detail::measureUvLayoutTopology(faces, faceUvs, &stats);
    // With no chart id list, chart_count is the measured UV-connectivity count.
    if (faceCharts.empty())
        stats.chartCount = stats.islands;

    // Exactly the two conditions the field documents: area 0 (nothing laid out)
    // passes, because "is anything unwrapped" is the caller's question, asked
    // through area itself.
    // An empty layout is not bakeable either: "no overlap" over no texels is true
    // and useless, and a caller reading bakeable: true would try to bake nothing.
    stats.bakeable = stats.area > 1e-12 && stats.area <= 1.0 + 1e-6 && stats.overlapPct < 1.0;

    // Per-material tiles: each one is measured by the same function on its own
    // subset, so the numbers a baker checks against one texture are defined
    // exactly like the single-atlas ones above.
    if (nullptr != faceMaterialIds && faceMaterialIds->size() == faces.size()) {
        std::vector<int> materials(*faceMaterialIds);
        std::sort(materials.begin(), materials.end());
        materials.erase(std::unique(materials.begin(), materials.end()), materials.end());
        for (const int material : materials) {
            std::vector<std::vector<size_t>> subFaces;
            std::vector<std::vector<Vector2>> subUvs;
            for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
                if ((*faceMaterialIds)[faceIndex] != material)
                    continue;
                subFaces.push_back(faces[faceIndex]);
                subUvs.push_back(faceUvs[faceIndex]);
            }
            if (subFaces.empty())
                continue;
            const UvStats sub = collectUvStats(vertices, subFaces, subUvs, {});
            UvMaterialStats entry;
            entry.material = material;
            entry.faces = subFaces.size();
            entry.area = sub.area;
            entry.overlapPct = sub.overlapPct;
            entry.texelPerQuad = sub.texelPerQuad;
            entry.bakeable = sub.bakeable;
            stats.byMaterial.push_back(entry);
        }
        if (!stats.byMaterial.empty()) {
            double worstArea = 0.0;
            double worstOverlap = 0.0;
            double weakestTexel = std::numeric_limits<double>::max();
            bool allBakeable = true;
            for (const UvMaterialStats& entry : stats.byMaterial) {
                worstArea = std::max(worstArea, entry.area);
                worstOverlap = std::max(worstOverlap, entry.overlapPct);
                weakestTexel = std::min(weakestTexel, entry.texelPerQuad);
                allBakeable = allBakeable && entry.bakeable;
            }
            stats.area = worstArea;
            stats.overlapPct = worstOverlap;
            stats.texelPerQuad = weakestTexel == std::numeric_limits<double>::max() ? 0.0 : weakestTexel;
            stats.bakeable = allBakeable;
            stats.byMaterialSummary = true;
        }
    }
    return stats;
}

}
