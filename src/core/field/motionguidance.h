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
#ifndef AUTO_REMESHER_MOTION_GUIDANCE_H
#define AUTO_REMESHER_MOTION_GUIDANCE_H

#include <AutoRemesher/Vector3>
#include <array>
#include <cstddef>
#include <string>
#include <vector>

namespace AutoRemesher {

class SurfaceMesh;

enum class UsageIntent {
    Default = 0,
    StaticDetail = 1,
    RiggedDeform = 2,
    ClothSim = 3
};

struct SkinningData {
    std::vector<Vector3> boneDirections;
    std::vector<std::array<int, 4>> vertexJoints;
    std::vector<std::array<double, 4>> vertexWeights;
    // Optional influences five to eight per vertex, the glTF JOINTS_1/WEIGHTS_1
    // set: a face binding, a finger fan or a layered skirt needs 5-8 bones, and
    // glTF stores the surplus as a second set rather than a wider first one.
    // Empty means "one set only", which is every rig the importer saw before
    // #105; both vectors are then simply absent and every reader of the first
    // set is unaffected.  A loader that fills them fills both, for every vertex.
    std::vector<std::array<int, 4>> vertexJoints2;
    std::vector<std::array<double, 4>> vertexWeights2;
    // Optional identity of each joint slot, in the same order as
    // boneDirections: the node name and the bind-pose position.  A GLB loader
    // fills them so the mirror mapper can pair Left/Right joints by name, or by
    // position when the names carry no side.  Empty means "unknown", and the
    // mirror mapper then leaves the weights alone.
    std::vector<std::string> jointNames;
    std::vector<Vector3> jointPositions;

    bool valid(size_t vertexCount) const
    {
        return !boneDirections.empty()
            && vertexJoints.size() == vertexCount
            && vertexWeights.size() == vertexCount;
    }
};

struct MotionGuidanceOptions {
    double sharpEdgeDegrees = 60.0;
    // Optional per-corner mask (size == mesh.cornerCount()): non-zero marks
    // an explicit structural seam (e.g. input UV seam or garment panel seam).
    const std::vector<char>* structuralSeamCorners = nullptr;
    // Optional per-face usage intent (size == mesh.faceCount()).
    // When null or size-mismatched, every face uses the scalar `intent`.
    const std::vector<UsageIntent>* faceIntents = nullptr;
};

struct MotionGuidanceFields {
    bool active = false;
    bool usedProxyBoundary = false;
    std::vector<Vector3> guideDirections;
    std::vector<double> guideWeights;
    std::vector<double> faceDensityMultipliers;
    std::vector<double> faceAnisotropyScale;
    std::vector<double> vertexSingularityPenalty;
    // Populated (size == mesh.faceCount()) when mixed per-face intents are active;
    // empty when uniform (FrameField falls back to scalar curvatureAnchorScale).
    std::vector<double> faceCurvatureAnchorScale;
    double curvatureAnchorScale = 1.0;
    bool forceIsotropic = false;
    double minimumAnisotropy = 0.0;
};

class MotionGuidance {
public:
    static MotionGuidanceFields compute(const SurfaceMesh& mesh,
        UsageIntent intent,
        const SkinningData* skinning = nullptr,
        const MotionGuidanceOptions& options = MotionGuidanceOptions());
};

}
#endif
