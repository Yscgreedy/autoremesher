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
#include <AutoRemesher/ConstrainedLeastSquares>
#include <AutoRemesher/FeatureGraph>
#include <AutoRemesher/FrameField>
#include <AutoRemesher/Parameterizer>
#include <AutoRemesher/QuadParameterizer>
#include <AutoRemesher/SingularitySimplifier>
#include <AutoRemesher/SurfaceMesh>
#include <algorithm>
#include <cmath>
#include <core/base/logging.h>
#include <iostream>
#include <limits>
#include <map>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <set>
#include <sstream>
#include <utility>

namespace AutoRemesher {

namespace {

    std::vector<double> smoothLogScalingField(const SurfaceMesh& mesh,
        const std::vector<double>& desiredFaceScaling,
        double fitting)
    {
        const size_t vertexCount = mesh.vertexCount(), faceCount = mesh.faceCount();
        if (vertexCount == 0 || faceCount == 0 || desiredFaceScaling.size() != faceCount)
            return desiredFaceScaling;

        std::vector<double> cotanWeight(mesh.cornerCount(), 0.0);
        std::vector<double> faceArea(faceCount, 0.0);
        for (size_t f = 0; f < faceCount; ++f) {
            for (size_t l = 0; l < 3; ++l) {
                const size_t c = 3 * f + l;
                const Vector3 first = mesh.edgeVector(c);
                const Vector3 second = -mesh.edgeVector(mesh.previousCorner(c));
                const double cross = Vector3::crossProduct(first, second).length();
                const double dot = Vector3::dotProduct(first, second);
                if (cross > 1e-20)
                    cotanWeight[mesh.nextCorner(c)] = 0.5 * dot / cross;
                faceArea[f] += cross / 6.0;
            }
        }

        double totalArea = 0.0;
        std::vector<double> desiredVertexScaling(vertexCount, 0.0), vertexAreaSum(vertexCount, 0.0);
        for (size_t f = 0; f < faceCount; ++f) {
            totalArea += faceArea[f];
            const double logScaling = std::log(std::max(1e-6, desiredFaceScaling[f]));
            for (size_t l = 0; l < 3; ++l) {
                const size_t v = mesh.cornerVertex(3 * f + l);
                desiredVertexScaling[v] += faceArea[f] * logScaling;
                vertexAreaSum[v] += faceArea[f];
            }
        }
        if (totalArea <= 1e-20)
            return desiredFaceScaling;
        const double meanVertexMass = totalArea / double(vertexCount);
        for (size_t v = 0; v < vertexCount; ++v)
            desiredVertexScaling[v] = vertexAreaSum[v] > 0.0 ? desiredVertexScaling[v] / vertexAreaSum[v] : 0.0;

        ConstrainedLeastSquares system(vertexCount);
        for (size_t c = 0; c < mesh.cornerCount(); ++c) {
            const size_t opposite = mesh.oppositeCorner(c);
            if (opposite == SurfaceMesh::npos || opposite < c)
                continue;
            const double weight = std::max(0.0, cotanWeight[c] + cotanWeight[opposite]);
            if (weight <= 0.0)
                continue;
            system.addEnergy({ { mesh.cornerVertex(c), 1.0 },
                                 { mesh.cornerVertex(mesh.nextCorner(c)), -1.0 } },
                0.0, weight);
        }
        for (size_t v = 0; v < vertexCount; ++v) {
            const double mass = vertexAreaSum[v] > 0.0
                ? (vertexAreaSum[v] / 3.0) / std::max(1e-20, meanVertexMass)
                : 1e-6;
            system.addEnergy({ { v, 1.0 } }, desiredVertexScaling[v], fitting * mass);
        }

        std::vector<double> logScaling;
        if (!system.solve(&logScaling) || logScaling.size() != vertexCount)
            return desiredFaceScaling;

        std::vector<double> result(faceCount, 1.0);
        for (size_t f = 0; f < faceCount; ++f) {
            double total = 0.0;
            for (size_t l = 0; l < 3; ++l)
                total += logScaling[mesh.cornerVertex(3 * f + l)];
            result[f] = total / 3.0;
        }
        double solvedDensity = 0.0, desiredDensity = 0.0;
        for (size_t f = 0; f < faceCount; ++f) {
            solvedDensity += faceArea[f] * std::exp(-2.0 * result[f]);
            desiredDensity += faceArea[f] / (desiredFaceScaling[f] * desiredFaceScaling[f]);
        }
        if (solvedDensity > 0.0 && desiredDensity > 0.0) {
            const double shift = 0.5 * std::log(solvedDensity / desiredDensity);
            for (double& value : result)
                value -= shift;
        }
        for (double& value : result)
            value = std::clamp(std::exp(value), 0.3, 3.0);
        return result;
    }

