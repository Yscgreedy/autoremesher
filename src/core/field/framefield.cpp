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
#include <AutoRemesher/FrameField>

#include <AutoRemesher/ConstrainedLeastSquares>
#include <AutoRemesher/FeatureGraph>
#include <AutoRemesher/SurfaceMesh>
#include <Eigen/Core>
#include <algorithm>
#include <array>
#include <cmath>
#include <core/base/environment.h>
#include <core/base/logging.h>
#include <cstdio>
#include <numbers>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>

namespace AutoRemesher {
namespace {
    constexpr double kSymmetry = 4.0;

    struct FacetTangentBasis {
        Vector3 tangent;
        Vector3 perpendicularTangent;
        Vector3 normal;
    };

    Vector3 normalizedOrFallback(const Vector3& vector, const Vector3& fallback)
    {
        return vector.length() <= 1e-12 ? fallback.normalized() : vector.normalized();
    }

    FacetTangentBasis createFacetTangentBasis(const SurfaceMesh& mesh, size_t face)
    {
        const Vector3 normal = normalizedOrFallback(mesh.faceNormal(face), Vector3(0, 0, 1));
        Vector3 tangent = mesh.edgeVector(3 * face);
        tangent = tangent - Vector3::dotProduct(tangent, normal) * normal;
        if (tangent.length() <= 1e-12) {
            tangent = std::fabs(normal.x()) < .9 ? Vector3(1, 0, 0) : Vector3(0, 1, 0);
            tangent = tangent - Vector3::dotProduct(tangent, normal) * normal;
        }
        tangent = normalizedOrFallback(tangent, Vector3(1, 0, 0));
        return { tangent, Vector3::crossProduct(normal, tangent), normal };
    }

    double tangentAngle(const Vector3& vector, const FacetTangentBasis& basis)
    {
        return std::atan2(Vector3::dotProduct(vector, basis.perpendicularTangent), Vector3::dotProduct(vector, basis.tangent));
    }

    void accumulateCurvatureTensor(std::array<double, 6>* tensor, const Vector3& edge, double dihedral)
    {
        const Vector3 unitEdge = normalizedOrFallback(edge, Vector3(1, 0, 0));
        const double weightedDihedral = edge.length() * dihedral;
        (*tensor)[0] += weightedDihedral * unitEdge.x() * unitEdge.x();
        (*tensor)[1] += weightedDihedral * unitEdge.x() * unitEdge.y();
        (*tensor)[2] += weightedDihedral * unitEdge.y() * unitEdge.y();
        (*tensor)[3] += weightedDihedral * unitEdge.x() * unitEdge.z();
        (*tensor)[4] += weightedDihedral * unitEdge.y() * unitEdge.z();
        (*tensor)[5] += weightedDihedral * unitEdge.z() * unitEdge.z();
    }

    Eigen::Matrix2d tangentTensor2x2(const std::array<double, 6>& tensor3, const FacetTangentBasis& basis)
    {
        const auto projectVec = [&](const Vector3& v) {
            return Vector3(
                tensor3[0] * v.x() + tensor3[1] * v.y() + tensor3[3] * v.z(),
                tensor3[1] * v.x() + tensor3[2] * v.y() + tensor3[4] * v.z(),
                tensor3[3] * v.x() + tensor3[4] * v.y() + tensor3[5] * v.z());
        };
        const Vector3 pu = projectVec(basis.tangent);
        const Vector3 pv = projectVec(basis.perpendicularTangent);
        Eigen::Matrix2d t2;
        t2(0, 0) = Vector3::dotProduct(basis.tangent, pu);
        t2(0, 1) = Vector3::dotProduct(basis.tangent, pv);
        t2(1, 0) = t2(0, 1);
        t2(1, 1) = Vector3::dotProduct(basis.perpendicularTangent, pv);
        return t2;
    }

