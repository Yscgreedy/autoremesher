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
#ifndef AUTO_REMESHER_PARAMETERIZER_H
#define AUTO_REMESHER_PARAMETERIZER_H
#include <AutoRemesher/FeaturePolicy>
#include <AutoRemesher/MotionGuidance>
#include <AutoRemesher/Progress>
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <core/contract/budgetcalibration.h>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace AutoRemesher {

class FeatureGraph;

class Parameterizer {
public:
    Parameterizer(const std::vector<Vector3>* vertices,
        const std::vector<std::vector<size_t>>* triangles,
        const std::vector<Vector3>* triangleFieldVectors)
        : m_vertices(vertices)
        , m_triangles(triangles)
        , m_triangleFieldVectors(triangleFieldVectors)
    {
    }

    std::unique_ptr<std::vector<std::vector<Vector2>>> takeTriangleUvs()
    {
        return std::move(m_triangleUvs);
    }

    const std::vector<std::vector<Vector2>>& originalTriangleUvs() const
    {
        return m_originalTriangleUvs;
    }

    // Chart id per triangle, straight from the cover solve (see
    // QuadParameterizer::Result::triangleCharts).
    const std::vector<int>& triangleCharts() const
    {
        return m_triangleCharts;
    }

    const std::vector<Vector3>& singularVertexPositions() const
    {
        return m_singularVertexPositions;
    }

    const std::vector<size_t>& singularVertexIndices() const
    {
        return m_singularVertexIndices;
    }

    void setScaling(double scaling)
    {
        m_scaling = scaling;
    }

    void setGradientAdaptivity(double adaptivity)
    {
        m_adaptivity = adaptivity;
    }

    void setSharpEdgeDegrees(double degrees)
    {
        m_sharpEdgeDegrees = degrees;
    }

    // #230: the preset's feature policy; sharpEdgeDegrees only sets the angle.
    void setFeaturePolicy(FeaturePolicy policy)
    {
        m_featurePolicy = policy;
    }

    void setAnisotropy(double anisotropy)
    {
        m_anisotropy = anisotropy;
    }

    void setExternalFaceDensity(const std::vector<double>& density)
    {
        m_externalFaceDensity = density;
    }

    void setFaceMaterialIds(const std::vector<int>& materialIds)
    {
        m_faceMaterialIds = materialIds;
    }

    void setUsageIntent(UsageIntent intent)
    {
        m_usageIntent = intent;
    }

    void setFaceIntents(const std::vector<UsageIntent>& intents)
    {
        m_faceIntents = intents;
    }

    void setSkinningData(const SkinningData& skinning)
    {
        m_skinningData = skinning;
    }

    void setStructuralSeamCorners(const std::vector<char>& corners)
    {
        m_structuralSeamCorners = corners;
    }

    void setFeatureGraph(const FeatureGraph* featureGraph)
    {
        m_featureGraph = featureGraph;
    }

    // 0 keeps the historical "scale from the average edge length" behaviour.
    void setTargetQuadCount(size_t targetQuads)
    {
        m_targetQuadCount = targetQuads;
    }

    // 0 keeps the budget loop's policy; 1 spends one cover solve per island.
    void setMaximumCoverAttempts(int attempts)
    {
        m_maximumCoverAttempts = attempts;
    }

    // 0 = regularize both curl scale unknowns, 1 = pin the across-scale one so the
    // system is 2F instead of 3F.
    void setCurlMode(int mode)
    {
        m_curlMode = mode;
    }

    // How much of the cover's UV area is expected to survive extraction, and how
    // far off the budget may be before that assumption counts as stale.  It is an
    // input rather than a constant inside the cover so a run can be told what the
    // previous one measured.
    void setBudgetCalibration(const BudgetCalibration& calibration)
    {
        m_budgetCalibration = calibration;
    }

    // What the budget loop did during parameterize(): samples taken, which one
    // won, whether it diverged.  Empty summary when the budget path was not taken.
    const BudgetSummary& budgetSummary() const
    {
        return m_budgetSummary;
    }

    void setSingularitySimplification(bool simplify)
    {
        m_singularitySimplification = simplify;
    }

    void setMaximumSingularityPairDistance(size_t faceHops)
    {
        m_maximumSingularityPairDistance = faceHops;
    }

    void setProgressHandler(ProgressHandler progressHandler)
    {
        m_progressHandler = std::move(progressHandler);
    }

    bool parameterize();

private:
    const std::vector<Vector3>* m_vertices = nullptr;
    const std::vector<std::vector<size_t>>* m_triangles = nullptr;
    const std::vector<Vector3>* m_triangleFieldVectors = nullptr;
    const FeatureGraph* m_featureGraph = nullptr;
    std::unique_ptr<std::vector<std::vector<Vector2>>> m_triangleUvs;
    std::vector<Vector3> m_singularVertexPositions;
    std::vector<size_t> m_singularVertexIndices;
    std::vector<std::vector<Vector2>> m_originalTriangleUvs;
    std::vector<int> m_triangleCharts;
    std::vector<double> m_externalFaceDensity;
    std::vector<int> m_faceMaterialIds;
    UsageIntent m_usageIntent = UsageIntent::Default;
    std::vector<UsageIntent> m_faceIntents;
    SkinningData m_skinningData;
    std::vector<char> m_structuralSeamCorners;
    double m_scaling = 1.0;
    double m_adaptivity = 0.5;
    double m_sharpEdgeDegrees = 90.0;
    FeaturePolicy m_featurePolicy = FeaturePolicy::Organic;
    double m_anisotropy = 1.0;
    double m_maxAspectRatio = 2.3;
    bool m_singularitySimplification = true;
    size_t m_targetQuadCount = 0;
    int m_maximumCoverAttempts = 0;
    int m_curlMode = 0;
    size_t m_maximumSingularityPairDistance = 6;
    BudgetCalibration m_budgetCalibration;
    BudgetSummary m_budgetSummary;
    ProgressHandler m_progressHandler;

    std::vector<double> computeFaceScalingField(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& triangles,
        const std::vector<Vector3>& vertexNormals,
        const std::vector<std::vector<size_t>>& faceAroundVertexMap) const;
};

}

#endif