    inline double quadraticForm(const double* T, const Vector3& t)
    {
        return T[0] * t.x() * t.x() + T[2] * t.y() * t.y() + T[5] * t.z() * t.z()
            + 2.0 * (T[1] * t.x() * t.y() + T[3] * t.x() * t.z() + T[4] * t.y() * t.z());
    }

    void computeFaceAnisotropyField(const SurfaceMesh& mesh,
        const std::vector<Vector3>& field, double anisotropy, double maxAspectRatio,
        std::vector<double>* scalingU, std::vector<double>* scalingV)
    {
        scalingU->assign(mesh.faceCount(), 1.0);
        scalingV->assign(mesh.faceCount(), 1.0);
        if (anisotropy <= 0.0 || maxAspectRatio <= 1.0 || field.size() != mesh.faceCount())
            return;
        std::vector<double> tensor(mesh.vertexCount() * 6, 0.0);
        std::vector<std::vector<size_t>> neighbors(mesh.vertexCount());
        for (size_t c = 0; c < mesh.cornerCount(); ++c) {
            const size_t mate = mesh.oppositeCorner(c);
            if (mate == SurfaceMesh::npos || mate < c)
                continue;
            const Vector3 edge = mesh.edgeVector(c);
            const double length = edge.length();
            if (length <= 0.0)
                continue;
            const Vector3 d = edge / length;
            const double weight = length * mesh.normalAngle(c);
            const double contribution[6] = { weight * d.x() * d.x(), weight * d.x() * d.y(), weight * d.y() * d.y(), weight * d.x() * d.z(), weight * d.y() * d.z(), weight * d.z() * d.z() };
            const size_t a = mesh.cornerVertex(c), b = mesh.cornerVertex(mesh.nextCorner(c));
            for (size_t i = 0; i < 6; ++i) {
                tensor[6 * a + i] += contribution[i];
                tensor[6 * b + i] += contribution[i];
            }
        }
        for (size_t c = 0; c < mesh.cornerCount(); ++c) {
            const size_t a = mesh.cornerVertex(c), b = mesh.cornerVertex(mesh.nextCorner(c));
            neighbors[a].push_back(b);
            neighbors[b].push_back(a);
        }
        std::vector<double> smoothed(tensor.size());
        for (size_t pass = 0; pass < 12; ++pass) {
            for (size_t v = 0; v < mesh.vertexCount(); ++v) {
                if (neighbors[v].empty()) {
                    for (size_t i = 0; i < 6; ++i)
                        smoothed[6 * v + i] = tensor[6 * v + i];
                    continue;
                }
                for (size_t i = 0; i < 6; ++i) {
                    double average = 0;
                    for (size_t n : neighbors[v])
                        average += tensor[6 * n + i];
                    smoothed[6 * v + i] = .5 * tensor[6 * v + i] + .5 * average / neighbors[v].size();
                }
            }
            tensor.swap(smoothed);
        }
        std::vector<double> alongU(mesh.faceCount()), alongV(mesh.faceCount());
        double total = 0;
        for (size_t f = 0; f < mesh.faceCount(); ++f) {
            double T[6] = {};
            for (size_t l = 0; l < 3; ++l) {
                const size_t v = mesh.cornerVertex(3 * f + l);
                for (size_t i = 0; i < 6; ++i)
                    T[i] += tensor[6 * v + i];
            }
            const Vector3 n = mesh.faceNormal(f), b = field[f].normalized(), bt = Vector3::crossProduct(n, b);
            alongU[f] = std::fabs(quadraticForm(T, bt));
            alongV[f] = std::fabs(quadraticForm(T, b));
            total += alongU[f] + alongV[f];
        }
        if (total <= 0)
            return;
        const double floor = .001 * total / (2.0 * mesh.faceCount()), maxRho = std::sqrt(maxAspectRatio);
        for (size_t f = 0; f < mesh.faceCount(); ++f) {
            double rho = std::pow((alongV[f] + floor) / (alongU[f] + floor), .25);
            rho = std::pow(rho, anisotropy);
            rho = std::clamp(rho, 1.0 / maxRho, maxRho);
            (*scalingU)[f] = rho;
            (*scalingV)[f] = 1.0 / rho;
        }
    }

}

std::vector<double> Parameterizer::computeFaceScalingField(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles,
    const std::vector<Vector3>& vertexNormals,
    const std::vector<std::vector<size_t>>& faceAroundVertexMap) const
{
    std::vector<double> faceScaling(triangles.size(), 1.0);
    if (m_adaptivity <= 0.0 || vertices.empty())
        return faceScaling;

    std::vector<double> vertexCurvature(vertices.size(), 0.0);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, vertices.size()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t v = range.begin(); v != range.end(); ++v) {
                const auto& facesAroundVertex = faceAroundVertexMap[v];
                if (facesAroundVertex.empty())
                    continue;
                const auto& normalV = vertexNormals[v];
                double weightedCurvature = 0.0;
                double totalWeight = 0.0;
                for (const auto& faceIndex : facesAroundVertex) {
                    for (const auto& u : triangles[faceIndex]) {
                        if (u == v)
                            continue;
                        double distance = (vertices[u] - vertices[v]).length();
                        if (distance <= 1e-12 || vertexNormals[u].lengthSquared() <= 1e-12)
                            continue;
                        double cosAngle = Vector3::dotProduct(normalV, vertexNormals[u]);
                        cosAngle = std::clamp(cosAngle, -1.0, 1.0);
                        weightedCurvature += std::acos(cosAngle);
                        totalWeight += distance;
                    }
                }
                if (totalWeight > 1e-12)
                    vertexCurvature[v] = weightedCurvature / totalWeight;
            }
        });

    std::vector<double> nonZeroCurvatures;
    nonZeroCurvatures.reserve(vertexCurvature.size());
    for (double curvature : vertexCurvature)
        if (curvature > 1e-12)
            nonZeroCurvatures.push_back(curvature);
    if (nonZeroCurvatures.empty())
        return faceScaling;
    const size_t refIdx = (nonZeroCurvatures.size() - 1) * 3 / 4;
    std::nth_element(nonZeroCurvatures.begin(), nonZeroCurvatures.begin() + refIdx, nonZeroCurvatures.end());
    const double referenceCurvature = std::max(1e-12, nonZeroCurvatures[refIdx]);

    const double minRatio = 0.3;
    const double maxRatio = 3.0;
    tbb::parallel_for(tbb::blocked_range<size_t>(0, triangles.size()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t i = range.begin(); i != range.end(); ++i) {
                const auto& triangle = triangles[i];
                double faceCurvature = 0.0;
                for (const auto& v : triangle)
                    faceCurvature += vertexCurvature[v];
                faceCurvature /= triangle.size();
                double normalized = std::min(4.0, faceCurvature / referenceCurvature);
                if (normalized < 1e-3)
                    normalized = 1e-3;
                double multiplier = std::clamp(std::pow(normalized, -m_adaptivity), minRatio, maxRatio);
                faceScaling[i] = multiplier;
            }
        });

    return faceScaling;
}