    double dualEdgeWeight(double edgeLength, double areaF, double areaG)
    {
        const double denom = areaF + areaG;
        if (denom <= 1e-30)
            return 1.0;
        // Scale-invariant discrete dual coupling: equals 1.0 on equilateral triangles.
        const double w = (0.5 * std::sqrt(3.0)) * (edgeLength * edgeLength) / denom;
        return std::clamp(w, 0.2, 4.0);
    }
}

bool FrameField::create(const SurfaceMesh& mesh, double sharpEdgeDegrees,
    std::vector<Vector3>* field)
{
    return create(mesh, sharpEdgeDegrees, field, nullptr, nullptr, 1.0, nullptr);
}

bool FrameField::create(const SurfaceMesh& mesh, double sharpEdgeDegrees,
    std::vector<Vector3>* field,
    const std::vector<Vector3>* guideDirections,
    const std::vector<double>* guideWeights,
    double curvatureAnchorScale,
    const std::vector<double>* faceCurvatureAnchorScale,
    const FeatureGraph* featureGraph)
{
    if (nullptr == field || mesh.faceCount() == 0)
        return false;
    const size_t faces = mesh.faceCount();
    const size_t vertices = mesh.vertexCount();
    std::vector<FacetTangentBasis> facetBases(faces);
    std::vector<double> faceAreas(faces, 0.0);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, faces), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t faceIndex = range.begin(); faceIndex != range.end(); ++faceIndex) {
            facetBases[faceIndex] = createFacetTangentBasis(mesh, faceIndex);
            const Vector3 e0 = mesh.edgeVector(3 * faceIndex);
            const Vector3 e1 = mesh.edgeVector(3 * faceIndex + 1);
            faceAreas[faceIndex] = 0.5 * Vector3::crossProduct(e0, e1).length();
        }
    });

    double areaSum = 0.0;
    for (double a : faceAreas)
        areaSum += a;
    const double meanArea = areaSum > 0.0 ? areaSum / (double)faces : 1.0;
    std::vector<double> normFaceArea(faces, 1.0);
    for (size_t f = 0; f < faces; ++f)
        normFaceArea[f] = std::clamp(faceAreas[f] / meanArea, 0.05, 10.0);

    // Accumulate all sharp/boundary edges per face in 4-RoSy representation so
    // faces with multiple creases blend symmetrically instead of overwriting.
    std::vector<double> periodic(2 * faces, 0.0), certainty(faces, 0.0);
    std::vector<double> sharpDirCos(faces, 0.0), sharpDirSin(faces, 0.0), softCreaseWeight(faces, 0.0);
    std::vector<char> hardLocked(faces, 0);
    // Faces that own at least one crease edge get their field projected back onto
    // that crease after every block of smoothing (see the alignment loop below).
    std::vector<char> creaseTargetFaces(faces, 0);
    // A face whose creases disagree (coherence < 0.85) has no common direction: the
    // weighted sum is a compromise that no edge of the face actually runs along, so
    // it is not something the field can be projected onto without planting a kink.
    // Those faces are tracked so the projection can leave them to the solver.
    std::vector<char> conflictingCreases(faces, 0);

    const double sharpRadians = sharpEdgeDegrees * std::numbers::pi / 180.0;
    const double piMinusSharp = std::max(1e-6, std::numbers::pi - sharpRadians);
    for (size_t faceIndex = 0; faceIndex < faces; ++faceIndex) {
        double sumCos = 0.0;
        double sumSin = 0.0;
        double sumWeight = 0.0;
        size_t sharpCount = 0;
        for (size_t cornerIndex = 3 * faceIndex; cornerIndex < 3 * faceIndex + 3; ++cornerIndex) {
            const size_t oppositeCornerIndex = mesh.oppositeCorner(cornerIndex);
            const bool materialBoundary = mesh.isMaterialBoundary(cornerIndex);
            const double dihedral = oppositeCornerIndex == SurfaceMesh::npos ? std::numbers::pi : std::fabs(mesh.normalAngle(cornerIndex));
            if (oppositeCornerIndex != SurfaceMesh::npos && !materialBoundary && dihedral <= sharpRadians)
                continue;
            const Vector3 edgeVec = mesh.edgeVector(cornerIndex);
            const double edgeLen = edgeVec.length();
            if (edgeLen <= 1e-12)
                continue;
            const double angleScale = (oppositeCornerIndex == SurfaceMesh::npos || materialBoundary)
                ? 1.5
                : (1.0 + std::min(1.0, (dihedral - sharpRadians) / piMinusSharp));
            const double w = edgeLen * angleScale;
            const double fieldAngle = kSymmetry * tangentAngle(edgeVec, facetBases[faceIndex]);
            sumCos += w * std::cos(fieldAngle);
            sumSin += w * std::sin(fieldAngle);
            sumWeight += w;
            ++sharpCount;
        }
        if (sharpCount > 0 && sumWeight > 0.0) {
            const double resLen = std::hypot(sumCos, sumSin);
            if (resLen > 1e-12) {
                const double cu = sumCos / resLen;
                const double cv = sumSin / resLen;
                const double coherence = resLen / sumWeight;
                periodic[2 * faceIndex] = cu;
                periodic[2 * faceIndex + 1] = cv;
                sharpDirCos[faceIndex] = cu;
                sharpDirSin[faceIndex] = cv;
                creaseTargetFaces[faceIndex] = 1;
                if (1 == sharpCount || coherence >= 0.85) {
                    hardLocked[faceIndex] = 1;
                } else {
                    conflictingCreases[faceIndex] = 1;
                    softCreaseWeight[faceIndex] = 25.0 * coherence * normFaceArea[faceIndex];
                }
            }
        }
    }

    if (nullptr != featureGraph && !featureGraph->empty()) {
        const double searchRadius = 0.35 * std::sqrt(std::max(1e-24, meanArea * 2.0));
        const bool isHardSurfaceMode = sharpEdgeDegrees > 0.0 && sharpEdgeDegrees <= 48.0;
        const uint8_t boundaryMask = static_cast<uint8_t>(FeatureEdgeKind::MaterialBoundary)
            | static_cast<uint8_t>(FeatureEdgeKind::OpenBoundary);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, faces), [&](const tbb::blocked_range<size_t>& range) {
            for (size_t faceIndex = range.begin(); faceIndex != range.end(); ++faceIndex) {
                if (hardLocked[faceIndex] || softCreaseWeight[faceIndex] > 0.0)
                    continue;
                const auto tri = mesh.triangle(faceIndex);
                const Vector3 centroid = (mesh.position(tri[0]) + mesh.position(tri[1]) + mesh.position(tri[2])) / 3.0;
                FeatureQueryHit hit;
                if (!featureGraph->queryNearestSegment(centroid, searchRadius, &hit) || !hit.valid || hit.tangent.isZero())
                    continue;
                if (!isHardSurfaceMode && (hit.kindMask & boundaryMask) == 0)
                    continue;
                const Vector3& n = facetBases[faceIndex].normal;
                const Vector3 projTangent = hit.tangent - Vector3::dotProduct(hit.tangent, n) * n;
                if (projTangent.length() <= 0.5)
                    continue;
                const double fieldAngle = kSymmetry * tangentAngle(projTangent, facetBases[faceIndex]);
                const double cu = std::cos(fieldAngle);
                const double cv = std::sin(fieldAngle);
                const double proximity = std::max(0.0, 1.0 - std::sqrt(hit.distanceSquared) / searchRadius);
                const double weight = 4.0 * proximity * normFaceArea[faceIndex];
                if (weight > 0.0) {
                    softCreaseWeight[faceIndex] = weight;
                    sharpDirCos[faceIndex] = cu;
                    sharpDirSin[faceIndex] = cv;
                    periodic[2 * faceIndex] = cu;
                    periodic[2 * faceIndex + 1] = cv;
                    // This face has no sharp edge of its own: the graph segment is its
                    // only crease target, so it has to be a projection target too.
                    creaseTargetFaces[faceIndex] = 1;
                }
            }
        });
    }

    std::vector<double> vertexRingArea(vertices, 0.0);
    for (size_t faceIndex = 0; faceIndex < faces; ++faceIndex) {
        const auto& tri = mesh.triangle(faceIndex);
        const double thirdArea = faceAreas[faceIndex] / 3.0;
        vertexRingArea[tri[0]] += thirdArea;
        vertexRingArea[tri[1]] += thirdArea;
        vertexRingArea[tri[2]] += thirdArea;
    }

    std::vector<std::array<double, 6>> vertexTensor(vertices);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, vertexTensor.size()), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t vertexIndex = range.begin(); vertexIndex != range.end(); ++vertexIndex)
            vertexTensor[vertexIndex].fill(0.0);
    });
    for (size_t cornerIndex = 0; cornerIndex < mesh.cornerCount(); ++cornerIndex) {
        const size_t oppositeCornerIndex = mesh.oppositeCorner(cornerIndex);
        if (oppositeCornerIndex == SurfaceMesh::npos || oppositeCornerIndex < cornerIndex)
            continue;
        accumulateCurvatureTensor(&vertexTensor[mesh.cornerVertex(cornerIndex)], mesh.edgeVector(cornerIndex), mesh.normalAngle(cornerIndex));
        accumulateCurvatureTensor(&vertexTensor[mesh.cornerVertex(mesh.nextCorner(cornerIndex))], mesh.edgeVector(cornerIndex), mesh.normalAngle(cornerIndex));
    }
    for (size_t v = 0; v < vertices; ++v) {
        if (vertexRingArea[v] > 1e-30) {
            const double invArea = meanArea / std::max(vertexRingArea[v], 0.05 * meanArea);
            for (double& coeff : vertexTensor[v])
                coeff *= invArea;
        }
    }

    // One pass of feature-preserving bilateral filtering on the normalized vertex
    // curvature tensors: smooths high-frequency scan/sculpt noise without blurring
    // sharp anatomical ridges or hard edges.
    {
        std::vector<Vector3> vertexNormals(vertices);
        for (size_t faceIndex = 0; faceIndex < faces; ++faceIndex) {
            const auto& tri = mesh.triangle(faceIndex);
            const Vector3 weighted = facetBases[faceIndex].normal * faceAreas[faceIndex];
            vertexNormals[tri[0]] += weighted;
            vertexNormals[tri[1]] += weighted;
            vertexNormals[tri[2]] += weighted;
        }
        for (Vector3& vn : vertexNormals)
            vn.normalize();

        const double sharpRad = sharpEdgeDegrees > 0.0 ? sharpEdgeDegrees * (std::numbers::pi / 180.0) : -1.0;
        std::vector<uint8_t> vertexOnHardEdge(vertices, 0);
        for (size_t c = 0; c < mesh.cornerCount(); ++c) {
            const size_t opp = mesh.oppositeCorner(c);
            const bool isHard = (opp == SurfaceMesh::npos)
                || mesh.isMaterialBoundary(c)
                || (sharpRad > 0.0 && std::fabs(mesh.normalAngle(c)) >= sharpRad);
            if (isHard) {
                vertexOnHardEdge[mesh.cornerVertex(c)] = 1;
                vertexOnHardEdge[mesh.cornerVertex(mesh.nextCorner(c))] = 1;
            }
        }

        std::vector<std::array<double, 6>> filteredTensor = vertexTensor;
        tbb::parallel_for(tbb::blocked_range<size_t>(0, vertices), [&](const tbb::blocked_range<size_t>& range) {
            for (size_t v = range.begin(); v != range.end(); ++v) {
                if (vertexOnHardEdge[v] || vertexNormals[v].isZero())
                    continue;
                double selfNormSq = 0.0;
                for (size_t k = 0; k < 6; ++k)
                    selfNormSq += vertexTensor[v][k] * vertexTensor[v][k];
                const double twoSigmaSq = std::max(1e-12, 2.0 * (selfNormSq + 1e-6));

                std::array<double, 6> sumTensor {};
                double sumWeight = 0.0;
                for (const size_t c : mesh.cornersAroundVertex(v)) {
                    const size_t opp = mesh.oppositeCorner(c);
                    if (opp == SurfaceMesh::npos || mesh.isMaterialBoundary(c))
                        continue;
                    if (sharpRad > 0.0 && std::fabs(mesh.normalAngle(c)) >= sharpRad)
                        continue;
                    const size_t u = mesh.cornerVertex(mesh.nextCorner(c));
                    if (u >= vertices || vertexNormals[u].isZero())
                        continue;
                    if (Vector3::dotProduct(vertexNormals[v], vertexNormals[u]) <= 0.85)
                        continue;
                    double diffSq = 0.0;
                    for (size_t k = 0; k < 6; ++k) {
                        const double d = vertexTensor[u][k] - vertexTensor[v][k];
                        diffSq += d * d;
                    }
                    const double edgeLen = std::max(1e-9, mesh.edgeVector(c).length());
                    const double w = (1.0 / edgeLen) * std::exp(-diffSq / twoSigmaSq);
                    for (size_t k = 0; k < 6; ++k)
                        sumTensor[k] += w * vertexTensor[u][k];
                    sumWeight += w;
                }
                if (sumWeight > 0.0) {
                    const double invW = 1.0 / sumWeight;
                    for (size_t k = 0; k < 6; ++k)
                        filteredTensor[v][k] = 0.70 * vertexTensor[v][k] + 0.30 * (sumTensor[k] * invW);
                }
            }
        });
        vertexTensor.swap(filteredTensor);
    }

    tbb::parallel_for(tbb::blocked_range<size_t>(0, faces), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t faceIndex = range.begin(); faceIndex != range.end(); ++faceIndex)
            if (!hardLocked[faceIndex]) {
                std::array<double, 6> total {};
                for (size_t cornerIndex = 3 * faceIndex; cornerIndex < 3 * faceIndex + 3; ++cornerIndex)
                    for (size_t coefficientIndex = 0; coefficientIndex < 6; ++coefficientIndex)
                        total[coefficientIndex] += vertexTensor[mesh.cornerVertex(cornerIndex)][coefficientIndex];
                // Project into face tangent basis so normal components never contaminate principal angles.
                const Eigen::Matrix2d t2 = tangentTensor2x2(total, facetBases[faceIndex]);
                const double diff = t2(0, 0) - t2(1, 1);
                const double twiceOff = 2.0 * t2(0, 1);
                const double aniso = std::hypot(diff, twiceOff);
                if (aniso <= 1e-18)
                    continue;
                // Principal eigenvector lies at 0.5 * atan2(2*T01, T00 - T11), so 4*theta = 2*atan2(...).
                const double fieldAngle = 2.0 * std::atan2(twiceOff, diff);
                periodic[2 * faceIndex] = std::cos(fieldAngle);
                periodic[2 * faceIndex + 1] = std::sin(fieldAngle);
                certainty[faceIndex] = aniso;
            }
    });

    // Robust 95th-percentile normalization avoids single-sliver spikes drowning out smooth curvature cues.
    std::vector<double> nonzeroCertainties;
    nonzeroCertainties.reserve(faces);
    for (size_t f = 0; f < faces; ++f)
        if (!hardLocked[f] && certainty[f] > 0.0)
            nonzeroCertainties.push_back(certainty[f]);
    if (!nonzeroCertainties.empty()) {
        const size_t p95Idx = (nonzeroCertainties.size() - 1) * 95 / 100;
        std::nth_element(nonzeroCertainties.begin(), nonzeroCertainties.begin() + p95Idx, nonzeroCertainties.end());
        const double scaleCertainty = nonzeroCertainties[p95Idx];
        if (scaleCertainty > 0.0) {
            for (double& certaintyValue : certainty)
                certaintyValue = std::min(1.0, certaintyValue / scaleCertainty);
        }
    }

    const auto normalizePeriodic = [&]() {
        tbb::parallel_for(tbb::blocked_range<size_t>(0, faces), [&](const tbb::blocked_range<size_t>& range) {
            for (size_t faceIndex = range.begin(); faceIndex != range.end(); ++faceIndex) {
                const double periodicLength = std::hypot(periodic[2 * faceIndex], periodic[2 * faceIndex + 1]);
                if (periodicLength > 1e-30) {
                    periodic[2 * faceIndex] /= periodicLength;
                    periodic[2 * faceIndex + 1] /= periodicLength;
                } else {
                    periodic[2 * faceIndex] = 1.0;
                    periodic[2 * faceIndex + 1] = 0.0;
                }
            }
        });
    };

    normalizePeriodic();
    ConstrainedLeastSquares system(2 * faces);
    for (size_t f = 0; f < faces; ++f) {
        if (hardLocked[f]) {
            system.addConstraint({ { 2 * f, 1.0 } }, periodic[2 * f]);
            system.addConstraint({ { 2 * f + 1, 1.0 } }, periodic[2 * f + 1]);
        } else if (softCreaseWeight[f] > 0.0) {
            system.addEnergy({ { 2 * f, 1.0 } }, sharpDirCos[f], softCreaseWeight[f]);
            system.addEnergy({ { 2 * f + 1, 1.0 } }, sharpDirSin[f], softCreaseWeight[f]);
        }
    }
    for (size_t c = 0; c < mesh.cornerCount(); ++c) {
        const size_t other = mesh.oppositeCorner(c);
        if (other == SurfaceMesh::npos)
            continue;
        const size_t f = mesh.cornerFace(c), g = mesh.cornerFace(other);
        if (f < g)
            continue;
        const double transport = -kSymmetry * (tangentAngle(mesh.edgeVector(c), facetBases[g]) - tangentAngle(mesh.edgeVector(c), facetBases[f]));
        const double co = std::cos(transport), si = std::sin(transport);
        const double edgeLen = mesh.edgeVector(c).length();
        const double weight = dualEdgeWeight(edgeLen, faceAreas[f], faceAreas[g]);
        system.addEnergy({ { 2 * f, co }, { 2 * f + 1, si }, { 2 * g, -1.0 } }, 0.0, weight);
        system.addEnergy({ { 2 * f, -si }, { 2 * f + 1, co }, { 2 * g + 1, -1.0 } }, 0.0, weight);
    }

    // Gentle anchored curvature guidance + shift-invert unit-length mass term:
    // steers strong anatomical features without forcing spurious singularities in organic regions.
    // Anchoring strength sweep on body_clean@15k / head_clean@20k (same flags); the
    // scale below multiplies it, and the shipped point is the last row:
    // 0.05 -> head ring 5.8% / twist 36.5, 0.3 -> head ring 28.2% / valence_max 28,
    // 0.6 -> head ring 7.6% / twist 36.4, 1.0 -> head ring 23.8% / valence_max 14 /
    // body twist P95 22.7 deg.  Body stays at 100% ring throughout.
    const double kCurvatureStrength = 1.0 * std::max(0.0, curvatureAnchorScale);
    const bool hasPerFaceCurvatureAnchor = nullptr != faceCurvatureAnchorScale
        && faceCurvatureAnchorScale->size() == faces;
    constexpr double kUnitMassShift = 0.04;
    const bool hasGuideField = nullptr != guideDirections
        && nullptr != guideWeights
        && guideDirections->size() == faces
        && guideWeights->size() == faces;
    std::vector<std::pair<size_t, size_t>> massRows;
    massRows.reserve(faces);
    for (size_t f = 0; f < faces; ++f) {
        if (hardLocked[f])
            continue;
        const double curvSignal = std::max(0.0, certainty[f] - 0.15) / 0.85;
        const double faceCurvStrength = hasPerFaceCurvatureAnchor
            ? 1.0 * std::max(0.0, (*faceCurvatureAnchorScale)[f])
            : kCurvatureStrength;
        const double curvWeight = faceCurvStrength * normFaceArea[f] * curvSignal * curvSignal;
        if (curvWeight > 0.0) {
            system.addEnergy({ { 2 * f, 1.0 } }, periodic[2 * f], curvWeight);
            system.addEnergy({ { 2 * f + 1, 1.0 } }, periodic[2 * f + 1], curvWeight);
        }
        if (hasGuideField && (*guideWeights)[f] > 0.0) {
            Vector3 gVec = (*guideDirections)[f]
                - Vector3::dotProduct((*guideDirections)[f], facetBases[f].normal) * facetBases[f].normal;
            if (gVec.lengthSquared() > 1e-24) {
                const double gAngle = kSymmetry * tangentAngle(gVec, facetBases[f]);
                const double gw = (*guideWeights)[f] * normFaceArea[f];
                system.addEnergy({ { 2 * f, 1.0 } }, std::cos(gAngle), gw);
                system.addEnergy({ { 2 * f + 1, 1.0 } }, std::sin(gAngle), gw);
            }
        }
        const double massWeight = kUnitMassShift * normFaceArea[f];
        const size_t rowU = system.addEnergy({ { 2 * f, 1.0 } }, periodic[2 * f], massWeight);
        const size_t rowV = system.addEnergy({ { 2 * f + 1, 1.0 } }, periodic[2 * f + 1], massWeight);
        massRows.push_back({ rowU, rowV });
    }

    std::vector<double> solved;
    bool solveFailed = false;
    // One block of the smoothing iteration that used to run 15 times in a row.
    // It keeps its own convergence test, so a block that starts from a projected
    // field settles from there instead of re-converging the field it replaced.
    const auto smoothFieldBlock = [&](size_t iterations) {
        for (size_t iteration = 0; iteration < iterations; ++iteration) {
            size_t rowIndex = 0;
            for (size_t f = 0; f < faces; ++f)
                if (!hardLocked[f]) {
                    system.setEnergyRightHandSide(massRows[rowIndex].first, periodic[2 * f]);
                    system.setEnergyRightHandSide(massRows[rowIndex].second, periodic[2 * f + 1]);
                    ++rowIndex;
                }
            if (!system.solve(&solved)) {
                solveFailed = true;
                return;
            }
            std::vector<double> prev = periodic;
            periodic.swap(solved);
            normalizePeriodic();
            double maxDelta = 0.0;
            for (size_t f = 0; f < faces; ++f) {
                if (hardLocked[f])
                    continue;
                const double d = std::hypot(periodic[2 * f] - prev[2 * f], periodic[2 * f + 1] - prev[2 * f + 1]);
                if (d > maxDelta)
                    maxDelta = d;
            }
            if (maxDelta < 1e-4)
                return;
        }
    };

    // Feature-chain alignment belongs to the field, not to the parameterization's
    // integer pins: "the grid should follow this crease" is a statement about the
    // 4-RoSy field, while ConstraintU/V says "UV must step by an integer across
    // this edge", which is only consistent when the field already points along the
    // crease.  Encoding the first as the second is what forced whole charts to
    // warp around a crease they disagreed with.
    //
    // So the crease direction is re-imposed on the faces that own a crease edge,
    // and the strength of that alignment is only how many (smooth, project)
    // rounds there are -- an iteration count, not a weight.  The counts below
    // keep the total number of solves at the previous 15.
    constexpr size_t kFeatureAlignmentRounds = 3;
    constexpr size_t kSmoothingIterationsPerBlock = 5;
    // Which faces the projection is allowed to own is the whole question here: a
    // face with one crease direction can be projected onto it, and the projection
    // then says exactly what the mesh says.  A face whose creases disagree has no
    // common direction at all -- sharpDirCos/Sin is their weighted sum, a
    // compromise no edge of that face runs along -- so projecting onto it plants a
    // corner in the field rather than removing one.  Those faces are left to the
    // solver, and the trace reports both sets separately so the difference is
    // visible instead of being averaged away.
    const auto projectFieldOntoCreases = [&]() {
        tbb::parallel_for(tbb::blocked_range<size_t>(0, faces), [&](const tbb::blocked_range<size_t>& range) {
            for (size_t faceIndex = range.begin(); faceIndex != range.end(); ++faceIndex) {
                if (!creaseTargetFaces[faceIndex] || conflictingCreases[faceIndex])
                    continue;
                // The target is a unit 4-RoSy direction in this face's own basis,
                // so this lands on the nearest equivalent position of the crease
                // direction rather than rotating near it.
                periodic[2 * faceIndex] = sharpDirCos[faceIndex];
                periodic[2 * faceIndex + 1] = sharpDirSin[faceIndex];
            }
        });
    };
    // How far the smoothing pulls a crease face off its crease in one block, for
    // the two target sets separately.  On the faces the projection owns this is
    // the pull it has to undo (and the same pull the singularity pass applies
    // afterwards: a relocated singularity rewrites the field angle of a face, and
    // nothing here can see that pass).  On the conflicting faces the number is the
    // angle between their weighted-average target and their own field, which is a
    // property of the mesh -- no single crease direction exists there -- and the
    // reason those faces are not projected.
    const auto creaseResidualDegrees = [&](bool conflicting, double* meanDegrees) {
        double maximum = 0.0, sum = 0.0;
        size_t count = 0;
        for (size_t f = 0; f < faces; ++f) {
            if (!creaseTargetFaces[f] || (conflictingCreases[f] != 0) != conflicting)
                continue;
            const double cosine = std::clamp(periodic[2 * f] * sharpDirCos[f]
                    + periodic[2 * f + 1] * sharpDirSin[f],
                -1.0, 1.0);
            // The periodic representation carries 4x the field angle, so the
            // distance between two 4-RoSy directions is also 4x its angle.
            const double degrees = std::acos(cosine) * 180.0 / std::numbers::pi / kSymmetry;
            maximum = std::max(maximum, degrees);
            sum += degrees;
            ++count;
        }
        *meanDegrees = count > 0 ? sum / (double)count : 0.0;
        return maximum;
    };
    const bool traceFieldAlign = nullptr != getEnvironment("AR_TRACE_FIELD_ALIGN");
    for (size_t alignmentRound = 0; alignmentRound < kFeatureAlignmentRounds; ++alignmentRound) {
        smoothFieldBlock(kSmoothingIterationsPerBlock);
        if (solveFailed)
            return false;
        if (traceFieldAlign) {
            double meanProjected = 0.0, meanConflict = 0.0;
            const double maxProjected = creaseResidualDegrees(false, &meanProjected);
            const double maxConflict = creaseResidualDegrees(true, &meanConflict);
            char trace[384];
            std::snprintf(trace, sizeof(trace),
                "[field-align] round=%zu targets=%zu conflict=%zu projected-max-gap=%.2fdeg projected-mean-gap=%.2fdeg"
                " conflict-max-gap=%.2fdeg conflict-mean-gap=%.2fdeg\n",
                alignmentRound + 1, (size_t)std::count(creaseTargetFaces.begin(), creaseTargetFaces.end(), 1),
                (size_t)std::count(conflictingCreases.begin(), conflictingCreases.end(), 1),
                maxProjected, meanProjected, maxConflict, meanConflict);
            Log::write(Log::Debug, trace);
        }
        projectFieldOntoCreases();
    }
    field->resize(faces);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, faces), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t faceIndex = range.begin(); faceIndex != range.end(); ++faceIndex) {
            const double fieldAngle = std::atan2(periodic[2 * faceIndex + 1], periodic[2 * faceIndex]) / kSymmetry;
            (*field)[faceIndex] = std::cos(fieldAngle) * facetBases[faceIndex].tangent + std::sin(fieldAngle) * facetBases[faceIndex].perpendicularTangent;
        }
    });
    return true;
}

}