bool Parameterizer::parameterize()
{
#if AUTO_REMESHER_DEV
    {
        FILE* fp = fopen("debug-input-for-parameterization.obj", "wb");
        for (size_t i = 0; i < m_vertices->size(); ++i) {
            const auto& vertex = (*m_vertices)[i];
            fprintf(fp, "v %f %f %f\n", vertex[0], vertex[1], vertex[2]);
        }
        for (size_t i = 0; i < m_triangles->size(); ++i) {
            const auto& indices = (*m_triangles)[i];
            fprintf(fp, "f %zu %zu %zu\n", indices[0] + 1, indices[1] + 1, indices[2] + 1);
        }
        fclose(fp);
    }
#endif

    // The fractions below are the measured share of parameterization each step
    // costs; "Solving quad cover" dominates, so the bar has to keep moving
    // through it rather than sitting still until it finishes.
    const auto report = [this](float fraction, const char* name) {
        if (m_progressHandler)
            m_progressHandler(fraction, name);
    };

    report(0.0f, "Computing vertex normals");
    std::vector<Vector3> vertexNormals(m_vertices->size());
    {
        std::vector<Vector3> faceNormals(m_triangles->size());
        std::vector<double> faceAreas(m_triangles->size(), 0.0);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, m_triangles->size()),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t i = range.begin(); i != range.end(); ++i) {
                    const auto& it = (*m_triangles)[i];
                    faceAreas[i] = Vector3::area(
                        (*m_vertices)[it[0]], (*m_vertices)[it[1]], (*m_vertices)[it[2]]);
                    faceNormals[i] = Vector3::normal(
                        (*m_vertices)[it[0]], (*m_vertices)[it[1]], (*m_vertices)[it[2]]);
                }
            });
        for (size_t i = 0; i < m_triangles->size(); ++i) {
            const auto& it = (*m_triangles)[i];
            const Vector3 weightedNormal = faceNormals[i] * std::max(1e-20, faceAreas[i]);
            vertexNormals[it[0]] += weightedNormal;
            vertexNormals[it[1]] += weightedNormal;
            vertexNormals[it[2]] += weightedNormal;
        }
        tbb::parallel_for(tbb::blocked_range<size_t>(0, vertexNormals.size()),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t i = range.begin(); i != range.end(); ++i)
                    vertexNormals[i].normalize();
            });
    }

    report(0.01f, "Computing scaling field");
    std::vector<std::vector<size_t>> faceAroundVertexMap(m_vertices->size());
    for (size_t i = 0; i < m_triangles->size(); ++i) {
        const auto& it = (*m_triangles)[i];
        faceAroundVertexMap[it[0]].push_back(i);
        faceAroundVertexMap[it[1]].push_back(i);
        faceAroundVertexMap[it[2]].push_back(i);
    }

    std::vector<double> faceScalingField = computeFaceScalingField(*m_vertices,
        *m_triangles, vertexNormals, faceAroundVertexMap);
    const bool hasExternalDensity = m_externalFaceDensity.size() == m_triangles->size() && !m_externalFaceDensity.empty();
    if (hasExternalDensity) {
        for (size_t f = 0; f < faceScalingField.size(); ++f) {
            const double density = std::clamp(m_externalFaceDensity[f], 0.25, 4.0);
            faceScalingField[f] = std::clamp(faceScalingField[f] / std::sqrt(density), 0.25, 4.0);
        }
    }

    FrameField field;
    std::vector<double> faceScalingU(m_triangles->size(), 1.0);
    std::vector<double> faceScalingV(m_triangles->size(), 1.0);
    size_t singularityBefore = 0;
    size_t singularityAfter = 0;
    size_t cancelledPairs = 0;
    {
        report(0.02f, "Building surface topology");
        // The parameterization pipeline uses the triangle/corner mesh;
        // no attribute-backed interchange mesh is constructed.
        SurfaceMesh topology(*m_vertices, *m_triangles);
        if (topology.faceCount() != m_triangles->size()) {
            Log::write(Log::Normal, "Topology rejected a non-triangle face\n");
            return false;
        }
        if (m_faceMaterialIds.size() == topology.faceCount())
            topology.setFaceMaterialIds(m_faceMaterialIds);

        const MotionGuidanceOptions guidanceOptions {
            .sharpEdgeDegrees = m_sharpEdgeDegrees,
            .structuralSeamCorners = m_structuralSeamCorners.size() == topology.cornerCount()
                ? &m_structuralSeamCorners
                : nullptr,
            .faceIntents = m_faceIntents.size() == topology.faceCount()
                ? &m_faceIntents
                : nullptr,
        };
        const MotionGuidanceFields guidance = MotionGuidance::compute(
            topology,
            m_usageIntent,
            m_skinningData.valid(topology.vertexCount()) ? &m_skinningData : nullptr,
            guidanceOptions);

        report(0.03f, "Solving frame field");
        // Topology, field, and quad cover form the complete active path.
        std::vector<Vector3> initialField;
        if (nullptr != m_triangleFieldVectors) {
            initialField = *m_triangleFieldVectors;
        } else if (!FrameField::create(topology, m_sharpEdgeDegrees,
                       &initialField,
                       guidance.active ? &guidance.guideDirections : nullptr,
                       guidance.active ? &guidance.guideWeights : nullptr,
                       guidance.active ? guidance.curvatureAnchorScale : 1.0,
                       (guidance.active && guidance.faceCurvatureAnchorScale.size() == topology.faceCount())
                           ? &guidance.faceCurvatureAnchorScale
                           : nullptr,
                       m_featureGraph,
                       m_featurePolicy)) {
            Log::write(Log::Normal, "Frame field solve failed\n");
            return false;
        }
        if (initialField.size() != topology.faceCount()) {
            Log::write(Log::Normal, "Frame field has the wrong face count\n");
            return false;
        }

        field = FrameField(topology, std::move(initialField));

        SingularitySimplifier simplifier(topology, field);
        if (m_singularitySimplification) {
            report(0.17f, "Simplifying singularities");
            simplifier.setSharpEdgeDegrees(m_sharpEdgeDegrees);
            simplifier.setMaximumPairDistance(m_maximumSingularityPairDistance);
            std::vector<double> vertexPenalty(topology.vertexCount(), 0.0);
            if (guidance.active && guidance.vertexSingularityPenalty.size() == topology.vertexCount())
                vertexPenalty = guidance.vertexSingularityPenalty;
            if (m_sharpEdgeDegrees > 0.0 && isHardSurface(m_featurePolicy)) {
                const double sharpRad = m_sharpEdgeDegrees * (std::numbers::pi / 180.0);
                std::vector<uint8_t> isFeatureV(topology.vertexCount(), 0);
                double edgeLenSum = 0.0;
                size_t edgeLenCount = 0;
                for (size_t c = 0; c < topology.cornerCount(); ++c) {
                    const double len = topology.edgeVector(c).length();
                    if (len > 0.0) {
                        edgeLenSum += len;
                        ++edgeLenCount;
                    }
                    const size_t opp = topology.oppositeCorner(c);
                    const bool isFeat = (opp == SurfaceMesh::npos)
                        || topology.isMaterialBoundary(c)
                        || std::fabs(topology.normalAngle(c)) >= sharpRad;
                    if (isFeat) {
                        isFeatureV[topology.cornerVertex(c)] = 1;
                        isFeatureV[topology.cornerVertex(topology.nextCorner(c))] = 1;
                    }
                }
                const double meanEdgeLen = edgeLenCount > 0 ? edgeLenSum / (double)edgeLenCount : 0.0;
                const bool hasFg = (nullptr != m_featureGraph && !m_featureGraph->empty() && meanEdgeLen > 0.0);
                for (size_t v = 0; v < topology.vertexCount(); ++v) {
                    if (isFeatureV[v]) {
                        vertexPenalty[v] = std::max(vertexPenalty[v], 0.85);
                    } else if (hasFg) {
                        FeatureQueryHit hit;
                        if (m_featureGraph->queryNearestSegment(topology.position(v), 0.5 * meanEdgeLen, &hit) && hit.valid) {
                            isFeatureV[v] = 1;
                            vertexPenalty[v] = std::max(vertexPenalty[v], 0.85);
                        }
                    }
                }
                for (size_t v = 0; v < topology.vertexCount(); ++v) {
                    if (!isFeatureV[v])
                        continue;
                    for (const size_t c : topology.cornersAroundVertex(v)) {
                        const size_t u = topology.cornerVertex(topology.nextCorner(c));
                        if (u < vertexPenalty.size() && !isFeatureV[u])
                            vertexPenalty[u] = std::max(vertexPenalty[u], 0.45);
                    }
                }
            }
            if (std::any_of(vertexPenalty.begin(), vertexPenalty.end(), [](double w) { return w > 0.0; }))
                simplifier.setVertexPenaltyWeights(vertexPenalty);
            simplifier.simplify();
        }
        singularityBefore = simplifier.singularityCountBefore();
        singularityAfter = simplifier.singularityCountAfter();
        cancelledPairs = simplifier.cancelledPairCount();

        bool hasGuidanceDensity = false;
        if (guidance.active && guidance.faceDensityMultipliers.size() == faceScalingField.size()) {
            for (size_t f = 0; f < faceScalingField.size(); ++f) {
                const double mult = std::clamp(guidance.faceDensityMultipliers[f], 0.25, 4.0);
                if (std::fabs(mult - 1.0) > 1e-4)
                    hasGuidanceDensity = true;
                faceScalingField[f] = std::clamp(faceScalingField[f] / std::sqrt(mult), 0.25, 4.0);
            }
        }

        if (m_adaptivity > 0.0 || hasExternalDensity || hasGuidanceDensity)
            faceScalingField = smoothLogScalingField(topology, faceScalingField, hasExternalDensity ? 4.0 : (hasGuidanceDensity ? 1.5 : 0.2));

        const bool forceIso = guidance.active && guidance.forceIsotropic;
        const double effectiveAniso = forceIso ? 0.0
                                               : (guidance.active ? std::max(m_anisotropy, guidance.minimumAnisotropy) : m_anisotropy);
        if (effectiveAniso > 0.0) {
            report(0.26f, "Computing anisotropy field");
            computeFaceAnisotropyField(topology, field.faceDirections(),
                effectiveAniso, m_maxAspectRatio, &faceScalingU, &faceScalingV);
            if (guidance.active && guidance.faceAnisotropyScale.size() == faceScalingU.size()) {
                for (size_t f = 0; f < faceScalingU.size(); ++f) {
                    const double scale = std::clamp(guidance.faceAnisotropyScale[f], 0.0, 1.5);
                    const double rho = std::pow(faceScalingU[f], scale);
                    faceScalingU[f] = rho;
                    faceScalingV[f] = 1.0 / rho;
                }
            }
        }
    }
    // The cover solve is the longest single step here, so it reports its own
    // sub-steps from 0.28 onwards rather than going quiet until it finishes.
    ProgressHandler coverProgress;
    if (m_progressHandler) {
        coverProgress = [this](float fraction, const char* name) {
            m_progressHandler(0.28f + (0.99f - 0.28f) * fraction, name);
        };
    }
    QuadParameterizer::Result cover;
    // The budget loop's samples are asked for here: they are the only evidence of
    // whether the target quads promise was reachable, and the extraction
    // efficiency they measured is what a later run needs to be told.
    QuadParameterizer::CoverBudgetReport coverBudget;
    if (!QuadParameterizer::parameterize(QuadParameterizer::ParameterizeRequest {
            .vertices = m_vertices,
            .triangles = m_triangles,
            .guidance = &field.faceDirections(),
            .scaling = m_scaling,
            .hardEdgeDegrees = m_sharpEdgeDegrees,
            .featurePolicy = m_featurePolicy,
            .result = &cover,
            .faceScaling = &faceScalingField,
            .faceScalingU = &faceScalingU,
            .faceScalingV = &faceScalingV,
            .targetQuadCount = m_targetQuadCount,
            .progressHandler = coverProgress ? &coverProgress : nullptr,
            .budgetReport = &coverBudget,
            .calibration = m_budgetCalibration,
            .maximumCoverAttempts = m_maximumCoverAttempts,
            .curlMode = m_curlMode,
            .faceMaterialIds = m_faceMaterialIds.size() == m_triangles->size() ? &m_faceMaterialIds : nullptr,
            .featureGraph = m_featureGraph,
        })) {
        Log::write(Log::Normal, "Quad cover solve failed\n");
        return false;
    }
    {
        m_budgetSummary = BudgetSummary();
        // The injectivity diagnostics are not part of the budget promise, so they
        // are copied whether or not this island took the budget path: a run without
        // --target-quads still has folds, and the report should still be able to
        // say whether the polish was allowed to look (#220 stage 1).
        m_budgetSummary.polish = coverBudget.polish;
        m_budgetSummary.seam = coverBudget.seam;
        if (m_targetQuadCount > 0 && !coverBudget.attempts.empty()) {
            m_budgetSummary.present = true;
            m_budgetSummary.efficiency = coverBudget.extractionEfficiency;
            m_budgetSummary.tolerancePct = coverBudget.tolerancePct;
            m_budgetSummary.source = coverBudget.calibrationSource;
            m_budgetSummary.requested = m_targetQuadCount;
            m_budgetSummary.diverged = coverBudget.diverged;
            m_budgetSummary.clamped = coverBudget.clamped;
            m_budgetSummary.attemptsRequested = coverBudget.attemptsRequested;
            m_budgetSummary.attemptsAllowed = coverBudget.attemptsAllowed;
            m_budgetSummary.attempts.reserve(coverBudget.attempts.size());
            for (const auto& attempt : coverBudget.attempts) {
                BudgetAttemptSummary sample;
                sample.scale = attempt.scale;
                sample.uvArea = attempt.uvArea;
                sample.boundaryLoss = attempt.boundaryLoss;
                sample.predicted = attempt.predicted;
                sample.error = attempt.error;
                sample.used = attempt.used;
                m_budgetSummary.attempts.push_back(sample);
                if (attempt.used) {
                    m_budgetSummary.predicted = (size_t)std::llround(attempt.predicted);
                    // The area the winning solve covered, kept for the report: the
                    // extraction yield is measured against it next to the count.
                    m_budgetSummary.uvArea = attempt.uvArea;
                }
            }
        }
    }
    report(0.99f, "Collecting singularities");
    m_originalTriangleUvs = cover.triangleUvs;
    m_triangleUvs = std::make_unique<std::vector<std::vector<Vector2>>>(std::move(cover.triangleUvs));
    m_triangleCharts = std::move(cover.triangleCharts);
    m_singularVertexPositions.clear();
    m_singularVertexIndices.clear();
    for (const size_t v : cover.singularVertices) {
        if (v >= m_vertices->size())
            continue;
        m_singularVertexPositions.push_back((*m_vertices)[v]);
        m_singularVertexIndices.push_back(v);
    }
    if (cancelledPairs > 0) {
        std::ostringstream message;
        message << "Simplified cross field singularities: "
                << singularityBefore << " -> "
                << singularityAfter << " ("
                << cancelledPairs << " pair(s) cancelled)\n";
        Log::write(Log::Debug, message.str());
    }
    report(1.0f, "");
    return true;
}

}
